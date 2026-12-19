/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * component - 一个模块里的多个可选组件
 *
 * droidspaces_core 把所有容器相关组件放进一个 .ko，任何一处初始化失败
 * 都不该连带整个模块装不上。组件表把每个功能拆成 init/exit 一对：按顺序
 * 启动，失败只记一条日志并继续；卸载时按相反顺序回收已启动的部分。
 *
 * component_blacklist 参数（如 "pids,cpu" 或 "devtmpfs,ip6nat"）让用户或
 * service.sh 在装载时跳过指定组件，不必重新打包。
 */
#ifndef _DROID_COMPONENT_H
#define _DROID_COMPONENT_H

#include <linux/types.h>

struct droid_component {
	const char *name;
	int (*init)(void);
	void (*exit)(void);
};

/* 按顺序启动 list，跳过黑名单与失败项；至少一个成功返回 0，否则 -ENODEV。 */
int droid_component_start(const struct droid_component *list, int n);
/* 按启动顺序的逆序回收已启动的组件。 */
void droid_component_stop(const struct droid_component *list, int n);
/* name 是否在 component_blacklist 里（逗号分隔，精确匹配）。 */
bool droid_component_blacklisted(const char *name);

#endif /* _DROID_COMPONENT_H */
