// SPDX-License-Identifier: GPL-2.0
/*
 * Userspace unit tests for the [2] decision policy. Compiles the same
 * header the kernel uses (include/linux/pipe_adapt_policy.h).
 *
 *   make -C tools/adapt/policy test
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PA_POLICY_IMPL
#include "../../../include/linux/pipe_adapt_policy.h"

static int failures, checks;

#define CHECK(cond, ...) do {						\
	checks++;							\
	if (!(cond)) {							\
		failures++;						\
		printf("FAIL %s:%d: ", __func__, __LINE__);		\
		printf(__VA_ARGS__);					\
		printf("\n");						\
	}								\
} while (0)

static struct pa_params params(void)
{
	struct pa_params pp;

	memset(&pp, 0, sizeof(pp));
	pp.window_ms = 100;
	return pp;
}

/* A busy window with no signal, at capacity cur. */
static struct pa_delta win(unsigned int cur)
{
	struct pa_delta d;

	memset(&d, 0, sizeof(d));
	d.elapsed_ms = 100;
	d.window_ms = 100;
	d.cur_slots = cur;
	d.occ_max = cur;	/* "full enough" so S1 does not count it low */
	return d;
}

static unsigned int decide(struct pa_policy_state *ps, struct pa_delta *d,
			   unsigned int g, unsigned int s,
			   const struct pa_params *pp)
{
	return pa_policy_decide(ps, d, g, s, pp);
}

static void test_g1(void)
{
	struct pa_params pp = params();
	struct pa_policy_state ps = { 0 };
	struct pa_delta d = win(16);

	d.full_waits = 1;
	CHECK(decide(&ps, &d, PA_GROW_G1, 0, &pp) == 16, "1 full: keep");
	d.full_waits = 2;
	CHECK(decide(&ps, &d, PA_GROW_G1, 0, &pp) == 32, "2 full: grow");

	pp.p[0] = 3;	/* N = 3 */
	memset(&ps, 0, sizeof(ps));
	CHECK(decide(&ps, &d, PA_GROW_G1, 0, &pp) == 16, "N=3, 2 full: keep");
}

static void test_g2(void)
{
	struct pa_params pp = params();
	struct pa_policy_state ps = { 0 };
	struct pa_delta d = win(16);

	d.full_waits = 1;
	d.empty_waits = 2;
	CHECK(decide(&ps, &d, PA_GROW_G2, 0, &pp) == 32, "reader > full: grow");
	memset(&ps, 0, sizeof(ps));
	d.empty_waits = 1;
	CHECK(decide(&ps, &d, PA_GROW_G2, 0, &pp) == 16,
	      "reader == full: keep");
	memset(&ps, 0, sizeof(ps));
	d.full_waits = 0;
	d.empty_waits = 9;
	CHECK(decide(&ps, &d, PA_GROW_G2, 0, &pp) == 16, "no full: keep");
}

static void test_g3_g4_need_signals(void)
{
	struct pa_params pp = params();
	struct pa_policy_state ps = { 0 };
	struct pa_delta d = win(16);

	/* 10% writer wait, but no empty-time signal yet */
	d.full_waits = 5;
	d.full_wait_ns = 10000000;
	CHECK(decide(&ps, &d, PA_GROW_G3, 0, &pp) == 16,
	      "G3 without empty_ns: keep");
	d.empty_ns = 5000000;	/* 5% */
	CHECK(decide(&ps, &d, PA_GROW_G3, 0, &pp) == 32,
	      "G3 2%%/5%%: grow");
	memset(&ps, 0, sizeof(ps));
	d.full_wait_ns = 1999999 - 1;	/* < 2% */
	CHECK(decide(&ps, &d, PA_GROW_G3, 0, &pp) == 16, "G3 < 2%%: keep");

	memset(&ps, 0, sizeof(ps));
	d.below_half_ns = 9999999;	/* < 10% */
	CHECK(decide(&ps, &d, PA_GROW_G4, 0, &pp) == 16, "G4 < 10%%: keep");
	d.below_half_ns = 10000000;
	CHECK(decide(&ps, &d, PA_GROW_G4, 0, &pp) == 32, "G4 10%%: grow");
	memset(&ps, 0, sizeof(ps));
	d.full_waits = 0;
	CHECK(decide(&ps, &d, PA_GROW_G4, 0, &pp) == 16, "G4 no full: keep");
}

static void test_hold_after_resize(void)
{
	struct pa_params pp = params();
	struct pa_policy_state ps = { 0 };
	struct pa_delta d = win(16);

	d.full_waits = 5;
	CHECK(decide(&ps, &d, PA_GROW_G1, 0, &pp) == 32, "grow");
	d.cur_slots = 32;
	CHECK(decide(&ps, &d, PA_GROW_G1, 0, &pp) == 32, "hold one window");
	CHECK(decide(&ps, &d, PA_GROW_G1, 0, &pp) == 64, "then grow again");
}

static void test_s1(void)
{
	struct pa_params pp = params();
	struct pa_policy_state ps = { 0 };
	struct pa_delta d = win(64);
	unsigned int i, t = 0;

	d.occ_max = 15;	/* < 64/4 */
	for (i = 1; i <= 9; i++) {
		t = decide(&ps, &d, 0, PA_SHRINK_S1, &pp);
		CHECK(t == 64, "window %u: keep", i);
	}
	t = decide(&ps, &d, 0, PA_SHRINK_S1, &pp);
	CHECK(t == 32, "10th low window: halve (got %u)", t);

	memset(&ps, 0, sizeof(ps));
	d.occ_max = 16;	/* == cap/4 is not low */
	for (i = 0; i < 20; i++)
		t = decide(&ps, &d, 0, PA_SHRINK_S1, &pp);
	CHECK(t == 64, "occ = cap/4 never shrinks");
}

static void test_s1_catch_up(void)
{
	struct pa_params pp = params();
	struct pa_policy_state ps = { 0 };
	struct pa_delta d = win(256);
	unsigned int t;

	d.idle_windows = 25;	/* 25 idle + this (low) active window */
	d.occ_max = 0;
	t = decide(&ps, &d, 0, PA_SHRINK_S1, &pp);
	CHECK(t == 64, "25 idle windows, K=10: two halvings (got %u)", t);
	CHECK(ps.s1_low == 6, "remainder 5 + active window (got %u)",
	      ps.s1_low);

	memset(&ps, 0, sizeof(ps));
	t = decide(&ps, &d, 0, PA_SHRINK_OFF, &pp);
	CHECK(t == 256, "shrink off: no idle shrink (#8)");

	memset(&ps, 0, sizeof(ps));
	d.idle_windows = 1000;
	t = decide(&ps, &d, 0, PA_SHRINK_S1, &pp);
	CHECK(t == 1, "long idle bottoms out at 1 slot, [4] clamps to min");
}

static void test_grow_wins(void)
{
	struct pa_params pp = params();
	struct pa_policy_state ps = { 0 };
	struct pa_delta d = win(64);
	unsigned int i, t = 0;

	d.occ_max = 1;
	for (i = 0; i < 9; i++)
		decide(&ps, &d, PA_GROW_G1, PA_SHRINK_S1, &pp);
	d.full_waits = 3;	/* 10th low window, but full too */
	t = decide(&ps, &d, PA_GROW_G1, PA_SHRINK_S1, &pp);
	CHECK(t == 128, "grow and shrink both true: grow (got %u)", t);
}

static void test_s2(void)
{
	struct pa_params pp = params();
	struct pa_policy_state ps = { 0 };
	struct pa_delta d = win(64);
	unsigned int i, t = 0;

	for (i = 1; i <= 9; i++)
		decide(&ps, &d, PA_GROW_G1, PA_SHRINK_S2, &pp);
	t = decide(&ps, &d, PA_GROW_G1, PA_SHRINK_S2, &pp);
	CHECK(t == 32, "T=1 s without full: halve (got %u)", t);
	CHECK(ps.s2_armed, "armed after S2 shrink");

	d.cur_slots = 32;	/* shrink happened: hold */
	decide(&ps, &d, PA_GROW_G1, PA_SHRINK_S2, &pp);
	d.full_waits = 2;
	t = decide(&ps, &d, PA_GROW_G1, PA_SHRINK_S2, &pp);
	CHECK(t == 64, "regrow");
	d.cur_slots = 64;
	d.full_waits = 0;
	decide(&ps, &d, PA_GROW_G1, PA_SHRINK_S2, &pp);	/* hold */
	CHECK(ps.s2_t == 20, "regrow after S2 shrink doubles T (got %u)",
	      ps.s2_t);
}

static void test_s3(void)
{
	struct pa_params pp = params();
	struct pa_policy_state ps = { 0 };
	struct pa_delta d = win(256);
	unsigned int i, t = 0;

	d.occ_max = 20;
	for (i = 1; i < 50; i++) {
		t = decide(&ps, &d, 0, PA_SHRINK_S3, &pp);
		CHECK(t == 256, "history not full at %u", i);
	}
	t = decide(&ps, &d, 0, PA_SHRINK_S3, &pp);
	CHECK(t == 32, "5 s history, peak 20 -> pow2(25) = 32 (got %u)", t);

	/* idle long enough to clear the history: only the live window counts */
	d.cur_slots = 32;
	decide(&ps, &d, 0, PA_SHRINK_S3, &pp);	/* hold */
	d.idle_windows = 100;
	d.occ_max = 3;
	d.occ_now = 2;
	t = decide(&ps, &d, 0, PA_SHRINK_S3, &pp);
	CHECK(t == 4, "after idle: pow2(3 * 1.25) = 4 (got %u)", t);
}

/* Regression: the window where grow wins must still enter the S3 history. */
static void test_s3_records_grow_window(void)
{
	struct pa_params pp = params();
	struct pa_policy_state ps = { 0 };
	struct pa_delta d = win(16);
	unsigned int i, t = 0;

	d.occ_max = 1;
	for (i = 0; i < 50; i++)	/* fill the 5 s history */
		decide(&ps, &d, PA_GROW_G2, PA_SHRINK_S3, &pp);
	d.occ_max = 16;
	d.full_waits = 1;
	d.empty_waits = 5;
	t = decide(&ps, &d, PA_GROW_G2, PA_SHRINK_S3, &pp);
	CHECK(t == 32, "burst: G2 grows (got %u)", t);
	d = win(32);
	d.occ_max = 1;
	decide(&ps, &d, PA_GROW_G2, PA_SHRINK_S3, &pp);	/* hold */
	for (i = 0; i < 10; i++) {
		t = decide(&ps, &d, PA_GROW_G2, PA_SHRINK_S3, &pp);
		CHECK(t == 32, "burst peak 16 is in history: keep (got %u)", t);
	}
}

/* Regression: a full in a grow window resets the S2 quiet time. */
static void test_s2_sees_grow_window(void)
{
	struct pa_params pp = params();
	struct pa_policy_state ps = { 0 };
	struct pa_delta d = win(16);
	unsigned int i;

	for (i = 0; i < 9; i++)
		decide(&ps, &d, PA_GROW_G1, PA_SHRINK_S2, &pp);
	d.full_waits = 2;
	decide(&ps, &d, PA_GROW_G1, PA_SHRINK_S2, &pp);	/* grow */
	CHECK(ps.s2_quiet == 0, "full in grow window resets S2 (got %u)",
	      ps.s2_quiet);
}

static void test_g5_success_and_revert(void)
{
	struct pa_params pp = params();
	struct pa_policy_state ps = { 0 };
	struct pa_delta d = win(16);
	unsigned int t, i;

	d.full_waits = 1;
	d.bytes_out = 1000000;
	t = decide(&ps, &d, PA_GROW_G5, 0, &pp);
	CHECK(t == 32 && ps.g5_phase == PA_G5_REQUESTED, "full: grow");
	d.cur_slots = 32;
	t = decide(&ps, &d, PA_GROW_G5, 0, &pp);
	CHECK(t == 32 && ps.g5_phase == PA_G5_VERIFY, "skip one window");
	d.bytes_out = 1100000;	/* +10% */
	decide(&ps, &d, PA_GROW_G5, 0, &pp);
	t = decide(&ps, &d, PA_GROW_G5, 0, &pp);
	CHECK(t == 32 && ps.g5_phase == PA_G5_IDLE, "+10%%: keep (got %u)", t);

	/* next step fails verification: +1% */
	d.bytes_out = 1000000;
	t = decide(&ps, &d, PA_GROW_G5, 0, &pp);
	CHECK(t == 64, "grow again");
	d.cur_slots = 64;
	decide(&ps, &d, PA_GROW_G5, 0, &pp);	/* hold / skip */
	d.bytes_out = 1010000;
	decide(&ps, &d, PA_GROW_G5, 0, &pp);
	t = decide(&ps, &d, PA_GROW_G5, 0, &pp);
	CHECK(t == 32, "+1%%: revert (got %u)", t);
	CHECK(ps.g5_cooldown == 10 && ps.g5_backoff == 20,
	      "cooldown 1 s, backoff doubles (got %u/%u)",
	      ps.g5_cooldown, ps.g5_backoff);
	d.cur_slots = 32;
	decide(&ps, &d, PA_GROW_G5, 0, &pp);	/* hold */
	for (i = 0; i < 10; i++) {
		t = decide(&ps, &d, PA_GROW_G5, 0, &pp);
		CHECK(t == 32, "cooldown window %u: no grow", i);
	}
	t = decide(&ps, &d, PA_GROW_G5, 0, &pp);
	CHECK(t == 64, "after cooldown: grow (got %u)", t);
}

/*
 * PR #20, W6 tar | gzip: the pipe stays full, so [4] defers the revert.
 * The request must be repeated and no grow may start from the failed size.
 */
static void test_g5_revert_stays_pending(void)
{
	struct pa_params pp = params();
	struct pa_policy_state ps = { 0 };
	struct pa_delta d = win(16);
	unsigned int t, i;

	d.full_waits = 1;
	d.bytes_out = 1000000;
	decide(&ps, &d, PA_GROW_G5, 0, &pp);		/* grow to 32 */
	d.cur_slots = 32;
	decide(&ps, &d, PA_GROW_G5, 0, &pp);		/* hold */
	decide(&ps, &d, PA_GROW_G5, 0, &pp);		/* verify 1 */
	t = decide(&ps, &d, PA_GROW_G5, 0, &pp);	/* verify 2: +0% */
	CHECK(t == 16 && ps.g5_revert == 16, "fail: revert (got %u)", t);

	/* deferred: the size stays 32 through the whole cooldown */
	for (i = 0; i < 10; i++) {
		t = decide(&ps, &d, PA_GROW_G5, 0, &pp);
		CHECK(t == 16, "cooldown window %u: ask again (got %u)", i, t);
	}
	/* cooldown over: measure 32 again instead of growing to 64 */
	t = decide(&ps, &d, PA_GROW_G5, 0, &pp);
	CHECK(t == 16 && ps.g5_phase == PA_G5_VERIFY,
	      "no grow from a failed size (got %u)", t);
	decide(&ps, &d, PA_GROW_G5, 0, &pp);
	t = decide(&ps, &d, PA_GROW_G5, 0, &pp);
	CHECK(t == 16 && ps.g5_revert == 16 && ps.g5_cooldown == 20,
	      "fails again: still pending, cooldown doubled (got %u/%u)", t,
	      ps.g5_cooldown);

	/* the revert is applied at last */
	d.cur_slots = 16;
	t = decide(&ps, &d, PA_GROW_G5, 0, &pp);
	CHECK(t == 16 && !ps.g5_revert, "applied: hold, nothing pending");
	for (i = 0; i < 20; i++) {
		t = decide(&ps, &d, PA_GROW_G5, 0, &pp);
		CHECK(t == 16, "cooldown goes on at 16 (window %u)", i);
	}
	t = decide(&ps, &d, PA_GROW_G5, 0, &pp);
	CHECK(t == 32, "after the cooldown: grow from 16 (got %u)", t);
}

/* The load changed while the revert was pending: the size is accepted. */
static void test_g5_pending_revert_reverified(void)
{
	struct pa_params pp = params();
	struct pa_policy_state ps = { 0 };
	struct pa_delta d = win(16);
	unsigned int t, i;

	d.full_waits = 1;
	d.bytes_out = 1000000;
	decide(&ps, &d, PA_GROW_G5, 0, &pp);
	d.cur_slots = 32;
	for (i = 0; i < 3; i++)
		t = decide(&ps, &d, PA_GROW_G5, 0, &pp);
	CHECK(t == 16 && ps.g5_revert == 16, "fail: revert pending");
	d.bytes_out = 1100000;			/* now +10% over the baseline */
	for (i = 0; i < 10; i++)
		decide(&ps, &d, PA_GROW_G5, 0, &pp);	/* cooldown */
	decide(&ps, &d, PA_GROW_G5, 0, &pp);		/* starts measuring */
	decide(&ps, &d, PA_GROW_G5, 0, &pp);
	t = decide(&ps, &d, PA_GROW_G5, 0, &pp);
	CHECK(t == 32 && !ps.g5_revert && !ps.g5_backoff,
	      "passes: 32 is kept (got %u)", t);
	t = decide(&ps, &d, PA_GROW_G5, 0, &pp);
	CHECK(t == 64, "and G5 grows from it again (got %u)", t);
}

/* While a revert is pending the shrink condition may ask for less. */
static void test_g5_pending_revert_and_shrink(void)
{
	struct pa_params pp = params();
	struct pa_policy_state ps = { 0 };
	struct pa_delta d = win(64);
	unsigned int t;

	ps.prev_slots = 64;
	ps.g5_revert = 32;
	ps.g5_cooldown = 5;
	d.occ_max = 1;
	d.idle_windows = 25;		/* S1: two halvings while idle */
	t = decide(&ps, &d, PA_GROW_G5, PA_SHRINK_S1, &pp);
	CHECK(t == 16, "idle shrink below the revert size (got %u)", t);
	d.idle_windows = 0;
	d.cur_slots = 16;
	decide(&ps, &d, PA_GROW_G5, PA_SHRINK_S1, &pp);
	CHECK(!ps.g5_revert, "a shrink past the revert size clears it");
}

static void test_g5_denied(void)
{
	struct pa_params pp = params();
	struct pa_policy_state ps = { 0 };
	struct pa_delta d = win(256);
	unsigned int t;

	d.full_waits = 1;
	t = decide(&ps, &d, PA_GROW_G5, 0, &pp);
	CHECK(t == 512, "asks to grow past max");
	t = decide(&ps, &d, PA_GROW_G5, 0, &pp);	/* still 256: denied */
	CHECK(t == 512 && ps.g5_phase == PA_G5_REQUESTED,
	      "denied grow resets and retries (got %u)", t);
}

static void test_partial_shrink(void)
{
	struct pa_params pp = params();
	struct pa_policy_state ps = { 0 };
	struct pa_delta d = win(64);

	ps.prev_slots = 64;
	ps.s1_low = 7;
	d.cur_slots = 32;	/* asked for 8, got 32 */
	CHECK(decide(&ps, &d, 0, PA_SHRINK_S1, &pp) == 32,
	      "partial shrink: hold");
	CHECK(ps.s1_low == 0, "partial shrink counts as success (#8)");
}

static void test_fuzz_pow2(void)
{
	struct pa_params pp = params();
	unsigned int g, s, i, cur, t;
	unsigned long seed = 12345;

	for (g = 0; g < PA_GROW_NR; g++) {
		for (s = 0; s < PA_SHRINK_NR; s++) {
			struct pa_policy_state ps = { 0 };

			cur = 16;
			for (i = 0; i < 5000; i++) {
				struct pa_delta d = win(cur);

				seed = seed * 6364136223846793005UL + 1;
				d.full_waits = (seed >> 33) % 4;
				d.empty_waits = (seed >> 40) % 5;
				d.full_wait_ns = (seed >> 20) % 20000000;
				d.empty_ns = (seed >> 24) % 20000000;
				d.below_half_ns = (seed >> 28) % 20000000;
				d.bytes_out = (seed >> 16) % 4000000;
				d.occ_max = (seed >> 36) % (cur + 1);
				d.occ_now = d.occ_max;
				d.idle_windows = ((seed >> 50) % 50 == 0) ?
					(seed >> 44) % 80 : 0;
				t = decide(&ps, &d, g, s, &pp);
				CHECK(t >= 1 && !(t & (t - 1)),
				      "G%u S%u: %u not pow2", g, s, t);
				/* emulate [4]: clamp to [16, 256] */
				if (t < 16)
					t = 16;
				if (t > 256)
					t = 256;
				cur = t;
			}
		}
	}
}

/*
 * PR #12 review [P2]: every accepted params/window pair must behave as
 * written, also above 65535 windows (the counters used to be u16).
 */
static struct pa_delta quiet_win(unsigned int cur)
{
	struct pa_delta d = win(cur);

	d.elapsed_ms = 1;
	d.window_ms = 1;
	d.occ_max = 0;
	return d;
}

/* Returns the 1-based window in which the size first changes, 0 if never. */
static unsigned int first_change(unsigned int shrink, int period_param,
				 unsigned int limit, unsigned int *target)
{
	struct pa_params pp = params();
	struct pa_policy_state ps = { 0 };
	struct pa_delta d = quiet_win(64);
	unsigned int i, t;

	pp.window_ms = 1;
	pp.p[2] = period_param;
	for (i = 1; i <= limit; i++) {
		t = decide(&ps, &d, 0, shrink, &pp);
		if (t != 64) {
			*target = t;
			return i;
		}
	}
	*target = 64;
	return 0;
}

static void test_large_params(void)
{
	static const int periods[] = { 65535, 65536, 70000 };
	unsigned int i, t, at;

	for (i = 0; i < 3; i++) {
		at = first_change(PA_SHRINK_S1, periods[i], 80000, &t);
		CHECK(at == (unsigned int)periods[i] && t == 32,
		      "S1 K=%d: shrink at window %u to %u", periods[i], at, t);
		at = first_change(PA_SHRINK_S2, periods[i], 80000, &t);
		CHECK(at == (unsigned int)periods[i] && t == 32,
		      "S2 T=%d ms: shrink at window %u to %u", periods[i], at,
		      t);
	}
	/* S3 H = 400000 ms -> 80000 windows per bucket */
	at = first_change(PA_SHRINK_S3, 400000, 450000, &t);
	CHECK(at == 400000 && t == 1, "S3 H=400000: change at %u to %u", at, t);
	at = first_change(PA_SHRINK_S3, 327675, 400000, &t);
	CHECK(at == 327675 && t == 1, "S3 65535/bucket: change at %u", at);
	at = first_change(PA_SHRINK_S3, 327680, 400000, &t);
	CHECK(at == 327680 && t == 1, "S3 65536/bucket: change at %u", at);
}

static void test_large_idle(void)
{
	struct pa_params pp = params();
	struct pa_policy_state ps = { 0 };
	struct pa_delta d = quiet_win(64);

	pp.window_ms = 1;
	pp.p[2] = 70000;
	d.idle_windows = 69999;	/* + this window = exactly K */
	CHECK(decide(&ps, &d, 0, PA_SHRINK_S1, &pp) == 32, "S1 K-1 idle + 1");
	memset(&ps, 0, sizeof(ps));
	d.idle_windows = 69998;
	CHECK(decide(&ps, &d, 0, PA_SHRINK_S1, &pp) == 64, "S1 one short");
	CHECK(ps.s1_low == 69999, "S1 remainder %u", ps.s1_low);

	memset(&ps, 0, sizeof(ps));
	d.idle_windows = 0xffffffffU;	/* ~49 days idle */
	CHECK(decide(&ps, &d, 0, PA_SHRINK_S1, &pp) == 1, "S1 huge idle");
	memset(&ps, 0, sizeof(ps));
	CHECK(decide(&ps, &d, 0, PA_SHRINK_S2, &pp) == 1, "S2 huge idle");
	memset(&ps, 0, sizeof(ps));
	CHECK(decide(&ps, &d, 0, PA_SHRINK_S3, &pp) == 1, "S3 huge idle");
	CHECK(pa_double(PA_WINDOWS_MAX) == PA_WINDOWS_MAX &&
	      pa_double(PA_WINDOWS_MAX / 2 + 1) == PA_WINDOWS_MAX &&
	      pa_double(3) == 6, "doubling saturates");
	CHECK(pa_inc(PA_WINDOWS_MAX) == PA_WINDOWS_MAX && pa_inc(1) == 2,
	      "increment saturates");
}

static void test_replay_matches_division(void)
{
	unsigned int i, seed = 7;

	for (i = 0; i < 20000; i++) {
		u32 period = (u32)(rand_r(&seed) % 100000) + 1;
		u32 count = (u32)rand_r(&seed) % (2 * period);
		u32 idle = (i & 1) ? (u32)rand_r(&seed) * 2U + 1 :
				     (u32)rand_r(&seed) % (3 * period);
		u64 total = (u64)count + idle;
		u32 c = count, steps = pa_replay(&c, idle, period);

		CHECK(steps == (u32)(total / period) &&
		      c == (u32)(total % period),
		      "replay count=%u idle=%u period=%u", count, idle, period);
	}
}

/* The bounded idle replay must equal pushing a 0 window idle times. */
static void test_s3_idle_matches_loop(void)
{
	unsigned int i, j, seed = 11;

	for (i = 0; i < 5000; i++) {
		struct pa_params pp = params();
		struct pa_policy_state a, b;
		u32 per, idle;

		pp.window_ms = 1;
		pp.p[2] = rand_r(&seed) % 60 + 1;
		per = pa_s3_bucket_windows(&pp);
		memset(&a, 0, sizeof(a));
		for (j = 0; j < (unsigned int)rand_r(&seed) % 80; j++)
			pa_s3_push(&a, rand_r(&seed) % 200, &pp);
		b = a;
		idle = rand_r(&seed) % (4 * PA_S3_BUCKETS * per + 3);
		pa_s3_push_idle(&a, idle, &pp);
		for (j = 0; j < idle; j++)
			pa_s3_push(&b, 0, &pp);
		CHECK(!memcmp(&a, &b, sizeof(a)),
		      "S3 idle replay per=%u idle=%u", per, idle);
	}
}


/*
 * A gap with a writer blocked on a full pipe is not idle: the pipe was full
 * the whole time. Without a waiting writer the same gap is idle windows.
 */
static void test_blocked_writer_is_not_idle(void)
{
	struct pa_params pp = params();
	struct pa_policy_state ps = { 0 };
	struct pa_delta d = win(64);

	pa_delta_set_time(&d, 3000, 100, 0);
	CHECK(d.idle_windows == 29 && d.elapsed_ms == 100,
	      "idle gap: idle=%u elapsed=%u", d.idle_windows, d.elapsed_ms);
	pa_delta_set_time(&d, 3000, 100, 1);
	CHECK(d.idle_windows == 0 && d.elapsed_ms == 3000 &&
	      d.writers_waiting == 1,
	      "blocked gap: idle=%u elapsed=%u", d.idle_windows, d.elapsed_ms);
	pa_delta_set_time(&d, 199, 100, 0);
	CHECK(d.idle_windows == 0 && d.elapsed_ms == 199, "under 2 windows");
	pa_delta_set_time(&d, 200, 100, 0);
	CHECK(d.idle_windows == 1 && d.elapsed_ms == 100, "exactly 2 windows");
	pa_delta_set_time(&d, 5, 0, 0);
	CHECK(d.window_ms == 1 && d.idle_windows == 4, "window 0 is 1 ms");

	/* S1: 3 s with a blocked writer and a full pipe must not shrink ... */
	d = win(64);
	d.occ_now = 0;		/* the reader drained it in one big read */
	pa_delta_set_time(&d, 3000, 100, 1);
	CHECK(decide(&ps, &d, 0, PA_SHRINK_S1, &pp) == 64 && ps.s1_low == 0,
	      "S1 blocked gap keeps 64, low=%u", ps.s1_low);
	/* ... while the same gap without a writer shrinks (29 + 1 windows) */
	memset(&ps, 0, sizeof(ps));
	d.occ_max = 0;
	pa_delta_set_time(&d, 3000, 100, 0);
	CHECK(decide(&ps, &d, 0, PA_SHRINK_S1, &pp) == 8, "S1 idle gap: 64>>3");

	/* S2: a waiting writer counts as full even before its wait ends */
	memset(&ps, 0, sizeof(ps));
	d = win(64);
	pa_delta_set_time(&d, 3000, 100, 1);
	CHECK(decide(&ps, &d, 0, PA_SHRINK_S2, &pp) == 64 && ps.s2_quiet == 0,
	      "S2 blocked gap keeps 64, quiet=%u", ps.s2_quiet);
	memset(&ps, 0, sizeof(ps));
	pa_delta_set_time(&d, 3000, 100, 0);
	CHECK(decide(&ps, &d, 0, PA_SHRINK_S2, &pp) == 8, "S2 idle gap: 64>>3");

	/* S3: the blocked window records the full occupancy */
	memset(&ps, 0, sizeof(ps));
	d = win(64);
	d.occ_now = 0;
	pa_delta_set_time(&d, 6000, 100, 1);
	CHECK(decide(&ps, &d, 0, PA_SHRINK_S3, &pp) == 64, "S3 blocked gap");
}

/*
 * #3: the [1] time signals as [2] sees them. A state that was open before
 * an idle gap also covered the idle windows; those are taken out so the
 * ratio stays within the active window. The flag is the state before the
 * call that ends the gap (the previous tick), not the state at decision
 * time: that call may close the state (A, B, D, E below) or open it (C).
 * Requirement 4: a blocked writer means no idle windows, so nothing is
 * taken out.
 */
static void test_time_signal_delta(void)
{
	const u64 ms = NSEC_PER_MSEC;
	struct pa_delta d = win(64);

	/* busy window: the delta is used as it is */
	pa_delta_set_time(&d, 100, 100, 0);
	CHECK(pa_time_signal_delta(70 * ms, 10 * ms, true, &d) == 60 * ms,
	      "busy, open before");
	CHECK(pa_time_signal_delta(70 * ms, 10 * ms, false, &d) == 60 * ms,
	      "busy, closed before");

	/*
	 * 3 s gap without I/O: 29 idle windows + 100 ms active.
	 * A, B: the pipe is empty for the gap and the write that ends the
	 * gap closes the state before the decision. The gap is in the total
	 * all the same, so it is taken out: 50 ms, not the 100 ms cap.
	 */
	pa_delta_set_time(&d, 3000, 100, 0);
	CHECK(pa_time_signal_delta(2950 * ms, 0, true, &d) == 50 * ms,
	      "idle gap, open in the gap: 2950 - 2900 ms");
	CHECK(pa_time_signal_delta(2000 * ms, 0, true, &d) == 0,
	      "idle gap, open in the gap, less than the idle time: 0");
	/*
	 * C: empty for 61 ms, then data sits in the pipe for the gap and the
	 * read that ends the gap drains it. Open at decision time, but the
	 * gap is not in the total: nothing is taken out, the 61 ms stay.
	 */
	CHECK(pa_time_signal_delta(61 * ms, 0, false, &d) == 61 * ms,
	      "idle gap, closed in the gap: active part kept");
	CHECK(pa_time_signal_delta(2950 * ms, 0, false, &d) == 100 * ms,
	      "idle gap, closed in the gap: only capped at the active window");

	/*
	 * D: empty for the gap; the write that ends it blocks on the full
	 * pipe (the state closes at its wait begin) and is interrupted, so
	 * no writer waits at its tick. 3032 ms since the last decision,
	 * empty for 2990 of them.
	 */
	pa_delta_set_time(&d, 3032, 100, 0);
	CHECK(d.idle_windows == 29 && d.elapsed_ms == 132,
	      "interrupted write: 29 idle windows, 132 ms active");
	CHECK(pa_time_signal_delta(2990 * ms, 0, true, &d) == 90 * ms,
	      "interrupted write: 2990 - 2900 ms");

	/* requirement 4: a blocked writer, no idle windows, no correction */
	pa_delta_set_time(&d, 3000, 100, 1);
	CHECK(d.idle_windows == 0 && d.elapsed_ms == 3000, "blocked: active");
	CHECK(pa_time_signal_delta(2950 * ms, 0, true, &d) == 2950 * ms,
	      "blocked, open: unchanged");
	CHECK(pa_time_signal_delta(3001 * ms, 0, true, &d) == 3000 * ms,
	      "blocked: capped at elapsed_ms (one tick of clock skew)");

	/* 64-bit product: idle_windows near U32_MAX must not wrap */
	d.idle_windows = 0xfffffff0U;
	d.window_ms = 1000;
	d.elapsed_ms = 1000;
	CHECK(pa_time_signal_delta(~0ULL, 0, true, &d) == 1000 * ms,
	      "huge idle: no wrap");
	CHECK(pa_time_signal_delta(5 * ms, 0, true, &d) == 0,
	      "huge idle: floor at 0");

	/* the snapshot is never ahead, but do not wrap if it is */
	pa_delta_set_time(&d, 100, 100, 0);
	CHECK(pa_time_signal_delta(5 * ms, 9 * ms, false, &d) == 0,
	      "total < snap: 0");

	/* G4 sees at most 100% after a gap, never past it */
	{
		struct pa_params pp = params();
		struct pa_policy_state ps = { 0 };

		d = win(16);
		d.full_waits = 1;
		pa_delta_set_time(&d, 3000, 100, 0);
		d.below_half_ns = pa_time_signal_delta(2950 * ms, 0, true, &d);
		CHECK(decide(&ps, &d, PA_GROW_G4, 0, &pp) == 32,
		      "G4 after a gap: 50%% of the active window grows");
	}

	/*
	 * E: at least half full for 95 ms with one full wait, drained, then a
	 * gap that a large write ends, closing "below half". 3005 ms since
	 * the last decision, below half for 2910 of them: 10 ms of the 105 ms
	 * active window, under the 10% line of G4. Judged by the state at
	 * decision time (closed) the gap would stay in: 100%, and a grow.
	 */
	{
		struct pa_params pp = params();
		struct pa_policy_state ps = { 0 };

		d = win(16);
		d.full_waits = 1;
		pa_delta_set_time(&d, 3005, 100, 0);
		CHECK(d.idle_windows == 29 && d.elapsed_ms == 105,
		      "G4 gap: 29 idle windows, 105 ms active");
		d.below_half_ns = pa_time_signal_delta(2910 * ms, 0, true, &d);
		CHECK(d.below_half_ns == 10 * ms, "G4 gap: 2910 - 2900 ms");
		CHECK(decide(&ps, &d, PA_GROW_G4, 0, &pp) == 16,
		      "G4, gap closed by the write that ends it: no grow");

		memset(&ps, 0, sizeof(ps));
		d.below_half_ns = pa_time_signal_delta(2910 * ms, 0, false, &d);
		CHECK(d.below_half_ns == 105 * ms,
		      "G4 gap: left in, the cap is all that applies");
	}
}


/*
 * PR #12 review [P2]: the G5 throughput comparison cross-multiplies bytes
 * and milliseconds. With a 60 s window and a few GiB/s the u64 product
 * wrapped and an unchanged throughput passed as a gain.
 */
static unsigned int g5_verify(u64 base_bytes, u64 verify_bytes, u32 ms,
			      int gain_permille)
{
	struct pa_params pp = params();
	struct pa_policy_state ps = { 0 };
	struct pa_delta d = win(64);

	pp.window_ms = ms;
	pp.p[0] = gain_permille;
	d.window_ms = ms;
	d.elapsed_ms = ms;
	d.full_waits = 1;
	d.bytes_out = base_bytes;
	if (decide(&ps, &d, PA_GROW_G5, 0, &pp) != 128)
		return 0;
	d.cur_slots = 128;
	d.occ_max = 128;
	d.full_waits = 0;
	d.bytes_out = verify_bytes;
	decide(&ps, &d, PA_GROW_G5, 0, &pp);		/* hold */
	decide(&ps, &d, PA_GROW_G5, 0, &pp);		/* verify 1 */
	return decide(&ps, &d, PA_GROW_G5, 0, &pp);	/* verify 2 */
}

static void test_g5_large_products(void)
{
	static const u64 gib[] = { 1, 128, 140, 1000, 4000000 };
	unsigned int i;

	for (i = 0; i < 5; i++) {
		u64 b = gib[i] << 30;

		CHECK(g5_verify(b, b, 60000, 0) == 64,
		      "%llu GiB/60s, same throughput: revert",
		      (unsigned long long)gib[i]);
		CHECK(g5_verify(b, b + b / 100, 60000, 0) == 64,
		      "%llu GiB/60s, +1%%: revert", (unsigned long long)gib[i]);
		CHECK(g5_verify(b, b + b / 10, 60000, 0) == 128,
		      "%llu GiB/60s, +10%%: keep", (unsigned long long)gib[i]);
	}
	/* exactly at the default +3% threshold, then one byte short */
	CHECK(g5_verify(1000ULL << 30, 1030ULL << 30, 60000, 0) == 128,
	      "+3.0%% is enough");
	CHECK(g5_verify(1000ULL << 30, (1030ULL << 30) - 1, 60000, 0) == 64,
	      "one byte under +3%%: revert");
	/* the largest accepted gain parameter */
	CHECK(g5_verify(1ULL << 40, 1ULL << 41, 60000, 0x7fffffff) == 64,
	      "huge gain parameter: x2 is not enough");
	CHECK(g5_verify(1, 0xffffffffffffULL, 60000, 0x7fffffff) == 128,
	      "huge gain parameter met");
}

__extension__ typedef unsigned __int128 pa_u128;

static void test_mul_ge_matches_int128(void)
{
	unsigned int i, seed = 23;

	for (i = 0; i < 20000; i++) {
		u64 v[4];
		unsigned int j;

		for (j = 0; j < 4; j++) {
			v[j] = ((u64)rand_r(&seed) << 33) ^
				((u64)rand_r(&seed) << 11) ^ rand_r(&seed);
			v[j] >>= rand_r(&seed) % 64;	/* mix magnitudes */
		}
		if (i % 5 == 0) {	/* force equal products */
			v[2] = v[1];
			v[3] = v[0];
		}
		CHECK(pa_mul_ge(v[0], v[1], v[2], v[3]) ==
		      ((pa_u128)v[0] * v[1] >=
		       (pa_u128)v[2] * v[3]),
		      "mul_ge %llu*%llu vs %llu*%llu",
		      (unsigned long long)v[0], (unsigned long long)v[1],
		      (unsigned long long)v[2], (unsigned long long)v[3]);
	}
	CHECK(pa_mul_ge(~0ULL, ~0ULL, ~0ULL, ~0ULL), "max equal");
	CHECK(!pa_mul_ge(~0ULL, ~0ULL - 1, ~0ULL, ~0ULL), "max minus one");
	CHECK(pa_mul_ge(0, 5, 0, 7) && !pa_mul_ge(0, 5, 1, 1), "zero");
}

static void test_ratio_and_headroom_limits(void)
{
	struct pa_params pp = params();
	struct pa_policy_state ps = { 0 };
	struct pa_delta d = win(64);
	unsigned int i;

	/* 20 permille of 100 ms is 2 ms */
	CHECK(pa_ratio_ge(2000000, 20, 100) && !pa_ratio_ge(1999999, 20, 100),
	      "ratio at the threshold");
	CHECK(!pa_ratio_ge(~0ULL, 20, 0), "no elapsed time");
	/* largest permille and window: the product no longer wraps */
	CHECK(!pa_ratio_ge(1ULL << 62, 0x7fffffff, 0xffffffffU),
	      "ratio with huge permille and elapsed");
	CHECK(pa_ratio_ge(~0ULL, 1000, 0xffffffffU), "49 days fully waiting");
	CHECK(pa_add_sat(0xfffffff0U, 0x20) == 0xffffffffU &&
	      pa_add_sat(1, 2) == 3, "saturating add");

	/* S3 with a huge headroom must not wrap into a small target */
	pp.window_ms = 1000;
	pp.p[2] = 5000;
	pp.p[3] = 0x7fffffff;
	d.window_ms = 1000;
	d.elapsed_ms = 1000;
	d.occ_max = 60;
	d.occ_now = 60;
	for (i = 0; i < 8; i++)
		CHECK(decide(&ps, &d, 0, PA_SHRINK_S3, &pp) == 64,
		      "S3 huge headroom keeps 64 (window %u)", i);
}


int main(void)
{
	test_g1();
	test_g2();
	test_g3_g4_need_signals();
	test_hold_after_resize();
	test_s1();
	test_s1_catch_up();
	test_grow_wins();
	test_s2();
	test_s3();
	test_s3_records_grow_window();
	test_s2_sees_grow_window();
	test_g5_success_and_revert();
	test_g5_revert_stays_pending();
	test_g5_pending_revert_reverified();
	test_g5_pending_revert_and_shrink();
	test_g5_denied();
	test_partial_shrink();
	test_fuzz_pow2();
	test_large_params();
	test_large_idle();
	test_replay_matches_division();
	test_s3_idle_matches_loop();
	test_blocked_writer_is_not_idle();
	test_time_signal_delta();
	test_g5_large_products();
	test_mul_ge_matches_int128();
	test_ratio_and_headroom_limits();
	printf("%s: %d checks, %d failures\n",
	       failures ? "FAIL" : "PASS", checks, failures);
	return failures ? 1 : 0;
}
