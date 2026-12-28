/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Routes added while their device is removed or moved to another network namespace: none
 * is left behind, IPv4 or IPv6. An ordinary user, in a namespace of its own. */
#include "nlink.h"
#include <pthread.h>
#include <stdatomic.h>
#include <sys/prctl.h>

static volatile int stop;
static atomic_int added[2];

static void *adder(void *arg)
{
	int v6 = arg != 0, len = v6 ? 16 : 4;
	for (unsigned k = 0; !stop; k++) {
		unsigned char dst[16] = { 0x20, 1, 0xd, 0xb8, [12] = 0, k >> 16, k >> 8, k };
		if (!v6) dst[0] = 11, dst[1] = k >> 16, dst[2] = k >> 8, dst[3] = k;
		int dev = if_nametoindex("race");
		if (!dev) continue;
		req_t r = start(RTM_NEWROUTE, NLM_F_CREATE | NLM_F_EXCL, sizeof(struct rtmsg));
		struct rtmsg *m = NLMSG_DATA(&r.h);
		*m = (struct rtmsg){ .rtm_family = v6 ? AF_INET6 : AF_INET, .rtm_dst_len = len * 8, .rtm_table = RT_TABLE_MAIN,
			.rtm_protocol = RTPROT_BOOT, .rtm_scope = RT_SCOPE_LINK, .rtm_type = RTN_UNICAST };
		put(&r, RTA_DST, dst, len);
		put(&r, RTA_OIF, &dev, 4);
		if (!say(&r)) added[v6]++;
	}
	return 0;
}

static int left(int family)      /* the unicast routes of the main table */
{
	static char b[65536];
	struct { struct nlmsghdr h; struct rtmsg m; } q = { { sizeof q, RTM_GETROUTE, NLM_F_REQUEST | NLM_F_DUMP, 1, 0 }, { .rtm_family = family } };
	int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE), n = 0, len;
	if (send(s, &q, sizeof q, 0) < 0) return -1;
	while ((len = recv(s, b, sizeof b, 0)) > 0)
		for (struct nlmsghdr *h = (void *)b; NLMSG_OK(h, len); h = NLMSG_NEXT(h, len)) {
			struct rtmsg *m = NLMSG_DATA(h);
			if (h->nlmsg_type != RTM_NEWROUTE) { close(s); return h->nlmsg_type == NLMSG_DONE ? n : -1; }
			n += m->rtm_family == family && m->rtm_table == RT_TABLE_MAIN && m->rtm_type == RTN_UNICAST &&
			     m->rtm_dst_len == (family == AF_INET ? 32 : 128);
		}
	close(s);
	return -1;
}

/* the other namespace: for each byte it removes the device that came and says how many
 * routes had come along */
static void far_end(int in, int out)
{
	char c;
	int n[2] = { 0, 0 };
	if (unshare(CLONE_NEWNET)) n[0] = -1;
	while (write(out, n, sizeof n) == sizeof n && read(in, &c, 1) == 1) {
		n[0] = left(AF_INET), n[1] = left(AF_INET6);
		if (change("race", RTM_DELLINK, 0, 0, 0)) n[0] = -1;
	}
	_exit(0);
}

int main(void)
{
	pthread_t t[4];
	int e, in[2], out[2], n[2], other, rounds = 0;
	char p[64];
	if (setgid(1000) || setuid(1000) || prctl(PR_SET_DUMPABLE, 1) || unshare(CLONE_NEWUSER | CLONE_NEWNET) || pipe(in) || pipe(out)) { perror("FAIL unshare"); return 1; }
	pid_t far = fork();
	if (!far) { close(in[1]); close(out[0]); far_end(in[0], out[1]); }
	close(in[0]); close(out[1]);
	if (read(out[0], n, sizeof n) != sizeof n || n[0]) { printf("FAIL the other namespace\n"); return 1; }
	snprintf(p, sizeof p, "/proc/%d/ns/net", far);
	other = open(p, O_RDONLY | O_CLOEXEC);
	if (other < 0) { perror("FAIL its file"); return 1; }
	for (long i = 0; i < 4; i++) pthread_create(&t[i], 0, adder, (void *)(i & 1));
	time_t end = time(0) + 12;
	while (time(0) < end && !bad) {
		CHECK(!(e = make("dummy", "race", 0, -1)), "make: %s", strerror(e));
		CHECK(!(e = change("race", RTM_SETLINK, 0, 0, 1)), "up: %s", strerror(e));
		usleep(rounds % 7 * 200);
		if (rounds++ & 1) {
			CHECK(!(e = change("race", RTM_NEWLINK, IFLA_NET_NS_FD, other, 0)), "move: %s", strerror(e));
			CHECK(write(in[1], "g", 1) == 1 && read(out[0], n, sizeof n) == sizeof n, "the other namespace went");
			CHECK(!n[0] && !n[1], "round %d: %d and %d routes went along", rounds, n[0], n[1]);
		} else {
			CHECK(!(e = change("race", RTM_DELLINK, 0, 0, 0)), "remove: %s", strerror(e));
		}
		if (rounds % 20) continue;
		usleep(50000);
		n[0] = left(AF_INET); n[1] = left(AF_INET6);
		CHECK(!n[0] && !n[1], "round %d: %d and %d routes of a device that is gone", rounds, n[0], n[1]);
	}
	stop = 1;
	for (int i = 0; i < 4; i++) pthread_join(t[i], 0);
	close(in[1]);
	waitpid(far, 0, 0);
	CHECK(added[0] && added[1], "nothing was added: %d %d", added[0], added[1]);
	printf("%d rounds, %d and %d routes\n%s test_routegone\n", rounds, added[0], added[1], bad ? "FAIL" : "OK");
	return bad != 0;
}
