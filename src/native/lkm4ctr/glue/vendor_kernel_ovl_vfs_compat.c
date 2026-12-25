/*
 * vendor_kernel_ovl_vfs_compat.c - resolves, at module-load time, every
 * VFS/security/exportfs helper the single vendored overlayfs source
 * (vendor/fs/overlayfs/) reaches for but that production GKI builds may
 * have trimmed from the module symbol table (CONFIG_TRIM_UNUSED_KSYMS,
 * protected-KMI allow-lists). This is NEW code (not vendored from
 * kernel-common). See vendor_kernel_ovl_vfs_compat.h for the full rationale and
 * the per-tier symbol lists.
 *
 * VNS_OVL_VFS_COMPAT_IMPL is defined before including the header so that the
 * header skips its "pass 2" bare-name redirects: typeof(name) below therefore
 * still refers to the running kernel's real declaration of each helper, which
 * is exactly what we need to declare/define a same-signature function pointer.
 */
#include <linux/version.h>

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 10, 0) && LINUX_VERSION_CODE < KERNEL_VERSION(6, 19, 0)

#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/fs_parser.h>
#include <linux/namei.h>
#include <linux/xattr.h>
#include <linux/security.h>
#include <linux/cred.h>
#include <linux/capability.h>
#include <linux/dcache.h>
#include <linux/mount.h>
#include <linux/posix_acl.h>
#include <linux/posix_acl_xattr.h>
#include <linux/exportfs.h>
#include <linux/splice.h>
#include <linux/uio.h>
#include <linux/errseq.h>
#include <linux/mm.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 13, 0)
#include <linux/fileattr.h>
#endif
#include <linux/seq_file.h>
#include <linux/parser.h>
#include <linux/fadvise.h>
#include <linux/uuid.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 9, 0)
#include <linux/backing-file.h>
#endif

#define VNS_OVL_VFS_COMPAT_IMPL
#include "vendor_kernel_ovl_vfs_compat.h"

#include "shadow_hook.h"
#include "lkm4ctr_log.h"

/* Define the resolved function-pointer storage (extern-declared in the header). */
#define VNS_OVL_VFSC_DEFINE(name) typeof(name) *vns_ovl_vfsc_##name;
VNS_OVL_VFS_COMPAT_LIST(VNS_OVL_VFSC_DEFINE)
VNS_OVL_VFS_COMPAT_LIST_BF(VNS_OVL_VFSC_DEFINE)
#undef VNS_OVL_VFSC_DEFINE

/*
 * get_next_ino - same-name forwarding definition.
 *
 * Called from vendor/ipc/mqueue.c and glue/lkm4ctr_diagfs.c as
 * inode->i_ino = get_next_ino(). Unresolved on some vendor 6.12 kernels
 * (issue #3 / #4: "lkm4ctr needs get_next_ino, not exported by this kernel"), which made the
 * whole module refuse to load.
 *
 * Signature per include/linux/fs.h: unsigned int get_next_ino(void).
 * __nocfi: the body makes an indirect call.
 */
unsigned int __nocfi get_next_ino(void)
{
	if (!vns_ovl_vfsc_get_next_ino)
		return 0;
	return vns_ovl_vfsc_get_next_ino();
}

/*
 * backing_file_user_path - defensive same-name forwarder.
 *
 * Background (issue #3 K90PM / #4 OnePlus 15, 6.12.23-android16-5)
 * ------------------------------------------------------
 * lkm4ctr on these two devices reported "Unknown symbol backing_file_user_path".
 *
 * The odd part: the only call site in the source is inside a branch in vendor/fs/overlayfs/file.c
 *   #if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 18, 0)
 * while the android16-6.12 vermagic measured in CI is 6.12.76 (< 6.18),
 * and VNS_OVL_HAVE_BACKING_FILE_USER_PATH in the compat header has the same condition. By static analysis
 * the symbol **should not appear**, but nm -u confirms it is in the .ko's undefined table.
 *
 * This cannot be narrowed down without the DDK's include/generated/uapi/linux/version.h,
 * so defend first: whenever the target kernel has this name (trees < 6.18 usually have no declaration),
 * provide a same-name function to catch it; without references __maybe_unused lets the compiler drop it.
 *
 * Why not typeof(&name): the 6.12 standard headers do not declare it at all, so typeof would not compile.
 * So the prototype is written by hand: struct path *backing_file_user_path(struct file *).
 *
 * Resolved in vns_ovl_vfs_compat_resolve() (which already walks the symbol table).
 */
#if !VNS_OVL_HAVE_BACKING_FILE_USER_PATH && \
	LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)

struct file;

/* Forward declaration: the resolve helper with the within_module guard is defined later in the file.
 * The guarded version must be used, not bare shadow_hook_resolve: this function is itself a
 * same-name forwarder, and bare resolution would hit itself and recurse forever. */
static void *vns_ovl_vfsc_resolve(const char *name);

/* slot holding the pointer; filled by vns_ovl_vfs_compat_resolve(). */
static struct path *(*vns_bfup_slot)(struct file *);

__maybe_unused struct path *__nocfi backing_file_user_path(struct file *f)
{
	if (!vns_bfup_slot)
		vns_bfup_slot = (void *)vns_ovl_vfsc_resolve("backing_file_user_path");
	if (!vns_bfup_slot)
		return NULL;
	return vns_bfup_slot(f);
}

#endif /* !VNS_OVL_HAVE_BACKING_FILE_USER_PATH && >= 6.12 */

/*
 * kmem_cache_alloc_lru: 6.0+ allocation helper, two shapes by version.
 *
 *   [6.0, 6.10)  void *kmem_cache_alloc_lru(struct kmem_cache *, struct list_lru *, gfp_t)
 *   [6.10, ...)  void *kmem_cache_alloc_lru_noprof(...)  + macro kmem_cache_alloc_lru
 *
 * Why a same-name function and not an object-like #define:
 * alloc_inode_sb() in include/linux/fs.h is an inline whose body is expanded when the header is
 * parsed, before the #define of our compat header. So the object-like define added for 6.6
 * never reached that call and the symbol was still statically imported (seen in CI #122).
 *
 * On 6.10+ the kernel itself defines kmem_cache_alloc_lru as a macro, so we cannot define a function of
 * that name (macro expansion would make a syntax error); only the _noprof name can be used.
 */
#if VNS_OVL_HAVE_KMEM_CACHE_ALLOC_LRU

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 10, 0)

void *__nocfi kmem_cache_alloc_lru(struct kmem_cache *s, struct list_lru *lru,
				   gfp_t gfp)
{
	if (!vns_ovl_vfsc_kmem_cache_alloc_lru)
		return NULL;
	return vns_ovl_vfsc_kmem_cache_alloc_lru(s, lru, gfp);
}

#else /* >= 6.10 */

void *__nocfi kmem_cache_alloc_lru_noprof(struct kmem_cache *s,
					  struct list_lru *lru, gfp_t gfp)
{
	if (!vns_ovl_vfsc_kmem_cache_alloc_lru_noprof)
		return NULL;
	return vns_ovl_vfsc_kmem_cache_alloc_lru_noprof(s, lru, gfp);
}

#endif /* < 6.10 */

#endif /* VNS_OVL_HAVE_KMEM_CACHE_ALLOC_LRU */



/*
 * The VFS same-name forwarders below compile on all three tiers: the OLD/MID/NEW lists all have the
 * matching X() entries, so the pointers always exist.
 *
 * Why same-name functions and not #define:
 *   - generic_read_dir has its address taken in readdir.c (.read = generic_read_dir),
 *     and (*ptr) is not a compile-time constant;
 *   - the others are called from vendor/ipc/ and glue/lkm4ctr_diagfs.c,
 *     which are not on the overlayfs include chain and cannot see the compat header's #define.
 */
/*
 * The definitions below forward to pointers that exist only in the MID
 * tier's compat list, so each is guarded exactly like that list is.
 * Without the guard, OLD/NEW reference an undeclared vns_ovl_vfsc_* and
 * the module fails to link -- CI #51 showed this on 5.10/5.15/6.6/6.12.
 *
 * The extra >= 6.0 guards mirror VNS_OVL_HAVE_KMEM_CACHE_ALLOC_LRU: those
 * three names only entered the MID list for 6.0-and-later kernels.
 */

/*
 * Same-name forwarding definitions for the VFS helpers in vendor/ipc/ and
 * glue/lkm4ctr_diagfs.c call.
 *
 * These were #define aliases in vns_vfs_shared_syms.h. That is fine in
 * isolation but broke lkm4ctr on the Qualcomm SM7675 tablet: mq_init_ns()
 * failed with -ENOMEM inside mq_create_mount() -> fc_mount() ->
 * mqueue_fill_super(), whose inode setup runs right through these names.
 *
 * A real function with the kernel's own name has none of the macro's reach:
 * every reference inside this module links here, no static import is emitted,
 * and the call shape is exactly what the kernel expects.
 *
 * All are __nocfi: the bodies make indirect calls, and CONFIG_CFI_CLANG checks
 * those at the call site.
 */

__nocfi void clear_inode(struct inode *inode)
{
	if (vns_ovl_vfsc_clear_inode)
		vns_ovl_vfsc_clear_inode(inode);
}

__nocfi void drop_nlink(struct inode *inode)
{
	if (vns_ovl_vfsc_drop_nlink)
		vns_ovl_vfsc_drop_nlink(inode);
}

__nocfi void inc_nlink(struct inode *inode)
{
	if (vns_ovl_vfsc_inc_nlink)
		vns_ovl_vfsc_inc_nlink(inode);
}

__nocfi void set_nlink(struct inode *inode, unsigned int nlink)
{
	if (vns_ovl_vfsc_set_nlink)
		vns_ovl_vfsc_set_nlink(inode, nlink);
}

__nocfi void d_instantiate(struct dentry *dentry, struct inode *inode)
{
	if (vns_ovl_vfsc_d_instantiate)
		vns_ovl_vfsc_d_instantiate(dentry, inode);
}

__nocfi void ihold(struct inode *inode)
{
	if (vns_ovl_vfsc_ihold)
		vns_ovl_vfsc_ihold(inode);
}

__nocfi void inode_init_once(struct inode *inode)
{
	if (vns_ovl_vfsc_inode_init_once)
		vns_ovl_vfsc_inode_init_once(inode);
}

__nocfi int current_umask(void)
{
	if (!vns_ovl_vfsc_current_umask)
		return 0;
	return vns_ovl_vfsc_current_umask();
}

__nocfi int in_group_p(kgid_t gid)
{
	if (!vns_ovl_vfsc_in_group_p)
		return 0;
	return vns_ovl_vfsc_in_group_p(gid);
}

__nocfi void truncate_inode_pages_final(struct address_space *mapping)
{
	if (vns_ovl_vfsc_truncate_inode_pages_final)
		vns_ovl_vfsc_truncate_inode_pages_final(mapping);
}

/*
 * The two below exist only on MID/NEW: __percpu_counter_init and
 * percpu_counter_destroy are only in the MID/NEW compat lists; on 5.10
 * they are exported anyway (absent from 5.10's static import list), so
 * no redirect is needed. The guard must match the list entries, or the OLD tier would reference
 * undeclared vns_ovl_vfsc_* pointers.
 */
#if VNS_OVL_TIER_MID
/*
 * __percpu_counter_init / percpu_counter_destroy - same-name forwarding
 * definitions, deliberately not #define aliases.
 *
 * percpu_counter_init() is a macro with CONFIG_LOCKDEP and a static inline
 * without it (<linux/percpu_counter.h>); both spell the underlying call as
 * __percpu_counter_init(...) and both are parsed before this header can run.
 * A #define therefore either misses the inline body entirely or perturbs the
 * argument shuffle -- the latter produced
 *
 *   failed to init default ipc namespace (-12)
 *
 * on the Qualcomm SM7675 device (vns_msg_accounting_init -> ENOMEM).
 *
 * Defining functions with the kernel's own names fixes both cases: every
 * reference inside this module, from inline bodies and direct calls alike,
 * links here, so no static import is emitted.
 *
 * Needed where a vendor kernel trims these exports (Meizu 6.1.25); harmless
 * where they are exported (SM7675).
 *
 * __nocfi: the bodies make indirect calls.
 */
int __nocfi __percpu_counter_init(struct percpu_counter *fbc, s64 amount,
				  gfp_t gfp, struct lock_class_key *key)
{
	if (!vns_ovl_vfsc___percpu_counter_init)
		return -ENOENT;
	return vns_ovl_vfsc___percpu_counter_init(fbc, amount, gfp, key);
}

void __nocfi percpu_counter_destroy(struct percpu_counter *fbc)
{
	if (vns_ovl_vfsc_percpu_counter_destroy)
		vns_ovl_vfsc_percpu_counter_destroy(fbc);
}
#endif /* VNS_OVL_TIER_MID: the percpu forwarders exist only on MID (the pointers are in the MID list) */

/*
 * Same-name forwarders (second batch)
 *
 * These five symbols were still statically imported even with #define, each for a different reason:
 *
 *   d_add / d_make_root / d_path
 *       called by glue/lkm4ctr_diagfs.c and glue/lkm4ctr_hotreload.c; those files
 *       use vns_vfs_shared_syms.h (a light header), are not on the overlayfs include
 *       chain, cannot see the compat header's #define, and the light header did not list them.
 *
 *   vfs_getattr_nosec
 *       called from inline functions in vendor/fs/overlayfs/overlayfs.h. Headers expand before all
 *       .c code, when the compat header's #define is not yet in effect.
 *
 *   vfs_fsync_range
 *       called by vendor/fs/overlayfs/readdir.c, which did not get the compat header
 *       (only dir/util/export/copy_up/file did).
 *
 * All switched to same-name functions: every in-module reference links here, with no static import
 * and no dependence on macro expansion order.
 *
 * Note: these had #defines in the compat header that must be removed first, or the function definitions
 * get expanded by the object-like macros into syntax errors.
 */

__nocfi void d_add(struct dentry *dentry, struct inode *inode)
{
	if (vns_ovl_vfsc_d_add)
		vns_ovl_vfsc_d_add(dentry, inode);
}

__nocfi struct dentry *d_make_root(struct inode *root_inode)
{
	if (!vns_ovl_vfsc_d_make_root)
		return 0;
	return vns_ovl_vfsc_d_make_root(root_inode);
}

__nocfi char *d_path(const struct path *path, char *buf, int buflen)
{
	if (!vns_ovl_vfsc_d_path)
		return 0;
	return vns_ovl_vfsc_d_path(path, buf, buflen);
}

__nocfi int vfs_fsync_range(struct file *file, loff_t start, loff_t end, int datasync)
{
	if (!vns_ovl_vfsc_vfs_fsync_range)
		return 0;
	return vns_ovl_vfsc_vfs_fsync_range(file, start, end, datasync);
}

__nocfi int vfs_getattr_nosec(const struct path *path, struct kstat *stat, u32 request_mask, unsigned int query_flags)
{
	if (!vns_ovl_vfsc_vfs_getattr_nosec)
		return 0;
	return vns_ovl_vfsc_vfs_getattr_nosec(path, stat, request_mask, query_flags);
}

/*
 * Second batch of "called inside inline bodies" symbols
 *
 * Object-like #define does not work for these three because the calls are inside static inline
 * bodies in kernel headers, parsed before our compat header:
 *
 *   <linux/percpu_counter.h>:
 *     static inline void percpu_counter_destroy(struct percpu_counter *fbc)
 *     {
 *             percpu_counter_destroy_many(fbc, 1);      <-- direct call
 *     }
 *
 *   percpu_counter_init() is a macro -> percpu_counter_init_many() -> __percpu_counter_init_many()
 *
 * Same for d_parent_ino (called from an overlayfs inline on 6.12).
 *
 * Signatures are taken from the upstream v6.12 headers, not guessed.
 */

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)

int __nocfi __percpu_counter_init_many(struct percpu_counter *fbc, s64 amount,
				       gfp_t gfp, u32 nr_counters,
				       struct lock_class_key *key)
{
	if (!vns_ovl_vfsc___percpu_counter_init_many)
		return -ENOENT;
	return vns_ovl_vfsc___percpu_counter_init_many(fbc, amount, gfp,
						       nr_counters, key);
}

void __nocfi percpu_counter_destroy_many(struct percpu_counter *fbc,
					 u32 nr_counters)
{
	if (vns_ovl_vfsc_percpu_counter_destroy_many)
		vns_ovl_vfsc_percpu_counter_destroy_many(fbc, nr_counters);
}

#endif /* >= 6.6 */

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)

ino_t __nocfi d_parent_ino(struct dentry *dentry)
{
	if (!vns_ovl_vfsc_d_parent_ino)
		return 0;
	return vns_ovl_vfsc_d_parent_ino(dentry);
}

#endif /* >= 6.12 */

/*
 * generic_read_dir is now defined in droid_trim_symbols.c (compiled WITH
 * strict -fsanitize=kcfi + __nocfi) so it carries the incoming kCFI type
 * hash matching vmlinux's file_operations.read while forwarding through
 * vns_ovl_vfsc_generic_read_dir.
 */


static unsigned int vns_ovl_resolve_failed;

/*
 * Resolve guard (same as trim_resolve() of 0009; necessary, not defensive):
 *
 * This file defines forwarders with kernel names (get_next_ino / clear_inode / inc_nlink /
 * generic_read_dir / backing_file_user_path etc.), while shadow_hook_resolve()
 * searches all of kallsyms, **including this module's own symbols**. If it resolves to
 * our own forwarder, the pointer refers to itself, the first call recurses forever and the kernel stack
 * overflows within a second. trim_resolve() of 0009 already records this pitfall and guards it; the same
 * must be done here.
 */
static void *vns_ovl_vfsc_resolve(const char *name)
{
	unsigned long addr = shadow_hook_resolve(name);

	if (addr && within_module(addr, THIS_MODULE))
		return NULL;
	return (void *)addr;
}

int vns_ovl_vfs_compat_resolve(void)
{
/*
 * Resolve as much as possible; do not abort on a single failure.
 *
 * It used to return -ENOENT at the first failure. Fine for the full build, but in the lite build
 * (VNS_NO_OVERLAYFS) overlayfs-only symbols are bound to fail, and returning early left the
 * core symbols listed later (those mqueue needs) NULL too: the forwarders became
 * no-ops, mq_init_ns returned -ENOMEM and the whole module failed to load.
 *
 * Now each symbol is resolved independently and the failure count is reported after all are tried:
 *   full build: all succeed, returns 0
 *   lite build: the overlayfs ones fail but nobody uses them; core symbols are resolved
 * The count is only for logging; callers need not give up the module on partial failure.
 */
#define VNS_OVL_VFSC_RESOLVE(name) \
	do { \
		vns_ovl_vfsc_##name = (typeof(vns_ovl_vfsc_##name)) \
			vns_ovl_vfsc_resolve(#name); \
		if (!vns_ovl_vfsc_##name) \
			vns_ovl_resolve_failed++; \
	} while (0);
	vns_ovl_resolve_failed = 0;
	VNS_OVL_VFS_COMPAT_LIST(VNS_OVL_VFSC_RESOLVE)
	VNS_OVL_VFS_COMPAT_LIST_BF(VNS_OVL_VFSC_RESOLVE)
#undef VNS_OVL_VFSC_RESOLVE

	if (vns_ovl_resolve_failed) {
		LKM4CTR_INFO("vendor_kernel",
			     "overlayfs: %u VFS symbol(s) could not be resolved; those that could were kept (vendored overlayfs may be unavailable, the rest of the module is unaffected)",
			     vns_ovl_resolve_failed);
	}
	return 0;
}

/*
 * Exposed so vendor_kernel_overlay.c can refuse the overlayfs takeover when
 * any compat symbol failed to resolve. With a NULL pointer left in place, the
 * #define form (*vns_ovl_vfsc_notify_change)(...) would be a NULL call, and
 * the same-name forwarders would silently no-op the VFS permission/attribute
 * operations the vendored overlayfs depends on -- so takeover is unsafe here.
 * Returning whether anything failed lets vns_overlay_init() keep the running
 * kernel's own overlayfs instead of installing a broken one.
 */
bool vns_ovl_vfs_compat_resolve_failed(void)
{
	return vns_ovl_resolve_failed != 0;
}

/*
 * [BUILD-COMPAT] seq_escape() is deliberately NOT in VNS_OVL_VFS_COMPAT_LIST:
 * params.c's seq_show_option() (a `static inline` parsed from
 * <linux/fs_context.h>, always before this file's own VNS_OVL_VFS_COMPAT_LIST
 * redirects could apply) calls seq_escape() directly by name, so a macro
 * redirect here could never reach that already-expanded call site anyway.
 *
 * Starting with the 6.1 kernel, <linux/seq_file.h> made seq_escape() a
 * `static inline` wrapper over seq_escape_mem(), so no import is ever
 * needed there. Before 6.1 (confirmed live on android12-5.10,
 * android13/14-5.15) it is a genuine, separately EXPORT_SYMBOL'd function
 * -- and CI observed a live "Unknown symbol seq_escape" insmod failure on
 * android14-5.15, because (like every other name in VNS_OVL_VFS_COMPAT_LIST)
 * it can be trimmed from a production GKI build's module symbol table even
 * though EXPORT_SYMBOL'd in source.
 *
 * Rather than require the real seq_escape() as an import (which
 * shadow_hook_resolve() can't help with here, since it's never called
 * through a resolved pointer at its call site), provide our own
 * externally-linked definition, gated to versions below 6.1 where the
 * kernel doesn't already supply an inline: any translation unit that
 * references "seq_escape" as an undefined symbol links against this local
 * definition instead of requiring one from vmlinux. It is a self-contained
 * reimplementation of the real kernel's octal-escaping logic using only
 * seq_putc()/seq_puts() -- fundamental, always exported, never-trimmed
 * seq_file primitives -- so it has no dependency on
 * seq_escape_str()/seq_escape_mem()/string_escape_str(), whose availability
 * and exact signature vary across this file's KMI range.
 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 1, 0)
void seq_escape(struct seq_file *m, const char *s, const char *esc)
{
	char c;

	while ((c = *s++) != '\0') {
		if (!strchr(esc, c)) {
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
			seq_putc(m, '0' + ((unsigned char)c >> 6));
			seq_putc(m, '0' + (((unsigned char)c >> 3) & 7));
			seq_putc(m, '0' + ((unsigned char)c & 7));
		}
	}
}
#endif /* LINUX_VERSION_CODE < 6.1.0 */

/*
 * [BUILD-COMPAT] logfc (fs/fs_context.c). Genuinely EXPORT_SYMBOL'd on
 * every KMI in our support matrix, but -- same as seq_escape() above -- it
 * can be trimmed from a production GKI build's module symbol table
 * (CONFIG_TRIM_UNUSED_KSYMS), and CI observed a live "Unknown symbol
 * logfc" insmod failure on one such KMI.
 *
 * Its real callers here are not our own code: the __logfc()/__plog()
 * macros in <linux/fs_context.h> (backing infof()/warnf()/errorf()/
 * invalfc() etc., used extensively by our vendored fs/overlayfs/params.c)
 * call logfc() by name directly from their macro expansion, which is
 * finalized at each overlayfs call site well before this file's own
 * shadow_hook_resolve()-based redirects could ever intercept it -- the
 * same "already-inlined system header" pattern documented on
 * free_cgroup_ns()/__put_net()/down_write_killable() in
 * vendor_kernel_compat.c. Providing our own externally-linked logfc()
 * here satisfies every such caller directly out of this module's own
 * object files instead of requiring the (possibly trimmed) vmlinux
 * export.
 *
 * logfc()'s only purpose is to append a message to the mount's private
 * fc_log ring buffer for later retrieval via fsopen()/FSCONFIG_CMD_*
 * error reporting; it never affects whether a mount/parse operation
 * itself succeeds or fails. Rather than replicate struct fc_log's ring
 * buffer bookkeeping (module refcounting, kfree'able-string tracking),
 * this stub simply surfaces the message to the kernel log instead: mount
 * failures are still reported correctly to userspace (via the real errno
 * from the failing overlayfs call), just without the detailed message
 * text normally readable back through the fscontext fd.
 */
void logfc(struct fc_log *log, const char *prefix, char level, const char *fmt, ...)
{
	va_list args;
	char msg[256];

	va_start(args, fmt);
	vsnprintf(msg, sizeof(msg), fmt, args);
	va_end(args);

	LKM4CTR_WARN("vendor_kernel", "overlayfs: fs_context: %s%s%s",
		     prefix ? prefix : "", prefix ? ": " : "", msg);
}

#endif /* LINUX_VERSION_CODE in [5.10, 6.19) */
