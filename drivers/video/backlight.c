/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Panel brightness on Intel graphics: the PWM that feeds the backlight sits in the south
 * display registers. Up to Kaby Lake one register holds the period and the duty; from
 * Tiger Lake on each has its own, and there are two such PWMs. The firmware has already
 * set up the one the panel is on, so only the duty is touched, and only of a PWM that is
 * running. Looked for once at the start; other machines' registers are never touched.
 * Desktops and logind use /sys/class/backlight/intel_backlight, which counts in the PWM's
 * own steps; /sys/kernel/backlight is the same in percent.
 */
#include <kernel/device.h>
#include <kernel/errno.h>
#include <kernel/init.h>
#include <kernel/kprintf.h>
#include <kernel/lib/kfmt.h>
#include <kernel/pci.h>
#include <kernel/mm/vm.h>
#include <kernel/hal.h>
#include <asm/mmu.h>
#include <kernel/fb.h>
#include <kernel/sleep.h>

#if defined(__x86_64__)
#define PWM_CTL     0xC8250u
#define PWM_BOTH    0xC8254u            /* period << 16 | duty; later the period alone */
#define PWM_DUTY    0xC8258u
#define PWM_SECOND  0x100u              /* from the first to the second */
#define PWM_ENABLE  (1u << 31)
#define MIN_PCT     5                   /* black is not a brightness: nobody could fix it */

static volatile uint8_t *mmio;
static volatile int64_t blank_duty = -1;  /* see backlight_unblank */
static int probed, split;               /* split: period and duty apart */
static uint32_t second;                 /* PWM_SECOND if the panel is on that one */
static uint16_t where;                  /* the card: bus << 8 | dev << 3 | fn */

static int probe(void)
{
	if (probed) return mmio != 0;
	probed = 1;
	uint8_t bus, dev, fn;
	if (pci_find_class(0x03, 0x00, 0x00, &bus, &dev, &fn) != 0) return 0;
	if (pci_read16(bus, dev, fn, 0) != 0x8086) return 0;
	switch (pci_read16(bus, dev, fn, 2) >> 8) {
	case 0x19: case 0x59: break;                            /* Sky Lake, Kaby Lake */
	case 0x9A: case 0x46: case 0xA7: split = 1; break;      /* Tiger, Alder, Raptor Lake */
	default: return 0;
	}
	uint64_t bar = (pci_read32(bus, dev, fn, PCI_BAR0) & ~0xFUL) |
	               (uint64_t)pci_read32(bus, dev, fn, PCI_BAR1) << 32;
	if (!bar) return 0;
	where = (uint16_t)(bus << 8 | dev << 3 | fn);
	mmio = ioremap(bar, 0x100000, VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE);
	return mmio != 0;
}

static uint32_t rd(uint32_t off) { return *(volatile uint32_t *)(mmio + off); }
static void wr(uint32_t off, uint32_t v) { *(volatile uint32_t *)(mmio + off) = v; }

static uint32_t period_of(void) { return split ? rd(PWM_BOTH + second) : rd(PWM_BOTH) >> 16; }
static uint32_t duty_of(void) { return split ? rd(PWM_DUTY + second) : rd(PWM_BOTH) & 0xFFFF; }
static void set_duty(uint32_t duty)
{
	if (split) wr(PWM_DUTY + second, duty);
	else wr(PWM_BOTH, period_of() << 16 | duty);
}

/* percent, -1 when this machine has no such control */
int backlight_get(void)
{
	if (!probe()) return -1;
	if (split && !(rd(PWM_CTL + second) & PWM_ENABLE)) second ^= PWM_SECOND;
	if (!(rd(PWM_CTL + second) & PWM_ENABLE)) return -1;
	uint32_t period = period_of();
	if (!period) return -1;
	if (blank_duty >= 0) return 0;
	return (int)(((uint64_t)duty_of() * 100 + period / 2) / period);
}

/* Blanked: duty 0, what it was kept. Any key, touch or USB input lights it again
 * from the kernel, so a desktop that dies with the screen off cannot leave it dark. */

static volatile int asleep;              /* a key let go of now does not light it */
static volatile int light_after;         /* the sleep darkened it */

void backlight_unblank(void)
{
	if (blank_duty < 0 || !mmio || asleep) return;
	set_duty((uint32_t)blank_duty);
	blank_duty = -1;
}

static int backlight_blank(void)
{
	light_after = 0;                        /* asked for: dark after the sleep too */
	if (blank_duty >= 0) return 0;
	blank_duty = duty_of();
	set_duty(0);
	return 0;
}

/* The desktop turned the screen off or on (DPMS). The last picture stays on it, and without
 * its light it is dark, as on Linux. */
void backlight_power(int on)
{
	if (backlight_get() < 0) return;
	if (on) backlight_unblank();
	else backlight_blank();
}

int backlight_set(int pct)
{
	if (backlight_get() < 0) return -19;
	if (pct == 0) return backlight_blank();    /* 0 is off, until any input */
	blank_duty = -1;
	if (pct < MIN_PCT) pct = MIN_PCT;
	if (pct > 100) pct = 100;
	set_duty((uint32_t)((uint64_t)period_of() * (uint32_t)pct / 100));
	return 0;
}

/* ---- /sys/class/backlight/intel_backlight ---- */

static uint32_t asked, given;           /* what was written there, and what became of it */

static int show(device_t *d, const dev_attr_t *a, char *buf, int cap)
{
	(void)d;
	uint32_t duty = blank_duty >= 0 ? (uint32_t)blank_duty : duty_of();
	switch (a->name[0]) {
	case 't': return ksnprintf(buf, (size_t)cap, "raw\n");
	case 'm': return ksnprintf(buf, (size_t)cap, "%u\n", period_of());
	case 'a': return ksnprintf(buf, (size_t)cap, "%u\n", duty_of());
	}
	if (a->name[1] == 'l') return ksnprintf(buf, (size_t)cap, "%d\n", blank_duty >= 0 ? 4 : 0);   /* bl_power: FB_BLANK_* */
	return ksnprintf(buf, (size_t)cap, "%u\n", duty == given ? asked : duty);
}

static int store(device_t *d, const dev_attr_t *a, const char *buf, int len)
{
	(void)d;
	uint64_t v = 0;
	int i = 0;
	for (; i < len && i < 10 && buf[i] >= '0' && buf[i] <= '9'; i++) v = v * 10 + (uint64_t)(buf[i] - '0');
	if (!i || (i < len && buf[i] != '\n')) return -EINVAL;
	if (a->name[1] == 'l') {
		if (v > 4) return -EINVAL;
		if (v) backlight_blank();
		else backlight_unblank();
		return 0;
	}
	uint64_t period = period_of(), least = period * MIN_PCT / 100;
	if (v > period) return -EINVAL;
	asked = (uint32_t)v;
	given = (uint32_t)(v < least ? least : v);
	if (blank_duty >= 0) blank_duty = given;        /* dark stays dark */
	else set_duty(given);
	return 0;
}

static const dev_attr_t attrs[] = {
	{ "brightness", 0644, show, store }, { "max_brightness", 0444, show, NULL },
	{ "actual_brightness", 0444, show, NULL }, { "bl_power", 0644, show, store },
	{ "type", 0444, show, NULL }, { NULL, 0, NULL, NULL },
};
static const dev_attr_t *const groups[] = { attrs, NULL };
static void stays(device_t *d) { (void)d; }

/* A sleeping laptop is dark: with the last picture still lit it looked like one that hangs. */
static int sleeps(int kind)
{
	(void)kind;
	asleep = 1;
	if (blank_duty >= 0) return 0;
	backlight_blank();
	light_after = 1;
	return 0;
}
static void wakes(int kind)
{
	(void)kind;
	int lit = light_after;
	asleep = light_after = 0;
	if (lit) backlight_unblank();
}
static pm_ops_t pm = { .name = "backlight", .suspend = sleeps, .resume = wakes };

void backlight_init(void)
{
	static device_t dev = { .name = "intel_backlight", .cls = "backlight", .groups = groups, .release = stays };
	static char base[96];
	if (!probe()) return;
	int pct = backlight_get();
	if (pct < 0) {
		kprintf(KERN_INFO "backlight: no PWM is running: %x %x, %x %x\n", rd(PWM_CTL), rd(PWM_BOTH),
		        split ? rd(PWM_CTL + PWM_SECOND) : 0, split ? rd(PWM_BOTH + PWM_SECOND) : 0);
		return;
	}
	if (sysfs_pci_devpath(where, base, sizeof(base)) < 0) return;
	pm_register(&pm);
	dev.base = base;
	device_init(&dev);
	if (device_add(&dev) == 0) kprintf(KERN_INFO "backlight: intel_backlight, %d%% of %u steps\n", pct, period_of());
}

/* The line the display is scanning now, and how many lines a frame has. A program that
 * paints where the beam is not does not tear, and that needs no page flips. */
int igd_scanline(uint32_t *total)
{
	static int pipe = -1;
	if (!probe() || split) return -1;               /* other registers there */
	if (pipe < 0) {
		for (int i = 0; i < 3; i++)
			if (rd(0x70180 + (uint32_t)i * 0x1000) & (1u << 31)) {   /* PLANE_CTL_1 */
				pipe = i;
				break;
			}
		if (pipe < 0) return -1;
	}
	uint32_t base = (uint32_t)pipe * 0x1000;
	/* the edp transcoder holds the timing when it drives this pipe */
	uint32_t vt = rd(0x6F00C);
	if (!vt) vt = rd(0x6000C + base);
	*total = (vt >> 16) + 1;
	return (int)(rd(0x70000 + base) & 0x1FFF);
}
#else
void backlight_unblank(void) {}
void backlight_power(int on) { (void)on; }
int igd_scanline(uint32_t *total) { (void)total; return -1; }
int backlight_get(void) { return -1; }
int backlight_set(int pct) { (void)pct; return -19; }
#endif
