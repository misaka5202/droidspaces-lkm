// SPDX-License-Identifier: GPL-2.0-only
/*
 * component - 一个模块里的多个可选组件
 *
 * 见 component.h 的说明。这里是启动/回收与 component_blacklist 参数。
 */
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/string.h>
#include <linux/stringify.h>

#include "component.h"

static char *component_blacklist;
module_param(component_blacklist, charp, 0444);
MODULE_PARM_DESC(component_blacklist,
		 "Comma-separated components to skip at load time, e.g. \"pids,cpu\"");

/* 已启动的组件按启动顺序记，卸载时倒着回收。 */
#define DROID_COMPONENT_MAX 16
static const struct droid_component *droid_started[DROID_COMPONENT_MAX];
static int droid_n_started;

bool droid_component_blacklisted(const char *name)
{
	const char *p = component_blacklist;
	size_t len = strlen(name);

	while (p && *p) {
		const char *end = strchrnul(p, ',');

		if ((size_t)(end - p) == len && !strncmp(p, name, len))
			return true;
		p = *end ? end + 1 : end;
	}
	return false;
}

int droid_component_start(const struct droid_component *list, int n)
{
	int i, ret, ok = 0;

	for (i = 0; i < n; i++) {
		if (droid_component_blacklisted(list[i].name)) {
			pr_info("droid: component %s blacklisted, skipped\n",
				list[i].name);
			continue;
		}
		ret = list[i].init ? list[i].init() : 0;
		if (ret) {
			pr_warn("droid: component %s failed: %d, degraded\n",
				list[i].name, ret);
			continue;
		}
		if (droid_n_started < DROID_COMPONENT_MAX)
			droid_started[droid_n_started++] = &list[i];
		ok++;
	}
	pr_info("droid: %d/%d components up\n", ok, n);
	return ok ? 0 : -ENODEV;
}

void droid_component_stop(const struct droid_component *list, int n)
{
	(void)list;
	(void)n;
	while (droid_n_started > 0) {
		const struct droid_component *c = droid_started[--droid_n_started];

		if (c->exit)
			c->exit();
	}
}
