// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal in-kernel BTF reader (see btf.h).
 *
 * The blob is the raw ELF .BTF section (what /sys/kernel/btf/vmlinux
 * exposes): a header, a type section and a string section. Types are
 * indexed once and members are resolved on demand, so the memory cost is
 * one small descriptor per type.
 */
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/vmalloc.h>

#include "btf.h"

#define DS_ABI_BTF_MAGIC	0xeb9f

/* BTF kinds, as of the v1 format. */
enum {
	DS_ABI_KIND_INT = 1,
	DS_ABI_KIND_PTR,
	DS_ABI_KIND_ARRAY,
	DS_ABI_KIND_STRUCT,
	DS_ABI_KIND_UNION,
	DS_ABI_KIND_ENUM,
	DS_ABI_KIND_FWD,
	DS_ABI_KIND_TYPEDEF,
	DS_ABI_KIND_VOLATILE,
	DS_ABI_KIND_CONST,
	DS_ABI_KIND_RESTRICT,
	DS_ABI_KIND_FUNC,
	DS_ABI_KIND_FUNC_PROTO,
	DS_ABI_KIND_VAR,
	DS_ABI_KIND_DATASEC,
	DS_ABI_KIND_FLOAT,
	DS_ABI_KIND_DECL_TAG,
	DS_ABI_KIND_TYPE_TAG,
	DS_ABI_KIND_ENUM64,
};

struct ds_abi_type {
	const u8 *p;
	u32 kind;
	u32 vlen;
	bool kflag;
};

struct ds_abi_btf {
	u32 id;
};

static const u8 *ds_abi_blob;
static const char *ds_abi_strs;
static size_t ds_abi_strs_size;
static struct ds_abi_type *ds_abi_types;
static u32 ds_abi_count;

static u32 rd32(const void *p)
{
	u32 v;

	memcpy(&v, p, 4);
	return v;
}

static const struct ds_abi_type *type_at(u32 id)
{
	return &ds_abi_types[id];
}

static const char *name_at(u32 off)
{
	return ds_abi_strs + off;
}

/*
 * Payload word count of one type, or -EINVAL for a kind the format does
 * not define. Mirrors the validation the host-side checker does.
 */
static int type_words(u32 kind, u32 vlen)
{
	switch (kind) {
	case DS_ABI_KIND_INT:
	case DS_ABI_KIND_VAR:
	case DS_ABI_KIND_DECL_TAG:
		return 1;
	case DS_ABI_KIND_PTR:
	case DS_ABI_KIND_FWD:
	case DS_ABI_KIND_TYPEDEF:
	case DS_ABI_KIND_VOLATILE:
	case DS_ABI_KIND_CONST:
	case DS_ABI_KIND_RESTRICT:
	case DS_ABI_KIND_FUNC:
	case DS_ABI_KIND_FLOAT:
	case DS_ABI_KIND_TYPE_TAG:
		return 0;
	case DS_ABI_KIND_ARRAY:
		return 3;
	case DS_ABI_KIND_STRUCT:
	case DS_ABI_KIND_UNION:
	case DS_ABI_KIND_DATASEC:
	case DS_ABI_KIND_ENUM64:
		return vlen * 3;
	case DS_ABI_KIND_ENUM:
	case DS_ABI_KIND_FUNC_PROTO:
		return vlen * 2;
	default:
		return -EINVAL;
	}
}

/* First pass: validate the header and every type, count them. */
static int btf_scan(const u8 *b, size_t size, size_t start, size_t end,
		    u32 *count)
{
	u32 n = 0;

	while (start < end) {
		const u8 *p = b + start;
		u32 info, kind, vlen;
		int words;

		if (end - start < 12)
			return -EINVAL;
		info = rd32(p + 4);
		kind = (info >> 24) & 0x1f;
		vlen = info & 0xffff;
		words = type_words(kind, vlen);
		if (words < 0)
			return -EINVAL;
		if ((size_t)(12 + words * 4) > end - start)
			return -EINVAL;
		if (rd32(p) >= ds_abi_strs_size)
			return -EINVAL;
		if (!memchr(name_at(rd32(p)), 0, ds_abi_strs_size - rd32(p)))
			return -EINVAL;
		start += 12 + words * 4;
		n++;
	}
	*count = n;
	return 0;
}

int ds_abi_btf_load(const void *blob, size_t size)
{
	const u8 *b = blob;
	size_t start, end, str;
	u32 hdr, type_off, type_len, str_off, str_len, count = 0;
	int err;

	if (ds_abi_types)
		return -EBUSY;
	if (size < 24)
		return -EINVAL;
	if (b[0] != 0x9f || b[1] != 0xeb || b[2] != 1)
		return -EINVAL;
	hdr = rd32(b + 4);
	type_off = rd32(b + 8);
	type_len = rd32(b + 12);
	str_off = rd32(b + 16);
	str_len = rd32(b + 20);
	start = (size_t)hdr + type_off;
	end = start + type_len;
	str = (size_t)hdr + str_off;
	if (hdr < 24 || start < hdr || end > size || str > size ||
	    str_len > size - str)
		return -EINVAL;
	ds_abi_strs = (const char *)b + str;
	ds_abi_strs_size = str_len;
	err = btf_scan(b, size, start, end, &count);
	if (err)
		goto out;
	ds_abi_types = kvcalloc(count + 1, sizeof(*ds_abi_types), GFP_KERNEL);
	if (!ds_abi_types) {
		err = -ENOMEM;
		goto out;
	}
	ds_abi_count = 1;
	while (start < end) {
		const u8 *p = b + start;
		u32 info = rd32(p + 4);
		u32 vlen = info & 0xffff;
		int words = type_words((info >> 24) & 0x1f, vlen);

		ds_abi_types[ds_abi_count].p = p;
		ds_abi_types[ds_abi_count].kind = (info >> 24) & 0x1f;
		ds_abi_types[ds_abi_count].vlen = vlen;
		ds_abi_types[ds_abi_count].kflag = info >> 31;
		ds_abi_count++;
		start += 12 + words * 4;
	}
	ds_abi_blob = b;
	return 0;

out:
	ds_abi_strs = NULL;
	ds_abi_strs_size = 0;
	return err;
}

void ds_abi_btf_release(void)
{
	kvfree(ds_abi_types);
	ds_abi_types = NULL;
	ds_abi_count = 0;
	ds_abi_blob = NULL;
	ds_abi_strs = NULL;
	ds_abi_strs_size = 0;
}

u32 ds_abi_btf_type_count(void)
{
	return ds_abi_count ? ds_abi_count - 1 : 0;
}

const struct ds_abi_btf *ds_abi_btf_find(const char *name)
{
	static struct ds_abi_btf found;
	u32 i;

	found.id = 0;
	for (i = 1; i < ds_abi_count; i++) {
		const struct ds_abi_type *t = type_at(i);

		if ((t->kind == DS_ABI_KIND_STRUCT ||
		     t->kind == DS_ABI_KIND_UNION) &&
		    rd32(t->p + 8) && !strcmp(name_at(rd32(t->p)), name))
			found.id = i;
	}
	return found.id ? &found : NULL;
}

u32 ds_abi_btf_size(const struct ds_abi_btf *type)
{
	return rd32(type_at(type->id)->p + 8);
}

/* Size in bytes of a type, following the usual aliasing kinds. */
static u32 type_size(u32 id, unsigned depth)
{
	const struct ds_abi_type *t;
	u32 n;

	if (!id || id >= ds_abi_count || depth > 128)
		return 0;
	t = type_at(id);
	n = rd32(t->p + 8);
	switch (t->kind) {
	case DS_ABI_KIND_TYPEDEF:
	case DS_ABI_KIND_VOLATILE:
	case DS_ABI_KIND_CONST:
	case DS_ABI_KIND_RESTRICT:
	case DS_ABI_KIND_TYPE_TAG:
		return type_size(n, depth + 1);
	case DS_ABI_KIND_PTR:
		return sizeof(void *);
	case DS_ABI_KIND_ARRAY:
		return type_size(rd32(t->p + 12), depth + 1) *
		       rd32(t->p + 20);
	case DS_ABI_KIND_INT:
	case DS_ABI_KIND_STRUCT:
	case DS_ABI_KIND_UNION:
	case DS_ABI_KIND_ENUM:
	case DS_ABI_KIND_FLOAT:
	case DS_ABI_KIND_ENUM64:
		return n;
	default:
		return 0;
	}
}

static int field_at(u32 id, const char *name, u64 base, unsigned depth,
		    u32 *offset_bits)
{
	const struct ds_abi_type *t;
	u32 i;

	if (depth > 64)
		return -EINVAL;
	if (id >= ds_abi_count)
		return -EINVAL;
	t = type_at(id);
	if (t->kind != DS_ABI_KIND_STRUCT && t->kind != DS_ABI_KIND_UNION)
		return -ENOENT;
	for (i = 0; i < t->vlen; i++) {
		const u8 *m = t->p + 12 + i * 12;
		const char *mname = name_at(rd32(m));
		u32 mtype = rd32(m + 4);
		u32 moff = rd32(m + 8);
		int err;

		if (mtype >= ds_abi_count)
			return -EINVAL;
		if (t->kflag)
			moff &= 0xffffff;
		if (!*mname &&
		    (type_at(mtype)->kind == DS_ABI_KIND_STRUCT ||
		     type_at(mtype)->kind == DS_ABI_KIND_UNION)) {
			err = field_at(mtype, name, base + moff, depth + 1,
				       offset_bits);
			if (!err)
				return 0;
			if (err != -ENOENT)
				return err;
			continue;
		}
		if (strcmp(mname, name))
			continue;
		*offset_bits = base + moff;
		return 0;
	}
	return -ENOENT;
}

int ds_abi_btf_field(const struct ds_abi_btf *type, const char *field,
		     u32 *offset_bits)
{
	return field_at(type->id, field, 0, 0, offset_bits);
}
