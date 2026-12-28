/* SPDX-License-Identifier: EUPL-1.2 */
/* win_net.c: the resolver of the system for ws2_32.dll, dnsapi.dll and iphlpapi.dll */
#include <errno.h>
#include <ifaddrs.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netpacket/packet.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#define API __attribute__((visibility("default")))
#define AF_INET6_WIN 23

typedef struct { int family; unsigned char addr[16]; unsigned scope; } RXADDR;

/* how many; -1 not known, -2 try again, -3 known, but without such an address */
API int rx_lookup(const char *node, int family, RXADDR *out, int max, char *canon, int cmax)
{
	struct addrinfo h = { .ai_family = family == AF_INET6_WIN ? AF_INET6 : family, .ai_socktype = SOCK_STREAM, .ai_flags = AI_CANONNAME }, *r;
	int e = getaddrinfo(node, NULL, &h, &r), n = 0;
	if (e) return e == EAI_AGAIN ? -2 : e == EAI_NODATA ? -3 : -1;
	if (r->ai_canonname) snprintf(canon, cmax, "%s", r->ai_canonname);
	for (struct addrinfo *p = r; p && n < max; p = p->ai_next) {
		RXADDR *a = &out[n];
		memset(a, 0, sizeof *a);
		if (p->ai_family == AF_INET) { a->family = AF_INET; memcpy(a->addr, &((struct sockaddr_in *)p->ai_addr)->sin_addr, 4); n++; }
		else if (p->ai_family == AF_INET6) { struct sockaddr_in6 *s = (void *)p->ai_addr; a->family = AF_INET6_WIN; memcpy(a->addr, &s->sin6_addr, 16); a->scope = s->sin6_scope_id; n++; }
	}
	freeaddrinfo(r);
	return n;
}

API int rx_reverse(const RXADDR *a, char *out, int max)
{
	struct sockaddr_in6 s6 = { .sin6_family = AF_INET6, .sin6_scope_id = a->scope };
	struct sockaddr_in s4 = { .sin_family = AF_INET };
	memcpy(&s6.sin6_addr, a->addr, 16);
	memcpy(&s4.sin_addr, a->addr, 4);
	return getnameinfo(a->family == AF_INET ? (void *)&s4 : (void *)&s6, a->family == AF_INET ? sizeof s4 : sizeof s6, out, max, NULL, 0, NI_NAMEREQD) ? -1 : 0;
}

/* a name: its port, or -1. No name: the name of the port, 0 or -1 */
API int rx_service(const char *name, int port, const char *proto, char *out, int max)
{
	struct servent s, *r = NULL;
	char b[2048];
	if (name) return getservbyname_r(name, proto, &s, b, sizeof b, &r) || !r ? -1 : ntohs(s.s_port);
	if (getservbyport_r(htons(port), proto, &s, b, sizeof b, &r) || !r) return -1;
	snprintf(out, max, "%s", s.s_name);
	return 0;
}

/* one address of one interface; an interface without any has one entry with family 0. Asked with max 0 it only counts. */
typedef struct { char name[16]; int index, up, loop, mtu, maclen; unsigned char mac[8]; int family; unsigned char addr[16]; unsigned scope; int prefix; } RXIF;
static int bits(const unsigned char *m, int n) { int k = 0; for (int i = 0; i < n; i++) k += __builtin_popcount(m[i]); return k; }
API int rx_interfaces(RXIF *out, int max)
{
	struct ifaddrs *l, *p, *q;
	int n = 0, fd;
	if (getifaddrs(&l)) return -1;
	fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	for (p = l; p; p = p->ifa_next) {
		int f = p->ifa_addr ? p->ifa_addr->sa_family : 0, more = 0;
		if (f == AF_PACKET) for (q = l; q; q = q->ifa_next) more |= q->ifa_addr && !strcmp(q->ifa_name, p->ifa_name) && (q->ifa_addr->sa_family == AF_INET || q->ifa_addr->sa_family == AF_INET6);
		if ((f != AF_INET && f != AF_INET6 && f != AF_PACKET) || more) continue;
		if (!max) { n++; continue; }
		if (n == max) break;
		RXIF *r = &out[n++];
		struct ifreq i;
		memset(r, 0, sizeof *r);
		memset(&i, 0, sizeof i);
		snprintf(r->name, sizeof r->name, "%s", p->ifa_name);
		snprintf(i.ifr_name, sizeof i.ifr_name, "%s", p->ifa_name);
		r->index = if_nametoindex(p->ifa_name);
		r->up = !!(p->ifa_flags & IFF_UP);
		r->loop = !!(p->ifa_flags & IFF_LOOPBACK);
		if (fd >= 0 && !ioctl(fd, SIOCGIFMTU, &i)) r->mtu = i.ifr_mtu;
		for (q = l; q; q = q->ifa_next) if (q->ifa_addr && q->ifa_addr->sa_family == AF_PACKET && !strcmp(q->ifa_name, p->ifa_name) && !r->loop) {
			struct sockaddr_ll *s = (void *)q->ifa_addr;
			r->maclen = s->sll_halen > 8 ? 8 : s->sll_halen;
			memcpy(r->mac, s->sll_addr, r->maclen);
		}
		if (f == AF_INET) {
			r->family = AF_INET;
			memcpy(r->addr, &((struct sockaddr_in *)p->ifa_addr)->sin_addr, 4);
			if (p->ifa_netmask) r->prefix = bits((void *)&((struct sockaddr_in *)p->ifa_netmask)->sin_addr, 4);
		} else if (f == AF_INET6) {
			struct sockaddr_in6 *s = (void *)p->ifa_addr;
			r->family = AF_INET6_WIN;
			memcpy(r->addr, &s->sin6_addr, 16);
			r->scope = s->sin6_scope_id;
			if (p->ifa_netmask) r->prefix = bits((void *)&((struct sockaddr_in6 *)p->ifa_netmask)->sin6_addr, 16);
		}
	}
	if (fd >= 0) close(fd);
	freeifaddrs(l);
	return n;
}

/* the way to an address, as the kernel would take it; 0 or an errno */
typedef struct { int index, prefix, gateway; unsigned metric; unsigned char src[16], gw[16], dst[16]; } RXROUTE;
static int ask_route(int family, const void *to, const void *from, int index, unsigned flags, RXROUTE *r)
{
	struct { struct nlmsghdr h; struct rtmsg m; char room[128]; } q = { .h = { .nlmsg_type = RTM_GETROUTE, .nlmsg_flags = NLM_F_REQUEST }, .m = { .rtm_family = family, .rtm_flags = flags } };
	union { struct nlmsghdr h; char b[4096]; } a;
	int n = family == AF_INET ? 4 : 16, fd, k;
	char *p = (char *)&q + NLMSG_LENGTH(sizeof q.m);
#define PUT(type, data, size) do { struct rtattr *t = (void *)p; t->rta_type = type; t->rta_len = RTA_LENGTH(size); memcpy(RTA_DATA(t), data, size); p += RTA_ALIGN(t->rta_len); } while (0)
	PUT(RTA_DST, to, n);
	q.m.rtm_dst_len = n * 8;
	if (from) { PUT(RTA_SRC, from, n); q.m.rtm_src_len = n * 8; }
	if (index) PUT(RTA_OIF, &index, 4);
	q.h.nlmsg_len = p - (char *)&q;
	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd < 0) return errno;
	k = send(fd, &q, q.h.nlmsg_len, 0) < 0 ? -1 : recv(fd, &a, sizeof a, 0);
	int e = errno;
	close(fd);
	if (k < 0) return e;
	if (!NLMSG_OK(&a.h, (unsigned)k)) return EPROTO;
	if (a.h.nlmsg_type == NLMSG_ERROR) return -((struct nlmsgerr *)NLMSG_DATA(&a.h))->error;
	if (a.h.nlmsg_type != RTM_NEWROUTE) return EPROTO;
	struct rtmsg *m = NLMSG_DATA(&a.h);
	memset(r, 0, sizeof *r);
	r->prefix = m->rtm_dst_len;
	int left = RTM_PAYLOAD(&a.h);
	for (struct rtattr *t = RTM_RTA(m); RTA_OK(t, left); t = RTA_NEXT(t, left)) {
		int size = RTA_PAYLOAD(t);
		switch (t->rta_type) {
		case RTA_OIF: if (size == 4) memcpy(&r->index, RTA_DATA(t), 4); break;
		case RTA_PRIORITY: if (size == 4) memcpy(&r->metric, RTA_DATA(t), 4); break;
		case RTA_GATEWAY: if (size == n) { memcpy(r->gw, RTA_DATA(t), n); r->gateway = 1; } break;
		case RTA_PREFSRC: if (size == n) memcpy(r->src, RTA_DATA(t), n); break;
		case RTA_DST: if (size == n) memcpy(r->dst, RTA_DATA(t), n); break;
		}
	}
	return 0;
}
API int rx_route(int family, const void *to, const void *from, int index, RXROUTE *r)
{
	RXROUTE whole;
	if (family == AF_INET6_WIN) family = AF_INET6;
	int e = ask_route(family, to, from, index, 0, r);
	if (e) return e;
	/* the entry it comes from, with its prefix; an old kernel gives the address itself */
	if (!ask_route(family, to, from, index, RTM_F_FIB_MATCH, &whole)) { r->prefix = whole.prefix; r->metric = whole.metric; memcpy(r->dst, whole.dst, sizeof r->dst); }
	return 0;
}
