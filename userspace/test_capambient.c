// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* PR_SET/GET_KEEPCAPS and PR_CAP_AMBIENT as on Linux (setpriv, Chromium's
 * launcher, capsh use them). Checks: keepcaps round-trips and an exec clears
 * it; ambient raise needs the cap in permitted+inheritable; is_set/lower/
 * clear_all; bad arguments are EINVAL; /proc/self/status has CapBnd/CapAmb;
 * a setuid(0 -> 65534) with keepcaps keeps the permitted set, without it the
 * set is gone. Root only. Prints OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <sys/syscall.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(m) do { printf("FAIL %s (errno %d)\n", m, errno); return 1; } while (0)

static unsigned long long cap_prm(void)
{
	FILE *f = fopen("/proc/self/status", "r"); char l[128]; unsigned long long v = ~0ULL;
	while (f && fgets(l, sizeof l, f)) if (!strncmp(l, "CapPrm:", 7)) v = strtoull(l + 7, NULL, 16);
	if (f) fclose(f);
	return v;
}

static int keep_child(int keep)
{
	pid_t c = fork();
	if (c == 0) {
		if (prctl(PR_SET_KEEPCAPS, keep, 0, 0, 0)) _exit(2);
		if (setresuid(65534, 65534, 65534)) _exit(3);
		_exit(cap_prm() ? 10 : 11);   /* 10 = permitted kept, 11 = cleared */
	}
	int st; waitpid(c, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

int main(int argc, char **argv)
{
	if (argc > 1) { printf("%d\n", prctl(PR_GET_KEEPCAPS, 0, 0, 0, 0)); return 0; }
	if (prctl(PR_GET_KEEPCAPS, 0, 0, 0, 0) != 0) FAIL("keepcaps not 0 at start");
	if (prctl(PR_SET_KEEPCAPS, 1, 0, 0, 0)) FAIL("PR_SET_KEEPCAPS 1");
	if (prctl(PR_GET_KEEPCAPS, 0, 0, 0, 0) != 1) FAIL("PR_GET_KEEPCAPS after set");
	if (prctl(PR_SET_KEEPCAPS, 2, 0, 0, 0) != -1 || errno != EINVAL) FAIL("PR_SET_KEEPCAPS 2 not EINVAL");
	int p[2]; char buf[8] = {0};
	if (pipe(p)) FAIL("pipe");
	pid_t c = fork();
	if (c == 0) { dup2(p[1], 1); execl("/proc/self/exe", argv[0], "get", (char *)0); _exit(9); }
	close(p[1]); read(p[0], buf, sizeof buf - 1); waitpid(c, NULL, 0);
	if (atoi(buf) != 0) FAIL("exec kept keepcaps");
	prctl(PR_SET_KEEPCAPS, 0, 0, 0, 0);

	if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0)) FAIL("ambient clear_all");
	/* a raise needs the capability inheritable too (root's inheritable set is
	 * empty, as Linux): put NET_ADMIN there first, as capsh --addamb does */
	{
		struct { unsigned v; int pid; } h = { 0x20080522, 0 };
		struct { unsigned e, p, i; } d[2];
		if (syscall(SYS_capget, &h, d)) FAIL("capget");
		d[0].i |= 1u << 12;
		if (syscall(SYS_capset, &h, d)) FAIL("capset inheritable NET_ADMIN");
	}
	if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, 12 /* NET_ADMIN */, 0, 0)) FAIL("ambient raise");
	if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, 12, 0, 0) != 1) FAIL("ambient is_set after raise");
	if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_LOWER, 12, 0, 0)) FAIL("ambient lower");
	if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, 12, 0, 0) != 0) FAIL("ambient is_set after lower");
	if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, 99, 0, 0) != -1 || errno != EINVAL) FAIL("cap 99 not EINVAL");
	if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 1, 0, 0) != -1 || errno != EINVAL) FAIL("clear_all arg3 not EINVAL");
	if (prctl(PR_CAP_AMBIENT, 9, 0, 0, 0) != -1 || errno != EINVAL) FAIL("bad op not EINVAL");

	FILE *f = fopen("/proc/self/status", "r"); char l[128]; int bnd = 0, amb = 0;
	while (f && fgets(l, sizeof l, f)) { bnd |= !strncmp(l, "CapBnd:", 7); amb |= !strncmp(l, "CapAmb:", 7); }
	if (f) fclose(f);
	if (!bnd || !amb) FAIL("/proc/self/status lacks CapBnd/CapAmb");

	int k = keep_child(1), n = keep_child(0);
	if (k != 10) { printf("FAIL setuid with keepcaps: %d\n", k); return 1; }
	if (n != 11) { printf("FAIL setuid without keepcaps: %d\n", n); return 1; }
	puts("OK");
	return 0;
}
