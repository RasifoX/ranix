/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_SYSCALL_LEGACY_H
#define ASM_SYSCALL_LEGACY_H

/* The generic ABI (aarch64) kept no legacy calls: nothing to add to
 * kernel/syscall.c's dispatch */
#define ARCH_SYSCALL_LEGACY
#define ARCH_SYSCALL_LEGACY_FD_CASES
#define ARCH_SYSCALL_LEGACY_WAIT_CASES

#endif
