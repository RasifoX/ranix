/* SPDX-License-Identifier: ISC */
/* Adapted for Ranix from OpenBSD sys/dev/i2c/ihidev.c, revision 1.47, git mirror
 * commit 95f59ea3d01d (2026-12). What was changed: drivers/i2c/NOTICE. */
/*
 * HID-over-i2c driver
 *
 * https://msdn.microsoft.com/en-us/library/windows/hardware/dn642101%28v=vs.85%29.aspx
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

#include "ihidev.h"

/* 7.2 - commands, in the high byte of the command register */
#define I2C_HID_CMD_RESET	0x1
#define I2C_HID_CMD_GET_REPORT	0x2
#define I2C_HID_CMD_SET_REPORT	0x3
#define I2C_HID_CMD_SET_POWER	0x8
#define I2C_HID_POWER_ON	0x0
#define I2C_HID_POWER_OFF	0x1
#define I2C_HID_FEATURE		0x3

#define MAX_FEATURE	32
#define RESET_TRIES	50	/* x 100 ms: 7.2.1 gives the device 5 seconds */

static void
ihidev_sleep(struct ihidev_softc *sc, unsigned ms)
{
	sc->sc_tag->delay(sc->sc_tag->cookie, ms * 1000);
}

static int
ihidev_attn(struct ihidev_softc *sc)
{
	return sc->sc_attn != NULL ? sc->sc_attn(sc->sc_cookie) : -1;
}

static int
ihidev_read_reg(struct ihidev_softc *sc, uint16_t reg, void *buf, int len)
{
	uint8_t cmd[2] = { (uint8_t)reg, (uint8_t)(reg >> 8) };

	return dwiic_xfer(sc->sc_tag, sc->sc_addr, cmd, sizeof(cmd), buf, len);
}

static int
ihidev_command(struct ihidev_softc *sc, uint8_t arg, uint8_t op)
{
	uint16_t reg = sc->hid_desc[IHD_COMMAND_REG];
	uint8_t cmd[4] = { (uint8_t)reg, (uint8_t)(reg >> 8), arg, op };

	return dwiic_xfer(sc->sc_tag, sc->sc_addr, cmd, sizeof(cmd), NULL, 0);
}

int
ihidev_power(struct ihidev_softc *sc, int on)
{
	return ihidev_command(sc, on ? I2C_HID_POWER_ON : I2C_HID_POWER_OFF,
	    I2C_HID_CMD_SET_POWER);
}

/*
 * 7.2.2.4 - "The protocol is optimized for Report < 15.  If a report ID >= 15
 * is necessary, then the Report ID in the Low Byte must be set to 1111 and a
 * Third Byte is appended to the protocol.  This Third Byte contains the
 * entire/actual report ID."
 */
static int
ihidev_feature_cmd(struct ihidev_softc *sc, uint8_t *cmd, int op, int id)
{
	int n = 0;

	cmd[n++] = (uint8_t)sc->hid_desc[IHD_COMMAND_REG];
	cmd[n++] = (uint8_t)(sc->hid_desc[IHD_COMMAND_REG] >> 8);
	cmd[n++] = (uint8_t)((id >= 15 ? 15 : id) | I2C_HID_FEATURE << 4);
	cmd[n++] = (uint8_t)op;
	if (id >= 15)
		cmd[n++] = (uint8_t)id;
	cmd[n++] = (uint8_t)sc->hid_desc[IHD_DATA_REG];
	cmd[n++] = (uint8_t)(sc->hid_desc[IHD_DATA_REG] >> 8);
	return n;
}

int
ihidev_get_feature(struct ihidev_softc *sc, int id, void *data, int len)
{
	uint8_t cmd[8] = { 0 }, rep[MAX_FEATURE + 3] = { 0 };
	int n = 0;

	if (len <= 0 || len > MAX_FEATURE)
		return 1;
	n = ihidev_feature_cmd(sc, cmd, I2C_HID_CMD_GET_REPORT, id);
	/* 7.2.2.2 - a 2-byte length value, the report id, and then the report */
	if (dwiic_xfer(sc->sc_tag, sc->sc_addr, cmd, n, rep, len + 3))
		return 1;
	if (rep[2] != id)
		return 1;
	memcpy(data, rep + 3, (size_t)len);
	return 0;
}

int
ihidev_set_feature(struct ihidev_softc *sc, int id, const void *data, int len)
{
	uint8_t cmd[8 + 3 + MAX_FEATURE] = { 0 };
	int n = 0, report_len = 2 + 1 + len;

	if (len <= 0 || len > MAX_FEATURE)
		return 1;
	n = ihidev_feature_cmd(sc, cmd, I2C_HID_CMD_SET_REPORT, id);
	cmd[n++] = (uint8_t)report_len;
	cmd[n++] = (uint8_t)(report_len >> 8);
	cmd[n++] = (uint8_t)id;
	memcpy(cmd + n, data, (size_t)len);
	return dwiic_xfer(sc->sc_tag, sc->sc_addr, cmd, n + len, NULL, 0);
}

static int
ihidev_reset(struct ihidev_softc *sc)
{
	int i = 0, before = 0;
	uint8_t buf[2] = { 0xff, 0xff };

	if (ihidev_power(sc, 1))
		return 1;
	ihidev_sleep(sc, 100);

	if (ihidev_command(sc, 0, I2C_HID_CMD_RESET)) {
		ihidev_power(sc, 0);
		return 1;
	}

	/* 7.2.1 - the device answers with an empty report within 5 seconds */
	for (i = 0; i < RESET_TRIES; i++) {
		ihidev_sleep(sc, 100);
		before = ihidev_attn(sc);
		if (dwiic_xfer(sc->sc_tag, sc->sc_addr, NULL, 0, buf, sizeof(buf)))
			continue;
		if (buf[0] == 0 && buf[1] == 0) {
			sc->sc_attn_seen = before == 1 && ihidev_attn(sc) == 0;
			return 0;
		}
	}
	return 1;
}

static int
ihidev_stop(struct ihidev_softc *sc, const char *why)
{
	sc->sc_why = why;
	ihidev_free(sc);
	return 1;
}

int
ihidev_attach(struct ihidev_softc *sc, uint16_t want_vendor)
{
	uint8_t raw[IHIDEV_DESC_SIZE] = { 0 };
	int i = 0;

	sc->sc_why = NULL;
	sc->sc_attn_seen = 0;

	/*
	 * 5.2.2 - HID Descriptor Retrieval. Until it has been read and is one,
	 * nothing but the number of its register is sent to that address. A
	 * sleeping device may leave the first call unanswered.
	 */
	for (i = 0; i < 3; i++) {
		if (!ihidev_read_reg(sc, sc->sc_hid_desc_addr, raw, sizeof(raw)))
			break;
		ihidev_sleep(sc, 20);
	}
	if (i == 3)
		return ihidev_stop(sc, "no answer at its address");
	for (i = 0; i < IHD_WORDS; i++)
		sc->hid_desc[i] = (uint16_t)(raw[2 * i] | raw[2 * i + 1] << 8);

	/* must be v01.00, and 30 bytes for that */
	if (sc->hid_desc[IHD_VERSION] != 0x0100 ||
	    sc->hid_desc[IHD_LENGTH] != IHIDEV_DESC_SIZE)
		return ihidev_stop(sc, "no HID descriptor there");
	if (want_vendor && sc->hid_desc[IHD_VENDOR] != want_vendor)
		return ihidev_stop(sc, "another vendor's device");
	sc->sc_reportlen = sc->hid_desc[IHD_REPORT_LEN];
	sc->sc_isize = sc->hid_desc[IHD_MAX_INPUT];
	if (sc->sc_reportlen == 0 || sc->sc_reportlen > IHIDEV_MAX_REPDESC ||
	    sc->sc_isize < 4 || sc->sc_isize > IHIDEV_MAX_INPUT)
		return ihidev_stop(sc, "sizes out of range");

	if (ihidev_reset(sc))
		return ihidev_stop(sc, "no answer to the reset");

	ihidev_free(sc);
	sc->sc_report = tp_zalloc((size_t)sc->sc_reportlen);
	if (sc->sc_report == NULL)
		return ihidev_stop(sc, "no memory");
	if (ihidev_read_reg(sc, sc->hid_desc[IHD_REPORT_REG], sc->sc_report,
	    sc->sc_reportlen))
		return ihidev_stop(sc, "no report descriptor");
	return 0;
}

void
ihidev_free(struct ihidev_softc *sc)
{
	if (sc->sc_report != NULL)
		tp_free(sc->sc_report);
	sc->sc_report = NULL;
}

int
ihidev_input(struct ihidev_softc *sc, const uint8_t **rep)
{
	int psize = 0;

	if (dwiic_xfer(sc->sc_tag, sc->sc_addr, NULL, 0, sc->sc_ibuf, sc->sc_isize))
		return -1;

	/*
	 * 6.1.1 - First two bytes are the packet length, which must be less
	 * than or equal to wMaxInputLength
	 */
	psize = sc->sc_ibuf[0] | sc->sc_ibuf[1] << 8;
	if (psize <= 2 || psize > sc->sc_isize)
		return 0;
	*rep = sc->sc_ibuf + 2;
	return psize - 2;
}
