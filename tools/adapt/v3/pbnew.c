// SPDX-License-Identifier: GPL-2.0
/*
 * pbnew: v3 workloads W7-W12 and a small-message check for adaptive pipes.
 *
 * Output: one "V3ROW key=value ..." line per run and "V3TL key=value ..."
 * timeline lines. Every key is measured here or read from the kernel; a
 * value that could not be read is printed as -1 (e.g. a debugfs counter
 * that only the v3 kernel has).
 *
 *   pbnew w7  [--dur S] [--period-ms P] [--msg B]
 *   pbnew w8  --case unused|stop64|stopgrown|lowfreq|blkreader|blkwriter|data
 *   pbnew w9  [--idle N] [--low N] [--busy N] [--dur S] [--low-ms P]
 *             [--headroom SLOTS] [--budget 0|1]
 *   pbnew w10 [--idle-s S] [--burst-s S]
 *   pbnew w11 --mode hl|hh|ll|lh [--dur S]
 *   pbnew w12 --mode churn|uid|resize [--dur S]
 *   pbnew small [--msg B] [--dur S]
 * Common: --label NAME --rep N
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PG 4096
#define CHUNK 65536
#define PERIOD (1048576 + 3 * PG)	/* not a power of two: catches reorder */

static const char *label = "none";
static int rep;
static unsigned char *pat;

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static void sleep_ms(long ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

	while (nanosleep(&ts, &ts) && errno == EINTR)
		;
}

static void die(const char *what)
{
	printf("V3ERR label=%s what=%s errno=%d\n", label, what, errno);
	fflush(stdout);
	exit(1);
}

static void pin(int cpu)
{
	cpu_set_t s;
	int n = sysconf(_SC_NPROCESSORS_ONLN);

	if (cpu < 0 || n <= 0)
		return;
	CPU_ZERO(&s);
	CPU_SET(cpu % n, &s);
	sched_setaffinity(0, sizeof(s), &s);
}

static long long dbg(const char *name)
{
	char p[256];
	long long v = -1;
	FILE *f;

	snprintf(p, sizeof(p), "/sys/kernel/debug/pipe_adapt/%s", name);
	f = fopen(p, "r");
	if (!f)
		return -1;
	if (fscanf(f, "%lld", &v) != 1)
		v = -1;
	fclose(f);
	return v;
}

static long long sysctl_get(const char *name)
{
	char p[256];
	long long v = -1;
	FILE *f;

	snprintf(p, sizeof(p), "/proc/sys/fs/%s", name);
	f = fopen(p, "r");
	if (!f)
		return -1;
	if (fscanf(f, "%lld", &v) != 1)
		v = -1;
	fclose(f);
	return v;
}

static int sysctl_set(const char *name, long long v)
{
	char p[256];
	FILE *f;

	snprintf(p, sizeof(p), "/proc/sys/fs/%s", name);
	f = fopen(p, "w");
	if (!f)
		return -1;
	fprintf(f, "%lld\n", v);
	return fclose(f);
}

static int psize(int fd)	/* slots */
{
	int r = fcntl(fd, F_GETPIPE_SZ);

	return r < 0 ? -1 : r / PG;
}

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return x < y ? -1 : x > y;
}

static double pct(uint64_t *v, size_t n, double q)	/* in us */
{
	size_t i;

	if (!n)
		return -1;
	qsort(v, n, sizeof(*v), cmp_u64);
	i = (size_t)(q * (n - 1));
	return v[i] / 1000.0;
}

static void counters(char *buf, size_t len)
{
	snprintf(buf, len,
		 "grow=%lld shrink=%lld denied_budget=%lld idle_reclaim=%lld "
		 "idle_reclaim_slots=%lld grow_retry_ok=%lld reactivate=%lld "
		 "uid_bufs=%lld total_slots=%lld idle_scan=%lld idle_scan_ns=%lld",
		 dbg("grow_count"), dbg("shrink_count"), dbg("denied_budget"),
		 dbg("idle_reclaim_count"), dbg("idle_reclaim_slots"),
		 dbg("grow_retry_ok"), dbg("reactivate_count"),
		 dbg("uid_pipe_bufs"), dbg("total_slots"),
		 dbg("idle_scan_count"), dbg("idle_scan_ns"));
}

static void make_pipe(int fd[2])
{
	if (pipe(fd))
		die("pipe");
}

/* ---- streaming pair with integrity check ---------------------------- */

struct stream {
	int rfd, wfd;
	int wcpu, rcpu;
	atomic_int stop;
	atomic_ullong bytes;	/* read and verified */
	atomic_ullong bad;
	size_t wchunk, rchunk;
	long r_sleep_us;	/* reader pause per read (slow consumer) */
	long w_sleep_us;	/* writer pause per write (slow producer) */
	uint64_t *wlat;		/* per write latency, optional */
	size_t wlat_n, wlat_cap;
	pthread_t wt, rt;
};

static void *stream_writer(void *a)
{
	struct stream *s = a;
	uint64_t pos = 0;

	pin(s->wcpu);
	while (!atomic_load_explicit(&s->stop, memory_order_relaxed)) {
		uint64_t t0 = s->wlat ? now_ns() : 0;
		ssize_t n = write(s->wfd, pat + pos % PERIOD, s->wchunk);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (s->wlat && s->wlat_n < s->wlat_cap)
			s->wlat[s->wlat_n++] = now_ns() - t0;
		pos += n;
		if (s->w_sleep_us)
			usleep(s->w_sleep_us);
	}
	close(s->wfd);
	return NULL;
}

static void *stream_reader(void *a)
{
	struct stream *s = a;
	unsigned char *buf = malloc(s->rchunk);
	uint64_t pos = 0;

	pin(s->rcpu);
	for (;;) {
		ssize_t n = read(s->rfd, buf, s->rchunk);

		if (n <= 0) {
			if (n < 0 && errno == EINTR)
				continue;
			break;
		}
		if (memcmp(buf, pat + pos % PERIOD, n))
			atomic_fetch_add(&s->bad, 1);
		pos += n;
		atomic_store_explicit(&s->bytes, pos, memory_order_relaxed);
		if (s->r_sleep_us)
			usleep(s->r_sleep_us);
	}
	free(buf);
	return NULL;
}

static void stream_init(struct stream *s, int wcpu, int rcpu)
{
	int fd[2];

	memset(s, 0, sizeof(*s));
	make_pipe(fd);
	s->rfd = fd[0];
	s->wfd = fd[1];
	s->wcpu = wcpu;
	s->rcpu = rcpu;
	s->wchunk = s->rchunk = CHUNK;
}

static void stream_start(struct stream *s)
{
	pthread_create(&s->rt, NULL, stream_reader, s);
	pthread_create(&s->wt, NULL, stream_writer, s);
}

static void stream_stop(struct stream *s)
{
	atomic_store(&s->stop, 1);
	pthread_join(s->wt, NULL);	/* writer closes wfd: reader sees EOF */
	pthread_join(s->rt, NULL);
	close(s->rfd);
}

static void row_head(const char *w)
{
	printf("V3ROW w=%s label=%s rep=%d min=%lld max=%lld idle_ms=%lld "
	       "adaptive=%lld grow_c=%lld shrink_c=%lld ", w, label, rep,
	       sysctl_get("pipe-adaptive-min-slots"),
	       sysctl_get("pipe-adaptive-max-slots"),
	       sysctl_get("pipe-adaptive-idle-ms"),
	       sysctl_get("pipe-adaptive"), sysctl_get("pipe-adaptive-grow"),
	       sysctl_get("pipe-adaptive-shrink"));
}

/* ---- W9: UID budget redistribution ---------------------------------- */

static int g_idle = 500, g_low = 500, g_busy = 2, g_dur = 15, g_low_ms = 50;
static int g_headroom = 64, g_budget = 1;
static int *low_r, *low_w;
static atomic_int low_stop;
static uint64_t *low_lat;
static size_t low_lat_n, low_lat_cap;

static void *low_loop(void *a)
{
	char b[64];
	(void)a;

	memset(b, 'l', sizeof(b));
	while (!atomic_load(&low_stop)) {
		uint64_t t = now_ns();
		int i;

		for (i = 0; i < g_low; i++) {
			uint64_t t0 = now_ns();

			if (write(low_w[i], b, sizeof(b)) != sizeof(b) ||
			    read(low_r[i], b, sizeof(b)) != sizeof(b))
				die("low io");
			if (low_lat_n < low_lat_cap)
				low_lat[low_lat_n++] = now_ns() - t0;
		}
		t = (now_ns() - t) / 1000000;
		if ((long)t < g_low_ms)
			sleep_ms(g_low_ms - t);
	}
	return NULL;
}

static int run_w9(void)
{
	int (*idle)[2] = calloc(g_idle + 1, sizeof(*idle));
	struct stream *bs = calloc(g_busy, sizeof(*bs));
	long long soft0 = sysctl_get("pipe-user-pages-soft");
	long long total = 0, uid0;
	pthread_t lt;
	uint64_t t0, last_bytes = 0, bytes_half = 0, t_last = 0, t_half = 0,
		 t_first = 0, t_end;
	long long late_max = 0;
	int i, ncpu = sysconf(_SC_NPROCESSORS_ONLN);
	int ticks = g_dur * 10, k;
	double tput_all, tput_half, tput_first;
	uint64_t first_bytes = 0;
	char c[512];
	long long bad = 0;
	long long busy_max = 0, busy_sum_end = 0;
	long long reached_ms = -1;

	low_r = calloc(g_low + 1, sizeof(int));
	low_w = calloc(g_low + 1, sizeof(int));
	low_lat_cap = 4000000;
	low_lat = malloc(low_lat_cap * sizeof(uint64_t));
	for (i = 0; i < g_idle; i++) {
		make_pipe(idle[i]);
		total += psize(idle[i][1]);
	}
	for (i = 0; i < g_low; i++) {
		int fd[2];

		make_pipe(fd);
		low_r[i] = fd[0];
		low_w[i] = fd[1];
		total += psize(fd[1]);
	}
	for (i = 0; i < g_busy; i++) {
		stream_init(&bs[i], (2 * i) % ncpu, (2 * i + 1) % ncpu);
		total += psize(bs[i].wfd);
	}
	uid0 = dbg("uid_pipe_bufs");
	if (g_budget)
		sysctl_set("pipe-user-pages-soft", total + g_headroom);
	counters(c, sizeof(c));
	printf("V3TL w=W9 label=%s rep=%d t_ms=0 phase=start our_slots=%lld "
	       "soft=%lld %s\n", label, rep, total,
	       sysctl_get("pipe-user-pages-soft"), c);
	atomic_store(&low_stop, 0);
	low_lat_n = 0;
	pthread_create(&lt, NULL, low_loop, NULL);
	for (i = 0; i < g_busy; i++)
		stream_start(&bs[i]);
	t0 = now_ns();
	for (k = 1; k <= ticks; k++) {
		long long si = 0, sl = 0, sb = 0;
		uint64_t b = 0;

		uint64_t tn;

		while (now_ns() < t0 + (uint64_t)k * 100000000ull)
			sleep_ms(5);
		for (i = 0; i < g_busy; i++)
			b += atomic_load(&bs[i].bytes);
		tn = now_ns();
		if ((long long)((tn - t0) / 1000000) - k * 100 > late_max)
			late_max = (tn - t0) / 1000000 - k * 100;
		for (i = 0; i < g_idle; i++)
			si += psize(idle[i][1]);
		for (i = 0; i < g_low; i++)
			sl += psize(low_w[i]);
		for (i = 0; i < g_busy; i++)
			sb += psize(bs[i].wfd);
		if (sb > busy_max)
			busy_max = sb;
		if (reached_ms < 0 && sb >= 256LL * g_busy)
			reached_ms = (tn - t0) / 1000000;
		counters(c, sizeof(c));
		printf("V3TL w=W9 label=%s rep=%d t_ms=%d t_real_ms=%lld "
		       "busy_mbps=%.1f idle_slots=%lld low_slots=%lld "
		       "busy_slots=%lld %s\n", label, rep, k * 100,
		       (long long)((tn - t0) / 1000000),
		       (b - last_bytes) * 1e3 / (double)(tn - (t_last ? t_last : t0)),
		       si, sl, sb, c);
		last_bytes = b;
		t_last = tn;
		if (k == ticks / 2) {
			bytes_half = b;
			t_half = tn;
		}
		if (k == 20) {
			first_bytes = b;
			t_first = tn;
		}
		busy_sum_end = sb;
	}
	atomic_store(&low_stop, 1);
	pthread_join(lt, NULL);
	for (i = 0; i < g_busy; i++) {
		stream_stop(&bs[i]);
		bad += atomic_load(&bs[i].bad);
	}
	t_end = t_last;
	/* bytes per us = MB/s; use measured time, not the nominal tick time */
	tput_all = last_bytes * 1e3 / (double)(t_end - t0);
	tput_half = t_half ? (last_bytes - bytes_half) * 1e3 /
			     (double)(t_end - t_half) : -1;
	tput_first = t_first ? first_bytes * 1e3 / (double)(t_first - t0) : -1;
	{
		long long si = 0, sl = 0;

		for (i = 0; i < g_idle; i++)
			si += psize(idle[i][1]);
		for (i = 0; i < g_low; i++)
			sl += psize(low_w[i]);
		counters(c, sizeof(c));
		row_head("W9");
		printf("idle=%d low=%d busy=%d dur=%d budget=%d soft=%lld "
		       "our_slots0=%lld uid_bufs0=%lld busy_mbps=%.1f "
		       "busy_mbps_2nd_half=%.1f busy_mbps_first2s=%.1f "
		       "busy_slots_end=%lld busy_slots_max=%lld "
		       "busy_reach_max_ms=%lld idle_slots_end=%lld "
		       "low_slots_end=%lld low_lat_p50_us=%.1f "
		       "low_lat_p99_us=%.1f elapsed_ms=%lld tick_late_max_ms=%lld "
		       "integrity=%s %s\n",
		       g_idle, g_low, g_busy, g_dur, g_budget,
		       sysctl_get("pipe-user-pages-soft"), total, uid0,
		       tput_all, tput_half, tput_first, busy_sum_end, busy_max,
		       reached_ms, si, sl, pct(low_lat, low_lat_n, 0.5),
		       pct(low_lat, low_lat_n, 0.99),
		       (long long)((t_end - t0) / 1000000), late_max,
		       bad ? "FAIL" : "ok", c);
	}
	for (i = 0; i < g_idle; i++) {
		close(idle[i][0]);
		close(idle[i][1]);
	}
	for (i = 0; i < g_low; i++) {
		close(low_r[i]);
		close(low_w[i]);
	}
	sysctl_set("pipe-user-pages-soft", soft0);
	return bad ? 1 : 0;
}

/* ---- W7: shrink below 64 KiB under low load ------------------------- */

struct w7ctx {
	int r, w, period_ms, msg;
	atomic_int stop;
	uint64_t *lat;
	size_t n, cap;
	unsigned long long msgs;
};

static void *w7_reader(void *a)
{
	struct w7ctx *x = a;
	unsigned char buf[4096];

	for (;;) {
		uint64_t ts;
		ssize_t n = read(x->r, buf, x->msg);

		if (n <= 0)
			break;
		if (n >= 8) {
			memcpy(&ts, buf, 8);
			if (x->n < x->cap)
				x->lat[x->n++] = now_ns() - ts;
		}
		x->msgs++;
	}
	return NULL;
}

static int run_w7(int dur, int period_ms, int msg)
{
	struct w7ctx x = { 0 };
	pthread_t rt;
	int fd[2], k, ticks = dur * 10, sz0;
	long long t_32 = -1, t_16 = -1, t_8 = -1, t_min = -1, minv;
	uint64_t t0;
	unsigned char buf[4096] = { 0 };
	char c[512];

	if (msg < 8 || msg > 4096)
		msg = 256;
	minv = sysctl_get("pipe-adaptive-min-slots");
	make_pipe(fd);
	x.r = fd[0];
	x.w = fd[1];
	x.msg = msg;
	x.cap = 1000000;
	x.lat = malloc(x.cap * 8);
	sz0 = psize(fd[1]);
	pthread_create(&rt, NULL, w7_reader, &x);
	t0 = now_ns();
	for (k = 1; k <= ticks; k++) {
		uint64_t end = t0 + (uint64_t)k * 100000000ull;
		int s;

		while (now_ns() < end) {
			uint64_t ts = now_ns();

			memcpy(buf, &ts, 8);
			if (write(fd[1], buf, msg) != msg)
				die("w7 write");
			sleep_ms(period_ms);
		}
		s = psize(fd[1]);
		if (t_32 < 0 && s <= 8)
			t_32 = k * 100;
		if (t_16 < 0 && s <= 4)
			t_16 = k * 100;
		if (t_8 < 0 && s <= 2)
			t_8 = k * 100;
		if (t_min < 0 && minv > 0 && s <= minv)
			t_min = k * 100;
		if (k % 5 == 0)
			printf("V3TL w=W7 label=%s rep=%d t_ms=%d slots=%d\n",
			       label, rep, k * 100, s);
	}
	close(fd[1]);
	pthread_join(rt, NULL);
	counters(c, sizeof(c));
	row_head("W7");
	printf("dur=%d period_ms=%d msg=%d slots0=%d slots_end=%d "
	       "t_le32k_ms=%lld t_le16k_ms=%lld t_le8k_ms=%lld t_min_ms=%lld "
	       "msgs=%llu msg_per_s=%.1f lat_p50_us=%.1f lat_p99_us=%.1f "
	       "lat_max_us=%.1f %s\n", dur, period_ms, msg, sz0,
	       psize(fd[0]), t_32, t_16, t_8, t_min, x.msgs,
	       x.msgs / (double)dur, pct(x.lat, x.n, 0.5),
	       pct(x.lat, x.n, 0.99), pct(x.lat, x.n, 1.0), c);
	close(fd[0]);
	return 0;
}

/* ---- W8: idle pipe reclaim ------------------------------------------ */

struct blk {
	int fd;
	int mode;	/* 0 reader, 1 writer */
	pthread_t t;
};

static void *blk_fn(void *a)
{
	struct blk *b = a;
	static unsigned char buf[CHUNK];

	if (b->mode == 0) {
		while (read(b->fd, buf, sizeof(buf)) > 0)
			;
	} else {
		while (write(b->fd, buf, sizeof(buf)) > 0)
			;
	}
	return NULL;
}

static int run_w8(const char *cs, int dur)
{
	int fd[2], s0, k, ticks = dur * 10, first = -1, last_change = -1;
	int prev, s, sz_at[6] = { -1, -1, -1, -1, -1, -1 };
	int marks[6] = { 5, 10, 20, 30, 50, 80 };
	struct blk b = { 0 };
	int data_pages = 3, verify = -1;
	uint64_t t0;
	char c[512];

	make_pipe(fd);
	if (!strcmp(cs, "stop64") || !strcmp(cs, "data") ||
	    !strcmp(cs, "lowfreq")) {
		unsigned char buf[PG];

		memset(buf, 'x', sizeof(buf));
		if (write(fd[1], buf, 100) != 100 || read(fd[0], buf, 100) != 100)
			die("w8 init");
	}
	if (!strcmp(cs, "stopgrown")) {
		struct stream st;
		int i;

		/* stream 1.5 s through a dedicated pair, then reuse its pipe */
		stream_init(&st, 0, 1);
		stream_start(&st);
		sleep_ms(1500);
		atomic_store(&st.stop, 1);
		/* keep the pipe: stop writer without closing it */
		pthread_join(st.wt, NULL);
		pthread_join(st.rt, NULL);
		close(fd[0]);
		close(fd[1]);
		/* writer closed wfd; reopen is impossible, so use a new pair
		 * grown by the same stream instead: the writer thread closed
		 * st.wfd, the size is still readable on st.rfd */
		fd[0] = st.rfd;
		fd[1] = -1;
		(void)i;
	}
	if (!strcmp(cs, "data")) {
		int i;

		for (i = 0; i < data_pages; i++)
			if (write(fd[1], pat + i * PG, PG) != PG)
				die("w8 data");
	}
	if (!strcmp(cs, "blkreader")) {
		b.fd = fd[0];
		b.mode = 0;
		pthread_create(&b.t, NULL, blk_fn, &b);
	}
	if (!strcmp(cs, "blkwriter")) {
		b.fd = fd[1];
		b.mode = 1;
		pthread_create(&b.t, NULL, blk_fn, &b);
	}
	s0 = psize(fd[0]);
	prev = s0;
	t0 = now_ns();
	for (k = 1; k <= ticks; k++) {
		int m;

		while (now_ns() < t0 + (uint64_t)k * 100000000ull)
			sleep_ms(5);
		if (!strcmp(cs, "lowfreq") && k % 20 == 0) {
			unsigned char x = 1;

			if (write(fd[1], &x, 1) != 1 || read(fd[0], &x, 1) != 1)
				die("w8 lowfreq");
		}
		s = psize(fd[0]);
		if (s != prev) {
			if (first < 0)
				first = k * 100;
			last_change = k * 100;
			printf("V3TL w=W8 label=%s rep=%d case=%s t_ms=%d slots=%d\n",
			       label, rep, cs, k * 100, s);
		}
		prev = s;
		for (m = 0; m < 6; m++)
			if (k == marks[m])
				sz_at[m] = s;
	}
	if (!strcmp(cs, "data")) {
		unsigned char buf[PG];
		int i;

		verify = 1;
		for (i = 0; i < data_pages; i++)
			if (read(fd[0], buf, PG) != PG ||
			    memcmp(buf, pat + i * PG, PG))
				verify = 0;
	}
	counters(c, sizeof(c));
	row_head("W8");
	printf("case=%s dur=%d slots0=%d slots_end=%d t_first_change_ms=%d "
	       "t_last_change_ms=%d s_0.5s=%d s_1s=%d s_2s=%d s_3s=%d s_5s=%d "
	       "s_8s=%d data_ok=%d %s\n", cs, dur, s0, prev, first,
	       last_change, sz_at[0], sz_at[1], sz_at[2], sz_at[3], sz_at[4],
	       sz_at[5], verify, c);
	fflush(stdout);
	/* blocked threads: closing the other end wakes them */
	if (!strcmp(cs, "blkreader")) {
		close(fd[1]);
		pthread_join(b.t, NULL);
		close(fd[0]);
	} else if (!strcmp(cs, "blkwriter")) {
		close(fd[0]);
		signal(SIGPIPE, SIG_IGN);
		pthread_join(b.t, NULL);
		close(fd[1]);
	} else {
		close(fd[0]);
		if (fd[1] >= 0)
			close(fd[1]);
	}
	return verify == 0;
}

/* ---- W10: reactivation after shrink --------------------------------- */

static int run_w10(int idle_s, int burst_s)
{
	struct stream st;
	int k, ticks = burst_s * 50, s_before, s;
	long long t16 = -1, t64 = -1, t256 = -1, maxs = 0;
	uint64_t t0, last = 0, b100 = 0, b500 = 0, b1000 = 0, tn = 0,
		 tl = 0, t100 = 0, t500 = 0, t1000 = 0;
	unsigned char x[100];
	char c[512];
	double p50, p99, pmax;
	long long bad;

	stream_init(&st, 0, 1);
	memset(x, 1, sizeof(x));
	/* low phase: a few small messages, then silence */
	for (k = 0; k < 10; k++) {
		if (write(st.wfd, x, sizeof(x)) != sizeof(x) ||
		    read(st.rfd, x, sizeof(x)) != sizeof(x))
			die("w10 low");
		sleep_ms(50);
	}
	sleep_ms(idle_s * 1000);
	s_before = psize(st.wfd);
	st.wlat_cap = 2000000;
	st.wlat = malloc(st.wlat_cap * 8);
	stream_start(&st);
	t0 = now_ns();
	for (k = 1; k <= ticks; k++) {
		uint64_t b;

		while (now_ns() < t0 + (uint64_t)k * 20000000ull)
			sleep_ms(1);
		b = atomic_load(&st.bytes);
		tn = now_ns();
		s = psize(st.rfd);
		if (s > maxs)
			maxs = s;
		if (t16 < 0 && s >= 16)
			t16 = (tn - t0) / 1000000;
		if (t64 < 0 && s >= 64)
			t64 = (tn - t0) / 1000000;
		if (t256 < 0 && s >= 256)
			t256 = (tn - t0) / 1000000;
		if (k == 5) {
			b100 = b;
			t100 = tn;
		}
		if (k == 25) {
			b500 = b;
			t500 = tn;
		}
		if (k == 50) {
			b1000 = b;
			t1000 = tn;
		}
		if (k <= 100 || k % 10 == 0)
			printf("V3TL w=W10 label=%s rep=%d t_ms=%d "
			       "t_real_ms=%lld slots=%d mbps=%.1f\n", label,
			       rep, k * 20, (long long)((tn - t0) / 1000000), s,
			       (b - last) * 1e3 / (double)(tn - (tl ? tl : t0)));
		last = b;
		tl = tn;
	}
	stream_stop(&st);
	bad = atomic_load(&st.bad);
	p50 = pct(st.wlat, st.wlat_n, 0.5);
	p99 = pct(st.wlat, st.wlat_n, 0.99);
	pmax = pct(st.wlat, st.wlat_n, 1.0);
	counters(c, sizeof(c));
	row_head("W10");
	printf("idle_s=%d burst_s=%d slots_before=%d slots_max=%lld "
	       "t_ge16_ms=%lld t_ge64_ms=%lld t_ge256_ms=%lld "
	       "mbps_first100ms=%.1f mbps_first500ms=%.1f mbps_first1s=%.1f "
	       "mbps_all=%.1f wlat_p50_us=%.1f wlat_p99_us=%.1f "
	       "wlat_max_us=%.1f integrity=%s %s\n", idle_s, burst_s,
	       s_before, maxs, t16, t64, t256,
	       t100 ? b100 * 1e3 / (double)(t100 - t0) : -1,
	       t500 ? b500 * 1e3 / (double)(t500 - t0) : -1,
	       t1000 ? b1000 * 1e3 / (double)(t1000 - t0) : -1,
	       last * 1e3 / (double)(tn - t0), p50, p99, pmax,
	       bad ? "FAIL" : "ok", c);
	return bad != 0;
}

/* ---- W11: occupancy vs utilisation ---------------------------------- */

static int run_w11(const char *mode, int dur)
{
	struct stream st;
	long long sum = 0, n = 0, maxs = 0, mins = 1 << 30, s;
	uint64_t t0;
	int k;
	char c[512];
	long long g0 = dbg("grow_count"), h0 = dbg("shrink_count"), bad;
	uint64_t bend, tend;

	stream_init(&st, 0, 1);
	if (!strcmp(mode, "hl")) {		/* high tput, low occupancy */
		st.wchunk = 512;
		st.rchunk = CHUNK;
	} else if (!strcmp(mode, "hh")) {	/* high tput, high occupancy */
		st.r_sleep_us = 0;
		st.wchunk = CHUNK;
		st.rchunk = 4096;
	} else if (!strcmp(mode, "ll")) {	/* low tput, low occupancy */
		st.wchunk = 256;
		st.w_sleep_us = 20000;
	} else {				/* low tput, high occupancy */
		st.wchunk = CHUNK;
		st.rchunk = 4096;
		st.r_sleep_us = 20000;
	}
	stream_start(&st);
	t0 = now_ns();
	for (k = 1; k <= dur * 10; k++) {
		while (now_ns() < t0 + (uint64_t)k * 100000000ull)
			sleep_ms(5);
		s = psize(st.rfd);
		sum += s;
		n++;
		if (s > maxs)
			maxs = s;
		if (s < mins)
			mins = s;
		if (k % 5 == 0)
			printf("V3TL w=W11 label=%s rep=%d mode=%s t_ms=%d "
			       "slots=%lld\n", label, rep, mode, k * 100, s);
	}
	bend = atomic_load(&st.bytes);
	tend = now_ns();
	s = psize(st.rfd);
	stream_stop(&st);
	bad = atomic_load(&st.bad);
	counters(c, sizeof(c));
	row_head("W11");
	printf("mode=%s dur=%d mbps=%.2f slots_end=%lld slots_avg=%.1f "
	       "slots_min=%lld slots_max=%lld grows=%lld shrinks=%lld "
	       "integrity=%s %s\n", mode, dur,
	       bend * 1e3 / (double)(tend - t0), s, (double)sum / n, mins,
	       maxs, g0 >= 0 ? dbg("grow_count") - g0 : -1,
	       h0 >= 0 ? dbg("shrink_count") - h0 : -1, bad ? "FAIL" : "ok",
	       c);
	return bad != 0;
}

/* ---- W12: concurrency and lifetime ---------------------------------- */

static atomic_int churn_stop;
static atomic_ullong churn_ops;
static atomic_ullong churn_err;

static void *churn_fn(void *a)
{
	unsigned long id = (unsigned long)a;
	int fds[8][2], i;
	char b[256];

	pin(id);
	memset(b, 'c', sizeof(b));
	while (!atomic_load(&churn_stop)) {
		for (i = 0; i < 8; i++)
			if (pipe(fds[i]))
				atomic_fetch_add(&churn_err, 1);
		for (i = 0; i < 8; i++) {
			if (write(fds[i][1], b, sizeof(b)) != sizeof(b) ||
			    read(fds[i][0], b, sizeof(b)) != sizeof(b))
				atomic_fetch_add(&churn_err, 1);
		}
		/* half are left idle for a moment so the worker sees them */
		if ((atomic_load(&churn_ops) & 63) == 0)
			usleep(2000);
		for (i = 0; i < 8; i++) {
			close(fds[i][0]);
			close(fds[i][1]);
		}
		atomic_fetch_add(&churn_ops, 8);
	}
	return NULL;
}

static int uid_child(int uid, int dur, int idle_ms)
{
	int (*p)[2], n = 200, i, bad = 0;
	struct stream st;
	long long sum = 0, ub, ub_end;

	if (setgid(uid) || setuid(uid))
		die("setuid");
	p = calloc(n, sizeof(*p));
	for (i = 0; i < n; i++)
		make_pipe(p[i]);
	stream_init(&st, uid % 2 ? 0 : 2, uid % 2 ? 1 : 3);
	stream_start(&st);
	sleep_ms(dur * 1000);
	stream_stop(&st);
	bad += atomic_load(&st.bad) != 0;
	/* quiesce: everything idle for 3 reclaim periods */
	sleep_ms(idle_ms > 0 ? idle_ms * 3 + 500 : 500);
	for (i = 0; i < n; i++)
		sum += psize(p[i][1]);
	ub = dbg("uid_pipe_bufs");
	for (i = 0; i < n; i++) {
		close(p[i][0]);
		close(p[i][1]);
	}
	ub_end = dbg("uid_pipe_bufs");
	printf("V3TL w=W12 label=%s rep=%d mode=uid uid=%d pipes_slots=%lld "
	       "uid_bufs=%lld uid_bufs_after_close=%lld mbps=%.1f\n", label,
	       rep, uid, sum, ub, ub_end, atomic_load(&st.bytes) / (dur * 1e6));
	if (ub >= 0 && (ub != sum || ub_end != 0))
		bad++;
	fflush(stdout);
	return bad;
}

static void *resize_fn(void *a)
{
	int *fds = a, i = 0;
	static const int sz[] = { 4096, 8192, 65536, 262144, 16384, 1048576 };

	while (!atomic_load(&churn_stop)) {
		fcntl(fds[i % 4], F_SETPIPE_SZ, sz[i % 6]);
		i++;
	}
	return NULL;
}

static int run_w12(const char *mode, int dur)
{
	char c[512];
	long long ub0 = dbg("uid_pipe_bufs"), ub1;
	int bad = 0;

	if (!strcmp(mode, "churn")) {
		pthread_t t[4];
		unsigned long i;

		atomic_store(&churn_stop, 0);
		for (i = 0; i < 4; i++)
			pthread_create(&t[i], NULL, churn_fn, (void *)i);
		sleep_ms(dur * 1000);
		atomic_store(&churn_stop, 1);
		for (i = 0; i < 4; i++)
			pthread_join(t[i], NULL);
		ub1 = dbg("uid_pipe_bufs");
		bad = atomic_load(&churn_err) != 0 || (ub0 >= 0 && ub1 != ub0);
		counters(c, sizeof(c));
		row_head("W12");
		printf("mode=churn dur=%d pipe_ops_per_s=%.0f errors=%llu "
		       "uid_bufs_before=%lld uid_bufs_after=%lld result=%s %s\n",
		       dur, atomic_load(&churn_ops) / (double)dur,
		       atomic_load(&churn_err), ub0, ub1, bad ? "FAIL" : "ok",
		       c);
	} else if (!strcmp(mode, "uid")) {
		int st, u, idle_ms = sysctl_get("pipe-adaptive-idle-ms");
		pid_t pid[2];

		fflush(stdout);
		for (u = 0; u < 2; u++) {
			pid[u] = fork();
			if (!pid[u])
				exit(uid_child(1001 + u, dur, idle_ms));
		}
		for (u = 0; u < 2; u++) {
			waitpid(pid[u], &st, 0);
			if (!WIFEXITED(st) || WEXITSTATUS(st))
				bad++;
		}
		counters(c, sizeof(c));
		row_head("W12");
		printf("mode=uid dur=%d children_failed=%d result=%s %s\n", dur,
		       bad, bad ? "FAIL" : "ok", c);
	} else {
		struct stream st[4];
		int fds[4], i;
		pthread_t rt;

		/* 2 streams resized by hand while they run, 2 left to auto */
		for (i = 0; i < 4; i++) {
			stream_init(&st[i], i, (i + 1) % 4);
			fds[i] = st[i].wfd;
		}
		atomic_store(&churn_stop, 0);
		for (i = 0; i < 4; i++)
			stream_start(&st[i]);
		{
			int man[4] = { fds[0], fds[1], fds[0], fds[1] };

			pthread_create(&rt, NULL, resize_fn, man);
			sleep_ms(dur * 1000);
			atomic_store(&churn_stop, 1);
			pthread_join(rt, NULL);
		}
		for (i = 0; i < 4; i++) {
			stream_stop(&st[i]);
			bad += atomic_load(&st[i].bad) != 0;
		}
		ub1 = dbg("uid_pipe_bufs");
		if (ub0 >= 0 && ub1 != ub0)
			bad++;
		counters(c, sizeof(c));
		row_head("W12");
		printf("mode=resize dur=%d uid_bufs_before=%lld "
		       "uid_bufs_after=%lld result=%s %s\n", dur, ub0, ub1,
		       bad ? "FAIL" : "ok", c);
	}
	return bad;
}

/* ---- small messages -------------------------------------------------- */

static int run_small(int msg, int dur)
{
	int a[2], b[2], i;
	uint64_t t0, end, *lat;
	size_t n = 0, cap = 4000000;
	unsigned char buf[4096];
	pid_t pid;
	unsigned long long msgs = 0;
	char c[512];
	struct stream st;
	uint64_t sbytes;
	double sdt, pdt;

	/* 1. one-way stream of small writes */
	stream_init(&st, 0, 1);
	st.wchunk = msg;
	st.rchunk = 4096;
	stream_start(&st);
	t0 = now_ns();
	sleep_ms(dur * 1000);
	sbytes = atomic_load(&st.bytes);
	sdt = (now_ns() - t0) / 1e9;
	stream_stop(&st);
	/* 2. ping-pong RTT */
	make_pipe(a);
	make_pipe(b);
	lat = malloc(cap * 8);
	fflush(stdout);
	pid = fork();
	if (!pid) {
		close(a[1]);
		close(b[0]);
		pin(1);
		while (read(a[0], buf, msg) == msg)
			if (write(b[1], buf, msg) != msg)
				break;
		exit(0);
	}
	close(a[0]);
	close(b[1]);
	pin(0);
	t0 = now_ns();
	end = t0 + (uint64_t)dur * 1000000000ull;
	memset(buf, 's', sizeof(buf));
	while (now_ns() < end) {
		uint64_t s = now_ns();

		if (write(a[1], buf, msg) != msg || read(b[0], buf, msg) != msg)
			break;
		if (n < cap)
			lat[n++] = now_ns() - s;
		msgs++;
	}
	pdt = (now_ns() - t0) / 1e9;
	close(a[1]);
	waitpid(pid, &i, 0);
	counters(c, sizeof(c));
	row_head("SMALL");
	printf("msg=%d dur=%d stream_mbps=%.2f stream_msgs_per_s=%.0f "
	       "rtt_p50_us=%.2f rtt_p99_us=%.2f pingpong_per_s=%.0f "
	       "integrity=%s %s\n", msg, dur,
	       sbytes / (sdt * 1e6), sbytes / (double)msg / sdt,
	       pct(lat, n, 0.5), pct(lat, n, 0.99), msgs / pdt,
	       atomic_load(&st.bad) ? "FAIL" : "ok", c);
	return 0;
}

int main(int argc, char **argv)
{
	const char *w, *cs = "unused", *mode = "hl";
	int dur = -1, period = 50, msg = 256, idle_s = 3, burst_s = 3, i, r;
	struct rlimit rl = { 65536, 65536 };

	if (argc < 2)
		return 2;
	if (!strcmp(argv[1], "now")) {
		printf("%llu\n", (unsigned long long)now_ns());
		return 0;
	}
	if (!strcmp(argv[1], "pipesz") && argc >= 4) {
		/* slots of the pipe behind /proc/PID/fd/FD, -1 if none */
		char path[64];
		int fd, s = -1;

		snprintf(path, sizeof(path), "/proc/%s/fd/%s", argv[2], argv[3]);
		fd = open(path, O_RDONLY | O_NONBLOCK);
		if (fd >= 0) {
			s = psize(fd);
			close(fd);
		}
		printf("%d\n", s);
		return 0;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	setrlimit(RLIMIT_NOFILE, &rl);
	signal(SIGPIPE, SIG_IGN);
	w = argv[1];
	for (i = 2; i + 1 < argc; i += 2) {
		const char *k = argv[i], *v = argv[i + 1];

		if (!strcmp(k, "--label")) label = v;
		else if (!strcmp(k, "--rep")) rep = atoi(v);
		else if (!strcmp(k, "--dur")) dur = atoi(v);
		else if (!strcmp(k, "--period-ms")) period = atoi(v);
		else if (!strcmp(k, "--msg")) msg = atoi(v);
		else if (!strcmp(k, "--case")) cs = v;
		else if (!strcmp(k, "--mode")) mode = v;
		else if (!strcmp(k, "--idle")) g_idle = atoi(v);
		else if (!strcmp(k, "--low")) g_low = atoi(v);
		else if (!strcmp(k, "--busy")) g_busy = atoi(v);
		else if (!strcmp(k, "--low-ms")) g_low_ms = atoi(v);
		else if (!strcmp(k, "--headroom")) g_headroom = atoi(v);
		else if (!strcmp(k, "--budget")) g_budget = atoi(v);
		else if (!strcmp(k, "--idle-s")) idle_s = atoi(v);
		else if (!strcmp(k, "--burst-s")) burst_s = atoi(v);
		else {
			fprintf(stderr, "unknown option %s\n", k);
			return 2;
		}
	}
	pat = malloc(PERIOD + CHUNK);
	for (i = 0; i < PERIOD + CHUNK; i++) {
		unsigned int j = i % PERIOD;

		pat[i] = (unsigned char)((j * 2654435761u) >> 13 ^ (j >> 9));
	}
	if (!strcmp(w, "w9")) {
		if (dur > 0)
			g_dur = dur;
		r = run_w9();
	} else if (!strcmp(w, "w7"))
		r = run_w7(dur > 0 ? dur : 10, period, msg);
	else if (!strcmp(w, "w8"))
		r = run_w8(cs, dur > 0 ? dur : 9);
	else if (!strcmp(w, "w10"))
		r = run_w10(idle_s, burst_s);
	else if (!strcmp(w, "w11"))
		r = run_w11(mode, dur > 0 ? dur : 5);
	else if (!strcmp(w, "w12"))
		r = run_w12(mode, dur > 0 ? dur : 5);
	else if (!strcmp(w, "small"))
		r = run_small(msg, dur > 0 ? dur : 3);
	else
		return 2;
	fflush(stdout);
	return r;
}
