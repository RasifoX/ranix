// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* capset and the bounding set, as Linux (run as root; only this process's
 * sets change): a bad version is EINVAL with v3 written back, another pid is
 * EPERM, without CAP_SETPCAP the inheritable set cannot grow past the old
 * inheritable and permitted, PR_CAPBSET_DROP drops (CAP_SETPCAP) and READ
 * says so, and a dropped capability cannot become inheritable. Ranix let root
 * skip the inheritable rule, took any version and pid, and had no bounding
 * set (LTP capset02-04). OK. */
#include <errno.h>
#include <linux/capability.h>
#include <stdio.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); _exit(1); } while (0)

static long cset(unsigned v, int pid, unsigned e, unsigned p, unsigned i)
{
	struct __user_cap_header_struct h = { v, pid };
	struct __user_cap_data_struct d[2] = { { e, p, i }, { 0, 0, 0 } };
	return syscall(SYS_capset, &h, d);
}

int main(void)
{
	if (getuid() != 0) { puts("OK"); return 0; }   /* needs root */
	pid_t c = fork();
	if (c == 0) {
		struct __user_cap_header_struct h = { 0, 0 };
		struct __user_cap_data_struct d[2];
		if (syscall(SYS_capget, &h, d) != -1 || errno != EINVAL || h.version != _LINUX_CAPABILITY_VERSION_3)
			FAIL("capget bad version: errno %d version %#x", errno, h.version);
		unsigned all = (1u << CAP_KILL) | (1u << CAP_NET_RAW) | (1u << CAP_SETPCAP) | (1u << CAP_CHOWN);
		if (cset(0, 0, all, all, all) != -1 || errno != EINVAL) FAIL("capset bad version: errno %d", errno);
		if (cset(_LINUX_CAPABILITY_VERSION_3, getppid(), all, all, all) != -1 || errno != EPERM)
			FAIL("capset of another pid: errno %d", errno);
		if (prctl(PR_CAPBSET_DROP, CAP_KILL)) FAIL("PR_CAPBSET_DROP: errno %d", errno);
		if (prctl(PR_CAPBSET_READ, CAP_KILL) != 0 || prctl(PR_CAPBSET_READ, CAP_CHOWN) != 1)
			FAIL("PR_CAPBSET_READ after the drop");
		unsigned keep = (1u << CAP_NET_RAW) | (1u << CAP_SETPCAP) | (1u << CAP_CHOWN);
		if (cset(_LINUX_CAPABILITY_VERSION_3, 0, keep, keep, keep)) FAIL("capset to a smaller set: errno %d", errno);
		/* CAP_KILL: not permitted any more and out of the bounding set */
		if (cset(_LINUX_CAPABILITY_VERSION_3, 0, keep, keep, keep | (1u << CAP_KILL)) != -1 || errno != EPERM)
			FAIL("inheritable past the bounding set: errno %d", errno);
		/* without CAP_SETPCAP the inheritable set keeps to old I | P */
		unsigned one = 1u << CAP_CHOWN, two = one | (1u << CAP_NET_RAW);
		if (cset(_LINUX_CAPABILITY_VERSION_3, 0, one, one, one)) FAIL("capset to CAP_CHOWN: errno %d", errno);
		if (cset(_LINUX_CAPABILITY_VERSION_3, 0, one, one, two) != -1 || errno != EPERM)
			FAIL("inheritable grew without CAP_SETPCAP: errno %d", errno);
		if (cset(_LINUX_CAPABILITY_VERSION_3, 0, one, two, one) != -1 || errno != EPERM)
			FAIL("permitted grew: errno %d", errno);
		_exit(0);
	}
	int st;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) return 1;
	puts("OK");
	return 0;
}
