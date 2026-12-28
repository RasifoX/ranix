/* SPDX-License-Identifier: ISC */
/* Adapted for Ranix from OpenBSD sys/dev/i2c/ihidev.h, revision 1.12, git mirror
 * commit 95f59ea3d01d (2026-12). What was changed: drivers/i2c/NOTICE. */
/*
 * HID-over-i2c driver
 *
 * Copyright (c) 2015, 2016 joshua stein <jcs@openbsd.org>
 *
 * Permission to use, copy, modify, and distribute this software for any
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
#ifndef I2C_IHIDEV_H
#define I2C_IHIDEV_H

#include "dwiic.h"

/* 5.1.1 - HID Descriptor Format: sixteen little-endian words, by index */
enum {
	IHD_LENGTH, IHD_VERSION, IHD_REPORT_LEN, IHD_REPORT_REG, IHD_INPUT_REG,
	IHD_MAX_INPUT, IHD_OUTPUT_REG, IHD_MAX_OUTPUT, IHD_COMMAND_REG, IHD_DATA_REG,
	IHD_VENDOR, IHD_PRODUCT, IHD_DEVICE_VERSION, IHD_WORDS
};
#define IHIDEV_DESC_SIZE	30	/* those and four reserved bytes */
#define IHIDEV_MAX_REPDESC	4096
#define IHIDEV_MAX_INPUT	256

struct ihidev_softc {
	struct dwiic_softc *sc_tag;
	uint8_t		sc_addr;
	uint16_t	sc_hid_desc_addr;
	/* 1: the attention line is asserted, 0: it is not, -1: not known. May be NULL */
	int		(*sc_attn)(void *cookie);
	void		*sc_cookie;

	uint16_t	hid_desc[IHD_WORDS];
	uint8_t		*sc_report;	/* the report descriptor */
	int		sc_reportlen;
	int		sc_isize;
	uint8_t		sc_ibuf[IHIDEV_MAX_INPUT];
	int		sc_attn_seen;	/* the line told of the reset's answer and fell after it */
	const char	*sc_why;	/* what the attach stopped at */
};

/* 0, or 1 with sc_why. want_vendor 0: any. */
int	ihidev_attach(struct ihidev_softc *, uint16_t want_vendor);
void	ihidev_free(struct ihidev_softc *);
int	ihidev_power(struct ihidev_softc *, int on);
/* type 3, a feature report: its len bytes without the ID */
int	ihidev_get_feature(struct ihidev_softc *, int id, void *data, int len);
int	ihidev_set_feature(struct ihidev_softc *, int id, const void *data, int len);
/* The waiting input report, its ID first: the bytes, 0: none waits, -1: no answer */
int	ihidev_input(struct ihidev_softc *, const uint8_t **rep);

#endif
