/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Generic netlink's controller and the address attributes systemd reads:
 * a NETLINK_GENERIC socket opens, CTRL_CMD_GETFAMILY names "nlctrl" as id
 * 0x10, a family that is not there is ENOENT (systemd-networkd starts on
 * that), and every RTM_NEWADDR of a dump carries IFA_FLAGS (systemd-resolved
 * refuses an address without it), and the dumps networkd makes at start of
 * tables that may be empty (neighbours, rules, nexthops) end in NLMSG_DONE,
 * not an error. FAIL lines, then OK or FAILED n. */
#include <errno.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int fails;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL %s (errno %d)\n", what, errno); fails++; } } while (0)

static char buf[16384];

static int getfamily(int fd, const char *name, unsigned *id)
{
	struct { struct nlmsghdr h; struct genlmsghdr g; char attrs[64]; } req;
	memset(&req, 0, sizeof req);
	struct nlattr *a = (struct nlattr *)req.attrs;
	size_t nl = strlen(name) + 1;
	a->nla_type = CTRL_ATTR_FAMILY_NAME;
	a->nla_len = (unsigned short)(NLA_HDRLEN + nl);
	memcpy((char *)a + NLA_HDRLEN, name, nl);
	req.h.nlmsg_len = (unsigned)(NLMSG_LENGTH(GENL_HDRLEN) + NLA_ALIGN(a->nla_len));
	req.h.nlmsg_type = GENL_ID_CTRL;
	req.h.nlmsg_flags = NLM_F_REQUEST;
	req.h.nlmsg_seq = 7;
	req.g.cmd = CTRL_CMD_GETFAMILY;
	req.g.version = 1;
	if (send(fd, &req, req.h.nlmsg_len, 0) < 0) return -1000;
	ssize_t n = recv(fd, buf, sizeof buf, 0);
	if (n < (ssize_t)NLMSG_HDRLEN) return -1001;
	struct nlmsghdr *h = (struct nlmsghdr *)buf;
	if (h->nlmsg_type == NLMSG_ERROR) return ((struct nlmsgerr *)NLMSG_DATA(h))->error;
	if (h->nlmsg_type != GENL_ID_CTRL) return -1002;
	char *p = (char *)NLMSG_DATA(h) + GENL_HDRLEN;
	int left = (int)h->nlmsg_len - NLMSG_LENGTH(GENL_HDRLEN);
	while (left >= NLA_HDRLEN) {
		struct nlattr *x = (struct nlattr *)p;
		if (x->nla_len < NLA_HDRLEN) break;
		if (x->nla_type == CTRL_ATTR_FAMILY_ID) { memcpy(id, (char *)x + NLA_HDRLEN, 2); *id &= 0xffff; return 0; }
		left -= NLA_ALIGN(x->nla_len); p += NLA_ALIGN(x->nla_len);
	}
	return -1003;
}

/* A family asked for by an id of n bytes at the message's end: an attribute too
 * short for its type is ERANGE. The socket saw other messages before. */
static void short_id(int fd, unsigned n)
{
	struct { struct nlmsghdr h; struct genlmsghdr g; struct nlattr a; char d[4]; } req;
	memset(&req, 0, sizeof req);
	req.a.nla_type = CTRL_ATTR_FAMILY_ID;
	req.a.nla_len = (unsigned short)(NLA_HDRLEN + n);
	req.d[0] = GENL_ID_CTRL;
	req.h.nlmsg_len = (unsigned)(NLMSG_LENGTH(GENL_HDRLEN) + NLA_ALIGN(req.a.nla_len));
	req.h.nlmsg_type = GENL_ID_CTRL;
	req.h.nlmsg_flags = NLM_F_REQUEST;
	req.g.cmd = CTRL_CMD_GETFAMILY;
	req.g.version = 1;
	int r = 0;
	if (send(fd, &req, req.h.nlmsg_len, 0) < 0 || recv(fd, buf, sizeof buf, 0) < (ssize_t)NLMSG_HDRLEN) r = -1000;
	else if (((struct nlmsghdr *)buf)->nlmsg_type == NLMSG_ERROR) r = ((struct nlmsgerr *)NLMSG_DATA((struct nlmsghdr *)buf))->error;
	if (r != -ERANGE) { printf("FAIL family id of %u bytes: %d, want %d\n", n, r, -ERANGE); fails++; }
}

static void addr_flags(void)
{
	int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	struct { struct nlmsghdr h; struct ifaddrmsg m; } req;
	memset(&req, 0, sizeof req);
	req.h.nlmsg_len = sizeof req;
	req.h.nlmsg_type = RTM_GETADDR;
	req.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	req.m.ifa_family = AF_UNSPEC;
	CHECK(fd >= 0 && send(fd, &req, sizeof req, 0) > 0, "address dump");
	int seen = 0, with = 0;
	for (int done = 0; !done && fd >= 0;) {
		ssize_t n = recv(fd, buf, sizeof buf, 0);
		if (n <= 0) break;
		for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_type == NLMSG_DONE || h->nlmsg_type == NLMSG_ERROR) { done = 1; break; }
			if (h->nlmsg_type != RTM_NEWADDR) continue;
			seen++;
			struct rtattr *a = IFA_RTA(NLMSG_DATA(h));
			int l = (int)IFA_PAYLOAD(h);
			for (; RTA_OK(a, l); a = RTA_NEXT(a, l))
				if (a->rta_type == IFA_FLAGS && RTA_PAYLOAD(a) == 4) { with++; break; }
		}
	}
	CHECK(seen > 0, "an address in the dump");
	if (seen != with) { printf("FAIL IFA_FLAGS on %d of %d addresses\n", with, seen); fails++; }
	if (fd >= 0) close(fd);
}

/* a dump of type ends with NLMSG_DONE, whatever came before it */
static int dump_ends(unsigned short type, unsigned char family)
{
	int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	struct { struct nlmsghdr h; struct rtgenmsg g; char pad[16]; } req;
	memset(&req, 0, sizeof req);
	req.h.nlmsg_len = NLMSG_LENGTH(sizeof(struct rtgenmsg) + 16);
	req.h.nlmsg_type = type;
	req.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	req.g.rtgen_family = family;
	int r = -1;
	if (fd < 0 || send(fd, &req, req.h.nlmsg_len, 0) < 0) goto out;
	for (;;) {
		ssize_t n = recv(fd, buf, sizeof buf, 0);
		if (n <= 0) goto out;
		for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_type == NLMSG_DONE) { r = 0; goto out; }
			if (h->nlmsg_type == NLMSG_ERROR) { r = ((struct nlmsgerr *)NLMSG_DATA(h))->error; goto out; }
		}
	}
out:
	if (fd >= 0) close(fd);
	return r;
}

int main(void)
{
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
	CHECK(fd >= 0, "NETLINK_GENERIC socket");
	if (fd >= 0) {
		unsigned id = 0;
		int r = getfamily(fd, "nlctrl", &id);
		if (r || id != GENL_ID_CTRL) { printf("FAIL nlctrl: %d id %u\n", r, id); fails++; }
		r = getfamily(fd, "rnx_nofamily", &id);
		if (r != -ENOENT) { printf("FAIL missing family: %d, want %d\n", r, -ENOENT); fails++; }
		short_id(fd, 0);
		short_id(fd, 1);
		close(fd);
	}
	addr_flags();
	static const struct { unsigned short t; unsigned char f; const char *name; } d[] = {
		{ RTM_GETNEIGH, AF_UNSPEC, "neighbour dump" }, { RTM_GETRULE, AF_INET, "rule dump" },
		{ RTM_GETNEXTHOP, AF_UNSPEC, "nexthop dump" },
	};
	for (unsigned i = 0; i < sizeof d / sizeof d[0]; i++) {
		int r = dump_ends(d[i].t, d[i].f);
		if (r) { printf("FAIL %s: %d\n", d[i].name, r); fails++; }
	}
	if (fails) { printf("FAILED %d\n", fails); return 1; }
	puts("OK");
	return 0;
}
