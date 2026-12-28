/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* How ACPICA is built for Ranix (acpica/include/platform/acenv.h). */
#ifndef ACRANIX_H
#define ACRANIX_H

#include <uapi/types.h>
#include <kernel/hal.h>
#include <kernel/lib/string.h>


#define ACPI_MACHINE_WIDTH          64
#define ACPI_MUTEX_TYPE             ACPI_BINARY_SEMAPHORE
#define ACPI_USE_DO_WHILE_0
#define ACPI_CACHE_T                ACPI_MEMORY_LIST
#define ACPI_USE_LOCAL_CACHE        1

/* The rest of the C library that it names */
static inline int isdigit(int c)  { return c >= '0' && c <= '9'; }
static inline int isupper(int c)  { return c >= 'A' && c <= 'Z'; }
static inline int islower(int c)  { return c >= 'a' && c <= 'z'; }
static inline int isalpha(int c)  { return isupper(c) || islower(c); }
static inline int isspace(int c)  { return c == ' ' || (c >= 9 && c <= 13); }
static inline int isprint(int c)  { return c >= 32 && c < 127; }
static inline int isxdigit(int c) { return isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
static inline int toupper(int c)  { return islower(c) ? c - 32 : c; }
static inline int tolower(int c)  { return isupper(c) ? c + 32 : c; }

/* The lock firmware shares with the system; a second is long for it */
#define ACPI_ACQUIRE_GLOBAL_LOCK(facs, got)     do { (void)(facs); (got) = !arch_fw_lock(1000); } while (0)
#define ACPI_RELEASE_GLOBAL_LOCK(facs, wanted)  do { (void)(facs); arch_fw_unlock(); (wanted) = 0; } while (0)

#endif
