/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_SIGNAL_H
#define ASM_SIGNAL_H

/* sigset_t is 128 signals on mips (_NSIG 128): 16 bytes, which musl and glibc
 * pass as sigsetsize (include/kernel/sigset.h) */
#define ARCH_SIGSET_BYTES 16

/* siginfo_t on mips o32: si_code before si_errno, the union after three ints
 * (12 bytes, not 16), pointers and sigval 4 bytes (kernel/signal.c) */
#define ARCH_SI_CODE_OFF  4
#define ARCH_SI_ERRNO_OFF 8
#define ARCH_SI_UNION_OFF 12

/* sigprocmask's how: 1, 2, 3 here (0, 1, 2 generic); a mips SIG_BLOCK read as
 * the generic SIG_UNBLOCK let every "blocked" signal through */
#define SIG_BLOCK_ABI   1
#define SIG_UNBLOCK_ABI 2
#define SIG_SETMASK_ABI 3

/* si_code for a POSIX timer's signal: -3 here, -2 generic (SI_ASYNCIO and
 * SI_MESGQ trade places with it) */
#define SI_TIMER_ABI (-3)

/* stack_t: ss_sp, ss_size, then ss_flags here (generic: sp, flags, size) */
#define ARCH_STACK_T_SIZE_FIRST 1

/* Signal numbers as MIPS numbers them (Linux arch/mips uapi signal.h): SIGBUS
 * 10, SIGCHLD 18, SIGSTOP 23... and no SIGSTKFLT */
#define SIGHUP     1
#define SIGINT     2
#define SIGQUIT    3
#define SIGILL     4
#define SIGTRAP    5
#define SIGABRT    6
#define SIGEMT     7
#define SIGFPE     8
#define SIGKILL    9
#define SIGBUS     10
#define SIGSEGV    11
#define SIGSYS     12
#define SIGPIPE    13
#define SIGALRM    14
#define SIGTERM    15
#define SIGUSR1    16
#define SIGUSR2    17
#define SIGCHLD    18
#define SIGPWR     19
#define SIGWINCH   20
#define SIGURG     21
#define SIGIO      22
#define SIGSTOP    23
#define SIGTSTP    24
#define SIGCONT    25
#define SIGTTIN    26
#define SIGTTOU    27
#define SIGVTALRM  28
#define SIGPROF    29
#define SIGXCPU    30
#define SIGXFSZ    31
#define SIGIOT     SIGABRT
#define SIGPOLL    SIGIO
#define SIGSTKFLT  0           /* none on MIPS: 0 never matches a real signal */
#define SIGSTKFLT_ABI 0

/* struct sigaction as o32 lays it out: unsigned sa_flags, the handler, then
 * the mask (we keep its first 64 bits); no restorer. SA_SIGINFO is 8 and
 * SA_NOCLDWAIT 0x10000 here (4 and 2 generic); the rest agree. */
#define ARCH_SIGACTION_USIZE 16
void arch_sigaction_in(void *k, const void *u);
void arch_sigaction_out(void *u, const void *k);

#endif
