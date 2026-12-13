/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * /dev/mem on a PC, as Linux x86 with STRICT_DEVMEM (devmem_is_allowed):
 * root maps the first megabyte whatever is there, page 0 (the real-mode
 * interrupt table) included, and the VGA ROM at 0xc0000 starts 55 aa;
 * RAM above it is refused with EPERM; a munmap and a second map read the
 * same bytes (the pages stay the machine's). Xorg's vesa driver maps
 * 0..1 MB to run the VGA BIOS: refused, it went on with a NULL pointer
 * and the server died with signal 11. Measured the same on Linux 5.15
 * (x86 only; elsewhere SKIP). FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

int main(void)
{
#if !defined(__x86_64__) && !defined(__i386__)
	printf("SKIP not a PC\nOK\n");
	return 0;
#else
	int bad = 0;
	int fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (fd < 0) { printf("FAIL open /dev/mem: %s\nFAIL\n", strerror(errno)); return 1; }
	unsigned char *lo = mmap(NULL, 0x100000, PROT_READ, MAP_SHARED, fd, 0);
	if (lo == MAP_FAILED) { printf("FAIL map of the first megabyte: %s\n", strerror(errno)); bad = 1; }
	else {
		unsigned char ivt[64];
		memcpy(ivt, lo, sizeof ivt);
		int rom = lo[0xc0000] == 0x55 && lo[0xc0001] == 0xaa;
		if (!rom) printf("note: no VGA option ROM signature at 0xc0000 (%02x %02x)\n", lo[0xc0000], lo[0xc0001]);
		munmap(lo, 0x100000);
		unsigned char *again = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
		if (again == MAP_FAILED) { printf("FAIL second map of page 0: %s\n", strerror(errno)); bad = 1; }
		else {
			if (memcmp(again, ivt, sizeof ivt)) { printf("FAIL page 0 changed after an unmap\n"); bad = 1; }
			munmap(again, 4096);
		}
	}
	/* 16 MB: RAM on any machine this runs on */
	void *ram = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0x1000000);
	if (ram != MAP_FAILED) { printf("FAIL RAM at 16 MB mapped\n"); bad = 1; munmap(ram, 4096); }
	else if (errno != EPERM) { printf("FAIL RAM at 16 MB: %s, want EPERM\n", strerror(errno)); bad = 1; }
	close(fd);
	printf("%s\n", bad ? "FAIL" : "OK");
	return bad;
#endif
}
