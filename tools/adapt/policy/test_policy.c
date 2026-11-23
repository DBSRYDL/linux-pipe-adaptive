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
	test_g5_denied();
	test_partial_shrink();
	test_fuzz_pow2();
	printf("%s: %d checks, %d failures\n",
	       failures ? "FAIL" : "PASS", checks, failures);
	return failures ? 1 : 0;
}
