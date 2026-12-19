/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Static ABI offsets for kernels without BTF.
 *
 * Keyed by the KMI, i.e. the first two components of utsname()->release
 * ("5.10", "5.15", "6.1", ...). The values are the offsets the BTF reader
 * reported on a BTF-enabled kernel of that KMI; regenerate the table with
 * scripts/abi/make-fallback.py from an ABI probe console log.
 */
#ifndef DS_ABI_FALLBACK_H
#define DS_ABI_FALLBACK_H

#include <linux/types.h>

struct ds_abi_fallback {
	const char *strct;
	const char *field;
	u32 offset_bits;
};

/*
 * Offset of one member for the running KMI. *found is false (and 0 is
 * returned) when the KMI has no table or the member is not in it.
 */
u32 ds_abi_fallback_offset(const char *strct, const char *field, bool *found);

/* KMI of the table used for the running kernel ("6.1", ...), or "none". */
const char *ds_abi_fallback_kmi(void);

#endif /* DS_ABI_FALLBACK_H */
