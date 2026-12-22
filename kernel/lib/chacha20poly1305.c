/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ChaCha20-Poly1305 (RFC 8439 section 2.8) and XChaCha20-Poly1305
 * (draft-irtf-cfrg-xchacha-03 section 2): encrypt with ChaCha20 from block 1,
 * authenticate the extra data and the ciphertext with a Poly1305 key that is
 * the start of block 0. */
#include <kernel/errno.h>
#include <kernel/lib/chacha20poly1305.h>
#include <kernel/lib/ct.h>

/* Key stream state at block 1, and the authenticator keyed from block 0. */
static void start(chacha20_t *c, poly1305_t *p, const uint8_t nonce[12], const uint8_t key[32])
{
	uint8_t block[CHACHA20_BLOCK_SIZE] = {0};
	chacha20_init(c, key, nonce, 0);
	chacha20_xor(c, block, block, sizeof(block));
	poly1305_init(p, block);
	ct_wipe(block, sizeof(block));
}

static void mac_padded(poly1305_t *p, const void *data, size_t len)
{
	static const uint8_t zero[POLY1305_BLOCK_SIZE];
	poly1305_update(p, data, len);
	poly1305_update(p, zero, (0 - len) % POLY1305_BLOCK_SIZE);
}

static void mac(poly1305_t *p, const void *ad, size_t adlen, const uint8_t *text, size_t len, uint8_t tag[16])
{
	uint8_t lens[16];
	mac_padded(p, ad, adlen);
	mac_padded(p, text, len);
	le64_store(lens, adlen);
	le64_store(lens + 8, len);
	poly1305_update(p, lens, sizeof(lens));
	poly1305_final(p, tag);
}

void chacha20poly1305_seal(uint8_t *dst, const uint8_t *src, size_t len, const void *ad, size_t adlen,
                           const uint8_t nonce[CHACHA20POLY1305_NONCE_SIZE], const uint8_t key[CHACHA20POLY1305_KEY_SIZE])
{
	chacha20_t c;
	poly1305_t p;
	start(&c, &p, nonce, key);
	chacha20_xor(&c, dst, src, len);
	mac(&p, ad, adlen, dst, len, dst + len);
	ct_wipe(&c, sizeof(c));
}

int chacha20poly1305_open(uint8_t *dst, const uint8_t *src, size_t len, const void *ad, size_t adlen,
                          const uint8_t nonce[CHACHA20POLY1305_NONCE_SIZE], const uint8_t key[CHACHA20POLY1305_KEY_SIZE])
{
	chacha20_t c;
	poly1305_t p;
	uint8_t tag[CHACHA20POLY1305_TAG_SIZE];
	if (len < CHACHA20POLY1305_TAG_SIZE) return -EBADMSG;
	len -= CHACHA20POLY1305_TAG_SIZE;
	start(&c, &p, nonce, key);
	mac(&p, ad, adlen, src, len, tag);
	int bad = ct_differs(tag, src + len, sizeof(tag));
	if (!bad) chacha20_xor(&c, dst, src, len);
	ct_wipe(tag, sizeof(tag));
	ct_wipe(&c, sizeof(c));
	return bad ? -EBADMSG : 0;
}

/* The derived key, and the rest of the nonce behind four zero bytes. */
static void xnonce(uint8_t key2[32], uint8_t nonce2[12], const uint8_t nonce[24], const uint8_t key[32])
{
	hchacha20(key2, key, nonce);
	memset(nonce2, 0, 4);
	memcpy(nonce2 + 4, nonce + 16, 8);
}

void xchacha20poly1305_seal(uint8_t *dst, const uint8_t *src, size_t len, const void *ad, size_t adlen,
                            const uint8_t nonce[XCHACHA20POLY1305_NONCE_SIZE], const uint8_t key[CHACHA20POLY1305_KEY_SIZE])
{
	uint8_t key2[32], nonce2[12];
	xnonce(key2, nonce2, nonce, key);
	chacha20poly1305_seal(dst, src, len, ad, adlen, nonce2, key2);
	ct_wipe(key2, sizeof(key2));
}

int xchacha20poly1305_open(uint8_t *dst, const uint8_t *src, size_t len, const void *ad, size_t adlen,
                           const uint8_t nonce[XCHACHA20POLY1305_NONCE_SIZE], const uint8_t key[CHACHA20POLY1305_KEY_SIZE])
{
	uint8_t key2[32], nonce2[12];
	xnonce(key2, nonce2, nonce, key);
	int rc = chacha20poly1305_open(dst, src, len, ad, adlen, nonce2, key2);
	ct_wipe(key2, sizeof(key2));
	return rc;
}
