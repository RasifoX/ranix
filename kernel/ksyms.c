/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/ksyms.h>
#include <kernel/cmdline.h>
#include <kernel/module.h>

/* Table emitted by scripts/gen_ksyms.sh, sorted ascending by address. The weak
 * empty defaults that let the stage1 link resolve live in ksyms_default.c: a
 * weak const defined here was folded by the compiler (ksym_lookup compiled to
 * "return 0", so no panic or lock report ever named a function, 12-20), and
 * from another file it can only be read (the declarations: kernel/ksyms.h). */

__attribute__((weak)) const char ranix_version[]   = "0.9.5";
__attribute__((weak)) const char ranix_gitrev[]    = "unknown";
__attribute__((weak)) const char ranix_builddate[] = "?";
__attribute__((weak)) const char ranix_arch[]      = "?";

/* The release programs see in uname -r, /proc/version and sysfs: the Linux ABI
 * Ranix keeps to (glibc refuses to start below its minimum; programs turn
 * features on by it), not Ranix's own version, which uname -v and /proc/version
 * carry. One place, and ranix.linux_release= on the command line names another
 * for an environment that needs one. */
#define RANIX_LINUX_RELEASE "6.6.0-ranix"

const char *ranix_uts_release(void)
{
	static char rel[65];
	static int done;
	if (!done) {
		char buf[65];
		const char *v = cmdline_get("ranix.linux_release", buf, sizeof(buf));
		if (!v || !*v) v = RANIX_LINUX_RELEASE;
		size_t n = 0;
		while (v[n] && n + 1 < sizeof(rel)) { rel[n] = v[n]; n++; }
		rel[n] = 0;
		done = 1;
	}
	return rel;
}

const char *ksym_lookup(uint64_t addr, uint64_t *off)
{
	const char *mod = module_of_addr(addr, off);
	if (mod) return mod;
	if (!ksym_count || addr < ksym_addrs[0])
		return 0;

	unsigned long lo = 0, hi = ksym_count - 1, best = 0;
	while (lo <= hi) {
		unsigned long mid = (lo + hi) / 2;
		if (ksym_addrs[mid] <= addr) {
			best = mid;
			lo = mid + 1;
		} else {
			if (mid == 0) break;
			hi = mid - 1;
		}
	}
	if (off)
		*off = addr - ksym_addrs[best];
	return ksym_names[best];
}
