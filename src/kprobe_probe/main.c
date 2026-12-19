// SPDX-License-Identifier: GPL-2.0-only
/*
 * Probe coverage: for every target the hook layer may attach to, ask the
 * kernel's kprobe address gates what they think of it and print one line per
 * target. CI-only - this module is never packaged; the QEMU smoke workflow
 * builds it, loads it in the initramfs and turns the console output into
 * kprobe-coverage.txt.
 *
 * The answer is one of:
 *   OK          no address gate matched, a kprobe route is available
 *   BLACKLISTED kprobe table blacklist / __kprobes / noinstr
 *   PATCHSITE   a recorded ftrace call site (the inline route owns it)
 *   UNSUPPORTED not kernel text, or a CFI preamble symbol
 *   UNRESOLVED  the resolver did not find the symbol
 */

#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "hk.h"
#include "hk_cfi.h"
#include "hk_kprobe.h"

static int probe_hk_init(void)
{
	/*
	 * No resolver: the hk layer falls back to hk_kprobe_lookup(), which asks
	 * the kernel's own table walker through a throw-away kprobe. This probe is
	 * the first module that runs without KallRecon at all.
	 */
	static const struct hk_cfg cfg = {
		.resolve = NULL,
		.write = NULL,
	};
	int ret = hk_init(&cfg);

	return ret == -EALREADY ? 0 : ret;
}

/*
 * The target list is generated at build time (CI writes targets.h) instead of
 * coming in as a module parameter: the list is far longer than a file name
 * component and than the kernel's parameter buffer, and a compile-time string
 * has no such limit.
 */
#if __has_include("targets.h")
#include "targets.h"
#endif
#ifndef KPROBE_TARGETS
#define KPROBE_TARGETS ""
#endif

static char *targets = KPROBE_TARGETS;
module_param(targets, charp, 0444);
MODULE_PARM_DESC(targets, "comma-separated symbol names to judge");

static const char *state_name(enum hk_kprobe_state s)
{
	switch (s) {
	case HK_KPROBE_UNRESOLVED:
		return "UNRESOLVED";
	case HK_KPROBE_UNSUPPORTED:
		return "UNSUPPORTED";
	case HK_KPROBE_BLACKLISTED:
		return "BLACKLISTED";
	case HK_KPROBE_PATCHSITE:
		return "PATCHSITE";
	case HK_KPROBE_OK:
		return "OK";
	}
	return "?";
}

/*
 * PoC: redirect ksys_unshare into a replacement that sleeps.
 *
 * A kprobe pre handler runs with preemption disabled, so it may not sleep
 * itself. Redirecting the pc hands the call to another function that runs on
 * the target's caller stack after the breakpoint exception returns; whether
 * that replacement may sleep is the question this measures, on one thread of
 * our own.
 */
static struct hk_kprobe poc_hook;
static struct task_struct *poc_task;
static struct completion poc_done;
static int poc_redirects;
static unsigned long poc_addr;
static long poc_sleep_ms = 10;
module_param(poc_sleep_ms, long, 0444);
MODULE_PARM_DESC(poc_sleep_ms, "how long the redirected replacement sleeps");

/* Reached by a return from the breakpoint exception, so no CFI check. */
static __nocfi long poc_replacement(long flags)
{
	msleep(poc_sleep_ms);
	return 0;
}

static int poc_pre_handler(struct kprobe *p, struct pt_regs *regs)
{
	if (current != poc_task)
		return 0;
	poc_redirects++;
	hk_regs_redirect(regs, (unsigned long)poc_replacement);
	return 1;
}

static int poc_thread(void *arg)
{
	long (*fn)(long) = (long (*)(long))arg;

	/* give the creating thread time to assign poc_task */
	msleep(20);
	fn(0);
	complete(&poc_done);
	return 0;
}

static void poc_run(void)
{
	int ret;

	ret = hk_kprobe_install(&poc_hook, "ksys_unshare", poc_pre_handler);
	if (ret) {
		pr_info("KPROBE-POC install ksys_unshare failed ret=%d\n", ret);
		return;
	}
	poc_addr = (unsigned long)poc_hook.kp.addr;
	/* the replacement is reached by a branch, so CFI checks its entry */
	pr_info("KPROBE-POC cfi_bypass=%d\n", hk_cfi_bypass());
	init_completion(&poc_done);
	poc_task = kthread_run(poc_thread, (void *)poc_addr, "kpoc");
	if (IS_ERR(poc_task)) {
		pr_info("KPROBE-POC kthread_run failed\n");
		poc_task = NULL;
	} else {
		if (!wait_for_completion_timeout(&poc_done, msecs_to_jiffies(3000)))
			pr_info("KPROBE-POC thread did not finish\n");
		pr_info("KPROBE-POC ksys_unshare=%lx redirects=%d sleep_ms=%ld\n",
			poc_addr, poc_redirects, poc_sleep_ms);
		poc_task = NULL;
	}
	hk_kprobe_remove(&poc_hook);
}

static int __init probe_coverage_init(void)
{
	/* 静态缓冲：5.10 的 DDK 头里看不到 kfree，这里也不需要堆分配。
	 * A static buffer: the 5.10 DDK headers do not expose kfree and
	 * nothing here needs the heap. */
	static char buf[4096];
	char *p, *tok;
	int total = 0, usable = 0, blacklisted = 0, inline_only = 0;
	int init_ret = probe_hk_init();

	pr_info("KPROBE hk_init=%d\n", init_ret);
	strscpy(buf, targets ? targets : "", sizeof(buf));

	for (p = buf; (tok = strsep(&p, ",")); ) {
		struct hk_kprobe_report rep;
		int ret;

		if (!*tok)
			continue;
		memset(&rep, 0, sizeof(rep));
		ret = hk_kprobe_check(tok, &rep);
		if (ret) {
			pr_info("KPROBE %s state=ERROR ret=%d\n", tok, ret);
			continue;
		}
		total++;
		switch (rep.state) {
		case HK_KPROBE_OK:
			usable++;
			break;
		case HK_KPROBE_BLACKLISTED:
			blacklisted++;
			break;
		default:
			inline_only++;
			break;
		}
		pr_info("KPROBE %s state=%s reason=%s addr=%lx\n", tok,
			state_name(rep.state), rep.reason ? rep.reason : "-", rep.addr);
	}
	pr_info("KPROBE summary total=%d usable=%d blacklisted=%d inline=%d\n",
		total, usable, blacklisted, inline_only);

	/*
	 * Data symbols: the stub-following resolver must not be used for them,
	 * hk_resolve_data asks the kprobe lookup directly.
	 */
	pr_info("KPROBE-DATA init_task=%lx cgroup_subsys=%lx\n",
		hk_resolve_data("init_task"),
		hk_resolve_data("cgroup_subsys"));
	/*
	 * The install-time table (sym_addrs=) must win over every probe-based
	 * path: the name below exists nowhere in the kernel, so a non-zero
	 * answer can only have come from the parameter.
	 */
	pr_info("KPROBE-EARLY hk_fixture_symbol=%lx\n",
		hk_resolve_data("hk_fixture_symbol"));
	/*
	 * Decode fallback: find g_cfg from the instructions of hk_resolve
	 * itself. The expected address comes back with the answer, so a
	 * mismatch names both values.
	 */
	{
		unsigned long expect = 0;
		unsigned long got = hk_resolve_scan_selftest(&expect);

		pr_info("KPROBE-SCAN selftest=%lx expect=%lx %s\n", got, expect,
			got && got == expect ? "OK" : "MISMATCH");
	}

	poc_run();
	return 0;
}

static void __exit probe_coverage_exit(void)
{
}

module_init(probe_coverage_init);
module_exit(probe_coverage_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("kprobe coverage report for the droidspaces hook targets (CI only)");
