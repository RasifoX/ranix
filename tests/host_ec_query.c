/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* drivers/acpi/ec_query.h against a controller that keeps the rules, one that does not
 * answer, and methods' code. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "drivers/acpi/ec_query.h"

static int fails;
#define CHECK(c, w) do { if (!(c)) { printf("FAIL %s\n", w); fails++; } } while (0)

static struct { uint8_t queue[8]; int n, busy, dead, asked, early; uint8_t out; int full; } m;
static uint8_t in(uint16_t p)
{
	if (p == 0x62) { m.full = 0; return m.out; }
	if (m.dead == 2) return 0xFF;
	if (m.busy && !m.dead && !--m.busy && m.asked) { m.asked = 0; m.out = m.n ? m.queue[0] : 0; if (m.n) memmove(m.queue, m.queue + 1, (size_t)--m.n); m.full = 1; }
	return (uint8_t)((m.full ? 1 : 0) | (m.busy ? 2 : 0) | (m.n ? 0x20 : 0));
}
static void out(uint16_t p, uint8_t v)
{
	if (p != 0x66 || v != 0x84 || m.busy || m.full) m.early++;
	m.asked = 1;
	m.busy = 7;
}
static void rest(void) {}

int main(void)
{
	const ecq_io_t io = { in, out, rest, 0x62, 0x66 };
	CHECK(ecq_next(&io) == 0, "nothing to say");
	m.queue[0] = 0x33; m.queue[1] = 0x24; m.n = 2;
	CHECK(ecq_next(&io) == 0x33 && ecq_next(&io) == 0x24 && ecq_next(&io) == 0, "two events in turn");
	m.queue[0] = 0x0D; m.n = 1; m.full = 1; m.out = 0x55;
	CHECK(ecq_next(&io) == 0x0D, "an old answer is not taken for the event");
	CHECK(!m.early, "asked only when it can hear");
	m.queue[0] = 1; m.n = 1; m.dead = 1;
	CHECK(ecq_next(&io) == -1, "one that never answers");
	m.dead = 2;
	CHECK(ecq_next(&io) == 0, "no controller there");

	static const uint8_t plain[] = { 0x5B, 0x22, 0x0B, 0xE8, 0x03, 0x86, 'P', 'W', 'R', 'B', 0x0A, 0x80 };
	static const uint8_t from_root[] = { 0x86, '\\', 0x2E, '_', 'S', 'B', '_', 'P', 'W', 'R', 'B', 0x0A, 0x80 };
	static const uint8_t deep[] = { 0x86, '^', '^', 0x2F, 3, 'P', 'C', '0', '0', 'L', 'P', 'C', 'B', 'L', 'I', 'D', '0', 0x0A, 0x80 };
	static const uint8_t reads[] = { 0x70, 'P', 'W', 'R', 'B', 0x60, 0x86, 'B', 'A', 'T', '1', 0x0A, 0x80 };
	static const uint8_t cut[] = { 0x86, 0x2F, 9, 'P', 'W' };
	CHECK(aml_notifies(plain, sizeof plain, "PWRB") && aml_notifies(from_root, sizeof from_root, "PWRB"), "a method that tells the button");
	CHECK(aml_notifies(deep, sizeof deep, "LID0") && !aml_notifies(deep, sizeof deep, "PC00"), "the last of a path");
	CHECK(!aml_notifies(reads, sizeof reads, "PWRB") && aml_notifies(reads, sizeof reads, "BAT1"), "one that only reads it");
	CHECK(!aml_notifies(cut, sizeof cut, "PWRB") && !aml_notifies(cut, 1, "PWRB"), "code that ends early");
	puts(fails ? "FAIL" : "host_ec_query: OK");
	return fails != 0;
}
