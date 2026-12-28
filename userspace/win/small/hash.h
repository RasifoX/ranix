/* SPDX-License-Identifier: EUPL-1.2 */
/* hash.h: MD5 (RFC 1321), SHA-1 and SHA-256 (FIPS 180-4) for advapi32 and bcrypt */
#ifndef RANIX_WIN_HASH_H
#define RANIX_WIN_HASH_H

enum { HASH_MD5 = 1, HASH_SHA1, HASH_SHA256 };
struct hash { int kind; ULONG h[8]; ULONG64 len; BYTE b[64]; };

static inline ULONG hash_size(int kind) { return kind == HASH_MD5 ? 16 : kind == HASH_SHA1 ? 20 : 32; }
static inline ULONG rol_(ULONG v, int n) { return v << n | v >> (32 - n); }

static void hash_start(struct hash *c, int kind)
{
	static const ULONG a[5] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0 };
	static const ULONG b[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
	memset(c, 0, sizeof *c);
	c->kind = kind;
	memcpy(c->h, kind == HASH_SHA256 ? b : a, kind == HASH_SHA256 ? sizeof b : sizeof a);
}

static void hash_block(struct hash *c, const BYTE *p)
{
	static const ULONG k5[64] = {
		0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
		0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
		0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
		0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391 };
	static const ULONG k2[64] = {
		0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
		0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
		0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
		0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };
	static const BYTE turn[16] = { 7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21 };
	ULONG w[80], s[8];
	memcpy(s, c->h, sizeof s);
	memcpy(w, p, 64);
	if (c->kind != HASH_MD5) for (int i = 0; i < 16; i++) w[i] = __builtin_bswap32(w[i]);
	if (c->kind == HASH_MD5) for (int i = 0; i < 64; i++) {
		ULONG f, g;
		if (i < 16) { f = (s[1] & s[2]) | (~s[1] & s[3]); g = i; }
		else if (i < 32) { f = (s[3] & s[1]) | (~s[3] & s[2]); g = (5 * i + 1) & 15; }
		else if (i < 48) { f = s[1] ^ s[2] ^ s[3]; g = (3 * i + 5) & 15; }
		else { f = s[2] ^ (s[1] | ~s[3]); g = (7 * i) & 15; }
		f += s[0] + k5[i] + w[g];
		s[0] = s[3]; s[3] = s[2]; s[2] = s[1];
		s[1] += rol_(f, turn[(i >> 4) * 4 + (i & 3)]);
	}
	else if (c->kind == HASH_SHA1) {
		for (int i = 16; i < 80; i++) w[i] = rol_(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
		for (int i = 0; i < 80; i++) {
			ULONG f = i < 20 ? ((s[1] & s[2]) | (~s[1] & s[3])) + 0x5a827999 : i < 40 ? (s[1] ^ s[2] ^ s[3]) + 0x6ed9eba1
				: i < 60 ? ((s[1] & s[2]) | (s[1] & s[3]) | (s[2] & s[3])) + 0x8f1bbcdc : (s[1] ^ s[2] ^ s[3]) + 0xca62c1d6;
			f += rol_(s[0], 5) + s[4] + w[i];
			s[4] = s[3]; s[3] = s[2]; s[2] = rol_(s[1], 30); s[1] = s[0]; s[0] = f;
		}
	} else {
		for (int i = 16; i < 64; i++) w[i] = w[i - 16] + w[i - 7] + (rol_(w[i - 15], 25) ^ rol_(w[i - 15], 14) ^ w[i - 15] >> 3) + (rol_(w[i - 2], 15) ^ rol_(w[i - 2], 13) ^ w[i - 2] >> 10);
		for (int i = 0; i < 64; i++) {
			ULONG a = s[7] + (rol_(s[4], 26) ^ rol_(s[4], 21) ^ rol_(s[4], 7)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) + k2[i] + w[i];
			ULONG b = (rol_(s[0], 30) ^ rol_(s[0], 19) ^ rol_(s[0], 10)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
			memmove(s + 1, s, 28);
			s[4] += a;
			s[0] = a + b;
		}
	}
	for (int i = 0; i < 8; i++) c->h[i] += s[i];
}

static void hash_add(struct hash *c, const void *data, SIZE_T n)
{
	const BYTE *p = data;
	SIZE_T at = c->len & 63;
	c->len += n;
	while (n) {
		SIZE_T k = 64 - at < n ? 64 - at : n;
		memcpy(c->b + at, p, k);
		p += k; n -= k; at += k;
		if (at == 64) { hash_block(c, c->b); at = 0; }
	}
}

static void hash_end(struct hash *c, BYTE *out)
{
	ULONG64 bits = c->len * 8;
	BYTE pad[72] = { 0x80 };
	SIZE_T n = ((c->len & 63) < 56 ? 56 : 120) - (c->len & 63);
	if (c->kind != HASH_MD5) bits = __builtin_bswap64(bits);
	hash_add(c, pad, n);
	hash_add(c, &bits, 8);
	for (ULONG i = 0; i < hash_size(c->kind) / 4; i++) { ULONG v = c->kind == HASH_MD5 ? c->h[i] : __builtin_bswap32(c->h[i]); memcpy(out + 4 * i, &v, 4); }
}

#endif
