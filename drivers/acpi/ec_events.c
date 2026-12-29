/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * What the embedded controller has to say (ACPI specification, 12.3): it sets a bit, is
 * asked for a number, and the method _Qxx of that number tells a device by a Notify. On
 * many laptops the power button and the lid come this way and no other, and a battery
 * says that it changed. Nobody asked, so an HP Victus slept and its button did nothing.
 *
 * Asked ten times a second by the battery's thread, the only one that runs methods. The
 * SCI that announces an event is not taken. Asleep (arch/x86_64/sleep.c) no method can
 * run: the numbers whose method tells the power button are known from the start.
 */
#include <asm/io.h>
#include <kernel/errno.h>
#include <kernel/hal.h>
#include <kernel/input.h>
#include <kernel/kprintf.h>
#include <kernel/lib/string.h>
#include <kernel/power_supply.h>
#include <kernel/sleep.h>
#include <kernel/work.h>
#include "acpi.h"
#include "accommon.h"
#include "acnamesp.h"
#include "osl.h"
#include "ec_query.h"

static uint8_t port_in(uint16_t p) { return inb(p); }
static void port_out(uint16_t p, uint8_t v) { outb(p, v); }
static void port_pause(void) { uint64_t end = arch_mono_ns() + 5000; while (arch_mono_ns() < end) cpu_relax(); }

static ecq_io_t io = { port_in, port_out, port_pause, 0, 0 };
static ACPI_HANDLE ec, button, lid;
static uint8_t wakes[256];                  /* numbers whose method tells the button */
static int started, changed, failures;
static int lid_was = -1;
static volatile int asleep, parked, lid_again;

/* 1 open, 0 shut, -1 no answer */
static int lid_ask(void)
{
	ACPI_OBJECT o;
	ACPI_BUFFER b = { sizeof(o), &o };
	if (!lid || ACPI_FAILURE(AcpiEvaluateObjectTyped(lid, (char *)"_LID", NULL, &b, ACPI_TYPE_INTEGER))) return -1;
	return o.Integer.Value != 0;
}

static void lid_look(void)
{
	int v = lid_ask();
	if (v < 0 || v == lid_was) return;
	input_lid_switch_add(!v);           /* its device, once, in the state it is in */
	if (lid_was >= 0) {
		kprintf(KERN_INFO "acpi: lid %s\n", v ? "open" : "closed");
		input_report_switch(SW_LID, !v);
	}
	lid_was = v;
	power_lid_set(v);
}

static void told(ACPI_HANDLE dev, UINT32 value, void *ctx)
{
	(void)ctx;
	if (!started) return;                   /* from before: nobody waits for it any more */
	if (dev == button) { if (value == 0x80) acpi_power_pressed(); }   /* 0x02: it has woken the machine */
	else if (dev == lid) lid_again = 1;     /* asked when this method has ended: one at a time runs */
	else changed = 1;                       /* a battery, or what it may depend on */
}

static ACPI_STATUS device(ACPI_HANDLE h, UINT32 level, void *ctx, void **ret)
{
	(void)level; (void)ret;
	*(ACPI_HANDLE *)ctx = h;
	return AE_CTRL_TERMINATE;
}

static void wake_numbers(void)
{
	char name[5] = { 0 }, q[5];
	ACPI_BUFFER b = { sizeof(name), name };
	if (!button || ACPI_FAILURE(AcpiGetName(button, ACPI_SINGLE_NAME, &b))) return;
	for (int i = 1; i < 256; i++) {
		ACPI_HANDLE h;
		q[0] = '_'; q[1] = 'Q'; q[2] = "0123456789ABCDEF"[i >> 4]; q[3] = "0123456789ABCDEF"[i & 15]; q[4] = 0;
		if (ACPI_FAILURE(AcpiGetHandle(ec, q, &h))) continue;
		ACPI_OPERAND_OBJECT *o = AcpiNsGetAttachedObject((ACPI_NAMESPACE_NODE *)h);
		if (o && o->Common.Type == ACPI_TYPE_METHOD)
			wakes[i] = (uint8_t)aml_notifies(o->Method.AmlStart, o->Method.AmlLength, name);
	}
}

static int events_suspend(int kind)
{
	(void)kind;
	parked = 0;
	asleep = 1;
	for (int i = 0; i < 500 && !parked; i++) ksleep_ms(10);   /* a method may be asleep for seconds */
	if (parked) return 0;
	asleep = 0;                             /* it holds the controller: nothing could wake the machine */
	return -EBUSY;
}
static void events_resume(int kind)
{
	(void)kind;
	lid_again = 1;
	asleep = 0;
}
static pm_ops_t events_pm = { .name = "acpi_ec", .suspend = events_suspend, .resume = events_resume };

/* The controller is asked while the machine sleeps, for no interrupt tells of it. */
int acpi_ec_listens(void) { return started; }

/* 0 when there is a controller that can be asked. Its device: path by the ECDT, or dev. */
int acpi_ec_events_start(const char *path, ACPI_HANDLE dev)
{
	int stale = 0;
	if (casper_ec_board()) return -1;       /* drivers/platform asks that one */
	if (!osl_ec_get(&io.data, &io.ctl) ) return -1;
	ec = dev;
	if (path && ACPI_FAILURE(AcpiGetHandle(NULL, (char *)path, &ec))) ec = NULL;
	if (!ec) AcpiGetDevices((char *)"PNP0C09", device, &ec, NULL);       /* a table that names it wrongly, or not at all */
	if (!ec) { kprintf(KERN_WARN "acpi: the controller %s is no device: no events from it\n", path ? path : ""); return -1; }
	AcpiGetDevices((char *)"PNP0C0C", device, &button, NULL);
	AcpiGetDevices((char *)"PNP0C0D", device, &lid, NULL);
	if (ACPI_FAILURE(AcpiInstallNotifyHandler(ACPI_ROOT_OBJECT, ACPI_ALL_NOTIFY, told, NULL))) { kprintf(KERN_WARN "acpi: nobody can be told of events\n"); return -1; }
	/* Of what the firmware handled until now only the controller's events have a taker here:
	 * the GPEs with a method of their own (_Lxx: wakeups, hot plugging) are not enabled */
	if (acpi_take_events()) kprintf(KERN_WARN "acpi: the firmware keeps the events to itself\n");
	AcpiExecuteRegMethods(ec, ACPI_ADR_SPACE_EC);    /* it is told that somebody listens (_REG) */
	wake_numbers();
	while (stale < 32 && ecq_next(&io) > 0) stale++;
	started = 1;
	lid_look();
	pm_register(&events_pm);
	kprintf(KERN_INFO "acpi: the controller is asked for events: power button %s, lid %s\n",
	        button ? "yes" : "no", lid_was < 0 ? "no" : lid_was ? "open" : "closed");
	return 0;
}

/* One look: what is waiting is told. 1 when a battery may have changed. */
int acpi_ec_events_look(void)
{
	char q[5];
	while (asleep) { parked = 1; ksleep_ms(50); }      /* no method runs until the machine is awake again */
	mutex_lock(&osl_one);
	static uint64_t next_try;               /* one that has been silent for long is asked every 5 s */
	for (int i = 0; i < 16 && (failures < 10 || kernel_ticks >= next_try); i++) {
		UINT32 held;
		if (ACPI_FAILURE(AcpiAcquireGlobalLock(1000, &held))) break;    /* the firmware is at it */
		int n = ecq_next(&io);
		AcpiReleaseGlobalLock(held);
		if (n < 0) {
			if (failures < 10 && ++failures == 10) kprintf(KERN_WARN "acpi: the controller does not say its events, asked only every 5 s now\n");
			next_try = kernel_ticks + 5 * TIMER_HZ;
			break;
		}
		if (!n) break;
		failures = 0;
		q[0] = '_'; q[1] = 'Q'; q[2] = "0123456789ABCDEF"[n >> 4]; q[3] = "0123456789ABCDEF"[n & 15]; q[4] = 0;
		AcpiEvaluateObject(ec, q, NULL, NULL);      /* not every number has a method */
	}
	if (lid_again) { lid_again = 0; lid_look(); }
	int r = changed;
	changed = 0;
	mutex_unlock(&osl_one);
	return r;
}

/* From the sleep, interrupts off and every thread at rest: was it the power button? */
int acpi_ec_woken(void)
{
	if (!started || !parked) return 0;
	for (int i = 0; i < 16; i++) {
		int n = ecq_next(&io);
		if (n <= 0) return 0;
		if (wakes[n]) return 1;
		changed = 1;
	}
	return 0;
}
