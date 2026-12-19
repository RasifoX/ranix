/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* RTM_SETLINK with what NetworkManager sends when it takes a device over:
 * IFLA_TXQLEN and IFLA_AF_SPEC { AF_INET6 { IFLA_INET6_ADDR_GEN_MODE none } }.
 * Linux acks it. Root, on lo. OK. */
#include <errno.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int put(char *b, int at, int type, const void *v, int len)
{
	struct nlattr *a = (void *)(b + at);
	a->nla_type = type; a->nla_len = NLA_HDRLEN + len;
	if (v) memcpy(b + at + NLA_HDRLEN, v, len);
	return at + NLA_ALIGN(a->nla_len);
}

static int ask(int s)
{
	char b[256] = { 0 };
	struct nlmsghdr *h = (void *)b;
	struct ifinfomsg *i = NLMSG_DATA(h);
	h->nlmsg_type = RTM_SETLINK; h->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK; h->nlmsg_seq = 1;
	i->ifi_family = AF_UNSPEC; i->ifi_index = (int)if_nametoindex("lo");
	int at = NLMSG_LENGTH(sizeof *i);
	unsigned q = 1000;
	at = put(b, at, IFLA_TXQLEN, &q, 4);
	int spec = at; at = put(b, at, IFLA_AF_SPEC | NLA_F_NESTED, NULL, 0);
	int fam = at;  at = put(b, at, AF_INET6, NULL, 0);
	unsigned char mode = 1;
	at = put(b, at, IFLA_INET6_ADDR_GEN_MODE, &mode, 1);
	((struct nlattr *)(b + fam))->nla_len = at - fam;
	((struct nlattr *)(b + spec))->nla_len = at - spec;
	h->nlmsg_len = at;
	if (send(s, b, at, 0) != at) return -1000;
	char r[512];
	int n = recv(s, r, sizeof r, 0);
	struct nlmsghdr *rh = (void *)r;
	if (n < (int)NLMSG_LENGTH(sizeof(struct nlmsgerr)) || rh->nlmsg_type != NLMSG_ERROR) return -1001;
	return ((struct nlmsgerr *)NLMSG_DATA(rh))->error;
}

int main(void)
{
	int s = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE), bad = 0;
	if (s < 0) { printf("FAIL netlink: %s\n", strerror(errno)); return 1; }
	int e = ask(s);
	if (e) { printf("FAIL RTM_SETLINK txqlen + addrgenmode: %d (%s), Linux 0\n", e, strerror(-e)); bad = 1; }
	puts(bad ? "FAILED" : "OK");
	return bad;
}
