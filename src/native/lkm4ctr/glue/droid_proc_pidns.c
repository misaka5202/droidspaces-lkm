// SPDX-License-Identifier: GPL-2.0
/*
 * droid_proc_pidns.c - inject the NSpid-family lines into /proc/<pid>/status
 * on kernels built without CONFIG_PID_NS.
 *
 * Droidspaces reads NSpid from /proc/<pid>/status to learn the pid namespace
 * hierarchy of a task. The kernel compiles that block out when CONFIG_PID_NS
 * is disabled, so on such kernels the line is missing and namespace identity
 * falls back to comparing /proc/<pid>/ns/pid inode numbers.
 *
 * proc_pid_status is a global symbol and is referenced from the proc_ops
 * table, so it cannot be inlined away. The hook calls the real function and
 * appends the four lines in the kernel's own format. Gated on
 * !vns_pidns_runtime_supported so kernels with native PID namespaces (which
 * already print the lines) are left untouched.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/pid.h>
#include <linux/pid_namespace.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/version.h>

#include "../vendor/vendor_kernel.h"
#include "shadow_hook.h"
#include "lkm4ctr_log.h"

typedef int (*vns_proc_pid_status_fn_t)(struct seq_file *m,
					struct pid_namespace *ns,
					struct pid *pid,
					struct task_struct *task);

static vns_proc_pid_status_fn_t vns_proc_pid_status_real;

static int __nocfi vendor_kernel_hook_proc_pid_status(struct seq_file *m,
						      struct pid_namespace *ns,
						      struct pid *pid,
						      struct task_struct *task)
{
	int ret, g;

	ret = vns_proc_pid_status_real(m, ns, pid, task);
	if (ret || READ_ONCE(vns_pidns_runtime_supported))
		return ret;
	if (!ns || !pid || ns->level > pid->level)
		return ret;

	seq_puts(m, "NStgid:");
	for (g = ns->level; g <= pid->level; g++)
		seq_printf(m, "\t%d", task_tgid_nr_ns(task, pid->numbers[g].ns));
	seq_puts(m, "\nNSpid:");
	for (g = ns->level; g <= pid->level; g++)
		seq_printf(m, "\t%d", task_pid_nr_ns(task, pid->numbers[g].ns));
	seq_puts(m, "\nNSpgid:");
	for (g = ns->level; g <= pid->level; g++)
		seq_printf(m, "\t%d", task_pgrp_nr_ns(task, pid->numbers[g].ns));
	seq_puts(m, "\nNSsid:");
	for (g = ns->level; g <= pid->level; g++)
		seq_printf(m, "\t%d", task_session_nr_ns(task, pid->numbers[g].ns));
	seq_putc(m, '\n');
	return ret;
}

static const char * const vendor_kernel_proc_pid_status_names[] = {
	"proc_pid_status",
	NULL,
};

static struct shadow_hook vendor_kernel_proc_pid_status_hook =
	SHADOW_HOOK(vendor_kernel_proc_pid_status_names,
		    vendor_kernel_hook_proc_pid_status,
		    &vns_proc_pid_status_real);

int vns_proc_pidns_init(void)
{
	int err;

	if (READ_ONCE(vns_pidns_runtime_supported))
		return 0;
	err = shadow_hook_install(&vendor_kernel_proc_pid_status_hook);
	if (err) {
		LKM4CTR_WARN("vendor_kernel",
			     "NSpid injection unavailable: proc_pid_status hook failed (%d)",
			     err);
		return err;
	}
	LKM4CTR_INFO("vendor_kernel", "NSpid injection active");
	return 0;
}

void vns_proc_pidns_exit(void)
{
	shadow_hook_remove(&vendor_kernel_proc_pid_status_hook);
}
