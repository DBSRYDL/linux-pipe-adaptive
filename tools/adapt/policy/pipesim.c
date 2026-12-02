// SPDX-License-Identifier: GPL-2.0
/*
 * pipesim: event simulation of producer -> pipe -> consumer driving the
 * [2] decision policy with the kernel's own decision code
 * (include/linux/pipe_adapt_policy.h).
 *
 * Model (same structure as pipebench and the earlier Python simulator):
 * - producer: spends work time per 4 KiB chunk, then write()s it; blocks
 *   while the pipe is full (one full wait per block).
 * - consumer: honours its pause schedule, read()s up to 64 KiB (blocks while
 *   empty, one empty wait per block), then processes at a fixed rate.
 * - tick: like the kernel, a decision runs at the end of a read/write only
 *   after a window passed; windows without I/O become idle_windows.
 * - constraint [4]: clamp to [min, max] slots, partial shrink not below the
 *   occupied slots, never reverse the requested direction (PR #7).
 *
 * Workload E is the round-2 shrink workload (#23): its phases end by time,
 * not by bytes, and it reports the busy-phase throughput, the capacity held
 * during the idle phases and how long the pipe takes to get back to 16 slots.
 *
 * Usage: pipesim [-w A|B|C|D|E ...] [--kernel-signals] [--validate] [--csv]
 *   --kernel-signals  zero empty_ns/below_half_ns like the current kernel
 *                     (G3/G4 cannot fire until [1] collects them, #3)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PA_POLICY_IMPL
#include "../../../include/linux/pipe_adapt_policy.h"

#define SLOT		4096ULL
#define READ_SLOTS	16U		/* consumer reads up to 64 KiB */
#define NS		1000000000ULL
#define MS		1000000ULL
#define MIB		(1024.0 * 1024.0)
#define MIN_SLOTS	16U
#define MAX_SLOTS	256U
#define WINDOW_MS	100U

struct phase {			/* producer rate, by bytes or by time */
	double mib;		/* phase length in MiB, 0 = use sec */
	double rate;		/* producer MiB/s */
	double sec;		/* phase length in seconds */
	int idle;		/* counted as an idle phase in the results */
};

struct workload {
	const char *name;
	const char *desc;
	double cons_rate;	/* consumer processing MiB/s while running */
	u64 run_ns, pause_ns;	/* consumer pause schedule (0 = none) */
	int nphases;
	struct phase phases[6];
};

static const struct workload workloads[] = {
	{ "A", "burst: consumer 30 ms run / 15 ms pause, producer 37 MiB/s",
	  200.0, 30 * MS, 15 * MS, 1, { { 128, 37.0, 0, 0 } } },
	{ "B", "bottleneck: consumer always slow (19.4 MiB/s)",
	  19.38, 0, 0, 1, { { 64, 37.0, 0, 0 } } },
	{ "C", "phases: idle 2 MiB/s -> busy 37 MiB/s -> idle, 30/15 ms",
	  200.0, 30 * MS, 15 * MS, 3,
	  { { 8, 2.0, 0, 0 }, { 194, 37.0, 0, 0 }, { 8, 2.0, 0, 0 } } },
	{ "D", "rare burst: consumer pauses 15 ms every 3 s",
	  200.0, 2985 * MS, 15 * MS, 1, { { 1024, 37.0, 0, 0 } } },
	{ "E", "on/off: busy (as A) 10 s / idle 2 MiB/s 15 s, three times",
	  200.0, 30 * MS, 15 * MS, 6,
	  { { 0, 37.0, 10, 0 }, { 0, 2.0, 15, 1 }, { 0, 37.0, 10, 0 },
	    { 0, 2.0, 15, 1 }, { 0, 37.0, 10, 0 }, { 0, 2.0, 15, 1 } } },
};

#define NW	(sizeof(workloads) / sizeof(workloads[0]))

static int trace;	/* --trace: print every resize to stderr */

struct sim {
	const struct workload *w;
	int grow, shrink;	/* < 0: fixed capacity */
	unsigned int fixed;
	int kernel_signals;

	u64 now;
	unsigned int cap, occ;
	u64 written, readed;

	/* producer */
	int w_blocked;
	u64 w_next, w_block_start;
	int phase, w_done;
	u64 phase_left;		/* chunks left, byte phases */
	u64 phase_end;		/* end time, timed phases */
	u64 phase_start;
	/* consumer */
	int r_blocked;
	u64 r_next, r_block_start;

	/* [1] signals (cumulative) */
	u64 bytes_in, bytes_out, full_wait_ns, empty_wait_ns;
	u64 empty_ns, below_half_ns;
	u32 full_waits, empty_waits, occ_max;
	u64 t_occ;		/* last occupancy/capacity change */

	/* [2] */
	struct pa_policy_state ps;
	struct pa_params pp;
	u64 t_last;
	struct {
		u64 bytes_in, bytes_out, full_wait_ns, empty_wait_ns;
		u64 empty_ns, below_half_ns;
		u32 full_waits, empty_waits;
	} snap;

	/* results */
	u64 cap_area;		/* integral of cap over time, slot*ns */
	u64 t_cap;
	unsigned int grows, shrinks;
	/* per phase kind */
	u64 busy_ns, busy_slots;	/* busy phases: length, slots read */
	u64 idle_ns, idle_area;		/* idle phases: length, cap integral */
	int back_pending;		/* idle phase not back at MIN_SLOTS yet */
	u64 back_ns;			/* time to get back, summed */
	unsigned int back_n, back_miss;	/* idle phases, and those never back */
};

static unsigned int roundup_pow2(unsigned int v)
{
	unsigned int r = 1;

	while (r < v)
		r <<= 1;
	return r;
}

static u64 work_ns(const struct sim *s)
{
	return (u64)(SLOT * (double)NS / (s->w->phases[s->phase].rate * MIB));
}

/* account time-weighted signals before occupancy or capacity changes */
static void occ_account(struct sim *s)
{
	u64 dt = s->now - s->t_occ;

	if (s->occ == 0)
		s->empty_ns += dt;
	if (s->occ * 2 < s->cap)
		s->below_half_ns += dt;
	s->t_occ = s->now;
}

static void cap_account(struct sim *s)
{
	u64 area = (u64)s->cap * (s->now - s->t_cap);

	s->cap_area += area;
	if (s->w->phases[s->phase].idle)
		s->idle_area += area;
	s->t_cap = s->now;
}

static void phase_open(struct sim *s)
{
	const struct phase *ph = &s->w->phases[s->phase];

	s->phase_left = (u64)(ph->mib * MIB / SLOT);
	s->phase_end = ph->mib > 0 ? 0 : s->now + (u64)(ph->sec * NS);
	s->phase_start = s->now;
	if (ph->idle) {
		s->back_n++;
		s->back_pending = s->cap > MIN_SLOTS;
	}
}

/* the producer finished the current phase */
static void phase_next(struct sim *s)
{
	u64 dt = s->now - s->phase_start;

	cap_account(s);
	if (s->w->phases[s->phase].idle) {
		s->idle_ns += dt;
		if (s->back_pending) {	/* never got back: the whole phase */
			s->back_ns += dt;
			s->back_miss++;
			s->back_pending = 0;
		}
	} else {
		s->busy_ns += dt;
	}
	if (s->phase + 1 >= s->w->nphases) {
		s->w_done = 1;
		return;
	}
	s->phase++;
	phase_open(s);
}

static unsigned int constrain(const struct sim *s, unsigned int req)
{
	unsigned int lower = MIN_SLOTS, upper = MAX_SLOTS, t;

	if (req == s->cap)
		return s->cap;
	if (req < s->cap)
		lower = lower > roundup_pow2(s->occ ? s->occ : 1) ?
			lower : roundup_pow2(s->occ ? s->occ : 1);
	if (lower > upper)
		return s->cap;
	t = req < lower ? lower : req > upper ? upper : req;
	if ((req > s->cap && t <= s->cap) || (req < s->cap && t >= s->cap))
		return s->cap;
	return t;
}

static void writer_try(struct sim *s);

static void tick(struct sim *s)
{
	struct pa_delta d;
	u64 elapsed;
	u32 window_ns = WINDOW_MS * MS, target, next;

	if (s->grow < 0 || s->now - s->t_last < window_ns)
		return;
	memset(&d, 0, sizeof(d));
	elapsed = s->now - s->t_last;
	pa_delta_set_time(&d, (u32)(elapsed / MS), WINDOW_MS, s->w_blocked);
	occ_account(s);
	d.bytes_in = s->bytes_in - s->snap.bytes_in;
	d.bytes_out = s->bytes_out - s->snap.bytes_out;
	d.full_wait_ns = s->full_wait_ns - s->snap.full_wait_ns;
	d.empty_wait_ns = s->empty_wait_ns - s->snap.empty_wait_ns;
	if (!s->kernel_signals) {
		d.empty_ns = s->empty_ns - s->snap.empty_ns;
		d.below_half_ns = s->below_half_ns - s->snap.below_half_ns;
	}
	d.full_waits = s->full_waits - s->snap.full_waits;
	d.empty_waits = s->empty_waits - s->snap.empty_waits;
	d.occ_max = s->occ_max;
	d.cur_slots = s->cap;
	d.occ_now = s->occ;
	s->snap.bytes_in = s->bytes_in;
	s->snap.bytes_out = s->bytes_out;
	s->snap.full_wait_ns = s->full_wait_ns;
	s->snap.empty_wait_ns = s->empty_wait_ns;
	s->snap.empty_ns = s->empty_ns;
	s->snap.below_half_ns = s->below_half_ns;
	s->snap.full_waits = s->full_waits;
	s->snap.empty_waits = s->empty_waits;
	s->t_last = s->now;

	target = pa_policy_decide(&s->ps, &d, s->grow, s->shrink, &s->pp);
	next = constrain(s, target);
	if (trace && next != s->cap)
		fprintf(stderr,
			"t=%8.3fs cap=%3u occ_max=%3u occ=%3u full=%u empty=%u idle=%u s3=[%u %u %u %u %u]/%u -> %u\n",
			s->now / 1e9, s->cap, d.occ_max, s->occ, d.full_waits,
			d.empty_waits, d.idle_windows, s->ps.s3_max[0],
			s->ps.s3_max[1], s->ps.s3_max[2], s->ps.s3_max[3],
			s->ps.s3_max[4], s->ps.s3_filled, next);
	s->occ_max = s->occ;	/* next window starts at this occupancy */
	if (next == s->cap)
		return;
	cap_account(s);
	if (next > s->cap)
		s->grows++;
	else
		s->shrinks++;
	s->cap = next;
	if (s->back_pending && s->cap <= MIN_SLOTS) {
		s->back_ns += s->now - s->phase_start;
		s->back_pending = 0;
	}
	if (s->w_blocked && s->occ < s->cap)
		writer_try(s);	/* [3] wakes writers on grow */
}

static void reader_wake(struct sim *s);

/* a write of one chunk completes at s->now */
static void write_done(struct sim *s)
{
	occ_account(s);
	s->occ++;
	if (s->occ > s->occ_max)
		s->occ_max = s->occ;
	s->written++;
	s->bytes_in += SLOT;
	if ((s->phase_left && !--s->phase_left) ||
	    (s->phase_end && s->now >= s->phase_end))
		phase_next(s);
	s->w_next = s->w_done ? ~0ULL : s->now + work_ns(s);
	if (s->r_blocked)
		reader_wake(s);
	tick(s);
}

static void writer_try(struct sim *s)
{
	if (s->occ < s->cap) {
		if (s->w_blocked) {
			s->full_wait_ns += s->now - s->w_block_start;
			s->w_blocked = 0;
		}
		write_done(s);
		return;
	}
	if (!s->w_blocked) {
		s->w_blocked = 1;
		s->full_waits++;
		s->w_block_start = s->now;
		if (s->occ > s->occ_max)
			s->occ_max = s->occ;
	}
}

static int paused(const struct sim *s, u64 *resume)
{
	u64 cycle, pos;

	if (!s->w->pause_ns)
		return 0;
	cycle = s->w->run_ns + s->w->pause_ns;
	pos = s->now % cycle;
	if (pos < s->w->run_ns)
		return 0;
	*resume = s->now - pos + cycle;
	return 1;
}

static void reader_read(struct sim *s)
{
	unsigned int n = s->occ < READ_SLOTS ? s->occ : READ_SLOTS;

	occ_account(s);
	s->occ -= n;
	s->readed += n;
	s->bytes_out += n * SLOT;
	if (!s->w->phases[s->phase].idle)
		s->busy_slots += n;
	s->r_next = s->now +
		(u64)(n * SLOT * (double)NS / (s->w->cons_rate * MIB));
	tick(s);
	if (s->w_blocked)
		writer_try(s);
}

static void reader_wake(struct sim *s)
{
	s->empty_wait_ns += s->now - s->r_block_start;
	s->r_blocked = 0;
	reader_read(s);
}

static void reader_step(struct sim *s)
{
	u64 resume;

	if (paused(s, &resume)) {
		s->r_next = resume;
		return;
	}
	if (!s->occ) {
		s->r_blocked = 1;
		s->empty_waits++;
		s->r_block_start = s->now;
		s->r_next = ~0ULL;
		return;
	}
	reader_read(s);
}

static void run(struct sim *s)
{
	s->cap = s->grow < 0 ? s->fixed : MIN_SLOTS;
	phase_open(s);
	s->w_next = work_ns(s);
	s->r_next = 0;
	s->pp.window_ms = WINDOW_MS;
	while (!s->w_done || s->readed < s->written) {
		if (s->w_next <= s->r_next && !s->w_blocked) {
			s->now = s->w_next;
			s->w_next = ~0ULL;
			writer_try(s);
		} else if (s->r_next != ~0ULL) {
			s->now = s->r_next;
			reader_step(s);
		} else if (s->w_next != ~0ULL && !s->w_blocked) {
			s->now = s->w_next;
			s->w_next = ~0ULL;
			writer_try(s);
		} else {
			fprintf(stderr, "deadlock at %llu ns\n",
				(unsigned long long)s->now);
			exit(2);
		}
	}
	cap_account(s);
}

struct result {
	double ms, avg_kib;
	unsigned int grows, shrinks, last_kib;
	/* timed workloads */
	double busy_mibps;	/* throughput over the busy phases */
	double idle_avg_kib;	/* time-avg capacity over the idle phases */
	double back_ms;		/* mean time to get back to MIN_SLOTS */
	unsigned int back_miss;	/* idle phases that never got back */
	int timed;
};

static struct result simulate(const struct workload *w, int g, int sh,
			      unsigned int fixed, int kernel_signals)
{
	struct sim *s = calloc(1, sizeof(*s));
	struct result r;

	s->w = w;
	s->grow = g;
	s->shrink = sh;
	s->fixed = fixed;
	s->kernel_signals = kernel_signals;
	run(s);
	r.ms = s->now / 1e6;
	r.avg_kib = s->now ? (double)s->cap_area / s->now * 4.0 : 0;
	r.grows = s->grows;
	r.shrinks = s->shrinks;
	r.last_kib = s->cap * 4;
	r.timed = w->phases[0].mib <= 0;
	r.busy_mibps = s->busy_ns ?
		s->busy_slots * SLOT / MIB / (s->busy_ns / 1e9) : 0;
	r.idle_avg_kib = s->idle_ns ?
		(double)s->idle_area / s->idle_ns * 4.0 : 0;
	r.back_ms = s->back_n ? s->back_ns / 1e6 / s->back_n : 0;
	r.back_miss = s->back_miss;
	free(s);
	return r;
}

static const char * const gname[] = { "-", "G1", "G2", "G3", "G4", "G5" };
static const char * const sname[] = { "-", "S1", "S2", "S3" };

static void csv_row(const struct workload *w, const char *g, const char *sh,
		    const struct result *r)
{
	printf("%s,%s,%s,%.1f,%.1f,%u,%u,%u", w->name, g, sh, r->ms,
	       r->avg_kib, r->grows, r->shrinks, r->last_kib);
	if (r->timed)
		printf(",%.2f,%.1f,%.0f,%u\n", r->busy_mibps, r->idle_avg_kib,
		       r->back_ms, r->back_miss);
	else
		printf(",,,,\n");
}

/* timed workload: there is no run time to compare, report the phases */
static void table_timed(const struct workload *w, int kernel_signals,
			const struct result *base, const struct result *big)
{
	int g, s;

	printf("\n## %s. %s\n\n", w->name, w->desc);
	printf(
		"busy throughput vs fixed 64K . idle time-avg capacity . mean time back to 64K (idle phases never back)\n\n");
	printf("| grow \\ shrink |");
	for (s = 1; s < PA_SHRINK_NR; s++)
		printf(" %s |", sname[s]);
	printf("\n|---|");
	for (s = 1; s < PA_SHRINK_NR; s++)
		printf("---|");
	printf("\n");
	for (g = 1; g < PA_GROW_NR; g++) {
		printf("| %s |", gname[g]);
		for (s = 1; s < PA_SHRINK_NR; s++) {
			struct result r = simulate(w, g, s, 0, kernel_signals);

			printf(" %+.1f%% . %.0fK . %.1f s (%u) |",
			       (r.busy_mibps / base->busy_mibps - 1) * 100,
			       r.idle_avg_kib, r.back_ms / 1000, r.back_miss);
		}
		printf("\n");
	}
	printf(
		"\nfixed 64K = %.2f MiB/s busy, fixed 1M = %+.1f%% (idle 1024K, never back)\n",
	       base->busy_mibps,
	       (big->busy_mibps / base->busy_mibps - 1) * 100);
}

static void table(const struct workload *w, int kernel_signals, int csv)
{
	struct result base = simulate(w, -1, -1, 16, 0);
	struct result big = simulate(w, -1, -1, 256, 0);
	int g, s;

	if (csv) {
		csv_row(w, "fixed16", "-", &base);
		csv_row(w, "fixed256", "-", &big);
		for (g = 1; g < PA_GROW_NR; g++)
			for (s = 1; s < PA_SHRINK_NR; s++) {
				struct result r = simulate(w, g, s, 0,
							   kernel_signals);
				csv_row(w, gname[g], sname[s], &r);
			}
		return;
	}
	if (base.timed) {
		table_timed(w, kernel_signals, &base, &big);
		return;
	}
	printf("\n## %s. %s\n\n", w->name, w->desc);
	printf(
		"speedup vs fixed 64K . time-avg capacity (grows/shrinks -> last)\n\n");
	printf("| grow \\ shrink |");
	for (s = 1; s < PA_SHRINK_NR; s++)
		printf(" %s |", sname[s]);
	printf("\n|---|");
	for (s = 1; s < PA_SHRINK_NR; s++)
		printf("---|");
	printf("\n");
	for (g = 1; g < PA_GROW_NR; g++) {
		printf("| %s |", gname[g]);
		for (s = 1; s < PA_SHRINK_NR; s++) {
			struct result r = simulate(w, g, s, 0, kernel_signals);

			printf(" %+.1f%% . %.0fK (%u/%u -> %uK) |",
			       (base.ms / r.ms - 1) * 100, r.avg_kib, r.grows,
			       r.shrinks, r.last_kib);
		}
		printf("\n");
	}
	printf("\nfixed 64K = %.0f ms, fixed 1M = %+.1f%% (1024K)\n", base.ms,
	       (base.ms / big.ms - 1) * 100);
}

static void validate(void)
{
	/* pipebench, 2 vCPU cloud VM, kernel 6.18, 5-run median (MiB/s) */
	static const double a_meas[] = {
		24.43, 25.62, 26.98, 29.72, 35.09, 37.13 };
	static const double b_meas[] = {
		18.95, 19.36, 19.31, 19.32, 19.32, 19.38 };
	static const unsigned int caps[] = { 4, 16, 32, 64, 128, 256 };
	unsigned int i;

	printf(
		"| capacity | A meas | A model | err | B meas | B model | err |\n");
	printf("|---|---|---|---|---|---|---|\n");
	for (i = 0; i < 6; i++) {
		struct result a = simulate(&workloads[0], -1, -1, caps[i], 0);
		struct result b = simulate(&workloads[1], -1, -1, caps[i], 0);
		double am = 128 / (a.ms / 1000), bm = 64 / (b.ms / 1000);

		printf(
			"| %uK | %.2f | %.2f | %+.1f%% | %.2f | %.2f | %+.1f%% |\n",
		       caps[i] * 4, a_meas[i], am, (am / a_meas[i] - 1) * 100,
		       b_meas[i], bm, (bm / b_meas[i] - 1) * 100);
	}
}

int main(int argc, char **argv)
{
	int i, j, sel[NW], any = 0, ks = 0, csv = 0;
	int pg = 0, pshr = 0;

	for (j = 0; j < (int)NW; j++)
		sel[j] = 1;
	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--trace") && i + 2 < argc) {
			/* --trace G S: one pair, resizes to stderr */
			pg = atoi(argv[++i]);
			pshr = atoi(argv[++i]);
			trace = 1;
		} else if (!strcmp(argv[i], "--kernel-signals")) {
			ks = 1;
		} else if (!strcmp(argv[i], "--csv")) {
			csv = 1;
		} else if (!strcmp(argv[i], "--validate")) {
			validate();
			return 0;
		} else if (!strcmp(argv[i], "-w")) {
			if (!any)
				memset(sel, 0, sizeof(sel));
			any = 1;
			while (i + 1 < argc && argv[i + 1][0] != '-') {
				i++;
				for (j = 0; j < (int)NW; j++)
					if (!strcmp(argv[i], workloads[j].name))
						sel[j] = 1;
			}
		} else {
			fprintf(stderr,
				"usage: %s [-w A B C D E] [--kernel-signals] [--validate] [--csv] [--trace G S]\n",
				argv[0]);
			return 2;
		}
	}
	if (trace) {
		for (j = 0; j < (int)NW; j++) {
			struct result r;

			if (!sel[j])
				continue;
			fprintf(stderr, "# %s G%d S%d\n", workloads[j].name,
				pg, pshr);
			r = simulate(&workloads[j], pg, pshr, 0, ks);
			printf("%s G%d S%d: %.1f ms, avg %.0fK, %u/%u -> %uK\n",
			       workloads[j].name, pg, pshr, r.ms, r.avg_kib,
			       r.grows, r.shrinks, r.last_kib);
			if (r.timed)
				printf(
					"  busy %.2f MiB/s, idle avg %.0fK, back to 64K after %.1f s (never: %u)\n",
				       r.busy_mibps, r.idle_avg_kib,
				       r.back_ms / 1000, r.back_miss);
		}
		return 0;
	}
	if (csv)
		printf(
			"workload,grow,shrink,ms,avg_kib,grows,shrinks,last_kib,busy_mibps,idle_avg_kib,back_ms,back_miss\n");
	else
		printf("# pipesim (%s signals)\n", ks ?
		       "kernel: empty_ns/below_half_ns = 0" : "all");
	for (j = 0; j < (int)NW; j++)
		if (sel[j])
			table(&workloads[j], ks, csv);
	return 0;
}
