/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What the sound core needs from the kernel, played by world.c: a clock that moves
 * only when the world lets it, tasks of which one runs at a time, memory with a use
 * count for each page, devices and files. The headers in stub/ stand before the
 * kernel's and most are this file. */
#ifndef SND_WORLD_H
#define SND_WORLD_H
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#define KERN_INFO ""
#define KERN_WARN ""
#define KERN_ERR ""
#define TIMER_HZ 1000
#define PAGE_SIZE 4096u
#define PHYS_BASE 0x10000000ull          /* a page's number is not its address: mixing them up is seen */
#define PHYS_TO_VIRT(p) ((void *)(world_ram + ((uint64_t)(p) - PHYS_BASE)))
#define DEVFS_GID_AUDIO 29u
#define SPINLOCK_INIT { 0 }
#define MUTEX_INIT { NULL }
#define WAIT_QUEUE_INIT { 0 }
#define WORKQ_INIT(q) { 0 }
#define holder_of(p, type, field) ((type *)((char *)(p) - offsetof(type, field)))

typedef uint8_t u8;
typedef struct { int taken; } spinlock_t;
typedef struct { void *owner; } mutex_t;
typedef struct { unsigned long wakes; } wait_queue_t;
typedef struct work { void (*fn)(struct work *w); struct work *next; int queued; } work_t;
typedef struct { int started; } workq_t;
typedef struct page { uint32_t refcount; } page_t;
typedef struct task { int tgid; void *fds; } task_t;
typedef enum { SLEEP_S2IDLE, SLEEP_S3 } sleep_kind_t;
typedef struct pm_ops { const char *name; int (*suspend)(int); void (*resume)(int); struct pm_ops *next; } pm_ops_t;

struct vfs_inode;
struct vfs_file;
typedef struct { char name[64]; uint64_t ino, next_off; mode_t mode; } vfs_dirent_t;
typedef struct { mode_t mode; uint64_t ino, size; uint32_t nlink; } vfs_stat_t;
typedef struct {
	struct vfs_inode *(*lookup)(struct vfs_inode *dir, const char *name);
	int (*readdir)(struct vfs_inode *dir, uint32_t idx, vfs_dirent_t *out);
	int (*stat)(struct vfs_inode *in, vfs_stat_t *out);
	int (*readlink)(struct vfs_inode *in, char *buf, size_t sz);
} vfs_iops_t;
typedef struct {
	int (*open)(struct vfs_inode *in, struct vfs_file *f, int flags);
	int (*close)(struct vfs_file *f);
	ssize_t (*read)(struct vfs_file *f, void *buf, size_t len);
	ssize_t (*write)(struct vfs_file *f, const void *buf, size_t len);
	int (*ioctl)(struct vfs_file *f, uint32_t cmd, uint64_t arg);
	int (*poll)(struct vfs_file *f);
	int poll_keyed;
	uint64_t (*mmap_page)(struct vfs_file *f, off_t off, int shared_write);
	int (*mmap_check)(struct vfs_file *f, uint64_t off, uint64_t len, int rd, int wr);
#define VFS_MAP_NOWRITE 1
} vfs_fops_t;
typedef struct vfs_inode {
	dev_t rdev;
	mode_t mode;
	gid_t gid;
	uint64_t ino;
	uint32_t nlink, refcount;
	int no_cache;
	vfs_iops_t *iops;
	vfs_fops_t *fops;
	void *priv;
} vfs_inode_t;
typedef struct vfs_file { vfs_inode_t *inode; int flags, refs; void *priv; off_t pos; } vfs_file_t;

extern uint8_t *world_ram;
extern volatile uint64_t kernel_ticks;

uint64_t mono_ns(void);
void ranix_times_at(uint64_t mono, int64_t *ms, int64_t *mns, int64_t *rs, int64_t *rns);
uint64_t spin_lock_irq(spinlock_t *l);
void spin_unlock_irq(spinlock_t *l, uint64_t fl);
void mutex_lock(mutex_t *m);
void mutex_unlock(mutex_t *m);
void wait_queue_init(wait_queue_t *q);
void wake_up(wait_queue_t *q);
void sleep_on_locked(wait_queue_t *q, spinlock_t *l, uint64_t fl);
void sleep_on_locked_until_ns(wait_queue_t *q, spinlock_t *l, uint64_t fl, uint64_t end);
void task_sleep_until(uint64_t tick);
void ksleep_ms(unsigned ms);
void poll_note_key(const void *key);
void poll_notify_key(const void *key);
task_t *task_current(void);
int  task_has_actionable_signal(void);
int  proc_create(const char *name, void (*fn)(void));
vfs_file_t *fget(void *fds, int fd);
void fput(vfs_file_t *f);
int  copy_to_user(void *to, const void *from, size_t n);
int  copy_from_user(void *to, const void *from, size_t n);
int  fop_copy_to(void *to, const void *from, size_t n);
int  fop_copy_from(void *to, const void *from, size_t n);
void *kmalloc(size_t n);
void kfree(void *p);
void *buddy_alloc(int order);
void buddy_free(uint64_t phys, int order);
void pmm_free(void *phys);
void pmm_free_block(uint64_t phys, int order);
void pmm_hold(void *phys);
page_t *paddr_to_page(uint64_t phys);
void work_init(work_t *w, void (*fn)(work_t *));
void workq_start(workq_t *q, const char *name, int n);
int  work_queue(workq_t *q, work_t *w);
void pm_register(pm_ops_t *ops);
const char *ranix_uts_release(void);
void kprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static inline void cpu_relax(void) { }
#endif
