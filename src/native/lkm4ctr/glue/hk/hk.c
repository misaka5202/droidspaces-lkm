// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 dere3046
 */

#include <linux/delay.h>
#include <linux/kstrtox.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "hk.h"
#include "hk_ptr.h"
#include "hk_kprobe.h"
#include "hk_kretprobe.h"
#include "hk_redir.h"
#include "hk_sighook.h"
#include "hk_inline.h"
#include "hk_patch.h"

static struct hk_cfg g_cfg;
static bool g_exiting;
static bool g_inited;

/*
 * install-time addresses: service.sh reads /proc/kallsyms as root and passes
 *   sym_addrs=init_task=0xffff...,ksys_unshare=0xffff...
 * They are consulted before any probe-based lookup, so a kernel whose kprobes
 * are blacklisted can still be served. Names are copied out of the parameter
 * string, which the kernel keeps for the module's lifetime anyway, but a
 * fixed-size copy keeps the lookup a plain strcmp.
 */
#define HK_EARLY_MAX 64
#define HK_EARLY_NAME 48

struct hk_early {
	char name[HK_EARLY_NAME];
	unsigned long addr;
};

static char *g_sym_addrs;
module_param_named(sym_addrs, g_sym_addrs, charp, 0444);
MODULE_PARM_DESC(sym_addrs, "install-time symbol addresses: name=0xaddr[,name=0xaddr]");

static struct hk_early g_early[HK_EARLY_MAX];
static int g_early_nr = -1;

static void hk_parse_sym_addrs(void)
{
	const char *p;
	int nr = 0;

	g_early_nr = 0;
	if (!g_sym_addrs)
		return;
	p = g_sym_addrs;
	while (*p && nr < HK_EARLY_MAX) {
		const char *eq = strchr(p, '=');
		const char *end;
		size_t n;
		unsigned long v = 0;

		if (!eq)
			break;
		end = strchr(eq + 1, ',');
		if (!end)
			end = eq + 1 + strlen(eq + 1);
		n = (size_t)(eq - p);
		if (n && n < HK_EARLY_NAME) {
			char val[HK_EARLY_NAME];
			size_t vl = (size_t)(end - (eq + 1));

			memcpy(g_early[nr].name, p, n);
			g_early[nr].name[n] = 0;
			if (vl && vl < sizeof(val)) {
				memcpy(val, eq + 1, vl);
				val[vl] = 0;
				if (kstrtoul(val, 0, &v))
					v = 0;
			}
			if (v) {
				g_early[nr].addr = v;
				nr++;
			}
		}
		p = (*end == ',') ? end + 1 : end;
	}
	g_early_nr = nr;
	pr_info("[lkmhook] sym_addrs: %d address(es)\n", nr);
}

static unsigned long hk_early_lookup(const char *name)
{
	int i;

	if (g_early_nr < 0)
		hk_parse_sym_addrs();
	for (i = 0; i < g_early_nr; i++)
		if (!strcmp(g_early[i].name, name))
			return g_early[i].addr;
	return 0;
}

/*
 * the body of a function whose address was taken is named name$type on a clang cfi
 * build, and the suffix is not something a caller can know. the walk that used to
 * find it goes through the kernel's symbol iterator, whose callback is four
 * arguments on one kernel and three on another, and passing the wrong one is a cfi
 * failure rather than a wrong answer. the stub the plain symbol names is a branch to
 * that body, so the body is reached by following it, which costs no callback and no
 * allocation and therefore also works from a probe handler
 */
#define HK_STUB_FOLLOW 8

static u32 hk_read_insn(unsigned long addr)
{
	u32 insn = 0;

	if (copy_from_kernel_nofault(&insn, (const void *)addr, sizeof(insn)))
		return 0;
	return insn;
}

static bool hk_insn_is_bti(u32 insn)
{
	return insn == 0xD503245F || insn == 0xD503249F || insn == 0xD50324DF ||
	       insn == 0xD503251F;
}

static unsigned long __nocfi hk_follow_stub(unsigned long addr)
{
	int i;

	for (i = 0; i < HK_STUB_FOLLOW; i++) {
		u32 insn = hk_read_insn(addr);
		long disp;

		if (!insn)
			return 0;
		if (hk_insn_is_bti(insn)) {
			addr += 4;
			continue;
		}
		/* a bare branch at the entry is the stub the cfi build leaves behind */
		if ((insn & 0xFC000000) != 0x14000000)
			return addr;
		disp = (long)(insn & 0x03FFFFFF) << 2;
		if (disp & (1L << 27))
			disp |= ~((1L << 28) - 1);
		addr += disp;
	}
	return 0;
}

static unsigned long __nocfi hk_resolve_cfi(const char *name)
{
	unsigned long addr = 0;

	/* asking hk_resolve here would ask this function again */
	if (g_cfg.resolve && !g_exiting)
		addr = g_cfg.resolve(name);
	if (!addr || !hk_ker_addr_ok(addr))
		return 0;
	return hk_follow_stub(addr);
}

/*
 * One kprobe at init hands us the kernel's own symbol walker, so every later
 * lookup is a plain call instead of a register/unregister pair:
 *   unsigned long kallsyms_lookup_name(const char *name)
 * It does no locking and no sleeping (binary search over the sorted tables),
 * so it is safe from a probe handler too.
 */
typedef unsigned long (*hk_kallsyms_fn)(const char *name);

static hk_kallsyms_fn g_kallsyms;

static unsigned long __nocfi hk_kallsyms(const char *name)
{
	/*
	 * only a success is cached: a miss here can be transient (the kprobe
	 * lookup refuses while another resolution is in flight, or when irqs
	 * are off), and caching it would disable this path for good
	 */
	if (!g_kallsyms) {
		g_kallsyms = (hk_kallsyms_fn)hk_kprobe_lookup("kallsyms_lookup_name");
		if (g_kallsyms)
			pr_info("[lkmhook] kallsyms walker ready\n");
	}
	if (!g_kallsyms)
		return 0;
	return g_kallsyms(name);
}

__nocfi noinline unsigned long hk_resolve(const char *name)
{
	unsigned long addr;

	if (!name)
		return 0;
	if (g_cfg.resolve && !g_exiting) {
		addr = g_cfg.resolve(name);
		if (addr && hk_ker_addr_ok(addr))
			return addr;
	}
	addr = hk_early_lookup(name);
	if (addr && hk_ker_addr_ok(addr))
		return addr;
	addr = hk_resolve_cfi(name);
	if (addr && hk_ker_addr_ok(addr))
		return addr;
	addr = hk_kallsyms(name);
	if (addr && hk_ker_addr_ok(addr))
		return addr;
	/* last resort: the kernel's own walker through a throw-away kprobe */
	addr = hk_kprobe_lookup(name);
	if (addr && hk_ker_addr_ok(addr))
		return addr;
	return 0;
}

/*
 * Data symbols (cgroup_subsys, init_task, ...) must not go through
 * hk_follow_stub: it decodes instructions at the address, and the first word
 * of a data object can decode as a bare branch, which would return a bogus
 * address. The kprobe lookup returns the table address unchanged.
 */
__nocfi noinline unsigned long hk_resolve_data(const char *name)
{
	unsigned long addr;

	if (!name)
		return 0;
	if (g_cfg.resolve && !g_exiting) {
		addr = g_cfg.resolve(name);
		if (addr && hk_ker_addr_ok(addr))
			return addr;
	}
	addr = hk_early_lookup(name);
	if (addr && hk_ker_addr_ok(addr))
		return addr;
	addr = hk_kallsyms(name);
	if (addr && hk_ker_addr_ok(addr))
		return addr;
	addr = hk_kprobe_lookup(name);
	if (addr && hk_ker_addr_ok(addr))
		return addr;
	return 0;
}

/*
 * Decode fallback for a data symbol no table names. FN is a function the
 * consumer knows reads the object, so its address comes from the same kprobe
 * lookup as any function symbol, and the first instructions are decoded for
 * ADRP-based references. CHECK is the consumer's own test of a candidate: only
 * it can tell the wanted object from the other globals FN touches, so a wrong
 * decode is simply rejected.
 */
#define HK_SCAN_INSNS 256

static long hk_scan_imm21(u32 insn)
{
	long imm = (long)((((insn >> 5) & 0x7FFFF) << 2) | ((insn >> 29) & 3));

	return (imm << 43) >> 43;
}

unsigned long hk_resolve_data_scan(const char *fn, bool (*check)(unsigned long addr))
{
	u32 insns[HK_SCAN_INSNS];
	unsigned long page[32];
	unsigned long base, found = 0;
	int i;

	if (!fn || !check)
		return 0;
	base = hk_kprobe_lookup(fn);
	if (!base)
		return 0;
	if (copy_from_kernel_nofault(insns, (void *)base, sizeof(insns)))
		return 0;
	memset(page, 0, sizeof(page));
	for (i = 0; i < HK_SCAN_INSNS; i++) {
		u32 in = insns[i];
		unsigned long pc = base + 4 * (unsigned long)i;
		unsigned long addr, rn, off;

		/* ADRP Rd, page */
		if ((in & 0x9F000000) == 0x90000000) {
			page[in & 0x1F] = (pc & ~0xFFFUL) +
				((unsigned long)hk_scan_imm21(in) << 12);
			continue;
		}
		/* ADD (immediate, 64-bit) Rd, Rn, #imm */
		if ((in & 0xFF800000) == 0x91000000) {
			rn = page[(in >> 5) & 0x1F];
			off = (in >> 10) & 0xFFF;
			if ((in >> 22) & 1)
				off <<= 12;
			addr = rn + off;
			if (rn && check(addr)) {
				found = addr;
				break;
			}
			continue;
		}
		/* LDR (unsigned offset) Wt/Xt, [Xn, #imm] */
		if ((in & 0xFFC00000) == 0xF9400000 ||
		    (in & 0xFFC00000) == 0xB9400000) {
			rn = page[(in >> 5) & 0x1F];
			off = (in >> 10) & 0xFFF;
			off <<= ((in >> 30) & 1) ? 3 : 2;
			addr = rn + off;
			if (rn && check(addr)) {
				found = addr;
				break;
			}
			continue;
		}
		/* LDR (literal) Xt, label: the address sits in the literal */
		if ((in & 0xFF000000) == 0x58000000) {
			unsigned long val = 0;
			long imm = (long)((in >> 5) & 0x7FFFF);

			imm = (imm << 43) >> 43;
			off = (unsigned long)(imm << 2);
			if (!copy_from_kernel_nofault(&val, (void *)(pc + off),
						      sizeof(val)) &&
			    check(val)) {
				found = val;
				break;
			}
		}
	}
	return found;
}

static bool hk_scan_is_cfg(unsigned long addr)
{
	return addr == (unsigned long)&g_cfg;
}

unsigned long hk_resolve_scan_selftest(unsigned long *expect)
{
	if (expect)
		*expect = (unsigned long)&g_cfg;
	return hk_resolve_data_scan("hk_resolve", hk_scan_is_cfg);
}

int hk_init(const struct hk_cfg *cfg)
{
	/*
	 * cfg->resolve may be NULL: the kprobe lookup path (hk_kprobe_lookup)
	 * then does the resolving on its own. That is the migration away from
	 * KallRecon - a module can drop its resolver without losing the hk layer.
	 */
	if (!cfg)
		return -EINVAL;
	if (g_inited && !g_exiting)
		return -EALREADY;

	g_cfg = *cfg;
	g_exiting = false;
	hk_patch_set_write(cfg->write);
	/*
	 * resolve the write path symbols here and not on first use: a lazy resolve
	 * inside stop_machine would walk kallsyms from an atomic context
	 */
	hk_patch_init();
	g_inited = true;
	pr_info("[lkmhook] init\n");
	return 0;
}

typedef void (*hk_synchronize_rcu_tasks_fn)(void);

/*
 * __nocfi on the body, not decoration: the symbol is resolved at runtime and the
 * call is indirect, and the cfi typeid the compiler would check it against is not
 * the one the kernel recorded. 5.10 panics on it, the target named in the message
 */
__nocfi /*
 * the default notice is a warning, the level this library uses for a condition it
 * refused and carried on from: the mistake belongs to the caller of the hook, not
 * to the kernel, and a caller that wants it louder escalates in its own sink
 */
static void hk_notice_print(enum hk_notice what, const char *detail)
{
	static const char *const names[] = {
		"free before disable",
		"relo table",
	};

	pr_warn("[lkmhook] %s: %s\n",
	       what < ARRAY_SIZE(names) ? names[what] : "notice",
	       detail ? detail : "");
}

static hk_notify_fn g_notify = hk_notice_print;

void hk_notice_set(hk_notify_fn fn)
{
	WRITE_ONCE(g_notify, fn);
}

void hk_notice(enum hk_notice what, const char *detail)
{
	hk_notify_fn fn = READ_ONCE(g_notify);

	if (fn)
		fn(what, detail);
}

/*
 * Returns true when a real tasks-RCU grace period completed, false when it
 * could not (the symbol is missing). The free sites must only release a
 * trampoline on true: on false some core may still be inside it, so freeing is
 * a use-after-free and the caller has to keep the trampoline instead. The
 * trampoline lives in this module's memory, so keeping it also keeps rmmod
 * blocked through hk_exit_block's pending count -- that is the safe outcome,
 * a bounded leak and a refused unload, never a dangling executable page.
 *
 * the call inside is indirect and cfi is off for it, and noinline is the other
 * half of that: an inline would move the call into whatever caller lto picked, and
 * the check __nocfi turned off would come back with it
 */
__nocfi noinline bool hk_wait_tasks_rcu(void)
{
	hk_synchronize_rcu_tasks_fn fn;
	unsigned long sym = hk_resolve("synchronize_rcu_tasks");

	if (!sym || !hk_ker_addr_ok(sym)) {
		pr_warn_once("[lkmhook] synchronize_rcu_tasks not found, "
			     "keeping freed trampoline alive\n");
		return false;
	}
	fn = (hk_synchronize_rcu_tasks_fn)sym;
	fn();
	return true;
}

void hk_exit(void)
{
	/*
	 * called by hk_exit_block in a loop, so a restore that failed is retried.
	 * the flag keeps the injected resolver out of the retry, a consumer that
	 * tears its resolver down before hk_exit_block would otherwise resolve
	 * through a freed pointer, and it is what makes a clean shutdown
	 * initialize again instead of -EALREADY
	 */
	g_exiting = true;
	g_inited = false;
	hk_sighook_exit();
	hk_kprobe_exit();
	hk_kretprobe_exit();
	hk_ptr_exit();
	hk_inline_exit();
	pr_info("[lkmhook] exit\n");
}

/*
 * rmmod unmaps module text and data as soon as the exit path returns, and the
 * entry of a hook that could not be restored still branches into the trampoline
 * allocated here. the module ends its exit path through this instead of
 * returning to its caller while a hook is still live: the detour keeps its
 * bytes, so the kernel stays correct, and the rmmod request is the only thing
 * that is refused. it never returns
 */
void hk_exit_block(void)
{
	unsigned int left;

	for (;;) {
		/*
		 * the calls inside a replacement are counted here too: their code is
		 * this module's, and the reference they hold is what keeps the kernel
		 * from unmapping it, so a clean exit waits for them as well
		 */
		left = hk_inline_pending() + hk_ptr_pending() +
		       hk_kprobe_pending() + hk_kretprobe_pending() +
		       hk_redir_pending() + hk_redir_inflight();
		if (!left)
			break;
		pr_warn("[lkmhook] exit blocked, %u hook(s) still live\n", left);
		ssleep(60);
		hk_inline_exit();
		hk_ptr_exit();
		hk_kretprobe_exit();
		hk_kprobe_exit();
		hk_sighook_exit();
	}
	pr_info("[lkmhook] exit clean\n");
	g_exiting = false;
}
