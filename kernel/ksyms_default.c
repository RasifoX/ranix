/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The empty symbol table of the stage1 link, before scripts/gen_ksyms.sh has
 * made the real one, whose strong definitions win in the final link. Kept out
 * of ksyms.c: there the compiler folded these weak constants into its reads. */
#include <kernel/config.h>

__attribute__((weak)) const unsigned long ksym_count    = 0;
__attribute__((weak)) const unsigned long ksym_addrs[1] = { 0 };
__attribute__((weak)) const char *const   ksym_names[1] = { 0 };
#ifdef CONFIG_MODULE_LOAD
__attribute__((weak)) const char ranix_build_id[65] = "";
#endif
