// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* kx: puts the next kernel in place on x86_64, under Linux and under Ranix.
 *
 *   kx [--check] --kernel FILE --sha256 HEX [--initrd FILE --initrd-sha256 HEX]
 *      --cmdline "..." [--no-screen]
 *   kx --status | --unload
 *
 * FILE is a Ranix ELF (multiboot2) or a Linux bzImage. It is read into memory
 * once, its SHA-256 compared there, laid out, and given to kexec_load(2); with
 * --check everything but kexec_load is done. kx never starts a kernel: that is
 * the init system's work, after it has stopped the services and unmounted
 * (systemctl kexec, which takes an image that is already loaded).
 *
 * As /usr/lib/systemd/system-shutdown/kx-guard it is the last look before the
 * switch: when a filesystem on a disk is still writable the image is dropped,
 * and reboot(KEXEC) has nothing to start.
 *
 * Build: gcc -Os -static -s -o kx tools/kx.c
 *
 * Written from the ELF, multiboot2 and Linux x86 boot protocol documents. */
#define _GNU_SOURCE
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef __x86_64__
#error "kx is for x86_64; the other arches have tools/ranix-kexec.c"
#endif

#define PG 4096ull
#define UP(x, a) (((uint64_t)(x) + (a) - 1) & ~((uint64_t)(a) - 1))
#define ARCH_FLAG ((unsigned long)EM_X86_64 << 16)
#define MAPMAX 128

static void die(const char *fmt, ...)
{
	va_list a;
	va_start(a, fmt);
	fputs("kx: ", stderr);
	vfprintf(stderr, fmt, a);
	fputc('\n', stderr);
	exit(1);
}

/* ---- files, and their SHA-256 (FIPS 180-4) ---- */

struct blob { uint8_t *p; size_t n; };

static struct blob slurp(const char *path, int must)
{
	struct blob b = { NULL, 0 };
	size_t cap = 0;
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		if (must) die("%s: %s", path, strerror(errno));
		return b;
	}
	for (;;) {
		if (b.n + 1 >= cap) {
			cap = cap ? cap * 2 : 65536;
			b.p = realloc(b.p, cap);
			if (!b.p) die("no memory for %s", path);
		}
		ssize_t r = read(fd, b.p + b.n, cap - b.n - 1);
		if (r < 0) die("%s: %s", path, strerror(errno));
		if (r == 0) break;
		b.n += (size_t)r;
	}
	close(fd);
	b.p[b.n] = 0;
	return b;
}

static uint32_t ror(uint32_t x, int n) { return x >> n | x << (32 - n); }

static void sha_block(uint32_t *h, const uint8_t *p, const uint32_t *k)
{
	uint32_t w[64], v[8];
	for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
	for (int i = 16; i < 64; i++)
		w[i] = w[i - 16] + w[i - 7] + (ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ w[i - 15] >> 3) +
		       (ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ w[i - 2] >> 10);
	memcpy(v, h, sizeof v);
	for (int i = 0; i < 64; i++) {
		uint32_t a = v[0], e = v[4];
		uint32_t t1 = v[7] + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & v[5]) ^ (~e & v[6])) + k[i] + w[i];
		uint32_t t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & v[1]) ^ (a & v[2]) ^ (v[1] & v[2]));
		memmove(v + 1, v, 7 * sizeof v[0]);
		v[4] += t1;
		v[0] = t1 + t2;
	}
	for (int i = 0; i < 8; i++) h[i] += v[i];
}

/* the constants are the first 32 bits of the fraction of the primes' square
 * and cube roots; computed, in integers */
static uint32_t root_frac(unsigned p, int cube)
{
	unsigned __int128 lo = 0, hi = (unsigned __int128)1 << 37, want = (unsigned __int128)p << (cube ? 96 : 64);
	while (hi - lo > 1) {
		unsigned __int128 m = (lo + hi) / 2;
		if ((cube ? m * m * m : m * m) <= want) lo = m;
		else hi = m;
	}
	return (uint32_t)lo;
}

static void sha256_hex(const struct blob *b, char *out)
{
	uint32_t k[64], h[8];
	int n = 0;
	for (unsigned p = 2; n < 64; p++) {
		unsigned d = 2;
		while (d * d <= p && p % d) d++;
		if (d * d <= p) continue;
		if (n < 8) h[n] = root_frac(p, 0);
		k[n++] = root_frac(p, 1);
	}
	size_t full = b->n / 64 * 64, rest = b->n - full, tl = rest < 56 ? 64 : 128;
	uint8_t tail[128] = { 0 };
	for (size_t i = 0; i < full; i += 64) sha_block(h, b->p + i, k);
	memcpy(tail, b->p + full, rest);
	tail[rest] = 0x80;
	for (int i = 0; i < 8; i++) tail[tl - 1 - (size_t)i] = (uint8_t)((uint64_t)b->n * 8 >> (8 * i));
	for (size_t i = 0; i < tl; i += 64) sha_block(h, tail + i, k);
	for (int i = 0; i < 8; i++) sprintf(out + 8 * i, "%08x", h[i]);
}

static struct blob load_checked(const char *path, const char *want)
{
	char got[65];
	if (!want || strlen(want) != 64) die("%s: its SHA-256 is needed (64 hex digits)", path);
	struct blob b = slurp(path, 1);
	sha256_hex(&b, got);
	if (strcasecmp(got, want)) die("%s is not the file you named: its SHA-256 is %s", path, got);
	return b;
}

/* ---- what the running system knows ---- */

struct range { uint64_t a, n; uint32_t type; };
static struct range map[MAPMAX];
static int nmap;

static uint64_t num_at(const char *fmt, int i)
{
	char path[96];
	snprintf(path, sizeof path, fmt, i);
	struct blob b = slurp(path, 1);
	uint64_t v = strtoull((char *)b.p, NULL, 0);
	free(b.p);
	return v;
}

static int by_start(const void *x, const void *y)
{
	const struct range *a = x, *b = y;
	return a->a < b->a ? -1 : a->a > b->a;
}

static void read_map(void)
{
	char path[96];
	for (int i = 0; ; i++) {
		snprintf(path, sizeof path, "/sys/firmware/memmap/%d/type", i);
		struct blob t = slurp(path, 0);
		if (!t.p) break;
		if (nmap == MAPMAX) die("more than %d entries in the firmware's memory map", MAPMAX);
		struct range *r = &map[nmap++];
		r->a = num_at("/sys/firmware/memmap/%d/start", i);
		r->n = num_at("/sys/firmware/memmap/%d/end", i) + 1 - r->a;
		const char *s = (char *)t.p;
		r->type = !strncmp(s, "System RAM", 10) ? 1 : !strncmp(s, "ACPI Tables", 11) ? 3 :
		          !strncmp(s, "ACPI Non-volatile", 17) ? 4 : !strncmp(s, "Unusable", 8) ? 5 : 2;
		free(t.p);
	}
	if (!nmap) die("no memory map in /sys/firmware/memmap");
	qsort(map, (size_t)nmap, sizeof map[0], by_start);
}

/* a..a+n is RAM and nothing else */
static int is_ram(uint64_t a, uint64_t n)
{
	uint64_t at = a;
	for (int i = 0; i < nmap; i++) {
		if (map[i].a >= a + n || map[i].a + map[i].n <= a) continue;
		if (map[i].type != 1 || map[i].a > at) return 0;
		if (map[i].a + map[i].n > at) at = map[i].a + map[i].n;
	}
	return at >= a + n;
}

static char own_cmdline[8192];

/* the value of NAME=0x... on the running kernel's command line, or 0 */
static uint64_t own_param(const char *name)
{
	size_t l = strlen(name);
	for (const char *p = own_cmdline; (p = strstr(p, name)); p += l)
		if ((p == own_cmdline || p[-1] == ' ') && p[l] == '=') return strtoull(p + l + 1, NULL, 0);
	return 0;
}

/* physical memory, read only; 0 when the kernel does not let us */
static int phys_read(uint64_t pa, void *to, size_t n)
{
	static int fd = -2;
	if (fd == -2) fd = open("/dev/mem", O_RDONLY | O_CLOEXEC);
	if (fd < 0) return 0;
	uint64_t base = pa & ~(PG - 1);
	size_t len = (size_t)UP(pa - base + n, PG);
	void *m = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, (off_t)base);
	if (m == MAP_FAILED) return 0;
	memcpy(to, (uint8_t *)m + (pa - base), n);
	munmap(m, len);
	return 1;
}

static int sum0(const uint8_t *p, size_t n)
{
	uint8_t s = 0;
	while (n--) s = (uint8_t)(s + *p++);
	return s == 0;
}

static uint8_t rsdp[36];
static size_t rsdp_len;
static uint64_t rsdp_at;

static int rsdp_take(uint64_t pa)
{
	uint8_t b[36];
	if (!pa || !phys_read(pa, b, 20) || memcmp(b, "RSD PTR ", 8) || !sum0(b, 20)) return 0;
	size_t n = 20;
	if (b[15] >= 2) {
		if (!phys_read(pa, b, 36) || !sum0(b, 36)) return 0;
		n = 36;
	}
	memcpy(rsdp, b, n);
	rsdp_len = n;
	rsdp_at = pa;
	return 1;
}

/* An address the firmware or an earlier kx named. Linux keeps /dev/mem off the
 * ACPI ranges (IO_STRICT_DEVMEM), so what cannot be read is believed when it
 * lies in one of them, and copied by the image's first code; a kernel that
 * finds no root pointer there says so. */
static int rsdp_named(uint64_t pa, size_t len)
{
	uint8_t b[8];
	if (rsdp_take(pa)) return 1;
	if (!pa || pa >> 32 || phys_read(pa, b, 8)) return 0;
	for (int i = 0; i < nmap; i++) {
		if (map[i].type < 2 || map[i].type > 4 || pa < map[i].a || pa + len > map[i].a + map[i].n) continue;
		rsdp_len = len;
		rsdp_at = pa;
		return 1;
	}
	return 0;
}

static int rsdp_scan(uint64_t a, uint64_t n)
{
	uint8_t *b = malloc(n);
	int ok = 0;
	if (b && phys_read(a, b, n))
		for (uint64_t i = 0; i + 20 <= n && !ok; i += 4)
			if (!memcmp(b + i, "RSD PTR ", 8)) ok = rsdp_take(a + i);
	free(b);
	return ok;
}

/* The ACPI root pointer where the firmware put it. A kernel started without
 * the firmware is not told by EFI any more, so its address goes along on every
 * command line (acpi_rsdp=, Linux's own parameter). */
static void find_rsdp(const struct blob *bp)
{
	uint64_t v = 0;
	if (rsdp_named(own_param("acpi_rsdp"), 36)) return;
	struct blob t = slurp("/sys/firmware/efi/systab", 0);
	const char *s = t.p ? strstr((char *)t.p, "ACPI20=") : NULL;
	size_t len = s ? 36 : 20;
	if (s) v = strtoull(s + 7, NULL, 0);
	else if (t.p && (s = strstr((char *)t.p, "ACPI="))) v = strtoull(s + 5, NULL, 0);
	free(t.p);
	if (rsdp_named(v, len)) return;
	if (bp->n >= 0x78) {
		memcpy(&v, bp->p + 0x70, 8);
		if (rsdp_named(v, 36)) return;
	}
	for (int i = 0; i < nmap; i++)
		if ((map[i].type == 3 || map[i].type == 4) && map[i].n <= 64u << 20 && rsdp_scan(map[i].a, map[i].n)) return;
	if (rsdp_scan(0xe0000, 0x20000)) return;
	die("no ACPI root pointer found (is /dev/mem there and open to root?)");
}

struct screen { int ok; uint64_t base; uint32_t w, h, pitch, bpp; uint8_t pos[4], size[4]; };
static struct screen scr;
static char scr_why[256], scr_drv[64], scr_mod[64], scr_dev[64];

/* the PCI function a..a+1 lies in: 1 and its name; drv says a driver has it */
static int pci_owner(uint64_t a, char *name, size_t cap, char *drv, size_t dcap)
{
	DIR *d = opendir("/sys/bus/pci/devices");
	struct dirent *e;
	int hit = 0;
	drv[0] = 0;
	while (d && !hit && (e = readdir(d))) {
		char path[320], link[256];
		if (e->d_name[0] == '.') continue;
		snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/resource", e->d_name);
		struct blob b = slurp(path, 0);
		char *line = (char *)b.p;
		for (int i = 0; line && i < 6; i++) {
			unsigned long long s = 0, t = 0;
			if (sscanf(line, "%llx %llx", &s, &t) == 2 && s && a >= s && a <= t) hit = 1;
			line = strchr(line, '\n');
			if (line) line++;
		}
		free(b.p);
		if (!hit) continue;
		snprintf(name, cap, "%.60s", e->d_name);
		snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/driver", e->d_name);
		ssize_t n = readlink(path, link, sizeof link - 1);
		if (n > 0) {
			link[n] = 0;
			const char *l = strrchr(link, '/');
			snprintf(drv, dcap, "%.60s", l ? l + 1 : link);
		}
	}
	if (d) closedir(d);
	return hit;
}

/* The firmware's framebuffer goes along only while it is what the display
 * shows: once a driver has the display (i915, bochs, ...) its mode, its memory
 * or its power are that driver's, and the driver takes them down when it goes. */
static void find_screen(const struct blob *bp)
{
	char dev[64] = "", drv[64];
	if (bp->n >= 0x40) {                       /* Linux: what its boot loader said */
		const uint8_t *s = bp->p;
		uint16_t w, h, d, p;
		uint32_t lo, hi, cap;
		memcpy(&w, s + 0x12, 2); memcpy(&h, s + 0x14, 2); memcpy(&d, s + 0x16, 2); memcpy(&p, s + 0x24, 2);
		memcpy(&lo, s + 0x18, 4); memcpy(&cap, s + 0x36, 4); memcpy(&hi, s + 0x3a, 4);
		if (s[0x0f] != 0x70 && s[0x0f] != 0x23) { strcpy(scr_why, "the boot loader left no framebuffer"); return; }
		scr.base = lo | (cap & 2 ? (uint64_t)hi << 32 : 0);
		scr.w = w; scr.h = h; scr.bpp = d; scr.pitch = p;
		for (int i = 0; i < 4; i++) { scr.size[i] = s[0x26 + 2 * i]; scr.pos[i] = s[0x27 + 2 * i]; }
	} else {                                   /* Ranix */
		struct fb_fix_screeninfo f;
		struct fb_var_screeninfo v;
		int fd = open("/dev/fb0", O_RDONLY | O_CLOEXEC);
		if (fd < 0 || ioctl(fd, FBIOGET_FSCREENINFO, &f) || ioctl(fd, FBIOGET_VSCREENINFO, &v)) {
			strcpy(scr_why, "no framebuffer");
			if (fd >= 0) close(fd);
			return;
		}
		close(fd);
		scr.base = f.smem_start; scr.w = v.xres; scr.h = v.yres; scr.bpp = v.bits_per_pixel; scr.pitch = f.line_length;
		const struct fb_bitfield *b[4] = { &v.red, &v.green, &v.blue, &v.transp };
		for (int i = 0; i < 4; i++) { scr.size[i] = (uint8_t)b[i]->length; scr.pos[i] = (uint8_t)b[i]->offset; }
	}
	if (!scr.base || !scr.w || !scr.h || (uint64_t)scr.w * ((scr.bpp + 7) / 8) > scr.pitch) {
		strcpy(scr_why, "its description does not make sense");
		return;
	}
	if (pci_owner(scr.base, dev, sizeof dev, drv, sizeof drv) && drv[0]) {
		char path[160], link[256];
		snprintf(scr_why, sizeof scr_why, "the driver %s has the display %s", drv, dev);
		snprintf(scr_drv, sizeof scr_drv, "%s", drv);
		snprintf(scr_dev, sizeof scr_dev, "%s", dev);
		snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/driver/module", dev);
		ssize_t n = readlink(path, link, sizeof link - 1);
		if (n > 0) {                           /* a driver built in has none to keep off */
			link[n] = 0;
			const char *l = strrchr(link, '/');
			snprintf(scr_mod, sizeof scr_mod, "%.60s", l ? l + 1 : link);
		}
		return;
	}
	scr.ok = 1;
}

/* what becomes of the picture, in words, before anything is loaded */
static void tell_screen(void)
{
	if (scr.ok) {
		printf("kx: the picture stays: %ux%u, %u bits, at 0x%llx\n", scr.w, scr.h, scr.bpp, (unsigned long long)scr.base);
		return;
	}
	if (!scr_drv[0]) {
		printf("kx: NO PICTURE to hand on: %s\n", scr_why);
		return;
	}
	printf("kx: THE PICTURE WILL BE LOST. The driver %s has the display %s, and what it shows ends\n"
	       "kx:   with this kernel. The next kernel starts with a black screen, which stays black until\n"
	       "kx:   it has a driver of its own for this display.\n", scr_drv, scr_dev);
	if (scr_mod[0]) {
		int intel = !strcmp(scr_mod, "i915") || !strcmp(scr_mod, "xe");
		printf("kx:   To keep the picture, start this kernel with module_blacklist=%s, so that the\n"
		       "kx:   firmware's framebuffer stays in use.\n", intel ? "i915,xe" : scr_mod);
	}
}

/* ---- the next kernel ---- */

struct seg { const void *buf; size_t bufsz; uintptr_t mem; size_t memsz; };
static struct seg segs[8];
static int nsegs;
static uint64_t keep_a, keep_n;           /* the new kernel's own place */

static void add_seg(const void *buf, uint64_t n, uint64_t mem, uint64_t memsz, const char *what)
{
	if (!is_ram(mem, memsz)) die("%s: 0x%llx..0x%llx is not all RAM", what, (unsigned long long)mem, (unsigned long long)(mem + memsz));
	segs[nsegs++] = (struct seg){ buf, n, mem, memsz };
	printf("kx: %-10s 0x%09llx..0x%09llx (%llu bytes)\n", what, (unsigned long long)mem, (unsigned long long)(mem + memsz),
	       (unsigned long long)n);
}

/* n bytes of RAM, as high as they fit below limit, off everything placed */
static uint64_t place(uint64_t n, uint64_t limit)
{
	n = UP(n, PG);
	for (int i = nmap - 1; i >= 0; i--) {
		if (map[i].type != 1) continue;
		uint64_t end = map[i].a + map[i].n;
		if (end > limit) end = limit;
		end &= ~(PG - 1);
		while (end >= n && end - n >= map[i].a && end - n >= 1u << 20) {
			uint64_t a = end - n, next = end - n + 1;
			if (a < keep_a + keep_n && keep_a < end) next = keep_a;
			for (int s = 0; s < nsegs; s++)
				if (a < segs[s].mem + segs[s].memsz && segs[s].mem < end) next = segs[s].mem;
			if (next == a + 1 && !is_ram(a, n)) next = end - PG;
			if (next == a + 1) return a;
			end = next & ~(PG - 1);
		}
	}
	die("no %llu bytes of free RAM below 0x%llx", (unsigned long long)n, (unsigned long long)limit);
	return 0;
}

/* The first code of the image, entered in 64-bit mode on an identity map. It
 * makes the state the kernel's boot protocol asks for. One page; the fields
 * behind it are filled in here. GDT: 8 = 32-bit code, 0x10 = 64-bit code,
 * 0x18 = data (Linux's __BOOT_CS and __BOOT_DS). */
extern const uint8_t t_start[], t_multiboot[], t_linux[], t_entry[], t_arg[], t_copy[], t_end[];
__asm__(
".pushsection .rodata\n.balign 16\n"
"t_start:\n"
"t_multiboot:\n"
"	mov $1, %ebp\n"
"	jmp 1f\n"
"t_linux:\n"
"	xor %ebp, %ebp\n"
"1:	cli\n	cld\n"
"	lea t_stack(%rip), %rsp\n"
"	lea t_gdt(%rip), %rax\n"
"	mov %rax, t_gdtr+2(%rip)\n"
"	lgdt t_gdtr(%rip)\n"
"	mov $0x18, %eax\n"
"	mov %eax, %ds\n	mov %eax, %es\n	mov %eax, %ss\n	mov %eax, %fs\n	mov %eax, %gs\n"
"	push $0\n	popfq\n"
"	mov t_entry(%rip), %rdi\n"
"	mov t_arg(%rip), %rsi\n"
"	test %ebp, %ebp\n"
"	jnz 2f\n"
"	pushq $0x10\n"
"	push %rdi\n"
"	xor %eax, %eax\n	xor %ebx, %ebx\n	xor %ecx, %ecx\n	xor %edx, %edx\n	xor %edi, %edi\n"
"	lretq\n"
"2:	mov %rsi, %rbx\n"
"	pushq t_copy+16(%rip)\n	pushq t_copy+8(%rip)\n	pushq t_copy(%rip)\n"
"	pushq $0x08\n"
"	lea 3f(%rip), %rax\n"
"	push %rax\n"
"	lretq\n"
".code32\n"
"3:	mov $0x11, %eax\n"                 /* PE and ET: paging off */
"	mov %eax, %cr0\n"
"	xor %eax, %eax\n"
"	mov %eax, %cr3\n"
"	mov %eax, %cr4\n"
"	mov $0xc0000080, %ecx\n"
"	rdmsr\n"
"	and $~0x100, %eax\n"               /* EFER.LME */
"	wrmsr\n"
"	mov %edi, %ebp\n"
"	mov (%esp), %esi\n	mov 8(%esp), %edi\n	mov 16(%esp), %ecx\n"
"	rep movsb\n"                       /* the ACPI root pointer, into its tag */
"	mov $0x36d76289, %eax\n"
"	xor %edi, %edi\n	xor %edx, %edx\n	xor %esi, %esi\n\n"
"	jmp *%ebp\n"
".code64\n"
".balign 8\n"
"t_gdt:	.quad 0, 0x00cf9b000000ffff, 0x00af9b000000ffff, 0x00cf93000000ffff\n"
"t_gdtr:	.word 31\n	.quad 0\n"
".balign 8\n"
"t_entry:	.quad 0\n"
"t_arg:	.quad 0\n"
"t_copy:	.quad 0, 0, 0\n"              /* from, to, bytes */
"	.fill 64, 1, 0\n"
"t_stack:\n"
"t_end:\n"
".popsection\n");

static unsigned long entry_of(uint8_t *page, uint64_t page_pa, int multiboot, uint64_t entry, uint64_t arg)
{
	memcpy(page, t_start, (size_t)(t_end - t_start));
	memcpy(page + (t_entry - t_start), &entry, 8);
	memcpy(page + (t_arg - t_start), &arg, 8);
	return page_pa + (uint64_t)((multiboot ? t_multiboot : t_linux) - t_start);
}

/* the caller's command line with what the next kernel cannot find out itself */
static char *full_cmdline(const char *user)
{
	char *out = malloc(strlen(user) + 128), *o = out;
	for (const char *p = user; *p; ) {           /* an older acpi_rsdp= or kx.efi= goes */
		const char *e = strchrnul(p, ' ');
		if (strncmp(p, "acpi_rsdp=", 10) && strncmp(p, "kx.efi=", 7) && e > p) {
			memcpy(o, p, (size_t)(e - p));
			o += e - p;
			*o++ = ' ';
		}
		p = *e ? e + 1 : e;
	}
	o += sprintf(o, "acpi_rsdp=0x%llx", (unsigned long long)rsdp_at);
	if (access("/sys/firmware/efi", F_OK) == 0 || own_param("kx.efi")) sprintf(o, " kx.efi=64");
	return out;
}

static uint8_t *tag(uint8_t *at, uint32_t type, uint32_t size)
{
	memcpy(at, &type, 4);
	memcpy(at + 4, &size, 4);
	return at + 8;
}

static void check_mb2_header(const struct blob *k)
{
	size_t lim = k->n < 32768 ? k->n : 32768;
	for (size_t i = 0; i + 16 <= lim; i += 8) {
		uint32_t h[4];
		memcpy(h, k->p + i, 16);
		if (h[0] != 0xe85250d6 || h[0] + h[1] + h[2] + h[3]) continue;
		if (h[1] != 0) die("the multiboot2 header asks for arch %u, not 32-bit x86", h[1]);
		if (h[2] < 16 || h[2] > lim - i) die("the multiboot2 header runs past the first 32 KB");
		for (size_t t = i + 16; t + 8 <= i + h[2]; ) {
			uint16_t type, flags;
			uint32_t size;
			memcpy(&type, k->p + t, 2); memcpy(&flags, k->p + t + 2, 2); memcpy(&size, k->p + t + 4, 4);
			if (type == 0) return;
			if (size < 8) die("a broken tag in the multiboot2 header");
			if (type != 4 && type != 5 && type != 6 && !(flags & 1))
				die("the kernel requires multiboot2 header tag %u, which kx does not know", type);
			t += UP(size, 8);
		}
		die("the multiboot2 header has no end tag");
	}
	die("an x86_64 ELF without a multiboot2 header: not a kernel kx can start");
}

static unsigned long lay_out_ranix(const struct blob *k, const struct blob *rd, const char *user)
{
	Elf64_Ehdr e;
	if (k->n < sizeof e) die("a cut ELF");
	memcpy(&e, k->p, sizeof e);
	if (e.e_ident[EI_CLASS] != ELFCLASS64 || e.e_machine != EM_X86_64 || e.e_type != ET_EXEC || e.e_phentsize != sizeof(Elf64_Phdr))
		die("not a 64-bit x86_64 executable ELF");
	check_mb2_header(k);
	uint64_t lo = ~0ull, hi = 0;
	for (int pass = 0; pass < 2; pass++) {
		static uint8_t *img;
		if (pass) {
			lo &= ~(PG - 1);
			hi = UP(hi, PG);
			if (lo >= hi || hi > 1ull << 30) die("the ELF's segments are not below 1 GB");
			img = calloc(1, hi - lo);
			if (!img) die("no memory");
		}
		for (int i = 0; i < e.e_phnum; i++) {
			Elf64_Phdr p;
			if (e.e_phoff > k->n || k->n - e.e_phoff < (uint64_t)(i + 1) * sizeof p) die("a cut ELF");
			memcpy(&p, k->p + e.e_phoff + (uint64_t)i * sizeof p, sizeof p);
			if (p.p_type != PT_LOAD || !p.p_memsz) continue;
			if (p.p_filesz > p.p_memsz || p.p_offset > k->n || p.p_filesz > k->n - p.p_offset || p.p_paddr + p.p_memsz < p.p_paddr)
				die("ELF segment %d is broken", i);
			if (pass) memcpy(img + (p.p_paddr - lo), k->p + p.p_offset, p.p_filesz);
			else {
				if (p.p_paddr < lo) lo = p.p_paddr;
				if (p.p_paddr + p.p_memsz > hi) hi = p.p_paddr + p.p_memsz;
			}
		}
		if (pass) {
			if (e.e_entry < lo || e.e_entry >= hi) die("the entry point is outside the kernel");
			keep_a = lo;
			keep_n = hi - lo;
			add_seg(img, hi - lo, lo, hi - lo, "kernel");
		}
	}
	uint64_t rd_at = 0;
	if (rd->n) {
		rd_at = place(rd->n, 1ull << 32);
		add_seg(rd->p, rd->n, rd_at, UP(rd->n, PG), "initrd");
	}
	char *cmd = full_cmdline(user);
	size_t cl = strlen(cmd) + 1;
	uint64_t room = UP(PG + 1024 + cl + (uint64_t)nmap * 24, PG);
	uint8_t *pages = calloc(1, room), *info = pages + PG, *t = info + 8, *b;
	uint64_t at = place(room, 1ull << 32);
	b = tag(t, 1, (uint32_t)(8 + cl));
	memcpy(b, cmd, cl);
	t += UP(8 + cl, 8);
	if (rd->n) {
		uint32_t m[2] = { (uint32_t)rd_at, (uint32_t)(rd_at + rd->n) };
		b = tag(t, 3, 17);
		memcpy(b, m, 8);
		t += 24;
	}
	b = tag(t, 6, 16 + 24 * (uint32_t)nmap);
	uint32_t ev[2] = { 24, 0 };
	memcpy(b, ev, 8);
	for (int i = 0; i < nmap; i++) {
		memcpy(b + 8 + 24 * i, &map[i].a, 8);
		memcpy(b + 16 + 24 * i, &map[i].n, 8);
		memcpy(b + 24 + 24 * i, &map[i].type, 4);
	}
	t += 16 + 24 * nmap;
	if (scr.ok) {
		b = tag(t, 8, 38);
		memcpy(b, &scr.base, 8); memcpy(b + 8, &scr.pitch, 4); memcpy(b + 12, &scr.w, 4); memcpy(b + 16, &scr.h, 4);
		b[20] = (uint8_t)scr.bpp;
		b[21] = 1;                             /* direct RGB */
		for (int i = 0; i < 3; i++) { b[24 + 2 * i] = scr.pos[i]; b[25 + 2 * i] = scr.size[i]; }
		t += 40;
	}
	b = tag(t, rsdp_len == 36 ? 15 : 14, (uint32_t)(8 + rsdp_len));
	memcpy(b, rsdp, rsdp_len);
	uint64_t copy[3] = { rsdp_at, at + (uint64_t)(b - pages), rsdp_len };
	t += UP(8 + rsdp_len, 8);
	if (strstr(cmd, " kx.efi=64")) {               /* the firmware is EFI; its map is not handed on */
		uint32_t dv[2] = { 48, 1 };
		b = tag(t, 17, 16);
		memcpy(b, dv, 8);
		t += 16;
	}
	tag(t, 0, 8);
	t += 8;
	uint32_t total = (uint32_t)(t - info);
	memcpy(info, &total, 4);
	unsigned long ent = entry_of(pages, at, 1, e.e_entry, at + PG);
	memcpy(pages + (t_copy - t_start), copy, sizeof copy);
	add_seg(pages, room, at, room, "start");
	printf("kx: command line: %s\n", cmd);
	return ent;
}

static uint32_t le(const uint8_t *p, int n)
{
	uint32_t v = 0;
	memcpy(&v, p, (size_t)n);
	return v;
}

static unsigned long lay_out_linux(const struct blob *k, const struct blob *rd, const char *user)
{
	const uint8_t *p = k->p;
	unsigned ver = le(p + 0x206, 2);
	if (ver < 0x20c) die("a bzImage of boot protocol %u.%02u; 2.12 or later is needed", ver >> 8, ver & 255);
	if (!(p[0x211] & 1)) die("not a bzImage (its kernel does not load high)");
	if (!(le(p + 0x236, 2) & 1)) die("this bzImage has no 64-bit entry");
	uint64_t setup = ((p[0x1f1] ? p[0x1f1] : 4) + 1) * 512ull, body = (uint64_t)le(p + 0x1f4, 4) * 16;
	if (setup >= k->n || body < 0x400 || body > UP(k->n - setup, 16)) die("a cut bzImage");
	if (body > k->n - setup) body = k->n - setup;
	uint64_t align = le(p + 0x230, 4), pref, need = UP(le(p + 0x260, 4), PG);
	memcpy(&pref, p + 0x258, 8);
	if (need < body) need = UP(body, PG);
	uint64_t at = pref;
	if (!is_ram(at, need)) {
		if (!p[0x234] || !align || (align & (align - 1))) die("RAM at 0x%llx is taken and this kernel cannot move", (unsigned long long)pref);
		for (at = UP(16u << 20, align); at + need < 1ull << 32 && !is_ram(at, need); at += align) ;
		if (at + need >= 1ull << 32) die("no place for the kernel");
	}
	keep_a = at;
	keep_n = need;
	/* all of init_size, not the file's bytes only: the kernel unpacks itself
	 * there, over whatever the kernel before left, its page tables included */
	add_seg(p + setup, body, at, need, "kernel");
	uint64_t top = (uint64_t)le(p + 0x22c, 4) + 1, rd_at = 0;
	if (rd->n) {
		rd_at = place(rd->n, top);
		add_seg(rd->p, rd->n, rd_at, UP(rd->n, PG), "initrd");
	}
	char *cmd = full_cmdline(user);
	size_t cl = strlen(cmd) + 1;
	if (cl - 1 > le(p + 0x238, 4)) die("the command line is longer than this kernel takes (%u)", le(p + 0x238, 4));
	uint64_t room = UP(2 * PG + cl, PG), sp = place(room, top);
	uint8_t *pages = calloc(1, room), *z = pages + PG;
	memcpy(pages + 2 * PG, cmd, cl);
	uint32_t hdr_end = 0x202u + p[0x201];
	if (hdr_end > 0x290) hdr_end = 0x290;
	memcpy(z + 0x1f1, p + 0x1f1, hdr_end - 0x1f1);
	z[0x210] = 0xff;                               /* a loader without a number */
	uint32_t v = (uint32_t)rd_at;
	memcpy(z + 0x218, &v, 4);
	v = (uint32_t)rd->n;
	memcpy(z + 0x21c, &v, 4);
	v = (uint32_t)(sp + 2 * PG);
	memcpy(z + 0x228, &v, 4);
	memset(z + 0x250, 0, 8);                       /* setup_data */
	memcpy(z + 0x70, &rsdp_at, 8);
	z[0x1e8] = (uint8_t)nmap;
	for (int i = 0; i < nmap; i++) {
		memcpy(z + 0x2d0 + 20 * i, &map[i].a, 8);
		memcpy(z + 0x2d8 + 20 * i, &map[i].n, 8);
		memcpy(z + 0x2e0 + 20 * i, &map[i].type, 4);
	}
	if (scr.ok) {
		uint32_t lo = (uint32_t)scr.base, hi = (uint32_t)(scr.base >> 32), size = scr.pitch * scr.h, cap = hi ? 2 : 0;
		uint16_t w = (uint16_t)scr.w, h = (uint16_t)scr.h, d = (uint16_t)scr.bpp, l = (uint16_t)scr.pitch, one = 1;
		z[0x0f] = 0x70;                        /* a framebuffer from EFI: size in bytes */
		memcpy(z + 0x12, &w, 2); memcpy(z + 0x14, &h, 2); memcpy(z + 0x16, &d, 2); memcpy(z + 0x24, &l, 2);
		memcpy(z + 0x18, &lo, 4); memcpy(z + 0x1c, &size, 4); memcpy(z + 0x32, &one, 2);
		memcpy(z + 0x36, &cap, 4); memcpy(z + 0x3a, &hi, 4);
		for (int i = 0; i < 4; i++) { z[0x26 + 2 * i] = scr.size[i]; z[0x27 + 2 * i] = scr.pos[i]; }
	}
	unsigned long ent = entry_of(pages, sp, 0, at + 0x200, sp + PG);
	add_seg(pages, room, sp, room, "start");
	printf("kx: command line: %s\n", cmd);
	return ent;
}

/* ---- */

static int loaded(void)
{
	struct blob b = slurp("/sys/kernel/kexec_loaded", 0);
	return b.p ? b.p[0] == '1' : -1;
}

static int unload(void) { return (int)syscall(SYS_kexec_load, 0, 0, NULL, ARCH_FLAG); }

static void kmsg(const char *s)
{
	int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	if (fd >= 0 && write(fd, s, strlen(s)) < 0) { }
	if (fd >= 0) close(fd);
	fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);   /* the log's own way there may be quiet */
	if (fd >= 0 && write(fd, s + 3, strlen(s + 3)) < 0) { }
	if (fd >= 0) close(fd);
}

/* One line of mountinfo: 1 when it is, or may be, a disk that can be written.
 * A disk has a major number; btrfs, zfs and bcachefs have none of their own. A
 * line that cannot be read counts as writable. Fields are one space apart, and
 * a source may be empty. */
static int may_write(char *line, char **where, char **src)
{
	char *f[5], *g[3], *s = strstr(line, " - "), *at = line;
	*where = *src = "?";
	line[strcspn(line, "\n")] = 0;
	if (!s) return 1;
	*s = 0;
	for (int i = 0; i < 5; i++) if (!(f[i] = strsep(&at, " "))) return 1;
	*where = f[4];
	at = s + 3;
	for (int i = 0; i < 3; i++) if (!(g[i] = strsep(&at, " "))) return 1;
	*src = g[1];
	if (!strncmp(g[2], "ro", 2) && (!g[2][2] || g[2][2] == ',')) return 0;
	return strncmp(f[2], "0:", 2) || g[1][0] == '/' || !strcmp(g[0], "btrfs") || !strcmp(g[0], "zfs") || !strcmp(g[0], "bcachefs");
}

/* systemd-shutdown runs this after its last unmount, with the verb as $1 */
static int guard(const char *verb)
{
	char *line = NULL, *where, *src, msg[512];
	size_t cap = 0;
	int bad = 0, n = 0;
	if (strcmp(verb, "kexec")) return 0;
	FILE *f = fopen("/proc/self/mountinfo", "re");
	while (f && getline(&line, &cap, f) > 0) {
		n++;
		if (!may_write(line, &where, &src)) continue;
		snprintf(msg, sizeof msg, "<3>kx-guard: %.200s (%.200s) is still writable\n", where, src);
		kmsg(msg);
		bad = 1;
	}
	if (!f || ferror(f) || !n) bad = 1, kmsg("<3>kx-guard: the mounts cannot be read\n");
	if (f) fclose(f);
	if (!bad) { kmsg("<6>kx-guard: no disk is writable any more, the switch may go on\n"); return 0; }
	for (int i = 0; i < 50 && unload(); i++) usleep(100000);
	kmsg(loaded() == 0 ? "<3>kx-guard: the next kernel is dropped, no switch\n" :
	                     "<3>kx-guard: THE NEXT KERNEL COULD NOT BE DROPPED\n");
	return 1;
}

int main(int argc, char **argv)
{
	const char *kernel = NULL, *ksum = NULL, *initrd = NULL, *isum = NULL, *cmd = NULL, *me = strrchr(argv[0], '/');
	int check = 0, screen = 1;
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (!strcmp(me ? me + 1 : argv[0], "kx-guard")) return guard(argc > 1 ? argv[1] : "");
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
		if (!strcmp(a, "--check")) { check = 1; continue; }
		if (!strcmp(a, "--no-screen")) { screen = 0; continue; }
		if (!strcmp(a, "--status")) { printf("kexec_loaded %d\n", loaded()); return 0; }
		if (!strcmp(a, "--unload")) {
			if (unload()) die("kexec_load: %s", strerror(errno));
			return 0;
		}
		const char **to = !strcmp(a, "--kernel") ? &kernel : !strcmp(a, "--sha256") ? &ksum : !strcmp(a, "--initrd") ? &initrd :
		                  !strcmp(a, "--initrd-sha256") ? &isum : !strcmp(a, "--cmdline") ? &cmd : NULL;
		if (!to || !v) die("%s: see the head of kx.c for the usage", a);
		*to = v;
		i++;
	}
	if (!kernel || !cmd) die("--kernel, --sha256 and --cmdline are needed");
	struct blob own = slurp("/proc/cmdline", 1), bp = slurp("/sys/kernel/boot_params/data", 0), rd = { NULL, 0 };
	snprintf(own_cmdline, sizeof own_cmdline, "%s", (char *)own.p);
	struct blob k = load_checked(kernel, ksum);
	if (initrd) rd = load_checked(initrd, isum);
	read_map();
	find_rsdp(&bp);
	if (screen) find_screen(&bp);
	else strcpy(scr_why, "--no-screen");
	printf("kx: %s: %zu bytes, %d map entries, ACPI at 0x%llx\n", kernel, k.n, nmap, (unsigned long long)rsdp_at);
	tell_screen();
	unsigned long entry;
	if (k.n > 64 && !memcmp(k.p, ELFMAG, SELFMAG)) entry = lay_out_ranix(&k, &rd, cmd);
	else if (k.n > 0x400 && k.p[0x1fe] == 0x55 && k.p[0x1ff] == 0xaa && !memcmp(k.p + 0x202, "HdrS", 4)) entry = lay_out_linux(&k, &rd, cmd);
	else die("%s is neither a multiboot2 ELF nor a Linux bzImage", kernel);
	if (check) { puts("kx: checked, nothing loaded (--check)"); return 0; }
	if (syscall(SYS_kexec_load, entry, (unsigned long)nsegs, segs, ARCH_FLAG)) die("kexec_load: %s", strerror(errno));
	if (loaded() != 1) die("kexec_load said yes, but /sys/kernel/kexec_loaded does not say 1");
	puts("kx: loaded; systemctl kexec starts it");
	return 0;
}
