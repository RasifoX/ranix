/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/hwdiag.h>
#include <kernel/power_supply.h>
#include <kernel/sync.h>
#include <kernel/extable.h>
#include <kernel/lib/string.h>

/*
 * Hardware diagnostics registry behind /proc/hwdiag, plus the CPU readings
 * that need no driver: digital thermal sensor, thermal and power-limit
 * throttling logs (Intel SDM vol. 3, "Thermal Monitoring and Protection",
 * IA32_THERM_STATUS 0x19C, IA32_PACKAGE_THERM_STATUS 0x1B1,
 * MSR_TEMPERATURE_TARGET 0x1A2). The power supply (AC, battery) line comes
 * from what a board driver read into the power_supply table (casper_bat.c: the EC);
 * on other machines it lives in ACPI AML methods, which Ranix does not
 * interpret, so it is reported as unavailable rather than guessed.
 */

static hwdiag_fn   g_fns[HWDIAG_MAX];
static int         g_nfns;
static spinlock_t  g_lock = SPINLOCK_INIT;

static void hw_char(hw_out_t *o, char c)
{
	if (o->rem > 1) { *o->p++ = c; o->rem--; }
}

void hw_str(hw_out_t *o, const char *s)
{
	while (*s) hw_char(o, *s++);
}

static void hw_u64(hw_out_t *o, uint64_t v)
{
	char t[21]; int n = 0;
	do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
	while (n) hw_char(o, t[--n]);
}

void hw_begin(hw_out_t *o, const char *cls, const char *name)
{
	hw_str(o, cls); hw_char(o, ' '); hw_str(o, name);
}

void hw_kv(hw_out_t *o, const char *key, uint64_t v)
{
	hw_char(o, ' '); hw_str(o, key); hw_char(o, '='); hw_u64(o, v);
}

void hw_ks(hw_out_t *o, const char *key, const char *s)
{
	hw_char(o, ' '); hw_str(o, key); hw_char(o, '=');
	for (; *s; s++) hw_char(o, (*s == ' ' || *s == '\n' || *s == '=') ? '_' : *s);
}

void hw_end(hw_out_t *o) { hw_char(o, '\n'); }

void hwdiag_register(hwdiag_fn fn)
{
	uint64_t f = spin_lock_irq(&g_lock);
	if (g_nfns < HWDIAG_MAX) g_fns[g_nfns++] = fn;
	spin_unlock_irq(&g_lock, f);
}

/* The CPU's own thermal and power lines: the arch reads its sensors
 * (arch/<arch>/hwdiag.c); without them, one line each saying so. */
__attribute__((weak)) void arch_hwdiag_cpu(hw_out_t *o)
{
	hw_begin(o, "thermal", "cpu"); hw_kv(o, "available", 0);
	hw_ks(o, "reason", "not_implemented_on_arch"); hw_end(o);
	hw_begin(o, "power", "supply"); hw_kv(o, "available", 0);
	hw_ks(o, "reason", "not_implemented_on_arch"); hw_end(o);
}

int hwdiag_fill(char *buf, size_t sz)
{
	hw_out_t o = { buf, sz };
	hw_str(&o, "hwdiag 1\n");
	arch_hwdiag_cpu(&o);
	uint64_t f = spin_lock_irq(&g_lock);
	int n = g_nfns;
	spin_unlock_irq(&g_lock, f);
	for (int i = 0; i < n; i++) g_fns[i](&o);
	return (int)(sz - o.rem);
}

