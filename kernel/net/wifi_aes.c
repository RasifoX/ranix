/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── AES-128-CCM for CCMP ───────────────────────────────────────────────
 * AES (FIPS 197) and CCM (RFC 3610, NIST SP 800-38C) with what CCMP uses: a
 * 13-byte nonce, an 8-byte tag. Constant time: the state is kept as eight bit
 * planes, so the S-box is a circuit and nothing is looked up by secret data.
 * The circuit is the published one of Boyar and Peralta ("A depth-16 circuit
 * for the AES S-box", 2011; 113 gates).
 *
 * A plane holds bit i of 32 bytes: two blocks go through together. CCM needs
 * two per 16 bytes of data, one for the tag and one for the key stream, and the
 * stream is always one block ahead, so both fit one pass, also when decrypting.
 * ───────────────────────────────────────────────────────────────────────── */

#ifdef HOST_TEST
#include <stdint.h>
#include <string.h>
#else
#include <uapi/types.h>
#include <kernel/lib/string.h>
#endif
#include "wifi_core.h"

void wifi_wipe(void *p, uint32_t n)
{
    volatile uint8_t *b = p;
    while (n--) *b++ = 0;
}

static void sbox(uint32_t q[8])
{
    uint32_t x0 = q[7], x1 = q[6], x2 = q[5], x3 = q[4], x4 = q[3], x5 = q[2], x6 = q[1], x7 = q[0];
    /* top linear layer */
    uint32_t y14 = x3 ^ x5, y13 = x0 ^ x6, y9 = x0 ^ x3, y8 = x0 ^ x5, t0 = x1 ^ x2;
    uint32_t y1 = t0 ^ x7, y4 = y1 ^ x3, y12 = y13 ^ y14, y2 = y1 ^ x0, y5 = y1 ^ x6, y3 = y5 ^ y8;
    uint32_t t1 = x4 ^ y12, y15 = t1 ^ x5, y20 = t1 ^ x1, y6 = y15 ^ x7, y10 = y15 ^ t0, y11 = y20 ^ y9;
    uint32_t y7 = x7 ^ y11, y17 = y10 ^ y11, y19 = y10 ^ y8, y16 = t0 ^ y11, y21 = y13 ^ y16, y18 = x0 ^ y16;
    /* the inversion */
    uint32_t t2 = y12 & y15, t3 = y3 & y6, t4 = t3 ^ t2, t5 = y4 & x7, t6 = t5 ^ t2, t7 = y13 & y16;
    uint32_t t8 = y5 & y1, t9 = t8 ^ t7, t10 = y2 & y7, t11 = t10 ^ t7, t12 = y9 & y11, t13 = y14 & y17;
    uint32_t t14 = t13 ^ t12, t15 = y8 & y10, t16 = t15 ^ t12, t17 = t4 ^ t14, t18 = t6 ^ t16;
    uint32_t t19 = t9 ^ t14, t20 = t11 ^ t16, t21 = t17 ^ y20, t22 = t18 ^ y19, t23 = t19 ^ y21, t24 = t20 ^ y18;
    uint32_t t25 = t21 ^ t22, t26 = t21 & t23, t27 = t24 ^ t26, t28 = t25 & t27, t29 = t28 ^ t22;
    uint32_t t30 = t23 ^ t24, t31 = t22 ^ t26, t32 = t31 & t30, t33 = t32 ^ t24, t34 = t23 ^ t33;
    uint32_t t35 = t27 ^ t33, t36 = t24 & t35, t37 = t36 ^ t34, t38 = t27 ^ t36, t39 = t29 & t38, t40 = t25 ^ t39;
    uint32_t t41 = t40 ^ t37, t42 = t29 ^ t33, t43 = t29 ^ t40, t44 = t33 ^ t37, t45 = t42 ^ t41;
    uint32_t z0 = t44 & y15, z1 = t37 & y6, z2 = t33 & x7, z3 = t43 & y16, z4 = t40 & y1, z5 = t29 & y7;
    uint32_t z6 = t42 & y11, z7 = t45 & y17, z8 = t41 & y10, z9 = t44 & y12, z10 = t37 & y3, z11 = t33 & y4;
    uint32_t z12 = t43 & y13, z13 = t40 & y5, z14 = t29 & y2, z15 = t42 & y9, z16 = t45 & y14, z17 = t41 & y8;
    /* bottom linear layer */
    uint32_t t46 = z15 ^ z16, t47 = z10 ^ z11, t48 = z5 ^ z13, t49 = z9 ^ z10, t50 = z2 ^ z12, t51 = z2 ^ z5;
    uint32_t t52 = z7 ^ z8, t53 = z0 ^ z3, t54 = z6 ^ z7, t55 = z16 ^ z17, t56 = z12 ^ t48, t57 = t50 ^ t53;
    uint32_t t58 = z4 ^ t46, t59 = z3 ^ t54, t60 = t46 ^ t57, t61 = z14 ^ t57, t62 = t52 ^ t58, t63 = t49 ^ t58;
    uint32_t t64 = z4 ^ t59, t65 = t61 ^ t62, t66 = z1 ^ t63, t67 = t64 ^ t65, s3 = t53 ^ t66;
    q[7] = t59 ^ t63;
    q[6] = t64 ^ ~s3;
    q[5] = t55 ^ ~t67;
    q[4] = s3;
    q[3] = t51 ^ t66;
    q[2] = t47 ^ t65;
    q[1] = t56 ^ ~t62;
    q[0] = t48 ^ ~t60;
}

/* 8 bytes to 8 planes of 8 bits (byte i of the result is plane i), and back:
 * the transposition of an 8x8 bit matrix is its own inverse */
static uint64_t flip8(uint64_t x)
{
    uint64_t t;
    t = (x ^ (x >> 7)) & 0x00aa00aa00aa00aaull;  x ^= t ^ (t << 7);
    t = (x ^ (x >> 14)) & 0x0000cccc0000ccccull; x ^= t ^ (t << 14);
    t = (x ^ (x >> 28)) & 0x00000000f0f0f0f0ull; x ^= t ^ (t << 28);
    return x;
}

static void planes_in(uint32_t q[8], const uint8_t *a, const uint8_t *b)
{
    for (int i = 0; i < 8; i++) q[i] = 0;
    for (int h = 0; h < 4; h++) {
        const uint8_t *p = (h < 2 ? a : b) + (h & 1) * 8;
        uint64_t x = 0;
        for (int i = 0; i < 8; i++) x |= (uint64_t)p[i] << (8 * i);
        x = flip8(x);
        for (int i = 0; i < 8; i++) q[i] |= (uint32_t)(uint8_t)(x >> (8 * i)) << (8 * h);
    }
}

static void planes_out(const uint32_t q[8], uint8_t *a, uint8_t *b)
{
    for (int h = 0; h < 4; h++) {
        uint8_t *p = (h < 2 ? a : b) + (h & 1) * 8;
        uint64_t x = 0;
        for (int i = 0; i < 8; i++) x |= (uint64_t)(uint8_t)(q[i] >> (8 * h)) << (8 * i);
        x = flip8(x);
        for (int i = 0; i < 8; i++) p[i] = (uint8_t)(x >> (8 * i));
    }
}

/* bit b of a plane's half is byte b of the block: row b % 4, column b / 4 */
static uint32_t ror_halves(uint32_t x, int n)
{
    uint32_t lo = 0xffffu >> n;
    return ((x >> n) & (lo | lo << 16)) | ((x << (16 - n)) & ~(lo | lo << 16));
}

static void shift_rows(uint32_t q[8])
{
    for (int i = 0; i < 8; i++) {
        uint32_t x = q[i];
        q[i] = (x & 0x11111111u) | (ror_halves(x, 4) & 0x22222222u) |
               (ror_halves(x, 8) & 0x44444444u) | (ror_halves(x, 12) & 0x88888888u);
    }
}

static uint32_t next_row(uint32_t x) { return ((x >> 1) & 0x77777777u) | ((x << 3) & 0x88888888u); }

/* out = 2 (a ^ a') ^ a' ^ a'' ^ a''', a' the byte one row below */
static void mix_columns(uint32_t q[8])
{
    uint32_t t[8], r[8];
    for (int i = 0; i < 8; i++) { r[i] = next_row(q[i]); t[i] = q[i] ^ r[i]; }
    for (int i = 0; i < 8; i++) {
        uint32_t dbl = i ? t[i - 1] : 0;
        if (i == 0 || i == 1 || i == 3 || i == 4) dbl ^= t[7];   /* x^8 = x^4 + x^3 + x + 1 */
        q[i] = dbl ^ r[i] ^ next_row(next_row(t[i]));
    }
}

static void add_key(uint32_t q[8], const uint16_t *rk)
{
    for (int i = 0; i < 8; i++) q[i] ^= (uint32_t)rk[i] | (uint32_t)rk[i] << 16;
}

/* a and b encrypted in place */
static void aes2(const uint16_t rk[88], uint8_t a[16], uint8_t b[16])
{
    uint32_t q[8];
    planes_in(q, a, b);
    add_key(q, rk);
    for (int r = 1; r <= 10; r++) {
        sbox(q);
        shift_rows(q);
        if (r < 10) mix_columns(q);
        add_key(q, rk + 8 * r);
    }
    planes_out(q, a, b);
}

void aes128_expand(uint16_t rk[88], const uint8_t key[16])
{
    uint8_t k[16], w[16], rcon = 1;
    uint32_t q[8];
    memcpy(k, key, 16);
    for (int r = 0; ; r++) {
        planes_in(q, k, k);
        for (int i = 0; i < 8; i++) rk[8 * r + i] = (uint16_t)q[i];
        if (r == 10) break;
        sbox(q);                     /* of all 16 bytes; the last word is wanted */
        planes_out(q, w, w);
        for (int i = 0; i < 4; i++) k[i] ^= w[12 + (i + 1) % 4];
        k[0] ^= rcon;
        for (int i = 4; i < 16; i++) k[i] ^= k[i - 4];
        rcon = (uint8_t)(rcon << 1 ^ (0x1b & -(rcon >> 7)));
    }
    wifi_wipe(k, sizeof k);
    wifi_wipe(w, sizeof w);
    wifi_wipe(q, sizeof q);
}

/* the counter block number i */
static void ctr_block(uint8_t c[16], const uint8_t nonce[13], uint32_t i)
{
    c[0] = 1;                        /* a 2-byte counter */
    memcpy(c + 1, nonce, 13);
    c[14] = (uint8_t)(i >> 8);
    c[15] = (uint8_t)i;
}

/* data en- or decrypted in place; the tag of the clear text into mic */
static void ccm(const uint16_t rk[88], const uint8_t nonce[13], const uint8_t *aad, uint32_t alen,
                uint8_t *data, uint32_t len, uint8_t mic[8], int seal)
{
    uint8_t x[16], s0[16], ks[16], next[16], ab[32] = { 0 };
    uint32_t ctr = 0;
    x[0] = (uint8_t)((alen ? 0x40 : 0) | (8 - 2) / 2 << 3 | 1);
    memcpy(x + 1, nonce, 13);
    x[14] = (uint8_t)(len >> 8);
    x[15] = (uint8_t)len;
    ctr_block(s0, nonce, ctr++);
    aes2(rk, x, s0);
    ctr_block(next, nonce, ctr++);
    if (alen > 30) alen = 30;        /* CCMP's is 22 to 30 */
    ab[1] = (uint8_t)alen;
    memcpy(ab + 2, aad, alen);
    int have = 0;                    /* next is a key stream block already */
    for (uint32_t o = 0; alen && o < alen + 2; o += 16) {
        uint8_t spare[16] = { 0 };
        for (int i = 0; i < 16; i++) x[i] ^= ab[o + (uint32_t)i];
        aes2(rk, x, have ? spare : next);
        have = 1;
    }
    if (!have) { uint8_t spare[16] = { 0 }; aes2(rk, spare, next); }
    while (len) {
        uint32_t n = len < 16 ? len : 16;
        memcpy(ks, next, 16);
        ctr_block(next, nonce, ctr++);
        for (uint32_t i = 0; i < n; i++) {
            uint8_t in = data[i], out = in ^ ks[i];
            x[i] ^= seal ? in : out;
            data[i] = out;
        }
        aes2(rk, x, next);
        data += n;
        len -= n;
    }
    for (int i = 0; i < 8; i++) mic[i] = x[i] ^ s0[i];
    wifi_wipe(x, 16); wifi_wipe(s0, 16); wifi_wipe(ks, 16); wifi_wipe(next, 16);
}

void aes128_ccm_seal(const uint16_t rk[88], const uint8_t nonce[13], const uint8_t *aad, uint32_t alen,
                     uint8_t *data, uint32_t len, uint8_t mic[8])
{
    ccm(rk, nonce, aad, alen, data, len, mic, 1);
}

int aes128_ccm_open(const uint16_t rk[88], const uint8_t nonce[13], const uint8_t *aad, uint32_t alen,
                    uint8_t *data, uint32_t len, const uint8_t mic[8])
{
    uint8_t m[8], d = 0;
    ccm(rk, nonce, aad, alen, data, len, m, 0);
    for (int i = 0; i < 8; i++) d |= m[i] ^ mic[i];
    return d ? -1 : 0;
}

/* FIPS 197 appendix C.1, and the CCMP example of IEEE 802.11 (annex J, "CCMP
 * test vector"): 0 when both come out */
int aes128_ccm_selftest(void)
{
    uint16_t rk[88];
    uint8_t k[16], a[16], b[16], mic[8];
    static const uint8_t c1[16] = { 0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30,
                                    0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a };
    for (int i = 0; i < 16; i++) { k[i] = (uint8_t)i; a[i] = b[i] = (uint8_t)(i * 0x11); }
    aes128_expand(rk, k);
    aes2(rk, a, b);
    if (memcmp(a, c1, 16) || memcmp(b, c1, 16)) return -1;
    static const uint8_t tk[16] = { 0xc9, 0x7c, 0x1f, 0x67, 0xce, 0x37, 0x11, 0x85,
                                    0x51, 0x4a, 0x8a, 0x19, 0xf2, 0xbd, 0xd5, 0x2f };
    static const uint8_t nonce[13] = { 0x00, 0x50, 0x30, 0xf1, 0x84, 0x44, 0x08, 0xb5, 0x03, 0x97, 0x76, 0xe7, 0x0c };
    static const uint8_t aad[22] = { 0x08, 0x40, 0x0f, 0xd2, 0xe1, 0x28, 0xa5, 0x7c, 0x50, 0x30, 0xf1,
                                     0x84, 0x44, 0x08, 0xab, 0xae, 0xa5, 0xb8, 0xfc, 0xba, 0x00, 0x00 };
    static const uint8_t clear[20] = { 0xf8, 0xba, 0x1a, 0x55, 0xd0, 0x2f, 0x85, 0xae, 0x96, 0x7b,
                                       0xb6, 0x2f, 0xb6, 0xcd, 0xa8, 0xeb, 0x7e, 0x78, 0xa0, 0x50 };
    static const uint8_t secret[20] = { 0xf3, 0xd0, 0xa2, 0xfe, 0x9a, 0x3d, 0xbf, 0x23, 0x42, 0xa6,
                                        0x43, 0xe4, 0x32, 0x46, 0xe8, 0x0c, 0x3c, 0x04, 0xd0, 0x19 };
    static const uint8_t tag[8] = { 0x78, 0x45, 0xce, 0x0b, 0x16, 0xf9, 0x76, 0x23 };
    uint8_t d[20];
    memcpy(d, clear, 20);
    aes128_expand(rk, tk);
    aes128_ccm_seal(rk, nonce, aad, 22, d, 20, mic);
    if (memcmp(d, secret, 20) || memcmp(mic, tag, 8)) return -2;
    if (aes128_ccm_open(rk, nonce, aad, 22, d, 20, tag) || memcmp(d, clear, 20)) return -3;
    mic[7] ^= 1;
    memcpy(d, secret, 20);
    return aes128_ccm_open(rk, nonce, aad, 22, d, 20, mic) ? 0 : -4;
}
