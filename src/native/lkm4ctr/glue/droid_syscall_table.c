// SPDX-License-Identifier: GPL-2.0-only
/*
 * droid_syscall_table.c - KernelPatch-style sys_call_table[] function-pointer
 * hooking backend for arm64 syscalls, compiled WITH strict kCFI enabled.
 *
 * Why this exists:
 *   - ~40 of lkm4ctr's hooks are ARM64 syscalls (__arm64_sys_*), including
 *     extremely hot paths (openat, getuid/geteuid/getgid/getegid, clone/clone3)
 *     and weak COND_SYSCALL stubs (SysV msg/sem/shm when CONFIG_SYSVIPC=n).
 *   - Replacing the 8-byte entry in sys_call_table[nr] avoids ALL kprobe/kretprobe
 *     BRK exceptions, ALL inline instruction relocation, ALL 2-insn weak stub
 *     collisions, and ALL kretprobe maxactive=512 refcount leaks.
 *   - This translation unit is intentionally NOT in LKM4CTR_CFI_UNSAFE_OBJS:
 *     each droid_sct_tramp_N() has the exact `long (*)(const struct pt_regs *)`
 *     signature and carries the compiler-generated kCFI type hash matching
 *     vmlinux's syscall_fn_t, verified at runtime before patching sys_call_table.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/cache.h>
#include <linux/sched.h>
#include <linux/rcupdate.h>
#include <linux/delay.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <asm/ptrace.h>
#include <asm/unistd.h>

#include "shadow_hook.h"
#include "droid_syscall_table.h"
#include "hk/hk.h"
#include "hk/hk_patch.h"

#if defined(CONFIG_ARM64)

typedef long (*droid_syscall_fn_t)(const struct pt_regs *regs);

#define DROID_SCT_SLOTS  48
#define DROID_SCT_SHARDS 32

struct droid_sct_slot {
	bool			in_use;
	bool			active;
	bool			pending_sync;
	bool			quiesce_exempt;
	unsigned int		nr;
	const char		*name;
	droid_syscall_fn_t	orig;
	droid_syscall_fn_t	handler;
	struct shadow_hook	*hook;
};

struct droid_sct_shard {
	atomic_t total;
	atomic_t slot[DROID_SCT_SLOTS];
} ____cacheline_aligned_in_smp;

static DEFINE_MUTEX(g_sct_lock);
static droid_syscall_fn_t *g_sct_table;
static unsigned long g_ni_syscall;
static unsigned long g_arm64_ni_syscall;
static bool g_sct_probed;
static struct droid_sct_slot g_sct_slots[DROID_SCT_SLOTS];
static struct droid_sct_shard g_sct_shards[DROID_SCT_SHARDS];

static inline unsigned int droid_sct_shard_idx(void)
{
	return (unsigned int)(((unsigned long)current >> 10) &
			      (DROID_SCT_SHARDS - 1));
}

static inline void droid_sct_inflight_enter(unsigned int shard,
					    unsigned int idx)
{
	atomic_inc(&g_sct_shards[shard].total);
	atomic_inc(&g_sct_shards[shard].slot[idx]);
	smp_mb__after_atomic();
}

static inline void droid_sct_inflight_leave(unsigned int shard,
					    unsigned int idx)
{
	smp_mb__before_atomic();
	atomic_dec(&g_sct_shards[shard].slot[idx]);
	atomic_dec(&g_sct_shards[shard].total);
}

static int droid_sct_slot_inflight(unsigned int idx)
{
	int shard, sum = 0;

	for (shard = 0; shard < DROID_SCT_SHARDS; shard++)
		sum += atomic_read(&g_sct_shards[shard].slot[idx]);
	return sum > 0 ? sum : 0;
}

struct droid_sct_name_nr {
	const char *name;
	unsigned int nr;
};

static const struct droid_sct_name_nr g_sct_map[] = {
#ifdef __NR_unshare
	{ "__arm64_sys_unshare",		__NR_unshare },
#endif
#ifdef __NR_setns
	{ "__arm64_sys_setns",			__NR_setns },
#endif
#ifdef __NR_clone
	{ "__arm64_sys_clone",			__NR_clone },
#endif
#ifdef __NR_clone3
	{ "__arm64_sys_clone3",			__NR_clone3 },
#endif
#ifdef __NR_reboot
	{ "__arm64_sys_reboot",			__NR_reboot },
#endif
#ifdef __NR_getuid
	{ "__arm64_sys_getuid",			__NR_getuid },
#endif
#ifdef __NR_geteuid
	{ "__arm64_sys_geteuid",		__NR_geteuid },
#endif
#ifdef __NR_getgid
	{ "__arm64_sys_getgid",			__NR_getgid },
#endif
#ifdef __NR_getegid
	{ "__arm64_sys_getegid",		__NR_getegid },
#endif
#ifdef __NR_getresuid
	{ "__arm64_sys_getresuid",		__NR_getresuid },
#endif
#ifdef __NR_getresgid
	{ "__arm64_sys_getresgid",		__NR_getresgid },
#endif
#ifdef __NR_setuid
	{ "__arm64_sys_setuid",			__NR_setuid },
#endif
#ifdef __NR_setgid
	{ "__arm64_sys_setgid",			__NR_setgid },
#endif
#ifdef __NR_setreuid
	{ "__arm64_sys_setreuid",		__NR_setreuid },
#endif
#ifdef __NR_setregid
	{ "__arm64_sys_setregid",		__NR_setregid },
#endif
#ifdef __NR_setresuid
	{ "__arm64_sys_setresuid",		__NR_setresuid },
#endif
#ifdef __NR_setresgid
	{ "__arm64_sys_setresgid",		__NR_setresgid },
#endif
#ifdef __NR_setgroups
	{ "__arm64_sys_setgroups",		__NR_setgroups },
#endif
#ifdef __NR_openat
	{ "__arm64_sys_openat",			__NR_openat },
#endif
#ifdef __NR_openat2
	{ "__arm64_sys_openat2",		__NR_openat2 },
#endif
#ifdef __NR_mount_setattr
	{ "__arm64_sys_mount_setattr",		__NR_mount_setattr },
#endif
#ifdef __NR_finit_module
	{ "__arm64_sys_finit_module",		__NR_finit_module },
#endif
#ifdef __NR_msgget
	{ "__arm64_sys_msgget",			__NR_msgget },
#endif
#ifdef __NR_msgsnd
	{ "__arm64_sys_msgsnd",			__NR_msgsnd },
#endif
#ifdef __NR_msgrcv
	{ "__arm64_sys_msgrcv",			__NR_msgrcv },
#endif
#ifdef __NR_msgctl
	{ "__arm64_sys_msgctl",			__NR_msgctl },
#endif
#ifdef __NR_semget
	{ "__arm64_sys_semget",			__NR_semget },
#endif
#ifdef __NR_semop
	{ "__arm64_sys_semop",			__NR_semop },
#endif
#ifdef __NR_semtimedop
	{ "__arm64_sys_semtimedop",		__NR_semtimedop },
#endif
#ifdef __NR_semctl
	{ "__arm64_sys_semctl",			__NR_semctl },
#endif
#ifdef __NR_shmget
	{ "__arm64_sys_shmget",			__NR_shmget },
#endif
#ifdef __NR_shmat
	{ "__arm64_sys_shmat",			__NR_shmat },
#endif
#ifdef __NR_shmdt
	{ "__arm64_sys_shmdt",			__NR_shmdt },
#endif
#ifdef __NR_shmctl
	{ "__arm64_sys_shmctl",			__NR_shmctl },
#endif
#ifdef __NR_mq_open
	{ "__arm64_sys_mq_open",		__NR_mq_open },
#endif
#ifdef __NR_mq_unlink
	{ "__arm64_sys_mq_unlink",		__NR_mq_unlink },
#endif
#ifdef __NR_mq_timedsend
	{ "__arm64_sys_mq_timedsend",		__NR_mq_timedsend },
#endif
#ifdef __NR_mq_timedreceive
	{ "__arm64_sys_mq_timedreceive",	__NR_mq_timedreceive },
#endif
#ifdef __NR_mq_notify
	{ "__arm64_sys_mq_notify",		__NR_mq_notify },
#endif
#ifdef __NR_mq_getsetattr
	{ "__arm64_sys_mq_getsetattr",		__NR_mq_getsetattr },
#endif
};

static_assert(ARRAY_SIZE(g_sct_map) <= DROID_SCT_SLOTS,
	      "DROID_SCT_SLOTS too small for g_sct_map");

/*
 * Permanent 1:1 slot assignment: g_sct_map[idx] always owns g_sct_slots[idx]
 * and droid_sct_tramp_<idx>, so s->orig and s->nr are never repurposed across
 * runtime unload/reload cycles even if a task was preempted at trampoline entry.
 */
static int droid_sct_lookup_slot(const char *name, unsigned int *idx_out,
				 unsigned int *nr_out)
{
	unsigned int i;

	if (!name)
		return -ENOENT;
	for (i = 0; i < ARRAY_SIZE(g_sct_map); i++) {
		if (!strcmp(g_sct_map[i].name, name)) {
			*idx_out = i;
			*nr_out = g_sct_map[i].nr;
			return 0;
		}
	}
	return -ENOENT;
}

/*
 * Outgoing calls to handler / orig live inside this __nocfi noinline helper:
 *   - handler may live in a CFI-disabled glue TU (LKM4CTR_CFI_UNSAFE_OBJS)
 *   - orig is a runtime-resolved vmlinux pointer
 * The caller droid_sct_tramp_N() stays fully kCFI-instrumented so invoke_syscall()
 * validates its incoming kCFI hash cleanly under strict CONFIG_CFI_CLANG=y.
 */
static __nocfi noinline long droid_sct_dispatch(unsigned int idx,
						const struct pt_regs *regs)
{
	struct droid_sct_slot *s = &g_sct_slots[idx];
	droid_syscall_fn_t orig = READ_ONCE(s->orig);
	unsigned int shard;
	droid_syscall_fn_t fn;
	long ret;

	if (unlikely(!READ_ONCE(s->active)))
		return orig(regs);
	if (unlikely(shadow_hook_is_quiescing() && !READ_ONCE(s->quiesce_exempt)))
		return orig(regs);

	shard = droid_sct_shard_idx();
	droid_sct_inflight_enter(shard, idx);

	if (unlikely(!READ_ONCE(s->active)) ||
	    unlikely(shadow_hook_is_quiescing() && !READ_ONCE(s->quiesce_exempt))) {
		droid_sct_inflight_leave(shard, idx);
		return orig(regs);
	}

	fn = READ_ONCE(s->handler);
	ret = fn(regs);

	droid_sct_inflight_leave(shard, idx);
	return ret;
}

#define DROID_SCT_TRAMP_DEF(n)						\
static long droid_sct_tramp_##n(const struct pt_regs *regs)		\
{									\
	return droid_sct_dispatch((n), regs);				\
}

DROID_SCT_TRAMP_DEF(0)  DROID_SCT_TRAMP_DEF(1)  DROID_SCT_TRAMP_DEF(2)  DROID_SCT_TRAMP_DEF(3)
DROID_SCT_TRAMP_DEF(4)  DROID_SCT_TRAMP_DEF(5)  DROID_SCT_TRAMP_DEF(6)  DROID_SCT_TRAMP_DEF(7)
DROID_SCT_TRAMP_DEF(8)  DROID_SCT_TRAMP_DEF(9)  DROID_SCT_TRAMP_DEF(10) DROID_SCT_TRAMP_DEF(11)
DROID_SCT_TRAMP_DEF(12) DROID_SCT_TRAMP_DEF(13) DROID_SCT_TRAMP_DEF(14) DROID_SCT_TRAMP_DEF(15)
DROID_SCT_TRAMP_DEF(16) DROID_SCT_TRAMP_DEF(17) DROID_SCT_TRAMP_DEF(18) DROID_SCT_TRAMP_DEF(19)
DROID_SCT_TRAMP_DEF(20) DROID_SCT_TRAMP_DEF(21) DROID_SCT_TRAMP_DEF(22) DROID_SCT_TRAMP_DEF(23)
DROID_SCT_TRAMP_DEF(24) DROID_SCT_TRAMP_DEF(25) DROID_SCT_TRAMP_DEF(26) DROID_SCT_TRAMP_DEF(27)
DROID_SCT_TRAMP_DEF(28) DROID_SCT_TRAMP_DEF(29) DROID_SCT_TRAMP_DEF(30) DROID_SCT_TRAMP_DEF(31)
DROID_SCT_TRAMP_DEF(32) DROID_SCT_TRAMP_DEF(33) DROID_SCT_TRAMP_DEF(34) DROID_SCT_TRAMP_DEF(35)
DROID_SCT_TRAMP_DEF(36) DROID_SCT_TRAMP_DEF(37) DROID_SCT_TRAMP_DEF(38) DROID_SCT_TRAMP_DEF(39)
DROID_SCT_TRAMP_DEF(40) DROID_SCT_TRAMP_DEF(41) DROID_SCT_TRAMP_DEF(42) DROID_SCT_TRAMP_DEF(43)
DROID_SCT_TRAMP_DEF(44) DROID_SCT_TRAMP_DEF(45) DROID_SCT_TRAMP_DEF(46) DROID_SCT_TRAMP_DEF(47)

static const droid_syscall_fn_t g_sct_tramps[DROID_SCT_SLOTS] = {
	droid_sct_tramp_0,  droid_sct_tramp_1,  droid_sct_tramp_2,  droid_sct_tramp_3,
	droid_sct_tramp_4,  droid_sct_tramp_5,  droid_sct_tramp_6,  droid_sct_tramp_7,
	droid_sct_tramp_8,  droid_sct_tramp_9,  droid_sct_tramp_10, droid_sct_tramp_11,
	droid_sct_tramp_12, droid_sct_tramp_13, droid_sct_tramp_14, droid_sct_tramp_15,
	droid_sct_tramp_16, droid_sct_tramp_17, droid_sct_tramp_18, droid_sct_tramp_19,
	droid_sct_tramp_20, droid_sct_tramp_21, droid_sct_tramp_22, droid_sct_tramp_23,
	droid_sct_tramp_24, droid_sct_tramp_25, droid_sct_tramp_26, droid_sct_tramp_27,
	droid_sct_tramp_28, droid_sct_tramp_29, droid_sct_tramp_30, droid_sct_tramp_31,
	droid_sct_tramp_32, droid_sct_tramp_33, droid_sct_tramp_34, droid_sct_tramp_35,
	droid_sct_tramp_36, droid_sct_tramp_37, droid_sct_tramp_38, droid_sct_tramp_39,
	droid_sct_tramp_40, droid_sct_tramp_41, droid_sct_tramp_42, droid_sct_tramp_43,
	droid_sct_tramp_44, droid_sct_tramp_45, droid_sct_tramp_46, droid_sct_tramp_47,
};

static bool droid_sct_ensure_init_locked(void)
{
	unsigned long addr;
	int shard, slot;

	if (g_sct_probed)
		return g_sct_table != NULL;
	g_sct_probed = true;

	addr = shadow_hook_resolve("sys_call_table");
	if (!addr || !hk_ker_addr_ok(addr)) {
		pr_warn("shadow_sct: sys_call_table not found\n");
		return false;
	}
	g_ni_syscall = shadow_hook_resolve("sys_ni_syscall");
	g_arm64_ni_syscall = shadow_hook_resolve("__arm64_sys_ni_syscall");

	for (shard = 0; shard < DROID_SCT_SHARDS; shard++) {
		atomic_set(&g_sct_shards[shard].total, 0);
		for (slot = 0; slot < DROID_SCT_SLOTS; slot++)
			atomic_set(&g_sct_shards[shard].slot[slot], 0);
	}

	g_sct_table = (droid_syscall_fn_t *)addr;
	pr_info("shadow_sct: sys_call_table ready at %px\n", g_sct_table);
	return true;
}

static int droid_sct_write_slot(unsigned int nr, droid_syscall_fn_t val)
{
	u64 *slot = (u64 *)&g_sct_table[nr];
	droid_syscall_fn_t check = NULL;
	int ret;

	ret = hk_write_data64(slot, (u64)(unsigned long)val);
	if (ret)
		return ret;
	if (copy_from_kernel_nofault(&check, slot, sizeof(check)) || check != val)
		return -EIO;
	return 0;
}

int droid_sct_install(struct shadow_hook *hook)
{
	unsigned int idx = 0;
	unsigned int nr = 0;
	droid_syscall_fn_t orig = NULL;
	droid_syscall_fn_t tramp;
	struct droid_sct_slot *s;
	int ret;

	if (!hook || !hook->resolved_name || !hook->function || !hook->original)
		return -EINVAL;
	if (droid_sct_lookup_slot(hook->resolved_name, &idx, &nr))
		return -EOPNOTSUPP;
	if (nr >= __NR_syscalls)
		return -EOPNOTSUPP;

	mutex_lock(&g_sct_lock);
	if (!droid_sct_ensure_init_locked()) {
		mutex_unlock(&g_sct_lock);
		return -EOPNOTSUPP;
	}

	s = &g_sct_slots[idx];
	if (s->in_use) {
		mutex_unlock(&g_sct_lock);
		return -EBUSY;
	}

	if (copy_from_kernel_nofault(&orig, &g_sct_table[nr], sizeof(orig)) ||
	    !orig || !hk_ker_addr_ok((unsigned long)orig)) {
		mutex_unlock(&g_sct_lock);
		return -EFAULT;
	}

	/*
	 * Verify sys_call_table[nr] actually points to the resolved symbol
	 * (or sys_ni_syscall for weak COND_SYSCALL stubs like CONFIG_SYSVIPC=n).
	 */
	if ((unsigned long)orig != hook->address &&
	    (unsigned long)orig != g_ni_syscall &&
	    (unsigned long)orig != g_arm64_ni_syscall) {
		pr_warn("shadow_sct: %s (nr=%u) table entry %px != symbol %px; skipping sct\n",
			hook->resolved_name, nr, orig, (void *)hook->address);
		mutex_unlock(&g_sct_lock);
		return -EOPNOTSUPP;
	}

	tramp = g_sct_tramps[idx];

#if defined(CONFIG_CFI_CLANG) && LINUX_VERSION_CODE >= KERNEL_VERSION(6, 1, 0)
	/*
	 * Strict kCFI pre-flight verification: confirm the 4-byte kCFI type hash
	 * immediately preceding our trampoline matches the kernel's syscall entry
	 * BEFORE patching sys_call_table[nr]. A mismatch would panic invoke_syscall.
	 */
	{
		u32 orig_hash = 0, tramp_hash = 0;

		if (copy_from_kernel_nofault(&orig_hash,
					     (const void *)((unsigned long)orig - 4),
					     sizeof(orig_hash)) ||
		    copy_from_kernel_nofault(&tramp_hash,
					     (const void *)((unsigned long)tramp - 4),
					     sizeof(tramp_hash))) {
			mutex_unlock(&g_sct_lock);
			return -EFAULT;
		}
		if (orig_hash != tramp_hash) {
			pr_warn("shadow_sct: %s kCFI hash mismatch (orig=0x%08x tramp=0x%08x); skipping sct\n",
				hook->resolved_name, orig_hash, tramp_hash);
			mutex_unlock(&g_sct_lock);
			return -EOPNOTSUPP;
		}
	}
#endif

	/* Publish original pointer and slot metadata before exposing tramp. */
	*(unsigned long *)hook->original = (unsigned long)orig;
	s->in_use = true;
	s->pending_sync = false;
	s->nr = nr;
	s->name = g_sct_map[idx].name;
	WRITE_ONCE(s->orig, orig);
	WRITE_ONCE(s->handler, (droid_syscall_fn_t)hook->function);
	WRITE_ONCE(s->quiesce_exempt, hook->quiesce_exempt);
	s->hook = hook;
	smp_wmb();
	WRITE_ONCE(s->active, true);
	smp_wmb();

	ret = droid_sct_write_slot(nr, tramp);
	if (ret) {
		WRITE_ONCE(s->active, false);
		s->in_use = false;
		s->hook = NULL;
		*(unsigned long *)hook->original = hook->address;
		mutex_unlock(&g_sct_lock);
		pr_warn("shadow_sct: write sys_call_table[%u] (%s) failed: %d\n",
			nr, hook->resolved_name, ret);
		return ret;
	}

	hook->sct_slot = (int)idx;
	hook->sct_nr = nr;
	hook->sct_active = true;
	hook->installed = true;
	mutex_unlock(&g_sct_lock);
	pr_info("shadow_sct: hooked %s nr=%u slot=%u (orig=%px -> tramp=%px)\n",
		hook->resolved_name, nr, idx, orig, tramp);
	return 0;
}

int droid_sct_inflight_count(void)
{
	int shard, sum = 0;

	for (shard = 0; shard < DROID_SCT_SHARDS; shard++)
		sum += atomic_read(&g_sct_shards[shard].total);
	return sum > 0 ? sum : 0;
}

size_t droid_sct_inflight_snprintf(char *buf, size_t buflen)
{
	size_t pos = 0;
	unsigned int i;

	for (i = 0; i < DROID_SCT_SLOTS; i++) {
		int cnt = droid_sct_slot_inflight(i);

		if (!cnt)
			continue;
		pos += scnprintf(buf + pos, pos < buflen ? buflen - pos : 0,
				 "%s[sct]: %d in-flight call(s)\n",
				 g_sct_slots[i].name ? g_sct_slots[i].name : "?",
				 cnt);
	}
	return pos;
}

static void droid_sct_wait_slot_drained(unsigned int idx)
{
	unsigned int waited_ms = 0;

	while (droid_sct_slot_inflight(idx) > 0) {
		msleep(10);
		waited_ms += 10;
		if (waited_ms % 5000 == 0)
			pr_info("shadow_sct: waiting for %s (%d in-flight, %u ms)\n",
				g_sct_slots[idx].name ? g_sct_slots[idx].name : "?",
				droid_sct_slot_inflight(idx), waited_ms);
	}
	smp_mb();
}

void droid_sct_remove_begin(struct shadow_hook *hook)
{
	struct droid_sct_slot *s;
	int idx;
	int ret;

	if (!hook || !hook->sct_active)
		return;

	mutex_lock(&g_sct_lock);
	idx = hook->sct_slot;
	if (idx < 0 || idx >= DROID_SCT_SLOTS || !g_sct_slots[idx].in_use) {
		hook->sct_active = false;
		mutex_unlock(&g_sct_lock);
		return;
	}
	s = &g_sct_slots[idx];
	WRITE_ONCE(s->active, false);
	ret = droid_sct_write_slot(s->nr, s->orig);
	if (ret) {
		pr_warn("shadow_sct: restore sys_call_table[%u] (%s) failed: %d\n",
			s->nr, hook->resolved_name ? hook->resolved_name : "?", ret);
	} else {
		s->pending_sync = true;
	}
	hook->sct_active = false;
	hook->installed = false;
	*(unsigned long *)hook->original = (unsigned long)s->orig;
	mutex_unlock(&g_sct_lock);
}

void droid_sct_remove_sync(void)
{
	bool any = false;
	unsigned int i;

	mutex_lock(&g_sct_lock);
	for (i = 0; i < DROID_SCT_SLOTS; i++) {
		if (g_sct_slots[i].pending_sync) {
			any = true;
			break;
		}
	}
	mutex_unlock(&g_sct_lock);

	if (!any)
		return;

	/*
	 * Ensure every CPU sees sys_call_table[nr] restored and s->active == false,
	 * then drain any calls already executing inside fn(regs) before releasing
	 * the slot or allowing vendored subsystem teardown to proceed.
	 */
	synchronize_rcu();

	for (i = 0; i < DROID_SCT_SLOTS; i++) {
		if (!READ_ONCE(g_sct_slots[i].pending_sync))
			continue;
		droid_sct_wait_slot_drained(i);
	}

	mutex_lock(&g_sct_lock);
	for (i = 0; i < DROID_SCT_SLOTS; i++) {
		if (!g_sct_slots[i].pending_sync)
			continue;
		g_sct_slots[i].pending_sync = false;
		g_sct_slots[i].in_use = false;
		g_sct_slots[i].hook = NULL;
	}
	mutex_unlock(&g_sct_lock);
}

void droid_sct_remove(struct shadow_hook *hook)
{
	droid_sct_remove_begin(hook);
	droid_sct_remove_sync();
}

void droid_sct_exit(void)
{
	unsigned int waited_ms = 0;
	int i;

	mutex_lock(&g_sct_lock);
	for (i = 0; i < DROID_SCT_SLOTS; i++) {
		if (!g_sct_slots[i].in_use && !g_sct_slots[i].pending_sync)
			continue;
		WRITE_ONCE(g_sct_slots[i].active, false);
		if (g_sct_table && g_sct_slots[i].orig && g_sct_slots[i].in_use)
			droid_sct_write_slot(g_sct_slots[i].nr, g_sct_slots[i].orig);
		g_sct_slots[i].pending_sync = false;
		g_sct_slots[i].in_use = false;
		g_sct_slots[i].hook = NULL;
	}
	mutex_unlock(&g_sct_lock);

	if (g_sct_table) {
		/*
		 * Module unload safety under CONFIG_PREEMPT=y:
		 *   1. synchronize_rcu() + hk_wait_tasks_rcu() drains any task
		 *      preempted at droid_sct_tramp_N entry before inflight_enter().
		 *   2. Unbounded drain of droid_sct_inflight_count() waits for
		 *      any sleeping syscall (e.g. semop/msgrcv/mq_timedreceive)
		 *      still inside module handler code; returning early would
		 *      unmap .text and panic on wakeup.
		 *   3. Final hk_wait_tasks_rcu() drains tasks preempted in the
		 *      epilogue between inflight_leave() and `ret`.
		 */
		synchronize_rcu();
		hk_wait_tasks_rcu();
		while (droid_sct_inflight_count() > 0) {
			msleep(10);
			waited_ms += 10;
			if (waited_ms % 5000 == 0) {
				char detail[256] = { 0 };

				droid_sct_inflight_snprintf(detail, sizeof(detail));
				pr_info("shadow_sct: waiting for %d in-flight syscall(s) (%u ms): %s",
					droid_sct_inflight_count(), waited_ms, detail);
			}
		}
		smp_mb();
		hk_wait_tasks_rcu();
	}
	g_sct_table = NULL;
	g_sct_probed = false;
}

#else /* !CONFIG_ARM64 */

int droid_sct_install(struct shadow_hook *hook) { return -EOPNOTSUPP; }
void droid_sct_remove(struct shadow_hook *hook) { (void)hook; }
void droid_sct_remove_begin(struct shadow_hook *hook) { (void)hook; }
void droid_sct_remove_sync(void) { }
int droid_sct_inflight_count(void) { return 0; }
size_t droid_sct_inflight_snprintf(char *buf, size_t buflen)
{
	(void)buf;
	(void)buflen;
	return 0;
}
void droid_sct_exit(void) { }

#endif /* CONFIG_ARM64 */
