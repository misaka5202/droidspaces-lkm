// SPDX-License-Identifier: GPL-2.0-only
/*
 * main.c - devtmpfs 组件的入口。
 *
 * devtmpfs.c 是从 droid_lkm_misc 抽出来的实现, 本身只提供
 * droid_lkm_misc_devtmpfs_init()/_release()/_exit(), 不包含
 * module_init()/module_exit()。独立构建时在这里补上入口；并进
 * droidspaces_core 时作为组件注册（DROID_COMPONENT_BUILD）。
 *
 * 关键: hk 层必须已经初始化。合并模块由 core_main.c 统一初始化一次，
 * 这里的 hk_init 会拿到 -EALREADY，视为成功；独立构建时仍由这里初始化。
 *
 * devtmpfs 依赖若干内核未导出的符号 (vfs_kern_mount / register_filesystem /
 * lookup_one_len ...), 全部通过 hk_resolve() 按名字解析。hk 层自己有三条路径:
 * 消费者装的解析器 → 遍历 kallsyms → 对符号下一次一次性 kprobe。
 * 漏掉 hk_init 时 inline hook 的文本改写路径没有初始化。
 *
 * 模块参数（沿用原 misc_main.c 的命名, 定义在 devtmpfs.c）:
 *   devtmpfs_probe = 0  正常模式: 注册文件系统 + 启动 kthread + 挂 device hook
 *                  = 1  只 mount/打印/unmount, 用于探测
 *                  = 2  只注册文件系统, 不启动线程和 hook（最安全）
 *   devtmpfs_hook  = 0/1  是否启用 device_add/device_del 内联 hook
 *
 * 对 Droidspaces 而言, 只需要 /proc/filesystems 里出现 "devtmpfs",
 * 那是 register_filesystem() 的直接结果。若担心 hook 在版本不匹配的
 * 内核上出问题, 可以 insmod devtmpfs_lkm.ko devtmpfs_probe=2
 */
#include <linux/errno.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>

#include "devtmpfs.h"
#include "hk.h"


#ifdef DROID_COMPONENT_BUILD
int droid_devtmpfs_component_init(void)
#else
static int __init devtmpfs_lkm_init(void)
#endif
{
	int ret;

	pr_info("[devtmpfs_lkm] init\n");

	/*
	 * 初始化 hk 层（不带解析器）：符号解析走它自己的三条路径
	 * （消费者回调 → kallsyms 遍历 → 一次性 kprobe），后面
	 * device_add/device_del 的 inline hook 也需要这一步。
	 * 合并模块里 core_main.c 已初始化过，-EALREADY 代表已经就绪。
	 *
	 * Initialise the hk layer with no resolver: it resolves through its own
	 * three paths, and the inline hooks below need the init as well.
	 */
	ret = hk_init(&(struct hk_cfg){ .resolve = NULL, .write = NULL });
	if (ret && ret != -EALREADY) {
		pr_err("[devtmpfs_lkm] hk init failed, refusing to continue\n");
		return -ENODATA;
	}
	pr_info("[devtmpfs_lkm] hk ready\n");

	ret = droid_lkm_misc_devtmpfs_init();
	if (ret) {
		pr_err("[devtmpfs_lkm] init failed: %d\n", ret);
		return ret;
	}

	pr_info("[devtmpfs_lkm] ready, check /proc/filesystems\n");
	return 0;
}

#ifdef DROID_COMPONENT_BUILD
void droid_devtmpfs_component_exit(void)
#else
static void __exit devtmpfs_lkm_exit(void)
#endif
{
	pr_info("[devtmpfs_lkm] exit\n");
	droid_lkm_misc_devtmpfs_release();
	droid_lkm_misc_devtmpfs_exit();
}

#ifndef DROID_COMPONENT_BUILD
module_init(devtmpfs_lkm_init);
module_exit(devtmpfs_lkm_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("devtmpfs for kernels built with CONFIG_DEVTMPFS=n");
MODULE_AUTHOR("dere3046 (original droid_lkm_misc), ported for 6.1");
#endif
