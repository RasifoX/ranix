/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_SIGNAL_H
#define ASM_SIGNAL_H

/* Signal numbers as this ABI has them (the generic Linux numbering) */
#define SIGHUP     1
#define SIGINT     2
#define SIGQUIT    3
#define SIGILL     4
#define SIGTRAP    5
#define SIGABRT    6
#define SIGBUS     7
#define SIGFPE     8
#define SIGKILL    9
#define SIGUSR1    10
#define SIGSEGV    11
#define SIGUSR2    12
#define SIGPIPE    13
#define SIGALRM    14
#define SIGTERM    15
#define SIGSTKFLT  16
#define SIGCHLD    17
#define SIGCONT    18
#define SIGSTOP    19
#define SIGTSTP    20
#define SIGTTIN    21
#define SIGTTOU    22
#define SIGURG     23
#define SIGXCPU    24
#define SIGXFSZ    25
#define SIGVTALRM  26
#define SIGPROF    27
#define SIGWINCH   28
#define SIGIO      29
#define SIGPWR     30
#define SIGSYS     31
#define SIGIOT     SIGABRT
#define SIGPOLL    SIGIO
#define SIGSTKFLT_ABI 1   /* the ABI has SIGSTKFLT */

#define ARCH_MINSIGSTKSZ 5120   /* the signal frame alone is 4.7 KB (asm/sigcontext.h) */

/* struct sigaction in the ABI's layout is the kernel's own (sigaction_t:
 * handler, flags, restorer, the first 64 bits of the mask), and so are the
 * SA_ flag values: a plain copy each way */
#define ARCH_SIGACTION_USIZE 32
#define arch_sigaction_in(k, u)  __builtin_memcpy((k), (u), ARCH_SIGACTION_USIZE)
#define arch_sigaction_out(u, k) __builtin_memcpy((u), (k), ARCH_SIGACTION_USIZE)

#endif
