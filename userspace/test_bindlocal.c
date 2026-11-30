// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* An IPv4 socket binds only to an address that is the machine's, as Linux with
 * ip_nonlocal_bind off: 10.255.254.253 (no device has it) is EADDRNOTAVAIL,
 * while the wildcard, loopback (127.0.0.1, 127.1.2.3), multicast and the
 * limited broadcast bind; IP_FREEBIND lets a socket bind to an address not
 * ours yet (a service started before its address). Ranix took any address
 * (LTP bind01). OK. */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

static int try_bind(const char *ip, int freebind)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	if (freebind) { int one = 1; setsockopt(s, IPPROTO_IP, IP_FREEBIND, &one, sizeof one); }
	struct sockaddr_in a = { .sin_family = AF_INET };
	inet_pton(AF_INET, ip, &a.sin_addr);
	int r = bind(s, (struct sockaddr *)&a, sizeof a);
	int e = r ? errno : 0;
	close(s);
	return e;
}

int main(void)
{
	static const char *ok[] = { "0.0.0.0", "127.0.0.1", "127.1.2.3", "224.0.0.251", "255.255.255.255" };
	for (unsigned i = 0; i < sizeof ok / sizeof ok[0]; i++)
		if (try_bind(ok[i], 0)) { printf("FAIL bind to %s: errno %d\n", ok[i], errno); return 1; }
	int e = try_bind("10.255.254.253", 0);
	if (e != EADDRNOTAVAIL) { printf("FAIL bind to a non-local address: errno %d, want EADDRNOTAVAIL\n", e); return 1; }
	if (try_bind("10.255.254.253", 1)) { puts("FAIL IP_FREEBIND bind to a non-local address"); return 1; }
	puts("OK");
	return 0;
}
