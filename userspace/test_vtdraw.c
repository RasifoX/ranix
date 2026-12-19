/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What whiptail and dialog send to a Linux console, drawn on tty1 for a look
 * at the screen: a box in DEC line drawing, its last cell in the bottom right
 * corner (the screen must not scroll), a scroll region with reverse index,
 * inserted and deleted lines and characters, a saved cursor, reverse video.
 * Prints OK; the picture is the test. test_vtdraw [dir [seconds to hold, 8]]. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int fd;
static void w(const char *s) { if (write(fd, s, strlen(s)) < 0) {} }
static void at(int r, int c) { char b[32]; snprintf(b, sizeof b, "\033[%d;%dH", r, c); w(b); }

int main(int argc, char **argv)
{
	fd = open("/dev/tty1", O_WRONLY);
	if (fd < 0) fd = 1;
	struct winsize ws = { 0 };
	ioctl(fd, TIOCGWINSZ, &ws);
	int R = ws.ws_row ? ws.ws_row : 30, C = ws.ws_col ? ws.ws_col : 80;
	w("\033[?25l\033[44m\033[2J");
	/* a whiptail box: G1 line drawing, SO/SI */
	w("\033)0");
	at(5, 10); w("\033[47;30m\016l"); for (int i = 0; i < 40; i++) w("q"); w("k\017");
	for (int r = 6; r < 14; r++) { at(r, 10); w("\016x\017"); for (int i = 0; i < 40; i++) w(" "); w("\016x\017"); }
	at(14, 10); w("\016m"); for (int i = 0; i < 40; i++) w("q"); w("j\017");
	at(6, 12); w("Ranix konsol: kutu, \033[7m ters \033[27m, ESC ( 0");
	at(8, 12); w("Satir 1"); at(9, 12); w("Satir 2"); at(10, 12); w("Satir 3");
	at(9, 12); w("\033[L"); at(9, 12); w("(eklenen satir)");      /* insert line: pushes 2, 3 down */
	at(8, 12); w("ABCDEF\033[8D\033[2P");                              /* delete 2 chars */
	at(12, 12); w("\0337\033[13;12Hkaydedildi\0338geri");             /* save, elsewhere, restore */
	/* a scroll region at the bottom: three lines, a fourth scrolls inside it */
	w("\033[0;44;37m");
	w("\033[17;20r");
	at(17, 1); w("bolge 1\n"); w("bolge 2\n"); w("bolge 3\n"); w("bolge 4\n"); w("bolge 5");
	at(17, 1); w("\033M\033M");   /* reverse index at the top: the region moves down */
	w("\033[r");
	/* the bottom right corner, written last: the screen must not move */
	at(R, 1); w("\033[42;30m");
	for (int i = 0; i < C; i++) w(i == 0 ? "<" : i == C - 1 ? ">" : "=");
	at(1, 1); w("\033[41;37m UST SATIR (kaymamali) \033[0m");
	int hold = argc > 2 ? atoi(argv[2]) : 8;
	if (hold) sleep(hold);
	w("\033[0m\033[?25h\033[2J\033[H");   /* the screen back as it was */
	puts("OK");
	return 0;
}
