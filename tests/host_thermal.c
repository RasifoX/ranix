/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The thermal guard's policy (drivers/thermal/thermal_policy.c) on a host:
 * trips from TjMax and the TCC offset, and the limit's walk down and back.
 *   cc -DHOST_TEST -I. -Iinclude tests/host_thermal.c drivers/thermal/thermal_policy.c */
#include <stdio.h>
#include <kernel/thermal_policy.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

int main(void)
{
	/* Casper's i5-7200U: TjMax 100, offset 5, so the CPU throttles at 95; the
	 * platform's passive trip is 96 and its critical one 98 */
	thermal_trips_t c = thermal_trips_for(100, 5);
	CHECK(c.step_c == 96 && c.emerg_c == 98 && c.clear_c == 90, "casper %u %u %u", c.step_c, c.emerg_c, c.clear_c);
	/* no offset: TjMax - 4, as a typical passive trip */
	thermal_trips_t z = thermal_trips_for(100, 0);
	CHECK(z.step_c == 96 && z.emerg_c == 98, "no offset %u %u", z.step_c, z.emerg_c);
	/* a large offset (a thin laptop's firmware): one past its TCC point */
	thermal_trips_t l = thermal_trips_for(105, 20);
	CHECK(l.step_c == 86 && l.emerg_c == 103 && l.clear_c == 80, "offset 20 %u %u %u", l.step_c, l.emerg_c, l.clear_c);
	/* an offset as large as TjMax itself stays sane */
	thermal_trips_t w = thermal_trips_for(90, 63);
	CHECK(w.step_c < w.emerg_c && w.emerg_c <= 90 && w.clear_c < w.step_c, "wild %u %u %u", w.step_c, w.emerg_c, w.clear_c);
	/* every TjMax the guard accepts: step < emergency <= TjMax, clear < step */
	for (uint32_t tj = 70; tj <= 125; tj++)
		for (uint32_t off = 0; off < 64; off++) {
			thermal_trips_t t = thermal_trips_for(tj, off);
			CHECK(t.clear_c < t.step_c && t.step_c < t.emerg_c && t.emerg_c <= tj && t.step_c <= tj - 4,
			      "tj %u off %u: %u %u %u", tj, off, t.clear_c, t.step_c, t.emerg_c);
		}

	/* where Linux ran the kernel build (88-95 C) the guard does nothing */
	uint32_t calm = 0, lim = 0;
	for (uint32_t temp = 60; temp <= 95; temp++) {
		lim = thermal_next_limit(&c, temp, lim, 25000, &calm);
		CHECK(lim == 0, "limited at %u C", temp);
	}
	/* at the step point: down 2 W per period to the 5 W floor */
	lim = thermal_next_limit(&c, 96, 0, 25000, &calm);
	CHECK(lim == 23000, "first step %u", lim);
	for (int i = 0; i < 20; i++) lim = thermal_next_limit(&c, 97, lim, 25000, &calm);
	CHECK(lim == 5000, "floor %u", lim);
	/* emergency */
	CHECK(thermal_next_limit(&c, 98, lim, 25000, &calm) == 3000, "emergency");
	/* between clear and step: hold */
	CHECK(thermal_next_limit(&c, 92, 9000, 25000, &calm) == 9000, "hold");
	/* below clear: up 2 W a second (4 periods), then back to the firmware's */
	calm = 0; lim = 21000;
	for (int i = 0; i < 3; i++) lim = thermal_next_limit(&c, 80, lim, 25000, &calm);
	CHECK(lim == 21000, "raised too soon %u", lim);
	lim = thermal_next_limit(&c, 80, lim, 25000, &calm);
	CHECK(lim == 23000, "raise %u", lim);
	for (int i = 0; i < 4; i++) lim = thermal_next_limit(&c, 80, lim, 25000, &calm);
	CHECK(lim == 0, "restore %u", lim);

	printf(fails ? "FAIL\n" : "OK host_thermal\n");
	return fails != 0;
}
