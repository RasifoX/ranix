/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Landlock (kernel/landlock.c, docs/landlock-design.md). */
#ifndef KERNEL_LANDLOCK_H
#define KERNEL_LANDLOCK_H

#include <uapi/types.h>
#include <uapi/landlock.h>

/* The ABI this kernel reports: every right of it is checked everywhere it
 * applies (the design's rule of landing). */
#define LANDLOCK_ABI 3
#define LANDLOCK_FS_ALL ((LANDLOCK_ACCESS_FS_TRUNCATE << 1) - 1)

struct ll_layer;
struct process;

/* a file system object as Landlock names it */
typedef struct { uint32_t sdev; uint64_t ino; } vfs_objid_t;

long sys_landlock(int which, long a0, long a1, long a2, long a3);   /* 0 create, 1 add_rule, 2 restrict_self */
void landlock_get(struct ll_layer *l);    /* fork: the child shares the parent's domain */
void landlock_put(struct ll_layer *l);    /* exit */
int  landlock_denied(const struct ll_layer *d, const vfs_objid_t *lin, int n, uint64_t want);
int  landlock_refer_denied(const struct ll_layer *d, const vfs_objid_t *src, int ns,
                           const vfs_objid_t *dst, int nd);   /* 0 or -EXDEV */

#endif
