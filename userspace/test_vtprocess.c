/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * VT_PROCESS switching, the way an X server takes a VT and gives it back
 * for Ctrl+Alt+F2: a child takes tty4 (VT_SETMODE VT_PROCESS with SIGUSR1
 * for release and SIGUSR2 for acquire, KD_GRAPHICS, K_OFF) and is brought in
 * front. Then, as Linux 5.15 measured:
 *  - VT_ACTIVATE 5 sends the owner SIGUSR1 and does not switch yet;
 *  - VT_RELDISP 0 refuses: tty4 stays in front;
 *  - asked again, VT_RELDISP 1 lets tty5 come in front;
 *  - tty4 keeps KD_GRAPHICS and K_OFF, tty5 is KD_TEXT and translates;
 *  - VT_ACTIVATE 4 sends SIGUSR2, the owner answers VT_ACKACQ;
 *  - once the owner has exited, a switch away from tty4 goes through
 *    (Linux finds the owner gone and resets the VT then; Ranix at the exit).
 * Ranix refused any switch while a program had the screen, so under X
 * Ctrl+Alt+F2 did nothing. Root. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/kd.h>
#include <linux/vt.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t rel, acq;
static void on_rel(int s) { (void)s; rel++; }
static void on_acq(int s) { (void)s; acq++; }

static int front(int fd)
{
	struct vt_stat st;
	return ioctl(fd, VT_GETSTATE, &st) ? -1 : st.v_active;
}

static void nap(void) { struct timespec t = { 0, 100 * 1000 * 1000 }; nanosleep(&t, NULL); }

/* the owner: report each step on the pipe as one byte; the parent drives */
static int child(int up, int down)
{
	int t4 = open("/dev/tty4", O_RDWR | O_NOCTTY);
	if (t4 < 0) return 1;
	struct sigaction sa = { .sa_flags = SA_RESTART };   /* the pipe read goes on after a signal */
	sa.sa_handler = on_rel; sigaction(SIGUSR1, &sa, NULL);
	sa.sa_handler = on_acq; sigaction(SIGUSR2, &sa, NULL);
	struct vt_mode vm = { .mode = VT_PROCESS, .relsig = SIGUSR1, .acqsig = SIGUSR2 };
	if (ioctl(t4, VT_SETMODE, &vm) || ioctl(t4, VT_ACTIVATE, 4) || ioctl(t4, VT_WAITACTIVE, 4) ||
	    ioctl(t4, KDSETMODE, KD_GRAPHICS) || ioctl(t4, KDSKBMODE, K_OFF))
		return 2;
	char c = 'r';
	if (write(up, &c, 1) != 1) return 4;     /* ready */
	for (;;) {
		if (read(down, &c, 1) != 1) return 3;
		if (c == 'q') return 0;
		for (int i = 0; i < 30 && !rel && !acq; i++) nap();
		char ans;
		if (c == '0' || c == '1') {          /* answer a release */
			ans = rel ? 'R' : 'n';
			if (rel) ioctl(t4, VT_RELDISP, c - '0');
			rel = 0;
		} else {                             /* an acquire */
			ans = acq ? 'A' : 'n';
			if (acq && ioctl(t4, VT_RELDISP, VT_ACKACQ)) ans = 'e';
			acq = 0;
		}
		if (write(up, &ans, 1) != 1) return 5;
	}
}

/* tell the owner what to expect, read what it saw */
static void step(int to, int from, char what, char *saw)
{
	*saw = '?';
	if (write(to, &what, 1) != 1 || read(from, saw, 1) != 1) *saw = '!';
}

int main(void)
{
	int bad = 0;
	int t5 = open("/dev/tty5", O_RDWR | O_NOCTTY);
	if (t5 < 0) { printf("FAIL open tty5: %s\nFAIL\n", strerror(errno)); return 1; }
	int was = front(t5);
	int up[2], down[2];
	if (pipe(up) || pipe(down)) return 1;
	pid_t pid = fork();
	if (pid == 0) { close(up[0]); close(down[1]); _exit(child(up[1], down[0])); }
	close(up[1]); close(down[0]);   /* the owner dying is an end of file, not a hang */
	char c;
	if (read(up[0], &c, 1) != 1 || c != 'r') {
		int st; waitpid(pid, &st, 0);
		printf("FAIL the owner could not take tty4 (exit %d)\nFAIL\n", WEXITSTATUS(st));
		return 1;
	}
#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL "); printf(__VA_ARGS__); printf("\n"); bad = 1; } } while (0)
	CHECK(front(t5) == 4, "tty4 not in front after it took it (%d)", front(t5));

	ioctl(t5, VT_ACTIVATE, 5);
	step(down[1], up[0], '0', &c);
	CHECK(c == 'R', "no release signal for VT_ACTIVATE 5 (%c)", c);
	nap();
	CHECK(front(t5) == 4, "switched though the owner refused (front %d)", front(t5));

	ioctl(t5, VT_ACTIVATE, 5);
	step(down[1], up[0], '1', &c);
	CHECK(c == 'R', "no release signal the second time (%c)", c);
	for (int i = 0; i < 20 && front(t5) != 5; i++) nap();
	CHECK(front(t5) == 5, "tty5 not in front after VT_RELDISP 1 (%d)", front(t5));

	int t4 = open("/dev/tty4", O_RDWR | O_NOCTTY);
	int m = -1, k = -1;
	ioctl(t4, KDGETMODE, &m); ioctl(t4, KDGKBMODE, &k);
	CHECK(m == KD_GRAPHICS, "tty4 lost KD_GRAPHICS (%d)", m);
	CHECK(k == K_OFF, "tty4 lost K_OFF (%d)", k);
	ioctl(t5, KDGETMODE, &m); ioctl(t5, KDGKBMODE, &k);
	CHECK(m == KD_TEXT, "tty5 is not KD_TEXT (%d)", m);
	CHECK(k == K_UNICODE || k == K_XLATE, "tty5 does not translate (%d)", k);

	ioctl(t5, VT_ACTIVATE, 4);
	step(down[1], up[0], 'a', &c);
	CHECK(c == 'A', "no acquire signal or VT_ACKACQ refused (%c)", c);
	CHECK(front(t5) == 4, "tty4 not in front again (%d)", front(t5));

	if (write(down[1], "q", 1) != 1) bad = 1;
	int st; waitpid(pid, &st, 0);
	nap();
	ioctl(t4, KDSETMODE, KD_TEXT);   /* Linux leaves KD_GRAPHICS to the next owner; put it back */
	ioctl(t5, VT_ACTIVATE, 5);
	for (int i = 0; i < 20 && front(t5) != 5; i++) nap();
	CHECK(front(t5) == 5, "no switch away from tty4 after its owner exited (%d)", front(t5));
	ioctl(t4, KDSKBMODE, K_UNICODE);
	if (was > 0) { ioctl(t5, VT_ACTIVATE, was); ioctl(t5, VT_WAITACTIVE, was); }
	printf("%s\n", bad ? "FAIL" : "OK");
	return bad;
}
