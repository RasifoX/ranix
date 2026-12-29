/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Touchpads on the I2C controllers of Intel's chipsets (LPSS, Synopsys DesignWare).
 *
 * Where the touchpad is, firmware tells in AML: the I2C address in _CRS, the number
 * of its HID descriptor's register in _DSM. Ranix runs no AML, so the table below
 * says it for the boards it is known for, found by the controller's PCI subsystem;
 * ranix.i2c_touchpad=00:15.0,15,1 says it for another. On any other machine this
 * file reads the command line and touches nothing.
 *
 * Everything the device takes part in is done by a thread of its own, each wait in
 * it has an end, and after TRIES failures the controller is switched off, the node
 * goes and the thread ends. ranix.notouchpad: not even that.
 *
 * Tried on that laptop, and on a model of it, tests/host_i2c_touchpad.c.
 */
#include "i2c_touchpad.h"
#include "dwiicreg.h"
#include <asm/arch.h>
#include <asm/io.h>
#include <asm/mmu.h>
#include <kernel/cmdline.h>
#include <kernel/errno.h>
#include <kernel/hwdiag.h>
#include <kernel/init.h>
#include <kernel/input.h>
#include <kernel/input_dev.h>
#include <kernel/kprintf.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/vm.h>
#include <kernel/pci.h>
#include <kernel/proc.h>
#include <kernel/sleep.h>
#include <kernel/time.h>
#include <kernel/work.h>

/* the controller's own registers, behind the DesignWare ones (OpenBSD dwiic_pci.c) */
#define LPSS_REGS        0x1000
#define LPSS_RESETS      0x204
#define LPSS_RESETS_FUNC 0x3
#define LPSS_RESETS_IDMA 0x4
#define LPSS_CAPS        0x2fc
#define LPSS_CAPS_TYPE   0xf0          /* 0: I2C */

#define PCI_PM_CTRL      4             /* in the power management capability */
#define PCI_PM_STATE     0x3           /* 0: D0 */

#define TRIES            3             /* attaches that fail, or answers that stop */
#define GOOD_NS          60000000000ULL   /* this long without trouble: the count starts again */

/* A pad of the GPIO controller, as its firmware's own methods find it: the
 * community's registers, the first pad's offset (which its register 0x0c repeats),
 * the pad's own offset, and the interrupt number in the pad's second word. */
typedef struct {
	uint64_t community;
	uint32_t padbar, pad;
	uint8_t  irq;
} gpio_pad_t;
#define GPIO_PADBAR      0x0c
#define PAD_RX_STATE     0x00000002u
#define PAD_RX_OFF       0x00000200u
#define PAD_MODE         0x00003c00u   /* 0: a GPIO */

typedef struct {
	uint16_t    device, subvendor, subdevice;
	uint8_t     addr;
	uint16_t    desc_reg, vendor;
	const char *name;
	gpio_pad_t  attn;
} board_t;

static const board_t boards[] = {
	/* HP Victus 16-r0xxx, board 8BBE. DSDT, _SB.PC00.I2C0.TPD0._INI: the name is
	 * ELAN07C8 when TPDB is 0x15 and TPDH 1, the address and the register. The
	 * line is CPU_GP_2, pad 3 of group B: GADR and GPC0 of the same table. */
	{ 0x51e8, 0x103c, 0x8bbe, 0x15, 0x0001, 0x04f3, "ELAN07C8:00",
	  { 0xfd6e0000, 0x700, 0x730, 0x1b } },
};

typedef struct {
	i2c_tp_t           tp;
	pci_fn_t           pci;
	uint64_t           base;
	volatile uint8_t  *regs;
	const gpio_pad_t  *pad;
	volatile uint8_t  *gpio;
	volatile int       asleep, parked;      /* a suspend asks for quiet; the thread keeps it */
	int                tries, gone;
	uint64_t           slept_ns, busy_ns;   /* the thread's sleeps, and its work without them */
	/* why a movement may stutter (/proc/hwdiag): the thread came late, a step took long,
	 * or the touchpad said nothing for a while with a finger on it */
	uint64_t           late_max_ns, step_max_ns, quiet[4];   /* below 20, 50, 100 ms, longer */
} lpss_tp_t;

static lpss_tp_t *g_tp;                     /* one touchpad */

static uint32_t rd(void *c, int off) { return mmio_read32((volatile uint32_t *)(((lpss_tp_t *)c)->regs + off)); }
static void wr(void *c, int off, uint32_t v) { mmio_write32((volatile uint32_t *)(((lpss_tp_t *)c)->regs + off), v); }

/* Sleeps, but for the shortest waits */
static void wait_us(void *c, unsigned us)
{
	lpss_tp_t *t = c;
	uint64_t t0 = mono_ns(), end = t0 + (uint64_t)us * 1000;
	if (us >= 100)
		while (mono_ns() < end) task_sleep_until_ns(end);
	else
		while (mono_ns() < end) cpu_relax();
	if (us >= 100) t->slept_ns += mono_ns() - t0;
}

static uint32_t gpio_read(const lpss_tp_t *t, uint32_t off)
{
	return mmio_read32((volatile uint32_t *)(t->gpio + off));
}

/* 1: the line is low, a report waits. -1 when the pad is not the one that was meant,
 * or its input is off: the line then says nothing. */
static int attn(void *c)
{
	const lpss_tp_t *t = c;
	uint32_t v = 0;
	if (!t->gpio) return -1;
	v = gpio_read(t, t->pad->pad);
	if (v == 0xFFFFFFFFu || v & (PAD_RX_OFF | PAD_MODE)) return -1;
	return !(v & PAD_RX_STATE);
}

static void gpio_map(lpss_tp_t *t)
{
	if (!t->pad || !t->pad->community) return;
	t->gpio = ioremap(t->pad->community, 0x1000, VM_READ | VM_NOCACHE | VM_DEVICE);
	if (t->gpio && gpio_read(t, GPIO_PADBAR) == t->pad->padbar &&
	    (gpio_read(t, t->pad->pad + 4) & 0xff) == t->pad->irq) return;
	t->gpio = NULL;                         /* not this chipset's: the device is asked instead */
}

/* The function awake, its registers where they were, the controller out of reset.
 * After S3 all three are lost. */
static int power_up(lpss_tp_t *t)
{
	const pci_fn_t *p = &t->pci;
	uint8_t pm = pci_find_cap(p->bus, p->dev, p->fn, PCI_CAP_PM);
	uint16_t cmd = 0;
	if (pm) {
		uint16_t v = pci_read16(p->bus, p->dev, p->fn, (uint8_t)(pm + PCI_PM_CTRL));
		if (v & PCI_PM_STATE) {
			pci_write16(p->bus, p->dev, p->fn, (uint8_t)(pm + PCI_PM_CTRL), (uint16_t)(v & ~PCI_PM_STATE));
			wait_us(t, 10000);
		}
	}
	cmd = pci_read16(p->bus, p->dev, p->fn, PCI_COMMAND);
	if (cmd == 0xFFFF) return -ENODEV;
	if ((pci_read32(p->bus, p->dev, p->fn, PCI_BAR0) & ~0xFu) != (uint32_t)t->base ||
	    pci_read32(p->bus, p->dev, p->fn, PCI_BAR1) != (uint32_t)(t->base >> 32)) {
		pci_write16(p->bus, p->dev, p->fn, PCI_COMMAND, (uint16_t)(cmd & ~PCI_CMD_MEM));
		pci_write32(p->bus, p->dev, p->fn, PCI_BAR0, (uint32_t)t->base);
		pci_write32(p->bus, p->dev, p->fn, PCI_BAR1, (uint32_t)(t->base >> 32));
	}
	pci_write16(p->bus, p->dev, p->fn, PCI_COMMAND, (uint16_t)(cmd | PCI_CMD_MEM | PCI_CMD_INTX_OFF));
	uint32_t caps = rd(t, LPSS_CAPS);
	if (caps == 0xFFFFFFFFu || (caps & LPSS_CAPS_TYPE)) return -ENODEV;
	wr(t, LPSS_RESETS, 0);
	wait_us(t, 100);
	wr(t, LPSS_RESETS, LPSS_RESETS_FUNC | LPSS_RESETS_IDMA);
	wait_us(t, 1000);
	return 0;
}

static void tp_thread(void *arg)
{
	lpss_tp_t *t = arg;
	const char *why = NULL;
	int up = 0, said = 0;
	uint64_t since = 0;

	input_thread_first(1);

	gpio_map(t);
	for (;;) {
		uint64_t t0 = mono_ns(), s0 = t->slept_ns;
		unsigned us = 0;
		if (t->asleep) {
			if (up) hidmt_release(&t->tp.mt);
			up = 0;
			t->parked = 1;
			wait_us(t, 50000);
			continue;
		}
		t->parked = 0;
		if (!up) {
			why = "its I2C controller does not answer";
			if (!power_up(t)) {
				up = !i2c_tp_attach(&t->tp, mono_ns());
				why = t->tp.hid.sc_why;
			}
			since = mono_ns();
			if (up && !said) {
				const uint16_t *d = t->tp.hid.hid_desc;
				kprintf(KERN_INFO "i2c_touchpad: %04x:%04x at %02x:%02x.%u address 0x%02x, %d fingers, %s\n",
				        d[IHD_VENDOR], d[IHD_PRODUCT], t->pci.bus, t->pci.dev, t->pci.fn, t->tp.hid.sc_addr,
				        t->tp.mt.sc_num_contacts, t->tp.attn_ok ? "its line is read" : "asked over the bus");
				said = 1;
			}
		}
		if (up) {
			uint64_t n = t->tp.n_reports, last = t->tp.last_report, now = mono_ns();
			int down = t->tp.mt.sc_down != 0;
			us = i2c_tp_step(&t->tp, now);
			if (mono_ns() - now > t->step_max_ns) t->step_max_ns = mono_ns() - now;
			if (t->tp.n_reports != n) {
				uint64_t ms = (now - last) / 1000000;
				if (down) t->quiet[ms < 20 ? 0 : ms < 50 ? 1 : ms < 100 ? 2 : 3]++;
				input_activity(INPUT_SRC_HW, 1);
			}
			if (!us) { up = 0; why = "it stopped answering"; }
			else if (mono_ns() - since > GOOD_NS) t->tries = 0;
		}
		t->busy_ns += mono_ns() - t0 - (t->slept_ns - s0);
		if (!up) {
			hidmt_release(&t->tp.mt);
			if (++t->tries >= TRIES) break;
			us = 2000000;
		}
		uint64_t due = mono_ns() + (uint64_t)us * 1000;
		wait_us(t, us);
		uint64_t late = mono_ns() - due;
		if (up && late > t->late_max_ns) t->late_max_ns = late;
	}
	kprintf(KERN_WARN "i2c_touchpad: at %02x:%02x.%u address 0x%02x: %s, given up\n",
	        t->pci.bus, t->pci.dev, t->pci.fn, t->tp.hid.sc_addr, why ? why : "no answer");
	if (rd(t, DW_IC_COMP_TYPE) == DW_IC_COMP_TYPE_VALUE) dwiic_enable(&t->tp.bus, 0);
	input_dev_gone(t->tp.mt.dev);
	t->tp.mt.dev = NULL;
	t->gone = t->parked = 1;
}

/* ---- a suspend: the thread off the registers, then all of it set up again ---- */

static int tp_suspend(int kind)
{
	(void)kind;
	if (!g_tp || g_tp->gone) return 0;
	g_tp->asleep = 1;
	for (int i = 0; i < 100 && !g_tp->parked; i++) ksleep_ms(10);   /* a transfer ends in less */
	return 0;
}

static void tp_resume(int kind)
{
	(void)kind;
	if (g_tp) g_tp->asleep = 0;
}

static pm_ops_t tp_pm = { .name = "i2c_touchpad", .suspend = tp_suspend, .resume = tp_resume, .powers_off = 1 };

static void tp_diag(hw_out_t *o)
{
	const lpss_tp_t *t = g_tp;
	if (!t) return;
	hw_begin(o, "input", "i2c_touchpad");
	hw_kv(o, "present", !t->gone && t->tp.mt.dev != NULL);
	hw_kv(o, "line", (uint64_t)t->tp.attn_ok);
	hw_kv(o, "looks", t->tp.n_looks);
	hw_kv(o, "reads", t->tp.n_reads);
	hw_kv(o, "reports", t->tp.n_reports);
	hw_kv(o, "errors", t->tp.n_errors);
	hw_kv(o, "busy_us", t->busy_ns / 1000);
	hw_kv(o, "late_max_us", t->late_max_ns / 1000);
	hw_kv(o, "step_max_us", t->step_max_ns / 1000);
	hw_kv(o, "quiet_20ms", t->quiet[0]);
	hw_kv(o, "quiet_50ms", t->quiet[1]);
	hw_kv(o, "quiet_100ms", t->quiet[2]);
	hw_kv(o, "quiet_longer", t->quiet[3]);
	hw_kv(o, "released", t->tp.n_released);
	hw_end(o);
}

/* ---- finding it ---- */

/* A hexadecimal number up to the character end; NULL when it is not one */
static const char *hex_to(const char *s, char end, uint32_t max, uint32_t *v)
{
	int n = 0;
	*v = 0;
	for (; *s && *s != end; s++, n++) {
		char c = *s;
		int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 :
		        c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
		if (d < 0 || n >= 6) return NULL;
		*v = *v << 4 | (uint32_t)d;
	}
	if (!n || *v > max || *s != end) return NULL;
	return end ? s + 1 : s;
}

/* ranix.i2c_touchpad=BUS:DEV.FN,ADDRESS,REGISTER, all hexadecimal */
static int from_cmdline(const pci_fn_t *f, board_t *b)
{
	char v[40] = { 0 };
	uint32_t n[5] = { 0 };
	const char *s = cmdline_get("ranix.i2c_touchpad", v, sizeof(v));
	if (s) s = hex_to(s, ':', 0xff, &n[0]);
	if (s) s = hex_to(s, '.', 0x1f, &n[1]);
	if (s) s = hex_to(s, ',', 7, &n[2]);
	if (s) s = hex_to(s, ',', 0x77, &n[3]);
	if (s) s = hex_to(s, 0, 0xffff, &n[4]);
	if (!s || n[3] < 0x08 || f->bus != n[0] || f->dev != n[1] || f->fn != n[2]) return 0;
	b->addr = (uint8_t)n[3];
	b->desc_reg = (uint16_t)n[4];
	return 1;
}

static const board_t *from_table(const pci_fn_t *f)
{
	uint32_t sub = pci_read32(f->bus, f->dev, f->fn, 0x2c);
	for (unsigned i = 0; i < sizeof(boards) / sizeof(boards[0]); i++)
		if (boards[i].device == f->device && sub == ((uint32_t)boards[i].subdevice << 16 | boards[i].subvendor))
			return &boards[i];
	return NULL;
}

static int lpss_probe(const pci_fn_t *f)
{
	board_t told = { 0 };
	const board_t *b = NULL;
	uint64_t start = 0, size = 0;
	uint32_t flags = 0;
	int i = pci_func_index(f->bus, f->dev, f->fn);

	if (g_tp) return -EBUSY;
	b = from_cmdline(f, &told) ? &told : from_table(f);
	if (!b) return -ENODEV;
	if (pci_func_resource(i, 0, &start, &size, &flags) || !(flags & PCI_RES_MEM64) || size < LPSS_REGS)
		return -ENODEV;
	/* firmware leaves these controllers without an address */
	if (!start && pci_assign_bar64(i, 0, &start)) {
		kprintf(KERN_WARN "i2c_touchpad: no address for the controller at %02x:%02x.%u\n", f->bus, f->dev, f->fn);
		return -ENOSPC;
	}

	lpss_tp_t *t = kmalloc(sizeof(*t));
	if (!t) return -ENOMEM;
	memset(t, 0, sizeof(*t));
	t->pci = *f;
	t->base = start;
	t->pad = &b->attn == &told.attn ? NULL : &b->attn;
	t->regs = ioremap(start, LPSS_REGS, VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE);
	if (!t->regs) { kfree(t); return -ENOMEM; }
	t->tp.bus.cookie = t;
	t->tp.bus.rd = rd;
	t->tp.bus.wr = wr;
	t->tp.bus.delay = wait_us;
	/* Firmware has better numbers in AML (FMCN). These keep every time of the
	 * I2C fast mode with an input clock of up to 216 MHz, the fastest of these
	 * chipsets; with 133 MHz they give some 250 kHz instead of 400. */
	t->tp.bus.fs_hcnt = 194;
	t->tp.bus.fs_lcnt = 346;
	t->tp.bus.sda_hold_time = 65;
	t->tp.bus.byte_us = 36;
	t->tp.hid.sc_addr = b->addr;
	t->tp.hid.sc_hid_desc_addr = b->desc_reg;
	t->tp.hid.sc_attn = attn;
	t->tp.hid.sc_cookie = t;
	t->tp.acpi_name = b->name;
	t->tp.want_vendor = b->vendor;
	g_tp = t;
	if (kthread_run("i2c_touchpad", tp_thread, t)) {
		g_tp = NULL;
		kfree(t);                       /* the registers stay mapped */
		return -EAGAIN;
	}
	pm_register(&tp_pm);
	hwdiag_register(tp_diag);
	return 0;
}

/* Alder and Raptor Lake: the I2C controllers of the PCHs OpenBSD lists as 600 series LP */
static const pci_id_t lpss_ids[] = {
	{ 0x8086, 0x51c5 }, { 0x8086, 0x51c6 }, { 0x8086, 0x51d8 }, { 0x8086, 0x51d9 },
	{ 0x8086, 0x51e8 }, { 0x8086, 0x51e9 }, { 0x8086, 0x51ea }, { 0x8086, 0x51eb }, { 0, 0 },
};
static const pci_driver_t lpss_driver = { .name = "intel-lpss", .ids = lpss_ids, .probe = lpss_probe };

void i2c_touchpad_init(void)
{
	if (cmdline_has("ranix.notouchpad")) return;
	pci_register_driver(&lpss_driver);
}
