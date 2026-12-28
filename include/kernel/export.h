/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_EXPORT_H
#define KERNEL_EXPORT_H

#include <kernel/config.h>

/*
 * EXPORT(name), right after a function or object: a module loaded from a file
 * (kernel/module.h) may use it. What is not named so, no module can reach by
 * name. EXPORT_STAY(name): what it begins no exported call takes back (a thread, a
 * handler, a node), so a module that uses it is never taken away. An entry's own symbol, __export_NAME, is how the build lists them all.
 */
struct export_entry {
	const char *name;
	const void *addr;
	unsigned long stay;
};

#if IS_ENABLED(CONFIG_MODULE_LOAD) && !defined(MODULE_BUILD_ID)
#define EXPORT_AS(sym, stays) \
	static const struct export_entry __export_##sym \
	__attribute__((used, section(".ranix_export"))) = { #sym, (const void *)&sym, stays }
#else
#define EXPORT_AS(sym, stays) _Static_assert(1, "")
#endif
#define EXPORT(sym)      EXPORT_AS(sym, 0)
#define EXPORT_STAY(sym) EXPORT_AS(sym, 1)

#endif
