/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/board.h>
#include <kernel/cgroup.h>
#include <kernel/net/tcp.h>
#include <kernel/net/ip.h>
#include <kernel/net/ipv6.h>
#include <kernel/net/eth.h>
#include <kernel/net/net.h>
#include <kernel/net/netfilter.h>
#include <kernel/net/socket.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/kprintf.h>
#include <kernel/hal.h>
#include <kernel/sync.h>
#include <kernel/proc.h>
#include <kernel/time.h>
#include <kernel/errno.h>
#include <kernel/csprng.h>

void task_wake(process_t *p);

#define TCP_RTO_INIT    TIMER_HZ   /* 1s before the first RTT sample (RFC 6298 §2.1) */
#define TCP_RTO_MIN     (TIMER_HZ / 5)   /* 200ms floor */
#define TCP_RTO_MAX     (60 * TIMER_HZ)  /* 60s ceiling */
#define TCP_MSS        1460u  /* IPv4 on a 1500-byte MTU; a segment must fit one frame */
/* Delayed ACK, as Linux: within 40 ms (TCP_DELACK_MIN), at once for the first
 * 16 data segments of a connection (quick-ACK: the peer's slow start would
 * wait on us) and whenever two full-sized segments are unanswered */
#define TCP_DELACK_TICKS  ((TIMER_HZ * 40 + 999) / 1000)
#define TCP_QUICKACKS     16u
#define TCP_MSS6       1440u
#define TCP_BURST_MAX 64000u  /* with its headers one IP packet, with the allocator's one 64 KB block */
#include "tcp_mss.h"   /* TCP_OPT_TS, tcp_mss_calc */
#define TCP_FIN_LINGER (30u * TIMER_HZ)  /* orphan in FIN_WAIT2: the peer may never close */
#define TCP_TIME_WAIT_TICKS (5u * TIMER_HZ)  /* well short of 2MSL */

/* unacked send-queue segment; defined early so tcp_tx_seg can read the OOO list */
typedef struct tcp_seg {
    struct tcp_seg *next;
    uint32_t  seq;
    uint16_t  len;        /* payload bytes */
    uint8_t   flags;
    uint8_t   resent;     /* retransmitted at least once — Karn: skip its RTT */
    uint8_t   sacked;     /* peer SACKed this segment — don't retransmit it */
    uint8_t   lost;       /* taken for lost, and not sent again yet */
    uint64_t  sent_tick;
    uint64_t  sent_ns;    /* the last time it went */
    const uint8_t *data;  /* own[], or in ext, which the packet and the reader share */
    skb_ext_t *ext;
    uint8_t   own[];
} tcp_seg_t;
#define TCP_RCV_WND     (256u * 1024u)  /* receive buffer / max window (needs scaling) */
#define TCP_WSCALE      2               /* we advertise window >> 2 (×4 → up to 256KB) */

/* ── checksum ────────────────────────────────────────────── */

static uint16_t tcp_cksum(uint32_t src, uint32_t dst,
                          const void *tcpdata, uint16_t tcplen)
{
    tcp_pseudo_t ph;
    ph.src      = htonl(src);
    ph.dst      = htonl(dst);
    ph.zero     = 0;
    ph.proto    = IP_PROTO_TCP;
    ph.tcp_len  = htons(tcplen);

    /* sum pseudo header then TCP segment */
    uint32_t acc = 0;
    const uint16_t *p = (const uint16_t *)&ph;
    for (int i = 0; i < (int)sizeof(ph) / 2; i++) acc += p[i];
    return inet_csum_fold(inet_csum_add(acc, tcpdata, tcplen));
}

static uint32_t tcp_rwnd(const socket_t *s)
{
    if (s->rcv_refused) return 0;   /* the budget said no: promising room invites loss */
    return (TCP_RCV_WND > s->rcv_buffered) ? TCP_RCV_WND - s->rcv_buffered : 0;
}

/* ── raw segment transmit ────────────────────────────────── */

static int tcp_tx_skb(socket_t *s, uint8_t flags, uint32_t seq, uint32_t ack, skb_t *skb);
static uint32_t tcp_burst_most(const socket_t *s);

static int tcp_tx_seg(socket_t *s, uint8_t flags,
                      uint32_t seq, uint32_t ack,
                      const void *data, uint16_t dlen)
{
    /* a segment is one packet buffer: more payload than that is a bug in the
     * caller's sizing, refused here rather than copied past the buffer */
    if (dlen > SKB_DATA_MAX) {
        static int said;
        if (!said++) kprintf(KERN_WARN "tcp: %u-byte segment refused (buffer %u)\n", dlen, SKB_DATA_MAX);
        return -EMSGSIZE;
    }
    skb_t *skb = skb_alloc();
    if (!skb) return -ENOMEM;
    if (dlen) memcpy(skb->data, data, dlen);
    skb->len = dlen;
    return tcp_tx_skb(s, flags, seq, ack, skb);
}

/* skb, the payload, leaves with its headers in front */
static int seq_le(uint32_t a, uint32_t b) { return (int32_t)(b - a) >= 0; }
static int seq_lt(uint32_t a, uint32_t b) { return (int32_t)(b - a) > 0; }

/* What came out of order, as at most 3 blocks (b: from, to, from, ...): the one the latest
 * segment lies in first, then those of the ones before it (RFC 2018, 4). In the order of
 * their numbers a sender with more than 3 holes never heard of what came last. */
static int tcp_sack_blocks(const socket_t *s, uint32_t *b)
{
    int n = 0;
    for (int i = 0; i < 4 && n < 3; i++) {
        uint32_t want = i < 3 ? s->sack_new[i] : s->ooo_head->seq;   /* what is named last may be read by now */
        for (tcp_seg_t *g = s->ooo_head; g && seq_le(g->seq, want); ) {
            uint32_t l = g->seq, r = g->seq + g->len;
            while (g->next && seq_le(g->next->seq, r)) {
                g = g->next;
                if (seq_lt(r, g->seq + g->len)) r = g->seq + g->len;
            }
            g = g->next;
            if (!seq_lt(want, r)) continue;
            int had = 0;
            for (int k = 0; k < n; k++) had |= b[2 * k] == l;
            if (!had) { b[2 * n] = l; b[2 * n + 1] = r; n++; }
            break;
        }
    }
    return n;
}

static int tcp_tx_skb(socket_t *s, uint8_t flags, uint32_t seq, uint32_t ack, skb_t *skb)
{
    uint16_t dlen = skb->len;
    if (flags & TCP_ACK) { s->delack_deadline = 0; s->delack_bytes = 0; }   /* this one carries it */

    /* Build TCP options. SYN: MSS, SACK-permitted, timestamp, window-scale.
     * Other segments: timestamp (if negotiated) + SACK blocks for buffered OOO
     * data (RFC 1323/2018/7323). */
    uint8_t opts[40];
    int optlen = 0;
    uint32_t tsval = htonl((uint32_t)kernel_ticks);
    uint32_t tsecr = htonl(s->ts_recent);
    if (flags & TCP_SYN) {
        uint32_t mss = s->domain == AF_INET6 ? TCP_MSS6 : TCP_MSS;
        opts[optlen++] = 2; opts[optlen++] = 4;
        opts[optlen++] = (uint8_t)(mss >> 8); opts[optlen++] = (uint8_t)mss;
        opts[optlen++] = 4; opts[optlen++] = 2;   /* SACK-permitted */
        opts[optlen++] = 8; opts[optlen++] = 10;  /* timestamp */
        memcpy(opts + optlen, &tsval, 4); optlen += 4;
        memcpy(opts + optlen, &tsecr, 4); optlen += 4;
        opts[optlen++] = 3; opts[optlen++] = 3; opts[optlen++] = TCP_WSCALE;
    } else {
        if (s->ts_ok) {
            opts[optlen++] = 1; opts[optlen++] = 1;   /* NOP, NOP — align TS */
            opts[optlen++] = 8; opts[optlen++] = 10;
            memcpy(opts + optlen, &tsval, 4); optlen += 4;
            memcpy(opts + optlen, &tsecr, 4); optlen += 4;
        }
        if ((flags & TCP_ACK) && !dlen && s->sack_ok && s->ooo_head) {
            opts[optlen++] = 1; opts[optlen++] = 1;   /* NOP, NOP — align SACK */
            int li = optlen; opts[optlen++] = 5; opts[optlen++] = 0;
            uint32_t blk[6];
            int nb = tcp_sack_blocks(s, blk);
            for (int i = 0; i < 2 * nb; i++) {
                uint32_t v = htonl(blk[i]);
                memcpy(opts + optlen, &v, 4); optlen += 4;
            }
            opts[li + 1] = (uint8_t)(2 + 8 * nb);
        }
    }
    while (optlen & 3) opts[optlen++] = 1;   /* NOP-pad to a 4-byte boundary */

    skb->own = !in_irq_ctx() && task_current() && tcp_burst_most(s);   /* for tcp_unlock */
    uint8_t *base = (uint8_t *)skb_push(skb, sizeof(tcp_hdr_t) + optlen);
    tcp_hdr_t *th = (tcp_hdr_t *)base;
    memset(th, 0, sizeof(tcp_hdr_t));
    th->src_port = htons(s->local_port);
    th->dst_port = htons(s->remote_port);
    th->seq      = htonl(seq);
    th->ack      = (flags & TCP_ACK) ? htonl(ack) : 0;
    th->data_off = (uint8_t)(((sizeof(tcp_hdr_t) + optlen) / 4) << 4);
    th->flags    = flags;

    /* advertised window: raw on the SYN, scaled afterwards */
    uint32_t rwnd = tcp_rwnd(s);
    if (!(flags & TCP_SYN)) rwnd >>= s->rcv_wscale;
    th->window   = htons((uint16_t)(rwnd > 65535 ? 65535 : rwnd));

    if (optlen) memcpy(base + sizeof(tcp_hdr_t), opts, optlen);

    th->checksum = 0;
    if (skb->burst_n)
        skb->burst_hdrs = (uint16_t)((skb->burst_n - 1u) * (sizeof(eth_hdr_t) + sizeof(tcp_hdr_t) + optlen +
                                     (s->domain == AF_INET6 ? sizeof(ipv6_hdr_t) : sizeof(ip_hdr_t))));
    /* a burst has no checksum: it stays in memory, and nobody looks at it on the way */
    if (s->domain == AF_INET6) {
        in6_addr_t src = ipv6_src_of(s->dev, &s->local_ip6, &s->remote_ip6);
        if (!skb->burst_n) th->checksum = ipv6_pseudo_cksum(&src, &s->remote_ip6, IP6_NH_TCP, th, skb->len);
        /* IPV6_UNICAST_HOPS when set, else the device's hop_limit */
        return ipv6_tx_from(s->dev, skb, &src, &s->remote_ip6, IP6_NH_TCP,
                           s->ip6_uhops ? s->ip6_uhops - 1 : -1, 0);
    }
    if (!skb->burst_n) th->checksum = tcp_cksum(s->local_ip ? s->local_ip : s->dev->ip,
                                                s->remote_ip, th, skb->len);

    return ip_tx_from(s->dev, skb, s->local_ip, s->remote_ip, IP_PROTO_TCP);
}

/* ── send window: queue of unacked segments ──────────────── */

#define TCP_CWND_INIT  (10u * TCP_MSS)  /* IW10 (RFC 6928) */
#define TCP_CWND_MAX   (1u << 24)       /* 16MB ceiling; window scaling caps the real rate */
#define TCP_RETX_GIVEUP 8

/* CUBIC (RFC 8312), integer-only. Window in MSS-segments, time in milliseconds.
 *   W(t) = C·(t_s − K)³ + W_max,  C = 0.4 seg/s³,  beta = 0.7
 * Scaled to ms with t_s = t_ms/1000, C·(t_ms/1000)³ = CUBIC_C_NUM·t_ms³/CUBIC_C_DEN
 * (2/5e9 = 0.4/1e9). K_ms = cbrt(W_max·(1−beta)/C)·1000 = cbrt(W_max·3/4·1e9). */
#define CUBIC_C_NUM  2ULL
#define CUBIC_C_DEN  5000000000ULL
#define CUBIC_BETA   7u     /* W_max multiplier on loss, /10 */
#define CUBIC_BETA_SCALE 10u
#define TICK_MS      (1000u / TIMER_HZ)    /* one timer tick, ms */

/* Serialises every TCP state-machine mutation — RX processing (tcp_rx, tcp_tick)
 * and the syscalls (connect/send/close) — so a close() and an incoming FIN can't
 * clobber tcp_state when RX runs on another CPU. Strict order: a connection's lock →
 * recv_lock → sched_lock. NEVER held across a sleep; blocking waits use recv_lock
 * and re-check state (an aligned int read) after each wakeup. */

/* sequence numbers a segment consumes (SYN and FIN each count as one) */
static uint32_t seg_span(const tcp_seg_t *g)
{
    return (uint32_t)g->len + ((g->flags & (TCP_SYN | TCP_FIN)) ? 1u : 0u);
}

/* serial comparison: is a <= b in 32-bit sequence space (RFC 1982) */
/* A connection's state is under its own lock: segments, calls and timers of others do
 * not wait for it. No two are held at once, but for a try (tcp_claim_port). Then come
 * gsock_lock and a socket's recv_lock. */
static uint64_t tcp_lock(socket_t *s) { return spin_lock_irq(&s->tcp_lk); }
static void tcp_unlock(socket_t *s, uint64_t f)
{
    spin_unlock_irq(&s->tcp_lk, f);
    if (task_current() && task_current()->net_own) net_own_run();
}


/* RFC 6528: an initial sequence number nobody off the path can guess, or a
 * blind sender could inject into or reset the connection. All 32 bits come
 * from the kernel CSPRNG; RFC 6528's 4 us clock term, which keeps one 4-tuple's
 * ISNs rising, is left out. */
static uint32_t tcp_isn(void)
{
    uint32_t v;
    csprng_bytes(&v, sizeof(v));
    return v;
}

/* Fold a round-trip sample (sent at sent_tick) into srtt/rttvar/rto (RFC 6298). */
static void tcp_rtt_update(socket_t *s, uint64_t sent_tick)
{
    uint32_t r = (uint32_t)(kernel_ticks - sent_tick);
    if (!r) r = 1;   /* less than a tick; 0 is for no sample yet */
    if (s->srtt == 0) {
        s->srtt = r; s->rttvar = r / 2;
    } else {
        uint32_t d = (s->srtt > r) ? (s->srtt - r) : (r - s->srtt);
        s->rttvar = (3 * s->rttvar + d) / 4;
        s->srtt   = (7 * s->srtt + r) / 8;
    }
    uint32_t rto = s->srtt + 4 * s->rttvar;
    if (rto < TCP_RTO_MIN) rto = TCP_RTO_MIN;
    if (rto > TCP_RTO_MAX) rto = TCP_RTO_MAX;
    s->rto = rto;
}

/* ── what is lost: RACK (RFC 8985), by SACK (RFC 6675) ─────
 * A segment is lost when one sent later has arrived and it has not, a little allowance for
 * a changed order aside. Counting duplicate ACKs finds the first loss only: a segment that
 * was sent again and lost again was found by the 200 ms timer, and at one frame in 40 that
 * was most of the time a stream took. What may be under way is counted by what is
 * (pipe), not by how far the numbers reach. Without SACK the old way stays. */

static uint32_t tcp_pipe(const socket_t *s)
{
    uint32_t out = s->snd_nxt - s->snd_una;
    return out > s->pipe_less ? out - s->pipe_less : 0;
}

/* What the peer SACKed is not under way but is kept until it is acknowledged: a
 * peer that SACKs all but the first segment would have us keep its whole window,
 * up to 1 GB. New data stops here, or at the congestion window if that is wider. */
#define TCP_UNACKED_MAX (4u << 20)

/* The bytes that may be sent now: the congestion window's room and the peer's */
static uint32_t tcp_room(const socket_t *s)
{
    uint32_t out = s->snd_nxt - s->snd_una, pipe = tcp_pipe(s);
    uint32_t most = s->cwnd > TCP_UNACKED_MAX ? s->cwnd : TCP_UNACKED_MAX;
    if (most > s->snd_wnd) most = s->snd_wnd;
    uint32_t cwnd = s->cwnd > pipe ? s->cwnd - pipe : 0, wnd = most > out ? most - out : 0;
    return cwnd < wnd ? cwnd : wnd;
}

/* g has arrived, by an ACK or a SACK */
static void rack_arrived(socket_t *s, const tcp_seg_t *g)
{
    if (g->sacked || !s->sack_ok) return;
    uint64_t now = mono_ns(), rtt = now - g->sent_ns;
    uint32_t end = g->seq + seg_span(g);
    if (!g->resent && seq_lt(end, s->fack)) s->reordered = 1;
    if (seq_lt(s->fack, end)) s->fack = end;
    /* sooner than any answer yet: it is the first copy that arrived, not the second */
    if (g->resent && rtt < s->min_rtt) return;
    if (rtt > 0xffffffffu) rtt = 0xffffffffu;
    if (!g->resent && (!s->min_rtt || rtt < s->min_rtt)) s->min_rtt = rtt ? (uint32_t)rtt : 1;
    if (g->sent_ns < s->rack_ns || (g->sent_ns == s->rack_ns && !seq_lt(s->rack_end, end))) return;
    s->rack_ns  = g->sent_ns;
    s->rack_end = end;
    s->rack_rtt = (uint32_t)rtt;
}

/* g leaves the queue */
static void rack_forget(socket_t *s, const tcp_seg_t *g)
{
    if (g->sacked) s->nsacked--;
    if (g->sacked || g->lost) s->pipe_less -= seg_span(g);
}

static void rack_lost(socket_t *s, tcp_seg_t *g)
{
    if (g->sacked || g->lost) return;
    g->lost = 1;
    s->pipe_less += seg_span(g);
}

/* The timer ran out: nothing that is out is believed to be on its way (RFC 6298, 8985 6.3) */
static void rack_all_lost(socket_t *s)
{
    /* the oldest is SACKed and yet not acknowledged: the peer gave it up again (RFC 2018, 8) */
    if (s->unacked_head && s->unacked_head->sacked) {
        for (tcp_seg_t *g = s->unacked_head; g; g = g->next) g->sacked = g->lost = 0;
        s->pipe_less = s->nsacked = 0;
    }
    for (tcp_seg_t *g = s->unacked_head; g; g = g->next) rack_lost(s, g);
}

/* The last segment goes again after two round trips without a word: what its arrival says
 * shows the rest that is lost, sooner than the timer (RFC 8985, 7). A single one waits for
 * a delayed ACK as well. */
static void tcp_tail_arm(socket_t *s)
{
    s->tail_deadline = 0;
    if (!s->sack_ok || !s->unacked_head || s->in_recovery || s->tail_probed || !s->srtt) return;
    uint32_t t = 2 * s->srtt + 1 + (s->unacked_head == s->unacked_tail ? TCP_DELACK_TICKS : 0);
    if (t < s->rto) s->tail_deadline = kernel_ticks + t;
}

/* Record a segment so it can be retransmitted until acked. Nonzero: not recorded,
 * so the caller must not count it as sent. */
static tcp_seg_t *seg_new(const void *data, uint16_t len, skb_ext_t *x)
{
    tcp_seg_t *g = kmalloc(sizeof(*g) + (x ? 0 : len));
    if (!g) return NULL;
    g->ext = x;
    g->data = x ? data : g->own;
    if (x) __atomic_add_fetch(&x->refs, 1, __ATOMIC_RELAXED);
    else if (len) memcpy(g->own, data, len);
    return g;
}

static void seg_free(tcp_seg_t *g)
{
    skb_ext_put(g->ext);
    kfree(g);
}

/* x: the buffer data lies in, shared instead of copied, or NULL */
static int seg_enqueue(socket_t *s, uint8_t flags, uint32_t seq,
                       const void *data, uint16_t len, skb_ext_t *x)
{
    tcp_seg_t *g = seg_new(data, len, x);
    if (!g) return -1;
    g->next = NULL; g->seq = seq; g->len = len; g->flags = flags;
    g->resent = 0; g->sacked = 0; g->lost = 0; g->sent_tick = kernel_ticks; g->sent_ns = mono_ns();
    if (s->rto == 0) s->rto = TCP_RTO_INIT;
    if (s->unacked_tail) s->unacked_tail->next = g;
    else { s->unacked_head = g; s->retx_deadline = kernel_ticks + s->rto; }
    s->unacked_tail = g;
    tcp_tail_arm(s);
    return 0;
}

/* Drop every queued segment (connection reset / teardown). */
static void seg_clear(socket_t *s)
{
    tcp_seg_t *g = s->unacked_head;
    while (g) { tcp_seg_t *n = g->next; seg_free(g); g = n; }
    s->unacked_head = s->unacked_tail = NULL;
    s->retx_deadline = s->rack_deadline = s->tail_deadline = 0;
    s->pipe_less     = s->nsacked = 0;
    s->retx_count    = 0;
    s->dup_acks      = 0;
    s->persist_deadline = 0;
}

/* ── congestion control: CUBIC (default) + NewReno ───────── */

/* Integer cube root of a 64-bit value (Newton's method). */
static uint32_t icbrt(uint64_t x)
{
    if (x == 0) return 0;
    uint64_t r = 1;
    while (r * r * r <= x) r <<= 1;   /* bracket from above */
    r >>= 1;
    for (int i = 0; i < 8; i++) {
        uint64_t r2 = r * r;
        if (r2 == 0) break;
        r = (2 * r + x / r2) / 3;     /* x^(1/3) fixed point of t→(2t+x/t²)/3 */
    }
    while (r * r * r > x) r--;
    return (uint32_t)r;
}

/* New congestion epoch: recompute the cubic origin and the time-to-origin K (ms)
 * from the window at the moment of loss (RFC 8312 §3.1). cubic_wmax already holds
 * the post-fast-convergence W_max set by tcp_cc_on_loss. */
static void tcp_cubic_epoch(socket_t *s)
{
    s->cubic_epoch = kernel_ticks ? kernel_ticks : 1;
    s->cubic_tcp   = s->cwnd;
    s->cubic_cnt   = 0;
    uint32_t wmax_seg = s->cubic_wmax / s->snd_mss;
    uint32_t cwnd_seg = s->cwnd / s->snd_mss;
    if (wmax_seg <= cwnd_seg) {            /* no plateau above us → grow from here */
        s->cubic_K      = 0;
        s->cubic_origin = s->cwnd;
    } else {
        /* K = cbrt(W_max·(1−beta)/C)·1000  ⇒  cbrt(W_max·3/4·1e9) ms */
        s->cubic_K      = icbrt((uint64_t)wmax_seg * 3 * 1000000000ULL / 4);
        s->cubic_origin = s->cubic_wmax;
    }
}

/* CUBIC window for the current epoch, blended with a Reno-friendly estimate so a
 * single CUBIC flow never underperforms Reno on short/low-BDP paths. */
static void tcp_cubic_update(socket_t *s, uint32_t acked)
{
    if (s->cubic_epoch == 0) tcp_cubic_epoch(s);

    uint64_t t_ms = (kernel_ticks - s->cubic_epoch) * TICK_MS;
    int64_t  d    = (int64_t)t_ms - (int64_t)s->cubic_K;   /* ms from the origin */
    if (d >  (1 << 20)) d =  (1 << 20);   /* keep d³ in int64; window saturates anyway */
    if (d < -(1 << 20)) d = -(1 << 20);
    int64_t  cube = (int64_t)CUBIC_C_NUM * d * d * d / (int64_t)CUBIC_C_DEN;   /* segments; below 0 before the origin */
    int64_t  target_seg = (int64_t)(s->cubic_origin / s->snd_mss) + cube;
    if (target_seg < 1) target_seg = 1;
    uint32_t target = (uint32_t)target_seg * s->snd_mss;

    /* per-ACK gate: it takes cnt acked segments to add one MSS */
    uint32_t cwnd_seg = s->cwnd / s->snd_mss;
    if (cwnd_seg == 0) cwnd_seg = 1;
    uint32_t cnt = (target > s->cwnd) ? s->cwnd / (target - s->cwnd) : 100u * cwnd_seg;
    if (cnt < 2) cnt = 2;   /* half as much again in a round trip at most (RFC 9438 4.4) */
    uint32_t segs = acked / s->snd_mss ? acked / s->snd_mss : 1;

    /* Reno-friendly region: track Reno's window (bytes) and, if it would be
     * ahead, clamp cnt so CUBIC grows at least as fast (RFC 8312 §4.2). Reno adds
     * MSS²/cwnd per segment acknowledged; CUBIC-TCP scales that by 3(1−beta)/(1+beta). */
    uint32_t aimd = (s->snd_mss * s->snd_mss) / s->cwnd;
    s->cubic_tcp += segs * aimd * 3u * (CUBIC_BETA_SCALE - CUBIC_BETA) / (CUBIC_BETA_SCALE + CUBIC_BETA);
    if (s->cubic_tcp > s->cwnd) {
        uint32_t tcp_cnt = s->cwnd / (s->cubic_tcp - s->cwnd + 1);
        if (tcp_cnt < cnt) cnt = tcp_cnt ? tcp_cnt : 1;
    }

    s->cubic_cnt += segs;
    if (s->cubic_cnt >= cnt) { s->cwnd += s->cubic_cnt / cnt * s->snd_mss; s->cubic_cnt %= cnt; }
}

/* One ACK acknowledged bytes_acked new bytes: advance the window. */
static void tcp_cc_on_ack(socket_t *s, uint32_t bytes_acked)
{
    if (!bytes_acked) return;
    if (s->cwnd < s->ssthresh) {                       /* slow start (both algorithms) */
        s->cwnd += bytes_acked > s->snd_mss ? s->snd_mss : bytes_acked;
        if (s->cwnd >= s->ssthresh && s->cc_cubic) tcp_cubic_epoch(s);
    } else if (s->cc_cubic) {
        tcp_cubic_update(s, bytes_acked);
    } else {
        s->cwnd += (s->snd_mss * s->snd_mss) / (s->cwnd ? s->cwnd : s->snd_mss);   /* Reno AIMD */
    }
    if (s->cwnd > TCP_CWND_MAX) s->cwnd = TCP_CWND_MAX;
}

/* Loss event (3 dup-ACKs or RTO): set the new ssthresh and reduce the window.
 * CUBIC multiplicative decrease with fast convergence; Reno halves. */
static void tcp_cc_on_loss(socket_t *s)
{
    if (s->cc_cubic) {
        if (s->cwnd < s->cubic_wmax)               /* fast convergence (RFC 8312 §4.2) */
            s->cubic_wmax = s->cwnd * (CUBIC_BETA_SCALE + CUBIC_BETA) / (2u * CUBIC_BETA_SCALE);
        else
            s->cubic_wmax = s->cwnd;
        s->ssthresh = s->cwnd * CUBIC_BETA / CUBIC_BETA_SCALE;
        s->cubic_epoch = 0;                        /* start a fresh epoch on recovery */
    } else {
        s->ssthresh = s->cwnd / 2;
    }
    if (s->ssthresh < 2u * TCP_MSS) s->ssthresh = 2u * TCP_MSS;
}

/* Remove fully-acked segments, take an RTT sample, and grow the window. */
static void seg_ack(socket_t *s, uint32_t ack, uint32_t bytes_acked)
{
    int sampled = 0;
    while (s->unacked_head) {
        tcp_seg_t *g = s->unacked_head;
        if (!seq_le(g->seq + seg_span(g), ack)) break;   /* not fully acked */
        if (!g->resent && !sampled && !s->ts_ok) { tcp_rtt_update(s, g->sent_tick); sampled = 1; }
        s->unacked_head = g->next;
        if (!s->unacked_head) s->unacked_tail = NULL;
        rack_arrived(s, g);
        rack_forget(s, g);
        seg_free(g);
    }
    s->retx_deadline = s->unacked_head ? (kernel_ticks + s->rto) : 0;
    s->retx_count = 0;
    s->tail_probed = 0;
    tcp_tail_arm(s);
    tcp_cc_on_ack(s, bytes_acked);
}

/* Initialise the congestion state when a connection is set up. */
static void tcp_cc_init(socket_t *s)
{
    s->cwnd        = TCP_CWND_INIT;
    s->ssthresh    = TCP_CWND_MAX;
    s->dup_acks    = 0;
    s->in_recovery = 0;
    s->cc_cubic    = 1;          /* CUBIC by default */
    s->cubic_wmax  = 0;
    s->cubic_epoch = 0;
    s->cubic_cnt   = 0;
    s->rack_ns = 0; s->rack_rtt = s->min_rtt = 0;
    s->reordered = 0;
    s->fack = s->snd_una;
    if (!s->snd_wnd) s->snd_wnd = TCP_RCV_WND;
}

/* g once more: a burst as the segments it stood for, but those that arrived */
static void seg_resend(socket_t *s, const tcp_seg_t *g)
{
    if (!g->ext) {
        tcp_tx_seg(s, g->flags, g->seq, s->rcv_nxt, g->len ? g->data : NULL, g->len);
        return;
    }
    for (uint32_t off = 0, n; off < g->len; off += n) {
        n = g->len - off < s->snd_mss ? g->len - off : s->snd_mss;
        if (seq_lt(s->snd_una, g->seq + off + n))
            tcp_tx_seg(s, g->flags, g->seq + off, s->rcv_nxt, g->data + off, (uint16_t)n);
    }
}

/* g goes again, and counts as under way */
static void seg_again(socket_t *s, tcp_seg_t *g)
{
    seg_resend(s, g);
    if (g->lost) s->pipe_less -= seg_span(g);
    g->lost    = 0;
    g->resent  = 1;
    g->sent_ns = mono_ns();
    s->total_retrans++;
    if (g == s->unacked_head) s->retx_deadline = kernel_ticks + s->rto;
}

static void tcp_tail_probe(socket_t *s)
{
    s->tail_deadline = 0;
    if (!s->unacked_tail || s->in_recovery || !s->snd_wnd) return;
    s->tail_probed = 1;
    uint64_t rto = s->retx_deadline;
    seg_again(s, s->unacked_tail);
    s->retx_deadline = rto;
}

/* Mark what is lost, begin a recovery if that is news, and send again as much of it as the
 * window takes; the first of it at once (RFC 6675, 5). */
static void rack_recover(socket_t *s)
{
    int any = 0, first;
    uint64_t now = mono_ns(), wait = 0;
    uint32_t slack = s->min_rtt / 4;   /* for a changed order; none is needed once losses are certain */
    if (!s->reordered && (s->in_recovery || s->nsacked >= 3)) slack = 0;
    s->rack_deadline = 0;
    if (!s->pipe_less && !s->in_recovery) return;   /* all in order: no walk for each ACK */
    for (tcp_seg_t *g = s->unacked_head; g && s->rack_ns; g = g->next) {
        if (g->lost) any = 1;
        if (g->sacked || g->lost) continue;
        if (g->sent_ns > s->rack_ns || (g->sent_ns == s->rack_ns && !seq_lt(g->seq + seg_span(g), s->rack_end))) continue;
        uint64_t due = g->sent_ns + s->rack_rtt + slack;
        if (due <= now) { rack_lost(s, g); any = 1; }
        else if (due - now > wait) wait = due - now;
    }
    if (wait) s->rack_deadline = kernel_ticks + 1 + wait / (1000000000u / TIMER_HZ);
    if (!any) return;
    first = !s->in_recovery;
    if (first) {
        tcp_cc_on_loss(s);
        s->recover       = s->snd_nxt;
        s->in_recovery   = 1;
        s->cwnd          = s->ssthresh;
        s->tail_deadline = 0;
    }
    for (tcp_seg_t *g = s->unacked_head; g; g = g->next) {
        if (!g->lost) continue;
        if (!first && tcp_pipe(s) + s->snd_mss > s->cwnd && tcp_pipe(s)) break;
        first = 0;
        seg_again(s, g);
    }
}

/* Retransmit the oldest unacked segment the peer has not SACKed and this recovery
 * has not resent yet. */
static void tcp_retransmit_one(socket_t *s)
{
    if (s->sack_ok) {   /* the oldest, whatever else is known of it */
        if (s->unacked_head) seg_again(s, s->unacked_head);
        return;
    }
    tcp_seg_t *g = s->unacked_head;
    while (g && (g->sacked || seq_lt(g->seq, s->rtx_next))) g = g->next;
    if (!g) return;
    seg_resend(s, g);
    g->resent = 1;
    s->total_retrans++;
    s->rtx_next = g->seq + seg_span(g);
}

/* As above, only for a real hole: something after it has been SACKed. */
static void tcp_retransmit_hole(socket_t *s)
{
    tcp_seg_t *g = s->unacked_head;
    while (g && (g->sacked || seq_lt(g->seq, s->rtx_next))) g = g->next;
    for (tcp_seg_t *q = g; q; q = q->next)
        if (q->sacked) { tcp_retransmit_one(s); return; }
}

/* ── out-of-order receive buffer ─────────────────────────── */

#define TCP_OOO_MAX  (TCP_RCV_WND / TCP_MSS + 8)   /* the whole window after one loss */

static void tcp_ooo_insert(socket_t *s, uint32_t seq, const void *data, uint16_t len)
{
    tcp_seg_t **pp = &s->ooo_head;
    int count = 0;
    while (*pp && seq_le((*pp)->seq, seq)) {
        if ((*pp)->seq == seq) return;   /* already buffered */
        pp = &(*pp)->next; count++;
    }
    for (tcp_seg_t *q = *pp; q; q = q->next) count++;
    if (count >= (int)TCP_OOO_MAX) return;    /* bound the buffer */

    tcp_seg_t *g = seg_new(data, len, NULL);
    if (!g) return;
    g->seq = seq; g->len = len; g->flags = 0; g->resent = 0; g->sent_tick = 0;
    g->next = *pp; *pp = g;
    s->sack_new[2] = s->sack_new[1];
    s->sack_new[1] = s->sack_new[0];
    s->sack_new[0] = seq;
}

/* Deliver buffered segments that have become contiguous with rcv_nxt. */
static void tcp_ooo_drain(socket_t *s)
{
    while (s->ooo_head) {
        tcp_seg_t *g = s->ooo_head;
        if (seq_le(g->seq + g->len, s->rcv_nxt)) {   /* stale: already delivered */
            s->ooo_head = g->next; seg_free(g); continue;
        }
        if (seq_lt(s->rcv_nxt, g->seq)) break;       /* still a gap */
        /* may overlap what is already in: a peer need not resend on the old edges */
        uint16_t off = (uint16_t)(s->rcv_nxt - g->seq);
        uint16_t want = g->len - off;
        uint16_t n = sock_tcp_deliver(s, g->data + off, want);
        s->rcv_nxt += n;
        if (n < want) { s->rcv_refused = 1; break; }
        s->ooo_head = g->next;
        seg_free(g);
    }
}

/* Release all TCP queues (called from sock_free). */
/* A child leaves SYN_RECV, whichever way: it no longer counts against its
 * listener's handshake limit, and the listener may go. */
static void tcp_syn_done(socket_t *s)
{
    socket_t *ls = s->syn_listener;
    if (!ls) return;
    s->syn_listener = NULL;
    __atomic_fetch_sub(&ls->synq_len, 1, __ATOMIC_RELAXED);
    sock_put(ls);
}

void tcp_sock_free(socket_t *s)
{
    tcp_syn_done(s);
    seg_clear(s);
    tcp_seg_t *g = s->ooo_head;
    while (g) { tcp_seg_t *n = g->next; kfree(g); g = n; }
    s->ooo_head = NULL;
}

/* Close on a LISTEN socket: detach the accept queue (the RX thread enqueues
 * completed connections under recv_lock), then RST and free each one so they
 * don't linger in gsock[] being driven by tcp_tick forever. */
void tcp_listener_abort(socket_t *ls)
{
    /* listening ends as the queue is taken: a handshake completing after this
     * finds it so and is reset (tcp_to_accept_queue), never queued here */
    uint64_t tl0 = tcp_lock(ls);
    uint64_t rf = spin_lock_irq(&ls->recv_lock);
    ls->tcp_state = TCP_CLOSED;
    socket_t *q = sock_acceptq_detach_locked(ls);
    spin_unlock_irq(&ls->recv_lock, rf);
    tcp_unlock(ls, tl0);

    while (q) {
        socket_t *next = q->accept_head;   /* accept_head is reused as the list link */
        uint64_t tl = tcp_lock(q);
        if (q->tcp_state != TCP_CLOSED) {
            tcp_tx_seg(q, TCP_RST | TCP_ACK, q->snd_nxt, q->rcv_nxt, NULL, 0);
            q->tcp_state = TCP_CLOSED;
        }
        tcp_unlock(q, tl);
        sock_free(q);                       /* unregister + free, outside its lock */
        q = next;
    }
}

static void tcp_fin_in(socket_t *s);

static int tcp_can_rx(const socket_t *s)
{
    return s->tcp_state == TCP_ESTABLISHED || s->tcp_state == TCP_FIN_WAIT1 ||
           s->tcp_state == TCP_FIN_WAIT2;
}

/* The app drained n bytes from the recv buffer; the advertised window grows.
 * If it reopened from (near) zero, send a window-update ACK so a sender that
 * stalled on a full window resumes. */
void tcp_rx_consumed(socket_t *s, uint32_t n)
{
    if (s->type != SOCK_STREAM) return;
    uint64_t f = spin_lock_irq(&s->recv_lock);
    uint32_t before = (TCP_RCV_WND > s->rcv_buffered) ? TCP_RCV_WND - s->rcv_buffered : 0;
    s->rcv_buffered = (n > s->rcv_buffered) ? 0 : s->rcv_buffered - n;
    uint32_t after = (TCP_RCV_WND > s->rcv_buffered) ? TCP_RCV_WND - s->rcv_buffered : 0;
    spin_unlock_irq(&s->recv_lock, f);
    if (s->domain == AF_UNIX || !tcp_can_rx(s)) return;

    /* Reassembled data refused for want of budget can go now. Nothing else would
     * retry it: the sender does not resend what the receiver has SACKed. */
    uint64_t tl = tcp_lock(s);
    uint32_t was = s->rcv_nxt;
    int refused = s->rcv_refused;
    s->rcv_refused = 0;
    tcp_ooo_drain(s);
    tcp_fin_in(s);
    if (s->rcv_nxt != was || (refused && !s->rcv_refused) ||
        (before < TCP_MSS && after >= TCP_MSS))
        tcp_tx_seg(s, TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);
    tcp_unlock(s, tl);
}

/* Wake who waits in connect() or send() (tcp_send_wait). The caller has already
 * updated tcp_state, the send window and any accept queue: a waiter that looked
 * under recv_lock before that is on the queue once the lock has been had, and one
 * that looks later sees it, without locking the whole TCP state machine. An ACK
 * does this and no more: as a poll notification each would be an EPOLLOUT edge with
 * nothing new (Linux wakes writers on an ACK only when the send buffer was full). */
static void tcp_wake_sender(socket_t *s)
{
    uint64_t f = spin_lock_irq(&s->recv_lock);
    spin_unlock_irq(&s->recv_lock, f);
    wq_wake(&s->conn_wait);
}

static void tcp_wake_connect(socket_t *s)
{
    tcp_wake_sender(s);
    sock_notify(s);   /* connected (or refused): writable, an EPOLLET edge */
}

static void tcp_wake_recv(socket_t *s)
{
    uint64_t f = spin_lock_irq(&s->recv_lock);
    spin_unlock_irq(&s->recv_lock, f);
    wq_wake(&s->recv_wait);
    sock_notify(s);
}

/* The connection is over; err is left for the next syscall to report. */
static void tcp_closed(socket_t *s, int err)
{
    tcp_syn_done(s);
    if (err) s->so_error = err;
    smp_wmb();   /* who sees the end sees its error (tcp_over_poll, sock_eof_rc) */
    s->tcp_state = TCP_CLOSED;
    s->linger_deadline = 0;
    s->tcp_hold_len = s->tcp_hold_out = 0;   /* held for this peer, not for the next one */
    s->tcp_hold_deadline = 0;
    seg_clear(s);
    tcp_wake_connect(s);
    tcp_wake_recv(s);
}

/* Room for a full segment, or for anything at all when nothing is in flight: no
 * ACK is coming then to open more. */
int tcp_can_send(const socket_t *s)
{
    if (s->tcp_state != TCP_ESTABLISHED && s->tcp_state != TCP_CLOSE_WAIT) return 0;
    uint32_t room = tcp_room(s);
    return room && (s->snd_nxt == s->snd_una || room >= s->snd_mss);
}

/* Sleep until tcp_send can make progress or the connection has an answer. The
 * timeout is a backstop; every path that opens the window wakes this. */
int tcp_send_wait(socket_t *s)
{
    uint64_t f = spin_lock_irq(&s->recv_lock);
    if (tcp_can_send(s) || (s->tcp_state != TCP_ESTABLISHED && s->tcp_state != TCP_CLOSE_WAIT &&
                            s->tcp_state != TCP_SYN_SENT)) {
        spin_unlock_irq(&s->recv_lock, f);
        return 0;
    }
    sleep_on_locked_until(&s->conn_wait, &s->recv_lock, f, kernel_ticks + TIMER_HZ);
    return task_has_actionable_signal() ? -4 : 0;
}

/* ── port allocation ─────────────────────────────────────── */

#define EPHEMERAL_FIRST 49152
#define EPHEMERAL_PORTS (65536 - EPHEMERAL_FIRST)
static uint16_t   next_ephemeral  = EPHEMERAL_FIRST;
static spinlock_t ephemeral_lock  = SPINLOCK_INIT;

uint16_t alloc_port(void)
{
    uint64_t f = spin_lock_irq(&ephemeral_lock);
    uint16_t p = next_ephemeral++;
    if (next_ephemeral == 0) next_ephemeral = EPHEMERAL_FIRST;
    spin_unlock_irq(&ephemeral_lock, f);
    return p;
}

static int tcp_same_ends(const socket_t *o, const socket_t *s, uint16_t port)
{
    return o->net_ns == s->net_ns && o->domain == s->domain && o->local_port == port && o->remote_port == s->remote_port &&
           (s->domain == AF_INET6 ? in6_eq(&o->remote_ip6, &s->remote_ip6)
                                  : o->remote_ip == s->remote_ip &&
                                    (!s->local_ip || !o->local_ip || o->local_ip == s->local_ip));
}

/* s gets port as its end of the connection to its peer, unless a socket of its
 * namespace is in the way: one that is bound to a port we only picked, or a
 * connection with the same two ends, which would get the answers meant for ours.
 * One of this machine with itself that only waits out its TIME_WAIT makes room
 * after a second, as Linux's (tcp_tw_reuse): it is *old, for the caller to free.
 * Looked at and taken in one gsock_lock section, from which on s counts as connecting:
 * of two that want one port at once the second finds the first. s's lock is held; o's is
 * only tried for, the order being a connection's, then gsock_lock. 1: taken, 0: in the
 * way, -1: somebody is at work on the one in the way, ask again. */
static int tcp_claim_port(socket_t *s, uint16_t port, int picked, socket_t **old)
{
    int busy = 0;
    uint64_t f = spin_lock_irq(&gsock_lock), of;
    socket_t *o = picked ? sock_conn_chain(port, 0) : NULL;
    while (o && (o->net_ns != s->net_ns || o->local_port != port || (o->remote_port && o->tcp_state != TCP_LISTEN)))
        o = o->conn_next;
    if (!o) {
        o = sock_conn_chain(port, s->remote_port);
        while (o && (o == s || o->tcp_state == TCP_CLOSED || !tcp_same_ends(o, s, port))) o = o->conn_next;
        if (o && o->tcp_state == TCP_TIME_WAIT && o->orphan && netdev_is_loopback(s->dev) &&
            o->linger_deadline + TIMER_HZ <= kernel_ticks + TCP_TIME_WAIT_TICKS) {
            busy = !spin_trylock_irq(&o->tcp_lk, &of);
            socket_t *w = o;
            if (!busy && w->tcp_state == TCP_TIME_WAIT && w->orphan) {
                sock_hold(w);
                w->tcp_state = TCP_CLOSED;
                w->orphan = 0;
                *old = w;
                o = NULL;
            }
            if (!busy) spin_unlock_irq(&w->tcp_lk, of);
        }
    }
    if (!o) {
        s->local_port = port;
        s->tcp_state = TCP_SYN_SENT;
        sock_register_locked(s);
    }
    spin_unlock_irq(&gsock_lock, f);
    return o ? -busy : 1;
}

/* ── socket lookup ───────────────────────────────────────── */

socket_t *tcp_sock_find(struct net_namespace *ns, uint32_t local_ip, uint16_t local_port,
                        uint32_t remote_ip, uint16_t remote_port)
{
    spinlock_t *lk = sock_conn_lock(local_port, remote_port);
    uint64_t f = spin_lock_irq(lk);
    for (socket_t *s = sock_conn_chain(local_port, remote_port); s; s = s->conn_next) {
        if (s->net_ns != ns) continue;
        if (s->type != SOCK_STREAM) continue;
        if (s->local_port  != local_port)  continue;
        if (s->remote_port != remote_port) continue;
        if (s->remote_ip   != remote_ip)   continue;
        if (s->tcp_state == TCP_CLOSED)    continue;   /* gets the peer a RST */
        if (s->tcp_state == TCP_LISTEN || !remote_port) continue;   /* a listener is no connection */
        if (s->local_ip && s->local_ip != local_ip) continue;   /* another of our addresses */
        sock_hold(s);
        spin_unlock_irq(lk, f);
        return s;
    }
    spin_unlock_irq(lk, f);
    return NULL;
}

void tcp_unreachable(struct net_namespace *ns, uint32_t local_ip, uint16_t local_port,
                     uint32_t remote_ip, uint16_t remote_port, int err)
{
    socket_t *s = tcp_sock_find(ns, local_ip, local_port, remote_ip, remote_port);
    if (!s) return;
    uint64_t tl = tcp_lock(s);
    if (s->tcp_state == TCP_SYN_SENT) tcp_closed(s, err);
    tcp_unlock(s, tl);
    sock_put(s);
}

socket_t *tcp_sock_find6(struct net_namespace *ns, const in6_addr_t *local_ip6, uint16_t local_port,
                         const in6_addr_t *remote_ip6, uint16_t remote_port)
{
    spinlock_t *lk = sock_conn_lock(local_port, remote_port);
    uint64_t f = spin_lock_irq(lk);
    for (socket_t *s = sock_conn_chain(local_port, remote_port); s; s = s->conn_next) {
        if (s->net_ns != ns) continue;
        if (s->type != SOCK_STREAM) continue;
        if (s->domain != AF_INET6) continue;
        if (s->local_port  != local_port)  continue;
        if (s->remote_port != remote_port) continue;
        if (!in6_eq(&s->remote_ip6, remote_ip6)) continue;
        if (!in6_is_unspec(&s->local_ip6) && !in6_eq(&s->local_ip6, local_ip6)) continue;
        if (s->tcp_state == TCP_CLOSED) continue;
        if (s->tcp_state == TCP_LISTEN || !remote_port) continue;   /* a listener is no connection */
        sock_hold(s);
        spin_unlock_irq(lk, f);
        return s;
    }
    spin_unlock_irq(lk, f);
    return NULL;
}

/* The listener on local_port that fits the address a SYN is for best: one bound
 * to that address before one bound to none, and for IPv4 an IPv6 one on "::"
 * last. dst6 is NULL for IPv4. */
socket_t *tcp_listen_find(struct net_namespace *ns, uint16_t local_port,
                          const in6_addr_t *dst6, uint32_t dst4)
{
    socket_t *found = NULL;
    int best = -1;
    spinlock_t *lk = sock_conn_lock(local_port, 0);
    uint64_t f = spin_lock_irq(lk);
    for (socket_t *s = sock_conn_chain(local_port, 0); s; s = s->conn_next) {
        if (s->net_ns != ns || s->type != SOCK_STREAM) continue;
        if (s->tcp_state != TCP_LISTEN || s->local_port != local_port) continue;
        int fit = dst6 ? sock_fit6(s, dst6, NULL, 0) : sock_fit4(s, dst4, 0, 0);
        if (fit > best) { best = fit; found = s; }
    }
    if (found) sock_hold(found);
    spin_unlock_irq(lk, f);
    return found;
}

/* ── data delivery to socket recv queue ─────────────────── */

/* Bytes queued, from the front of data: the caller acknowledges only those. A
 * segment reassembled from IP fragments can be longer than one skb. */
int sock_tcp_deliver(socket_t *s, const void *data, uint16_t len)
{
    uint16_t done = 0;
    while (done < len) {
        skb_t *skb = skb_alloc();
        if (!skb) break;
        uint16_t n = len - done > SKB_DATA_MAX ? SKB_DATA_MAX : len - done;
        memcpy(skb->data, (const uint8_t *)data + done, n);
        skb->len = n;
        if (sock_charge_skb(s, skb) != 0) { skb_free(skb); break; }
        sock_queue_skb(s, skb);
        done += n;
    }
    return done;
}

/* ── RST sender ──────────────────────────────────────────── */

static void send_rst_v4(netdev_t *dev, uint32_t peer_ip, uint32_t our_ip,
                        tcp_hdr_t *th, uint16_t seglen)
{
    skb_t *skb = skb_alloc();
    if (!skb) return;
    skb->len = 0;

    tcp_hdr_t *r = (tcp_hdr_t *)skb_push(skb, sizeof(tcp_hdr_t));
    memset(r, 0, sizeof(tcp_hdr_t));
    r->src_port = th->dst_port;
    r->dst_port = th->src_port;
    if (th->flags & TCP_ACK) {
        r->seq   = th->ack;
        r->flags = TCP_RST;
    } else {
        r->seq   = 0;
        r->ack   = htonl(ntohl(th->seq) + seglen);
        r->flags = TCP_RST | TCP_ACK;
    }
    r->data_off = (sizeof(tcp_hdr_t) / 4) << 4;
    r->window   = 0;
    r->checksum = tcp_cksum(our_ip, peer_ip, r, skb->len);
    ip_tx_from(dev, skb, our_ip, peer_ip, IP_PROTO_TCP);
}

/* IPv6 RST for an unexpected segment. src6/dst6 are the received packet's
 * addresses; the RST is sent back to src6 with us (dst6) as the source. */
static void send_rst6(netdev_t *dev, const in6_addr_t *src6, const in6_addr_t *dst6,
                      tcp_hdr_t *th, uint16_t seglen)
{
    skb_t *skb = skb_alloc();
    if (!skb) return;
    skb->len = 0;

    tcp_hdr_t *r = (tcp_hdr_t *)skb_push(skb, sizeof(tcp_hdr_t));
    memset(r, 0, sizeof(tcp_hdr_t));
    r->src_port = th->dst_port;
    r->dst_port = th->src_port;
    if (th->flags & TCP_ACK) {
        r->seq   = th->ack;
        r->flags = TCP_RST;
    } else {
        r->seq   = 0;
        r->ack   = htonl(ntohl(th->seq) + seglen);
        r->flags = TCP_RST | TCP_ACK;
    }
    r->data_off = (sizeof(tcp_hdr_t) / 4) << 4;
    r->window   = 0;
    r->checksum = ipv6_pseudo_cksum(dst6, src6, IP6_NH_TCP, r, skb->len);
    ipv6_tx_from(dev, skb, dst6, src6, IP6_NH_TCP, -1, 0);
}

/* RX addressing, family-tagged so the state machine is shared by v4 and v6. */
typedef struct {
    uint8_t    family;
    uint32_t   src4, dst4;   /* AF_INET, host byte order */
    in6_addr_t src6, dst6;   /* AF_INET6 */
} tcp_rxkey_t;

/* ── main RX path ────────────────────────────────────────── */

#define TCP_MAX_WSCALE 14

/* Scan a SYN segment's options for the window-scale shift (RFC 1323).
 * Returns the shift, or -1 if the peer offered no window scaling. */
static int tcp_opt_wscale(const tcp_hdr_t *th, uint8_t hlen)
{
    const uint8_t *o   = (const uint8_t *)th + sizeof(tcp_hdr_t);
    const uint8_t *end = (const uint8_t *)th + hlen;
    while (o < end) {
        if (o[0] == 0) break;                 /* end of options */
        if (o[0] == 1) { o++; continue; }      /* NOP */
        if (o + 1 >= end || o[1] < 2 || o + o[1] > end) break;
        if (o[0] == 3 && o[1] == 3)                /* window scale: at most 14 */
            return o[2] > TCP_MAX_WSCALE ? TCP_MAX_WSCALE : o[2];   /* (RFC 7323 2.3, Linux) */
        o += o[1];
    }
    return -1;
}

/* The peer's MSS from a SYN, or the RFC 1122 default when it sent none. */
static uint32_t tcp_opt_mss(const tcp_hdr_t *th, uint8_t hlen)
{
    const uint8_t *o   = (const uint8_t *)th + sizeof(tcp_hdr_t);
    const uint8_t *end = (const uint8_t *)th + hlen;
    while (o < end) {
        if (o[0] == 0) break;
        if (o[0] == 1) { o++; continue; }
        if (o + 1 >= end || o[1] < 2 || o + o[1] > end) break;
        if (o[0] == 2 && o[1] == 4) return ((uint32_t)o[2] << 8) | o[3];
        o += o[1];
    }
    return 536;
}

/* Payload of a full segment on this connection, once ts_ok is settled
 * (tcp_mss.h: the peer's MSS is not trusted) */
static void tcp_set_mss(socket_t *s, uint32_t peer_mss)
{
    uint32_t ours = s->domain == AF_INET6 ? TCP_MSS6 : TCP_MSS;
    s->snd_mss = tcp_mss_calc(peer_mss, ours, s->ts_ok, SKB_DATA_MAX);
}

/* Did this SYN carry the SACK-permitted option (RFC 2018)? */
static int tcp_opt_sack_perm(const tcp_hdr_t *th, uint8_t hlen)
{
    const uint8_t *o   = (const uint8_t *)th + sizeof(tcp_hdr_t);
    const uint8_t *end = (const uint8_t *)th + hlen;
    while (o < end) {
        if (o[0] == 0) break;
        if (o[0] == 1) { o++; continue; }
        if (o + 1 >= end || o[1] < 2 || o + o[1] > end) break;
        if (o[0] == 4 && o[1] == 2) return 1;
        o += o[1];
    }
    return 0;
}

/* Extract the timestamp option's TSval/TSecr (RFC 7323); 1 if present. */
static int tcp_opt_ts(const tcp_hdr_t *th, uint8_t hlen, uint32_t *tsval, uint32_t *tsecr)
{
    const uint8_t *o   = (const uint8_t *)th + sizeof(tcp_hdr_t);
    const uint8_t *end = (const uint8_t *)th + hlen;
    while (o < end) {
        if (o[0] == 0) break;
        if (o[0] == 1) { o++; continue; }
        if (o + 1 >= end || o[1] < 2 || o + o[1] > end) break;
        if (o[0] == 8 && o[1] == 10) {
            uint32_t v, e;
            memcpy(&v, o + 2, 4); memcpy(&e, o + 6, 4);
            *tsval = ntohl(v); *tsecr = ntohl(e);
            return 1;
        }
        o += o[1];
    }
    return 0;
}

/* Mark unacked segments the peer reported as received via SACK blocks, so the
 * retransmit path skips them and resends only the real gaps. */
static void tcp_process_sack(socket_t *s, const tcp_hdr_t *th, uint8_t hlen)
{
    const uint8_t *o   = (const uint8_t *)th + sizeof(tcp_hdr_t);
    const uint8_t *end = (const uint8_t *)th + hlen;
    while (o < end) {
        if (o[0] == 0) break;
        if (o[0] == 1) { o++; continue; }
        if (o + 1 >= end || o[1] < 2 || o + o[1] > end) break;
        if (o[0] == 5 && o[1] >= 10 && ((o[1] - 2) % 8) == 0) {
            int nb = (o[1] - 2) / 8;
            for (int i = 0; i < nb; i++) {
                uint32_t l, r;
                memcpy(&l, o + 2 + i * 8, 4);
                memcpy(&r, o + 2 + i * 8 + 4, 4);
                l = ntohl(l); r = ntohl(r);
                if (seq_le(r, s->snd_una) || seq_lt(s->snd_nxt, r)) continue;   /* of long ago, or of nothing we sent */
                for (tcp_seg_t *g = s->unacked_head; g && seq_lt(g->seq, r); g = g->next)
                    if (!g->sacked && seq_le(l, g->seq) && seq_le(g->seq + seg_span(g), r)) {
                        rack_arrived(s, g);
                        if (!g->lost) s->pipe_less += seg_span(g);
                        g->lost = 0;
                        g->sacked = 1;
                        s->nsacked++;
                    }
            }
        }
        o += o[1];
    }
}

/* Is the window of this segment the peer's latest? Segments overtake each other on the
 * way, and an old "no room" believed after the new window stops the sender until its
 * probe. RFC 9293 3.10.7.4: a later number, or an ACK of more. With both the same the
 * window only grows as the reader reads; a smaller one is believed when its timestamp
 * is later. */
static int tcp_wnd_newer(socket_t *s, uint32_t seq, uint32_t ack, uint32_t wnd, int has_ts, uint32_t tsval)
{
    has_ts = has_ts && s->ts_ok;
    if (!seq_lt(s->snd_una, ack)) {
        if (seq_lt(ack, s->snd_una) || seq_lt(seq, s->snd_wl1)) return 0;
        if (seq == s->snd_wl1 && wnd < s->snd_wnd && has_ts && !seq_lt(s->snd_wl_ts, tsval)) return 0;
    }
    if (seq_lt(s->snd_wl1, seq)) s->snd_wl1 = seq;
    if (has_ts) s->snd_wl_ts = tsval;
    return 1;
}

/* Everything an ACK says, in any state past the handshake: 3 duplicate ACKs trigger
 * fast retransmit and the NewReno fast-recovery loop (RFC 5681 §3.2, RFC 6582). */
static void tcp_ack_in(socket_t *s, uint32_t ack, const tcp_hdr_t *th, uint8_t hlen, int newer,
                       int has_ts, uint32_t tsecr, uint16_t dlen, uint8_t flags)
{
    uint32_t old_wnd = s->snd_wnd;
    uint32_t wnd = (uint32_t)ntohs(th->window) << s->snd_wscale;

    if (s->sack_ok && hlen > sizeof(tcp_hdr_t)) tcp_process_sack(s, th, hlen);
    if (seq_lt(s->snd_una, ack) && seq_le(ack, s->snd_nxt)) {   /* new data acked */
        uint32_t acked = ack - s->snd_una;
        s->snd_una = ack;
        /* only here: a duplicate echoes an old TSval and would undo the backoff */
        if (s->ts_ok && has_ts && tsecr) tcp_rtt_update(s, tsecr);
        if (s->in_recovery) {
            /* 2 is recovery from an RTO: slow start, not a deflating fast recovery */
            int rto = s->in_recovery == 2;
            seg_ack(s, ack, rto ? acked : 0);
            if (seq_le(s->recover, ack)) {        /* full ACK → leave recovery */
                s->in_recovery = 0;
                s->dup_acks = 0;
                if (!rto) s->cwnd = s->ssthresh;  /* deflate (RFC 6582 §3.2 step 6) */
            } else if (s->sack_ok) {              /* what is lost goes below, by its own time */
            } else if (rto) {
                tcp_retransmit_one(s);
                tcp_retransmit_one(s);
            } else {                              /* partial ACK: resend next, deflate */
                tcp_retransmit_one(s);
                s->cwnd = (s->cwnd > acked) ? s->cwnd - acked : TCP_MSS;
                if (acked >= TCP_MSS) s->cwnd += TCP_MSS;
            }
        } else {
            s->dup_acks = 0;
            seg_ack(s, ack, acked);
        }
    } else if (!s->sack_ok && ack == s->snd_una && dlen == 0 && s->unacked_head && wnd == old_wnd &&
               !(flags & (TCP_SYN | TCP_FIN))) {
        if (s->in_recovery) {
            if (s->in_recovery == 1) s->cwnd += TCP_MSS;   /* inflate per extra dup-ACK */
            tcp_retransmit_hole(s);
        } else if (++s->dup_acks == 3) {
            tcp_cc_on_loss(s);
            s->recover     = s->snd_nxt;      /* recovery point (NewReno) */
            s->in_recovery = 1;
            s->cwnd        = s->ssthresh + 3u * TCP_MSS;
            s->rtx_next    = s->unacked_head->seq;
            tcp_retransmit_one(s);
        }
    }
    if (s->sack_ok && s->unacked_head) rack_recover(s);
    if (newer) s->snd_wnd = wnd;
    s->probes  = 0;
    if (!wnd) {
        if (s->unacked_head) s->retx_count = 0;   /* full, not gone: keeps retrying */
    } else if (newer) {
        s->persist_deadline = 0;
        s->persist_n = 0;
        if (!old_wnd && s->unacked_head) {        /* no need to wait out a backed-off RTO */
            s->rtx_next = s->unacked_head->seq;
            tcp_retransmit_one(s);
            s->retx_deadline = kernel_ticks + s->rto;
        }
    }
    smp_mb();   /* the new window, then the mark: sock_poll_vfs sets the mark, then looks at the window */
    if (s->poll_out_blocked && tcp_can_send(s)) { s->poll_out_blocked = 0; sock_ready(s, POLLOUT_SET); }
    tcp_wake_sender(s);
}

static void tcp_enter_time_wait(socket_t *s)
{
    s->tcp_state = TCP_TIME_WAIT;
    s->linger_deadline = kernel_ticks + TCP_TIME_WAIT_TICKS;
    seg_clear(s);
}

/* The peer has acknowledged everything, our FIN included if one went out. */
static void tcp_fin_acked(socket_t *s)
{
    switch (s->tcp_state) {
    case TCP_FIN_WAIT1:
        seg_clear(s);
        s->tcp_state = TCP_FIN_WAIT2;
        if (s->orphan) s->linger_deadline = kernel_ticks + TCP_FIN_LINGER;
        break;
    case TCP_CLOSING:  tcp_enter_time_wait(s); break;
    case TCP_LAST_ACK: tcp_closed(s, 0);       break;
    default: break;
    }
}

/* In-sequence and future data. Everything is answered with an ACK, which also
 * tells the peer of a refusal through the window it carries. */
/* 1: skb itself is in the reader's queue now, the caller's no more */
static int tcp_rx_data(socket_t *s, uint32_t seq, skb_t *skb)
{
    const uint8_t *data = skb->data;
    uint16_t len = skb->len;
    int took = 0;
    if (seq_lt(seq, s->rcv_nxt)) {      /* a retransmission may reach past rcv_nxt */
        uint32_t old = s->rcv_nxt - seq;
        data += old < len ? old : len;
        len  -= old < len ? (uint16_t)old : len;
        seq   = s->rcv_nxt;
    }
    uint32_t room = TCP_RCV_WND > s->rcv_buffered ? TCP_RCV_WND - s->rcv_buffered : 0;
    int now = 1;   /* ACK at once: anything but plain in-order data that fit */
    if (seq == s->rcv_nxt) {
        if (len > room) len = (uint16_t)room;
        uint16_t n = len;
        if (len && len == skb->len && sock_charge_skb(s, skb) == 0) {
            took = 1;
            sock_queue_skb(s, skb);
        } else {
            n = (uint16_t)sock_tcp_deliver(s, data, len);
        }
        s->rcv_nxt += n;
        s->rcv_refused = n < len;
        int had_ooo = s->ooo_head != NULL;
        if (!s->rcv_refused) tcp_ooo_drain(s);
        now = !n || s->rcv_refused || had_ooo;
        s->delack_bytes += n;
    } else if (len && (seq - s->rcv_nxt) + len <= TCP_RCV_WND) {
        tcp_ooo_insert(s, seq, data, len);
    }
    /* Delayed ACK (RFC 1122 4.2.3.2, RFC 5681 4.2; Linux tcp_ack_snd_check): an
     * answer the application sends soon carries the ACK, one segment instead of
     * two each way */
    uint32_t mss = s->domain == AF_INET6 ? TCP_MSS6 : TCP_MSS;
    if (now || ++s->rx_segs <= TCP_QUICKACKS || s->delack_bytes >= 2 * mss)
        tcp_tx_seg(s, TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);
    else if (!s->delack_deadline)
        s->delack_deadline = kernel_ticks + TCP_DELACK_TICKS;
    return took;
}

/* What was set on the listener is set on each of its connections, as in Linux, where
 * the child is a copy (but for SO_PRIORITY, which starts at 0). Without SO_REUSEADDR a server could not be started again
 * while a connection of the last run was open. */
static void tcp_child_options(socket_t *c, const socket_t *ls)
{
    c->so_reuseaddr   = ls->so_reuseaddr;
    c->so_reuseport   = ls->so_reuseport;
    c->so_keepalive   = ls->so_keepalive;
    c->so_oobinline   = ls->so_oobinline;
    c->so_broadcast   = ls->so_broadcast;
    c->so_dontroute   = ls->so_dontroute;
    c->so_tstamp      = ls->so_tstamp;
    c->so_linger_on   = ls->so_linger_on;
    c->so_linger_secs = ls->so_linger_secs;
    c->so_rcvbuf      = ls->so_rcvbuf;
    c->so_sndbuf      = ls->so_sndbuf;
    c->rcv_timeo      = ls->rcv_timeo;
    c->snd_timeo      = ls->snd_timeo;
    c->tcp_nodelay    = ls->tcp_nodelay;
    c->tcp_cork       = ls->tcp_cork;
    c->cc_cubic       = ls->cc_cubic;
}

/* c into the table, unless a connection with its two ends is there */
static int tcp_child_register(socket_t *c)
{
    uint64_t f = spin_lock_irq(&gsock_lock);
    socket_t *o = sock_conn_chain(c->local_port, c->remote_port);
    while (o && (o->type != SOCK_STREAM || o->tcp_state == TCP_CLOSED || o->tcp_state == TCP_LISTEN ||
                 !tcp_same_ends(o, c, c->local_port))) o = o->conn_next;
    if (!o) sock_register_locked(c);
    spin_unlock_irq(&gsock_lock, f);
    return !o;
}

/* A segment for no connection: a SYN to a listener opens one (SYN-ACK sent,
 * socket in SYN_RECV); anything else is answered with a RST. Frees skb. */
static void tcp_no_socket(netdev_t *dev, skb_t *skb, const tcp_rxkey_t *key, tcp_hdr_t *th,
                          uint32_t seq, uint16_t dlen, int syn_ws, int syn_sack, uint32_t syn_mss,
                          int rx_has_ts, uint32_t rx_tsval)
{
    uint16_t src_port = ntohs(th->src_port);
    uint16_t dst_port = ntohs(th->dst_port);
    uint32_t src_ip   = key->src4;
    uint8_t  flags    = th->flags;
    int      v6        = (key->family == AF_INET6);
    /* check for listen socket */
    socket_t *ls = tcp_listen_find(dev->net_ns, dst_port, v6 ? &key->dst6 : NULL, key->dst4);
    if (ls && (flags & TCP_SYN) && !(flags & TCP_ACK)) {
        /* A full listener drops the SYN, as Linux tcp_conn_request: with its
         * accept queue full, or as many handshakes under way as the queue
         * holds (Linux answers those with SYN cookies; Ranix has none, so the
         * peer's SYN retransmit asks again). The peer gets no RST: it is a
         * busy server, not a closed port. */
        if (sock_acceptq_full(ls) ||
            __atomic_load_n(&ls->synq_len, __ATOMIC_RELAXED) > (uint32_t)ls->backlog) {
            skb_free(skb); sock_put(ls); return;
        }
        /* incoming SYN → create new socket, send SYN-ACK */
        socket_t *ns = sock_alloc(key->family, SOCK_STREAM, IP_PROTO_TCP);
        if (!ns) { skb_free(skb); sock_put(ls); return; }
        /* this runs on no task of the listener's: it pays for its connections */
        if (cgroup_charge_to(ls->cg, sizeof(*ns), 0) != 0) {
            sock_put(ns); skb_free(skb); sock_put(ls); return;
        }
        ns->cg = ls->cg;
        /* sock_alloc took the namespace of whichever task runs this RX path */
        net_ns_put(ns->net_ns);
        ns->net_ns      = net_ns_get(dev->net_ns);
        ns->dev         = dev;
        if (!v6) {   /* answers leave the device of the address the SYN was for */
            netdev_t *e;
            for (int i = 0; (e = net_dev_in(dev->net_ns, i)); i++)
                if (e->ip == key->dst4 && e != &dev->net_ns->lo) ns->dev = e;
        }
        if (v6) { ns->local_ip6 = key->dst6; ns->remote_ip6 = key->src6; }
        else    { ns->local_ip  = key->dst4; ns->remote_ip  = src_ip;    }
        ns->local_port  = dst_port;
        ns->remote_port = src_port;
        ns->port_locked = ls->port_locked;   /* as Linux's clone keeps sk_userlocks */
        tcp_child_options(ns, ls);
        ns->addr_locked = ls->addr_locked;
        ns->ip6_uhops   = ls->ip6_uhops;     /* and its IPv6 options, as Linux's */
        ns->ip6_mhops   = ls->ip6_mhops;     /* tcp_v6_syn_recv_sock copies them */
        ns->ip6_mcast_if = ls->ip6_mcast_if;
        ns->ip6_mloop_off = ls->ip6_mloop_off;
        if (!v6 && (ls->domain == AF_INET6 || ls->v4mapped)) ns->v4mapped = 1;
        ns->rcv_nxt     = seq + 1;
        ns->snd_nxt     = tcp_isn();
        ns->snd_una     = ns->snd_nxt;
        ns->tcp_state   = TCP_SYN_RECV;
        ns->snd_wnd     = ntohs(th->window);   /* SYN window is unscaled */
        if (syn_ws >= 0) { ns->snd_wscale = (uint8_t)syn_ws; ns->rcv_wscale = TCP_WSCALE; }
        if (syn_sack) ns->sack_ok = 1;
        if (rx_has_ts) { ns->ts_ok = 1; ns->ts_recent = rx_tsval; }
        tcp_set_mss(ns, syn_mss);
        tcp_cc_init(ns);
        ns->orphan = 1;      /* TCP's own until it reaches the accept queue */
        ns->syn_listener = ls;   /* our reference on ls becomes the child's */
        __atomic_fetch_add(&ls->synq_len, 1, __ATOMIC_RELAXED);
        sock_hold(ns);   /* a RST and a tick may end it before we have its lock */
        if (!tcp_child_register(ns)) {   /* the same SYN twice, on two CPUs: one connection */
            sock_put(ns); sock_put(ns); skb_free(skb); return;
        }

        /* from here on tcp_tick finds it: once closed it is freed at the unlock */
        uint64_t tl = tcp_lock(ns);
        tcp_tx_seg(ns, TCP_SYN | TCP_ACK, ns->snd_nxt, ns->rcv_nxt, NULL, 0);
        if (seg_enqueue(ns, TCP_SYN | TCP_ACK, ns->snd_nxt, NULL, 0, NULL) != 0)
            tcp_closed(ns, 0);
        ns->snd_nxt++;
        tcp_unlock(ns, tl);
        sock_put(ns);

        skb_free(skb); return;
    }
    /* unexpected segment → RST */
    if (!(flags & TCP_RST)) {
        uint16_t seglen = dlen + ((flags & TCP_SYN) ? 1 : 0) + ((flags & TCP_FIN) ? 1 : 0);
        if (v6) send_rst6(dev, &key->src6, &key->dst6, th, seglen);
        else    send_rst_v4(dev, key->src4, key->dst4, th, seglen);
    }
    sock_put(ls);
    skb_free(skb); return;
}

/* SYN_SENT: the peer's SYN-ACK completes our connect(). */
static void tcp_synsent_in(socket_t *s, tcp_hdr_t *th, uint32_t seq, uint32_t ack, uint8_t flags,
                           int syn_ws, int syn_sack, uint32_t syn_mss, int rx_has_ts, uint32_t rx_tsval,
                           uint32_t rx_tsecr)
{
    if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK)) {
        if (ack != s->snd_nxt) return;   /* stale/duplicate SYN-ACK — unlock+free below */
        s->rcv_nxt    = seq + 1;
        s->snd_una    = ack;
        s->snd_wnd    = ntohs(th->window);   /* SYN-ACK window is unscaled */
        s->snd_wl1    = seq;
        s->snd_wl_ts  = rx_tsval;
        if (syn_ws >= 0) { s->snd_wscale = (uint8_t)syn_ws; s->rcv_wscale = TCP_WSCALE; }
        if (syn_sack) s->sack_ok = 1;
        if (rx_has_ts) { s->ts_ok = 1; s->ts_recent = rx_tsval; }
        tcp_set_mss(s, syn_mss);
        s->tcp_state  = TCP_ESTABLISHED;
        tcp_cc_init(s);
        if (s->ts_ok && rx_tsecr) tcp_rtt_update(s, rx_tsecr);   /* else a first loss waits a second (RFC 6298 2.2) */
        seg_ack(s, ack, 0);
        tcp_tx_seg(s, TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);
        tcp_wake_connect(s);
    }
}

/* move to the listener's accept queue. 1 queued, 0 the listener stopped
 * listening during the handshake (reset). */
static int tcp_to_accept_queue(socket_t *s)
{
    socket_t *ls = s->syn_listener;
    /* Whether it still listens is asked where the queue is: a close takes the queue
     * and ends the listening in one step (tcp_listener_abort). */
    uint64_t af = ls ? spin_lock_irq(&ls->recv_lock) : 0;
    int open = ls && ls->tcp_state == TCP_LISTEN;
    if (open) {
        s->orphan = 0;   /* before an accept() can have it */
        sock_acceptq_add_locked(ls, s);
    }
    if (ls) spin_unlock_irq(&ls->recv_lock, af);
    if (open) {
        wake_up(&ls->accept_wq);
        sock_ready(ls, POLLIN_SET);
        tcp_syn_done(s);
        return 1;
    }
    tcp_tx_seg(s, TCP_RST | TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);
    tcp_closed(s, 0);
    return 0;
}

/* The peer's FIN, once all that is ahead of it is here (tcp_established_in notes it) */
static void tcp_fin_in(socket_t *s)
{
    if (!s->fin_early || s->fin_seq != s->rcv_nxt || !tcp_can_rx(s)) return;
    s->fin_early = 0;
    s->rcv_nxt++;
    s->rcv_end = 1;
    tcp_tx_seg(s, TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);
    if (s->tcp_state == TCP_ESTABLISHED)      s->tcp_state = TCP_CLOSE_WAIT;
    else if (s->tcp_state == TCP_FIN_WAIT1)   s->tcp_state = TCP_CLOSING;
    else                                      tcp_enter_time_wait(s);
    tcp_wake_recv(s);   /* a blocked recv sees EOF and returns 0 */
}

/* An empty segment with an old number is a window probe: only an answer tells the prober
 * the window. Not each of many gets one: two ends that each take the other's ACK for old
 * would answer one another for ever. */
static void tcp_answer_old(socket_t *s)
{
    if (kernel_ticks < s->old_ack_next) return;
    s->old_ack_next = kernel_ticks + TIMER_HZ / 10;
    tcp_tx_seg(s, TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);
}

/* An established (or closing) connection: ACK, data, window probe, FIN. */
/* 1: skb was taken */
static int tcp_established_in(socket_t *s, skb_t *skb, tcp_hdr_t *th, uint32_t seq, uint32_t ack,
                               uint8_t flags, uint16_t dlen, uint8_t rx_hlen,
                               int rx_has_ts, uint32_t rx_tsval, uint32_t rx_tsecr)
{
    if (s->ts_ok && rx_has_ts && seq == s->rcv_nxt) s->ts_recent = rx_tsval;
    if (flags & TCP_ACK) {
        int newer = tcp_wnd_newer(s, seq, ack, (uint32_t)ntohs(th->window) << s->snd_wscale, rx_has_ts, rx_tsval);
        tcp_ack_in(s, ack, th, rx_hlen, newer, rx_has_ts, rx_tsecr, dlen, flags);
        if (ack == s->snd_nxt) tcp_fin_acked(s);
        if (s->tcp_state == TCP_CLOSED) return 0;
    }
    int took = 0;
    if (!tcp_can_rx(s)) {
        /* past the peer's FIN: anything more with a length is a retransmission */
        if (dlen || (flags & TCP_FIN)) tcp_tx_seg(s, TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);
        else if (seq_lt(seq, s->rcv_nxt)) tcp_answer_old(s);
        return 0;
    }
    if (dlen) {
        /* nobody will read it; left unanswered the peer retransmits to no end */
        if (s->orphan && seq_lt(s->rcv_nxt, seq + dlen)) {
            tcp_tx_seg(s, TCP_RST | TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);
            tcp_closed(s, 0);
            return 0;
        }
        took = tcp_rx_data(s, seq, skb);
    } else if (seq_lt(seq, s->rcv_nxt)) {
        tcp_answer_old(s);
    } else if ((flags & TCP_FIN) && seq_lt(s->rcv_nxt, seq)) {
        tcp_tx_seg(s, TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);   /* something is missing before it */
    }
    /* The FIN ends the stream behind the data it follows. What of that is not here yet, it
     * waits for: the network, or two senders' CPUs, may bring it first. */
    if ((flags & TCP_FIN) && seq + dlen - s->rcv_nxt <= TCP_RCV_WND) {
        s->fin_early = 1;
        s->fin_seq = seq + dlen;
    }
    tcp_fin_in(s);
    return took;
}

/* What the program hears of a reset, by where its connection was. In TIME_WAIT that
 * is nothing: both ends are done, and the peer resets the ACK that a late copy of
 * its data drew from us. */
static int tcp_reset_errno(int state)
{
    switch (state) {
    case TCP_SYN_SENT:
    case TCP_SYN_RECV:   return 111;   /* ECONNREFUSED */
    case TCP_CLOSE_WAIT: return 32;    /* EPIPE: only our sending was cut */
    case TCP_TIME_WAIT:  return 0;
    default:             return 104;   /* ECONNRESET */
    }
}

static void tcp_input(netdev_t *dev, skb_t *skb, const tcp_rxkey_t *key)
{
    if (skb->len < (uint16_t)sizeof(tcp_hdr_t)) { skb_free(skb); return; }

    tcp_hdr_t *th  = (tcp_hdr_t *)skb->data;
    uint8_t  hlen  = (uint8_t)((th->data_off >> 4) * 4);
    if (hlen < sizeof(tcp_hdr_t) || hlen > skb->len) { skb_free(skb); return; }

    uint16_t src_port = ntohs(th->src_port);
    uint16_t dst_port = ntohs(th->dst_port);
    uint32_t src_ip   = key->src4;
    uint32_t seq      = ntohl(th->seq);
    uint32_t ack      = ntohl(th->ack);
    uint8_t  flags    = th->flags;
    int      syn_ws   = (flags & TCP_SYN) ? tcp_opt_wscale(th, hlen) : -1;
    int      syn_sack = (flags & TCP_SYN) ? tcp_opt_sack_perm(th, hlen) : 0;
    uint32_t syn_mss  = (flags & TCP_SYN) ? tcp_opt_mss(th, hlen) : 0;
    uint8_t  rx_hlen  = hlen;   /* keep for SACK-block parsing after skb_pull */
    uint32_t rx_tsval = 0, rx_tsecr = 0;
    int      rx_has_ts = tcp_opt_ts(th, hlen, &rx_tsval, &rx_tsecr);
    int      v6        = (key->family == AF_INET6);

    skb_pull(skb, hlen);
    uint16_t dlen = skb->len;

    /* find socket */
find:;
    socket_t *s = v6
        ? tcp_sock_find6(dev->net_ns, &key->dst6, dst_port, &key->src6, src_port)
        : tcp_sock_find(dev->net_ns, key->dst4, dst_port, src_ip, src_port);

    if (!s) {
        tcp_no_socket(dev, skb, key, th, seq, dlen, syn_ws, syn_sack, syn_mss, rx_has_ts, rx_tsval);
        return;
    }

    /* serialise the per-socket state machine against the syscalls */
    uint64_t tl = tcp_lock(s);

    /* RST, as RFC 793 and 5961 have it: in SYN_SENT only when it acknowledges
     * our SYN; elsewhere only at exactly the next expected byte. One in the
     * window but not there gets a challenge ACK (the real peer answers it with
     * a RST that fits); outside the window it is dropped. A guessed RST no
     * longer ends a connection. */
    if (flags & TCP_RST) {
        int st = s->tcp_state, reset = 0;
        if (st == TCP_SYN_SENT)
            reset = (flags & TCP_ACK) && ack == s->snd_nxt;
        else if (st != TCP_LISTEN && st != TCP_CLOSED) {
            uint32_t wnd = tcp_rwnd(s) ? tcp_rwnd(s) : 1;
            if (seq == s->rcv_nxt) reset = 1;
            else if (seq_lt(s->rcv_nxt, seq) && seq_lt(seq, s->rcv_nxt + wnd))
                tcp_tx_seg(s, TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);   /* challenge */
        }
        if (reset) tcp_closed(s, tcp_reset_errno(st));
        tcp_unlock(s, tl);
        sock_put(s);
        skb_free(skb); return;
    }

    switch (s->tcp_state) {

    case TCP_SYN_SENT:
        tcp_synsent_in(s, th, seq, ack, flags, syn_ws, syn_sack, syn_mss, rx_has_ts, rx_tsval, rx_tsecr);
        break;

    case TCP_SYN_RECV:
        /* A repeated SYN means our SYN-ACK never arrived: send it again. */
        if ((flags & TCP_SYN) && !(flags & TCP_ACK)) {
            tcp_tx_seg(s, TCP_SYN | TCP_ACK, s->snd_nxt - 1, s->rcv_nxt, NULL, 0);
            break;
        }
        /* expecting ACK of SYN-ACK. With the listener's queue full it is
         * dropped, as Linux (tcp_abort_on_overflow 0): the connection stays
         * half open, the SYN-ACK goes again and the peer's next ACK may find
         * room. */
        if ((flags & TCP_ACK) && ack == s->snd_nxt &&
            !(s->syn_listener && s->syn_listener->tcp_state == TCP_LISTEN &&
              sock_acceptq_full(s->syn_listener))) {
            s->snd_una   = ack;
            s->snd_wnd   = (uint32_t)ntohs(th->window) << s->snd_wscale;
            s->snd_wl1   = seq;
            s->snd_wl_ts = rx_tsval;
            s->tcp_state = TCP_ESTABLISHED;
            tcp_cc_init(s);
            if (s->ts_ok && rx_tsecr) tcp_rtt_update(s, rx_tsecr);
            seg_ack(s, ack, 0);
            if (!tcp_to_accept_queue(s)) break;
            /* The handshake ACK may carry the peer's first bytes. */
            if (dlen > 0 || (flags & TCP_FIN)) goto established;
        }
        break;

    case TCP_TIME_WAIT:
        /* a new connection on the tuple ends the wait for it */
        if ((flags & TCP_SYN) && !(flags & TCP_ACK) && s->orphan) {
            s->tcp_state = TCP_CLOSED;
            s->orphan = 0;
            tcp_unlock(s, tl);
            sock_free(s);
            sock_put(s);
            goto find;
        }
        /* fall through */
    case TCP_ESTABLISHED:
    case TCP_CLOSE_WAIT:
    case TCP_FIN_WAIT1:
    case TCP_FIN_WAIT2:
    case TCP_CLOSING:
    case TCP_LAST_ACK:
    established:
        if (tcp_established_in(s, skb, th, seq, ack, flags, dlen, rx_hlen, rx_has_ts, rx_tsval, rx_tsecr)) skb = NULL;
        break;

    default: break;
    }

    tcp_unlock(s, tl);
    sock_put(s);
    if (skb) skb_free(skb);
}

void tcp_rx(netdev_t *dev, skb_t *skb, ip_hdr_t *iph)
{
    tcp_rxkey_t key = { .family = AF_INET,
                        .src4 = ntohl(iph->src), .dst4 = ntohl(iph->dst) };
    tcp_input(dev, skb, &key);
}

void tcp6_rx(netdev_t *dev, skb_t *skb, ipv6_hdr_t *ip6)
{
    tcp_rxkey_t key = { .family = AF_INET6, .src6 = ip6->src, .dst6 = ip6->dst };
    tcp_input(dev, skb, &key);
}

/* ── public API ──────────────────────────────────────────── */

uint8_t tcp_state_abi(int state)
{
    static const uint8_t num[] = {
        [TCP_CLOSED] = 7, [TCP_LISTEN] = 10, [TCP_SYN_SENT] = 2, [TCP_SYN_RECV] = 3,
        [TCP_ESTABLISHED] = 1, [TCP_FIN_WAIT1] = 4, [TCP_FIN_WAIT2] = 5,
        [TCP_CLOSE_WAIT] = 8, [TCP_CLOSING] = 11, [TCP_LAST_ACK] = 9, [TCP_TIME_WAIT] = 6,
    };
    return (unsigned)state < sizeof(num) ? num[state] : 7;
}

uint32_t tcp_seg_size(const socket_t *s) { return s->snd_mss ? s->snd_mss : TCP_MSS_DEFAULT; }

/* Times are microseconds, windows and queues are segments. What is not kept (the
 * last_* ages, lost, sacked) stays 0. */
typedef struct {
    uint8_t  state, ca_state, retransmits, probes, backoff, options, wscale, flags;
    uint32_t rto, ato, snd_mss, rcv_mss;
    uint32_t unacked, sacked, lost, retrans, fackets;
    uint32_t last_data_sent, last_ack_sent, last_data_recv, last_ack_recv;
    uint32_t pmtu, rcv_ssthresh, rtt, rttvar, snd_ssthresh, snd_cwnd;
    uint32_t advmss, reordering, rcv_rtt, rcv_space, total_retrans;
} __attribute__((packed)) tcp_info_t;
_Static_assert(sizeof(tcp_info_t) == TCP_INFO_LEN, "struct tcp_info is user ABI");

static uint32_t ticks_us(uint32_t t) { return t * (1000000u / TIMER_HZ); }

uint32_t tcp_get_info(socket_t *s, void *buf, uint32_t buflen)
{
    tcp_info_t ti;
    memset(&ti, 0, sizeof(ti));
    uint64_t tl = tcp_lock(s);
    uint32_t mss = tcp_seg_size(s);
    /* TIME_WAIT is the kernel's: the program's socket is closed by then (Linux) */
    ti.state        = tcp_state_abi(s->tcp_state == TCP_TIME_WAIT ? TCP_CLOSED : s->tcp_state);
    ti.ca_state     = s->in_recovery ? 3 : 0;   /* TCP_CA_Recovery / TCP_CA_Open */
    ti.retransmits  = ti.backoff = (uint8_t)s->retx_count;
    ti.probes       = s->probes;
    ti.options      = (uint8_t)((s->ts_ok ? 1 : 0) | (s->sack_ok ? 2 : 0) |
                                (s->rcv_wscale ? 4 : 0));
    ti.wscale       = (uint8_t)((s->snd_wscale & 0xf) | ((s->rcv_wscale & 0xf) << 4));
    ti.rto          = ticks_us(s->rto ? s->rto : TCP_RTO_INIT);
    ti.snd_mss      = mss;
    ti.advmss       = s->domain == AF_INET6 ? TCP_MSS6 : TCP_MSS;
    ti.rcv_mss      = ti.advmss;
    ti.unacked      = (s->snd_nxt - s->snd_una + mss - 1) / mss;
    ti.pmtu         = s->dev ? netdev_mtu(s->dev) : 0;
    ti.rcv_ssthresh = ti.rcv_space = TCP_RCV_WND;
    ti.rtt          = ticks_us(s->srtt);
    ti.rttvar       = ticks_us(s->rttvar);
    ti.snd_ssthresh = s->ssthresh / mss;
    ti.snd_cwnd     = s->cwnd / mss;
    ti.reordering   = 3;                        /* duplicate ACKs that mean a loss */
    ti.total_retrans = s->total_retrans;
    if (s->tcp_state == TCP_LISTEN) {           /* who waits to be accepted, and how many may */
        ti.unacked = __atomic_load_n(&s->acceptq_len, __ATOMIC_RELAXED);
        ti.sacked  = (uint32_t)s->backlog;
    }
    tcp_unlock(s, tl);

    uint32_t n = buflen < sizeof(ti) ? buflen : sizeof(ti);
    if (n) memcpy(buf, &ti, n);
    return n;
}

int tcp_connect(socket_t *s)
{
    s->dev = (s->domain == AF_INET6) ? net_route_dev6(s->net_ns, &s->remote_ip6, s->bound_dev)
                                     : sock_route4(s, s->remote_ip);
    uint32_t isn = tcp_isn();   /* before the lock: the generator takes its own */
    int picked = !s->local_port;   /* else it is bound: that port or none */
    socket_t *old = NULL;
    uint64_t tl;
    for (int left = picked ? EPHEMERAL_PORTS : 1; ; left--) {
        if (!left) return -EADDRNOTAVAIL;
        tl = tcp_lock(s);
        int got = tcp_claim_port(s, picked ? alloc_port() : s->local_port, picked, &old);
        if (got > 0) break;
        tcp_unlock(s, tl);
        if (got < 0) left++;
    }
    if (old) isn = old->snd_nxt + 65537;   /* above all that it sent (RFC 6191) */
    if (!s->addr_locked) {
        if (s->domain == AF_INET6) s->local_ip6 = ipv6_src_for(s->dev, &s->remote_ip6);
        else                       s->local_ip  = s->dev->ip;
    }
    s->snd_una   = isn;
    s->snd_nxt   = s->snd_una + 1;   /* SYN consumes one seq — advance now so a
                                      * SYN-ACK racing in (fast net thread) matches */
    s->rcv_nxt   = 0;
    s->snd_wnd   = 1024;
    s->rtx_next  = s->snd_una;
    s->total_retrans = 0;
    s->sack_ok = s->ts_ok = 0;       /* what an earlier peer spoke this one may not */
    s->snd_wscale = s->rcv_wscale = 0;
    s->srtt = s->rttvar = s->rto = 0;
    s->in_recovery = 0;
    s->rcv_end   = 0;
    s->fin_early = 0;
    s->old_ack_next = 0;
    s->so_error  = 0;                /* of an earlier attempt; this one's may be here before the SYN's sender is back */
    s->connect_inprog = 1;
    tcp_unlock(s, tl);
    if (old) { sock_free(old); sock_put(old); }

    /* ARP retry loop: ip_tx returns -1 on ARP miss; poll until resolved. Must
     * run WITHOUT s's lock — net_poll re-enters tcp_rx which takes it. */
    int rc = -1;
    for (int i = 0; i < 64 && rc == -1; i++) {
        rc = tcp_tx_seg(s, TCP_SYN, s->snd_una, 0, NULL, 0);
        if (rc == -1) net_poll();
    }
    tl = tcp_lock(s);
    if (s->tcp_state == TCP_SYN_SENT &&   /* still connecting — SYN-ACK may have raced in */
        seg_enqueue(s, TCP_SYN, s->snd_una, NULL, 0, NULL) != 0) {
        tcp_closed(s, 0);
        s->connect_inprog = 0;
        tcp_unlock(s, tl);
        return -ENOMEM;
    }
    tcp_unlock(s, tl);
    return 0;
}

static int tcp_send_locked(socket_t *s, const void *data, uint16_t len, uint64_t tl);

int tcp_send(socket_t *s, const void *data, uint16_t len)
{
    uint64_t tl = tcp_lock(s);
    return tcp_send_locked(s, data, len, tl);
}

/* TCP MSG_MORE, as Linux: a small send with it is held, and goes out with the
 * next send without it, as one segment, or after 200 ms (tcp_tick), or before
 * the FIN. Ranix sent each piece at once (LTP send02: the peer read 16 bytes of
 * a 16+1 write). Held while it fits TCP_HOLD_MAX and the MSS; *spare is a
 * TCP_HOLD_MAX buffer the caller allocated, taken (set NULL) when used. 1: held. */
int tcp_hold_put(socket_t *s, const void *k, uint32_t n, uint8_t **spare)
{
    uint64_t tl = tcp_lock(s);
    int ok = (s->tcp_state == TCP_ESTABLISHED || s->tcp_state == TCP_CLOSE_WAIT) && !s->tcp_hold_out &&
             s->tcp_hold_len + n <= TCP_HOLD_MAX && s->tcp_hold_len + n < s->snd_mss;
    if (ok && !s->tcp_hold) { s->tcp_hold = *spare; *spare = NULL; }
    if (ok && s->tcp_hold) {
        memcpy(s->tcp_hold + s->tcp_hold_len, k, n);
        s->tcp_hold_len += n;
        if (!s->tcp_hold_deadline) s->tcp_hold_deadline = kernel_ticks + TIMER_HZ / 5;
    }
    tcp_unlock(s, tl);
    return ok && s->tcp_hold;
}

/* the held bytes, moved to dst (TCP_HOLD_MAX); their count. Not 0: the caller owes
 * tcp_hold_done. */
uint32_t tcp_hold_take(socket_t *s, uint8_t *dst)
{
    uint64_t tl = tcp_lock(s);
    uint32_t n = s->tcp_hold_len;
    if (n) { memcpy(dst, s->tcp_hold, n); s->tcp_hold_out = 1; }
    s->tcp_hold_len = 0;
    s->tcp_hold_deadline = 0;
    tcp_unlock(s, tl);
    return n;
}

/* the last n of the bytes taken did not go out (the window is shut, a signal came):
 * an earlier send said they would, so they are held again, and go as the window opens */
void tcp_hold_done(socket_t *s, const uint8_t *left, uint32_t n)
{
    uint64_t tl = tcp_lock(s);
    if (n && s->tcp_hold && s->tcp_hold_out) {   /* else the connection is over */
        memcpy(s->tcp_hold, left, n);
        s->tcp_hold_len = n;
        s->tcp_hold_deadline = kernel_ticks + 1;
    }
    s->tcp_hold_out = 0;
    tcp_unlock(s, tl);
}

/* under its lock: send what is held, as far as the window lets */
static void tcp_hold_flush_locked(socket_t *s, int end);

/* How much of len may leave now as one packet of at most `most` bytes, or why not.
 * Its lock is held. */
static int tcp_send_fit(socket_t *s, uint32_t len, uint32_t most)
{
    if (s->tcp_state != TCP_ESTABLISHED && s->tcp_state != TCP_CLOSE_WAIT) {
        int rc = -32;                   /* EPIPE: ours is shut, or it is over */
        if (s->tcp_state == TCP_SYN_SENT) rc = -11;
        else if (s->tcp_state == TCP_CLOSED) {
            if (s->so_error) { rc = -s->so_error; s->so_error = 0; }
            /* never connected: EPIPE too, as Linux sk_stream_wait_connect (LTP
             * sendto01, sendmsg01 wanted it, Ranix said ENOTCONN) */
        }
        return rc;
    }

    /* effective window = min(congestion, peer-advertised); send while it has room */
    uint32_t in_flight = s->snd_nxt - s->snd_una;
    uint32_t room = tcp_room(s);
    if (!room) {
        /* nothing out means no ACK and no RTO will ever reopen a closed window */
        if (!in_flight && !s->persist_deadline)
            s->persist_deadline = kernel_ticks + (s->rto ? s->rto : TCP_RTO_INIT);
        s->poll_out_blocked = 1;
        return -EAGAIN;
    }

    uint32_t n = len > most ? most : len;
    if (n > room) n = room;
    if (n < len && n > s->snd_mss) n -= n % s->snd_mss;       /* whole segments while more follows */
    if (n < len && n < s->snd_mss && in_flight) {   /* no tiny tails: an ACK is due */
        s->poll_out_blocked = 1;
        return -EAGAIN;
    }
    return (int)n;
}

static int tcp_send_locked(socket_t *s, const void *data, uint16_t len, uint64_t tl)
{
    int n = tcp_send_fit(s, len, s->snd_mss);
    if (n >= 0 && seg_enqueue(s, TCP_ACK | TCP_PSH, s->snd_nxt, data, (uint16_t)n, NULL) != 0) n = -ENOMEM;
    if (n >= 0) {
        /* queued now: a frame the device refused is a loss like any other */
        tcp_tx_seg(s, TCP_ACK | TCP_PSH, s->snd_nxt, s->rcv_nxt, data, (uint16_t)n);
        s->snd_nxt += (uint32_t)n;
    }
    tcp_unlock(s, tl);
    return n;
}

/* The most one packet of s may carry when it need not be cut into segments, 0 when it
 * must. It goes to this machine itself, and nobody on the way sees single packets: a
 * packet socket, a filter's rule and netdrop= each get every segment by itself. So
 * does an MTU that would have cut the segments again. */
static uint32_t tcp_burst_most(const socket_t *s)
{
    netdev_t *d = s->dev;
    if (!d || !s->snd_mss || packet_socks || nf_active || net_drop_n) return 0;
    if (s->domain == AF_INET6) {
        if (!ipv6_to_self(d, &s->remote_ip6)) return 0;
    } else {
        if (s->remote_ip != d->ip && (s->remote_ip >> 24) != 127) return 0;
        if (s->snd_mss + TCP_OPT_TS + sizeof(tcp_hdr_t) + sizeof(ip_hdr_t) > netdev_mtu(d)) return 0;
    }
    return TCP_BURST_MAX / s->snd_mss * s->snd_mss;
}

uint32_t tcp_burst_fit(const socket_t *s, size_t len)
{
    if (len <= s->snd_mss) return 0;
    uint32_t most = tcp_burst_most(s);
    if (!most) return 0;
    uint32_t in_flight = s->snd_nxt - s->snd_una;
    uint32_t wnd = s->cwnd < s->snd_wnd ? s->cwnd : s->snd_wnd;
    uint32_t room = wnd > in_flight ? (wnd - in_flight) / s->snd_mss * s->snd_mss : 0;
    if (room < s->snd_mss) room = s->snd_mss;
    if (most > room) most = room;
    return len < most ? (uint32_t)len : most;
}

/* x's len bytes: what leaves is not copied again, not for the unacknowledged queue
 * and not for the reader. */
int tcp_send_burst(socket_t *s, skb_ext_t *x, uint32_t len)
{
    const uint8_t *data = x->buf + SKB_HEADROOM;
    uint64_t tl = tcp_lock(s);
    uint32_t most = tcp_burst_most(s);
    if (!most || len <= s->snd_mss) return tcp_send_locked(s, data, (uint16_t)len, tl);   /* somebody looks since */
    int n = tcp_send_fit(s, len, most);
    skb_t *skb = n > 0 ? skb_alloc_ext(x, (uint32_t)n) : NULL;
    if (n > 0 && (!skb || seg_enqueue(s, TCP_ACK | TCP_PSH, s->snd_nxt, data, (uint16_t)n, x) != 0)) {
        if (skb) skb_free(skb);
        n = -ENOMEM;
    }
    if (n > 0) {
        skb->burst_n = (uint16_t)(((uint32_t)n + s->snd_mss - 1) / s->snd_mss);
        tcp_tx_skb(s, TCP_ACK | TCP_PSH, s->snd_nxt, s->rcv_nxt, skb);
        s->snd_nxt += (uint32_t)n;
    }
    tcp_unlock(s, tl);
    return n;
}

/* end: the FIN comes next, so all of it is queued even past the window; what the peer
 * has no room for yet is sent again like a lost segment */
static void tcp_hold_flush_locked(socket_t *s, int end)
{
    if (!s->tcp_hold_len) { s->tcp_hold_deadline = 0; return; }
    if (s->tcp_state != TCP_ESTABLISHED && s->tcp_state != TCP_CLOSE_WAIT) {
        s->tcp_hold_len = 0; s->tcp_hold_deadline = 0;
        return;
    }
    uint32_t room = tcp_room(s);
    uint32_t n = s->tcp_hold_len;
    if (!end) {
        if (!room) { s->tcp_hold_deadline = kernel_ticks + 1; return; }   /* the window, later */
        if (n > room) n = room;
    }
    if (seg_enqueue(s, TCP_ACK | TCP_PSH, s->snd_nxt, s->tcp_hold, (uint16_t)n, NULL) != 0) {
        s->tcp_hold_deadline = kernel_ticks + 1;
        return;
    }
    tcp_tx_seg(s, TCP_ACK | TCP_PSH, s->snd_nxt, s->rcv_nxt, s->tcp_hold, (uint16_t)n);
    s->snd_nxt += n;
    memmove(s->tcp_hold, s->tcp_hold + n, s->tcp_hold_len - n);
    s->tcp_hold_len -= n;
    s->tcp_hold_deadline = s->tcp_hold_len ? kernel_ticks + 1 : 0;
}

void tcp_hold_flush(socket_t *s)
{
    uint64_t tl = tcp_lock(s);
    tcp_hold_flush_locked(s, 0);
    tcp_unlock(s, tl);
}

static void tcp_send_fin(socket_t *s, int next_state)
{
    tcp_hold_flush_locked(s, 1);   /* MSG_MORE bytes go before the end */
    if (seg_enqueue(s, TCP_FIN | TCP_ACK, s->snd_nxt, NULL, 0, NULL) != 0) {
        tcp_tx_seg(s, TCP_RST | TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);
        tcp_closed(s, 12);
        return;
    }
    tcp_tx_seg(s, TCP_FIN | TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);
    s->snd_nxt++;
    s->tcp_state = next_state;
}

static void tcp_end_locked(socket_t *s)
{
    if (s->tcp_state == TCP_ESTABLISHED)       tcp_send_fin(s, TCP_FIN_WAIT1);
    else if (s->tcp_state == TCP_CLOSE_WAIT)   tcp_send_fin(s, TCP_LAST_ACK);
    else if (s->tcp_state == TCP_SYN_SENT)     tcp_closed(s, 0);
}

void tcp_shutdown(socket_t *s)
{
    uint64_t tl = tcp_lock(s);
    tcp_end_locked(s);
    tcp_unlock(s, tl);
}

/* The connection is over here and now; a peer that still counts on it gets a RST.
 * One that has sent its own end and only waits for ours to arrive gets it if data of
 * its was lost. */
static void tcp_abort(socket_t *s, int lost)
{
    int st = s->tcp_state;
    if (st == TCP_ESTABLISHED || st == TCP_CLOSE_WAIT || st == TCP_FIN_WAIT1 || st == TCP_FIN_WAIT2 ||
        st == TCP_SYN_RECV || (lost && (st == TCP_CLOSING || st == TCP_LAST_ACK)))
        tcp_tx_seg(s, TCP_RST | TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);
    if (st != TCP_CLOSED) tcp_closed(s, 0);
}

/* The last file reference is gone. Data the program left unread is lost, and the
 * peer must hear that (RFC 2525, 2.17): a reset, not the end of the stream.
 * SO_LINGER without a time asks for one too. Returns 1 if the connection is over and
 * the caller frees the socket; otherwise tcp_tick owns it from here, so unacked data
 * and the FIN keep being retransmitted. */
int tcp_release(socket_t *s)
{
    uint64_t tl = tcp_lock(s);
    int now = s->so_linger_on && !s->so_linger_secs;
    if ((s->rcv_buffered || now) && s->tcp_state != TCP_TIME_WAIT) tcp_abort(s, s->rcv_buffered != 0);
    else tcp_end_locked(s);
    if (s->tcp_state == TCP_CLOSED) { tcp_unlock(s, tl); return 1; }
    s->orphan = 1;
    if (s->tcp_state == TCP_FIN_WAIT2 && !s->linger_deadline)
        s->linger_deadline = kernel_ticks + TCP_FIN_LINGER;
    sock_hold(s);   /* the connection may end, and TCP let go of it, from the unlock on */
    tcp_unlock(s, tl);

    uint64_t f = spin_lock_irq(&s->recv_lock);
    skb_t *skb = s->recv_head;
    s->recv_head = s->recv_tail = NULL;
    s->rcv_buffered = 0;
    spin_unlock_irq(&s->recv_lock, f);
    while (skb) { skb_t *n = skb->next; skb_free(skb); skb = n; }
    sock_put(s);
    return 0;
}

/* connect(AF_UNSPEC) on TCP, as Linux's tcp_disconnect: a connection goes
 * with a RST, a listener's queue with RSTs, what was queued to read is dropped,
 * and the socket is closed and unconnected again; its port stays only if bind
 * asked for it (SOCK_BINDPORT_LOCK). It may then bind, listen or connect anew
 * (LTP connect02: IPV6_ADDRFORM, disconnect, bind, listen). */
int tcp_disconnect(socket_t *s)
{
    if (s->tcp_state == TCP_LISTEN) {
        uint64_t tl = tcp_lock(s);
        s->tcp_state = TCP_CLOSED;
        tcp_unlock(s, tl);
        tcp_listener_abort(s);
    } else {
        uint64_t tl = tcp_lock(s);
        tcp_abort(s, 0);
        tcp_unlock(s, tl);
    }
    uint64_t f = spin_lock_irq(&s->recv_lock);
    skb_t *skb = s->recv_head;
    s->recv_head = s->recv_tail = NULL;
    s->rcv_buffered = 0;
    spin_unlock_irq(&s->recv_lock, f);
    while (skb) { skb_t *n = skb->next; skb_free(skb); skb = n; }
    s->remote_ip = 0;
    memset(&s->remote_ip6, 0, sizeof(s->remote_ip6));
    s->remote_port = 0;
    s->rcv_end = 0;
    s->fin_early = 0;
    s->so_error = 0;
    s->connect_inprog = 0;
    if (!s->addr_locked) {
        s->local_ip = 0;
        memset(&s->local_ip6, 0, sizeof(s->local_ip6));
    }
    if (!s->port_locked) s->local_port = 0;
    else sock_register(s);   /* bound again and no more: found by that port alone */
    return 0;
}

int tcp_listen(socket_t *s, int backlog)
{
    if (!s->local_port) return -EINVAL;
    uint64_t tl = tcp_lock(s);
    s->backlog   = sock_backlog_of(backlog);   /* a second listen() changes it, as Linux */
    s->tcp_state = TCP_LISTEN;
    tcp_unlock(s, tl);
    sock_register(s);
    return 0;
}

/* ── retransmit tick (called from sched_tick) ────────────── */

/* A zero window with nothing outstanding: nudge the peer with an old sequence
 * number, which it must answer with its current window. */
static void tcp_persist(socket_t *s)
{
    if (s->snd_wnd || s->unacked_head) { s->persist_deadline = 0; return; }
    if (++s->probes > TCP_RETX_GIVEUP) {
        tcp_tx_seg(s, TCP_RST | TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);
        tcp_closed(s, 110);   /* ETIMEDOUT */
        return;
    }
    tcp_tx_seg(s, TCP_ACK, s->snd_nxt - 1, s->rcv_nxt, NULL, 0);
    uint32_t t = (s->rto ? s->rto : TCP_RTO_INIT) << s->persist_n;
    if (t >= TCP_RTO_MAX) t = TCP_RTO_MAX;
    else s->persist_n++;
    s->persist_deadline = kernel_ticks + t;
}

static int tcp_timer_due(const socket_t *s, uint64_t now)
{
    return (s->orphan && s->tcp_state == TCP_CLOSED) ||
           (s->retx_deadline && now >= s->retx_deadline) ||
           (s->persist_deadline && now >= s->persist_deadline) ||
           (s->linger_deadline && now >= s->linger_deadline) ||
           (s->delack_deadline && now >= s->delack_deadline) ||
           (s->rack_deadline && now >= s->rack_deadline) ||
           (s->tail_deadline && now >= s->tail_deadline) ||
           (s->tcp_hold_deadline && now >= s->tcp_hold_deadline);
}

/* s's timers that are due. The caller holds s; that reference goes here. */
static void tcp_timers(socket_t *s)
{
    uint64_t tl = tcp_lock(s);   /* serialise vs RX + syscalls */
    if (s->orphan && s->tcp_state == TCP_CLOSED) {
        s->orphan = 0;
        tcp_unlock(s, tl);
        sock_free(s);
        sock_put(s);
        return;
    }
    if (s->tcp_hold_deadline && kernel_ticks >= s->tcp_hold_deadline)
        tcp_hold_flush_locked(s, 0);   /* MSG_MORE held 200 ms: out it goes */
    if (s->linger_deadline && kernel_ticks >= s->linger_deadline)
        tcp_closed(s, 0);
    if (s->persist_deadline && kernel_ticks >= s->persist_deadline)
        tcp_persist(s);
    if (s->delack_deadline && kernel_ticks >= s->delack_deadline && s->tcp_state != TCP_CLOSED)
        tcp_tx_seg(s, TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);
    if (s->rack_deadline && kernel_ticks >= s->rack_deadline) rack_recover(s);
    if (s->tail_deadline && kernel_ticks >= s->tail_deadline) tcp_tail_probe(s);
    if (!s->retx_deadline || kernel_ticks < s->retx_deadline) {
        tcp_unlock(s, tl);
        sock_put(s);
        return;
    }
    tcp_seg_t *g = s->unacked_head;
    if (!g) { s->retx_deadline = 0; tcp_unlock(s, tl); sock_put(s); return; }

    s->retx_count++;
    if (s->retx_count > TCP_RETX_GIVEUP) {
        /* the peer may still be there, waiting: say that this is the end */
        if (s->tcp_state != TCP_SYN_SENT)
            tcp_tx_seg(s, TCP_RST | TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);
        tcp_closed(s, 110);   /* ETIMEDOUT */
        tcp_unlock(s, tl);
        sock_put(s);
        return;
    }

    /* timeout: drop ssthresh per the active algorithm, collapse cwnd to slow
     * start, abandon any fast recovery, retransmit the oldest non-SACKed
     * segment, and back off the timer (RFC 6298 §5.5). */
    if (s->retx_count == 1) tcp_cc_on_loss(s);
    s->cwnd        = TCP_MSS;
    s->dup_acks    = 0;
    s->in_recovery = 2;
    s->recover     = s->snd_nxt;
    s->cubic_epoch = 0;
    s->rtx_next    = g->seq;
    if (s->sack_ok) rack_all_lost(s);
    tcp_retransmit_one(s);
    s->rto = (s->rto ? s->rto : TCP_RTO_INIT) * 2;
    if (s->rto > TCP_RTO_MAX) s->rto = TCP_RTO_MAX;
    s->retx_deadline = kernel_ticks + s->rto;
    tcp_unlock(s, tl);
    sock_put(s);
}

#define TICK_MATCH_MAX 32
/* The sockets with a timer due are gathered this many at a time under gsock_lock,
 * then served with it dropped. The lock is taken once for each lot, not for each
 * socket: who receives a datagram holds it for as long as it looks through the
 * table, and with thousands of sockets a lock for each made the timer interrupt
 * wait for as many of those, longer than from one tick to the next. */
void tcp_tick(void)
{
    /* walks every socket: 100 times a second is plenty */
    if (!tick_every(TIMER_HZ / 100))
        return;
    socket_t *m[TICK_MATCH_MAX];
    for (int next = 0, n = TICK_MATCH_MAX; n == TICK_MATCH_MAX; ) {
        n = 0;
        uint64_t f = spin_lock_irq(&gsock_lock);
        for (; next < gsock_cap && n < TICK_MATCH_MAX; next++) {
            socket_t *s = gsock[next];
            if (!s || s->type != SOCK_STREAM || !tcp_timer_due(s, kernel_ticks)) continue;
            sock_hold(s);
            m[n++] = s;
        }
        spin_unlock_irq(&gsock_lock, f);
        for (int i = 0; i < n; i++) tcp_timers(m[i]);
    }
}
