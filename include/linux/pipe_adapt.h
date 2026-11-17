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

/* [1] owns. Cumulative values only, never reset (except occ_max). */
struct pipe_adapt_stats {
	u64 bytes_in, bytes_out;
	u64 full_wait_ns, empty_wait_ns;
	u32 full_waits, empty_waits;	/* one per pipe_wait() call */
	u32 eagain;
	u32 occ_max;			/* per window, reset after decide */
	unsigned long last_full;	/* jiffies */
	unsigned long last_active;	/* jiffies */

	/*
	 * EXPERIMENTAL (#3): may be removed by [1] once the policy simulation
	 * has picked its conditions. Order matches the #3 table.
	 */
	u32 nb_partial;
	u32 empty_eagain;
	u32 write_calls, read_calls;	/* calls that moved data */
	u32 full_rewaits;		/* woke from a full wait, still full */
	u64 occ_sum;			/* sum of nrbufs at end of each write */
	u32 occ_samples;
	u32 merges;
	u32 max_waiting_writers;
	u32 resizes;
	u32 occ_max_life;
	unsigned long t_created;	/* jiffies */
};

struct pipe_adapt_state {		/* embedded in pipe_inode_info */
	struct pipe_adapt_stats st;
	struct pipe_adapt_stats snap;	/* [2] owns: snapshot of last window */
	unsigned long t_last_decide;	/* [2] owns */
	bool user_set;			/* [4] owns: F_SETPIPE_SZ was used */
#ifdef PIPE_ADAPT_SELFTEST
	atomic_t test_alloc_flags;
	struct completion test_alloc_resume;
#endif
};

void pipe_adapt_init(struct pipe_inode_info *p);	/* no lock needed */

void __pipe_adapt_record(struct pipe_inode_info *p, enum pipe_adapt_event ev,
			 u64 val);
u64 __pipe_adapt_wait_begin(struct pipe_inode_info *p,
			    enum pipe_adapt_event ev);
void __pipe_adapt_wait_end(struct pipe_inode_info *p, enum pipe_adapt_event ev,
			   u64 t0);

/*
 * Single gate for every I/O-path hook. Whether it follows fs.pipe-adaptive
 * is decided in one place, pa_sync_collect_key() in fs/pipe_adapt.c (#1).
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

void pipe_adapt_tick(struct pipe_inode_info *p);	/* [2] -> [4] -> [3] */

unsigned int pipe_adapt_decide(struct pipe_inode_info *p,
			       struct pipe_adapt_state *s);
bool pipe_adapt_allowed(struct pipe_inode_info *p, unsigned int target);
int pipe_adapt_resize_locked(struct pipe_inode_info *p, unsigned int nr_slots);

/* Called by [3] after a successful resize; [1] bookkeeping only (#5). */
void pipe_adapt_note_resize(struct pipe_inode_info *p, unsigned int old_slots,
			    unsigned int new_slots);

/*
 * Called when the pipe is freed; emits the debug dump. No lock needed: last
 * reference. TODO(#2): not hooked into free_pipe_info() until approved.
 */
void pipe_adapt_release(struct pipe_inode_info *p);

/* Condition candidates: one function per candidate, selected by sysctl. */
typedef bool (*pa_cond_fn)(struct pipe_inode_info *p,
			   struct pipe_adapt_state *s);

/**
 * struct pipe_adapt_config - consistent snapshot of adaptive controls
 * @enabled: whether future automatic requests may run
 * @min_slots: minimum automatic capacity, in buffer slots
 * @max_slots: maximum automatic capacity, in buffer slots
 * @window_ms: minimum time between policy decisions
 * @grow: grow candidate index (99 is selftest-only)
 * @shrink: shrink candidate index (99 is selftest-only)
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
};

void pipe_adapt_get_config(struct pipe_adapt_config *config);
bool pipe_adapt_config_enabled(void);
#endif /* _LINUX_PIPE_ADAPT_H */
