/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * What ACPICA asks of a system, for one thread at a time that evaluates methods
 * (osl_one: battery.c, and pci_power.c around a sleep) and nothing else. ACPI mode, events and interrupts are not turned on, and no
 * _INI or _REG runs.
 *
 * A firmware method is a program from the maker of the machine, so what it reaches
 * is kept small here: it reads memory and PCI configuration, writes memory only
 * outside the RAM the kernel uses, and has the embedded controller's two ports and
 * port 0x80, where firmware shows how far it has come and nobody listens. A
 * write to another port (one of them starts firmware code in SMM) or to PCI
 * configuration is refused and ends the method; the first few are logged.
 */
#include <kernel/kprintf.h>
#include <kernel/lib/kfmt.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/mmu.h>
#include <kernel/mm/vm.h>
#include <kernel/pci.h>
#include <kernel/proc.h>
#include <kernel/hal.h>
#include <kernel/work.h>
#include <asm/arch.h>
#include <asm/bootinfo.h>
#include <asm/io.h>
#include "acpi.h"
#include "osl.h"

int firmware_map_at(uint32_t i, uint64_t *base, uint64_t *len, uint32_t *type);

static void spin_ns(uint32_t ns) { uint64_t end = arch_mono_ns() + ns; while (arch_mono_ns() < end) cpu_relax(); }

/* ---- memory ---- */

/* ioremap never gives an address back, and ACPICA maps the same few places again
 * and again: each stays mapped. */
#define MAPS 128
static struct { uint64_t pa, len; uint8_t *va; } maps[MAPS];
static int nmaps;

void *AcpiOsMapMemory(ACPI_PHYSICAL_ADDRESS pa, ACPI_SIZE len)
{
	if (!len || pa + len < pa) return NULL;
	for (int i = 0; i < nmaps; i++)
		if (pa >= maps[i].pa && pa - maps[i].pa < maps[i].len && len <= maps[i].len - (pa - maps[i].pa))
			return maps[i].va + (pa - maps[i].pa);
	if (nmaps == MAPS) return NULL;
	uint64_t from = pa & PAGE_MASK, to = (pa + len + PAGE_SIZE - 1) & PAGE_MASK;
	/* cached: where a device answers, the firmware's MTRRs say that it is not */
	uint8_t *va = ioremap(from, to - from, VM_READ | VM_WRITE);
	if (!va) return NULL;
	maps[nmaps].pa = from;
	maps[nmaps].len = to - from;
	maps[nmaps++].va = va;
	return va + (pa - from);
}
void AcpiOsUnmapMemory(void *va, ACPI_SIZE len) { (void)va; (void)len; }

static void refused(const char *what, uint64_t at)
{
	static int said;
	if (said++ < 8) kprintf(KERN_WARN "acpi: a firmware method may not write %s 0x%lx\n", what, (unsigned long)at);
}

/* RAM that is the kernel's to give out */
static int in_use(uint64_t pa, uint64_t len)
{
	uint64_t b, l;
	uint32_t type;
	for (uint32_t i = 0; !firmware_map_at(i, &b, &l, &type); i++)
		if (type == 1 && pa < b + l && b < pa + len) return 1;
	return 0;
}

ACPI_STATUS osl_memory(UINT32 function, ACPI_PHYSICAL_ADDRESS pa, UINT32 bits, UINT64 *value, void *ctx, void *region)
{
	(void)ctx; (void)region;
	int write = (function & ACPI_IO_MASK) == ACPI_WRITE;
	if (write && in_use(pa, bits / 8)) { refused("RAM at", pa); return AE_ACCESS; }
	volatile void *p = AcpiOsMapMemory(pa, bits / 8);
	if (!p) return AE_NO_MEMORY;
	switch (bits) {
	case 8:  if (write) *(volatile uint8_t *)p = (uint8_t)*value; else *value = *(volatile uint8_t *)p; return AE_OK;
	case 16: if (write) *(volatile uint16_t *)p = (uint16_t)*value; else *value = *(volatile uint16_t *)p; return AE_OK;
	case 32: if (write) *(volatile uint32_t *)p = (uint32_t)*value; else *value = *(volatile uint32_t *)p; return AE_OK;
	case 64: if (write) *(volatile uint64_t *)p = *value; else *value = *(volatile uint64_t *)p; return AE_OK;
	}
	return AE_AML_OPERAND_VALUE;
}
ACPI_STATUS AcpiOsReadMemory(ACPI_PHYSICAL_ADDRESS pa, UINT64 *v, UINT32 bits) { return osl_memory(ACPI_READ, pa, bits, v, NULL, NULL); }
ACPI_STATUS AcpiOsWriteMemory(ACPI_PHYSICAL_ADDRESS pa, UINT64 v, UINT32 bits) { return osl_memory(ACPI_WRITE, pa, bits, &v, NULL, NULL); }

void *AcpiOsAllocate(ACPI_SIZE n) { return kmalloc(n); }
void  AcpiOsFree(void *p) { kfree(p); }
BOOLEAN AcpiOsReadable(void *p, ACPI_SIZE n) { (void)n; return p != NULL; }
BOOLEAN AcpiOsWritable(void *p, ACPI_SIZE n) { (void)n; return p != NULL; }

/* ---- ports and PCI ---- */

ACPI_STATUS AcpiOsReadPort(ACPI_IO_ADDRESS port, UINT32 *v, UINT32 bits)
{
	/* reading a port can do something, too: none has been needed yet */
	(void)bits;
	refused("(or read) port", port);
	*v = 0xFFFFFFFFu;
	return AE_ACCESS;
}
ACPI_STATUS AcpiOsWritePort(ACPI_IO_ADDRESS port, UINT32 v, UINT32 bits)
{
	(void)bits;
	if (port == 0x80) { outb(0x80, (uint8_t)v); return AE_OK; }
	refused("port", port);
	return AE_ACCESS;
}
ACPI_STATUS AcpiOsReadPciConfiguration(ACPI_PCI_ID *id, UINT32 reg, UINT64 *v, UINT32 bits)
{
	if (id->Segment || reg > 0xFC) return AE_SUPPORT;
	uint32_t d = pci_read32((uint8_t)id->Bus, (uint8_t)id->Device, (uint8_t)id->Function, (uint8_t)(reg & ~3u));
	d >>= (reg & 3) * 8;
	*v = bits == 8 ? d & 0xFF : bits == 16 ? d & 0xFFFF : d;
	return AE_OK;
}
ACPI_STATUS AcpiOsWritePciConfiguration(ACPI_PCI_ID *id, UINT32 reg, UINT64 v, UINT32 bits)
{
	(void)v; (void)bits;
	refused("PCI configuration", (uint64_t)id->Bus << 16 | id->Device << 11 | id->Function << 8 | reg);
	return AE_ACCESS;
}

/* ---- the embedded controller: ACPI specification, chapter 12 ---- */

#define EC_OBF    0x01
#define EC_IBF    0x02
#define EC_READ   0x80
#define EC_WRITE  0x81

static uint16_t ec_data, ec_ctl;            /* 0: the firmware's ECDT names none */
int  osl_ec(void) { return ec_ctl != 0; }
int  osl_ec_get(uint16_t *data, uint16_t *ctl) { *data = ec_data; *ctl = ec_ctl; return ec_ctl != 0; }
void osl_ec_ports(uint16_t data, uint16_t ctl) { ec_data = data; ec_ctl = ctl; }

static int ec_wait(uint8_t bit, uint8_t want)
{
	for (int i = 0; i < 600; i++) {
		if ((inb(ec_ctl) & bit) == want) return 0;
		if (i < 100) spin_ns(1000); else ksleep_ms(1);
	}
	return -1;
}
static int ec_byte(uint8_t at, uint8_t *v, int write)
{
	if (ec_wait(EC_IBF, 0)) return -1;
	outb(ec_ctl, write ? EC_WRITE : EC_READ);
	if (ec_wait(EC_IBF, 0)) return -1;
	outb(ec_data, at);
	if (ec_wait(EC_IBF, 0)) return -1;
	if (write) { outb(ec_data, *v); return ec_wait(EC_IBF, 0); }
	if (ec_wait(EC_OBF, EC_OBF)) return -1;
	*v = inb(ec_data);
	return 0;
}
ACPI_STATUS osl_ec_space(UINT32 function, ACPI_PHYSICAL_ADDRESS at, UINT32 bits, UINT64 *value, void *ctx, void *region)
{
	(void)ctx; (void)region;
	int write = (function & ACPI_IO_MASK) == ACPI_WRITE, r = 0;
	uint8_t *b = (uint8_t *)value;
	if (!ec_ctl || at + bits / 8 > 256) return AE_BAD_PARAMETER;
	if (!write) *value = 0;
	/* the lock shared with the firmware, by ACPICA's own hand: a field declared with Lock
	 * has it already, and this thread may take it twice only there */
	UINT32 held;
	if (ACPI_FAILURE(AcpiAcquireGlobalLock(1000, &held))) return AE_TIME;
	for (UINT32 i = 0; i < bits / 8 && !r; i++) r = ec_byte((uint8_t)(at + i), b + i, write);
	AcpiReleaseGlobalLock(held);
	return r ? AE_TIME : AE_OK;
}

/* ---- one thread: nobody to wait for ---- */

typedef struct { UINT32 units; } sem_t;
ACPI_STATUS AcpiOsCreateSemaphore(UINT32 max, UINT32 first, ACPI_SEMAPHORE *out)
{
	(void)max;
	sem_t *s = kmalloc(sizeof(*s));
	if (!s) return AE_NO_MEMORY;
	s->units = first;
	*out = s;
	return AE_OK;
}
ACPI_STATUS AcpiOsDeleteSemaphore(ACPI_SEMAPHORE s) { kfree(s); return AE_OK; }
ACPI_STATUS AcpiOsWaitSemaphore(ACPI_SEMAPHORE h, UINT32 units, UINT16 ms)
{
	sem_t *s = h;
	if (!s) return AE_BAD_PARAMETER;
	if (s->units < units) {
		/* only an event could give it, and there are none: the method gets its timeout */
		if (ms && ms != ACPI_WAIT_FOREVER) ksleep_ms(ms);
		return AE_TIME;
	}
	s->units -= units;
	return AE_OK;
}
ACPI_STATUS AcpiOsSignalSemaphore(ACPI_SEMAPHORE h, UINT32 units)
{
	if (!h) return AE_BAD_PARAMETER;
	((sem_t *)h)->units += units;
	return AE_OK;
}
ACPI_STATUS AcpiOsCreateLock(ACPI_SPINLOCK *out) { return AcpiOsCreateSemaphore(1, 1, out); }
void AcpiOsDeleteLock(ACPI_SPINLOCK l) { kfree(l); }
ACPI_CPU_FLAGS AcpiOsAcquireLock(ACPI_SPINLOCK l) { (void)l; return 0; }
void AcpiOsReleaseLock(ACPI_SPINLOCK l, ACPI_CPU_FLAGS f) { (void)l; (void)f; }
ACPI_THREAD_ID AcpiOsGetThreadId(void) { return 1; }
ACPI_STATUS AcpiOsExecute(ACPI_EXECUTE_TYPE t, ACPI_OSD_EXEC_CALLBACK f, void *ctx) { (void)t; f(ctx); return AE_OK; }   /* a Notify: told at once, there is one thread */
void AcpiOsWaitEventsComplete(void) {}

/* ---- the rest ---- */

ACPI_STATUS AcpiOsInitialize(void) { return AE_OK; }
ACPI_STATUS AcpiOsTerminate(void) { return AE_OK; }
ACPI_PHYSICAL_ADDRESS AcpiOsGetRootPointer(void) { return mb2_get_rsdp(); }
ACPI_STATUS AcpiOsPredefinedOverride(const ACPI_PREDEFINED_NAMES *n, ACPI_STRING *v) { (void)n; *v = NULL; return AE_OK; }
ACPI_STATUS AcpiOsTableOverride(ACPI_TABLE_HEADER *t, ACPI_TABLE_HEADER **n) { (void)t; *n = NULL; return AE_OK; }
ACPI_STATUS AcpiOsPhysicalTableOverride(ACPI_TABLE_HEADER *t, ACPI_PHYSICAL_ADDRESS *a, UINT32 *n) { (void)t; *a = 0; *n = 0; return AE_OK; }
UINT32 AcpiOsInstallInterruptHandler(UINT32 irq, ACPI_OSD_HANDLER f, void *ctx) { (void)irq; (void)f; (void)ctx; return AE_NOT_IMPLEMENTED; }
ACPI_STATUS AcpiOsRemoveInterruptHandler(UINT32 irq, ACPI_OSD_HANDLER f) { (void)irq; (void)f; return AE_OK; }
void AcpiOsSleep(UINT64 ms) { ksleep_ms(ms > 5000 ? 5000 : (unsigned)ms); }
void AcpiOsStall(UINT32 us) { spin_ns((us > 1000 ? 1000 : us) * 1000); }
UINT64 AcpiOsGetTimer(void) { return arch_mono_ns() / 100; }
ACPI_STATUS AcpiOsSignal(UINT32 f, void *info) { (void)f; (void)info; return AE_OK; }
ACPI_STATUS AcpiOsEnterSleep(UINT8 st, UINT32 a, UINT32 b) { (void)st; (void)a; (void)b; return AE_SUPPORT; }

/* ACPICA prints a line in pieces */
void AcpiOsVprintf(const char *fmt, va_list ap)
{
	static char line[200];
	static size_t n;
	int k = kvsnprintf(line + n, sizeof(line) - n, fmt, ap);
	if (k > 0) n = strlen(line);
	if (!n || (line[n - 1] != '\n' && n < sizeof(line) - 1)) return;
	if (line[n - 1] == '\n') line[n - 1] = 0;
	if (line[0]) kprintf(KERN_INFO "acpi: %s\n", line);
	n = 0;
	line[0] = 0;
}
void AcpiOsPrintf(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	AcpiOsVprintf(fmt, ap);
	va_end(ap);
}
