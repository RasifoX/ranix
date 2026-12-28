/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Compressed streams, unpacked piece by piece (kernel/lib/unpack.c). The caller
 * hands in the input and takes the output through two functions: a stream of any
 * length needs its window and some tables, no more. */
#ifndef UNPACK_H
#define UNPACK_H

#include <uapi/types.h>

#define UNPACK_WINDOW_MAX (128ULL << 20)     /* a stream that asks for more is refused */

typedef struct unpack_in {
	const uint8_t *at, *end;                 /* what is there and not read yet */
	int (*more)(struct unpack_in *in);       /* the piece after it into at and end: 1, or 0 when there is none; NULL: this is all */
} unpack_in_t;

typedef struct unpack_out {
	int (*write)(struct unpack_out *out, const uint8_t *data, size_t n);   /* 0, or a negative errno: it ends there */
} unpack_out_t;

/* The name of the compressed format data starts with; NULL: none that is known. */
const char *unpack_format(const uint8_t *data, size_t n);

/* Unpacks one gzip member, zstd or lz4 frame, or xz stream; in stands behind it
 * then. 0, else a negative errno, and *why says it in words: -EINVAL damaged or
 * cut short, -EOPNOTSUPP a format or an option not known here, -ENOMEM, or what
 * write answered. What was written before that stays written. */
int unpack(unpack_in_t *in, unpack_out_t *out, const char **why);

#endif
