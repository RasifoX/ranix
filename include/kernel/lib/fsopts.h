/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_LIB_FSOPTS_H
#define KERNEL_LIB_FSOPTS_H

/* A filesystem's mount options, one by one from the string of mount(2) (or of
 * fsconfig(2), which is put together the same way): "ro-ish,uid=1000,utf8". */

#include <uapi/types.h>

typedef struct {
	const char *key, *val;     /* into the string, not terminated; val NULL: no "=" */
	size_t      klen, vlen;
} fsopt_t;

/* The next option at *s, which moves past it; empty ones are skipped. 0: none left. */
int fsopt_next(const char **s, fsopt_t *o);

int fsopt_is(const fsopt_t *o, const char *key);       /* its name, whatever its value */
int fsopt_flag(const fsopt_t *o, const char *key);     /* its name, and it has no value */
int fsopt_val_is(const fsopt_t *o, const char *val);

/* Its value as a whole number: base 8 or 10, or 0 for as C writes one (0x1f, 017, 9).
 * 0 with *out set; -EINVAL: no value, not a number, or over max. */
int fsopt_num(const fsopt_t *o, int base, uint32_t max, uint32_t *out);
int fsopt_num64(const fsopt_t *o, int base, uint64_t max, uint64_t *out);

#endif
