/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Batteries and the mains adapter as the machine's own ACPI methods tell them: a
 * device with _BST is a battery, one with _PSR the adapter (ACPI specification,
 * chapter 10). They appear under the firmware's names in /sys/class/power_supply.
 *
 * Off unless ranix.acpi_battery=1: it runs the firmware's methods (osl.c says what
 * they may touch), and _BIX asks many embedded controllers a question, by a write.
 */
#include <kernel/cmdline.h>
#include <kernel/kprintf.h>
#include <kernel/lib/string.h>
#include <kernel/power_supply.h>
#include <kernel/work.h>
#include <kernel/init.h>
#include "acpi.h"
#include "accommon.h"
#include "acinterp.h"
#include "osl.h"

#define POLL_MS   15000
#define EVENT_MS  100                     /* how late the power button may be */
#define SUPPLIES  6
#define TRIES     3                       /* then only every 20th time: a method may take a second to fail */
#define UNKNOWN   0xFFFFFFFFu               /* ACPI's word for it */

typedef struct {
	ACPI_HANDLE h;
	ps_t        ps;
	int         listed;
	int         energy;                 /* mWh and mW, not mAh and mA */
	int         asked;                  /* how often for the next two, in vain */
	uint32_t    full, design;           /* UNKNOWN: ask again */
} supply_t;
static supply_t sup[SUPPLIES];
static int nsup;

/* The numbers of the package a method returns, UNKNOWN for what is no number: how many, -1 */
static int numbers(ACPI_HANDLE h, const char *method, uint32_t *v, int max)
{
	ACPI_BUFFER b = { ACPI_ALLOCATE_BUFFER, NULL };
	if (ACPI_FAILURE(AcpiEvaluateObject(h, (char *)method, NULL, &b)) || !b.Pointer) return -1;
	const ACPI_OBJECT *o = b.Pointer;
	int n = -1;
	if (o->Type == ACPI_TYPE_INTEGER) { v[0] = (uint32_t)o->Integer.Value; n = 1; }
	else if (o->Type == ACPI_TYPE_PACKAGE)
		for (n = 0; n < max && n < (int)o->Package.Count; n++) {
			const ACPI_OBJECT *e = &o->Package.Elements[n];
			v[n] = e->Type == ACPI_TYPE_INTEGER ? (uint32_t)e->Integer.Value : UNKNOWN;
		}
	AcpiOsFree(b.Pointer);
	return n;
}

static int has(ACPI_HANDLE h, const char *name)
{
	ACPI_HANDLE x;
	return ACPI_SUCCESS(AcpiGetHandle(h, (char *)name, &x));
}

static ACPI_STATUS found(ACPI_HANDLE h, UINT32 level, void *ctx, void **ret)
{
	(void)level; (void)ctx; (void)ret;
	int bat = has(h, "_BST");
	if ((!bat && !has(h, "_PSR")) || nsup == SUPPLIES) return AE_OK;
	supply_t *s = &sup[nsup++];
	ACPI_BUFFER b = { sizeof(s->ps.name), s->ps.name };
	s->h = h;
	s->ps.type = bat ? PS_BATTERY : PS_MAINS;
	s->full = s->design = UNKNOWN;
	if (ACPI_FAILURE(AcpiGetName(h, ACPI_SINGLE_NAME, &b))) nsup--;
	return AE_OK;
}

static long micro(uint32_t milli) { return milli == UNKNOWN ? PS_UNSET : (long)milli * 1000; }

static void ask_battery(supply_t *s)
{
	ps_t *p = &s->ps;
	uint32_t v[20], there = 0x1F;
	if (has(s->h, "_STA") && numbers(s->h, "_STA", v, 1) == 1) there = v[0];
	if (!(there & 0x10)) {                  /* taken out */
		if (s->listed) power_supply_remove(p->name);
		s->listed = 0;
		s->full = s->design = UNKNOWN;
		s->asked = 0;
		return;
	}
	if ((s->full == UNKNOWN || !s->full) && (s->asked++ < TRIES || s->asked % 20 == 0)) {
		int x = has(s->h, "_BIX"), n = numbers(s->h, x ? "_BIX" : "_BIF", v, 20);
		if (n >= 4 + x) {               /* _BIX has its revision in front */
			s->energy = v[x] == 0;
			s->design = v[x + 1];
			s->full = v[x + 2];
		}
	}
	int n = numbers(s->h, "_BST", v, 4);
	p->present = 1;
	p->energy = s->energy;
	p->design = micro(s->design);
	p->full = micro(s->full);
	p->status = PS_ST_UNKNOWN;
	p->now = p->voltage_now = p->current_now = PS_UNSET;
	p->capacity = -1;
	if (n == 4) {
		int full = v[2] != UNKNOWN && s->full != UNKNOWN && s->full && v[2] >= s->full;
		p->status = v[0] & 1 ? PS_ST_DISCHARGING : v[0] & 2 ? PS_ST_CHARGING : full ? PS_ST_FULL : PS_ST_NOT_CHARGING;
		p->capacity_level_critical = v[0] >> 2 & 1;
		p->voltage_now = micro(v[3]);
		/* the unit is told with the full charge, and some firmware scales by it too:
		 * without that answer these two numbers mean nothing */
		int unit = s->full != UNKNOWN && s->full;
		if (!unit) v[1] = v[2] = UNKNOWN;
		p->now = micro(v[2]);
		if (v[1] != UNKNOWN && !s->energy) p->current_now = micro(v[1]);
		else if (v[1] != UNKNOWN && v[3] != UNKNOWN && v[3]) p->current_now = (long)((uint64_t)v[1] * 1000000 / v[3]);
		if (v[2] != UNKNOWN && s->full != UNKNOWN && s->full)
			p->capacity = full ? 100 : (int)((uint64_t)v[2] * 100 / s->full);
	}
	power_supply_set(p);
	s->listed = 1;
}

static void ask(supply_t *s)
{
	uint32_t v;
	if (s->ps.type == PS_BATTERY) { ask_battery(s); return; }
	if (numbers(s->h, "_PSR", &v, 1) != 1) return;
	s->ps.online = v == 1;
	power_supply_set(&s->ps);
}

/* The controller's ports, where the firmware says them before any method runs */
static const char *ec_path;                 /* the controller's device, by the ECDT */

static void find_ec(void)
{
	ACPI_TABLE_HEADER *t;
	if (ACPI_FAILURE(AcpiGetTable((char *)ACPI_SIG_ECDT, 1, &t)) || t->Length < sizeof(ACPI_TABLE_ECDT)) return;
	const ACPI_TABLE_ECDT *e = (const ACPI_TABLE_ECDT *)t;
	if (e->Data.SpaceId == ACPI_ADR_SPACE_SYSTEM_IO && e->Control.SpaceId == ACPI_ADR_SPACE_SYSTEM_IO &&
	    e->Data.Address && e->Data.Address < 0x10000 && e->Control.Address && e->Control.Address < 0x10000)
	{
		osl_ec_ports((uint16_t)e->Data.Address, (uint16_t)e->Control.Address);
		uint32_t n = t->Length - (uint32_t)ACPI_OFFSET(ACPI_TABLE_ECDT, Id);
		for (uint32_t i = 0; i < n && !ec_path; i++) if (!e->Id[i]) ec_path = (const char *)e->Id;   /* it ends inside the table */
	}
}

/* Without an ECDT, as on most laptops: the controller is the device PNP0C09, and the first
 * two ports it lists are its data and its command port (ACPI specification, 12.11) */
static ACPI_HANDLE ec_dev;

static ACPI_STATUS port_of(ACPI_RESOURCE *r, void *ctx)
{
	uint16_t *p = ctx, at = 0;
	if (r->Type == ACPI_RESOURCE_TYPE_IO) at = r->Data.Io.Minimum;
	else if (r->Type == ACPI_RESOURCE_TYPE_FIXED_IO) at = r->Data.FixedIo.Address;
	if (at && !p[0]) p[0] = at;
	else if (at && !p[1]) p[1] = at;
	return AE_OK;
}

static ACPI_STATUS ec_found(ACPI_HANDLE h, UINT32 level, void *ctx, void **ret)
{
	uint16_t p[2] = { 0, 0 };
	(void)level; (void)ctx; (void)ret;
	if (ACPI_FAILURE(AcpiWalkResources(h, (char *)METHOD_NAME__CRS, port_of, p)) || !p[1]) return AE_OK;
	osl_ec_ports(p[0], p[1]);
	ec_dev = h;
	return AE_CTRL_TERMINATE;
}

static const char *start(void)
{
	if (ACPI_FAILURE(AcpiInitializeSubsystem())) return "the interpreter did not start";
	if (ACPI_FAILURE(AcpiInitializeTables(NULL, 32, TRUE))) return "no tables";
	if (ACPI_FAILURE(AcpiLoadTables())) return "the tables were not taken whole";
	/* AcpiLoadTables has put its own there, which writes wherever it is told */
	AcpiRemoveAddressSpaceHandler(ACPI_ROOT_OBJECT, ACPI_ADR_SPACE_SYSTEM_MEMORY, AcpiExSystemMemorySpaceHandler);
	if (ACPI_FAILURE(AcpiInstallAddressSpaceHandlerNo_Reg(ACPI_ROOT_OBJECT, ACPI_ADR_SPACE_SYSTEM_MEMORY, osl_memory, NULL, NULL)))
		return "its memory could not be fenced in";
	find_ec();
	if (!osl_ec() && !casper_ec_board()) AcpiGetDevices((char *)"PNP0C09", ec_found, NULL, NULL);
	if (osl_ec() && ACPI_FAILURE(AcpiInstallAddressSpaceHandlerNo_Reg(ACPI_ROOT_OBJECT, ACPI_ADR_SPACE_EC, osl_ec_space, NULL, NULL)))
		return "no way to its controller";
	AcpiGbl_GlobalLockPresent = TRUE;       /* fields with the Lock rule take it (acranix.h) */
	AcpiWalkNamespace(ACPI_TYPE_DEVICE, ACPI_ROOT_OBJECT, ACPI_UINT32_MAX, found, NULL, NULL, NULL);
	return NULL;
}

mutex_t osl_one = MUTEX_INIT;
static volatile int running;
int osl_running(void) { return running; }

static void battery_thread(void *arg)
{
	(void)arg;
	const char *why = start();
	if (why) { kprintf(KERN_WARN "acpi: %s: no battery\n", why); return; }
	kprintf(KERN_INFO "acpi: %d batteries and adapters, controller %s\n", nsup, osl_ec() ? "named" : "not named");
	int events = !acpi_ec_events_start(ec_path, ec_dev);
	running = 1;
	while (nsup || events) {
		mutex_lock(&osl_one);
		for (int i = 0; i < nsup; i++) ask(&sup[i]);
		mutex_unlock(&osl_one);
		if (!events) { ksleep_ms(POLL_MS); continue; }
		for (int ms = 0; ms < POLL_MS; ms += EVENT_MS) {
			ksleep_ms(EVENT_MS);
			if (acpi_ec_events_look()) break;
		}
	}
}

void acpi_battery_init(void)
{
	char v[4];
	if (!cmdline_get("ranix.acpi_battery", v, sizeof(v)) || v[0] != '1') return;
	if (kthread_run("acpi_battery", battery_thread, NULL)) kprintf(KERN_WARN "acpi: no thread for the battery\n");
}
