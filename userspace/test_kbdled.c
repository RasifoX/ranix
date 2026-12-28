/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A program that writes EV_LED to a keyboard's eventN, as every desktop does when Caps
 * Lock is pressed, lights the key: on and off, and what was written is read back
 * (EVIOCGLED). Whether the keyboard itself was told is seen from outside, by
 * tests/kbdledboot.sh, for no keyboard says what it shows. */
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

int main(void)
{
	int seen = 0, bad = 0;
	for (int i = 0; i < 32; i++) {
		char p[40];
		unsigned char has[2] = { 0 }, on[2] = { 0 };
		snprintf(p, sizeof p, "/dev/input/event%d", i);
		int fd = open(p, O_RDWR);
		if (fd < 0) continue;
		if (ioctl(fd, EVIOCGBIT(EV_LED, sizeof has), has) > 0 && (has[0] >> LED_CAPSL & 1)) {
			seen++;
			for (int v = 1; v >= 0; v--) {
				struct input_event e[2] = { { .type = EV_LED, .code = LED_CAPSL, .value = v }, { .type = EV_SYN } };
				if (write(fd, e, sizeof e) != sizeof e) { printf("FAIL %s: write: %s\n", p, strerror(errno)); bad++; }
				usleep(300000);
				if (ioctl(fd, EVIOCGLED(sizeof on), on) < 0 || (on[0] >> LED_CAPSL & 1) != v) { printf("FAIL %s: light is not %d\n", p, v); bad++; }
			}
		}
		close(fd);
	}
	if (!seen) { puts("FAIL no keyboard with lights"); bad++; }
	if (!bad) puts("OK");
	return bad != 0;
}
