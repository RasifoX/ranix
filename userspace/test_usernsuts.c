/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The names of a UTS namespace change only with CAP_SYS_ADMIN over the user
 * namespace that owns it, as Linux. Runs as root.
 * - root makes a UTS namespace (a container's) and names it;
 * - a task in it that makes only a user namespace does not own that UTS
 *   namespace: sethostname, setdomainname and /proc/sys/kernel/hostname are
 *   EPERM, and the name stays;
 * - one that then makes its own UTS namespace may name it;
 * - unshare and clone with CLONE_NEWUSER | CLONE_NEWUTS together give a UTS
 *   namespace the new user namespace owns: it may name it;
 * - a user namespace in the machine's UTS namespace may not rename the machine.
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

static int expect_eperm(int r, const char *what)
{
	if (r == -1 && errno == EPERM) return 0;
	printf("FAIL %s: ret %d errno %d, want EPERM\n", what, r, errno);
	return 1;
}

static int write_proc_hostname(const char *s)
{
	int fd = open("/proc/sys/kernel/hostname", O_WRONLY);
	if (fd < 0) return -1;
	int r = write(fd, s, strlen(s)) == (ssize_t)strlen(s) ? 0 : -1;
	int e = errno;
	close(fd);
	errno = e;
	return r;
}

static int named(const char *want)
{
	struct utsname u;
	return uname(&u) == 0 && strcmp(u.nodename, want) == 0;
}

/* in a UTS namespace another user namespace owns */
static int guest(void)
{
	int fails = 0;
	if (unshare(CLONE_NEWUSER)) { printf("FAIL unshare user %d\n", errno); return 1; }
	errno = 0;
	fails += expect_eperm(sethostname("guest", 5), "sethostname in a UTS ns the user ns does not own");
	errno = 0;
	fails += expect_eperm(setdomainname("guest.dom", 9), "setdomainname in a UTS ns the user ns does not own");
	errno = 0;
	fails += expect_eperm(write_proc_hostname("guest2"), "/proc/sys/kernel/hostname in a UTS ns the user ns does not own");
	if (!named("ctr")) { puts("FAIL the container's name changed"); fails++; }
	if (unshare(CLONE_NEWUTS)) { printf("FAIL unshare uts %d\n", errno); return fails + 1; }
	if (sethostname("own", 3) || !named("own")) { printf("FAIL sethostname in its own UTS ns: errno %d\n", errno); fails++; }
	return fails;
}

static char stack[64 * 1024] __attribute__((aligned(16)));
static int clone_child(void *arg)
{
	(void)arg;
	return sethostname("cloned", 6) == 0 && named("cloned") ? 0 : 1;
}

static int run(int (*fn)(void))
{
	int st;
	pid_t c = fork();
	if (c == 0) _exit(fn());
	waitpid(c, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

static int container(void)
{
	int fails = 0;
	if (unshare(CLONE_NEWUTS) || sethostname("ctr", 3)) { printf("FAIL root names its UTS ns: errno %d\n", errno); return 1; }
	fails += run(guest) != 0;
	if (!named("ctr")) { puts("FAIL the container's name changed after the guest"); fails++; }
	return fails;
}

static int both_unshare(void)
{
	if (unshare(CLONE_NEWUSER | CLONE_NEWUTS)) { printf("FAIL unshare user|uts %d\n", errno); return 1; }
	if (sethostname("both", 4) || !named("both")) { printf("FAIL sethostname after unshare user|uts: errno %d\n", errno); return 1; }
	return 0;
}

static int both_clone(void)
{
	int st;
	pid_t c = clone(clone_child, stack + sizeof stack, CLONE_NEWUSER | CLONE_NEWUTS | SIGCHLD, NULL);
	if (c < 0) { printf("FAIL clone user|uts %d\n", errno); return 1; }
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { puts("FAIL sethostname after clone user|uts"); return 1; }
	return 0;
}

static int host_guest(void)
{
	if (unshare(CLONE_NEWUSER)) { printf("FAIL unshare user %d\n", errno); return 1; }
	errno = 0;
	return expect_eperm(sethostname("evil", 4), "sethostname of the machine from a user ns");
}

int main(void)
{
	struct utsname before, after;
	int fails = 0;
	setvbuf(stdout, NULL, _IONBF, 0);
	if (getuid() != 0) { puts("FAIL run as root"); return 1; }
	if (uname(&before)) { puts("FAIL uname"); return 1; }
	fails += run(container) != 0;
	fails += run(both_unshare) != 0;
	fails += run(both_clone) != 0;
	fails += run(host_guest) != 0;
	if (uname(&after) || strcmp(before.nodename, after.nodename) || strcmp(before.domainname, after.domainname)) {
		printf("FAIL the machine's name changed to %s\n", after.nodename);
		fails++;
	}
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
