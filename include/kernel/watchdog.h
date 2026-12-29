/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_WATCHDOG_H
#define KERNEL_WATCHDOG_H

#include <uapi/types.h>

/* Unattended-boot safety net: hardware watchdog plus reset-on-panic.
 * See docs/watchdog_pstore.md. A platform that has none links the do-nothing
 * defaults in kernel/optional.c. */

/* The hard lockup detector's proof of life for this CPU, as good as a tick: for a
 * wait that judges by itself how long is too long (kernel/sync.c). */
void nmi_watchdog_touch(void);

void watchdog_init(void);        /* cmdline + hardware arm; early, before threads */
void watchdog_start(void);       /* health and pet threads; needs SMP up */
void watchdog_touch(void);       /* boot path: pet as proof of forward progress */
void watchdog_boot_done(void);   /* boot finished: the pet thread takes over */
void watchdog_sleep(void);       /* suspend: halt the hardware timer, stop petting */
void watchdog_off(void);         /* the last act before a power-off or kexec */
void watchdog_over_reset(void);  /* before a reset: off, or ranix.resetwd=SECONDS to go */
void watchdog_wake(void);        /* resume: fresh canaries, the timer runs again */

void panic_reset_begin(const char *msg);  /* first thing in a panic, no locks */
void panic_reset_nested(void);            /* a fault while painting the panic */
void panic_reset_finish(void);            /* banner done: reset, or return to freeze */
int  panic_will_reset(void);

/* A hardware watchdog timer, programmed in seconds (the driver rounds to what
 * its hardware holds), under the policy of drivers/watchdog/wdog_core.c: only a
 * machine whose every CPU still dispatches gets a pet. The board names its own
 * (board_watchdog; NULL where there is none). asked: the cmdline set
 * ranix.watchdog; unasked, only a board whose loader leaves its timer running
 * returns it (and nothing is probed), to be armed for default_secs. counter:
 * what is left of the countdown, to see that it counts; NULL skips that check. */
typedef struct {
	const char *name;
	unsigned    max_secs;
	unsigned    default_secs;
	int       (*start)(unsigned secs);      /* 0 = counting down */
	void      (*pet)(void);
	void      (*halt)(void);                /* stop counting (suspend); start again after */
	void      (*set_secs)(unsigned secs);   /* reprogram a running timer and reload */
	unsigned  (*counter)(void);
	int         fired_last_boot;
} wdog_hw_t;
const wdog_hw_t *board_watchdog(int asked);   /* probes; NULL: no hardware timer */

/* the clock canaries age by (independent of the tick where the arch can: x86's
 * HPET), and a short busy wait for the panic delay with IRQs off */
uint64_t arch_wdog_ns(void);
void     arch_wdog_delay_us(void);
/* ranix.wdtest=stack: run on a stack pointer that cannot be pushed to */
void     arch_wdtest_bad_stack(void) __attribute__((noreturn));

/* Deadline watchdog (drivers/watchdog/wdog_core.c where the platform has one;
 * kernel/optional.c otherwise). */
unsigned wdog_deadline_left(void);
int      wdog_deadline_set(unsigned secs);

/* NMIs per CPU from the hard lockup detector, -1 when the arch has none or it
 * is off (/proc/interrupts' NMI row) */
int nmi_watchdog_counts(uint32_t *out, int max);

/* This CPU is about to wait with interrupts off on purpose, for as long as it
 * takes (parked for a sleep, asleep itself, holding a panic on the screen): the
 * lockup detector leaves it alone until cpu_watch, which starts it afresh. Both
 * with interrupts off. Every such wait goes between the two; a panic's has no end. */
void cpu_unwatch(void);
void cpu_watch(void);
void softlockup_fresh(void);     /* its part for the soft lockup report, this CPU */

#endif
