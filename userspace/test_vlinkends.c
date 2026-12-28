/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Network devices made over rtnetlink(7) where two things meet: namespaces that end while
 * the other ends of their veths are moved, joined and removed; a name that is taken where
 * a device goes; the carrier of the end that stays; an index asked for; sockets of a
 * device that is gone; and many devices of a user of its own namespace. */
#include "nlink.h"
#include <netpacket/packet.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
static int own;

static int ns_of(pid_t p)
{
	char b[64];
	snprintf(b, sizeof(b), "/proc/%d/ns/net", p);
	return open(b, O_RDONLY | O_CLOEXEC);
}
static void in(int ns) { if (setns(ns, CLONE_NEWNET)) { printf("setns: %s\n", strerror(errno)); exit(1); } }
static int new_ns(void)            /* made, and left again */
{
	if (unshare(CLONE_NEWNET)) exit(1);
	int f = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
	in(own);
	return f;
}
static int flags_of(const char *n)
{
	struct ifreq r = { 0 };
	strcpy(r.ifr_name, n);
	int s = socket(AF_INET, SOCK_DGRAM, 0), e = ioctl(s, SIOCGIFFLAGS, &r);
	close(s);
	return e ? -1 : (unsigned short)r.ifr_flags;
}
static int runs(const char *n, int want)      /* its carrier; Linux looks at it once a second */
{
	for (int i = 0; i < 300 && !!(flags_of(n) & IFF_RUNNING) != want; i++) usleep(10000);
	return !!(flags_of(n) & IFF_RUNNING);
}
static int make_at(const char *name, int index)
{
	req_t r = start(RTM_NEWLINK, NLM_F_CREATE | NLM_F_EXCL, sizeof(struct ifinfomsg));
	r.i.ifi_index = index;
	put(&r, IFLA_IFNAME, name, (int)strlen(name) + 1);
	struct rtattr *li = put(&r, IFLA_LINKINFO, 0, 0);
	put(&r, IFLA_INFO_KIND, "dummy", 5);
	end(&r, li);
	return say(&r);
}
static int move(const char *name, int ns, const char *as)
{
	req_t r = start(RTM_NEWLINK, 0, sizeof(struct ifinfomsg));
	r.i.ifi_index = (int)if_nametoindex(name);
	put(&r, IFLA_NET_NS_FD, &ns, 4);
	if (as) put(&r, IFLA_IFNAME, as, (int)strlen(as) + 1);
	return say(&r);
}

static void moves(void)
{
	int e, n = new_ns(), i;
	in(n); make("dummy", "ve0", 0, -1); make("dummy", "ve9", 0, -1); in(own);
	make("dummy", "ve0", 0, -1);
	CHECK((e = move("ve0", n, 0)) == EEXIST, "onto a taken name: %d", e);
	CHECK(if_nametoindex("ve0"), "it went all the same");
	CHECK((e = move("ve0", n, "ve9")) == EEXIST, "as a taken name: %d", e);
	make("dummy", "ve1", 0, -1);
	CHECK(!(e = move("ve0", n, "ve1")), "with a name that is taken only here: %d", e);
	CHECK(if_nametoindex("ve1") && !if_nametoindex("ve0"), "the wrong one went");
	in(n); CHECK(if_nametoindex("ve1"), "it is not there"); in(own);
	change("ve1", RTM_DELLINK, 0, 0, 0);

	make("veth", "va", "vb", -1);
	change("va", RTM_SETLINK, 0, 0, 1); change("vb", RTM_SETLINK, 0, 0, 1);
	CHECK(runs("va", 1), "va has no carrier");
	CHECK(!(e = move("vb", n, 0)), "moving: %d", e);
	CHECK(!runs("va", 0), "the other end went down with its move, va runs on");
	change("va", RTM_DELLINK, 0, 0, 0);

	CHECK(!(e = make_at("vi0", 777)), "an index asked for: %d", e);
	CHECK((i = (int)if_nametoindex("vi0")) == 777, "777 asked for, it has %d", i);
	CHECK((e = make_at("vi1", 777)) == EEXIST, "the same again: %d", e);
	CHECK((e = make_at("vi1", -5)) != 0, "a negative one");
	CHECK(!(e = move("vi0", n, 0)), "moving: %d", e);
	in(n); CHECK((i = (int)if_nametoindex("vi0")) == 777, "free there, it has %d", i);
	make("dummy", "vi2", 0, -1); CHECK((i = (int)if_nametoindex("vi2")) < 777, "the next one: %d", i); in(own);
	CHECK(!(e = make_at("vi1", 0x7fffffff)), "the last index: %d", e);
	CHECK(!(e = make("dummy", "vi3", 0, -1)), "one after it: %d", e);
	CHECK((i = (int)if_nametoindex("vi3")) > 0 && i < 777, "it has %d", i);
	change("vi1", RTM_DELLINK, 0, 0, 0); change("vi3", RTM_DELLINK, 0, 0, 0);
	close(n);
}

static void sockets_of(int moved)
{
	char b[2048];
	struct sockaddr_ll l = { .sll_family = AF_PACKET, .sll_protocol = htons(3) };
	socklen_t ln = sizeof(l);
	int e, n = new_ns(), s = socket(AF_PACKET, SOCK_RAW, htons(3)), u = socket(AF_INET, SOCK_DGRAM, 0);
	make("dummy", "vp", 0, -1); change("vp", RTM_SETLINK, 0, 0, 1);
	l.sll_ifindex = (int)if_nametoindex("vp");
	CHECK(!bind(s, (void *)&l, sizeof(l)), "bind: %d", errno);
	CHECK(!setsockopt(u, SOL_SOCKET, SO_BINDTODEVICE, "vp", 3), "SO_BINDTODEVICE: %d", errno);
	while (recv(s, b, sizeof(b), MSG_DONTWAIT) > 0) ;
	pid_t p = fork();                       /* one that waits hears of it as well */
	if (!p) { alarm(5); ssize_t r; while ((r = recv(s, b, sizeof(b), 0)) > 0) ; _exit(r < 0 && errno == ENETDOWN ? 0 : 1); }
	usleep(100000);
	CHECK(!(e = moved ? move("vp", n, 0) : change("vp", RTM_DELLINK, 0, 0, 0)), "it goes: %d", e);
	waitpid(p, &e, 0);
	CHECK(!e, "moved %d: a waiting packet socket: %x", moved, e);
	CHECK(!getsockname(s, (void *)&l, &ln) && l.sll_ifindex == -1, "moved %d: it is bound to %d", moved, l.sll_ifindex);
	echo("127.0.0.1");
	CHECK(recv(s, b, sizeof(b), MSG_DONTWAIT) < 0, "moved %d: a packet of another device", moved);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(7000), .sin_addr.s_addr = inet_addr("127.0.0.1") };
	e = sendto(u, "x", 1, 0, (void *)&a, sizeof(a)) < 0 ? errno : 0;
	CHECK(e == ENODEV || e == ENETUNREACH, "moved %d: sent through a device that is gone: %d", moved, e);
	close(s); close(u); close(n);
}

/* n more devices of an ordinary user's, the kernel picking their names: seconds */
static double more(int n)
{
	double t = now();
	for (int i = 0, e; i < n; i++) if ((e = make("dummy", "vm%d", 0, -1))) { printf("FAIL device %d: %s\n", i, strerror(e)); _exit(1); }
	return now() - t;
}
static void many(void)
{
	int e;
	pid_t p = fork();
	if (!p) {
		if (setuid(1000) || unshare(CLONE_NEWUSER | CLONE_NEWNET)) { printf("skip: no user namespace\n"); _exit(0); }
		more(100);
		double first = more(400); more(1200); double last = more(400);
		printf("400 devices %.3f s, after 1700 others %.3f s\n", first, last);
		if (if_nametoindex("vm2099") == 0) _exit(1);
		change("vm7", RTM_DELLINK, 0, 0, 0); change("vm1500", RTM_DELLINK, 0, 0, 0);
		more(1);
		if (!if_nametoindex("vm7") || if_nametoindex("vm1500")) _exit(2);
		_exit(last > 6 * first + 0.2 ? 3 : 0);
	}
	waitpid(p, &e, 0);
	CHECK(!e, "many devices: %x", e);
}

static long mem_free(void)              /* kB */
{
	char l[128];
	long v = 0;
	FILE *f = fopen("/proc/meminfo", "r");
	while (f && fgets(l, sizeof(l), f)) if (sscanf(l, "MemAvailable: %ld", &v) == 1) break;
	if (f) fclose(f);
	return v;
}
/* Two bridges with three veths between them: one broadcast goes round for good and each
 * time becomes more. What waits has a limit, and the rest of the network goes on. */
static void loop(void)
{
	char a[8], b[8];
	make("bridge", "vl0", 0, -1); make("bridge", "vl1", 0, -1);
	int i0 = (int)if_nametoindex("vl0"), i1 = (int)if_nametoindex("vl1");
	change("vl0", RTM_SETLINK, 0, 0, 1); change("vl1", RTM_SETLINK, 0, 0, 1);
	for (int i = 0; i < 3; i++) {
		snprintf(a, sizeof(a), "vla%d", i); snprintf(b, sizeof(b), "vlb%d", i);
		make("veth", a, b, -1);
		change(a, RTM_SETLINK, IFLA_MASTER, i0, 1); change(b, RTM_SETLINK, IFLA_MASTER, i1, 1);
	}
	long before = mem_free(), least = before;
	struct sockaddr_ll l = { .sll_family = AF_PACKET, .sll_ifindex = i0 };
	unsigned char f[60] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 2, 0, 0, 0, 0, 9, 0x88, 0xb5 };
	int s = socket(AF_PACKET, SOCK_RAW, 0);
	CHECK(sendto(s, f, sizeof(f), 0, (void *)&l, sizeof(l)) == sizeof(f), "send: %d", errno);
	close(s);
	for (int i = 0; i < 300; i++) { long m = mem_free(); if (m < least) least = m; usleep(10000); }
	printf("the loop took %ld kB\n", before - least);
	CHECK(before - least < 150000, "the loop takes memory without end: %ld kB", before - least);
	for (int i = 0; i < 3; i++) { snprintf(a, sizeof(a), "vla%d", i); change(a, RTM_DELLINK, 0, 0, 0); }
	change("vl0", RTM_DELLINK, 0, 0, 0); change("vl1", RTM_DELLINK, 0, 0, 0);
	CHECK(echo("127.0.0.1"), "no network after the loop");
}

static void ends_while(int w, double stop, unsigned *rounds)
{
	srand((unsigned)w + 1);
	unshare(CLONE_NEWNET);
	int other[2];
	make("bridge", "br", 0, -1); change("br", RTM_SETLINK, 0, 0, 1);
	pid_t o = fork();
	if (!o) { unshare(CLONE_NEWNET); pause(); }
	usleep(20000);
	other[0] = ns_of(o);
	for (unsigned c = 0; now() < stop; c++, ++*rounds) {
		int g[2];
		char x;
		if (pipe(g)) _exit(1);
		pid_t k = fork();
		if (!k) { close(g[1]); unshare(CLONE_NEWNET); if (read(g[0], &x, 1) < 0) _exit(1); for (volatile int i = rand() % 20000; i > 0; i--) ; _exit(0); }
		close(g[0]); usleep(300);
		int kf = ns_of(k);
		make("veth", "a", "b", kf); close(kf);
		srand(c * 8 + (unsigned)w);
		close(g[1]);                    /* its last task goes, and with it the namespace */
		for (volatile int i = rand() % 60000; i > 0; i--) ;
		if (c % 4 < 2) change("a", RTM_NEWLINK, IFLA_NET_NS_FD, other[0], 0);
		else if (c % 4 == 2) change("a", RTM_SETLINK, IFLA_MASTER, (int)if_nametoindex("br"), 1);
		else change("a", RTM_DELLINK, 0, 0, 0);
		waitpid(k, 0, 0);
	}
	kill(o, 9); waitpid(o, 0, 0);
	_exit(0);
}
static void race(void)
{
	unsigned *n = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0), all = 0;
	double stop = now() + 10;
	pid_t p[8];
	for (int w = 0; w < 8; w++) if (!(p[w] = fork())) ends_while(w, stop, n + w);
	for (int w = 0; w < 8; w++) { waitpid(p[w], 0, 0); all += n[w]; }
	printf("%u namespaces ended\n", all);
	CHECK(echo("127.0.0.1"), "no network any more");
	int e, f = new_ns();
	CHECK(!(e = make("veth", "last", "b", f)), "veth: %d", e);
	close(f);
	int i;
	for (i = 0; i < 500 && if_nametoindex("last"); i++) usleep(10000);
	CHECK(i < 500, "a namespace that ended is not taken down");
}

int main(void)
{
	if (unshare(CLONE_NEWNET)) return 1;
	own = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
	setvbuf(stdout, 0, _IONBF, 0);
	change("lo", RTM_SETLINK, 0, 0, 1);
	pid_t a = fork();
	if (!a) answer(udp("127.0.0.1", 7000));
	usleep(50000);
	moves();
	sockets_of(0);
	sockets_of(1);
	many();
	loop();
	race();
	kill(a, 9); waitpid(a, 0, 0);
	if (!bad) printf("OK test_vlinkends\n");
	return bad != 0;
}
