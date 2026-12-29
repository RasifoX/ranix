/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A semaphore of an NVIDIA card's as fences: fence.c */
#ifndef NVK_FENCE_H
#define NVK_FENCE_H
#include <gpu/drm/drm_fence.h>
#include <nvkms-kapi.h>

typedef struct nvk_sem nvk_sem_t;
typedef struct { uint64_t index, params, params_size; uint32_t handle, pad; } nvk_sem_new_t;   /* the call's */

/* stride, sent_at: how the core lays them out. NULL: refused, or no memory */
nvk_sem_t *nvk_sem_new(const struct NvKmsKapiFunctionsTable *kms, struct NvKmsKapiDevice *dev, uint64_t stride, uint64_t sent_at, const nvk_sem_new_t *p);
void nvk_sem_get(nvk_sem_t *s);
void nvk_sem_put(nvk_sem_t *s);
void nvk_sem_close(nvk_sem_t *s);      /* instead of put, by its handle: what waits ends. Any context */
/* ends when the semaphore reaches value, or with -ETIMEDOUT; a reference, NULL: no memory, or too many wait */
drm_fence_t *nvk_sem_point(nvk_sem_t *s, uint64_t value, uint32_t timeout_ms);
/* when f has ended and the semaphore is at from, it becomes to */
int nvk_sem_after(nvk_sem_t *s, drm_fence_t *f, uint64_t from, uint64_t to);
void nvk_sem_start(void);

#endif
