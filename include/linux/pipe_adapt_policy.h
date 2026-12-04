/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Adaptive pipe sizing: [2] decision policy.
 *
 * This header is shared by the kernel (fs/pipe_adapt.c) and by userspace
 * unit tests and the policy simulator under tools/adapt/policy/, so the
 * exact same decision code runs in both. It must not depend on kernel
 * internals: the policy only sees one window's delta (struct pa_delta),
 * its own per-pipe state (struct pa_policy_state) and the parameters.
 *
 * Types are always available. Define PA_POLICY_IMPL before including to
 * also get the decision functions (fs/pipe_adapt.c and userspace only).
 *
 * Candidates follow handoff 2 §1-3 (G5 = simulator G6+V, S3 = simulator S6).
 */
#ifndef _LINUX_PIPE_ADAPT_POLICY_H
#define _LINUX_PIPE_ADAPT_POLICY_H

#ifdef __KERNEL__
#include <linux/time64.h>
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stdint.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#ifndef NSEC_PER_MSEC
#define NSEC_PER_MSEC	1000000L
#endif
#endif

/* fs.pipe-adaptive-grow index */
enum pa_grow_index {
	PA_GROW_OFF = 0,
	PA_GROW_G1,	/* full waits in the window >= N */
	PA_GROW_G2,	/* full happened and reader waits > full waits */
	PA_GROW_G3,	/* writer wait >= theta and empty >= theta_r */
	PA_GROW_G4,	/* full happened and below-half ratio >= X */
	PA_GROW_G5,	/* grow on full, verify throughput, revert on failure */
	PA_GROW_NR,
};

/* fs.pipe-adaptive-shrink index */
enum pa_shrink_index {
	PA_SHRINK_OFF = 0,
	PA_SHRINK_S1,	/* K windows in a row with occ_max < cap/D: halve */
	PA_SHRINK_S2,	/* T since the last full: halve; T doubles on regrow */
	PA_SHRINK_S3,	/* move to pow2(max occupancy over H * headroom) */
	PA_SHRINK_NR,
};

#define PA_OSCILLATOR		99	/* selftest-only, grow = shrink = 99 */
#define PA_NR_PARAMS		4	/* [0],[1]: grow, [2],[3]: shrink */
#define PA_S3_BUCKETS		5

/*
 * One window, as seen by the conditions. Counters are deltas against the
 * previous decision. elapsed_ms is the active window only: windows without
 * any I/O (no tick ran) are reported separately as idle_windows.
 */
struct pa_delta {
	u64 bytes_in, bytes_out;
	u64 full_wait_ns, empty_wait_ns;
	/* Time-weighted signals from [1] (#3), see pa_time_signal_delta() */
	u64 empty_ns;		/* time the pipe was empty */
	u64 below_half_ns;	/* time occupancy was < cap/2 */
	u32 full_waits, empty_waits, eagain;
	u32 occ_max;		/* max occupied slots in the active window */
	u32 elapsed_ms;		/* length of the active window */
	u32 idle_windows;	/* whole windows without I/O before it */
	u32 window_ms;
	u32 cur_slots;		/* p->buffers at decision time */
	u32 occ_now;		/* p->nrbufs at decision time */
	u32 writers_waiting;	/* writers blocked on a full pipe right now */
};

/* [2] owns. Embedded in struct pipe_adapt_state; zeroed at pipe creation. */
struct pa_policy_state {
	u64 g5_base_bytes;	/* bytes_out of the window that grew */
	u64 g5_acc_bytes;	/* bytes_out during verification */
	u32 g5_base_ms, g5_acc_ms;
	u32 prev_slots;		/* p->buffers at the previous decision */
	/*
	 * Window counters are u32: any accepted params/window pair fits
	 * (params are int, a window is at least 1 ms).
	 */
	u32 s1_low;		/* consecutive low-occupancy windows */
	u32 s2_quiet;		/* windows since the last full */
	u32 s2_t;		/* current S2 period in windows, 0 = default */
	u32 g5_cooldown;	/* windows left before G5 may grow again */
	u32 g5_backoff;		/* next cooldown in windows, 0 = default */
	u32 g5_revert;		/* size a failed grow goes back to, 0 = none */
	u32 s3_win;		/* windows in the current S3 bucket */
	u16 s3_max[PA_S3_BUCKETS];	/* per-bucket max occupancy, slots */
	u8 s3_idx, s3_filled;
	u8 g5_phase;		/* enum pa_g5_phase */
	u8 g5_verified;		/* verification windows seen */
	u8 s2_armed;		/* last shrink came from S2 */
};

/* Parameters: fs.pipe-adaptive-params, 0 = use the default below. */
struct pa_params {
	int p[PA_NR_PARAMS];
	u32 window_ms;
};

#ifdef PA_POLICY_IMPL

enum pa_g5_phase {
	PA_G5_IDLE = 0,
	PA_G5_REQUESTED,	/* grow returned; wait for the result */
	PA_G5_VERIFY,		/* measuring throughput after the grow */
};

/* Defaults (simulation report, handoff 2 §1-3) */
#define PA_G1_N			2	/* p[0]: full waits */
#define PA_G3_THETA_PERMILLE	20	/* p[0]: writer wait 2% */
#define PA_G3_THETA_R_PERMILLE	50	/* p[1]: empty 5% */
#define PA_G4_X_PERMILLE	100	/* p[0]: below half 10% */
#define PA_G5_GAIN_PERMILLE	30	/* p[0]: +3% throughput */
#define PA_G5_COOLDOWN_MS	1000	/* p[1]: first cooldown */
#define PA_G5_VERIFY_WINDOWS	2
#define PA_S1_K			10	/* p[2]: windows */
#define PA_S1_DIV		4	/* p[3]: cap/4 */
#define PA_S2_T_MS		1000	/* p[2] */
#define PA_S3_H_MS		5000	/* p[2]: history length */
#define PA_S3_HEADROOM_PERMILLE	1250	/* p[3]: x1.25 */

#define PA_U16_MAX		0xffffU
#define PA_WINDOWS_MAX		0x7fffffffU	/* cap for doubled periods */

static inline u32 pa_param(const struct pa_params *pp, int i, u32 def)
{
	return pp->p[i] > 0 ? (u32)pp->p[i] : def;
}

/* ms -> whole windows, at least one */
static inline u32 pa_windows(u32 ms, u32 window_ms)
{
	u32 w;

	if (!window_ms)
		return 1;
	w = (ms + window_ms - 1) / window_ms;
	return w ? w : 1;
}

static inline u16 pa_u16(u32 v)
{
	return v > PA_U16_MAX ? PA_U16_MAX : (u16)v;
}

/* saturating +1 and x2 for window counters */
static inline u32 pa_inc(u32 v)
{
	return v < PA_WINDOWS_MAX ? v + 1 : v;
}

static inline u32 pa_double(u32 v)
{
	return v > PA_WINDOWS_MAX / 2 ? PA_WINDOWS_MAX : v * 2;
}

static inline u32 pa_roundup_pow2(u32 v)
{
	u32 r = 1;

	while (r < v && r < (1U << 31))
		r <<= 1;
	return r;
}

static inline u32 pa_shift_down(u32 slots, u32 k)
{
	if (k >= 31)
		return 1;
	slots >>= k;
	return slots ? slots : 1;
}

/* 64 x 64 -> 128 bit product; plain C so kernel and userspace share it */
static inline void pa_mul64(u64 a, u64 b, u64 *hi, u64 *lo)
{
	u64 al = (u32)a, ah = a >> 32, bl = (u32)b, bh = b >> 32;
	u64 ll = al * bl, lh = al * bh, hl = ah * bl, hh = ah * bh;
	u64 mid = (ll >> 32) + (u32)lh + (u32)hl;

	*lo = (mid << 32) | (u32)ll;
	*hi = hh + (lh >> 32) + (hl >> 32) + (mid >> 32);
}

/*
 * a1 * a2 >= b1 * b2 without overflow. Rates are compared by
 * cross-multiplying bytes and milliseconds; with a 60 s window and a few
 * GiB/s the plain u64 product wraps (PR #12 review).
 */
static inline bool pa_mul_ge(u64 a1, u64 a2, u64 b1, u64 b2)
{
	u64 ahi, alo, bhi, blo;

	pa_mul64(a1, a2, &ahi, &alo);
	pa_mul64(b1, b2, &bhi, &blo);
	return ahi != bhi ? ahi > bhi : alo >= blo;
}

static inline u32 pa_add_sat(u32 a, u32 b)
{
	return a + b < a ? 0xffffffffU : a + b;
}

/* ratio >= permille of the active window, without division */
static inline bool pa_ratio_ge(u64 ns, u32 permille, u32 elapsed_ms)
{
	/* ns / (elapsed_ms * 1e6) >= permille / 1000 */
	return elapsed_ms && pa_mul_ge(ns, 1, (u64)permille * 1000ULL,
				       elapsed_ms);
}

/**
 * pa_delta_set_time - split the time since the last decision
 * @elapsed_ms: time since the last decision
 * @window_ms: configured window
 * @writers_waiting: writers blocked on a full pipe at decision time
 *
 * A tick runs at the end of every read/write, so whole windows beyond the
 * first had no completed I/O. They count as idle, unless a writer is
 * blocked: then the gap was a full pipe waiting for its reader, which is
 * the opposite of an unused pipe, and it stays one long active window.
 */
static inline void pa_delta_set_time(struct pa_delta *d, u32 elapsed_ms,
				     u32 window_ms, u32 writers_waiting)
{
	d->window_ms = window_ms ? window_ms : 1;
	d->writers_waiting = writers_waiting;
	d->idle_windows = 0;
	if (!writers_waiting && elapsed_ms / d->window_ms >= 2)
		d->idle_windows = elapsed_ms / d->window_ms - 1;
	d->elapsed_ms = elapsed_ms - d->idle_windows * d->window_ms;
}

/**
 * pa_time_signal_delta - window delta of a [1] time signal (#3)
 * @total: cumulative value now, the still-open interval included
 *         (pipe_adapt_time_signals())
 * @snap: the same value at the previous decision
 * @open_gap: the pipe was in that state when the previous tick ended, i.e.
 *            before the call that is deciding now (pipe_adapt_time_signals())
 * @d: this window, after pa_delta_set_time()
 *
 * Idle windows are a gap without I/O, and with no I/O nothing changes the
 * state: the pipe spent all of them in the state it had before the gap. If
 * that state was open, the whole gap is in @total. elapsed_ms leaves the
 * idle windows out, so take them out here as well (#3); otherwise the ratio
 * would go past 100% right after an idle gap. The state at decision time
 * must not be used for this: the call that ends the gap is already in it.
 * A write into an empty pipe closes "empty" with the gap still in @total,
 * and a read that drains the pipe opens it with no gap in @total.
 *
 * With a writer blocked there are no idle windows and the delta is used as
 * it is. The result is capped at the active window: the ns clock and the
 * jiffies window can differ by a tick.
 */
static inline u64 pa_time_signal_delta(u64 total, u64 snap, bool open_gap,
				       const struct pa_delta *d)
{
	u64 v = total > snap ? total - snap : 0;
	u64 idle = (u64)d->idle_windows * d->window_ms * NSEC_PER_MSEC;
	u64 cap = (u64)d->elapsed_ms * NSEC_PER_MSEC;

	if (open_gap)
		v = v > idle ? v - idle : 0;
	return v < cap ? v : cap;
}

static inline u32 pa_s2_period(struct pa_policy_state *ps,
			       const struct pa_params *pp)
{
	if (!ps->s2_t)
		ps->s2_t = pa_windows(pa_param(pp, 2, PA_S2_T_MS),
				      pp->window_ms);
	return ps->s2_t;
}

/* ---- S3 history ------------------------------------------------------ */

static inline u32 pa_s3_bucket_windows(const struct pa_params *pp)
{
	u32 h = pa_windows(pa_param(pp, 2, PA_S3_H_MS), pp->window_ms);
	u32 b = (h + PA_S3_BUCKETS - 1) / PA_S3_BUCKETS;

	return b ? b : 1;
}

static inline void pa_s3_rotate(struct pa_policy_state *ps)
{
	ps->s3_win = 0;
	ps->s3_idx = (ps->s3_idx + 1) % PA_S3_BUCKETS;
	ps->s3_max[ps->s3_idx] = 0;
	if (ps->s3_filled < PA_S3_BUCKETS)
		ps->s3_filled++;
}

static inline void pa_s3_push(struct pa_policy_state *ps, u32 occ,
			      const struct pa_params *pp)
{
	u32 per = pa_s3_bucket_windows(pp);

	if (occ > ps->s3_max[ps->s3_idx])
		ps->s3_max[ps->s3_idx] = pa_u16(occ);
	if (++ps->s3_win >= per)
		pa_s3_rotate(ps);
}

/* Same result as pa_s3_push(ps, 0, pp) @idle times, in bounded time. */
static inline void pa_s3_push_idle(struct pa_policy_state *ps, u32 idle,
				   const struct pa_params *pp)
{
	u32 per = pa_s3_bucket_windows(pp);
	u32 left = ps->s3_win < per ? per - ps->s3_win : 1;
	u32 full, i;

	if (idle < left) {
		ps->s3_win += idle;
		return;
	}
	idle -= left;
	pa_s3_rotate(ps);
	full = idle / per;
	/* After PA_S3_BUCKETS rotations every bucket is 0; skip the rest. */
	if (full > PA_S3_BUCKETS)
		full = PA_S3_BUCKETS + full % PA_S3_BUCKETS;
	for (i = 0; i < full; i++)
		pa_s3_rotate(ps);
	ps->s3_win = idle % per;
}

static inline u32 pa_s3_target(const struct pa_policy_state *ps, u32 cur,
			       u32 occ_now, const struct pa_params *pp)
{
	u32 i, peak = occ_now;
	u64 want;

	/* Needs a full history before it may move (simulation: waits 5 s). */
	if (ps->s3_filled < PA_S3_BUCKETS)
		return cur;
	for (i = 0; i < PA_S3_BUCKETS; i++)
		if (ps->s3_max[i] > peak)
			peak = ps->s3_max[i];
	want = ((u64)peak * pa_param(pp, 3, PA_S3_HEADROOM_PERMILLE) + 999) /
		1000;
	if (want >= cur)	/* also keeps the u32 cast below exact */
		return cur;
	want = pa_roundup_pow2(want ? (u32)want : 1);
	return want < cur ? (u32)want : cur;
}

/*
 * Add @idle windows to a counter that fires every @period windows.
 * Returns how many times it fired and leaves the remainder in @count.
 * 32-bit only: no 64-bit division in the kernel.
 */
static inline u32 pa_replay(u32 *count, u32 idle, u32 period)
{
	u32 steps = *count / period + idle / period;
	u32 rem = *count % period + idle % period;	/* < 2 * period */

	if (rem >= period) {
		rem -= period;
		steps++;
	}
	*count = rem;
	return steps;
}

/* ---- idle catch-up: the selected shrink condition replays idle windows - */

static inline u32 pa_catch_up(struct pa_policy_state *ps, u32 shrink,
			      u32 cur, u32 idle, const struct pa_params *pp)
{
	u32 steps;

	if (!idle)
		return cur;
	switch (shrink) {
	case PA_SHRINK_S1:
		/* idle windows have occ_max = 0 < cap/D */
		steps = pa_replay(&ps->s1_low, idle, pa_param(pp, 2, PA_S1_K));
		return pa_shift_down(cur, steps);
	case PA_SHRINK_S2:
		steps = pa_replay(&ps->s2_quiet, idle, pa_s2_period(ps, pp));
		if (steps)
			ps->s2_armed = 1;
		return pa_shift_down(cur, steps);
	case PA_SHRINK_S3:
		pa_s3_push_idle(ps, idle, pp);
		return cur;	/* the active window decides from it */
	default:
		return cur;	/* shrink off: no idle shrink either (#8) */
	}
}

/* ---- grow conditions: +1 grow, -1 revert (G5 only), 0 none ----------- */

static inline bool pa_g3(const struct pa_delta *d, const struct pa_params *pp)
{
	u32 theta = pa_param(pp, 0, PA_G3_THETA_PERMILLE);
	u32 theta_r = pa_param(pp, 1, PA_G3_THETA_R_PERMILLE);

	return pa_ratio_ge(d->full_wait_ns, theta, d->elapsed_ms) &&
		pa_ratio_ge(d->empty_ns, theta_r, d->elapsed_ms);
}

static inline bool pa_g4(const struct pa_delta *d, const struct pa_params *pp)
{
	u32 x = pa_param(pp, 0, PA_G4_X_PERMILLE);

	return d->full_waits > 0 &&
		pa_ratio_ge(d->below_half_ns, x, d->elapsed_ms);
}

static inline int pa_grow_eval(struct pa_policy_state *ps, u32 grow,
			       const struct pa_delta *d,
			       const struct pa_params *pp)
{
	switch (grow) {
	case PA_GROW_G1:
		return d->full_waits >= pa_param(pp, 0, PA_G1_N);
	case PA_GROW_G2:
		return d->full_waits > 0 && d->empty_waits > d->full_waits;
	case PA_GROW_G3:
		return pa_g3(d, pp);
	case PA_GROW_G4:
		return pa_g4(d, pp);
	case PA_GROW_G5:
		if (ps->g5_phase == PA_G5_VERIFY) {
			u64 gain = 1000 + pa_param(pp, 0, PA_G5_GAIN_PERMILLE);
			bool ok;

			ps->g5_acc_bytes += d->bytes_out;
			ps->g5_acc_ms = pa_add_sat(ps->g5_acc_ms,
						   d->elapsed_ms);
			if (++ps->g5_verified < PA_G5_VERIFY_WINDOWS)
				return 0;
			/* acc/acc_ms >= base/base_ms * gain/1000 */
			ok = pa_mul_ge(ps->g5_acc_bytes,
				       (u64)ps->g5_base_ms * 1000ULL,
				       ps->g5_base_bytes,
				       (u64)ps->g5_acc_ms * gain);
			ps->g5_phase = PA_G5_IDLE;
			if (ok) {
				ps->g5_backoff = 0;
				ps->g5_revert = 0;	/* keep this size */
				return 0;
			}
			if (!ps->g5_backoff)
				ps->g5_backoff = pa_windows(
					pa_param(pp, 1, PA_G5_COOLDOWN_MS),
					pp->window_ms);
			ps->g5_cooldown = ps->g5_backoff;
			ps->g5_backoff = pa_double(ps->g5_backoff);
			return -1;	/* revert, pending until applied */
		}
		if (ps->g5_cooldown) {
			ps->g5_cooldown--;
			return 0;
		}
		if (ps->g5_revert) {
			/*
			 * The cooldown is over and the revert still could
			 * not be applied. Do not grow on top of a size that
			 * failed: measure it again against the same
			 * baseline, and only a pass makes it the new start.
			 */
			ps->g5_phase = PA_G5_VERIFY;
			ps->g5_acc_bytes = 0;
			ps->g5_acc_ms = 0;
			ps->g5_verified = 0;
			return 0;
		}
		if (!d->full_waits)
			return 0;
		ps->g5_base_bytes = d->bytes_out;
		ps->g5_base_ms = d->elapsed_ms ? d->elapsed_ms : 1;
		ps->g5_phase = PA_G5_REQUESTED;
		return 1;
	default:
		return 0;
	}
}

/* ---- shrink conditions ----------------------------------------------- */

/*
 * Record the active window in the shrink condition's history. Runs every
 * window, including grow and hold windows, so a burst that triggers a grow
 * still counts as recent activity (S2 full, S3 peak).
 */
static inline void pa_shrink_observe(struct pa_policy_state *ps, u32 shrink,
				     const struct pa_delta *d, u32 cur,
				     const struct pa_params *pp)
{
	switch (shrink) {
	case PA_SHRINK_S1:
		if ((u64)d->occ_max * pa_param(pp, 3, PA_S1_DIV) < cur)
			ps->s1_low = pa_inc(ps->s1_low);
		else
			ps->s1_low = 0;
		break;
	case PA_SHRINK_S2:
		pa_s2_period(ps, pp);
		/* a writer still blocked has not recorded its wait yet */
		if (d->full_waits || d->writers_waiting)
			ps->s2_quiet = 0;
		else
			ps->s2_quiet = pa_inc(ps->s2_quiet);
		break;
	case PA_SHRINK_S3:
		pa_s3_push(ps, d->occ_max, pp);
		break;
	default:
		break;
	}
}

/* Decide from the recorded history: target <= cur. */
static inline u32 pa_shrink_target(struct pa_policy_state *ps, u32 shrink,
				   const struct pa_delta *d, u32 cur,
				   const struct pa_params *pp)
{
	switch (shrink) {
	case PA_SHRINK_S1:
		if (ps->s1_low < pa_param(pp, 2, PA_S1_K))
			return cur;
		ps->s1_low = 0;
		return pa_shift_down(cur, 1);
	case PA_SHRINK_S2:
		if (ps->s2_quiet < pa_s2_period(ps, pp))
			return cur;
		ps->s2_quiet = 0;
		ps->s2_armed = 1;
		return pa_shift_down(cur, 1);
	case PA_SHRINK_S3:
		return pa_s3_target(ps, cur, d->occ_now, pp);
	default:
		return cur;
	}
}

/*
 * Notice a resize that happened after the previous decision, including a
 * partial shrink (#8). Returns true when this window is the post-resize hold
 * window (simulation: keep a new size for at least one window).
 */
static inline bool pa_note_result(struct pa_policy_state *ps, u32 cur)
{
	u32 prev = ps->prev_slots;
	bool changed = prev && cur != prev;

	if (ps->g5_revert && cur <= ps->g5_revert) {
		/* the pending revert was applied, by whichever request */
		ps->g5_revert = 0;
		if (ps->g5_phase == PA_G5_VERIFY)
			ps->g5_phase = PA_G5_IDLE;
	}
	if (ps->g5_phase == PA_G5_REQUESTED) {
		if (changed && cur > prev) {
			ps->g5_phase = PA_G5_VERIFY;
			ps->g5_acc_bytes = 0;
			ps->g5_acc_ms = 0;
			ps->g5_verified = 0;
		} else {
			ps->g5_phase = PA_G5_IDLE;	/* denied or deferred */
		}
	}
	if (!changed)
		return false;
	if (cur < prev) {
		ps->s1_low = 0;		/* any shrink counts as success */
		ps->s2_quiet = 0;
	} else if (ps->s2_armed) {
		/* S2: growing again after an S2 shrink doubles T */
		ps->s2_t = pa_double(ps->s2_t);
		ps->s2_armed = 0;
	}
	return true;
}

/**
 * pa_policy_decide - one window's decision
 * @ps: per-pipe policy state
 * @d: the window's delta
 * @grow: grow index, @shrink: shrink index
 * @pp: parameters
 *
 * Returns the wanted capacity in slots, a power of two >= 1. The caller's
 * constraint stage clamps it; the policy never clamps to min/max.
 * Grow wins when grow and shrink are both true (handoff 2 §1-4).
 */
static inline u32 pa_policy_decide(struct pa_policy_state *ps,
				   const struct pa_delta *d, u32 grow,
				   u32 shrink, const struct pa_params *pp)
{
	u32 cur = d->cur_slots ? d->cur_slots : 1;
	u32 base;
	int g;

	if (pa_note_result(ps, cur)) {
		/*
		 * Hold window: keep the new size for one window. This is
		 * also the window G5 skips before measuring. The shrink
		 * history still records it.
		 */
		ps->prev_slots = cur;
		pa_shrink_observe(ps, shrink, d, cur, pp);
		return cur;
	}
	ps->prev_slots = cur;

	if (d->idle_windows && grow == PA_GROW_G5 &&
	    ps->g5_phase == PA_G5_VERIFY)
		ps->g5_phase = PA_G5_IDLE;	/* idle broke the measurement */
	if (grow == PA_GROW_G5 && ps->g5_cooldown) {
		u32 c = ps->g5_cooldown;

		ps->g5_cooldown = c > d->idle_windows ?
			c - d->idle_windows : 0;
	}
	base = pa_catch_up(ps, shrink, cur, d->idle_windows, pp);
	pa_shrink_observe(ps, shrink, d, base, pp);

	g = pa_grow_eval(ps, grow, d, pp);
	if (g > 0)
		return base < (1U << 30) ? base * 2 : base;
	if (g < 0 && !ps->g5_revert)
		ps->g5_revert = pa_shift_down(base, 1);
	if (grow == PA_GROW_G5 && ps->g5_revert) {
		/*
		 * A grow that failed verification is not undone yet. [4]
		 * defers a shrink below the occupancy, and a pipe that is
		 * kept full stays above it for a long time, so one request
		 * is not enough: ask again every window until it is applied
		 * (PR #20: tar | gzip kept every failed grow and ended at
		 * the maximum).
		 */
		u32 t = pa_shrink_target(ps, shrink, d, base, pp);

		return t < ps->g5_revert ? t : ps->g5_revert;
	}
	if (grow == PA_GROW_G5 && ps->g5_phase == PA_G5_VERIFY)
		return base;		/* no shrink while verifying */
	return pa_shrink_target(ps, shrink, d, base, pp);
}

#endif /* PA_POLICY_IMPL */
#endif /* _LINUX_PIPE_ADAPT_POLICY_H */
