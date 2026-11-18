// SPDX-License-Identifier: GPL-2.0
/* Controls and eligibility for adaptive pipe capacity. */
#include <linux/init.h>
#include <linux/log2.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/pipe_fs_i.h>
#include <linux/spinlock.h>
#include <linux/sysctl.h>

#define PIPE_ADAPT_MIN_PAGES	2U
#define PIPE_ADAPT_MAX_PAGES	((1U << 31) >> PAGE_SHIFT)

static struct pipe_adapt_config pipe_adapt_config = {
	.enabled = 0,
	.min_pages = PIPE_ADAPT_MIN_PAGES,
	.max_pages = (1U << 20) >> PAGE_SHIFT,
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

/**
 * pipe_adapt_allowed_locked - check the global and per-pipe opt-outs
 * @pipe: pipe whose mutex is held by the caller
 *
 * This is an eligibility check only, not a size or budget authorization.
 * It never resizes the pipe or changes its accounting.
 */
bool pipe_adapt_allowed_locked(struct pipe_inode_info *pipe)
{
	struct pipe_adapt_config config;

	lockdep_assert_held(&pipe->mutex);
	pipe_adapt_get_config(&config);
	return config.enabled && !pipe->adapt.user_set;
}

/**
 * pipe_adapt_constrain - bound an automatic request without reserving budget
 * @pipe: pipe whose mutex is held by the caller
 * @requested_slots: requested nonzero power-of-two capacity in slots
 *
 * Returns the current capacity to defer an ineligible, invalid or infeasible
 * request. Never reverses the requested direction or discards occupied slots.
 * The returned capacity is not a budget authorization; the apply entrypoint
 * reserves the creator's budget before committing the resize.
 */
unsigned int pipe_adapt_constrain(struct pipe_inode_info *pipe,
				 unsigned int requested_slots)
{
	struct pipe_adapt_config config;
	unsigned int current_slots = pipe->buffers;
	unsigned int upper, lower, target;

	lockdep_assert_held(&pipe->mutex);
	pipe_adapt_get_config(&config);
	if (!config.enabled || pipe->adapt.user_set ||
	    !requested_slots || !is_power_of_2(requested_slots) ||
	    requested_slots > PIPE_ADAPT_MAX_PAGES ||
	    requested_slots == current_slots)
		return current_slots;

	upper = READ_ONCE(pipe_max_size) >> PAGE_SHIFT;
	if (!upper)
		return current_slots;
	upper = min_t(unsigned int, config.max_pages,
		      rounddown_pow_of_two(upper));
	if (config.min_pages > upper)
		return current_slots;

	lower = config.min_pages;
	if (requested_slots < current_slots)
		lower = max_t(unsigned int, lower,
			      roundup_pow_of_two(max(pipe->nrbufs, 1U)));
	if (lower > upper)
		return current_slots;
	target = clamp(requested_slots, lower, upper);
	if ((requested_slots > current_slots && target <= current_slots) ||
	    (requested_slots < current_slots && target >= current_slots))
		return current_slots;
	return target;
}

#ifdef CONFIG_SYSCTL
static DEFINE_MUTEX(pipe_adapt_sysctl_mutex);

static bool pipe_adapt_config_valid(const struct pipe_adapt_config *config)
{
	return config->enabled <= 1 &&
		config->min_pages >= PIPE_ADAPT_MIN_PAGES &&
		config->max_pages <= PIPE_ADAPT_MAX_PAGES &&
		config->min_pages <= config->max_pages &&
		is_power_of_2(config->min_pages) &&
		is_power_of_2(config->max_pages);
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
	else if (table->data == &pipe_adapt_config.min_pages)
		field = &next.min_pages;
	else
		field = &next.max_pages;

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

	/* User memory access must stay outside this short snapshot lock. */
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
		.procname = "pipe-adaptive-min-pages",
		.data = &pipe_adapt_config.min_pages,
		.maxlen = sizeof(pipe_adapt_config.min_pages),
		.mode = 0644,
		.proc_handler = pipe_adapt_sysctl,
	},
	{
		.procname = "pipe-adaptive-max-pages",
		.data = &pipe_adapt_config.max_pages,
		.maxlen = sizeof(pipe_adapt_config.max_pages),
		.mode = 0644,
		.proc_handler = pipe_adapt_sysctl,
	},
	{ }
};

static int __init pipe_adapt_sysctl_init(void)
{
	if (!register_sysctl("fs", pipe_adapt_sysctls))
		return -ENOMEM;
	return 0;
}
fs_initcall(pipe_adapt_sysctl_init);
#endif /* CONFIG_SYSCTL */
