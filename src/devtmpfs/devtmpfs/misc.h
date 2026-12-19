/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * misc.h - 从 droid_lkm_misc 抽出 devtmpfs 时用的最小替代头。
 *
 * 原项目的 misc.h 依赖 core.h / misc_proc.h 等一整串头文件,
 * 而 devtmpfs.c 真正用到的只有四个日志宏和一个符号解析函数。
 * 这里只提供这些, 避免把整个 droid_lkm 依赖树拖进来。
 */
#ifndef DROID_LKM_MISC_H
#define DROID_LKM_MISC_H

#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/printk.h>
#include <linux/uaccess.h>

#include "hk.h"

#define DROID_LKM_MISC_TAG "devtmpfs_lkm"

#define droid_lkm_misc_info(fmt, ...) \
	pr_info("[" DROID_LKM_MISC_TAG "] " fmt, ##__VA_ARGS__)
#define droid_lkm_misc_warn(fmt, ...) \
	pr_warn("[" DROID_LKM_MISC_TAG "] " fmt, ##__VA_ARGS__)
#define droid_lkm_misc_err(fmt, ...) \
	pr_err("[" DROID_LKM_MISC_TAG "] " fmt, ##__VA_ARGS__)

extern bool droid_lkm_misc_verbose;
#define droid_lkm_misc_dbg(fmt, ...)                                          \
	do {                                                                  \
		if (droid_lkm_misc_verbose)                                   \
			pr_info("[" DROID_LKM_MISC_TAG "/dbg] " fmt,          \
				##__VA_ARGS__);                               \
	} while (0)

/*
 * 未导出的内核符号按名字解析。
 *
 * 走 hk 层而不是直接调 KallRecon：hk_resolve 先问消费者装的解析器，没有就
 * 遍历 kallsyms，再不行还对符号下一次一次性 kprobe。这让 devtmpfs 不再
 * 依赖 KallRecon 的 klp 指针。
 *
 * Resolved through the hk layer instead of KallRecon's klp pointer: hk asks the
 * consumer's resolver, then walks kallsyms, then falls back to a one-shot
 * kprobe on the symbol.
 */
static inline unsigned long __nocfi droid_lkm_misc_sym(const char *name)
{
	return hk_resolve(name);
}

/*
 * 读取内核地址: 原项目用 KallRecon 的 safe_read, 它本身只是一层
 * copy_from_kernel_nofault, 这里直接调用, devtmpfs 不再依赖 KallRecon。
 *
 * Fault-tolerant kernel read: KallRecon's safe_read was only a wrapper around
 * copy_from_kernel_nofault, so devtmpfs no longer needs KallRecon at all.
 */
static inline int droid_lkm_misc_read(void *dst, const void *src, size_t sz)
{
	return copy_from_kernel_nofault(dst, src, sz);
}

/*
 * droid_lkm_misc_report - 原项目用它把子功能状态上报到 procfs 供 App 读取。
 * 独立模块没有 procfs 上报面, 做成空实现即可:
 * 真正让 Droidspaces 认可硬件访问的是 /proc/filesystems 里出现 "devtmpfs",
 * 而那由 register_filesystem() 完成, 与这个上报无关。
 */
static inline void droid_lkm_misc_report(const char *feature, const char *state,
					 const char *detail)
{
	pr_info("[" DROID_LKM_MISC_TAG "] %s: %s%s%s\n", feature, state,
		detail ? " - " : "", detail ? detail : "");
}

#endif /* DROID_LKM_MISC_H */
