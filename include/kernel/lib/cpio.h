/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A reader of cpio archives in the "newc" format ("070701", or "070702" with a
 * sum over the data), fed in pieces of any size (kernel/lib/cpio.c). */
#ifndef CPIO_H
#define CPIO_H

#include <uapi/types.h>

#define CPIO_HEAD     110
#define CPIO_NAME_MAX 4096                 /* with its final 0 */

typedef struct cpio_member {
	const char *name;                      /* "": longer than CPIO_NAME_MAX */
	uint32_t ino, mode, uid, gid, nlink, mtime, size;
	uint32_t major, minor;                 /* the disk it was on: with ino, which names are one file */
	uint32_t rmajor, rminor;               /* the device a device node stands for */
} cpio_member_t;

typedef struct cpio {
	/* What the reader finds. Each answers 0, or a negative errno: the reading ends with it. */
	int  (*begin)(struct cpio *c, const cpio_member_t *m);
	int  (*data)(struct cpio *c, const uint8_t *p, size_t n);
	int  (*end)(struct cpio *c);           /* the member is complete */
	void (*trailer)(struct cpio *c);       /* the archive is: its ino mean nothing in the next */
	const char *why;                       /* after an error of the archive's */
	size_t      took;                      /* bytes the last cpio_feed went on, an error's place too */

	cpio_member_t m;
	uint8_t       state, checked;
	uint32_t      got, left, sum, sum_told;
	char          head[CPIO_HEAD], name[CPIO_NAME_MAX];
} cpio_t;

/* Reads on. How many of the n bytes it took: all of them, or fewer when it stands
 * between two archives and what follows is neither one nor the zeros before one.
 * A negative errno ends it: -EINVAL is the archive's fault, see why. */
long cpio_feed(cpio_t *c, const uint8_t *p, size_t n);
/* The input is over: 0, or -EINVAL when that is in the middle of a member. */
int  cpio_finish(cpio_t *c);

#endif
