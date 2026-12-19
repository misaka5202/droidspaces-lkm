// Public Domain since creation (AI-generated; no copyright subsists; not CC0).
/*
 * vendor_kernel_overlay.c - lifecycle + registration glue for the vendored
 * fs/overlayfs (vendor/fs/overlayfs/). This is NEW code (not
 * vendored from kernel-common).
 *
 * fs/overlayfs is upstream's own out-of-tree-buildable filesystem module,
 * so no functional edits were needed there beyond: kmem_cache
 * init/teardown split out of module_init()/module_exit() into plain
 * vns_ovl_init()/vns_ovl_exit() functions (lkm4ctr.ko already has a single
 * module_init/module_exit pair in lkm4ctr_main.c), and never calling
 * register_filesystem()/unregister_filesystem() on vns_ovl_fs_type at all
 * (see fs/overlayfs/super.c).
 *
 * Why hook get_fs_type() instead of register_filesystem()
 * ---------------------------------------------------------
 * The running kernel's own "overlay" file_system_type (built-in, or a
 * separate overlay.ko) may already be registered in the global
 * file_systems list. Calling register_filesystem(&vns_ovl_fs_type) with
 * the same name "overlay" would fail outright with -EBUSY whenever a real
 * one is already present, and unregister_filesystem() at unload time would
 * then tear down whichever one actually "won" the race -- both undesirable.
 *
 * Instead this hooks get_fs_type(), the exported kernel function
 * mount(2)'s filesystem-type lookup path already calls to resolve a name
 * to a struct file_system_type *. For the name "overlay", this hook always
 * hands out vns_ovl_fs_type -- unconditionally, regardless of whether the
 * running kernel has its own working overlayfs -- without ever calling
 * through to the real get_fs_type() for that name (so no module reference
 * is ever taken against a real overlay.ko, and it is never even looked
 * up). "mount -t overlay ..." therefore always uses this vendored
 * implementation while this module is loaded. Every other filesystem name
 * passes through to the real get_fs_type() untouched.
 */
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/string.h>
#include <linux/version.h>

#include "../vendor/vendor_kernel.h"
#include "shadow_hook.h"
#include "lkm4ctr_log.h"

/*
 * Since the overlayfs unification, vendor/fs/overlayfs/ is a SINGLE copy
 * of the upstream sources (taken from android16-6.12) that builds and runs
 * across every targeted KMI via the three-tier compatibility layer in
 * glue/vendor_kernel_ovl_vfs_compat.{h,c} (tiers OLD [5.10, 5.12),
 * MID [5.12, 6.3), NEW [6.3, 6.19); see that header). All of fs/overlayfs/ is
 * guarded by the single range [5.10, 6.19), so vns_ovl_init(), vns_ovl_exit()
 * and vns_ovl_fs_type exist for exactly that span and this dispatch just calls
 * them once.
 *
 * Outside [5.10, 6.19) the vendored sources compile to nothing, so the
 * get_fs_type() override must not be installed; the running kernel's own
 * overlay implementation is used instead. Missing vendored overlayfs support is
 * not a fatal condition for the rest of vendor_kernel, so vns_overlay_init()
 * still returns 0 in that case.
 */
/*
 * VNS_NO_OVERLAYFS: 构建「不带 vendored overlayfs」的精简版（lkm4ctr_lite）。
 *
 * 动机：厂商内核可能裁掉一批 VFS EXPORT_SYMBOL，而 vendored overlayfs 是这些
 * 依赖的大户（33 个符号里有 19 个只被它用）。裁剪内核上整个 lkm4ctr 装不上，
 * 连命名空间一起废掉。精简版把这些源文件全部排除，至少保住核心功能，
 * overlayfs 用内核自带的那份（绝大多数 GKI 内核都有 CONFIG_OVERLAY_FS=y）。
 *
 * 排除后 vns_ovl_fs_type / vns_ovl_init / vns_ovl_exit 都不存在，所以走下面
 * 那个 stub 分支 —— 和「内核版本不在 vendored 范围内」的处理完全一样。
 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 10, 0) && \
    LINUX_VERSION_CODE < KERNEL_VERSION(6, 19, 0) && \
    !defined(VNS_NO_OVERLAYFS)

/*
 * 默认关闭。
 *
 * 这个 hook 把**全局**的 get_fs_type("overlay") 都改成返回模块自己那份
 * overlayfs。内核本来就有 CONFIG_OVERLAY_FS 时，这不是必要功能，代价却很大：
 * 它和其它在 VFS 层动手脚的模块会抢同一块状态（典型例子是 NoMount，它劫持
 * s_d_op / d_op / d_revalidate）。两者叠加后会出现 d_op 与 d_fsdata 不配对的
 * dentry，表现为一次普通 openat 在内核 ovl_dentry_revalidate_common 里
 * NULL 解引用（fault at 0x10）。
 *
 * 只有在运行内核确实没有 overlayfs 时才需要打开：
 *
 *     insmod lkm4ctr.ko overlay_override=Y
 */
static bool vns_ovl_override_enabled;
module_param_named(overlay_override, vns_ovl_override_enabled, bool, 0644);
MODULE_PARM_DESC(overlay_override,
	"Take over get_fs_type(\"overlay\") with the vendored overlayfs (default: N). "
	"Enable only when the running kernel has no overlayfs of its own.");

static bool vns_ovl_ready;

/*
 * Defined in vendor_kernel_ovl_vfs_compat.c: true if any compat VFS symbol
 * failed to resolve. The macro-form pointers (*vns_ovl_vfsc_notify_change)(...) 
 * etc. are a NULL call when unresolved, so the takeover must be refused.
 */
bool vns_ovl_vfs_compat_resolve_failed(void);

static struct file_system_type *(*real_get_fs_type)(const char *name);

static struct file_system_type *vendor_kernel_hook_get_fs_type(const char *name)
{
	if (!strcmp(name, "overlay")) {
		if (!try_module_get(vns_ovl_fs_type.owner))
			return NULL;
		return &vns_ovl_fs_type;
	}
	return real_get_fs_type(name);
}

static const char * const vendor_kernel_get_fs_type_names[] = {
	"get_fs_type",
	NULL,
};

static struct shadow_hook vendor_kernel_get_fs_type_hook =
	SHADOW_HOOK(vendor_kernel_get_fs_type_names, vendor_kernel_hook_get_fs_type,
		    &real_get_fs_type);

struct shadow_hook *vendor_kernel_overlay_hooks[] = {
	&vendor_kernel_get_fs_type_hook,
	NULL,
};

int vns_overlay_init(void)
{
	int err;

	if (!vns_ovl_override_enabled) {
		LKM4CTR_INFO("vendor_kernel",
			     "vendored overlayfs override disabled (overlay_override=N); "
			     "get_fs_type(\"overlay\") resolves to the running kernel's own overlayfs");
		return 0;
	}

	/*
	 * [C1] 若上一轮 compat 符号解析有任何失败，接管 overlay 是危险的：
	 * 宏形式 (*vns_ovl_vfsc_notify_change)(...) 会是对 NULL 的调用（内核
	 * 直接 oops），同名转发函数会静默空操作把 VFS 权限/属性判定全废掉。
	 * 这时宁可继续用运行内核自带的 overlayfs，也不装一个坏掉的。解析本身
	 * 仍然非致命（lite 版靠这个不中断加载），只有"接管"这个动作要拒绝。
	 */
	if (vns_ovl_vfs_compat_resolve_failed()) {
		LKM4CTR_INFO("vendor_kernel",
			     "overlayfs takeover refused: VFS compat symbols did not all resolve; "
			     "get_fs_type(\"overlay\") stays on the running kernel's overlayfs");
		return 0;
	}

	err = vns_ovl_init();
	if (err) {
		LKM4CTR_ERR("vendor_kernel", "failed to init vendored overlayfs (%d)", err);
		return err;
	}
	vns_ovl_ready = true;

	err = shadow_hook_install_all(vendor_kernel_overlay_hooks, "vendor_kernel_overlay");
	if (err < 0) {
		LKM4CTR_ERR("vendor_kernel", "failed to install get_fs_type() overlay override hook (%d)", err);
		vns_ovl_exit();
		vns_ovl_ready = false;
		return err;
	}
	LKM4CTR_INFO("vendor_kernel", "vendored overlayfs now handles every get_fs_type(\"overlay\") lookup");
	return 0;
}

void vns_overlay_exit(void)
{
	if (!vns_ovl_ready)
		return;

	shadow_hook_remove_all(vendor_kernel_overlay_hooks);
	vns_ovl_exit();
	vns_ovl_ready = false;
	LKM4CTR_INFO("vendor_kernel", "vendored overlayfs override removed");
}

size_t vns_overlay_diag_snprintf(char *buf, size_t buflen)
{
	if (!vns_ovl_ready)
		return scnprintf(buf, buflen,
				 "overlay_override: off (running kernel's overlayfs in use)\n");
	return scnprintf(buf, buflen, "overlay_override: on, overlay_mounts: %d\n",
			 atomic_read(&vns_ovl_mount_count));
}

#else /* not in any vendored overlayfs era */

int vns_overlay_init(void)
{
	LKM4CTR_INFO("vendor_kernel",
		     "vendored overlayfs is not supported on this kernel version; running kernel's own overlay implementation is used for \"mount -t overlay ...\"");
	return 0;
}

void vns_overlay_exit(void)
{
}

size_t vns_overlay_diag_snprintf(char *buf, size_t buflen)
{
	return scnprintf(buf, buflen, "overlay_mounts: unsupported\n");
}

#endif /* LINUX_VERSION_CODE in any vendored overlayfs era */
