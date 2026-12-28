/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Time for the USB host controller drivers' waits and timeouts: the kernel's
 * measured clock (calibrated TSC, else HPET), else its timer tick. They counted
 * raw TSC cycles at an assumed 3 GHz, so a "50 ms" port reset was 60 ms on the
 * G31's 2.5 GHz E5200 and would be 150 ms on a 1 GHz board: an assumption about
 * the machine where the machine can be asked. */
#ifndef DRIVERS_USB_USB_TIME_H
#define DRIVERS_USB_USB_TIME_H

#include <uapi/types.h>
#include <kernel/hal.h>
#include <kernel/time.h>
#include <kernel/board.h>

#define USB_NS_PER_MS 1000000ULL

static inline uint64_t usb_now(void)
{
	uint64_t ns = arch_mono_ns();
	return ns ? ns : (uint64_t)kernel_ticks * (1000000000ULL / TIMER_HZ);
}

/* The time since t. None when the clock is before t: a wait that moved to a CPU whose
 * counter was behind took the difference for hundreds of years, and a good transfer
 * for a lost one. */
static inline uint64_t usb_since(uint64_t t)
{
	uint64_t now = usb_now();
	return now > t ? now - t : 0;
}

#endif
