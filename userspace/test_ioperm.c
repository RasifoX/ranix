// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* ioperm(2) and iopl(2) on x86_64, as Linux: a port opened with ioperm can be
 * read from ring 3 (inb on 0x80, the POST port, harmless to read), one not
 * opened faults (SIGSEGV), closing it faults again; a forked child keeps the
 * parent's ports; iopl(3) opens every port and iopl(0) shuts them; raising
 * either needs CAP_SYS_RAWIO (EPERM as nobody); a range past port 65535 and
 * iopl(4) are EINVAL. Both were ENOSYS (LTP ioperm01/02, iopl01/02). Run as
 * root. Prints OK or FAIL lines. */
#ifndef __x86_64__
#include <stdio.h>
int main(void) { puts("OK"); return 0; }   /* no ports for programs here */
#else
#define _GNU_SOURCE
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/io.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static sigjmp_buf jb;
static void on_segv(int s) { (void)s; siglongjmp(jb, 1); }

/* 1 if inb(port) ran, 0 if it faulted */
static int can_read(unsigned short port)
{
	if (sigsetjmp(jb, 1)) return 0;
	volatile unsigned char v = inb(port);
	(void)v;
	return 1;
}

int main(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_segv;
	sigaction(SIGSEGV, &sa, NULL);

	CHECK(!can_read(0x80), "port 0x80 was readable before any ioperm");
	CHECK(ioperm(0x80, 1, 1) == 0, "ioperm(0x80, 1, 1): %s", strerror(errno));
	CHECK(can_read(0x80), "port 0x80 faulted after ioperm");
	CHECK(!can_read(0x81), "port 0x81 was readable though only 0x80 was opened");
	pid_t c = fork();
	if (c == 0) _exit(can_read(0x80) ? 0 : 1);
	int ws = 0;
	waitpid(c, &ws, 0);
	CHECK(WIFEXITED(ws) && WEXITSTATUS(ws) == 0, "a forked child lost the parent's port");
	CHECK(ioperm(0x80, 1, 0) == 0, "ioperm off: %s", strerror(errno));
	CHECK(!can_read(0x80), "port 0x80 was still readable after ioperm off");

	CHECK(iopl(3) == 0, "iopl(3): %s", strerror(errno));
	CHECK(can_read(0x80) && can_read(0x61), "a port faulted under iopl(3)");
	CHECK(iopl(0) == 0, "iopl(0): %s", strerror(errno));
	CHECK(!can_read(0x80), "port 0x80 was readable after iopl(0)");

	CHECK(ioperm(65535, 2, 1) == -1 && errno == EINVAL, "a range past the last port was not EINVAL");
	CHECK(ioperm(0x80, 0, 1) == -1 && errno == EINVAL, "an empty range was not EINVAL");
	CHECK(iopl(4) == -1 && errno == EINVAL, "iopl(4) was not EINVAL");

	c = fork();
	if (c == 0) {
		if (setuid(65534)) _exit(9);
		int r = 0;
		if (!(ioperm(0x80, 1, 1) == -1 && errno == EPERM)) r |= 1;
		if (!(iopl(3) == -1 && errno == EPERM)) r |= 2;
		if (ioperm(0x80, 1, 0) != 0) r |= 4;   /* closing needs no capability */
		_exit(r);
	}
	waitpid(c, &ws, 0);
	CHECK(WIFEXITED(ws) && WEXITSTATUS(ws) == 0, "as nobody: status %d (1 ioperm on, 2 iopl, 4 ioperm off)", WEXITSTATUS(ws));
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
#endif
