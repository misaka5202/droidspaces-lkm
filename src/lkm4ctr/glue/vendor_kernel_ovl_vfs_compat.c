// Public Domain since creation (AI-generated; no copyright subsists; not CC0).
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
 * (issue #3 / #4: "lkm4ctr 需要 get_next_ino —— 本内核未导出"), which made the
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
 * backing_file_user_path - 防御性同名转发。
 *
 * 背景（issue #3 K90PM / #4 一加15，6.12.23-android16-5）
 * ------------------------------------------------------
 * 这两台设备的 lkm4ctr 报 "Unknown symbol backing_file_user_path"。
 *
 * 诡异之处：源码里唯一的调用点在 vendor/fs/overlayfs/file.c 的
 *   #if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 18, 0)
 * 分支内，而 CI 的 android16-6.12 实测 vermagic 是 6.12.76（< 6.18），
 * 兼容头的 VNS_OVL_HAVE_BACKING_FILE_USER_PATH 也是同一条件。按静态分析
 * 这个符号**不该出现**，但 nm -u 确认它确实在 .ko 的未定义表里。
 *
 * 没拿到 DDK 的 include/generated/uapi/linux/version.h 之前无法进一步定位，
 * 所以先做防御：只要目标内核有这个名字（< 6.18 的树里通常没有声明），
 * 就提供一个同名函数把它接住；没有引用时靠 __maybe_unused 让编译器丢弃。
 *
 * 为什么不用 typeof(&name)：6.12 的标准头里根本没这个声明，typeof 会编不过。
 * 所以这里手写原型 —— struct path *backing_file_user_path(struct file *)。
 *
 * 解析放在 vns_ovl_vfs_compat_resolve() 里（那边已经在遍历符号表）。
 */
#if !VNS_OVL_HAVE_BACKING_FILE_USER_PATH && \
	LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)

struct file;

/* 前置声明：带 within_module 守卫的解析 helper 在文件后面定义。
 * 这里必须用守卫版而不是裸 shadow_hook_resolve —— 本函数本身就是
 * 同名转发，裸解析会命中自己造成无限递归。 */
static void *vns_ovl_vfsc_resolve(const char *name);

/* 存指针的槽位；由 vns_ovl_vfs_compat_resolve() 填。 */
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
 * kmem_cache_alloc_lru —— 6.0+ 的分配辅助，按版本分两种形态。
 *
 *   [6.0, 6.10)  void *kmem_cache_alloc_lru(struct kmem_cache *, struct list_lru *, gfp_t)
 *   [6.10, ...)  void *kmem_cache_alloc_lru_noprof(...)  + 宏 kmem_cache_alloc_lru
 *
 * 为什么必须用同名函数而不是对象式 #define：
 * include/linux/fs.h 里的 alloc_inode_sb() 是个 inline，它的函数体在头文件
 * 解析时就展开了，早于我们 compat 头的 #define。所以 6.6 上加的对象式 define
 * 根本管不到那处调用，符号照样被静态导入（CI #122 实测）。
 *
 * 6.10+ 那边内核自己也把 kmem_cache_alloc_lru 定义成宏，我们不能再定义同名
 * 函数（会被宏展开成语法错误），只能用 _noprof 这个名字。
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
 * 下面这批 VFS 同名转发函数三层都编译：OLD/MID/NEW 的清单里现在都有
 * 对应的 X() 条目，指针一定存在。
 *
 * 为什么用同名函数而不是 #define：
 *   - generic_read_dir 在 readdir.c 里被取地址（.read = generic_read_dir），
 *     (*ptr) 不是编译期常量；
 *   - 其余几个在 vendor/ipc/ 和 glue/lkm4ctr_diagfs.c 里被调用，
 *     那些文件不在 overlayfs 的 include 链上，够不到 compat 头的 #define。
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
 * 下面两个只在 MID/NEW 层提供：__percpu_counter_init 和
 * percpu_counter_destroy 只进了 MID/NEW 的兼容清单，5.10 上
 * 它们本来就是导出的（实测 5.10 的静态导入清单里没有它们），
 * 不需要重定向。守卫必须和清单条目一致，否则 OLD 层会引用
 * 未声明的 vns_ovl_vfsc_* 指针。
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
#endif /* VNS_OVL_TIER_MID: percpu 同名函数只在 MID 提供（指针在 MID 清单里） */

/*
 * 同名转发函数（第二批）
 *
 * 这五个符号即使加了 #define 也仍然被静态导入，原因各不相同：
 *
 *   d_add / d_make_root / d_path
 *       glue/lkm4ctr_diagfs.c 和 glue/lkm4ctr_hotreload.c 调用，那两个文件
 *       用的是 vns_vfs_shared_syms.h（轻量头），不在 overlayfs 的 include
 *       链上，够不到 compat 头的 #define，而轻量头原本也没收它们。
 *
 *   vfs_getattr_nosec
 *       vendor/fs/overlayfs/overlayfs.h 里的 inline 函数调用。头文件在所有
 *       .c 之前展开，那时 compat 头的 #define 还没生效。
 *
 *   vfs_fsync_range
 *       vendor/fs/overlayfs/readdir.c 调用，而那个文件没被加兼容头
 *       （只有 dir/util/export/copy_up/file 加了）。
 *
 * 统一改用同名函数：模块内所有引用都链到这里，不产生静态导入，也不受
 * 宏展开顺序影响。
 *
 * 注意：这几条原本在 compat 头里有 #define，必须先删掉 —— 函数定义会被
 * 对象式宏展开，变成语法错误。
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
 * 第二批「inline 体内调用」符号
 *
 * 这三个的对象式 #define 无效，因为调用发生在内核头文件的 static inline
 * 函数体里，那些体在我们 compat 头之前就解析完了：
 *
 *   <linux/percpu_counter.h>:
 *     static inline void percpu_counter_destroy(struct percpu_counter *fbc)
 *     {
 *             percpu_counter_destroy_many(fbc, 1);      <-- 直接调用
 *     }
 *
 *   percpu_counter_init() 是宏 -> percpu_counter_init_many() -> __percpu_counter_init_many()
 *
 * d_parent_ino 同理（6.12 从 overlayfs 的 inline 里调用）。
 *
 * 签名取自上游 v6.12 头文件，不是猜的。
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
 * generic_read_dir - same-name forwarding definition, not a #define alias.
 *
 * The #define form works for direct calls but not where the name is taken as a
 * function address: overlayfs puts it in a struct file_operations initialiser
 * (".read = generic_read_dir"), and (*vns_ovl_vfsc_generic_read_dir) is not a
 * compile-time constant there. A real function with the kernel's own name is
 * addressable and callable both ways.
 *
 * Signature matches the kernel's (fs.h):
 *   ssize_t generic_read_dir(struct file *, char __user *, size_t, loff_t *);
 * It is the legacy read() entry that always returns -EISDIR, not the
 * iterate_shared() form -- getting that wrong is what CI #47 caught.
 */
ssize_t __nocfi generic_read_dir(struct file *filp, char __user *buf,
				 size_t count, loff_t *ppos)
{
	if (!vns_ovl_vfsc_generic_read_dir)
		return -EIO;
	return vns_ovl_vfsc_generic_read_dir(filp, buf, count, ppos);
}


static unsigned int vns_ovl_resolve_failed;

/*
 * 解析守卫（与 0009 的 trim_resolve() 同理，必备而非防御性代码）：
 *
 * 本文件定义了 get_next_ino / clear_inode / inc_nlink / generic_read_dir /
 * backing_file_user_path 等与内核同名的转发函数，而 shadow_hook_resolve()
 * 查的是 kallsyms 全表 —— **包含本模块自己的符号表**。若它把地址解析回
 * 我们自己的同名转发定义，指针就自指，第一次调用变成无限递归，内核栈
 * 一秒钟打穿。0009 的 trim_resolve() 已经记载过这个坑并加了守卫，这里
 * 必须同样处理。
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
 * 尽力解析，不因为单个符号失败就中止。
 *
 * 原先是第一个失败就 return -ENOENT。这在 full 版里没问题，但在精简版
 * （VNS_NO_OVERLAYFS）里 overlayfs 专用的符号必然解析不到，提前返回会让
 * 排在后面的核心符号（mqueue 依赖的那些）也留在 NULL —— 于是同名转发函数
 * 变成空操作，mq_init_ns 返回 -ENOMEM，整个模块装不上。
 *
 * 现在每个符号独立解析，全部尝试完再按失败数量报告。这样：
 *   full 版：全部成功，返回 0
 *   精简版：overlayfs 那些失败，但它们没人用；核心符号已经解析好
 * 失败数只用于日志，调用方不需要因为部分失败而放弃整个模块。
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
