// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* membarrier registration as Linux: PRIVATE_EXPEDITED (and its SYNC_CORE form)
 * is EPERM until the process registers for it (LTP membarrier01 case 3 got
 * success), works after, GET_REGISTRATIONS reads what was registered, a fork
 * keeps the registration and an exec drops it. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define Q 0
#define PRIV (1 << 3)
#define REG_PRIV (1 << 4)
#define PRIV_SC (1 << 5)
#define REG_PRIV_SC (1 << 6)
#define GET_REG (1 << 9)

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static long mb(int cmd) { long r = syscall(SYS_membarrier, cmd, 0, 0); return r < 0 ? -errno : r; }

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "--exec")) return mb(PRIV) == -EPERM && mb(GET_REG) == 0 ? 0 : 1;
	long q = mb(Q);
	CHECK(q & PRIV && q & REG_PRIV, "QUERY lacks the private expedited commands: %lx", q);
	CHECK(mb(PRIV) == -EPERM, "PRIVATE_EXPEDITED before registering: %ld, want -EPERM", mb(PRIV));
	CHECK(mb(GET_REG) == 0, "GET_REGISTRATIONS before any: %ld", mb(GET_REG));
	CHECK(mb(REG_PRIV) == 0, "REGISTER_PRIVATE_EXPEDITED failed");
	CHECK(mb(PRIV) == 0, "PRIVATE_EXPEDITED after registering: %ld", mb(PRIV));
	if (q & PRIV_SC) {
		CHECK(mb(PRIV_SC) == -EPERM, "SYNC_CORE before registering: %ld, want -EPERM", mb(PRIV_SC));
		mb(REG_PRIV_SC);
		CHECK(mb(PRIV_SC) == 0, "SYNC_CORE after registering: %ld", mb(PRIV_SC));
	}
	long g = mb(GET_REG);
	CHECK(g >= 0 && (g & REG_PRIV), "GET_REGISTRATIONS after registering: %lx", g);
	pid_t c = fork();
	if (c == 0) _exit(mb(PRIV) == 0 ? 0 : 1);
	int ws = 0;
	waitpid(c, &ws, 0);
	CHECK(WIFEXITED(ws) && WEXITSTATUS(ws) == 0, "a forked child lost the registration");
	c = fork();
	if (c == 0) { execl("/proc/self/exe", argv[0], "--exec", (char *)NULL); _exit(2); }
	waitpid(c, &ws, 0);
	CHECK(WIFEXITED(ws) && WEXITSTATUS(ws) == 0, "an exec kept the registration (status %d)", WEXITSTATUS(ws));
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
