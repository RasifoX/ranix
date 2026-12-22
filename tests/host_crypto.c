/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kernel/lib: ChaCha20, Poly1305, their AEAD, BLAKE2s and X25519 against the
 * published vectors (tests/data/crypto_vectors.h, RFC 7693 appendix B and E),
 * then the properties the vectors do not cover: any split of an update, any
 * alignment, in place, a flipped bit anywhere, points of small order.
 * Argument "long": also the 1,000,000 rounds of RFC 7748. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <kernel/lib/blake2s.h>
#include <kernel/lib/chacha20poly1305.h>
#include <kernel/lib/ct.h>
#include <kernel/lib/curve25519.h>
#include "tests/data/crypto_vectors.h"

static int fails, checks;
#define T(cond, ...) do { checks++; if (!(cond)) { printf("FAIL: " __VA_ARGS__); putchar('\n'); fails++; } } while (0)
#define N(a) ((int)(sizeof(a) / sizeof(*(a))))

/* hexadecimal text to bytes; returns the length */
static size_t hex(uint8_t *out, const char *s)
{
	size_t n = strlen(s) / 2;
	for (size_t i = 0; i < n; i++) {
		unsigned v;
		if (sscanf(s + 2 * i, "%2x", &v) != 1) { printf("FAIL: bad hex %s\n", s); exit(1); }
		out[i] = (uint8_t)v;
	}
	return n;
}

static int same(const uint8_t *got, const char *want)
{
	uint8_t w[1024];
	size_t n = hex(w, want);
	return memcmp(got, w, n) == 0;
}

/* a fixed pseudo-random sequence, so that a failure repeats */
static uint8_t rnd(void)
{
	static uint32_t x = 0x9e3779b9;
	x ^= x << 13; x ^= x >> 17; x ^= x << 5;
	return (uint8_t)(x >> 11);
}
static void fill(uint8_t *p, size_t n) { while (n--) *p++ = rnd(); }

static void test_chacha20(void)
{
	uint8_t key[32], nonce[16], in[1024], out[1024];
	chacha20_t c;
	for (int i = 0; i < N(v_block); i++) {
		hex(key, v_block[i].key); hex(nonce, v_block[i].nonce);
		memset(in, 0, 64);
		chacha20_init(&c, key, nonce, v_block[i].counter);
		chacha20_xor(&c, out, in, 64);
		T(same(out, v_block[i].out), "RFC 8439 A.1 block #%d", i + 1);
	}
	for (int i = 0; i < N(v_cipher); i++) {
		hex(key, v_cipher[i].key); hex(nonce, v_cipher[i].nonce);
		size_t n = hex(in, v_cipher[i].in);
		chacha20_init(&c, key, nonce, v_cipher[i].counter);
		chacha20_xor(&c, out, in, n);
		T(same(out, v_cipher[i].out), "RFC 8439 A.2 cipher #%d", i + 1);
		chacha20_init(&c, key, nonce, v_cipher[i].counter);
		chacha20_xor(&c, out, out, n);
		T(memcmp(out, in, n) == 0, "A.2 #%d back, in place", i + 1);
	}
	for (int i = 0; i < N(v_hchacha); i++) {
		hex(key, v_hchacha[i].key); hex(nonce, v_hchacha[i].nonce);
		hchacha20(out, key, nonce);
		T(same(out, v_hchacha[i].out), "HChaCha20 #%d", i + 1);
	}
}

/* the key stream alone, in one piece and in several */
static void test_stream(void)
{
	static uint8_t zero[3000], a[3000 + 1], b[3000 + 1];
	uint8_t key[32], nonce[12];
	for (size_t len = 0; len <= sizeof(zero); len += len < 200 ? 1 : 1 + rnd() % 32) {
		chacha20_t c, d, e;
		size_t first = len / 512 / 2 * 512;
		fill(key, sizeof(key)); fill(nonce, sizeof(nonce));
		chacha20_init(&c, key, nonce, 5);
		d = e = c;
		a[len] = b[len] = 0xa5;
		chacha20_xor(&c, a, zero, len);
		chacha20_stream(&d, b, len);
		T(memcmp(a, b, len + 1) == 0, "a stream of %zu bytes", len);
		chacha20_stream(&e, b, first);
		chacha20_stream(&e, b + first, len - first);
		T(memcmp(a, b, len + 1) == 0, "a stream of %zu bytes in two", len);
	}
}

static void test_poly1305(void)
{
	uint8_t key[32], nonce[12], text[1024], tag[16], tag2[16], block[64];
	poly1305_t p;
	for (int i = 0; i < N(v_poly); i++) {
		size_t n = hex(text, v_poly[i].text);
		hex(key, v_poly[i].key);
		poly1305_init(&p, key);
		poly1305_update(&p, text, n);
		poly1305_final(&p, tag);
		T(same(tag, v_poly[i].tag), "RFC 8439 A.3 poly1305 #%d", i + 1);
	}
	for (int i = 0; i < N(v_polykey); i++) {
		chacha20_t c;
		hex(key, v_polykey[i].key); hex(nonce, v_polykey[i].nonce);
		memset(block, 0, sizeof(block));
		chacha20_init(&c, key, nonce, 0);
		chacha20_xor(&c, block, block, sizeof(block));
		T(same(block, v_polykey[i].out), "RFC 8439 A.4 key #%d", i + 1);
	}
	for (int i = 0; i < 3000; i++) {        /* any split gives the tag of one call; extreme limbs too */
		size_t n = (rnd() | rnd() << 8) % sizeof(text), a = n ? (rnd() | rnd() << 8) % n : 0;
		fill(key, sizeof(key)); fill(text, n);
		if (i & 1) memset(text, 0xff, n);
		if (i & 2) memset(key, 0xff, sizeof(key));
		poly1305_init(&p, key); poly1305_update(&p, text, n); poly1305_final(&p, tag);
		poly1305_init(&p, key); poly1305_update(&p, text, a); poly1305_update(&p, text + a, n - a);
		poly1305_final(&p, tag2);
		T(memcmp(tag, tag2, 16) == 0, "poly1305 of %zu bytes split at %zu", n, a);
	}
}

typedef void seal_fn(uint8_t *, const uint8_t *, size_t, const void *, size_t, const uint8_t *, const uint8_t *);
typedef int open_fn(uint8_t *, const uint8_t *, size_t, const void *, size_t, const uint8_t *, const uint8_t *);

static void aead_vectors(const char *name, const struct v_aead *v, int n, seal_fn *seal, open_fn *open)
{
	uint8_t key[32], nonce[24], ad[64], in[1024], out[1024], back[1024];
	for (int i = 0; i < n; i++) {
		size_t al = hex(ad, v[i].ad), len = hex(in, v[i].plain);
		hex(key, v[i].key); hex(nonce, v[i].nonce);
		seal(out, in, len, ad, al, nonce, key);
		T(same(out, v[i].cipher), "%s #%d ciphertext", name, i + 1);
		T(same(out + len, v[i].tag), "%s #%d tag", name, i + 1);
		T(open(back, out, len + 16, ad, al, nonce, key) == 0 && memcmp(back, in, len) == 0, "%s #%d open", name, i + 1);
	}
}

/* every length around the block sizes, odd alignment, in place, and one wrong bit */
static void aead_properties(const char *name, seal_fn *seal, open_fn *open)
{
	static uint8_t buf[2200], ref[2200], text[2200];
	uint8_t key[32], nonce[24], ad[64];
	for (int i = 0; i < 2500; i++) {
		size_t len = i < 1100 ? (size_t)i : (size_t)((rnd() | rnd() << 8) % 2100), al = rnd() % sizeof(ad), off = rnd() % 16;
		fill(key, sizeof(key)); fill(nonce, sizeof(nonce)); fill(ad, al); fill(text, len);
		seal(ref, text, len, ad, al, nonce, key);
		memcpy(buf + off, text, len);
		seal(buf + off, buf + off, len, ad, al, nonce, key);
		T(memcmp(buf + off, ref, len + 16) == 0, "%s in place, %zu bytes at +%zu", name, len, off);
		size_t bit = (rnd() | rnd() << 8 | rnd() << 16) % (8 * (len + 16));
		buf[off + bit / 8] ^= 1 << (bit % 8);
		uint8_t *out = calloc(1, len + 1);
		int rc = open(out, buf + off, len + 16, ad, al, nonce, key);
		T(rc != 0 && ct_is_zero(out, len), "%s takes a wrong bit %zu of %zu bytes", name, bit, len);
		free(out);
		buf[off + bit / 8] ^= 1 << (bit % 8);
		if (al) {
			ad[al / 2] ^= 0x10;
			T(open(buf + off, buf + off, len + 16, ad, al, nonce, key) != 0, "%s takes wrong extra data", name);
			ad[al / 2] ^= 0x10;
		}
		T(open(buf + off, buf + off, len + 16, ad, al, nonce, key) == 0 && memcmp(buf + off, text, len) == 0,
		  "%s opens in place, %zu bytes", name, len);
		T(open(buf, ref, len < 16 ? len : 15, ad, al, nonce, key) != 0, "%s takes %zu bytes, shorter than a tag", name, len);
	}
}

/* RFC 7693 appendix E: a hash over the hashes of many lengths, plain and keyed */
static void seq(uint8_t *out, size_t len, uint32_t seed)
{
	uint32_t a = 0xDEAD4BAD * seed, b = 1;
	for (size_t i = 0; i < len; i++) {
		uint32_t t = a + b;
		a = b; b = t;
		out[i] = (uint8_t)(t >> 24);
	}
}

static void test_blake2s(void)
{
	static const size_t mdlen[4] = { 16, 20, 28, 32 }, inlen[6] = { 0, 3, 64, 65, 255, 1024 };
	uint8_t in[1024], md[32], key[32], md2[32];
	blake2s_t all, s;
	blake2s(md, 32, "abc", 3, NULL, 0);
	T(same(md, "508c5e8c327c14e2e1a72ba34eeb452f37458b209ed63a294d999b4c86675982"), "RFC 7693 B: BLAKE2s(abc)");
	blake2s_init(&all, 32, NULL, 0);
	for (int i = 0; i < 4; i++)
		for (int j = 0; j < 6; j++) {
			seq(in, inlen[j], (uint32_t)inlen[j]);
			blake2s(md, mdlen[i], in, inlen[j], NULL, 0);
			blake2s_update(&all, md, mdlen[i]);
			seq(key, mdlen[i], (uint32_t)mdlen[i]);
			blake2s(md, mdlen[i], in, inlen[j], key, mdlen[i]);
			blake2s_update(&all, md, mdlen[i]);
		}
	blake2s_final(&all, md);
	T(same(md, "6a411f08ce25adcdfb02aba641451cec53c598b24f4fc787fbdc88797f4c1dfe"), "RFC 7693 E: hash of hashes");
	for (size_t n = 0; n <= 300; n++)
		for (size_t a = 0; a <= n; a += 1 + n / 9) {
			fill(in, n);
			blake2s(md, 32, in, n, NULL, 0);
			blake2s_init(&s, 32, NULL, 0);
			blake2s_update(&s, in, a); blake2s_update(&s, in + a, 0); blake2s_update(&s, in + a, n - a);
			blake2s_final(&s, md2);
			T(memcmp(md, md2, 32) == 0, "blake2s of %zu bytes split at %zu", n, a);
		}
	/* HMAC from its definition: H(key ^ 5c.. | H(key ^ 36.. | text)) */
	for (size_t kl = 0; kl <= 100; kl += 4) {
		uint8_t k[100], pad[64 + 1024], inner[32];
		size_t n = (rnd() | rnd() << 8) % 900;
		fill(k, kl); fill(in, n);
		memset(pad, 0, 64);
		if (kl > 64) blake2s(pad, 32, k, kl, NULL, 0); else memcpy(pad, k, kl);
		for (int i = 0; i < 64; i++) pad[i] ^= 0x36;
		memcpy(pad + 64, in, n);
		blake2s(inner, 32, pad, 64 + n, NULL, 0);
		for (int i = 0; i < 64; i++) pad[i] ^= 0x36 ^ 0x5c;
		memcpy(pad + 64, inner, 32);
		blake2s(md, 32, pad, 96, NULL, 0);
		blake2s_hmac(md2, in, n, k, kl);
		T(memcmp(md, md2, 32) == 0, "hmac with a key of %zu bytes", kl);
	}
}

static void test_x25519(int longrun)
{
	/* points whose order divides 8 times something small: 0, 1, the two of order 8, p - 1, p, p + 1 */
	static const char *const small[] = {
		"0000000000000000000000000000000000000000000000000000000000000000",
		"0100000000000000000000000000000000000000000000000000000000000000",
		"e0eb7a7c3b41b8ae1656e3faf19fc46ada098deb9c32b1fd866205165f49b800",
		"5f9c95bca3508c24b1d0b1559c83ef5b04445cc4581c8e86d8224eddd09f1157",
		"ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
		"edffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
		"eeffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
	};
	uint8_t k[32], u[32], o[32], o2[32];
	for (int i = 0; i < N(v_x25519); i++) {
		hex(k, v_x25519[i].scalar); hex(u, v_x25519[i].point);
		T(curve25519(o, k, u) == 0 && same(o, v_x25519[i].out), "RFC 7748 5.2 #%d", i + 1);
	}
	memset(k, 0, 32); k[0] = 9; memcpy(u, k, 32);
	for (int i = 1; i <= (longrun ? 1000000 : 1000); i++) {
		curve25519(o, k, u);
		memcpy(u, k, 32); memcpy(k, o, 32);
		if (i == 1) T(same(k, v_x25519_iter[0]), "RFC 7748 5.2 after 1 round");
		if (i == 1000) T(same(k, v_x25519_iter[1]), "RFC 7748 5.2 after 1,000 rounds");
		if (i == 1000000) T(same(k, v_x25519_iter[2]), "RFC 7748 5.2 after 1,000,000 rounds");
	}
	hex(k, v_x25519_dh[0]); curve25519_public(o, k);
	T(same(o, v_x25519_dh[1]), "RFC 7748 6.1 public key a");
	hex(u, v_x25519_dh[3]);
	T(curve25519(o, k, u) == 0 && same(o, v_x25519_dh[4]), "RFC 7748 6.1 shared secret, side a");
	hex(k, v_x25519_dh[2]); curve25519_public(o, k);
	T(same(o, v_x25519_dh[3]), "RFC 7748 6.1 public key b");
	hex(u, v_x25519_dh[1]);
	T(curve25519(o, k, u) == 0 && same(o, v_x25519_dh[4]), "RFC 7748 6.1 shared secret, side b");
	for (int i = 0; i < N(small); i++) {
		fill(k, 32); hex(u, small[i]);
		T(curve25519(o, k, u) != 0 && ct_is_zero(o, 32), "small order point #%d is refused", i + 1);
		u[31] |= 0x80;                  /* the top bit of a point is ignored */
		T(curve25519(o, k, u) != 0, "small order point #%d with the top bit", i + 1);
	}
	for (int i = 0; i < 100; i++) {         /* a point is taken modulo the prime; the scalar is clamped inside */
		fill(k, 32); fill(u, 32); u[31] |= 0x80;
		curve25519(o, k, u); u[31] &= 0x7f; curve25519_clamp(k); curve25519(o2, k, u);
		T(memcmp(o, o2, 32) == 0, "clamping and the top bit");
	}
}

int main(int argc, char **argv)
{
	test_chacha20();
	test_stream();
	test_poly1305();
	aead_vectors("RFC 8439 AEAD", v_aead, N(v_aead), chacha20poly1305_seal, chacha20poly1305_open);
	aead_vectors("XChaCha20-Poly1305", v_xaead, N(v_xaead), xchacha20poly1305_seal, xchacha20poly1305_open);
	aead_properties("chacha20poly1305", chacha20poly1305_seal, chacha20poly1305_open);
	aead_properties("xchacha20poly1305", xchacha20poly1305_seal, xchacha20poly1305_open);
	test_blake2s();
	test_x25519(argc > 1 && !strcmp(argv[1], "long"));
	if (fails) { printf("crypto: %d of %d checks failed\n", fails, checks); return 1; }
	printf("crypto: OK, %d checks\n", checks);
	return 0;
}
