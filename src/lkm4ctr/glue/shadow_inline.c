// SPDX-License-Identifier: GPL-2.0-only
/*
 * shadow_inline.c - inline text-patch backend for the shadow_hook engine.
 *
 * Why this exists
 * ---------------
 * shadow_hijack.c picks its backend at compile time: ftrace when the target
 * kernel has CONFIG_FUNCTION_TRACER && CONFIG_DYNAMIC_FTRACE, otherwise a
 * kprobe pre_handler that rewrites the trapped pc. Vendor GKI kernels commonly
 * build FUNCTION_TRACER out (this device: "CONFIG_FUNCTION_TRACER is not set"),
 * so the kprobe path is what actually runs on stock firmware.
 *
 * kprobe works but it is the wrong tool here:
 *
 *   - every hooked call costs a BRK exception on entry, and the hook engine
 *     also installs a kretprobe on the replacement so a second one comes back
 *     on the way out. The hot hooks (fork/clone, copy_namespaces,
 *     wake_up_new_task, prepare_creds) sit on the process-creation path, so
 *     that is paid on every fork.
 *   - the redirect is decided by a C handler that must reconstruct the
 *     pass-through case from the caller's return address.
 *   - a kprobe occupies the shared kprobe slot for that address, which the
 *     KernelSU/SUSFS/vendor-module ecosystem also uses.
 *
 * An inline hook writes a jump over the first instructions instead: no
 * exception, no handler, no slot. The displaced instructions are copied into a
 * trampoline and relocated, and the trampoline address becomes the "original"
 * that a replacement calls to reach genuine kernel behaviour. Because the
 * trampoline entry is a distinct address, the pass-through call no longer lands
 * on the patched prologue at all, which removes the recursion guard the other
 * two backends need.
 *
 * The relocation work is not new: glue/hk/ is the same engine devtmpfs_lkm has
 * been shipping (instruction decoding, BTI landing-pad handling, text write via
 * the kernel's own patching primitive, and an audit pass over the trampoline
 * bounds). It is vendored here rather than reimplemented.
 *
 * Only two addresses are needed, so hk_inline_hook_addr() is used instead of
 * the symbol-name entry point: shadow_hook already resolved the target (with
 * fallback across several candidate names, which the engine cannot do), and the
 * replacement is a static function inside this module whose name the kernel's
 * kallsyms may not carry.
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>

#include "shadow_hook.h"
#include "hk/hk.h"
#include "hk/hk_inline.h"

/* hk_init() must run once, before the first hook is applied. */
static DEFINE_MUTEX(shadow_inline_init_lock);
static bool shadow_inline_ready;

static unsigned long shadow_inline_resolve_cb(const char *name)
{
	return shadow_hook_resolve(name);
}

static int shadow_inline_init_once(void)
{
	static const struct hk_cfg cfg = {
		.resolve = shadow_inline_resolve_cb,
		.write = NULL,	/* 用内核自己的文本写入原语 */
	};
	int err = 0;

	mutex_lock(&shadow_inline_init_lock);
	if (!shadow_inline_ready) {
		err = hk_init(&cfg);
		/* -EALREADY：别的子系统已经初始化过引擎，等同成功 */
		if (err && err != -EALREADY)
			pr_err("shadow_inline: hk_init failed: %d\n", err);
		else {
			if (err == -EALREADY)
				err = 0;
			shadow_inline_ready = true;
		}
	}
	mutex_unlock(&shadow_inline_init_lock);
	return err;
}

/*
 * hook->address 已被 shadow_hijack.c 解析好，hook->function 是替换函数。
 * 成功后 hook->original 指向 trampoline，而不是被改写的入口地址 —— 这正是
 * inline 后端与另外两个后端的区别：替换函数调用 original 时执行的是被搬走
 * 的原始指令，不会再落回补丁点，因此不需要递归保护。
 */
int shadow_inline_install(struct shadow_hook *hook)
{
	int err;

	if (!hook || !hook->address || !hook->function || !hook->original)
		return -EINVAL;
	if (hook->installed)
		return 0;

	err = shadow_inline_init_once();
	if (err)
		return err;

	/*
	 * [PROBE] 装之前必须判入口状态。
	 *
	 * 这一步原来完全缺失：hk_inline_probe() 写好了却没有任何调用点，
	 * 于是 hk_inline_hook 直接覆盖入口。最常见的两种踩雷方式：
	 *
	 *   1. 入口是 ftrace patch 点。5.10/5.15 GKI 用
	 *      -fpatchable-function-entry 在入口放 mov x9, lr，直接覆盖会破坏
	 *      ftrace 的记账，tracing 一 arm 就崩。开机阶段 ftrace 正在初始化，
	 *      所以"手动 insmod 没事、开机加载卡死"完全解释得通。
	 *   2. 入口已经是别人的分支桩（别的 hook 模块、或内核自己的静态调用改写）。
	 *
	 * 只有 HK_INLINE_PLAIN 才继续；其余一律返回 -EOPNOTSUPP，让 shadow_hook
	 * 按它现有的逻辑落到 kprobe —— 这正是 HooKern 的做法（probe 说不 plain
	 * 就换机制，而不是硬改）。
	 */
	{
		struct hk_inline_probe probe;

		memset(&probe, 0, sizeof(probe));
		if (!hk_inline_probe_addr(hook->address, &probe) &&
		    probe.state != HK_INLINE_PLAIN) {
			pr_warn("shadow_inline: hook %s refused, entry state %d (%s)\n",
				hook->resolved_name ? hook->resolved_name : "?",
				probe.state,
				probe.reason ? probe.reason : "?");
			return -EOPNOTSUPP;
		}
	}

	/*
	 * [RACE] 两阶段安装，顺序不能反：
	 *
	 *   1. 先把 trampoline 准备好（此时入口还没动，内核照常运行）
	 *   2. 把 hook->original 指到 trampoline
	 *   3. 最后才改写入口
	 *
	 * 若按"改写入口 → 再设 original"，中间那段窗口里入口已经跳进替换函数，
	 * 而 original 还是旧值（新 hook 上是 NULL）→ NULL 解引用。手动 insmod
	 * 窗口小不容易撞，但开机阶段 prepare_creds 每秒被调用成千上万次，
	 * 实测必炸（pc=0x0，lr=vendor_kernel_hook_prepare_creds+0x1c）。
	 */
	err = hk_inline_hook_addr_pre(&hook->inline_hook,
				      hook->resolved_name ? hook->resolved_name : "hook",
				      hook->address,
				      (unsigned long)hook->function);
	if (err) {
		pr_warn("shadow_inline: hook %s failed: %d\n",
			hook->resolved_name ? hook->resolved_name : "?", err);
		return err;
	}

	/* 先让 original 有效，再改入口 */
	*(unsigned long *)hook->original = hook->inline_hook.orig;

	err = hk_inline_commit(&hook->inline_hook);
	if (err) {
		*(unsigned long *)hook->original = hook->address;
		hk_inline_free(&hook->inline_hook);
		pr_warn("shadow_inline: commit %s failed: %d\n",
			hook->resolved_name ? hook->resolved_name : "?", err);
		return err;
	}

	hook->installed = true;
	return 0;
}

void shadow_inline_remove(struct shadow_hook *hook)
{
	if (!hook || !hook->installed)
		return;

	hk_inline_disable(&hook->inline_hook);

	/*
	 * 入口已经恢复成原始指令，但可能还有 CPU 正停在 trampoline 里执行
	 * （它通过 hook->original 进去的，入口改了也追不回来）。等一个宽限期
	 * 再释放那一页，避免把正在执行的代码释放掉。
	 */
	if (!hk_wait_tasks_rcu()) {
		pr_warn("shadow_inline: %s kept, no tasks-RCU to wait before free\n",
			hook->resolved_name ? hook->resolved_name : "?");
		return;
	}

	hk_inline_free(&hook->inline_hook);

	/* 还原成"直接调用真实函数"，避免卸载后 original 指向已释放的 trampoline */
	*(unsigned long *)hook->original = hook->address;
	hook->installed = false;
}