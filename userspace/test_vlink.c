/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Network devices made over rtnetlink(7): a bridge, veth pairs with one end in another
 * network namespace, as container programs join their containers. Two namespaces speak
 * to each other and to the machine through the bridge; what is removed is gone, with
 * its other end, and what was made in a namespace goes with it. */
#include "nlink.h"

typedef struct { pid_t pid; int ns, go, up; } box_t;
static box_t box(const char *ip, const char *ask)   /* a namespace; its eth0 is waited for, then ip is there */
{
	int up[2], go[2];
	char p[64], c;
	if (pipe(up) || pipe(go)) exit(1);
	box_t b = { .pid = fork() };
	if (!b.pid) {
		close(up[0]); close(go[1]);
		if (unshare(CLONE_NEWNET)) _exit(9);
		if (write(up[1], "n", 1) != 1 || read(go[0], &c, 1) != 1) _exit(8);
		int e = address("eth0", ip) | change("eth0", RTM_SETLINK, 0, 0, 1), s = udp(ip, 7000);
		c = e || s < 0 ? 'e' : 'k';
		if (write(up[1], &c, 1) != 1) _exit(7);
		if (!ask) answer(s);
		_exit(read(go[0], &c, 1) == 1 && echo(ask) ? 0 : 6);
	}
	close(up[1]); close(go[0]);
	if (read(up[0], &c, 1) != 1) exit(1);
	snprintf(p, sizeof(p), "/proc/%d/ns/net", b.pid);
	b.ns = open(p, O_RDONLY | O_CLOEXEC); b.go = go[1]; b.up = up[0];
	return b;
}
static int gone(const char *name)      /* a namespace is taken down a moment after its last user */
{
	for (int i = 0; i < 300 && if_nametoindex(name); i++) nanosleep(&(struct timespec){ 0, 10000000 }, 0);
	return !if_nametoindex(name);
}

static void round_trip(void)
{
	int e, s;
	char c = 0;
	CHECK(!(e = make("bridge", "tbr0", 0, -1)), "bridge: %s", strerror(e));
	if (e) return;
	CHECK((e = make("bridge", "tbr0", 0, -1)) == EEXIST, "a second one of the name: %d", e);
	CHECK(!(e = address("tbr0", "10.77.0.1")), "its address: %d", e);
	CHECK(!(e = change("tbr0", RTM_SETLINK, 0, 0, 1)), "bridge up: %d", e);
	box_t a = box("10.77.0.2", NULL), b = box("10.77.0.3", "10.77.0.2");
	CHECK(!(e = make("veth", "tv0", "eth0", a.ns)), "veth into a: %d", e);
	CHECK(!(e = make("veth", "tv1", "tv1p", -1)), "veth: %d", e);
	CHECK(if_nametoindex("tv1p"), "no other end");
	CHECK(!(e = change("tv1p", RTM_NEWLINK, IFLA_NET_NS_FD, b.ns, 0)), "moved to b: %d", e);
	CHECK(!if_nametoindex("tv1p"), "it is here and there");
	const char *in[] = { "tv0", "tv1" };
	for (int i = 0; i < 2; i++) {
		CHECK(!(e = change(in[i], RTM_SETLINK, IFLA_MASTER, if_nametoindex("tbr0"), 0)), "%s into the bridge: %d", in[i], e);
		CHECK(!(e = change(in[i], RTM_SETLINK, 0, 0, 1)), "%s up: %d", in[i], e);
	}
	if (setns(b.ns, CLONE_NEWNET)) CHECK(0, "setns");
	req_t r = start(RTM_SETLINK, 0, sizeof(struct ifinfomsg));
	r.i.ifi_index = if_nametoindex("tv1p");
	put(&r, IFLA_IFNAME, "eth0", 5);
	CHECK(!(e = say(&r)), "its name in b: %d", e);
	int own = open("/proc/1/ns/net", O_RDONLY);
	if (setns(own, CLONE_NEWNET)) CHECK(0, "setns back");
	close(own);
	CHECK(write(a.go, "g", 1) == 1 && read(a.up, &c, 1) == 1 && c == 'k', "a has no address");
	CHECK(write(b.go, "g", 1) == 1 && read(b.up, &c, 1) == 1 && c == 'k', "b has no address");
	CHECK(echo("10.77.0.2"), "the machine does not reach a");
	CHECK(write(b.go, "g", 1) == 1 && waitpid(b.pid, &s, 0) == b.pid && !s, "b does not reach a: %x", s);
	close(b.ns);
	CHECK(gone("tv1"), "b's end is gone, its other end is not");
	CHECK(!(e = change("tv0", RTM_DELLINK, 0, 0, 0)), "removing tv0: %d", e);
	if (setns(a.ns, CLONE_NEWNET)) CHECK(0, "setns a");
	CHECK(!if_nametoindex("eth0"), "tv0 is removed, its other end is not");
	own = open("/proc/1/ns/net", O_RDONLY);
	if (setns(own, CLONE_NEWNET)) CHECK(0, "setns back");
	close(own);
	kill(a.pid, 9); waitpid(a.pid, &s, 0);
	close(a.ns); close(a.go); close(a.up); close(b.go); close(b.up);
	CHECK(!(e = change("tbr0", RTM_DELLINK, 0, 0, 0)), "removing the bridge: %d", e);
	CHECK(!if_nametoindex("tbr0"), "the bridge is there");
}

int main(void)
{
	int e;
	round_trip();
	if (!bad) for (int i = 0; i < 30; i++) round_trip();
	CHECK((e = make("nokind", "tx0", 0, -1)) == EOPNOTSUPP, "an unknown kind: %d", e);
	CHECK((e = change("lo", RTM_DELLINK, 0, 0, 0)) == EOPNOTSUPP, "removing lo: %d", e);
	CHECK(!(e = make("dummy", "td0", 0, -1)), "dummy: %d", e);
	CHECK(!(e = change("td0", RTM_DELLINK, 0, 0, 0)), "removing it: %d", e);
	pid_t p = fork();
	if (!p) _exit(setuid(1000) || make("bridge", "tbr1", 0, -1) != EPERM);
	waitpid(p, &e, 0);
	CHECK(!e, "a user makes one: %x", e);
	if (!bad) printf("OK test_vlink\n");
	return bad != 0;
}
