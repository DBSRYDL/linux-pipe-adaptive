// SPDX-License-Identifier: GPL-2.0
/*
 * [3] resize tests for the QEMU guest (#15).
 *
 * Every build:
 * - debugfs total_slots follows pipe creation, F_SETPIPE_SZ and release for
 *   1000 pipes, with fs.pipe-adaptive off and on, and returns to its start
 * - a pipe created past the soft limit is counted with its reduced capacity
 * - resizing a wrapped ring keeps the data, a refused shrink changes nothing
 * - resize_ns_total moves only when grow_count + shrink_count moves
 *
 * Whether an automatic resize must also add time depends on the clock: on a
 * high-resolution clocksource (tsc, kvm-clock) every successful one has to,
 * so a kernel that stopped updating resize_ns_total fails. A jiffies-based
 * clocksource (the TCG merge guest) may measure 0 ns and is not held to it.
 *
 * Selftest builds (--selftest) add:
 * - raw and automatic resizes, a partial shrink and an injected allocation
 *   failure against total_slots and resize_ns_total
 * - data integrity while the oscillator resizes the pipe every window, with
 *   one writer and with four writers and four readers
 * - the cost of one automatic resize per size pair (RESIZE_COST lines).
 *   Numbers are meaningful only from run_qemu_test.sh --perf --selftest
 *   under KVM: the TCG guest of the merge gate runs on the refined-jiffies
 *   clocksource (1 ms steps), where a single resize usually measures 0 ns.
 *
 * Prints "RESIZE_TEST PASS|FAIL <name>" and one final RESIZE_TEST_RESULT.
 * Must run with no other process creating or closing pipes.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define SYS "/proc/sys/fs/"
#define DBG "/sys/kernel/debug/pipe_adapt/"
#define CLOCK "/sys/devices/system/clocksource/clocksource0/current_clocksource"
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define PAGE 4096
#define DEF_SLOTS 16
#define NPIPES 1000

/* PIPE_ADAPT_SELFTEST interfaces of fs/pipe.c */
#define RAW_IOCTL _IO('P', 0x80)
#define APPLY_IOCTL _IO('P', 0x82)
#define FAULT_IOCTL _IO('P', 0x84)
#define FAULT_FAIL 1UL
#define OSCILLATOR "99"

static int failures;
static int coarse_clock;	/* jiffies-based clocksource: 0 ns is possible */

static void verdict(int ok, const char *name)
{
	printf("RESIZE_TEST %s %s\n", ok ? "PASS" : "FAIL", name);
	if (!ok)
		failures++;
}

/* Keep going, but say which step of a multi-step check went wrong. */
#define STEP(ok, cond) do {						\
	if (!(cond)) {							\
		printf("# %s:%d: %s\n", __func__, __LINE__, #cond);	\
		(ok) = 0;						\
	}								\
} while (0)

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

static void get(const char *name, char *buf, size_t len)
{
	char path[128];
	ssize_t n = -1;
	int fd;

	snprintf(path, sizeof(path), SYS "%s", name);
	fd = open(path, O_RDONLY);
	if (fd >= 0) {
		n = read(fd, buf, len - 1);
		close(fd);
	}
	if (n > 0)
		buf[n] = 0;	/* otherwise keep the caller's default */
}

/* -1 when the counter is missing or unreadable */
static long long counter(const char *name)
{
	char path[128], buf[64];
	ssize_t n;
	int fd;

	snprintf(path, sizeof(path), DBG "%s", name);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = 0;
	return strtoll(buf, NULL, 10);
}

static int counter_is_read_only(const char *name)
{
	char path[128];
	int fd, ret;

	snprintf(path, sizeof(path), DBG "%s", name);
	fd = open(path, O_WRONLY);
	if (fd < 0)
		return 1;
	ret = write(fd, "0", 1) < 0;
	close(fd);
	return ret;
}

static long long total(void)
{
	return counter("total_slots");
}

static long long resizes(void)
{
	return counter("grow_count") + counter("shrink_count");
}

/* Did successful automatic resizes add time since @before, as they must? */
static int timed_since(long long before)
{
	long long now = counter("resize_ns_total");

	return coarse_clock ? now >= before : now > before;
}

static int slots(int fd)
{
	return fcntl(fd, F_GETPIPE_SZ) / PAGE;
}

static int set_slots(int fd, int nr)
{
	return fcntl(fd, F_SETPIPE_SZ, nr * PAGE) < 0 ? -errno : 0;
}

static int request(int fd, unsigned long cmd, unsigned long nr)
{
	return ioctl(fd, cmd, nr) ? -errno : 0;
}

static void sleep_ms(long ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

	nanosleep(&ts, NULL);
}

static int child_ok(pid_t child)
{
	int status;

	return waitpid(child, &status, 0) == child && WIFEXITED(status) &&
		WEXITSTATUS(status) == 0;
}

static unsigned char pattern(uint64_t off)
{
	return (unsigned char)(off * 31 + (off >> 12) * 7 + 5);
}

/* Write whole pages, one pipe buffer each; stops at EAGAIN. */
static int wr_pages(int fd, int n, uint64_t *off)
{
	unsigned char buf[PAGE];
	int i, k;

	for (i = 0; i < n; i++) {
		for (k = 0; k < PAGE; k++)
			buf[k] = pattern(*off + k);
		if (write(fd, buf, PAGE) != PAGE)
			break;
		*off += PAGE;
	}
	return i;
}

/* Read and verify whole pages; returns the number that were correct. */
static int rd_pages(int fd, int n, uint64_t *off)
{
	unsigned char buf[PAGE];
	int i, k, got;

	for (i = 0; i < n; i++) {
		for (got = 0; got < PAGE; got += k) {
			k = read(fd, buf + got, PAGE - got);
			if (k <= 0)
				return i;
		}
		for (k = 0; k < PAGE; k++)
			if (buf[k] != pattern(*off + k))
				return i;
		*off += PAGE;
	}
	return i;
}

static void set_nonblock(int fd)
{
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
}

static void test_counters(void)
{
	int ok = 1;

	STEP(ok, total() >= 0);
	STEP(ok, counter("peak_total_slots") >= total());
	STEP(ok, counter("resize_ns_total") >= 0);
	STEP(ok, counter_is_read_only("total_slots"));
	STEP(ok, counter_is_read_only("peak_total_slots"));
	STEP(ok, counter_is_read_only("resize_ns_total"));
	verdict(ok, "counters-present");
}

/*
 * total_slots is the sum of pipe->buffers over all pipes whether adaptive is
 * on or not (#1), so the same numbers are required in both modes.
 */
static void test_accounting(const char *mode)
{
	static int p[NPIPES][2];
	long long base = total(), peak, ns = counter("resize_ns_total");
	long long changes = resizes();
	uint64_t off = 0;
	char name[64];
	int i, n, ok = 1, d;

	for (n = 0; n < NPIPES; n++)
		if (pipe(p[n]))
			break;
	STEP(ok, n == NPIPES);
	STEP(ok, total() == base + (long long)n * DEF_SLOTS);
	peak = counter("peak_total_slots");
	STEP(ok, peak >= base + (long long)n * DEF_SLOTS);

	/* A second reference to a pipe is not a second pipe. */
	d = n ? dup(p[0][0]) : -1;
	STEP(ok, d >= 0 && total() == base + (long long)n * DEF_SLOTS);
	if (d >= 0)
		close(d);
	STEP(ok, total() == base + (long long)n * DEF_SLOTS);
	snprintf(name, sizeof(name), "%s/create-%d-pipes", mode, NPIPES);
	verdict(ok, name);

	ok = n == NPIPES;
	for (i = 0; i < n; i++)
		STEP(ok, set_slots(p[i][1], i % 2 ? 4 : 64) == 0);
	STEP(ok, total() == base + (long long)(n / 2) * (64 + 4));
	STEP(ok, counter("peak_total_slots") >= total());
	if (n) {
		/* refused shrink: 8 pages in use, 4 slots requested */
		set_nonblock(p[0][1]);
		STEP(ok, wr_pages(p[0][1], 8, &off) == 8);
		STEP(ok, set_slots(p[0][1], 4) == -EBUSY);
		STEP(ok, slots(p[0][0]) == 64);
		STEP(ok, total() == base + (long long)(n / 2) * (64 + 4));
	}
	/* manual resizes are not automatic ones */
	STEP(ok, resizes() == changes);
	STEP(ok, counter("resize_ns_total") == ns);
	snprintf(name, sizeof(name), "%s/fcntl-follows", mode);
	verdict(ok, name);

	peak = counter("peak_total_slots");
	for (i = 0; i < n; i++) {
		close(p[i][0]);
		close(p[i][1]);
	}
	ok = 1;
	STEP(ok, total() == base);
	STEP(ok, counter("peak_total_slots") == peak);
	snprintf(name, sizeof(name), "%s/close-returns", mode);
	verdict(ok, name);
}

/*
 * An unprivileged user past pipe-user-pages-soft gets a 2-slot pipe. The
 * counter must use that reduced capacity, not the 16-slot default (#2).
 */
static void test_soft_limit(void)
{
	char old_soft[32] = "16384";
	int to_child[2], to_parent[2], p[8][2];
	int32_t report[2] = { 0, 0 };
	long long base;
	int i, ok = 1;
	pid_t child;
	char go = 0;

	get("pipe-user-pages-soft", old_soft, sizeof(old_soft));
	if (pipe(to_child) || pipe(to_parent)) {
		verdict(0, "soft-limit-create");
		return;
	}
	STEP(ok, put("pipe-user-pages-soft", "64") == 0);
	base = total();
	child = fork();
	if (!child) {
		int sum = 0, small = 0;

		if (setgid(27001) || setuid(27001))
			_exit(2);
		for (i = 0; i < 8; i++) {
			if (pipe(p[i]))
				_exit(3);
			sum += slots(p[i][0]);
			small += slots(p[i][0]) < DEF_SLOTS;
		}
		report[0] = sum;
		report[1] = small;
		if (write(to_parent[1], report, sizeof(report)) !=
		    sizeof(report) || read(to_child[0], &go, 1) != 1)
			_exit(4);
		_exit(0);
	}
	STEP(ok, child > 0);
	STEP(ok, read(to_parent[0], report, sizeof(report)) == sizeof(report));
	STEP(ok, report[1] > 0 && report[0] < 8 * DEF_SLOTS);
	STEP(ok, total() == base + report[0]);
	STEP(ok, write(to_child[1], &go, 1) == 1);
	STEP(ok, child_ok(child));
	STEP(ok, total() == base);
	put("pipe-user-pages-soft", old_soft);
	close(to_child[0]);
	close(to_child[1]);
	close(to_parent[0]);
	close(to_parent[1]);
	verdict(ok, "soft-limit-create");
}

/*
 * The ring starts at curbuf and wraps; a resize copies it out in two pieces.
 * @cmd: 0 for F_SETPIPE_SZ, RAW_IOCTL in selftest builds.
 */
static void test_wrapped_ring(unsigned long cmd, const char *how)
{
	long long base = total();
	uint64_t woff = 0, roff = 0;
	char name[64];
	int p[2], ok = 1;

	if (pipe(p)) {
		verdict(0, how);
		return;
	}
	set_nonblock(p[0]);
	set_nonblock(p[1]);
	STEP(ok, wr_pages(p[1], 12, &woff) == 12);
	STEP(ok, rd_pages(p[0], 10, &roff) == 10);	/* curbuf 10, 2 used */
	STEP(ok, wr_pages(p[1], 10, &woff) == 10);	/* 12 used, wrapped */
	STEP(ok, (cmd ? request(p[1], cmd, 64) : set_slots(p[1], 64)) == 0);
	STEP(ok, slots(p[0]) == 64 && total() == base + 64);
	STEP(ok, rd_pages(p[0], 5, &roff) == 5);	/* 7 used */
	STEP(ok, wr_pages(p[1], 40, &woff) == 40);	/* 47 used */
	snprintf(name, sizeof(name), "%s-grow-wrapped", how);
	verdict(ok, name);

	ok = 1;
	STEP(ok, (cmd ? request(p[1], cmd, 32) : set_slots(p[1], 32)) ==
	     -EBUSY);
	STEP(ok, slots(p[0]) == 64 && total() == base + 64);
	STEP(ok, rd_pages(p[0], 20, &roff) == 20);	/* 27 used, wrapped */
	snprintf(name, sizeof(name), "%s-busy-unchanged", how);
	verdict(ok, name);

	ok = 1;
	STEP(ok, wr_pages(p[1], 30, &woff) == 30);	/* 57 used */
	STEP(ok, rd_pages(p[0], 30, &roff) == 30);	/* curbuf 55, 27 used */
	STEP(ok, (cmd ? request(p[1], cmd, 32) : set_slots(p[1], 32)) == 0);
	STEP(ok, slots(p[0]) == 32 && total() == base + 32);
	STEP(ok, wr_pages(p[1], 10, &woff) == 5);	/* 5 free slots left */
	STEP(ok, rd_pages(p[0], 32, &roff) == 32);
	STEP(ok, woff == roff);
	close(p[0]);
	close(p[1]);
	STEP(ok, total() == base);
	snprintf(name, sizeof(name), "%s-shrink-wrapped", how);
	verdict(ok, name);
}

/* One writer streams @bytes in uneven chunks; the reader checks every byte. */
static int stream_ok(unsigned long bytes)
{
	static unsigned char buf[65536];
	unsigned long off = 0, i, len, chunks = 0;
	int p[2], ok = 1;
	ssize_t n;
	pid_t child;

	if (pipe(p))
		return 0;
	child = fork();
	if (!child) {
		close(p[0]);
		while (off < bytes) {
			len = 1 + (off * 2654435761UL >> 7) % sizeof(buf);
			if (len > bytes - off)
				len = bytes - off;
			for (i = 0; i < len; i++)
				buf[i] = pattern(off + i);
			for (i = 0; i < len; i += n) {
				n = write(p[1], buf + i, len - i);
				if (n <= 0)
					_exit(1);
			}
			off += len;
			if (off >= bytes / 2 && off - len < bytes / 2)
				sleep_ms(20);	/* let the pipe drain once */
		}
		_exit(0);
	}
	close(p[1]);
	while ((n = read(p[0], buf, 1 + (off * 40503UL >> 3) % sizeof(buf))) >
	       0) {
		for (i = 0; i < (unsigned long)n; i++)
			if (buf[i] != pattern(off + i))
				ok = 0;
		off += n;
		if (++chunks % 16 == 0)
			sleep_ms(2);	/* the writer runs into a full pipe */
	}
	close(p[0]);
	STEP(ok, n == 0 && off == bytes);
	STEP(ok, child_ok(child));
	return ok;
}

/*
 * The mean cost of an automatic resize is resize_ns_total divided by
 * grow_count + shrink_count, so time may only be added when one of them
 * moves (#15). The reverse is not required: on a coarse clocksource a resize
 * can measure 0 ns.
 */
static void test_auto_stream(const char *grow, const char *shrink,
			     int must_resize, const char *name)
{
	long long base = total(), n0 = resizes();
	long long t0 = counter("resize_ns_total"), n1, t1;
	int ok = 1;

	STEP(ok, put("pipe-adaptive", "1") == 0);
	STEP(ok, put("pipe-adaptive-min-slots", "16") == 0);
	STEP(ok, put("pipe-adaptive-max-slots", "256") == 0);
	STEP(ok, put("pipe-adaptive-window-ms", "1") == 0);
	STEP(ok, put("pipe-adaptive-grow", grow) == 0);
	STEP(ok, put("pipe-adaptive-shrink", shrink) == 0);
	STEP(ok, stream_ok(4UL << 20));
	n1 = resizes();
	t1 = counter("resize_ns_total");
	STEP(ok, n1 >= n0 && t1 >= t0);
	STEP(ok, t1 == t0 || n1 > n0);
	if (must_resize) {
		STEP(ok, n1 > n0);
		STEP(ok, coarse_clock || t1 > t0);
		/* below one second each, even on a slow debug guest */
		STEP(ok, n1 == n0 || (t1 - t0) / (n1 - n0) < 1000000000LL);
	}
	STEP(ok, total() == base);
	put("pipe-adaptive-grow", "0");
	put("pipe-adaptive-shrink", "0");
	put("pipe-adaptive", "0");
	verdict(ok, name);
}

/* ---- selftest builds only ------------------------------------------- */

static void test_raw_and_apply(void)
{
	long long base = total(), ns = counter("resize_ns_total");
	long long grow = counter("grow_count");
	long long shrink = counter("shrink_count");
	long long enomem = counter("enomem_count");
	uint64_t woff = 0, roff = 0;
	int p[2], ok = 1;

	if (pipe(p)) {
		verdict(0, "raw-not-timed");
		return;
	}
	set_nonblock(p[1]);
	STEP(ok, put("pipe-adaptive", "1") == 0);
	STEP(ok, put("pipe-adaptive-min-slots", "1") == 0);
	STEP(ok, put("pipe-adaptive-max-slots", "256") == 0);

	/* a raw resize moves total_slots but is not an automatic resize */
	STEP(ok, request(p[1], RAW_IOCTL, 64) == 0);
	STEP(ok, slots(p[0]) == 64 && total() == base + 64);
	STEP(ok, counter("resize_ns_total") == ns);
	STEP(ok, counter("grow_count") == grow);
	verdict(ok, "raw-not-timed");

	ok = 1;
	STEP(ok, request(p[1], APPLY_IOCTL, 128) == 0);
	STEP(ok, slots(p[0]) == 128 && total() == base + 128);
	STEP(ok, counter("grow_count") == grow + 1);
	STEP(ok, timed_since(ns));
	ns = counter("resize_ns_total");
	STEP(ok, request(p[1], APPLY_IOCTL, 32) == 0);
	STEP(ok, slots(p[0]) == 32 && total() == base + 32);
	STEP(ok, counter("shrink_count") == shrink + 1);
	STEP(ok, timed_since(ns));
	verdict(ok, "apply-counted");

	/* partial shrink: 8 pages in use, 2 slots requested, 8 granted */
	ok = 1;
	ns = counter("resize_ns_total");
	STEP(ok, wr_pages(p[1], 8, &woff) == 8);
	STEP(ok, request(p[1], APPLY_IOCTL, 2) == 0);
	STEP(ok, slots(p[0]) == 8 && total() == base + 8);
	STEP(ok, counter("shrink_count") == shrink + 2);
	STEP(ok, timed_since(ns));
	verdict(ok, "partial-shrink-counted");

	/* failures leave the pipe, total_slots and the cost untouched */
	ok = 1;
	ns = counter("resize_ns_total");
	STEP(ok, request(p[1], RAW_IOCTL, 4) == -EBUSY);
	STEP(ok, request(p[1], FAULT_IOCTL, FAULT_FAIL) == 0);
	STEP(ok, request(p[1], APPLY_IOCTL, 64) == -ENOMEM);
	STEP(ok, counter("enomem_count") == enomem + 1);
	STEP(ok, slots(p[0]) == 8 && total() == base + 8);
	STEP(ok, counter("resize_ns_total") == ns);
	STEP(ok, counter("grow_count") == grow + 1);
	STEP(ok, counter("shrink_count") == shrink + 2);
	STEP(ok, rd_pages(p[0], 8, &roff) == 8 && woff == roff);
	verdict(ok, "failed-resize-unchanged");

	close(p[0]);
	close(p[1]);
	put("pipe-adaptive", "0");
	ok = 1;
	STEP(ok, total() == base);
	verdict(ok, "raw-apply-close-returns");
}

#define WRITERS 4
#define READERS 4
#define RECORDS 4000
#define RECSIZE 256

struct record {
	uint32_t writer, seq;
	unsigned char body[RECSIZE - 8];
};

static unsigned char body_byte(uint32_t writer, uint32_t seq, unsigned int i)
{
	return (unsigned char)(writer * 97 + seq * 13 + i * 7 + 1);
}

/*
 * Records are at most PIPE_BUF, so each write is one unbroken record and each
 * read of RECSIZE returns exactly one. Every record must arrive intact and
 * exactly once while the oscillator keeps replacing the ring.
 */
static void test_oscillator_concurrent(void)
{
	long long base = total(), n0 = resizes();
	pid_t pids[WRITERS + READERS];
	struct record rec;
	uint32_t *seen, *bad;
	unsigned int i, w, s;
	int p[2], ok = 1;
	ssize_t n;

	seen = mmap(NULL, sizeof(*seen) * (WRITERS * RECORDS + 1),
		    PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (seen == MAP_FAILED || pipe(p)) {
		verdict(0, "oscillator-4-writers-4-readers");
		return;
	}
	bad = seen + WRITERS * RECORDS;
	STEP(ok, put("pipe-adaptive", "1") == 0);
	STEP(ok, put("pipe-adaptive-min-slots", "16") == 0);
	STEP(ok, put("pipe-adaptive-max-slots", "256") == 0);
	STEP(ok, put("pipe-adaptive-window-ms", "1") == 0);
	STEP(ok, put("pipe-adaptive-grow", OSCILLATOR) == 0);
	STEP(ok, put("pipe-adaptive-shrink", OSCILLATOR) == 0);

	for (w = 0; w < WRITERS; w++) {
		pids[w] = fork();
		if (pids[w])
			continue;
		close(p[0]);
		rec.writer = w;
		for (s = 0; s < RECORDS; s++) {
			rec.seq = s;
			for (i = 0; i < sizeof(rec.body); i++)
				rec.body[i] = body_byte(w, s, i);
			if (write(p[1], &rec, sizeof(rec)) != sizeof(rec))
				_exit(1);
		}
		_exit(0);
	}
	for (w = 0; w < READERS; w++) {
		pids[WRITERS + w] = fork();
		if (pids[WRITERS + w])
			continue;
		close(p[1]);
		while ((n = read(p[0], &rec, sizeof(rec))) > 0) {
			int good = n == sizeof(rec) && rec.writer < WRITERS &&
				rec.seq < RECORDS;

			for (i = 0; good && i < sizeof(rec.body); i++)
				good = rec.body[i] ==
					body_byte(rec.writer, rec.seq, i);
			if (good)
				__sync_fetch_and_add(
					&seen[rec.writer * RECORDS + rec.seq],
					1);
			else
				__sync_fetch_and_add(bad, 1);
		}
		_exit(n ? 1 : 0);
	}
	close(p[0]);
	close(p[1]);
	for (w = 0; w < WRITERS + READERS; w++)
		STEP(ok, pids[w] > 0 && child_ok(pids[w]));
	STEP(ok, *bad == 0);
	for (i = 0; i < WRITERS * RECORDS; i++)
		if (seen[i] != 1)
			break;
	STEP(ok, i == WRITERS * RECORDS);
	STEP(ok, resizes() > n0);
	STEP(ok, total() == base);
	put("pipe-adaptive-grow", "0");
	put("pipe-adaptive-shrink", "0");
	put("pipe-adaptive", "0");
	munmap(seen, sizeof(*seen) * (WRITERS * RECORDS + 1));
	verdict(ok, "oscillator-4-writers-4-readers");
}

#define COST_ROUNDS 200

static int cmp_ll(const void *a, const void *b)
{
	long long x = *(const long long *)a, y = *(const long long *)b;

	return (x > y) - (x < y);
}

/* COST_ROUNDS automatic resizes @from -> @to, each undone by a raw resize. */
static int cost_one(unsigned int from, unsigned int to, int loaded)
{
	static long long sample[COST_ROUNDS];
	long long before, after, sum = 0, base = total();
	unsigned int small = from < to ? from : to;
	uint64_t off = 0;
	int p[2], i, ok = 1;

	if (pipe(p))
		return 0;
	set_nonblock(p[1]);
	STEP(ok, request(p[1], RAW_IOCTL, from) == 0);
	/* loaded: every slot that survives the resize holds a buffer */
	if (loaded)
		STEP(ok, wr_pages(p[1], small, &off) == (int)small);
	for (i = 0; i < COST_ROUNDS && ok; i++) {
		before = counter("resize_ns_total");
		STEP(ok, request(p[1], APPLY_IOCTL, to) == 0);
		after = counter("resize_ns_total");
		STEP(ok, slots(p[0]) == (int)to && before >= 0 &&
		     after >= before);
		sample[i] = after - before;
		sum += sample[i];
		STEP(ok, request(p[1], RAW_IOCTL, from) == 0);
	}
	close(p[0]);
	close(p[1]);
	STEP(ok, total() == base);
	/* 200 real resizes: only a clock in jiffies steps can add up to 0 */
	STEP(ok, coarse_clock || sum > 0);
	if (!ok)
		return 0;
	qsort(sample, COST_ROUNDS, sizeof(sample[0]), cmp_ll);
	printf("RESIZE_COST %u,%u,%s,%d,%lld,%lld\n", from, to,
	       loaded ? "loaded" : "empty", COST_ROUNDS, sum / COST_ROUNDS,
	       sample[COST_ROUNDS / 2]);
	return 1;
}

static void clock_name(char *buf, size_t len)
{
	int fd = open(CLOCK, O_RDONLY);
	ssize_t n = fd < 0 ? -1 : read(fd, buf, len - 1);

	if (fd >= 0)
		close(fd);
	if (n <= 0) {
		snprintf(buf, len, "unknown");
		return;
	}
	buf[n] = 0;
	buf[strcspn(buf, "\n")] = 0;
}

static void test_cost_table(void)
{
	static const unsigned int pair[][2] = {
		{ 16, 32 }, { 32, 64 }, { 64, 128 }, { 128, 256 }, { 16, 256 },
	};
	char clock[64];
	unsigned int i;
	int ok = 1, loaded;

	STEP(ok, put("pipe-adaptive", "1") == 0);
	STEP(ok, put("pipe-adaptive-min-slots", "16") == 0);
	STEP(ok, put("pipe-adaptive-max-slots", "256") == 0);
	STEP(ok, put("pipe-adaptive-grow", "0") == 0);
	STEP(ok, put("pipe-adaptive-shrink", "0") == 0);
	clock_name(clock, sizeof(clock));
	printf("# RESIZE_COST clocksource=%s%s\n", clock,
	       coarse_clock ? " (too coarse, do not use)" : "");
	printf("# RESIZE_COST from,to,load,resizes,mean_ns,median_ns\n");
	for (i = 0; ok && i < ARRAY_SIZE(pair); i++) {
		for (loaded = 0; loaded < 2; loaded++) {
			STEP(ok, cost_one(pair[i][0], pair[i][1], loaded));
			STEP(ok, cost_one(pair[i][1], pair[i][0], loaded));
		}
	}
	put("pipe-adaptive", "0");
	verdict(ok, "cost-table");
}

int main(int argc, char **argv)
{
	struct rlimit files = { 4 * NPIPES, 4 * NPIPES };
	char old_min[16] = "2", old_max[16] = "256", old_win[16] = "100";
	char clock[64];
	int selftest = argc > 1 && !strcmp(argv[1], "--selftest");

	setvbuf(stdout, NULL, _IOLBF, 0);
	clock_name(clock, sizeof(clock));
	coarse_clock = strstr(clock, "jiffies") != NULL;
	get("pipe-adaptive-min-slots", old_min, sizeof(old_min));
	get("pipe-adaptive-max-slots", old_max, sizeof(old_max));
	get("pipe-adaptive-window-ms", old_win, sizeof(old_win));
	if (setrlimit(RLIMIT_NOFILE, &files))
		printf("# setrlimit: %s\n", strerror(errno));

	test_counters();
	put("pipe-adaptive", "0");
	test_accounting("off");
	put("pipe-adaptive", "1");
	test_accounting("on");
	put("pipe-adaptive", "0");
	test_soft_limit();
	test_wrapped_ring(0, "fcntl");
	test_auto_stream("2", "1", 0, "policy-stream-cost-consistent");

	if (selftest) {
		test_wrapped_ring(RAW_IOCTL, "raw");
		test_raw_and_apply();
		test_auto_stream(OSCILLATOR, OSCILLATOR, 1,
				 "oscillator-stream");
		test_oscillator_concurrent();
		test_cost_table();
	}

	put("pipe-adaptive-grow", "0");
	put("pipe-adaptive-shrink", "0");
	put("pipe-adaptive-window-ms", old_win);
	put("pipe-adaptive-min-slots", old_min);
	put("pipe-adaptive-max-slots", old_max);
	put("pipe-adaptive", "0");
	printf("RESIZE_TEST_RESULT: %s\n", failures ? "FAIL" : "PASS");
	/* the cost table can still sit in the serial tty when init reboots */
	fflush(stdout);
	tcdrain(STDOUT_FILENO);
	return failures ? 1 : 0;
}
