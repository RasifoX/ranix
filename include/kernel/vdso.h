/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_VDSO_H
#define KERNEL_VDSO_H

/* The vDSO image mapped into every process, and its time page (vvar). */

#include <uapi/types.h>
#include <kernel/mm/vm.h>

extern uint32_t vdso_timens_used;   /* once set, monotonic clocks take the syscall */

void vdso_init(void);
int  vdso_map(vm_space_t *vs);         /* 0 or -ENOMEM */
uint64_t vdso_page(uint64_t off);      /* the page at off in a VMA_VDSO region: vvar, then the image; 0: past it */
void vdso_sleep(int asleep);        /* kernel/suspend.c: vDSO takes the syscall while asleep */
void vdso_time_changed(void);       /* refresh the vvar after a clock step */
uint64_t vdso_sigreturn(const vm_space_t *vs);   /* user address of the image's signal trampoline, 0 where it has none */
/* pa is the vvar page: read-only in every space, never written from user space */
int  vdso_vvar_page(uint64_t pa);

#endif
