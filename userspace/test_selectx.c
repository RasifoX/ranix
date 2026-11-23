/* SPDX-License-Identifier: EUPL-1.2 */
/* select(2) as Linux has it: the exception set comes back with only the
 * descriptors that have one (a pipe never does), descriptors past 63 work,
 * and a pipe whose writer is gone reads as ready. curl's test harness takes
 * an exception bit on its runner pipe for a dead runner. Prints OK. */
#include <stdio.h>
#include <unistd.h>
#include <sys/select.h>

static int fail(const char *w) { printf("FAIL: %s\n", w); return 1; }

int main(void)
{
	int p[2];
	if (pipe(p)) return fail("pipe");
	if (write(p[1], "x", 1) != 1) return fail("write");

	/* data waiting: readable, no exception */
	fd_set r, e;
	FD_ZERO(&r); FD_ZERO(&e);
	FD_SET(p[0], &r); FD_SET(p[0], &e);
	struct timeval tv = { 1, 0 };
	int n = select(p[0] + 1, &r, NULL, &e, &tv);
	if (n != 1) { printf("FAIL: select returned %d, want 1\n", n); return 1; }
	if (!FD_ISSET(p[0], &r)) return fail("pipe with data not readable");
	if (FD_ISSET(p[0], &e)) return fail("exception bit left set on a pipe");

	/* a descriptor past 63 */
	if (dup2(p[0], 100) != 100) return fail("dup2 100");
	FD_ZERO(&r);
	FD_SET(100, &r);
	tv.tv_sec = 1; tv.tv_usec = 0;
	n = select(101, &r, NULL, NULL, &tv);
	if (n != 1 || !FD_ISSET(100, &r)) { printf("FAIL: fd 100: select %d\n", n); return 1; }

	/* nothing to read, but the writer is gone: readable (EOF) */
	char c;
	if (read(p[0], &c, 1) != 1) return fail("drain");
	close(p[1]);
	FD_ZERO(&r); FD_ZERO(&e);
	FD_SET(p[0], &r); FD_SET(p[0], &e);
	tv.tv_sec = 1; tv.tv_usec = 0;
	n = select(p[0] + 1, &r, NULL, &e, &tv);
	if (n != 1 || !FD_ISSET(p[0], &r) || FD_ISSET(p[0], &e)) {
		printf("FAIL: hung-up pipe: select %d readable %d exception %d\n", n,
		       FD_ISSET(p[0], &r) != 0, FD_ISSET(p[0], &e) != 0);
		return 1;
	}

	/* timeout with nothing ready: all sets cleared */
	int q[2];
	if (pipe(q)) return fail("pipe 2");
	FD_ZERO(&r); FD_ZERO(&e);
	FD_SET(q[0], &r); FD_SET(q[0], &e);
	tv.tv_sec = 0; tv.tv_usec = 10000;
	n = select(q[0] + 1, &r, NULL, &e, &tv);
	if (n != 0 || FD_ISSET(q[0], &r) || FD_ISSET(q[0], &e)) return fail("timeout left bits set");
	printf("OK\n");
	return 0;
}
