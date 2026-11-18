// SPDX-License-Identifier: GPL-2.0
/*
 * pipe_smoke.c - functional tests for pipe resizing
 *
 * Checks that F_SETPIPE_SZ still behaves as before the adaptive-sizing work,
 * and, when the kernel is built with KCFLAGS=-DPIPE_ADAPT_SELFTEST, drives
 * pipe_resize_locked() directly through a test ioctl.
 *
 *   pipe_smoke                     run everything that this kernel supports
 *   pipe_smoke --require-selftest  fail if the test ioctl is missing
 *
 * Must run as root: the limit tests lower fs.pipe-user-pages-soft and switch
 * to unprivileged uids. Output is TAP-like ("ok N - name" / "not ok N - name").
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/wait.h>

#define PAGE 4096
#define PIPE_ADAPT_IOC_RESIZE _IO('P', 0x80)	/* must match fs/pipe.c */

static int test_no, failed;

static void result(int ok, const char *fmt, ...)
{
	va_list ap;

	printf("%s %d - ", ok ? "ok" : "not ok", ++test_no);
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
	fflush(stdout);
	if (!ok)
		failed++;
}

static int psize(int fd)
{
	return fcntl(fd, F_GETPIPE_SZ);
}

/* ioctl resize: returns 0 or -errno */
static int kresize(int fd, unsigned long slots)
{
	return ioctl(fd, PIPE_ADAPT_IOC_RESIZE, slots) ? -errno : 0;
}

static int have_selftest(void)
{
	int p[2], r;

	if (pipe(p))
		return 0;
	r = kresize(p[1], 16);
	close(p[0]);
	close(p[1]);
	return r == 0;
}

static void set_nonblock(int fd)
{
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
}

static int write_sysctl(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY), ok;

	if (fd < 0)
		return -1;
	ok = write(fd, val, strlen(val)) == (ssize_t)strlen(val);
	close(fd);
	return ok ? 0 : -1;
}

/* ---- deterministic data pattern -------------------------------------- */
static unsigned char pat(uint64_t off)
{
	return (unsigned char)((off * 31 + (off >> 12) * 7 + 5) & 0xff);
}

/* write n whole pages; returns pages written (stops at EAGAIN) */
static int wr_pages(int fd, int n, uint64_t *off)
{
	unsigned char buf[PAGE];
	int i, k;

	for (i = 0; i < n; i++) {
		for (k = 0; k < PAGE; k++)
			buf[k] = pat(*off + k);
		if (write(fd, buf, PAGE) != PAGE)
			break;
		*off += PAGE;
	}
	return i;
}

/* read n whole pages and verify them; returns pages that were correct */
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
			if (buf[k] != pat(*off + k))
				return i;
		*off += PAGE;
	}
	return i;
}

/* ---- 1. F_SETPIPE_SZ basics ------------------------------------------ */
static void test_fcntl_basic(void)
{
	int p[2];

	if (pipe(p)) {
		result(0, "pipe()");
		return;
	}
	result(psize(p[0]) == 16 * PAGE, "default capacity is 64 KiB (got %d)", psize(p[0]));
	result(fcntl(p[1], F_SETPIPE_SZ, 1 << 20) == 1 << 20 && psize(p[0]) == 1 << 20,
	       "F_SETPIPE_SZ grows to 1 MiB");
	result(fcntl(p[1], F_SETPIPE_SZ, 5000) == 8192, "F_SETPIPE_SZ rounds 5000 up to 8192");
	result(fcntl(p[1], F_SETPIPE_SZ, 1) == PAGE, "F_SETPIPE_SZ minimum is one page");
	close(p[0]);
	close(p[1]);
}

/* ---- 2. data survives grow and shrink, also when the ring has wrapped -- */
static void test_data_across_resize(int use_ioctl)
{
	const char *how = use_ioctl ? "ioctl" : "fcntl";
	uint64_t woff = 0, roff = 0;
	int p[2], ok = 1, r;

	if (pipe(p)) {
		result(0, "pipe()");
		return;
	}
	set_nonblock(p[0]);
	set_nonblock(p[1]);

	ok &= wr_pages(p[1], 12, &woff) == 12;
	ok &= rd_pages(p[0], 10, &roff) == 10;		/* curbuf = 10, 2 in use */
	ok &= wr_pages(p[1], 10, &woff) == 10;		/* 12 in use, wrapped */

	r = use_ioctl ? kresize(p[1], 64) : (fcntl(p[1], F_SETPIPE_SZ, 64 * PAGE) > 0 ? 0 : -errno);
	ok &= r == 0 && psize(p[0]) == 64 * PAGE;	/* grow with wrapped data */
	ok &= rd_pages(p[0], 5, &roff) == 5;		/* 7 in use */
	ok &= wr_pages(p[1], 40, &woff) == 40;		/* 47 in use */
	result(ok, "%s: grow keeps wrapped data intact", how);

	r = use_ioctl ? kresize(p[1], 32) : (fcntl(p[1], F_SETPIPE_SZ, 32 * PAGE) > 0 ? 0 : -errno);
	result(r == -EBUSY && psize(p[0]) == 64 * PAGE,
	       "%s: shrink below the occupancy fails with EBUSY and changes nothing (r=%d)", how, r);

	ok = rd_pages(p[0], 20, &roff) == 20;		/* 27 in use */
	r = use_ioctl ? kresize(p[1], 32) : (fcntl(p[1], F_SETPIPE_SZ, 32 * PAGE) > 0 ? 0 : -errno);
	ok &= r == 0 && psize(p[0]) == 32 * PAGE;
	ok &= wr_pages(p[1], 10, &woff) == 5;		/* only 5 free slots left */
	ok &= rd_pages(p[0], 32, &roff) == 32;
	ok &= woff == roff;
	result(ok, "%s: shrink keeps data intact and enforces the new capacity", how);
	close(p[0]);
	close(p[1]);
}

/* ---- 3. O_NONBLOCK writer sees the capacity ---------------------------- */
static void test_nonblock_capacity(void)
{
	uint64_t woff = 0;
	int p[2], n1, n2;

	if (pipe(p)) {
		result(0, "pipe()");
		return;
	}
	set_nonblock(p[1]);
	n1 = wr_pages(p[1], 100, &woff);
	fcntl(p[1], F_SETPIPE_SZ, 32 * PAGE);
	n2 = wr_pages(p[1], 100, &woff);
	result(n1 == 16 && errno == EAGAIN && n2 == 16,
	       "O_NONBLOCK: 16 pages fit, EAGAIN, 16 more fit after growing to 32 (%d, %d)", n1, n2);
	close(p[0]);
	close(p[1]);
}

/* ---- 4. per-user accounting and limits (unprivileged user) ------------- */
static int unpriv_fcntl_child(void)
{
	int a[2], b[2], c[2], d[2], e[2];

	if (setgid(1000) || setuid(1000))
		return 10;
	/* soft limit is 64 pages for this test */
	if (pipe(a))						/* total 16 */
		return 11;
	if (fcntl(a[1], F_SETPIPE_SZ, 2 << 20) != -1 || errno != EPERM)
		return 12;					/* above pipe-max-size */
	if (fcntl(a[1], F_SETPIPE_SZ, 32 * PAGE) != 32 * PAGE)	/* total 32 */
		return 13;
	if (pipe(b) || psize(b[0]) != 16 * PAGE)		/* total 48 */
		return 14;
	if (pipe(c) || psize(c[0]) != 16 * PAGE)		/* total 64, not over */
		return 15;
	if (pipe(d) || psize(d[0]) != 2 * PAGE)			/* over: falls back to 2 */
		return 16;					/* total 66 */
	if (fcntl(b[1], F_SETPIPE_SZ, 32 * PAGE) != -1 || errno != EPERM)
		return 17;					/* grow over the soft limit */
	if (fcntl(a[1], F_SETPIPE_SZ, 4 * PAGE) != 4 * PAGE)	/* total 38 */
		return 18;
	if (pipe(e) || psize(e[0]) != 16 * PAGE)		/* 54: shrink was accounted */
		return 19;
	return 0;
}

static int unpriv_ioctl_child(void)
{
	uint64_t off = 0, roff = 0;
	int a[2], b[2], c[2], d[2], e[2], f[2];

	if (setgid(1001) || setuid(1001))
		return 10;
	if (pipe(a))						/* total 16 */
		return 11;
	if (kresize(a[1], 32))					/* total 32 */
		return 12;
	if (pipe(b) || psize(b[0]) != 16 * PAGE)		/* total 48 */
		return 13;
	if (pipe(c) || psize(c[0]) != 16 * PAGE)		/* total 64 */
		return 14;
	if (pipe(d) || psize(d[0]) != 2 * PAGE)			/* grow was accounted: 66 */
		return 15;

	set_nonblock(a[0]);
	set_nonblock(a[1]);
	if (wr_pages(a[1], 32, &off) != 32)			/* a is full */
		return 16;
	if (kresize(a[1], 2) != -EBUSY || psize(a[0]) != 32 * PAGE)
		return 17;
	if (pipe(e) || psize(e[0]) != 2 * PAGE)			/* failed shrink left 66: 68 */
		return 18;
	if (rd_pages(a[0], 32, &roff) != 32)
		return 19;
	if (kresize(a[1], 2))					/* total 38 */
		return 20;
	if (pipe(f) || psize(f[0]) != 16 * PAGE)		/* 54: shrink was accounted */
		return 21;
	if (kresize(a[1], 3) != -EINVAL || kresize(a[1], 0) != -EINVAL)
		return 22;
	return 0;
}

static void test_unpriv(int (*child)(void), const char *name)
{
	int st = -1;
	pid_t pid;

	if (write_sysctl("/proc/sys/fs/pipe-user-pages-soft", "64")) {
		result(0, "%s: cannot set fs.pipe-user-pages-soft (not root?)", name);
		return;
	}
	pid = fork();
	if (pid == 0)
		_exit(child());
	waitpid(pid, &st, 0);
	write_sysctl("/proc/sys/fs/pipe-user-pages-soft", "16384");
	result(WIFEXITED(st) && WEXITSTATUS(st) == 0, "%s (child step %d)", name,
	       WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}

/* ---- 5. a writer sleeping on a full pipe is woken by a grow ------------ */
static void test_wake_on_grow(void)
{
	int p[2], st = 0, i, done = 0;
	pid_t pid;

	if (pipe(p)) {
		result(0, "pipe()");
		return;
	}
	pid = fork();
	if (pid == 0) {
		uint64_t off = 0;

		close(p[0]);
		_exit(wr_pages(p[1], 32, &off) == 32 ? 0 : 1);	/* blocks after 16 pages */
	}
	usleep(300 * 1000);
	if (kresize(p[1], 64)) {
		kill(pid, SIGKILL);
		waitpid(pid, &st, 0);
		result(0, "ioctl grow failed");
		return;
	}
	for (i = 0; i < 50 && !done; i++) {		/* nobody reads: wait up to 5 s */
		done = waitpid(pid, &st, WNOHANG) == pid;
		if (!done)
			usleep(100 * 1000);
	}
	if (!done) {
		kill(pid, SIGKILL);
		waitpid(pid, &st, 0);
	}
	result(done && WIFEXITED(st) && WEXITSTATUS(st) == 0,
	       "ioctl: growing a full pipe wakes the sleeping writer");
	close(p[0]);
	close(p[1]);
}

/* ---- 6. stress: several writers and readers while the size keeps changing */
struct rec {
	uint32_t magic, id, seq, sum;
	unsigned char pad[48];
};						/* 64 bytes: atomic (<= PIPE_BUF) */

static uint32_t rec_sum(const struct rec *r)
{
	return r->magic ^ (r->id * 2654435761u) ^ (r->seq * 40503u);
}

#define NWRITERS 3
#define NREADERS 2

static void test_stress(int use_ioctl, int nrec)
{
	static const int sizes[] = { 1, 2, 4, 16, 64, 256 };
	int p[2], res[2], i, st, ok = 1;
	pid_t resizer, pids[NWRITERS + NREADERS];
	long total = 0, n;

	if (pipe(p) || pipe(res)) {
		result(0, "pipe()");
		return;
	}
	for (i = 0; i < NWRITERS; i++) {
		pids[i] = fork();
		if (pids[i] == 0) {
			struct rec r = { .magic = 0x50495045, .id = i };

			close(p[0]);
			for (r.seq = 0; r.seq < (uint32_t)nrec; r.seq++) {
				r.sum = rec_sum(&r);
				if (write(p[1], &r, sizeof(r)) != sizeof(r))
					_exit(1);
			}
			_exit(0);
		}
	}
	for (i = 0; i < NREADERS; i++) {
		pids[NWRITERS + i] = fork();
		if (pids[NWRITERS + i] == 0) {
			struct rec buf[64];
			uint32_t next[NWRITERS] = { 0 };
			long cnt = 0;
			ssize_t k;
			int j;

			close(p[1]);
			while ((k = read(p[0], buf, sizeof(buf))) > 0) {
				if (k % sizeof(struct rec))
					_exit(2);		/* a record was torn */
				for (j = 0; j < (int)(k / sizeof(struct rec)); j++) {
					struct rec *r = &buf[j];

					if (r->magic != 0x50495045 || r->id >= NWRITERS ||
					    r->sum != rec_sum(r) || r->seq < next[r->id])
						_exit(3);	/* corrupted or reordered */
					next[r->id] = r->seq + 1;
					cnt++;
				}
			}
			if (write(res[1], &cnt, sizeof(cnt)) != sizeof(cnt))
				_exit(4);
			_exit(0);
		}
	}
	resizer = fork();
	if (resizer == 0) {
		unsigned int x = 12345;

		for (;;) {
			int s;

			x = x * 1103515245 + 12345;
			s = sizes[(x >> 16) % 6];
			if (use_ioctl)
				kresize(p[1], s);		/* -EBUSY is expected sometimes */
			else
				fcntl(p[1], F_SETPIPE_SZ, s * PAGE);
			usleep(200);
		}
	}
	close(p[1]);

	for (i = 0; i < NWRITERS; i++) {
		waitpid(pids[i], &st, 0);
		ok &= WIFEXITED(st) && WEXITSTATUS(st) == 0;
	}
	kill(resizer, SIGKILL);
	waitpid(resizer, &st, 0);
	close(p[0]);					/* readers hold their own copies */
	for (i = 0; i < NREADERS; i++) {
		waitpid(pids[NWRITERS + i], &st, 0);
		ok &= WIFEXITED(st) && WEXITSTATUS(st) == 0;
		if (read(res[0], &n, sizeof(n)) == sizeof(n))
			total += n;
	}
	result(ok && total == (long)NWRITERS * nrec,
	       "%s stress: %d writers, %d readers, resizing all the time (%ld of %ld records)",
	       use_ioctl ? "ioctl" : "fcntl", NWRITERS, NREADERS, total, (long)NWRITERS * nrec);
	close(res[0]);
	close(res[1]);
}

int main(int argc, char **argv)
{
	int require = argc > 1 && !strcmp(argv[1], "--require-selftest");
	int selftest = have_selftest();
	int nrec = getenv("PIPE_SMOKE_NREC") ? atoi(getenv("PIPE_SMOKE_NREC")) : 20000;

	signal(SIGPIPE, SIG_IGN);
	printf("# pipe_smoke: test ioctl %s\n", selftest ? "available" : "not available");

	test_fcntl_basic();
	test_data_across_resize(0);
	test_nonblock_capacity();
	test_unpriv(unpriv_fcntl_child, "fcntl: per-user accounting and limits");
	test_stress(0, nrec);

	if (selftest) {
		test_data_across_resize(1);
		test_unpriv(unpriv_ioctl_child, "ioctl: pipe_resize_locked() accounting, EBUSY, EINVAL");
		test_wake_on_grow();
		test_stress(1, nrec);
	} else if (require) {
		result(0, "test ioctl required but missing (build with KCFLAGS=-DPIPE_ADAPT_SELFTEST)");
	} else {
		printf("# SKIP pipe_resize_locked() tests: kernel built without PIPE_ADAPT_SELFTEST\n");
	}

	printf("# %d tests, %d failed\n", test_no, failed);
	return failed ? 1 : 0;
}
