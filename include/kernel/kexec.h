/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kexec: start another kernel from this one, without the firmware (Linux
 * kexec_load(2) and reboot(LINUX_REBOOT_CMD_KEXEC)). */
#ifndef KERNEL_KEXEC_H
#define KERNEL_KEXEC_H
#include <uapi/types.h>

#define KEXEC_MAX_SEGMENTS 16
#define LINUX_REBOOT_CMD_KEXEC 0x45584543u

/* One segment as the kernel keeps it: its destination and the pages that
 * hold its bytes (none of them inside any segment's destination). */
typedef struct {
	uint64_t  mem;        /* physical destination, page aligned */
	uint64_t  memsz;      /* page multiple */
	uint64_t *pages;      /* memsz / PAGE_SIZE physical pages, in order */
} kexec_seg_t;

typedef struct {
	uint64_t    entry;
	int         nseg;
	kexec_seg_t seg[KEXEC_MAX_SEGMENTS];
} kexec_image_t;

long sys_kexec_load(unsigned long entry, unsigned long nr, const void *segs, unsigned long flags);
long sys_kexec_file_load(int kernel_fd, int initrd_fd, unsigned long cmdline_len,
                         const char *cmdline, unsigned long flags);
int  kexec_loaded(void);
/* reboot(KEXEC): -EINVAL with nothing loaded, -ENOSYS where the arch cannot */
long kexec_execute(void);
/* before anything is shut: 0 when kexec_execute can go on, else why not */
long kexec_prepare(void);

/* What must be quiet before another kernel takes the machine (DMA running,
 * a device writing into memory the new kernel owns). Run with IRQs off. */
void kexec_quiesce_register(void (*fn)(void));
void kexec_quiesce_run(void);            /* a restart and a power-off need the same */

/* arch: may this arch start a kernel at all; may mem..mem+len be one's
 * destination; jump (does not return). Weak defaults say no. */
int  arch_kexec_supported(void);
int  arch_kexec_prepare(const kexec_image_t *img);
void arch_kexec_stop_cpus(void);
int  arch_kexec_dest_ok(uint64_t mem, uint64_t len);
void arch_kexec_jump(const kexec_image_t *img) __attribute__((noreturn));

#endif
