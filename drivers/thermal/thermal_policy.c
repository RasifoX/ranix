/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * The thermal guard's policy, apart from the MSRs so the host can test it.
 *
 * The CPU throttles itself at its TCC activation point, TjMax less the offset
 * the firmware set (Casper's i5-7200U: 100 - 5 = 95 C). The guard is the layer
 * above that, for when the hardware's own throttling is not enough: it steps
 * one degree past the TCC point, and at TjMax - 4 at the latest (with no
 * offset), as a platform's ACPI passive trip does (Casper: 96 C, critical 98 C;
 * Linux throttles nothing below them). A fixed 78 C, the first rule, cut the
 * package from 25 W to 9 W within two seconds of a kernel build that Linux ran
 * at full power at 88 to 95 C: clang ran 7-10% slower (Casper, 12-20).
 */
#include <kernel/thermal_policy.h>

#define STEP_MW     2000
#define FLOOR_MW    5000
#define EMERG_MW    3000
#define RAISE_EVERY 4          /* periods of 250 ms: 2 W up per second */
#define CLEAR_BELOW 6          /* degrees under the step point before raising */

thermal_trips_t thermal_trips_for(uint32_t tjmax, uint32_t tcc_offset)
{
	thermal_trips_t t;
	uint32_t tcc = tcc_offset < tjmax ? tjmax - tcc_offset : tjmax;
	uint32_t step = tcc + 1;
	if (step > tjmax - 4) step = tjmax - 4;
	t.step_c = step;
	t.emerg_c = tjmax - 2 > step ? tjmax - 2 : step + 1;
	t.clear_c = step > CLEAR_BELOW ? step - CLEAR_BELOW : 0;
	return t;
}

uint32_t thermal_next_limit(const thermal_trips_t *tr, uint32_t temp, uint32_t limit_mw,
                            uint32_t firmware_mw, uint32_t *calm_periods)
{
	if (temp >= tr->emerg_c) { *calm_periods = 0; return EMERG_MW; }
	if (temp >= tr->step_c) {
		*calm_periods = 0;
		uint32_t from = limit_mw ? limit_mw : firmware_mw;
		return from > FLOOR_MW + STEP_MW ? from - STEP_MW : FLOOR_MW;
	}
	if (temp >= tr->clear_c || !limit_mw) { *calm_periods = 0; return limit_mw; }
	if (++*calm_periods < RAISE_EVERY) return limit_mw;
	*calm_periods = 0;
	return limit_mw + STEP_MW >= firmware_mw ? 0 : limit_mw + STEP_MW;
}
