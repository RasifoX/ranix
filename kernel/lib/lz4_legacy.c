/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* lz4's legacy frame, what `lz4 -l` makes and an initramfs may be packed with:
 * the format is that of "LZ4 Frame Format Description", part "Legacy frame", and
 * of "LZ4 Block Format Description". Blocks of 8 MB of data, a shorter one is the
 * last. There is no checksum. */
#include <kernel/lib/window.h>
#include <kernel/mm/heap.h>

#define BLOCK_OUT  (8u << 20)
#define BLOCK_IN   (BLOCK_OUT + BLOCK_OUT / 255 + 16)   /* what 8 MB become at the most */
#define REACH      65535
#define MAGIC      0x184C2102u

typedef struct {
	window_t     win;
	unpack_in_t *in;
	const char  *why;
	uint32_t     left;                       /* bytes of the block not read yet */
} lz4_t;

static int bad(lz4_t *z, const char *why) { z->why = why; return -EINVAL; }
static int damaged(lz4_t *z) { return bad(z, "a damaged block"); }

static int next(lz4_t *z)
{
	if (!z->left) return -1;
	z->left--;
	return in_byte(z->in);
}

/* A length of 15 goes on in the bytes that follow, up to one that is not 255. */
static int length(lz4_t *z, uint32_t *n)
{
	if (*n != 15) return 0;
	for (int c = 255; c == 255; *n += (uint32_t)c)
		if ((c = next(z)) < 0 || *n > BLOCK_OUT) return -1;
	return 0;
}

static int literals(lz4_t *z, uint32_t n)
{
	z->left -= n;
	while (n) {
		if (z->in->at == z->in->end && (!z->in->more || !z->in->more(z->in))) return damaged(z);
		size_t k = (size_t)(z->in->end - z->in->at) < n ? (size_t)(z->in->end - z->in->at) : n;
		int r = win_put(&z->win, z->in->at, k);
		if (r) return r;
		z->in->at += k;
		n -= (uint32_t)k;
	}
	return 0;
}

/* One block: how many bytes it gave, or a negative errno. A match may not reach
 * back into the block before. */
static int64_t block(lz4_t *z)
{
	uint32_t made = 0;
	win_forget(&z->win);
	for (;;) {
		int c = next(z), r;
		if (c < 0) return damaged(z);
		uint32_t n = (uint32_t)c >> 4, m = (uint32_t)c & 15;
		if (length(z, &n) || n > z->left || n > BLOCK_OUT - made) return damaged(z);
		if ((r = literals(z, n))) return r;
		made += n;
		if (!z->left) return made;                    /* the last sequence has literals only */
		int lo = next(z), hi = next(z);
		if (lo < 0 || hi < 0 || length(z, &m)) return damaged(z);
		m += 4;
		if (m > BLOCK_OUT - made) return damaged(z);
		if ((r = win_match(&z->win, (uint64_t)((uint32_t)lo | (uint32_t)hi << 8), m))) return r == -ERANGE ? damaged(z) : r;
		made += m;
	}
}

int unpack_lz4(unpack_in_t *in, unpack_out_t *out, const char **why)
{
	uint8_t buf[4];
	const uint8_t *p = in_take(in, 4, buf);
	if (!p || le32(p) != MAGIC) { *why = "a damaged header"; return -EINVAL; }
	lz4_t *z = kmalloc_buf(sizeof *z);
	if (!z) return -ENOMEM;
	z->in = in;
	z->why = NULL;
	int r = win_init(&z->win, REACH, out);
	int64_t made = BLOCK_OUT;
	while (!r && made == BLOCK_OUT) {
		if (in->at == in->end && (!in->more || !in->more(in))) break;
		/* after a full block the frame may be over: then what is there is not a size,
		 * and is left for the caller */
		if (in->end - in->at >= 4) p = in->at;
		else if (!(p = in_take(in, 4, buf))) { r = bad(z, "ends too early"); break; }
		z->left = le32(p);
		if (!z->left || z->left > BLOCK_IN) {
			if (p != in->at) r = bad(z, "what comes after it cannot be read");
			break;
		}
		if (p == in->at) in->at += 4;
		made = block(z);
		if (made < 0) r = (int)made;
	}
	if (!r) r = win_flush(&z->win);
	if (z->why) *why = z->why;
	win_free(&z->win);
	kfree(z);
	return r;
}
