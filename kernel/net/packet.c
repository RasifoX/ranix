/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* AF_PACKET's socket options and its memory-mapped receive ring, TPACKET_V2
 * (Linux Documentation/networking/packet_mmap.rst). libpcap 1.10 captures only
 * through a ring: it asks for TPACKET_V3, takes V2 when told EINVAL, and
 * without either tcpdump stopped ("memory-mapped capture"). V2 is a ring of
 * fixed frames: the kernel fills the frame at its head when that frame's
 * status is TP_STATUS_KERNEL and hands it over as TP_STATUS_USER; the reader
 * gives it back by writing TP_STATUS_KERNEL. A full ring drops, counted.
 *
 * The ring is made of single pages, each with a reference of its own for
 * every mapping (packet_ring_mmap): closing the socket drops the ring's and
 * munmap the mapping's, and the last frees it, so a mapping that outlives the
 * socket reads freed memory never, and nothing leaks either. Frames may span
 * pages; every access goes through ring_at/ring_copy. */
#include <kernel/net/socket.h>
#include <kernel/net/net.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include <kernel/proc.h>
#include <kernel/time.h>
#include <kernel/hal.h>
#include <kernel/errno.h>
#include <kernel/net/bpf.h>
#include <asm/mmu.h>

#define PACKET_ADD_MEMBERSHIP  1
#define PACKET_DROP_MEMBERSHIP 2
#define PACKET_RX_RING         5
#define PACKET_STATISTICS      6
#define PACKET_AUXDATA         8
#define PACKET_VERSION        10
#define PACKET_HDRLEN         11
#define PACKET_RESERVE        12
#define PACKET_VNET_HDR       15
#define VNET_HDR_LEN          10   /* struct virtio_net_hdr */
#define PACKET_IGNORE_OUTGOING 23

#define TPACKET_V1 0
#define TPACKET_V2 1
#define TP_STATUS_KERNEL 0u
#define TP_STATUS_USER   1u
#define TP_STATUS_LOSING 4u

#define TPACKET_ALIGN(x) (((x) + 15u) & ~15u)
#define RING_MAX_BYTES   (64u << 20)

struct tpacket2_hdr {
	uint32_t tp_status, tp_len, tp_snaplen;
	uint16_t tp_mac, tp_net;
	uint32_t tp_sec, tp_nsec;
	uint16_t tp_vlan_tci, tp_vlan_tpid;
	uint8_t  tp_padding[4];
};
_Static_assert(sizeof(struct tpacket2_hdr) == 32, "tpacket2_hdr");

struct tpacket_hdr_v1 {   /* TPACKET_V1's header, its size only (PACKET_HDRLEN) */
	unsigned long tp_status;
	uint32_t tp_len, tp_snaplen;
	uint16_t tp_mac, tp_net;
	uint32_t tp_sec, tp_usec;
};

struct sockaddr_ll_k {
	uint16_t sll_family, sll_protocol;
	int32_t  sll_ifindex;
	uint16_t sll_hatype;
	uint8_t  sll_pkttype, sll_halen;
	uint8_t  sll_addr[8];
};
_Static_assert(sizeof(struct sockaddr_ll_k) == 20, "sockaddr_ll");

#define TPACKET2_HDRLEN (TPACKET_ALIGN(sizeof(struct tpacket2_hdr)) + sizeof(struct sockaddr_ll_k))

struct tpacket_req { uint32_t tp_block_size, tp_block_nr, tp_frame_size, tp_frame_nr; };

typedef struct pk_ring {
	uint32_t frame_size, frame_nr, per_block, block_size;
	uint32_t head;      /* the frame the kernel fills next */
	uint32_t npages;
	uint64_t page[];    /* physical, one reference each */
} pk_ring_t;

/* the ring's byte at off, as a kernel address */
static uint8_t *ring_at(pk_ring_t *r, uint64_t off)
{
	return (uint8_t *)PHYS_TO_VIRT(r->page[off / PAGE_SIZE]) + off % PAGE_SIZE;
}

/* the frame's offset: frames fill each block from its start, as Linux lays them */
static uint64_t frame_off(pk_ring_t *r, uint32_t idx)
{
	return (uint64_t)(idx / r->per_block) * r->block_size + (uint64_t)(idx % r->per_block) * r->frame_size;
}

static void ring_copy(pk_ring_t *r, uint64_t off, const void *src, uint32_t n)
{
	const uint8_t *p = src;
	while (n) {
		uint32_t room = PAGE_SIZE - (uint32_t)(off % PAGE_SIZE);
		uint32_t k = n < room ? n : room;
		memcpy(ring_at(r, off), p, k);
		off += k; p += k; n -= k;
	}
}

/* a frame's status word: 16-aligned at the frame's start, never across a page */
static volatile uint32_t *frame_status(pk_ring_t *r, uint32_t idx)
{
	return (volatile uint32_t *)ring_at(r, frame_off(r, idx));
}

static void ring_drop(pk_ring_t *r)
{
	if (!r) return;
	for (uint32_t i = 0; i < r->npages; i++) pmm_free((void *)r->page[i]);
	kfree(r);
}

void packet_ring_free(socket_t *s)
{
	uint64_t f = spin_lock_irq(&s->recv_lock);
	pk_ring_t *r = s->pk_ring;
	s->pk_ring = NULL;
	spin_unlock_irq(&s->recv_lock, f);
	ring_drop(r);
}

static long ring_set(socket_t *s, const struct tpacket_req *q)
{
	if (s->pk_version != TPACKET_V2) return -EINVAL;   /* V1 rings: nothing asks for them */
	if (!q->tp_block_nr && !q->tp_frame_nr) {        /* no ring: back to recvfrom */
		uint64_t f = spin_lock_irq(&s->recv_lock);
		pk_ring_t *old = s->pk_ring;
		s->pk_ring = NULL;
		spin_unlock_irq(&s->recv_lock, f);
		ring_drop(old);
		return 0;
	}
	if (s->pk_ring) return -EBUSY;
	if (!q->tp_block_size || q->tp_block_size % PAGE_SIZE || !q->tp_block_nr) return -EINVAL;
	if (q->tp_frame_size < TPACKET2_HDRLEN + s->pk_reserve || q->tp_frame_size % 16) return -EINVAL;
	uint32_t per = q->tp_block_size / q->tp_frame_size;
	if (!per || (uint64_t)per * q->tp_block_nr != q->tp_frame_nr) return -EINVAL;
	uint64_t bytes = (uint64_t)q->tp_block_size * q->tp_block_nr;
	if (bytes > RING_MAX_BYTES) return -ENOMEM;
	uint32_t np = (uint32_t)(bytes / PAGE_SIZE);
	pk_ring_t *r = kmalloc(sizeof(*r) + np * sizeof(uint64_t));
	if (!r) return -ENOMEM;
	memset(r, 0, sizeof(*r));
	for (uint32_t i = 0; i < np; i++) {
		void *pg = pmm_alloc_colour(i);   /* mapped from offset 0: page i at colour i */
		if (!pg) { r->npages = i; ring_drop(r); return -ENOMEM; }
		memset((void *)PHYS_TO_VIRT(pg), 0, PAGE_SIZE);   /* every status TP_STATUS_KERNEL */
		r->page[i] = (uint64_t)pg;
	}
	r->npages = np;
	r->frame_size = q->tp_frame_size;
	r->frame_nr = q->tp_frame_nr;
	r->per_block = per;
	r->block_size = q->tp_block_size;
	uint64_t f = spin_lock_irq(&s->recv_lock);
	if (s->pk_ring) { spin_unlock_irq(&s->recv_lock, f); ring_drop(r); return -EBUSY; }
	s->pk_ring = r;
	spin_unlock_irq(&s->recv_lock, f);
	return 0;
}

uint64_t packet_ring_mmap(socket_t *s, uint64_t off)
{
	/* under recv_lock, which a ring's removal takes: the page gets the
	 * mapping's reference while the ring still holds its own, so a ring torn
	 * down by another thread cannot be read freed */
	uint64_t f = spin_lock_irq(&s->recv_lock);
	pk_ring_t *r = s->pk_ring;
	uint64_t pa = 0;
	if (r && off / PAGE_SIZE < r->npages) {
		pa = r->page[off / PAGE_SIZE];
		pmm_hold((void *)pa);   /* the mapping's own: munmap lets it go */
	}
	spin_unlock_irq(&s->recv_lock, f);
	return pa;
}

int packet_ring_readable(socket_t *s)
{
	uint64_t f = spin_lock_irq(&s->recv_lock);
	pk_ring_t *r = s->pk_ring;
	int ready = 0;
	if (r) {
		/* the frame filled last is still the reader's: something to read */
		uint32_t prev = r->head ? r->head - 1 : r->frame_nr - 1;
		ready = (*frame_status(r, prev) & TP_STATUS_USER) != 0;
	}
	spin_unlock_irq(&s->recv_lock, f);
	return ready;
}

int packet_ring_put(socket_t *s, netdev_t *dev, int ifindex, const uint8_t *frame,
                    uint16_t len, uint8_t pkttype, uint32_t cap)
{
	uint64_t f = spin_lock_irq(&s->recv_lock);
	pk_ring_t *r = s->pk_ring;
	if (!r) { spin_unlock_irq(&s->recv_lock, f); return 0; }
	s->pk_packets++;
	uint32_t idx = r->head;
	volatile uint32_t *st = frame_status(r, idx);
	if (*st != TP_STATUS_KERNEL) {               /* the reader is behind: drop */
		s->pk_drops++;
		spin_unlock_irq(&s->recv_lock, f);
		return 1;
	}
	/* Linux tpacket_rcv: the network header lands 16-aligned after the
	 * header, the sockaddr_ll and at least 16 bytes for the link header */
	uint32_t maclen = s->type == SOCK_RAW ? 14 : 0;
	uint32_t netoff = TPACKET_ALIGN(TPACKET2_HDRLEN + (maclen < 16 ? 16 : maclen)) + s->pk_reserve;
	if (s->pk_vnet_hdr) netoff += VNET_HDR_LEN;
	/* tp_net is 16 bits: a reserve that pushes the network header past it
	 * is dropped, as Linux since acf69c946233 (CVE-2020-14386: the header
	 * written from a truncated offset landed outside the frame) */
	if (netoff > 0xffff) {
		s->pk_drops++;
		spin_unlock_irq(&s->recv_lock, f);
		return 1;
	}
	uint32_t macoff = netoff - maclen;
	const uint8_t *data = frame + (14 - maclen);
	uint32_t dlen = len - (14 - maclen);
	uint32_t snap = dlen < cap ? dlen : cap;   /* the filter's say */
	/* The headers must fit the frame: ring_set only asks for TPACKET2_HDRLEN
	 * plus the reserve, and the vnet header and the 16 bytes kept for the link
	 * header come on top, so with a small frame the vnet header went past its
	 * end, past the ring's last page at the last frame. As Linux tpacket_rcv:
	 * no room, no data and no vnet header, the frame still reports the packet. */
	int vnet = s->pk_vnet_hdr;
	if (macoff + snap > r->frame_size) {
		snap = r->frame_size > macoff ? r->frame_size - macoff : 0;
		if (macoff > r->frame_size) vnet = 0;
	}

	uint64_t base = frame_off(r, idx);
	ring_copy(r, base + macoff, data, snap);
	if (vnet) {   /* before the frame: no offloads, the checksum not checked */
		static const uint8_t vnet0[VNET_HDR_LEN];
		ring_copy(r, base + macoff - VNET_HDR_LEN, vnet0, VNET_HDR_LEN);
	}
	struct sockaddr_ll_k ll;
	memset(&ll, 0, sizeof(ll));
	ll.sll_family = AF_PACKET;
	memcpy(&ll.sll_protocol, frame + 12, 2);
	ll.sll_ifindex = ifindex;
	ll.sll_hatype = dev == &dev->net_ns->lo ? 772 /* ARPHRD_LOOPBACK */ : 1 /* ARPHRD_ETHER */;
	ll.sll_pkttype = pkttype;
	ll.sll_halen = 6;
	memcpy(ll.sll_addr, frame + 6, 6);
	ring_copy(r, base + TPACKET_ALIGN(sizeof(struct tpacket2_hdr)), &ll, sizeof(ll));
	int64_t sec, nsec;
	ranix_walltime(&sec, &nsec);
	struct tpacket2_hdr h;
	memset(&h, 0, sizeof(h));
	h.tp_len = dlen;
	h.tp_snaplen = snap;
	h.tp_mac = (uint16_t)macoff;
	h.tp_net = (uint16_t)netoff;
	h.tp_sec = (uint32_t)sec;
	h.tp_nsec = (uint32_t)nsec;
	ring_copy(r, base + 4, (const uint8_t *)&h + 4, sizeof(h) - 4);   /* all but the status */
	__atomic_thread_fence(__ATOMIC_RELEASE);   /* the frame before its status */
	*st = TP_STATUS_USER | (s->pk_drops ? TP_STATUS_LOSING : 0);
	r->head = idx + 1 == r->frame_nr ? 0 : idx + 1;
	process_t *w = s->recv_waiter;
	s->recv_waiter = NULL;
	spin_unlock_irq(&s->recv_lock, f);
	if (w) task_wake(w);
	sock_ready(s, POLLIN_SET);
	return 1;
}

static long get_int(const void *uval, uint32_t len, int *v)
{
	if (len < sizeof(int)) return -EINVAL;
	return copy_from_user(v, uval, sizeof(int)) ? -EFAULT : 0;
}

long packet_setsockopt(socket_t *s, int opt, const void *uval, uint32_t len)
{
	int v = 0;
	long r;
	switch (opt) {
	case PACKET_ADD_MEMBERSHIP:
	case PACKET_DROP_MEMBERSHIP:
		/* struct packet_mreq: every frame the device takes in reaches the
		 * socket already, so promiscuous/multicast asks need nothing more */
		return len < 8 ? -EINVAL : 0;
	case PACKET_RX_RING: {
		struct tpacket_req q;
		if (len < sizeof(q)) return -EINVAL;
		if (copy_from_user(&q, uval, sizeof(q))) return -EFAULT;
		return ring_set(s, &q);
	}
	case PACKET_VERSION:
		if ((r = get_int(uval, len, &v))) return r;
		if (s->pk_ring) return -EBUSY;
		if (v != TPACKET_V1 && v != TPACKET_V2) return -EINVAL;   /* V3: libpcap takes V2 */
		s->pk_version = (uint8_t)v;
		return 0;
	case PACKET_RESERVE:   /* up to INT_MAX, as Linux; the ring checks the frame size */
		if ((r = get_int(uval, len, &v))) return r;
		if (s->pk_ring) return -EBUSY;
		if (v < 0) return -EINVAL;
		s->pk_reserve = (uint32_t)v;
		return 0;
	case PACKET_VNET_HDR:   /* Linux: raw sockets only, fixed once a ring is there */
		if ((r = get_int(uval, len, &v))) return r;
		if (s->type != SOCK_RAW) return -EINVAL;
		if (s->pk_ring) return -EBUSY;
		s->pk_vnet_hdr = v != 0;
		return 0;
	case PACKET_AUXDATA:
	case PACKET_IGNORE_OUTGOING:
		return get_int(uval, len, &v);   /* taken; no VLAN tags to report here */
	default:
		return -ENOPROTOOPT;
	}
}

long packet_getsockopt(socket_t *s, int opt, void *uval, uint32_t *ulenp, uint32_t ulen)
{
	uint8_t out[8];
	uint32_t n = sizeof(int);
	int v;
	switch (opt) {
	case PACKET_VERSION: v = s->pk_version; memcpy(out, &v, 4); break;
	case PACKET_RESERVE: v = (int)s->pk_reserve; memcpy(out, &v, 4); break;
	case PACKET_VNET_HDR: v = s->pk_vnet_hdr; memcpy(out, &v, 4); break;
	case PACKET_HDRLEN:
		if (ulen < sizeof(int)) return -EINVAL;
		if (copy_from_user(&v, uval, sizeof(int))) return -EFAULT;
		if (v == TPACKET_V1) v = (int)sizeof(struct tpacket_hdr_v1);
		else if (v == TPACKET_V2) v = (int)sizeof(struct tpacket2_hdr);
		else return -EINVAL;
		memcpy(out, &v, 4);
		break;
	case PACKET_STATISTICS: {   /* struct tpacket_stats, and the counts start over */
		uint64_t f = spin_lock_irq(&s->recv_lock);
		uint32_t st[2] = { s->pk_packets, s->pk_drops };
		s->pk_packets = s->pk_drops = 0;
		spin_unlock_irq(&s->recv_lock, f);
		memcpy(out, st, 8);
		n = 8;
		break;
	}
	default:
		return -ENOPROTOOPT;
	}
	if (ulen < n) n = ulen;
	if (copy_to_user(uval, out, n) || copy_to_user(ulenp, &n, sizeof(n))) return -EFAULT;
	return 0;
}

/* ── socket filters (SO_ATTACH_FILTER) ─────────────────────────────────────
 * Packet sockets run them (packet_queue), as libpcap and DHCP clients expect,
 * netlink sockets on each datagram (udev's monitors filter by subsystem and
 * tag) and UDP sockets on each datagram from its UDP header, as Linux
 * (udp_filter_run): NetworkManager's DHCP client filters the UDP socket it
 * renews on, and the ENOPROTOOPT it got made it drop every lease it was given
 * (Casper's Debian 12, 12-20). Other sockets still say ENOPROTOOPT rather than
 * take a filter they would not apply. struct sock_fprog_abi: include/kernel/net/bpf.h. */

static int filter_domain_ok(const socket_t *s)
{
	return s->domain == AF_PACKET || s->domain == AF_NETLINK ||
	       (s->domain == AF_INET && s->type == SOCK_DGRAM);   /* IPv6 UDP: not yet run */
}

#define SO_ATTACH_FILTER 26
#define SO_DETACH_FILTER 27
#define SO_LOCK_FILTER   44

long sock_filter_setopt(socket_t *s, int opt, const void *uval, uint32_t len)
{
	if (!filter_domain_ok(s)) return -ENOPROTOOPT;
	if (len < sizeof(int)) return -EINVAL;   /* Linux, for every one of the three */
	if (opt == SO_LOCK_FILTER) {
		int v;
		long r = get_int(uval, len, &v);
		if (r) return r;
		if (!v && s->filter_locked) return -EPERM;   /* a lock is for good */
		s->filter_locked = v != 0;
		return 0;
	}
	if (s->filter_locked) return -EPERM;
	sk_filter_t *nf = NULL;
	if (opt == SO_ATTACH_FILTER) {
		struct sock_fprog_abi fp;
		if (len < sizeof(fp)) return -EINVAL;
		if (copy_from_user(&fp, uval, sizeof(fp))) return -EFAULT;
		if (!fp.len || fp.len > BPF_MAXINSNS) return -EINVAL;
		nf = kmalloc(sizeof(*nf) + fp.len * sizeof(bpf_insn_t));
		if (!nf) return -ENOMEM;
		nf->len = fp.len;
		if (copy_from_user(nf->insns, fp.filter, fp.len * sizeof(bpf_insn_t))) { kfree(nf); return -EFAULT; }
		if (bpf_check(nf->insns, nf->len)) { kfree(nf); return -EINVAL; }
	} else if (opt != SO_DETACH_FILTER) {
		return -ENOPROTOOPT;
	}
	uint64_t f = spin_lock_irq(&s->recv_lock);
	sk_filter_t *old = s->filter;
	s->filter = nf;
	spin_unlock_irq(&s->recv_lock, f);
	if (opt == SO_DETACH_FILTER && !old) return -ENOENT;   /* Linux: nothing to detach */
	kfree(old);
	return 0;
}

long sock_filter_getopt(socket_t *s, void *uval, uint32_t *ulenp, uint32_t ulen)
{
	if (!filter_domain_ok(s)) return -ENOPROTOOPT;
	uint64_t f = spin_lock_irq(&s->recv_lock);
	sk_filter_t *flt = s->filter;
	uint32_t n = flt ? flt->len : 0;
	bpf_insn_t copy[64];
	uint32_t give = ulen == 0 ? 0 : n;   /* Linux: a length of 0 asks for the count */
	if (give > 64) give = 0;             /* too long to copy under the lock: count only */
	if (give && ulen < n) { spin_unlock_irq(&s->recv_lock, f); return -EINVAL; }
	for (uint32_t i = 0; i < give; i++) copy[i] = flt->insns[i];
	spin_unlock_irq(&s->recv_lock, f);
	if (give && copy_to_user(uval, copy, give * sizeof(bpf_insn_t))) return -EFAULT;
	return copy_to_user(ulenp, &n, sizeof(n)) ? -EFAULT : 0;   /* the length is in blocks */
}

/* A UDP datagram for s: how many payload bytes its filter keeps (len with none),
 * or UDP_FILTER_DROP. A filter that keeps the header or less delivers an empty
 * datagram, as Linux trims to the header and drops only at 0. The filter sees the UDP header, then the payload, as on Linux; its
 * network-header loads find nothing (the IP header is gone here), which a
 * filter answers as a drop. Caller holds recv_lock. */
uint32_t udp_filter_run(socket_t *s, uint16_t src_port, uint16_t dst_port, const uint8_t *data, uint16_t len)
{
	if (!s->filter) return len;
	uint8_t *buf = kmalloc((size_t)len + 8);
	if (!buf) return len;   /* no memory to run it: deliver, as an unfiltered socket */
	uint16_t ulen = (uint16_t)(len + 8);
	buf[0] = (uint8_t)(src_port >> 8); buf[1] = (uint8_t)src_port;
	buf[2] = (uint8_t)(dst_port >> 8); buf[3] = (uint8_t)dst_port;
	buf[4] = (uint8_t)(ulen >> 8);     buf[5] = (uint8_t)ulen;
	buf[6] = buf[7] = 0;
	memcpy(buf + 8, data, len);
	bpf_ctx_t c = { .net = buf + ulen, .protocol = 0x0008 /* ETH_P_IP, network order */ };
	uint32_t keep = bpf_run(s->filter, buf, ulen, &c);
	kfree(buf);
	if (!keep) return UDP_FILTER_DROP;
	if (keep <= 8) return 0;
	return keep - 8 < len ? keep - 8 : len;
}

/* How many bytes of a frame the socket's filter keeps: len with none, 0 drops.
 * Caller holds recv_lock. */
uint32_t packet_filter_run(socket_t *s, netdev_t *dev, int ifindex, const uint8_t *frame,
                           uint16_t len, uint8_t pkttype)
{
	if (!s->filter) return len;
	uint32_t skip = s->type == SOCK_DGRAM ? 14 : 0;
	bpf_ctx_t c = { .mac = frame, .net = frame + 14, .maclen = 14, .pkttype = pkttype,
	                .ifindex = (uint32_t)ifindex,
	                .hatype = dev == &dev->net_ns->lo ? 772 : 1 };
	memcpy(&c.protocol, frame + 12, 2);
	uint32_t keep = bpf_run(s->filter, frame + skip, len - skip, &c);
	return keep;
}
