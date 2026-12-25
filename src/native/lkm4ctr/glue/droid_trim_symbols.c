// SPDX-License-Identifier: GPL-2.0-only
/*
 * droid_trim_symbols - same-name forwarders for symbols some vendor kernels
 * stop exporting.
 *
 * Symptom (droidspaces-lkm issue #2, same shape as lkm4ctr issue #12): the
 * symbol is in /proc/kallsyms but has no __ksymtab entry, so the module loader
 * rejects the module:
 *
 *   lkm4ctr: Unknown symbol file_remove_privs (err -2)
 *
 * Defining a function with the kernel's own name makes every in-module
 * reference - including ones expanded from static inlines in kernel headers -
 * bind here instead of becoming an undefined import. The body forwards to the
 * real implementation resolved at init time.
 *
 * Failure policy differs per symbol:
 *   file_remove_privs  optional - skip the privilege-bit cleanup (return 0);
 *                      overlayfs re-applies attributes when it copies.
 *   kill_pid           optional - return -ESRCH; callers already have a
 *                      timeout/drain path.
 *   seq_escape_mem     never resolved - implemented locally with seq_putc /
 *                      seq_puts, which every kernel exports.
 */
#include <linux/version.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/seq_file.h>
#include <linux/sched/signal.h>
#include <linux/pid.h>
#include <linux/errno.h>
#include <linux/string.h>

#include "shadow_hook.h"
#include "lkm4ctr_log.h"

#define DROID_TRIM_TAG	"trim_symbols"

static int (*droid_real_file_remove_privs)(struct file *file);
static int (*droid_real_kill_pid)(struct pid *pid, int sig, int group);

/*
 * We define file_remove_privs / kill_pid ourselves, and shadow_hook_resolve()
 * searches the whole kallsyms table (module symbols included). If it returned
 * our own forwarder the call would recurse until the stack is gone, so an
 * address inside this module counts as unresolved. This guard is a
 * prerequisite of the same-name forwarder approach, not defensive padding.
 */
static void *droid_trim_resolve(const char *name)
{
	unsigned long addr = shadow_hook_resolve(name);

	if (addr && within_module(addr, THIS_MODULE))
		return NULL;
	return (void *)addr;
}

int droid_trim_symbols_init(void)
{
	droid_real_file_remove_privs =
		(typeof(droid_real_file_remove_privs))droid_trim_resolve("file_remove_privs");
	if (!droid_real_file_remove_privs)
		LKM4CTR_WARN(DROID_TRIM_TAG,
			     "file_remove_privs unresolved; overlayfs skips privilege-bit cleanup");

	droid_real_kill_pid =
		(typeof(droid_real_kill_pid))droid_trim_resolve("kill_pid");
	if (!droid_real_kill_pid)
		LKM4CTR_WARN(DROID_TRIM_TAG,
			     "kill_pid unresolved; no group-wide SIGKILL on container exit");

	return 0;
}

/*
 * Same name as the kernel function. fs.h declares it extern; this definition
 * satisfies every in-module caller, so whether the kernel exports it no longer
 * matters for loading. __nocfi is required: the body makes an indirect call
 * and the resolved address carries no kCFI type hash.
 */
int __nocfi file_remove_privs(struct file *file)
{
	return droid_real_file_remove_privs ? droid_real_file_remove_privs(file) : 0;
}

int __nocfi kill_pid(struct pid *pid, int sig, int group)
{
	return droid_real_kill_pid ? droid_real_kill_pid(pid, sig, group) : -ESRCH;
}

/*
 * Since 6.1 <linux/seq_file.h> has
 *
 *   void seq_escape_mem(struct seq_file *m, const char *src, size_t len,
 *                       unsigned int flags, const char *esc);
 *
 * with seq_escape_str()/seq_escape() as static inlines that end up calling
 * it. Renaming seq_escape would not help: catch the final callee instead.
 *
 * flags is ignored on purpose: the only caller here is params.c's
 * seq_show_option, which always uses ESCAPE_OCTAL (= 0).
 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 1, 0)
void __nocfi seq_escape_mem(struct seq_file *m, const char *src, size_t len,
			    unsigned int flags, const char *esc)
{
	(void)flags;

	while (len--) {
		unsigned char c = (unsigned char)*src++;

		if (!esc || !strchr(esc, c)) {
			seq_putc(m, c);
			continue;
		}
		switch (c) {
		case '\n':
			seq_puts(m, "\\n");
			break;
		case '\t':
			seq_puts(m, "\\t");
			break;
		case '\\':
			seq_puts(m, "\\\\");
			break;
		default:
			seq_putc(m, '\\');
			seq_putc(m, '0' + (c >> 6));
			seq_putc(m, '0' + ((c >> 3) & 7));
			seq_putc(m, '0' + (c & 7));
		}
	}
}
#else
/*
 * Before 6.1 vendor_kernel_ovl_vfs_compat.c already provides a local
 * seq_escape; defining it here too would fail the final link with
 *   ld.lld: error: duplicate symbol: seq_escape
 * so only the 6.1+ seq_escape_mem lives here.
 */
#endif

/*
 * Strict-kCFI-safe callbacks that vmlinux invokes via indirect function
 * pointers (file_operations.read / dir_context.actor).
 *
 * This translation unit is compiled WITH -fsanitize=kcfi so both functions
 * carry the compiler-generated 32-bit kCFI hash preambles matching vmlinux
 * (generic_read_dir & filldir_t). Upstream Linux fs/libfs.c implements
 * generic_read_dir() unconditionally as `return -EISDIR;`.
 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 10, 0) && \
	LINUX_VERSION_CODE < KERNEL_VERSION(6, 19, 0)
ssize_t generic_read_dir(struct file *filp, char __user *buf,
			 size_t count, loff_t *ppos)
{
	(void)filp; (void)buf; (void)count; (void)ppos;
	return -EISDIR;
}
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 1, 0)
int vns_proc_ns_probe_actor(struct dir_context *ctx, const char *name,
			    int namelen, loff_t offset, u64 ino,
			    unsigned int d_type)
{
	(void)ctx; (void)name; (void)namelen;
	(void)offset; (void)ino; (void)d_type;
	return 0;
}
#else
bool vns_proc_ns_probe_actor(struct dir_context *ctx, const char *name,
			     int namelen, loff_t offset, u64 ino,
			     unsigned int d_type)
{
	(void)ctx; (void)name; (void)namelen;
	(void)offset; (void)ino; (void)d_type;
	return true;
}
#endif
