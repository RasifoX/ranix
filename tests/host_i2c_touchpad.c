/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Host test of the I2C touchpad (drivers/i2c without lpss_touchpad.c, whose test is host_lpss_touchpad.c): a model of
 * the DesignWare controller with its FIFOs and its time, and behind it a model of
 * an ELAN touchpad with the report descriptor of the real one (04F3:3298, read
 * from Linux on an HP Victus 16-r0xxx). The reports are made up. What comes out
 * is read from the evdev node of the real drivers/input/input_dev.c. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tests/host_input_dev/stub.h"
#include "include/kernel/input_dev.h"
#include "drivers/i2c/i2c_touchpad.h"

uint64_t kernel_ticks = 5000;
void uevent_emit(const char *a, const char *b, const char *c, const char *d, size_t n) { (void)a; (void)b; (void)c; (void)d; (void)n; }
int stub_locks, stub_wakes, stub_sleeps, stub_hidden[16], stub_nnodes;
char stub_names[16][16];
void *stub_priv[16];
vfs_fops_t *stub_fops[16];
void devfs_register_device_gid_priv(const char *name, mode_t mode, gid_t gid, dev_t rdev, vfs_fops_t *fops, void *priv)
{
	(void)mode; (void)gid; (void)rdev;
	strncpy(stub_names[stub_nnodes], name, 15);
	stub_priv[stub_nnodes] = priv;
	stub_fops[stub_nnodes++] = fops;
}
void devfs_set_hidden(const char *name, int hidden)
{
	for (int i = 0; i < stub_nnodes; i++) if (!strcmp(stub_names[i], name)) stub_hidden[i] = hidden;
}
void *tp_zalloc(size_t n) { return calloc(1, n); }

static int passes, fails;
#define CHECK(name, c) do { if (c) passes++; else { fails++; printf("FAIL %d: %s\n", __LINE__, name); } } while (0)

#include "tests/i2c_touchpad/model.h"

/* ---- the tests ---- */

static vfs_file_t ev = { 0 };
static vfs_fops_t *ops;

static void fresh(i2c_tp_t *tp)
{
	uint64_t now = m.now;
	memset(&m, 0, sizeof m);
	m.now = now;
	m.vendor = 0x04f3;
	m.version = 0x0100;
	memset(tp, 0, sizeof *tp);
	tp->bus = (struct dwiic_softc){ .rd = chip_rd, .wr = chip_wr, .delay = delay, .fs_hcnt = 194, .fs_lcnt = 346, .sda_hold_time = 65, .byte_us = 36 };
	tp->hid.sc_addr = 0x15;
	tp->hid.sc_hid_desc_addr = REG_DESC;
	tp->hid.sc_attn = line;
	tp->acpi_name = "ELAN07C8:00";
	tp->want_vendor = 0x04f3;
}

/* the driver's thread for a while; 0 when it gave up */
static int go(i2c_tp_t *tp, unsigned ms)
{
	uint64_t end = m.now + ms * 1000000ULL;
	while (m.now < end) {
		unsigned us = i2c_tp_step(tp, m.now);
		if (!us) return 0;
		delay(NULL, us);
	}
	return 1;
}

static struct input_event e[64];
static int events(void)
{
	int n = 0;
	ssize_t r = 0;
	while (n < 48 && (r = ops->read(&ev, e + n, 16 * sizeof e[0])) > 0) n += (int)(r / (ssize_t)sizeof e[0]);
	return n;
}
static int has(int n, int type, int code, int value)
{
	for (int i = 0; i < n; i++) if (e[i].type == type && e[i].code == code && e[i].value == value) return i + 1;
	return 0;
}
static int count(int n, int type, int code)
{
	int c = 0;
	for (int i = 0; i < n; i++) c += e[i].type == type && e[i].code == code;
	return c;
}
static uint32_t rq(unsigned nr, unsigned size) { return 2u << 30 | size << 16 | 'E' << 8 | nr; }

static void t_attach(i2c_tp_t *tp)
{
	int32_t a[6] = { 0 };
	struct { uint32_t code; int32_t v[8]; } s = { 0x39, { 7, 7, 7, 7, 7, 7, 7, 7 } };
	uint64_t prop = 0, key[12] = { 0 };
	char name[80] = "";
	vfs_inode_t in = { 0 };
	fresh(tp);
	CHECK("attach", i2c_tp_attach(tp, m.now) == 0 && tp->mt.dev);
	if (!tp->mt.dev) { printf("  %s\n", tp->hid.sc_why); exit(1); }
	CHECK("no FIFO ran over", m.bad == 0);
	CHECK("multitouch mode and both switches set", m.cfg[3] == 3 && m.cfg[5] == 3 && m.power && m.resets == 1);
	CHECK("the line is known from the reset's answer", tp->attn_ok);
	ops = stub_fops[0];
	in.priv = ev.priv = stub_priv[0];
	ev.flags = O_NONBLOCK;
	CHECK("open", ops->open(&in, &ev, O_NONBLOCK) == 0);
	/* all of this as Linux's hid-multitouch says it for the same device */
	ops->ioctl(&ev, rq(6, 80), (uint64_t)(uintptr_t)name);
	CHECK("name", !strcmp(name, "ELAN07C8:00 04F3:3298 Touchpad"));
	ops->ioctl(&ev, rq(9, 8), (uint64_t)(uintptr_t)&prop);
	CHECK("properties", prop == 5);
	ops->ioctl(&ev, rq(0x21, 96), (uint64_t)(uintptr_t)key);
	CHECK("keys", key[4] == 0x10000 && key[5] == 0xe520 && !key[0] && !key[3]);
	uint64_t abs = 0;
	ops->ioctl(&ev, rq(0x23, 8), (uint64_t)(uintptr_t)&abs);
	CHECK("axes", abs == 0x2e0800000000003ULL);
	static const int want[7][4] = {
		{ 0x00, 0, 3831, 31 }, { 0x01, 0, 2424, 31 }, { 0x2f, 0, 4, 0 }, { 0x35, 0, 3831, 31 },
		{ 0x36, 0, 2424, 31 }, { 0x37, 0, 2, 0 }, { 0x39, 0, 65535, 0 } };
	for (int i = 0; i < 7; i++) {
		ops->ioctl(&ev, rq(0x40 + (unsigned)want[i][0], 24), (uint64_t)(uintptr_t)a);
		CHECK("axis range and resolution", a[1] == 0 && a[2] == want[i][2] && a[5] == want[i][3]);
		if (a[2] != want[i][2] || a[5] != want[i][3]) printf("  axis %x: %d %d\n", (unsigned)want[i][0], a[2], a[5]);
	}
	CHECK("GMTSLOTS, no contact", ops->ioctl(&ev, rq(0x0a, 24), (uint64_t)(uintptr_t)&s) == 0 && s.v[0] == -1 && s.v[4] == -1 && s.v[5] == 7);
	s.code = 0;
	CHECK("GMTSLOTS of an axis without slots", ops->ioctl(&ev, rq(0x0a, 24), (uint64_t)(uintptr_t)&s) == -EINVAL);
}

static void t_fingers(i2c_tp_t *tp)
{
	touch_t t[5] = { { 3, 1, 1, 1000, 500 }, { 1, 1, 1, 2000, 600 } };
	struct { uint32_t code; int32_t v[5]; } s = { 0x35, { 0 } };
	events();
	report(0, 1, t, 1);
	CHECK("alive", go(tp, 20));
	int n = events();
	CHECK("a finger comes down", has(n, 3, 0x39, 0) && has(n, 3, 0x35, 1000) && has(n, 3, 0x36, 500) && has(n, 3, 0, 1000) &&
	      has(n, 3, 1, 500) && has(n, 1, 0x14a, 1) && has(n, 1, 0x145, 1) && count(n, 3, 0x2f) == 0 && e[n - 1].type == 0);
	report(0, 1, t, 1);
	go(tp, 20);
	CHECK("nothing new, nothing said", events() == 0);
	report(0, 2, t, 2);
	go(tp, 20);
	n = events();
	CHECK("a second finger", has(n, 3, 0x2f, 1) && has(n, 3, 0x39, 1) > has(n, 3, 0x2f, 1) && has(n, 3, 0x35, 2000) &&
	      has(n, 1, 0x145, 0) && has(n, 1, 0x14d, 1) && !count(n, 1, 0x14a) && !count(n, 3, 0));
	for (int k = 1; k <= 5; k++) {
		t[0].y = 500 + 20 * k; t[1].y = 600 + 20 * k;
		report(0, 2, t, 2);
		go(tp, 8);
	}
	n = events();
	CHECK("two fingers scroll", count(n, 3, 0x36) == 10 && has(n, 3, 0x36, 600) && has(n, 3, 0x36, 700) && !count(n, 3, 0x35) && count(n, 0, 0) == 5);
	ops->ioctl(&ev, rq(0x0a, 24), (uint64_t)(uintptr_t)&s);
	CHECK("GMTSLOTS, positions", s.v[0] == 1000 && s.v[1] == 2000);
	t[0].tip = 0;
	report(0, 2, t, 2);
	go(tp, 10);
	n = events();
	CHECK("the first lifts", has(n, 3, 0x2f, 0) && has(n, 3, 0x39, -1) && has(n, 1, 0x14d, 0) && has(n, 1, 0x145, 1) && has(n, 3, 0, 2000) && !count(n, 1, 0x14a));
	t[1].tip = 0;
	report(0, 1, t + 1, 1);
	go(tp, 10);
	n = events();
	CHECK("the last lifts", has(n, 3, 0x39, -1) && has(n, 1, 0x14a, 0) && has(n, 1, 0x145, 0));

	t[0] = (touch_t){ 0, 1, 1, 100, 100 };
	report(1, 1, t, 1);
	go(tp, 10);
	n = events();
	CHECK("a click", has(n, 1, 0x110, 1) && has(n, 3, 0x39, 2));
	t[0].conf = 0;
	report(0, 1, t, 1);
	go(tp, 10);
	n = events();
	CHECK("a palm", has(n, 1, 0x110, 0) && has(n, 3, 0x37, 2) && !count(n, 3, 0x39));
	go(tp, 200);
	n = events();
	CHECK("a lift that was not told", has(n, 3, 0x39, -1) && has(n, 1, 0x14a, 0));

	/* one frame in two reports */
	touch_t h[5] = { { 0, 1, 1, 10, 11 }, { 1, 1, 1, 20, 21 }, { 2, 1, 1, 30, 31 }, { 3, 1, 1, 40, 41 }, { 4, 1, 1, 50, 51 } };
	report(0, 5, h, 5);
	go(tp, 10);
	n = events();
	CHECK("five fingers", has(n, 1, 0x148, 1) && has(n, 3, 0x2f, 4) && has(n, 3, 0x35, 50) && count(n, 0, 0) == 1);
	h[1].id = 9;                               /* one gone, another there, in the same frame */
	report(0, 5, h, 5);
	report(0, 5, h, 5);
	go(tp, 20);
	n = events();
	CHECK("another finger in a full hand", has(n, 3, 0x39, -1) && count(n, 3, 0x39) == 2 && tp->mt.sc_down == 5);
	report(0, 1, h, 1);
	go(tp, 10);
	n = events();
	CHECK("who is not in the frame has gone", count(n, 3, 0x39) >= 3 && has(n, 1, 0x145, 1) && has(n, 1, 0x148, 0));
	go(tp, 200);
	events();
	h[0].x = 9999;                             /* beyond the pad */
	report(0, 1, h, 1);
	go(tp, 10);
	CHECK("kept in range", has(events(), 3, 0x35, tp->mt.sc_maxx));
	go(tp, 200);
	events();
	m.q[m.tail % 256][0] = 5; m.q[m.tail % 256][1] = 0; m.q[m.tail % 256][2] = REPORT_ID; m.tail++;   /* cut short */
	report(0, 0, h, 0);                        /* no contact at all */
	go(tp, 30);
	CHECK("a short report is nothing", events() == 0);
	CHECK("no FIFO ran over", m.bad == 0);
}

static void t_idle(i2c_tp_t *tp)
{
	go(tp, 3000);
	uint64_t a = m.accesses, r = tp->n_reads, l = tp->n_looks;
	go(tp, 10000);
	printf("idle, line read:      %5.1f looks, %4.1f bus reads, %6.1f register accesses a second\n",
	       (double)(tp->n_looks - l) / 10, (double)(tp->n_reads - r) / 10, (double)(m.accesses - a) / 10);
	CHECK("idle with the line: at most 250 register accesses a second", m.accesses - a < 2500);
	m.line = LINE_NONE;
	go(tp, 100);
	a = m.accesses, r = tp->n_reads, l = tp->n_looks;
	go(tp, 10000);
	printf("idle, bus asked:      %5.1f looks, %4.1f bus reads, %6.1f register accesses a second\n",
	       (double)(tp->n_looks - l) / 10, (double)(tp->n_reads - r) / 10, (double)(m.accesses - a) / 10);
	CHECK("no line: still at most 35 reads a second", tp->n_reads - r <= 350);
	m.line = LINE_GOOD;
	go(tp, 100);
	events();
}

static void t_line_lies(i2c_tp_t *tp)
{
	touch_t t = { 0, 1, 1, 300, 300 };
	for (int kind = LINE_NONE; kind <= LINE_LOW; kind++) {
		int got = 0;
		m.line = kind;
		for (int k = 0; k < 600; k++) {     /* a finger drawing for 4.8 s */
			t.x = 300 + k;
			report(0, 1, &t, 1);
			go(tp, 8);
			got += count(events(), 3, 0x35);
			if (m.tail - m.head > 200) m.head = m.tail - 1;
		}
		CHECK(kind == LINE_NONE ? "no line" : kind == LINE_HIGH ? "a line that is always high" : "a line that is always low", got > 400);
		go(tp, 1500);
		events();
	}
	uint64_t r = tp->n_reads;
	go(tp, 10000);
	CHECK("always low: asked over the bus, no more often", tp->n_reads - r <= 700);
	m.line = LINE_GOOD;
	tp->attn_bad = 0;
}

static void t_gone(i2c_tp_t *tp)
{
	touch_t t = { 0, 1, 1, 300, 300 };
	report(0, 1, &t, 1);
	go(tp, 10);
	events();
	m.mute = 1;
	uint64_t t0 = m.now;
	int alive = go(tp, 60000);
	CHECK("a device that stops answering is given up within 15 s", !alive && m.now - t0 < 15000000000ULL);
	hidmt_release(&tp->mt);
	CHECK("its finger comes up", has(events(), 3, 0x39, -1) || !tp->mt.sc_down);
	m.mute = 0;
	struct input_dev *d = tp->mt.dev;
	CHECK("attached again: the same node", i2c_tp_attach(tp, m.now) == 0 && tp->mt.dev == d);
	events();
	report(0, 1, &t, 1);
	go(tp, 20);
	CHECK("and it works", has(events(), 1, 0x14a, 1));
	ops->close(&ev);
	input_dev_gone(d);
}

static void t_wrong(i2c_tp_t *tp)
{
	uint64_t t0 = 0;
	fresh(tp);
	m.absent = 1;
	t0 = m.now;
	CHECK("nobody there", i2c_tp_attach(tp, m.now) && !tp->mt.dev && m.now - t0 < 200000000ULL);
	fresh(tp);
	m.vendor = 0x1234;
	CHECK("another vendor: only asked who it is", i2c_tp_attach(tp, m.now) && !tp->mt.dev && !m.writes);
	fresh(tp);
	m.version = 0x0200;
	CHECK("no HID descriptor: only that register's number sent", i2c_tp_attach(tp, m.now) && !m.writes);
	fresh(tp);
	tp->hid.sc_hid_desc_addr = 0x20;
	CHECK("another register", i2c_tp_attach(tp, m.now) && !m.writes);
	fresh(tp);
	m.dry_stop = 1;
	CHECK("a controller that stops when its FIFO is empty: no bytes of the next message", i2c_tp_attach(tp, m.now) || !m.bad);
	for (int k = 0; k < 300; k++) {             /* noise in place of every byte read */
		fresh(tp);
		srand((unsigned)k);
		m.garbage = 1;
		t0 = m.now;
		CHECK("noise", i2c_tp_attach(tp, m.now) && m.now - t0 < 1000000000ULL && !m.writes);
	}
	CHECK("no locks left", stub_locks == 0);
}

/* The parser on descriptors with some bytes changed, and reports of noise */
static int noise_get(void *c, int id, void *d, int n) { (void)c; (void)id; for (int i = 0; i < n; i++) ((uint8_t *)d)[i] = (uint8_t)rand(); return 0; }
static int noise_set(void *c, int id, const void *d, int n) { (void)c; (void)id; (void)d; (void)n; return 0; }
static void t_fuzz(void)
{
	int taken = 0;
	for (int k = 0; k < 30000; k++) {
		struct hidmt mt;
		srand((unsigned)k);
		size_t n = k % 7 ? sizeof rdesc : (size_t)rand() % sizeof rdesc + 1;
		uint8_t *d = malloc(n);
		memcpy(d, rdesc, n);
		for (int i = rand() % 6; i > 0; i--) d[(size_t)rand() % n] = (uint8_t)rand();
		memset(&mt, 0, sizeof mt);
		mt.get_report = noise_get;
		mt.set_report = noise_set;
		if (!hidmt_setup(&mt, d, (int)n) && !hidmt_set_modes(&mt, d, (int)n) && !hidmt_attach(&mt, "fuzz", 1, 2, 3)) {
			taken++;
			for (int r = 0; r < 20; r++) {
				int len = rand() % 80 + 1;
				uint8_t *p = malloc((size_t)len);
				for (int i = 0; i < len; i++) p[i] = (uint8_t)rand();
				if (r & 3) p[0] = (uint8_t)mt.sc_rep_input;
				hidmt_input(&mt, p, len);
				free(p);
			}
			hidmt_release(&mt);
			input_dev_gone(mt.dev);
		}
		free(d);
	}
	printf("fuzz: 30000 descriptors, %d taken as touchpads\n", taken);
	CHECK("some descriptors were taken", taken > 1000);
}

int main(void)
{
	static i2c_tp_t tp;
	t_attach(&tp);
	t_fingers(&tp);
	t_idle(&tp);
	t_line_lies(&tp);
	t_gone(&tp);
	t_wrong(&tp);
	t_fuzz();
	printf("i2c_touchpad: %d passed, %d failed\n", passes, fails);
	if (!fails) printf("ALL PASS\n");
	return fails != 0;
}
