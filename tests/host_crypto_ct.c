/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Does kernel/lib's cryptography branch on a secret, or use one as a memory
 * index? Every secret is marked undefined for valgrind's memcheck, which then
 * reports each jump and each address that depends on it. tests/crypto_ct.sh
 * runs this; argument "leak" does it wrong on purpose, to show that such a
 * thing is seen. chacha20poly1305_open is not here: whether the tag is right is
 * its public answer, and the parts it is made of are all below. */
#include <stdio.h>
#include <string.h>
#include <valgrind/memcheck.h>
#include <kernel/lib/blake2s.h>
#include <kernel/lib/chacha20poly1305.h>
#include <kernel/lib/ct.h>
#include <kernel/lib/curve25519.h>

#define SECRET(x) VALGRIND_MAKE_MEM_UNDEFINED(&(x), sizeof(x))

int main(int argc, char **argv)
{
	static uint8_t key[32], text[1500], out[1516], tag[16], point[32] = { 9 }, h[32];
	uint8_t nonce[24] = { 1, 2, 3 };
	volatile int sink = 0;
	poly1305_t p;
	for (size_t i = 0; i < sizeof(key); i++) key[i] = (uint8_t)(i * 7 + 1);
	if (!RUNNING_ON_VALGRIND) { printf("crypto_ct: not under valgrind, nothing checked\n"); return 2; }

	/* what the C library's own start does wrong is not counted */
	unsigned before = VALGRIND_COUNT_ERRORS;
	fprintf(stderr, "-- the secrets --\n");
	SECRET(key); SECRET(text);
	if (argc > 1 && !strcmp(argv[1], "leak") && (key[3] & 1)) sink++;
	chacha20poly1305_seal(out, text, sizeof(text), nonce, 12, nonce, key);
	xchacha20poly1305_seal(out, text, sizeof(text), nonce, 12, nonce, key);
	poly1305_init(&p, key);
	poly1305_update(&p, text, 777);
	poly1305_final(&p, tag);
	sink ^= ct_differs(tag, out, 16) & 0;
	blake2s(h, 32, text, sizeof(text), key, 32);
	blake2s_hmac(h, text, 100, key, 32);
	curve25519_public(h, key);
	SECRET(point);
	curve25519(h, key, point);
	ct_wipe(key, sizeof(key));
	unsigned found = VALGRIND_COUNT_ERRORS - before;
	printf("crypto_ct: %u places depend on a secret\n", found);
	return found ? 9 : 0;
}
