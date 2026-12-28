/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The controller and the touchpad of tests/host_i2c_touchpad.c and host_lpss_touchpad.c */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "drivers/i2c/dwiicreg.h"

static const uint8_t rdesc[] = {
#include "tests/i2c_touchpad/elan_04f3_3298.inc"
};

/* ---- the model ---- */

enum { REG_DESC = 1, REG_RDESC = 2, REG_INPUT = 3, REG_CMD = 5, REG_DATA = 6, INPUT_MAX_LEN = 64, REPORT_ID = 0x54 };

static struct {
	uint64_t now;                 /* ns */
	uint64_t due;                 /* when the byte on the wire is done */
	uint32_t enable, tar, raw, abort, tx[64];
	uint8_t  rx[64];
	int      ntx, nrx, bad;       /* bad: a FIFO ran over, or a read of nothing */
	int      busy;                /* between a START and its STOP */
	/* the device */
	uint8_t  w[64], resp[1024], cfg[256];
	int      nw, nresp, atresp, reading, writes;
	uint8_t  q[256][INPUT_MAX_LEN];
	int      head, tail, reset, power, resets;
	/* what is wrong today */
	int      absent, mute, dry_stop, line, garbage;
	uint16_t vendor, version;
	uint64_t accesses;
} m;
enum { LINE_GOOD, LINE_NONE, LINE_HIGH, LINE_LOW };

static void put16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

static void respond(void)
{
	unsigned reg = m.nw >= 2 ? (unsigned)(m.w[0] | m.w[1] << 8) : 0;
	memset(m.resp, 0, sizeof m.resp);
	m.nresp = m.atresp = 0;
	if (m.nw == 2 && reg == REG_DESC) {
		uint16_t d[13] = { 30, m.version, sizeof rdesc, REG_RDESC, REG_INPUT, INPUT_MAX_LEN, 4, 0, REG_CMD, REG_DATA, m.vendor, 0x3298, 0x0100 };
		for (int i = 0; i < 13; i++) put16(m.resp + 2 * i, d[i]);
	} else if (m.nw == 2 && reg == REG_RDESC) {
		memcpy(m.resp, rdesc, sizeof rdesc);
	} else if (m.nw == 6 && reg == REG_CMD && m.w[3] == 2) {
		int id = m.w[2] & 15;
		put16(m.resp, 4);
		m.resp[2] = (uint8_t)id;
		m.resp[3] = id == 2 ? 0x05 : m.cfg[id];   /* five fingers, button type 0: a clickpad */
	} else if (m.nw == 0) {
		if (m.reset) m.reset = 0;
		else if (m.head != m.tail) memcpy(m.resp, m.q[m.head++ % 256], INPUT_MAX_LEN);
	}
}

static void written(void)              /* a STOP after a write */
{
	unsigned reg = m.nw >= 2 ? (unsigned)(m.w[0] | m.w[1] << 8) : 0;
	m.writes++;
	if (reg != REG_CMD || m.nw < 4) return;
	if (m.w[3] == 1) { m.reset = 1; m.resets++; memset(m.cfg, 0, sizeof m.cfg); m.head = m.tail; }
	if (m.w[3] == 8) m.power = !m.w[2];
	if (m.w[3] == 3 && m.nw >= 10 && m.w[4] == REG_DATA && (m.w[6] | m.w[7] << 8) == m.nw - 6 && m.w[8] == (m.w[2] & 15))
		m.cfg[m.w[8]] = m.w[9];
}

static void stop(void)
{
	if (m.busy && !m.reading) written();
	m.busy = m.reading = 0;
	m.nw = 0;
	m.raw |= DW_IC_INTR_STOP_DET;
}

static void run(void)                  /* what the wire did until now */
{
	while (m.enable && m.ntx && m.due <= m.now) {
		uint32_t c = m.tx[0];
		if (m.absent || m.mute || m.tar != 0x15) {
			m.raw |= DW_IC_INTR_TX_ABRT | DW_IC_INTR_STOP_DET;
			m.abort = 1;
			m.ntx = m.busy = 0;
			return;
		}
		memmove(m.tx, m.tx + 1, sizeof m.tx - sizeof m.tx[0]);
		m.ntx--;
		if (!m.busy) { m.busy = 1; m.nw = 0; m.reading = 0; }
		if (c & DW_IC_DATA_CMD_READ) {
			if (!m.reading) { respond(); m.reading = 1; }
			if (m.nrx >= 64) { m.bad++; m.raw |= DW_IC_INTR_RX_OVER; }
			else m.rx[m.nrx++] = m.garbage ? (uint8_t)rand() : m.resp[m.atresp < 1023 ? m.atresp++ : 1023];
		} else if (m.nw < 64) m.w[m.nw++] = (uint8_t)c;
		m.due += 36000;
		if (c & DW_IC_DATA_CMD_STOP) stop();
		else if (!m.ntx && m.dry_stop && m.reading) stop();
	}
	if (m.due < m.now) m.due = m.now;
}

static uint32_t chip_rd(void *c, int off)
{
	(void)c;
	m.accesses++;
	m.now += 500;
	run();
	switch (off) {
	case DW_IC_COMP_TYPE:     return DW_IC_COMP_TYPE_VALUE;
	case DW_IC_COMP_VERSION:  return DW_IC_SDA_HOLD_MIN_VERS;
	case DW_IC_COMP_PARAM_1:  return 63u << 16 | 63u << 8;
	case DW_IC_ENABLE_STATUS: return m.enable;
	case DW_IC_STATUS:        return m.enable && (m.busy || m.ntx);
	case DW_IC_TXFLR:         return (uint32_t)m.ntx;
	case DW_IC_RXFLR:         return (uint32_t)m.nrx;
	case DW_IC_RAW_INTR_STAT: return m.raw;
	case DW_IC_TX_ABRT_SOURCE: return m.abort;
	case DW_IC_CLR_INTR:      m.raw = 0; return 0;
	case DW_IC_CLR_TX_ABRT:   m.raw &= ~(uint32_t)DW_IC_INTR_TX_ABRT; return 0;
	case DW_IC_DATA_CMD: {
		if (!m.nrx) { m.bad++; return 0; }
		uint8_t b = m.rx[0];
		memmove(m.rx, m.rx + 1, sizeof m.rx - 1);
		m.nrx--;
		return b;
	}
	}
	return 0;
}

static void chip_wr(void *c, int off, uint32_t v)
{
	(void)c;
	m.accesses++;
	m.now += 500;
	run();
	if (off == DW_IC_ENABLE) {
		if (!(v & 1)) { m.ntx = m.nrx = 0; m.busy = m.reading = 0; m.nw = 0; }
		if ((v & 1) && !m.enable) m.due = m.now + 36000;   /* the address */
		m.enable = v & 1;
	}
	if (off == DW_IC_TAR) { if (m.enable) m.bad++; m.tar = v; }
	if (off == DW_IC_DATA_CMD) {
		if (m.ntx >= 64 || !m.enable) { m.bad++; return; }
		if (!m.ntx && m.due < m.now + 36000) m.due = m.now + 36000;
		m.tx[m.ntx++] = v;
	}
}

static void delay(void *c, unsigned us) { (void)c; m.now += (uint64_t)us * 1000; run(); }

static int line(void *c)
{
	(void)c;
	m.accesses++;
	run();
	switch (m.line) {
	case LINE_NONE: return -1;
	case LINE_HIGH: return 0;
	case LINE_LOW:  return 1;
	}
	return m.reset || m.head != m.tail;
}

/* A report as the descriptor lays it out: buttons and count, scan time, then five
 * times confidence, tip, two spare bits, the ID, X and Y */
typedef struct { int id, tip, conf, x, y; } touch_t;
static void report(int button, int count, const touch_t *t, int n)
{
	uint8_t *p = m.q[m.tail++ % 256];
	memset(p, 0, INPUT_MAX_LEN);
	put16(p, 2 + 1 + 1 + 2 + 5 * 5);
	p[2] = REPORT_ID;
	p[3] = (uint8_t)(button | count << 4);
	for (int i = 0; i < n; i++) {
		uint8_t *c = p + 6 + 5 * i;
		c[0] = (uint8_t)(t[i].conf | t[i].tip << 1 | t[i].id << 4);
		put16(c + 1, (unsigned)t[i].x);
		put16(c + 3, (unsigned)t[i].y);
	}
}
