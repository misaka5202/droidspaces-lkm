// SPDX-License-Identifier: GPL-2.0-only
/*
 * droid_lkm_pids: pids controller emulation (6.1 port)
 *
 * Ported from the Plan B design of ai-luo2006/droidspaces-6.12-pmb110, for
 * OPPO Find X7 / MT6989 / 6.1.157-android14-11 / KMI android14-6.1。
 *
 * Differences from the 6.12 original:
 *   - no HooKern / Type_info / KernCall framework; probes use an optional register_kprobe()
 *     resolved via KallRecon (see common.c; degrade and skip if unresolved);
 *   - hk_regs_return() is equivalent to regs->pc = regs->regs[30] (arm64 LR);
 *   - the display layer appends output with kretprobes, no inline hook;
 *   - KallRecon reuses the 6.1 version from this repository's net_ip6nat/kr/.
 *
 * Three-layer design (as in the original):
 *   display      kretprobes append "pids" before cgroup_controllers_show / proc_cgroupstats_show
 *            return, turning the Droidspaces check green
 *   file         cgroup_add_dfl_cftypes() on the memory controller adds
 *            pids.max / pids.current / pids.stats
 *   enforcement  a kprobe intercepts cgroup_can_fork; over the limit it writes -EAGAIN and returns
 *            (body not executed), cgroup_post_fork counts +1,
 *            cgroup_exit counts -1, cgroup_rmdir clears state
 *
 * Loading: insmod, no autostart at boot. All probes are best-effort;
 * anything that cannot be installed is skipped, the kernel stays as it was, never panics.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/xarray.h>
#include <linux/cgroup.h>
#include <linux/cgroup-defs.h>
#include <linux/kernfs.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/atomic.h>
#include <linux/seq_file.h>
#include <linux/version.h>
#include <linux/smp.h>
#include <linux/spinlock.h>

#include "hk/hk.h"
#include "hk/hk_inline.h"
#include "common.h"

#define TAG "droid_lkm_pids"
#define pids_info(fmt, ...)  pr_info("[" TAG "] " fmt, ##__VA_ARGS__)
#define pids_warn(fmt, ...)  pr_warn("[" TAG "] " fmt, ##__VA_ARGS__)
#define pids_err(fmt, ...)   pr_err("[" TAG "] " fmt, ##__VA_ARGS__)

/* ---------------------------------------------------------------- state --- */

/* per-cgroup state, keyed by struct cgroup * */
struct pids_priv {
	atomic64_t counter;	/* this cgroup + all descendants (hierarchical sum) */
	atomic64_t limit;	/* 0=disabled; S64_MAX="max" unlimited */
	atomic_t dead;		/* 1=cgroup rmdir'ed, waiting to be reclaimed */
};

static DEFINE_XARRAY(pids_xa);

/*
 * [Safety] entry lifetime (the same three defects as in the cpu module).
 *
 * Old code: bare struct cgroup * in an xarray, xa_erase directly in the cgroup_rmdir kprobe,
 * and **no kfree**: every pids_priv leaked forever. Worse, after the
 * cgroup was freed the pointer could be reused by a new one, so a new container would inherit the previous
 * container's pids limit.
 *
 * Now: creating an entry pins the cgroup with percpu_ref_get(&cgrp->self.refcnt) (equivalent to
 * cgroup_get()), so the address is not reused while the entry lives; the kprobe only sets dead,
 * and a reaper workqueue removes the entry, drops the reference and frees it RCU-safely.
 */
static DEFINE_MUTEX(pids_lock);
static struct delayed_work pids_reap_work;
#define PIDS_REAP_MS 1000

static void pids_cgroup_get(struct cgroup *cgrp)
{
	if (!(READ_ONCE(cgrp->self.flags) & CSS_NO_REF))
		percpu_ref_get(&cgrp->self.refcnt);
}

static void pids_cgroup_put(struct cgroup *cgrp)
{
	if (!(READ_ONCE(cgrp->self.flags) & CSS_NO_REF))
		percpu_ref_put(&cgrp->self.refcnt);
}

/* index already removed; call in sleepable context */
static void pids_free_entry(unsigned long idx, struct pids_priv *p)
{
	pids_cgroup_put((struct cgroup *)idx);
	synchronize_rcu();
	kfree(p);
}

/* readers may dereference safely after rcu_read_lock() */
static struct pids_priv *pids_find(struct cgroup *cgrp)
{
	return xa_load(&pids_xa, (unsigned long)cgrp);
}

#define pids_next_ancestor(c)	((c)->self.parent ? (c)->self.parent->cgroup : NULL)

/* hierarchy check: walk up the ancestors; -EAGAIN if any is over its limit */
static int pids_check(struct cgroup *cgrp)
{
	struct cgroup *c;
	int ret = 0;

	/* Contract of pids_find(): the reader must be in an RCU read section (entries are freed by RCU) */
	rcu_read_lock();
	for (c = cgrp; c; c = pids_next_ancestor(c)) {
		struct pids_priv *p = pids_find(c);
		s64 limit, cur;

		if (!p)
			continue;
		limit = atomic64_read(&p->limit);
		if (limit == S64_MAX)
			continue;
		cur = atomic64_read(&p->counter);
		if (cur < 0)	/* unknown count: do not enforce on a guess */
			continue;
		if (cur + 1 > limit) {
			ret = -EAGAIN;
			break;
		}
	}
	rcu_read_unlock();
	return ret;
}

/* hierarchical accounting: +1 or -1, summed along the ancestors */
static void pids_charge(struct cgroup *cgrp, int add)
{
	struct cgroup *c;

	rcu_read_lock();
	for (c = cgrp; c; c = pids_next_ancestor(c)) {
		struct pids_priv *p = pids_find(c);
		long v;

		if (!p)
			continue;
		if (atomic64_read(&p->counter) < 0)
			continue;	/* unknown count: leave it unknown until resync */
		v = atomic64_add_return(add, &p->counter);
		if (v < 0)
			atomic64_set(&p->counter, 0);
	}
	rcu_read_unlock();
}

/* ------------------------------------------------------------ layout check ---
 *
 * struct css_set starts with subsys[CGROUP_SUBSYS_COUNT]; the offset of dfl_cgrp depends on
 * how many controllers the running kernel built. Count them from cgroup_subsys[] at runtime, convert to
 * an offset and double check. If it fails, no fork/exit probes; only the display and file layers stay.
 */

static unsigned long ctl_css_dfl_cgrp_off;
static unsigned long ctl_task_cgroups_off;
static unsigned long ctl_kargs_cset_off;
static unsigned long ctl_kn_priv_off;
static bool ctl_layout_ok;



static void ctl_layout_init(void)
{
	struct ctl_layout lay;
	int ret;

	/*
	 * The layout probe (resolve anchors -> count controllers -> correct offsets -> two checks) moved to
	 * common.c, shared with droid_lkm_cpu. The two modules used to each write their own
	 * and check strength had drifted (cpu lacked the init_task.cgroups check).
	 */
	ret = ctl_layout_probe(&lay, "droid_lkm_pids");
	if (ret) {
		pids_warn("layout probe failed (%d), hooks stay off\n", ret);
		return;
	}

	ctl_css_dfl_cgrp_off = lay.css_dfl_cgrp_off;
	ctl_task_cgroups_off = lay.task_cgroups_off;
	ctl_kargs_cset_off = offsetof(struct kernel_clone_args, cset);
	ctl_kn_priv_off = lay.kn_priv_off;

	ctl_layout_ok = true;
	pids_info("layout verified: controllers=%d (built against %d)\n",
		  lay.controllers, lay.built_against);
}

static struct cgroup *ctl_css_dfl_cgrp(struct css_set *cset)
{
	unsigned long v;

	if (!ctl_layout_ok || !cset)
		return NULL;
	if (!ctl_read_ptr((unsigned long)cset + ctl_css_dfl_cgrp_off, &v))
		return NULL;
	return (struct cgroup *)v;
}

static struct cgroup *ctl_task_dfl_cgrp(struct task_struct *tsk)
{
	unsigned long v;

	if (!ctl_layout_ok || !tsk)
		return NULL;
	if (!ctl_read_ptr((unsigned long)tsk + ctl_task_cgroups_off, &v))
		return NULL;
	return ctl_css_dfl_cgrp((struct css_set *)v);
}

/* ------------------------------------------------------------ diagnostic counters --- */

static atomic_t ctl_n_subtree;
static atomic_t ctl_n_strip;
static atomic_t ctl_n_rewrite;
static atomic_t ctl_n_fork;
static atomic_t ctl_n_charged;
static atomic_t ctl_n_refused;
static atomic_t ctl_n_rmdir;

/* -------------------------------------------------- B3 subtree translation --- */

static const char *const ctl_strip_names[] = { "pids", "cpu" };

static void ctl_blank_name(char *buf, size_t nbytes, const char *name)
{
	size_t nlen = strlen(name);
	size_t i;

	for (i = 0; i + nlen <= nbytes; i++) {
		size_t start = i;
		size_t end = i + nlen;

		if (memcmp(buf + i, name, nlen) != 0)
			continue;
		/* token boundary: cpuset must not be cut down to set */
		if (end < nbytes && buf[end] != ' ' && buf[end] != '\n' &&
		    buf[end] != '\t')
			continue;
		if (start > 0 && (buf[start - 1] == '+' || buf[start - 1] == '-'))
			start--;
		memset(buf + start, ' ', end - start);
		atomic_inc(&ctl_n_strip);
		i = end - 1;
	}
}

/*
 * Rewrite target buffer. A per-CPU buffer cannot be used:
 *   after preempt_enable() the function body (strstrip/strsep) may run after the process migrated to another
 *   CPU, the per-CPU slot gets overwritten by a new call, strsep finds no NUL and overruns,
 *   FORTIFY reports count=SIZE_MAX and then SIGABRT.
 * Use a global buffer: the cgroup.subtree_control write path holds cgroup_mutex throughout,
 * so it is naturally serialised with no concurrent overwrite.
 */
#define CTL_RW_SLOTS 8
static char ctl_rw_bufs[CTL_RW_SLOTS][16];
static atomic_t ctl_rw_idx = ATOMIC_INIT(0);

/*
 * Lock of the two observation tables (rewritten / mem_seen). The kprobe pre-handler may run on several CPUs
 * at once (it runs before the hooked function takes cgroup_mutex), so table access must be serialised.
 * spin_lock_irqsave is legal in atomic context and does not sleep.
 */
static DEFINE_SPINLOCK(ctl_obs_lock);

#define CTL_REWRITTEN_MAX 64
static unsigned long ctl_rewritten[CTL_REWRITTEN_MAX];
static int ctl_n_rewritten;

static bool ctl_already_rewritten(unsigned long cgrp)
{
	int i;
	bool found = false;
	unsigned long flags;

	if (!cgrp)
		return false;
	spin_lock_irqsave(&ctl_obs_lock, flags);
	for (i = 0; i < ctl_n_rewritten; i++) {
		if (ctl_rewritten[i] == cgrp) {
			found = true;
			break;
		}
	}
	spin_unlock_irqrestore(&ctl_obs_lock, flags);
	return found;
}

static void ctl_note_rewritten(unsigned long cgrp)
{
	int i;
	unsigned long flags;

	if (!cgrp || ctl_n_rewritten >= CTL_REWRITTEN_MAX)
		return;
	spin_lock_irqsave(&ctl_obs_lock, flags);
	for (i = 0; i < ctl_n_rewritten; i++)
		if (ctl_rewritten[i] == cgrp)
			break;
	if (i == ctl_n_rewritten && ctl_n_rewritten < CTL_REWRITTEN_MAX)
		ctl_rewritten[ctl_n_rewritten++] = cgrp;
	spin_unlock_irqrestore(&ctl_obs_lock, flags);
}

static void ctl_forget_rewritten(unsigned long cgrp)
{
	int i, j;
	unsigned long flags;

	if (!cgrp)
		return;
	spin_lock_irqsave(&ctl_obs_lock, flags);
	for (i = 0; i < ctl_n_rewritten; i++) {
		if (ctl_rewritten[i] != cgrp)
			continue;
		for (j = i + 1; j < ctl_n_rewritten; j++)
			ctl_rewritten[j - 1] = ctl_rewritten[j];
		ctl_n_rewritten--;
		break;
	}
	spin_unlock_irqrestore(&ctl_obs_lock, flags);
}

/*
 * Observation table of memory enablement.
 *
 * Why kernfs cannot be queried: this is a kprobe pre-handler in atomic context (preemption and
 * interrupts off), where nothing that may sleep is allowed. The old code used
 * kernfs_find_and_get(of->kn->parent, "memory.current") to tell whether memory was
 * enabled, and kernfs_find_and_get_ns() does down_read(&kernfs_rwsem),
 * which schedules under contention. Measured (PHZ110 / Anland 5.x) on exactly this path:
 *
 *   BUG: scheduling while atomic: systemd/29572
 *   __schedule -> schedule_preempt_disabled -> down_read
 *   -> kernfs_find_and_get_ns -> ctl_subtree_pre [droid_lkm_pids]
 *
 * after which the preempt count was corrupted, cascading into del_timer_sync / GIC warnings and a watchdog
 * reboot. A kprobe handler is not "sometimes unable to sleep"; it must never sleep.
 *
 * Trust only our own observations: every write to cgroup.subtree_control passes this hook;
 * when +memory is seen, record the cgroup; a later +pids rewrite consults this table first.
 * Table operations use only spin_lock_irqsave: atomic safe, no new sleeping point.
 *
 * Blind spot: cgroups that enabled memory before the module loaded are not seen. Then +pids
 * is still rewritten to +memory and gets -EFAULT (same behaviour as before this check),
 * without panic. Container cgroups are created after boot and are unaffected.
 */
#define CTL_MEM_MAX 64
static unsigned long ctl_mem_seen[CTL_MEM_MAX];
static int ctl_n_mem_seen;

static bool ctl_memory_seen(unsigned long cgrp)
{
	int i;
	bool found = false;
	unsigned long flags;

	if (!cgrp)
		return false;
	spin_lock_irqsave(&ctl_obs_lock, flags);
	for (i = 0; i < ctl_n_mem_seen; i++) {
		if (ctl_mem_seen[i] == cgrp) {
			found = true;
			break;
		}
	}
	spin_unlock_irqrestore(&ctl_obs_lock, flags);
	return found;
}

static void ctl_note_memory(unsigned long cgrp)
{
	int i;
	unsigned long flags;

	if (!cgrp)
		return;
	spin_lock_irqsave(&ctl_obs_lock, flags);
	for (i = 0; i < ctl_n_mem_seen; i++)
		if (ctl_mem_seen[i] == cgrp)
			break;
	if (i == ctl_n_mem_seen && ctl_n_mem_seen < CTL_MEM_MAX)
		ctl_mem_seen[ctl_n_mem_seen++] = cgrp;
	spin_unlock_irqrestore(&ctl_obs_lock, flags);
}

static void ctl_forget_memory(unsigned long cgrp)
{
	int i, j;
	unsigned long flags;

	if (!cgrp)
		return;
	spin_lock_irqsave(&ctl_obs_lock, flags);
	for (i = 0; i < ctl_n_mem_seen; i++) {
		if (ctl_mem_seen[i] != cgrp)
			continue;
		for (j = i + 1; j < ctl_n_mem_seen; j++)
			ctl_mem_seen[j - 1] = ctl_mem_seen[j];
		ctl_n_mem_seen--;
		break;
	}
	spin_unlock_irqrestore(&ctl_obs_lock, flags);
}

/*
 * Find a name token with a +/- prefix in the write buffer.
 * Returns 1=enable, -1=disable, 0=not mentioned. Token boundary rules match ctl_blank_name,
 * so e.g. "memoryfoo" is not taken for memory. A bare name is not valid input (the kernel
 * returns -EINVAL itself) and is not accepted here either.
 */
static int ctl_buf_token(const char *buf, size_t nbytes, const char *name)
{
	size_t nlen = strlen(name);
	size_t i;

	for (i = 0; i + nlen <= nbytes; i++) {
		size_t start = i, end = i + nlen;
		char sign;

		if (memcmp(buf + i, name, nlen) != 0)
			continue;
		if (end < nbytes && buf[end] != ' ' && buf[end] != '\n' &&
		    buf[end] != '\t' && buf[end] != '\0')
			continue;
		if (start == 0 || (buf[start - 1] != '+' &&
				   buf[start - 1] != '-'))
			continue;
		start--;
		sign = buf[start];
		return sign == '+' ? 1 : -1;
	}
	return 0;
}

static struct kprobe ctl_subtree_probe;

static int ctl_subtree_pre(struct kprobe *p, struct pt_regs *regs)
{
	char *buf = (char *)regs->regs[1];
	size_t nbytes = (size_t)regs->regs[2];
	struct kernfs_open_file *of = (struct kernfs_open_file *)regs->regs[0];
	unsigned long cgrp = 0;
	bool saw_pids = false;
	bool has_enable = false;
	size_t i;
	int j;

	atomic_inc(&ctl_n_subtree);

	if (!buf || !nbytes || nbytes > PAGE_SIZE)
		return 0;

	if (of && of->kn && of->kn->parent)
		cgrp = (unsigned long)of->kn->parent->priv;

	/*
	 * Record what this write intends for memory. A user writing +memory directly (not via our rewrite)
	 * takes this path too, so it is the only place that sees who enabled memory.
	 * Only atomic marking: no kernfs, no lock that might sleep.
	 */
	switch (ctl_buf_token(buf, nbytes, "memory")) {
	case 1:  ctl_note_memory(cgrp);   break;
	case -1: ctl_forget_memory(cgrp); break;
	default: break;
	}

	for (i = 0; i + 4 <= nbytes; i++) {
		if (memcmp(buf + i, "pids", 4) != 0)
			continue;
		if (i > 0 && (buf[i - 1] == '+' || buf[i - 1] == '-')) {
			saw_pids = true;
			break;
		}
	}

	for (j = 0; j < ARRAY_SIZE(ctl_strip_names); j++)
		ctl_blank_name(buf, nbytes, ctl_strip_names[j]);

	for (i = 0; i < nbytes; i++) {
		if (buf[i] != ' ' && buf[i] != '\n' && buf[i] != '\t' &&
		    buf[i] != '\0') {
			has_enable = true;
			break;
		}
	}
	if (has_enable)
		return 0;

	/* only "controllers we invented" such as +pids remain */
	if (!saw_pids)
		return 0;

	/* already translated (= we enabled memory for this cgroup): another +pids
	 * simply succeeds. Empty the buffer; strstrip in the body gets an empty string and returns 0. */
	if (cgrp && ctl_already_rewritten(cgrp)) {
		memset(buf, ' ', nbytes);
		return 0;
	}

	/* cgroup where the user wrote +memory first (not through us): memory is already enabled,
	 * rewriting would enable twice and get EFAULT. Consult our own table; no
	 * kernfs_find_and_get(), which sleeps and is not allowed here. */
	if (cgrp && ctl_memory_seen(cgrp)) {
		memset(buf, ' ', nbytes);
		ctl_note_rewritten(cgrp);
		return 0;
	}

	{
		unsigned int slot = (unsigned int)atomic_inc_return(&ctl_rw_idx) % CTL_RW_SLOTS;

		memcpy(ctl_rw_bufs[slot], "+memory", 8);
		regs->regs[1] = (unsigned long)ctl_rw_bufs[slot];
		regs->regs[2] = 7;
	}
	ctl_note_rewritten(cgrp);
	ctl_note_memory(cgrp);
	atomic_inc(&ctl_n_rewrite);

	return 0;
}

/* ---------------------------------------------------- B2 fork interception --- */

static struct kprobe ctl_can_fork_probe;
static struct hk_inline ctl_can_fork_inline;
static bool ctl_can_fork_inline_live;

static struct hk_inline ctl_post_fork_inline;
static bool ctl_post_fork_inline_live;

static struct hk_inline ctl_exit_inline;
static bool ctl_exit_inline_live;

/*
 * Wrapper of the inline route, compiled only for versions with a **confirmed signature**.
 *
 * A kprobe pre_handler reads arguments from regs only and is naturally cross-version; an inline wrapper must
 * match the original signature exactly, or the arguments are wrong. On 6.1 cgroup_can_fork is
 * (child, kargs), written accordingly here; other versions always use kprobe (see ctl_route).
 */
/* All of 6.1 (including GKIs with a non-zero patchlevel such as 6.1.138):
 * must use a range check; == KERNEL_VERSION(6,1,0) is **false** on 6.1.138
 * (LINUX_VERSION_CODE includes the patchlevel), so the wrapper silently would not compile and fall back to
 * kprobe: it still builds, only the symbols reveal it.
 * Signature (find_x7_kernel/kernel/cgroup/cgroup.c):
 *   int cgroup_can_fork(struct task_struct *, struct kernel_clone_args *)
 *   void cgroup_post_fork(struct task_struct *, struct kernel_clone_args *)
 *   void cgroup_exit(struct task_struct *)
 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 1, 0) && \
    LINUX_VERSION_CODE < KERNEL_VERSION(6, 2, 0)
#define CTL_CAN_FORK_INLINE 1
typedef int (*ctl_can_fork_fn)(struct task_struct *, struct kernel_clone_args *);
typedef void (*ctl_post_fork_fn)(struct task_struct *, struct kernel_clone_args *);
typedef void (*ctl_exit_fn)(struct task_struct *);

static ctl_can_fork_fn ctl_can_fork_orig;
static ctl_post_fork_fn ctl_post_fork_orig;
static ctl_exit_fn ctl_exit_orig;

__nocfi noinline int ctl_can_fork_wrap(struct task_struct *child,
					      struct kernel_clone_args *kargs)
{
	struct cgroup *cgrp;

	atomic_inc(&ctl_n_fork);
	if (ctl_layout_ok) {
		/* as in pre_handler: child->cgroups is not filled at entry,
		 * current's cgroup is the one the child will inherit */
		cgrp = ctl_task_dfl_cgrp(current);
		if (cgrp) {
			atomic_inc(&ctl_n_charged);
			if (pids_check(cgrp)) {
				atomic_inc(&ctl_n_refused);
				return -EAGAIN;
			}
		}
	}
	return ctl_can_fork_orig(child, kargs);
}

/* post_fork: count +1. pre_handler counts at entry; the wrapper also counts before calling the original */
__nocfi noinline void ctl_post_fork_wrap(struct task_struct *child,
						struct kernel_clone_args *kargs)
{
	unsigned long v;
	struct cgroup *cgrp;

	if (ctl_layout_ok && kargs &&
	    ctl_read_ptr((unsigned long)kargs + ctl_kargs_cset_off, &v)) {
		cgrp = ctl_css_dfl_cgrp((struct css_set *)v);
		if (cgrp)
			pids_charge(cgrp, 1);
	}
	ctl_post_fork_orig(child, kargs);
}

/* exit: count -1, also before calling the original */
__nocfi noinline void ctl_exit_wrap(struct task_struct *tsk)
{
	struct cgroup *cgrp;

	if (ctl_layout_ok && tsk) {
		cgrp = ctl_task_dfl_cgrp(tsk);
		if (cgrp)
			pids_charge(cgrp, -1);
	}
	ctl_exit_orig(tsk);
}
#endif /* 6.1 */

static int ctl_can_fork_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct cgroup *cgrp;

	atomic_inc(&ctl_n_fork);

	if (!ctl_layout_ok)
		return 0;

	/* 6.1 cgroup_can_fork(child, kargs): kargs->cset is not filled at entry,
	 * but current is the forker and its cgroup is what the child inherits */
	cgrp = ctl_task_dfl_cgrp(current);
	if (!cgrp)
		return 0;
	atomic_inc(&ctl_n_charged);
	if (!pids_check(cgrp))
		return 0;

	/* over the limit: write -EAGAIN to x0, jump pc to lr, body not executed */
	atomic_inc(&ctl_n_refused);
	regs->regs[0] = (unsigned long)(-EAGAIN);
	regs->pc = regs->regs[30];	/* arm64: equivalent of hk_regs_return */
	return 1;
}

static struct kprobe ctl_fork_probe;

static int ctl_fork_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct kernel_clone_args *kargs =
		(struct kernel_clone_args *)regs->regs[1];
	unsigned long v;
	struct cgroup *cgrp;

	if (!ctl_layout_ok || !kargs)
		return 0;

	/* as in the 6.12 comment: child->cgroups is not assigned at entry; kargs->cset is
	 * the value already filled in by cgroup_can_fork() */
	if (!ctl_read_ptr((unsigned long)kargs + ctl_kargs_cset_off, &v))
		return 0;

	cgrp = ctl_css_dfl_cgrp((struct css_set *)v);
	if (cgrp)
		pids_charge(cgrp, 1);
	return 0;
}

static struct kprobe ctl_exit_probe;

static int ctl_exit_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct task_struct *tsk = (struct task_struct *)regs->regs[0];
	struct cgroup *cgrp;

	if (!ctl_layout_ok || !tsk)
		return 0;

	cgrp = ctl_task_dfl_cgrp(tsk);
	if (cgrp)
		pids_charge(cgrp, -1);
	return 0;
}

static struct kprobe ctl_rmdir_probe;

static int ctl_rmdir_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct kernfs_node *kn = (struct kernfs_node *)regs->regs[0];
	unsigned long v;

	atomic_inc(&ctl_n_rmdir);
	if (!kn)
		return 0;
	if (!ctl_read_ptr((unsigned long)kn + ctl_kn_priv_off, &v))
		return 0;

	/*
	 * [Safety] only set the flag. No xa_erase/kfree in kprobe context:
	 * erase would invalidate p held by concurrent readers, and the old code did not even kfree,
	 * leaking every record. Real removal/freeing is left to pids_reap_work.
	 */
	rcu_read_lock();
	{
		struct pids_priv *cp = xa_load(&pids_xa, v);

		if (cp)
			atomic_set(&cp->dead, 1);
	}
	rcu_read_unlock();

	/*
	 * The observation tables are keyed by cgroup pointer, so deleted cgroups must be cleared: otherwise a
	 * reused pointer gives a false hit (a new cgroup taken as "memory enabled", +pids silently
	 * cleared, limit not applied). Only integer indices are touched here: atomic safe.
	 */
	if (v) {
		ctl_forget_rewritten(v);
		ctl_forget_memory(v);
	}
	return 0;
}

/* ------------------------------------------------ dead entry reclaim queue --- */

/*
 * The cgroup_rmdir probe only sets dead; here marked entries are periodically removed,
 * the cgroup reference dropped and memory freed RCU-safely. A workqueue rather than the kprobe
 * because synchronize_rcu() sleeps.
 */
static bool pids_reap_live;

static void pids_reap_fn(struct work_struct *w)
{
	struct pids_priv *p;
	unsigned long idx;

	xa_for_each(&pids_xa, idx, p) {
		struct pids_priv *victim;

		if (!atomic_read(&p->dead)) {
			int n;

			/* resync: picks up migrations and any missed event */
			mutex_lock(&pids_lock);
			if (xa_load(&pids_xa, idx) == p && !atomic_read(&p->dead)) {
				n = ctl_walk_tasks((struct cgroup *)idx, NULL, NULL);
				if (n >= 0)
					atomic64_set(&p->counter, n);
			}
			mutex_unlock(&pids_lock);
			continue;
		}
		mutex_lock(&pids_lock);
		/*
		 * The unlocked dead check is only a filter and not grounds for removal: between reading 1 and taking
		 * the lock the entry may change: a reuser (pids_max_write holds
		 * pids_lock throughout) resets dead on the same entry, or another path
		 * removes it first. So re-check under the lock that idx still holds this p and dead is still
		 * 1. Same pattern as the tick reclaim of droid_lkm_cpu (cpu_mod.c
		 * erases only if xa_load(...)==p under the lock).
		 */
		if (xa_load(&pids_xa, idx) != p ||
		    !atomic_read(&p->dead)) {
			mutex_unlock(&pids_lock);
			continue;
		}
		victim = xa_erase(&pids_xa, idx);
		mutex_unlock(&pids_lock);
		if (victim)
			pids_free_entry(idx, victim);
	}
	/* idle stop: nothing to watch until pids.max is written again */
	if (!xa_empty(&pids_xa))
		schedule_delayed_work(&pids_reap_work,
				      msecs_to_jiffies(PIDS_REAP_MS));
}

static void pids_start_reaper(void)
{
	INIT_DELAYED_WORK(&pids_reap_work, pids_reap_fn);
	pids_reap_live = true;
}

/* ------------------------------------------------------- B1 file layer --- */

static int pids_max_show(struct seq_file *sf, void *v)
{
	struct pids_priv *p;
	s64 limit = S64_MAX;

	rcu_read_lock();
	p = pids_find(seq_css(sf)->cgroup);
	if (p)
		limit = atomic64_read(&p->limit);
	rcu_read_unlock();

	if (limit == S64_MAX)
		seq_puts(sf, "max\n");
	else
		seq_printf(sf, "%lld\n", (long long)limit);
	return 0;
}

static ssize_t pids_max_write(struct kernfs_open_file *of, char *buf,
			      size_t nbytes, loff_t off)
{
	struct cgroup *cgrp = of->kn->parent->priv;
	char tmp[32];
	size_t i = 0, j = 0;
	s64 val;
	struct pids_priv *p;

	while (i < nbytes && j < sizeof(tmp) - 1 && buf[i] != '\n')
		tmp[j++] = buf[i++];
	tmp[j] = '\0';
	while (j > 0 && (tmp[j - 1] == ' ' || tmp[j - 1] == '\t'))
		tmp[--j] = '\0';

	if (strcmp(tmp, "max") == 0) {
		val = S64_MAX;
	} else {
		char *end;
		long v = simple_strtol(tmp, &end, 10);

		if (end == tmp)
			return -EINVAL;
		while (*end == ' ' || *end == '\t')
			end++;
		if (*end != '\0')
			return -EINVAL;
		val = (s64)v;
		if (val < 0)
			return -EINVAL;
	}

	mutex_lock(&pids_lock);
	p = pids_find(cgrp);
	if (!p) {
		p = kzalloc(sizeof(*p), GFP_KERNEL);
		if (!p) {
			mutex_unlock(&pids_lock);
			return -ENOMEM;
		}
		atomic64_set(&p->limit, S64_MAX);
		atomic_set(&p->dead, 0);
		{
			/*
			 * Count the tasks that are already here. A failed or
			 * truncated walk is not a count: keep the counter
			 * negative (unknown) so no limit decision is made
			 * until a resync succeeds.
			 */
			int n = ctl_walk_tasks(cgrp, NULL, NULL);

			atomic64_set(&p->counter, n >= 0 ? n : -1);
		}
		/* pin the cgroup: the address is not reused while the entry lives, so a new container
		 * does not inherit the previous container's limit */
		pids_cgroup_get(cgrp);
		{
			struct pids_priv *old =
				xa_store(&pids_xa, (unsigned long)cgrp, p,
					 GFP_KERNEL);
			if (xa_is_err(old)) {
				int err = xa_err(old);

				pids_cgroup_put(cgrp);
				kfree(p);
				mutex_unlock(&pids_lock);
				return err;
			}
			if (old) {
				pids_cgroup_put(cgrp);
				kfree(p);
				p = old;
			}
		}
	}
	atomic64_set(&p->limit, val);
	atomic_set(&p->dead, 0);
	mutex_unlock(&pids_lock);
	schedule_delayed_work(&pids_reap_work,
			      msecs_to_jiffies(PIDS_REAP_MS));
	return (ssize_t)nbytes;
}

static u64 pids_current_read_u64(struct cgroup_subsys_state *css,
				 struct cftype *cft)
{
	struct cgroup *cgrp = css->cgroup;
	struct pids_priv *p;
	s64 v = -1;
	int n;

	rcu_read_lock();
	p = pids_find(cgrp);
	if (p)
		v = atomic64_read(&p->counter);
	rcu_read_unlock();
	if (v >= 0)
		return v;

	n = ctl_walk_tasks(cgrp, NULL, NULL);
	return n > 0 ? n : 0;
}

static int pids_stats_show(struct seq_file *sf, void *v)
{
	seq_printf(sf,
		   "subtree=%d strip=%d rewrite=%d fork=%d charged=%d refused=%d "
		   "rmdir=%d layout=%d\n",
		   atomic_read(&ctl_n_subtree), atomic_read(&ctl_n_strip),
		   atomic_read(&ctl_n_rewrite),
		   atomic_read(&ctl_n_fork), atomic_read(&ctl_n_charged),
		   atomic_read(&ctl_n_refused),
		   atomic_read(&ctl_n_rmdir), (int)ctl_layout_ok);
	return 0;
}

static struct cftype pids_max_files[] = {
	{
		.name = "pids.max",
		.flags = CFTYPE_NO_PREFIX | CFTYPE_NOT_ON_ROOT,
		.seq_show = pids_max_show,
		.write = pids_max_write,
	},
	{
		.name = "pids.current",
		.flags = CFTYPE_NO_PREFIX | CFTYPE_NOT_ON_ROOT,
		.read_u64 = pids_current_read_u64,
	},
	{
		.name = "pids.stats",
		.flags = CFTYPE_NO_PREFIX | CFTYPE_NOT_ON_ROOT,
		.seq_show = pids_stats_show,
	},
	{},
};

/* ------------------------------------------------- display layer (kretprobe) --- */

static struct kretprobe ctl_ctrl_show_krp;
static struct kretprobe ctl_cgroupstats_krp;

/* append "pids " after cgroup_controllers_show returns */
static int ctl_ctrl_show_ret(struct kretprobe_instance *ri,
			     struct pt_regs *regs)
{
	struct seq_file *m;
	unsigned long mv;

	memcpy(&mv, ri->data, sizeof(mv));
	m = (struct seq_file *)mv;
	if (!m)
		return 0;
	/* append two controller names: pids (this module) and cpu (needed by the cpu module;
	 * Droidspaces reads cgroup.controllers to detect the v2 path) */
	seq_puts(m, "pids cpu\n");
	return 0;
}

static int ctl_ctrl_show_entry(struct kretprobe_instance *ri,
			       struct pt_regs *regs)
{
	unsigned long m = regs->regs[0];	/* seq_file* */

	memcpy(ri->data, &m, sizeof(m));
	return 0;
}

/* append one line after proc_cgroupstats_show returns */
static int ctl_cgroupstats_ret(struct kretprobe_instance *ri,
			       struct pt_regs *regs)
{
	struct seq_file *m;
	unsigned long mv;

	memcpy(&mv, ri->data, sizeof(mv));
	m = (struct seq_file *)mv;
	if (!m)
		return 0;
	seq_printf(m, "pids\t0\t1\t1\n");
	return 0;
}

static int ctl_cgroupstats_entry(struct kretprobe_instance *ri,
				 struct pt_regs *regs)
{
	unsigned long m = regs->regs[0];

	memcpy(ri->data, &m, sizeof(m));
	return 0;
}

/* ------------------------------------------------- init/exit --- */

static struct cgroup_subsys *memory_ss;

static bool ctl_live_subtree;
static bool ctl_live_can_fork;
static bool ctl_live_fork;
static bool ctl_live_exit;
static bool ctl_live_rmdir;
static bool ctl_live_files;
/*
 * [5.10] cgroup_rm_cftypes exists in 5.10 but is **not exported** (EXPORT_SYMBOL_GPL
 * came in 6.1). Linking directly makes insmod report
 *   Unknown symbol cgroup_rm_cftypes
 * and the whole module fails to load. Resolve at runtime; if unresolved **do not install** the CFTYPE, or it cannot be
 * removed on unload and the cgroup subsystem keeps a dangling pointer into the unloaded module (UAF).
 */
static int (*p_cgroup_rm_cftypes)(struct cftype *cfts);
/* [TRIM] not exported by some vendor kernels such as 6.12; no cftype if unresolved */
static int (*p_cgroup_add_dfl_cftypes)(struct cgroup_subsys *ss,
					struct cftype *cfts);
static bool ctl_live_display;

static void ctl_probe_one(struct kprobe *h, const char *sym,
			  kprobe_pre_handler_t pre, bool *live)
{
	int ret;

	h->symbol_name = sym;
	h->pre_handler = pre;
	ret = ctl_probe_register(h);
	if (ret) {
		pids_warn("probe %s failed: %d\n", sym, ret);
		return;
	}
	*live = true;
	pids_info("probed %s\n", sym);
}

static void ctl_unprobe(struct kprobe *h, bool live)
{
	if (live)
		ctl_probe_unregister(h);
}

/*
 * Installing cgroup_can_fork: hit on every fork, the only hot path, so inline is preferred.
 *
 * route=0 (auto): fall back to kprobe if inline cannot be installed
 * route=1       : inline only, give up otherwise (limit not applied on that KMI)
 * route=2       : kprobe only (the previous behaviour)
 */
static void ctl_install_can_fork(void)
{
	int ret;

#ifdef CTL_CAN_FORK_INLINE
	if (ctl_route != 2) {
		unsigned long target = hk_resolve("cgroup_can_fork");

		ret = target ? hk_inline_hook_addr_pre(&ctl_can_fork_inline,
						       "cgroup_can_fork", target,
						       (unsigned long)ctl_can_fork_wrap)
			     : -ENOENT;
		if (!ret) {
			WRITE_ONCE(ctl_can_fork_orig,
				   (ctl_can_fork_fn)(unsigned long)ctl_can_fork_inline.orig);
			smp_wmb();
			ret = hk_inline_commit(&ctl_can_fork_inline);
			if (!ret) {
				ctl_can_fork_inline_live = true;
				pids_info("cgroup_can_fork on the inline route\n");
				return;
			}
			WRITE_ONCE(ctl_can_fork_orig, NULL);
			hk_inline_abort(&ctl_can_fork_inline);
		}
		pids_warn("cgroup_can_fork inline failed %d%s\n", ret,
			  ctl_route == 1 ? " (route=inline, giving up)"
					 : ", falling back to kprobe");
		if (ctl_route == 1)
			return;
	}
#endif
	ctl_probe_one(&ctl_can_fork_probe, "cgroup_can_fork",
		      ctl_can_fork_pre, &ctl_live_can_fork);
}

static void ctl_install_post_fork(void)
{
	int ret;

#ifdef CTL_CAN_FORK_INLINE
	if (ctl_route != 2) {
		unsigned long target = hk_resolve("cgroup_post_fork");

		ret = target ? hk_inline_hook_addr_pre(&ctl_post_fork_inline,
						       "cgroup_post_fork", target,
						       (unsigned long)ctl_post_fork_wrap)
			     : -ENOENT;
		if (!ret) {
			WRITE_ONCE(ctl_post_fork_orig,
				   (ctl_post_fork_fn)(unsigned long)ctl_post_fork_inline.orig);
			smp_wmb();
			ret = hk_inline_commit(&ctl_post_fork_inline);
			if (!ret) {
				ctl_post_fork_inline_live = true;
				pids_info("cgroup_post_fork on the inline route\n");
				return;
			}
			WRITE_ONCE(ctl_post_fork_orig, NULL);
			hk_inline_abort(&ctl_post_fork_inline);
		}
		pids_warn("cgroup_post_fork inline failed %d%s\n", ret,
			  ctl_route == 1 ? " (route=inline, giving up)"
					 : ", falling back to kprobe");
		if (ctl_route == 1)
			return;
	}
#endif
	ctl_probe_one(&ctl_fork_probe, "cgroup_post_fork",
		      ctl_fork_pre, &ctl_live_fork);
}

static void ctl_install_exit(void)
{
	int ret;

#ifdef CTL_CAN_FORK_INLINE
	if (ctl_route != 2) {
		unsigned long target = hk_resolve("cgroup_exit");

		ret = target ? hk_inline_hook_addr_pre(&ctl_exit_inline,
						       "cgroup_exit", target,
						       (unsigned long)ctl_exit_wrap)
			     : -ENOENT;
		if (!ret) {
			WRITE_ONCE(ctl_exit_orig,
				   (ctl_exit_fn)(unsigned long)ctl_exit_inline.orig);
			smp_wmb();
			ret = hk_inline_commit(&ctl_exit_inline);
			if (!ret) {
				ctl_exit_inline_live = true;
				pids_info("cgroup_exit on the inline route\n");
				return;
			}
			WRITE_ONCE(ctl_exit_orig, NULL);
			hk_inline_abort(&ctl_exit_inline);
		}
		pids_warn("cgroup_exit inline failed %d%s\n", ret,
			  ctl_route == 1 ? " (route=inline, giving up)"
					 : ", falling back to kprobe");
		if (ctl_route == 1)
			return;
	}
#endif
	ctl_probe_one(&ctl_exit_probe, "cgroup_exit", ctl_exit_pre,
		      &ctl_live_exit);
}

/* ------------------------------------------------ hk engine (inline route) ---
 *
 * The engine's resolve callback uses KallRecon directly, which can already find any symbol. write is NULL,
 * using the kernel's own aarch64_insn_patch_text (hk_write_kernel): on MTK a module-made
 * fixmap write faults, the kernel primitive does not (zram_list proved this path on real hardware).
 *
 * Only pids links the engine: the inline route serves only cgroup_can_fork (pids enforcement);
 * cpu has just one cold-path probe on cgroup_rmdir and does not carry those hundreds of KB.
 */
unsigned int ctl_route = 0;
module_param_named(route, ctl_route, uint, 0444);
MODULE_PARM_DESC(ctl_route,
		 "0 auto (inline 优先, kprobe 兜底), 1 inline only, 2 kprobe only");

int ctl_hk_init(void)
{
	/*
	 * resolve = NULL: hk's own kallsyms walk + one-shot kprobe are enough,
	 * no consumer callback any more (that was the entry point of the KallRecon era).
	 */
	static const struct hk_cfg cfg = {
		.resolve = NULL,
		.write = NULL,
	};
	int ret;

	ret = hk_init(&cfg);
	if (ret == -EALREADY)
		return 0;
	if (ret)
		pids_warn("hk_init failed: %d (route falls back to kprobe)\n",
			  ret);
	return ret;
}

void ctl_hk_exit(void)
{
	hk_exit();
	/* block rmmod if a hook could not be removed; never unload with a live trampoline */
	hk_exit_block();
}

#ifdef DROID_COMPONENT_BUILD
int __nocfi droid_pids_component_init(void)
#else
static int __init __nocfi droid_lkm_pids_init(void)
#endif
{
	unsigned long mem_ss_addr;
	int ret;

	/* hk engine: provides the inline route for can_fork. Failure is not fatal: the route falls back to
	 * kprobe and limits work as before (just one more exception per fork). */
	ctl_hk_init();

	/* memory controller: pids.max hangs off it */
	mem_ss_addr = hk_resolve_data("memory_cgrp_subsys");
	if (!mem_ss_addr) {
		pids_err("memory_cgrp_subsys not found\n");
		return -ENODEV;
	}
	memory_ss = (struct cgroup_subsys *)mem_ss_addr;

	/*
	 * cgroup_rm_cftypes exists in 5.10 but is not exported (EXPORT_SYMBOL_GPL came in 6.1).
	 * If unresolved no cftype is installed; see the comment at the declaration.
	 */
	p_cgroup_rm_cftypes = (void *)hk_resolve("cgroup_rm_cftypes");
	p_cgroup_add_dfl_cftypes = (void *)hk_resolve("cgroup_add_dfl_cftypes");

	ctl_layout_init();

	/* reclaim queue of dead entries (the cgroup_rmdir probe only flags them) */
	pids_start_reaper();

	/* B3: subtree_control translation, installed first */
	ctl_probe_one(&ctl_subtree_probe, "cgroup_subtree_control_write",
		      ctl_subtree_pre, &ctl_live_subtree);

	/* B2: fork interception, only when the layout check passed */
	if (ctl_layout_ok) {
		ctl_install_can_fork();
		ctl_install_post_fork();
		ctl_install_exit();
		ctl_probe_one(&ctl_rmdir_probe, "cgroup_rmdir", ctl_rmdir_pre,
			      &ctl_live_rmdir);
	} else {
		pids_warn("fork probe skipped: layout unverified, "
			  "limits will not be enforced\n");
	}

	/* B1: pids.max file */
	if (!p_cgroup_rm_cftypes || !p_cgroup_add_dfl_cftypes) {
		pids_warn("cgroup_rm_cftypes/cgroup_add_dfl_cftypes unresolved; skipping cftypes\n"
			  "  (installing them without a working rm would leave a dangling cftype on unload)\n");
	} else {
		ret = p_cgroup_add_dfl_cftypes(memory_ss, pids_max_files);
		if (ret)
			pids_err("cgroup_add_dfl_cftypes failed: %d\n", ret);
		else
			ctl_live_files = true;
	}

	/* display layer */
	memset(&ctl_ctrl_show_krp, 0, sizeof(ctl_ctrl_show_krp));
	ctl_ctrl_show_krp.kp.symbol_name = "cgroup_controllers_show";
	ctl_ctrl_show_krp.entry_handler = ctl_ctrl_show_entry;
	ctl_ctrl_show_krp.handler = ctl_ctrl_show_ret;
	ctl_ctrl_show_krp.maxactive = 16;
	ctl_ctrl_show_krp.data_size = sizeof(void *);

	memset(&ctl_cgroupstats_krp, 0, sizeof(ctl_cgroupstats_krp));
	ctl_cgroupstats_krp.kp.symbol_name = "proc_cgroupstats_show";
	ctl_cgroupstats_krp.entry_handler = ctl_cgroupstats_entry;
	ctl_cgroupstats_krp.handler = ctl_cgroupstats_ret;
	ctl_cgroupstats_krp.maxactive = 16;
	ctl_cgroupstats_krp.data_size = sizeof(void *);

	if (!ctl_kretprobe_register(&ctl_ctrl_show_krp)) {
		if (!ctl_kretprobe_register(&ctl_cgroupstats_krp)) {
			ctl_live_display = true;
			pids_info("display hooks installed\n");
		} else {
			pids_warn("display hook proc_cgroupstats_show failed\n");
			ctl_kretprobe_unregister(&ctl_ctrl_show_krp);
		}
	} else {
		pids_warn("display hook cgroup_controllers_show failed\n");
	}

	if ((ctl_live_can_fork || ctl_can_fork_inline_live) &&
	    (ctl_live_fork || ctl_post_fork_inline_live) &&
	    (ctl_live_exit || ctl_exit_inline_live) &&
	    ctl_live_files)
		pids_info("pids limit enforcement active "
			  "(emulated pids controller; inline=%d/%d/%d)\n",
			  ctl_can_fork_inline_live, ctl_post_fork_inline_live,
			  ctl_exit_inline_live);
	else
		pids_warn("pids limit enforcement incomplete: "
			  "fork=%d post=%d exit=%d pids.max=%d subtree=%d "
			  "rmdir=%d display=%d\n",
			  ctl_live_can_fork || ctl_can_fork_inline_live,
			  ctl_live_fork || ctl_post_fork_inline_live,
			  ctl_live_exit || ctl_exit_inline_live,
			  ctl_live_files, ctl_live_subtree, ctl_live_rmdir,
			  ctl_live_display);

	return 0;
}

#ifdef DROID_COMPONENT_BUILD
void __nocfi droid_pids_component_exit(void)
#else
static void __exit __nocfi droid_lkm_pids_exit(void)
#endif
{
	struct pids_priv *p;
	unsigned long idx;

	if (ctl_live_display) {
		ctl_kretprobe_unregister(&ctl_ctrl_show_krp);
		ctl_kretprobe_unregister(&ctl_cgroupstats_krp);
	}
	if (ctl_live_files)
		p_cgroup_rm_cftypes(pids_max_files);
	ctl_unprobe(&ctl_rmdir_probe, ctl_live_rmdir);
	if (ctl_exit_inline_live)
		hk_inline_unhook(&ctl_exit_inline);
	ctl_unprobe(&ctl_exit_probe, ctl_live_exit);
	if (ctl_post_fork_inline_live)
		hk_inline_unhook(&ctl_post_fork_inline);
	ctl_unprobe(&ctl_fork_probe, ctl_live_fork);
	if (ctl_can_fork_inline_live)
		hk_inline_unhook(&ctl_can_fork_inline);
	ctl_unprobe(&ctl_can_fork_probe, ctl_live_can_fork);
	ctl_unprobe(&ctl_subtree_probe, ctl_live_subtree);

	/* remove and free one by one: the held cgroup reference must be dropped */
	/* files and probes are gone, so nothing can queue the work again */
	if (pids_reap_live) {
		cancel_delayed_work_sync(&pids_reap_work);
		pids_reap_live = false;
	}

	{
		struct pids_priv *victim;

		xa_for_each(&pids_xa, idx, p) {
			mutex_lock(&pids_lock);
			victim = xa_erase(&pids_xa, idx);
			mutex_unlock(&pids_lock);
			if (victim)
				pids_free_entry(idx, victim);
		}
	}
	xa_destroy(&pids_xa);
#ifndef DROID_COMPONENT_BUILD
	/* droidspaces_core tears down from the entry after all components are released. */
	ctl_hk_exit();
#endif
	pids_info("unloaded\n");
}

#ifndef DROID_COMPONENT_BUILD
module_init(droid_lkm_pids_init);
module_exit(droid_lkm_pids_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("emulated pids controller for a kernel built without CONFIG_CGROUP_PIDS");
MODULE_AUTHOR("dere3046 (6.12), ported to 6.1 by misaka5202");
#endif
