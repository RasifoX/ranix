/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The kernel services kernel/fs/ext2.c calls, for running it as a host program
 * (tests/ext4rw_host/run.sh). Built with the kernel's headers, freestanding, as
 * ext2.c is; what needs the host's C library is in hostio.c, behind host_*.
 * One thread: locks are no-ops, a block is valid the moment it is read. */
#include <kernel/vfs.h>
#include <kernel/vfs_acl.h>
#include <kernel/lib/acl.h>
#include <kernel/errno.h>
#include <kernel/block.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/pmm.h>
#include <kernel/sync.h>
#include <kernel/proc.h>
#include <kernel/fscred.h>
#include <kernel/capabilities.h>
#include <kernel/time.h>
#include <kernel/hal.h>
#include <kernel/cmdline.h>
#include <kernel/board.h>
#include <kernel/kprintf.h>
#include <kernel/fs/devfs.h>
#include <kernel/mm/vm.h>
#include <kernel/lib/string.h>
#include <asm/mmu.h>

void *host_alloc(uint64_t bytes, uint64_t align);
void  host_free(void *p);
int   host_io(int write, uint64_t off, void *buf, uint64_t len);
void  host_vlog(const char *fmt, __builtin_va_list ap);
void  host_now(int64_t *s, int64_t *ns);
void  host_die(const char *why);
void  host_flush(void);
int   host_crash_after(void);

volatile uint64_t kernel_ticks;
uint64_t host_writes;   /* sectors written: a read-only mount must leave it 0 */
uint64_t host_summed;   /* bytes that went through crc32c (run.sh links with --wrap) */

uint32_t __real_crc32c_update(uint32_t crc, const void *buf, size_t len);
uint32_t __wrap_crc32c_update(uint32_t crc, const void *buf, size_t len)
{
	host_summed += len;
	return __real_crc32c_update(crc, buf, len);
}

int block_read(block_device_t *dev, uint64_t lba, void *buf, uint64_t count)
{
	if (lba + count > dev->size_blocks) return -5;
	return host_io(0, lba * 512, buf, count * 512);
}

int block_write(block_device_t *dev, uint64_t lba, const void *buf, uint64_t count)
{
	if (dev->ro) return -30;
	if (lba + count > dev->size_blocks) return -5;
	host_writes += count;
	return host_io(1, lba * 512, (void *)buf, count * 512);
}

/* Runs once, at the next flush: in a commit that is after its blocks and before its
 * commit block, where fs->lock is free and another thread may have its turn. */
void (*host_meanwhile)(void);
int block_flush(block_device_t *dev)
{
	(void)dev;
	void (*f)(void) = host_meanwhile;
	host_flush();
	host_meanwhile = NULL;
	if (f) f();
	return 0;
}
int block_flush_all(void) { return block_flush(NULL); }

/* EXT4RW_CRASH=n: the n-th commit that reaches its in-place writes ends the
 * program there, as the ranix.fscrash test does a machine: logged, half home. */
void board_reset(void)
{
	static int calls;
	if (++calls >= host_crash_after()) host_die("board_reset (the crash asked for)");
}

/* "physical" addresses are host pointers seen through the direct map */
void *buddy_alloc(int order)
{
	void *p = host_alloc(4096ULL << order, 4096);
	return p ? (void *)VIRT_TO_PHYS((uint64_t)p) : NULL;
}
void buddy_free(uint64_t addr, int order) { (void)order; host_free((void *)PHYS_TO_VIRT(addr)); }
uint64_t buddy_free_pages(void) { return 1u << 18; }
uint64_t buddy_total_pages(void) { return 1u << 18; }
void *pmm_alloc_colour(uint64_t key) { (void)key; return buddy_alloc(0); }
int pmm_free(void *page) { buddy_free((uint64_t)page, 0); return 1; }
void pmm_hold(void *page) { (void)page; }
page_t *paddr_to_page(uint64_t paddr) { (void)paddr; return NULL; }

/* zeroed, as the kernel's kmalloc is (kernel/mm/heap.c) */
void *kmalloc(size_t size)
{
	void *p = host_alloc(size ? size : 1, 16);
	if (p) __builtin_memset(p, 0, size ? size : 1);
	return p;
}
void *kmalloc_buf(size_t size) { return kmalloc(size); }
void kfree(void *p) { if (p) host_free(p); }

void kprintf(const char *fmt, ...)
{
	__builtin_va_list ap;
	__builtin_va_start(ap, fmt);
	if (fmt[0] == KLOG_TAG && fmt[1]) fmt += 2;   /* the level tag */
	host_vlog(fmt, ap);
	__builtin_va_end(ap);
}

/* the directory hash checks itself against whole reads, as on test kernels */
const char *cmdline_get(const char *key, char *buf, size_t bufsz)
{
	if (host_crash_after() && !strcmp(key, "ranix.fscrash") && bufsz > 1) { buf[0] = '1'; buf[1] = 0; return buf; }
	return NULL;
}
int cmdline_has(const char *flag) { return strcmp(flag, "ranix.test_hooks") == 0; }

void cond_resched(void) {}
void yield(void) {}
/* inode generations (ext2 ino_new): any bytes do for the host model, the same each run */
void csprng_bytes(void *out, size_t len)
{
	static uint32_t x = 0x2545F491u;
	unsigned char *o = out;
	for (size_t i = 0; i < len; i++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; o[i] = (unsigned char)x; }
}
void task_sleep_until(uint64_t deadline) { (void)deadline; }
/* One thread: whoever would sleep until another has done something sleeps for ever. */
void sleep_on_locked(wait_queue_t *q, spinlock_t *l, uint64_t f) { (void)q; (void)l; (void)f; host_die("a sleep nobody ends"); }
void sleep_on_locked_until(wait_queue_t *q, spinlock_t *l, uint64_t f, uint64_t deadline) { (void)q; (void)l; (void)f; (void)deadline; }
void wait_queue_init(wait_queue_t *q) { memset(q, 0, sizeof(*q)); }
void wake_up(wait_queue_t *q) { (void)q; }
/* the page cache's cgroup charge (kernel/cgroup.c): the host model has no cgroups */
void *cgroup_cache_charge(long n) { (void)n; return NULL; }
void cgroup_cache_uncharge(void *cg, long n) { (void)cg; (void)n; }
void *cgroup_cache_over(void *cg, long *pages) { (void)cg; (void)pages; return NULL; }
int cgroup_is_in_subtree(void *cg, void *ancestor) { return cg == ancestor; }
pid_t proc_create(const char *name, void (*fn)(void)) { (void)name; (void)fn; return 1; }
process_t *task_current(void) { return NULL; }
int task_has_actionable_signal(void) { return 0; }
uid_t task_fsuid(const struct process *p) { (void)p; return 0; }
void ranix_walltime(int64_t *sec, int64_t *nsec) { host_now(sec, nsec); }

uint32_t atomic_fetch_add32(volatile uint32_t *p, uint32_t v) { uint32_t o = *p; *p = o + v; return o; }
uint32_t atomic_sub_fetch32(volatile uint32_t *p, uint32_t v) { return *p -= v; }
uint64_t spin_lock_irq(spinlock_t *l) { (void)l; return 0; }
int spin_trylock_irq(spinlock_t *l, uint64_t *flags) { (void)l; *flags = 0; return 1; }
void spin_unlock_irq(spinlock_t *l, uint64_t flags) { (void)l; (void)flags; }
/* With the last mutex let go another thread may have its turn: host_unlocked, once,
 * unless it sets itself again. */
static int held;
void (*host_unlocked)(void);
void mutex_lock(mutex_t *m) { (void)m; held++; }
void mutex_unlock(mutex_t *m)
{
	void (*f)(void) = host_unlocked;
	(void)m;
	if (--held || !f) return;
	host_unlocked = NULL;
	f();
}

long copy_to_buf(void *dst, const void *src, size_t n, int kind) { (void)kind; memcpy(dst, src, n); return 0; }
/* The host_fault-th copy from now finds half of the caller's memory gone. */
int host_fault;
long copy_from_buf(void *dst, const void *src, size_t n, int kind)
{
	int bad = host_fault && --host_fault == 0;
	(void)kind;
	memcpy(dst, src, bad ? n / 2 : n);
	return bad ? -1 : 0;
}
int fop_kbuf(void) { return BUF_KERNEL; }

vfs_fops_t *devfs_fops_for_rdev(dev_t rdev, void **priv_out) { (void)rdev; *priv_out = NULL; return NULL; }
void fifo_init_inode(vfs_inode_t *in) { (void)in; }
/* a VFS copy goes as the kernel's does; its priv is the driver's (priv_static) */
void vfs_inode_free(vfs_inode_t *in)
{
	if (!in || in->cached || in->static_inode) return;
	if (in->iops && in->iops->release) in->iops->release(in);
	vfs_inode_set_acl(in, NULL);
	if (in->priv && !in->priv_static) kfree(in->priv);
	kfree(in);
}
void vfs_defer(vfs_deferred_t *d) { d->fn(d); }   /* no walk can be in flight here */
void vfs_register_fs(const char *name, int (*mount)(vfs_mount_t *, void *)) { (void)name; (void)mount; }
void vfs_register_fstype(vfs_fstype_t *ft) { (void)ft; }
void vm_unmap_file_beyond(struct vfs_inode *in, uint64_t len) { (void)in; (void)len; }
gid_t vfs_new_inode_gid(mode_t dmode, gid_t dgid, mode_t *mode) { (void)dmode; (void)mode; return dgid; }

vfs_dentry_t *vfs_dentry_create(vfs_dentry_t *parent, const char *name, vfs_inode_t *inode)
{
	vfs_dentry_t *d = kmalloc(sizeof *d);
	if (!d) return NULL;
	memset(d, 0, sizeof *d);
	d->parent = parent;
	d->inode = inode;
	size_t n = strlen(name);
	memcpy(d->name, name, n < sizeof d->name ? n + 1 : sizeof d->name - 1);
	return d;
}

int vfs_iattr_apply(vfs_inode_t *in, const vfs_iattr_t *a)
{
	if (a->valid & ATTR_MODE) in->mode = (in->mode & 0170000) | (a->mode & 07777);
	if (a->valid & ATTR_UID) in->uid = a->uid;
	if (a->valid & ATTR_GID) in->gid = a->gid;
	if (a->valid & ATTR_ATIME) { in->atime = a->atime; in->atime_nsec = a->atime_nsec; }
	if (a->valid & ATTR_MTIME) { in->mtime = a->mtime; in->mtime_nsec = a->mtime_nsec; }
	if (a->valid & ATTR_CTIME) { in->ctime = a->ctime; in->ctime_nsec = a->ctime_nsec; }
	return 0;
}

/* ACLs (kernel/vfs_acl.c) with the real rules (kernel/lib/acl.c); no umask here */
vfs_acl_t *vfs_acl_new(const void *x, size_t len)
{
	vfs_acl_t *a = kmalloc(sizeof *a + len);
	a->refs = 1;
	a->len = (uint32_t)len;
	memcpy(a->x, x, len);
	return a;
}
void vfs_acl_put(vfs_acl_t *a) { if (a && !--a->refs) kfree(a); }
void vfs_inode_set_acl(vfs_inode_t *in, vfs_acl_t *a)
{
	if (a) a->refs++;
	vfs_acl_put(in->acl);
	in->acl = a;
}
int vfs_acl_inherit(const void *dflt, size_t len, mode_t *mode, vfs_acl_t **acc)
{
	uint32_t m = *mode;
	*acc = len ? vfs_acl_new(dflt, len) : NULL;
	if (*acc && acl_limit((*acc)->x, len, &m)) { vfs_acl_put(*acc); *acc = NULL; }
	*mode = m;
	return 0;
}

/* the inode-flag ioctls (ext2_ioctl): the scenario runs as root on host memory */
long copy_from_user(void *dst, const void *src, size_t n) { memcpy(dst, src, n); return 0; }
long copy_to_user(void *dst, const void *src, size_t n) { memcpy(dst, src, n); return 0; }
int capable_task(struct process *p, int cap) { (void)p; (void)cap; return 1; }
int fs_owner_or_capable(uid_t iuid, gid_t igid) { (void)iuid; (void)igid; return 1; }

/* nothing maps a file here */
void vm_file_pages_changed(struct vfs_inode *in, uint64_t from, uint64_t to) { (void)in; (void)from; (void)to; }
