/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_RESOURCE_H
#define ASM_RESOURCE_H

/* MIPS numbers five rlimits its own way (Linux arch/mips/include/uapi/asm/
 * resource.h). Read as the generic ones, a mips RLIMIT_NPROC (8) set
 * RLIMIT_MEMLOCK, and nothing bounded a fork bomb on the modem. */
#define RLIMIT_NOFILE  5
#define RLIMIT_AS      6
#define RLIMIT_RSS     7
#define RLIMIT_NPROC   8
#define RLIMIT_MEMLOCK 9
#define ARCH_RLIM_INFINITY 0x7fffffffUL

#endif
