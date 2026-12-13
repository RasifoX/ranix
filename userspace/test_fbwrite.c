/* SPDX-License-Identifier: EUPL-1.2 */
/* /dev/fb0 takes read(), write() and lseek() as Linux's fb_read/fb_write:
 * what is written at an offset is in the mapped pixels there and reads back,
 * a write running over the end is cut at it, one starting past the end is
 * EFBIG, and at the end a read returns 0. fbDOOM draws with lseek+write.
 * The console is kept off the screen meanwhile (KD_GRAPHICS).
 * Needs /dev/fb0; without one it says so on stderr and passes. Prints OK. */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define KDSETMODE 0x4B3A
#define FBIOGET_FSCREENINFO 0x4602

struct fix_info {
	char id[16];
	unsigned long smem_start;
	uint32_t smem_len, type, type_aux, visual;
	uint16_t xpanstep, ypanstep, ywrapstep;
	uint32_t line_length;
	unsigned long mmio_start;
	uint32_t mmio_len, accel;
	uint16_t capabilities, reserved[2];
};

int main(void)
{
	int fb = open("/dev/fb0", O_RDWR);
	if (fb < 0) {
		fputs("test_fbwrite: no /dev/fb0, nothing tested\n", stderr);
		puts("OK");
		return 0;
	}
	struct fix_info fx;
	memset(&fx, 0, sizeof fx);
	if (ioctl(fb, FBIOGET_FSCREENINFO, &fx) || fx.smem_len < 65536) { puts("FAIL setup"); return 0; }
	int con = open("/dev/console", O_RDWR);
	if (con >= 0) ioctl(con, KDSETMODE, 1L);
	const char *bad = NULL;
	volatile uint8_t *m = mmap(NULL, fx.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fb, 0);
	uint8_t pat[4096], back[4096];
	for (int i = 0; i < (int)sizeof pat; i++) pat[i] = (uint8_t)(i * 7 + 3);
	off_t at = fx.line_length * 10;
	if (m == MAP_FAILED) bad = "mmap";
	else if (lseek(fb, at, SEEK_SET) != at) bad = "lseek";
	else if (write(fb, pat, sizeof pat) != (ssize_t)sizeof pat) bad = "write";
	else if (lseek(fb, 0, SEEK_CUR) != at + (off_t)sizeof pat) bad = "position after write";
	else if (memcmp((const void *)(m + at), pat, sizeof pat)) bad = "pixels differ from what was written";
	else if (pread(fb, back, sizeof back, at) != (ssize_t)sizeof back || memcmp(back, pat, sizeof pat)) bad = "read back";
	else if (lseek(fb, fx.smem_len - 100, SEEK_SET) < 0 || write(fb, pat, 300) != 100) bad = "write over the end not cut";
	else if (write(fb, pat, 1) != -1 || errno != ENOSPC) bad = "write at the end not ENOSPC";
	else if (pwrite(fb, pat, 1, (off_t)fx.smem_len + 1) != -1 || errno != EFBIG) bad = "write past the end not EFBIG";
	else if (pread(fb, back, 10, fx.smem_len) != 0) bad = "read at the end not 0";
	if (con >= 0) ioctl(con, KDSETMODE, 0L);
	if (bad) printf("FAIL %s\n", bad);
	else puts("OK");
	return 0;
}
