// Public Domain since creation (AI-generated; no copyright subsists; not CC0).
#include <linux/kernel.h>
#include <linux/module.h>

#include "lkm4ctr_diagfs.h"
#include "lkm4ctr_log.h"
#include "shadow_hook.h"

int vns_trim_symbols_init(void);
int vns_ovl_vfs_compat_resolve(void);
int vendor_kernel_init(void);
int vendor_kernel_module_exit(void);
void vns_user_ns_exit(void);
int lkm4ctr_hotreload_init(void);
void lkm4ctr_hotreload_exit(void);

#define LKM4CTR_VERSION "4.0.5"
#define LKM4CTR_TAG	"lkm4ctr"

/*
 * vendor_kernel now auto-loads at insmod time alongside shadow_hijack's
 * shared hook-engine bookkeeping. lkm4ctr_diagfs_init() still only registers
 * the "lkm4ctr" filesystem type, so diagfs remains the runtime control path
 * for manual unload/reload of vendor_kernel via ./mnt/control ("echo load")
 * or the equivalent global alias.
 * See lkm4ctr_diagfs.c for the full control surface.
 */
#ifdef DROID_COMPONENT_BUILD
int droid_lkm4ctr_component_init(void)
#else
static int __init lkm4ctr_init(void)
#endif
{
	int ret;

	ret = shadow_hijack_init();
	if (ret) {
		LKM4CTR_ERR(LKM4CTR_TAG,
			    "[DEBUG-KMI-EXIT] shadow_hijack_init failed: %d",
			    ret);
		return ret;
	}

	/*
	 * 同名的 file_remove_privs / kill_pid 是转发定义，必须在
	 * shadow_hijack_init() 之后解析 —— 那一步才建立起 kallsyms 查询机制。
	 * 解析失败不阻断加载：这两个符号都有降级路径。
	 */
	vns_trim_symbols_init();

	/*
	 * 解析 VFS 兼容清单里的符号。
	 *
	 * 这一步原本只在 overlayfs 初始化时做（vendor/fs/overlayfs/super.c），
	 * 但那发生在 vendor_kernel_init() 之后。而 vendor_kernel_init() 里的
	 * mqueue 初始化要经过 mqueue_fill_super()，那条路径会调用
	 * inc_nlink/ihold/d_instantiate/current_umask 等 —— 如果这时指针还是
	 * NULL，同名转发函数就是空操作，inode 建不出来，
	 * mq_init_ns 最终返回 -ENOMEM（实测 Qualcomm SM7675 / 6.1.138：
	 * "failed to init default ipc namespace (-12)"）。
	 *
	 * 所以提前到这里。解析失败不阻断加载：overlayfs 会自己再调一次并
	 * 按需降级，其它子系统各有兜底。
	 */
	/* 返回 0 表示「尽力解析完成」；失败数已在函数内部记入日志。 */
	vns_ovl_vfs_compat_resolve();

	ret = vendor_kernel_init();
	if (ret) {
		LKM4CTR_ERR(LKM4CTR_TAG,
			    "[DEBUG-KMI-EXIT] vendor_kernel_init failed: %d",
			    ret);
		shadow_hijack_exit();
		vns_user_ns_exit();
		return ret;
	}

	ret = lkm4ctr_diagfs_init();
	if (ret) {
		LKM4CTR_WARN(LKM4CTR_TAG,
			     "diagfs registration failed: %d (mount -t lkm4ctr, including control/status and load/unload control, will be unavailable)",
			     ret);
	}

	lkm4ctr_hotreload_init();

	LKM4CTR_INFO(LKM4CTR_TAG,
		     "loaded unified module (vendor_kernel auto-started; mount -t lkm4ctr diag <mountpoint> to inspect it)");
	return 0;
}

/*
 * Module exit repeats idempotent teardown for state still active after
 * diagfs/hotreload shutdown. Active module-owned objects must prevent this
 * callback from being reached through their real module references; the
 * teardown return is diagnostic only because module_exit cannot veto rmmod.
 */
#ifdef DROID_COMPONENT_BUILD
void droid_lkm4ctr_component_exit(void)
#else
static void __exit lkm4ctr_exit(void)
#endif
{
	int ret;

	lkm4ctr_diagfs_exit();
	lkm4ctr_hotreload_exit();
	ret = vendor_kernel_module_exit();
	if (ret)
		LKM4CTR_ERR(LKM4CTR_TAG,
			    "vendor_kernel teardown returned %d during module exit; active-object module pins should have prevented this state",
			    ret);
	vns_user_ns_exit();
	shadow_hijack_exit();
	LKM4CTR_INFO(LKM4CTR_TAG, "unloaded unified module");
}

#ifndef DROID_COMPONENT_BUILD
module_init(lkm4ctr_init);
module_exit(lkm4ctr_exit);

MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("GKI_KernelSU_SUSFS contributors");
/*
 * lkm4ctr statically links vendored kernel-common code (see
 * ../README.md): fs/overlayfs (Miklos Szeredi <miklos@szeredi.hu>,
 * credited again by its own MODULE_AUTHOR() in each
 * ../fs/overlayfs variant's super.c) plus ipc/ and kernel
 * namespace files
 * (originally by Krishna Balasubramanian, Manfred Spraul, Krzysztof
 * Benedyczak, Jakub Jelinek, David S. Miller, Eric Schenk, Bruno Haible,
 * Arun Sharma, and the wider upstream Linux kernel community -- see each
 * vendored file's own header comment for the exact original copyright).
 * This MODULE_AUTHOR() credits those vendored subsystems as a whole; it is
 * additive to (not a replacement for) the per-file copyright headers and
 * fs/overlayfs's own MODULE_AUTHOR().
 */
MODULE_AUTHOR("Linux kernel contributors (vendored ipc/, kernel/*_namespace.c, kernel/nsproxy.c, fs/overlayfs; see AGENTS.md and ../README.md)");
MODULE_AUTHOR("cyanmint <cyanmint@cyanmint.net>");
MODULE_AUTHOR("GitHub Copilot <https://github.com/copilot>");
MODULE_DESCRIPTION("Unified lkm4ctr module: shared hook engine plus vendored namespace/IPC/mqueue/overlayfs compatibility. For providinig missing features to runnung containers on Android kernels");
MODULE_VERSION(LKM4CTR_VERSION);
#endif /* !DROID_COMPONENT_BUILD */

