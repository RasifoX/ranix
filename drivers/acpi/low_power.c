/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * The firmware is told that the machine sleeps with its power on (s2idle): the _DSM of
 * the device PNP0D80, by Intel's "Low Power S0 Idle" document. A laptop's embedded
 * controller then puts out the lights of the keyboard and stops what only somebody
 * awake needs. And how deep the package really slept, by the counters that the LPIT
 * names and those of the processor.
 */
#include <kernel/kprintf.h>
#include <kernel/lib/string.h>
#include <kernel/pci.h>
#include <kernel/sleep.h>
#include <kernel/sync.h>
#include "acpi.h"
#include "osl.h"

enum { SCREEN_OFF = 3, SCREEN_ON, ENTRY, EXIT };

static const uint8_t uuid[16] = { 0xa0, 0x40, 0xeb, 0xc4, 0xd2, 0x6c, 0xe2, 0x11, 0xbc, 0xfd, 0x08, 0x00, 0x20, 0x0c, 0x9a, 0x66 };
static ACPI_HANDLE dev;
static uint32_t has;                /* a bit for each function; bit 0: it was asked */

/* By its name alone: its _STA may ask which system runs, which the firmware learns in an _INI
 * that is not run here, and it would say that there is no such device. */
static ACPI_STATUS named(ACPI_HANDLE h, UINT32 level, void *ctx, void **ret)
{
	static const char id[] = "PNP0D80";
	ACPI_DEVICE_INFO *i;
	int is = 0;
	(void)level; (void)ret;
	if (ACPI_FAILURE(AcpiGetObjectInfo(h, &i))) return AE_OK;
	if (i->Valid & ACPI_VALID_HID && i->HardwareId.String) is = !strcmp(i->HardwareId.String, id);
	if (i->Valid & ACPI_VALID_CID) for (UINT32 k = 0; k < i->CompatibleIdList.Count && !is; k++) is = !strcmp(i->CompatibleIdList.Ids[k].String, id);
	AcpiOsFree(i);
	if (!is) return AE_OK;
	*(ACPI_HANDLE *)ctx = h;
	return AE_CTRL_TERMINATE;
}

/* under osl_one */
static ACPI_STATUS call(int function, ACPI_BUFFER *out)
{
	ACPI_OBJECT a[4] = {
		{ .Buffer = { ACPI_TYPE_BUFFER, sizeof(uuid), (UINT8 *)uuid } },
		{ .Integer = { ACPI_TYPE_INTEGER, 1 } },
		{ .Integer = { ACPI_TYPE_INTEGER, (UINT64)function } },
		{ .Package = { ACPI_TYPE_PACKAGE, 0, NULL } },
	};
	ACPI_OBJECT_LIST l = { 4, a };
	return AcpiEvaluateObject(dev, (char *)"_DSM", &l, out);
}

static void look(void)
{
	ACPI_BUFFER b = { ACPI_ALLOCATE_BUFFER, NULL };
	has = 1;
	AcpiWalkNamespace(ACPI_TYPE_DEVICE, ACPI_ROOT_OBJECT, ACPI_UINT32_MAX, named, NULL, &dev, NULL);
	if (!dev || ACPI_FAILURE(call(0, &b))) return;
	const ACPI_OBJECT *o = b.Pointer;
	if (o && o->Type == ACPI_TYPE_BUFFER)
		for (UINT32 i = 0; i < 4 && i < o->Buffer.Length; i++) has |= (uint32_t)o->Buffer.Pointer[i] << (8 * i);
	AcpiOsFree(b.Pointer);
	kprintf(KERN_INFO "acpi: the firmware is told of a sleep, functions 0x%x\n", has);
}

static int tell(int function)
{
	return has >> function & 1 && ACPI_FAILURE(call(function, NULL)) ? 1 << function : 0;
}

/* ---- how deep ---- */

#define COUNTERS 5
static const struct { uint32_t msr; const char *name; } state[COUNTERS] = {
	{ 0x60D, "C2" }, { 0x3F9, "C6" }, { 0x630, "C8" }, { 0x631, "C9" }, { 0x632, "C10" },
};
static uint64_t before[COUNTERS + 2];

static uint64_t msr(uint32_t r)
{
	uint32_t lo, hi;
	__asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(r));
	return (uint64_t)hi << 32 | lo;
}

/* The counters now. An LPIT with a counter in a register is what says that the
 * processor has those of its package; without one there is nothing to read. */
static int counters(uint64_t v[COUNTERS + 2], uint64_t *hz)
{
	ACPI_TABLE_HEADER *t;
	int package = 0;
	v[COUNTERS] = *hz = 0;
	if (ACPI_FAILURE(AcpiGetTable((char *)ACPI_SIG_LPIT, 1, &t))) return 0;
	for (uint32_t at = sizeof(*t); at + sizeof(ACPI_LPIT_NATIVE) <= t->Length; ) {
		const ACPI_LPIT_NATIVE *e = (const void *)((const uint8_t *)t + at);
		if (e->Header.Length < sizeof(ACPI_LPIT_HEADER)) break;
		at += e->Header.Length;
		if (e->Header.Type != ACPI_LPIT_TYPE_NATIVE_CSTATE || e->Header.Flags & (ACPI_LPIT_STATE_DISABLED | ACPI_LPIT_NO_COUNTER)) continue;
		if (e->ResidencyCounter.SpaceId == ACPI_ADR_SPACE_FIXED_HARDWARE && e->ResidencyCounter.Address == 0x632) package = 1;
		if (e->ResidencyCounter.SpaceId == ACPI_ADR_SPACE_SYSTEM_MEMORY && e->CounterFrequency) {
			UINT64 x = 0;
			if (ACPI_SUCCESS(AcpiOsReadMemory(e->ResidencyCounter.Address, &x, 32))) { v[COUNTERS] = x; *hz = e->CounterFrequency; }
		}
	}
	for (int i = 0; package && i < COUNTERS; i++) v[i] = msr(state[i].msr);
	v[COUNTERS + 1] = __builtin_ia32_rdtsc();
	return package;
}

/* in: the devices sleep, the processors do not yet; out: before the first device wakes */
void acpi_low_power(int in)
{
	uint64_t now[COUNTERS + 2], hz;
	int failed = 0;
	if (!osl_running()) return;
	mutex_lock(&osl_one);
	if (!has) look();
	if (in) {
		failed = tell(SCREEN_OFF) | tell(ENTRY);
		counters(before, &hz);
	} else {
		if (counters(now, &hz)) {
			uint64_t all = now[COUNTERS + 1] - before[COUNTERS + 1];
			kprintf(KERN_INFO "acpi: of the sleep the package spent");
			for (int i = 0; i < COUNTERS && all > 1000; i++)
				kprintf(KERN_CONT " %u%% in %s%s", (unsigned)((now[i] - before[i]) / (all / 100)), state[i].name, i < COUNTERS - 1 ? "," : "");
			if (hz) kprintf(KERN_CONT "; the whole platform was off for %lu ms", (unsigned long)((uint64_t)(uint32_t)(now[COUNTERS] - before[COUNTERS]) * 1000 / hz));
			kprintf(KERN_CONT "\n");
		}
		failed = tell(EXIT) | tell(SCREEN_ON);
	}
	mutex_unlock(&osl_one);
	if (failed) kprintf(KERN_WARN "acpi: the firmware's own part of the %s failed (0x%x)\n", in ? "sleep" : "waking", failed);
}
