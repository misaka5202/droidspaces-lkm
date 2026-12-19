// SPDX-License-Identifier: GPL-2.0-only
/*
 * Device-side ABI probe: parse the running kernel's BTF and compare the
 * offsets it reports against the compile-time offsets from the DDK
 * headers. A parser bug or a header/BTF mismatch shows up as match=no.
 */
#include <linux/cred.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/nsproxy.h>
#include <linux/pid.h>
#include <linux/pid_namespace.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

#include "btf.h"
#include "fallback.h"

#define ABI_BTF_PATH	"/sys/kernel/btf/vmlinux"
#define ABI_BTF_LIMIT	(64 * 1024 * 1024)

struct abi_check {
	const char *strct;
	const char *field;
	u32 offset_bits;
};

#define ABI_CHECK(s, f) { #s, #f, (u32)offsetof(struct s, f) * 8 }

static const struct abi_check abi_checks[] = {
	ABI_CHECK(task_struct, pid),
	ABI_CHECK(task_struct, tgid),
	ABI_CHECK(task_struct, comm),
	ABI_CHECK(task_struct, cred),
	ABI_CHECK(task_struct, real_cred),
	ABI_CHECK(task_struct, nsproxy),
	ABI_CHECK(task_struct, signal),
	ABI_CHECK(task_struct, tasks),
	ABI_CHECK(task_struct, parent),
	ABI_CHECK(task_struct, mm),
	ABI_CHECK(task_struct, flags),
	ABI_CHECK(nsproxy, uts_ns),
	ABI_CHECK(nsproxy, ipc_ns),
	ABI_CHECK(nsproxy, mnt_ns),
	ABI_CHECK(nsproxy, pid_ns_for_children),
	ABI_CHECK(nsproxy, net_ns),
	ABI_CHECK(nsproxy, cgroup_ns),
	ABI_CHECK(pid, tasks),
	ABI_CHECK(pid, level),
	ABI_CHECK(pid, numbers),
	ABI_CHECK(pid_namespace, level),
	ABI_CHECK(pid_namespace, child_reaper),
	ABI_CHECK(pid_namespace, user_ns),
	ABI_CHECK(pid_namespace, ns),
	ABI_CHECK(signal_struct, nr_threads),
	ABI_CHECK(signal_struct, shared_pending),
	ABI_CHECK(signal_struct, rlim),
	ABI_CHECK(cred, uid),
	ABI_CHECK(cred, gid),
	ABI_CHECK(cred, euid),
	ABI_CHECK(cred, egid),
	ABI_CHECK(cred, suid),
	ABI_CHECK(cred, sgid),
	ABI_CHECK(cred, fsuid),
	ABI_CHECK(cred, fsgid),
	ABI_CHECK(cred, cap_effective),
	ABI_CHECK(cred, user),
	ABI_CHECK(cred, user_ns),
	ABI_CHECK(cred, group_info),
};

/* ipc_namespace has no public header; BTF is the only source for it. */
static const char *const ipc_fields[] = {
	"ids", "user_ns", "ns",
};

/*
 * kernel_read is (file, offset, addr, count) before 5.11 and
 * (file, buf, count, pos) after it, but Android backports the new form into
 * older trees, so the version is not a reliable discriminator: ask the
 * compiler which prototype is in effect.
 */
static ssize_t abi_kernel_read(struct file *f, loff_t *pos, void *buf,
			       size_t count)
{
	union {
		typeof(kernel_read) *fn;
		int (*old)(struct file *, loff_t, char *, unsigned long);
		ssize_t (*new)(struct file *, void *, size_t, loff_t *);
	} u = { .fn = kernel_read };
	ssize_t n;

	if (__builtin_types_compatible_p(typeof(kernel_read),
					 int (struct file *, loff_t, char *,
					      unsigned long))) {
		n = u.old(f, *pos, buf, count);
		if (n > 0)
			*pos += n;
	} else {
		n = u.new(f, buf, count, pos);
	}
	return n;
}

static int abi_read_btf(void **bufp, size_t *sizep)
{
	struct file *f;
	loff_t pos = 0;
	size_t cap = 1024 * 1024;
	size_t used = 0;
	u8 *buf;
	int err = 0;

	f = filp_open(ABI_BTF_PATH, O_RDONLY, 0);
	if (IS_ERR(f))
		return PTR_ERR(f);
	buf = kvmalloc(cap, GFP_KERNEL);
	if (!buf) {
		filp_close(f, NULL);
		return -ENOMEM;
	}
	for (;;) {
		ssize_t n;

		if (used == cap) {
			u8 *grown;

			if (cap >= ABI_BTF_LIMIT) {
				err = -EFBIG;
				break;
			}
			grown = kvmalloc(cap * 2, GFP_KERNEL);
			if (!grown) {
				err = -ENOMEM;
				break;
			}
			memcpy(grown, buf, used);
			kvfree(buf);
			buf = grown;
			cap *= 2;
		}
		n = abi_kernel_read(f, &pos, buf + used, cap - used);
		if (n < 0) {
			err = n;
			break;
		}
		if (!n)
			break;
		used += n;
	}
	filp_close(f, NULL);
	if (err) {
		kvfree(buf);
		return err;
	}
	*bufp = buf;
	*sizep = used;
	return 0;
}

static int __init abi_probe_init(void)
{
	int match = 0, mismatch = 0, missing = 0;
	const struct ds_abi_btf *ipc;
	size_t i;
	void *blob;
	size_t size;
	int err;

	/*
	 * Print the DDK compile-time offsets even without BTF: they are the
	 * only source for a kernel whose static table still has to be filled.
	 */
	for (i = 0; i < ARRAY_SIZE(abi_checks); i++)
		pr_info("ABI-OFFSET struct=%s field=%s offset=%u\n",
			abi_checks[i].strct, abi_checks[i].field,
			abi_checks[i].offset_bits);
	err = abi_read_btf(&blob, &size);
	if (err) {
		pr_info("ABI-BTF btf=absent err=%d\n", err);
		goto fallback;
	}
	err = ds_abi_btf_load(blob, size);
	if (err) {
		pr_info("ABI-BTF btf=invalid err=%d\n", err);
		kvfree(blob);
		goto fallback;
	}
	pr_info("ABI-BTF btf=present types=%u bytes=%zu\n",
		ds_abi_btf_type_count(), size);
	for (i = 0; i < ARRAY_SIZE(abi_checks); i++) {
		const struct abi_check *c = &abi_checks[i];
		const struct ds_abi_btf *t = ds_abi_btf_find(c->strct);
		u32 off;

		if (!t) {
			missing++;
			pr_info("ABI-BTF struct=%s field=%s state=missing-struct\n",
				c->strct, c->field);
			continue;
		}
		if (ds_abi_btf_field(t, c->field, &off)) {
			missing++;
			pr_info("ABI-BTF struct=%s field=%s state=missing-field\n",
				c->strct, c->field);
			continue;
		}
		if (off == c->offset_bits) {
			match++;
			pr_info("ABI-BTF struct=%s field=%s offset=%u match=yes\n",
				c->strct, c->field, off);
			continue;
		}
		mismatch++;
		pr_info("ABI-BTF struct=%s field=%s offset=%u expected=%u match=no\n",
			c->strct, c->field, off, c->offset_bits);
	}
	ipc = ds_abi_btf_find("ipc_namespace");
	pr_info("ABI-BTF struct=ipc_namespace state=%s size=%u\n",
		ipc ? "found" : "missing", ipc ? ds_abi_btf_size(ipc) : 0);
	if (ipc) {
		for (i = 0; i < ARRAY_SIZE(ipc_fields); i++) {
			u32 off = 0;

			err = ds_abi_btf_field(ipc, ipc_fields[i], &off);
			pr_info("ABI-BTF struct=ipc_namespace field=%s offset=%d resolved=%s\n",
				ipc_fields[i], err ? -1 : (int)off,
				err ? "no" : "yes");
		}
	}
	pr_info("ABI-BTF summary checked=%zu match=%d mismatch=%d missing=%d\n",
		ARRAY_SIZE(abi_checks), match, mismatch, missing);
	ds_abi_btf_release();
	kvfree(blob);

fallback:
	/*
	 * The static table is what a kernel without BTF would use, so check it
	 * against the same compile-time offsets on every boot.
	 */
	match = mismatch = missing = 0;
	for (i = 0; i < ARRAY_SIZE(abi_checks); i++) {
		const struct abi_check *c = &abi_checks[i];
		bool found;
		u32 off = ds_abi_fallback_offset(c->strct, c->field, &found);

		if (!found) {
			missing++;
			continue;
		}
		if (off == c->offset_bits) {
			match++;
			continue;
		}
		mismatch++;
		pr_info("ABI-FALLBACK struct=%s field=%s offset=%u expected=%u match=no\n",
			c->strct, c->field, off, c->offset_bits);
	}
	pr_info("ABI-FALLBACK kmi=%s summary checked=%zu match=%d mismatch=%d missing=%d\n",
		ds_abi_fallback_kmi(), ARRAY_SIZE(abi_checks), match, mismatch,
		missing);
	return 0;
}

static void __exit abi_probe_exit(void)
{
}

module_init(abi_probe_init);
module_exit(abi_probe_exit);
MODULE_DESCRIPTION("Droidspaces ABI probe");
MODULE_LICENSE("GPL");
#ifdef MODULE_IMPORT_NS
/*
 * Android GKI puts filp_open/kernel_read in a symbol namespace; importing it
 * is required on 5.15 and harmless where it is not enforced.
 */
MODULE_IMPORT_NS(VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver);
#endif
