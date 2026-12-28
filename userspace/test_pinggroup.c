/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* net.ipv4.ping_group_range (icmp(7)): whose groups may make a ping socket, IPv4's and
 * IPv6's. Container programs set it to "0 0" in every container's namespace. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <netinet/in.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static const char file[] = "/proc/sys/net/ipv4/ping_group_range";
static int set(const char *v)
{
	int f = open(file, O_WRONLY), r = f < 0 ? errno : write(f, v, strlen(v)) < 0 ? errno : 0;
	if (f >= 0) close(f);
	return r;
}
static int is(const char *v)
{
	char b[64] = "";
	int f = open(file, O_RDONLY);
	if (f < 0 || read(f, b, sizeof(b) - 1) < 0) return 0;
	close(f);
	if (strcmp(b, v)) printf("it reads %s", b);
	return !strcmp(b, v);
}
/* a ping socket of somebody with this group and this supplementary one: 0 or the errno */
static int asks(gid_t g, gid_t more)
{
	int s;
	pid_t p = fork();
	if (!p) {
		if (setgroups(1, &more) || setgid(g) || setuid(1000)) _exit(255);
		int a = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP) < 0 ? errno : 0;
		int b = socket(AF_INET6, SOCK_DGRAM, IPPROTO_ICMPV6) < 0 ? errno : 0;
		_exit(a == b ? a : 254);
	}
	waitpid(p, &s, 0);
	return WEXITSTATUS(s);
}

int main(void)
{
	int e;
	if (unshare(CLONE_NEWNET)) return 1;
	CHECK(!(e = set("0 0\n")), "0 0: %d", e);
	CHECK(is("0\t0\n"), "after 0 0");
	CHECK((e = asks(1000, 1000)) == EACCES, "0 0, group 1000: %d", e);
	CHECK((e = asks(1000, 0)) == 0, "0 0, group 0 among the others: %d", e);
	CHECK((e = asks(0, 1000)) == 0, "0 0, group 0: %d", e);
	CHECK(!(e = set("900 1000")), "900 1000: %d", e);
	CHECK((e = asks(1000, 5)) == 0, "900 1000, group 1000: %d", e);
	CHECK((e = asks(1001, 5)) == EACCES, "900 1000, group 1001: %d", e);
	CHECK(!(e = set("9 5")), "9 5: %d", e);
	CHECK(is("1\t0\n"), "after 9 5");
	CHECK((e = asks(9, 5)) == EACCES, "nobody, group 9: %d", e);
	CHECK((e = set("no")) == EINVAL, "a word: %d", e);
	CHECK(is("1\t0\n"), "after a word");
	if (!bad) printf("OK test_pinggroup\n");
	return bad != 0;
}
