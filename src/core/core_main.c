// SPDX-License-Identifier: GPL-2.0-only
/*
 * droidspaces_core - 仓库自有容器组件合并成的单个模块
 *
 * 一次装载、一份 hk 引擎、一个 vermagic。各功能走组件表（component.c）：
 *
 *   - 每个组件独立 init，失败只降级，其余照常工作；
 *   - 卸载时逆序回收；
 *   - component_blacklist=pids,cpu 可在装载时跳过指定组件。
 *
 * hk 引擎由本文件在组件启动前统一初始化一次；各组件自己的 hk_init 拿到
 * -EALREADY 视为成功。卸载时等所有组件回收完再统一 teardown。
 */
#include <linux/init.h>
#include <linux/module.h>

#include "common.h"
#include "component.h"

int droid_lkm4ctr_component_init(void);
void droid_lkm4ctr_component_exit(void);
int droid_devtmpfs_component_init(void);
void droid_devtmpfs_component_exit(void);
int droid_ip6nat_component_init(void);
void droid_ip6nat_component_exit(void);
int droid_macvlan_component_init(void);
void droid_macvlan_component_exit(void);
int droid_pids_component_init(void);
void droid_pids_component_exit(void);
int droid_cpu_component_init(void);
void droid_cpu_component_exit(void);
int droid_uart_guard_component_init(void);
void droid_uart_guard_component_exit(void);

static const struct droid_component droid_core_components[] = {
	{ "lkm4ctr",    droid_lkm4ctr_component_init,    droid_lkm4ctr_component_exit    },
	{ "pids",       droid_pids_component_init,       droid_pids_component_exit       },
	{ "cpu",        droid_cpu_component_init,        droid_cpu_component_exit        },
	{ "uart_guard", droid_uart_guard_component_init, droid_uart_guard_component_exit },
	{ "devtmpfs",   droid_devtmpfs_component_init,   droid_devtmpfs_component_exit   },
	{ "ip6nat",     droid_ip6nat_component_init,     droid_ip6nat_component_exit     },
	{ "macvlan",    droid_macvlan_component_init,    droid_macvlan_component_exit    },
};

static int __init droid_core_init(void)
{
	ctl_hk_init();
	return droid_component_start(droid_core_components,
				     ARRAY_SIZE(droid_core_components));
}

static void __exit droid_core_exit(void)
{
	droid_component_stop(droid_core_components,
			     ARRAY_SIZE(droid_core_components));
	ctl_hk_exit();
}

module_init(droid_core_init);
module_exit(droid_core_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Droidspaces core components: lkm4ctr, pids, cpu, uart_guard, devtmpfs, ip6nat, macvlan");
MODULE_AUTHOR("misaka5202");
