/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Host test of drivers/i2c/lpss_touchpad.c with the real kernel/pci.c: how the
 * controller is found and gets an address, on configuration spaces laid out as an
 * HP Victus 16-r0xxx has them, and the thread's life on the models of model.h: a
 * device that works, sleeps, goes, or was never there. */
#include "tests/i2c_touchpad/kernel_stub.h"
#include "tests/i2c_touchpad/model.h"
#include <kernel/input_dev.h>
#include "drivers/i2c/lpss_touchpad.c"

int stub_lines;
static int passes, fails;
#define CHECK(name, c) do { if (c) passes++; else { fails++; printf("FAIL %d: %s\n", __LINE__, name); } } while (0)
void *tp_zalloc(size_t n) { return calloc(1, n); }

/* ---- PCI ---- */

typedef struct { uint8_t d, f; uint32_t r[64], size[6]; } fn_t;   /* size: of a BAR's low half */
static fn_t fn[8];
static int nfn, cfg_writes;
static fn_t *at(uint8_t b, uint8_t d, uint8_t f)
{
	for (int i = 0; i < nfn; i++) if (!b && fn[i].d == d && fn[i].f == f) return &fn[i];
	return NULL;
}
uint32_t arch_pci_cfg_read32(uint8_t b, uint8_t d, uint8_t f, uint8_t reg)
{
	const fn_t *p = at(b, d, f);
	return p ? p->r[reg / 4] : 0xFFFFFFFFu;
}
void arch_pci_cfg_write32(uint8_t b, uint8_t d, uint8_t f, uint8_t reg, uint32_t v)
{
	fn_t *p = at(b, d, f);
	int i = (reg - 0x10) / 4;
	if (!p) return;
	cfg_writes++;
	if (reg == 0x30 || reg == 0x38) return;
	if (reg >= 0x10 && reg < 0x28 && !(p->r[3] >> 16 & 1)) {
		if (p->size[i]) p->r[reg / 4] = (v & ~(p->size[i] - 1)) | (p->r[reg / 4] & 0xF);
		else if (i && p->size[i - 1]) p->r[reg / 4] = v;
		return;
	}
	p->r[reg / 4] = v;
}
void arch_pci_cfg_write8(uint8_t b, uint8_t d, uint8_t f, uint8_t reg, uint8_t v) { (void)b; (void)d; (void)f; (void)reg; (void)v; }

static fn_t *add(uint8_t d, uint8_t f, uint32_t id, uint32_t cls, uint64_t bar, uint32_t size)
{
	fn_t *p = &fn[nfn++];
	memset(p, 0, sizeof *p);
	p->d = d; p->f = f;
	p->r[0] = id; p->r[2] = cls << 8; p->r[3] = 0x800000;
	p->r[4] = (uint32_t)bar | 4; p->r[5] = (uint32_t)(bar >> 32);
	p->size[0] = size;
	return p;
}

static uint64_t ram_end;
void board_foreach_mem_region(void (*cb)(uint64_t, uint64_t, void *), void *ud) { cb(0x100000, 0x7ff00000, ud); cb(0x100000000ULL, ram_end - 0x100000000ULL, ud); }

/* ---- the kernel around it ---- */

static const char *cmdline = "";
const char *cmdline_get(const char *key, char *buf, size_t n)
{
	const char *s = strstr(cmdline, key);
	size_t i = 0;
	if (!s) return NULL;
	s += strlen(key);
	if (*s == '=') s++;
	for (; s[i] && s[i] != ' ' && i + 1 < n; i++) buf[i] = s[i];
	buf[i] = 0;
	return buf;
}
int cmdline_has(const char *flag) { char b[2]; return cmdline_get(flag, b, 2) != NULL; }

static void (*thread)(void *);
static void *thread_arg;
int kthread_run(const char *name, void (*f)(void *), void *arg) { (void)name; thread = f; thread_arg = arg; return 0; }
void pm_register(pm_ops_t *ops) { (void)ops; }
void hwdiag_register(void (*f)(hw_out_t *)) { (void)f; }
void hw_begin(hw_out_t *o, const char *c, const char *n) { (void)o; (void)c; (void)n; }
void hw_kv(hw_out_t *o, const char *k, uint64_t v) { (void)o; (void)k; (void)v; }
void hw_end(hw_out_t *o) { (void)o; }
static int activity;
void input_activity(int src, int pointer) { (void)src; (void)pointer; activity++; }

static int gone, added, syncs, x_seen;
struct input_dev { int unused; };
static struct input_dev the_dev;
struct input_dev *input_dev_add(const input_dev_info_t *i) { (void)i; added++; return &the_dev; }
void input_dev_report(struct input_dev *d, uint16_t t, uint16_t c, int32_t v) { (void)d; if (t == 3 && c == 0x35) x_seen = v; }
void input_dev_sync(struct input_dev *d) { (void)d; syncs++; }
void input_dev_gone(struct input_dev *d) { if (d) gone++; }

/* registers: the controller at the BAR, if its function decodes there; the GPIO pad */
enum { PAD_REAL, PAD_FF, PAD_OTHER };
static int pad_kind, stray, awake_state;
static uint64_t lpss_at;
static char lpss_map[0x1000], gpio_map_[0x1000];
void *ioremap(uint64_t phys, size_t size, uint32_t flags)
{
	(void)size; (void)flags;
	if (phys == 0xfd6e0000) return gpio_map_;
	lpss_at = phys;
	return lpss_map;
}
static int decodes(void)
{
	const fn_t *p = at(0, 0x15, 0);
	return p && (p->r[1] & 2) && !(p->r[0x84 / 4] & 3) && ((uint64_t)p->r[5] << 32 | (p->r[4] & ~0xFu)) == lpss_at;
}
uint32_t mmio_read32(volatile uint32_t *p)
{
	const char *c = (const char *)(uintptr_t)p;
	if (c >= gpio_map_ && c < gpio_map_ + 0x1000) {
		if (pad_kind == PAD_FF) return 0xFFFFFFFFu;
		if (c - gpio_map_ == 0x0c) return 0x700;
		if (c - gpio_map_ == 0x734) return pad_kind == PAD_OTHER ? 0x33 : 0x1b;
		return 0x80800100u | (line(NULL) == 1 ? 0 : 2);
	}
	if (!decodes()) { stray++; m.now += 1000; return 0xFFFFFFFFu; }
	if (c - lpss_map == 0x2fc) return 0;
	return chip_rd(NULL, (int)(c - lpss_map));
}
void mmio_write32(volatile uint32_t *p, uint32_t v)
{
	const char *c = (const char *)(uintptr_t)p;
	if (!decodes()) { stray++; return; }
	if (c - lpss_map == 0x204) { awake_state = v == 7; return; }
	if (!awake_state) stray++;
	chip_wr(NULL, (int)(c - lpss_map), v);
}

/* time goes on while the thread sleeps, and with it the script */
static uint64_t t_start;
static void (*script)(uint64_t ms);
uint64_t mono_ns(void) { return m.now += 200; }
void task_sleep_until_ns(uint64_t end)
{
	while (m.now < end) {
		uint64_t step = end - m.now > 1000000 ? 1000000 : end - m.now;
		delay(NULL, (unsigned)(step / 1000) + 1);
		if (script) script((m.now - t_start) / 1000000);
	}
}
void ksleep_ms(unsigned ms) { (void)ms; }

/* ---- the tests ---- */

/* the machine; in a process of its own each time, since pci.c reads the buses once */
#include <sys/wait.h>
#include <unistd.h>
static void in_child(void (*t)(void))
{
	fflush(stdout);
	pid_t p = fork();
	if (!p) { t(); printf("  %d passed, %d failed\n", passes, fails); fflush(stdout); _exit(fails != 0); }
	int s = 0;
	waitpid(p, &s, 0);
	if (s) fails++; else passes++;
}

static fn_t *victus(void)
{
	memset(&m, 0, sizeof m);
	m.vendor = 0x04f3;
	m.version = 0x0100;
	ram_end = 0x480000000ULL;
	add(0, 0, 0xa7008086, 0x060000, 0, 0);
	fn_t *br = add(1, 0, 0xa70d8086, 0x060400, 0, 0);
	br->r[3] |= 0x10000;
	br->r[4] = br->r[5] = 0;
	br->r[6] = 0x010100;
	br->r[9] = 0x01f10001;                                /* 6000000000-6201ffffff */
	br->r[10] = 0x60; br->r[11] = 0x62;
	add(2, 0, 0xa7888086, 0x030000, 0x6202000000ULL, 0x1000000);
	add(8, 0, 0xa74f8086, 0x088000, 0x6203151000ULL, 0x1000);
	fn_t *i2c = add(0x15, 0, 0x51e88086, 0x0c8000, 0, 0x1000);
	i2c->r[0x2c / 4] = 0x8bbe103c;
	i2c->r[1] = 0x00100000;                               /* capabilities, decode off */
	i2c->r[0x34 / 4] = 0x80;
	i2c->r[0x80 / 4] = 0x00030001;
	i2c->r[0x84 / 4] = 3;                                 /* asleep, D3 */
	return i2c;
}

static void start(void) { t_start = m.now; thread(thread_arg); }

static void s_works(uint64_t ms)
{
	static uint64_t last;
	const touch_t t = { 0, 1, 1, 700, 700 };
	if (ms == last) return;
	last = ms;
	if (ms > 1000 && ms < 2000 && ms % 8 == 0) report(0, 1, &t, 1);
	if (ms == 3000) g_tp->asleep = 1;
	if (ms == 3500) {                                     /* back from S3: all of it lost */
		fn_t *p = at(0, 0x15, 0);
		CHECK("parked", g_tp->parked);
		p->r[1] = 0x00100000; p->r[4] = 4; p->r[5] = 0; p->r[0x84 / 4] = 3;
		awake_state = 0;
		m.cfg[3] = 0;
		x_seen = 0;
		g_tp->asleep = 0;
	}
	if (ms > 5000 && ms < 6000 && ms % 8 == 0) report(0, 1, &t, 1);
	if (ms == 7000) { CHECK("works after a sleep", x_seen == 700 && m.cfg[3] == 3 && added == 1); m.mute = 1; }
}
static void t_works(void)
{
	fn_t *p = victus();
	script = s_works;
	i2c_touchpad_init();
	CHECK("taken, with an address after the last one given out", thread && p->r[4] == 0x03300004 && p->r[5] == 0x62);
	CHECK("the probe itself left the device alone", !m.accesses && !(p->r[1] & 2));
	start();
	CHECK("reports came", activity > 100 && syncs > 1);
	CHECK("the line was read", g_tp->tp.n_looks > g_tp->tp.n_reads);
	CHECK("gone after it fell silent, said once each", g_tp->gone && gone == 1 && stub_lines == 2 && m.now - t_start < 30000000000ULL);
	CHECK("no register touched while the function was off", stray == 0);
	CHECK("the controller was left off", !m.enable);
	printf("  busy %llu us of %llu ms\n", (unsigned long long)(g_tp->busy_ns / 1000), (unsigned long long)((m.now - t_start) / 1000000));
}
static void t_absent(void)
{
	victus();
	m.absent = 1;
	i2c_touchpad_init();
	start();
	CHECK("nobody at the address: three tries, one line, no node", g_tp->gone && !added && !gone && stub_lines == 1 && m.now - t_start < 6000000000ULL);
	uint64_t a = m.accesses;
	CHECK("and quiet", m.accesses == a && !m.enable && !m.writes);
}
static void t_no_pad(void)
{
	victus();
	pad_kind = PAD_OTHER;
	script = s_works;
	i2c_touchpad_init();
	start();
	CHECK("another chipset's pad: asked over the bus", activity > 100 && g_tp->tp.n_looks == g_tp->tp.n_reads);
}
static void t_off(void)
{
	victus();
	cmdline = "root=/dev/x ranix.notouchpad";
	i2c_touchpad_init();
	CHECK("ranix.notouchpad: no thread, no configuration cycle that writes", !thread && !cfg_writes && !m.accesses);
}
static void t_other_board(void)
{
	fn_t *p = victus();
	p->r[0x2c / 4] = 0x12345678;
	i2c_touchpad_init();
	CHECK("another board: untouched", !thread && p->r[4] == 4 && !p->r[5] && !m.accesses);
}
static void t_told(void)
{
	fn_t *p = victus();
	p->r[0x2c / 4] = 0x12345678;
	cmdline = "ranix.i2c_touchpad=00:15.0,15,1";
	script = s_works;
	i2c_touchpad_init();
	CHECK("told on the command line", thread != NULL);
	if (thread) start();
	CHECK("and it works", activity > 100);
}
static void t_told_wrong(void)
{
	static const char *const bad[] = { "00:15.0,15", "00:15.0,99,1", "00:15.0,15,1x", "0:15.0,,1", "", "00:14.0,15,1", "00:15.0,3,1", "00:15.0,15,12345678901" };
	fn_t *p = victus();
	char s[80];
	p->r[0x2c / 4] = 0x12345678;
	for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
		snprintf(s, sizeof s, "ranix.i2c_touchpad=%s", bad[i]);
		cmdline = s;
		i2c_touchpad_init();
		CHECK("a value that says nothing", !thread && !m.accesses);
	}
}
static void t_no_room(void)
{
	victus();
	fn[1].r[9] = 0; fn[2].r[5] = fn[3].r[5] = 0; fn[2].r[4] = 0x80000004; fn[3].r[4] = 0x90000004;
	i2c_touchpad_init();
	CHECK("nothing above 4 GB to go by: no address, not used", !thread && fn[4].r[4] == 4 && stub_lines == 1);
}
static void t_ram_there(void)
{
	victus();
	ram_end = 0x7000000000ULL;
	i2c_touchpad_init();
	CHECK("memory there: no address", !thread && fn[4].r[4] == 4);
}
static void t_has_one(void)
{
	fn_t *p = victus();
	p->r[4] = 0xf0000004; p->r[5] = 0;
	i2c_touchpad_init();
	CHECK("an address from firmware stays", thread && p->r[4] == 0xf0000004 && !p->r[5]);
}

int main(void)
{
	in_child(t_works); in_child(t_absent); in_child(t_no_pad); in_child(t_off); in_child(t_other_board);
	in_child(t_told); in_child(t_told_wrong); in_child(t_no_room); in_child(t_ram_there); in_child(t_has_one);
	printf("lpss_touchpad: %d passed, %d failed\n", passes, fails);
	if (!fails) printf("ALL PASS\n");
	return fails != 0;
}
