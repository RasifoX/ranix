// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* The colours of the text consoles (ioctl_console(2), console_codes(4)): GIO_CMAP
 * tells the 16 colours, PIO_CMAP sets them and needs the right to (Ubuntu's
 * setvtrgb.service at boot); ESC ] P nrrggbb changes one of a single VT and
 * ESC ] R takes it back. Neither has an end of its own: the text that follows shows,
 * in the new colour. The screen is read back from /dev/fb0 or /dev/vcs, whichever
 * there is. Run as root. Prints FAIL lines, then OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define GIO_CMAP 0x4B70
#define PIO_CMAP 0x4B71
#define VT_GETSTATE 0x5603

static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf(" (errno %d)\n", errno); bad++; } } while (0)

static int tty;

static void say(const char *s)
{
	if (write(tty, s, strlen(s)) != (ssize_t)strlen(s)) CHECK(0, "write to the console");
}

/* how many pixels of the screen are of this colour; -1: there is no picture to look at */
static long pixels(unsigned rgb)
{
	struct fb_var_screeninfo v;
	struct fb_fix_screeninfo f;
	int fd = open("/dev/fb0", O_RDONLY);
	long n = 0;
	if (fd < 0) return -1;
	if (ioctl(fd, FBIOGET_VSCREENINFO, &v) || ioctl(fd, FBIOGET_FSCREENINFO, &f) || v.bits_per_pixel != 32) { close(fd); return -1; }
	size_t len = (size_t)f.line_length * v.yres;
	uint8_t *m = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);
	close(fd);
	if (m == MAP_FAILED) return -1;
	uint32_t want = (rgb >> 16 & 255) << v.red.offset | (rgb >> 8 & 255) << v.green.offset | (rgb & 255) << v.blue.offset;
	uint32_t mask = 255u << v.red.offset | 255u << v.green.offset | 255u << v.blue.offset;
	for (unsigned y = 0; y < v.yres; y++) {
		const uint32_t *p = (const uint32_t *)(m + (size_t)y * f.line_length);
		for (unsigned x = 0; x < v.xres; x++) n += (p[x] & mask) == want;
	}
	munmap(m, len);
	return n;
}

/* The picture follows the text, at once or a moment later: is the colour on the screen
 * (there 1), or gone from it (0), within a second? No picture is right either way. */
static int shows(unsigned rgb, int there)
{
	for (int i = 0; i < 100; i++, usleep(10000)) {
		long n = pixels(rgb);
		if (n < 0 || (n > 0) == there) return 1;
	}
	return 0;
}

/* is text on the console in front? -1: there is no way to read it */
static int on_screen(const char *text)
{
	static char b[65536];
	int fd = open("/dev/vcs", O_RDONLY);
	if (fd < 0) return -1;
	ssize_t n = read(fd, b, sizeof(b) - 1);
	close(fd);
	return n > 0 && memmem(b, (size_t)n, text, strlen(text)) != NULL;
}

static void maps(void)
{
	uint8_t was[48], set[48], now[48];
	CHECK(ioctl(tty, GIO_CMAP, was) == 0, "GIO_CMAP");
	for (int i = 0; i < 48; i++) set[i] = (uint8_t)(i * 5 + 3);
	CHECK(ioctl(tty, PIO_CMAP, set) == 0, "PIO_CMAP");
	memset(now, 0, sizeof(now));
	CHECK(ioctl(tty, GIO_CMAP, now) == 0 && !memcmp(now, set, 48), "GIO_CMAP after PIO_CMAP");
	CHECK(ioctl(tty, PIO_CMAP, (void *)8) == -1 && errno == EFAULT, "PIO_CMAP from nowhere");
	CHECK(ioctl(tty, GIO_CMAP, (void *)8) == -1 && errno == EFAULT, "GIO_CMAP to nowhere");
	pid_t p = fork();
	if (!p) {
		setsid();
		if (setgid(65534) || setuid(65534)) _exit(3);
		if (ioctl(tty, GIO_CMAP, now)) _exit(1);
		_exit(ioctl(tty, PIO_CMAP, set) == -1 && errno == EPERM ? 0 : 2);
	}
	int st = -1;
	waitpid(p, &st, 0);
	CHECK(st == 0, "as nobody: status %x (1 GIO_CMAP refused, 2 PIO_CMAP not EPERM)", st);
	/* bright green text, as this map has it */
	say("\033[2J\033[H\033[92m\xe2\x96\x88\xe2\x96\x88\033[0m\n");
	CHECK(shows((unsigned)set[30] << 16 | (unsigned)set[31] << 8 | set[32], 1), "no text in a colour of the map");
	CHECK(ioctl(tty, PIO_CMAP, was) == 0, "the old map back");
}

static void escapes(void)
{
	say("\033[2J\033[H");
	CHECK(shows(0x12ab9c, 0), "the colour is there before anybody asked for it");
	say("\033]P112ab9cpalette-one \033[31m\xe2\x96\x88\xe2\x96\x88\033[0m\n");
	CHECK(on_screen("palette-one") != 0, "the text after ESC ] P does not show");
	CHECK(shows(0x12ab9c, 1), "no text in the colour of ESC ] P");
	say("\033[2J\033[H\033]Rpalette-two \033[31m\xe2\x96\x88\xe2\x96\x88\033[0m\n");
	CHECK(on_screen("palette-two") != 0, "the text after ESC ] R does not show");
	CHECK(shows(0x12ab9c, 0), "the colour is still there after ESC ] R");
	/* a broken one ends at what is no digit, a title at its BEL */
	say("\033[2J\033[H\033]P1zpalette-three \033]0;title\apalette-four\n");
	CHECK(on_screen("palette-three") != 0 && on_screen("palette-four") != 0 && on_screen("title") <= 0, "a broken sequence and a title");
	say("\033[2J\033[H");
}

int main(void)
{
	struct { unsigned short active, signal, state; } v;
	char name[16];
	tty = open("/dev/tty0", O_RDWR | O_NOCTTY);
	if (tty < 0 || ioctl(tty, VT_GETSTATE, &v)) { printf("SKIP no console: errno %d\n", errno); puts("OK"); return 0; }
	snprintf(name, sizeof(name), "/dev/tty%u", v.active);
	close(tty);
	tty = open(name, O_RDWR | O_NOCTTY);
	if (tty < 0) { printf("FAIL %s: errno %d\n", name, errno); return 1; }
	maps();
	escapes();
	if (pixels(0) == -1) puts("note: no /dev/fb0, the colours themselves were not looked at");
	puts(bad ? "FAIL" : "OK");
	return bad != 0;
}
