/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/ino.h>
#include <kernel/net/socket.h>
#include <kernel/net/genetlink.h>
#include <kernel/net/net.h>
#include <kernel/net/icmpv6.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/kprintf.h>
#include <kernel/proc.h>
#include <kernel/cgroup.h>
#include <kernel/net/tcp.h>
#include <kernel/errno.h>
#include <kernel/vfs.h>
#include <kernel/time.h>

/* ── global socket table (dynamic) ──────────────────────── */

#define GSOCK_INIT_CAP CONFIG_GSOCK_INIT_CAP

socket_t **gsock;
int        gsock_cap;
int        gsock_cnt;
spinlock_t gsock_lock = SPINLOCK_INIT;

int gsock_count(void) { return gsock_cnt; }

void sock_forget_dev(netdev_t *dev, net_namespace_t *ns, int ifindex)
{
    enum { BATCH = 16 };
    socket_t *told[BATCH];
    for (int next = 0, n = BATCH; n == BATCH; ) {
        n = 0;
        uint64_t f = spin_lock_irq(&gsock_lock);
        for (; next < gsock_cap && n < BATCH; next++) {
            socket_t *s = gsock[next];
            if (!s || s->net_ns != ns) continue;
            if (s->dev == dev) s->dev = &ns->lo;
            if (s->bound_dev == dev) s->bound_dev = &net_no_dev;
            if (s->domain != AF_PACKET || s->pk_ifindex != ifindex) continue;
            s->pk_ifindex = -1;
            s->so_error = ENETDOWN;
            sock_hold(s);
            told[n++] = s;
        }
        spin_unlock_irq(&gsock_lock, f);
        for (int i = 0; i < n; i++) {
            wq_wake(&told[i]->recv_wait);
            sock_notify(told[i]);
            sock_put(told[i]);
        }
    }
}

static void gsock_ensure(void)
{
    if (gsock_cnt < gsock_cap) return;
    int nc = gsock_cap ? gsock_cap * 2 : GSOCK_INIT_CAP;
    socket_t **nb = kmalloc((size_t)nc * sizeof(socket_t *));
    if (!nb) return;
    memset(nb, 0, (size_t)nc * sizeof(socket_t *));
    if (gsock) { memcpy(nb, gsock, (size_t)gsock_cap * sizeof(socket_t *)); kfree(gsock); }
    gsock = nb; gsock_cap = nc;
}

/* TCP asks for a segment's socket by its ports. A scan of gsock[] for each one
 * made every packet pay for every connection closed in the last seconds. */
#define CONN_BUCKETS 4096
static socket_t *conn_hash[CONN_BUCKETS];
/* A chain changes under gsock_lock and its own lock, so either will do to read it: a
 * segment takes the second, and CPUs with other connections do not meet there. */
#define CONN_LOCKS 64
static struct { spinlock_t l; } __attribute__((aligned(64))) conn_locks[CONN_LOCKS] = { [0 ... CONN_LOCKS - 1] = { SPINLOCK_INIT } };
/* A datagram asks by its port alone: the sockets bound to it. */
#define DGRAM_BUCKETS 1024
static socket_t *dgram_hash[DGRAM_BUCKETS];
static int gsock_low;   /* no free slot below this one */

static socket_t **conn_bucket(uint16_t local_port, uint16_t remote_port)
{
    uint32_t k = ((uint32_t)local_port << 16 | remote_port) * 2654435761u;   /* 2^32 / golden ratio */
    return &conn_hash[k >> 20];
}

socket_t *sock_conn_chain(uint16_t local_port, uint16_t remote_port)
{
    return *conn_bucket(local_port, remote_port);
}

spinlock_t *sock_conn_lock(uint16_t local_port, uint16_t remote_port)
{
    return &conn_locks[(conn_bucket(local_port, remote_port) - conn_hash) % CONN_LOCKS].l;
}

static void conn_unhash(socket_t *s)
{
    if (!s->conn_at) return;
    uint64_t f = spin_lock_irq(&conn_locks[s->conn_lk].l);
    *s->conn_at = s->conn_next;
    if (s->conn_next) s->conn_next->conn_at = s->conn_at;
    s->conn_next = NULL;
    s->conn_at = NULL;
    spin_unlock_irq(&conn_locks[s->conn_lk].l, f);
}

static void conn_rehash(socket_t *s)
{
    conn_unhash(s);
    if ((s->type != SOCK_STREAM && s->type != SOCK_DGRAM) || !s->local_port) return;
    s->hash_port = s->local_port;
    socket_t **pp = s->type == SOCK_DGRAM ? &dgram_hash[s->local_port % DGRAM_BUCKETS] : conn_bucket(s->local_port, s->tcp_state == TCP_LISTEN ? 0 : s->remote_port);
    s->conn_lk = s->type == SOCK_DGRAM ? 0 : (uint8_t)((pp - conn_hash) % CONN_LOCKS);
    uint64_t f = spin_lock_irq(&conn_locks[s->conn_lk].l);
    while (*pp) pp = &(*pp)->conn_next;
    *pp = s;
    s->conn_at = pp;
    spin_unlock_irq(&conn_locks[s->conn_lk].l, f);
}

/* Into the table, if it is not there yet. connect and listen call it with the
 * ports they settled on, which is when a stream socket can be found by them. */
void sock_register_locked(socket_t *s)   /* gsock_lock */
{
    if (!s->gslot) {
        gsock_ensure();
        while (gsock_low < gsock_cap && gsock[gsock_low]) gsock_low++;
        if (gsock_low < gsock_cap) { gsock[gsock_low] = s; s->gslot = ++gsock_low; gsock_cnt++; }
    }
    if (s->gslot) conn_rehash(s);
}

void sock_register(socket_t *s)
{
    /* each datagram sent comes by here, and nearly always finds this so */
    if (s->type == SOCK_DGRAM && s->gslot && s->conn_at && s->hash_port == s->local_port) return;
    uint64_t f = spin_lock_irq(&gsock_lock);
    sock_register_locked(s);
    spin_unlock_irq(&gsock_lock, f);
}

void sock_unregister(socket_t *s)
{
    uint64_t f = spin_lock_irq(&gsock_lock);
    conn_unhash(s);
    if (s->gslot) {
        gsock[s->gslot - 1] = NULL;
        if (s->gslot - 1 < gsock_low) gsock_low = s->gslot - 1;
        s->gslot = 0;
        gsock_cnt--;
    }
    spin_unlock_irq(&gsock_lock, f);
}

/* Egress for an IPv4 destination from socket s. SO_BINDTODEVICE fixes the
 * device. Otherwise a socket whose local address belongs to one device leaves
 * through that device when it has a route there: with cable and Wi-Fi on one
 * subnet, a connection made to (or bound to) eth0's address keeps using eth0
 * and eth0's address both ways. Without such a route the main table decides. */
netdev_t *sock_route4(socket_t *s, uint32_t dst)
{
    if (s->bound_dev) return net_route_dev(s->net_ns, dst, s->bound_dev);
    netdev_t *own = (s->local_ip && (s->local_ip >> 24) != 127) ? net_dev_by_ip_in(s->net_ns, s->local_ip) : NULL;
    if (own) {
        netdev_t *d = net_route_dev(s->net_ns, dst, own);
        if (!netdev_is_loopback(d)) return d;
    }
    return net_route_dev(s->net_ns, dst, NULL);
}

socket_t *sock_alloc(int domain, int type, int proto)
{
    socket_t *s = kmalloc(sizeof(*s));
    if (!s) return NULL;
    memset(s, 0, sizeof(*s));
    wait_queue_init(&s->accept_wq);
    wait_queue_init(&s->conn_wait);
    poll_src_init(&s->src);
    wait_queue_init(&s->recv_wait);
    s->refcount = 1;
    s->domain = domain;
    s->type   = type;
    s->proto  = proto;
    s->tcp_state = TCP_CLOSED;
    s->recv_lock = (spinlock_t)SPINLOCK_INIT;
    s->tcp_lk = (spinlock_t)SPINLOCK_INIT;
    s->udp_cork_lock = (mutex_t)MUTEX_INIT;
    s->net_ns    = net_ns_get(current_net_ns());   /* the fd may outlive every process in it */
    s->so_rcvbuf = SOCK_RCVBUF_DEFAULT;
    s->so_sndbuf = 65536;
    return s;
}

void sock_hold(socket_t *s)
{
    if (s) atomic_fetch_add32((volatile uint32_t *)&s->refcount, 1);
}

/* Drop a reference. The registry lookups (sock_*_deliver, tcp_sock_find*) bump
 * the count under gsock_lock before releasing it, so a concurrent close cannot
 * free the socket out from under an in-flight RX/tick path: the teardown only
 * unregisters it (removing it from future lookups) and drops the "alive"
 * reference; the last holder does the actual free. */
void sock_put(socket_t *s)
{
    if (!s) return;
    if (atomic_sub_fetch32((volatile uint32_t *)&s->refcount, 1) != 0) return;
    skb_t *skb = s->recv_head;
    while (skb) { skb_t *n = skb->next; skb_free(skb); skb = n; }
    if (s->type == SOCK_STREAM) { tcp_sock_free(s); }
    if (s->domain == AF_PACKET) {
        packet_ring_free(s);
        __atomic_fetch_sub(&packet_socks, 1, __ATOMIC_RELAXED);
    }
    groups_put(s->pc.groups);
    groups_put(s->own.groups);
    kfree(s->filter);   /* packet and netlink sockets take one */
    kfree(s->mc6);
    kfree(s->udp_cork);
    kfree(s->tcp_hold);
    net_ns_put(s->net_ns);
    cgroup_file_release(s->cg, sizeof(*s));
    kfree(s);
}

void sock_free(socket_t *s)
{
    if (!s) return;
    sock_unregister(s);
    if (s->domain == AF_NETLINK && s->proto == 16 /* NETLINK_GENERIC */ && s->nl_pid) genl_port_gone(s);
    sock_put(s);   /* drop the alive reference; frees once no lookup holds it */
}

/* The listen queue. listen(fd, n) keeps n, capped at net.core.somaxconn (a
 * negative n too, as Linux reads it unsigned), and the queue takes n + 1
 * connections (Linux sk_acceptq_is_full: len > max). Every connection a
 * listener has not accepted is a socket in the kernel; before this model the
 * queue had no end and each connect() to a listener nobody served cost one. */
int net_somaxconn = 4096;   /* Linux's default since 5.4 */

int sock_backlog_of(int backlog)
{
    return (unsigned)backlog > (unsigned)net_somaxconn ? net_somaxconn : backlog;
}

int sock_acceptq_full(const socket_t *ls)
{
    return __atomic_load_n(&ls->acceptq_len, __ATOMIC_RELAXED) > (uint32_t)ls->backlog;
}

void sock_acceptq_add_locked(socket_t *ls, socket_t *c)
{
    c->accept_head = NULL;   /* the field is the list link */
    if (!ls->accept_head) ls->accept_head = c;
    else                  ls->accept_tail->accept_head = c;
    ls->accept_tail = c;
    __atomic_store_n(&ls->acceptq_len, ls->acceptq_len + 1, __ATOMIC_RELAXED);
}

socket_t *sock_acceptq_take_locked(socket_t *ls)
{
    socket_t *c = ls->accept_head;
    if (!c) return NULL;
    ls->accept_head = c->accept_head;
    if (!ls->accept_head) ls->accept_tail = NULL;
    c->accept_head = NULL;
    __atomic_store_n(&ls->acceptq_len, ls->acceptq_len - 1, __ATOMIC_RELAXED);
    return c;
}

void sock_acceptq_untake(socket_t *ls, socket_t *c)
{
    uint64_t f = spin_lock_irq(&ls->recv_lock);
    c->accept_head = ls->accept_head;
    ls->accept_head = c;
    if (!ls->accept_tail) ls->accept_tail = c;
    __atomic_store_n(&ls->acceptq_len, ls->acceptq_len + 1, __ATOMIC_RELAXED);
    spin_unlock_irq(&ls->recv_lock, f);
    wake_up(&ls->accept_wq);   /* another accept() may have found the queue empty meanwhile */
    sock_ready(ls, POLLIN_SET);
}

socket_t *sock_acceptq_detach_locked(socket_t *ls)
{
    socket_t *q = ls->accept_head;
    ls->accept_head = ls->accept_tail = NULL;
    __atomic_store_n(&ls->acceptq_len, 0, __ATOMIC_RELAXED);
    return q;
}

int sock_own(socket_t *s)
{
    return cgroup_charge_file(&s->cg, 0, sizeof(*s)) ? -12 : 0;
}

/* A stream's receive window goes through whatever the budget says, or a session
 * at its limit could not so much as report that: the overshoot stops at one window
 * per socket, and past it the budget refuses. Datagrams have no such need. */
static int sock_stream_room(const socket_t *s)
{
    return s->type == SOCK_STREAM && s->rcv_buffered < s->so_rcvbuf;
}

/* From receive paths with no meaningful current task. */
int sock_charge_skb(socket_t *s, skb_t *skb)
{
    if (!s->cg) return 0;
    if (cgroup_charge_to(s->cg, SKB_TRUESIZE(skb), sock_stream_room(s)) != 0) return -1;
    skb->cg = s->cg;
    return 0;
}

/* skb to the end of s's queue (recv_lock held); returns the reader to wake once
 * the lock is dropped, or NULL */
static void recvq_add_locked(socket_t *s, skb_t *skb)
{
    skb->next = NULL;
    if (s->recv_tail) s->recv_tail->next = skb;
    else              s->recv_head = skb;
    s->recv_tail = skb;
}

void sock_queue_skb(socket_t *s, skb_t *skb)
{
    uint64_t f = spin_lock_irq(&s->recv_lock);
    s->rcv_buffered += skb->len;
    recvq_add_locked(s, skb);
    spin_unlock_irq(&s->recv_lock, f);
    wq_wake(&s->recv_wait);
    sock_ready(s, POLLIN_SET);
}

/* A datagram socket (UDP, ping, raw ICMP) queues only what fits in its
 * receive buffer, each skb counted at its full size, as Linux's
 * __udp_enqueue_schedule_skb: while what is queued is over so_rcvbuf a new
 * datagram is dropped. Frees skb and returns -1 when it is dropped. */
static int sock_queue_dgram(socket_t *s, skb_t *skb)
{
    uint64_t f = spin_lock_irq(&s->recv_lock);
    if (s->dgram_held > (long)s->so_rcvbuf) {
        spin_unlock_irq(&s->recv_lock, f);
        skb_free(skb);
        return -1;
    }
    s->dgram_held += SKB_TRUESIZE(skb);
    recvq_add_locked(s, skb);
    spin_unlock_irq(&s->recv_lock, f);
    wq_wake(&s->recv_wait);
    sock_ready(s, POLLIN_SET);
    return 0;
}

/* ── AF_UNIX connections ─────────────────────────────────── */

/* s, connecting, and fresh, which nobody else has yet, become each other's
 * peer. -EISCONN when s has one: it was connected before, or another thread's
 * connect() on it was first. */
int unix_link(socket_t *s, socket_t *fresh)
{
    uint64_t f = spin_lock_irq(&s->recv_lock);
    int taken = s->unix_peer != NULL;
    if (!taken) {
        sock_hold(s);
        sock_hold(fresh);
        fresh->unix_peer = s;
        __atomic_store_n(&s->unix_peer, fresh, __ATOMIC_RELEASE);
    }
    spin_unlock_irq(&s->recv_lock, f);
    return taken ? -EISCONN : 0;
}

void unix_wake_reader(socket_t *s)
{
    uint64_t f = spin_lock_irq(&s->recv_lock);
    spin_unlock_irq(&s->recv_lock, f);
    wq_wake(&s->recv_wait);
}

/* The last of s as an open socket: its file is gone, or it never got one. From
 * here nothing is queued on it; what it had not read goes now, not when its
 * peer lets the socket go (files passed to it close). The peer's reads end and
 * its blocked or polling reader and sender look again. */
void unix_close(socket_t *s)
{
    uint64_t f = spin_lock_irq(&s->recv_lock);
    __atomic_store_n(&s->unix_closed, 1, __ATOMIC_RELEASE);
    skb_t *q = s->recv_head;
    s->recv_head = s->recv_tail = NULL;
    s->rcv_buffered = 0;
    spin_unlock_irq(&s->recv_lock, f);
    while (q) { skb_t *n = q->next; skb_free(q); q = n; }
    poll_src_gone(&s->src);   /* who waits to send to it by name finds it closed */
    socket_t *peer = s->unix_peer;
    if (peer) {
        unix_wake_reader(peer);
        sock_notify(peer);
        s->unix_peer = NULL;
        sock_put(peer);
    }
    sock_free(s);
}

/* ── AF_UNIX send ────────────────────────────────────────── */

/* who sent it: the receiver may ask (SO_PASSCRED). Chromium's zygote learns
 * its children's pids this way and CHECKs that it did. */
static void unix_skb_cred(skb_t *skb)
{
    process_t *p = task_current();
    skb->cred_pid = p ? (int32_t)p->tgid : 0;
    skb->cred_uid = p ? p->uid : 0;
    skb->cred_gid = p ? p->gid : 0;
    skb->cred_since = ino_serial_last();
}

/* The sender pays, not the receiver: a session must not be able to fill a host
 * process's queue for free. -11 when its budget is spent; returns what it took. */
/* A datagram (or seqpacket) receiver holds at most UNIX_DGRAM_QLEN messages,
 * as Linux's net.unix.max_dgram_qlen: past that a sender gets EAGAIN (and a
 * blocking one waits) instead of queueing until memory runs out. */
#define UNIX_DGRAM_QLEN 512

/* A stream's unread bytes are bounded by the sender's send buffer, as on Linux
 * (212992 by default, SO_SNDBUF clamped to 1 MB here). Each skb counts its data
 * and a fixed overhead, so a stream of one-byte writes is bounded too. There was
 * no bound at all: a writer whose reader never read queued until the OOM killer
 * took bystanders, the memory in no process (found by test_fuzz). */
#define UNIX_STREAM_SNDBUF     212992u
#define UNIX_STREAM_SNDBUF_MAX (1u << 20)
#define UNIX_SKB_OVERHEAD      512u

static int unix_peer_full(const socket_t *s, socket_t *peer)
{
    if (peer->type == SOCK_STREAM) {
        uint32_t limit = s->so_sndbuf < UNIX_STREAM_SNDBUF ? UNIX_STREAM_SNDBUF : s->so_sndbuf;
        if (limit > UNIX_STREAM_SNDBUF_MAX) limit = UNIX_STREAM_SNDBUF_MAX;
        uint32_t queued = 0;
        uint64_t f = spin_lock_irq(&peer->recv_lock);
        for (skb_t *q = peer->recv_head; q && queued < limit; q = q->next)
            queued += q->len + UNIX_SKB_OVERHEAD;
        spin_unlock_irq(&peer->recv_lock, f);
        return queued >= limit;
    }
    int n = 0;
    uint64_t f = spin_lock_irq(&peer->recv_lock);
    for (skb_t *q = peer->recv_head; q && n < UNIX_DGRAM_QLEN; q = q->next) n++;
    spin_unlock_irq(&peer->recv_lock, f);
    return n >= UNIX_DGRAM_QLEN;
}

/* 1 when a send on s would not wait for its peer's queue (poll's POLLOUT) */
int unix_can_send(socket_t *s)
{
    socket_t *peer = s->unix_peer;
    return !peer || s->unix_peer_left || !unix_peer_full(s, peer);
}

/* skb to t from s, unless t closed: then it is still the caller's. A stream or
 * seqpacket connection without its other end is a broken pipe. A datagram finds
 * nobody there, and an end whose peer that was sends by name from then on, as
 * Linux's, which lets such a peer go at that send. */
static int unix_queue_skb(socket_t *s, socket_t *t, skb_t *skb)
{
    uint64_t f = spin_lock_irq(&t->recv_lock);
    if (t->unix_closed) {
        spin_unlock_irq(&t->recv_lock, f);
        if (s->type == SOCK_STREAM || s->unix_seqpacket) return -EPIPE;
        if (s->unix_peer == t) s->unix_peer_left = 1;
        return -ECONNREFUSED;
    }
    t->rcv_buffered += skb->len;
    recvq_add_locked(t, skb);
    spin_unlock_irq(&t->recv_lock, f);
    wq_wake(&t->recv_wait);
    sock_ready(t, POLLIN_SET);
    return 0;
}

int unix_send(socket_t *s, const void *data, uint16_t len)
{
    /* never connected: ENOTCONN, no SIGPIPE (Linux unix_stream_sendmsg); a
     * peer that went, or a shutdown, is the broken pipe */
    if (!s->unix_peer) return s->unix_wr_shut ? -EPIPE : -ENOTCONN;
    return unix_send_to(s, s->unix_peer, data, len);
}

/* Queue one message (a stream's piece) on peer: s's peer, or for a datagram
 * sent by name the socket bound to it (held by the caller). */
int unix_send_to(socket_t *s, socket_t *peer, const void *data, uint16_t len)
{
    if (s->unix_wr_shut) return -EPIPE;
    /* a datagram (or seqpacket) is one message, whole: a stream is cut to skbs.
     * An empty datagram is still one, as on Linux (eudev's workers report
     * "done" with a write of 0 bytes); an empty stream write sends nothing. */
    int whole = s->type != SOCK_STREAM;
    if (!len && !whole) return 0;
    if (unix_peer_full(s, peer)) return -EAGAIN;
    skb_t *skb = whole ? skb_alloc_big(len) : skb_alloc();
    if (!skb) return -ENOMEM;
    if (!whole && len > SKB_DATA_MAX) len = SKB_DATA_MAX;
    memcpy(skb->data, data, len);
    skb->len = len;
    unix_skb_cred(skb);
    int nl = whole ? unix_name_len(s) : 0;   /* recvfrom's name */
    memcpy(skb->unix_src, s->unix_path, (size_t)nl);
    skb->unix_src_len = (uint8_t)nl;
    void *cg = cgroup_current();
    if (cgroup_charge_to(cg, SKB_TRUESIZE(skb), sock_stream_room(peer)) != 0) {
        skb_free(skb);
        return -EAGAIN;
    }
    skb->cg = cg;
    int r = unix_queue_skb(s, peer, skb);
    if (r) { skb_free(skb); return r; }
    return (int)len;
}

/* SCM_RIGHTS: deliver data plus in-flight passed files to the peer in one skb.
 * On failure the caller drops the held file references. */
int unix_send_scm(socket_t *s, const void *data, uint16_t len, void **files, int nfiles)
{
    if (!s->unix_peer) return s->unix_wr_shut ? -EPIPE : -ENOTCONN;
    return unix_send_scm_to(s, s->unix_peer, data, len, files, nfiles);
}

/* The same to a named datagram socket the caller holds (sendmsg by name). */
int unix_send_scm_to(socket_t *s, socket_t *peer, const void *data, uint16_t len, void **files, int nfiles)
{
    if (s->unix_wr_shut) return -EPIPE;
    if (unix_peer_full(s, peer)) return -EAGAIN;
    int whole = s->type != SOCK_STREAM;
    skb_t *skb = whole ? skb_alloc_big(len) : skb_alloc();
    if (!skb) return -ENOMEM;
    if (!whole && len > SKB_DATA_MAX) len = SKB_DATA_MAX;
    if (len) memcpy(skb->data, data, len);
    skb->len = len;
    unix_skb_cred(skb);
    if (nfiles > SKB_SCM_MAX) nfiles = SKB_SCM_MAX;
    void *cg = cgroup_current();
    if (cgroup_charge_to(cg, SKB_TRUESIZE(skb), sock_stream_room(peer)) != 0) {
        skb_free(skb);
        return -EAGAIN;
    }
    skb->cg = cg;
    for (int i = 0; i < nfiles; i++) skb->scm_files[i] = files[i];
    skb->scm_nfiles = (uint8_t)nfiles;
    unix_inflight_add(skb->scm_files, nfiles);
    int r = unix_queue_skb(s, peer, skb);
    if (r) {   /* the files stay the caller's */
        unix_inflight_del(skb->scm_files, nfiles);
        skb->scm_nfiles = 0;
        skb_free(skb);
        return r;
    }
    return (int)len;
}

/* ── AF_UNIX garbage collection ──────────────────────────
 * A socket passed into a receive queue that only passed sockets can reach is
 * never read again: a socket sent through itself, or two sent through each
 * other, then closed. Nothing would close them, nor the files waiting with
 * them. This is Linux's unix_gc: every socket in flight whose file has no
 * reference but its passed copies is a candidate. The copies that wait in
 * candidates' own queues are taken off each candidate's count; one with copies
 * left is held from outside, and so is all it carries, transitively. The
 * candidates left are a closed loop: their queues are emptied, which closes
 * what they carry and lets the loop go.
 *
 * In-flight counts change only under unix_gc_lock, as a file enters a queue
 * (unix_send_scm) or leaves it (recvmsg, a dropped skb), so a candidate can not
 * be received while the collector looks: it has no descriptor to read it by.
 * Lock order: unix_gc_lock, then a socket's recv_lock. */
static spinlock_t unix_gc_lock = SPINLOCK_INIT;
static socket_t  *gc_inflight;    /* sockets with copies in flight */
static uint32_t   gc_total;
static int        gc_running;

enum { GC_NONE, GC_CAND, GC_ALIVE };

static socket_t *scm_unix_sock(void *file)
{
    vfs_file_t *f = file;
    if (!f || !vfs_file_is_socket(f)) return NULL;
    socket_t *s = f->inode->priv;
    return s && s->domain == AF_UNIX ? s : NULL;
}

void unix_inflight_add(void **files, int n)
{
    uint64_t f = spin_lock_irq(&unix_gc_lock);
    for (int i = 0; i < n; i++) {
        socket_t *s = scm_unix_sock(files[i]);
        if (!s) continue;
        if (!s->unix_inflight++) {
            s->gc_prev = NULL;
            s->gc_next = gc_inflight;
            if (gc_inflight) gc_inflight->gc_prev = s;
            gc_inflight = s;
        }
        s->gc_file = files[i];
        gc_total++;
    }
    spin_unlock_irq(&unix_gc_lock, f);
}

void unix_inflight_del(void **files, int n)
{
    uint64_t f = spin_lock_irq(&unix_gc_lock);
    for (int i = 0; i < n; i++) {
        socket_t *s = scm_unix_sock(files[i]);
        if (!s || !s->unix_inflight) continue;
        gc_total--;
        if (--s->unix_inflight) continue;
        if (s->gc_prev) s->gc_prev->gc_next = s->gc_next;
        else            gc_inflight = s->gc_next;
        if (s->gc_next) s->gc_next->gc_prev = s->gc_prev;
        s->gc_next = s->gc_prev = NULL;
        s->gc_state = GC_NONE;
    }
    spin_unlock_irq(&unix_gc_lock, f);
}

/* For each candidate whose copy waits in s's queue: take one off its count
 * (dec), or, s being held, hold it too. Returns how many became held. */
static int gc_scan_queue(socket_t *s, int dec)
{
    int held = 0;
    uint64_t f = spin_lock_irq(&s->recv_lock);
    for (skb_t *skb = s->recv_head; skb; skb = skb->next)
        for (int i = 0; i < skb->scm_nfiles; i++) {
            socket_t *c = scm_unix_sock(skb->scm_files[i]);
            if (!c || c->gc_state != GC_CAND) continue;
            if (dec) { if (c->gc_refs) c->gc_refs--; }
            else if (!c->gc_refs++) held++;
        }
    spin_unlock_irq(&s->recv_lock, f);
    return held;
}

void unix_gc(void)
{
    skb_t *hit = NULL;
    uint64_t f = spin_lock_irq(&unix_gc_lock);
    if (!gc_total || gc_running) { spin_unlock_irq(&unix_gc_lock, f); return; }
    gc_running = 1;
    for (socket_t *s = gc_inflight; s; s = s->gc_next) {
        vfs_file_t *file = s->gc_file;
        s->gc_refs = s->unix_inflight;
        s->gc_state = file->refcount == s->unix_inflight ? GC_CAND : GC_NONE;
    }
    for (socket_t *s = gc_inflight; s; s = s->gc_next)
        if (s->gc_state == GC_CAND) gc_scan_queue(s, 1);
    /* held from outside: whatever it carries is reachable through it */
    for (int changed = 1; changed; ) {
        changed = 0;
        for (socket_t *s = gc_inflight; s; s = s->gc_next)
            if (s->gc_state == GC_CAND && s->gc_refs) {
                s->gc_state = GC_ALIVE;
                gc_scan_queue(s, 0);
                changed = 1;
            }
    }
    for (socket_t *s = gc_inflight; s; s = s->gc_next) {
        if (s->gc_state != GC_CAND) { s->gc_state = GC_NONE; continue; }
        s->gc_state = GC_NONE;
        uint64_t g = spin_lock_irq(&s->recv_lock);
        skb_t *q = s->recv_head;
        s->recv_head = s->recv_tail = NULL;
        spin_unlock_irq(&s->recv_lock, g);
        while (q) { skb_t *n = q->next; q->next = hit; hit = q; q = n; }
    }
    spin_unlock_irq(&unix_gc_lock, f);
    /* closing what they carried frees the loop; that may run unix_gc again,
     * which finds gc_running and leaves it to the next close */
    while (hit) { skb_t *n = hit->next; skb_free(hit); hit = n; }
    f = spin_lock_irq(&unix_gc_lock);
    gc_running = 0;
    spin_unlock_irq(&unix_gc_lock, f);
}

/* ── ICMP delivery to RAW sockets ───────────────────────── */

/* ── AF_PACKET ───────────────────────────────────────────
 * Every frame a device takes in is offered to the packet sockets of its
 * namespace that ask for its ethertype (or ETH_P_ALL) on that interface (or
 * any): SOCK_RAW gets the whole frame, SOCK_DGRAM what follows the Ethernet
 * header. A socket with a PACKET_RX_RING gets them there (packet.c); one
 * without that is not read drops after PK_QUEUE_MAX frames rather than growing
 * without end. What the machine sends reaches the ETH_P_ALL taps too, marked
 * PACKET_OUTGOING, as Linux's dev_queue_xmit_nit does (tcpdump shows both ways). */
volatile uint32_t packet_socks;
#define PK_QUEUE_MAX 256
/* Matching sockets are gathered this many at a time under gsock_lock, then
 * served with it dropped, batch after batch: every match gets the frame, however
 * many there are (the 17th tcpdump or ping socket got nothing before). */
#define PK_MATCH_MAX 16

static void packet_queue(socket_t *s, netdev_t *dev, int ifindex, const uint8_t *frame, uint16_t len,
                         int outgoing)
{
    uint16_t skip = s->type == SOCK_DGRAM ? 14 : 0;
    if (len <= skip || len - skip > SKB_DATA_MAX) return;
    const uint8_t *dst = frame;
    int bcast = dst[0] == 0xff && dst[1] == 0xff && dst[2] == 0xff && dst[3] == 0xff && dst[4] == 0xff && dst[5] == 0xff;
    uint8_t pkttype = outgoing ? 4 /* PACKET_OUTGOING */
                    : bcast ? 1 : (dst[0] & 1) ? 2 : memcmp(dst, dev->mac, 6) == 0 ? 0 : 3;
    uint64_t f = spin_lock_irq(&s->recv_lock);
    uint32_t keep = packet_filter_run(s, dev, ifindex, frame, len, pkttype);
    spin_unlock_irq(&s->recv_lock, f);
    if (!keep) return;   /* the filter said no: not counted, as Linux */
    if (packet_ring_put(s, dev, ifindex, frame, len, pkttype, keep)) return;
    if (keep < (uint32_t)(len - skip)) len = (uint16_t)(skip + keep);   /* the filter's length */
    /* PACKET_VNET_HDR: a zeroed struct virtio_net_hdr first (no offloads, the
     * checksum not checked), as Linux's packet_rcv_vnet for a plain frame */
    uint16_t vh = s->pk_vnet_hdr ? 10 : 0;
    if (len - skip + vh > SKB_DATA_MAX) return;
    f = spin_lock_irq(&s->recv_lock);
    int n = 0;
    for (skb_t *q = s->recv_head; q && n < PK_QUEUE_MAX; q = q->next) n++;
    s->pk_packets++;
    if (n >= PK_QUEUE_MAX) s->pk_drops++;
    spin_unlock_irq(&s->recv_lock, f);
    if (n >= PK_QUEUE_MAX) return;
    skb_t *skb = skb_alloc();
    if (!skb) return;
    memset(skb->data, 0, vh);
    memcpy(skb->data + vh, frame + skip, len - skip);
    skb->len = (uint16_t)(len - skip + vh);
    memcpy(&skb->ll_proto, frame + 12, 2);
    memcpy(skb->ll_src, frame + 6, 6);
    skb->ll_ifindex = ifindex;
    skb->ll_loop = dev == &dev->net_ns->lo;
    skb->ll_pkttype = pkttype;
    if (sock_charge_skb(s, skb) != 0) { skb_free(skb); return; }
    sock_queue_skb(s, skb);
}

static void packet_deliver(struct netdev *dev, const uint8_t *frame, uint16_t len, int outgoing)
{
    if (len < 14 || !packet_socks) return;
    uint16_t type;
    memcpy(&type, frame + 12, 2);
    socket_t *m[PK_MATCH_MAX];
    int ifindex = -1;
    for (int next = 0, n = PK_MATCH_MAX; n == PK_MATCH_MAX; ) {
        n = 0;
        uint64_t f = spin_lock_irq(&gsock_lock);
        for (; next < gsock_cap && n < PK_MATCH_MAX; next++) {
            socket_t *s = gsock[next];
            if (!s || s->domain != AF_PACKET || s->net_ns != dev->net_ns) continue;
            if (s->pk_proto != htons(0x0003) && (outgoing || s->pk_proto != type)) continue;
            sock_hold(s);
            m[n++] = s;
        }
        spin_unlock_irq(&gsock_lock, f);
        if (n && ifindex < 0) ifindex = net_ifindex(dev);
        for (int i = 0; i < n; i++) {
            if (!m[i]->pk_ifindex || m[i]->pk_ifindex == ifindex)
                packet_queue(m[i], dev, ifindex, frame, len, outgoing);
            sock_put(m[i]);
        }
    }
}

void sock_packet_deliver(struct netdev *dev, const uint8_t *frame, uint16_t len)
{
    packet_deliver(dev, frame, len, 0);
}

void sock_packet_deliver_out(struct netdev *dev, const uint8_t *frame, uint16_t len)
{
    packet_deliver(dev, frame, len, 1);
}

/* One echo reply into one ICMP socket: a raw one gets an IP header in front
 * (Linux's raw ICMP sockets read it), a ping socket the ICMP message only. */
static void icmp_queue(socket_t *s, uint32_t src_ip, const void *data, uint16_t len)
{
    skb_t *skb = skb_alloc_big(20u + len);
    if (!skb) return;
    uint32_t total;
    if (s->type == SOCK_RAW) {
        memset(skb->data, 0, 20);
        skb->data[0] = 0x45;   /* ver=4, ihl=5 */
        skb->data[8] = 64;     /* TTL */
        uint32_t src_net = htonl(src_ip);
        memcpy(skb->data + 12, &src_net, 4);
        memcpy(skb->data + 20, data, len);
        total = 20u + len;
    } else {
        memcpy(skb->data, data, len);
        total = len;
    }
    skb->len = total;
    skb->src_ip = src_ip;   /* recvfrom's address; its port stays 0, as Linux */
    if (sock_charge_skb(s, skb) != 0) { skb_free(skb); return; }
    sock_queue_dgram(s, skb);
}

/* An echo reply, as Linux hands it out: a copy to every raw ICMP socket, and
 * to the ping socket whose identifier (its port) the reply carries. */
void sock_icmp_deliver(struct net_namespace *ns, uint32_t src_ip, const void *data, uint16_t len)
{
    uint16_t id = 0;
    if (len >= 8) id = (uint16_t)(((const uint8_t *)data)[4] << 8 | ((const uint8_t *)data)[5]);
    socket_t *m[PK_MATCH_MAX];
    for (int next = 0, n = PK_MATCH_MAX; n == PK_MATCH_MAX; ) {   /* in batches, as above */
        n = 0;
        uint64_t f = spin_lock_irq(&gsock_lock);
        for (; next < gsock_cap && n < PK_MATCH_MAX; next++) {
            socket_t *s = gsock[next];
            if (!s || s->net_ns != ns || s->proto != 1 /* IPPROTO_ICMP */) continue;
            if (s->domain != AF_INET) continue;
            if (s->type == SOCK_DGRAM ? s->local_port != id : s->type != SOCK_RAW) continue;
            sock_hold(s);
            m[n++] = s;
        }
        spin_unlock_irq(&gsock_lock, f);
        for (int i = 0; i < n; i++) {
            icmp_queue(m[i], src_ip, data, len);
            sock_put(m[i]);
        }
    }
}

/* Does raw ICMPv6 socket s take a message of this type that dev took in from
 * src to dst? As Linux's raw socket lookup: one bound to a device only that
 * device's, one bound to an address only what is sent to it (or to a group),
 * one connected only its peer's; then its ICMP6_FILTER. Under gsock_lock. */
static int icmp6_raw_takes(const socket_t *s, netdev_t *dev, const in6_addr_t *src,
                           const in6_addr_t *dst, uint8_t type)
{
    if (s->domain != AF_INET6 || s->type != SOCK_RAW || s->proto != IPPROTO_ICMPV6) return 0;
    if (s->bound_dev && s->bound_dev != dev) return 0;
    if (!in6_is_unspec(&s->local_ip6) && !in6_eq(&s->local_ip6, dst) && !in6_is_mcast(dst)) return 0;
    if (!in6_is_unspec(&s->remote_ip6) && !in6_eq(&s->remote_ip6, src)) return 0;
    return !(s->icmp6_filt[type >> 5] & (1u << (type & 31)));
}

static void icmp6_queue(socket_t *s, int ifindex, const in6_addr_t *src, const in6_addr_t *dst,
                        uint8_t hops, const void *data, uint32_t len)
{
    skb_t *skb = skb_alloc_big(len);
    if (!skb) return;
    memcpy(skb->data, data, len);   /* the ICMPv6 message, no IPv6 header */
    skb->len = (uint16_t)len;
    skb->src_ip6 = *src;
    skb->src_port = 0;
    skb->dst_ip6 = *dst;
    skb->hop_limit = hops;
    skb->ll_ifindex = ifindex;
    skb->ip6_info = 1;
    if (sock_charge_skb(s, skb) != 0) { skb_free(skb); return; }
    sock_queue_dgram(s, skb);
}

/* Every ICMPv6 message is offered to every raw ICMPv6 socket of the
 * namespace that takes it (RFC 3542 3.1), whether or not the kernel acts on
 * it too: router discovery in NetworkManager (libndp) reads advertisements
 * this way. An echo reply also goes to the ping socket whose request it
 * answers. */
void sock_icmp6_deliver(netdev_t *dev, const in6_addr_t *src, const in6_addr_t *dst, uint8_t hops,
                        const void *data, uint32_t len)
{
    if (len < 1 || len > 0xffff) return;
    uint8_t type = ((const uint8_t *)data)[0];
    const uint8_t *id = (const uint8_t *)data + 4;       /* whose echo it answers */
    int ping_done = type != ICMP6_ECHO_REPLY || len < sizeof(icmp6_hdr_t);
    int ifindex = net_ifindex(dev);
    socket_t *m[PK_MATCH_MAX];
    for (int next = 0, n = PK_MATCH_MAX; n == PK_MATCH_MAX; ) {   /* in batches, as above */
        n = 0;
        uint64_t f = spin_lock_irq(&gsock_lock);
        for (; next < gsock_cap && n < PK_MATCH_MAX; next++) {
            socket_t *s = gsock[next];
            if (!s || s->net_ns != dev->net_ns) continue;
            int ping = !ping_done && s->domain == AF_INET6 && s->type == SOCK_DGRAM &&
                       s->proto == IPPROTO_ICMPV6 && s->local_port == (id[0] << 8 | id[1]) &&
                       (!s->bound_dev || s->bound_dev == dev) &&
                       (in6_is_unspec(&s->local_ip6) || in6_eq(&s->local_ip6, dst));
            if (!ping && !icmp6_raw_takes(s, dev, src, dst, type)) continue;
            if (ping) ping_done = 1;
            sock_hold(s);
            m[n++] = s;
        }
        spin_unlock_irq(&gsock_lock, f);
        for (int i = 0; i < n; i++) {
            icmp6_queue(m[i], ifindex, src, dst, hops, data, len);
            sock_put(m[i]);
        }
    }
}

int sock_mc6_joined(struct net_namespace *ns, int ifindex, const in6_addr_t *group)
{
    int hit = 0;
    uint64_t f = spin_lock_irq(&gsock_lock);
    for (int i = 0; i < gsock_cap && !hit; i++) {
        socket_t *s = gsock[i];
        if (!s || s->net_ns != ns) continue;
        for (uint32_t j = 0; j < s->mc6_n && !hit; j++)
            hit = in6_eq(&s->mc6[j].addr, group) && (!s->mc6[j].ifindex || s->mc6[j].ifindex == ifindex);
    }
    spin_unlock_irq(&gsock_lock, f);
    return hit;
}

/* Does s take what comes from src:sport for the address dst (its port already
 * matches), and how well: -1 not at all, else the more of it s named itself the
 * higher, as Linux's compute_score. A socket bound to an address takes only
 * what is for that address; one bound to none takes all; a datagram socket that
 * is connected hears its peer alone. IPv4 also reaches an IPv6 socket on "::"
 * unless it asked for IPv6 only. */
int sock_fit4(const socket_t *s, uint32_t dst, uint32_t src, uint16_t sport)
{
    uint32_t mine = s->local_ip;
    int fit = 1;
    if (s->domain == AF_INET6) {
        if (s->v6only) return -1;
        mine = 0;
        fit = 0;
        if (!in6_is_unspec(&s->local_ip6) && !in6_v4mapped(&s->local_ip6, &mine)) return -1;
    } else if (s->domain != AF_INET) {
        return -1;
    }
    if (mine) {
        if (mine != dst) return -1;
        fit += 2;
    }
    if (s->type == SOCK_DGRAM && s->remote_port) {
        if (s->remote_ip != src || s->remote_port != sport) return -1;
        fit += 4;
    }
    return fit;
}

int sock_fit6(const socket_t *s, const in6_addr_t *dst, const in6_addr_t *src, uint16_t sport)
{
    int fit = 1;
    if (s->domain != AF_INET6) return -1;
    if (!in6_is_unspec(&s->local_ip6)) {
        if (!in6_eq(&s->local_ip6, dst)) return -1;
        fit += 2;
    }
    if (s->type == SOCK_DGRAM && s->remote_port) {
        if (!in6_eq(&s->remote_ip6, src) || s->remote_port != sport) return -1;
        fit += 4;
    }
    return fit;
}


/* ── UDP delivery ────────────────────────────────────────── */

/* skb holds the payload alone and is taken: the packet that came is what is queued,
 * not a copy of it. */

/* dev, dst and hops: where it came in, for IPV6_PKTINFO and IPV6_HOPLIMIT
 * (RFC 3542 6). avahi asserts it gets IPV6_PKTINFO on every mDNS datagram,
 * and aborted on Ranix when the UDP path gave none. */
void sock_udp6_deliver(netdev_t *dev, const in6_addr_t *src, const in6_addr_t *dst,
                       uint8_t hops, uint16_t src_port, uint16_t dst_port, skb_t *skb)
{
    struct net_namespace *ns = dev->net_ns;
    uint64_t f = spin_lock_irq(&gsock_lock);
    socket_t *found = NULL;
    int best = -1;
    for (socket_t *s = dgram_hash[dst_port % DGRAM_BUCKETS]; s; s = s->conn_next) {
        if (s->net_ns != ns) continue;
        if (s->type != SOCK_DGRAM || s->proto == IPPROTO_ICMPV6) continue;
        if (s->local_port != dst_port) continue;
        int fit = sock_fit6(s, dst, src, src_port);
        /* of equals, the one that has been in the table longest */
        if (fit > best || (fit == best && fit >= 0 && s->gslot < found->gslot)) { best = fit; found = s; }
    }
    if (found) sock_hold(found);
    spin_unlock_irq(&gsock_lock, f);
    if (!found) { skb_free(skb); return; }

    skb->src_ip6  = *src;
    skb->src_port = src_port;
    skb->dst_ip6  = *dst;
    skb->hop_limit = hops;
    skb->ll_ifindex = net_ifindex(dev);
    skb->ip6_info = 1;

    if (sock_charge_skb(found, skb) != 0) { skb_free(skb); sock_put(found); return; }
    sock_queue_dgram(found, skb);
    sock_put(found);
}

void sock_udp_deliver(netdev_t *dev, uint32_t src_ip, uint32_t dst_ip, uint8_t ttl,
                      uint16_t src_port, uint16_t dst_port, skb_t *skb)
{
    uint64_t f = spin_lock_irq(&gsock_lock);
    socket_t *found = NULL;
    int best = -1;
    for (socket_t *s = dgram_hash[dst_port % DGRAM_BUCKETS]; s; s = s->conn_next) {
        if (s->net_ns != dev->net_ns) continue;
        if (s->type != SOCK_DGRAM || s->proto == IP_PROTO_ICMP) continue;
        if (s->local_port != dst_port) continue;
        int fit = sock_fit4(s, dst_ip, src_ip, src_port);
        /* of equals, the one that has been in the table longest */
        if (fit > best || (fit == best && fit >= 0 && s->gslot < found->gslot)) { best = fit; found = s; }
    }
    if (found) sock_hold(found);
    spin_unlock_irq(&gsock_lock, f);

    if (!found) { skb_free(skb); return; }

    if (found->filter) {   /* SO_ATTACH_FILTER: kernel/net/packet.c */
        uint64_t lf = spin_lock_irq(&found->recv_lock);
        uint32_t keep = udp_filter_run(found, src_port, dst_port, skb->data, skb->len);
        spin_unlock_irq(&found->recv_lock, lf);
        if (keep == UDP_FILTER_DROP) { skb_free(skb); sock_put(found); return; }
        skb->len = (uint16_t)keep;
    }
    skb->src_ip   = src_ip;
    skb->src_port = src_port;
    if (found->domain == AF_INET6) in6_set_v4mapped(&skb->src_ip6, src_ip);   /* RFC 3493 3.7 */
    in6_set_v4mapped(&skb->dst_ip6, dst_ip);
    skb->hop_limit = ttl;
    skb->ll_ifindex = dev->ifindex;
    skb->ip6_info = 1;

    if (sock_charge_skb(found, skb) != 0) { skb_free(skb); sock_put(found); return; }
    sock_queue_dgram(found, skb);
    sock_put(found);
}
