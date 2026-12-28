/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_GDT_H
#define ASM_GDT_H

/* Segment selectors. The user's are part of the ABI: programs compare cs with
 * 0x33 and 0x23 (gdb, Wine), and jump to them. The kernel's own are not. */
#define GDT_NULL       0x00
#define GDT_KCODE      0x08
#define GDT_KDATA      0x10
#define GDT_USER32_CS  0x23   /* index 4: 32-bit code */
#define GDT_USER_DS    0x2B   /* index 5: data and stack, for both */
#define GDT_USER_CS    0x33   /* index 6: 64-bit code. SYSRET counts on this order */
#define GDT_TSS        0x40   /* index 8 and 9: the 64-bit TSS */
#define GDT_TLS_MIN    12     /* index 12-14: the running thread's own (set_thread_area) */
#define GDT_TLS_ENTRIES 3
#define GDT_ENTRIES    16     /* 10-11 an LDT: empty so far */

#ifndef __ASSEMBLER__
#include <uapi/types.h>

void gdt_init(int cpu_id);
void gdt_tls_load(const uint64_t d[GDT_TLS_ENTRIES]);   /* this CPU's thread-local entries. Interrupts off */
void gdt_reload(void);        /* gdt.c: the limits a VM exit changed */

void tss_set_rsp0(uint64_t rsp0);

#define TSS_IO_BITMAP_BYTES 8192   /* 65536 ports */
int  tss_io_prepare(void);   /* arch/x86_64/gdt.c: room for the bitmaps, before a task has one */
void tss_io_bitmap_load(const uint8_t *bits, uint32_t bytes, uint32_t was);   /* arch/x86_64/gdt.c */
struct process;
void io_bitmap_switch(struct process *p);   /* arch/x86_64/ioperm.c */
#endif

#endif
