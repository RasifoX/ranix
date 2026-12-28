/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A network card as a bridge's port: what is behind the bridge has an address of its own
 * on the wire, so the card has to take in frames that are not for it. Behind QEMU's user
 * network, whose router 10.0.2.2 answers an ARP request to the asker's address alone.
 * A card whose driver cannot do it says so (EOPNOTSUPP). */
#include "nlink.h"
#include <netpacket/packet.h>
#include <sys/ioctl.h>

int main(void)
{
	static const unsigned char mac[6] = { 2, 0, 0, 0x77, 0, 1 };
	const char *card = "eth0";
	int e, up = 0;
	unsigned char f[60] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 2, 0, 0, 0x77, 0, 1, 8, 6, 0, 1, 8, 0, 6, 4, 0, 1,
	                        2, 0, 0, 0x77, 0, 1, 10, 0, 2, 77, 0, 0, 0, 0, 0, 0, 10, 0, 2, 2 }, b[2048];
	if (!if_nametoindex(card)) { printf("skip: no card\nOK test_brcard\n"); return 0; }
	struct ifreq q = { 0 };
	strcpy(q.ifr_name, card);
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	if (!ioctl(s, SIOCGIFFLAGS, &q)) up = q.ifr_flags & IFF_UP;
	if (!up) { change(card, RTM_SETLINK, 0, 0, 1); sleep(3); }
	CHECK(!(e = make("bridge", "bc0", 0, -1)), "bridge: %d", e);
	CHECK(!(e = make("veth", "bc1", "bc2", -1)), "veth: %d", e);
	req_t r = start(RTM_SETLINK, 0, sizeof(struct ifinfomsg));
	r.i.ifi_index = (int)if_nametoindex("bc2");
	put(&r, IFLA_ADDRESS, mac, 6);
	CHECK(!(e = say(&r)), "its address: %d", e);
	int br = (int)if_nametoindex("bc0");
	change("bc0", RTM_SETLINK, 0, 0, 1); change("bc2", RTM_SETLINK, 0, 0, 1);
	CHECK(!(e = change("bc1", RTM_SETLINK, IFLA_MASTER, br, 1)), "veth into the bridge: %d", e);
	e = change(card, RTM_SETLINK, IFLA_MASTER, br, 0);
	if (e == EOPNOTSUPP) {
		printf("the card's driver cannot\n");
	} else {
		CHECK(!e, "card into the bridge: %d", e);
		struct sockaddr_ll l = { .sll_family = AF_PACKET, .sll_protocol = htons(0x0806), .sll_ifindex = (int)if_nametoindex("bc2") };
		int p = socket(AF_PACKET, SOCK_RAW, htons(0x0806)), got = 0;
		CHECK(!bind(p, (void *)&l, sizeof(l)), "bind: %d", errno);
		for (int i = 0; i < 20 && !got; i++) {
			struct pollfd w = { p, POLLIN, 0 };
			if (send(p, f, sizeof(f), 0) != sizeof(f)) usleep(50000);
			while (!got && poll(&w, 1, 200) == 1 && recv(p, b, sizeof(b), 0) >= 42) got = b[21] == 2 && !memcmp(b, mac, 6);
		}
		CHECK(got, "no answer to a station behind the bridge");
		close(p);
		CHECK(!(e = change(card, RTM_SETLINK, IFLA_MASTER, 0, 0)), "out of the bridge: %d", e);
	}
	change("bc1", RTM_DELLINK, 0, 0, 0);
	change("bc0", RTM_DELLINK, 0, 0, 0);
	if (!bad) printf("OK test_brcard\n");
	return bad != 0;
}
