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
	 * TODO(#3): EXPERIMENTAL fields, pending agreement on the list:
	 * nb_partial, empty_eagain, write_calls, read_calls, full_rewaits,
	 * occ_sum, occ_samples, merges, max_waiting_writers, resizes,
	 * occ_max_life, t_created.
	 */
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

/*
 * TODO(#1): if stats are not collected while fs.pipe-adaptive=0, the hooks
 * below get static-key guarded inline wrappers here so the off cost is ~0.
 */
void pipe_adapt_init(struct pipe_inode_info *p);	/* no lock needed */
void pipe_adapt_record(struct pipe_inode_info *p, enum pipe_adapt_event ev,
		       u64 val);
u64 pipe_adapt_wait_begin(struct pipe_inode_info *p, enum pipe_adapt_event ev);
void pipe_adapt_wait_end(struct pipe_inode_info *p, enum pipe_adapt_event ev,
			 u64 t0);
void pipe_adapt_tick(struct pipe_inode_info *p);	/* [2] -> [4] -> [3] */

unsigned int pipe_adapt_decide(struct pipe_inode_info *p,
			       struct pipe_adapt_state *s);
bool pipe_adapt_allowed(struct pipe_inode_info *p, unsigned int target);
int pipe_adapt_resize_locked(struct pipe_inode_info *p, unsigned int nr_slots);

/* Called by [3] after a successful resize; [1] bookkeeping only (#5). */
void pipe_adapt_note_resize(struct pipe_inode_info *p, unsigned int old_slots,
			    unsigned int new_slots);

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
