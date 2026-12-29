/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KPRINTF_H
#define KPRINTF_H

#include <uapi/types.h>
#include <asm/context.h>

/* Level tags: the first thing in a kprintf format, kprintf(KERN_INFO "mm: ...").
 * Levels are small numbers, lower is graver; ranix.loglevel=N puts messages of
 * level N and graver on the console, every message goes to the ring. */
#define KLOG_TAG     '\x7f'
#define KLOG_CRIT    0       /* what a program calls critical or worse in /dev/kmsg */
#define KLOG_ERR     1
#define KLOG_WARN    2
#define KLOG_INFO    3
#define KLOG_DEBUG   4

#define KERN_CRIT    "\x7f" "0"
#define KERN_ERR     "\x7f" "1"
#define KERN_WARN    "\x7f" "2"
#define KERN_INFO    "\x7f" "3"
#define KERN_DEBUG   "\x7f" "4"
#define KERN_CONT    "\x7f" "c"   /* the rest of a line a previous call began */

void   kprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void   klog_setup(void);           /* once the command line is known */
void   klog_grow(void);            /* once the page allocator runs: a ring sized by the RAM */
void   klog_set_console_level(int level);
int    klog_get_console_level(void);
int    klog_level_from_linux(int n);     /* Linux console_loglevel (1-8) to a KLOG_ level */
int    klog_level_to_linux(int level);
void   kpanic(const char *msg) __attribute__((noreturn));
/* a line for the next panic screen, below "stop" (a boot stop says what it looked for) */
void   kpanic_note(const char *line);
/* the next panic screen also gets the last lines of the console and of the log */
void   kpanic_wants_last_words(void);
void   panic_report(const char *msg, arch_context_t *ctx) __attribute__((noreturn));
/* The panic screen's arch parts (arch/<arch>/exceptions.c): keep the fault
 * registers, decode the fault, print the register file. */
void   arch_panic_snapshot(void);
void   arch_panic_fault(arch_context_t *ctx, uint64_t sp, int compact, int tiny);
void   arch_panic_registers(arch_context_t *ctx, int tiny);
/* a fault address and access kind read in human terms (kernel/kprintf.c) */
void   panic_fault_detail(uint64_t fa, uint64_t sp, int is_write,
                          int is_perm, int is_fetch, int compact, int tiny);
void   kprintf_set_fb(void);
void   kprintf_flush(void);
size_t kprintf_read_log(char *dst, size_t max);
/* syslog(2): the newest max bytes logged since the last clear; clear: then
 * clear (READ_CLEAR, or with dst NULL, CLEAR). kprintf_syslog_len: their size. */
size_t kprintf_read_syslog(char *dst, size_t max, int clear);
size_t kprintf_syslog_len(void);
size_t kprintf_log_len(void);
uint64_t kprintf_log_total(void);
long   kprintf_read_line(uint64_t *pos, char *dst, size_t max, uint64_t *seq);   /* /dev/kmsg; seq: the line's record number */
int    kprintf_line_ready(uint64_t pos);   /* /dev/kmsg poll: 1 a line, 2 overrun, 0 none */
struct poll_src;
struct poll_src *kprintf_poll_src(void);   /* told of each line (kernel/poll.h) */

/* /proc/sys/kernel/dmesg_restrict (procfs.c): when set, only a privileged task
 * may read the kernel log ring; the boot log carries addresses and device
 * details useful to an attacker. Writes (logging) stay open. */
extern int dmesg_restrict;
void klog_pstore_beat(uint64_t ticks);

/* Called where arch_smp_stop_others lands: when another CPU has panicked this
 * one halts for good, otherwise nothing happens. */
void kpanic_stop_check(void);

#endif
