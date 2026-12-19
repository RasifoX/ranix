/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * A kernel message on the VT in front, while a program is in the middle of
 * a line there. The kernel line starts at the left margin of a line of its
 * own: the program's "abc" stays whole on its row, and the kernel's line is
 * not glued after it. The kernel's text is also plain text for the VT: an
 * escape sequence the program has begun ("ESC [") does not eat it, and the
 * program finishes that sequence after it as if nothing came between. On
 * Ranix an echoed "^C" once landed inside a kernel line about dhcp.
 *
 * The cursor is read back with the cursor position report (ESC [ 6 n), as
 * Linux's vt answers it. Root (writes /dev/kmsg at a level the console
 * shows). Usage: test_vtkline. FAIL lines, then OK.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define VT_GETSTATE 0x5603
struct vt_stat { unsigned short active, signal, state; };

static int fd, kfd, bad;

static void ms(int n)
{
	struct timespec ts = { n / 1000, (n % 1000) * 1000000L };
	nanosleep(&ts, 0);
}

static void put(const char *s)
{
	if (write(fd, s, strlen(s)) != (ssize_t)strlen(s)) { printf("FAIL write: %s\n", strerror(errno)); bad = 1; }
}

static void klog(const char *s)
{
	if (write(kfd, s, strlen(s)) != (ssize_t)strlen(s)) { printf("FAIL /dev/kmsg: %s\n", strerror(errno)); bad = 1; }
	ms(100);
}

/* the cursor, 1-based, from ESC [ row ; col R; 0 when no answer */
static int where(int *row, int *col)
{
	tcflush(fd, TCIFLUSH);
	put("\033[6n");
	char b[32];
	int n = 0;
	for (int i = 0; i < 50 && n < (int)sizeof b - 1; i++) {
		int r = read(fd, b + n, sizeof b - 1 - n);
		if (r > 0) n += r;
		b[n] = 0;
		if (strchr(b, 'R')) break;
		ms(20);
	}
	return sscanf(b, "\033[%d;%dR", row, col) == 2;
}

static void want(const char *what, int row, int col)
{
	int r = 0, c = 0;
	if (!where(&r, &c)) { printf("FAIL %s: no cursor report\n", what); bad = 1; return; }
	if (r != row || c != col) { printf("FAIL %s: cursor %d;%d, want %d;%d\n", what, r, c, row, col); bad = 1; }
}

int main(void)
{
	setvbuf(stdout, 0, _IONBF, 0);
	int t1 = open("/dev/tty1", O_RDWR | O_NOCTTY);
	struct vt_stat vs = { 1, 0, 0 };
	if (t1 < 0 || ioctl(t1, VT_GETSTATE, &vs)) { printf("FAIL /dev/tty1: %s\n", strerror(errno)); printf("FAIL\n"); return 0; }
	char path[32];
	snprintf(path, sizeof path, "/dev/tty%d", vs.active);
	fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
	kfd = open("/dev/kmsg", O_WRONLY);
	if (fd < 0 || kfd < 0) { printf("FAIL open %s or /dev/kmsg: %s\n", path, strerror(errno)); printf("FAIL\n"); return 0; }
	struct termios saved, t;
	tcgetattr(fd, &saved);
	t = saved;
	t.c_lflag &= ~(ICANON | ECHO | ISIG);
	tcsetattr(fd, TCSANOW, &t);

	/* a program has written "abc" on the top row: the kernel's line goes
	 * on row 2 and the cursor ends on row 3, column 1 */
	put("\033[2J\033[H");
	put("abc");
	want("after abc", 1, 4);
	klog("<2>test_vtkline: a kernel line\n");
	want("kernel line after abc", 3, 1);

	/* a kernel line when the cursor is at column 1 already: no blank line */
	put("\033[2J\033[H");
	klog("<2>test_vtkline: from column 1\n");
	want("kernel line at column 1", 2, 1);

	/* the program has sent half of "ESC [ 5 ; 7 H": the kernel's line comes
	 * between the halves; the program's sequence still moves the cursor */
	put("\033[2J\033[H");
	put("\033[5");
	klog("<2>test_vtkline: between the halves\n");
	put(";7H");
	want("escape sequence around a kernel line", 5, 7);

	put("\033[2J\033[H");
	tcsetattr(fd, TCSANOW, &saved);
	printf(bad ? "FAIL\n" : "OK\n");
	return 0;
}
