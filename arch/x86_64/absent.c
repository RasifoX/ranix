/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The PC's side of what a configuration can leave out (kernel/absent.c). */
#include <asm/kvm.h>
#include <asm/sleep.h>
#include <drivers/gpu/nvidia/nv_probe.h>
#include <drivers/gpu/nvidia/nv_rm.h>
#include <drivers/platform/casper_ec.h>
#include <drivers/platform/casper_power.h>
#include <kernel/sleep.h>

#define WEAK __attribute__((weak))

/* KVM */
WEAK void kvm_init(void) {}
WEAK void vmx_cpu_reset(int cpu) { (void)cpu; }
WEAK void vmx_cpu_leave(int cpu) { (void)cpu; }

/* SUSPEND: nobody freezes the tick or parks a CPU */
WEAK volatile int sleep_frozen, sleep_timer_fired;
WEAK void arch_sleep_init(void) {}
WEAK void sleep_park_handler(void) {}

/* NVIDIA_RM */
WEAK void nv_rm_init(void) {}

/* NVIDIA_PROBE */
WEAK void nv_probe_init(void) {}

/* LAPTOP */
WEAK void casper_power_init(void) {}
WEAK int  casper_ec_board(void) { return 0; }
WEAK void ec_events_kick(void) {}
WEAK void ec_events_use_sci(void) {}
