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

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/string.h>

#include "hk_kprobe.h"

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

static int __init probe_coverage_init(void)
{
	char *buf, *p, *tok;
	int total = 0, usable = 0, blacklisted = 0, inline_only = 0;

	buf = kstrdup(targets ? targets : "", GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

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
	kfree(buf);
	pr_info("KPROBE summary total=%d usable=%d blacklisted=%d inline=%d\n",
		total, usable, blacklisted, inline_only);
	return 0;
}

static void __exit probe_coverage_exit(void)
{
}

module_init(probe_coverage_init);
module_exit(probe_coverage_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("kprobe coverage report for the droidspaces hook targets (CI only)");
