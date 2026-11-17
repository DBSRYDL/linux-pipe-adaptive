// SPDX-License-Identifier: GPL-2.0
/*
 * Adaptive pipe sizing (stub).
 *
 * All new logic for adaptive pipe sizing lives here, including sysctl and
 * debugfs registration. fs/pipe.c only calls the hooks. Module owners:
 * [1] signal, [2] policy, [3] resize, [4] constraint, [5] eval.
 *
 * This stub does nothing: decide() keeps the current size, so behaviour
 * is identical to vanilla whether fs.pipe-adaptive is 0 or 1.
 */
#include <linux/debugfs.h>
#include <linux/init.h>
#include <linux/pipe_fs_i.h>
#include <linux/string.h>
#include <linux/sysctl.h>

static int sysctl_pipe_adaptive __read_mostly;

/*
 * debugfs counters (README §7). Read-only to userspace. Owners must update
 * them atomically: many pipes can update them concurrently, and each pipe
 * only holds its own mutex.
 */
static u64 pa_grow_count;	/* [3] */
static u64 pa_shrink_count;	/* [3] */
static u64 pa_ebusy_count;	/* [3] */
static u64 pa_denied_count;	/* [4] */
static u64 pa_decide_count;	/* [2] */

/* ---- [1] signal collection ---------------------------------------- */

void pipe_adapt_init(struct pipe_inode_info *p)
{
	memset(&p->adapt, 0, sizeof(p->adapt));
	/* TODO(#3): set t_created = jiffies once experimental fields land. */
}

void pipe_adapt_record(struct pipe_inode_info *p, enum pipe_adapt_event ev,
		       u64 val)
{
	/*
	 * TODO(#3): PA_EV_NB_PARTIAL has no stats field until the experimental
	 * field list is agreed; it is ignored for now.
	 */
}

/*
 * Wrap pipe_wait(). The full-wait begin is also where last_full and occ_max
 * are taken (nrbufs == buffers there), so the write copy loop needs no hook.
 */
u64 pipe_adapt_wait_begin(struct pipe_inode_info *p, enum pipe_adapt_event ev)
{
	return 0;
}

void pipe_adapt_wait_end(struct pipe_inode_info *p, enum pipe_adapt_event ev,
			 u64 t0)
{
}

void pipe_adapt_note_resize(struct pipe_inode_info *p, unsigned int old_slots,
			    unsigned int new_slots)
{
	/* [1] bookkeeping only: resizes++, clamp occ_max. Not total_slots. */
}

/*
 * TODO(#2): pipe_adapt_release() for free_pipe_info(), pending approval of
 * the hook location. It will only emit the debug dump.
 * TODO(#4): debug dump format (CSV columns, version) and the
 * fs.pipe-adaptive-debug sysctl.
 */

/* ---- flow: [2] decide -> [4] allowed -> [3] resize ----------------- */

void pipe_adapt_tick(struct pipe_inode_info *p)
{
	struct pipe_adapt_state *s = &p->adapt;
	unsigned long last_decide = s->t_last_decide;
	unsigned int target;

	/* TODO(#1): becomes static_branch_unlikely() if off means no hooks. */
	if (!READ_ONCE(sysctl_pipe_adaptive) || s->user_set)
		return;

	target = pipe_adapt_decide(p, s);

	/* A window was evaluated: start a new occ_max window (#5). */
	if (s->t_last_decide != last_decide)
		s->st.occ_max = 0;

	if (target == p->buffers || !pipe_adapt_allowed(p, target))
		return;

	pipe_adapt_resize_locked(p, target);
}

/* ---- [2] policy --------------------------------------------------- */

unsigned int pipe_adapt_decide(struct pipe_inode_info *p,
			       struct pipe_adapt_state *s)
{
	return p->buffers;	/* no change */
}

/* ---- [4] constraint ----------------------------------------------- */

bool pipe_adapt_allowed(struct pipe_inode_info *p, unsigned int target)
{
	return true;
}

/* ---- [3] resize --------------------------------------------------- */

int pipe_adapt_resize_locked(struct pipe_inode_info *p, unsigned int nr_slots)
{
	return 0;
}

/* ---- sysctl / debugfs registration -------------------------------- */

static struct ctl_table pipe_adapt_sysctls[] = {
	{
		.procname	= "pipe-adaptive",
		.data		= &sysctl_pipe_adaptive,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_ONE,
	},
	{ }
};

static int __init pipe_adapt_init_interfaces(void)
{
	struct dentry *dir;

	register_sysctl("fs", pipe_adapt_sysctls);

	dir = debugfs_create_dir("pipe_adapt", NULL);
	debugfs_create_u64("grow_count", 0444, dir, &pa_grow_count);
	debugfs_create_u64("shrink_count", 0444, dir, &pa_shrink_count);
	debugfs_create_u64("ebusy_count", 0444, dir, &pa_ebusy_count);
	debugfs_create_u64("denied_count", 0444, dir, &pa_denied_count);
	debugfs_create_u64("decide_count", 0444, dir, &pa_decide_count);
	return 0;
}
fs_initcall(pipe_adapt_init_interfaces);
