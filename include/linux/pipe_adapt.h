/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Adaptive pipe sizing: interface between fs/pipe.c and fs/pipe_adapt.c.
 *
 * Every hook below is called with pipe->mutex held unless noted, so the
 * per-pipe signal state needs no atomics. Recording hooks must not sleep or
 * allocate. Tick/resize may allocate
 * under the pipe mutex; no spinlock may be held across them.
 */
#ifndef _LINUX_PIPE_ADAPT_H
#define _LINUX_PIPE_ADAPT_H

#include <linux/jump_label.h>
#include <linux/types.h>
#include <linux/pipe_adapt_policy.h>

#ifdef PIPE_ADAPT_SELFTEST
#include <linux/completion.h>

#define PIPE_ADAPT_TEST_FAIL	1U
#define PIPE_ADAPT_TEST_PAUSE	2U
#define PIPE_ADAPT_TEST_ENTERED	4U
#define PIPE_ADAPT_TEST_TIMEOUT	8U
#endif

struct pipe_inode_info;

enum pipe_adapt_event {
	PA_EV_WRITE,		/* val = bytes written */
	PA_EV_READ,		/* val = bytes read */
	PA_EV_FULL_WAIT,	/* val = wait ns */
	PA_EV_EMPTY_WAIT,	/* val = wait ns */
	PA_EV_EAGAIN,		/* O_NONBLOCK writer hit full, wrote nothing */
	PA_EV_NB_PARTIAL,	/* same, but after a partial write */
	PA_EV_EMPTY_EAGAIN,	/* O_NONBLOCK reader hit empty */
	PA_EV_MERGE,		/* small write merged into the last slot */
};

/**
 * struct pipe_adapt_stats - per-pipe signals, owned by [1]
 *
 * Kind: [cum] cumulative, never reset; [win] per decide window;
 * [max] running maximum over the pipe's lifetime; [time] jiffies of the
 * latest occurrence. Counters wrap; [2] computes window values as
 * unsigned (st - snap), which stays correct across a wrap.
 * "write end" = PA_EV_WRITE at pipe_write() out:, only when ret > 0;
 * "read end" likewise for pipe_read(). "full-wait begin/end" =
 * pipe_adapt_wait_begin/end(PA_EV_FULL_WAIT) around pipe_wait().
 *
 * @bytes_in:      bytes [cum]; write end
 * @bytes_out:     bytes [cum]; read end
 * @full_wait_ns:  ns [cum]; full-wait end (includes mutex re-acquire)
 * @empty_wait_ns: ns [cum]; empty-wait end
 * @full_waits:    count [cum]; full-wait end, one per pipe_wait() call
 * @empty_waits:   count [cum]; empty-wait end, one per pipe_wait() call
 * @eagain:        count [cum]; O_NONBLOCK writer hit full, wrote nothing
 * @occ_max:       slots [win]; max nrbufs seen at window start, write
 *                 end, full-wait begin and EAGAIN. tick() sets it to the
 *                 current nrbufs after a window is decided; clamped to
 *                 the new size by note_resize()
 * @last_full:     [time]; full-wait begin
 * @last_active:   [time]; write end and read end
 *
 * EXPERIMENTAL (#3), may be removed by [1] after the policy simulation;
 * order matches the #3 table and the debug dump columns:
 * @nb_partial:    count [cum]; O_NONBLOCK writer hit full after a
 *                 partial write
 * @empty_eagain:  count [cum]; O_NONBLOCK reader hit empty
 * @write_calls:   count [cum]; write end (calls that moved data)
 * @read_calls:    count [cum]; read end (calls that moved data)
 * @full_rewaits:  count [cum]; full-wait end, pipe still full on wake-up
 * @occ_sum:       slots [cum]; nrbufs added at each write end
 * @occ_samples:   count [cum]; write ends; occ_sum / occ_samples is the
 *                 mean occupancy per write (not time-weighted)
 * @merges:        count [cum]; small write merged into the last slot
 * @max_waiting_writers: writers [max]; waiting_writers at full-wait begin
 * @resizes:       count [cum]; pipe_adapt_note_resize(), every resize incl.
 *                 manual F_SETPIPE_SZ (global grow/shrink_count: auto only)
 * @occ_max_life:  slots [max]; same points as @occ_max, never reset
 * @t_created:     [time]; pipe_adapt_init()
 *
 * Time signals for G3/G4 (#3), also EXPERIMENTAL. A state is sampled at
 * the read end, the write end, every wait begin and note_resize(); time
 * between two samples goes to the state seen at the earlier one, so the
 * error is at most the copy inside one locked call. ktime_get_ns() is read
 * only when the sampled state changes (wait begin reuses its own stamp).
 * Counting starts at the pipe's first sample and pauses while off (#1).
 * Use pipe_adapt_time_signals() to include the still-open interval.
 * @empty_ns:      ns [cum]; time with nrbufs == 0
 * @below_half_ns: ns [cum]; time with nrbufs * 2 < buffers (slots, so the
 *                 line moves with the capacity; empty counts as below)
 * @t_state:       internal: ktime of the last state change, 0 = none yet
 * @ts_on:         internal: pa_enabled_at (0->1 switch) when @t_state was
 *                 taken; an interval from an earlier on period is dropped
 * @state:         internal: PA_TS_* bits sampled at @t_state
 * @gap_state:     internal: @state when the last tick ended. Every read and
 *                 write ends with a tick, so this is the state the pipe sat
 *                 in during a gap without I/O, whatever the call that ends
 *                 the gap does to it (see pipe_adapt_time_signals())
 */
struct pipe_adapt_stats {
	u64 bytes_in, bytes_out;
	u64 full_wait_ns, empty_wait_ns;
	u32 full_waits, empty_waits;
	u32 eagain;
	u32 occ_max;
	unsigned long last_full;
	unsigned long last_active;

	/* EXPERIMENTAL (#3) */
	u32 nb_partial;
	u32 empty_eagain;
	u32 write_calls, read_calls;
	u32 full_rewaits;
	u64 occ_sum;
	u32 occ_samples;
	u32 merges;
	u32 max_waiting_writers;
	u32 resizes;
	u32 occ_max_life;
	unsigned long t_created;

	/* EXPERIMENTAL time signals (#3) */
	u64 empty_ns;
	u64 below_half_ns;
	u64 t_state;
	unsigned long ts_on;
	u8 state;
	u8 gap_state;
};

/* struct pipe_adapt_stats.state bits */
#define PA_TS_EMPTY		1U	/* nrbufs == 0 */
#define PA_TS_BELOW_HALF	2U	/* nrbufs * 2 < buffers */

/*
 * [2] owns: the cumulative fields of struct pipe_adapt_stats at the last
 * decision. Only fields that need a window delta are kept (#3); occ_max is
 * reset per window and timestamps are read directly.
 */
struct pipe_adapt_snap {
	u64 bytes_in, bytes_out;
	u64 full_wait_ns, empty_wait_ns;
	u64 empty_ns, below_half_ns;	/* open interval included */
	u32 full_waits, empty_waits;
	u32 eagain;
};

/**
 * struct pipe_adapt_state - embedded in pipe_inode_info, under pipe->mutex
 * @st:            signals, written by [1]
 * @snap:          cumulative fields of @st at the last decided window;
 *                 [2] owns
 * @pol:           per-pipe policy state; [2] owns
 * @t_last_decide: jiffies when [2] last decided a window; [2] owns.
 *                 tick() sets @st.occ_max to the current occupancy when
 *                 this changes, and resets this to 0 ("first window") on
 *                 the first decision after fs.pipe-adaptive goes 0->1
 * @user_set:      F_SETPIPE_SZ was used, pipe is excluded; [4] owns
 * @test_alloc_flags:  PIPE_ADAPT_SELFTEST only: resize allocation fault
 *                     injection (PIPE_ADAPT_TEST_*)
 * @test_alloc_resume: PIPE_ADAPT_SELFTEST only: releases a paused resize
 */
struct pipe_adapt_state {
	struct pipe_adapt_stats st;
	struct pipe_adapt_snap snap;
	struct pa_policy_state pol;
	unsigned long t_last_decide;
	bool user_set;
	/*
	 * v3 idle reclaim (P0): @reclaim_node links the pipe on the global
	 * pipe list that the reclaim worker walks (under pa_pipes_lock, never
	 * under pipe->mutex). @reclaimed_from is the size before the last idle
	 * reclaim (0 = none); the next grow request jumps back to it
	 * (reactivation, P1). @grow_denied: the last grow request was refused
	 * for the UID budget; the next successful grow counts as a retry.
	 */
	struct list_head reclaim_node;
	unsigned int reclaimed_from;
	bool grow_denied;
#ifdef PIPE_ADAPT_SELFTEST
	atomic_t test_alloc_flags;
	struct completion test_alloc_resume;
#endif
};

void pipe_adapt_init(struct pipe_inode_info *p);	/* no lock needed */
/* v3: put on / take off the reclaim list; may sleep, no pipe lock held. */
void pipe_adapt_register(struct pipe_inode_info *p);
void pipe_adapt_unregister(struct pipe_inode_info *p);

void __pipe_adapt_record(struct pipe_inode_info *p, enum pipe_adapt_event ev,
			 u64 val);
u64 __pipe_adapt_wait_begin(struct pipe_inode_info *p,
			    enum pipe_adapt_event ev);
void __pipe_adapt_wait_end(struct pipe_inode_info *p, enum pipe_adapt_event ev,
			   u64 t0);
void __pipe_adapt_tick(struct pipe_inode_info *p);

/*
 * Single gate for every read/write-path hook below. It is on only while
 * fs.pipe-adaptive=1; pipe_adapt_sysctl() flips it (#1, #9). Stats do not
 * advance while off, so policy code must only use deltas across windows.
 */
DECLARE_STATIC_KEY_FALSE(pipe_adapt_key);

static inline bool pipe_adapt_collecting(void)
{
	return static_branch_unlikely(&pipe_adapt_key);
}

static inline void pipe_adapt_record(struct pipe_inode_info *p,
				     enum pipe_adapt_event ev, u64 val)
{
	if (pipe_adapt_collecting())
		__pipe_adapt_record(p, ev, val);
}

/* Returns 0 when not collecting; wait_end() then ignores the wait. */
static inline u64 pipe_adapt_wait_begin(struct pipe_inode_info *p,
					enum pipe_adapt_event ev)
{
	return pipe_adapt_collecting() ? __pipe_adapt_wait_begin(p, ev) : 0;
}

static inline void pipe_adapt_wait_end(struct pipe_inode_info *p,
				       enum pipe_adapt_event ev, u64 t0)
{
	if (pipe_adapt_collecting())
		__pipe_adapt_wait_end(p, ev, t0);
}

/* Window check, then [2] -> [4] -> [3]. */
static inline void pipe_adapt_tick(struct pipe_inode_info *p)
{
	if (pipe_adapt_collecting())
		__pipe_adapt_tick(p);
}

unsigned int pipe_adapt_decide(struct pipe_inode_info *p,
			       struct pipe_adapt_state *s);
bool pipe_adapt_allowed(struct pipe_inode_info *p, unsigned int target);
int pipe_adapt_resize_locked(struct pipe_inode_info *p, unsigned int nr_slots);

/* Called by [3] after a successful resize; [1] bookkeeping only (#5). */
void pipe_adapt_note_resize(struct pipe_inode_info *p, unsigned int old_slots,
			    unsigned int new_slots);

/*
 * Called from free_pipe_info() before pipe->buffers is released (#2); emits
 * the debug dump. Not gated by pipe_adapt_key. No lock needed: last reference.
 */
void pipe_adapt_release(struct pipe_inode_info *p);

/*
 * [1] G3/G4 time signals up to @now, open interval included (#3).
 *
 * @empty_gap and @below_half_gap are the state when the previous tick
 * ended, not the state now. Every read/write ends with a tick, so no I/O
 * moved the state between that tick and the current call: it is the state
 * the pipe sat in during the idle windows that [2] takes out
 * (pa_time_signal_delta()). The state now does not tell that, because the
 * call that ends a gap may have closed the state (a write into an empty
 * pipe, already at its wait begin if it blocks) or opened it (a read that
 * drains the pipe). Not covered: F_SETPIPE_SZ or splice changing the state
 * inside a gap; the flags then describe the start of the gap only.
 *
 * Pure: nothing is changed, so [2] can call it once per decision and keep
 * the values in its snap. @now = 0 reads the clock only if an interval is
 * open. Caller holds pipe->mutex.
 */
void pipe_adapt_time_signals(struct pipe_inode_info *p, u64 now,
			     u64 *empty_ns, u64 *below_half_ns,
			     bool *empty_gap, bool *below_half_gap);

/*
 * [3] reserved capacity of all pipes in slots: debugfs total_slots and
 * peak_total_slots (#2, #15). Called next to every change of pipe->buffers
 * (create, any resize, free). Not gated by pipe_adapt_key. Lock-free.
 */
void pipe_adapt_slots_add(long delta);

/*
 * Condition candidates: one function per candidate, selected by sysctl.
 * The implemented candidates live in <linux/pipe_adapt_policy.h> and take
 * a window delta instead (handoff 2 §3), so userspace can run them too.
 */
typedef bool (*pa_cond_fn)(struct pipe_inode_info *p,
			   struct pipe_adapt_state *s);

/**
 * struct pipe_adapt_config - consistent snapshot of adaptive controls
 * @enabled: whether future automatic requests may run
 * @min_slots: minimum automatic capacity, in buffer slots
 * @max_slots: maximum automatic capacity, in buffer slots
 * @window_ms: minimum time between policy decisions
 * @grow: grow candidate index (enum pa_grow_index; 99 is selftest-only)
 * @shrink: shrink candidate index (enum pa_shrink_index; 99 is selftest-only)
 * @debug: 0 off, 1 per-pipe dump on release ([1]), 2 per-window trace ([2])
 * @params: policy parameters, 0 = default ([0],[1] grow, [2],[3] shrink)
 *
 * Bounds are powers of two and min_slots <= max_slots. A slot represents
 * PAGE_SIZE bytes of capacity, not a resident page or an occupied slot.
 */
struct pipe_adapt_config {
	unsigned int enabled;
	unsigned int min_slots;
	unsigned int max_slots;
	unsigned int window_ms;
	unsigned int grow, shrink;
	unsigned int debug;
	int params[PA_NR_PARAMS];
	unsigned int idle_ms;	/* v3: idle reclaim after this many ms, 0 = off */
};

void pipe_adapt_get_config(struct pipe_adapt_config *config);
bool pipe_adapt_config_enabled(void);
#endif /* _LINUX_PIPE_ADAPT_H */
