// SPDX-License-Identifier: GPL-2.0-only
/*
 * droid_lkm_cg - pids 与 cpu 控制器合并成一个模块
 *
 * 原来 droid_lkm_pids.ko 和 droid_lkm_cpu.ko 各自链一份 hk 引擎、各自
 * insmod。合并之后：一份 hk、一次装载、一个 vermagic 需要维护。代价是任
 * 一组件初始化失败都会影响整个模块的装载，所以入口走组件表：
 *
 *   - 每个组件独立 init，失败只降级（另一个照常工作）；
 *   - 卸载时逆序回收，cpu 先退，pids 最后调 hk_exit()；
 *   - component_blacklist=pids,cpu 可在装载时跳过指定组件。
 *
 * hk 引擎由本文件提前初始化：cpu 只用它做冷路径探针，若 pids 被黑名单跳
 * 过，hk 也必须已经可用。pids 的 init 再调一次会拿到 -EALREADY（视为成功）。
 */
#include <linux/init.h>
#include <linux/module.h>

#include "common.h"
#include "component.h"

int droid_pids_component_init(void);
void droid_pids_component_exit(void);
int droid_cpu_component_init(void);
void droid_cpu_component_exit(void);
int droid_uart_guard_component_init(void);
void droid_uart_guard_component_exit(void);

static const struct droid_component droid_cg_components[] = {
	{ "pids",       droid_pids_component_init,       droid_pids_component_exit       },
	{ "cpu",        droid_cpu_component_init,        droid_cpu_component_exit        },
	{ "uart_guard", droid_uart_guard_component_init, droid_uart_guard_component_exit },
};

static int __init droid_cg_init(void)
{
	ctl_hk_init();
	return droid_component_start(droid_cg_components,
				     ARRAY_SIZE(droid_cg_components));
}

static void __exit droid_cg_exit(void)
{
	droid_component_stop(droid_cg_components, ARRAY_SIZE(droid_cg_components));
}

module_init(droid_cg_init);
module_exit(droid_cg_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("merged pids + cpu cgroup controllers with per-component degradation");
MODULE_AUTHOR("misaka5202");
