/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What the files of the glue share. NVIDIA's headers come from the source tree
 * scripts/nvidia-core.sh fetches; none of them is in this one. */
#ifndef NVIDIA_RM_GLUE_H
#define NVIDIA_RM_GLUE_H

#include <uapi/types.h>
#include <kernel/pci.h>
#include <kernel/sleep.h>
#include <kernel/ktimer.h>
#include <kernel/list.h>
#include <kernel/sync.h>
#include <kernel/vfs.h>
#include <kernel/work.h>

#include <nvtypes.h>
#include <nv.h>
#include <os-interface.h>

#define NVK_MAX_GPUS  8
#define NVK_CTL_MINOR 255
#define NVK_MAJOR     195

/* The core's own stack, which its public build does not switch to: a pointer
 * that is not NULL is all it wants. */
extern nvidia_stack_t nvk_sp;

/* One lock for what the core calls mutex, semaphore and rwlock. Another task than
 * the one that took it may let go, and so may an interrupt; a wait does not end
 * for a signal. */
typedef struct {
	spinlock_t   lock;
	wait_queue_t wait;
	int          count;     /* free units; a writer takes all of RWLOCK_UNITS */
	int          writers;   /* waiting: new readers stand behind them */
} nvk_lock_t;
#define NVK_RW_UNITS 0x10000
void nvk_lock_init(nvk_lock_t *l, int count);
int  nvk_lock_try(nvk_lock_t *l, int units);
void nvk_lock_take(nvk_lock_t *l, int units);
void nvk_lock_give(nvk_lock_t *l, int units);

/* memory the core has a handle on: its own pages, a program's, or a device's */
typedef struct {
	volatile uint32_t refs;
	NvU32    cache;         /* NV_MEMORY_* the core asked for */
	uint8_t  owned;         /* from the buddy allocator, in blocks of 1 << order pages */
	uint8_t  io;            /* a device's registers: no RAM behind them */
	uint8_t  order;
	size_t   n;
	void    *user;          /* what os_lock_user_pages gave, for its unlock */
	uint64_t *pa;           /* n of them */
} nvk_mem_t;
void nvk_mem_put(nvk_mem_t *m);

struct nvk_gpu;
struct os_work_queue {
	workq_t q;
	uint8_t flushing;
};

/* an open file of one of the devices; the core's part first */
typedef struct nvk_event {
	struct nvk_event *next;
	nv_event_t ev;
} nvk_event_t;
typedef struct {
	nv_file_private_t nvfp;
	struct nvk_gpu *gpu;
	spinlock_t   lock;
	wait_queue_t wait;
	nvk_event_t *first, *last;
	unsigned     waiting;           /* events in that list */
	int          pending;           /* an event without data */
	nvk_lock_t   va_lock;
	nv_alloc_mapping_list_node_t *maps;   /* one at most, until the close */
	nvk_mem_t   *held;              /* the system memory in it, which the core may let go of before the mmap */
	uint32_t     euid;              /* who opened it: a close is in that name (os.c) */
	uint8_t      seen;              /* the memory in maps has been looked at */
	uint8_t      gone;              /* the card's memory in maps has been freed: live_lock */
	struct nvk_live_file { struct nvk_live_file *next, **prev; } live;     /* mem.c */
	NvU32       *attached;
	size_t       nattached;
} nvk_file_t;

/* a GPU, or the control device */
typedef struct nvk_gpu {
	nv_state_t   nv;                /* first: the core hands it back */
	uint8_t      bus, dev, fn;
	int          minor;             /* -1: not usable */
	int          irq;               /* its MSI vector, -1 none */
	uint32_t     irqs;              /* how many came */
	int          users;
	nvk_lock_t   lock;              /* open, close, attach */
	nvk_lock_t   mmap_lock;
	int          safe_to_mmap, revoked;
	struct os_work_queue queue;
	workq_t      bh;                /* the interrupt's rest */
	work_t       bh_locked, bh_unlocked;
	ktimer_t     rc_timer;
	work_t       rc_work;
	pci_sleep_t  where;             /* a sleep: gpu.c */
	pm_ops_t     pm;
	uint8_t      slept;
} nvk_gpu_t;

/* fn(a, b, c) on a stack large enough for the core: every call into it that a
 * program, a thread, a timer or an interrupt begins goes through here (stack.c) */
typedef long (*nvk_call_t)(long a, long b, long c);
long nvk_deep(nvk_call_t fn, long a, long b, long c);
long nvk_enter(nvk_call_t fn, long a, long b, long c);   /* the same for a program's call: it waits while the cards sleep */
void nvk_modeset_hold(int on);
void nvk_modeset_sleep(NvU32 gpu_id);
void nvk_modeset_wake(NvU32 gpu_id);
int  nvk_stacks_init(void);

extern nvk_gpu_t nvk_ctl;
extern nvk_gpu_t *nvk_gpus[NVK_MAX_GPUS];
nvk_gpu_t *nvk_gpu_by_id(NvU32 gpu_id);
int  nvk_gpu_get(nvk_gpu_t *g);         /* starts it for the first; 0 or -errno */
void nvk_gpu_put(nvk_gpu_t *g);
int  nvk_wait_core(void);
int  nvk_may_open(void);            /* root, or anyone the files let in if the administrator said users=1 */
int  nvk_windows_apart(uint64_t fb);   /* the windows of the card with its memory there go with what they show */
void nvk_modeset_device(void);          /* modeset.c */
void nvk_modeset_start(void);
/* What a program's structure said when it was looked at: the core gets this copy when it asks
 * for the same bytes in the same call (modeset.c). One at a time, under a lock of the giver's. */
extern struct nvk_given { const void *task; uint64_t at; const void *copy; size_t n; } nvk_given;
/* While a file closes, its thread is for the core who opened it. The core frees what a client left
 * behind only for the user it belongs to, and the last reference is often given back by a thread of
 * ours, as root: some 25 MB of a browser's mappings stayed each time. */
typedef struct nvk_as { struct nvk_as *next; const void *task; uint32_t euid; } nvk_as_t;
void nvk_as_begin(nvk_as_t *a, uint32_t euid);
void nvk_as_end(nvk_as_t *a);
void nvk_render_start(void);            /* render.c */
extern NvU32 nvk_debug_level;           /* the core's messages from this level on */
#define NVK_GPU(nvp) ((nvk_gpu_t *)(nvp))

extern struct os_work_queue nvk_queue;  /* work that belongs to no GPU */
extern workq_t nvk_loader;              /* reads the firmware files */
void nvk_live_add(void *nvk_file);      /* its maps names memory of the card */
void nvk_live_del(void *nvk_file);
vfs_file_t *nvk_mmap_file(vfs_file_t *f, uint64_t off, int *err);
int  nvk_is_file(const vfs_file_t *f);
void nvk_fput(vfs_file_t *f);           /* from inside the core: a last one closes later, on a thread of its own */

#endif
