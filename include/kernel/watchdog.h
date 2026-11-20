/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_WATCHDOG_H
#define KERNEL_WATCHDOG_H

/* Unattended-boot safety net: hardware watchdog plus reset-on-panic.
 * See docs/watchdog_pstore.md. A platform that has none links the do-nothing
 * defaults in kernel/optional.c. */

void watchdog_init(void);        /* cmdline + hardware arm; early, before threads */
void watchdog_start(void);       /* health and pet threads; needs SMP up */
void watchdog_touch(void);       /* boot path: pet as proof of forward progress */
void watchdog_boot_done(void);   /* boot finished: the pet thread takes over */
void watchdog_sleep(void);       /* suspend: halt the hardware timer, stop petting */
void watchdog_wake(void);        /* resume: fresh canaries, the timer runs again */

void panic_reset_begin(const char *msg);  /* first thing in a panic, no locks */
void panic_reset_nested(void);            /* a fault while painting the panic */
void panic_reset_finish(void);            /* banner done: reset, or return to freeze */
int  panic_will_reset(void);

/* Deadline watchdog (drivers/watchdog/wdog_core.c where the platform has one;
 * kernel/optional.c otherwise). */
unsigned wdog_deadline_left(void);
int      wdog_deadline_set(unsigned secs);

#endif
