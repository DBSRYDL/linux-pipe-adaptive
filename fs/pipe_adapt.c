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
#include <linux/pipe_fs_i.h>
#include <linux/sched/user.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/sysctl.h>

static atomic64_t pa_grow_count;
static atomic64_t pa_shrink_count;
static atomic64_t pa_ebusy_count;
static atomic64_t pa_enomem_count;
static atomic64_t pa_denied_count;
static atomic64_t pa_denied_range;
static atomic64_t pa_denied_budget;
static atomic64_t pa_decide_count;

static void pa_deny(atomic64_t *reason)
{
	atomic64_inc(reason);
	atomic64_inc(&pa_denied_count);
}

#define PIPE_ADAPT_MIN_SLOTS	2U
#define PIPE_ADAPT_MAX_SLOTS	((1U << 31) >> PAGE_SHIFT)

static struct pipe_adapt_config pipe_adapt_config = {
	.enabled = 0,
	.min_slots = PIPE_ADAPT_MIN_SLOTS,
	.max_slots = (1U << 20) >> PAGE_SHIFT,
	.window_ms = 100,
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
int pipe_adapt_resize_locked(struct pipe_inode_info *pipe,
			     unsigned int requested)
{
	enum pa_defer_reason reason;
	unsigned int target, old_slots = pipe->buffers;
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
	ret = pipe_resize_auto_locked(pipe, target);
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
		config->min_slots >= 1 &&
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
	int ret;

	/* Serialize cross-field validation, including the userspace parse. */
	mutex_lock(&pipe_adapt_sysctl_mutex);
	pipe_adapt_get_config(&next);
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

	/* User memory access must stay outside this short snapshot lock. */
	spin_lock(&pipe_adapt_config_lock);
	pipe_adapt_config = next;
	spin_unlock(&pipe_adapt_config_lock);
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

void pipe_adapt_init(struct pipe_inode_info *p)
{
	memset(&p->adapt, 0, sizeof(p->adapt));
#ifdef PIPE_ADAPT_SELFTEST
	atomic_set(&p->adapt.test_alloc_flags, 0);
	init_completion(&p->adapt.test_alloc_resume);
#endif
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
	/* Preserve the signal owner's resize notification entrypoint. */
	p->adapt.st.occ_max = min(p->adapt.st.occ_max, new_slots);
}

/* ---- [2] decision policy ------------------------------------------- */

static void pa_snap_take(struct pipe_adapt_snap *snap,
			 const struct pipe_adapt_stats *st)
{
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
	if (!s->t_last_decide) {
		/*
		 * First window: a new pipe, or adaptive was switched off and
		 * on again (the tick clears t_last_decide then, #9). Start
		 * measuring from now and drop history from before the gap.
		 */
		memset(&s->pol, 0, sizeof(s->pol));
		pa_snap_take(&s->snap, st);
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
	pa_snap_take(&s->snap, st);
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

void pipe_adapt_tick(struct pipe_inode_info *p)
{
	struct pipe_adapt_config config;
	struct pa_delta d;
	unsigned int cur, target, window;
	bool allowed = false;

	lockdep_assert_held(&p->mutex);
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
		allowed = pipe_adapt_allowed(p, target);
		if (allowed)
			pipe_adapt_resize_locked(p, target);
	}
	if (config.debug == 2)
		pa_trace_window(p, &d, cur, target, allowed);
}

static int pa_counter_get(void *data, u64 *value)
{
	*value = atomic64_read(data);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(pa_counter_fops, pa_counter_get, NULL, "%llu\n");

static void __init pa_counter(const char *name, struct dentry *dir,
			      atomic64_t *counter)
{
	debugfs_create_file_unsafe(name, 0444, dir, counter, &pa_counter_fops);
}

static int __init pipe_adapt_init_interfaces(void)
{
	struct dentry *dir;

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
	return 0;
}
fs_initcall(pipe_adapt_init_interfaces);

/*
 * TODO(#2): pipe_adapt_release() for free_pipe_info(), pending approval of
 * the hook location. It will only emit the debug dump.
 * TODO(#4): debug dump format (CSV columns, version) and the
 * fs.pipe-adaptive-debug sysctl.
 */
