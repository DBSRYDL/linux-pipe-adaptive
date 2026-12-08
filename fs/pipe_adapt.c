// SPDX-License-Identifier: GPL-2.0
/* Shared adaptive hooks, constraints, controls and counters (C interface). */
/* [2]: also compile the decision functions of <linux/pipe_adapt_policy.h> */
#define PA_POLICY_IMPL
#include <linux/atomic.h>
#include <linux/debugfs.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/log2.h>
#include <linux/math64.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/percpu.h>
#include <linux/pipe_fs_i.h>
#include <linux/printk.h>
#include <linux/sched/user.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/sysctl.h>
#include <linux/timekeeping.h>
#include <linux/cred.h>
#include <linux/list.h>
#include <linux/workqueue.h>

static atomic64_t pa_grow_count;
static atomic64_t pa_shrink_count;
static atomic64_t pa_ebusy_count;
static atomic64_t pa_enomem_count;
static atomic64_t pa_denied_count;
static atomic64_t pa_denied_range;
static atomic64_t pa_denied_budget;
static atomic64_t pa_decide_count;
/* [3] reserved capacity of all pipes and automatic resize cost (#2, #15) */
static atomic64_t pa_total_slots;
static atomic64_t pa_peak_total_slots;
static atomic64_t pa_resize_ns_total;
/* v3 counters */
static atomic64_t pa_idle_reclaim_count;	/* idle reclaims that shrank */
static atomic64_t pa_idle_reclaim_slots;	/* slots returned by them */
static atomic64_t pa_idle_scan_count;
static atomic64_t pa_idle_scan_ns;
static atomic64_t pa_idle_skip_busy;		/* trylock failed */
static atomic64_t pa_grow_retry_ok;		/* grow after a budget denial */
static atomic64_t pa_reactivate_count;		/* grow that jumped back */
static atomic64_t pa_nr_pipes;

static void pa_deny(atomic64_t *reason)
{
	atomic64_inc(reason);
	atomic64_inc(&pa_denied_count);
}

/**
 * pipe_adapt_slots_add - follow the reserved capacity of every pipe
 * @delta: slots added (pipe created or grown) or removed (shrunk or freed)
 *
 * total_slots is the sum of pipe->buffers over all live pipes, so it is the
 * reserved-capacity metric of the evaluation and has to move with every
 * path that changes pipe->buffers: creation, F_SETPIPE_SZ, raw and automatic
 * resizes, and release. It is therefore not gated by pipe_adapt_key (#1) and
 * also counts pipes that opted out with user_set. Lock-free; may be called
 * with or without pipe->mutex.
 */
void pipe_adapt_slots_add(long delta)
{
	s64 total = atomic64_add_return(delta, &pa_total_slots);
	s64 peak = atomic64_read(&pa_peak_total_slots);

	while (total > peak &&
	       !atomic64_try_cmpxchg(&pa_peak_total_slots, &peak, total))
		;
}

#define PIPE_ADAPT_MIN_SLOTS	2U
#define PIPE_ADAPT_MAX_SLOTS	((1U << 31) >> PAGE_SHIFT)

static struct pipe_adapt_config pipe_adapt_config = {
	.enabled = 0,
	.min_slots = PIPE_ADAPT_MIN_SLOTS,
	.max_slots = (1U << 20) >> PAGE_SHIFT,
	.window_ms = 100,
	.idle_ms = 1000,
};
static DEFINE_SPINLOCK(pipe_adapt_config_lock);

/**
 * pipe_adapt_get_config - copy a consistent set of adaptive controls
 * @config: caller-owned snapshot
 *
 * Does not allocate or acquire a pipe mutex. A request may finish using its
 * snapshot even if an administrator subsequently changes the controls.
 */
void pipe_adapt_get_config(struct pipe_adapt_config *config)
{
	spin_lock(&pipe_adapt_config_lock);
	*config = pipe_adapt_config;
	spin_unlock(&pipe_adapt_config_lock);
}

bool pipe_adapt_config_enabled(void)
{
	struct pipe_adapt_config config;

	pipe_adapt_get_config(&config);
	return config.enabled;
}

/**
 * pa_eligible_locked - check the global and per-pipe opt-outs
 * @pipe: pipe whose mutex is held by the caller
 *
 * This is an eligibility check only, not a size or budget authorization.
 * It never resizes the pipe or changes its accounting.
 */
static bool pa_eligible_locked(struct pipe_inode_info *pipe)
{
	struct pipe_adapt_config config;

	lockdep_assert_held(&pipe->mutex);
	pipe_adapt_get_config(&config);
	return config.enabled && !pipe->adapt.user_set;
}

enum pa_defer_reason {
	PA_DEFER_KEEP,
	PA_DEFER_RANGE,
	PA_DEFER_BUSY,
};

static void pa_count_defer(enum pa_defer_reason reason)
{
	if (reason == PA_DEFER_RANGE)
		pa_deny(&pa_denied_range);
	else if (reason == PA_DEFER_BUSY)
		atomic64_inc(&pa_ebusy_count);
}

/**
 * pa_constrain_locked - bound an automatic request without reserving budget
 * @pipe: pipe whose mutex is held by the caller
 * @requested_slots: requested nonzero power-of-two capacity in slots
 * @reason: classification when no capacity change is possible
 *
 * Returns the current capacity to defer an ineligible, invalid or infeasible
 * request. Never reverses the requested direction or discards occupied slots.
 * The returned capacity is not a budget authorization; the apply entrypoint
 * reserves the creator's budget before committing the resize.
 */
static unsigned int pa_constrain_locked(struct pipe_inode_info *pipe,
				 unsigned int requested_slots,
				 enum pa_defer_reason *reason)
{
	struct pipe_adapt_config config;
	unsigned int current_slots = pipe->buffers;
	unsigned int upper, lower, target;

	lockdep_assert_held(&pipe->mutex);
	pipe_adapt_get_config(&config);
	*reason = PA_DEFER_KEEP;
	if (!config.enabled || pipe->adapt.user_set ||
	    requested_slots == current_slots)
		return current_slots;
	*reason = PA_DEFER_RANGE;
	if (!requested_slots || !is_power_of_2(requested_slots) ||
	    requested_slots > PIPE_ADAPT_MAX_SLOTS)
		return current_slots;

	upper = READ_ONCE(pipe_max_size) >> PAGE_SHIFT;
	if (!upper)
		return current_slots;
	upper = min_t(unsigned int, config.max_slots,
		      rounddown_pow_of_two(upper));
	if (config.min_slots > upper)
		return current_slots;

	lower = config.min_slots;
	/* A policy asking beyond an already reached boundary is a keep. */
	if ((requested_slots > current_slots && current_slots >= upper) ||
	    (requested_slots < current_slots && current_slots <= lower)) {
		*reason = PA_DEFER_KEEP;
		return current_slots;
	}
	if (requested_slots < current_slots) {
		unsigned int occupied;

		occupied = roundup_pow_of_two(max(pipe->nrbufs, 1U));

		if (occupied >= current_slots || occupied > upper) {
			*reason = PA_DEFER_BUSY;
			return current_slots;
		}
		lower = max(lower, occupied);
	}
	if (lower > upper)
		return current_slots;
	target = clamp(requested_slots, lower, upper);
	if ((requested_slots > current_slots && target <= current_slots) ||
	    (requested_slots < current_slots && target >= current_slots))
		return current_slots;
	return target;
}

/* Advisory only: [3] rechecks after atomically reserving growth. */
static bool pa_budget_available(struct pipe_inode_info *pipe,
				unsigned int target)
{
	unsigned long used, delta, soft, hard;

	if (target <= pipe->buffers)
		return true;
	used = atomic_long_read(&pipe->user->pipe_bufs);
	delta = target - pipe->buffers;
	if (used > ULONG_MAX - delta)
		return false;
	used += delta;
	soft = READ_ONCE(pipe_user_pages_soft);
	hard = READ_ONCE(pipe_user_pages_hard);
	return (!soft || used <= soft) && (!hard || used <= hard);
}

/**
 * pipe_adapt_allowed - advisory check using the effective clamped target
 * @pipe: pipe whose mutex is held
 * @requested: policy's original target in slots
 *
 * Never modifies the pipe or UID accounting. Global denial counters are
 * updated. A true return is not a reservation: resize rechecks everything.
 */
bool pipe_adapt_allowed(struct pipe_inode_info *pipe, unsigned int requested)
{
	enum pa_defer_reason reason;
	unsigned int target;

	lockdep_assert_held(&pipe->mutex);
	if (!pa_eligible_locked(pipe) || requested == pipe->buffers)
		return false;
	target = pa_constrain_locked(pipe, requested, &reason);
	if (target == pipe->buffers) {
		pa_count_defer(reason);
		return false;
	}
	if (!pa_budget_available(pipe, target)) {
		pa_deny(&pa_denied_budget);
		return false;
	}
	return true;
}

/**
 * pipe_adapt_resize_locked - checked automatic resize, including final budget
 * @pipe: pipe whose mutex is held
 * @requested: policy's original target, not a previously authorized capacity
 *
 * Recomputes bounds, reserves growth through [3], and returns reservation
 * failures. Keeps the existing direction and supports safe partial shrink.
 * Returns 0 on success/defer; -EINVAL, -EPERM, -EBUSY or -ENOMEM on failure.
 * Do not propagate optimization failures as read/write errors.
 */
static int pa_resize_locked_inner(struct pipe_inode_info *pipe,
				  unsigned int requested)
{
	enum pa_defer_reason reason;
	unsigned int target, old_slots = pipe->buffers;
	u64 t0;
	int ret;

	lockdep_assert_held(&pipe->mutex);
	if (!requested || !is_power_of_2(requested) ||
	    requested > PIPE_ADAPT_MAX_SLOTS) {
		pa_deny(&pa_denied_range);
		return -EINVAL;
	}
	if (!pa_eligible_locked(pipe) || requested == pipe->buffers)
		return 0;
	target = pa_constrain_locked(pipe, requested, &reason);
	if (target == pipe->buffers) {
		pa_count_defer(reason);
		return 0;
	}
	t0 = ktime_get_ns();
	ret = pipe_resize_auto_locked(pipe, target);
	/*
	 * Same condition as grow_count + shrink_count, so that
	 * resize_ns_total / (grow_count + shrink_count) is the mean cost of
	 * one automatic resize (#15). Failed attempts are not timed.
	 */
	if (!ret && pipe->buffers != old_slots)
		atomic64_add(ktime_get_ns() - t0, &pa_resize_ns_total);
	if (!ret && pipe->buffers > old_slots)
		atomic64_inc(&pa_grow_count);
	else if (!ret && pipe->buffers < old_slots)
		atomic64_inc(&pa_shrink_count);
	else if (ret == -EPERM)
		pa_deny(&pa_denied_budget);
	else if (ret == -EBUSY)
		atomic64_inc(&pa_ebusy_count);
	else if (ret == -ENOMEM)
		atomic64_inc(&pa_enomem_count);
	return ret;
}

/*
 * Gate for every read/write-path hook (record, wait_begin/end, tick): on
 * only while fs.pipe-adaptive=1, so the off cost is ~0 (#1). Hooks outside
 * the I/O path (init, note_resize, release) are not gated.
 */
DEFINE_STATIC_KEY_FALSE(pipe_adapt_key);

/*
 * jiffies of the last 0->1 switch, written before the config is published.
 * Stats freeze while off, so a pipe whose t_last_decide predates this must
 * not treat the off period as idle windows; tick() restarts its baseline.
 */
static unsigned long pa_enabled_at;

/*
 * v3 idle reclaim (P0 items 3-5, 7).
 *
 * The I/O-driven policy only decides at the end of a read or write, so a
 * pipe that stops moving data keeps its capacity, and its UID budget, for
 * ever. A delayed work walks every pipe, and shrinks one that has moved no
 * data for idle_ms to max(min_slots, occupied slots rounded up to a power
 * of two), through the same constrained, accounted path as the policy
 * (pipe_adapt_resize_locked()), so the UID budget is returned at once.
 *
 * Lifetime: a pipe is on pa_pipes from alloc_pipe_info() until the start of
 * free_pipe_info(); both take pa_pipes_lock, and the worker holds it for
 * the whole walk, so a pipe it looks at cannot be freed under it. The
 * worker only trylocks pipe->mutex, so it never waits for a pipe and adds
 * no lock order against it; a busy pipe is not idle and is skipped.
 */
static LIST_HEAD(pa_pipes);
static DEFINE_MUTEX(pa_pipes_lock);

static void pa_reclaim_work_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(pa_reclaim_work, pa_reclaim_work_fn);

void pipe_adapt_register(struct pipe_inode_info *p)
{
	mutex_lock(&pa_pipes_lock);
	list_add_tail(&p->adapt.reclaim_node, &pa_pipes);
	mutex_unlock(&pa_pipes_lock);
	atomic64_inc(&pa_nr_pipes);
}

void pipe_adapt_unregister(struct pipe_inode_info *p)
{
	mutex_lock(&pa_pipes_lock);
	list_del_init(&p->adapt.reclaim_node);
	mutex_unlock(&pa_pipes_lock);
	atomic64_dec(&pa_nr_pipes);
}

static void pa_reclaim_kick(const struct pipe_adapt_config *c)
{
	unsigned int period;

	if (!c->enabled || !c->idle_ms)
		return;
	period = clamp(c->idle_ms / 4, 10U, 1000U);
	queue_delayed_work(system_unbound_wq, &pa_reclaim_work,
			   msecs_to_jiffies(period));
}

/* Last time the pipe moved data, or was created, or adaptive was enabled. */
static unsigned long pa_last_activity(const struct pipe_inode_info *p)
{
	const struct pipe_adapt_stats *st = &p->adapt.st;
	unsigned long t = st->t_created, on = READ_ONCE(pa_enabled_at);

	if (st->last_active && time_after(st->last_active, t))
		t = st->last_active;
	if (time_after(on, t))
		t = on;
	return t;
}

static void pa_reclaim_one(struct pipe_inode_info *p,
			   const struct pipe_adapt_config *c,
			   unsigned long idle_j)
{
	unsigned int cur = p->buffers, target;

	lockdep_assert_held(&p->mutex);
	if (p->adapt.user_set || cur <= c->min_slots)
		return;
	/*
	 * No files: the per-task internal pipe of splice_direct_to_actor()
	 * (sendfile, copy_file_range fallback). It is filled and drained
	 * without pipe->mutex, so the trylock above does not exclude a
	 * transfer in progress, and its last activity is never updated.
	 * Resizing it under a running do_splice_to() corrupts the pipe
	 * iterator (seen as an RCU stall in shmem_file_read_iter).
	 */
	if (!p->files)
		return;
	/* a writer asleep on a full pipe: the pipe is in use, not idle */
	if (p->waiting_writers)
		return;
	if (!time_after_eq(jiffies, pa_last_activity(p) + idle_j))
		return;
	target = max(c->min_slots, roundup_pow_of_two(max(p->nrbufs, 1U)));
	if (target >= cur)
		return;
	if (!pa_resize_locked_inner(p, target) && p->buffers < cur) {
		p->adapt.reclaimed_from = cur;
		atomic64_inc(&pa_idle_reclaim_count);
		atomic64_add(cur - p->buffers, &pa_idle_reclaim_slots);
	}
}

static void pa_reclaim_work_fn(struct work_struct *work)
{
	struct pipe_adapt_config c;
	struct pipe_inode_info *p;
	unsigned long idle_j;
	u64 t0;

	pipe_adapt_get_config(&c);
	if (!c.enabled || !c.idle_ms)
		return;
	idle_j = msecs_to_jiffies(c.idle_ms);
	t0 = ktime_get_ns();
	mutex_lock(&pa_pipes_lock);
	list_for_each_entry(p, &pa_pipes, adapt.reclaim_node) {
		if (READ_ONCE(p->buffers) <= c.min_slots)
			continue;
		if (!mutex_trylock(&p->mutex)) {
			atomic64_inc(&pa_idle_skip_busy);
			continue;
		}
		pa_reclaim_one(p, &c, idle_j);
		mutex_unlock(&p->mutex);
	}
	mutex_unlock(&pa_pipes_lock);
	atomic64_inc(&pa_idle_scan_count);
	atomic64_add(ktime_get_ns() - t0, &pa_idle_scan_ns);
	pipe_adapt_get_config(&c);	/* may have changed during the walk */
	pa_reclaim_kick(&c);
}

#ifdef CONFIG_SYSCTL
static DEFINE_MUTEX(pipe_adapt_sysctl_mutex);

/* [2]: implemented candidates, plus the selftest-only oscillator */
static bool pa_index_valid(unsigned int index, unsigned int nr)
{
#ifdef PIPE_ADAPT_SELFTEST
	if (index == PA_OSCILLATOR)
		return true;
#endif
	return index < nr;
}

static bool pipe_adapt_config_valid(const struct pipe_adapt_config *config)
{
	int i;

	if (!pa_index_valid(config->grow, PA_GROW_NR) ||
	    !pa_index_valid(config->shrink, PA_SHRINK_NR) || config->debug > 2)
		return false;
	for (i = 0; i < PA_NR_PARAMS; i++)
		if (config->params[i] < 0)
			return false;
	return config->enabled <= 1 && config->window_ms >= 1 &&
		config->window_ms <= 60000 &&
		config->min_slots >= 1 && config->idle_ms <= 600000 &&
		config->max_slots <= PIPE_ADAPT_MAX_SLOTS &&
		config->min_slots <= config->max_slots &&
		is_power_of_2(config->min_slots) &&
		is_power_of_2(config->max_slots);
}

static int pipe_adapt_sysctl(struct ctl_table *table, int write,
			     void __user *buffer, size_t *lenp, loff_t *ppos)
{
	struct pipe_adapt_config next;
	struct ctl_table temporary = *table;
	unsigned int *field, value;
	bool was_enabled;
	int ret;

	/* Serialize cross-field validation, including the userspace parse. */
	mutex_lock(&pipe_adapt_sysctl_mutex);
	pipe_adapt_get_config(&next);
	was_enabled = next.enabled;
	if (table->data == &pipe_adapt_config.enabled)
		field = &next.enabled;
	else if (table->data == &pipe_adapt_config.min_slots)
		field = &next.min_slots;
	else if (table->data == &pipe_adapt_config.max_slots)
		field = &next.max_slots;
	else if (table->data == &pipe_adapt_config.window_ms)
		field = &next.window_ms;
	else if (table->data == &pipe_adapt_config.grow)
		field = &next.grow;
	else if (table->data == &pipe_adapt_config.debug)
		field = &next.debug;
	else if (table->data == &pipe_adapt_config.idle_ms)
		field = &next.idle_ms;
	else
		field = &next.shrink;

	value = *field;
	temporary.data = &value;
	ret = proc_douintvec(&temporary, write, buffer, lenp, ppos);
	if (ret || !write)
		goto out;

	*field = value;
	if (!pipe_adapt_config_valid(&next)) {
		ret = -EINVAL;
		goto out;
	}
	if ((field == &next.min_slots || field == &next.max_slots) &&
	    next.max_slots > (READ_ONCE(pipe_max_size) >> PAGE_SHIFT)) {
		ret = -EINVAL;
		goto out;
	}

	if (next.enabled && !was_enabled)
		WRITE_ONCE(pa_enabled_at, jiffies);

	/* User memory access must stay outside this short snapshot lock. */
	spin_lock(&pipe_adapt_config_lock);
	pipe_adapt_config = next;
	spin_unlock(&pipe_adapt_config_lock);

	/*
	 * Flip the hook key after publishing (#9). static_branch_*() may
	 * sleep, so it runs outside the spinlock but under the sysctl mutex,
	 * which keeps the key in step with the last published enabled value.
	 * Hooks still recheck config.enabled, so the short gap is harmless.
	 */
	if (next.enabled && !was_enabled)
		static_branch_enable(&pipe_adapt_key);
	else if (!next.enabled && was_enabled)
		static_branch_disable(&pipe_adapt_key);
	pa_reclaim_kick(&next);
out:
	mutex_unlock(&pipe_adapt_sysctl_mutex);
	return ret;
}

/* [2]: fs.pipe-adaptive-params, PA_NR_PARAMS non-negative ints (0 = default) */
static int pipe_adapt_params_sysctl(struct ctl_table *table, int write,
				    void __user *buffer, size_t *lenp,
				    loff_t *ppos)
{
	struct pipe_adapt_config next;
	struct ctl_table temporary = *table;
	int values[PA_NR_PARAMS];
	int ret;

	mutex_lock(&pipe_adapt_sysctl_mutex);
	pipe_adapt_get_config(&next);
	memcpy(values, next.params, sizeof(values));
	temporary.data = values;
	temporary.maxlen = sizeof(values);
	ret = proc_dointvec(&temporary, write, buffer, lenp, ppos);
	if (ret || !write)
		goto out;

	memcpy(next.params, values, sizeof(values));
	if (!pipe_adapt_config_valid(&next)) {
		ret = -EINVAL;
		goto out;
	}
	spin_lock(&pipe_adapt_config_lock);
	pipe_adapt_config = next;
	spin_unlock(&pipe_adapt_config_lock);
out:
	mutex_unlock(&pipe_adapt_sysctl_mutex);
	return ret;
}

static struct ctl_table pipe_adapt_sysctls[] = {
	{
		.procname = "pipe-adaptive",
		.data = &pipe_adapt_config.enabled,
		.maxlen = sizeof(pipe_adapt_config.enabled),
		.mode = 0644,
		.proc_handler = pipe_adapt_sysctl,
	},
	{
		.procname = "pipe-adaptive-min-slots",
		.data = &pipe_adapt_config.min_slots,
		.maxlen = sizeof(pipe_adapt_config.min_slots),
		.mode = 0644,
		.proc_handler = pipe_adapt_sysctl,
	},
	{
		.procname = "pipe-adaptive-max-slots",
		.data = &pipe_adapt_config.max_slots,
		.maxlen = sizeof(pipe_adapt_config.max_slots),
		.mode = 0644,
		.proc_handler = pipe_adapt_sysctl,
	},
	{
		.procname = "pipe-adaptive-window-ms",
		.data = &pipe_adapt_config.window_ms,
		.maxlen = sizeof(pipe_adapt_config.window_ms),
		.mode = 0644,
		.proc_handler = pipe_adapt_sysctl,
	},
	{
		.procname = "pipe-adaptive-grow",
		.data = &pipe_adapt_config.grow,
		.maxlen = sizeof(pipe_adapt_config.grow),
		.mode = 0644,
		.proc_handler = pipe_adapt_sysctl,
	},
	{
		.procname = "pipe-adaptive-shrink",
		.data = &pipe_adapt_config.shrink,
		.maxlen = sizeof(pipe_adapt_config.shrink),
		.mode = 0644,
		.proc_handler = pipe_adapt_sysctl,
	},
	{
		/* Values per #4: [1] owns 1 (release dump), [2] owns 2. */
		.procname = "pipe-adaptive-debug",
		.data = &pipe_adapt_config.debug,
		.maxlen = sizeof(pipe_adapt_config.debug),
		.mode = 0644,
		.proc_handler = pipe_adapt_sysctl,
	},
	{
		.procname = "pipe-adaptive-idle-ms",
		.data = &pipe_adapt_config.idle_ms,
		.maxlen = sizeof(pipe_adapt_config.idle_ms),
		.mode = 0644,
		.proc_handler = pipe_adapt_sysctl,
	},
	{
		.procname = "pipe-adaptive-params",
		.data = &pipe_adapt_config.params,
		.maxlen = sizeof(pipe_adapt_config.params),
		.mode = 0644,
		.proc_handler = pipe_adapt_params_sysctl,
	},
	{ }
};

#endif /* CONFIG_SYSCTL */

/* ---- [1] signal collection ---------------------------------------- */

/*
 * [1] signal totals over all pipes: per-cpu because they are updated on
 * every read/write. Each pipe only holds its own mutex, so plain shared
 * counters would race.
 */
enum pa_sig_ctr {
	PA_SIG_BYTES_IN,
	PA_SIG_BYTES_OUT,
	PA_SIG_FULL_WAITS,
	PA_SIG_FULL_WAIT_NS,
	PA_SIG_EMPTY_WAITS,
	PA_SIG_EMPTY_WAIT_NS,
	PA_SIG_EAGAIN,
	PA_SIG_NB_PARTIAL,
	PA_SIG_EMPTY_EAGAIN,
	PA_SIG_MERGES,
	PA_SIG_FULL_REWAITS,
	PA_SIG_RESIZES,
	PA_SIG_EMPTY_NS,
	PA_SIG_BELOW_HALF_NS,
	PA_SIG_NR
};

/* debugfs file names under pipe_adapt/signal/ */
static const char * const pa_sig_names[PA_SIG_NR] = {
	[PA_SIG_BYTES_IN]	= "bytes_in",
	[PA_SIG_BYTES_OUT]	= "bytes_out",
	[PA_SIG_FULL_WAITS]	= "full_waits",
	[PA_SIG_FULL_WAIT_NS]	= "full_wait_ns",
	[PA_SIG_EMPTY_WAITS]	= "empty_waits",
	[PA_SIG_EMPTY_WAIT_NS]	= "empty_wait_ns",
	[PA_SIG_EAGAIN]		= "eagain",
	[PA_SIG_NB_PARTIAL]	= "nb_partial",
	[PA_SIG_EMPTY_EAGAIN]	= "empty_eagain",
	[PA_SIG_MERGES]		= "merges",
	[PA_SIG_FULL_REWAITS]	= "full_rewaits",
	[PA_SIG_RESIZES]	= "resizes",
	[PA_SIG_EMPTY_NS]	= "empty_ns",
	[PA_SIG_BELOW_HALF_NS]	= "below_half_ns",
};

struct pa_sig {
	u64 v[PA_SIG_NR];
};
static DEFINE_PER_CPU(struct pa_sig, pa_sig);

static inline void pa_sig_add(enum pa_sig_ctr idx, u64 val)
{
	this_cpu_add(pa_sig.v[idx], val);
}

/* ---- [1] debug dump format ---------------------------------------- */

struct pa_dump_col {
	const char *name;
	size_t off;
	size_t size;
	bool timestamp;
	bool zero_is_unset;
};

#define PA_COL(f) {							\
	.name = #f,							\
	.off = offsetof(struct pipe_adapt_stats, f),			\
	.size = sizeof_field(struct pipe_adapt_stats, f),		\
}

#define PA_TIME_COL(f, unset) {					\
	.name = #f,						\
	.off = offsetof(struct pipe_adapt_stats, f),		\
	.timestamp = true,					\
	.zero_is_unset = (unset),				\
}

/*
 * Keep the dump row and debugfs dump_columns in sync. Stats columns
 * follow README §4, then the #3 experimental fields, then the G3/G4 time
 * signals (v3).
 */
#define PA_DUMP_VERSION	3
#define PA_DUMP_META	"v,pipe_id,life_ms,buffers,user_set"

static const struct pa_dump_col pa_dump_cols[] = {
	PA_COL(bytes_in), PA_COL(bytes_out),
	PA_COL(full_wait_ns), PA_COL(empty_wait_ns),
	PA_COL(full_waits), PA_COL(empty_waits),
	PA_COL(eagain), PA_COL(occ_max),
	PA_TIME_COL(last_full, true), PA_TIME_COL(last_active, true),
	PA_COL(nb_partial), PA_COL(empty_eagain),
	PA_COL(write_calls), PA_COL(read_calls),
	PA_COL(full_rewaits), PA_COL(occ_sum), PA_COL(occ_samples),
	PA_COL(merges), PA_COL(max_waiting_writers), PA_COL(resizes),
	PA_COL(occ_max_life), PA_TIME_COL(t_created, false),
	PA_COL(empty_ns), PA_COL(below_half_ns),
};

#define PA_DUMP_LEN	640

static u64 pa_dump_read(const struct pipe_adapt_stats *st,
			const struct pa_dump_col *c)
{
	const void *v = (const char *)st + c->off;

	switch (c->size) {
	case sizeof(u32):
		return *(const u32 *)v;
	case sizeof(u64):
		return *(const u64 *)v;
	}
	return 0;
}

/* ---- [1] hooks ----------------------------------------------------- */

static inline void pa_note_occ(struct pipe_adapt_stats *st, unsigned int occ)
{
	if (occ > st->occ_max)
		st->occ_max = occ;
	if (occ > st->occ_max_life)
		st->occ_max_life = occ;
}

/* ---- [1] G3/G4 time signals (#3) ----------------------------------- */

static inline unsigned int pa_ts_bits(const struct pipe_inode_info *p)
{
	unsigned int bits = 0;

	if (!p->nrbufs)
		bits |= PA_TS_EMPTY;
	if (p->nrbufs * 2 < p->buffers)
		bits |= PA_TS_BELOW_HALF;
	return bits;
}

/*
 * Start of the open interval as of @now, or 0 if it must not be counted.
 * Stats freeze while adaptive is off (#1), so an interval that began
 * before the last 0->1 switch would count the whole off period, whether
 * or not the state changed meanwhile: drop it, as tick() drops the
 * pre-off decision baseline (#9). @ts_on remembers which switch the
 * interval belongs to. Every path that adds time comes here.
 */
static u64 pa_ts_start(const struct pipe_adapt_stats *st, u64 now,
		       unsigned long on)
{
	if (!st->t_state || st->ts_on != on || now <= st->t_state)
		return 0;
	return st->t_state;
}

/*
 * Sample the state at a hook; pipe->mutex held. The clock is read only
 * when the state changed (or @now is already known): the closed interval
 * goes to the old state, and the new one starts at @now. An unchanged
 * state keeps its interval open, also across resizes and off periods.
 */
static void pa_time_sample(struct pipe_inode_info *p, u64 now)
{
	struct pipe_adapt_stats *st = &p->adapt.st;
	unsigned int bits = pa_ts_bits(p);
	unsigned long on = READ_ONCE(pa_enabled_at);
	u64 start, d;

	/* Same state, same on period: the interval stays open, no clock. */
	if (bits == st->state && st->ts_on == on && (st->t_state || !bits))
		return;
	if (!now)
		now = ktime_get_ns();
	start = pa_ts_start(st, now, on);
	if (start) {
		d = now - start;
		if (st->state & PA_TS_EMPTY) {
			st->empty_ns += d;
			pa_sig_add(PA_SIG_EMPTY_NS, d);
		}
		if (st->state & PA_TS_BELOW_HALF) {
			st->below_half_ns += d;
			pa_sig_add(PA_SIG_BELOW_HALF_NS, d);
		}
	}
	st->state = bits;
	st->t_state = now;
	st->ts_on = on;
}

void pipe_adapt_time_signals(struct pipe_inode_info *p, u64 now,
			     u64 *empty_ns, u64 *below_half_ns,
			     bool *empty_gap, bool *below_half_gap)
{
	const struct pipe_adapt_stats *st = &p->adapt.st;
	unsigned long on = READ_ONCE(pa_enabled_at);
	u64 e = st->empty_ns, b = st->below_half_ns, start;

	/* While off nothing is collected, so no interval is open (#1). */
	if (st->state && st->t_state && st->ts_on == on &&
	    static_branch_unlikely(&pipe_adapt_key)) {
		if (!now)
			now = ktime_get_ns();
		start = pa_ts_start(st, now, on);
		if (start) {
			if (st->state & PA_TS_EMPTY)
				e += now - start;
			if (st->state & PA_TS_BELOW_HALF)
				b += now - start;
		}
	}
	*empty_ns = e;
	*below_half_ns = b;
	*empty_gap = st->gap_state & PA_TS_EMPTY;
	*below_half_gap = st->gap_state & PA_TS_BELOW_HALF;
}

/*
 * End of a tick, so of a read or write call: remember the state for the
 * next decision. If a gap without I/O starts here, this is the state the
 * pipe sits in for all of it; the call that ends the gap samples a new
 * state before its own tick decides. Called on every exit of the tick,
 * after the resize if there was one (note_resize() re-samples). Runs on
 * every read/write: no clock, and a store only when the state changed.
 */
static inline void pa_time_gap_mark(struct pipe_inode_info *p)
{
	struct pipe_adapt_stats *st = &p->adapt.st;

	if (st->gap_state != st->state)
		st->gap_state = st->state;
}

void pipe_adapt_init(struct pipe_inode_info *p)
{
	memset(&p->adapt, 0, sizeof(p->adapt));
#ifdef PIPE_ADAPT_SELFTEST
	atomic_set(&p->adapt.test_alloc_flags, 0);
	init_completion(&p->adapt.test_alloc_resume);
#endif
	p->adapt.st.t_created = jiffies;
}

void __pipe_adapt_record(struct pipe_inode_info *p, enum pipe_adapt_event ev,
			 u64 val)
{
	struct pipe_adapt_stats *st = &p->adapt.st;

	switch (ev) {
	case PA_EV_WRITE:
		/*
		 * nrbufs only grows while the writer holds the lock, so the
		 * per-call maximum is here or at a full-wait begin.
		 */
		st->bytes_in += val;
		st->write_calls++;
		st->occ_sum += p->nrbufs;
		st->occ_samples++;
		pa_note_occ(st, p->nrbufs);
		st->last_active = jiffies;
		pa_sig_add(PA_SIG_BYTES_IN, val);
		pa_time_sample(p, 0);
		break;
	case PA_EV_READ:
		st->bytes_out += val;
		st->read_calls++;
		st->last_active = jiffies;
		pa_sig_add(PA_SIG_BYTES_OUT, val);
		pa_time_sample(p, 0);
		break;
	case PA_EV_FULL_WAIT:
		st->full_waits++;
		st->full_wait_ns += val;
		pa_sig_add(PA_SIG_FULL_WAITS, 1);
		pa_sig_add(PA_SIG_FULL_WAIT_NS, val);
		break;
	case PA_EV_EMPTY_WAIT:
		st->empty_waits++;
		st->empty_wait_ns += val;
		pa_sig_add(PA_SIG_EMPTY_WAITS, 1);
		pa_sig_add(PA_SIG_EMPTY_WAIT_NS, val);
		break;
	case PA_EV_EAGAIN:
		st->eagain++;
		pa_note_occ(st, p->nrbufs);
		pa_sig_add(PA_SIG_EAGAIN, 1);
		break;
	case PA_EV_NB_PARTIAL:
		st->nb_partial++;
		pa_sig_add(PA_SIG_NB_PARTIAL, 1);
		break;
	case PA_EV_EMPTY_EAGAIN:
		st->empty_eagain++;
		pa_sig_add(PA_SIG_EMPTY_EAGAIN, 1);
		break;
	case PA_EV_MERGE:
		st->merges++;
		pa_sig_add(PA_SIG_MERGES, 1);
		break;
	}
}

/*
 * Besides here and wait_end(), ktime_get_ns() is read only when a time
 * signal state changes (pa_time_sample()). The wait stamp doubles as the
 * sample time, so a state change seen here costs no extra clock read.
 */
u64 __pipe_adapt_wait_begin(struct pipe_inode_info *p,
			    enum pipe_adapt_event ev)
{
	struct pipe_adapt_stats *st = &p->adapt.st;
	u64 now;

	if (ev == PA_EV_FULL_WAIT) {
		st->last_full = jiffies;
		pa_note_occ(st, p->nrbufs);
		if (p->waiting_writers > st->max_waiting_writers)
			st->max_waiting_writers = p->waiting_writers;
	}
	now = ktime_get_ns();
	pa_time_sample(p, now);
	return now;
}

void __pipe_adapt_wait_end(struct pipe_inode_info *p, enum pipe_adapt_event ev,
			   u64 t0)
{
	if (!t0)	/* collection was switched on during the wait */
		return;

	__pipe_adapt_record(p, ev, ktime_get_ns() - t0);

	if (ev == PA_EV_FULL_WAIT && p->nrbufs >= p->buffers) {
		p->adapt.st.full_rewaits++;
		pa_sig_add(PA_SIG_FULL_REWAITS, 1);
	}
}

void pipe_adapt_note_resize(struct pipe_inode_info *p, unsigned int old_slots,
			    unsigned int new_slots)
{
	/* Preserve the signal owner's resize notification entrypoint. */
	p->adapt.st.occ_max = min(p->adapt.st.occ_max, new_slots);

	/*
	 * [1] per-pipe bookkeeping for every resize, manual ones included.
	 * Global grow/shrink counters are automatic-only (see resize_locked).
	 * total_slots is [3]'s: pipe_adapt_slots_add() at the call site (#2).
	 */
	p->adapt.st.resizes++;
	pa_sig_add(PA_SIG_RESIZES, 1);

	/* The half line moved with the capacity: re-sample (#3). Not off. */
	if (static_branch_unlikely(&pipe_adapt_key))
		pa_time_sample(p, 0);
}

/*
 * Called from free_pipe_info() before the buffers are released (#2).
 * Emits the debug dump. No lock needed: last reference.
 */
void pipe_adapt_release(struct pipe_inode_info *p)
{
	struct pipe_adapt_stats closed;
	const struct pipe_adapt_stats *st = &closed;
	char buf[PA_DUMP_LEN];
	unsigned long now;
	bool e_gap, b_gap;
	size_t i;
	int n;

	/* debug >= 1: pipe_id joins this line with the debug=2 window trace */
	if (!READ_ONCE(pipe_adapt_config.debug))
		return;

	/* Dump the time signals with the open interval closed (#3). */
	closed = p->adapt.st;
	pipe_adapt_time_signals(p, 0, &closed.empty_ns, &closed.below_half_ns,
				&e_gap, &b_gap);

	now = jiffies;
	n = scnprintf(buf, sizeof(buf), "%d,%p,%u,%u,%u", PA_DUMP_VERSION,
		      p, jiffies_to_msecs(now - st->t_created), p->buffers,
		      (unsigned int)p->adapt.user_set);
	for (i = 0; i < ARRAY_SIZE(pa_dump_cols); i++) {
		const struct pa_dump_col *col = &pa_dump_cols[i];

		if (col->timestamp) {
			unsigned long stamp =
				*(const unsigned long *)((const char *)st + col->off);
			long long elapsed_ms = -1;

			if (stamp || !col->zero_is_unset)
				elapsed_ms = jiffies_to_msecs(now - stamp);
			n += scnprintf(buf + n, sizeof(buf) - n, ",%lld",
				       elapsed_ms);
		} else {
			n += scnprintf(buf + n, sizeof(buf) - n, ",%llu",
				       pa_dump_read(st, col));
		}
	}
	pr_info("pipe_adapt_dump: %s\n", buf);
}

/* ---- [2] decision policy ------------------------------------------- */

/* @empty_ns, @below_half_ns: from pipe_adapt_time_signals() */
static void pa_snap_take(struct pipe_adapt_snap *snap,
			 const struct pipe_adapt_stats *st, u64 empty_ns,
			 u64 below_half_ns)
{
	snap->empty_ns = empty_ns;
	snap->below_half_ns = below_half_ns;
	snap->bytes_in = st->bytes_in;
	snap->bytes_out = st->bytes_out;
	snap->full_wait_ns = st->full_wait_ns;
	snap->empty_wait_ns = st->empty_wait_ns;
	snap->full_waits = st->full_waits;
	snap->empty_waits = st->empty_waits;
	snap->eagain = st->eagain;
}

/*
 * Build this window's delta and decide. Called only after a window passed
 * (tick checks). A tick runs on every read/write, so if more than one window
 * elapsed since the last decision, the extra windows had no I/O at all: they
 * are passed as idle_windows and replayed by the selected shrink condition
 * (lazy idle shrink, #8). last_active is not used for this because [1] has
 * already updated it for the current I/O when the tick runs. A gap with a
 * writer blocked on a full pipe is not idle (pa_delta_set_time()).
 */
static unsigned int pa_decide(struct pipe_inode_info *p,
			      struct pipe_adapt_state *s,
			      const struct pipe_adapt_config *config,
			      struct pa_delta *d)
{
	const struct pipe_adapt_stats *st = &s->st;
	const struct pipe_adapt_snap *snap = &s->snap;
	unsigned long now = jiffies;
	u32 window = max(config->window_ms, 1U);
	struct pa_params pp;
	u64 empty_ns, below_half_ns;
	bool empty_gap, below_half_gap;

	memset(d, 0, sizeof(*d));
	d->window_ms = window;
	d->cur_slots = p->buffers;
	d->occ_now = p->nrbufs;
#ifdef PIPE_ADAPT_SELFTEST
	if (config->grow == PA_OSCILLATOR && config->shrink == PA_OSCILLATOR) {
		s->t_last_decide = now;
		return p->buffers < config->max_slots ? config->max_slots :
			config->min_slots;
	}
#endif
	/*
	 * Once per decision; the open interval is counted up to now. The
	 * flags are the state before this call (the previous tick), which
	 * is what the idle windows were spent in.
	 */
	pipe_adapt_time_signals(p, 0, &empty_ns, &below_half_ns, &empty_gap,
				&below_half_gap);
	if (!s->t_last_decide) {
		/*
		 * First window: a new pipe, or adaptive was switched off and
		 * on again (the tick clears t_last_decide then, #9). Start
		 * measuring from now and drop history from before the gap.
		 */
		memset(&s->pol, 0, sizeof(s->pol));
		pa_snap_take(&s->snap, st, empty_ns, below_half_ns);
		s->t_last_decide = now;
		return p->buffers;
	}

	pa_delta_set_time(d, jiffies_to_msecs(now - s->t_last_decide), window,
			  p->waiting_writers);
	d->bytes_in = st->bytes_in - snap->bytes_in;
	d->bytes_out = st->bytes_out - snap->bytes_out;
	d->full_wait_ns = st->full_wait_ns - snap->full_wait_ns;
	d->empty_wait_ns = st->empty_wait_ns - snap->empty_wait_ns;
	d->full_waits = st->full_waits - snap->full_waits;
	d->empty_waits = st->empty_waits - snap->empty_waits;
	d->eagain = st->eagain - snap->eagain;
	d->occ_max = st->occ_max;
	d->empty_ns = pa_time_signal_delta(empty_ns, snap->empty_ns, empty_gap,
					   d);
	d->below_half_ns = pa_time_signal_delta(below_half_ns,
						snap->below_half_ns,
						below_half_gap, d);
	pa_snap_take(&s->snap, st, empty_ns, below_half_ns);
	s->t_last_decide = now;

	if (config->grow == PA_GROW_OFF && config->shrink == PA_SHRINK_OFF)
		return p->buffers;
	memcpy(pp.p, config->params, sizeof(pp.p));
	pp.window_ms = window;
	return pa_policy_decide(&s->pol, d, config->grow, config->shrink, &pp);
}

unsigned int pipe_adapt_decide(struct pipe_inode_info *p,
			       struct pipe_adapt_state *s)
{
	struct pipe_adapt_config config;
	struct pa_delta d;

	pipe_adapt_get_config(&config);
	return pa_decide(p, s, &config, &d);
}

#define PA_WIN_VERSION	1

static const char *pa_result(unsigned int cur, unsigned int target,
			     unsigned int now, bool allowed)
{
	if (target == cur)
		return "keep";
	if (!allowed)
		return "denied";
	if (now == cur)
		return "deferred";
	if (now > cur)
		return "grow";
	return now > target ? "partial" : "shrink";
}

/* fs.pipe-adaptive-debug=2: one line per decided window (#4). */
static void pa_trace_window(struct pipe_inode_info *p,
			    const struct pa_delta *d, unsigned int cur,
			    unsigned int target, bool allowed)
{
	trace_printk(
		"pipe_adapt_win: %u,%p,%llu,%u,%u,%u,%u,%u,%s,%llu,%llu,%llu,%llu,%llu,%llu,%u,%u,%u,%u,%u,%u\n",
		PA_WIN_VERSION, p, div_u64(ktime_get_ns(), NSEC_PER_MSEC),
		d->elapsed_ms, cur, d->occ_now, target, p->buffers,
		pa_result(cur, target, p->buffers, allowed),
		d->bytes_in, d->bytes_out, d->full_wait_ns, d->empty_wait_ns,
		d->empty_ns, d->below_half_ns, d->full_waits, d->empty_waits,
		d->eagain, d->occ_max, d->idle_windows, d->writers_waiting);
}

static void pa_tick(struct pipe_inode_info *p)
{
	struct pipe_adapt_config config;
	struct pa_delta d;
	unsigned int cur, target, window;
	bool allowed = false;

	/* Cheap gates, followed by full locked-snapshot revalidation. */
	if (!READ_ONCE(pipe_adapt_config.enabled) || p->adapt.user_set)
		return;
	window = READ_ONCE(pipe_adapt_config.window_ms);
	if (!time_after_eq(jiffies, p->adapt.t_last_decide +
			   msecs_to_jiffies(window)))
		return;
	pipe_adapt_get_config(&config);
	if (!config.enabled || p->adapt.user_set ||
	    !time_after_eq(jiffies, p->adapt.t_last_decide +
			  msecs_to_jiffies(config.window_ms)))
		return;
	/*
	 * First decision since fs.pipe-adaptive went 0->1 (#9): drop the
	 * pre-off baseline so [2] starts a fresh window (t_last_decide == 0)
	 * instead of replaying the whole off period as idle windows.
	 * pa_enabled_at is ordered before config by pipe_adapt_config_lock.
	 */
	if (time_before(p->adapt.t_last_decide, READ_ONCE(pa_enabled_at)))
		p->adapt.t_last_decide = 0;
	cur = p->buffers;
	target = pa_decide(p, &p->adapt, &config, &d);
	/*
	 * The next window starts at the current occupancy. Reads only lower
	 * it, so with the write-end samples this is the window maximum even
	 * when the window has no write at all.
	 */
	p->adapt.st.occ_max = p->nrbufs;
	atomic64_inc(&pa_decide_count);
	if (target != cur) {
		unsigned int want = target;
		bool jump = false;

		/* v3 reactivation: a pipe shrunk while idle grows straight back */
		if (target > cur && p->adapt.reclaimed_from > target &&
		    pa_budget_available(p, p->adapt.reclaimed_from)) {
			want = p->adapt.reclaimed_from;
			jump = true;
		}
		allowed = pipe_adapt_allowed(p, want);
		if (!allowed && jump) {
			want = target;
			jump = false;
			allowed = pipe_adapt_allowed(p, target);
		}
		if (!allowed && target > cur &&
		    !pa_budget_available(p, target))
			p->adapt.grow_denied = true;
		if (allowed)
			pa_resize_locked_inner(p, want);
		if (p->buffers > cur) {
			if (p->adapt.grow_denied) {
				atomic64_inc(&pa_grow_retry_ok);
				p->adapt.grow_denied = false;
			}
			if (jump)
				atomic64_inc(&pa_reactivate_count);
			if (p->buffers >= p->adapt.reclaimed_from)
				p->adapt.reclaimed_from = 0;
		}
	}
	if (config.debug == 2)
		pa_trace_window(p, &d, cur, target, allowed);
}

int pipe_adapt_resize_locked(struct pipe_inode_info *pipe,
			     unsigned int requested)
{
	return pa_resize_locked_inner(pipe, requested);
}

void __pipe_adapt_tick(struct pipe_inode_info *p)
{
	lockdep_assert_held(&p->mutex);
	pa_tick(p);
	/* [1]: on every exit of pa_tick(), after its resize */
	pa_time_gap_mark(p);
}

static int pa_counter_get(void *data, u64 *value)
{
	*value = atomic64_read(data);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(pa_counter_fops, pa_counter_get, NULL, "%llu\n");

/* v3: reserved slots of the reading process's UID (budget in use). */
static int pa_uid_bufs_get(void *data, u64 *value)
{
	*value = atomic_long_read(&current_user()->pipe_bufs);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(pa_uid_bufs_fops, pa_uid_bufs_get, NULL, "%llu\n");

static void __init pa_counter(const char *name, struct dentry *dir,
			      atomic64_t *counter)
{
	debugfs_create_file_unsafe(name, 0444, dir, counter, &pa_counter_fops);
}

static int pa_sig_get(void *data, u64 *val)
{
	unsigned long idx = (unsigned long)data;
	u64 sum = 0;
	int cpu;

	for_each_possible_cpu(cpu)
		sum += per_cpu(pa_sig, cpu).v[idx];
	*val = sum;
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(pa_sig_fops, pa_sig_get, NULL, "%llu\n");

static int pa_dump_columns_show(struct seq_file *m, void *v)
{
	size_t i;

	seq_puts(m, PA_DUMP_META);
	for (i = 0; i < ARRAY_SIZE(pa_dump_cols); i++)
		seq_printf(m, ",%s", pa_dump_cols[i].name);
	seq_putc(m, '\n');
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(pa_dump_columns);

static u32 pa_dump_version = PA_DUMP_VERSION;

static int __init pipe_adapt_init_interfaces(void)
{
	struct dentry *dir, *sig;
	unsigned long i;

#ifdef CONFIG_SYSCTL
	if (!register_sysctl("fs", pipe_adapt_sysctls))
		return -ENOMEM;
#endif
	dir = debugfs_create_dir("pipe_adapt", NULL);
	pa_counter("grow_count", dir, &pa_grow_count);
	pa_counter("shrink_count", dir, &pa_shrink_count);
	pa_counter("ebusy_count", dir, &pa_ebusy_count);
	pa_counter("enomem_count", dir, &pa_enomem_count);
	pa_counter("denied_count", dir, &pa_denied_count);
	pa_counter("denied_range", dir, &pa_denied_range);
	pa_counter("denied_budget", dir, &pa_denied_budget);
	pa_counter("decide_count", dir, &pa_decide_count);
	pa_counter("total_slots", dir, &pa_total_slots);
	pa_counter("peak_total_slots", dir, &pa_peak_total_slots);
	pa_counter("resize_ns_total", dir, &pa_resize_ns_total);
	pa_counter("idle_reclaim_count", dir, &pa_idle_reclaim_count);
	pa_counter("idle_reclaim_slots", dir, &pa_idle_reclaim_slots);
	pa_counter("idle_scan_count", dir, &pa_idle_scan_count);
	pa_counter("idle_scan_ns", dir, &pa_idle_scan_ns);
	pa_counter("idle_skip_busy", dir, &pa_idle_skip_busy);
	pa_counter("grow_retry_ok", dir, &pa_grow_retry_ok);
	pa_counter("reactivate_count", dir, &pa_reactivate_count);
	pa_counter("nr_pipes", dir, &pa_nr_pipes);
	debugfs_create_file_unsafe("uid_pipe_bufs", 0444, dir, NULL,
				   &pa_uid_bufs_fops);

	/* [1] dump format and per-cpu signal totals */
	debugfs_create_file("dump_columns", 0444, dir, NULL,
			    &pa_dump_columns_fops);
	debugfs_create_u32("dump_version", 0444, dir, &pa_dump_version);
	sig = debugfs_create_dir("signal", dir);
	for (i = 0; i < PA_SIG_NR; i++)
		debugfs_create_file_unsafe(pa_sig_names[i], 0444, sig,
					   (void *)i, &pa_sig_fops);
	return 0;
}
fs_initcall(pipe_adapt_init_interfaces);
