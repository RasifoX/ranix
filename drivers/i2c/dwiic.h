/* SPDX-License-Identifier: ISC */
/* Adapted for Ranix from OpenBSD sys/dev/ic/dwiicvar.h, git mirror commit
 * 95f59ea3d01d (2026-12). What was changed: drivers/i2c/NOTICE. */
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
#ifndef I2C_DWIIC_H
#define I2C_DWIIC_H

#include "compat.h"

struct dwiic_softc {
	/* the registers, and a wait: given by the PCI glue, or by a test's model */
	void		*cookie;
	uint32_t	(*rd)(void *cookie, int offset);
	void		(*wr)(void *cookie, int offset, uint32_t val);
	void		(*delay)(void *cookie, unsigned us);

	uint16_t	fs_hcnt, fs_lcnt;	/* SCL high and low, in input clocks */
	uint32_t	sda_hold_time;
	unsigned	byte_us;		/* one byte and its ACK on the wire, about */
	int		fifo_depth;
	uint32_t	abort_source;		/* why the last transfer failed, 0: a time limit */
};

int	dwiic_init(struct dwiic_softc *);		/* 0, or 1: not this controller */
int	dwiic_enable(struct dwiic_softc *, int);
/* cmdlen bytes out, then (after a repeated start) len bytes in; either may be 0.
 * 0, or 1 when nothing answered or a time limit passed. Task context. */
int	dwiic_xfer(struct dwiic_softc *, uint8_t addr, const void *cmd,
	    int cmdlen, void *buf, int len);

#endif
