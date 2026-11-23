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
 * Usage: pipesim [-w A|B|C|D ...] [--kernel-signals] [--validate] [--csv]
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

struct phase {			/* producer rate by transferred bytes */
	double mib;		/* phase length in MiB */
	double rate;		/* producer MiB/s */
};

struct workload {
	const char *name;
	const char *desc;
	double cons_rate;	/* consumer processing MiB/s while running */
	u64 run_ns, pause_ns;	/* consumer pause schedule (0 = none) */
	int nphases;
	struct phase phases[3];
};

static const struct workload workloads[] = {
	{ "A", "burst: consumer 30 ms run / 15 ms pause, producer 37 MiB/s",
	  200.0, 30 * MS, 15 * MS, 1, { { 128, 37.0 } } },
	{ "B", "bottleneck: consumer always slow (19.4 MiB/s)",
	  19.38, 0, 0, 1, { { 64, 37.0 } } },
	{ "C", "phases: idle 2 MiB/s -> busy 37 MiB/s -> idle, 30/15 ms",
	  200.0, 30 * MS, 15 * MS, 3,
	  { { 8, 2.0 }, { 194, 37.0 }, { 8, 2.0 } } },
	{ "D", "rare burst: consumer pauses 15 ms every 3 s",
	  200.0, 2985 * MS, 15 * MS, 1, { { 1024, 37.0 } } },
};

static int trace;	/* --trace: print every resize to stderr */

struct sim {
	const struct workload *w;
	int grow, shrink;	/* < 0: fixed capacity */
	unsigned int fixed;
	int kernel_signals;

	u64 now;
	unsigned int cap, occ;
	u64 total_slots, written, readed;

	/* producer */
	int w_blocked;
	u64 w_next, w_block_start;
	int phase;
	u64 phase_left;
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
	s->cap_area += (u64)s->cap * (s->now - s->t_cap);
	s->t_cap = s->now;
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
	if (elapsed >= 2ULL * window_ns)
		d.idle_windows = (u32)(elapsed / window_ns - 1);
	d.elapsed_ms = (u32)((elapsed - (u64)d.idle_windows * window_ns) / MS);
	d.window_ms = WINDOW_MS;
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
	s->occ_max = 0;		/* tick resets occ_max after decide (#5) */
	if (next == s->cap)
		return;
	cap_account(s);
	if (next > s->cap)
		s->grows++;
	else
		s->shrinks++;
	s->cap = next;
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
	if (s->phase_left && !--s->phase_left && s->phase + 1 < s->w->nphases) {
		s->phase++;
		s->phase_left = (u64)(s->w->phases[s->phase].mib * MIB / SLOT);
	}
	s->w_next = s->written < s->total_slots ? s->now + work_ns(s) : ~0ULL;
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
	int i;
	double mib = 0;

	for (i = 0; i < s->w->nphases; i++)
		mib += s->w->phases[i].mib;
	s->total_slots = (u64)(mib * MIB / SLOT);
	s->cap = s->grow < 0 ? s->fixed : MIN_SLOTS;
	s->phase_left = (u64)(s->w->phases[0].mib * MIB / SLOT);
	s->w_next = work_ns(s);
	s->r_next = 0;
	s->pp.window_ms = WINDOW_MS;
	while (s->readed < s->total_slots) {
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
	free(s);
	return r;
}

static const char * const gname[] = { "-", "G1", "G2", "G3", "G4", "G5" };
static const char * const sname[] = { "-", "S1", "S2", "S3" };

static void table(const struct workload *w, int kernel_signals, int csv)
{
	struct result base = simulate(w, -1, -1, 16, 0);
	struct result big = simulate(w, -1, -1, 256, 0);
	int g, s;

	if (csv) {
		printf("%s,fixed16,-,%.1f,%.1f,0,0,%u\n", w->name, base.ms,
		       base.avg_kib, base.last_kib);
		printf("%s,fixed256,-,%.1f,%.1f,0,0,%u\n", w->name, big.ms,
		       big.avg_kib, big.last_kib);
		for (g = 1; g < PA_GROW_NR; g++)
			for (s = 1; s < PA_SHRINK_NR; s++) {
				struct result r = simulate(w, g, s, 0,
							   kernel_signals);
				printf("%s,%s,%s,%.1f,%.1f,%u,%u,%u\n", w->name,
				       gname[g], sname[s], r.ms, r.avg_kib,
				       r.grows, r.shrinks, r.last_kib);
			}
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
	int i, j, sel[4] = { 1, 1, 1, 1 }, any = 0, ks = 0, csv = 0;
	int pg = 0, pshr = 0;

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
				for (j = 0; j < 4; j++)
					if (!strcmp(argv[i], workloads[j].name))
						sel[j] = 1;
			}
		} else {
			fprintf(stderr,
				"usage: %s [-w A B C D] [--kernel-signals] [--validate] [--csv] [--trace G S]\n",
				argv[0]);
			return 2;
		}
	}
	if (trace) {
		for (j = 0; j < 4; j++) {
			struct result r;

			if (!sel[j])
				continue;
			fprintf(stderr, "# %s G%d S%d\n", workloads[j].name,
				pg, pshr);
			r = simulate(&workloads[j], pg, pshr, 0, ks);
			printf("%s G%d S%d: %.1f ms, avg %.0fK, %u/%u -> %uK\n",
			       workloads[j].name, pg, pshr, r.ms, r.avg_kib,
			       r.grows, r.shrinks, r.last_kib);
		}
		return 0;
	}
	if (csv)
		printf(
			"workload,grow,shrink,ms,avg_kib,grows,shrinks,last_kib\n");
	else
		printf("# pipesim (%s signals)\n", ks ?
		       "kernel: empty_ns/below_half_ns = 0" : "all");
	for (j = 0; j < 4; j++)
		if (sel[j])
			table(&workloads[j], ks, csv);
	return 0;
}
