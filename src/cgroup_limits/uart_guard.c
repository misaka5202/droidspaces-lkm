// SPDX-License-Identifier: GPL-2.0-only
/*
 * uart_guard - stop reads of a broken tty_port from crashing the kernel
 *
 * Problem
 * ----
 * The serial sysfs attributes (port / type / console etc.) all go through one path:
 *
 *   port_show()/type_show()            drivers/tty/serial/serial_core.c
 *     -> uart_get_info(dev_get_drvdata(dev), &tmp)
 *          -> mutex_lock(&port->mutex);      <-- no validity check at all
 *
 * uart_get_info() assumes drvdata is always a usable struct tty_port. Upstream so far
 * (mainline too) does not check this. When a tty's tty_port is in an incomplete
 * lifecycle state, reading its attributes is an invalid kernel memory access:
 *
 *   Measured (6.1.157 / MT6989, ttyS3 = Bluetooth UART 11004000.serial,
 *        consumed by platform:btmtk_uart.0):
 *     Unable to handle kernel NULL pointer dereference at 0x54
 *     __mutex_lock+0xd8 <- mutex_lock <- uart_get_info <- type_show
 *   reading the port attribute crashes too, ttyS0/S1/S2 are fine.
 *
 * Because **reading a sysfs file** triggers it, udev in a container (enumerating /sys/class/tty
 * and reading each attribute) hits it reliably: host kernel panic and reboot.
 *
 * Approach
 * ----
 * Put a kprobe on the entry of uart_get_info() with three checks; if any fails return
 * -ENODEV without entering the function body:
 *
 *   1. port is NULL
 *   2. port is not a valid kernel linear map address
 *   3. the owner field of port->mutex holds a "task pointer" that is not a kernel pointer
 *
 * Check 3 targets the observed shape: owner in the mutex memory holds only flag bits and no valid
 * task_struct pointer (e.g. owner == 8), so __mutex_lock reads it as a
 * task_struct* -> crash at 0x54. A properly initialised mutex has owner either 0
 * (unlocked) or a real kernel pointer.
 *
 * One hook point thus covers port_show / type_show / every other caller, and it
 * only fires when these attributes are read, very rarely.
 *
 * Note: this is a **safety net**, not a root cause fix. The cause is in the tty_port lifecycle
 * of the serial and Bluetooth drivers; this module only ensures reading it does not take the system down.
 *
 * Availability
 * ------
 * uart_get_info() is static; some kernels (seen on 5.15) inline it, the symbol
 * does not exist and register_kprobe returns -ENOENT. Do not give up entirely: still hook
 * console_show(), guarding at least the same crash path of the console attribute; the component
 * fails only if neither can be hooked.
 */

#include <linux/bits.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/tty.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

/* the low bits of mutex owner are flags (WAITERS/HANDOFF/PICKUP); masked, it is a task_struct* */
#define UART_GUARD_OWNER_FLAGS	0x7UL

static int uart_guard_skipped;
module_param_named(skipped, uart_guard_skipped, int, 0444);
MODULE_PARM_DESC(skipped, "how many uart_get_info() calls were refused (read-only)");
MODULE_PARM_DESC(debug, "unused");

static bool uart_guard_bad_port(struct tty_port *port)
{
	unsigned long owner = 0, task;
	unsigned long paddr = (unsigned long)port;

	/*
	 * Bit 55 is the architectural ARM64 TTBR1 selector across all kernel
	 * VA sizes (39/42/47/48/52-bit LVA); copy_from_kernel_nofault() below
	 * safely rejects unmapped TTBR1 addresses.
	 */
	if (!paddr || !(paddr & BIT_ULL(55)))
		return true;

	/*
	 * Safely read mutex.owner regardless of whether tty_port lives in
	 * linear kmalloc memory, vmalloc, or module static data.
	 */
	if (copy_from_kernel_nofault(&owner, &port->mutex.owner, sizeof(owner)))
		return true;

	task = owner & ~UART_GUARD_OWNER_FLAGS;
	if (task && !virt_addr_valid((void *)task))
		return true;

	return false;
}

static int uart_guard_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct tty_port *port = (struct tty_port *)regs->regs[0];

	if (!uart_guard_bad_port(port))
		return 0;

	/*
	 * Skip the probed function: set PC to the return address and x0 to the return value,
	 * equivalent to "uart_get_info() returns -ENODEV immediately".
	 * The prologue has not run yet, so returning directly is safe.
	 */
	pr_warn_ratelimited("[uart_guard] refused uart_get_info(port=%px): bad tty_port state\n",
			    port);
	WRITE_ONCE(uart_guard_skipped, uart_guard_skipped + 1);
	regs->pc = regs->regs[30];	/* LR = the caller's return address */
	regs->regs[0] = (unsigned long)(long)-ENODEV;
	return 1;
}

static struct kprobe uart_guard_kp = {
	.symbol_name	= "uart_get_info",
	.pre_handler	= uart_guard_pre,
};

/*
 * console_show() is the only attribute that **does not** go through uart_get_info: it does
 * mutex_lock(&port->mutex) itself, so hooking uart_get_info alone does not cover it.
 *
 *   console_show(dev):
 *       port = dev_get_drvdata(dev);      <- arg0 is a struct device *
 *       mutex_lock(&port->mutex);         <- same broken mutex, same crash
 *
 * Its first argument is a device, not a tty_port, so fetch drvdata and run the same checks.
 */
static int uart_guard_console_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct device *dev = (struct device *)regs->regs[0];
	struct tty_port *port = dev ? dev_get_drvdata(dev) : NULL;

	if (!uart_guard_bad_port(port))
		return 0;

	pr_warn_ratelimited("[uart_guard] refused console_show(dev=%px port=%px): bad tty_port state\n",
			    dev, port);
	WRITE_ONCE(uart_guard_skipped, uart_guard_skipped + 1);
	regs->pc = regs->regs[30];
	regs->regs[0] = (unsigned long)(long)-ENODEV;
	return 1;
}

static struct kprobe uart_guard_console_kp = {
	.symbol_name	= "console_show",
	.pre_handler	= uart_guard_console_pre,
};

static bool uart_guard_port_hooked;
static bool uart_guard_console_hooked;

#ifdef DROID_COMPONENT_BUILD
int droid_uart_guard_component_init(void)
#else
static int __init uart_guard_init(void)
#endif
{
	int ret;

	ret = register_kprobe(&uart_guard_kp);
	if (ret)
		pr_err("[uart_guard] register_kprobe(uart_get_info) failed: %d\n", ret);
	else {
		uart_guard_port_hooked = true;
		pr_info("[uart_guard] guarding uart_get_info at %px\n",
			uart_guard_kp.addr);
	}

	/*
	 * console_show is handled separately: it is the only protection when uart_get_info cannot be hooked.
	 */
	ret = register_kprobe(&uart_guard_console_kp);
	if (ret)
		pr_warn("[uart_guard] register_kprobe(console_show) failed: %d "
			"(console attribute stays unguarded)\n", ret);
	else {
		uart_guard_console_hooked = true;
		pr_info("[uart_guard] guarding console_show at %px\n",
			uart_guard_console_kp.addr);
	}

	if (!uart_guard_port_hooked && !uart_guard_console_hooked)
		return -ENODEV;
	return 0;
}

#ifdef DROID_COMPONENT_BUILD
void droid_uart_guard_component_exit(void)
#else
static void __exit uart_guard_exit(void)
#endif
{
	if (uart_guard_console_hooked) {
		unregister_kprobe(&uart_guard_console_kp);
		uart_guard_console_hooked = false;
	}
	if (uart_guard_port_hooked) {
		unregister_kprobe(&uart_guard_kp);
		uart_guard_port_hooked = false;
	}
}

#ifndef DROID_COMPONENT_BUILD
module_init(uart_guard_init);
module_exit(uart_guard_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Refuse uart_get_info() on tty_ports whose mutex state is corrupt (prevents sysfs-read panic)");
MODULE_AUTHOR("misaka5202");
#endif
