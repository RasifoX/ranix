/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The decoders of kernel/lib/unpack.h and the archive reader of kernel/lib/cpio.h
 * on the host; tests/host_unpack.sh builds it and makes the streams.
 *   unpack FILE            every stream in FILE, one after another, to stdout
 *   unpack -s N FILE       the same, the input coming in pieces of 1 to N bytes
 *   unpack -d N SEED FILE  N damaged copies of FILE: any answer is right, as long
 *                          as it comes, and the address sanitizer has no complaint
 *   unpack -r N SEED FILE  the output refuses at N places in the first 2 MB: that answer
 *                          comes back, and no reason of the decoder's
 *   unpack -c N SEED FILE  damaged copies of a cpio archive */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define TYPES_H                      /* the host's own types, not uapi/types.h */
#include <kernel/lib/unpack.h>
#include <kernel/lib/cpio.h>

void *kmalloc_buf(size_t n) { return malloc(n); }
void  kfree(void *p)        { free(p); }

typedef struct { unpack_in_t in; uint8_t *piece; const uint8_t *at, *end; size_t max; } src_t;
typedef struct { unpack_out_t out; FILE *to; uint64_t n, limit; int answer; } dst_t;

/* Each piece in a block of its own, so that a read past it is seen. */
static int more(unpack_in_t *in)
{
	src_t *s = (src_t *)in;
	size_t left = (size_t)(s->end - s->at), n = s->max ? 1 + (size_t)rand() % s->max : left;
	if (!left) return 0;
	if (n > left) n = left;
	free(s->piece);
	s->piece = malloc(n);
	memcpy(s->piece, s->at, n);
	s->at += n;
	in->at = s->piece;
	in->end = s->piece + n;
	return 1;
}

static int take(unpack_out_t *o, const uint8_t *p, size_t n)
{
	dst_t *d = (dst_t *)o;
	d->n += n;
	if (d->to && fwrite(p, 1, n, d->to) != n) return -5;
	if (!d->to) for (size_t i = 0; i < n; i += 97) if (p[i] == 1 && n == 1) return 0;   /* reads what it is given */
	return d->n > d->limit ? d->answer : 0;
}

static int run(const uint8_t *p, size_t n, size_t max, FILE *to, uint64_t limit, int answer, const char **why)
{
	src_t s = { .in = { .more = more }, .at = p, .end = p + n, .max = max };
	dst_t d = { .out = { .write = take }, .to = to, .limit = limit, .answer = answer };
	int r = 0;
	*why = NULL;
	while (!r && (s.in.at < s.in.end || more(&s.in))) r = unpack(&s.in, &d.out, why);
	free(s.piece);
	return r;
}

static int  c_begin(cpio_t *c, const cpio_member_t *m) { (void)c; return strlen(m->name) > CPIO_NAME_MAX ? -1 : 0; }
static int  c_data(cpio_t *c, const uint8_t *p, size_t n) { (void)c; volatile uint8_t x = p[0]; x = p[n - 1]; (void)x; return 0; }
static int  c_end(cpio_t *c) { (void)c; return 0; }
static void c_trailer(cpio_t *c) { (void)c; }

static int run_cpio(const uint8_t *p, size_t n, size_t max, const char **why)
{
	src_t s = { .in = { .more = more }, .at = p, .end = p + n, .max = max };
	cpio_t *c = calloc(1, sizeof *c);
	c->begin = c_begin; c->data = c_data; c->end = c_end; c->trailer = c_trailer;
	long r = 0;
	while (s.in.at < s.in.end || more(&s.in)) {
		if ((r = cpio_feed(c, s.in.at, (size_t)(s.in.end - s.in.at))) < 0) break;
		s.in.at += r;
		if (s.in.at < s.in.end) break;
	}
	if (r >= 0) r = cpio_finish(c);
	*why = c->why;
	free(c);
	free(s.piece);
	return (int)r;
}

static uint8_t *slurp(const char *path, size_t *n)
{
	FILE *f = fopen(path, "rb");
	if (!f) { perror(path); exit(2); }
	size_t cap = 1 << 20;
	uint8_t *b = malloc(cap);
	*n = 0;
	for (size_t k; (k = fread(b + *n, 1, cap - *n, f)) > 0; )
		if ((*n += k) == cap) b = realloc(b, cap *= 2);
	fclose(f);
	return b;
}

int main(int argc, char **argv)
{
	const char *why;
	size_t n;
	if (argc == 2 || (argc == 4 && !strcmp(argv[1], "-s"))) {
		uint8_t *b = slurp(argv[argc - 1], &n);
		size_t max = argc == 4 ? strtoul(argv[2], NULL, 0) : 0;
		clock_t t = clock();
		int r = run(b, n, max, stdout, UINT64_MAX, 0, &why);
		if (getenv("TIMES")) fprintf(stderr, "%.3f s\n", (double)(clock() - t) / CLOCKS_PER_SEC);
		if (r) fprintf(stderr, "%s: %d %s\n", argv[argc - 1], r, why ? why : "");
		free(b);
		return r ? 1 : 0;
	}
	if (argc == 5 && !strcmp(argv[1], "-r")) {
		uint8_t *b = slurp(argv[4], &n);
		srand((unsigned)atol(argv[3]));
		for (long i = atol(argv[2]); i > 0; i--) {
			uint64_t limit = (uint64_t)rand() % (2 << 20);
			int r = run(b, n, rand() % 3 ? 0 : 1 + (size_t)rand() % 5000, NULL, limit, -22, &why);
			if (r != -22 || why) { printf("FAIL: refused after %d bytes: %d %s\n", (int)limit, r, why ? why : ""); return 1; }
		}
		free(b);
		return 0;
	}
	if (argc == 5) {
		int cpio = !strcmp(argv[1], "-c");
		long count = atol(argv[2]), ok = 0, refused = 0;
		uint8_t *b = slurp(argv[4], &n), *m = malloc(n);
		srand((unsigned)atol(argv[3]));
		for (long i = 0; i < count; i++) {
			size_t len = n;
			memcpy(m, b, n);
			for (int k = rand() % 6; k >= 0; k--) {
				size_t at = (size_t)rand() % n;
				if (rand() % 3 == 0) at %= 200;               /* the headers more often */
				switch (rand() % 5) {
				case 0: m[at % n] ^= (uint8_t)(1 << rand() % 8); break;
				case 1: m[at % n] = (uint8_t)rand(); break;
				case 2: m[at % n] = rand() % 2 ? 0xFF : 0; break;
				case 3: len = at + 1 < len ? at + 1 : len; break;
				case 4: { size_t from = (size_t)rand() % n, l = (size_t)rand() % 64; for (size_t j = 0; j < l && at + j < n && from + j < n; j++) m[at + j] = b[from + j]; break; }
				}
			}
			size_t max = rand() % 3 ? 0 : 1 + (size_t)rand() % 5000;
			int r = cpio ? run_cpio(m, len, max, &why) : run(m, len, max, NULL, 64u << 20, -27, &why);
			if (r) refused++; else ok++;
			if (r && r != -27 && !why && r != -12) { printf("FAIL: refused with %d and no reason\n", r); return 1; }
		}
		printf("%s: %ld damaged copies, %ld refused, %ld read to the end\n", argv[4], count, refused, ok);
		free(b);
		free(m);
		return 0;
	}
	return 2;
}
