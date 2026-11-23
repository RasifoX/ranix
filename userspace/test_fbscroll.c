/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The console scrolls cheaply and draws the right rows.
 *
 * Lines of 'M's and empty lines in a known order, three screens of them (the
 * console's rows go round its ring more than once): every text row on the
 * screen is lit exactly when its line had 'M's. Then the cost: one write of 64
 * newlines against one of a single newline. A scroll copied the whole shadow
 * screen up (1.2 MB per line at 640x480, interrupts off), so 64 lines cost
 * 24x one in KVM at 1280x800; moving a ring, 3.5x (each new row is blanked).
 * Under 6x passes.
 *
 * Needs /dev/fb0 with 32-bit pixels. Without it says so on stderr and passes. */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define FBIOGET_VSCREENINFO 0x4600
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

struct var_info { uint32_t xres, yres, xres_virtual, yres_virtual, xoffset, yoffset, bits_per_pixel; uint32_t rest[33]; };

static long long now_ns(void)
{
	struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static long long write_ns(int con, const char *s, size_t n)
{
	long long best = -1;
	for (int k = 0; k < 5; k++) {
		long long a = now_ns();
		if (write(con, s, n) != (ssize_t)n) return -1;
		long long d = now_ns() - a;
		if (best < 0 || d < best) best = d;
	}
	return best;
}

int main(void)
{
	int fb = open("/dev/fb0", O_RDONLY);
	struct fix_info fx; struct var_info vx;
	memset(&fx, 0, sizeof fx); memset(&vx, 0, sizeof vx);
	if (fb < 0 || ioctl(fb, FBIOGET_FSCREENINFO, &fx) || ioctl(fb, FBIOGET_VSCREENINFO, &vx) ||
	    vx.bits_per_pixel != 32) {
		fputs("test_fbscroll: no 32-bit /dev/fb0, nothing tested\n", stderr);
		puts("OK");
		return 0;
	}
	int con = open("/dev/console", O_WRONLY);
	struct winsize ws;
	if (con < 0 || ioctl(con, TIOCGWINSZ, &ws) || ws.ws_row < 4 || ws.ws_col < 4) { puts("FAIL setup"); return 1; }
	const volatile uint32_t *m = mmap(NULL, fx.smem_len, PROT_READ, MAP_SHARED, fb, 0);
	if (m == MAP_FAILED) { puts("FAIL mmap"); return 1; }
	unsigned rows = ws.ws_row, cols = ws.ws_col, ch = vx.yres / rows, cw = vx.xres / cols;

	char line[512];
	unsigned n = cols - 1 < sizeof(line) - 2 ? cols - 1 : sizeof(line) - 2;
	memset(line, 'M', n); line[n] = '\n';
	write(con, "\033[2J\033[H", 7);
	unsigned total = 3 * rows + 5;
	for (unsigned i = 0; i < total; i++)
		write(con, i % 3 == 0 ? line : "\n", i % 3 == 0 ? n + 1 : 1);

	/* row r shows line total-(rows-1)+r; the last row holds the cursor */
	for (unsigned r = 0; r + 1 < rows; r++) {
		unsigned i = total - (rows - 1) + r;
		int lit = 0;
		for (unsigned y = r * ch; y < r * ch + ch && !lit; y++)
			for (unsigned x = 0; x < n * cw && !lit; x++)
				if (m[(size_t)y * (fx.line_length / 4) + x] & 0xFFFFFF) lit = 1;
		if (lit != (i % 3 == 0)) {
			printf("FAIL row %u shows %s, line %u was %s\n", r, lit ? "text" : "nothing", i,
			       i % 3 == 0 ? "M's" : "empty");
			return 1;
		}
	}

	char nl[64]; memset(nl, '\n', sizeof nl);
	long long one = write_ns(con, nl, 1), many = write_ns(con, nl, sizeof nl);
	printf("one line %lld us, 64 lines %lld us\n", one / 1000, many / 1000);
	if (one < 0 || many < 0) { puts("FAIL write"); return 1; }
	if (many > 6 * one + 200000) { puts("FAIL 64 lines cost far more than one"); return 1; }
	puts("OK");
	return 0;
}
