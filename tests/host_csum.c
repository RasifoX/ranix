/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kernel/lib/csum.c against the definition: every length up to three packets and
 * many longer ones, any alignment, any split at an even place, random bytes and the
 * ones where a lost carry shows. `make hostpowertest` runs it. */
#include <kernel/lib/csum.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned long checks, fails;
#define CHECK(ok, ...) do { checks++; if (!(ok) && fails++ < 10) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } while (0)

/* RFC 1071, word by word in network order; the checksum in memory order */
static uint16_t plain(const uint8_t *p, size_t len, uint32_t start)
{
	uint64_t s = start;
	uint8_t b[2];
	uint16_t r;
	for (size_t i = 0; i < len; i += 2) s += (uint32_t)p[i] << 8 | (i + 1 < len ? p[i + 1] : 0);
	while (s >> 16) s = (s & 0xffff) + (s >> 16);
	b[0] = (uint8_t)(~s >> 8);
	b[1] = (uint8_t)~s;
	memcpy(&r, b, 2);
	return r;
}

static void fill(uint8_t *p, size_t n, int how)
{
	for (size_t i = 0; i < n; i++) p[i] = how == 0 ? (uint8_t)rand() : how == 1 ? 0xff : how == 2 ? 0 : (uint8_t)(rand() % 40 ? 0xff : rand());
}

/* n bytes at p, whole and in parts */
static void one(const uint8_t *p, size_t n)
{
	uint16_t want = plain(p, n, 0);
	size_t cut = n ? ((size_t)rand() % n) & ~(size_t)1 : 0;
	CHECK(inet_cksum(p, n) == want, "%zu bytes at %d: %04x, not %04x", n, (int)((uintptr_t)p & 15), inet_cksum(p, n), want);
	CHECK(inet_csum_fold(inet_csum_add(inet_csum_add(0, p, cut), p + cut, n - cut)) == want, "%zu bytes cut at %zu", n, cut);
	CHECK(inet_cksum_buf(inet_cksum(p, cut), p + cut, n - cut) == want || (want == 0xffff && !inet_cksum_buf(inet_cksum(p, cut), p + cut, n - cut)),
	      "%zu bytes from the checksum of %zu", n, cut);
}

int main(void)
{
	static uint8_t mem[65536 + 32];
	static const uint8_t rfc[8] = { 0x00, 0x01, 0xf2, 0x03, 0xf4, 0xf5, 0xf6, 0xf7 };
	uint8_t sum[2];
	uint16_t c = inet_cksum(rfc, sizeof(rfc));
	memcpy(sum, &c, 2);
	CHECK(sum[0] == 0x22 && sum[1] == 0x0d, "the example of RFC 1071: %02x%02x", sum[0], sum[1]);
	for (int how = 0; how < 4; how++) {
		fill(mem, sizeof(mem), how);
		for (size_t n = 0; n <= 4600; n++) one(mem + rand() % 17, n);
		for (int i = 0; i < 400; i++) one(mem + rand() % 17, (size_t)rand() % 65536);
		one(mem, 65535);
	}
	for (int i = 0; i < 20000; i++) {                 /* on top of a sum that is large already */
		uint32_t start = (uint32_t)rand() ^ (uint32_t)rand() << 16;
		size_t n = (size_t)rand() % 3000 & ~(size_t)1;
		uint32_t whole = start >> 1;
		uint8_t s[4];
		memcpy(s, &whole, 4);
		CHECK(inet_csum_fold(inet_csum_add(whole, mem, n)) == plain(mem, n, (uint32_t)(s[0] << 8 | s[1]) + (uint32_t)(s[2] << 8 | s[3])), "%zu bytes onto %08x", n, whole);
	}
	if (fails) printf("csum: FAILED %lu of %lu\n", fails, checks);
	else printf("csum: OK, %lu checks\n", checks);
	return fails != 0;
}
