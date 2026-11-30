// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* socketpair and accept answer as Linux. An INET socketpair goes through
 * socket()'s checks (a bad type EINVAL, a protocol the type does not carry
 * EPROTONOSUPPORT) and then has no pair: EOPNOTSUPP; Ranix said EAFNOSUPPORT
 * for all (LTP socketpair01). accept on a datagram socket is EOPNOTSUPP,
 * not EINVAL (accept01), while an AF_UNIX seqpacket listener still accepts.
 * OK. */
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

int main(void)
{
	static const struct { int d, t, p, err; const char *n; } t[] = {
		{ AF_INET, 75, 0, EINVAL, "INET bad type" },
		{ AF_INET, SOCK_DGRAM, 17, EOPNOTSUPP, "UDP pair" },
		{ AF_INET, SOCK_DGRAM, 6, EPROTONOSUPPORT, "TCP dgram pair" },
		{ AF_INET, SOCK_STREAM, 6, EOPNOTSUPP, "TCP pair" },
		{ AF_INET, SOCK_STREAM, 1, EPROTONOSUPPORT, "ICMP stream pair" },
		{ 0, SOCK_STREAM, 0, EAFNOSUPPORT, "domain 0 pair" },
	};
	int sv[2];
	for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++)
		if (socketpair(t[i].d, t[i].t, t[i].p, sv) != -1 || errno != t[i].err) {
			printf("FAIL %s: errno %d, want %d\n", t[i].n, errno, t[i].err);
			return 1;
		}
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) { puts("FAIL unix pair"); return 1; }
	close(sv[0]); close(sv[1]);

	int u = socket(AF_INET, SOCK_DGRAM, 0);
	if (accept(u, NULL, NULL) != -1 || errno != EOPNOTSUPP) { printf("FAIL accept on UDP: errno %d, want EOPNOTSUPP\n", errno); return 1; }
	close(u);

	int l = socket(AF_UNIX, SOCK_SEQPACKET, 0), c = socket(AF_UNIX, SOCK_SEQPACKET, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	strcpy(a.sun_path + 1, "ranix-sockerr");   /* abstract */
	socklen_t al = (socklen_t)(sizeof(sa_family_t) + 1 + strlen("ranix-sockerr"));
	if (l < 0 || c < 0 || bind(l, (void *)&a, al) || listen(l, 1) || connect(c, (void *)&a, al)) { puts("FAIL seqpacket setup"); return 1; }
	int s = accept(l, NULL, NULL);
	if (s < 0) { printf("FAIL accept on a seqpacket listener: errno %d\n", errno); return 1; }
	close(s); close(c); close(l);
	puts("OK");
	return 0;
}
