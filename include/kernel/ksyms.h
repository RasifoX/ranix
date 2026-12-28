/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_KSYMS_H
#define KERNEL_KSYMS_H

#include <uapi/types.h>

/* Resolve a kernel text address to "name+offset". Returns the symbol name and
 * sets *off to the byte offset into it, or NULL if no symbol covers addr. */
const char *ksym_lookup(uint64_t addr, uint64_t *off);

/* the table scripts/gen_ksyms.sh makes, sorted by address (kernel/ksyms.c) */
extern const unsigned long ksym_count;
extern const unsigned long ksym_addrs[];
extern const char *const   ksym_names[];

extern const char ranix_version[];
extern const char ranix_gitrev[];
extern const char ranix_builddate[];
extern const char ranix_arch[];
extern const char ranix_build_id[];   /* CONFIG_MODULE_LOAD: SHA-256 of the kernel before this table, 64 hex digits */

/* uname -r: the Linux ABI release ("6.6.0-ranix", or ranix.linux_release=) */
const char *ranix_uts_release(void);
void ranix_uts_version(char *out, size_t sz);   /* uname's version: "#1 SMP Ranix ..." (syscall_proc.c) */

#endif
