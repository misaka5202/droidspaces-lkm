// SPDX-License-Identifier: GPL-2.0-only
/*
 * Inline text-patch backend for the shadow_hook engine.
 *
 * shadow_hijack.c picks its backend at compile time: ftrace when the target
 * has CONFIG_FUNCTION_TRACER && CONFIG_DYNAMIC_FTRACE, otherwise a kprobe
 * pre_handler that rewrites the trapped pc. Vendor GKI kernels often build
 * FUNCTION_TRACER out, so the kprobe path is what runs on stock firmware.
 *
 * kprobe works, but it is the wrong tool here:
 *
 *   - every hooked call costs a BRK exception on entry, and the engine also
 *     installs a kretprobe on the replacement, so a second one is paid on the
 *     way out. The hot hooks (fork/clone, copy_namespaces, wake_up_new_task,
 *     prepare_creds) sit on the process-creation path.
 *   - the redirect is decided by a C handler that has to reconstruct the
 *     pass-through case from the caller's return address.
 *   - a kprobe occupies the shared kprobe slot, which the
 *     KernelSU/SUSFS/vendor-module ecosystem also uses.
 *
 * An inline hook writes a jump over the first instructions instead: no
 * exception, no handler, no slot. The displaced instructions are relocated
 * into a trampoline, whose address becomes the "original" a replacement calls
 * to reach real kernel behaviour. Since the trampoline is a distinct address,
 * the pass-through call never lands on the patched prologue, which removes the
 * recursion guard the other backends need.
 *
 * The relocation engine is the shared hk library (instruction decoding, BTI
 * landing pads, text writes through the kernel's own patching primitive, and a
 * trampoline-bounds audit). Only two addresses are needed, so the
 * address-based entry point is used: shadow_hook already resolved the target
 * (with fallback across candidate names) and the replacement is a static
 * function whose name kallsyms may not carry.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>

#include "shadow_hook.h"
#include "hk/hk.h"
#include "hk/hk_inline.h"

/* hk_init() must run once, before the first hook is applied. */
static DEFINE_MUTEX(droid_shadow_inline_lock);
static bool droid_shadow_inline_ready;

static unsigned long droid_shadow_inline_resolve(const char *name)
{
	return shadow_hook_resolve(name);
}

static int droid_shadow_inline_init_once(void)
{
	static const struct hk_cfg cfg = {
		.resolve = droid_shadow_inline_resolve,
		.write = NULL,	/* use the kernel's own text-write primitive */
	};
	int err = 0;

	mutex_lock(&droid_shadow_inline_lock);
	if (!droid_shadow_inline_ready) {
		err = hk_init(&cfg);
		/* -EALREADY: another subsystem initialized the engine already */
		if (err && err != -EALREADY) {
			pr_err("shadow_inline: hk_init failed: %d\n", err);
		} else {
			if (err == -EALREADY)
				err = 0;
			if (hk_relo_check())
				pr_warn("shadow_inline: relocator self-check reported mismatch\n");
			droid_shadow_inline_ready = true;
		}
	}
	mutex_unlock(&droid_shadow_inline_lock);
	return err;
}

/*
 * hook->address is already resolved and hook->function is the replacement.
 * On success hook->original points at the trampoline, not the patched entry:
 * calling original executes the displaced instructions and never returns to
 * the patch site, so no recursion guard is needed.
 */
int shadow_inline_install(struct shadow_hook *hook)
{
	int err;

	if (!hook || !hook->address || !hook->function || !hook->original)
		return -EINVAL;
	if (hook->installed)
		return 0;

	err = droid_shadow_inline_init_once();
	if (err)
		return err;

	/*
	 * Probe the entry before patching. Without this, hk_inline_hook blindly
	 * overwrites the prologue. The two common traps:
	 *
	 *   1. the entry is an ftrace patch site (5.10/5.15 GKI reserve
	 *      "mov x9, lr" with -fpatchable-function-entry); overwriting it
	 *      breaks ftrace bookkeeping and crashes once tracing is armed.
	 *   2. the entry already holds someone else's branch stub.
	 *
	 * Only HK_INLINE_PLAIN proceeds; anything else returns -EOPNOTSUPP so
	 * shadow_hook falls back to kprobe.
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
	 * Two-phase install, order matters:
	 *   1. prepare the trampoline (entry still untouched),
	 *   2. point hook->original at it,
	 *   3. only then rewrite the entry.
	 * Rewriting first leaves a window where the entry jumps into the
	 * replacement while original is still NULL - observed as a NULL deref
	 * under boot-time prepare_creds load (pc=0x0, lr=...prepare_creds+0x1c).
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

	/* make original valid before the entry changes */
	*(unsigned long *)hook->original = hook->inline_hook.orig;

	err = hk_inline_commit(&hook->inline_hook);
	if (err) {
		*(unsigned long *)hook->original = hook->address;
		hk_inline_abort(&hook->inline_hook);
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
	 * The entry is restored, but a CPU may still be executing inside the
	 * trampoline (it got there through hook->original). Wait one grace
	 * period before freeing that page.
	 */
	if (!hk_wait_tasks_rcu()) {
		pr_warn("shadow_inline: %s kept, no tasks-RCU to wait before free\n",
			hook->resolved_name ? hook->resolved_name : "?");
		return;
	}

	hk_inline_free(&hook->inline_hook);

	/* point original back at the real entry, not the freed trampoline */
	*(unsigned long *)hook->original = hook->address;
	hook->installed = false;
}
