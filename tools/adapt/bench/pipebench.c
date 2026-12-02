// SPDX-License-Identifier: GPL-2.0
/*
 * pipebench - [5] evaluation workloads for adaptive pipe sizing (#14).
 *
 *   pipebench flow     W1 stream, W2 slow reader, W3 writer burst,
 *                      W3-A / W3-D reader pauses, W3-E busy and idle phases
 *                      (one writer, one reader)
 *   pipebench pingpong W4 round-trip latency over two pipes
 *   pipebench many     W5 many pipes: one burst each, then a few stay active
 *   pipebench exec     W6 two real programs joined by a pipe made here
 *   pipebench gen      deterministic input files for W6
 *   pipebench selftest the phase numbers of a made-up W3-E run (host test)
 *
 * Each measured repetition prints one CSV row (see print_header()). The
 * reserved capacity comes from debugfs total_slots, minus its value before
 * the benchmark created its pipes, sampled every 10 ms. A kernel without the
 * counter (vanilla) has fixed pipe sizes, so F_GETPIPE_SZ of the pipes is
 * used instead and reserved_src says which one it was.
 *
 * The pipes are left alone unless --size is given, so the same binary
 * measures fixed 64 KiB (no option), fixed 1 MiB (--size 1048576, which also
 * opts the pipe out of adaptive sizing) and adaptive (no option, sysctl on).
 * Sysctls are set by the caller; this program only reads debugfs.
 *
 * Numbers taken without KVM are not performance results.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DBG "/sys/kernel/debug/pipe_adapt/"
#define PAGE 4096
#define SAMPLE_NS 10000000LL		/* 10 ms */
/* many: bytes per write, and what the reader takes from a pipe per turn */
#define MANY_BLOCK 65536
#define MAX_PHASES 8			/* flow: busy + idle pairs */
#define BACK_SLOTS 16			/* "shrunk back": the default size */
#define TL_EVENTS 256			/* size changes kept in a row */
#define PH_CHANGES 24			/* ... and per idle phase */

struct opts {
	const char *config, *label, *variant, *pin, *prefix;
	long size;			/* F_SETPIPE_SZ bytes, 0 = untouched */
	int warmup, reps, header;
	long long bytes;		/* flow: total, exec: input size */
	long block;			/* flow: write size */
	long rbuf;			/* flow, many: read size */
	long wwork_us, rwork_us;	/* CPU work per 4 KiB written / read */
	long long burst_bytes;		/* flow: pause after this many bytes */
	long wpause_ms;
	long rrun_ms, rpause_ms;	/* flow: reader runs, then pauses */
	int phases;			/* flow: timed, busy + idle pairs */
	long busy_ms, idle_ms;
	long idle_wwork_us;		/* writer work in the idle phases */
	long msg;			/* pingpong: message bytes */
	long count;			/* pingpong: round trips */
	int pipes, active;		/* many */
	int group;			/* many: pipes bursting together */
	long active_ms;
};

struct shared {
	volatile int go;
	long long t_start, t_end;	/* ns */
	long long wtime;		/* ns spent inside write() */
	long long bytes;		/* bytes that reached the reader */
	long long wbytes;		/* timed flow: bytes written */
	long long ph_t[2 * MAX_PHASES + 1];	/* phase starts, then the end */
	long long ph_bytes[2 * MAX_PHASES];	/* written in each phase */
	volatile long long t_mid;	/* many: end of the burst phase */
	long long bytes_mid;
};

struct counters {
	long long grow, shrink, ebusy, denied, decide, resize_ns;
};

struct result {
	double mbps, rtt_p50, rtt_p99, res_avg, res_peak, res_end;
	double elapsed_ms, wtime_ms;
	long long bytes;
	struct counters c;
	const char *src;
	/*
	 * Timed flow. The lists hold one value per phase, joined by ';': #22
	 * judges every idle phase by itself, an average over the three hides
	 * which one did not shrink back.
	 */
	double idle_avg, idle_back_mean;
	int idle_miss;
	const char *busy_mbps, *idle_start, *idle_back, *idle_end;
	const char *idle_slot_s, *idle_changes, *idle_fw, *timeline;
};

struct sample {
	long long t;
	int slots;
	long long fw;		/* debugfs signal/full_waits, -1 if not read */
};

static struct shared *sh;
static int have_total;			/* debugfs total_slots is readable */
static int cpu_w = -1, cpu_r = -1, cpu_me = -1;
static struct sample *tl;		/* timed flow: size every 10 ms */
static long tl_n, tl_cap;
static int tl_full;			/* a sample did not fit */
static int adaptive_on;			/* fs.pipe-adaptive is 1 */

static long long now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void spin_ns(long long ns)
{
	long long end = now_ns() + ns;

	while (now_ns() < end)
		;
}

static void sleep_ns(long long ns)
{
	struct timespec ts = { ns / 1000000000LL, ns % 1000000000LL };

	nanosleep(&ts, NULL);
}

static void die(const char *what)
{
	fprintf(stderr, "pipebench: %s: %s\n", what, strerror(errno));
	exit(1);
}

/* -1 when the file is missing, as on a vanilla kernel */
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

/* the signal totals only move while adaptive sizing is switched on */
static int sysctl_on(const char *path)
{
	char c = '0';
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		return 0;
	if (read(fd, &c, 1) != 1)
		c = '0';
	close(fd);
	return c == '1';
}

static void read_counters(struct counters *c)
{
	c->grow = counter("grow_count");
	c->shrink = counter("shrink_count");
	c->ebusy = counter("ebusy_count");
	c->denied = counter("denied_count");
	c->decide = counter("decide_count");
	c->resize_ns = counter("resize_ns_total");
}

static long long diff(long long after, long long before)
{
	return after < 0 || before < 0 ? 0 : after - before;
}

static void pin(int cpu)
{
	cpu_set_t set;

	if (cpu < 0)
		return;
	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	if (sched_setaffinity(0, sizeof(set), &set))
		die("sched_setaffinity");
}

/* writer on CPU 0, reader on CPU 0 or 1, the sampling parent on the last */
static void choose_cpus(const char *mode)
{
	long n = sysconf(_SC_NPROCESSORS_ONLN);

	if (!strcmp(mode, "none"))
		return;
	if (strcmp(mode, "same") && strcmp(mode, "diff")) {
		fprintf(stderr, "pipebench: --pin same|diff|none\n");
		exit(2);
	}
	if (n < 3) {
		fprintf(stderr, "pipebench: --pin %s needs 3 CPUs\n", mode);
		exit(2);
	}
	cpu_w = 0;
	cpu_r = strcmp(mode, "same") ? 1 : 0;
	cpu_me = n - 1;
}

static void new_pipe(int p[2], long size)
{
	if (pipe(p))
		die("pipe");
	if (size > 0 && fcntl(p[1], F_SETPIPE_SZ, size) < 0)
		die("F_SETPIPE_SZ");
}

/* capacity of the benchmark's pipes right now, in slots */
static double reserved_now(long long base, int (*p)[2], int n)
{
	double slots = 0;
	int i;

	if (have_total)
		return counter("total_slots") - base;
	for (i = 0; i < n; i++)
		slots += fcntl(p[i][0], F_GETPIPE_SZ) / PAGE;
	return slots;
}

/*
 * Sample the reserved capacity every 10 ms until all @nkids children have
 * exited. SIGCHLD is blocked by main() and ends the wait early.
 */
static int sample_children(long long base, int (*p)[2], int n, pid_t *kids,
			   int nkids, struct result *r)
{
	struct timespec tick = { 0, SAMPLE_NS };
	double sum = 0, peak = 0, v;
	long samples = 0;
	int left = nkids, status, ok = 1, i;
	sigset_t chld;

	sigemptyset(&chld);
	sigaddset(&chld, SIGCHLD);
	while (left) {
		/* a wide vanilla run has fixed sizes: do not poll 1000 pipes */
		if (have_total || !samples) {
			v = reserved_now(base, p, n);
			sum += v;
			samples++;
			if (v > peak)
				peak = v;
		}
		/*
		 * The size the pipe really has, not what a resize was asked
		 * for: a shrink can be held back or stop half way (#22).
		 */
		if (tl && tl_n < tl_cap) {
			tl[tl_n].t = now_ns();
			tl[tl_n].slots = fcntl(p[0][0], F_GETPIPE_SZ) / PAGE;
			/* system-wide, but this pipe is the only busy one */
			tl[tl_n++].fw = adaptive_on ?
				counter("signal/full_waits") : -1;
		} else if (tl) {
			tl_full = 1;	/* the phase numbers would be wrong */
		}
		sigtimedwait(&chld, NULL, &tick);
		for (i = 0; i < nkids; i++) {
			if (kids[i] <= 0 ||
			    waitpid(kids[i], &status, WNOHANG) != kids[i])
				continue;
			if (!WIFEXITED(status) || WEXITSTATUS(status))
				ok = 0;
			kids[i] = 0;
			left--;
		}
	}
	/* the parent still holds the read ends: capacity left behind */
	r->res_end = reserved_now(base, p, n);
	r->res_avg = samples ? sum / samples : r->res_end;
	r->res_peak = peak > r->res_end ? peak : r->res_end;
	return ok;
}

/* ---- flow: one writer, one reader (W1, W2, W3, W3-A, W3-D) ----------- */

/* @work_us of CPU work per 4 KiB, then the write; returns ns inside write() */
static long long write_block(int fd, const char *buf, long len, long work_us)
{
	long long t0;
	long off;
	ssize_t n;

	if (work_us)
		spin_ns(work_us * 1000LL * len / PAGE);
	t0 = now_ns();
	for (off = 0; off < len; off += n) {
		n = write(fd, buf + off, len - off);
		if (n <= 0)
			_exit(1);
	}
	return now_ns() - t0;
}

/*
 * Timed flow (W3-E, the shape of pipesim E): @phases times a busy phase of
 * @busy_ms and an idle phase of @idle_ms. Only the writer's work per block
 * changes. The idle phase keeps a slow flow going: a lazily shrinking kernel
 * looks at a pipe only when I/O arrives, so with no I/O at all nothing would
 * shrink whatever the policy (that case is W5's).
 */
static void flow_writer_timed(int fd, const char *buf, const struct opts *o)
{
	long long end, wtime = 0, total = 0, bytes;
	int k, idle;

	for (k = 0; k < 2 * o->phases; k++) {
		idle = k & 1;
		sh->ph_t[k] = now_ns();
		end = sh->ph_t[k] +
			(idle ? o->idle_ms : o->busy_ms) * 1000000LL;
		for (bytes = 0; now_ns() < end; bytes += o->block)
			wtime += write_block(fd, buf, o->block, idle ?
					     o->idle_wwork_us : o->wwork_us);
		sh->ph_bytes[k] = bytes;
		total += bytes;
	}
	sh->ph_t[k] = now_ns();
	sh->wtime = wtime;
	sh->wbytes = total;
	_exit(0);
}

static void flow_writer(int fd, const struct opts *o)
{
	char *buf = malloc(o->block);
	long long left = o->bytes, burst = 0, wtime = 0;
	long len;

	if (!buf)
		_exit(1);
	memset(buf, 'x', o->block);
	pin(cpu_w);
	while (!sh->go)
		sched_yield();
	sh->t_start = now_ns();
	if (o->phases)
		flow_writer_timed(fd, buf, o);
	while (left > 0) {
		len = left < o->block ? left : o->block;
		wtime += write_block(fd, buf, len, o->wwork_us);
		left -= len;
		burst += len;
		if (o->burst_bytes && burst >= o->burst_bytes && left > 0) {
			sleep_ns(o->wpause_ms * 1000000LL);
			burst = 0;
		}
	}
	sh->wtime = wtime;
	_exit(0);
}

/*
 * The read size matters on 5.4: pipe_read() keeps going while a writer is
 * waiting, so a reader with a buffer as large as the burst takes the whole
 * burst in one call and the pipe size stops mattering. 64 KiB is what cat,
 * BusyBox and most programs use.
 */
static void flow_reader(int fd, const struct opts *o)
{
	char *buf = malloc(o->rbuf);
	long long got = 0, cycle;
	ssize_t n;

	if (!buf)
		_exit(1);
	pin(cpu_r);
	while (!sh->go)
		sched_yield();
	cycle = now_ns();
	for (;;) {
		if (o->rrun_ms && now_ns() - cycle >= o->rrun_ms * 1000000LL) {
			sleep_ns(o->rpause_ms * 1000000LL);
			cycle = now_ns();
		}
		n = read(fd, buf, o->rbuf);
		if (n <= 0)
			break;
		got += n;
		if (o->rwork_us)
			spin_ns(o->rwork_us * 1000LL * n / PAGE);
	}
	sh->t_end = now_ns();
	sh->bytes = got;
	_exit(n < 0);
}

/* one "time:what" entry of the timeline column, ms since the start */
static void tl_event(char *buf, size_t len, int *n, long long t, int slots,
		     char mark)
{
	size_t used = strlen(buf);
	long long ms = (t - sh->t_start) / 1000000;

	if (*n == TL_EVENTS)
		snprintf(buf + used, len - used, ";...");
	if ((*n)++ >= TL_EVENTS)
		return;
	if (ms < 0)
		ms = 0;
	if (mark)
		snprintf(buf + used, len - used, "%s%lld:%c", used ? ";" : "",
			 ms, mark);
	else
		snprintf(buf + used, len - used, "%s%lld:%d", used ? ";" : "",
			 ms, slots);
}

/* append to a ';' or '|' separated list */
static void put(char *buf, size_t len, char sep, const char *fmt, ...)
{
	size_t used = strlen(buf);
	va_list ap;

	if (used && used + 1 < len)
		buf[used++] = sep;
	va_start(ap, fmt);
	vsnprintf(buf + used, len - used, fmt, ap);
	va_end(ap);
}

/*
 * The phases of a timed flow, from the 10 ms samples of the pipe's size.
 *
 * Per idle phase (#22): the size at its start, the time until the pipe was
 * back at BACK_SLOTS ("-" if it never was, 0 if it started there), the size
 * at its end, the integral of the size in slot-seconds, every size change
 * as "ms since the phase began:slots", and the writers that had to wait for
 * room (0 expected: the idle flow must not fill the pipe). Per busy phase:
 * the throughput, to see what a shrunk pipe costs when the load comes back.
 *
 * idle_back_mean and idle_miss follow pipesim E for comparison with it: the
 * mean over the phases, a phase that never gets back counted with its whole
 * length.
 */
static void phase_stats(const struct opts *o, struct result *r)
{
	static char text[TL_EVENTS * 16 + 64], busy[160], start[96], back[128];
	static char end[96], slot_s[160], fw[128];
	static char changes[MAX_PHASES * (PH_CHANGES * 14 + 8)];
	char one[PH_CHANGES * 14 + 8];
	double area_all = 0, idle_s = 0, back_all = 0, area;
	long long t0, t1, lo, hi, f0, f1, back_ms;
	long i;
	int j, k = 0, s0, s1, events = 0, last = -1, n;

	text[0] = busy[0] = start[0] = back[0] = end[0] = slot_s[0] = 0;
	fw[0] = changes[0] = 0;
	for (i = 0; i < tl_n; i++) {
		for (; k <= 2 * o->phases && sh->ph_t[k] <= tl[i].t; k++)
			tl_event(text, sizeof(text), &events, sh->ph_t[k], 0,
				 k == 2 * o->phases ? 'E' : k & 1 ? 'I' : 'B');
		if (tl[i].slots != last)
			tl_event(text, sizeof(text), &events, tl[i].t,
				 tl[i].slots, 0);
		last = tl[i].slots;
	}
	for (; k <= 2 * o->phases; k++)
		tl_event(text, sizeof(text), &events, sh->ph_t[k], 0,
			 k == 2 * o->phases ? 'E' : k & 1 ? 'I' : 'B');

	for (j = 0; j < o->phases; j++) {
		t0 = sh->ph_t[2 * j];
		t1 = sh->ph_t[2 * j + 1];
		put(busy, sizeof(busy), ';', "%.2f", t1 > t0 ?
		    sh->ph_bytes[2 * j] / 1048576.0 / ((t1 - t0) / 1e9) : 0);

		t0 = t1;
		t1 = sh->ph_t[2 * j + 2];
		idle_s += (t1 - t0) / 1e9;
		s0 = s1 = tl_n ? tl[0].slots : 0;
		f0 = f1 = tl_n ? tl[0].fw : -1;
		area = 0;
		back_ms = -1;
		one[0] = 0;
		n = 0;
		for (i = 0; i < tl_n; i++) {
			if (tl[i].t <= t0) {
				s0 = tl[i].slots;
				f0 = tl[i].fw;
			}
			if (tl[i].t <= t1) {
				s1 = tl[i].slots;
				f1 = tl[i].fw;
			}
			/* sample i holds until sample i + 1 */
			lo = tl[i].t > t0 ? tl[i].t : t0;
			hi = t1;
			if (i + 1 < tl_n && tl[i + 1].t < t1)
				hi = tl[i + 1].t;
			if (hi > lo)
				area += tl[i].slots * ((hi - lo) / 1e9);
		}
		last = s0;
		if (s0 <= BACK_SLOTS)
			back_ms = 0;
		for (i = 0; i < tl_n; i++) {
			if (tl[i].t <= t0 || tl[i].t > t1)
				continue;
			if (back_ms < 0 && tl[i].slots <= BACK_SLOTS)
				back_ms = (tl[i].t - t0) / 1000000;
			if (tl[i].slots == last)
				continue;
			last = tl[i].slots;
			if (n++ < PH_CHANGES)
				put(one, sizeof(one), '|', "%lld:%d",
				    (tl[i].t - t0) / 1000000, last);
			else if (n == PH_CHANGES + 1)
				put(one, sizeof(one), '|', "...");
		}
		put(start, sizeof(start), ';', "%d", s0);
		put(end, sizeof(end), ';', "%d", s1);
		put(slot_s, sizeof(slot_s), ';', "%.1f", area);
		put(changes, sizeof(changes), ';', "%s", n ? one : "-");
		if (back_ms < 0) {
			put(back, sizeof(back), ';', "-");
			back_all += (t1 - t0) / 1e6;
			r->idle_miss++;
		} else {
			put(back, sizeof(back), ';', "%lld", back_ms);
			back_all += back_ms;
		}
		if (f0 < 0 || f1 < 0)
			put(fw, sizeof(fw), ';', "-");
		else
			put(fw, sizeof(fw), ';', "%lld", f1 - f0);
		area_all += area;
	}
	r->timeline = text;
	r->busy_mbps = busy;
	r->idle_start = start;
	r->idle_back = back;
	r->idle_end = end;
	r->idle_slot_s = slot_s;
	r->idle_changes = changes;
	r->idle_fw = fw;
	r->idle_avg = idle_s > 0 ? area_all / idle_s : 0;
	r->idle_back_mean = back_all / o->phases;
}

/* what the busy phases moved together; the idle flow is no throughput */
static void flow_busy_mbps(const struct opts *o, struct result *r)
{
	long long bytes = 0, ns = 0;
	int j;

	for (j = 0; j < o->phases; j++) {
		bytes += sh->ph_bytes[2 * j];
		ns += sh->ph_t[2 * j + 1] - sh->ph_t[2 * j];
	}
	r->mbps = ns > 0 ? bytes / 1048576.0 / (ns / 1e9) : 0;
}

static int run_flow(const struct opts *o, struct result *r)
{
	long long base = have_total ? counter("total_slots") : 0;
	pid_t kids[2];
	int p[1][2], ok;

	new_pipe(p[0], o->size);
	memset(sh, 0, sizeof(*sh));
	if (o->phases && !tl) {
		/* twice the expected samples: the wait can return early */
		tl_cap = 2L * o->phases * (o->busy_ms + o->idle_ms) /
			 (SAMPLE_NS / 1000000) + 1024;
		tl = malloc(tl_cap * sizeof(*tl));
		if (!tl)
			die("malloc");
	}
	tl_n = 0;
	tl_full = 0;
	kids[0] = fork();
	if (!kids[0]) {
		close(p[0][0]);
		flow_writer(p[0][1], o);
	}
	kids[1] = fork();
	if (!kids[1]) {
		close(p[0][1]);
		flow_reader(p[0][0], o);
	}
	if (kids[0] < 0 || kids[1] < 0)
		die("fork");
	close(p[0][1]);
	sh->go = 1;
	ok = sample_children(base, p, 1, kids, 2, r);
	close(p[0][0]);
	r->bytes = sh->bytes;
	r->elapsed_ms = (sh->t_end - sh->t_start) / 1e6;
	r->wtime_ms = sh->wtime / 1e6;
	r->mbps = r->elapsed_ms > 0 ?
		r->bytes / 1048576.0 / (r->elapsed_ms / 1e3) : 0;
	if (!o->phases)
		return ok && sh->bytes == o->bytes;
	if (tl_full) {
		fprintf(stderr, "pipebench: more than %ld size samples\n",
			tl_cap);
		return 0;
	}
	flow_busy_mbps(o, r);
	phase_stats(o, r);
	return ok && sh->bytes == sh->wbytes;
}

/* ---- pingpong: W4 ---------------------------------------------------- */

static int cmp_ll(const void *a, const void *b)
{
	long long x = *(const long long *)a, y = *(const long long *)b;

	return (x > y) - (x < y);
}

static int xfer(int fd, char *buf, long len, int wr)
{
	long off;
	ssize_t n;

	for (off = 0; off < len; off += n) {
		n = wr ? write(fd, buf + off, len - off) :
			 read(fd, buf + off, len - off);
		if (n <= 0)
			return 0;
	}
	return 1;
}

static int run_pingpong(const struct opts *o, struct result *r)
{
	long long base = have_total ? counter("total_slots") : 0;
	long long *rtt = malloc(sizeof(*rtt) * o->count), t0, start;
	char *buf = malloc(o->msg);
	double sum = 0, v, peak = 0;
	long i, samples = 0;
	int p[2][2], status;
	pid_t kid;

	if (!rtt || !buf)
		die("malloc");
	memset(buf, 'p', o->msg);
	new_pipe(p[0], o->size);	/* parent -> child */
	new_pipe(p[1], o->size);	/* child -> parent */
	kid = fork();
	if (kid < 0)
		die("fork");
	if (!kid) {
		close(p[0][1]);
		close(p[1][0]);
		pin(cpu_r);
		while (xfer(p[0][0], buf, o->msg, 0))
			if (!xfer(p[1][1], buf, o->msg, 1))
				_exit(1);
		_exit(0);
	}
	close(p[1][1]);
	pin(cpu_w);
	start = now_ns();
	for (i = 0; i < o->count; i++) {
		if (!(i & 4095)) {	/* off the clock: about every 4096th */
			v = reserved_now(base, p, 2);
			sum += v;
			samples++;
			if (v > peak)
				peak = v;
		}
		t0 = now_ns();
		if (!xfer(p[0][1], buf, o->msg, 1) ||
		    !xfer(p[1][0], buf, o->msg, 0))
			break;
		rtt[i] = now_ns() - t0;
	}
	r->elapsed_ms = (now_ns() - start) / 1e6;
	r->res_end = reserved_now(base, p, 2);
	r->res_avg = samples ? sum / samples : r->res_end;
	r->res_peak = peak > r->res_end ? peak : r->res_end;
	close(p[0][1]);
	close(p[0][0]);
	close(p[1][0]);
	pin(cpu_me);
	if (waitpid(kid, &status, 0) != kid || i != o->count)
		return 0;
	qsort(rtt, o->count, sizeof(*rtt), cmp_ll);
	r->rtt_p50 = rtt[o->count / 2] / 1e3;
	r->rtt_p99 = rtt[o->count - 1 - o->count / 100] / 1e3;
	r->bytes = 2LL * o->msg * o->count;
	r->mbps = r->bytes / 1048576.0 / (r->elapsed_ms / 1e3);
	free(rtt);
	free(buf);
	return WIFEXITED(status) && !WEXITSTATUS(status);
}

/* ---- many: W5 -------------------------------------------------------- */

/*
 * Phase 1: every pipe carries one burst. @group pipes burst together, one
 * block to each in turn, so that a pipe's burst lasts @group times longer
 * than its own data needs and spans several decision windows; one pipe after
 * the other would be over in about a millisecond each, before any window
 * ends. Phase 2: the first @active pipes keep streaming for @active_ms while
 * the others stay open and idle. A lazily shrinking kernel never gets to
 * shrink the idle ones, which is what reserved_end_slots shows.
 */
static void many_writer(int (*p)[2], const struct opts *o)
{
	static char buf[MANY_BLOCK];
	const long max = MANY_BLOCK;
	long long left, end;
	long len;
	int i, g, last;

	memset(buf, 'm', sizeof(buf));
	pin(cpu_w);
	while (!sh->go)
		sched_yield();
	sh->t_start = now_ns();
	for (g = 0; g < o->pipes; g += o->group) {
		last = g + o->group < o->pipes ? g + o->group : o->pipes;
		for (left = o->burst_bytes; left > 0; left -= len) {
			len = left < max ? left : max;
			for (i = g; i < last; i++)
				if (!xfer(p[i][1], buf, len, 1))
					_exit(1);
		}
	}
	/*
	 * A large pipe takes its whole burst without blocking, so the writer
	 * can be here long before the reader. Start the active phase when the
	 * reader has finished the bursts, so that it lasts @active_ms and is
	 * measured from t_mid in every configuration.
	 */
	while (!sh->t_mid)
		sleep_ns(100000);
	end = now_ns() + o->active_ms * 1000000LL;
	while (o->active && now_ns() < end)
		for (i = 0; i < o->active; i++)
			if (!xfer(p[i][1], buf, sizeof(buf), 1))
				_exit(1);
	_exit(0);		/* closes every write end */
}

/* Read @len bytes in read-size pieces, with the per-4-KiB work. */
static int many_read(int fd, char *buf, long len, const struct opts *o)
{
	long want;
	ssize_t n;

	for (; len > 0; len -= n) {
		want = len < o->rbuf ? len : o->rbuf;
		n = read(fd, buf, want);
		if (n <= 0)
			return 0;
		if (o->rwork_us)
			spin_ns(o->rwork_us * 1000LL * n / PAGE);
	}
	return 1;
}

static void many_reader(int (*p)[2], const struct opts *o)
{
	char *buf = malloc(o->rbuf);
	const long max = MANY_BLOCK;	/* one block of the writer */
	long long left, got = 0;
	long len;
	int i, g, last, open_pipes;
	ssize_t n;

	if (!buf)
		_exit(1);
	pin(cpu_r);
	while (!sh->go)
		sched_yield();
	for (g = 0; g < o->pipes; g += o->group) {
		last = g + o->group < o->pipes ? g + o->group : o->pipes;
		for (left = o->burst_bytes; left > 0; left -= len) {
			len = left < max ? left : max;
			for (i = g; i < last; i++)
				if (!many_read(p[i][0], buf, len, o))
					_exit(1);
		}
	}
	sh->bytes_mid = (long long)o->pipes * o->burst_bytes;
	sh->t_mid = now_ns();		/* releases the writer */
	for (open_pipes = o->active; open_pipes > 0;) {
		open_pipes = 0;
		for (i = 0; i < o->active; i++) {
			n = read(p[i][0], buf, o->rbuf);
			if (n < 0)
				_exit(1);
			got += n;
			open_pipes += n > 0;
		}
	}
	sh->t_end = now_ns();
	sh->bytes = got;
	_exit(0);
}

static int run_many(const struct opts *o, struct result *r)
{
	long long base = have_total ? counter("total_slots") : 0;
	int (*p)[2] = malloc(sizeof(*p) * o->pipes);
	pid_t kids[2];
	int i, ok;

	if (!p)
		die("malloc");
	for (i = 0; i < o->pipes; i++)
		new_pipe(p[i], o->size);
	memset(sh, 0, sizeof(*sh));
	kids[0] = fork();
	if (!kids[0]) {
		for (i = 0; i < o->pipes; i++)
			close(p[i][0]);
		many_writer(p, o);
	}
	kids[1] = fork();
	if (!kids[1]) {
		for (i = 0; i < o->pipes; i++)
			close(p[i][1]);
		many_reader(p, o);
	}
	if (kids[0] < 0 || kids[1] < 0)
		die("fork");
	for (i = 0; i < o->pipes; i++)
		close(p[i][1]);
	sh->go = 1;
	ok = sample_children(base, p, o->pipes, kids, 2, r);
	for (i = 0; i < o->pipes; i++)
		close(p[i][0]);
	free(p);
	/* throughput of the active phase; the burst phase when there is none */
	r->elapsed_ms = (sh->t_end - sh->t_start) / 1e6;
	if (o->active && sh->t_end > sh->t_mid) {
		r->bytes = sh->bytes;
		r->mbps = sh->bytes / 1048576.0 /
			((sh->t_end - sh->t_mid) / 1e9);
	} else {
		r->bytes = sh->bytes_mid;
		r->mbps = sh->bytes_mid / 1048576.0 /
			((sh->t_mid - sh->t_start) / 1e9);
	}
	return ok;
}

/* ---- exec: W6 -------------------------------------------------------- */

static pid_t spawn(char **argv, int in, int out, int cpu, int other)
{
	pid_t kid = fork();

	if (kid)
		return kid;
	close(other);
	if (in >= 0)
		dup2(in, 0);
	if (out < 0)
		out = open("/dev/null", O_WRONLY);
	dup2(out, 1);
	pin(cpu);
	execv(argv[0], argv);
	fprintf(stderr, "pipebench: %s: %s\n", argv[0], strerror(errno));
	_exit(127);
}

static int run_exec(const struct opts *o, char **left, char **right,
		    struct result *r)
{
	long long base = have_total ? counter("total_slots") : 0, t0;
	pid_t kids[2];
	int p[1][2], ok;

	new_pipe(p[0], o->size);
	t0 = now_ns();
	kids[0] = spawn(left, -1, p[0][1], cpu_w, p[0][0]);
	kids[1] = spawn(right, p[0][0], -1, cpu_r, p[0][1]);
	if (kids[0] < 0 || kids[1] < 0)
		die("fork");
	close(p[0][1]);
	ok = sample_children(base, p, 1, kids, 2, r);
	r->elapsed_ms = (now_ns() - t0) / 1e6;
	close(p[0][0]);
	r->bytes = o->bytes;
	r->mbps = o->bytes / 1048576.0 / (r->elapsed_ms / 1e3);
	return ok;
}

/* ---- gen: inputs for W6 ---------------------------------------------- */

static uint64_t rng = 0x9e3779b97f4a7c15ULL;

static uint64_t next(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return rng;
}

/* Lines of words: sortable, and compressible about as well as plain text. */
static int gen_text(const char *path, long long bytes)
{
	static const char * const word[] = {
		"pipe", "buffer", "reader", "writer", "window", "grow",
		"shrink", "slot", "page", "kernel", "signal", "policy",
		"budget", "resize", "adaptive", "capacity",
	};
	FILE *f = fopen(path, "w");
	long long done = 0;
	int n;

	if (!f)
		return 1;
	while (done < bytes) {
		n = fprintf(f, "%08llx", (unsigned long long)(next() >> 32));
		for (uint64_t v = next(), k = 3 + v % 6; k; k--, v >>= 4)
			n += fprintf(f, " %s", word[v & 15]);
		n += fprintf(f, "\n");
		done += n;
	}
	return fclose(f) != 0;
}

/* A directory of 1 MiB text files for tar. */
static int gen_tree(const char *dir, long long bytes)
{
	char path[512];
	long long i, files = (bytes + 1048575) >> 20;

	if (mkdir(dir, 0755) && errno != EEXIST)
		return 1;
	for (i = 0; i < files; i++) {
		snprintf(path, sizeof(path), "%s/f%05lld.txt", dir, i);
		if (gen_text(path, 1 << 20))
			return 1;
	}
	return 0;
}

/* ---- driver ---------------------------------------------------------- */

static void print_header(const char *prefix)
{
	printf("%sconfig,workload,variant,pin,rep,throughput_MBps,rtt_p50_us,"
	       "rtt_p99_us,reserved_avg_slots,reserved_peak_slots,grow,shrink,"
	       "ebusy,denied,decide,resize_ns,elapsed_ms,bytes,"
	       "reserved_end_slots,reserved_src,write_ms,busy_MBps,"
	       "idle_avg_slots,idle_back_mean_ms,idle_back_miss,"
	       "idle_start_slots,idle_back_ms,idle_end_slots,idle_slot_s,"
	       "idle_changes,idle_full_waits,timeline\n", prefix);
}

static const char *str(const char *s)
{
	return s ? s : "";
}

static void print_row(const struct opts *o, int rep, const struct result *r)
{
	printf("%s%s,%s,%s,%s,%d,%.2f,%.2f,%.2f,%.1f,%.0f,%lld,%lld,%lld,"
	       "%lld,%lld,%lld,%.1f,%lld,%.0f,%s,%.1f,%s,%.1f,%.0f,%d,%s,%s,%s,"
	       "%s,%s,%s,%s\n",
	       o->prefix, o->config, o->label, o->variant, o->pin, rep,
	       r->mbps, r->rtt_p50, r->rtt_p99, r->res_avg, r->res_peak,
	       r->c.grow, r->c.shrink, r->c.ebusy, r->c.denied, r->c.decide,
	       r->c.resize_ns, r->elapsed_ms, r->bytes, r->res_end, r->src,
	       r->wtime_ms, str(r->busy_mbps), r->idle_avg, r->idle_back_mean,
	       r->idle_miss, str(r->idle_start), str(r->idle_back),
	       str(r->idle_end), str(r->idle_slot_s), str(r->idle_changes),
	       str(r->idle_fw), str(r->timeline));
	fflush(stdout);
}

/*
 * phase_stats() on a made-up run, for tools/adapt/tests/test_bench_tools.py:
 * three idle phases of 15 s that start at 256 slots; the pipe is back at 16
 * slots after 4.01 s and 8.02 s and never in the third, which ends at 64.
 */
static int phase_selftest(void)
{
	static struct shared mem;
	static const struct { long long ms; int slots; long long fw; } in[] = {
		{ 0, 16, 0 }, { 1000, 256, 40 }, { 11200, 128, 40 },
		{ 12400, 64, 40 }, { 14010, 16, 40 }, { 26000, 256, 80 },
		{ 37000, 128, 80 }, { 43020, 16, 80 }, { 51000, 256, 120 },
		{ 62000, 128, 122 }, { 70000, 64, 122 }, { 75000, 64, 122 },
	};
	static const long long ph_ms[] = { 0, 10000, 25000, 35000, 50000,
					   60000, 75000 };
	static const long long mib[] = { 370, 30, 360, 30, 350, 30 };
	const long long t0 = 5000000000LL;
	struct opts o = { .config = "selftest", .label = "W3", .variant = "E",
			  .pin = "none", .prefix = "", .phases = 3 };
	struct result r;
	unsigned int i;

	memset(&r, 0, sizeof(r));
	r.src = "selftest";
	sh = &mem;
	sh->t_start = t0;
	tl_n = sizeof(in) / sizeof(in[0]);
	tl = calloc(tl_n, sizeof(*tl));
	if (!tl)
		die("calloc");
	for (i = 0; i < tl_n; i++) {
		tl[i].t = t0 + in[i].ms * 1000000;
		tl[i].slots = in[i].slots;
		tl[i].fw = in[i].fw;
	}
	for (i = 0; i < 7; i++)
		sh->ph_t[i] = t0 + ph_ms[i] * 1000000;
	for (i = 0; i < 6; i++)
		sh->ph_bytes[i] = mib[i] << 20;
	flow_busy_mbps(&o, &r);
	phase_stats(&o, &r);
	print_header("");
	print_row(&o, 1, &r);
	return 0;
}

static long long size_arg(const char *s)
{
	char *end;
	long long v = strtoll(s, &end, 10);

	if (*end == 'k' || *end == 'K')
		v <<= 10;
	else if (*end == 'm' || *end == 'M')
		v <<= 20;
	else if (*end == 'g' || *end == 'G')
		v <<= 30;
	return v;
}

static void usage(void)
{
	fprintf(stderr,
		"usage: pipebench flow|pingpong|many|exec [options] [-- left.. -- right..]\n"
		"       pipebench gen text|tree PATH BYTES\n"
		"  labels: --config S --label S --variant S --prefix S --header\n"
		"  common: --size BYTES --pin same|diff|none --warmup N --reps N\n"
		"  flow:   --bytes N --block N --rbuf N --wwork-us N --rwork-us N\n"
		"          --burst-bytes N --wpause-ms N --rrun-ms N --rpause-ms N\n"
		"          timed: --phases N --busy-ms N --idle-ms N --idle-wwork-us N\n"
		"  pingpong: --msg N --count N\n"
		"  many:   --pipes N --group N --burst-bytes N --rbuf N\n"
		"          --active N --active-ms N --rwork-us N\n"
		"  exec:   --bytes N -- /abs/left args -- /abs/right args\n"
		"  sizes take k, m or g\n");
	exit(2);
}

enum {
	O_CONFIG = 256, O_LABEL, O_VARIANT, O_PREFIX, O_HEADER, O_SIZE, O_PIN,
	O_WARMUP, O_REPS, O_BYTES, O_BLOCK, O_WWORK, O_RWORK, O_BURST,
	O_WPAUSE, O_RRUN, O_RPAUSE, O_MSG, O_COUNT, O_PIPES, O_ACTIVE,
	O_ACTIVE_MS, O_RBUF, O_GROUP, O_PHASES, O_BUSY_MS, O_IDLE_MS,
	O_IDLE_WWORK,
};

static const struct option longopts[] = {
	{ "config", 1, 0, O_CONFIG }, { "label", 1, 0, O_LABEL },
	{ "variant", 1, 0, O_VARIANT }, { "prefix", 1, 0, O_PREFIX },
	{ "header", 0, 0, O_HEADER }, { "size", 1, 0, O_SIZE },
	{ "pin", 1, 0, O_PIN }, { "warmup", 1, 0, O_WARMUP },
	{ "reps", 1, 0, O_REPS }, { "bytes", 1, 0, O_BYTES },
	{ "block", 1, 0, O_BLOCK }, { "wwork-us", 1, 0, O_WWORK },
	{ "rwork-us", 1, 0, O_RWORK }, { "burst-bytes", 1, 0, O_BURST },
	{ "wpause-ms", 1, 0, O_WPAUSE }, { "rrun-ms", 1, 0, O_RRUN },
	{ "rpause-ms", 1, 0, O_RPAUSE }, { "msg", 1, 0, O_MSG },
	{ "count", 1, 0, O_COUNT }, { "pipes", 1, 0, O_PIPES },
	{ "active", 1, 0, O_ACTIVE }, { "active-ms", 1, 0, O_ACTIVE_MS },
	{ "rbuf", 1, 0, O_RBUF }, { "group", 1, 0, O_GROUP },
	{ "phases", 1, 0, O_PHASES }, { "busy-ms", 1, 0, O_BUSY_MS },
	{ "idle-ms", 1, 0, O_IDLE_MS },
	{ "idle-wwork-us", 1, 0, O_IDLE_WWORK },
	{ 0, 0, 0, 0 },
};

int main(int argc, char **argv)
{
	struct opts o = {
		.config = "-", .label = "-", .variant = "-", .pin = "none",
		.prefix = "", .warmup = 2, .reps = 10, .bytes = 1LL << 30,
		.block = 65536, .rbuf = 65536, .msg = 1, .count = 200000,
		.pipes = 1000, .group = 250, .active = 4, .active_ms = 3000,
	};
	struct rlimit files;
	struct counters before, after;
	struct result r;
	char **left = NULL, **right = NULL;
	const char *mode;
	sigset_t chld;
	int opt, rep, ok, i, failed = 0;

	if (argc < 2)
		usage();
	mode = argv[1];
	if (!strcmp(mode, "selftest"))
		return phase_selftest();
	if (!strcmp(mode, "gen")) {
		if (argc != 5)
			usage();
		if (!strcmp(argv[2], "text"))
			return gen_text(argv[3], size_arg(argv[4]));
		if (!strcmp(argv[2], "tree"))
			return gen_tree(argv[3], size_arg(argv[4]));
		usage();
	}
	while ((opt = getopt_long(argc - 1, argv + 1, "", longopts, NULL)) !=
	       -1) {
		switch (opt) {
		case O_CONFIG: o.config = optarg; break;
		case O_LABEL: o.label = optarg; break;
		case O_VARIANT: o.variant = optarg; break;
		case O_PREFIX: o.prefix = optarg; break;
		case O_HEADER: o.header = 1; break;
		case O_SIZE: o.size = size_arg(optarg); break;
		case O_PIN: o.pin = optarg; break;
		case O_WARMUP: o.warmup = atoi(optarg); break;
		case O_REPS: o.reps = atoi(optarg); break;
		case O_BYTES: o.bytes = size_arg(optarg); break;
		case O_BLOCK: o.block = size_arg(optarg); break;
		case O_WWORK: o.wwork_us = atol(optarg); break;
		case O_RWORK: o.rwork_us = atol(optarg); break;
		case O_BURST: o.burst_bytes = size_arg(optarg); break;
		case O_WPAUSE: o.wpause_ms = atol(optarg); break;
		case O_RRUN: o.rrun_ms = atol(optarg); break;
		case O_RPAUSE: o.rpause_ms = atol(optarg); break;
		case O_MSG: o.msg = size_arg(optarg); break;
		case O_COUNT: o.count = atol(optarg); break;
		case O_PIPES: o.pipes = atoi(optarg); break;
		case O_ACTIVE: o.active = atoi(optarg); break;
		case O_ACTIVE_MS: o.active_ms = atol(optarg); break;
		case O_RBUF: o.rbuf = size_arg(optarg); break;
		case O_GROUP: o.group = atoi(optarg); break;
		case O_PHASES: o.phases = atoi(optarg); break;
		case O_BUSY_MS: o.busy_ms = atol(optarg); break;
		case O_IDLE_MS: o.idle_ms = atol(optarg); break;
		case O_IDLE_WWORK: o.idle_wwork_us = atol(optarg); break;
		default: usage();
		}
	}
	if (!strcmp(mode, "exec")) {
		/* getopt stopped at the first "--"; the second splits the two */
		left = argv + 1 + optind;
		for (i = 1 + optind; i < argc; i++) {
			if (!strcmp(argv[i], "--")) {
				argv[i] = NULL;
				right = argv + i + 1;
				break;
			}
		}
		if (!right || !*left || !*right)
			usage();
	} else if (strcmp(mode, "flow") && strcmp(mode, "pingpong") &&
		   strcmp(mode, "many")) {
		usage();
	}
	if (o.block < 1 || o.rbuf < 1 || o.msg < 1 || o.count < 100 ||
	    o.pipes < 1 || o.group < 1 || o.active < 0 ||
	    o.active > o.pipes || o.reps < 1 || o.warmup < 0)
		usage();
	if (o.phases && (strcmp(mode, "flow") || o.phases < 0 ||
			 o.phases > MAX_PHASES || o.busy_ms < 1 ||
			 o.idle_ms < 1 || o.burst_bytes))
		usage();
	if (!strcmp(mode, "many") && !o.burst_bytes)
		o.burst_bytes = 512 << 10;

	files.rlim_cur = files.rlim_max = 4L * o.pipes + 256;
	setrlimit(RLIMIT_NOFILE, &files);
	sigemptyset(&chld);
	sigaddset(&chld, SIGCHLD);
	sigprocmask(SIG_BLOCK, &chld, NULL);
	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED)
		die("mmap");
	have_total = counter("total_slots") >= 0;
	adaptive_on = sysctl_on("/proc/sys/fs/pipe-adaptive");
	choose_cpus(o.pin);
	pin(cpu_me);
	if (o.header)
		print_header(o.prefix);

	for (rep = 1 - o.warmup; rep <= o.reps; rep++) {
		memset(&r, 0, sizeof(r));
		r.src = have_total ? "total_slots" : "getpipe_sz";
		read_counters(&before);
		if (!strcmp(mode, "flow"))
			ok = run_flow(&o, &r);
		else if (!strcmp(mode, "pingpong"))
			ok = run_pingpong(&o, &r);
		else if (!strcmp(mode, "many"))
			ok = run_many(&o, &r);
		else
			ok = run_exec(&o, left, right, &r);
		read_counters(&after);
		r.c.grow = diff(after.grow, before.grow);
		r.c.shrink = diff(after.shrink, before.shrink);
		r.c.ebusy = diff(after.ebusy, before.ebusy);
		r.c.denied = diff(after.denied, before.denied);
		r.c.decide = diff(after.decide, before.decide);
		r.c.resize_ns = diff(after.resize_ns, before.resize_ns);
		if (!ok) {
			fprintf(stderr, "pipebench: %s %s %s rep %d failed\n",
				o.config, o.label, o.variant, rep);
			failed = 1;
			continue;
		}
		if (rep >= 1)
			print_row(&o, rep, &r);
	}
	return failed;
}
