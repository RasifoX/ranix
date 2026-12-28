/* SPDX-License-Identifier: ISC */
/* Adapted for Ranix from OpenBSD sys/dev/hid/hidmtvar.h, git mirror commit
 * 95f59ea3d01d (2026-12). What was changed: drivers/i2c/NOTICE. */
/*
 * Copyright (c) 2016 joshua stein <jcs@openbsd.org>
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
#ifndef I2C_HIDMT_H
#define I2C_HIDMT_H

#include "compat.h"
#include "hid.h"

#define HIDMT_MAX_CONTACTS	5
#define HIDMT_MAX_INPUTS	64
#define HIDMT_MAX_REPORT	256	/* bytes; the size is computed from the descriptor */

struct hidmt_data {
	int32_t			usage;
	struct hid_location	loc;
};

struct hidmt_contact {
	int	x, y;
	int	tip;
	int	confidence;
	int	contactid;
	int	seen;		/* in the frame being put together */
	int	used;		/* the slot is this contact's */
	int	tracking;	/* what evdev calls it */
};

struct input_dev;

struct hidmt {
	/* a feature report's bytes without its ID; 0 when it went well */
	int	(*get_report)(void *cookie, int id, void *data, int len);
	int	(*set_report)(void *cookie, int id, const void *data, int len);
	void	*cookie;

	int	sc_rep_input, sc_rep_input_size;
	int	sc_rep_config, sc_rep_cap;

	struct hidmt_data sc_inputs[HIDMT_MAX_INPUTS];
	int	sc_ninputs;

	int	sc_clickpad;
	int	sc_num_contacts;
	int	sc_minx, sc_maxx, sc_miny, sc_maxy;
	int	sc_resx, sc_resy;	/* units per mm, 0: not told */

	struct hidmt_contact sc_contacts[HIDMT_MAX_CONTACTS];
	int	sc_expected, sc_got;	/* contacts of the frame, and those that came */
	int	sc_next_tracking;
	int	sc_buttons;
	int	sc_down;		/* fingers on the pad */

	struct input_dev *dev;
};

/* 0, or 1: not a touchpad this can drive. Asks the device for its capabilities. */
int	hidmt_setup(struct hidmt *, const void *desc, int len);
/* The multitouch mode, and reports of both fingers and buttons */
int	hidmt_set_modes(struct hidmt *, const void *desc, int len);
/* The evdev device; 0, or 1 when there is no node for it */
int	hidmt_attach(struct hidmt *, const char *name, uint16_t vendor,
	    uint16_t product, uint16_t version);
/* One input report, its ID first */
void	hidmt_input(struct hidmt *, const uint8_t *rep, int len);
/* Every finger and button up: the device went quiet, or goes */
void	hidmt_release(struct hidmt *);

#endif
