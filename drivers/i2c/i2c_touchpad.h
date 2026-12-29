/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef I2C_TOUCHPAD_H
#define I2C_TOUCHPAD_H

#include "ihidev.h"
#include "hidmt.h"

/*
 * A Precision Touchpad on a DesignWare I2C controller, asked in turn. No part of
 * this knows the kernel: the registers, the attention line and the waits come
 * through functions, so tests/host_i2c_touchpad.c runs all of it on a model.
 */
typedef struct {
	struct dwiic_softc  bus;       /* its functions and timing: set by the caller */
	struct ihidev_softc hid;       /* sc_addr, sc_hid_desc_addr, sc_attn, sc_cookie as well */
	struct hidmt        mt;
	const char         *acpi_name; /* "ELAN07C8:00", or NULL */
	uint16_t            want_vendor;

	int      attn_ok;              /* the attention line has shown that it tells of reports */
	int      attn_bad;             /* and this time that it does not: not asked again */
	int      good, silent, empty;  /* in a row: told and there, there and not told, told and not there */
	int      errors;               /* in a row */
	uint64_t last_report, last_look;   /* ns */

	uint64_t n_looks, n_reads, n_reports, n_errors;   /* for /proc/hwdiag */
	uint64_t n_released;       /* fingers taken for lifted after RELEASE_NS without a word */
} i2c_tp_t;

/* Finds the device, sets it up and adds its evdev node (once). 0, or 1 with
 * tp->hid.sc_why. Takes up to some 6 seconds when the device does not answer. */
int  i2c_tp_attach(i2c_tp_t *tp, uint64_t now);
/* One look at the device. The microseconds until the next, 0: it no longer answers. */
unsigned i2c_tp_step(i2c_tp_t *tp, uint64_t now);

#endif
