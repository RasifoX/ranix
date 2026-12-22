/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_TIME_H
#define KERNEL_TIME_H

/* Kernel time in one place. kernel_ticks counts timer interrupts since boot at
 * TIMER_HZ (board.h); mono_ns() is CLOCK_MONOTONIC in nanoseconds; the wall
 * clock is read from and written to the board's RTC. */

#include <uapi/types.h>
#include <kernel/board.h>

/* the ABI's, 64-bit fields everywhere (a 32-bit ABI's own are in syscall_time32.c) */
typedef struct { int64_t tv_sec; int64_t tv_nsec; } linux_timespec_t;
typedef struct { int64_t tv_sec; int64_t tv_usec; } linux_timeval_t;

extern volatile uint64_t kernel_ticks;           /* kernel/sched.c */
extern uint64_t tick_step;                       /* by how many the last tick moved it */
/* in a tick's callback: whether a multiple of n has gone by with this tick */
static inline int tick_every(unsigned n) { return kernel_ticks % n < tick_step; }

int32_t clock_tai_offset(void);                  /* CLOCK_TAI - CLOCK_REALTIME in s, as adjtimex set it */
uint64_t mono_ns(void);                          /* kernel/sys/syscall_proc.c */
void ranix_monotime(int64_t *sec, int64_t *nsec);
void ranix_walltime(int64_t *sec, int64_t *nsec);
/* monotonic and wall time at one monotonic instant (ns), without reading the clock again */
void ranix_times_at(uint64_t mono_ns, int64_t *msec, int64_t *mnsec, int64_t *rsec, int64_t *rnsec);

void    rtc_init(void);                          /* read the RTC into the wall clock */
int64_t arch_rtc_read(void);                     /* board code: RTC as Unix seconds */
void    arch_rtc_write(int64_t epoch_sec);

struct timer_turn;
uint64_t timerfd_run_due(uint64_t now_ns, struct timer_turn *turn);   /* kernel/sys/syscall_event.c: fire due timerfds, next end or ~0 */

#endif
