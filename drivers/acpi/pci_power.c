/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * The power of a slot by the firmware's own switch (ACPI specification, 7.2 and 7.3.11):
 * the bridge above a graphics card has a _PR3 that names a power resource, and its _OFF
 * takes the card from D3hot, where it may still draw twenty watts, to D3cold.
 *
 * Only _PS0, _PS3 and the _ON and _OFF of resources that stand inside that bridge are run
 * here; one that is shared with something elsewhere is left alone.
 */
#include <kernel/errno.h>
#include <kernel/kprintf.h>
#include <kernel/pci.h>
#include <kernel/sync.h>
#include "acpi.h"
#include "osl.h"

#define RESOURCES 4

typedef struct { ACPI_INTEGER adr; ACPI_HANDLE found; } look_t;

static int integer(ACPI_HANDLE h, const char *name, ACPI_INTEGER *v)
{
	ACPI_OBJECT o;
	ACPI_BUFFER b = { sizeof(o), &o };
	if (ACPI_FAILURE(AcpiEvaluateObjectTyped(h, (char *)name, NULL, &b, ACPI_TYPE_INTEGER))) return -1;
	*v = o.Integer.Value;
	return 0;
}

/* a host bridge: the child with that address, on bus 0 */
static ACPI_STATUS root(ACPI_HANDLE h, UINT32 level, void *ctx, void **ret)
{
	look_t *l = ctx;
	ACPI_INTEGER bus = 0, adr;
	(void)level; (void)ret;
	if (!integer(h, "_BBN", &bus) && bus) return AE_OK;
	for (ACPI_HANDLE c = NULL; ACPI_SUCCESS(AcpiGetNextObject(ACPI_TYPE_DEVICE, h, c, &c)); )
		if (!integer(c, "_ADR", &adr) && adr == l->adr) { l->found = c; return AE_CTRL_TERMINATE; }
	return AE_OK;
}

static ACPI_HANDLE bridge_of(uint8_t dev, uint8_t fn)
{
	look_t l = { (ACPI_INTEGER)dev << 16 | fn, NULL };
	AcpiGetDevices((char *)"PNP0A08", root, &l, NULL);
	if (!l.found) AcpiGetDevices((char *)"PNP0A03", root, &l, NULL);
	return l.found;
}

static int inside(ACPI_HANDLE h, ACPI_HANDLE dev)
{
	for (int i = 0; i < 16 && ACPI_SUCCESS(AcpiGetParent(h, &h)); i++) if (h == dev) return 1;
	return 0;
}

/* what its _PR3 names: how many, 0 when there is none or one is not its own */
static int resources(ACPI_HANDLE dev, ACPI_HANDLE out[RESOURCES])
{
	ACPI_BUFFER b = { ACPI_ALLOCATE_BUFFER, NULL };
	int n = 0;
	if (ACPI_FAILURE(AcpiEvaluateObjectTyped(dev, (char *)"_PR3", NULL, &b, ACPI_TYPE_PACKAGE))) return 0;
	const ACPI_OBJECT *p = b.Pointer;
	for (UINT32 i = 0; i < p->Package.Count; i++) {
		const ACPI_OBJECT *e = &p->Package.Elements[i];
		if (e->Type != ACPI_TYPE_LOCAL_REFERENCE || e->Reference.ActualType != ACPI_TYPE_POWER ||
		    n == RESOURCES || !inside(e->Reference.Handle, dev)) { n = 0; break; }
		out[n++] = e->Reference.Handle;
	}
	AcpiOsFree(b.Pointer);
	return n;
}

/* PCI Firmware Specification 3.2, 4.1.2: the table MCFG */
uint64_t acpi_pci_ext(uint8_t bus, uint8_t dev, uint8_t fn)
{
	ACPI_TABLE_HEADER *t;
	uint64_t at = 0;
	if (!osl_running()) return 0;
	mutex_lock(&osl_one);
	if (ACPI_SUCCESS(AcpiGetTable((char *)ACPI_SIG_MCFG, 1, &t))) {
		const ACPI_MCFG_ALLOCATION *a = (const void *)((const uint8_t *)t + sizeof(ACPI_TABLE_MCFG));
		for (; (const uint8_t *)(a + 1) <= (const uint8_t *)t + t->Length; a++)
			if (!a->PciSegment && bus >= a->StartBusNumber && bus <= a->EndBusNumber)
				at = a->Address + ((uint64_t)bus << 20 | (uint64_t)dev << 15 | (uint64_t)fn << 12);
	}
	mutex_unlock(&osl_one);
	return at;
}

int acpi_pci_can_cut(uint8_t dev, uint8_t fn)
{
	ACPI_HANDLE r[RESOURCES];
	if (!osl_running()) return 0;
	mutex_lock(&osl_one);
	ACPI_HANDLE h = bridge_of(dev, fn);
	int n = h ? resources(h, r) : 0;
	mutex_unlock(&osl_one);
	return n > 0;
}

/* 0, or -EIO: a resource did not do as told */
int acpi_pci_power(uint8_t dev, uint8_t fn, int on)
{
	ACPI_HANDLE r[RESOURCES];
	ACPI_INTEGER before = 0, now = 0;
	int e = 0;
	mutex_lock(&osl_one);
	ACPI_HANDLE h = bridge_of(dev, fn);
	int n = h ? resources(h, r) : 0;
	if (!n) e = -EIO;
	if (n && !on) AcpiEvaluateObject(h, (char *)"_PS3", NULL, NULL);        /* it need not have one */
	for (int i = 0; i < n; i++) {
		integer(r[i], "_STA", &before);
		ACPI_STATUS s = AcpiEvaluateObject(r[i], (char *)(on ? "_ON" : "_OFF"), NULL, NULL);
		integer(r[i], "_STA", &now);
		kprintf(KERN_INFO "acpi: power of what is below 00:%02x.%x: %s, state %u, then %u%s\n", dev, fn, on ? "on" : "off",
		        (unsigned)before, (unsigned)now, ACPI_FAILURE(s) ? ", the method failed" : "");
		if (ACPI_FAILURE(s)) e = -EIO;
	}
	if (n && on) AcpiEvaluateObject(h, (char *)"_PS0", NULL, NULL);
	mutex_unlock(&osl_one);
	return e;
}
