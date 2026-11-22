/* SPDX-License-Identifier: EUPL-1.2 */
#ifndef ASM_CPUID_H
#define ASM_CPUID_H
#include <uapi/types.h>

/* CPUID that asks first. A leaf past the CPU's highest one does not return
 * zeros: Intel hands back the highest basic leaf's data, so a feature bit read
 * from leaf 7 on a Core 2 (or leaf 6 on an older part) is whatever leaf 5 or 0xA
 * holds. Past the maximum (CPUID 0 for basic, 0x80000000 for extended leaves)
 * this gives all zeros; hypervisor leaves (0x4000xxxx) are passed through. */
static inline void x86_cpuid_raw(uint32_t leaf, uint32_t sub, uint32_t r[4])
{
	__asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub));
}

static inline void x86_cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4])
{
	if ((leaf & 0xF0000000u) != 0x40000000u) {
		uint32_t m[4];
		x86_cpuid_raw(leaf & 0x80000000u, 0, m);
		if (leaf > m[0]) { r[0] = r[1] = r[2] = r[3] = 0; return; }
	}
	x86_cpuid_raw(leaf, sub, r);
}
#endif
