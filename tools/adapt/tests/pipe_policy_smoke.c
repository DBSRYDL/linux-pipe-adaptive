// SPDX-License-Identifier: GPL-2.0
/*
 * [2] policy smoke test for the QEMU guest.
 *
 * - sysctl validation: grow/shrink index ranges, params, debug values
 * - every grow x shrink pair (5 x 3) streams data with bursts and an idle
 *   gap through a 1 ms window, with byte-exact verification
 * - fs.pipe-adaptive-debug=2 emits pipe_adapt_win: lines to the trace buffer
 * - a gap without I/O shrinks an idle pipe (S1), but the same gap spent with
 *   fs.pipe-adaptive=0 does not: the first decision after 0->1 is a fresh
 *   first window (#9, PR #12 review)
 * - G5 on a pipe that a slow reader keeps full: the grow does not pay and
 *   the revert is deferred, so the size stays one step up instead of
 *   climbing, and it comes back when the pipe drains (PR #20, W6)
 *
 * Prints "POLICY_TEST PASS|FAIL <name>" and one final POLICY_TEST_RESULT.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SYS "/proc/sys/fs/"
#define DBG "/sys/kernel/debug/"
#define CHUNK 65536
#define TOTAL (2UL << 20)

static int failures;

static void verdict(int ok, const char *name)
{
	printf("POLICY_TEST %s %s\n", ok ? "PASS" : "FAIL", name);
	if (!ok)
		failures++;
}

static int put(const char *name, const char *value)
{
	char path[128];
	int fd, ret;

	snprintf(path, sizeof(path), SYS "%s", name);
	fd = open(path, O_WRONLY);
	if (fd < 0)
		return -errno;
	ret = write(fd, value, strlen(value)) < 0 ? -errno : 0;
	close(fd);
	return ret;
}

static int get(const char *path, char *buf, size_t len)
{
	int fd = open(path, O_RDONLY);
	ssize_t n;

	if (fd < 0)
		return -errno;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0)
		return -errno;
	buf[n] = 0;
	return 0;
}

static unsigned long long counter(const char *name)
{
	char path[128], buf[64];

	snprintf(path, sizeof(path), DBG "pipe_adapt/%s", name);
	return get(path, buf, sizeof(buf)) ? 0 : strtoull(buf, NULL, 10);
}

static void sleep_ms(long ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

	nanosleep(&ts, NULL);
}

static int check_sysctls(void)
{
	char buf[64];
	int ok = 1;

	ok &= put("pipe-adaptive-grow", "5") == 0;
	ok &= put("pipe-adaptive-grow", "6") == -EINVAL;
	ok &= put("pipe-adaptive-shrink", "3") == 0;
	ok &= put("pipe-adaptive-shrink", "4") == -EINVAL;
	ok &= put("pipe-adaptive-debug", "2") == 0;
	ok &= put("pipe-adaptive-debug", "3") == -EINVAL;
	ok &= put("pipe-adaptive-params", "1 2 3 4") == 0;
	ok &= get(SYS "pipe-adaptive-params", buf, sizeof(buf)) == 0 &&
		!strncmp(buf, "1\t2\t3\t4", 7);
	ok &= put("pipe-adaptive-params", "-1 0 0 0") == -EINVAL;
	ok &= get(SYS "pipe-adaptive-params", buf, sizeof(buf)) == 0 &&
		!strncmp(buf, "1\t2\t3\t4", 7);
	ok &= put("pipe-adaptive-params", "0 0 0 0") == 0;
	ok &= put("pipe-adaptive-grow", "0") == 0;
	ok &= put("pipe-adaptive-shrink", "0") == 0;
	ok &= put("pipe-adaptive-debug", "0") == 0;
	return ok;
}

static unsigned char pattern(unsigned long i)
{
	return (unsigned char)(i * 131 + (i >> 9) * 7 + 3);
}

/* Writer streams TOTAL bytes; reader pauses every 4 chunks and once idles. */
static int stream_ok(void)
{
	static unsigned char buf[CHUNK];
	unsigned long off = 0, i, chunks = 0;
	int p[2], status, ok = 1, size;
	ssize_t n;
	pid_t child;

	if (pipe(p))
		return 0;
	child = fork();
	if (!child) {
		close(p[0]);
		while (off < TOTAL) {
			for (i = 0; i < CHUNK; i++)
				buf[i] = pattern(off + i);
			for (i = 0; i < CHUNK; i += n) {
				n = write(p[1], buf + i, CHUNK - i);
				if (n <= 0)
					_exit(1);
			}
			off += CHUNK;
			if (off == TOTAL / 2)
				sleep_ms(30);	/* idle gap: catch-up path */
		}
		_exit(0);
	}
	close(p[1]);
	while ((n = read(p[0], buf, sizeof(buf))) > 0) {
		for (i = 0; i < (unsigned long)n; i++)
			if (buf[i] != pattern(off + i))
				ok = 0;
		off += n;
		if (++chunks % 4 == 0)
			sleep_ms(3);	/* consumer pause: writer hits full */
	}
	size = fcntl(p[0], F_GETPIPE_SZ);
	close(p[0]);
	ok &= n == 0 && off == TOTAL;
	ok &= waitpid(child, &status, 0) == child && WIFEXITED(status) &&
		WEXITSTATUS(status) == 0;
	/* capacity stays a power of two within [1, 256] slots */
	ok &= size >= 4096 && size <= 256 * 4096 && !(size & (size - 1));
	return ok;
}

static int trace_has_window_lines(void)
{
	char buf[4096];
	int fd = open(DBG "tracing/trace", O_RDONLY), found = 0;
	ssize_t n;
	size_t keep = 0;

	if (fd < 0)
		return 0;
	while (!found &&
	       (n = read(fd, buf + keep, sizeof(buf) - 1 - keep)) > 0) {
		buf[keep + n] = 0;
		found = strstr(buf, "pipe_adapt_win: 1,") != NULL;
		/* keep a tail so a match split across reads is still found */
		keep = keep + n > 64 ? 64 : keep + n;
		memmove(buf, buf + strlen(buf) - keep, keep);
	}
	close(fd);
	return found;
}

static void trace_clear(void)
{
	int fd = open(DBG "tracing/trace", O_WRONLY | O_TRUNC);

	if (fd >= 0)
		close(fd);
}

/*
 * Look for the line of a first window: nothing elapsed, the capacity kept
 * at @slots and no idle windows. Columns: v,pipe_id,ts_ms,elapsed_ms,cur,
 * occ_now,target,now,result,<6 x u64>,full_waits,empty_waits,eagain,
 * occ_max,idle_windows,writers_waiting.
 */
static int trace_has_first_window(unsigned int slots)
{
	static char buf[1 << 18];
	unsigned int v, elapsed, cur, target, idle, ww;
	char res[16], *line;
	size_t len = 0;
	ssize_t n;
	int fd = open(DBG "tracing/trace", O_RDONLY);

	if (fd < 0)
		return 0;
	while (len < sizeof(buf) - 1 &&
	       (n = read(fd, buf + len, sizeof(buf) - 1 - len)) > 0)
		len += n;
	close(fd);
	buf[len] = 0;
	for (line = buf; (line = strstr(line, "pipe_adapt_win: ")); line++) {
		if (sscanf(line, "pipe_adapt_win: %u,%*[^,],%*[^,],%u,%u,"
			   "%*[^,],%u,%*[^,],%15[^,],%*[^,],%*[^,],%*[^,],"
			   "%*[^,],%*[^,],%*[^,],%*[^,],%*[^,],%*[^,],%*[^,],"
			   "%u,%u", &v, &elapsed, &cur, &target, res, &idle,
			   &ww) != 7)
			continue;
		if (v == 1 && !elapsed && cur == slots && target == slots &&
		    !strcmp(res, "keep") && !idle)
			return 1;
	}
	return 0;
}

/* One byte through the pipe; each end runs a tick. */
static int poke(int p[2])
{
	char c = 'x';

	return write(p[1], &c, 1) == 1 && read(p[0], &c, 1) == 1;
}

/*
 * Leave a pipe without I/O for 50 windows, optionally with adaptive
 * switched off for the gap, then run one more decision. Returns the
 * capacity afterwards (bytes), or -1. @base is the capacity before the gap.
 */
static int size_after_gap(int toggle, int *base, int *first_window)
{
	int p[2], size, ok;

	if (pipe(p))
		return -1;
	*base = fcntl(p[0], F_GETPIPE_SZ);
	ok = poke(p);			/* first window */
	sleep_ms(80);
	ok &= poke(p);			/* one decided window */
	ok &= fcntl(p[0], F_GETPIPE_SZ) == *base;
	if (toggle)
		ok &= put("pipe-adaptive", "0") == 0;
	sleep_ms(2500);
	if (toggle)
		ok &= put("pipe-adaptive", "1") == 0;
	trace_clear();
	ok &= poke(p);			/* the decision under test */
	size = fcntl(p[0], F_GETPIPE_SZ);
	*first_window = trace_has_first_window(*base / 4096);
	close(p[0]);
	close(p[1]);
	return ok ? size : -1;
}

static long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/*
 * A writer keeps the pipe full for 2 s while the reader takes 4 KiB every
 * 5 ms, so a larger pipe cannot raise the throughput. Then the writer goes
 * away and the reader drains the pipe at the same pace. @mid is the
 * capacity (bytes) after the 2 s, @end after the drain.
 */
static int g5_full_pipe(int *base, int *mid, int *end)
{
	static char buf[4096];
	int p[2], ok, fl;
	long t0;
	pid_t child;

	if (pipe(p))
		return 0;
	*base = fcntl(p[0], F_GETPIPE_SZ);
	child = fork();
	if (!child) {
		close(p[0]);
		while (write(p[1], buf, sizeof(buf)) > 0)
			;
		_exit(0);
	}
	ok = child > 0;
	for (t0 = now_ms(); ok && now_ms() - t0 < 2000; sleep_ms(5))
		ok = read(p[0], buf, sizeof(buf)) > 0;
	*mid = fcntl(p[0], F_GETPIPE_SZ);
	if (child > 0) {
		kill(child, SIGKILL);
		waitpid(child, NULL, 0);
	}
	fl = fcntl(p[0], F_GETFL);
	fcntl(p[0], F_SETFL, fl | O_NONBLOCK);
	while (read(p[0], buf, sizeof(buf)) > 0)
		sleep_ms(5);
	fcntl(p[0], F_SETFL, fl);
	sleep_ms(80);
	ok &= poke(p);
	*end = fcntl(p[0], F_GETPIPE_SZ);
	close(p[0]);
	close(p[1]);
	return ok;
}

int main(void)
{
	static const char * const g[] = { "1", "2", "3", "4", "5" };
	static const char * const s[] = { "1", "2", "3" };
	char name[64], old_min[16] = "2", old_max[16] = "256";
	char old_win[16] = "100";
	unsigned long long before, busy;
	unsigned int gi, si;
	int ok, setup, base, size, first, mid = -1, end = -1;

	get(SYS "pipe-adaptive-min-slots", old_min, sizeof(old_min));
	get(SYS "pipe-adaptive-max-slots", old_max, sizeof(old_max));
	get(SYS "pipe-adaptive-window-ms", old_win, sizeof(old_win));

	verdict(check_sysctls(), "sysctl-validation");

	setup = put("pipe-adaptive", "1") == 0 &&
		put("pipe-adaptive-min-slots", "1") == 0 &&
		put("pipe-adaptive-max-slots", "256") == 0 &&
		put("pipe-adaptive-window-ms", "1") == 0;
	for (gi = 0; gi < 5; gi++) {
		for (si = 0; si < 3; si++) {
			ok = setup && put("pipe-adaptive-grow", g[gi]) == 0 &&
				put("pipe-adaptive-shrink", s[si]) == 0;
			before = counter("decide_count");
			ok = ok && stream_ok();
			ok &= counter("decide_count") > before;
			snprintf(name, sizeof(name), "stream-G%s-S%s",
				 g[gi], s[si]);
			verdict(ok, name);
		}
	}

	ok = setup && put("pipe-adaptive-grow", "2") == 0 &&
		put("pipe-adaptive-shrink", "1") == 0 &&
		put("pipe-adaptive-debug", "2") == 0;
	ok = ok && stream_ok() && trace_has_window_lines();
	verdict(ok, "debug2-window-trace");

	/* S1 only, 50 ms window, trace still on */
	ok = setup && put("pipe-adaptive-grow", "0") == 0 &&
		put("pipe-adaptive-shrink", "1") == 0 &&
		put("pipe-adaptive-window-ms", "50") == 0;
	size = ok ? size_after_gap(0, &base, &first) : -1;
	verdict(size > 0 && size < base && !first, "idle-gap-shrinks");
	size = ok ? size_after_gap(1, &base, &first) : -1;
	verdict(size > 0 && size == base && first, "off-on-first-window-keep");

	/*
	 * G5 only, 50 ms window, gain 50% (far above timing noise), first
	 * cooldown 200 ms: without the pending revert the size would double
	 * after every cooldown (0.2 s, 0.4 s, 0.8 s) and reach 4x or more.
	 */
	ok = setup && put("pipe-adaptive-grow", "5") == 0 &&
		put("pipe-adaptive-shrink", "0") == 0 &&
		put("pipe-adaptive-params", "500 200 0 0") == 0;
	before = counter("grow_count");
	busy = counter("ebusy_count");
	ok = ok && g5_full_pipe(&base, &mid, &end);
	busy = counter("ebusy_count") - busy;
	printf("# g5-full-pipe: base=%d mid=%d end=%d ebusy=+%llu\n", base,
	       mid, end, busy);
	ok = ok && counter("grow_count") > before;
	verdict(ok && mid <= 2 * base, "g5-failed-grow-does-not-climb");
	verdict(ok && end == base, "g5-revert-applied-after-drain");
	put("pipe-adaptive-params", "0 0 0 0");

	put("pipe-adaptive-debug", "0");
	put("pipe-adaptive-grow", "0");
	put("pipe-adaptive-shrink", "0");
	put("pipe-adaptive-window-ms", old_win);
	put("pipe-adaptive-min-slots", old_min);
	put("pipe-adaptive-max-slots", old_max);
	put("pipe-adaptive", "0");
	printf("POLICY_TEST_RESULT: %s\n", failures ? "FAIL" : "PASS");
	return failures ? 1 : 0;
}
