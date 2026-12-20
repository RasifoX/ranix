/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef THERMAL_POLICY_H
#define THERMAL_POLICY_H

#ifdef HOST_TEST
#include <stdint.h>
#else
#include <uapi/types.h>
#endif

/* Where the package power limit steps, from what the CPU says about itself. */
typedef struct {
	uint32_t step_c;    /* at or above: down 2 W per period */
	uint32_t emerg_c;   /* at or above: 3 W at once */
	uint32_t clear_c;   /* below: back up 2 W per second */
} thermal_trips_t;

/* tjmax: MSR_TEMPERATURE_TARGET[23:16]; tcc_offset: [29:24], the firmware's
 * margin below TjMax where the CPU starts throttling itself (0: none). */
thermal_trips_t thermal_trips_for(uint32_t tjmax, uint32_t tcc_offset);

/* The next limit in mW (0 = the firmware's) for this temperature. */
uint32_t thermal_next_limit(const thermal_trips_t *tr, uint32_t temp, uint32_t limit_mw,
                            uint32_t firmware_mw, uint32_t *calm_periods);

#endif
