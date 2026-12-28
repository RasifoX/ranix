/* SPDX-License-Identifier: ISC */
/* Adapted for Ranix from OpenBSD sys/dev/ic/dwiic.c, revision 1.21, git mirror
 * commit 95f59ea3d01d (2026-12). What was changed: drivers/i2c/NOTICE. */
/*
 * Synopsys DesignWare I2C controller
 *
 * Copyright (c) 2015-2017 joshua stein <jcs@openbsd.org>
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include "dwiic.h"
#include "dwiicreg.h"

#define IDLE_TRIES	200	/* x 100 us: the bus is still busy */
#define ENABLE_TRIES	100	/* x 25 us */
#define DATA_TRIES	500	/* x 100 us without one more byte */
#define STOP_TRIES	500	/* x 100 us */

static uint32_t
dwiic_read(struct dwiic_softc *sc, int offset)
{
	return sc->rd(sc->cookie, offset);
}

static void
dwiic_write(struct dwiic_softc *sc, int offset, uint32_t val)
{
	sc->wr(sc->cookie, offset, val);
}

static void
DELAY(struct dwiic_softc *sc, unsigned us)
{
	sc->delay(sc->cookie, us);
}

int
dwiic_init(struct dwiic_softc *sc)
{
	uint32_t reg = 0;
	int tx = 0, rx = 0;

	/* make sure we're talking to a device we know */
	reg = dwiic_read(sc, DW_IC_COMP_TYPE);
	if (reg != DW_IC_COMP_TYPE_VALUE)
		return 1;

	/* disable the adapter */
	if (dwiic_enable(sc, 0))
		return 1;
	dwiic_write(sc, DW_IC_INTR_MASK, 0);

	/* fast-mode SCL timing parameters */
	dwiic_write(sc, DW_IC_FS_SCL_HCNT, sc->fs_hcnt);
	dwiic_write(sc, DW_IC_FS_SCL_LCNT, sc->fs_lcnt);

	/* SDA hold time */
	reg = dwiic_read(sc, DW_IC_COMP_VERSION);
	if (reg >= DW_IC_SDA_HOLD_MIN_VERS)
		dwiic_write(sc, DW_IC_SDA_HOLD, sc->sda_hold_time);

	/* FIFO threshold levels */
	reg = dwiic_read(sc, DW_IC_COMP_PARAM_1);
	tx = DW_IC_TX_FIFO_DEPTH(reg);
	rx = DW_IC_RX_FIFO_DEPTH(reg);
	sc->fifo_depth = tx < rx ? tx : rx;
	if (sc->fifo_depth < 2)
		sc->fifo_depth = 16;	/* it does not say: the smallest known */
	if (sc->fifo_depth > 64)
		sc->fifo_depth = 64;
	dwiic_write(sc, DW_IC_TX_TL, sc->fifo_depth / 2);
	dwiic_write(sc, DW_IC_RX_TL, 0);

	/* configure as i2c master with fast speed */
	dwiic_write(sc, DW_IC_CON, DW_IC_CON_MASTER | DW_IC_CON_SLAVE_DISABLE |
	    DW_IC_CON_RESTART_EN | DW_IC_CON_SPEED_FAST);
	return 0;
}

int
dwiic_enable(struct dwiic_softc *sc, int enable)
{
	int retries = 0;

	for (retries = ENABLE_TRIES; retries > 0; retries--) {
		dwiic_write(sc, DW_IC_ENABLE, enable);
		if ((dwiic_read(sc, DW_IC_ENABLE_STATUS) & 1) == (uint32_t)enable)
			return 0;
		DELAY(sc, 25);
	}
	return 1;
}

/* The transfer is over, badly: what is left in the FIFOs goes with the enable bit */
static int
dwiic_fail(struct dwiic_softc *sc)
{
	sc->abort_source = 0;
	if (dwiic_read(sc, DW_IC_RAW_INTR_STAT) & DW_IC_INTR_TX_ABRT)
		sc->abort_source = dwiic_read(sc, DW_IC_TX_ABRT_SOURCE);
	dwiic_read(sc, DW_IC_CLR_TX_ABRT);
	dwiic_enable(sc, 0);
	return 1;
}

int
dwiic_xfer(struct dwiic_softc *sc, uint8_t addr, const void *cmdbuf, int cmdlen,
    void *buf, int len)
{
	const uint8_t *c = cmdbuf;
	uint8_t *b = buf;
	uint32_t cmd = 0, st = 0;
	int retries = 0, avail = 0, room = 0, x = 0, readpos = 0;

	if (cmdlen < 0 || len < 0 || cmdlen + len == 0 || cmdlen > sc->fifo_depth)
		return 1;

	/* wait for bus to be idle */
	for (retries = IDLE_TRIES; retries > 0; retries--) {
		st = dwiic_read(sc, DW_IC_STATUS);
		if (!(st & DW_IC_STATUS_ACTIVITY))
			break;
		DELAY(sc, 100);
	}
	if (st & DW_IC_STATUS_ACTIVITY)
		return dwiic_fail(sc);

	/* disable controller, set slave address, no interrupts */
	if (dwiic_enable(sc, 0))
		return 1;
	dwiic_write(sc, DW_IC_TAR, addr);
	dwiic_write(sc, DW_IC_INTR_MASK, 0);
	dwiic_read(sc, DW_IC_CLR_INTR);
	if (dwiic_enable(sc, 1))
		return 1;

	/* send our command, one byte at a time; the FIFO is empty and holds it */
	for (x = 0; x < cmdlen; x++) {
		cmd = c[x];
		/* STOP after the last byte of the transfer */
		if (x == cmdlen - 1 && len == 0)
			cmd |= DW_IC_DATA_CMD_STOP;
		dwiic_write(sc, DW_IC_DATA_CMD, cmd);
	}

	x = 0;
	retries = DATA_TRIES;
	while (readpos < len) {
		/* a STOP nobody asked for: the FIFO ran dry and the bytes to come are not ours */
		if (x > 0 && x < len &&
		    (dwiic_read(sc, DW_IC_RAW_INTR_STAT) & DW_IC_INTR_STOP_DET))
			return dwiic_fail(sc);
		/*
		 * Ask for as many bytes as both FIFOs have room for: what was
		 * asked and not yet fetched must fit the receiving one.
		 */
		room = sc->fifo_depth - (int)dwiic_read(sc, DW_IC_TXFLR);
		for (; x < len && x - readpos < sc->fifo_depth && room > 0; x++, room--) {
			cmd = DW_IC_DATA_CMD_READ;
			/* RESTART when we're reversing direction */
			if (x == 0 && cmdlen > 0)
				cmd |= DW_IC_DATA_CMD_RESTART;
			if (x == len - 1)
				cmd |= DW_IC_DATA_CMD_STOP;
			dwiic_write(sc, DW_IC_DATA_CMD, cmd);
		}

		avail = (int)dwiic_read(sc, DW_IC_RXFLR);
		if (avail <= 0) {
			if (dwiic_read(sc, DW_IC_RAW_INTR_STAT) & DW_IC_INTR_TX_ABRT)
				return dwiic_fail(sc);	/* nobody at that address */
			if (--retries == 0)
				return dwiic_fail(sc);
			/* the first time, half of what was asked for is still to pass */
			DELAY(sc, retries == DATA_TRIES - 1 && readpos == 0 ?
			    (unsigned)(cmdlen + x) * sc->byte_us / 2 + 100 : 100);
			continue;
		}
		retries = DATA_TRIES;
		for (; avail > 0 && readpos < x; avail--)
			b[readpos++] = (uint8_t)dwiic_read(sc, DW_IC_DATA_CMD);

		/* the rest comes in its own time: asleep, and back before the FIFO is empty */
		if (readpos < len)
			DELAY(sc, (unsigned)(x - readpos) * sc->byte_us / 2 + 20);
	}

	for (retries = STOP_TRIES; retries > 0; retries--) {
		st = dwiic_read(sc, DW_IC_RAW_INTR_STAT);
		if (st & (DW_IC_INTR_STOP_DET | DW_IC_INTR_TX_ABRT))
			break;
		DELAY(sc, 100);
	}
	if ((st & DW_IC_INTR_TX_ABRT) || !(st & DW_IC_INTR_STOP_DET))
		return dwiic_fail(sc);
	return 0;
}
