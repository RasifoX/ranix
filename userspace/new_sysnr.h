/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The system calls added from Linux 5.1 on (number 424 and up) carry one number
 * on every arch, past the ABI's base: mips o32 counts from 4000. A test that
 * wrote 452 for fchmodat2 asked a mips kernel for an unrelated call (ENOSYS).
 * Names the tests use when the libc headers do not know them yet. */
#ifndef USERSPACE_NEW_SYSNR_H
#define USERSPACE_NEW_SYSNR_H
#include <sys/syscall.h>

#if defined(__mips__)
#define NEW_SYSNR(n) (4000 + (n))
#else
#define NEW_SYSNR(n) (n)
#endif

#ifndef SYS_io_uring_setup
#define SYS_io_uring_setup NEW_SYSNR(425)
#endif
#ifndef SYS_epoll_pwait2
#define SYS_epoll_pwait2 NEW_SYSNR(441)
#endif
#ifndef SYS_fchmodat2
#define SYS_fchmodat2 NEW_SYSNR(452)
#endif

/* futex with libc's struct timespec: on a 32-bit ABI with 64-bit time (musl
 * 1.2: mips o32, i386, arm32) that is futex_time64; plain futex there reads a
 * 32-bit time, and a big-endian 64-bit tv_sec read as one is 0 (the wait timed
 * out at once). 64-bit ABIs have the one futex. */
#ifdef SYS_futex_time64
#define SYS_futex_ts SYS_futex_time64
#else
#define SYS_futex_ts SYS_futex
#endif

/* The time calls on a 32-bit ABI with 64-bit time (musl 1.2: mips o32, i386,
 * arm32): libc's struct timespec is the *_time64 call's, and the headers name
 * only those (the old ones as *_time32). The tests write the plain name. */
#if !defined(SYS_clock_gettime) && defined(SYS_clock_gettime64)
#define SYS_clock_gettime SYS_clock_gettime64
#endif
#if !defined(SYS_clock_getres) && defined(SYS_clock_getres_time64)
#define SYS_clock_getres SYS_clock_getres_time64
#endif
#if !defined(SYS_clock_nanosleep) && defined(SYS_clock_nanosleep_time64)
#define SYS_clock_nanosleep SYS_clock_nanosleep_time64
#endif
#if !defined(SYS_timer_settime) && defined(SYS_timer_settime64)
#define SYS_timer_settime SYS_timer_settime64
#endif
#if !defined(SYS_timerfd_settime) && defined(SYS_timerfd_settime64)
#define SYS_timerfd_settime SYS_timerfd_settime64
#endif
#if !defined(SYS_timerfd_gettime) && defined(SYS_timerfd_gettime64)
#define SYS_timerfd_gettime SYS_timerfd_gettime64
#endif
/* gettimeofday has no 64-bit-time call: the *_time32 one (its timezone, the
 * second argument, is the same struct) */
#if !defined(SYS_gettimeofday) && defined(SYS_gettimeofday_time32)
#define SYS_gettimeofday SYS_gettimeofday_time32
#endif
#if !defined(SYS_settimeofday) && defined(SYS_settimeofday_time32)
#define SYS_settimeofday SYS_settimeofday_time32
#endif
/* the same calls under an ABI's older names (mips o32) */
#if !defined(SYS_newfstatat) && defined(SYS_fstatat64)
#define SYS_newfstatat SYS_fstatat64
#endif
#if !defined(SYS_select) && defined(SYS__newselect)
#define SYS_select SYS__newselect
#endif

#endif
