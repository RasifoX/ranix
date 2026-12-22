// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* The namespaces made with a user namespace belong to it, whether unshare, clone or
 * clone3 made them: its root sets up the loopback device (as bwrap --unshare-all does),
 * opens a raw socket and renames the host there, and may do none of it in the ones it
 * was not given. A network namespace from clone belonged to the parent's user namespace
 * instead. Run as an ordinary user. Prints OK or FAIL lines; passes on Linux 6.1. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int bad;
static const char *way, *what;
static void is(const char *op, int got, int want)
{
	if (got == want) return;
	printf("FAIL %s, %s: %s says %d, not %d\n", way, what, op, got, want);
	bad = 1;
}

static int lo_address(void)
{
	struct { struct nlmsghdr h; struct ifaddrmsg a; struct rtattr r; uint32_t ip; struct rtattr r2; uint32_t ip2; } q = {
		.h = { sizeof q, RTM_NEWADDR, NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL, 1, 0 },
		.a = { AF_INET, 8, IFA_F_PERMANENT, RT_SCOPE_HOST, if_nametoindex("lo") },
		.r = { sizeof q.r + 4, IFA_LOCAL }, .ip = htonl(INADDR_LOOPBACK),
		.r2 = { sizeof q.r2 + 4, IFA_ADDRESS }, .ip2 = htonl(INADDR_LOOPBACK),
	};
	struct { struct nlmsghdr h; struct nlmsgerr e; char rest[256]; } a;
	int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (s < 0 || send(s, &q, sizeof q, 0) < 0 || recv(s, &a, sizeof a, 0) < 0) return errno;
	close(s);
	return a.h.nlmsg_type == NLMSG_ERROR ? -a.e.error : -1;
}

static int lo_up(void)
{
	struct ifreq r = { .ifr_name = "lo" };
	int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (ioctl(s, SIOCGIFFLAGS, &r)) return errno;
	r.ifr_flags |= IFF_UP;
	int e = ioctl(s, SIOCSIFFLAGS, &r) ? errno : 0;
	close(s);
	return e;
}

static int raw(void) { int s = socket(AF_INET, SOCK_RAW | SOCK_CLOEXEC, IPPROTO_ICMP); return s < 0 ? errno : (close(s), 0); }
static int named(void) { return sethostname("inside", 6) ? errno : 0; }

/* in a user namespace made together with those in `flags` */
static void inside(int flags)
{
	int net = flags & CLONE_NEWNET ? 0 : EPERM, uts = flags & CLONE_NEWUTS ? 0 : EPERM;
	is("RTM_NEWADDR on lo", lo_address(), net);
	is("SIOCSIFFLAGS on lo", lo_up(), net);
	is("a raw socket", raw(), net);
	is("sethostname", named(), uts);
	if (net) {   /* one made afterwards is its own as well */
		is("unshare(CLONE_NEWNET)", unshare(CLONE_NEWNET) ? errno : 0, 0);
		is("then SIOCSIFFLAGS on lo", lo_up(), 0);
	}
}

static int entered(void *a) { inside(*(int *)a); return bad; }

static void try(const char *w, const char *name, int flags)
{
	static char stack[1 << 16] __attribute__((aligned(16)));
	int st = 0;
	pid_t kid;
	way = w; what = name;
	if (!strcmp(w, "unshare")) {
		if (!(kid = fork())) {
			is("unshare", unshare(flags) ? errno : 0, 0);
			_exit(bad ? 1 : entered(&flags));
		}
	} else if (!strcmp(w, "clone")) {
		kid = clone(entered, stack + sizeof stack, flags | SIGCHLD, &flags);
	} else {
		struct { uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls; } c = { .flags = (uint64_t)flags, .exit_signal = SIGCHLD };
		if (!(kid = (pid_t)syscall(435 /* clone3 */, &c, sizeof c))) _exit(entered(&flags));
	}
	if (kid < 0) { is("the call", errno, 0); return; }
	waitpid(kid, &st, 0);
	if (st) bad = 1;
	if (WIFSIGNALED(st)) printf("FAIL %s, %s: signal %d\n", w, name, WTERMSIG(st));
}

int main(void)
{
	static const char *ways[] = { "unshare", "clone", "clone3" };
	setvbuf(stdout, NULL, _IONBF, 0);
	if (geteuid() == 0 && (setgid(65534) || setuid(65534))) { perror("setuid"); return 1; }
	for (int i = 0; i < 3; i++) {
		try(ways[i], "all made with it", CLONE_NEWUSER | CLONE_NEWNET | CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWPID | CLONE_NEWNS);
		try(ways[i], "the network alone", CLONE_NEWUSER | CLONE_NEWNET);
		try(ways[i], "the host name alone", CLONE_NEWUSER | CLONE_NEWUTS);
		try(ways[i], "none", CLONE_NEWUSER);
	}
	puts(bad ? "FAIL" : "OK");
	return bad;
}
