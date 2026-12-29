/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kexec: load another kernel's segments now, start it on reboot(KEXEC).
 *
 * kexec_load(entry, nr, segments, 0) copies each segment (Linux's struct
 * kexec_segment: buf, bufsz, mem, memsz) into pages of its own, zero past
 * bufsz. None of those pages lies inside any segment's destination, so the
 * arch can copy them into place in any order once this kernel is gone. nr 0
 * unloads. Root (CAP_SYS_BOOT) only.
 *
 * reboot(LINUX_REBOOT_CMD_KEXEC) syncs the filesystems as a reboot does, runs
 * the quiesce hooks (DMA stopped) with IRQs off and hands the image to
 * arch_kexec_jump. An arch that cannot says so before anything is shut. */
#include <kernel/kexec.h>
#include <kernel/watchdog.h>
#include <kernel/proc.h>
#include <kernel/capabilities.h>
#include <kernel/errno.h>
#include <kernel/hal.h>
#include <kernel/irq.h>
#include <kernel/smp.h>
#include <kernel/kprintf.h>
#include <kernel/sync.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/mmu.h>
#include <kernel/lib/string.h>
#include <kernel/vfs.h>

typedef struct {                 /* Linux's struct kexec_segment, native widths */
	const void *buf;
	size_t      bufsz;
	uintptr_t   mem;
	size_t      memsz;
} kexec_user_seg_t;

static kexec_image_t g_img;
static int g_loaded;
static mutex_t g_lock = MUTEX_INIT;

#define KEXEC_MAX_QUIESCE 8
static void (*g_quiesce[KEXEC_MAX_QUIESCE])(void);
static int g_nquiesce;

void kexec_quiesce_register(void (*fn)(void))
{
	if (g_nquiesce < KEXEC_MAX_QUIESCE) g_quiesce[g_nquiesce++] = fn;
}

__attribute__((weak)) int arch_kexec_supported(void) { return 0; }
__attribute__((weak)) int arch_kexec_dest_ok(uint64_t mem, uint64_t len) { (void)mem; (void)len; return 1; }
__attribute__((weak)) int arch_kexec_prepare(const kexec_image_t *img) { (void)img; return 0; }
__attribute__((weak)) void arch_kexec_stop_cpus(void) { }
__attribute__((weak)) void arch_kexec_jump(const kexec_image_t *img) { (void)img; for (;;) ; }

int kexec_loaded(void) { return g_loaded; }

static void image_free(kexec_image_t *img)
{
	for (int i = 0; i < img->nseg; i++) {
		kexec_seg_t *s = &img->seg[i];
		if (!s->pages) continue;
		for (uint64_t p = 0; p < s->memsz / PAGE_SIZE; p++)
			if (s->pages[p]) buddy_free(s->pages[p], 0);
		kfree(s->pages);
		s->pages = NULL;
	}
	img->nseg = 0;
}

static int in_any_dest(const kexec_user_seg_t *u, unsigned long nr, uint64_t pa)
{
	for (unsigned long i = 0; i < nr; i++)
		if (pa + PAGE_SIZE > u[i].mem && pa < (uint64_t)u[i].mem + u[i].memsz) return 1;
	return 0;
}

/* a page outside every destination; the ones that were inside are held
 * aside meanwhile (so the next try is another page) and freed at the end */
static uint64_t safe_page(const kexec_user_seg_t *u, unsigned long nr, uint64_t *held, int *nheld, int cap)
{
	for (;;) {
		uint64_t pa = (uint64_t)(uintptr_t)buddy_alloc(0);
		if (!pa) return 0;
		if (!in_any_dest(u, nr, pa)) return pa;
		if (*nheld >= cap) { buddy_free(pa, 0); return 0; }
		held[(*nheld)++] = pa;
	}
}

static long check_segments(const kexec_user_seg_t *u, unsigned long nr)
{
	for (unsigned long i = 0; i < nr; i++) {
		if ((u[i].mem | (u[i].mem + u[i].memsz)) & (PAGE_SIZE - 1)) return -EADDRNOTAVAIL;
		if (!u[i].memsz || u[i].bufsz > u[i].memsz) return -EINVAL;
		if ((uint64_t)u[i].mem + u[i].memsz < u[i].mem) return -EINVAL;
		if (!arch_kexec_dest_ok(u[i].mem, u[i].memsz)) return -EADDRNOTAVAIL;
		for (unsigned long j = 0; j < i; j++)
			if (u[i].mem < u[j].mem + u[j].memsz && u[j].mem < u[i].mem + u[i].memsz) return -EINVAL;
	}
	return 0;
}

static long load_segment(kexec_seg_t *s, const kexec_user_seg_t *u, const kexec_user_seg_t *all, unsigned long nr,
                         uint64_t *held, int *nheld, int cap)
{
	uint64_t np = u->memsz / PAGE_SIZE;
	s->mem = u->mem;
	s->memsz = u->memsz;
	s->pages = kmalloc(np * sizeof(uint64_t));
	if (!s->pages) return -ENOMEM;
	memset(s->pages, 0, np * sizeof(uint64_t));
	for (uint64_t p = 0; p < np; p++) {
		uint64_t pa = safe_page(all, nr, held, nheld, cap);
		if (!pa) return -ENOMEM;
		s->pages[p] = pa;
		uint8_t *k = (uint8_t *)(uintptr_t)PHYS_TO_VIRT(pa);
		uint64_t off = p * PAGE_SIZE, n = 0;
		if (off < u->bufsz) n = u->bufsz - off < PAGE_SIZE ? u->bufsz - off : PAGE_SIZE;
		if (n && copy_from_user(k, (const uint8_t *)u->buf + off, (size_t)n)) return -EFAULT;
		if (n < PAGE_SIZE) memset(k + n, 0, PAGE_SIZE - (size_t)n);
	}
	return 0;
}

/* kexec_load's flags, as Linux's: the low bits ON_CRASH, PRESERVE_CONTEXT,
 * UPDATE_ELFCOREHDR and CRASH_HOTPLUG_SUPPORT; the high 16 the image's arch,
 * either 0 (the running one) or this kernel's own ELF machine number, which
 * kexec-tools always passes. */
#define KEXEC_ON_CRASH   0x1UL
#define KEXEC_FLAGS      0xfUL
#define KEXEC_ARCH_MASK  0xffff0000UL
#ifndef ARCH_KEXEC_MACHINE
#define ARCH_KEXEC_MACHINE ARCH_ELF_MACHINE
#endif
#define KEXEC_ARCH_SELF  ((unsigned long)ARCH_KEXEC_MACHINE << 16)

long sys_kexec_load(unsigned long entry, unsigned long nr, const void *segs, unsigned long flags)
{
	if (!capable_task(task_current(), CAP_SYS_BOOT)) return -EPERM;
	if ((flags & ~KEXEC_ARCH_MASK) & ~KEXEC_FLAGS) return -EINVAL;
	if (nr > KEXEC_MAX_SEGMENTS) return -EINVAL;
	unsigned long arch = flags & KEXEC_ARCH_MASK;
	if (arch && arch != KEXEC_ARCH_SELF) return -EINVAL;
	/* A crash kernel needs memory set aside at boot (Linux's crashkernel=),
	 * which Ranix does not reserve: unloading the crash image is a
	 * no-op, and an entry point cannot lie inside the empty region, which
	 * Linux answers with EADDRNOTAVAIL. PRESERVE_CONTEXT is taken and has no
	 * effect, as on a Linux built without KEXEC_JUMP. */
	if (flags & KEXEC_ON_CRASH) return nr ? -EADDRNOTAVAIL : 0;
	kexec_user_seg_t u[KEXEC_MAX_SEGMENTS];
	if (nr && copy_from_user(u, segs, nr * sizeof(u[0]))) return -EFAULT;
	long r = check_segments(u, nr);
	if (r) return r;

	mutex_lock(&g_lock);
	image_free(&g_img);
	g_loaded = 0;
	if (nr == 0) { mutex_unlock(&g_lock); return 0; }   /* unload */
	enum { HELD = 4096 };
	uint64_t *held = kmalloc(HELD * sizeof(uint64_t));
	int nheld = 0;
	if (!held) { mutex_unlock(&g_lock); return -ENOMEM; }
	for (unsigned long i = 0; i < nr && !r; i++) {
		g_img.nseg = (int)i + 1;
		r = load_segment(&g_img.seg[i], &u[i], u, nr, held, &nheld, HELD);
	}
	for (int i = 0; i < nheld; i++) buddy_free(held[i], 0);
	kfree(held);
	if (r) image_free(&g_img);
	else { g_img.entry = entry; g_loaded = 1; }
	mutex_unlock(&g_lock);
	return r;
}

void kexec_quiesce_run(void) { for (int i = 0; i < g_nquiesce; i++) g_quiesce[i](); }

/* Everything that can fail, while the filesystems are still up: the caller on
 * the boot CPU (firmware and kernels expect the switch there), and the arch's
 * own pages. */
long kexec_prepare(void)
{
	task_cpus_t m, old;
	if (!arch_kexec_supported()) return -ENOSYS;
	if (!g_loaded) return -EINVAL;
	task_cpus_only(&m, 0);
	task_affinity_swap(task_current(), &m, &old);
	for (int i = 0; i < 1000 && arch_get_cpu_ctx()->cpu_id != 0; i++) yield();
	mutex_lock(&g_lock);             /* not let go: the image stays what it is */
	long r = g_loaded ? arch_kexec_prepare(&g_img) : -EINVAL;
	if (r) {
		mutex_unlock(&g_lock);
		task_affinity_swap(task_current(), &old, NULL);
	}
	return r;
}

long kexec_execute(void)
{
	if (!arch_kexec_supported()) return -ENOSYS;
	if (!g_loaded) return -EINVAL;
	kprintf(KERN_INFO "kexec: starting the loaded kernel at %lx (%d segments)\n",
	        (unsigned long)g_img.entry, g_img.nseg);
	irq_disable();
	arch_kexec_stop_cpus();
	kexec_quiesce_run();
	watchdog_off();
	arch_kexec_jump(&g_img);
}

/* kexec_file_load(kernel_fd, initrd_fd, cmdline_len, cmdline, flags): the
 * kernel reads and lays out the image itself. As Linux: CAP_SYS_BOOT, else
 * EPERM; flags past UNLOAD, ON_CRASH, NO_INITRAMFS and DEBUG are EINVAL;
 * UNLOAD drops the loaded image (the crash one is never there). Else the
 * kernel file must be open for reading (EBADF), a regular file (EINVAL) that
 * nothing has open for writing (ETXTBSY) with something in it (EINVAL), as
 * Linux's kernel_read_file asks. Then Linux asks
 * each image loader of the arch whether it knows the file and, when none
 * does, answers ENOEXEC; Ranix has no loader of that kind (kexec-tools lays
 * images out itself and comes through kexec_load), so that is its answer
 * for every image. */
#define KEXEC_FILE_UNLOAD   0x1UL
#define KEXEC_FILE_ON_CRASH 0x2UL
#define KEXEC_FILE_FLAGS    0xfUL
long sys_kexec_file_load(int kernel_fd, int initrd_fd, unsigned long cmdline_len,
                         const char *cmdline, unsigned long flags)
{
	(void)initrd_fd; (void)cmdline_len; (void)cmdline;
	if (!capable_task(task_current(), CAP_SYS_BOOT)) return -EPERM;
	if (flags & ~KEXEC_FILE_FLAGS) return -EINVAL;
	if (flags & KEXEC_FILE_UNLOAD) {
		if (flags & KEXEC_FILE_ON_CRASH) return 0;
		mutex_lock(&g_lock);
		image_free(&g_img);
		g_loaded = 0;
		mutex_unlock(&g_lock);
		return 0;
	}
	vfs_file_t *f = fget(task_current()->fds, kernel_fd);
	if (!f) return -EBADF;
	long r = -ENOEXEC;
	if ((f->flags & 3) == O_WRONLY) r = -EBADF;
	else if (!S_ISREG(f->inode->mode)) r = -EINVAL;
	else if (__atomic_load_n(&f->inode->write_refs, __ATOMIC_ACQUIRE)) r = -ETXTBSY;
	else if (f->inode->size == 0) r = -EINVAL;
	fput(f);
	return r;
}
