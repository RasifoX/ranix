// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* struct ifreq and struct ifconf as this ABI has them: the interface ioctls
 * write no byte past the caller's struct ifreq (on a 32-bit arch it is 32
 * bytes, not 64-bit Linux's 40: the extra 8 landed on udhcpd's stack and it
 * died on the first DISCOVER), and SIOCGIFCONF finds the caller's buffer
 * where this ABI puts the pointer and fills whole entries. OK. */
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define GUARD 16

int main(void)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0), bad = 0;
	if (s < 0) { puts("FAIL socket"); return 1; }
	static const struct { unsigned long cmd; const char *name; } q[] = {
		{SIOCGIFADDR, "SIOCGIFADDR"}, {SIOCGIFNETMASK, "SIOCGIFNETMASK"},
		{SIOCGIFFLAGS, "SIOCGIFFLAGS"}, {SIOCGIFMTU, "SIOCGIFMTU"},
		{SIOCGIFINDEX, "SIOCGIFINDEX"}, {SIOCGIFHWADDR, "SIOCGIFHWADDR"},
		{SIOCGIFTXQLEN, "SIOCGIFTXQLEN"}, {SIOCGIFBRDADDR, "SIOCGIFBRDADDR"},
	};
	for (unsigned i = 0; i < sizeof q / sizeof q[0]; i++) {
		unsigned char b[sizeof(struct ifreq) + GUARD];
		memset(b, 0xa5, sizeof b);
		struct ifreq *r = (struct ifreq *)b;
		memset(r, 0, sizeof *r);
		strcpy(r->ifr_name, "lo");
		if (ioctl(s, q[i].cmd, r) < 0) { printf("FAIL %s on lo\n", q[i].name); bad = 1; continue; }
		for (int g = 0; g < GUARD; g++)
			if (b[sizeof(struct ifreq) + g] != 0xa5) {
				printf("FAIL %s wrote past struct ifreq (%zu bytes)\n", q[i].name, sizeof(struct ifreq));
				bad = 1; break;
			}
	}

	struct { struct ifreq r[2]; unsigned char g[GUARD]; } c;
	memset(&c, 0xa5, sizeof c);
	struct ifconf ic = { .ifc_len = (int)sizeof c.r, .ifc_req = c.r };
	if (ioctl(s, SIOCGIFCONF, &ic) < 0) { puts("FAIL SIOCGIFCONF"); bad = 1; }
	else {
		if (ic.ifc_len <= 0 || ic.ifc_len > (int)sizeof c.r || ic.ifc_len % (int)sizeof(struct ifreq))
			{ printf("FAIL SIOCGIFCONF length %d (entry %zu)\n", ic.ifc_len, sizeof(struct ifreq)); bad = 1; }
		for (int g = 0; g < GUARD; g++)
			if (c.g[g] != 0xa5) { puts("FAIL SIOCGIFCONF wrote past the buffer"); bad = 1; break; }
		int lo = 0;
		for (int i = 0; i < ic.ifc_len / (int)sizeof(struct ifreq); i++)
			if (!strcmp(c.r[i].ifr_name, "lo")) lo = 1;
		if (ic.ifc_len > 0 && !lo && ic.ifc_len / (int)sizeof(struct ifreq) < 2)
			{ puts("FAIL SIOCGIFCONF entries carry no interface names"); bad = 1; }
	}
	close(s);
	if (bad) return 1;
	puts("OK");
	return 0;
}
