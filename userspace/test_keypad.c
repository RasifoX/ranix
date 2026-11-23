/* SPDX-License-Identifier: EUPL-1.2 */
/* The console's keypad, as Linux's: NumLock starts as the BIOS left it; off,
 * keypad 3 is PgDn (ESC [6~), on, it is '3'; keypad Enter is Enter and keypad / a
 * '/'; Pause (E1 1D 45 E1 9D C5) is neither a Ctrl nor a NumLock. A USB
 * keyboard whose embedded keypad was on typed nothing for L and Enter.
 * Scancodes go in through /dev/input/rawkbd (they come back from the i8042
 * like a keyboard's), the characters are read from tty0 in raw mode.
 * Prints OK. */
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <termios.h>
#include <poll.h>

static int tty;

static int send_keys(const unsigned char *b, int n)
{
	int k = open("/dev/input/rawkbd", O_WRONLY);
	if (k < 0) return -1;
	int r = write(k, b, n) == n ? 0 : -1;
	close(k);
	return r;
}

/* what tty0 got within half a second */
static int got(char *out, int max)
{
	int n = 0;
	struct pollfd p = { tty, POLLIN, 0 };
	while (n < max - 1 && poll(&p, 1, 500) > 0) {
		int r = read(tty, out + n, max - 1 - n);
		if (r <= 0) break;
		n += r;
	}
	out[n] = 0;
	return n;
}

static int expect(const char *what, const unsigned char *keys, int nk, const char *want)
{
	char b[64];
	got(b, sizeof b);                                   /* nothing stale */
	if (send_keys(keys, nk)) { printf("FAIL: write rawkbd\n"); return 1; }
	got(b, sizeof b);
	if (strcmp(b, want)) {
		printf("FAIL: %s gave \"", what);
		for (char *c = b; *c; c++) printf(*c == 27 ? "ESC" : "%c", *c);
		printf("\", want \"");
		for (const char *c = want; *c; c++) printf(*c == 27 ? "ESC" : "%c", *c);
		printf("\"\n");
		return 1;
	}
	return 0;
}

int main(void)
{
	tty = open("/dev/tty0", O_RDONLY | O_NONBLOCK | O_NOCTTY);
	if (tty < 0) { printf("FAIL: open tty0\n"); return 1; }
	struct termios old, raw;
	tcgetattr(tty, &old);
	raw = old;
	raw.c_lflag &= ~(ICANON | ECHO | ISIG);
	raw.c_iflag &= ~(ICRNL | INLCR);
	tcsetattr(tty, TCSANOW, &raw);

	static const unsigned char kp3[] = { 0x51, 0xD1 }, numlk[] = { 0x45, 0xC5 },
		kpenter[] = { 0xE0, 0x1C, 0xE0, 0x9C }, kpslash[] = { 0xE0, 0x35, 0xE0, 0xB5 },
		pause_then_kp3[] = { 0xE1, 0x1D, 0x45, 0xE1, 0x9D, 0xC5, 0x51, 0xD1 };
	/* whatever the BIOS left: find it, then turn it off */
	char first[16];
	got(first, sizeof first);
	if (send_keys(kp3, 2)) { printf("FAIL: write rawkbd\n"); return 1; }
	got(first, sizeof first);
	if (!strcmp(first, "3")) send_keys(numlk, 2);
	else if (strcmp(first, "\033[6~")) { printf("FAIL: keypad 3 at boot gave neither 3 nor PgDn\n"); return 1; }
	int bad = expect("keypad 3, NumLock off", kp3, 2, "\033[6~") ||
	          expect("keypad Enter", kpenter, 4, "\n") ||
	          expect("keypad /", kpslash, 4, "/") ||
	          expect("NumLock", numlk, 2, "") ||
	          expect("keypad 3, NumLock on", kp3, 2, "3") ||
	          expect("Pause, then keypad 3 (NumLock still on)", pause_then_kp3, 8, "3") ||
	          expect("NumLock again", numlk, 2, "") ||
	          expect("keypad 3, NumLock off again", kp3, 2, "\033[6~");
	tcsetattr(tty, TCSANOW, &old);
	if (bad) return 1;
	printf("OK\n");
	return 0;
}
