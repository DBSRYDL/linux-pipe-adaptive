// SPDX-License-Identifier: GPL-2.0
/*
 * Adaptive pipe sizing.
 *
 * All new logic for adaptive pipe sizing lives here, including sysctl and
 * debugfs registration. fs/pipe.c only calls the hooks. Module owners:
 * [1] signal, [2] policy, [3] resize, [4] constraint, [5] eval.
 *
 * [1] signal collection is implemented. [2]-[4] are still stubs: decide()
 * keeps the current size, so pipe sizes never change.
 */
#include <linux/atomic.h>
#include <linux/debugfs.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/mutex.h>
#include <linux/percpu.h>
#include <linux/pipe_fs_i.h>
#include <linux/printk.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/sysctl.h>
#include <linux/timekeeping.h>

static int sysctl_pipe_adaptive __read_mostly;
static int sysctl_pipe_adaptive_debug __read_mostly;

DEFINE_STATIC_KEY_FALSE(pipe_adapt_key);

/*
 * TODO(#1): the off-mode boundary is decided here and only here.
 *   true:  hooks collect even while fs.pipe-adaptive=0 (README §2 as written)
 *   false: hooks are patched out while off, so the off cost is ~0 (#1)
 */
static const bool pa_collect_when_off = true;

static void pa_sync_collect_key(void)
{
	if (pa_collect_when_off || READ_ONCE(sysctl_pipe_adaptive))
		static_branch_enable(&pipe_adapt_key);
	else
		static_branch_disable(&pipe_adapt_key);
}

/* ---- global counters ---------------------------------------------- */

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
};

struct pa_sig {
	u64 v[PA_SIG_NR];
};
static DEFINE_PER_CPU(struct pa_sig, pa_sig);

static inline void pa_sig_add(enum pa_sig_ctr idx, u64 val)
{
	this_cpu_add(pa_sig.v[idx], val);
}

/* README §7 counters, owned by [2]-[4]: rare events, so atomic64_t. */
static atomic64_t pa_grow_count;	/* [3] */
static atomic64_t pa_shrink_count;	/* [3] */
static atomic64_t pa_ebusy_count;	/* [3] */
static atomic64_t pa_denied_count;	/* [4] */
static atomic64_t pa_decide_count;	/* [2] */

/* ---- debug dump format -------------------------------------------- */

struct pa_dump_col {
	const char *name;
	size_t off;
	size_t size;
};

#define PA_COL(f) {							\
	.name = #f,							\
	.off = offsetof(struct pipe_adapt_stats, f),			\
	.size = sizeof_field(struct pipe_adapt_stats, f),		\
}

/*
 * TODO(#4): column order is pending agreement with [5]. Edit only this
 * table and bump PA_DUMP_VERSION; the dump line and debugfs dump_columns
 * are both generated from it. Stats columns: README §4 core fields, then
 * the #3 experimental fields in #3 order.
 */
#define PA_DUMP_VERSION	1
#define PA_DUMP_META	"v,pipe_id,life_ms,buffers"

static const struct pa_dump_col pa_dump_cols[] = {
	PA_COL(bytes_in), PA_COL(bytes_out),
	PA_COL(full_wait_ns), PA_COL(empty_wait_ns),
	PA_COL(full_waits), PA_COL(empty_waits),
	PA_COL(eagain), PA_COL(occ_max),
	PA_COL(last_full), PA_COL(last_active),
	PA_COL(nb_partial), PA_COL(empty_eagain),
	PA_COL(write_calls), PA_COL(read_calls),
	PA_COL(full_rewaits), PA_COL(occ_sum), PA_COL(occ_samples),
	PA_COL(merges), PA_COL(max_waiting_writers), PA_COL(resizes),
	PA_COL(occ_max_life), PA_COL(t_created),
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

/* ---- [1] signal collection ---------------------------------------- */

static inline void pa_note_occ(struct pipe_adapt_stats *st, unsigned int occ)
{
	if (occ > st->occ_max)
		st->occ_max = occ;
	if (occ > st->occ_max_life)
		st->occ_max_life = occ;
}

void pipe_adapt_init(struct pipe_inode_info *p)
{
	memset(&p->adapt, 0, sizeof(p->adapt));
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
		break;
	case PA_EV_READ:
		st->bytes_out += val;
		st->read_calls++;
		st->last_active = jiffies;
		pa_sig_add(PA_SIG_BYTES_OUT, val);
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

/* ktime_get_ns() is only called here, i.e. only on paths about to sleep. */
u64 __pipe_adapt_wait_begin(struct pipe_inode_info *p,
			    enum pipe_adapt_event ev)
{
	struct pipe_adapt_stats *st = &p->adapt.st;

	if (ev == PA_EV_FULL_WAIT) {
		st->last_full = jiffies;
		pa_note_occ(st, p->nrbufs);
		if (p->waiting_writers > st->max_waiting_writers)
			st->max_waiting_writers = p->waiting_writers;
	}
	return ktime_get_ns();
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
	struct pipe_adapt_stats *st = &p->adapt.st;

	/* [1] bookkeeping only. total_slots belongs to [3] (#5). */
	st->resizes++;
	if (st->occ_max > new_slots)
		st->occ_max = new_slots;
	pa_sig_add(PA_SIG_RESIZES, 1);
}

void pipe_adapt_release(struct pipe_inode_info *p)
{
	const struct pipe_adapt_stats *st = &p->adapt.st;
	char buf[PA_DUMP_LEN];
	size_t i;
	int n;

	if (!READ_ONCE(sysctl_pipe_adaptive_debug))
		return;

	n = scnprintf(buf, sizeof(buf), "%d,%p,%u,%u", PA_DUMP_VERSION, p,
		      jiffies_to_msecs(jiffies - st->t_created), p->buffers);
	for (i = 0; i < ARRAY_SIZE(pa_dump_cols); i++)
		n += scnprintf(buf + n, sizeof(buf) - n, ",%llu",
			       pa_dump_read(st, &pa_dump_cols[i]));
	pr_info("pipe_adapt_dump: %s\n", buf);
}

/* ---- flow: [2] decide -> [4] allowed -> [3] resize ----------------- */

void __pipe_adapt_tick(struct pipe_inode_info *p)
{
	struct pipe_adapt_state *s = &p->adapt;
	unsigned long last_decide = s->t_last_decide;
	unsigned int target;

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

/* ---- sysctl ------------------------------------------------------- */

static DEFINE_MUTEX(pa_sysctl_lock);

static int pa_adaptive_handler(struct ctl_table *table, int write,
			       void __user *buffer, size_t *lenp, loff_t *ppos)
{
	int ret;

	mutex_lock(&pa_sysctl_lock);
	ret = proc_dointvec_minmax(table, write, buffer, lenp, ppos);
	if (!ret && write)
		pa_sync_collect_key();
	mutex_unlock(&pa_sysctl_lock);
	return ret;
}

static struct ctl_table pipe_adapt_sysctls[] = {
	{
		.procname	= "pipe-adaptive",
		.data		= &sysctl_pipe_adaptive,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= pa_adaptive_handler,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_ONE,
	},
	{
		.procname	= "pipe-adaptive-debug",
		.data		= &sysctl_pipe_adaptive_debug,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_ONE,
	},
	{ }
};

/* ---- debugfs ------------------------------------------------------ */

static int pa_atomic64_get(void *data, u64 *val)
{
	*val = atomic64_read(data);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(pa_atomic64_fops, pa_atomic64_get, NULL, "%llu\n");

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

static void __init pa_debugfs_atomic(const char *name, struct dentry *dir,
				     atomic64_t *ctr)
{
	debugfs_create_file_unsafe(name, 0444, dir, ctr, &pa_atomic64_fops);
}

static int __init pipe_adapt_init_interfaces(void)
{
	struct dentry *dir, *sig;
	unsigned long i;

	register_sysctl("fs", pipe_adapt_sysctls);
	pa_sync_collect_key();

	dir = debugfs_create_dir("pipe_adapt", NULL);
	pa_debugfs_atomic("grow_count", dir, &pa_grow_count);
	pa_debugfs_atomic("shrink_count", dir, &pa_shrink_count);
	pa_debugfs_atomic("ebusy_count", dir, &pa_ebusy_count);
	pa_debugfs_atomic("denied_count", dir, &pa_denied_count);
	pa_debugfs_atomic("decide_count", dir, &pa_decide_count);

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
