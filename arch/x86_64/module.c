/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Relocations of a module (kernel/module.c), by the x86-64 psABI, table 4.9. */
#include <kernel/lib/string.h>
#include <kernel/module.h>

enum { R_NONE = 0, R_64 = 1, R_PC32 = 2, R_PLT32 = 4, R_32 = 10, R_32S = 11, R_PC64 = 24 };

int arch_module_reloc_width(uint32_t type)
{
	switch (type) {
	case R_NONE:                                       return 0;
	case R_PC32: case R_PLT32: case R_32: case R_32S:  return 4;
	case R_64: case R_PC64:                            return 8;
	default:                                           return -1;
	}
}

int arch_module_relocate(uint64_t place, uint32_t type, uint64_t v)
{
	if (type != R_64 && type != R_32 && type != R_32S) v -= place;
	if (type == R_32 && v != (uint32_t)v) return -1;
	if ((type == R_PC32 || type == R_PLT32 || type == R_32S) && (int64_t)v != (int32_t)v) return -1;
	memcpy((void *)place, &v, (size_t)arch_module_reloc_width(type));
	return 0;
}
