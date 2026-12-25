/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _DROID_SYSCALL_TABLE_H
#define _DROID_SYSCALL_TABLE_H

#include <linux/types.h>

struct shadow_hook;

int droid_sct_install(struct shadow_hook *hook);
void droid_sct_remove(struct shadow_hook *hook);
void droid_sct_remove_begin(struct shadow_hook *hook);
void droid_sct_remove_sync(void);
int droid_sct_inflight_count(void);
size_t droid_sct_inflight_snprintf(char *buf, size_t buflen);
void droid_sct_exit(void);

#endif /* _DROID_SYSCALL_TABLE_H */
