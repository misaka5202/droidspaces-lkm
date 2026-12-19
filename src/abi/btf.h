/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal in-kernel BTF reader for the ABI layer.
 *
 * Only what ds_abi needs: index the type section, find a struct/union by
 * name and resolve a (possibly anonymous-aggregate) member to its bit
 * offset. Every offset the parser follows is validated, so a malformed
 * blob is rejected instead of walking off the buffer.
 */
#ifndef DS_ABI_BTF_H
#define DS_ABI_BTF_H

#include <linux/types.h>

struct ds_abi_btf;

int ds_abi_btf_load(const void *blob, size_t size);
void ds_abi_btf_release(void);
u32 ds_abi_btf_type_count(void);

/* Last struct/union of that name with a non-zero size, or NULL. */
const struct ds_abi_btf *ds_abi_btf_find(const char *name);
u32 ds_abi_btf_size(const struct ds_abi_btf *type);

/* Member bit offset, flattened through anonymous aggregates. */
int ds_abi_btf_field(const struct ds_abi_btf *type, const char *field,
		     u32 *offset_bits);

#endif /* DS_ABI_BTF_H */
