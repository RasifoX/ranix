// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* ranix-kexec KERNEL.elf [INITRAMFS] [COMMAND-LINE] [-e]
 *
 * Loads a Ranix kernel with kexec_load(2) and, with -e, starts it with
 * reboot(LINUX_REBOOT_CMD_KEXEC). The kernel's PT_LOAD segments go where the
 * ELF says (physical address; kseg0 addresses on MIPS are taken as such);
 * the initramfs follows the kernel, then a page with the command line, then
 * the MIPS boot arguments page ('RNXA' a0..a3: initramfs, its size, command
 * line, 'RNXB'), which the kernel passes in a0..a3. Nothing here knows a
 * board: every address comes from the ELF. */
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef SYS_kexec_load
#error "no kexec_load on this arch"
#endif

#define PG 4096u
#define ALIGN(x, a) (((x) + (a) - 1) & ~(uint64_t)((a) - 1))
struct seg { const void *buf; size_t bufsz; uintptr_t mem; size_t memsz; };

static void *slurp(const char *path, size_t *len)
{
	int fd = open(path, O_RDONLY);
	struct stat st;
	if (fd < 0 || fstat(fd, &st)) { perror(path); exit(1); }
	char *b = malloc((size_t)st.st_size + 1);
	size_t n = 0;
	while (b && n < (size_t)st.st_size) {
		ssize_t r = read(fd, b + n, (size_t)st.st_size - n);
		if (r <= 0) { perror(path); exit(1); }
		n += (size_t)r;
	}
	close(fd);
	*len = n;
	return b;
}

/* ELF fields in the file's own byte order: swapped only when it is not
 * this CPU's */
static int swap;
static uint32_t u32(const void *p) { uint32_t v; memcpy(&v, p, 4); return swap ? __builtin_bswap32(v) : v; }
static uint16_t u16(const void *p) { uint16_t v; memcpy(&v, p, 2); return swap ? (uint16_t)__builtin_bswap16(v) : v; }

static uint64_t phys(uint64_t a)
{
#if defined(__mips__)
	if (a >= 0x80000000u && a < 0xc0000000u) return a & 0x1fffffffu;   /* kseg0/kseg1 */
#endif
	return a;
}

int main(int argc, char **argv)
{
	int exec = 0, n = 0;
	const char *arg[3] = {0, 0, 0};
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-e")) exec = 1;
		else if (n < 3) arg[n++] = argv[i];
	}
	if (!arg[0]) { fprintf(stderr, "usage: ranix-kexec KERNEL.elf [INITRAMFS] [COMMAND-LINE] [-e]\n"); return 2; }
	size_t klen, rlen = 0;
	unsigned char *k = slurp(arg[0], &klen);
	char *rd = arg[1] ? slurp(arg[1], &rlen) : NULL;
	const char *cmd = arg[2] ? arg[2] : "";
	if (klen < 52 || memcmp(k, ELFMAG, 4) || k[EI_CLASS] != ELFCLASS32) { fprintf(stderr, "%s: not a 32-bit ELF\n", arg[0]); return 1; }
	int file_big = k[EI_DATA] == ELFDATA2MSB;
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
	swap = !file_big;
#else
	swap = file_big;
#endif
	uint32_t entry = u32(k + 24), phoff = u32(k + 28);
	uint16_t phentsize = u16(k + 42), phnum = u16(k + 44);

	/* the PT_LOADs as one image from the first page to the last: two of them
	 * can share a page, which two segments may not */
	uint64_t lo = ~0ull, end = 0;
	for (int i = 0; i < phnum; i++) {
		const unsigned char *ph = k + phoff + (size_t)i * phentsize;
		if (u32(ph) != PT_LOAD || !u32(ph + 20)) continue;
		uint64_t pa = phys(u32(ph + 12)), msz = u32(ph + 20);
		if (pa < lo) lo = pa;
		if (pa + msz > end) end = pa + msz;
	}
	if (!end) { fprintf(stderr, "%s: no loadable segment\n", arg[0]); return 1; }
	lo &= ~(uint64_t)(PG - 1);
	end = ALIGN(end, PG);
	unsigned char *img = calloc(1, (size_t)(end - lo));
	if (!img) { perror("calloc"); return 1; }
	for (int i = 0; i < phnum; i++) {
		const unsigned char *ph = k + phoff + (size_t)i * phentsize;
		if (u32(ph) != PT_LOAD || !u32(ph + 20)) continue;
		uint64_t pa = phys(u32(ph + 12)), off = u32(ph + 4), fsz = u32(ph + 16);
		if (off + fsz > klen) { fprintf(stderr, "%s: segment past the file\n", arg[0]); return 1; }
		memcpy(img + (pa - lo), k + off, (size_t)fsz);          /* the rest stays zero (bss) */
	}
	struct seg s[8];
	int ns = 0;
	s[ns].buf = img; s[ns].bufsz = (size_t)(end - lo); s[ns].mem = (uintptr_t)lo; s[ns].memsz = (size_t)(end - lo); ns++;
	uint64_t rd_at = ALIGN(end, 0x10000), cmd_at = ALIGN(rd_at + rlen, PG);
	if (rlen) { s[ns].buf = rd; s[ns].bufsz = rlen; s[ns].mem = (uintptr_t)rd_at; s[ns].memsz = (size_t)ALIGN(rlen, PG); ns++; }
	static char cmdpage[PG];
	snprintf(cmdpage, sizeof cmdpage, "%s", cmd);
	s[ns].buf = cmdpage; s[ns].bufsz = strlen(cmdpage) + 1; s[ns].mem = (uintptr_t)cmd_at; s[ns].memsz = PG; ns++;
	static uint32_t args[5];
	uint32_t kbase = entry & 0xe0000000u;              /* the entry's segment: where the kernel sees memory */
	args[0] = 0x524E5841u;                             /* 'RNXA' */
	args[1] = rlen ? kbase | (uint32_t)rd_at : 0;
	args[2] = (uint32_t)rlen;
	args[3] = kbase | (uint32_t)cmd_at;
	args[4] = 0x524E5842u;                             /* 'RNXB' */
	s[ns].buf = args; s[ns].bufsz = sizeof args; s[ns].mem = (uintptr_t)(cmd_at + PG); s[ns].memsz = PG; ns++;

	if (syscall(SYS_kexec_load, (unsigned long)entry, (unsigned long)ns, s, 0UL) < 0) {
		fprintf(stderr, "kexec_load: %s\n", strerror(errno));
		return 1;
	}
	printf("loaded: entry %08x, %d segments, kernel to %08llx, initramfs %zu bytes at %08llx\n",
	       entry, ns, (unsigned long long)s[0].mem, rlen, (unsigned long long)rd_at);
	if (!exec) return 0;
	fflush(stdout);
	sync();
	syscall(SYS_reboot, 0xfee1dead, 0x28121969, 0x45584543, NULL);
	fprintf(stderr, "reboot(KEXEC): %s\n", strerror(errno));
	return 1;
}
