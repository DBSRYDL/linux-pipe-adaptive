// SPDX-License-Identifier: GPL-2.0
/*
 * [2] policy smoke test for the QEMU guest.
 *
 * - sysctl validation: grow/shrink index ranges, params, debug values
 * - every grow x shrink pair (5 x 3) streams data with bursts and an idle
 *   gap through a 1 ms window, with byte-exact verification
 * - fs.pipe-adaptive-debug=2 emits pipe_adapt_win: lines to the trace buffer
 *
 * Prints "POLICY_TEST PASS|FAIL <name>" and one final POLICY_TEST_RESULT.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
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

int main(void)
{
	static const char * const g[] = { "1", "2", "3", "4", "5" };
	static const char * const s[] = { "1", "2", "3" };
	char name[64], old_min[16] = "2", old_max[16] = "256";
	char old_win[16] = "100";
	unsigned long long before;
	unsigned int gi, si;
	int ok, setup;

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
