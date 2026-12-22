/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What the codec half of the HD Audio driver (hda_codec.c, hda_mixer.c,
 * hda_proc.c) needs from the kernel, for tests/hda_codec_host/codec.c. The headers in
 * stub/ stand before the kernel's and most are this file. */
#ifndef HDA_MODEL_H
#define HDA_MODEL_H
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#define KERN_INFO ""
#define KERN_WARN ""
typedef struct { int x; } spinlock_t;
typedef struct { int x; } mutex_t;
typedef struct { int x; } wait_queue_t;
typedef struct { int x; } workq_t;
typedef struct work { void (*fn)(struct work *w); } work_t;
typedef struct { int x; } vfs_fops_t;
typedef struct { int x; } device_t;
#define WORKQ_INIT(q) { 0 }
#define holder_of(p, type, field) ((type *)((char *)(p) - offsetof(type, field)))
static inline void mutex_lock(mutex_t *m) { m->x++; }
static inline void mutex_unlock(mutex_t *m) { m->x--; }
static inline void work_init(work_t *w, void (*fn)(work_t *)) { w->fn = fn; }
static inline void workq_start(workq_t *q, const char *name, int n) { (void)q; (void)name; (void)n; }
static inline int work_queue(workq_t *q, work_t *w) { (void)q; (void)w; return 1; }
static inline int work_queue_after(workq_t *q, work_t *w, uint64_t ns) { (void)q; (void)w; (void)ns; return 1; }
static inline void *kmalloc(size_t n) { return calloc(1, n); }
static inline void kfree(void *p) { free(p); }
static inline void ksleep_ms(unsigned ms) { (void)ms; }
static inline const char *cmdline_get(const char *k, char *b, size_t n) { (void)k; (void)b; (void)n; return NULL; }
void kprintf(const char *fmt, ...);
uint64_t mono_ns(void);
#endif
