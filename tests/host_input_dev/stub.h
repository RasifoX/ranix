/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The few kernel interfaces drivers/input/input_dev.c uses, for a host test:
 * one thread, so locks are counters and a sleep that would block is a failure. */
#ifndef HOST_INPUT_DEV_STUB_H
#define HOST_INPUT_DEV_STUB_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>
#include <sys/types.h>

#define S_IFCHR 0020000
#define O_NONBLOCK 04000
#define EV_SYN 0x00
#define EV_KEY 0x01
#define EV_ABS 0x03
#define DEVFS_GID_INPUT 23
#define TIMER_HZ 1000
#define ENOENT 2
#define EINTR 4
#define EAGAIN 11
#define ENOMEM 12
#define EFAULT 14
#define EBUSY 16
#define ENODEV 19
#define EINVAL 22
#define ENOSYS 38

struct input_event { struct { int64_t tv_sec, tv_usec; } time; uint16_t type, code; int32_t value; };
typedef struct vfs_inode { void *priv; } vfs_inode_t;
typedef struct vfs_file { void *priv; int flags; } vfs_file_t;
struct poll_src;
typedef struct {
	int     (*open)(vfs_inode_t *, vfs_file_t *, int);
	ssize_t (*read)(vfs_file_t *, void *, size_t);
	int     (*ioctl)(vfs_file_t *, uint32_t, uint64_t);
	int     (*close)(vfs_file_t *);
	int     (*poll)(vfs_file_t *);
	struct poll_src *(*poll_src)(vfs_file_t *);
	ssize_t (*write)(vfs_file_t *, const void *, size_t);
	int     takes_async;
} vfs_fops_t;
typedef int spinlock_t;
#define SPINLOCK_INIT 0
typedef struct poll_src { int waiters; } wait_queue_t;
#define POLLIN_SET  0x0041
#define POLLOUT_SET 0x0104
#define POLLERR     0x0008
#define POLLHUP     0x0010

extern uint64_t kernel_ticks;
extern int stub_locks, stub_wakes, stub_sleeps, stub_hidden[16];
extern char stub_names[16][16];
extern void *stub_priv[16];
extern vfs_fops_t *stub_fops[16];
extern int stub_nnodes;

static inline uint64_t spin_lock_irq(spinlock_t *l) { (*l)++; stub_locks++; return 0; }
static inline void spin_unlock_irq(spinlock_t *l, uint64_t f) { (void)f; (*l)--; stub_locks--; }
static inline void wait_queue_init(wait_queue_t *q) { q->waiters = 0; }
static inline void wake_up(wait_queue_t *q) { (void)q; stub_wakes++; }
static inline void poll_src_wake(wait_queue_t *q, uint32_t events) { (void)events; wake_up(q); }
static inline void poll_src_gone(wait_queue_t *q) { wake_up(q); }
static inline void sleep_on_locked(wait_queue_t *q, spinlock_t *l, uint64_t f) { (void)q; spin_unlock_irq(l, f); stub_sleeps++; }
static inline int task_has_actionable_signal(void) { return stub_sleeps > 0; }   /* a sleep "is interrupted" */
static inline long copy_to_user(void *d, const void *s, size_t n) { memcpy(d, s, n); return 0; }
static inline long copy_from_user(void *d, const void *s, size_t n) { memcpy(d, s, n); return 0; }
static inline long fop_copy_to(void *d, const void *s, size_t n) { memcpy(d, s, n); return 0; }
static inline long fop_copy_from(void *d, const void *s, size_t n) { memcpy(d, s, n); return 0; }
static inline void *kmalloc(size_t n) { return calloc(1, n); }   /* the kernel's zeroes */
static inline void kfree(void *p) { free(p); }
/* the clocks: monotonic 5 s, realtime 1000 s on, boottime 2 s on */
static inline uint64_t mono_ns(void) { return 5000000000ULL + 250000; }
static inline void ranix_times_at(uint64_t ns, int64_t *ms, int64_t *mn, int64_t *rs, int64_t *rn)
{ *ms = (int64_t)(ns / 1000000000ULL); *mn = (int64_t)(ns % 1000000000ULL); *rs = *ms + 1000; *rn = *mn; }
static inline void clock_boot_offset(int64_t *s, int64_t *n) { *s = 2; *n = 0; }
/* the uevents sent, kept for the test */
extern int stub_nuevents;
extern char stub_uevents[64][1600];
void uevent_emit(const char *action, const char *devpath, const char *subsystem, const char *env, size_t envlen);
void devfs_register_device_gid_priv(const char *name, mode_t mode, gid_t gid, dev_t rdev, vfs_fops_t *fops, void *priv);
void devfs_set_hidden(const char *name, int hidden);
#endif
