/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* poll takes as many entries as RLIMIT_NOFILE allows, whatever that is now, and
 * refuses one more with EINVAL. */
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <sys/resource.h>
#include <unistd.h>

static struct pollfd p[4097];
static int fails;

static void want(unsigned n, unsigned limit, int ret, int err)
{
	struct rlimit r = { limit, 4096 };
	if (setrlimit(RLIMIT_NOFILE, &r)) { perror("setrlimit"); fails++; return; }
	errno = 0;
	int got = poll(p, n, 0), e = errno, good = got == ret && (ret >= 0 || e == err);
	printf("pollmany %u of %u: %s (%d, errno %d)\n", n, limit, good ? "ok" : "FAIL", got, e);
	fails += !good;
}

int main(void)
{
	int f[2];
	if (pipe(f) || write(f[1], "x", 1) != 1) { perror("pipe"); return 1; }
	for (unsigned i = 0; i < 4097; i++) p[i] = (struct pollfd){ .fd = i % 2 ? f[0] : -1, .events = POLLIN };
	want(1024, 1024, 512, 0);
	want(1025, 1024, -1, EINVAL);
	want(1025, 4096, 512, 0);
	want(4096, 4096, 2048, 0);
	want(4097, 4096, -1, EINVAL);
	want(65, 64, -1, EINVAL);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
