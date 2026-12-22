/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/lib/sha256.h>
#include <kernel/board.h>
#include <kernel/cmdline.h>
#include <kernel/input.h>
#include <kernel/driver.h>
#include <kernel/fdt.h>
#include <kernel/hal.h>
#include <kernel/tick.h>
#include <kernel/irq.h>
#include <kernel/kprintf.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/mmu.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/bootmap.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/vm.h>
#include <kernel/mm/hugetlb.h>
#include <kernel/proc.h>
#include <kernel/cgroup.h>
#include <kernel/lib/string.h>
#include <kernel/pstore.h>
#include <kernel/watchdog.h>
#include <kernel/block.h>

#include <kernel/tty/fb_tty.h>
#include <kernel/tty/splash.h>
#include <kernel/vfs.h>
#include <kernel/rootfs.h>
#include <kernel/errno.h>
#include <kernel/init.h>
#include <kernel/net/wifi.h>
#include <kernel/kout.h>
#include <kernel/sync.h>
#include <kernel/hungtask.h>
#include <kernel/csprng.h>
#include <kernel/net/net.h>
#include <kernel/time.h>
#include <kernel/smp.h>
#include <asm/cpu.h>
#include <kernel/tty/tty_core.h>
#include <kernel/vdso.h>
#include <kernel/syscall.h>
#include <kernel/mm/swap.h>
#include <kernel/input_dev.h>

/* Boot-path pets. Long steps with bounded timeouts (DHCP, disk probing) must not
 * add up to a false reset, and a step that truly hangs stops the pets. */
#define WD_BOOT_PROGRESS() watchdog_touch()


fb_info_t global_fb;
uint64_t  global_fb_phys = 0;


/* Add [base, end) to buddy, skipping exclusion windows in exc[0..n-1]. */
static void add_range(uint64_t base, uint64_t end,
                      uint64_t exc[][2], int n)
{
	uint64_t cur = base;
	for (int i = 0; i < n; i++) {
		if (exc[i][0] >= end || exc[i][1] <= cur) continue;
		if (exc[i][0] > cur)
			pmm_free_region(cur, exc[i][0] - cur);
		if (exc[i][1] > cur) cur = exc[i][1];
	}
	if (cur < end)
		pmm_free_region(cur, end - cur);
}

struct _pmm_ctx {
	uint64_t  free_start;
	uint64_t  clip_lo, clip_hi;
	uint64_t  exc[8][2];
	int       n_exc;
	uint64_t  total_free;
};

static void _pmm_add(uint64_t b, uint64_t s, void *ud)
{
	struct _pmm_ctx *c = ud;
	uint64_t base = b > c->clip_lo ? b : c->clip_lo;
	if (base < c->free_start) base = c->free_start;
	uint64_t end = b + s;
	if (end > c->clip_hi) end = c->clip_hi;
	if (base >= end) return;
	add_range(base, end, c->exc, c->n_exc);
	c->total_free += end - base;
}

/* Find the largest contiguous region — the 1 GB hugepage pool is carved from
 * its top so a reserved block never straddles a PCI hole / RAM split. */
struct _big_ctx { uint64_t base, end; };
static void _pmm_biggest(uint64_t b, uint64_t s, void *ud)
{
	struct _big_ctx *c = ud;
	if (s > c->end - c->base) { c->base = b; c->end = b + s; }
}

struct _max_ctx { uint64_t max; int n; };
static void _pmm_max(uint64_t b, uint64_t s, void *ud)
{
	struct _max_ctx *c = ud;
	if (b + s > c->max) c->max = b + s;
	c->n++;
}

/* What the boot loader left in RAM, into exc[]: the framebuffer, the initramfs,
 * the device tree, the board's own block (on a PC the multiboot2 information:
 * command line, memory map, RSDP). ACPI's and EFI's tables are not in the RAM
 * the board reports. This one list says both where the page map may not lie and
 * which pages the allocator never hands out. Returns how many. */
static int pmm_boot_exclusions(uint64_t exc[8][2], uint64_t fb_phys, uint64_t fb_size,
                               uint64_t max_limit)
{
	int n_exc = 0;
	if (fb_phys && fb_phys < max_limit) {
		exc[n_exc][0] = fb_phys;
		exc[n_exc][1] = (fb_phys + fb_size + PAGE_SIZE - 1) & PAGE_MASK;
		n_exc++;
	}
	if (boot_initrd_start && boot_initrd_start < max_limit) {
		exc[n_exc][0] = boot_initrd_start;
		exc[n_exc][1] = (boot_initrd_start + boot_initrd_size + PAGE_SIZE - 1) & PAGE_MASK;
		n_exc++;
	}
	uint64_t dtb_phys = fdt_get_phys();
	uint32_t dtb_sz   = fdt_get_size();
	if (dtb_phys && dtb_sz && dtb_phys < max_limit) {
		exc[n_exc][0] = dtb_phys;
		exc[n_exc][1] = (dtb_phys + dtb_sz + PAGE_SIZE - 1) & PAGE_MASK;
		n_exc++;
	}
	uint64_t rsv_phys; uint32_t rsv_sz;
	board_get_reserved(&rsv_phys, &rsv_sz);
	if (rsv_phys && rsv_sz && rsv_phys < max_limit) {
		exc[n_exc][0] = rsv_phys;
		exc[n_exc][1] = (rsv_phys + rsv_sz + PAGE_SIZE - 1) & PAGE_MASK;
		n_exc++;
	}
	return n_exc;
}

/* How many 1 GB hugepages ranix.hugepages1g=N asks for (0..8). */
static int hugepages_1g_wanted(void)
{
	int hp_want = 0;
	char b[4];
	if (cmdline_get("ranix.hugepages1g", b, sizeof(b)))
		for (char *c = b; *c >= '0' && *c <= '9' && hp_want < 8; c++)
			hp_want = hp_want * 10 + (*c - '0');
	if (hp_want > 8) hp_want = 8;
	return hp_want;
}

/* Carve 1 GB-aligned blocks off the top of the largest contiguous region
 * for the 1 GB hugepage pool, leaving a margin for the buddy allocator.
 * The window is excluded from the buddy add so those blocks are never
 * handed out, so nothing is carved unless ranix.hugepages1g=N asks: a pool
 * nobody uses took 4 GB of an 8 GB laptop. Without it 1G mmap returns ENOMEM. */
static int pmm_carve_1g_pool(uint64_t exc[8][2], int n_exc, uint64_t free_start)
{
	int hp_want = hugepages_1g_wanted();
	struct _big_ctx bc = { 0, 0 };
	board_foreach_mem_region(_pmm_biggest, &bc);
	uint64_t pool_lo = bc.end & HUGE_1G_MASK;   /* exclusive top, walked down */
	uint64_t reg_lo  = bc.base > free_start ? bc.base : free_start;
	int hp_blocks = 0;
	while (hp_blocks < hp_want && pool_lo >= HUGE_1G_SIZE &&
	       pool_lo - HUGE_1G_SIZE >= reg_lo + (512UL << 20)) {
		pool_lo -= HUGE_1G_SIZE;
		hp_blocks++;
	}
	if (hp_blocks > 0) {
		hugetlb_1g_reserve(pool_lo, hp_blocks);
		if (n_exc < 8) {
			exc[n_exc][0] = pool_lo;
			exc[n_exc][1] = pool_lo + (uint64_t)hp_blocks * HUGE_1G_SIZE;
			n_exc++;
		}
	}
	return n_exc;
}

/* Persistent log: keep its fixed RAM region away from the allocator. It must
 * survive this boot's use of memory or the next boot reads garbage. */
static int pmm_keep_pstore(uint64_t exc[8][2], int n_exc, uint64_t free_start)
{
	uint64_t ps_base, ps_size;
	if (pstore_region(free_start, &ps_base, &ps_size) == 0) {
		int hit = n_exc >= 8;
		for (int i = 0; i < n_exc; i++)
			hit |= ps_base < exc[i][1] && ps_base + ps_size > exc[i][0];
		if (hit) {
			kprintf(KERN_WARN "pstore: region lost to a reservation, no persistent log\n");
			pstore_cancel();
		} else {
			exc[n_exc][0] = ps_base;
			exc[n_exc][1] = ps_base + ps_size;
			n_exc++;
		}
	}
	return n_exc;
}

/* sort exclusions by start address (bubble sort) */
static void pmm_sort_exclusions(uint64_t exc[8][2], int n_exc)
{
	for (int i = 0; i < n_exc - 1; i++)
		for (int j = 0; j < n_exc - 1 - i; j++)
			if (exc[j][0] > exc[j+1][0]) {
				uint64_t t0 = exc[j][0], t1 = exc[j][1];
				exc[j][0] = exc[j+1][0]; exc[j][1] = exc[j+1][1];
				exc[j+1][0] = t0;        exc[j+1][1] = t1;
			}
}

/* Round-trip + liveness check on the top RAM page: PHYS_TO_VIRT/VIRT_TO_PHYS
 * must invert (catches a mis-set direct-map base, e.g. x86's text-vs-dmap
 * boundary), and the direct-map VA must actually resolve through the kernel
 * page tables — i.e. arch_map_high_memory really mapped the top of RAM. */
static void pmm_check_top(uint64_t max_limit)
{
	uint64_t top = (max_limit - PAGE_SIZE) & PAGE_MASK;
	uint64_t va  = PHYS_TO_VIRT(top);
	if (VIRT_TO_PHYS(va) != top)
		kprintf(KERN_ERR "mm: phys_to_virt round-trip failed for phys %p\n", (void *)top);
	uint64_t resolved = arch_vm_get_paddr(kernel_vm_space->root, va);
	if (resolved != top)
		kprintf(KERN_ERR "mm: top of ram phys %p not mapped (got %p)\n",
		        (void *)top, (void *)resolved);
}

/* The page map's place: 16 bytes for every page of memory (32 MB for 8 GB),
 * written before the allocator exists. The boot loader leaves the initramfs,
 * the device tree and its own block wherever the firmware's memory map had
 * room, often some MB behind the kernel, so the map takes the first place in RAM
 * that has none of them under it. */
struct _map_ctx { uint64_t lo, size, at; uint64_t (*exc)[2]; int n_exc; };
static void _pmm_map_fit(uint64_t b, uint64_t s, void *ud)
{
	struct _map_ctx *c = ud;
	uint64_t at = boot_fit(b, s, c->lo, c->size, c->exc, c->n_exc);
	if (at < c->at) c->at = at;
}

static void setup_physical_memory(uint64_t fb_phys, uint64_t fb_size,
                                  board_config_t *cfg)
{
	uint64_t start = ((uint64_t)&__kernel_phys_end + PAGE_SIZE - 1) & PAGE_MASK;

	struct _max_ctx mc = { cfg->mem_base + cfg->mem_size, 1 };
	board_foreach_mem_region(_pmm_max, &mc);
	uint64_t max_limit = mc.max;

	uint64_t exc[8][2] = {0};
	int n_exc = pmm_boot_exclusions(exc, fb_phys, fb_size, max_limit);
	pmm_sort_exclusions(exc, n_exc);

	/* Map high RAM (1GB huge pages, no buddy dep) before the page map or the
	 * buddy touches it */
	arch_map_high_memory(max_limit);

	struct _map_ctx map = { start, pmm_map_size(max_limit), BOOT_NOFIT, exc, n_exc };
	board_foreach_mem_region(_pmm_map_fit, &map);
	if (map.at == BOOT_NOFIT)
		kpanic("No free stretch of memory holds the page map.");
	kprintf(KERN_DEBUG "mm: page map 0x%llx-0x%llx\n",
	        (unsigned long long)map.at, (unsigned long long)(map.at + map.size));
	pmm_init(map.at, max_limit);
	exc[n_exc][0] = map.at;
	exc[n_exc][1] = map.at + map.size;
	n_exc++;

	n_exc = pmm_carve_1g_pool(exc, n_exc, map.at + map.size);
	n_exc = pmm_keep_pstore(exc, n_exc, start);
	pmm_sort_exclusions(exc, n_exc);

	pmm_check_top(max_limit);

	struct _pmm_ctx ac = { start, 0, (uint64_t)-1, {{{0}}}, n_exc, 0 };
	for (int i = 0; i < n_exc; i++) {
		ac.exc[i][0] = exc[i][0];
		ac.exc[i][1] = exc[i][1];
	}

	board_foreach_mem_region(_pmm_add, &ac);

	kprintf(KERN_INFO "mm: %d MB in %d regions\n",
	        (int)(ac.total_free >> 20), mc.n);
}


/* Read the command line from the device tree, then start the kernel log. */
static void boot_cmdline_and_log(int fdt_ok, fdt_info_t *fi, board_config_t *cfg)
{
	if (fdt_ok == 0) {
		uint32_t cl_len;
		const void *cl_val = fdt_get_prop("chosen", "bootargs", &cl_len);
		if (cl_val && cl_len > 0)
			cmdline_init((const char *)cl_val);
		klog_setup();
		kprintf(KERN_INFO "boot: ranix on %s, %d cores\n", fi->model, (int)fi->num_cpus);
	} else {
		klog_setup();
		kprintf(KERN_INFO "boot: ranix on %s\n", cfg->name);
	}
}

/* ranix.kbd=tr picks the Turkish keymap. */
static void keymap_from_cmdline(void)
{
	char kb[4];
	if (cmdline_get("ranix.kbd", kb, sizeof(kb)) && kb[0] == 't' && kb[1] == 'r')
		input_keymap = KEYMAP_TR;
}

/* "panic_test" on the kernel command line forces a fault so the branded
 * panic screen can be witnessed on real hardware (and in CI). An undefined
 * instruction traps on every board, independent of the memory map. */
static void panic_test_if_asked(void)
{
	if (cmdline_has("panic_test")) {
		arch_trap_undefined();
	}
}

/* The root ramfs and the fixed mount points under it. */
static void mount_early_filesystems(void)
{
	vfs_init();
	kprintf(KERN_INFO "hash: self-test %s\n", hash_selftest() == 0 ? "ok" : "FAILED");
	vfs_mount("/", "ramfs", NULL);
	vfs_mkdir("/dev",  0755);
	vfs_mkdir("/proc", 0555);
	vfs_mkdir("/tmp",  01777);
	{   /* sticky 1777 as on Linux, set directly so no umask can narrow it */
		vfs_dentry_t *t = vfs_dentry_resolve("/tmp");
		if (t && t->inode) t->inode->mode = (t->inode->mode & 0170000) | 01777;
	}
	vfs_mkdir("/mnt",  0755);
	vfs_mount("/proc", "proc",  NULL);
	vfs_mount("/dev",  "devfs", NULL);
	vfs_mkdir("/sys",  0555);
	vfs_mount("/sys",  "sysfs", NULL);
	vfs_mkdir("/run",  0755);
	/* POSIX shared memory (shm_open, sem_open, Python's multiprocessing,
	 * Chrome): a tmpfs on /dev/shm, as on Linux; /run/shm points there, as on
	 * Debian. */
	vfs_mount("/dev/shm", "tmpfs", NULL);
	vfs_symlink("/dev/shm", "/run/shm");
	/* cgroup2 hierarchy (pids controller). Canonical path is /sys/fs/cgroup;
	 * mounted here until sysfs exposes that mountpoint. */
	vfs_mkdir("/cgroup", 0755);
	vfs_mount("/cgroup", "cgroup2", NULL);
}

/* Auto-detect and mount first ext2/ext4 disk partition */
static void mount_first_disk(void)
{
	int ndev = block_device_count();
	for (int bi = 0; bi < ndev; bi++) {
		block_device_t *bd = block_device_get(bi);
		if (!bd) continue;
		block_probe_partitions(bd);   /* GPT first, else MBR */
	}
	/* Try mounting the first filesystem at /mnt. Partition slices
	 * (sda1, nvme0n1p1) are preferred over whole-disk
	 * devices so a partitioned boot disk wins /mnt over a bare
	 * secondary disk that also carries a filesystem. */
	int total = block_device_count();
	/* Booting beside another OS: leave its filesystems alone. */
	if (cmdline_has("ranix.noautomount") || cmdline_has("ranix.safe")) total = 0;
	/* root= names the system's disk: init mounts the rest from its fstab, as
	 * on Linux, and the root device is not taken for /mnt first */
	if (rootfs_wanted()) total = 0;
	int mounted = 0;
	for (int pass = 0; pass < 2 && !mounted; pass++)
	for (int bi = 0; bi < total; bi++) {
		block_device_t *bd = block_device_get(bi);
		/* A protected disk is not mounted at boot in any mode: mounting one is
		 * a decision for its owner, not a default. */
		if (!bd || bd->kernel_only || bd->ro) continue;
		/* a slice has a parent disk; its name says nothing since sda1 (no 'p') */
		int is_part = bd->parent != NULL;
		if ((pass == 0) != (is_part != 0)) continue;

		/* probe for ext2 magic before attempting mount */
		uint8_t sb_buf[1024];
		if (bd->read(bd, 2, sb_buf, 2) == 0) {
			uint16_t magic = *(uint16_t *)(sb_buf + 56); /* s_magic offset */
			if (magic == 0xEF53) {
				if (vfs_mount("/mnt", "ext2", bd) == 0) {
					kprintf(KERN_INFO "ext2: mounted /mnt (%s)\n", bd->name);
					mounted = 1; break;
				}
			}
		}
		/* not ext2 — try FAT (boot-sector 0x55AA + 512-byte sectors) */
		{
			uint8_t bpb[512];
			if (bd->read(bd, 0, bpb, 1) == 0 && bpb[510] == 0x55 && bpb[511] == 0xAA &&
			    (uint16_t)(bpb[11] | (bpb[12] << 8)) == 512) {
				if (vfs_mount("/mnt", "vfat", bd) == 0) {
					kprintf(KERN_INFO "fat: mounted /mnt (%s)\n", bd->name);
					mounted = 1; break;
				}
			}
		}
		/* not FAT — try ISO 9660 (PVD "CD001" at sector 16 = LBA 64) */
		{
			uint8_t pvd[512];
			if (bd->read(bd, 64, pvd, 1) == 0 && pvd[0] == 1 &&
			    pvd[1]=='C' && pvd[2]=='D' && pvd[3]=='0' && pvd[4]=='0' && pvd[5]=='1') {
				if (vfs_mount_flags("/mnt", "iso9660", bd, MS_RDONLY) == 0) {
					kprintf(KERN_INFO "iso9660: mounted /mnt (%s)\n", bd->name);
					mounted = 1; break;
				}
			}
		}
	}
}

/* Test images only: a direct call through the device's write pointer must meet
 * the gate as block_write does. The buffer is zeros, so a gate that failed here
 * would show on the image. */
static void disk_selftest_if_asked(void)
{
	if (cmdline_has("ranix.disk.selftest")) {
		static uint8_t zero[BLOCK_SIZE];
		for (int bi = 0; bi < block_device_count(); bi++) {
			block_device_t *bd = block_device_get(bi);
			if (!bd || !bd->ro || !bd->write) continue;
			kprintf(KERN_INFO "blockguard: %s direct=%d api=%d\n", bd->name,
			        bd->write(bd, 0, zero, 1), block_write(bd, 0, zero, 1));
		}
	}
}

/* A whole file into kmalloc'd memory; NULL if it cannot be read */
static uint8_t *read_whole(const char *path, size_t *len)
{
	vfs_stat_t st = {0};
	if (vfs_stat(path, &st) != 0 || st.size <= 0) return NULL;
	uint8_t *buf = kmalloc(st.size);
	if (!buf) return NULL;
	int fd = vfs_open(path, O_RDONLY, 0);
	if (fd < 0) { kfree(buf); return NULL; }
	ssize_t n = vfs_kread_fd(fd, buf, st.size);
	vfs_close(fd);
	if (n != (ssize_t)st.size) { kfree(buf); return NULL; }
	*len = st.size;
	return buf;
}

/* init as a script: "#!INTERPRETER [ONE ARGUMENT]" on its first line, run as
 * INTERPRETER [ARGUMENT] SCRIPT, as execve does for any program and Linux's
 * kernel_init for init. Before, only an ELF init ran and a script one stopped
 * the boot with "elf_load failed" (a busybox initramfs's /init, the modem).
 * 0 when it started, else a negative errno. */
static int start_init_script(const char *path, const uint8_t *buf, size_t len)
{
	char line[128];
	size_t n = 0;
	for (size_t i = 2; i < len && buf[i] != '\n' && n < sizeof line - 1; i++) line[n++] = (char)buf[i];
	line[n] = 0;
	char *interp = line;
	while (*interp == ' ' || *interp == '\t') interp++;
	char *arg = interp;
	while (*arg && *arg != ' ' && *arg != '\t') arg++;
	if (*arg) { *arg++ = 0; while (*arg == ' ' || *arg == '\t') arg++; }
	for (char *e = arg + strlen(arg); e > arg && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r'); ) *--e = 0;
	if (!*interp) { kprintf(KERN_ERR "init: %s: #! with no interpreter\n", path); return -ENOEXEC; }
	size_t ilen;
	uint8_t *ibuf = read_whole(interp, &ilen);
	if (!ibuf) { kprintf(KERN_ERR "init: %s: interpreter %s cannot be read\n", path, interp); return -ENOENT; }
	const char *argv[4] = { interp, *arg ? arg : path, *arg ? path : NULL, NULL };
	if (!cmdline_has("quiet"))
		kprintf(KERN_INFO "init: starting %s through %s\n", path, interp);
	pid_t pid = proc_exec_argv(interp, ibuf, ilen, argv, exec_first_stack);
	kfree(ibuf);
	return pid < 0 ? -ENOEXEC : 0;
}

/* Linux's run_init_process: 0 when path runs as PID 1, else a negative errno
 * (-ENOENT: no such file, the caller tries the next) */
static int run_init(const char *path)
{
	vfs_stat_t st = {0};
	if (vfs_stat(path, &st) != 0) return -ENOENT;
	if (S_ISDIR(st.mode)) return -EACCES;
	size_t len;
	uint8_t *buf = read_whole(path, &len);
	if (!buf) return -EIO;
	int r;
	if (len > 2 && buf[0] == '#' && buf[1] == '!') {
		r = start_init_script(path, buf, len);
	} else {
		if (!cmdline_has("quiet"))
			kprintf(KERN_INFO "init: starting %s\n", path);
		r = proc_exec_argv(path, buf, len, NULL, exec_first_stack) < 0 ? -ENOEXEC : 0;
	}
	kfree(buf);
	return r;
}

/* One init path that did not run, as a line for the panic screen. */
static void init_tried_note(const char *path, const char *where, int r)
{
	char line[160];
	kout_t o;
	kout_init(&o, line, sizeof line);
	kout_s(&o, "tried   ");
	kout_s(&o, path);
	kout_s(&o, where);
	kout_s(&o, r == -ENOENT ? ": not there" : r == -EACCES ? ": a directory" : ": cannot run, error ");
	if (r != -ENOENT && r != -EACCES) kout_i(&o, r);
	kpanic_note(line);
}

/* Start init (PID 1), in Linux's order (init/main.c kernel_init):
 *  1. rdinit= (default /init) when the initramfs has it: an initramfs that
 *     finds and mounts the real root itself;
 *  2. else root= (kernel/rootfs.c): the disk is mounted on / and init comes
 *     from it;
 *  3. init= if given, a stop if it cannot run;
 *  4. /sbin/init, /etc/init, /bin/init, /bin/sh, the first that runs. */
static void start_init(void)
{
	static const char *const defaults[] = { "/sbin/init", "/etc/init", "/bin/init", "/bin/sh" };
	static char msg[300];
	char path[256];
	if (!cmdline_get("rdinit", path, sizeof path) || !path[0])
		memcpy(path, "/init", 6);
	vfs_stat_t st;
	if (vfs_stat(path, &st) == 0) {
		int r = run_init(path);
		if (r == 0) return;
		kprintf(KERN_ERR "Failed to execute %s (error %d)\n", path, r);
		init_tried_note(path, " (initramfs)", r);
	} else {
		init_tried_note(path, " (initramfs)", -ENOENT);
		if (rootfs_wanted()) {
			rootfs_mount();
			kpanic_note("root    root= mounted on /, the paths below are on it");
		}
	}

	if (cmdline_get("init", path, sizeof path) && path[0]) {
		int r = run_init(path);
		if (r == 0) return;
		const char *pre = "Requested init ", *post = " failed (error ";
		size_t n = 0, l;
		l = strlen(pre);  memcpy(msg + n, pre, l);  n += l;
		l = strlen(path); memcpy(msg + n, path, l); n += l;
		l = strlen(post); memcpy(msg + n, post, l); n += l;
		char num[8];
		int k = 0, v = -r;
		do { num[k++] = (char)('0' + v % 10); v /= 10; } while (v && k < 7);
		msg[n++] = '-';
		while (k) msg[n++] = num[--k];
		msg[n++] = ')';
		msg[n++] = '.';
		msg[n] = '\0';
		initrd_panic_note();
		kpanic(msg);
	}
	for (size_t i = 0; i < sizeof defaults / sizeof defaults[0]; i++) {
		int r = run_init(defaults[i]);
		if (r == 0) return;
		if (r != -ENOENT)
			kprintf(KERN_ERR "Starting init: %s exists but couldn't execute it (error %d)\n", defaults[i], r);
		init_tried_note(defaults[i], "", r);
	}
	initrd_panic_note();
	kpanic_note("hint    init=PATH picks the program on the root file system,");
	kpanic_note("        rdinit=PATH the one in the initramfs");
	kpanic("No working init found.");
}

/* cpu0 after boot: run woken tasks, poll the network, sleep when idle. A task
 * the timer woke runs before the network poll, not after it: under a
 * hypervisor every device register read is a VM exit, and the poll cost the
 * woken task some hundred microseconds. The net_rx thread polls as well. */
static void boot_cpu_idle_loop(void)
{
	while (1) {
		/* Non-preemptible kernel: cpu0's idle yields voluntarily when a task
		 * became runnable here (irq_handler preempts only user space). */
		cpu_context_t *c = arch_get_cpu_ctx();
		if (c->need_resched) {
			sched_bsp_wake();
			c->need_resched = 0;
			yield();
			continue;
		}
		net_poll();
		if (!c->need_resched)
			sched_idle_wait(&c->need_resched, c->tick_slow);   /* checks and sleeps as one */
	}
}

void kernel_main(void)
{
	board_early_init();
	board_config_t *cfg = board_get_config();

	int fdt_ok = fdt_init((void *)_dtb_ptr);
	fdt_info_t *fi = fdt_get_info();

	global_fb_phys = 0;
	uint64_t fb_sz = 0;
	if (board_fb_alloc(&global_fb) == 0) {
		global_fb_phys = (uint64_t)global_fb.fb;
		fb_sz = global_fb.fb_size;
	}

	mmu_init();
	fdt_remap();
	arch_cpu_init();
	spin_diag_on = 1;

	atomic_selftest();
	spin_selftest();

	hung_task_selftest();

	boot_cmdline_and_log(fdt_ok, fi, cfg);

	setup_physical_memory(global_fb_phys, fb_sz, cfg);
	keymap_from_cmdline();
	pstore_attach();
	heap_init();

	/* framebuffer TTY needs kmalloc — init after heap */
	if (global_fb_phys) {
		/* write-combining (x86 PAT 1, set by arch_cpu_init above; Normal-NC on
		 * aarch64; uncached on mips32): it was uncached, every pixel a bus
		 * write, so a line of text took ~22 ms and a scroll ~160 ms, with
		 * interrupts off and the CPU kept (test_wakepreempt). Linux maps a
		 * firmware framebuffer write-combining too. */
		global_fb.fb = ioremap(global_fb_phys, fb_sz, VM_READ | VM_WRITE | VM_WC);
		fb_tty_init(&global_fb);
		splash_init(&global_fb);    /* quiet: the boot screen from this first frame */
		kprintf_set_fb();
		int cw = 0, ch = 0, cc = 0, cr = 0;
		fb_tty_get_font(&cw, &ch);
		fb_tty_get_size(&cc, &cr);
		kprintf(KERN_INFO "console: %ux%u framebuffer, %dx%d cells, font %dx%d\n",
		        global_fb.width, global_fb.height, cc, cr, cw, ch);
	}

	irq_init();
	board_irq_init();
	watchdog_init();   /* armed before anything below can stall the boot */

	panic_test_if_asked();

	csprng_init();
	fdt_take_rng_seed();
	mount_early_filesystems();
	initrd_init();
	WD_BOOT_PROGRESS();
	splash_progress(5);

	sched_init();
	mmu_null_guard_selftest();   /* the fault path needs the per-CPU task */
	
	/* idle process needs an fd table to use VFS during boot */
	process_t *idle = task_current();
	if (!idle->fds) idle->fds = fd_table_create();

	net_init();

	irq_enable();
	rtc_init();
	smp_init();
	arch_idle_init();
	buddy_init_percpu(smp_ncpus);   /* enable per-CPU order-0 page caches */
	watchdog_start();
	WD_BOOT_PROGRESS();
	splash_progress(10);
	board_drivers_register();
	wifi_hwsim_init();   /* virtual radios, when the command line asks for them */
	WD_BOOT_PROGRESS();
	splash_progress(25);
	net_dhcp_all();
	WD_BOOT_PROGRESS();
	splash_progress(30);
	fbdev_init();
	prof_init();                    /* /dev/prof, root only: the tick sampler (tests/bench.py BENCH_PROF) */
	drm_init();                     /* /dev/dri: KMS on the firmware's mode */
	thermal_guard_init();           /* package temperature limit until ACPI drives the fan */
	rescue_init();                  /* udp rescue channel + /dev/rescue (kernel/rescue.c) */
	claim_init();                   /* /dev/claim: visible resource claims (kernel/claim.c) */
	cgroup_events_init();           /* cgroup.events: populated changes reach inotify (kernel/cgroup.c) */
	swap_kswapd_start();            /* the memory keeper: swap drain, leak scan; reclaim once swap is on */
	mm_reclaim_ready = 1;           /* per-CPU areas exist: a failed allocation may reclaim (buddy.c) */
	heap_trace_init();              /* kfree's deep trail on test and trace kernels (heap.c) */
	input_core_init();
	uinput_init();                  /* /dev/uinput: devices made by programs (drivers/input/uinput.c) */
	tty_core_init();
	pty_init();
	vdso_init();

	mount_first_disk();
	zram_init();                    /* /dev/zram0, empty until sized (drivers/block/zram.c) */
	loop_init();                    /* /dev/loop0-7 and /dev/loop-control (drivers/block/loop.c) */

	disk_selftest_if_asked();

	WD_BOOT_PROGRESS();
	splash_progress(40);            /* init carries on: /proc/sys/kernel/ranix_splash */

	fb_tty_start();                 /* until here whoever wrote a line drew it: a boot that stops shows where */
	start_init();

	watchdog_boot_done();

	stack_check();
	boot_cpu_idle_loop();
}
