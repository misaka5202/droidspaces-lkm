// SPDX-License-Identifier: GPL-2.0
/*
 * droid_lkm_pids / droid_lkm_cpu 的公共基础设施实现。
 * 见 common.h 里的说明。
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/cgroup.h>
#include <linux/kernfs.h>
#include <linux/uaccess.h>
#include "hk.h"
#include <linux/errno.h>
#include <asm/rwonce.h>

#include "common.h"

/*
 * KallRecon 的解析入口。
 *
 * 注意类型：kallrecon_klp 是一个**函数指针变量**（kallrecon/core.h 里
 * `extern unsigned long (*kallrecon_klp)(const char *name);`），
 * 不是函数。
 *
 * 这里一开始写成了 `extern unsigned long kallrecon_klp(const char *)`
 * ——符号名相同所以链接得过，但运行时实际是跳到「存放指针的那个数据
 * 变量的地址」去执行，等于执行随机指令，写坏内核内存，然后在完全无关
 * 的路径上崩（实测崩在 _regulator_disable+0x68）。
 *
 * 而且它在 kr 初始化完成前是 NULL，必须判空。
 */
extern unsigned long (*kallrecon_klp_fn)(const char *name);
/* __nocfi wrapper around the resolved kallsyms_lookup_name, see kallrecon/core.h */
unsigned long kallrecon_klp_call(const char *name);

bool __nocfi ctl_read_ptr(unsigned long addr, unsigned long *out)
{
	if (!addr || !out)
		return false;
	return copy_from_kernel_nofault(out, (void *)addr, sizeof(*out)) == 0;
}

bool ctl_is_kptr(unsigned long v)
{
	if (!v)
		return false;
	/* arm64 内核虚拟地址最高 16 位全 1 */
	return (v & 0xffff000000000000UL) == 0xffff000000000000UL;
}

/* ------------------------------------------------ 可选 kprobe ---
 *
 * 见 common.h 的说明。四个函数指针都是运行时解析的，解析不到就是 NULL，
 * 包装返回 -ENOSYS / 直接返回，调用方按 best-effort 跳过。
 */
static int (*ctl_reg_kprobe)(struct kprobe *p);
static void (*ctl_unreg_kprobe)(struct kprobe *p);
static int (*ctl_reg_kretprobe)(struct kretprobe *rp);
static void (*ctl_unreg_kretprobe)(struct kretprobe *rp);
static bool ctl_probe_tried;

static void ctl_probe_resolve(void)
{
	unsigned long a;

	if (ctl_probe_tried)
		return;
	ctl_probe_tried = true;
	if (!kallrecon_klp_fn) {
		/* kr 还没就绪（find_kallsyms_base 未调用或失败）。留 NULL，
		 * 调用方拿到 -ENOSYS 后跳过探针。 */
		return;
	}

	/*
	 * 函数地址走 hk_resolve：它自带三条解析路径（消费者回调 →
	 * kallsyms 遍历 → 一次性 kprobe）。数据锚点走 hk_resolve_data，
	 * 它不跟跳板（见 ctl_anchors_resolve）。
	 *
	 * Function addresses go through hk_resolve (three resolution paths);
	 * data anchors go through hk_resolve_data, which does not follow
	 * stubs (see ctl_anchors_resolve).
	 */
	a = hk_resolve("register_kprobe");
	if (a && ctl_is_kptr(a))
		ctl_reg_kprobe = (void *)a;
	a = hk_resolve("unregister_kprobe");
	if (a && ctl_is_kptr(a))
		ctl_unreg_kprobe = (void *)a;
	a = hk_resolve("register_kretprobe");
	if (a && ctl_is_kptr(a))
		ctl_reg_kretprobe = (void *)a;
	a = hk_resolve("unregister_kretprobe");
	if (a && ctl_is_kptr(a))
		ctl_unreg_kretprobe = (void *)a;
}

int __nocfi ctl_probe_register(struct kprobe *p)
{
	ctl_probe_resolve();
	if (!ctl_reg_kprobe)
		return -ENOSYS;
	return ctl_reg_kprobe(p);
}

void __nocfi ctl_probe_unregister(struct kprobe *p)
{
	if (ctl_unreg_kprobe)
		ctl_unreg_kprobe(p);
}

int __nocfi ctl_kretprobe_register(struct kretprobe *rp)
{
	ctl_probe_resolve();
	if (!ctl_reg_kretprobe)
		return -ENOSYS;
	return ctl_reg_kretprobe(rp);
}

void __nocfi ctl_kretprobe_unregister(struct kretprobe *rp)
{
	if (ctl_unreg_kretprobe)
		ctl_unreg_kretprobe(rp);
}

int __nocfi ctl_anchors_resolve(struct ctl_anchors *a)
{
	if (!a)
		return -EINVAL;

	/*
	 * 数据地址不能跟着跳板解析，所以走 hk_resolve_data。
	 * Data addresses must not follow stubs, hence hk_resolve_data.
	 */
	a->subsys = hk_resolve_data("cgroup_subsys");
	a->init_css = hk_resolve_data("init_css_set");
	a->dfl_root = hk_resolve_data("cgrp_dfl_root");
	a->init_task = hk_resolve_data("init_task");

	if (!a->subsys || !a->init_css || !a->dfl_root || !a->init_task)
		return -EOPNOTSUPP;
	return 0;
}

int __nocfi ctl_subsys_count(unsigned long subsys)
{
	unsigned long v;
	int i, n = 0;

	if (!subsys)
		return -1;

	/*
	 * cgroup_subsys[] 末尾是空的，但有些内核会留 padding 或者空隙，
	 * 所以除了读得到，还要判它像个内核指针 —— 否则会把垃圾算成控制器。
	 */
	for (i = 0; i < 64; i++) {
		if (!ctl_read_ptr(subsys + (unsigned long)i * 8, &v))
			break;
		if (!ctl_is_kptr(v))
			break;
		n++;
	}
	return n > 0 ? n : -1;
}

int __nocfi ctl_layout_probe(struct ctl_layout *out, const char *warn_tag)
{
	struct ctl_anchors a;
	unsigned long expect_root, v, off;
	int controllers, ret;

	if (!out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	out->built_against = (int)CGROUP_SUBSYS_COUNT;

	ret = ctl_anchors_resolve(&a);
	if (ret) {
		pr_warn("[%s] layout anchors missing (subsys=%d init_css=%d "
			"dfl_root=%d init_task=%d)\n",
			warn_tag ? warn_tag : "cgrouplimits",
			!!a.subsys, !!a.init_css, !!a.dfl_root, !!a.init_task);
		return ret;
	}

	controllers = ctl_subsys_count(a.subsys);
	if (controllers < 0) {
		pr_warn("[%s] cannot count cgroup_subsys[]\n",
			warn_tag ? warn_tag : "cgrouplimits");
		return -EOPNOTSUPP;
	}

	out->controllers = controllers;
	out->delta_bytes = (long)(controllers - out->built_against) * 8;
	out->css_dfl_cgrp_off = offsetof(struct css_set, dfl_cgrp) +
				(unsigned long)out->delta_bytes;
	out->task_cgroups_off = offsetof(struct task_struct, cgroups);
	out->kn_priv_off = offsetof(struct kernfs_node, priv);

	/* 校验 1：init_css_set.dfl_cgrp 必须等于 &cgrp_dfl_root.cgrp */
	expect_root = a.dfl_root + offsetof(struct cgroup_root, cgrp);
	off = out->css_dfl_cgrp_off;
	if (!ctl_read_ptr(a.init_css + off, &v) || v != expect_root) {
		pr_warn("[%s] css_set.dfl_cgrp unverified: controllers=%d "
			"off=%lu got=0x%lx want=0x%lx\n",
			warn_tag ? warn_tag : "cgrouplimits",
			controllers, off, v, expect_root);
		return -EINVAL;
	}
	out->css_verified = true;

	/* 校验 2：init_task.cgroups 必须等于 &init_css_set */
	off = out->task_cgroups_off;
	if (!ctl_read_ptr(a.init_task + off, &v) || v != a.init_css) {
		pr_warn("[%s] task_struct.cgroups unverified: off=%lu "
			"got=0x%lx want=0x%lx\n",
			warn_tag ? warn_tag : "cgrouplimits",
			off, v, a.init_css);
		return -EINVAL;
	}
	out->task_verified = true;

	return 0;
}
