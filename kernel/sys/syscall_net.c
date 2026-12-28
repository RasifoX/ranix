/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/ino.h>
#include <kernel/net/arp.h>

/* ── socket syscalls ─────────────────────────────────────── */

static void unix_reg_remove(socket_t *s); /* forward */

#define MSG_TRUNC_   0x20   /* in: return a datagram's real length; out: it was cut short */
#define MSG_DONTWAIT 0x40
#define MSG_PEEK_    0x02   /* look at the queue, leave it as it is */

/* A nonblocking fd must not sleep in recv* any more than in read(). */
static int sock_nonblocking(const vfs_file_t *f, int flags)
{
    return (flags & MSG_DONTWAIT) || (f->flags & O_NONBLOCK);
}


static int sock_at_eof(const socket_t *s)
{
    /* a plain datagram socket has no end, as Linux: one that sends by name never
     * had a peer, and a pair's survivor waits as Linux's does (LTP bind05 read
     * 0 at once); only shutdown ends it. Streams and seqpacket end with the peer. */
    if (s->domain == AF_UNIX && s->type == SOCK_DGRAM && !s->unix_seqpacket) return s->unix_rd_eof;
    if (s->domain == AF_UNIX) return !unix_peer_open(s) || s->unix_rd_eof;
    return s->type == SOCK_STREAM &&
           (s->rd_shut || s->tcp_state == TCP_CLOSE_WAIT || s->tcp_state == TCP_CLOSED ||
            s->tcp_state == TCP_LAST_ACK   || s->tcp_state == TCP_TIME_WAIT ||
            s->tcp_state == TCP_CLOSING    || s->tcp_state == TCP_LISTEN);
}

/* What a read at the end of the stream returns: an aborted connection says so,
 * once; a plain EOF is 0. After the peer's FIN it is 0 for good: all it sent was
 * read, and an error since then is about our own sending (SO_ERROR has it). */
static long sock_eof_rc(socket_t *s)
{
    /* a unix stream or seqpacket socket that was never connected (no peer ever)
     * has no stream to end: Linux says EINVAL for a stream, ENOTCONN for
     * seqpacket. Ranix read 0, and splice from it to a pipe "succeeded" (LTP
     * splice07). */
    if (s->domain == AF_UNIX && !s->unix_peer && !s->unix_rd_eof)
        return s->unix_seqpacket ? -ENOTCONN : s->type == SOCK_STREAM ? -EINVAL : 0;
    if (s->domain == AF_UNIX || s->rcv_end) return 0;
    smp_rmb();          /* after the state that brought us here (tcp_closed) */
    if (!s->so_error)   /* no stream to end: a listener, or never connected */
        return s->tcp_state == TCP_LISTEN || (!s->remote_port && !s->rd_shut) ? -ENOTCONN : 0;
    long e = s->so_error;
    s->so_error = 0;
    return -e;
}

/* A socket call's iovecs as they arrive from the caller, checked once before
 * any of them is summed or copied, as Linux's import_iovec: a length negative
 * as the ABI's ssize_t is EINVAL, and the lengths are cut so that their sum
 * stays within MAX_RW_COUNT (INT_MAX rounded down to a page). Every sum of
 * iov lengths below is then at most that and cannot wrap. Before this, on
 * 32-bit mips three iovecs of 0x60000000, 0x60000000 and 0x40000010 bytes
 * (each passing access_ok under the 2 GB user limit) summed to 0x10:
 * sendmsg_gather allocated 16 bytes and copied the first iovec into them. */
#define MAX_RW_COUNT ((size_t)0x7FFFF000)
static long sock_iov_import(k_iovec *iov, uint64_t niov)
{
    size_t total = 0;
    for (uint64_t i = 0; i < niov; i++) {
        size_t len = (size_t)iov[i].len;
        if (len > ((size_t)-1 >> 1)) return -EINVAL;
        if (len > MAX_RW_COUNT - total) { len = MAX_RW_COUNT - total; iov[i].len = len; }
        total += len;
    }
    return 0;
}

/* One netlink datagram: the whole iovec is one request, never one per iovec. */
static long nl_sendv(socket_t *s, const k_iovec *iov, uint64_t niov,
                     const void *uaddr, uint32_t addrlen, int kind)
{
    size_t total = 0;
    for (uint64_t i = 0; i < niov; i++) {
        if (iov[i].len > NETLINK_SEND_MAX || total + iov[i].len > NETLINK_SEND_MAX)
            return -EMSGSIZE;
        total += (size_t)iov[i].len;
    }
    sockaddr_nl_t a = { .nl_family = AF_NETLINK };
    if (uaddr && addrlen) {
        if (addrlen < sizeof(a)) return -EINVAL;
        if (copy_from_user(&a, uaddr, sizeof(a)) != 0) return -EFAULT;
        if (a.nl_family != AF_NETLINK) return -EINVAL;
        if (s->proto == NETLINK_ROUTE) {
            if (a.nl_pid) return -ECONNREFUSED;   /* only the kernel listens here */
            if (a.nl_groups) return -EOPNOTSUPP;   /* no multicast */
        }
    }
    if (total == 0 && s->proto == NETLINK_ROUTE) return 0;

    uint8_t *kb = kmalloc(total ? total : 1);
    if (!kb) return -ENOMEM;
    size_t off = 0;
    for (uint64_t i = 0; i < niov; i++) {
        if (iov[i].len && copy_from_buf(kb + off, iov[i].base, (size_t)iov[i].len, kind) != 0) {
            kfree(kb);
            return -EFAULT;
        }
        off += (size_t)iov[i].len;
    }
    long r = s->proto == NETLINK_KOBJECT_UEVENT
           ? netlink_uevent_send(s, kb, (uint32_t)total, a.nl_pid, a.nl_groups)
           : netlink_request(s, kb, total);
    kfree(kb);
    return r < 0 ? r : (long)total;
}

static long nl_name_to_user(const socket_t *s, void *uaddr, uint32_t *uaddrlen, int peer)
{
    sockaddr_nl_t a = { .nl_family = AF_NETLINK };
    if (!peer) { a.nl_pid = s->nl_pid; a.nl_groups = s->nl_groups; }
    uint32_t have;
    if (copy_from_user(&have, uaddrlen, sizeof(have)) != 0) return -EFAULT;
    if (have > sizeof(a)) have = sizeof(a);
    if (copy_to_user(uaddr, &a, have) != 0) return -EFAULT;
    uint32_t full = sizeof(a);
    return copy_to_user(uaddrlen, &full, sizeof(full)) ? -14 : 0;
}

static int sock_close_vfs(vfs_file_t *file)
{
    socket_t    *s  = (socket_t *)file->inode->priv;
    vfs_inode_t *in = file->inode;

    if (s->domain == AF_UNIX) {
        if (s->unix_bound) unix_reg_remove(s);
        if (s->tcp_state == TCP_LISTEN) {
            /* a listener's unaccepted connections go with it, as Linux's
             * unix_release_sock: each client sees its end closed, and a
             * connect() waiting for room wakes to find no listener */
            uint64_t qf = spin_lock_irq(&s->recv_lock);
            s->tcp_state = TCP_CLOSED;
            socket_t *q = sock_acceptq_detach_locked(s);
            spin_unlock_irq(&s->recv_lock, qf);
            wake_up(&s->accept_wq);
            while (q) {
                socket_t *next = q->accept_head;   /* the list link */
                q->accept_head = NULL;
                unix_close(q);
                q = next;
            }
        }
        unix_close(s);
        in->priv = NULL;   /* socket freed; vfs_close frees the inode (avoid double free) */
        unix_gc();         /* a loop of passed sockets may have lost its last way in */
        return 0;
    }

    if (s->type == SOCK_STREAM &&
        s->tcp_state != TCP_CLOSED && s->tcp_state != TCP_LISTEN) {
        if (!tcp_release(s)) {
            in->priv = NULL;
            return 0;
        }
    }
    if (s->type == SOCK_STREAM && s->tcp_state == TCP_LISTEN)
        tcp_listener_abort(s);
    sock_free(s);
    in->priv = NULL;   /* socket freed; vfs_close frees the inode (avoid double free) */
    return 0;
}

/* A reader took from s's queue: whoever waits for room in it looks again, its peer (in
 * unix_send_wait, or in poll for POLLOUT) and those who send to it by name */
static void unix_dequeued(socket_t *s)
{
    if (s->domain != AF_UNIX) return;
    if (s->unix_peer) sock_ready(s->unix_peer, POLLOUT_SET);
    if (s->type != SOCK_STREAM) sock_ready(s, SOCK_ROOM);
}

/* A TCP socket refused, over or never begun: hung up, with its error until someone
 * takes it, and readable if there was a peer. The bits are all some clients look at
 * (libcups took a refused connection for one that went through). */
static int tcp_over_poll(const socket_t *s)
{
    smp_rmb();   /* after the state that says so (tcp_closed) */
    return POLLOUT_SET | POLLHUP | (s->so_error ? POLLERR : 0) |
           (s->remote_port ? POLLIN_SET | POLLRDHUP : 0);
}

static int sock_poll_vfs(vfs_file_t *file)
{
    socket_t *s = (socket_t *)file->inode->priv;
    if (!s) return 0;
    /* a listening socket is readable when a completed connection is queued for
     * accept() — select()/poll()-driven servers (dropbear) wait on exactly this,
     * never on recv_head, so without it the listen fd never signals POLLIN. */
    if (s->tcp_state == TCP_LISTEN) {
        uint64_t lf = spin_lock_irq(&s->recv_lock);
        int ready = (s->accept_head != NULL);
        spin_unlock_irq(&s->recv_lock, lf);
        return ready ? POLLIN_SET : 0;
    }
    if (s->domain != AF_UNIX && s->type == SOCK_STREAM) {
        /* on its way: neither readable nor writable, until connect has its answer */
        if (s->tcp_state == TCP_SYN_SENT || s->tcp_state == TCP_SYN_RECV) return 0;
        if (s->tcp_state == TCP_CLOSED) return tcp_over_poll(s);
    }
    uint64_t f = spin_lock_irq(&s->recv_lock);
    int has_data = (s->recv_head != NULL);
    spin_unlock_irq(&s->recv_lock, f);
    if (s->domain == AF_PACKET && s->pk_ring) has_data = packet_ring_readable(s);
    int out = POLLOUT_SET | (s->domain == AF_PACKET && s->so_error ? POLLERR : 0);
    if (s->domain != AF_UNIX && s->type == SOCK_STREAM &&
        (s->tcp_state == TCP_ESTABLISHED || s->tcp_state == TCP_CLOSE_WAIT) && !tcp_can_send(s)) {
        s->poll_out_blocked = 1;
        smp_mb();
        if (!tcp_can_send(s)) out = 0;   /* else an ACK has just gone by */
    }
    if (s->domain == AF_UNIX && !unix_can_send(s)) out = 0;   /* the peer's queue is full */
    /* the read side is closed (own SHUT_RD, or the peer's FIN or SHUT_WR):
     * POLLRDHUP, as Linux gives for a stream socket */
    int eof = sock_at_eof(s);
    int rdhup = eof && s->type == SOCK_STREAM ? POLLRDHUP : 0;
    /* a unix stream or seqpacket socket without a peer (it closed, or there was
     * never one) is hung up: POLLHUP, as Linux's unix_poll gives once the
     * connection is in TCP_CLOSE. plymouth --wait watches for it to learn that
     * plymouthd quit; without it the boot waited in plymouth-quit-wait forever. */
    int hup = s->domain == AF_UNIX && (s->type == SOCK_STREAM || s->unix_seqpacket) &&
              !unix_peer_open(s) ? POLLHUP : 0;
    if (s->domain != AF_UNIX && rdhup && s->tcp_state != TCP_ESTABLISHED && s->tcp_state != TCP_CLOSE_WAIT)
        hup = POLLHUP;   /* both ways ended */
    if (s->domain != AF_UNIX && s->type == SOCK_STREAM && s->tcp_state == TCP_CLOSED)
        return tcp_over_poll(s);   /* while we looked: the bits above may lack its error */
    return ((has_data || eof) ? POLLIN_SET : 0) | out | rdhup | hup;
}

static struct poll_src *sock_poll_src(vfs_file_t *file) { return &((socket_t *)file->inode->priv)->src; }

/* All of it on a blocking socket, as much as fits otherwise. A buffer the size of
 * the request would be copied again for every short return of one segment. */
#define TCP_COPY_MAX 65536UL

/* A piece was offered to the connection and rc came back. 0: go on, with the same
 * piece when rc is -EAGAIN, the wait is over; else the error. */
static long tcp_piece_sent(socket_t *s, int rc, int nonblock)
{
    process_t *self = task_current();
    self->net_lo_inline = 0;
    net_lo_drain();     /* before any wait: the peer's ACK comes from this drain */
    if (self->net_tx_due >= NET_TX_BATCH) net_tx_flush();
    if (rc != -11) return rc < 0 ? rc : 0;
    if (nonblock) return -11;
    net_tx_flush();   /* nor does an ACK come for frames still here */
    return tcp_send_wait(s);
}

/* The part of a send to this machine itself that needs no cutting into segments
 * (tcp_burst_fit), counted in *done; what is left goes segment by segment. */
static long tcp_stream_burst(socket_t *s, const char *buf, size_t len, int nonblock, int kind, size_t *done)
{
    uint32_t n;
    long err = 0;
    while (!err && *done < len && (n = tcp_burst_fit(s, len - *done)) != 0) {
        skb_ext_t *x = skb_ext_alloc(n);
        if (!x) return 0;
        uint8_t *k = x->buf + SKB_HEADROOM;
        if (copy_from_buf(k, buf + *done, n, kind) != 0) err = -14;
        for (uint32_t off = 0; off < n && !err; ) {
            task_current()->net_lo_inline = 1;
            /* the headers go in front of the first piece; one behind it is copied */
            int rc = off ? tcp_send(s, k + off, (uint16_t)(n - off)) : tcp_send_burst(s, x, n);
            err = tcp_piece_sent(s, rc, nonblock);
            if (rc > 0) { off += (uint32_t)rc; *done += (size_t)rc; }
        }
        skb_ext_put(x);
    }
    return err;
}

static long tcp_stream_tx(socket_t *s, const void *buf, size_t len, int nonblock, int kind)
{
    if (!len && !s->tcp_hold_len) return 0;
    size_t done = 0;
    long err = s->tcp_hold_len ? 0 : tcp_stream_burst(s, buf, len, nonblock, kind, &done);
    if (err || (len && done == len)) return done ? (long)done : err;
    /* bytes an earlier MSG_MORE send held go first, in the same segment */
    uint8_t *kbuf = kmalloc(TCP_HOLD_MAX + (len - done < TCP_COPY_MAX ? len - done : TCP_COPY_MAX));
    if (!kbuf) return done ? (long)done : -ENOMEM;
    size_t held = s->tcp_hold_len ? tcp_hold_take(s, kbuf) : 0;
    size_t took = held;
    while ((done < len || held) && !err) {
        size_t n = len - done < TCP_COPY_MAX ? len - done : TCP_COPY_MAX;
        const char *from = (const char *)buf + done;
        if (n && copy_from_buf(kbuf + held, from, n, kind) != 0) {
            err = -14;
            break;
        }
        n += held;
        for (size_t off = 0; off < n; ) {
            task_current()->net_lo_inline = 1;
            int rc = tcp_send(s, kbuf + off, n - off > 65535 ? 65535 : (uint16_t)(n - off));
            err = tcp_piece_sent(s, rc, nonblock);
            if (err) break;
            if (rc < 0) continue;
            off += (size_t)rc;
            size_t mine = (size_t)rc;   /* the caller's bytes: past the held ones */
            if (held) { size_t h = mine < held ? mine : held; held -= h; mine -= h; }
            done += mine;
        }
    }
    if (took) tcp_hold_done(s, kbuf + took - held, (uint32_t)held);
    kfree(kbuf);
    return done || !len ? (long)done : err;
}

/* TCP MSG_MORE, and any send with TCP_CORK set: hold a small one for the next
 * (tcp_hold_put). 1 with *r set when held. */
static int tcp_more_hold(socket_t *s, const void *buf, size_t len, int flags, int kind, long *r)
{
    if (!(flags & 0x8000 /* MSG_MORE */) && !s->tcp_cork) return 0;
    if (s->type != SOCK_STREAM || s->domain == AF_UNIX || !len || len >= TCP_HOLD_MAX) return 0;
    uint8_t *k = kmalloc(len), *spare = s->tcp_hold ? NULL : kmalloc(TCP_HOLD_MAX);
    int held = 0;
    if (k && (s->tcp_hold || spare) && copy_from_buf(k, buf, len, kind) == 0)
        held = tcp_hold_put(s, k, (uint32_t)len, &spare);
    kfree(k);
    kfree(spare);
    if (held) *r = (long)len;
    return held;
}

static ssize_t sock_read_vfs(vfs_file_t *file, void *buf, size_t len)
{
    socket_t *s = (socket_t *)file->inode->priv;
    if (!s) return -EBADF;
    /* a read of nothing is 0 at once, the data left queued (Linux). The stream
     * loop below copies nothing for 0 and finds the data still there, so it
     * went round for good, past SIGKILL. */
    if (len == 0) return 0;
    if (s->domain == AF_NETLINK) {
        k_iovec v = { buf, len };
        int mflags;
        return netlink_recv(s, &v, 1, 0, file->flags & O_NONBLOCK, &mflags, NULL, fop_kbuf());
    }
    /* blocking read: wait for data in recv queue */
    uint64_t deadline = s->rcv_timeo ? kernel_ticks + s->rcv_timeo : 0;
    while (1) {
        /* SOCK_STREAM: coalesce queued bytes up to len (no message boundaries). */
        if (s->type == SOCK_STREAM) {
            size_t total = 0;
            while (total < len) {
                uint64_t f = spin_lock_irq(&s->recv_lock);
                skb_t *skb = s->recv_head;
                if (!skb) { spin_unlock_irq(&s->recv_lock, f); break; }
                s->recv_head = skb->next;
                if (!s->recv_head) s->recv_tail = NULL;
                spin_unlock_irq(&s->recv_lock, f);
                unix_dequeued(s);
                size_t n = skb->len < (len - total) ? skb->len : (len - total);
                if (n && fop_copy_to((char *)buf + total, skb->data, n) != 0) {
                    skb_free(skb);
                    return total ? (ssize_t)total : -14;
                }
                total += n;
                if (n < skb->len) {
                    skb->data += n; skb->len -= (uint16_t)n;
                    uint64_t f2 = spin_lock_irq(&s->recv_lock);
                    skb->next = s->recv_head; s->recv_head = skb;
                    if (!s->recv_tail) s->recv_tail = skb;
                    spin_unlock_irq(&s->recv_lock, f2);
                    break;
                }
                skb_free(skb);
            }
            if (total > 0) {
                tcp_rx_consumed(s, (uint32_t)total);
                return (ssize_t)total;
            }
            goto wait_or_eof;   /* nothing queued */
        }
        uint64_t f = spin_lock_irq(&s->recv_lock);
        skb_t *skb = s->recv_head;
        if (skb) {
            s->recv_head = skb->next;
            if (!s->recv_head) s->recv_tail = NULL;
            sock_dgram_took(s, skb);
            spin_unlock_irq(&s->recv_lock, f);
            unix_dequeued(s);
            size_t n = skb->len < len ? skb->len : len;
            int bad = n && fop_copy_to(buf, skb->data, n) != 0;
            skb_free(skb);
            return bad ? -14 : (ssize_t)n;
        }
        spin_unlock_irq(&s->recv_lock, f);
    wait_or_eof:;
        f = spin_lock_irq(&s->recv_lock);
        if (s->recv_head) { spin_unlock_irq(&s->recv_lock, f); continue; }
        /* EOF: TCP half-closed or AF_UNIX peer disconnected */
        if (sock_at_eof(s)) {
            spin_unlock_irq(&s->recv_lock, f);
            return sock_eof_rc(s);
        }
        if ((file->flags & O_NONBLOCK) || (deadline && kernel_ticks >= deadline)) {
            spin_unlock_irq(&s->recv_lock, f);
            return -EAGAIN;   /* SO_RCVTIMEO too */
        }
        sleep_on_locked_until(&s->recv_wait, &s->recv_lock, f, deadline);
        if (task_has_actionable_signal()) return -EINTR;
    }
}

#define UNIX_COPY_MAX 65536UL

#define UNIX_DGRAM_MAX 65535UL   /* skb->len is 16 bits */

/* Until cond holds: 0, or -EINTR. What a send needs is room in the queue, which the
 * head tells of, and the sender's memory budget, which comes back without a word. */
#define unix_wait_room(src, events, cond) ({                                             \
    long w_;                                                                             \
    do w_ = poll_src_wait(src, events, cond, mono_ns() + POLL_UNNAMED_NS);               \
    while (w_ == -ETIMEDOUT);                                                            \
    w_; })

/* One packet per skb. A stream goes on until all of it is queued; at the budget a
 * blocking sender waits for its reader to free some, like a full send buffer. */
static long unix_send_wait(socket_t *s, const uint8_t *kb, size_t len, int nonblock)
{
    size_t done = 0;
    /* a datagram goes whole or not at all: Chromium's zygote sends 2 KB requests
     * over SOCK_SEQPACKET, and a cut one was a launch that silently failed */
    if (s->type != SOCK_STREAM && len > UNIX_DGRAM_MAX) return -EMSGSIZE;
    int once = s->type != SOCK_STREAM;   /* an empty datagram is still sent */
    while (done < len || once) {
        once = 0;
        size_t n = s->type != SOCK_STREAM ? len - done
                 : (len - done < SKB_DATA_MAX ? len - done : SKB_DATA_MAX);
        int r = unix_send(s, kb + done, (uint16_t)n);
        if (r == -EAGAIN && !nonblock) {
            long w = unix_wait_room(&s->src, POLLOUT, (r = unix_send(s, kb + done, (uint16_t)n)) != -EAGAIN);
            if (w) r = (int)w;
        }
        if (r < 0) return done ? (long)done : r;
        done += (size_t)r;
        if (s->type != SOCK_STREAM) break;
    }
    return (long)done;
}

/* write/send on a unix socket from buf, of the given kind (hal.h: a program's
 * memory, or the kernel's for splice and sendfile): copied in 64 KB pieces, a stream until all of it
 * is queued (a blocking one waits for room), a datagram whole. send() cut a
 * stream at one skb, 1536 bytes: asyncio's unix server waited for the rest of a
 * line that never came (CPython test_asyncio.test_server). */
static long unix_dgram_user(socket_t *s, const void *buf, size_t len, int nonblock, int kind,
                            const uint8_t *ka, uint32_t addrlen);   /* below, by the name registry */

/* An AF_UNIX datagram socket with no peer object (not a socketpair, or one that
 * let its peer go; not seqpacket) sends by name, as Linux's do. */
static int unix_by_name(const socket_t *s)
{
    return s->domain == AF_UNIX && s->type == SOCK_DGRAM && !s->unix_seqpacket &&
           (!s->unix_peer || s->unix_peer_left);
}

/* The name of the one at the other end: a connection's, or where connect() sent
 * a datagram socket. Its length; 0: it has none. */
static uint32_t unix_peer_name(const socket_t *s, const char **name)
{
    int here = s->unix_peer && !s->unix_peer_left;
    *name = here ? s->unix_peer->unix_path : s->unix_dst;
    return here ? (uint32_t)unix_name_len(s->unix_peer) : s->unix_dst_len;
}

static long unix_send_user(socket_t *s, const void *buf, size_t len, int nonblock, int kind)
{
    if (unix_by_name(s)) return unix_dgram_user(s, buf, len, nonblock, kind, NULL, 0);   /* connect()ed name */
    size_t done = 0;
    size_t cap = len < UNIX_COPY_MAX ? len : UNIX_COPY_MAX;
    uint8_t *kb = kmalloc(cap ? cap : 1);
    if (!kb) return -ENOMEM;
    int once = s->type != SOCK_STREAM;   /* a datagram goes even when empty */
    while (done < len || once) {
        once = 0;
        size_t n = len - done < cap ? len - done : cap;
        int bad = copy_from_buf(kb, (const uint8_t *)buf + done, n, kind) != 0;
        if (bad) { kfree(kb); return done ? (long)done : -EFAULT; }
        long r = unix_send_wait(s, kb, n, nonblock);
        if (r < 0) { kfree(kb); return done ? (long)done : r; }
        done += (size_t)r;
        if ((size_t)r < n || s->type != SOCK_STREAM) break;
    }
    kfree(kb);
    return (long)done;
}

static long sock_sendto(socket_t *s, int nonblock, const void *buf, size_t len,
                        const void *uaddr, uint32_t addrlen, int kind);
static long packet_sendto(socket_t *s, const void *buf, size_t len, const uint8_t *ka, uint32_t alen, int kind);

static long sock_epipe(long r, int flags);   /* SIGPIPE, below */

static ssize_t sock_write_vfs(vfs_file_t *file, const void *buf, size_t len)
{
    socket_t *s = (socket_t *)file->inode->priv;
    if (!s) return -EBADF;
    int kind = fop_kbuf();   /* a program's buffer, or the kernel's (splice, sendfile) */
    if (s->domain == AF_NETLINK) {
        k_iovec v = { (void *)buf, len };
        return nl_sendv(s, &v, 1, NULL, 0, kind);
    }
    if (s->type == SOCK_STREAM || (s->domain == AF_UNIX && s->type == SOCK_DGRAM)) {
        /* write() always raises SIGPIPE on EPIPE, as Linux */
        if (s->domain == AF_UNIX) return sock_epipe(unix_send_user(s, buf, len, file->flags & O_NONBLOCK, kind), 0);
        long held;
        if (tcp_more_hold(s, buf, len, 0, kind, &held)) return held;
        return sock_epipe(tcp_stream_tx(s, buf, len, file->flags & O_NONBLOCK, kind), 0);
    }
    if (s->domain == AF_PACKET) return packet_sendto(s, buf, len, NULL, 0, kind);
    if (s->type == SOCK_DGRAM && s->remote_port)   /* a connected UDP socket */
        return sock_sendto(s, file->flags & O_NONBLOCK, buf, len, NULL, 0, kind);
    return -ENOSYS;
}

#define FIONREAD    0x541B   /* = SIOCINQ */
#define SIOCOUTQ    0x5411   /* = TIOCOUTQ */
#define SIOCOUTQNSD 0x894B

#define SIOCGIFNAME    0x8910
#define SIOCGIFCONF    0x8912
#define SIOCGIFFLAGS   0x8913
#define SIOCGIFADDR    0x8915
#define SIOCGIFBRDADDR 0x8919
#define SIOCGIFNETMASK 0x891b
#define SIOCGIFMTU     0x8921
#define SIOCGIFHWADDR  0x8927
#define SIOCGIFINDEX   0x8933
#define SIOCGIFTXQLEN  0x8942

/* no device configuration through ioctl: same refusal as a netlink mutation */
#define SIOCSIFFLAGS   0x8914
#define SIOCSIFADDR    0x8916
#define SIOCSIFNETMASK 0x891c
#define SIOCSIFMTU     0x8922
#define SIOCSIFNAME    0x8923
#define SIOCSIFHWADDR  0x8924
#define SIOCSIFTXQLEN  0x8943

#define IFF_UP        0x1
#define IFF_BROADCAST 0x2
#define IFF_LOOPBACK  0x8
#define IFF_RUNNING   0x40
#define IFF_MULTICAST 0x1000

#define ARPHRD_ETHER    1
#define ARPHRD_LOOPBACK 772

/* struct ifreq and struct ifconf with the caller's own layout: the union's
 * size is set by struct ifmap's unsigned longs and the pointers, so it is 16
 * bytes on a 32-bit arch and 24 on a 64-bit one (Linux's uapi/linux/if.h). A
 * fixed 24 wrote 8 bytes past every 32-bit caller's struct (udhcpd's saved
 * registers on the modem). */
struct ifmap_abi {
    unsigned long  mem_start, mem_end;
    unsigned short base_addr;
    unsigned char  irq, dma, port;
};

struct ifreq {
    char ifr_name[IFNAMSIZ];
    union {
        sockaddr_in_t  ifru_addr;
        short          ifru_flags;
        int            ifru_ifindex;
        int            ifru_qlen;
        int            ifru_mtu;
        char           ifru_newname[IFNAMSIZ];
        struct { unsigned short sa_family; char sa_data[14]; } ifru_hwaddr;
        struct ifmap_abi ifru_map;
        char          *ifru_data;
    } u;
};
_Static_assert(sizeof(struct ifreq) == IFNAMSIZ + (sizeof(long) == 8 ? 24 : 16),
               "struct ifreq must match the user ABI");

struct ifconf {
    int   ifc_len;
    union { char *ifcu_buf; struct ifreq *ifcu_req; } u;
};
_Static_assert(sizeof(struct ifconf) == 2 * sizeof(void *), "struct ifconf must match the user ABI");

static netdev_t *ifr_dev(net_namespace_t *ns, const struct ifreq *r)
{
    char name[IFNAMSIZ];
    memcpy(name, r->ifr_name, IFNAMSIZ);
    name[IFNAMSIZ - 1] = '\0';
    return net_dev_by_name(ns, name);
}

static short ifr_flags(const netdev_t *d)
{
    short f = 0;
    if (!d->admin_down)    f |= IFF_UP;
    if (netdev_usable(d))  f |= IFF_RUNNING;
    if (netdev_is_loopback(d)) f |= IFF_LOOPBACK;
    else                       f |= IFF_BROADCAST | IFF_MULTICAST;
    return f;
}

static int net_cap_ok(int cap) { return net_capable(current_net_ns(), cap); }

/* The interface ioctls below act on ns, the socket's namespace, and ask for the
 * capability over that one, as Linux's sock_net(sk): the caller may have left it. */
static int net_admin_ok(net_namespace_t *ns) { return net_capable(ns, CAP_NET_ADMIN); }

/* SIOCSIFMTU: used for IPv4 fragmentation; no device here carries more than
 * 1500, and IPv6 needs 1280 (EINVAL outside). Other set ioctls stay refused
 * (SIOCSIFFLAGS is in sock_ioctl_ifreq). */
static int sock_ioctl_ifset(net_namespace_t *ns, uint32_t cmd, uint64_t arg)
{
    if (!net_admin_ok(ns)) return -EPERM;
    if (cmd != SIOCSIFMTU && cmd != SIOCSIFADDR && cmd != SIOCSIFNETMASK && cmd != SIOCSIFNAME) return -EOPNOTSUPP;
    struct ifreq r;
    if (copy_from_user(&r, (void *)(uintptr_t)arg, sizeof(r))) return -EFAULT;
    netdev_t *d = ifr_dev(ns, &r);
    if (!d) return -ENODEV;
    if (cmd == SIOCSIFNAME) {
        r.u.ifru_newname[IFNAMSIZ - 1] = '\0';
        return net_rename(d, r.u.ifru_newname);
    }
    if (cmd == SIOCSIFMTU) {
        if (r.u.ifru_mtu < 1280 || r.u.ifru_mtu > 1500) return -EINVAL;
        d->mtu = (uint16_t)r.u.ifru_mtu;
        return 0;
    }
    if (r.u.ifru_addr.sin_family != AF_INET) return -EINVAL;
    uint32_t a = ntohl(r.u.ifru_addr.sin_addr);
    if (cmd == SIOCSIFNETMASK) {
        if (a & (~a >> 1)) return -EINVAL;           /* not a run of ones from the top */
        d->mask = a;
    } else {
        /* Linux devinet_ioctl: a new address takes its class's mask (A /8,
         * B /16, C /24) until SIOCSIFNETMASK says otherwise; 0.0.0.0 removes it */
        return net_addr4_set(d, a, (a >> 31) == 0 ? 0xff000000u : (a >> 30) == 2 ? 0xffff0000u : 0xffffff00u);
    }
    return route4_sync_dev(d);
}

/* SIOCSARP / SIOCGARP / SIOCDARP (arp(7)): dnsmasq names a DHCP client's card with
 * the address it is about to give, since the client does not answer for it yet.
 * No device named: the one the route to the address goes through. Entries that
 * answer for others (ATF_PUBL) are not there. */
#define SIOCDARP 0x8953
#define SIOCGARP 0x8954
#define SIOCSARP 0x8955
#define ATF_COM_   0x02
#define ATF_PERM_  0x04
#define ATF_PUBL_  0x08
#define ATF_NETMASK_ 0x20
#define ATF_DONTPUB_ 0x40
static int sock_ioctl_arp(net_namespace_t *ns, uint32_t cmd, uint64_t arg)
{
    struct {
        struct { uint16_t family, port; uint32_t addr; uint8_t pad[8]; } pa;
        struct { uint16_t family; uint8_t data[14]; } ha;
        int32_t flags;
        uint8_t netmask[16];
        char dev[16];
    } q;
    if (cmd != SIOCGARP && !net_admin_ok(ns)) return -EPERM;
    if (copy_from_user(&q, (void *)(uintptr_t)arg, sizeof q)) return -EFAULT;
    if (q.pa.family != AF_INET) return -EPFNOSUPPORT;
    if (q.flags & ATF_PUBL_) return -EOPNOTSUPP;
    if (q.flags & (ATF_NETMASK_ | ATF_DONTPUB_)) return -EINVAL;
    uint32_t ip = ntohl(q.pa.addr);
    netdev_t *d = NULL;
    q.dev[15] = '\0';
    if (q.dev[0]) {
        if (!(d = net_dev_by_name(ns, q.dev))) return -ENODEV;
    } else {
        d = net_route_dev(ns, ip, NULL);
        if (!d || netdev_is_loopback(d)) return -ENXIO;
    }
    if (cmd == SIOCDARP) return arp_del(d, ip) ? -ENXIO : 0;
    if (cmd == SIOCGARP) {
        int perm = 0;
        memset(&q.ha, 0, sizeof q.ha);
        if (arp_get(d, ip, q.ha.data, &perm)) return -ENXIO;
        q.ha.family = ARPHRD_ETHER;
        q.flags = ATF_COM_ | (perm ? ATF_PERM_ : 0);
        memset(q.dev, 0, sizeof q.dev);
        memcpy(q.dev, d->name, strlen(d->name));
        return copy_to_user((void *)(uintptr_t)arg, &q, sizeof q) ? -EFAULT : 0;
    }
    if (netdev_is_loopback(d) || q.ha.family != ARPHRD_ETHER) return -EINVAL;
    arp_set(d, ip, q.ha.data, !!(q.flags & ATF_PERM_));
    return 0;
}

/* SIOCADDRT / SIOCDELRT: busybox and net-tools `route add|del`. struct rtentry
 * in the caller's longs and pointers (so mips32 and x86_64 alike). */
#define SIOCADDRT 0x890B
#define SIOCDELRT 0x890C
#define RTF_UP_      0x0001
#define RTF_GATEWAY_ 0x0002
#define RTF_HOST_    0x0004
struct rtentry_abi {
    unsigned long   rt_pad1;
    sockaddr_in_t   rt_dst, rt_gateway, rt_genmask;
    unsigned short  rt_flags;
    short           rt_pad2;
    unsigned long   rt_pad3;
    void           *rt_pad4;
    short           rt_metric;   /* the route's metric + 1; 0 = none given */
    char           *rt_dev;
    unsigned long   rt_mtu, rt_window;
    unsigned short  rt_irtt;
};
_Static_assert(sizeof(struct rtentry_abi) == (sizeof(long) == 8 ? 120 : 84),
               "struct rtentry must match the user ABI");

static int sock_ioctl_rt(net_namespace_t *ns, uint32_t cmd, uint64_t arg)
{
    if (!net_admin_ok(ns)) return -EPERM;
    struct rtentry_abi e;
    if (copy_from_user(&e, (void *)(uintptr_t)arg, sizeof(e))) return -EFAULT;
    if (e.rt_dst.sin_family != AF_INET) return -EAFNOSUPPORT;
    route4_t r;
    memset(&r, 0, sizeof(r));
    r.mask = (e.rt_flags & RTF_HOST_) ? 0xffffffffu : ntohl(e.rt_genmask.sin_addr);
    if (r.mask & (~r.mask >> 1)) return -EINVAL;             /* not a run of ones */
    r.dst = ntohl(e.rt_dst.sin_addr) & r.mask;
    if (e.rt_flags & RTF_GATEWAY_) {
        if (e.rt_gateway.sin_family != AF_INET) return -EINVAL;
        r.gw = ntohl(e.rt_gateway.sin_addr);
    }
    if (e.rt_metric > 0) r.metric = (uint32_t)(e.rt_metric - 1);
    r.proto = 3;   /* RTPROT_BOOT, as Linux records an ioctl route */
    if (e.rt_dev) {
        char name[16];
        long n = strncpy_from_user(name, e.rt_dev, sizeof(name));
        if (n < 0) return -EFAULT;
        if (n >= (long)sizeof(name)) return -ENODEV;
        if (!(r.dev = net_dev_by_name(ns, name))) return -ENODEV;
    }
    if (cmd == SIOCDELRT) return route4_del(ns, &r, NULL);
    return route4_add_user(ns, &r, 0, RT_ADD);
}

static int sock_ioctl_ifreq(net_namespace_t *ns, uint32_t cmd, uint64_t arg)
{
    struct ifreq r;
    if (copy_from_user(&r, (void *)(uintptr_t)arg, sizeof(r))) return -EFAULT;
    netdev_t *d = ifr_dev(ns, &r);
    if (!d) return -ENODEV;
    switch (cmd) {
    case SIOCGIFADDR: {
        if (!d->ip) return -EADDRNOTAVAIL;   /* no IPv4 address, as Linux says */
        memset(&r.u, 0, sizeof(r.u));
        r.u.ifru_addr.sin_family = AF_INET;
        r.u.ifru_addr.sin_addr   = htonl(d->ip);
        break;
    }
    case SIOCGIFNETMASK: {
        if (!d->ip) return -EADDRNOTAVAIL;
        memset(&r.u, 0, sizeof(r.u));
        r.u.ifru_addr.sin_family = AF_INET;
        r.u.ifru_addr.sin_addr   = htonl(d->mask);
        break;
    }
    case SIOCGIFBRDADDR: {
        /* the subnet's broadcast, from the address and mask as Linux sets it
         * on SIOCSIFADDR/SIOCSIFNETMASK; none on a device that has no
         * broadcast (loopback). It was not answered: ifconfig said
         * "Bcast:[NONE SET]" on the modem. */
        memset(&r.u, 0, sizeof(r.u));
        r.u.ifru_addr.sin_family = AF_INET;
        if ((ifr_flags(d) & IFF_BROADCAST) && d->ip)
            r.u.ifru_addr.sin_addr = htonl(d->ip | ~d->mask);
        break;
    }
    case SIOCGIFFLAGS:
        memset(&r.u, 0, sizeof(r.u));
        r.u.ifru_flags = ifr_flags(d);
        break;
    case SIOCGIFMTU:
        memset(&r.u, 0, sizeof(r.u));
        r.u.ifru_mtu = (int)netdev_mtu(d);
        break;
    case SIOCGIFINDEX:
        memset(&r.u, 0, sizeof(r.u));
        r.u.ifru_ifindex = net_ifindex(d);
        break;
    case SIOCGIFTXQLEN:
        memset(&r.u, 0, sizeof(r.u));   /* no queueing discipline: qlen stays 0 */
        break;
    case SIOCSIFFLAGS:
        /* only IFF_UP acts; the other bits describe the device, they are not
         * switches here. CAP_NET_ADMIN over the namespace: this cuts or
         * restores a network (a user namespace's root has its own netns'). */
        if (!net_admin_ok(ns)) return -EPERM;
        return net_set_admin_up(d, (r.u.ifru_flags & IFF_UP) != 0);
    case SIOCGIFHWADDR:
        memset(&r.u, 0, sizeof(r.u));
        r.u.ifru_hwaddr.sa_family =
            netdev_is_loopback(d) ? ARPHRD_LOOPBACK : ARPHRD_ETHER;
        memcpy(r.u.ifru_hwaddr.sa_data, d->mac, 6);
        break;
    default:
        return -ENOTTY;
    }
    if (copy_to_user((void *)(uintptr_t)arg, &r, sizeof(r))) return -EFAULT;
    return 0;
}

/* SIOCGIFCONF: fill the caller's buffer with one struct ifreq (name + IPv4
 * addr) per interface, and report the byte count actually used. */
static int sock_ioctl_ifconf(net_namespace_t *ns, uint64_t arg)
{
    struct ifconf c;
    if (copy_from_user(&c, (void *)(uintptr_t)arg, sizeof(c))) return -EFAULT;
    struct ifreq *ureq = c.u.ifcu_req;
    int cap   = (int)(c.ifc_len / (int)sizeof(struct ifreq));
    int used  = 0;
    for (int i = 0; ; i++) {
        netdev_t *d = net_dev_in(ns, i);
        if (!d) break;
        if (ureq) {                       /* NULL buffer → just size the request */
            if (used >= cap) break;
            struct ifreq r;
            memset(&r, 0, sizeof(r));
            int n = (int)strlen(d->name);
            if (n > IFNAMSIZ - 1) n = IFNAMSIZ - 1;
            memcpy(r.ifr_name, d->name, (size_t)n);
            r.u.ifru_addr.sin_family = AF_INET;
            r.u.ifru_addr.sin_addr   = htonl(d->ip);
            if (copy_to_user(&ureq[used], &r, sizeof(r))) return -EFAULT;
        }
        used++;
    }
    c.ifc_len = used * (int)sizeof(struct ifreq);
    if (copy_to_user((void *)(uintptr_t)arg, &c, sizeof(c))) return -EFAULT;
    return 0;
}

/* SIOCGIFNAME: the name of the device with ifr_ifindex in the caller's
 * namespace, ENODEV for none. glibc's if_indextoname and NetworkManager ask it
 * before every ethtool call: without it NetworkManager took carrier
 * detection as unsupported even with ETHTOOL_GLINK answered. */
static int sock_ioctl_ifname(net_namespace_t *ns, uint64_t arg)
{
    struct ifreq r;
    if (copy_from_user(&r, (void *)(uintptr_t)arg, sizeof(r))) return -EFAULT;
    int idx = r.u.ifru_ifindex;
    netdev_t *d = net_dev_by_index(ns, idx);
    if (!d) return -ENODEV;
    memset(r.ifr_name, 0, IFNAMSIZ);
    strncpy(r.ifr_name, d->name, IFNAMSIZ - 1);
    return copy_to_user((void *)(uintptr_t)arg, &r, sizeof(r)) ? -EFAULT : 0;
}

/* SIOCETHTOOL.
 * GLINK: whether the device has a carrier, as every Linux driver answers through
 * ethtool_op_get_link. Network managers ask it to learn whether carrier detection
 * works at all: when it fails they take the carrier as always on, so
 * NetworkManager ran DHCP on an unassociated wlan0 and held the boot in
 * NetworkManager-wait-online. A device without a carrier watcher always has a
 * carrier.
 * GDRVINFO: the driver and the place on the bus, for a device of a bus; udev's
 * .link files and netplan can pick a card by its driver.
 * GPERMADDR: the address the hardware came with, zeroes where it has none.
 * Commands a driver lacks get EOPNOTSUPP, Linux's answer, which libpcap takes as
 * "not offered". */
#define ETHTOOL_GDRVINFO_  0x00000003u
#define ETHTOOL_GLINK_     0x0000000au
#define ETHTOOL_GPERMADDR_ 0x00000020u
#define ETOOSMALL_         525          /* Linux's own number, no errno.h name in user space */
struct ethtool_drvinfo_abi {
    uint32_t cmd;
    char     driver[32], version[32], fw_version[32], bus_info[32], erom_version[32], reserved2[12];
    uint32_t n_priv_flags, n_stats, testinfo_len, eedump_len, regdump_len;
};
_Static_assert(sizeof(struct ethtool_drvinfo_abi) == 196, "struct ethtool_drvinfo must match the user ABI");

static int ethtool_drvinfo(const netdev_t *d, void *ubuf)
{
    int bdf = d->sysfs_pci - 1;
    if (bdf < 0) return -EOPNOTSUPP;
    const char *drv = d->driver;
    if (!drv) drv = pci_func_driver(pci_func_index((uint8_t)(bdf >> 8), (uint8_t)((bdf >> 3) & 31), (uint8_t)(bdf & 7)));
    if (!drv) return -EOPNOTSUPP;
    struct ethtool_drvinfo_abi i = { .cmd = ETHTOOL_GDRVINFO_ };
    char path[256];
    int n = sysfs_pci_devpath(bdf, path, sizeof path);
    strncpy(i.driver, drv, sizeof(i.driver) - 1);
    strncpy(i.version, ranix_uts_release(), sizeof(i.version) - 1);
    if (n > 12) memcpy(i.bus_info, path + n - 12, 12);   /* "0000:00:03.0", the last directory */
    return copy_to_user(ubuf, &i, sizeof(i)) ? -EFAULT : 0;
}

static int sock_ioctl_ethtool(net_namespace_t *ns, uint64_t arg)
{
    struct ifreq r;
    if (copy_from_user(&r, (void *)(uintptr_t)arg, sizeof(r))) return -EFAULT;
    netdev_t *d = ifr_dev(ns, &r);
    if (!d) return -ENODEV;
    uint32_t v[2];   /* struct ethtool_value: cmd, data; ethtool_perm_addr: cmd, size */
    char *u = r.u.ifru_data;
    if (copy_from_user(v, u, sizeof(uint32_t))) return -EFAULT;
    switch (v[0]) {
    case ETHTOOL_GDRVINFO_:
        return ethtool_drvinfo(d, u);
    case ETHTOOL_GLINK_:
        v[1] = (uint32_t)(d->link_up || !d->link_check);
        return copy_to_user(u, v, sizeof(v)) ? -EFAULT : 0;
    case ETHTOOL_GPERMADDR_:
        if (copy_from_user(v, u, sizeof(v))) return -EFAULT;
        if (v[1] < sizeof(d->perm_mac)) return -ETOOSMALL_;
        v[1] = sizeof(d->perm_mac);
        return copy_to_user(u, v, sizeof(v)) || copy_to_user(u + sizeof(v), d->perm_mac, sizeof(d->perm_mac)) ? -EFAULT : 0;
    default:
        return -EOPNOTSUPP;
    }
}

static int sock_ioctl_vfs(vfs_file_t *file, uint32_t cmd, uint64_t arg)
{
    socket_t *s = (socket_t *)file->inode->priv;
    if (!s) return -EBADF;
    switch (cmd) {
    case SIOCGIFADDR: case SIOCGIFNETMASK: case SIOCGIFFLAGS: case SIOCGIFBRDADDR:
    case SIOCGIFMTU:  case SIOCGIFINDEX:   case SIOCGIFHWADDR:
    case SIOCGIFTXQLEN: case SIOCSIFFLAGS:
        return sock_ioctl_ifreq(s->net_ns, cmd, arg);
    case SIOCSIFADDR: case SIOCSIFNETMASK: case SIOCSIFMTU:
    case SIOCSIFNAME:  case SIOCSIFHWADDR: case SIOCSIFTXQLEN:
        return sock_ioctl_ifset(s->net_ns, cmd, arg);
    case SIOCGIFCONF:
        return sock_ioctl_ifconf(s->net_ns, arg);
    case SIOCSARP: case SIOCGARP: case SIOCDARP:
        return sock_ioctl_arp(s->net_ns, cmd, arg);
    case SIOCADDRT: case SIOCDELRT:
        return sock_ioctl_rt(s->net_ns, cmd, arg);
    case SIOCGIFNAME:
        return sock_ioctl_ifname(s->net_ns, arg);
    case 0x8946:   /* SIOCETHTOOL */
        return sock_ioctl_ethtool(s->net_ns, arg);
    case FIONREAD: {   /* Linux SIOCINQ: a stream's (and seqpacket's) queue, a datagram's next */
        if (s->type == SOCK_STREAM && s->tcp_state == TCP_LISTEN) return -EINVAL;
        int all = s->type == SOCK_STREAM || s->unix_seqpacket;
        int navail = 0;
        uint64_t f = spin_lock_irq(&s->recv_lock);
        for (skb_t *skb = s->recv_head; skb; skb = skb->next) {
            navail += skb->len;
            if (!all) break;
        }
        spin_unlock_irq(&s->recv_lock, f);
        return copy_to_user((void *)(uintptr_t)arg, &navail, sizeof(navail)) ? -14 : 0;
    }
    case SIOCOUTQ: case SIOCOUTQNSD: {
        int n = 0;
        if (s->domain == AF_UNIX) {
            if (cmd == SIOCOUTQNSD) return -ENOTTY;
            /* what this end sent that its peer has not read yet (Linux counts
             * the send buffer it holds, which the reader frees) */
            socket_t *peer = s->tcp_state == TCP_LISTEN ? NULL : s->unix_peer;
            if (peer) {
                uint64_t f = spin_lock_irq(&peer->recv_lock);
                for (skb_t *skb = peer->recv_head; skb; skb = skb->next) n += skb->len;
                spin_unlock_irq(&peer->recv_lock, f);
            }
        } else if (s->type == SOCK_STREAM && s->domain != AF_PACKET && s->domain != AF_NETLINK) {
            /* TCP: sent and not acked (SIOCOUTQ); nothing waits unsent here */
            if (s->tcp_state == TCP_LISTEN) return -EINVAL;
            if (cmd == SIOCOUTQ && s->tcp_state != TCP_CLOSED &&
                s->tcp_state != TCP_SYN_SENT && s->tcp_state != TCP_SYN_RECV)
                n = (int)(s->snd_nxt - s->snd_una);
        } else if (cmd == SIOCOUTQNSD) {
            return -ENOTTY;
        }
        /* a datagram goes out at once: 0 */
        return copy_to_user((void *)(uintptr_t)arg, &n, sizeof(n)) ? -14 : 0;
    }
    default:
        return -ENOTTY;
    }
}


/* mmap of a packet socket: its PACKET_RX_RING, a page at a time, each held by
 * the mapping (munmap frees it, the ring's own goes with the socket) */
static uint64_t sock_mmap_vfs(vfs_file_t *f, off_t off)
{
    socket_t *s = (socket_t *)f->inode->priv;
    if (!s || s->domain != AF_PACKET || off < 0) return 0;
    return packet_ring_mmap(s, (uint64_t)off);
}

static vfs_fops_t sock_fops = {
    .takes_async = 1,
    .mmap  = sock_mmap_vfs,
    .mmap_cacheable = 1,
    .read  = sock_read_vfs,
    .write = sock_write_vfs,
    .close = sock_close_vfs,
    .poll  = sock_poll_vfs,
    .poll_src = sock_poll_src,
    .ioctl = sock_ioctl_vfs,
};

int vfs_file_is_socket(vfs_file_t *f)
{
    return f->inode && f->inode->fops == &sock_fops;
}

int vfs_file_takes_messages(vfs_file_t *f)
{
    const socket_t *s = vfs_file_is_socket(f) ? (const socket_t *)f->inode->priv : NULL;
    return s && s->type != SOCK_STREAM;
}

/* The socket of a file a call holds (FDGET); NULL: no file, or not a socket's */
static socket_t *file_sock(const vfs_file_t *f)
{
    return f && f->inode && f->inode->fops == &sock_fops ? (socket_t *)f->inode->priv : NULL;
}

/* The errno for a file that file_sock refused */
static long sock_fd_err(const vfs_file_t *f)
{
    return f ? -ENOTSOCK : -EBADF;
}

/* Fill a user sockaddr: at most the caller's *klen bytes, and *klen becomes the
 * full size, so a short buffer is not overrun and the caller sees truncation. */
/* The caller's address, exactly addrlen bytes of it, into a zeroed kernel
 * buffer (Linux move_addr_to_kernel). Nothing past addrlen is read: the user
 * may end the address at the last byte of a page. */
static long sock_addr_in(uint8_t ka[SOCK_ADDR_MAX], const void *uaddr, uint32_t addrlen)
{
    if (addrlen > SOCK_ADDR_MAX) return -EINVAL;
    memset(ka, 0, SOCK_ADDR_MAX);
    if (addrlen && copy_from_user(ka, uaddr, addrlen) != 0) return -EFAULT;
    return 0;
}

static long sock_name_put(void *uaddr, const void *sa, uint32_t sz, uint32_t *klen)
{
    uint32_t n = *klen < sz ? *klen : sz;
    *klen = sz;
    return n && copy_to_user(uaddr, sa, n) != 0 ? -14 : 0;
}

/* The same for a user length pointer. */
static long sock_name_put_u(void *uaddr, const void *sa, uint32_t sz, uint32_t *ulen)
{
    uint32_t l;
    if (!ulen) return -EFAULT;
    if (copy_from_user(&l, ulen, sizeof(l)) != 0) return -EFAULT;
    if ((int)l < 0) return -EINVAL;
    if (sock_name_put(uaddr, sa, sz, &l) != 0) return -EFAULT;
    return copy_to_user(ulen, &l, sizeof(l)) ? -14 : 0;
}

static int sock_to_fd(socket_t *s, int sflags)
{
    vfs_inode_t *in = kmalloc(sizeof(*in));
    if (!in) return -ENOMEM;
    memset(in, 0, sizeof(*in));
    in->fops     = &sock_fops;
    in->priv     = s;
    in->refcount = 1;
    /* fstat() of a socket says so (S_IFSOCK), with an inode number of its own */
    static volatile uint32_t sock_ino = 0;
    in->mode     = 0140000 | 0777;
    in->nlink    = 1;
    in->ino      = 0x50000000ULL + atomic_fetch_add32(&sock_ino, 1);

    vfs_file_t *f = kmalloc(sizeof(*f));
    if (!f) { kfree(in); return -ENOMEM; }
    memset(f, 0, sizeof(*f));
    f->flags    = O_RDWR | (sflags & SOCK_NONBLOCK ? O_NONBLOCK : 0);   /* fdopen(3) asks F_GETFL which way it is open */

    int fd = fd_alloc_own(f, in, sflags & SOCK_CLOEXEC);
    if (fd < 0) { kfree(f); kfree(in); }
    return fd;
}

/* ── AF_UNIX path registry ───────────────────────────────── */
/*
 * Handles both filesystem paths (sun_path[0] != '\0') and abstract
 * namespace sockets (sun_path[0] == '\0', name in sun_path[1..len-1]).
 * pathlen is the number of bytes in path[] that identify the socket.
 */

static spinlock_t unix_reg_lock = SPINLOCK_INIT;

/* The registry holds names, not inodes: nothing on the way to a socket would
 * otherwise be asked. An abstract name has no way to be asked about. */
/* connect: like open for writing, the socket file's mode decides who may
 * talk to it (fs_permission, as for any file). No file there: the registry answers. */
static int unix_may_connect(const char *kp)
{
    vfs_stat_t vs = {0};
    if (vfs_stat(kp, &vs) != 0 || (vs.mode & 0170000) != 0140000) return 0;
    fs_cred_t c;
    fs_cred_task(task_current(), &c);
    vfs_dentry_t *d = vs.has_acl ? vfs_dentry_resolve(kp) : NULL;
    if (d && d->inode) return vfs_inode_permission(&c, d->inode, FS_MAY_WRITE);
    return fs_permission(&c, vs.mode, vs.uid, vs.gid, FS_MAY_WRITE);
}

/* The caller's sockaddr_un, addrlen bytes of it at most and zeros after them */
static int unix_addr_in(unix_addr_t *su, const void *addr, uint32_t addrlen, int kind)
{
    memset(su, 0, sizeof(*su));
    return copy_from_buf(su, addr, addrlen < sizeof(sockaddr_un_t) ? addrlen : sizeof(sockaddr_un_t), kind) ? -EFAULT : 0;
}

/* The path su names, as given, for the walk: kp has PATH_MAX bytes */
static int unix_path_walk(const unix_addr_t *su, char *kp)
{
    size_t n = 0;
    while (n < UNIX_NAME_MAX - 1 && su->sun_path[n]) n++;
    memcpy(kp, su->sun_path, n);
    kp[n] = '\0';
    return vfs_path_given(kp);
}

static int unix_path_reachable(char *kp, int connecting)
{
    int end = path_end_trim(kp);
    int r = vfs_path_searchable(kp);
    /* bind: a name that ends in "/", "." or ".." is taken or cannot be made */
    if (!r && !connecting && end) {
        vfs_stat_t vs = {0};
        r = vfs_lstat(kp, &vs) == 0 ? -EADDRINUSE : -ENOENT;
    }
    if (!r && connecting) {
        /* no file by that name: ENOENT, as Linux's unix_find_bsd; refused is
         * for a name that is there with nobody listening (asyncio tells the
         * two apart: test_create_unix_connection_pathlike) */
        vfs_stat_t vs = {0};
        r = vfs_stat(kp, &vs) != 0 ? -ENOENT : end && !S_ISDIR(vs.mode) ? -ENOTDIR : unix_may_connect(kp);
    }
    return r;
}

/* The name a pathname socket goes by, for people: a relative one under the cwd's
 * name. Too long for that: as given. Fills sun_path, returns its length. */
static int unix_path_key(unix_addr_t *su)
{
    int slen = 0;
    while (slen < UNIX_NAME_MAX - 1 && su->sun_path[slen]) slen++;
    if (su->sun_path[0] != '/') {
        fs_path_t *held = fs_cwd_get(task_current()->fs);
        const char *cwd = held->s;
        int n = (int)strlen(cwd);
        int sep = n && cwd[n - 1] != '/';
        if (n + sep + slen < UNIX_NAME_MAX) {
            memmove(su->sun_path + n + sep, su->sun_path, (size_t)slen);
            memcpy(su->sun_path, cwd, (size_t)n);
            if (sep) su->sun_path[n] = '/';
            slen += n + sep;
            su->sun_path[slen] = '\0';
        }
        fs_path_put(held);
    }
    return slen + 1;
}

/* What a lookup matches: a pathname socket by its file, as Linux's
 * unix_find_bsd (the path may go through symlinks or another mount of the same
 * directory); an abstract name, or a path whose file cannot be read, by bytes. */
typedef struct { const char *path; int pathlen; uint32_t sdev; uint64_t ino; } unix_key_t;

/* path: the socket's name; kp: a pathname socket's path as the walk takes it */
static unix_key_t unix_key(const char *path, int pathlen, const char *kp)
{
    unix_key_t k = { path, pathlen, 0, 0 };
    vfs_stat_t vs = {0};
    if (path[0] && vfs_stat(kp, &vs) == 0 && (vs.mode & 0170000) == 0140000) {
        k.sdev = vs.sdev;
        k.ino = vs.ino;
    }
    return k;
}

/* Whose table holds a name: a pathname socket is a file, reached from any
 * network namespace that sees the file, as Linux's unix_find_bsd; only an
 * abstract name belongs to the namespace. Kept per namespace, a service with
 * PrivateNetwork=yes could not reach /run/dbus/system_bus_socket: polkit,
 * hostnamed and every unit so sandboxed failed (Casper, 12-19). */
static net_namespace_t *unix_reg_ns(net_namespace_t *ns, const char *path)
{
    return path[0] ? &init_net_ns : ns;
}

static unix_bind_t *unix_reg_entry_locked(net_namespace_t *ns, const unix_key_t *k)
{
    ns = unix_reg_ns(ns, k->path);
    unix_bind_t *unix_reg = ns->unix_reg;
    for (int i = 0; i < ns->unix_reg_cap; i++) {
        unix_bind_t *b = &unix_reg[i];
        if (!b->sock || !b->pathlen) continue;
        if (k->ino && b->ino) {
            if (b->ino == k->ino && b->sdev == k->sdev) return b;
            continue;
        }
        if (b->pathlen == k->pathlen && memcmp(b->path, k->path, (size_t)k->pathlen) == 0)
            return b;
    }
    return NULL;
}

static socket_t *unix_reg_find_locked(net_namespace_t *ns, const unix_key_t *k)
{
    unix_bind_t *b = unix_reg_entry_locked(ns, k);
    return b ? b->sock : NULL;
}

/* The socket a datagram name is bound to, held (sock_put); NULL with *err set:
 * nobody there ECONNREFUSED; a stream or seqpacket socket EPROTOTYPE on a path,
 * ECONNREFUSED on an abstract name (Linux looks those up by type). */
static socket_t *unix_dgram_target(socket_t *s, const unix_key_t *k, int *err)
{
    uint64_t rf = spin_lock_irq(&unix_reg_lock);
    socket_t *t = unix_reg_find_locked(s->net_ns, k);
    if (!t) *err = -ECONNREFUSED;
    else if (t->type != SOCK_DGRAM || t->unix_seqpacket) { *err = k->path[0] ? -EPROTOTYPE : -ECONNREFUSED; t = NULL; }
    else sock_hold(t);
    spin_unlock_irq(&unix_reg_lock, rf);
    return t;
}

/* The key of the socket su names to a connect or a send: the abstract name's bytes,
 * or the file the path leads to, which must be reachable and writable. su goes on
 * holding the key's name. */
static int unix_peer_key(unix_addr_t *su, uint32_t addrlen, unix_key_t *k)
{
    if (addrlen <= sizeof(su->sun_family) || su->sun_family != AF_UNIX) return -EINVAL;
    if (su->sun_path[0] == '\0') {
        *k = (unix_key_t){ su->sun_path, (int)addrlen - 2, 0, 0 };
        return k->pathlen > 108 ? -EINVAL : 0;   /* all of sun_path */
    }
    PATHBUF(kp);
    int r = kp ? unix_path_walk(su, kp) : -ENOMEM;
    if (!r) r = unix_path_reachable(kp, 1);
    if (!r) *k = unix_key(su->sun_path, unix_path_key(su), kp);
    return r;
}

/* What s is connect()ed to by name; -ENOTCONN */
static int unix_dst_key(const socket_t *s, unix_key_t *k)
{
    *k = (unix_key_t){ s->unix_dst, s->unix_dst_len, s->unix_dst_sdev, s->unix_dst_ino };
    return s->unix_dst_len ? 0 : -ENOTCONN;
}

/* SCM_RIGHTS over a datagram sent by name: to msg_name, else the connect()ed
 * name, else ENOTCONN. Ranix passed files only to a peer, so sendmsg with a
 * name and rights was EPIPE (LTP sendmsg01 "rights passing"). */
static int unix_scm_by_name(socket_t *s, const void *uname, uint32_t namelen, const uint8_t *kb, size_t len,
                            void **files, int nf)
{
    unix_addr_t su;
    unix_key_t k;
    int named = uname && namelen;
    if (named && unix_addr_in(&su, uname, namelen, BUF_USER)) return -EFAULT;
    int err = named ? unix_peer_key(&su, namelen, &k) : unix_dst_key(s, &k);
    if (err) return err;
    socket_t *t = unix_dgram_target(s, &k, &err);
    if (!t) return err;
    int r = unix_send_scm_to(s, t, kb, (uint16_t)len, files, nf);
    sock_put(t);
    return r;
}

/* An AF_UNIX datagram by name, as Linux unix_dgram_sendmsg: to the address
 * given (ka), else to the one connect() named, else ENOTCONN. Ranix took
 * datagrams only between a socketpair or a listener's accepted pair, so a
 * client could neither sendto() a bound socket nor connect() to one (LTP
 * bind05: ECONNREFUSED; sd_notify, syslog clients). */
static long unix_dgram_user(socket_t *s, const void *buf, size_t len, int nonblock, int kind,
                            const uint8_t *ka, uint32_t addrlen)
{
    unix_addr_t su;
    unix_key_t k;
    if (ka && unix_addr_in(&su, ka, addrlen, BUF_KERNEL)) return -EFAULT;
    int err = ka ? unix_peer_key(&su, addrlen, &k) : unix_dst_key(s, &k);
    if (err) return err;
    if (len > UNIX_DGRAM_MAX) return -EMSGSIZE;
    uint8_t *kb = kmalloc(len ? len : 1);
    if (!kb) return -ENOMEM;
    if (len && copy_from_buf(kb, buf, len, kind) != 0) { kfree(kb); return -EFAULT; }
    socket_t *t = unix_dgram_target(s, &k, &err);
    long r = err;
    while (t) {
        r = unix_send_to(s, t, kb, (uint16_t)len);
        if (r == -EAGAIN && !nonblock) {   /* its queue is full */
            long w = unix_wait_room(&t->src, SOCK_ROOM, (r = unix_send_to(s, t, kb, (uint16_t)len)) != -EAGAIN);
            if (w) r = w;
        }
        /* The receiver may have closed meanwhile, its queue never to drain (LTP
         * sendmsg02's clients waited for ever). As Linux's restart: by name, look the
         * name up again (a socket bound there since takes it, none is ECONNREFUSED);
         * connect()ed, a peer gone is ECONNREFUSED. */
        int gone = r == -ECONNREFUSED && ka && t->unix_closed;
        sock_put(t);
        if (!gone) break;
        if (unix_addr_in(&su, ka, addrlen, BUF_KERNEL) || (err = unix_peer_key(&su, addrlen, &k))) t = NULL;
        else t = unix_dgram_target(s, &k, &err);
        if (!t) r = err;
    }
    kfree(kb);
    return r;
}

/* A free entry of ns's table, the table doubled when there is none (the new
 * one allocated with the lock dropped, swapped in under it). -1 only when
 * memory runs out. Caller holds unix_reg_lock, *f its flags. */
static int unix_reg_slot_locked(net_namespace_t *ns, uint64_t *f)
{
    for (;;) {
        for (int i = 0; i < ns->unix_reg_cap; i++)
            if (!ns->unix_reg[i].sock) return i;
        int cap = ns->unix_reg_cap;
        spin_unlock_irq(&unix_reg_lock, *f);
        unix_bind_t *bigger = kmalloc((size_t)cap * 2 * sizeof(unix_bind_t));
        *f = spin_lock_irq(&unix_reg_lock);
        if (!bigger) return -1;
        if (ns->unix_reg_cap != cap) {   /* another bind grew it meanwhile */
            spin_unlock_irq(&unix_reg_lock, *f);
            kfree(bigger);
            *f = spin_lock_irq(&unix_reg_lock);
            continue;
        }
        memcpy(bigger, ns->unix_reg, (size_t)cap * sizeof(unix_bind_t));
        memset(bigger + cap, 0, (size_t)cap * sizeof(unix_bind_t));
        unix_bind_t *old = ns->unix_reg;
        ns->unix_reg = bigger;
        ns->unix_reg_cap = cap * 2;
        if (old != init_unix_reg) {   /* the first namespace's first table is static */
            spin_unlock_irq(&unix_reg_lock, *f);
            kfree(old);
            *f = spin_lock_irq(&unix_reg_lock);
        }
    }
}

/* s takes a name. The name and the registry's entry for it come together, under
 * the lock: a socket has one of each however many bind()s on it run at once, and
 * an abstract name has one socket. (Two at once left two entries, and the close
 * took one: the other named a socket that was gone.) A path is its file's name,
 * and the caller made that file just now: a socket that would still answer to it
 * had a file with this inode number before, unlinked since. It keeps its entry
 * until it closes but answers to nothing more. The same path under another root
 * is another file, and keeps its socket. -EINVAL: s has a name; -EADDRINUSE:
 * another socket has this one. */
static int unix_reg_add(socket_t *s, const unix_key_t *key)
{
    const unix_key_t k = *key;
    net_namespace_t *ns = unix_reg_ns(s->net_ns, k.path);
    int file = k.path[0] != '\0';
    uint64_t f = spin_lock_irq(&unix_reg_lock);
    int slot = unix_reg_slot_locked(ns, &f);   /* may drop the lock: the checks come after it */
    int r = slot < 0 ? -ENOMEM                 /* there is no limit, only memory */
          : s->unix_path_len ? -EINVAL
          : !file && unix_reg_entry_locked(ns, &k) ? -EADDRINUSE : 0;
    if (!r) {
        for (unix_bind_t *b; file && (b = unix_reg_entry_locked(ns, &k)); b->pathlen = 0, b->ino = 0) {}
        unix_bind_t *b = &ns->unix_reg[slot];
        memcpy(b->path, k.path, (size_t)k.pathlen);
        b->pathlen = k.pathlen;
        b->sock    = s;
        b->sdev    = k.sdev;
        b->ino     = k.ino;
        s->unix_bound = 1;
        unix_name_set(s, k.path, k.pathlen);
    }
    spin_unlock_irq(&unix_reg_lock, f);
    return r;
}

static void unix_reg_remove(socket_t *s)
{
    uint64_t f = spin_lock_irq(&unix_reg_lock);
    /* its own namespace's table (an abstract name) or the shared one (a path) */
    net_namespace_t *tabs[2] = { s->net_ns, &init_net_ns };
    for (int t = 0; t < 2; t++) {
        if (t && tabs[1] == tabs[0]) break;
        unix_bind_t *unix_reg = tabs[t]->unix_reg;   /* under the lock: a bind may grow it */
        for (int i = 0; i < tabs[t]->unix_reg_cap; i++) {
            if (unix_reg[i].sock == s) {
                unix_reg[i].sock    = NULL;
                unix_reg[i].pathlen = 0;
                unix_reg[i].ino     = 0;
                spin_unlock_irq(&unix_reg_lock, f);
                return;
            }
        }
    }
    spin_unlock_irq(&unix_reg_lock, f);
}

/* struct sockaddr_ll */
typedef struct {
    uint16_t sll_family, sll_protocol;
    int32_t  sll_ifindex;
    uint16_t sll_hatype;
    uint8_t  sll_pkttype, sll_halen;
    uint8_t  sll_addr[8];
} sockaddr_ll_t;

static netdev_t *packet_dev(socket_t *s, int ifindex)
{
    return net_dev_by_index(s->net_ns, ifindex);
}

/* PACKET_VNET_HDR on send (Linux packet_snd_vnet_parse): a struct
 * virtio_net_hdr comes before the frame and is taken off. Offloads are not
 * done here: a segmentation (gso_type) or a checksum asked of the kernel
 * (flags) is EINVAL, as Linux 6.8 answers such a header on a plain frame. */
typedef struct {
    uint8_t  flags, gso_type;
    uint16_t hdr_len, gso_size, csum_start, csum_offset;
} __attribute__((packed)) vnet_hdr_t;

static long packet_vnet_take(const void *buf, size_t len, int kind)
{
    vnet_hdr_t vh;
    if (len < sizeof(vh)) return -EINVAL;
    if (copy_from_buf(&vh, buf, sizeof(vh), kind) != 0) return -EFAULT;
    if (vh.gso_type != 0 /* VIRTIO_NET_HDR_GSO_NONE */ || vh.flags) return -EINVAL;
    return 0;
}

/* AF_PACKET send: SOCK_RAW passes a whole frame, SOCK_DGRAM gets an Ethernet
 * header for sll_addr and sll_protocol. The interface is the address's or the
 * bound one; a frame the device cannot carry is EMSGSIZE. */
static long packet_sendto(socket_t *s, const void *buf, size_t len, const uint8_t *ka, uint32_t alen, int kind)
{
    sockaddr_ll_t a;
    memset(&a, 0, sizeof(a));
    if (ka) {
        if (alen < 12) return -EINVAL;
        memcpy(&a, ka, alen < sizeof(a) ? alen : sizeof(a));
        if (a.sll_family != AF_PACKET) return -EINVAL;
    }
    netdev_t *dev = packet_dev(s, a.sll_ifindex ? a.sll_ifindex : s->pk_ifindex);
    if (!dev) return ka && a.sll_ifindex ? -ENODEV : -ENXIO;
    size_t vlen = s->pk_vnet_hdr ? sizeof(vnet_hdr_t) : 0;
    if (vlen) {
        long vr = packet_vnet_take(buf, len, kind);
        if (vr) return vr;
        buf = (const uint8_t *)buf + vlen;
        len -= vlen;
    }
    size_t hdr = s->type == SOCK_DGRAM ? 14 : 0;
    if (s->type == SOCK_RAW && len < 14) return -EINVAL;
    if (len + hdr > netdev_mtu(dev) + 14 || len + hdr > SKB_DATA_MAX) return -EMSGSIZE;
    skb_t *skb;
    if (s->type == SOCK_DGRAM) {
        uint16_t proto = a.sll_protocol ? a.sll_protocol : s->pk_proto;
        skb = eth_alloc(dev, a.sll_addr, ntohs(proto));
        if (!skb) return -ENOMEM;
        uint8_t *d = skb->data + skb->len;   /* after the header eth_alloc pushed */
        if (copy_from_buf(d, buf, len, kind) != 0) { skb_free(skb); return -EFAULT; }
        skb->len = (uint16_t)(skb->len + len);
    } else {
        skb = skb_alloc();
        if (!skb) return -ENOMEM;
        if (copy_from_buf(skb->data, buf, len, kind) != 0) { skb_free(skb); return -EFAULT; }
        skb->len = (uint16_t)len;
    }
    int r = netdev_tx(dev, skb);
    return r < 0 ? r : (long)(len + vlen);
}

/* An INET protocol this socket type carries (Linux inet_create): a stream is
 * TCP, a datagram UDP or ICMP (ping), a raw socket names its protocol. */
static int inet_proto_ok(int domain, int type, int proto)
{
    int icmp = domain == AF_INET ? 1 /* IPPROTO_ICMP */ : 58 /* IPPROTO_ICMPV6 */;
    return type == SOCK_STREAM ? (proto == 0 || proto == 6 /* TCP */)
         : type == SOCK_DGRAM  ? (proto == 0 || proto == 17 /* UDP */ || proto == icmp)
         : proto > 0 && proto < 256;
}

/* An IPv4 address a socket may bind to, as Linux inet_bind with
 * ip_nonlocal_bind off: any, loopback (127/8, even before lo has an address,
 * as Linux), multicast, broadcast, or an address or subnet broadcast of a
 * device in this namespace. Ranix took any (LTP bind01: a non-local address
 * succeeded, EADDRNOTAVAIL is Linux's). */
static int ipv4_bindable(net_namespace_t *ns, uint32_t ip)
{
    if (ip == 0 || (ip >> 24) == 127 || (ip >> 28) == 0xE || ip == 0xFFFFFFFFu) return 1;
    for_each_netdev(d, ns)
        if (d->ip && (d->ip == ip || (d->mask && (d->ip | ~d->mask) == ip))) return 1;
    return 0;
}

/* IPv6's: any, multicast, or an address a device of this namespace holds
 * (::1 only while lo has it), as Linux inet6_bind's ipv6_chk_addr */
static int ipv6_bindable(net_namespace_t *ns, const in6_addr_t *a)
{
    return in6_is_unspec(a) || in6_is_mcast(a) || ipv6_addr_dev(ns, a) != NULL;
}

/* icmp(7): a ping socket is for who has a group in the namespace's ping_group_range. */
static int ping_group_ok(void)
{
    const uint32_t *r = current_net_ns()->ping_gid;
    process_t *p = task_current();
    if (p->egid >= r[0] && p->egid <= r[1]) return 1;
    for (int i = 0; i < p->ngroups; i++) if (p->groups[i] >= r[0] && p->groups[i] <= r[1]) return 1;
    return 0;
}

static long sys_socket(int domain, int type, int proto)
{
    int sflags = type & (SOCK_CLOEXEC | SOCK_NONBLOCK);
    type &= SOCK_TYPE_MASK;
    if (domain != AF_INET && domain != AF_INET6 && domain != AF_UNIX && domain != AF_NETLINK &&
        domain != AF_PACKET)
        return -EAFNOSUPPORT;
    if (domain == AF_PACKET) {   /* every frame on the wire: CAP_NET_RAW, as Linux */
        if (type != SOCK_RAW && type != SOCK_DGRAM) return -ESOCKTNOSUPPORT;
        if (!net_cap_ok(CAP_NET_RAW)) return -EPERM;
    }
    /* AF_UNIX SOCK_SEQPACKET: kept as SOCK_DGRAM, which keeps boundaries, marked
     * so listen, connect and accept treat it as a connection (socketpair did so
     * already; socket() said EINVAL and the desktop's control socket fell back) */
    int seqpacket = domain == AF_UNIX && type == 5 /* SOCK_SEQPACKET */;
    if (seqpacket) type = SOCK_DGRAM;
    if (type != SOCK_DGRAM && type != SOCK_STREAM && type != SOCK_RAW) return -EINVAL;
    if (domain == AF_NETLINK) {
        if (type == SOCK_STREAM) return -ESOCKTNOSUPPORT;
        if (proto != NETLINK_ROUTE && proto != NETLINK_KOBJECT_UEVENT && proto != 16 /* NETLINK_GENERIC */)
            return -EPROTONOSUPPORT;
    }
    if (domain == AF_UNIX && type == SOCK_RAW) return -ESOCKTNOSUPPORT;
    /* the protocol must be one this type carries, checked before any permission,
     * as Linux inet_create: a stream is TCP, a datagram UDP or ICMP (ping), a raw
     * socket names its protocol (0 is none). Anything else made a socket of the
     * type's own protocol (LTP socket01: TCP dgram, UDP stream succeeded) */
    if ((domain == AF_INET || domain == AF_INET6) && !inet_proto_ok(domain, type, proto)) return -EPROTONOSUPPORT;
    if ((proto == 1 || proto == IPPROTO_ICMPV6) && type == SOCK_DGRAM && domain != AF_UNIX && !ping_group_ok()) return -EACCES;
    /* a raw socket sees and forges traffic that is not the caller's: CAP_NET_RAW
     * over this network namespace, as Linux, so root of a user namespace may in
     * its own (LTP sendmsg03 via tst_setup_netns got EPERM) */
    if ((domain == AF_INET || domain == AF_INET6) && type == SOCK_RAW &&
        !net_cap_ok(CAP_NET_RAW)) return -1;
    socket_t *s = sock_alloc(domain, type, proto);
    if (!s) return -ENOMEM;
    if (domain == AF_PACKET) __atomic_fetch_add(&packet_socks, 1, __ATOMIC_RELAXED);   /* sock_put takes it back */
    if (sock_own(s) != 0) { sock_free(s); return -ENOMEM; }
    s->dev = net_default_dev(s->net_ns);
    s->unix_seqpacket = (uint8_t)seqpacket;
    if (domain == AF_PACKET) s->pk_proto = (uint16_t)proto;   /* the ethertype, network order */
    if (type == SOCK_RAW || domain == AF_NETLINK || domain == AF_PACKET) sock_register(s);
    int fd = sock_to_fd(s, sflags);
    if (fd < 0) { sock_free(s); return fd; }
    return fd;
}

/* Is port already taken by another socket of the same family+type, for the
 * address self is to have (ip6 in AF_INET6, ip in AF_INET)? Two sockets on
 * different addresses do not meet; no address stands for all of them. SO_REUSEADDR
 * (or SO_REUSEPORT on both ends) permits sharing it. */
static int ip_port_taken(socket_t *self, int domain, int type, uint16_t port,
                         uint32_t ip, const in6_addr_t *ip6)
{
    if (port == 0) return 0;
    int taken = 0;
    uint64_t f = spin_lock_irq(&gsock_lock);
    for (int i = 0; i < gsock_cap; i++) {
        socket_t *o = gsock[i];
        if (!o || o == self) continue;
        if (o->net_ns != self->net_ns) continue;
        if (o->domain != domain || o->type != type) continue;
        if (o->local_port != port) continue;
        if (domain == AF_INET6 ? !in6_is_unspec(ip6) && !in6_is_unspec(&o->local_ip6) && !in6_eq(ip6, &o->local_ip6)
                               : ip && o->local_ip && ip != o->local_ip) continue;
        if (o->orphan) continue;   /* the last of a closed connection holds nothing */
        /* both opted in: sharing allowed, except that SO_REUSEADDR does not
         * reach a listening TCP socket (Linux inet_csk_bind_conflict): a
         * second server on a port being served is EADDRINUSE, not a silent
         * second listener (asyncio's test_create_server_addr_in_use) */
        if (self->so_reuseaddr && o->so_reuseaddr &&
            !(type == SOCK_STREAM && o->tcp_state == TCP_LISTEN))
            continue;
        if (self->so_reuseport && o->so_reuseport)
            continue;
        taken = 1;
        break;
    }
    spin_unlock_irq(&gsock_lock, f);
    return taken;
}


/* A free ephemeral port for s (bind to port 0, listen() on a socket never
 * bound): the next one no other socket of this family and type holds, as
 * Linux's inet_csk_get_port picks one, not merely the next number. 0: none. */
static uint16_t free_port_for(socket_t *s, int domain, uint32_t ip, const in6_addr_t *ip6)
{
    for (int i = 0; i < 65536 - 49152; i++) {
        uint16_t p = alloc_port();
        if (!ip_port_taken(s, domain, s->type, p, ip, ip6)) return p;
    }
    return 0;
}

static uint16_t free_port(socket_t *s, int domain)
{
    return free_port_for(s, domain, s->local_ip, &s->local_ip6);
}

static long sys_bind(int fd, const void *uaddr, uint32_t addrlen)
{
    (void)addrlen;
    FDGET(f, fd);
    socket_t *s = file_sock(f.file);
    if (!s) return sock_fd_err(f.file);

    if (s->domain == AF_NETLINK) {
        sockaddr_nl_t a;
        if (addrlen < sizeof(a)) return -EINVAL;
        if (copy_from_user(&a, uaddr, sizeof(a)) != 0) return -EFAULT;
        if (a.nl_family != AF_NETLINK) return -EINVAL;
        return netlink_bind(s, a.nl_pid, a.nl_groups);
    }

    if (s->domain == AF_PACKET) {   /* sockaddr_ll: the interface and the ethertype */
        sockaddr_ll_t a;
        memset(&a, 0, sizeof(a));
        if (addrlen < 12) return -EINVAL;
        if (copy_from_user(&a, uaddr, addrlen < sizeof(a) ? addrlen : sizeof(a)) != 0) return -EFAULT;
        if (a.sll_family != AF_PACKET) return -EINVAL;
        if (a.sll_ifindex && !packet_dev(s, a.sll_ifindex)) return -ENODEV;
        s->pk_ifindex = a.sll_ifindex;
        if (a.sll_protocol) s->pk_proto = a.sll_protocol;
        return 0;
    }

    uint16_t family = 0;
    if (addrlen < sizeof(family)) return -EINVAL;
    if (copy_from_user(&family, uaddr, sizeof(family)) != 0) return -EFAULT;
    /* the two branches below store into different halves of socket_t */
    if ((family == AF_UNIX) != (s->domain == AF_UNIX)) return -EAFNOSUPPORT;
    if (family == AF_INET6 && s->domain != AF_INET6) return -EAFNOSUPPORT;

    if (family == AF_UNIX) {
        unix_addr_t su;
        if (unix_addr_in(&su, uaddr, addrlen, BUF_USER)) return -EFAULT;
        if (unix_name_len(s)) return -EINVAL;   /* one name for life (unix_reg_add decides between two at once) */
        if (su.sun_path[0] == '\0') {
            /* abstract namespace: name is sun_path[0..addrlen-3], includes \0 */
            unix_key_t k = { su.sun_path, (int)addrlen - 2, 0, 0 };
            if (k.pathlen <= 0 || k.pathlen > 108) return -EINVAL;   /* all of sun_path */
            return unix_reg_add(s, &k);
        }
        PATHBUF(kp);
        int r = kp ? unix_path_walk(&su, kp) : -ENOMEM;
        if (!r) r = unix_path_reachable(kp, 0);
        /* The name is a file, as on Linux, and making it is the bind's
         * permission check: no bind takes over an existing name (also not one
         * a closed socket left: EADDRINUSE until it is unlinked) or puts one
         * where the caller may not create a file (EACCES, ENOENT, EROFS). */
        if (!r) r = vfs_mknod(kp, 0140000 /* S_IFSOCK */ | (0777 & ~fs_umask_of((struct process *)task_current())), 0);
        if (r) return r == -EEXIST ? -EADDRINUSE : r;
        unix_key_t k = unix_key(su.sun_path, unix_path_key(&su), kp);
        r = unix_reg_add(s, &k);
        if (r) vfs_unlink(kp);
        return r;
    }

    if (s->local_port) return -EINVAL;   /* already bound */
    if (family == AF_INET6) {
        sockaddr_in6_t sa6;
        if (addrlen < sizeof(sa6)) return -EINVAL;
        if (copy_from_user(&sa6, uaddr, sizeof(sa6)) != 0) return -EFAULT;
        uint16_t port = ntohs(sa6.sin6_port);
        uint32_t v4;
        if (in6_v4mapped(&sa6.sin6_addr, &v4)) {        /* an IPv4 address after all */
            if (s->v6only) return -EADDRNOTAVAIL;
            if (port && port < 1024 && !capable_task(task_current(), CAP_NET_BIND_SERVICE)) return -EACCES;
            s->port_locked = port != 0;   /* a port asked for stays through a disconnect */
            if (!port && !(port = free_port_for(s, AF_INET, v4, NULL))) return -EADDRINUSE;
            if (ip_port_taken(s, AF_INET, s->type, port, v4, NULL)) return -EADDRINUSE;
            s->domain     = AF_INET;
            s->v4mapped   = 1;
            s->local_ip   = v4;
            s->addr_locked = v4 != 0;
            s->local_port = port;
            sock_register(s);
            return 0;
        }
        if (!s->ip_freebind && !ipv6_bindable(s->net_ns, &sa6.sin6_addr)) return -EADDRNOTAVAIL;
        if (port && port < 1024 && !capable_task(task_current(), CAP_NET_BIND_SERVICE)) return -EACCES;
        s->port_locked = port != 0;
        if (!port && !(port = free_port_for(s, AF_INET6, 0, &sa6.sin6_addr))) return -EADDRINUSE;   /* then listen() and getsockname() have one */
        if (ip_port_taken(s, AF_INET6, s->type, port, 0, &sa6.sin6_addr)) return -EADDRINUSE;
        s->local_ip6  = sa6.sin6_addr;
        s->addr_locked = !in6_is_unspec(&s->local_ip6);
        s->local_port = port;
        sock_register(s);
        return 0;
    }

    sockaddr_in_t sa;
    if (addrlen < sizeof(sa)) return -EINVAL;
    if (copy_from_user(&sa, uaddr, sizeof(sa)) != 0) return -EFAULT;
    if (!s->ip_freebind && !ipv4_bindable(s->net_ns, ntohl(sa.sin_addr))) return -EADDRNOTAVAIL;   /* first, as Linux */
    uint16_t port = ntohs(sa.sin_port);
    if (port && port < 1024 && !capable_task(task_current(), CAP_NET_BIND_SERVICE)) return -EACCES;
    s->port_locked = port != 0;
    uint32_t ip = ntohl(sa.sin_addr);
    if (!port && !(port = free_port_for(s, AF_INET, ip, NULL))) return -EADDRINUSE;
    if (ip_port_taken(s, AF_INET, s->type, port, ip, NULL)) return -EADDRINUSE;
    s->local_ip   = ip;
    s->addr_locked = ip != 0;
    s->local_port = port;
    sock_register(s);
    return 0;
}

/* connect() on a netlink socket: only the kernel (pid 0) can be the peer. */
static long connect_netlink(socket_t *s, const void *uaddr, uint32_t addrlen)
{
    sockaddr_nl_t a;
    if (addrlen < sizeof(a)) return -EINVAL;
    if (copy_from_user(&a, uaddr, sizeof(a)) != 0) return -EFAULT;
    if (a.nl_family != AF_NETLINK) return -EINVAL;
    if (a.nl_pid) return -ECONNREFUSED;
    if (a.nl_groups) return -EOPNOTSUPP;
    return netlink_bind(s, 0, s->nl_groups);
}

/* The caller's credentials as its AF_UNIX peer will see them, taken now
 * (Linux's init_peercred): connect, listen and socketpair keep them, and they
 * do not follow later setuid or setgroups calls. */
static void unix_cred_take(sock_cred_t *c)
{
    process_t *me = task_current();
    c->pid  = (int32_t)me->tgid;
    c->uid  = me->euid;
    c->gid  = me->egid;
    c->since = ino_serial_last();
    c->groups = groups_get(me);
}

/* connect() on a unix socket: make the server-side peer and queue it on the listener. */
static long connect_unix(socket_t *s, const void *uaddr, uint32_t addrlen, int nonblock)
{
    unix_addr_t su;
    if (unix_addr_in(&su, uaddr, addrlen, BUF_USER)) return -EFAULT;
    int dgram = s->type == SOCK_DGRAM && !s->unix_seqpacket;
    if (su.sun_family != AF_UNIX) {   /* names nobody: a datagram socket sends to none any more */
        if (!dgram) return -EINVAL;
        s->unix_dst_len = 0;
        s->unix_peer_left = 1;
        return 0;
    }
    if (s->unix_peer && !dgram) return -EISCONN;
    if (s->tcp_state == TCP_LISTEN) return -EINVAL;
    unix_key_t lk;
    int pr = unix_peer_key(&su, addrlen, &lk);
    if (pr) return pr;
    if (lk.pathlen <= 0) return -EINVAL;
    if (dgram) {   /* by name: only where send() goes, as Linux */
        int err = 0;
        socket_t *t = unix_dgram_target(s, &lk, &err);
        if (!t) return err;
        sock_put(t);
        memcpy(s->unix_dst, lk.path, (size_t)lk.pathlen);
        s->unix_dst_len  = (uint8_t)lk.pathlen;
        s->unix_dst_sdev = lk.sdev;
        s->unix_dst_ino  = lk.ino;
        s->unix_peer_left = 1;   /* a pair's end too: it sends there now */
        return 0;
    }

    /* allocate server-side peer socket */
    socket_t *peer = sock_alloc(AF_UNIX, s->type, 0);
    if (!peer) return -ENOMEM;
    if (sock_own(peer) != 0) { sock_free(peer); return -ENOMEM; }

    /* The listener is found under the registry lock, which its close takes to
     * unregister it, and is held for whatever is done past that lock. */
    uint64_t rf;
    socket_t *ls;
    for (;;) {
        rf = spin_lock_irq(&unix_reg_lock);
        ls = unix_reg_find_locked(s->net_ns, &lk);
        if (!ls || ls->tcp_state != TCP_LISTEN) {
            spin_unlock_irq(&unix_reg_lock, rf);
            sock_free(peer);
            return -ECONNREFUSED;
        }
        if (ls->type != s->type || ls->unix_seqpacket != s->unix_seqpacket) {   /* Linux: EPROTOTYPE */
            spin_unlock_irq(&unix_reg_lock, rf);
            sock_free(peer);
            return -EPROTOTYPE;
        }
        if (!sock_acceptq_full(ls)) break;
        /* A full queue, as Linux unix_stream_connect: EAGAIN without blocking,
         * else wait for an accept() to make room (it wakes accept_wq), held so
         * the listener outlives the wait, and look it up again after. */
        sock_hold(ls);
        spin_unlock_irq(&unix_reg_lock, rf);
        if (nonblock) { sock_put(ls); sock_free(peer); return -EAGAIN; }
        uint64_t qf = spin_lock_irq(&ls->recv_lock);
        if (sock_acceptq_full(ls) && ls->tcp_state == TCP_LISTEN)
            sleep_on_locked(&ls->accept_wq, &ls->recv_lock, qf);   /* drops recv_lock */
        else
            spin_unlock_irq(&ls->recv_lock, qf);
        sock_put(ls);
        if (task_has_actionable_signal()) { sock_free(peer); return -EINTR; }
    }
    /* the server's side is whole before the link shows it to our threads; a
     * listen() on s looks at its peer under this lock too */
    peer->unix_seqpacket = s->unix_seqpacket;
    peer->tcp_state = TCP_ESTABLISHED;
    unix_name_set(peer, ls->unix_path, ls->unix_path_len);   /* its listener's: what getpeername() tells the client */
    unix_cred_take(&peer->pc);   /* SO_PEERCRED both ways: it sees us, we see the listener */
    peer->pc_set = 1;
    int lr = s->tcp_state == TCP_LISTEN ? -EINVAL : unix_link(s, peer);
    if (lr) {
        spin_unlock_irq(&unix_reg_lock, rf);
        sock_free(peer);
        return lr;
    }
    s->pc = ls->own;
    if (s->pc.groups) atomic_fetch_add32(&s->pc.groups->refs, 1);
    s->pc_set = 1;
    s->tcp_state = TCP_ESTABLISHED;

    /* enqueue peer onto listener's accept queue */
    uint64_t f = spin_lock_irq(&ls->recv_lock);
    sock_acceptq_add_locked(ls, peer);
    spin_unlock_irq(&ls->recv_lock, f);
    sock_hold(ls);
    spin_unlock_irq(&unix_reg_lock, rf);
    wake_up(&ls->accept_wq);
    sock_ready(ls, POLLIN_SET);
    sock_put(ls);
    return 0;
}

/* Store the peer address (IPv4, IPv6 or v4-mapped IPv6) in the socket.
 * ka is the kernel copy (sock_addr_in), zero past addrlen. */
static long connect_set_peer(socket_t *s, const uint8_t *ka, uint32_t addrlen, uint16_t family)
{
    uint32_t mapped4 = 0;
    int is_mapped = 0;
    if (addrlen < (family == AF_INET6 ? SIN6_LEN_RFC2133 : sizeof(sockaddr_in_t))) return -EINVAL;
    if (family == AF_INET6 && (s->type == SOCK_STREAM || s->type == SOCK_DGRAM) && s->proto != IPPROTO_ICMPV6) {
        sockaddr_in6_t m6;
        memcpy(&m6, ka, sizeof(m6));
        is_mapped = in6_v4mapped(&m6.sin6_addr, &mapped4);
        if (is_mapped && s->v6only) return -ENETUNREACH;
        if (is_mapped) {                                /* go on as IPv4 */
            uint32_t bound4 = 0;
            if (s->domain == AF_INET6 && s->local_port && !in6_v4mapped(&s->local_ip6, &bound4))
                bound4 = 0;                             /* bound to "::": any address */
            if (s->domain == AF_INET6) s->local_ip = bound4;
            s->domain      = AF_INET;
            s->v4mapped    = 1;
            s->remote_ip   = mapped4;
            s->remote_port = ntohs(m6.sin6_port);
        }
    }
    if (is_mapped) {
        /* addresses set above */
    } else if (family == AF_INET6) {
        sockaddr_in6_t sa6;
        memcpy(&sa6, ka, sizeof(sa6));
        s->remote_ip6  = sa6.sin6_addr;
        {   /* "::" as a destination is this host (::1), as Linux */
            static const uint8_t zero[16];
            if (!memcmp(&s->remote_ip6, zero, 16)) ((uint8_t *)&s->remote_ip6)[15] = 1;
        }
        s->remote_port = ntohs(sa6.sin6_port);
        if (s->type == SOCK_DGRAM) {
            /* getaddrinfo probes a source address this way: no route means no such
             * source, not a socket that claims to be somewhere */
            netdev_t *d6 = net_route_dev6(s->net_ns, &s->remote_ip6, s->bound_dev);
            in6_addr_t src = ipv6_src_for(d6, &s->remote_ip6);
            if (in6_is_unspec(&src)) return -EADDRNOTAVAIL;   /* no source first, as Linux */
            if (!ipv6_reachable(d6, &s->remote_ip6)) return -ENETUNREACH;
            if (!s->addr_locked) s->local_ip6 = src;
        }
    } else {
        sockaddr_in_t sa;
        memcpy(&sa, ka, sizeof(sa));
        s->remote_ip   = ntohl(sa.sin_addr);
        /* the wildcard as a destination is this host, as Linux (ip_route_connect):
         * a connect to a listener's getsockname 0.0.0.0 hung (LTP connect01) */
        if (!s->remote_ip) s->remote_ip = 0x7f000001;
        s->remote_port = ntohs(sa.sin_port);
        if (s->domain == AF_INET && s->type == SOCK_DGRAM) {
            /* the route's device names the source getsockname reports */
            netdev_t *d = sock_route4(s, s->remote_ip);
            if (net_unreachable4(d, s->remote_ip)) return -ENETUNREACH;
            s->dev = d;
        }
        if (s->domain == AF_INET6 && s->type == SOCK_DGRAM) {
            /* getaddrinfo keeps one socket for both families, then asserts that the
             * source of an IPv4 peer reads back as ::ffff:a.b.c.d */
            netdev_t *d = sock_route4(s, s->remote_ip);
            uint32_t ip = htonl(d ? d->ip : 0);
            uint8_t *b = (uint8_t *)&s->local_ip6;
            memset(b, 0, 10);
            b[10] = b[11] = 0xff;
            memcpy(b + 12, &ip, 4);
        }
    }
    return 0;
}

/* What connect says of the attempt under way: its answer, once; `waiting` as long as
 * there is none and the caller does not wait for it, or not longer than SO_SNDTIMEO.
 * A wait that this or a signal cuts leaves the attempt going, for the next connect.
 * tcp_input changes tcp_state, then wakes conn_wait. */
static long connect_tcp_answer(socket_t *s, int nonblock, long waiting)
{
    uint64_t deadline = s->snd_timeo ? kernel_ticks + s->snd_timeo : 0;
    uint64_t f = spin_lock_irq(&s->recv_lock);
    while (s->tcp_state == TCP_SYN_SENT || s->tcp_state == TCP_SYN_RECV) {
        long cut = nonblock || (deadline && kernel_ticks >= deadline) ? waiting
                 : task_has_actionable_signal() ? -EINTR : 0;
        if (cut) { spin_unlock_irq(&s->recv_lock, f); return cut; }
        sleep_on_locked_until(&s->conn_wait, &s->recv_lock, f, deadline);
        f = spin_lock_irq(&s->recv_lock);
    }
    s->connect_inprog = 0;
    spin_unlock_irq(&s->recv_lock, f);
    if (s->tcp_state != TCP_CLOSED) return 0;   /* a quick peer may have closed already */
    int e = __atomic_exchange_n(&s->so_error, 0, __ATOMIC_ACQ_REL);
    tcp_disconnect(s);   /* as if it had never been tried */
    return e ? -e : -ECONNABORTED;
}

static long sys_connect(int fd, const void *uaddr, uint32_t addrlen)
{
    FDGET(f, fd);
    socket_t *s = file_sock(f.file);
    if (!s) return sock_fd_err(f.file);
    int nonblock = sock_nonblocking(f.file, 0);

    uint8_t ka[SOCK_ADDR_MAX];
    uint16_t family = 0;
    long ar = sock_addr_in(ka, uaddr, addrlen);
    if (ar) return ar;
    if (addrlen < sizeof(family)) return -EINVAL;
    memcpy(&family, ka, sizeof(family));

    if (s->domain == AF_NETLINK)
        return connect_netlink(s, uaddr, addrlen);
    /* Linux __inet_stream_connect, before the address is looked at: with an
     * attempt under way or unanswered this call is about that one (EALREADY, 0 or
     * its error), and a TCP socket that is not closed says EISCONN. Ranix took the
     * new address over the connected socket's peer and waited on a handshake that
     * never came (LTP connect01 timed out on one whose peer had closed). */
    /* AF_UNSPEC on TCP disconnects, whatever the state (Linux checks it first) */
    if (family == 0 && s->type == SOCK_STREAM && (s->domain == AF_INET || s->domain == AF_INET6))
        return tcp_disconnect(s);
    if (s->type == SOCK_STREAM && (s->domain == AF_INET || s->domain == AF_INET6)) {
        if (s->connect_inprog) return connect_tcp_answer(s, nonblock, -EALREADY);
        if (s->tcp_state != TCP_CLOSED) return -EISCONN;
    }
    /* the two kinds store into different halves of socket_t */
    if (s->domain == AF_UNIX && (family == AF_UNIX || family == 0))
        return connect_unix(s, uaddr, addrlen, nonblock);
    if (family == AF_UNIX || s->domain == AF_UNIX) return -EAFNOSUPPORT;
    if (family == AF_INET6 && s->domain != AF_INET6) return -EAFNOSUPPORT;
    /* Linux tcp_v4_connect/ip4_datagram_connect and tcp_v6_connect: an inet
     * socket takes its own family (AF_UNSPEC, 0, disconnects); UDPv6 also
     * takes AF_INET. Ranix read any family as an IPv4 address and a TCP socket
     * then waited on a SYN to nowhere (LTP connect01, family 47). */
    if ((s->domain == AF_INET || s->domain == AF_INET6) && family != 0 && family != s->domain &&
        !(s->domain == AF_INET6 && s->type == SOCK_DGRAM && family == AF_INET))
        return -EAFNOSUPPORT;

    if (family == 0 && s->type == SOCK_DGRAM) {   /* it hears everyone again, at what bind gave it */
        s->remote_port = 0;
        s->remote_ip = 0;
        memset(&s->remote_ip6, 0, sizeof(s->remote_ip6));
        if (!s->addr_locked) {
            s->local_ip = 0;
            memset(&s->local_ip6, 0, sizeof(s->local_ip6));
        }
        if (!s->port_locked) s->local_port = 0;
        sock_register(s);   /* found by the port it has now */
        return 0;
    }

    long pr = connect_set_peer(s, ka, addrlen, family);
    if (pr) return pr;
    /* a datagram socket takes its port now, as Linux's inet_dgram_connect
     * autobinds: getsockname after connect named port 0 while the first send
     * went out from another */
    if (s->type == SOCK_DGRAM) {
        if (!s->local_port && !(s->local_port = free_port(s, s->domain))) return -EAGAIN;
        sock_register(s);   /* its peer may speak first */
        return 0;
    }
    if (s->type != SOCK_STREAM) return -ENOSYS;
    if (!s->dev) return -ENETUNREACH;   /* no network device to reach the peer */
    /* a namespace with only loopback has no way to this peer; the SYN would loop
     * back to nobody and connect would sleep forever */
    if (s->domain == AF_INET && net_unreachable4(sock_route4(s, s->remote_ip), s->remote_ip))
        return -ENETUNREACH;
    /* fail fast on an unreachable IPv6 peer (no on-link prefix, no router) so an
     * AF_UNSPEC client falls back to IPv4 instead of blocking on a dropped SYN */
    if (s->domain == AF_INET6) {
        netdev_t *d6 = net_route_dev6(s->net_ns, &s->remote_ip6, s->bound_dev);
        in6_addr_t src = ipv6_src_for(d6, &s->remote_ip6);
        if (in6_is_unspec(&src)) return -EADDRNOTAVAIL;   /* no source first, as Linux */
        if (!ipv6_reachable(d6, &s->remote_ip6)) {
            /* nonblocking: report the failure through SO_ERROR/poll like Linux,
             * so a client iterating addrinfo (libfetch) moves on to the next
             * address instead of mistaking a stale POLLOUT for success. */
            if (nonblock) { s->so_error = 113; s->connect_inprog = 1; return -EINPROGRESS; }
            return -EHOSTUNREACH;
        }
    }

    int rc = tcp_connect(s);
    if (rc < 0) return rc;

    /* the SYN is out. Whoever does not wait hears of the answer, which may be here
     * already, from poll, SO_ERROR or the next connect */
    return nonblock ? -EINPROGRESS : connect_tcp_answer(s, 0, -EINPROGRESS);
}

/* a datagram to ::ffff:a.b.c.d from an IPv6 socket on "::" is IPv4 */
static long sendto_v4mapped(socket_t *s, const uint8_t *ka)
{
    sockaddr_in6_t m6;
    uint32_t v4;
    static const in6_addr_t any6;
    memcpy(&m6, ka, sizeof(m6));
    if (m6.sin6_family == AF_INET6 && in6_v4mapped(&m6.sin6_addr, &v4)) {
        if (s->v6only || memcmp(&s->local_ip6, &any6, sizeof(any6)) != 0) return -ENETUNREACH;
        s->domain = AF_INET;
        s->v4mapped = 1;
        s->local_ip = 0;
    }
    return 0;
}


/* Where an IPv6 datagram of s to dst leaves, as Linux's raw and datagram
 * sends choose: a link-local or multicast destination's scope id names the
 * link, else the bound device, else for a group IPV6_MULTICAST_IF, else the
 * route. NULL: the scope id names no interface. */
static netdev_t *sock_dev6(socket_t *s, const in6_addr_t *dst, uint32_t scope)
{
    if (scope && (in6_is_ll(dst) || in6_is_mcast(dst))) return net_dev_by_index(s->net_ns, (int)scope);
    if (!s->bound_dev && in6_is_mcast(dst) && s->ip6_mcast_if) {
        netdev_t *d = net_dev_by_index(s->net_ns, s->ip6_mcast_if);
        if (d) return d;
    }
    return net_route_dev6(s->net_ns, dst, s->bound_dev);
}

/* The hop limit a socket's IPv6 datagram leaves with: its IPV6_MULTICAST_HOPS
 * or IPV6_UNICAST_HOPS when set, else Linux's defaults, 1 to a group and the
 * device's hop_limit to one address. A router solicitation needs 255 (RFC
 * 4861), and router discovery (libndp) sets it so. */
static int sock_hops6(const socket_t *s, const netdev_t *dev, const in6_addr_t *dst)
{
    if (in6_is_mcast(dst)) return s->ip6_mhops ? s->ip6_mhops - 1 : 1;
    return s->ip6_uhops ? s->ip6_uhops - 1 : dev->ip6_cnf.hop_limit;
}

/* A ping socket sends echo requests only, under its own identifier: its port,
 * picked now if it has none, as Linux's ping sockets do. The replies come back
 * to it by that identifier (sock_icmp_deliver, sock_icmp6_deliver). */
static long ping_own(socket_t *s, uint8_t *msg, uint8_t request)
{
    if (msg[0] != request || msg[1] != 0) return -EINVAL;
    if (!s->local_port && !(s->local_port = free_port(s, s->domain))) return -EAGAIN;
    sock_register(s);
    msg[4] = (uint8_t)(s->local_port >> 8);
    msg[5] = (uint8_t)s->local_port;
    return 0;
}

/* ICMPv6 echo and friends: checksum the user's message and send it, waiting
 * up to ~1 s for the neighbour to resolve. */
static long sendto_icmp6(socket_t *s, uint8_t *kb, size_t len, in6_addr_t dst6, netdev_t *txdev)
{
    long rr = s->type == SOCK_DGRAM ? ping_own(s, kb, ICMP6_ECHO_REQUEST) : 0;
    if (rr) return rr;
    in6_addr_t src6  = ipv6_src_of(txdev, &s->local_ip6, &dst6);
    icmp6_hdr_t *ih = (icmp6_hdr_t *)kb;
    ih->checksum = 0;
    ih->checksum = ipv6_pseudo_cksum(&src6, &dst6, IP6_NH_ICMPV6,
                                     kb, (uint16_t)len);
    /* time-based resolve: a fresh neighbour's NS→NA round-trip takes real
     * milliseconds (on the wire, not just loopback), so spin net_poll
     * against a wall-clock deadline rather than a fixed iteration count —
     * a tight 64-spin finishes in microseconds, long before the NA. */
    uint64_t deadline = mono_ns() + 1000000000ULL;   /* ~1s, IRQ-independent */
    rr = -113;   /* EHOSTUNREACH if the neighbour never answers */
    do {
        skb_t *skb = skb_alloc_big((uint32_t)len);
        if (!skb) { rr = -12; break; }
        memcpy(skb->data, kb, len);
        skb->len = (uint16_t)len;
        int rc = ipv6_tx_from(txdev, skb, &src6, &dst6, IP6_NH_ICMPV6, sock_hops6(s, txdev, &dst6), !s->ip6_mloop_off);
        if (rc >= 0) { rr = (long)len; break; }
        if (rc != -1) { rr = rc; break; }
        net_poll();   /* drain RX — the NDP NA may arrive */
    } while (mono_ns() < deadline);
    return rr;
}

/* UDP over IPv6 through txdev, retried while neighbour discovery runs. It
 * leaves with the socket's hop limit and multicast loop, as Linux's
 * udpv6_sendmsg. */
static long sendto_udp6(socket_t *s, uint8_t *kb, size_t len, in6_addr_t dst6, uint16_t dst_port6,
                        netdev_t *txdev)
{
    long rr = -38;
    if (!s->local_port && !(s->local_port = free_port(s, s->domain))) return -EAGAIN;
    sock_register(s);
    in6_addr_t src6 = ipv6_src_of(txdev, &s->local_ip6, &dst6);
    for (int attempt = 0; attempt < 64; attempt++) {
        int rc = udp6_tx(txdev, &src6, &dst6, s->local_port, dst_port6, kb, (uint16_t)len,
                         sock_hops6(s, txdev, &dst6), !s->ip6_mloop_off);
        if (rc >= 0) { rr = (long)len; break; }
        if (rc != -1) { rr = rc; break; }
        net_poll();   /* NDP resolution (later phase) */
    }
    return rr;
}

/* IPv6 raw (ping6): kernel fills in the ICMPv6 checksum, then ipv6_tx.
 * ka: kernel copy of the destination (at least SIN6_LEN_RFC2133), or NULL. */
static long sendto_ipv6(socket_t *s, const void *buf, size_t len, const uint8_t *ka, int kind)
{
    in6_addr_t dst6;
    uint16_t   dst_port6;
    uint32_t   scope = 0;
    if (ka) {
        sockaddr_in6_t sa6;
        memcpy(&sa6, ka, sizeof(sa6));
        dst6      = sa6.sin6_addr;
        dst_port6 = ntohs(sa6.sin6_port);
        scope     = sa6.sin6_scope_id;
    } else {
        dst6      = s->remote_ip6;
        dst_port6 = s->remote_port;
    }
    int icmp = s->proto == IPPROTO_ICMPV6 && (s->type == SOCK_RAW || s->type == SOCK_DGRAM);
    /* What an IPv6 payload holds is fragmented by ipv6_tx; more is EMSGSIZE, as on
     * Linux. UDP's header takes 8 of it, an ICMPv6 message brings its own along. */
    if (len > (icmp ? 65535u : 65527u)) return -EMSGSIZE;
    uint8_t *kb = kmalloc(len ? len : 1);      /* a datagram may be empty */
    if (!kb) return -ENOMEM;
    if (copy_from_buf(kb, buf, len, kind) != 0) { kfree(kb); return -EFAULT; }
    /* fail fast if the destination has no route, rather than spinning the
     * resolve loop and returning a misleading ENOSYS */
    netdev_t *txdev = sock_dev6(s, &dst6, scope);
    if (!txdev) { kfree(kb); return -ENODEV; }
    if (!ipv6_reachable(txdev, &dst6)) { kfree(kb); return -EHOSTUNREACH; }

    long rr = -38;
    /* ICMPv6 over SOCK_RAW *or* SOCK_DGRAM (Linux "ping socket": unprivileged
     * ping uses socket(AF_INET6,SOCK_DGRAM,IPPROTO_ICMPV6)). Both carry a
     * user-built ICMPv6 message; the kernel just checksums and ships it. */
    if (icmp) {
        rr = len < sizeof(icmp6_hdr_t) ? -EINVAL : sendto_icmp6(s, kb, len, dst6, txdev);
    } else if (s->type == SOCK_DGRAM) {
        rr = sendto_udp6(s, kb, len, dst6, dst_port6, txdev);
    }
    kfree(kb);
    return rr;
}

/* the IPv4 address s sends from: the one it is bound to, 0 for none */
static uint32_t sock_src4(const socket_t *s)
{
    uint32_t ip = s->local_ip;
    if (s->domain == AF_INET6 && !in6_v4mapped(&s->local_ip6, &ip)) ip = 0;
    return ip;
}

/* UDP over IPv4, retried for up to ~1 s while ARP resolves the next hop. */
static long sendto_udp4(socket_t *s, uint8_t *kbuf, size_t len, uint32_t dst_ip, uint16_t dst_port)
{
    long r;
    /* an unbound socket needs a source port and a delivery registration, or
     * the peer's reply lands on port 0 and matches nothing */
    if (!s->local_port && !(s->local_port = free_port(s, s->domain))) return -EAGAIN;
    sock_register(s);
    /* first send to an unresolved peer triggers ARP and is dropped; poll RX
     * for the reply and retry so the datagram actually goes out */
    netdev_t *txdev = sock_route4(s, dst_ip);
    if (net_unreachable4(txdev, dst_ip)) return -ENETUNREACH;
    /* the first send to an unresolved next-hop triggers ARP and is dropped;
     * wait (time-based, not a microsecond-fast count) for the ARP reply so
     * the datagram actually goes out — a real round-trip takes real ms */
    uint64_t deadline = mono_ns() + 1000000000ULL;   /* ~1s, IRQ-independent */
    int rc = -1;
    do {
        rc = udp_tx(txdev, sock_src4(s), dst_ip, s->local_port, dst_port, kbuf, (uint16_t)len);
        if (rc != -1) break;
        net_poll();
    } while (mono_ns() < deadline);
    r = rc < 0 ? rc : (long)len;
    return r;
}

/* Raw or ping-socket ICMP over IPv4: checksum and send, waiting for ARP. */
static long sendto_icmp4(socket_t *s, uint8_t *kbuf, size_t len, uint32_t dst_ip)
{
    long r = -38;
    netdev_t *txdev = sock_route4(s, dst_ip);
    if (net_unreachable4(txdev, dst_ip)) return -ENETUNREACH;
    if (s->type == SOCK_DGRAM) {
        if (len < sizeof(icmp_hdr_t)) return -EINVAL;
        if ((r = ping_own(s, kbuf, 8 /* ICMP_ECHO */)) != 0) return r;
    }
    if (len >= sizeof(icmp_hdr_t)) {
        icmp_hdr_t *ih = (icmp_hdr_t *)kbuf;
        ih->checksum = 0;
        ih->checksum = inet_cksum(kbuf, len);
        /* time-based ARP resolve (first attempt sends the ARP request; a real
         * reply takes real ms — a 64-spin count finishes in microseconds and
         * gives a spurious ENOSYS before the next-hop is ever resolved) */
        uint64_t deadline = mono_ns() + 1000000000ULL;   /* ~1s, IRQ-independent */
        r = -113;   /* EHOSTUNREACH if the next hop never resolves */
        do {
            skb_t *skb = skb_alloc_big((uint32_t)len);
            if (!skb) { r = -12; break; }
            memcpy(skb->data, kbuf, len);
            skb->len = (uint16_t)len;
            int rc = ip_tx_from(txdev, skb, sock_src4(s), dst_ip, 1 /* IPPROTO_ICMP */);
            if (rc >= 0) { r = (long)len; break; }
            if (rc != -1) { r = rc; break; }
            net_poll();  /* drain RX — ARP reply may arrive */
        } while (mono_ns() < deadline);
    }
    return r;
}

/* IPv4 datagram or raw send (also an IPv6 socket that went v4-mapped).
 * ka: kernel copy of the destination, addrlen bytes of it, or NULL. */
static long sendto_ipv4(socket_t *s, const void *buf, size_t len, const uint8_t *ka, uint32_t addrlen, int kind)
{
    uint32_t dst_ip; uint16_t dst_port;
    uint16_t dfam = 0;
    if (ka && s->v4mapped) memcpy(&dfam, ka, sizeof(dfam));
    if (ka && addrlen < (dfam == AF_INET6 ? SIN6_LEN_RFC2133 : sizeof(sockaddr_in_t))) return -EINVAL;
    if (ka && dfam == AF_INET6) {                       /* ::ffff:a.b.c.d from a mapped socket */
        sockaddr_in6_t sa6;
        memcpy(&sa6, ka, sizeof(sa6));
        if (!in6_v4mapped(&sa6.sin6_addr, &dst_ip)) return -ENETUNREACH;
        dst_port = ntohs(sa6.sin6_port);
    } else if (ka) {
        sockaddr_in_t sa;
        memcpy(&sa, ka, sizeof(sa));
        dst_ip   = ntohl(sa.sin_addr);
        if (!dst_ip) dst_ip = 0x7f000001;   /* the wildcard: this host, as Linux (bind05 got EINVAL) */
        dst_port = ntohs(sa.sin_port);
    } else {
        dst_ip = s->remote_ip; dst_port = s->remote_port;
    }

    /* What an IPv4 packet can carry is fragmented by ip_tx; more is EMSGSIZE, as
     * Linux (LTP sendto01 got 0). An ICMP message brings its 8 bytes of header along. */
    if (len > (s->proto == 1 /* IPPROTO_ICMP */ ? 65515u : 65507u)) return -EMSGSIZE;
    uint8_t *kbuf = kmalloc(len ? len : 1);    /* a datagram may be empty */
    if (!kbuf) return -ENOMEM;
    if (copy_from_buf(kbuf, buf, len, kind) != 0) { kfree(kbuf); return -EFAULT; }

    long r = -38;
    if (s->type == SOCK_DGRAM && s->proto != 1 /* not an ICMP ping socket */) {
        /* a datagram to this host is delivered before the send returns, as
         * Linux: through the net thread a recvmmsg right after a sendmmsg of
         * two found only the first (c-dgramgather, now and then) */
        process_t *self = task_current();
        self->net_lo_inline = 1;
        r = sendto_udp4(s, kbuf, len, dst_ip, dst_port);
        self->net_lo_inline = 0;
        net_lo_drain();
    } else if ((s->type == SOCK_RAW || s->type == SOCK_DGRAM) && s->proto == 1 /* IPPROTO_ICMP */) {
        r = sendto_icmp4(s, kbuf, len, dst_ip);
    }
    kfree(kbuf);
    return r;
}

static long sock_sendto(socket_t *s, int nonblock, const void *buf, size_t len,
                        const void *uaddr, uint32_t addrlen, int kind)
{
    uint8_t ka[SOCK_ADDR_MAX];
    const uint8_t *kaddr = NULL;
    if (uaddr) {
        long e = sock_addr_in(ka, uaddr, addrlen);
        if (e) return e;
        kaddr = ka;
    }
    if (s->domain == AF_NETLINK) {
        k_iovec v = { (void *)buf, len };
        return nl_sendv(s, &v, 1, uaddr, addrlen, kind);
    }
    if (s->domain == AF_PACKET) return packet_sendto(s, buf, len, kaddr, addrlen, kind);
    /* AF_UNIX send()/sendto() delivers through the peer's queue, not the IP
     * stack. Without this an AF_UNIX datagram socket (s->dev is set like any
     * socket) falls into the udp_tx path below and is shipped as a bogus UDP
     * frame — exactly what a libc syslog write to /dev/log does. */
    if (s->domain == AF_UNIX)
        return kaddr && unix_by_name(s) ? unix_dgram_user(s, buf, len, nonblock, kind, kaddr, addrlen)
                                        : unix_send_user(s, buf, len, nonblock, kind);
    /* a datagram with nowhere to go: no address given, none connected */
    if (s->type == SOCK_DGRAM && !uaddr && !s->remote_port) return -EDESTADDRREQ;
    if (s->type == SOCK_STREAM)   /* the connected remote; a dst in uaddr means nothing */
        return tcp_stream_tx(s, buf, len, nonblock, kind);
    if (!s->dev) return -EBADF;

    if (s->domain == AF_INET6 && kaddr && addrlen < SIN6_LEN_RFC2133) return -EINVAL;
    if (s->domain == AF_INET6 && s->type == SOCK_DGRAM && s->proto != IPPROTO_ICMPV6 && kaddr) {
        long e = sendto_v4mapped(s, kaddr);
        if (e) return e;
    }
    if (s->domain == AF_INET6) {
        return sendto_ipv6(s, buf, len, kaddr, kind);
    }

    return sendto_ipv4(s, buf, len, kaddr, addrlen, kind);
}

/* IPv4 multicast membership, kept as Linux keeps it per socket: a group joined
 * twice is EADDRINUSE, one never joined cannot be left (EADDRNOTAVAIL), at most
 * 20, only multicast addresses. A socket accept() makes starts with none. The
 * options were taken and forgotten, so leaving a group the socket never joined
 * succeeded (LTP accept02). Membership is bookkeeping only: Ranix receives no
 * multicast traffic yet. opt: IP_ADD_MEMBERSHIP 35, IP_DROP_MEMBERSHIP 36
 * (ip_mreq: the group first), MCAST_JOIN_GROUP 42, MCAST_LEAVE_GROUP 45
 * (group_req: an interface, then a sockaddr_storage aligned as long). */
static long ip_membership(socket_t *s, int opt, const void *val, uint32_t len)
{
    if (s->domain != AF_INET) return -ENOPROTOOPT;
    uint32_t g;
    if (opt == 35 || opt == 36) {
        uint8_t m[8];
        if (len < sizeof(m)) return -EINVAL;
        if (!val || copy_from_user(m, val, sizeof(m)) != 0) return -EFAULT;
        g = (uint32_t)m[0] << 24 | (uint32_t)m[1] << 16 | (uint32_t)m[2] << 8 | m[3];
    } else {
        size_t off = sizeof(unsigned long);   /* gr_group after gr_interface */
        uint8_t sa[8];
        if (len < off + 16) return -EINVAL;
        if (!val || copy_from_user(sa, (const uint8_t *)val + off, sizeof(sa)) != 0) return -EFAULT;
        if ((sa[0] | sa[1] << 8) != AF_INET) return -EINVAL;
        g = (uint32_t)sa[4] << 24 | (uint32_t)sa[5] << 16 | (uint32_t)sa[6] << 8 | sa[7];
    }
    if ((g >> 28) != 0xE) return -EINVAL;
    int at = -1, join = opt == 35 || opt == 42;
    long r = 0;
    uint64_t f = spin_lock_irq(&gsock_lock);
    for (int i = 0; i < s->mc4_n; i++) if (s->mc4[i] == g) at = i;
    if (join && at >= 0) r = -EADDRINUSE;
    else if (join && s->mc4_n >= sizeof(s->mc4) / sizeof(s->mc4[0])) r = -ENOBUFS;
    else if (join) s->mc4[s->mc4_n++] = g;
    else if (at < 0) r = -EADDRNOTAVAIL;
    else s->mc4[at] = s->mc4[--s->mc4_n];
    spin_unlock_irq(&gsock_lock, f);
    return r;
}

/* IPV6_JOIN_GROUP / IPV6_LEAVE_GROUP (struct ipv6_mreq: the group, then the
 * interface, 0 for the route's), as Linux: a group only (EINVAL), an interface
 * that is (ENODEV), a group joined twice on one interface EADDRINUSE, one not
 * joined left EADDRNOTAVAIL. The list grows as needed; a multicast sent to a
 * joined group comes back to this machine's sockets (ipv6.c). */
static long ipv6_membership(socket_t *s, int opt, const void *val, uint32_t len)
{
    struct { in6_addr_t addr; int32_t ifindex; } m;
    if (s->domain != AF_INET6 || s->type == SOCK_STREAM) return -ENOPROTOOPT;
    if (len < sizeof(m)) return -EINVAL;
    if (!val || copy_from_user(&m, val, sizeof(m)) != 0) return -EFAULT;
    if (!in6_is_mcast(&m.addr)) return -EINVAL;
    if (m.ifindex && !net_dev_by_index(s->net_ns, m.ifindex)) return -ENODEV;
    struct ip6_group *grown = NULL;
    for (;;) {
        uint64_t f = spin_lock_irq(&gsock_lock);
        int at = -1;
        for (uint32_t i = 0; i < s->mc6_n; i++)
            if (in6_eq(&s->mc6[i].addr, &m.addr) && s->mc6[i].ifindex == m.ifindex) at = (int)i;
        if (opt == 21 /* IPV6_LEAVE_GROUP */) {
            if (at >= 0) s->mc6[at] = s->mc6[--s->mc6_n];
            spin_unlock_irq(&gsock_lock, f);
            kfree(grown);
            return at >= 0 ? 0 : -EADDRNOTAVAIL;
        }
        if (at >= 0) { spin_unlock_irq(&gsock_lock, f); kfree(grown); return -EADDRINUSE; }
        if (s->mc6_n < s->mc6_cap) {
            s->mc6[s->mc6_n].addr = m.addr;
            s->mc6[s->mc6_n++].ifindex = m.ifindex;
            spin_unlock_irq(&gsock_lock, f);
            kfree(grown);
            return 0;
        }
        /* full: a list twice the size, made with the lock dropped */
        uint32_t cap = s->mc6_cap ? s->mc6_cap * 2 : 4;
        spin_unlock_irq(&gsock_lock, f);
        kfree(grown);
        grown = kmalloc(cap * sizeof(*grown));
        if (!grown) return -ENOMEM;
        f = spin_lock_irq(&gsock_lock);
        if (s->mc6_cap < cap) {   /* nobody grew it meanwhile */
            if (s->mc6_n) memcpy(grown, s->mc6, s->mc6_n * sizeof(*grown));
            struct ip6_group *old = s->mc6;
            s->mc6 = grown;
            s->mc6_cap = cap;
            grown = old;   /* freed on the way out */
        }
        spin_unlock_irq(&gsock_lock, f);
    }
}

#define MSG_OOB_      0x1
#define MSG_NOSIGNAL_ 0x4000

/* A send that met a closed or unconnected stream (EPIPE) also raises SIGPIPE
 * unless MSG_NOSIGNAL, as Linux; Ranix's sockets never did. */
static long sock_epipe(long r, int flags)
{
    if (r == -EPIPE && !(flags & MSG_NOSIGNAL_)) task_signal(task_current(), SIGPIPE);
    return r;
}

/* UDP has no out-of-band data: MSG_OOB is EOPNOTSUPP, as Linux udp_sendmsg
 * (LTP sendto01 "invalid flags set" was sent) */
static int sock_oob_refused(const socket_t *s, int flags)
{
    return (flags & MSG_OOB_) && s->type == SOCK_DGRAM && (s->domain == AF_INET || s->domain == AF_INET6);
}

#define MSG_MORE_     0x8000

#define UDP_DGRAM_MAX 65507   /* data bytes over IPv4 */

/* Put len bytes to the datagram s holds back, and with more = 0 send it. Caller
 * holds s->udp_cork_lock. */
static long udp_cork_add(socket_t *s, int nonblock, const void *buf, size_t len, int more,
                         const void *uaddr, uint32_t addrlen)
{
    size_t total = s->udp_cork_len + len;
    if (total > UDP_DGRAM_MAX) {   /* dropped, as Linux */
        kfree(s->udp_cork); s->udp_cork = NULL; s->udp_cork_len = 0;
        return -EMSGSIZE;
    }
    uint8_t *nb = kmalloc(total ? total : 1);
    if (!nb) return -ENOMEM;
    if (s->udp_cork_len) memcpy(nb, s->udp_cork, s->udp_cork_len);
    if (len && copy_from_user(nb + s->udp_cork_len, buf, len) != 0) { kfree(nb); return -EFAULT; }
    kfree(s->udp_cork);
    s->udp_cork = nb;
    s->udp_cork_len = (uint32_t)total;
    if (more) return (long)len;
    long r = sock_sendto(s, nonblock, nb, total, uaddr, addrlen, BUF_KERNEL);
    kfree(nb);
    s->udp_cork = NULL; s->udp_cork_len = 0;
    return r < 0 ? r : (long)len;
}

/* UDP MSG_MORE, as Linux (corking): a send with it adds to a datagram that is
 * not sent yet, and the next send without it sends the whole as one, to the
 * address that send gives (or the connected peer). Ranix sent each piece at
 * once (LTP send02: 16 bytes read where 16+1 were one datagram). Returns 1
 * with *r set when it took the send; buf is the caller's memory. */
static int udp_cork_send(socket_t *s, int nonblock, const void *buf, size_t len, int flags,
                         const void *uaddr, uint32_t addrlen, long *r)
{
    int udp = s->type == SOCK_DGRAM && (s->domain == AF_INET || s->domain == AF_INET6) && s->proto != 1;
    int more = (flags & MSG_MORE_) != 0;
    if (!udp || (!more && !__atomic_load_n(&s->udp_cork_len, __ATOMIC_RELAXED))) return 0;
    mutex_lock(&s->udp_cork_lock);
    int took = more || s->udp_cork_len;   /* another thread may have sent it meanwhile */
    if (took) *r = udp_cork_add(s, nonblock, buf, len, more, uaddr, addrlen);
    mutex_unlock(&s->udp_cork_lock);
    return took;
}

static long sendto_file(vfs_file_t *f, const void *buf, size_t len, int flags,
                        const void *uaddr, uint32_t addrlen)
{
    socket_t *s = file_sock(f);
    if (!s) return sock_fd_err(f);
    if (sock_oob_refused(s, flags)) return -EOPNOTSUPP;
    if (!access_ok(buf, len)) return -EFAULT;
    int nonblock = sock_nonblocking(f, flags);
    long cr;
    if (udp_cork_send(s, nonblock, buf, len, flags, uaddr, addrlen, &cr)) return cr;
    if (tcp_more_hold(s, buf, len, flags, BUF_USER, &cr)) return cr;
    return sock_epipe(sock_sendto(s, nonblock, buf, len, uaddr, addrlen, BUF_USER), flags);
}

static long sys_sendto(int fd, const void *buf, size_t len, int flags,
                       const void *uaddr, uint32_t addrlen)
{
    FDGET(f, fd);
    return sendto_file(f.file, buf, len, flags, uaddr, addrlen);
}

/* klen: kernel copy of the caller's name length, NULL when no name is wanted */
/* the sender's address as recvfrom/recvmsg report it: its port, and the
 * group as a mask (Linux's netlink_group_mask) */
static sockaddr_nl_t nl_from_name(const nl_from_t *from)
{
    sockaddr_nl_t a = { .nl_family = AF_NETLINK, .nl_pid = from->portid,
                        .nl_groups = from->group ? 1u << (from->group - 1) : 0 };
    return a;
}

/* recv on a netlink socket */
static long recvfrom_netlink(socket_t *s, void *buf, size_t len, int flags, int nonblock,
                             void *uaddr, uint32_t *klen)
{
    k_iovec v = { buf, len };
    int mflags;
    nl_from_t from = { 0 };
    long r = netlink_recv(s, &v, 1, flags, nonblock, &mflags, &from, BUF_USER);
    if (r >= 0 && uaddr && klen) {
        sockaddr_nl_t a = nl_from_name(&from);
        if (sock_name_put(uaddr, &a, sizeof(a), klen) != 0) return -EFAULT;
    }
    return r;
}

/* Stream recv with data to give: an AF_UNIX peer's name, into room bytes at
 * uaddr. TCP gives none (as Linux): getpeername() tells it. */
static void recv_stream_name(const socket_t *s, void *uaddr, uint32_t *klen, uint32_t room)
{
    const char *name;
    uint32_t len = s->domain == AF_UNIX ? unix_peer_name(s, &name) : 0;
    if (!uaddr || !klen || !len) return;
    unix_addr_t su = { .sun_family = AF_UNIX };
    memcpy(su.sun_path, name, len);
    *klen = room;
    sock_name_put(uaddr, &su, (uint32_t)sizeof(su.sun_family) + len, klen);
}

/* when a received skb was made (CLOCK_REALTIME), for SO_TIMESTAMP, and for
 * IPv6 what it came with (ip6 set): IPV6_PKTINFO's address and interface,
 * IPV6_HOPLIMIT's hop limit */
typedef struct {
    int64_t sec; int32_t nsec; int set;
    uint8_t ip6, hops; int32_t ifindex; in6_addr_t dst;
} skb_tstamp_t;

static void ts_take(skb_tstamp_t *ts, const skb_t *skb)
{
    ts->sec = skb->tstamp_sec;
    ts->nsec = skb->tstamp_nsec;
    ts->set = 1;
    ts->ip6 = skb->ip6_info;
    if (!skb->ip6_info) return;
    ts->hops = skb->hop_limit;
    ts->ifindex = skb->ll_ifindex;
    ts->dst = skb->dst_ip6;
}

/* The bytes the caller's iovecs hold together. */
static size_t iov_total(const k_iovec *iov, uint64_t niov)
{
    size_t t = 0;
    for (uint64_t i = 0; i < niov; i++) t += (size_t)iov[i].len;
    return t;
}

/* Copy n bytes into the caller's iovecs, starting off bytes into them as if
 * they were one buffer: recvmsg fills every iovec in order, not just the first. */
static int iov_put(const k_iovec *iov, uint64_t niov, size_t off, const void *src, size_t n)
{
    const uint8_t *p = src;
    for (uint64_t i = 0; i < niov && n; i++) {
        if (off >= iov[i].len) { off -= (size_t)iov[i].len; continue; }
        size_t c = (size_t)iov[i].len - off;
        if (c > n) c = n;
        if (copy_to_user((char *)iov[i].base + off, p, c) != 0) return -EFAULT;
        p += c; n -= c; off = 0;
    }
    return 0;
}

/* SOCK_STREAM has no message boundaries: one recv drains as many queued
 * bytes as fit in the iovecs, coalescing across writes. Applies
 * to TCP and unix stream alike. DGRAM/RAW preserve per-datagram boundaries
 * (handled below). */
/* ts (may be NULL): set to the arrival time of the last skb taken, as Linux
 * reports for TCP (SO_TIMESTAMP) */
/* MSG_PEEK: what a receive would take, copied while it stays queued: a
 * stream's bytes across its queued pieces, or the first datagram (*full: its
 * whole length). Copied under the queue's lock into kb (cap bytes), so a
 * sibling's receive cannot free a piece midway; *hdr gets the first piece's
 * header for its sender's name and time. 0: the queue is empty. Linux's
 * receives all peek this way; Ranix consumed the data instead, and systemd
 * 262's PID 1, which peeks each varlink request first, lost every one. */
#define PEEK_MAX 65536
static long sock_peek_copy(socket_t *s, uint8_t *kb, size_t cap, int stream, size_t *full, skb_t *hdr)
{
    uint64_t f = spin_lock_irq(&s->recv_lock);
    skb_t *skb = s->recv_head;
    if (!skb) { spin_unlock_irq(&s->recv_lock, f); return 0; }
    *hdr = *skb;
    *full = skb->len;
    size_t n = 0;
    for (; skb && n < cap; skb = stream ? skb->next : NULL) {
        size_t c = skb->len < cap - n ? skb->len : cap - n;
        memcpy(kb + n, skb->data, c);
        n += c;
        if (stream && skb->scm_nfiles && skb != s->recv_head) break;   /* a read stops at passed files */
    }
    spin_unlock_irq(&s->recv_lock, f);
    return (long)n ? (long)n : (stream ? 0 : -1);   /* -1: an empty datagram */
}

static long recvfrom_stream(socket_t *s, const k_iovec *iov, uint64_t niov, int nonblock,
                            void *uaddr, uint32_t *klen, uint64_t rcv_deadline, skb_tstamp_t *ts,
                            int peek)
{
    size_t len = iov_total(iov, niov);
    uint32_t room = klen ? *klen : 0;
    if (klen) *klen = 0;   /* no name unless recv_stream_name() has one */
    /* nothing asked for: 0 at once, the data left queued (Linux). The copy
     * loop below takes nothing for 0, and the "data came in" check after it
     * would send it round again for good. */
    if (len == 0) return 0;
    uint8_t *pk __attribute__((cleanup(kptr_put))) = NULL;
    skb_t *hdr __attribute__((cleanup(kptr_put))) = NULL;   /* skb_t is too big for the stack */
    size_t pcap = len < PEEK_MAX ? len : PEEK_MAX;
    if (peek && (!(pk = kmalloc(pcap)) || !(hdr = kmalloc(sizeof *hdr)))) return -ENOMEM;
    while (1) {
        size_t total = 0;
        if (peek) {
            size_t full;
            long n = sock_peek_copy(s, pk, pcap, 1, &full, hdr);
            if (n > 0) {
                if (iov_put(iov, niov, 0, pk, (size_t)n) != 0) return -14;
                recv_stream_name(s, uaddr, klen, room);
                if (ts) ts_take(ts, hdr);
                return n;
            }
        }
        while (!peek && total < len) {
            uint64_t f = spin_lock_irq(&s->recv_lock);
            skb_t *skb = s->recv_head;
            if (!skb) { spin_unlock_irq(&s->recv_lock, f); break; }
            s->recv_head = skb->next;
            if (!s->recv_head) s->recv_tail = NULL;
            spin_unlock_irq(&s->recv_lock, f);
            unix_dequeued(s);

            size_t n = skb->len < (len - total) ? skb->len : (len - total);
            if (n && iov_put(iov, niov, total, skb->data, n) != 0) {
                skb_free(skb);
                return total ? (long)total : -14;
            }
            if (ts) ts_take(ts, skb);
            total += n;
            if (n < skb->len) {                     /* buf full: requeue remainder */
                skb->data += n; skb->len -= (uint16_t)n;
                uint64_t f2 = spin_lock_irq(&s->recv_lock);
                skb->next = s->recv_head; s->recv_head = skb;
                if (!s->recv_tail) s->recv_tail = skb;
                spin_unlock_irq(&s->recv_lock, f2);
                break;
            }
            skb_free(skb);
        }
        if (total > 0) {
            recv_stream_name(s, uaddr, klen, room);
            tcp_rx_consumed(s, (uint32_t)total);
            return (long)total;
        }
        uint64_t f = spin_lock_irq(&s->recv_lock);
        if (s->recv_head) { spin_unlock_irq(&s->recv_lock, f); continue; }
        if (sock_at_eof(s)) { spin_unlock_irq(&s->recv_lock, f); return sock_eof_rc(s); }
        if (nonblock) { spin_unlock_irq(&s->recv_lock, f); return -EAGAIN; }
        if (rcv_deadline && kernel_ticks >= rcv_deadline) {
            spin_unlock_irq(&s->recv_lock, f); return -EAGAIN;   /* SO_RCVTIMEO */
        }
        sleep_on_locked_until(&s->recv_wait, &s->recv_lock, f, rcv_deadline);
        if (task_has_actionable_signal()) return -EINTR;
    }
}

/* Datagram recv: the sender's address, from the packet itself. */
static void recv_dgram_name(socket_t *s, skb_t *skb, void *uaddr, uint32_t *klen)
{
    if (!klen) {
        /* no name wanted */
    } else if (uaddr && s->domain == AF_UNIX) {
        /* the sender's bound name, as Linux: a server answers by sendto() to it
         * (LTP bind05); an unbound sender gives no name, length 0 */
        if (!skb->unix_src_len) { *klen = 0; return; }
        unix_addr_t su;
        memset(&su, 0, sizeof(su));
        su.sun_family = AF_UNIX;
        memcpy(su.sun_path, skb->unix_src, skb->unix_src_len);
        sock_name_put(uaddr, &su, (uint32_t)(sizeof(su.sun_family) + skb->unix_src_len), klen);
    } else if (uaddr && s->domain == AF_PACKET) {
        sockaddr_ll_t a;
        memset(&a, 0, sizeof(a));
        a.sll_family   = AF_PACKET;
        a.sll_protocol = skb->ll_proto;
        a.sll_ifindex  = skb->ll_ifindex;
        a.sll_hatype   = skb->ll_loop ? 772 /* ARPHRD_LOOPBACK */ : 1 /* ARPHRD_ETHER */;
        a.sll_pkttype  = skb->ll_pkttype;
        a.sll_halen    = 6;
        memcpy(a.sll_addr, skb->ll_src, 6);
        sock_name_put(uaddr, &a, sizeof(a), klen);
    } else if (uaddr && s->v4mapped) {
        sockaddr_in6_t sa6;
        memset(&sa6, 0, sizeof(sa6));
        sa6.sin6_family = AF_INET6;
        in6_set_v4mapped(&sa6.sin6_addr, skb->src_ip);
        sa6.sin6_port   = htons(skb->src_port);
        sock_name_put(uaddr, &sa6, sizeof(sa6), klen);
    } else if (uaddr && s->domain == AF_INET6) {
        sockaddr_in6_t sa6;
        memset(&sa6, 0, sizeof(sa6));
        sa6.sin6_family = AF_INET6;
        sa6.sin6_addr   = skb->src_ip6;
        /* the datagram's own source port: the socket's peer port is 0 when it
         * is not connected, and a reply to port 0 reached nobody (asyncio's
         * test_create_datagram_endpoint_ipv6) */
        sa6.sin6_port   = htons(skb->src_port ? skb->src_port : s->remote_port);
        /* a link-local source names its link (Linux's ipv6_iface_scope_id) */
        if (skb->ip6_info && in6_is_ll(&skb->src_ip6))
            sa6.sin6_scope_id = (uint32_t)skb->ll_ifindex;
        sock_name_put(uaddr, &sa6, sizeof(sa6), klen);
    } else if (uaddr) {
        /* the datagram's real origin, not the socket's remote: an unconnected
         * socket has none, and senders verify the source. ICMP has no port. */
        sockaddr_in_t sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_addr   = htonl(skb->src_ip);
        sa.sin_port   = htons(skb->src_port);
        sock_name_put(uaddr, &sa, sizeof(sa), klen);
    }
}

/* Datagram and raw recv: one queued packet per call, its boundary kept.
 * Never a SOCK_STREAM socket: do_recvfrom sends those to recvfrom_stream.
 * A packet longer than the iovecs is cut: *mflags gets MSG_TRUNC, and with
 * MSG_TRUNC in flags the call returns the packet's real length (Linux). */
static long recvfrom_dgram(socket_t *s, const k_iovec *iov, uint64_t niov, int nonblock,
                           int flags, int *mflags,
                           void *uaddr, uint32_t *klen, uint64_t rcv_deadline, skb_tstamp_t *ts)
{
    size_t len = iov_total(iov, niov);
    uint8_t *pk __attribute__((cleanup(kptr_put))) = NULL;
    skb_t *hdr __attribute__((cleanup(kptr_put))) = NULL;   /* skb_t is too big for the stack */
    size_t pcap = len < PEEK_MAX ? len : PEEK_MAX;
    if ((flags & MSG_PEEK_) && (!(pk = kmalloc(pcap ? pcap : 1)) || !(hdr = kmalloc(sizeof *hdr)))) return -ENOMEM;
    while (1) {
        if (flags & MSG_PEEK_) {   /* the first datagram, left queued */
            size_t full = 0;
            long n = sock_peek_copy(s, pk, pcap, 0, &full, hdr);
            if (n != 0) {
                if (n < 0) n = 0;   /* an empty datagram */
                if (n && iov_put(iov, niov, 0, pk, (size_t)n) != 0) return -EFAULT;
                recv_dgram_name(s, hdr, uaddr, klen);
                if (ts) ts_take(ts, hdr);
                if (full > (size_t)n && mflags) *mflags |= MSG_TRUNC_;
                return (long)((flags & MSG_TRUNC_) ? full : (size_t)n);
            }
        }
        uint64_t f = spin_lock_irq(&s->recv_lock);
        skb_t *skb = s->recv_head;
        if (s->so_error && s->domain == AF_PACKET) {   /* its device has gone: said once, before what is queued */
            int e = __atomic_exchange_n(&s->so_error, 0, __ATOMIC_ACQ_REL);
            spin_unlock_irq(&s->recv_lock, f);
            return -e;
        }
        if (skb && (flags & MSG_PEEK_)) { spin_unlock_irq(&s->recv_lock, f); continue; }   /* arrived meanwhile: peek again */
        if (skb) {
            s->recv_head = skb->next;
            if (!s->recv_head) s->recv_tail = NULL;
            sock_dgram_took(s, skb);
            spin_unlock_irq(&s->recv_lock, f);
            unix_dequeued(s);
            size_t n = skb->len < len ? skb->len : len;
            if (n && iov_put(iov, niov, 0, skb->data, n) != 0) {
                skb_free(skb);
                return -EFAULT;
            }
            recv_dgram_name(s, skb, uaddr, klen);
            if (ts) ts_take(ts, skb);
            size_t full = skb->len;
            skb_free(skb);   /* a datagram: what did not fit is dropped */
            if (full > n && mflags) *mflags |= MSG_TRUNC_;
            return (long)((flags & MSG_TRUNC_) ? full : n);
        }
        /* a seqpacket pair whose peer is gone reads end of file, as on Linux.
         * Rust's Command::spawn waits on such a pair for exec to close it; without
         * this VS Code's proxy resolver (gsettings monitor) hung the main process. */
        if (s->domain == AF_UNIX && s->unix_seqpacket && sock_at_eof(s)) {
            spin_unlock_irq(&s->recv_lock, f);
            if (klen) *klen = 0;
            return sock_eof_rc(s);
        }
        if (nonblock) { spin_unlock_irq(&s->recv_lock, f); return -EAGAIN; }
        if (rcv_deadline && kernel_ticks >= rcv_deadline) {
            spin_unlock_irq(&s->recv_lock, f); return -EAGAIN;   /* SO_RCVTIMEO */
        }
        sleep_on_locked_until(&s->recv_wait, &s->recv_lock, f, rcv_deadline);
        if (task_has_actionable_signal()) return -EINTR;
    }
}

/* recv into iovecs the caller checked with access_ok; never netlink.
 * *mflags (may be NULL) collects the msg_flags recvmsg reports. */
#define MSG_ERRQUEUE_ 0x2000

/* Receive flags with nothing to give, as Linux: MSG_ERRQUEUE on an INET socket
 * reads the error queue, empty here: EAGAIN; MSG_OOB on a stream asks for
 * urgent data, which Ranix never holds: EINVAL. Both read data instead (LTP
 * recv01, recvmsg01). */
static long recv_flags_refused(const socket_t *s, int flags)
{
    if ((flags & MSG_ERRQUEUE_) && (s->domain == AF_INET || s->domain == AF_INET6)) return -EAGAIN;
    if ((flags & MSG_OOB_) && s->type == SOCK_STREAM) return -EINVAL;
    return 0;
}

static long do_recviov(vfs_file_t *f, const k_iovec *iov, uint64_t niov, int flags, int *mflags,
                       void *uaddr, uint32_t *klen, skb_tstamp_t *ts)
{
    socket_t *s = file_sock(f);
    if (!s) return sock_fd_err(f);
    int nonblock = sock_nonblocking(f, flags);
    long rf = recv_flags_refused(s, flags);
    if (rf) return rf;
    uint64_t rcv_deadline = s->rcv_timeo ? kernel_ticks + s->rcv_timeo : 0;

    if (s->type == SOCK_STREAM) {
        return recvfrom_stream(s, iov, niov, nonblock, uaddr, klen, rcv_deadline, ts, flags & MSG_PEEK_);
    }

    return recvfrom_dgram(s, iov, niov, nonblock, flags, mflags, uaddr, klen, rcv_deadline, ts);
}

static long recvfrom_file(vfs_file_t *f, void *buf, size_t len, int flags, void *uaddr, uint32_t *klen)
{
    socket_t *s = file_sock(f);
    if (!s) return sock_fd_err(f);
    if (!access_ok(buf, len)) return -EFAULT;

    if (s->domain == AF_NETLINK) {
        return recvfrom_netlink(s, buf, len, flags, sock_nonblocking(f, flags), uaddr, klen);
    }
    k_iovec v = { buf, len };
    return do_recviov(f, &v, 1, flags, NULL, uaddr, klen, NULL);
}

static long sys_recvfrom(int fd, void *buf, size_t len, int flags,
                         void *uaddr, uint32_t *addrlen)
{
    FDGET(f, fd);
    if (!uaddr || !addrlen) return recvfrom_file(f.file, buf, len, flags, NULL, NULL);
    uint32_t l;
    if (copy_from_user(&l, addrlen, sizeof(l)) != 0) return -EFAULT;
    if ((int)l < 0) return -EINVAL;
    long r = recvfrom_file(f.file, buf, len, flags, uaddr, &l);
    if (r >= 0 && copy_to_user(addrlen, &l, sizeof(l)) != 0) return -EFAULT;
    return r;
}

/* sendmsg/recvmsg — vectored send/receive + SCM_RIGHTS fd-passing over AF_UNIX.
 * Plain data delegates to the tested sendto/recvfrom/read/write paths. */
/* The user's struct msghdr: pointers and size_t lengths are the user's
 * word size (56 bytes on a 64-bit machine, 28 on o32), as in Linux. */
typedef struct {
    void     *msg_name;
    uint32_t  msg_namelen;
    k_iovec  *msg_iov;
    size_t    msg_iovlen;
    void     *msg_control;
    size_t    msg_controllen;
    int       msg_flags;
} k_msghdr;
#define MSG_NAMELEN_OFF    __builtin_offsetof(k_msghdr, msg_namelen)
#define MSG_CONTROLLEN_OFF __builtin_offsetof(k_msghdr, msg_controllen)
#define MSG_FLAGS_OFF      __builtin_offsetof(k_msghdr, msg_flags)

typedef struct { size_t cmsg_len; int cmsg_level; int cmsg_type; } k_cmsghdr;
#define CMSG_ALIGN_(n) (((n) + sizeof(size_t) - 1) & ~(sizeof(size_t) - 1))
#define SOL_SOCKET_  ARCH_SOL_SOCKET   /* control messages carry the user's number */
#define SCM_RIGHTS_  1
#define MSG_CTRUNC_  8

/* A datagram or seqpacket message sent in pieces is one message however many
 * pieces it comes in, as Linux: gathered here. Sent piece by piece, "one"+"two"
 * on UDP arrived as two datagrams (LTP sendmmsg01). AF_UNIX without a name goes
 * through its peer's queue and may wait; the rest (UDP, raw, packet, a named
 * AF_UNIX send) through sock_sendto with kernel data. */
static long sendmsg_gather(socket_t *s, int nonblock, int flags, const k_msghdr *m, const k_iovec *iov)
{
    int unix_peer = s->domain == AF_UNIX && !m->msg_name;
    size_t want = 0;
    for (uint64_t i = 0; i < m->msg_iovlen; i++) want += (size_t)iov[i].len;
    if (want > (unix_peer ? UNIX_DGRAM_MAX : 65535)) return -EMSGSIZE;
    uint8_t *kb = kmalloc(want ? want : 1);
    if (!kb) return -ENOMEM;
    size_t dl = 0;
    for (uint64_t i = 0; i < m->msg_iovlen; i++) {
        if (iov[i].len && copy_from_user(kb + dl, iov[i].base, (size_t)iov[i].len) != 0) { kfree(kb); return -EFAULT; }
        dl += (size_t)iov[i].len;
    }
    long r;
    if (unix_peer) {
        /* A datagram socket connect()ed to a name has no peer object: glibc's
         * syslog and logger send header and text as two pieces to /dev/log,
         * and took ENOTCONN, so every syslog line was lost or (LOG_CONS) went
         * to the console. The gathered message goes by the name, as send() does. */
        r = unix_by_name(s) ? unix_dgram_user(s, kb, dl, nonblock, BUF_KERNEL, NULL, 0)
                            : unix_send_wait(s, kb, dl, nonblock);
    } else if (!tcp_more_hold(s, kb, dl, flags, BUF_KERNEL, &r)) {
        r = sock_sendto(s, nonblock, kb, dl, m->msg_name, m->msg_namelen, BUF_KERNEL);
    }
    kfree(kb);
    return r;
}

static long sendmsg_kmsg(vfs_file_t *f, k_msghdr m, int flags);

/* sendmsg(2) on a file the caller holds: also sendmmsg's each message, and
 * io_uring's SENDMSG, run in the submitter, so its root, credentials and fd table
 * apply, as a worker inheriting them does on Linux (CVE-2020-29373: io_uring past
 * a chroot). net_recvmsg_file the same. */
long net_sendmsg_file(vfs_file_t *f, const void *umsg, int flags)
{
    socket_t *s = file_sock(f);
    if (!s) return sock_fd_err(f);
    if (sock_oob_refused(s, flags)) return -EOPNOTSUPP;
    k_msghdr m;
    if (copy_from_user(&m, umsg, sizeof(m)) != 0) return -EFAULT;
    return sock_epipe(sendmsg_kmsg(f, m, flags), flags);
}

static long sys_sendmsg(int fd, const void *umsg, int flags)
{
    FDGET(f, fd);
    return net_sendmsg_file(f.file, umsg, flags);
}

/* writev on a socket: one message of all the pieces, as Linux's
 * sock_write_iter does through sendmsg. Written piece by piece, a datagram
 * socket sent one datagram per piece: systemd's executor reports a resolved
 * user as writev(uid, gid, unit) and PID 1 took the 4-byte first datagram for
 * a short message, so every User= service failed with 217/USER. */
long sock_writev(vfs_file_t *f, const void *uiov, int cnt)
{
    k_msghdr m;
    memset(&m, 0, sizeof(m));
    m.msg_iov = (void *)uiov;
    m.msg_iovlen = (uint64_t)cnt;
    return sock_epipe(sendmsg_kmsg(f, m, 0), 0);
}

/* Each control message of a send says its own length, header included, and has to
 * lie in the buffer (cmsg(3)); one that does not ends the send before anything of
 * it moves. *rights: the one with the descriptors, wherever it stands, or NULL. */
static int cmsg_rights(uint8_t *cb, size_t clen, k_cmsghdr **rights)
{
    *rights = NULL;
    for (size_t at = 0; at + sizeof(k_cmsghdr) <= clen; ) {
        k_cmsghdr *c = (k_cmsghdr *)(cb + at);
        if (c->cmsg_len < sizeof(*c) || c->cmsg_len > clen - at) return -EINVAL;
        if (!*rights && c->cmsg_level == SOL_SOCKET_ && c->cmsg_type == SCM_RIGHTS_) *rights = c;
        at += CMSG_ALIGN_(c->cmsg_len);
    }
    return 0;
}

static long sendmsg_kmsg(vfs_file_t *f, k_msghdr m, int flags)
{
    socket_t *s = file_sock(f);
    if (!s) return sock_fd_err(f);
    /* no data: nothing to send on a stream; a datagram is still one message,
     * empty, and may carry descriptors (systemd's send_one_fd) */
    if (m.msg_iovlen == 0 && (s->type == SOCK_STREAM || s->domain == AF_NETLINK || s->domain == AF_PACKET)) return 0;
    /* Linux: a name of length 0 is no name, a longer one is cut to the maximum */
    if (m.msg_namelen == 0) m.msg_name = NULL;
    if (m.msg_iovlen > 1024 || (int)m.msg_namelen < 0) return m.msg_iovlen > 1024 ? -EMSGSIZE : -EINVAL;   /* Linux UIO_MAXIOV; a negative name length */
    if (m.msg_namelen > SOCK_ADDR_MAX) m.msg_namelen = SOCK_ADDR_MAX;
    if (m.msg_iovlen > 64) {
        /* A stream may take part of it: the caller sends the rest. Firefox's IPC
         * gathers long messages from hundreds of pieces. */
        if (m.msg_iovlen > 1024 || s->type != SOCK_STREAM) return -EINVAL;
        m.msg_iovlen = 64;
    }
    k_iovec iov[64];
    if (copy_from_user(iov, m.msg_iov, (size_t)m.msg_iovlen * sizeof(k_iovec)) != 0) return -EFAULT;
    { long bad = sock_iov_import(iov, m.msg_iovlen); if (bad) return bad; }
    /* the whole message before any of it moves, as Linux's import_iovec */
    for (uint64_t i = 0; i < m.msg_iovlen; i++)
        if (!access_ok(iov[i].base, (size_t)iov[i].len)) return -EFAULT;

    if (s->domain == AF_NETLINK)
        return nl_sendv(s, iov, m.msg_iovlen, m.msg_name, m.msg_namelen, BUF_USER);

    /* SCM_RIGHTS fd-passing — AF_UNIX only: collect the sender's files, hold an
     * in-flight reference on each, and deliver them with the data in one skb. */
    if (m.msg_control && m.msg_controllen >= sizeof(k_cmsghdr)) {
        if (s->domain == AF_UNIX) {
            uint8_t cb[sizeof(k_cmsghdr) + SKB_SCM_MAX * sizeof(int)];
            size_t clen = m.msg_controllen < sizeof(cb) ? m.msg_controllen : sizeof(cb);
            if (copy_from_user(cb, m.msg_control, clen) != 0) return -EFAULT;
            if (m.msg_controllen > sizeof(cb)) {
                kprintf(KERN_WARN "sendmsg: control %lu bytes too long\n", (unsigned long)m.msg_controllen);
                return -EINVAL;
            }
            k_cmsghdr *ch;
            if (cmsg_rights(cb, clen, &ch) < 0) return -EINVAL;
            if (ch) {
                int nfd = (int)((ch->cmsg_len - sizeof(k_cmsghdr)) / sizeof(int));   /* no more than cb holds: SKB_SCM_MAX */
                int *cfds = (int *)((uint8_t *)ch + sizeof(k_cmsghdr));
                process_t *p = task_current();
                KARRAY(void *, files, nfd); int nf = 0;   /* 1 KB on the stack before */
                if (!files && nfd) return -ENOMEM;
                for (int i = 0; i < nfd; i++) {
                    vfs_file_t *vf = fget_raw(p->fds, cfds[i]);   /* atomic in-flight ref; O_PATH passes too */
                    if (!vf) { for (int j = 0; j < nf; j++) fput(files[j]); return -EBADF; }
                    files[nf++] = vf;
                }
                /* a stream takes the first skb's worth now, the caller sends the
                 * rest; a datagram goes whole, with its files */
                size_t want = 0;
                for (uint64_t i = 0; i < m.msg_iovlen; i++) want += (size_t)iov[i].len;
                size_t dcap = s->type == SOCK_STREAM ? SKB_DATA_MAX : UNIX_DGRAM_MAX;
                if (s->type != SOCK_STREAM && want > dcap) {
                    for (int j = 0; j < nf; j++) fput(files[j]); return -EMSGSIZE;
                }
                if (want > dcap) want = dcap;
                uint8_t *dbuf = kmalloc(want ? want : 1); size_t dl = 0;
                if (!dbuf) { for (int j = 0; j < nf; j++) fput(files[j]); return -ENOMEM; }
                for (uint64_t i = 0; i < m.msg_iovlen && dl < want; i++) {
                    size_t c = iov[i].len; if (c > want - dl) c = want - dl;
                    if (c && copy_from_user(dbuf + dl, iov[i].base, c) != 0) {
                        kfree(dbuf);
                        for (int j = 0; j < nf; j++) fput(files[j]); return -EFAULT;
                    }
                    dl += c;
                }
                int r = unix_by_name(s) ? unix_scm_by_name(s, m.msg_name, m.msg_namelen, dbuf, dl, files, nf)
                                        : unix_send_scm(s, dbuf, (uint16_t)dl, files, nf);
                kfree(dbuf);
                if (r < 0) { for (int j = 0; j < nf; j++) fput(files[j]); return r; }
                return r;
            }
        }
    }

    /* a message socket's pieces are one message (sendmsg_gather) */
    if (s->type != SOCK_STREAM) {
        if (m.msg_iovlen > 1) return sendmsg_gather(s, sock_nonblocking(f, flags), flags, &m, iov);
        if (!m.msg_iovlen || !iov[0].len) return sendto_file(f, NULL, 0, flags, m.msg_name, m.msg_namelen);
    }

    long total = 0;
    for (uint64_t i = 0; i < m.msg_iovlen; i++) {
        if (iov[i].len == 0) continue;
        long r = sendto_file(f, iov[i].base, (size_t)iov[i].len, flags, m.msg_name, m.msg_namelen);
        if (r < 0) return total ? total : r;
        total += r;
        if ((uint64_t)r < iov[i].len) break;   /* short write: stop */
    }
    return total;
}

/* recvmsg's control buffer, filled as Linux's put_cmsg fills it: a message
 * that does not fit is cut to the room left (its cmsg_len says so) and sets
 * MSG_CTRUNC; with no buffer, or less room than a header, nothing is written
 * and MSG_CTRUNC is set. */
typedef struct { char *ctl; size_t room, used; int trunc; } cmsg_out_t;

static void cmsg_out_init(cmsg_out_t *o, const k_msghdr *m)
{
    o->ctl = m->msg_control;
    o->room = m->msg_control ? (size_t)m->msg_controllen : 0;
    o->used = 0;
    o->trunc = 0;
}

/* 0 when the whole message reached the caller's buffer; else the caller is
 * told by MSG_CTRUNC, and what the message carried (descriptors) is undone */
static int cmsg_put_lv(cmsg_out_t *o, int level, int type, const void *data, size_t dlen)
{
    if (!o->ctl || o->room < sizeof(k_cmsghdr)) { o->trunc = 1; return -1; }
    size_t full = sizeof(k_cmsghdr) + dlen, cl = full;
    if (cl > o->room) { o->trunc = 1; cl = o->room; }
    k_cmsghdr h = { cl, level, type };
    char *dst = o->ctl + o->used;
    if (copy_to_user(dst, &h, sizeof(h)) != 0 ||
        (cl > sizeof(h) && copy_to_user(dst + sizeof(h), data, cl - sizeof(h)) != 0)) {
        o->room = 0;                                     /* unwritable: no more */
        o->trunc = 1;
        return -1;
    }
    size_t space = CMSG_ALIGN_(full);
    if (space > o->room) space = o->room;
    o->used += space; o->room -= space;
    return cl == full ? 0 : -1;
}

static int cmsg_put(cmsg_out_t *o, int type, const void *data, size_t dlen)
{
    return cmsg_put_lv(o, SOL_SOCKET_, type, data, dlen);
}

/* Descriptors this receive installed whose numbers never reached the caller
 * (its control buffer could not take them): taken back, as Linux's
 * receive_fd_user installs one only after its number is written. Only the
 * file this receive put there is removed; the caller holds it, so that no other
 * file can be at its address. */
static void cmsg_fds_undo(fd_table_t *t, const int *fds, vfs_file_t *const *files, int n)
{
    for (int i = 0; i < n; i++) {
        vfs_file_t *f = fd_remove_same(t, fds[i], files[i]);
        if (f) fput(f);
    }
}

/* IPV6_PKTINFO (50: the destination address and the interface it came in
 * on) and IPV6_HOPLIMIT (52: the hop limit it came with), at level
 * IPPROTO_IPV6, for the socket that asked (RFC 3542 6) */
static void cmsg_put_ip6(cmsg_out_t *o, const socket_t *s, const skb_tstamp_t *ts)
{
    if (!ts->ip6) return;
    if (s->ip6_recvpktinfo) {
        struct { in6_addr_t addr; int32_t ifindex; } pi = { ts->dst, ts->ifindex };
        cmsg_put_lv(o, 41, 50, &pi, sizeof(pi));
    }
    uint32_t v4;
    if (s->ip6_recvhoplimit && !in6_v4mapped(&ts->dst, &v4)) {
        int h = ts->hops;
        cmsg_put_lv(o, 41, 52, &h, sizeof(h));
    }
}

/* The same for a datagram that came over IPv4 (ip(7)): IP_PKTINFO (8), the
 * interface, our address to answer from and the address in its header, which
 * differ for a broadcast; and IP_TTL (2). */
static void cmsg_put_ip4(cmsg_out_t *o, const socket_t *s, const skb_tstamp_t *ts)
{
    uint32_t dst;
    if (!ts->ip6 || !in6_v4mapped(&ts->dst, &dst)) return;
    if (s->ip4_recvpktinfo) {
        netdev_t *d = net_dev_by_index(s->net_ns, ts->ifindex);
        int group = dst >= 0xE0000000u || (d && d->mask != 0xffffffffu && dst == (d->ip | ~d->mask));
        struct { int32_t ifindex; uint32_t spec_dst, addr; } pi =
            { ts->ifindex, htonl(group ? (d ? d->ip : 0) : dst), htonl(dst) };
        cmsg_put_lv(o, 0, 8, &pi, sizeof(pi));
    }
    if (s->ip4_recvttl) {
        int ttl = ts->hops;
        cmsg_put_lv(o, 0, 2, &ttl, sizeof(ttl));
    }
}

/* SO_TIMESTAMP's control message for a skb made at sec.nsec: SCM_TIMESTAMP
 * (29) with the arch's struct timeval, SCM_TIMESTAMPNS (35) with its struct
 * timespec, or with SO_TS_NEW SCM_TIMESTAMP_NEW (63) / SCM_TIMESTAMPNS_NEW
 * (64) with two 64-bit fields, which a 32-bit libc with a 64-bit time_t asks for. */
static void cmsg_put_tstamp(cmsg_out_t *o, const socket_t *s, int64_t sec, int32_t nsec)
{
    if (!(s->so_tstamp & SO_TS_ON)) return;
    int ns = (s->so_tstamp & SO_TS_NS) != 0;
    int64_t frac = ns ? nsec : nsec / 1000;
    if (s->so_tstamp & SO_TS_NEW) {
        int64_t v[2] = { sec, frac };
        cmsg_put(o, ns ? 64 : 63, v, sizeof(v));
    } else {
        long v[2] = { (long)sec, (long)frac };
        cmsg_put(o, ns ? 35 : 29, v, sizeof(v));
    }
}

/* Writes back msg_controllen and msg_flags (MSG_CTRUNC, MSG_TRUNC). */
static void cmsg_out_done(const cmsg_out_t *o, void *umsg, int mflags)
{
    if (o->used) { size_t cl = o->used; copy_to_user((char *)umsg + MSG_CONTROLLEN_OFF, &cl, sizeof(cl)); }
    if (o->trunc) mflags |= MSG_CTRUNC_;
    if (mflags) copy_to_user((char *)umsg + MSG_FLAGS_OFF, &mflags, sizeof(mflags));
}

/* Unix recvmsg control data in Linux's order: the timestamp (datagrams only;
 * Linux gives none on a stream), SCM_CREDENTIALS when this socket asked with
 * SO_PASSCRED, then the passed files as new fds (SCM_RIGHTS). */
static void recvmsg_unix_cmsg(socket_t *s, void *umsg, k_msghdr m,
                              int have_cred, int32_t cr_pid, uint32_t cr_uid, uint32_t cr_gid,
                              uint64_t cr_since,
                              const skb_tstamp_t *ts,
                              void **cfiles, int ncf, int truncated, int msg_trunc)
{
    cmsg_out_t o;
    cmsg_out_init(&o, &m);
    if (ts->set && s->type != SOCK_STREAM) cmsg_put_tstamp(&o, s, ts->sec, ts->nsec);
    if (s->so_passcred && have_cred) {
        /* as the receiver sees the sender, as Linux's scm_recv: the pid in its
         * pid namespace (0 when the sender is not visible there), the ids in
         * its user namespace (the overflow id when unmapped) */
        user_namespace_t *uns = current_user_ns();
        uint32_t cred[3] = { (uint32_t)pid_to_user((pid_t)cr_pid),   /* struct ucred */
                             from_kuid(uns, cr_uid), from_kgid(uns, cr_gid) };
        cmsg_put(&o, 2 /* SCM_CREDENTIALS */, cred, sizeof(cred));
    }
    /* SCM_PIDFD with SO_PASSPIDFD, after the credentials as in Linux: a new
     * pidfd of the sender, or the negative errno when it is gone. The fd is
     * made only when the whole message fits, so a cut one leaks no fd. */
    if (s->so_passpidfd && have_cred) {
        if (!o.ctl || o.room < sizeof(k_cmsghdr) + sizeof(int)) o.trunc = 1;
        else {
            int pfd = pidfd_open_since((pid_t)cr_pid, cr_since, 0);
            FDGET(pf, pfd);
            if (cmsg_put(&o, 4 /* SCM_PIDFD */, &pfd, sizeof(pfd)) && pf.file)
                cmsg_fds_undo(task_current()->fds, &pfd, &pf.file, 1);
        }
    }
    if (ncf > 0) {                                       /* install fds + build cmsg */
        process_t *p = task_current();
        int maxfds = (o.ctl && o.room >= sizeof(k_cmsghdr))
                   ? (int)((o.room - sizeof(k_cmsghdr)) / sizeof(int)) : 0;
        int newfds[SKB_SCM_MAX]; vfs_file_t *newf[SKB_SCM_MAX]; int nf = 0;
        for (int i = 0; i < ncf; i++) {
            vfs_file_t *vf = (vfs_file_t *)cfiles[i];
            /* no room in the buffer or the table: MSG_CTRUNC, as Linux */
            int nfd = nf < maxfds && !(p->asess && !asess_file_allowed(vf)) ? fd_alloc(p->fds, vf) : -1;
            if (nfd >= 0) { newfds[nf] = nfd; newf[nf++] = vf; }
            else { fput(vf); truncated = 1; }
        }
        if (nf > 0 && cmsg_put(&o, SCM_RIGHTS_, newfds, (size_t)nf * sizeof(int)))
            cmsg_fds_undo(p->fds, newfds, newf, nf);
        for (int i = 0; i < nf; i++) fput(newf[i]);
    }
    if (truncated) o.trunc = 1;
    cmsg_out_done(&o, umsg, msg_trunc ? MSG_TRUNC_ : 0);
}

/* recvmsg on a netlink socket: the group the message went to with
 * NETLINK_PKTINFO, and with SO_PASSCRED who sent it. The kernel's credentials
 * are all 0; udev drops a datagram that comes without them. The ids are what
 * the receiver's user namespace calls them, as Linux's scm_recv: root outside
 * reads as the overflow id in one that does not map it. An empty iovec is how
 * MSG_PEEK|MSG_TRUNC callers size the next datagram. */
static long recvmsg_netlink(socket_t *s, int nonblock, int flags, void *umsg, k_msghdr m, k_iovec *iov)
{
    int mflags = 0;
    nl_from_t from = { 0 };
    long r = netlink_recv(s, iov, m.msg_iovlen, flags, nonblock, &mflags, &from, BUF_USER);
    if (r < 0) return r;
    if (m.msg_name) {
        sockaddr_nl_t a = nl_from_name(&from);
        uint32_t have = m.msg_namelen < sizeof(a) ? m.msg_namelen : sizeof(a);
        uint32_t full = sizeof(a);
        copy_to_user(m.msg_name, &a, have);
        copy_to_user((char *)umsg + MSG_NAMELEN_OFF, &full, sizeof(full)); /* msg_namelen */
    }
    cmsg_out_t o;
    cmsg_out_init(&o, &m);
    if (s->nl_pktinfo) cmsg_put_lv(&o, SOL_NETLINK, NETLINK_PKTINFO, &from.group, sizeof(from.group));
    if (s->so_passcred) {
        user_namespace_t *uns = current_user_ns();
        uint32_t cred[3] = { from.pid ? (uint32_t)pid_to_user(from.pid) : 0,   /* struct ucred */
                             from_kuid(uns, from.uid), from_kgid(uns, from.gid) };
        cmsg_put(&o, 2 /* SCM_CREDENTIALS */, cred, sizeof(cred));
    }
    cmsg_out_done(&o, umsg, mflags);
    return r;
}

/* AF_UNIX: dequeue ourselves so we can coalesce stream data AND pick up any
 * passed files (SCM_RIGHTS) the consumed skbs carry. *klen: the room for the
 * sender's name, then the name's length, 0 when it has none. */
static long recvmsg_unix(socket_t *s, int nonblock, int flags, void *umsg, k_msghdr m, k_iovec *iov, uint32_t *klen)
{
    if (flags & MSG_PEEK_) {
        /* the bytes (or the first datagram) left queued; passed descriptors and
         * credentials come with the read that takes them */
        int mf = 0;
        long r = s->type == SOCK_STREAM
               ? recvfrom_stream(s, iov, m.msg_iovlen, nonblock, m.msg_name, klen, 0, NULL, 1)
               : recvfrom_dgram(s, iov, m.msg_iovlen, nonblock, flags, &mf, m.msg_name, klen, 0, NULL);
        if (r >= 0 && mf && copy_to_user((char *)umsg + MSG_FLAGS_OFF, &mf, sizeof mf) != 0) return -EFAULT;
        return r;
    }
    size_t cap = 0;
    for (uint64_t i = 0; i < m.msg_iovlen; i++) cap += (size_t)iov[i].len;
    size_t total = 0; uint64_t iidx = 0; size_t ioff = 0;
    /* the passed files, taken only when a message carries some (1 KB on the
     * stack for every receive before) */
    void **cfiles __attribute__((cleanup(kptr_put))) = NULL;
    int ncf = 0, truncated = 0, fault = 0;
    int have_cred = 0; int32_t cr_pid = 0; uint32_t cr_uid = 0, cr_gid = 0;
    uint64_t cr_since = 0;
    skb_tstamp_t ts = { 0, 0, 0 };
    int msg_trunc = 0;
    size_t full = 0;   /* a cut datagram's real length */
    uint32_t room = *klen;
    *klen = 0;

    /* a datagram socket takes one message even into no room: it waits for one
     * (or EAGAIN), as Linux, and an empty one is how descriptors travel alone */
    uint64_t deadline = s->rcv_timeo ? kernel_ticks + s->rcv_timeo : 0;
    while (total < cap || (s->type != SOCK_STREAM && !have_cred)) {
        uint64_t f = spin_lock_irq(&s->recv_lock);
        skb_t *skb = s->recv_head;
        if (!skb) {
            spin_unlock_irq(&s->recv_lock, f);
            if (total > 0) break;                       /* return what we have */
            if (sock_at_eof(s)) return sock_eof_rc(s);
            if (nonblock) return -EAGAIN;
            uint64_t f2 = spin_lock_irq(&s->recv_lock);
            if (s->recv_head) { spin_unlock_irq(&s->recv_lock, f2); continue; }
            if (sock_at_eof(s)) { spin_unlock_irq(&s->recv_lock, f2); return sock_eof_rc(s); }
            if (deadline && kernel_ticks >= deadline) { spin_unlock_irq(&s->recv_lock, f2); return -EAGAIN; }   /* SO_RCVTIMEO */
            sleep_on_locked_until(&s->recv_wait, &s->recv_lock, f2, deadline);
            if (task_has_actionable_signal()) return -EINTR;
            continue;
        }
        /* Passed files stay with their own bytes: one read never spans them,
         * or a caller sized for one message would lose the next one's. */
        if (skb->scm_nfiles && total > 0) {
            spin_unlock_irq(&s->recv_lock, f);
            break;
        }
        s->recv_head = skb->next;
        if (!s->recv_head) s->recv_tail = NULL;
        sock_dgram_took(s, skb);
        spin_unlock_irq(&s->recv_lock, f);
        unix_dequeued(s);
        if (!have_cred) {
            have_cred = 1;
            cr_pid = skb->cred_pid; cr_uid = skb->cred_uid; cr_gid = skb->cred_gid;
            cr_since = skb->cred_since;
            ts.sec = skb->tstamp_sec; ts.nsec = skb->tstamp_nsec; ts.set = 1;
            if (s->type == SOCK_STREAM) recv_stream_name(s, m.msg_name, klen, room);
            else { *klen = room; recv_dgram_name(s, skb, m.msg_name, klen); }
        }

        size_t off = 0;                                  /* scatter into iovecs */
        while (off < skb->len && total < cap) {
            while (iidx < m.msg_iovlen && iov[iidx].len == 0) iidx++;
            if (iidx >= m.msg_iovlen) break;
            size_t room = (size_t)iov[iidx].len - ioff;
            size_t c = (skb->len - off < room) ? (size_t)(skb->len - off) : room;
            if (copy_to_user((char *)iov[iidx].base + ioff, skb->data + off, c) != 0) {
                fault = 1;
                break;
            }
            off += c; total += c; ioff += c;
            if (ioff == iov[iidx].len) { iidx++; ioff = 0; }
        }
        unix_inflight_del(skb->scm_files, skb->scm_nfiles);
        for (int j = 0; j < skb->scm_nfiles; j++) {      /* collect fds once */
            if (!cfiles) cfiles = kmalloc_buf(sizeof(void *) * SKB_SCM_MAX);
            if (cfiles && ncf < SKB_SCM_MAX) cfiles[ncf++] = skb->scm_files[j];
            else { fput((vfs_file_t *)skb->scm_files[j]); truncated = 1; }
        }
        skb->scm_nfiles = 0;
        if (off < skb->len && s->type != SOCK_STREAM) {  /* a datagram: the rest is lost */
            msg_trunc = 1;
            full = skb->len;
            skb_free(skb);
            break;
        }
        if (off < skb->len) {                            /* iov full mid-skb: requeue */
            skb->data += off; skb->len -= (uint16_t)off;
            uint64_t f2 = spin_lock_irq(&s->recv_lock);
            skb->next = s->recv_head; s->recv_head = skb;
            if (!s->recv_tail) s->recv_tail = skb;
            spin_unlock_irq(&s->recv_lock, f2);
            break;
        }
        skb_free(skb);
        if (ncf > 0 || s->type != SOCK_STREAM)            /* one message per call */
            break;
    }

    recvmsg_unix_cmsg(s, umsg, m, have_cred, cr_pid, cr_uid, cr_gid, cr_since, &ts,
                      cfiles, ncf, truncated, msg_trunc);
    if (fault && !total) return -EFAULT;
    return (long)((msg_trunc && (flags & MSG_TRUNC_)) ? full : total);
}

long net_recvmsg_file(vfs_file_t *f, void *umsg, int flags)
{
    socket_t *s = file_sock(f);
    if (!s) return sock_fd_err(f);
    k_msghdr m;
    if (copy_from_user(&m, umsg, sizeof(m)) != 0) return -EFAULT;
    size_t zerolen = 0; int zero32 = 0;
    if (copy_to_user((char *)umsg + MSG_CONTROLLEN_OFF, &zerolen, sizeof(zerolen)) != 0) return -EFAULT;
    if (copy_to_user((char *)umsg + MSG_FLAGS_OFF, &zero32, sizeof(zero32)) != 0) return -EFAULT; /* msg_flags */
    if (m.msg_iovlen > 1024 || (int)m.msg_namelen < 0) return m.msg_iovlen > 1024 ? -EMSGSIZE : -EINVAL;   /* Linux UIO_MAXIOV; a negative name length */
    if (m.msg_iovlen > 64) {
        if (m.msg_iovlen > 1024 || s->type != SOCK_STREAM) return -EINVAL;
        m.msg_iovlen = 64;
    }
    k_iovec iov[64];
    if (m.msg_iovlen &&
        copy_from_user(iov, m.msg_iov, (size_t)m.msg_iovlen * sizeof(k_iovec)) != 0) return -EFAULT;
    { long bad = sock_iov_import(iov, m.msg_iovlen); if (bad) return bad; }
    /* the whole message before any of it moves, as Linux's import_iovec */
    for (uint64_t i = 0; i < m.msg_iovlen; i++)
        if (!access_ok(iov[i].base, (size_t)iov[i].len)) return -EFAULT;

    { long rf = recv_flags_refused(s, flags); if (rf) return rf; }

    int nonblock = sock_nonblocking(f, flags);
    if (s->domain == AF_NETLINK) return recvmsg_netlink(s, nonblock, flags, umsg, m, iov);
    uint32_t nl = m.msg_namelen;
    if (s->domain == AF_UNIX) {
        if (m.msg_iovlen == 0 && s->type == SOCK_STREAM) return 0;
        long r = recvmsg_unix(s, nonblock, flags, umsg, m, iov, &nl);
        if (r >= 0 && m.msg_name) copy_to_user((char *)umsg + MSG_NAMELEN_OFF, &nl, sizeof(nl));
        return r;
    }

    /* TCP and UDP: scattered over all the iovecs, checked above. A datagram
     * socket takes a packet even into no room at all, and says it was cut. */
    if (iov_total(iov, m.msg_iovlen) == 0 && s->type == SOCK_STREAM) return 0;
    int mflags = 0;
    skb_tstamp_t ts = { 0, 0, 0 };
    long r = do_recviov(f, iov, m.msg_iovlen, flags, &mflags, m.msg_name, m.msg_name ? &nl : (uint32_t *)0, &ts);
    if (r >= 0 && m.msg_name) copy_to_user((char *)umsg + MSG_NAMELEN_OFF, &nl, sizeof(nl));
    if (r >= 0) {
        cmsg_out_t o;
        cmsg_out_init(&o, &m);
        if (ts.set) cmsg_put_tstamp(&o, s, ts.sec, ts.nsec);   /* UDP, TCP, raw, packet */
        if (ts.set && s->domain == AF_INET6) cmsg_put_ip6(&o, s, &ts);
        if (ts.set) cmsg_put_ip4(&o, s, &ts);
        cmsg_out_done(&o, umsg, mflags);
    }
    return r;
}

static long sys_recvmsg(int fd, void *umsg, int flags)
{
    FDGET(f, fd);
    return net_recvmsg_file(f.file, umsg, flags);
}

static long sock_name6(const in6_addr_t *ip, uint16_t port, void *uaddr, uint32_t *ulen)
{
    sockaddr_in6_t sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin6_family = AF_INET6;
    sa.sin6_port   = htons(port);
    sa.sin6_addr   = *ip;
    return sock_name_put_u(uaddr, &sa, sizeof(sa), ulen);
}

/* AF_UNIX: the family, then the name; len 0: it has none */
static long sock_name_unix(const char *name, uint32_t len, void *uaddr, uint32_t *ulen)
{
    unix_addr_t su;
    memset(&su, 0, sizeof(su));
    su.sun_family = AF_UNIX;
    memcpy(su.sun_path, name, len);
    return sock_name_put_u(uaddr, &su, (uint32_t)sizeof(su.sun_family) + len, ulen);
}

static long sys_getsockname(int fd, void *uaddr, uint32_t *uaddrlen)
{
    FDGET(f, fd);
    socket_t *s = file_sock(f.file);
    if (!s) return sock_fd_err(f.file);
    if (s->domain == AF_NETLINK) return nl_name_to_user(s, uaddr, uaddrlen, 0);
    if (s->domain == AF_UNIX) return sock_name_unix(s->unix_path, (uint32_t)unix_name_len(s), uaddr, uaddrlen);
    if (s->domain == AF_PACKET) {
        sockaddr_ll_t a;
        memset(&a, 0, sizeof(a));
        a.sll_family = AF_PACKET; a.sll_protocol = s->pk_proto; a.sll_ifindex = s->pk_ifindex;
        netdev_t *d = packet_dev(s, s->pk_ifindex);
        if (d) { a.sll_hatype = d == &d->net_ns->lo ? 772 : 1; a.sll_halen = 6; memcpy(a.sll_addr, d->mac, 6); }
        uint32_t kl;
        if (!uaddrlen || copy_from_user(&kl, uaddrlen, sizeof(kl)) != 0) return -EFAULT;
        if (sock_name_put(uaddr, &a, sizeof(a), &kl)) return -EFAULT;
        return copy_to_user(uaddrlen, &kl, sizeof(kl)) ? -EFAULT : 0;
    }
    if (s->domain == AF_INET6) return sock_name6(&s->local_ip6, s->local_port, uaddr, uaddrlen);
    if (s->v4mapped) {
        in6_addr_t a;
        uint32_t ip = s->local_ip ? s->local_ip : (s->remote_ip && s->dev ? s->dev->ip : 0);
        if ((s->remote_ip >> 24) == 127 && !s->local_ip) ip = 0x7f000001;
        if (ip) in6_set_v4mapped(&a, ip); else memset(&a, 0, sizeof(a));
        return sock_name6(&a, s->local_port, uaddr, uaddrlen);
    }
    sockaddr_in_t sa; memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port   = htons(s->local_port);
    /* bound to the wildcard: 0.0.0.0 until a peer picks the address it talks from */
    uint32_t ip = s->local_ip ? s->local_ip : (s->remote_ip && s->dev ? s->dev->ip : 0);
    if ((s->remote_ip >> 24) == 127 && !s->local_ip) ip = 0x7f000001;
    sa.sin_addr   = htonl(ip);
    return sock_name_put_u(uaddr, &sa, sizeof(sa), uaddrlen);
}

static long sys_getpeername(int fd, void *uaddr, uint32_t *addrlen)
{
    FDGET(f, fd);
    socket_t *s = file_sock(f.file);
    if (!s) return sock_fd_err(f.file);
    if (s->domain == AF_NETLINK) return nl_name_to_user(s, uaddr, addrlen, 1);
    if (s->domain == AF_UNIX) {
        const char *name;
        uint32_t len = unix_peer_name(s, &name);
        if (!len && (!s->unix_peer || s->unix_peer_left)) return -ENOTCONN;
        return sock_name_unix(name, len, uaddr, addrlen);
    }
    /* no peer: ENOTCONN, as Linux. An unconnected UDP socket answered
     * 0.0.0.0:0, and asyncio took its server socket for a connected one and
     * replied with send(), which failed (test_create_datagram_endpoint) */
    if (s->type == SOCK_RAW ? (s->domain == AF_INET && !s->remote_ip) : !s->remote_port) return -ENOTCONN;
    if (s->domain == AF_INET6) return sock_name6(&s->remote_ip6, s->remote_port, uaddr, addrlen);
    if (s->v4mapped) {
        in6_addr_t a;
        in6_set_v4mapped(&a, s->remote_ip);
        return sock_name6(&a, s->remote_port, uaddr, addrlen);
    }
    sockaddr_in_t sa; memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port   = htons(s->remote_port);
    sa.sin_addr   = htonl(s->remote_ip);
    return sock_name_put_u(uaddr, &sa, sizeof(sa), addrlen);
}

#define SO_SOL_SOCKET   1
#define SO_REUSEADDR    2
#define SO_TYPE         3
#define SO_ERROR        4
#define SO_SNDBUF       7
#define SO_RCVBUF       8
#define SO_KEEPALIVE    9
#define SO_NO_CHECK     11
#define SO_REUSEPORT   15
#define SO_RCVTIMEO    20
#define SO_SNDTIMEO    21
#define SO_ACCEPTCONN  30
#define SO_PROTOCOL    38
#define SO_DOMAIN      39
#define SO_BINDTODEVICE 25
#define SO_BINDTOIFINDEX 62
#define SO_IPPROTO_TCP  6
#define SO_TCP_NODELAY  1
#define SO_TCP_MAXSEG   2
#define SO_TCP_CORK     3
#define SO_TCP_INFO    11
/* options accepted as no-ops: settable but with no behavioral effect here.
 * Returning success (not ENOPROTOOPT) matches Linux for these known opts. */
#define SO_DONTROUTE    5
#define SO_BROADCAST    6
#define SO_LINGER      13
#define SO_PASSCRED    16
#define SO_PASSSEC     34
#define SO_PEERGROUPS  59   /* the peer's supplementary groups (AF_UNIX) */
#define SO_PASSPIDFD   76   /* recvmsg gives the sender as a pidfd (SCM_PIDFD) */
#define SO_PEERPIDFD   77   /* a pidfd of the peer (AF_UNIX) */
#define SO_PRIORITY    12
#define SO_BSDCOMPAT   14
#define SO_OOBINLINE   10
/* receive timestamps: the _OLD numbers carry the arch's timeval/timespec,
 * the _NEW ones two 64-bit fields (same numbers on every arch here) */
#define SO_TIMESTAMP_OLD    29
#define SO_TIMESTAMPNS_OLD  35
#define SO_TIMESTAMP_NEW    63
#define SO_TIMESTAMPNS_NEW  64

/* As Linux's sock_set_timestamp: on, SO_TIMESTAMP* chooses the timeval form
 * and SO_TIMESTAMPNS* the timespec one, _NEW the 64-bit layout; off, any of
 * the four clears them all. */
static void sock_set_tstamp(socket_t *s, int opt, int on)
{
	if (!on) { s->so_tstamp = 0; return; }
	int ns = opt == SO_TIMESTAMPNS_OLD || opt == SO_TIMESTAMPNS_NEW;
	int nw = opt == SO_TIMESTAMP_NEW || opt == SO_TIMESTAMPNS_NEW;
	s->so_tstamp = (uint8_t)(SO_TS_ON | (ns ? SO_TS_NS : 0) | (nw ? SO_TS_NEW : 0));
}

/* As Linux's sock_getsockopt: each name answers 1 only for its own form */
static int sock_get_tstamp(const socket_t *s, int opt)
{
	int on = (s->so_tstamp & SO_TS_ON) != 0, ns = (s->so_tstamp & SO_TS_NS) != 0;
	int nw = (s->so_tstamp & SO_TS_NEW) != 0;
	switch (opt) {
	case SO_TIMESTAMP_OLD:   return on && !nw && !ns;
	case SO_TIMESTAMPNS_OLD: return ns && !nw;
	case SO_TIMESTAMP_NEW:   return on && nw;
	default:                 return ns && nw;   /* SO_TIMESTAMPNS_NEW */
	}
}

/* Ranix-native firewall control: a setsockopt level whose option value is one
 * filter command line ("drop tcp dport 9999", "flush"); getsockopt renders the
 * current ruleset. Any socket fd works — the ruleset is global, not per-socket. */
#define SOL_RANIX_FILTER 0x52414e58   /* 'RANX' */
#define NF_RULE          1

struct k_timeval { int64_t tv_sec; int64_t tv_usec; };

/* SO_RCVTIMEO/SO_SNDTIMEO take the arch's struct timeval (two longs: 8 bytes
 * on a 32-bit arch); the _NEW numbers take two 64-bit fields everywhere,
 * which a 32-bit libc with a 64-bit time_t tries first (musl on MIPS). 1 for
 * the receive timeout, 2 for the send one, 0 neither; *wide: 64-bit fields. */
#define SO_RCVTIMEO_NEW 66
#define SO_SNDTIMEO_NEW 67
static int timeo_opt(int lv, int opt, int *wide)
{
	if (lv != SO_SOL_SOCKET) return 0;
	*wide = opt == SO_RCVTIMEO_NEW || opt == SO_SNDTIMEO_NEW;
	if (opt == SO_RCVTIMEO || opt == SO_RCVTIMEO_NEW) return 1;
	if (opt == SO_SNDTIMEO || opt == SO_SNDTIMEO_NEW) return 2;
	return 0;
}

static uint32_t tv_to_ticks(const struct k_timeval *tv)
{
	return (uint32_t)((uint64_t)tv->tv_sec * TIMER_HZ +
	                  (uint64_t)tv->tv_usec * TIMER_HZ / 1000000);
}

/* A TCP or UDP socket: the one whose levels are checked as Linux does. Raw,
 * ICMP and packet sockets keep their own levels (SOL_RAW, ICMPV6, ...),
 * accepted as before. */
static int sockopt_strict(socket_t *s)
{
	if (s->domain != AF_INET && s->domain != AF_INET6) return 0;
	return s->type == SOCK_STREAM || (s->type == SOCK_DGRAM && (s->proto == 0 || s->proto == 17));
}

/* Levels an inet socket answers to: SOL_SOCKET, IP (and IPv6 on an IPv6
 * socket), and its own protocol, TCP for a stream, UDP for a datagram. */
static int sockopt_level_ok(socket_t *s, int lv)
{
	if (lv == SO_SOL_SOCKET || lv == 0 /* IPPROTO_IP */) return 1;
	if (lv == 41 /* IPPROTO_IPV6 */) return s->domain == AF_INET6 || s->v4mapped;   /* an IPv6 socket on IPv4 still */
	if (lv == SO_IPPROTO_TCP) return s->type == SOCK_STREAM;
	if (lv == 17 /* IPPROTO_UDP */) return s->type == SOCK_DGRAM;
	return 0;
}

/* IPV6_ADDRFORM, as Linux: an IPv6 TCP or UDP socket connected to an IPv4
 * peer (v4-mapped) becomes an AF_INET socket, its names reported as
 * sockaddr_in from then on. Only to AF_INET (EINVAL), not a raw socket
 * (ENOPROTOOPT), one already IPv4 is EBUSY, unconnected ENOTCONN, a peer that
 * is not IPv4 or a v6only socket EADDRNOTAVAIL. It was ENOPROTOOPT (LTP
 * connect02). */
static long sock_ipv6_addrform(socket_t *s, int v)
{
	if (v != AF_INET) return -EINVAL;
	if (s->type != SOCK_STREAM && s->type != SOCK_DGRAM) return -ENOPROTOOPT;
	if (s->domain == AF_INET && !s->v4mapped) return -EBUSY;
	int connected = s->type == SOCK_STREAM ? s->tcp_state == TCP_ESTABLISHED : s->remote_port != 0;
	if (!connected) return -ENOTCONN;
	if (s->v6only || !s->v4mapped) return -EADDRNOTAVAIL;
	s->domain = AF_INET;
	s->v4mapped = 0;
	return 0;
}

/* An option name that exists at its level: Linux's numbering, the ones the
 * switch below keeps and those accepted with no effect. */
static int sockopt_known(socket_t *s, int lv, int opt)
{
	(void)s;
	switch (lv) {
	case SO_SOL_SOCKET:  return opt >= 1 && opt <= 80;
	case 0:              return opt >= 1 && opt <= 52;      /* IP_TOS .. IP_LOCAL_PORT_RANGE */
	case 41:             return opt >= 1 && opt <= 80;      /* IPV6_* */
	case SO_IPPROTO_TCP: return opt == SO_TCP_NODELAY || (opt >= SO_TCP_CORK && opt <= 6);
	case 17:             return opt == 1 || (opt >= 100 && opt <= 104);   /* UDP_CORK, UDP_ENCAP..UDP_GRO */
	}
	return 0;
}

/* SO_BINDTODEVICE / SO_BINDTOIFINDEX: the socket sends only through that
 * device, choosing among the device's routes (`ping -I wlan0`); "" or 0
 * unbinds. As Linux since 5.7: anyone may bind a socket that is not bound yet
 * (it only narrows its own sending; systemd-resolved binds its stub to lo as
 * an unprivileged user), changing a binding takes CAP_NET_RAW. Received
 * packets are not filtered by device. */
static long sock_bind_dev(socket_t *s, netdev_t *d)
{
	if (s->bound_dev && !net_capable(s->net_ns, CAP_NET_RAW)) return -EPERM;   /* over this network namespace */
	if (d) sock_register(s);   /* found there when d goes */
	s->bound_dev = d;
	if (d) s->dev = d;
	return 0;
}

static long sock_bind_to_index(socket_t *s, const void *val, uint32_t len)
{
	int idx = 0;
	if (len < sizeof(int)) return -EINVAL;
	if (copy_from_user(&idx, val, sizeof(int)) != 0) return -EFAULT;
	if (idx < 0) return -EINVAL;
	if (!idx) return sock_bind_dev(s, NULL);
	netdev_t *d = net_dev_by_index(s->net_ns, idx);
	return d ? sock_bind_dev(s, d) : -ENODEV;
}

static long sock_bind_to_device(socket_t *s, const void *val, uint32_t len)
{
	char name[IFNAMSIZ];
	memset(name, 0, sizeof(name));
	if (len > IFNAMSIZ - 1) len = IFNAMSIZ - 1;
	if (len && copy_from_user(name, val, len) != 0) return -EFAULT;
	if (!name[0]) return sock_bind_dev(s, NULL);
	netdev_t *d = net_dev_by_name(s->net_ns, name);
	return d ? sock_bind_dev(s, d) : -ENODEV;
}

/* SOL_NETLINK options take an int; those netlink.c does not handle are
 * accepted with no effect */
static long sockopt_netlink(socket_t *s, int opt, const void *val, uint32_t len)
{
	int v = 0;
	if (len < sizeof(int)) return -EINVAL;
	if (!val || copy_from_user(&v, val, sizeof(int)) != 0) return -EFAULT;
	long r = netlink_setsockopt(s, opt, v);
	return r == 1 ? 0 : r;
}

/* The ICMPv6 type filter (RFC 3542 3.2): a set bit blocks its type. Only a raw
 * ICMPv6 socket has one (another raw socket EOPNOTSUPP, the rest
 * ENOPROTOOPT); a shorter value sets that much of it, a longer the 32 bytes,
 * as Linux. */
static long icmp6_filter_set(socket_t *s, int opt, const void *val, uint32_t len)
{
	if (s->type != SOCK_RAW) return -ENOPROTOOPT;
	if (s->proto != IPPROTO_ICMPV6) return -EOPNOTSUPP;
	if (opt != 1 /* ICMP6_FILTER */) return -ENOPROTOOPT;
	if (len > sizeof(s->icmp6_filt)) len = sizeof(s->icmp6_filt);
	uint32_t f[8];
	memcpy(f, s->icmp6_filt, sizeof(f));
	if (len && (!val || copy_from_user(f, val, len) != 0)) return -EFAULT;
	uint64_t fl = spin_lock_irq(&gsock_lock);   /* delivery reads it under this */
	memcpy(s->icmp6_filt, f, sizeof(f));
	spin_unlock_irq(&gsock_lock, fl);
	return 0;
}

static long icmp6_filter_get(socket_t *s, int opt, void *val, uint32_t *len, uint32_t ulen)
{
	if (s->type != SOCK_RAW) return -ENOPROTOOPT;
	if (s->proto != IPPROTO_ICMPV6) return -EOPNOTSUPP;
	if (opt != 1 /* ICMP6_FILTER */) return -ENOPROTOOPT;
	uint32_t n = ulen < sizeof(s->icmp6_filt) ? ulen : (uint32_t)sizeof(s->icmp6_filt);
	if ((n && copy_to_user(val, s->icmp6_filt, n) != 0) || copy_to_user(len, &n, sizeof(n)) != 0) return -EFAULT;
	return 0;
}

/* IPv6 int options with an effect (RFC 3542, ipv6(7)): 0 or -errno when
 * handled, 1 when opt is not one of them. The hop limits take -1 (the
 * default) to 255; IPV6_MULTICAST_LOOP 0 or 1; IPV6_MULTICAST_IF an
 * interface or 0. */
static long ipv6_int_setopt(socket_t *s, int opt, int iv)
{
	switch (opt) {
	case 16: case 18:   /* IPV6_UNICAST_HOPS, IPV6_MULTICAST_HOPS */
		if (iv < -1 || iv > 255) return -EINVAL;
		if (opt == 16) s->ip6_uhops = (int16_t)(iv + 1); else s->ip6_mhops = (int16_t)(iv + 1);
		return 0;
	case 17:            /* IPV6_MULTICAST_IF */
		if (s->type == SOCK_STREAM) return -ENOPROTOOPT;
		if (iv && !net_dev_by_index(s->net_ns, iv)) return -ENODEV;
		s->ip6_mcast_if = iv;
		return 0;
	case 19:            /* IPV6_MULTICAST_LOOP */
		if (iv != 0 && iv != 1) return -EINVAL;
		s->ip6_mloop_off = !iv;
		return 0;
	case 49: s->ip6_recvpktinfo = iv ? 1 : 0; return 0;    /* IPV6_RECVPKTINFO */
	case 51: s->ip6_recvhoplimit = iv ? 1 : 0; return 0;   /* IPV6_RECVHOPLIMIT */
	}
	return 1;
}

/* Their values read back: 1 when opt is not one of them. A hop limit not set
 * reads as Linux's default, 1 for multicast, the device's for unicast. */
static int ipv6_int_getopt(const socket_t *s, int opt, int *out)
{
	switch (opt) {
	case 16: *out = s->ip6_uhops ? s->ip6_uhops - 1 : s->dev ? s->dev->ip6_cnf.hop_limit : 64; return 0;
	case 18: *out = s->ip6_mhops ? s->ip6_mhops - 1 : 1; return 0;
	case 17: *out = s->ip6_mcast_if; return 0;
	case 19: *out = !s->ip6_mloop_off; return 0;
	case 49: *out = s->ip6_recvpktinfo; return 0;
	case 51: *out = s->ip6_recvhoplimit; return 0;
	}
	return 1;
}

/* IPPROTO_IPV6 and IPPROTO_ICMPV6 options of an IPv6 socket that have an
 * effect: 0 or -errno when handled, 1 when opt is not one of them. */
static long sockopt_ipv6(socket_t *s, int lv, int opt, const void *val, uint32_t len)
{
	if (lv == 58 /* IPPROTO_ICMPV6 */) return icmp6_filter_set(s, opt, val, len);
	if (opt == 20 || opt == 21) return ipv6_membership(s, opt, val, len);   /* IPV6_JOIN_GROUP, IPV6_LEAVE_GROUP */
	int iv;
	int out;
	if (ipv6_int_getopt(s, opt, &out) != 0) return 1;   /* not one of the int options below */
	if (len < sizeof(int)) return -EINVAL;
	if (!val || copy_from_user(&iv, val, sizeof(int)) != 0) return -EFAULT;
	return ipv6_int_setopt(s, opt, iv);
}

/* The options a socket family keeps at its own levels: 0 or -errno when
 * handled, 1 when they are not its. */
static long sockopt_family(socket_t *s, int lv, int opt, const void *val, uint32_t len)
{
	/* SOL_NETLINK: multicast group membership (kernel/net/netlink.c) */
	if (s->domain == AF_NETLINK && lv == SOL_NETLINK) return sockopt_netlink(s, opt, val, len);
	/* SOL_PACKET: versions, the TPACKET_V2 ring, memberships (kernel/net/packet.c) */
	if (s->domain == AF_PACKET && lv == 263 /* SOL_PACKET */) return packet_setsockopt(s, opt, val, len);
	if (s->domain == AF_INET6 && (lv == 41 || lv == 58)) return sockopt_ipv6(s, lv, opt, val, len);
	return 1;
}

/* setsockopt TCP_CORK and TCP_NODELAY. No cork any more, or no delay even under one
 * that stays (tcp(7)): what is held goes out now. */
static void tcp_set_holding(socket_t *s, int opt, int on)
{
    if (opt == SO_TCP_CORK) s->tcp_cork = on;
    else                    s->tcp_nodelay = on;
    if (on == (opt == SO_TCP_CORK) || !s->tcp_hold_len) return;
    process_t *self = task_current();
    self->net_lo_inline = 1;
    tcp_hold_flush(s);
    self->net_lo_inline = 0;
    net_lo_drain();
}

static long sys_setsockopt(int fd, int lv, int opt, const void *val, uint32_t len)
{
	FDGET(f, fd);
	socket_t *s = file_sock(f.file);
	if (!s) return sock_fd_err(f.file);

	if (lv == SOL_RANIX_FILTER && opt == NF_RULE) {
		if (!capable_task(task_current(), CAP_NET_ADMIN)) return -EPERM;
		char line[160];
		if (!val || len == 0 || len >= sizeof(line)) return -EINVAL;
		if (copy_from_user(line, val, len) != 0) return -EFAULT;
		if (len > 4 && !memcmp(line, "nat ", 4)) return nat_ctl_line(line, len);   /* masquerade */
		return nf_ctl_set(line, len);
	}

	/* a device name, not an int: before the level and int checks below */
	if (lv == SO_SOL_SOCKET && (opt == SO_BINDTODEVICE || opt == SO_BINDTOIFINDEX))
		return opt == SO_BINDTODEVICE ? sock_bind_to_device(s, val, len) : sock_bind_to_index(s, val, len);

	/* classic BPF socket filters: packet sockets run them (kernel/net/packet.c) */
	if (lv == SO_SOL_SOCKET && (opt == 26 || opt == 27 || opt == 44))
		return sock_filter_setopt(s, opt, val, len);

	/* a family's own levels first (netlink, packet, IPv6) */
	{ long r = sockopt_family(s, lv, opt, val, len); if (r != 1) return r; }

	/* the level is the protocol's to answer first: AF_UNIX knows only
	 * SOL_SOCKET; inet knows its own and IP's, and nothing else (Linux) */
	if (lv != SO_SOL_SOCKET && s->domain == AF_UNIX) return -EOPNOTSUPP;
	if (lv != SO_SOL_SOCKET && sockopt_strict(s) && !sockopt_level_ok(s, lv)) return -ENOPROTOOPT;

	/* an int option's value is an int: shorter is EINVAL, unreadable EFAULT */
	int iv = 0;
	int wide = 0, timeo = timeo_opt(lv, opt, &wide);
	if (timeo) {
		struct k_timeval tv = {0, 0};
		if (wide) {
			if (len < sizeof(tv)) return -EINVAL;
			if (!val || copy_from_user(&tv, val, sizeof(tv)) != 0) return -EFAULT;
		} else {
			long o[2];
			if (len < sizeof(o)) return -EINVAL;
			if (!val || copy_from_user(o, val, sizeof(o)) != 0) return -EFAULT;
			tv.tv_sec = o[0]; tv.tv_usec = o[1];
		}
		if (tv.tv_usec < 0 || tv.tv_usec >= 1000000) return -EDOM;   /* Linux sock_set_timeout */
		uint32_t t = tv.tv_sec < 0 ? 0 : tv_to_ticks(&tv);           /* negative: no timeout */
		if (timeo == 1) s->rcv_timeo = t; else s->snd_timeo = t;
		return 0;
	}
	if (lv == SO_SOL_SOCKET && opt == SO_LINGER) {   /* struct linger: two ints */
		int l[2];
		if (len < sizeof(l)) return -EINVAL;
		if (!val || copy_from_user(l, val, sizeof(l)) != 0) return -EFAULT;
		s->so_linger_on = l[0] ? 1 : 0;
		s->so_linger_secs = l[1] < 0 ? 0 : l[1];   /* 0: close resets; else kept, close does not wait */
		return 0;
	}
	if (sockopt_known(s, lv, opt)) {
		if (len < sizeof(int)) return -EINVAL;
		if (!val || copy_from_user(&iv, val, sizeof(int)) != 0) return -EFAULT;
	}

	if (lv == SO_SOL_SOCKET) {
		switch (opt) {
		case SO_REUSEADDR:  s->so_reuseaddr = iv ? 1 : 0; return 0;
		case SO_REUSEPORT:  s->so_reuseport = iv ? 1 : 0; return 0;
		case SO_KEEPALIVE:  s->so_keepalive = iv ? 1 : 0; return 0;
		case SO_NO_CHECK:   s->so_no_check = iv ? 1 : 0; return 0;   /* UDP goes without a checksum here anyway */
		case SO_RCVBUF:     /* past the limit only with SO_RCVBUFFORCE (Linux) */
			s->so_rcvbuf = (uint32_t)(iv < 0 ? 0 : iv > (int)SOCK_RCVBUF_MAX ? (int)SOCK_RCVBUF_MAX : iv); return 0;
		case SO_SNDBUF:     s->so_sndbuf = (uint32_t)(iv < 0 ? 0 : iv); return 0;
		case 32: case 33:   /* SO_SNDBUFFORCE, SO_RCVBUFFORCE: past the limits, for the admin */
			if (!capable_task(task_current(), CAP_NET_ADMIN)) return -EPERM;
			if (opt == 32) s->so_sndbuf = (uint32_t)(iv < 0 ? 0 : iv);
			else           s->so_rcvbuf = (uint32_t)(iv < 0 ? 0 : iv);
			return 0;
		case SO_ERROR: case SO_TYPE: case SO_ACCEPTCONN: case SO_PROTOCOL: case SO_DOMAIN:
			return -ENOPROTOOPT;   /* read-only */
		case SO_PASSCRED:   s->so_passcred = iv ? 1 : 0; return 0;
		case SO_PASSSEC:    s->so_passsec = iv ? 1 : 0; return 0;
		case SO_PASSPIDFD:  s->so_passpidfd = iv ? 1 : 0; return 0;
		case SO_TIMESTAMP_OLD: case SO_TIMESTAMPNS_OLD:
		case SO_TIMESTAMP_NEW: case SO_TIMESTAMPNS_NEW:
			sock_set_tstamp(s, opt, iv != 0); return 0;
		case SO_OOBINLINE:  s->so_oobinline = iv ? 1 : 0; return 0;   /* kept, no effect here */
		case SO_BROADCAST:  s->so_broadcast = iv ? 1 : 0; return 0;
		case SO_DONTROUTE:  s->so_dontroute = iv ? 1 : 0; return 0;
		case SO_PRIORITY:   s->so_priority = iv; return 0;
		case SO_BSDCOMPAT:
			return 0;     /* known but no behavioral effect here */
		default:
			return -ENOPROTOOPT;
		}
	} else if (lv == SO_IPPROTO_TCP) {
		if (opt == SO_TCP_NODELAY || opt == SO_TCP_CORK) { tcp_set_holding(s, opt, iv != 0); return 0; }
		/* TCP_KEEPIDLE/KEEPINTVL/KEEPCNT: keepalive timing, accepted (Chromium
		 * sets them on every connection and logs ENOPROTOOPT) */
		if (opt >= 4 && opt <= 6) return iv > 0 ? 0 : -22;
		return -ENOPROTOOPT;
	}
	if (lv == 0 /* IPPROTO_IP */ && (opt == 35 || opt == 36 || opt == 42 || opt == 45))
		return ip_membership(s, opt, val, len);
	if (lv == 0 && opt == 8 /* IP_PKTINFO */) { s->ip4_recvpktinfo = iv ? 1 : 0; return 0; }
	if (lv == 0 && opt == 12 /* IP_RECVTTL */) { s->ip4_recvttl = iv ? 1 : 0; return 0; }
	if (lv == 0 /* IPPROTO_IP */ && (opt == 15 /* IP_FREEBIND */ || opt == 19 /* IP_TRANSPARENT */)) {
		if (opt == 19 && iv && !net_capable(s->net_ns, CAP_NET_ADMIN)) return -EPERM;   /* Linux: CAP_NET_RAW or ADMIN */
		s->ip_freebind = iv ? 1 : 0;
		return 0;
	}
	if (lv == 41 /* IPPROTO_IPV6 */ && opt == 1 /* IPV6_ADDRFORM */)
		return sock_ipv6_addrform(s, iv);
	if (lv == 41 /* IPPROTO_IPV6 */ && opt == 26 /* IPV6_V6ONLY */) {
		if (s->domain != AF_INET6) return -EINVAL;
		s->v6only = iv ? 1 : 0;
		return 0;
	}
	/* IP, IPv6 and UDP options in their ranges (ttl, multicast, pktinfo,
	 * UDP_CORK..UDP_GRO): accepted with no effect; the rest is unknown */
	return sockopt_known(s, lv, opt) || !sockopt_strict(s) ? 0 : -ENOPROTOOPT;
}

/* SO_PROTOCOL: what the socket is, for a program handed its fd (inetd, socket
 * activation, CPython's socket(fileno=)); the real protocol when socket() was
 * given 0 */
static int sock_protocol(const socket_t *s)
{
	if (s->proto || (s->domain != AF_INET && s->domain != AF_INET6)) return s->proto;
	return s->type == SOCK_STREAM ? 6 /* IPPROTO_TCP */
	     : s->type == SOCK_DGRAM  ? 17 /* IPPROTO_UDP */ : 0;
}

/* the SOL_SOCKET options whose value is a struct (timeouts, linger): 0 or
 * -errno when answered, 1 when opt is not one of them */
static long sockopt_get_struct(socket_t *s, int lv, int opt, void *val, uint32_t ulen, void *len)
{
	int wide = 0, timeo = timeo_opt(lv, opt, &wide);
	if (timeo) {
		uint32_t t = timeo == 1 ? s->rcv_timeo : s->snd_timeo;
		struct k_timeval tv;
		tv.tv_sec  = t / TIMER_HZ;
		tv.tv_usec = (int64_t)(t % TIMER_HZ) * 1000000 / TIMER_HZ;
		long o[2] = { (long)tv.tv_sec, (long)tv.tv_usec };
		const void *src = wide ? (const void *)&tv : (const void *)o;
		uint32_t n = wide ? (uint32_t)sizeof(tv) : (uint32_t)sizeof(o);
		uint32_t cp = ulen < n ? ulen : n;
		if (cp && copy_to_user(val, src, cp) != 0) return -EFAULT;
		if (copy_to_user(len, &n, sizeof(n)) != 0) return -EFAULT;
		return 0;
	}
	if (lv == SO_SOL_SOCKET && opt == SO_LINGER) {
		int l[2] = { s->so_linger_on, s->so_linger_secs };
		uint32_t n = sizeof(l), cp = ulen < n ? ulen : n;
		if (cp && copy_to_user(val, l, cp) != 0) return -EFAULT;
		if (copy_to_user(len, &n, sizeof(n)) != 0) return -EFAULT;
		return 0;
	}
	return 1;
}

/* NETLINK_LIST_MEMBERSHIPS: the joined groups as a bit array of u32s, as many
 * as fit; the length written back is the whole array's (Ranix has 32 groups: 4
 * bytes; none before any is joined, as Linux allocates the array on the
 * first), so a length of 0 and no buffer ask for the size. systemd-networkd
 * and resolved ask so and stopped at EFAULT. */
static long netlink_list_memberships(const socket_t *s, void *val, uint32_t *len, uint32_t ulen)
{
	uint32_t g = s->nl_groups, need = g ? sizeof(uint32_t) : 0;
	if (need && ulen >= need && (!val || copy_to_user(val, &g, need) != 0)) return -EFAULT;
	return copy_to_user(len, &need, sizeof need) ? -EFAULT : 0;
}

/* SO_PEERCRED: the peer's pid, uid and gid as of connect or socketpair */
static long sock_peercred_get(const socket_t *s, void *val, uint32_t *len, uint32_t ulen)
{
	if (s->domain != AF_UNIX) return -ENOPROTOOPT;
	/* unconnected: Linux answers pid 0, uid and gid -1, not an error */
	struct { int32_t pid; uint32_t uid, gid; } uc = { 0, 0xffffffffu, 0xffffffffu };
	if (s->pc_set) {
		uc.pid = (int32_t)pid_to_user((pid_t)s->pc.pid);
		uc.uid = from_kuid(current_user_ns(), s->pc.uid);
		uc.gid = from_kgid(current_user_ns(), s->pc.gid);
	}
	uint32_t cp = ulen < sizeof(uc) ? ulen : sizeof(uc);
	if (cp && copy_to_user(val, &uc, cp) != 0) return -EFAULT;
	uint32_t rl = sizeof(uc);
	if (copy_to_user(len, &rl, sizeof(rl)) != 0) return -EFAULT;
	return 0;
}

/* SO_PEERGROUPS: the peer's supplementary groups as they were when the
 * connection was made, each as the reader's user namespace numbers it (Linux's
 * groups_to_user). ENODATA with no peer (an unconnected or non-unix socket). A
 * buffer too short for all of them gets nothing: ERANGE, with the length
 * needed written back, which is how sd-bus and glib size theirs. */
static long sock_peergroups_get(const socket_t *s, void *val, uint32_t *len, uint32_t ulen)
{
	if (s->domain != AF_UNIX || !s->pc_set) return -ENODATA;
	const group_list_t *gl = s->pc.groups;
	uint32_t n = gl ? (uint32_t)gl->n : 0, need = n * sizeof(uint32_t);
	if (ulen < need) return copy_to_user(len, &need, sizeof need) ? -EFAULT : -ERANGE;
	user_namespace_t *ns = current_user_ns();
	for (uint32_t i = 0; i < n; i++) {
		uint32_t g = from_kgid(ns, gl->gid[i]);
		if (copy_to_user((uint32_t *)val + i, &g, sizeof g) != 0) return -EFAULT;
	}
	return copy_to_user(len, &need, sizeof need) ? -EFAULT : 0;
}

/* SO_PEERPIDFD: a new pidfd of the peer process, as Linux 6.5. sd-bus asks
 * it to know its peer for sure even after the pid is reused. ENODATA with no
 * peer, ESRCH once the peer is gone. Linux copies at most an int and makes the
 * fd whatever the length. */
static long sock_peerpidfd_get(const socket_t *s, void *val, uint32_t *len, uint32_t ulen)
{
	if (s->domain != AF_UNIX || !s->pc_set) return -ENODATA;
	int pfd = pidfd_open_since((pid_t)s->pc.pid, s->pc.since, 0);
	if (pfd < 0) return pfd;
	uint32_t cp = ulen < sizeof(int) ? ulen : sizeof(int);
	if ((cp && copy_to_user(val, &pfd, cp) != 0) || copy_to_user(len, &cp, sizeof(cp)) != 0) {
		sys_close(pfd);
		return -EFAULT;
	}
	return 0;
}

/* SO_COOKIE: made on first ask, never 0, never reused (one counter) */
static long sock_cookie_get(socket_t *s, void *val, uint32_t *len, uint32_t ulen)
{
	static uint64_t cookie_next;
	if (ulen < sizeof(uint64_t)) return -EINVAL;
	uint64_t c = __atomic_load_n(&s->cookie, __ATOMIC_ACQUIRE);
	if (!c) {
		uint64_t mine = __atomic_add_fetch(&cookie_next, 1, __ATOMIC_ACQ_REL);
		uint64_t zero = 0;
		c = __atomic_compare_exchange_n(&s->cookie, &zero, mine, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ? mine : zero;
	}
	uint32_t n = sizeof(c);
	if (copy_to_user(val, &c, n) != 0 || copy_to_user(len, &n, sizeof(n)) != 0) return -EFAULT;
	return 0;
}

/* SO_BINDTODEVICE read: the device's name, nothing when there is none */
static long sock_bound_name(const socket_t *s, void *val, void *len, uint32_t ulen)
{
	if (s->bound_dev == &net_no_dev) return -ENODEV;   /* it has gone */
	uint32_t n = s->bound_dev ? (uint32_t)strlen(s->bound_dev->name) + 1 : 0;
	if (ulen < n) return -EINVAL;
	if (n && copy_to_user(val, s->bound_dev->name, n) != 0) return -EFAULT;
	return copy_to_user(len, &n, sizeof(n)) != 0 ? -EFAULT : 0;
}

static long sys_getsockopt(int fd, int lv, int opt, void *val, uint32_t *len)
{
	FDGET(f, fd);
	socket_t *s = file_sock(f.file);
	if (!s) return sock_fd_err(f.file);
	if (!len) return -EFAULT;

	uint32_t ulen;
	if (copy_from_user(&ulen, len, sizeof(ulen)) != 0) return -EFAULT;
	/* SO_GET_FILTER with a length of 0 asks only for the count: no buffer then */
	if (s->domain == AF_PACKET && lv == SO_SOL_SOCKET && opt == 26)
		return sock_filter_getopt(s, val, len, ulen);
	if (s->domain == AF_NETLINK && lv == SOL_NETLINK && opt == 9)
		return netlink_list_memberships(s, val, len, ulen);
	if (lv == SO_SOL_SOCKET && opt == SO_PEERGROUPS)   /* a short buffer, even NULL, learns the size */
		return (int32_t)ulen < 0 ? -EINVAL : sock_peergroups_get(s, val, len, ulen);
	if (!val) return -EFAULT;
	if ((int32_t)ulen < 0) return -EINVAL;
	if (s->domain == AF_PACKET && lv == 263 /* SOL_PACKET */)
		return packet_getsockopt(s, opt, val, len, ulen);
	/* a level the socket's protocol does not know is EOPNOTSUPP here (it is
	 * ENOPROTOOPT for setsockopt: Linux's own asymmetry) */
	if (lv != SO_SOL_SOCKET && lv != SOL_RANIX_FILTER &&
	    (s->domain == AF_UNIX || (sockopt_strict(s) && !sockopt_level_ok(s, lv))))
		return -EOPNOTSUPP;

	if (lv == SO_IPPROTO_TCP && opt == SO_TCP_INFO) {
		if (s->type != SOCK_STREAM) return -ENOPROTOOPT;
		uint8_t info[TCP_INFO_LEN];
		uint32_t n = tcp_get_info(s, info, ulen < sizeof(info) ? ulen : sizeof(info));
		if (n && copy_to_user(val, info, n) != 0) return -EFAULT;
		if (copy_to_user(len, &n, sizeof(n)) != 0) return -EFAULT;
		return 0;
	}

	if (lv == SOL_RANIX_FILTER && opt == NF_RULE) {
		if (!capable_task(task_current(), CAP_NET_ADMIN)) return -EPERM;
		/* 64 rules, the policies and the counters fit */
		char *tmp = kmalloc(4096);
		if (!tmp) return -ENOMEM;
		int n = nf_ctl_dump(tmp, 4096);
		uint32_t cp = ulen < (uint32_t)n ? ulen : (uint32_t)n;
		int bad = cp && copy_to_user(val, tmp, cp) != 0;
		kfree(tmp);
		if (bad) return -EFAULT;
		uint32_t rn = (uint32_t)n;
		if (copy_to_user(len, &rn, sizeof(rn)) != 0) return -EFAULT;
		return 0;
	}

	if (lv == SO_SOL_SOCKET && opt == 17 /* SO_PEERCRED */) return sock_peercred_get(s, val, len, ulen);

	if (lv == SO_SOL_SOCKET && opt == SO_PEERPIDFD) return sock_peerpidfd_get(s, val, len, ulen);

	/* SO_COOKIE (57): the socket's 64-bit identity, as Linux's sock_gen_cookie
	 * (made on first use, unique for the boot). systemd 262 asks it of every
	 * connected stream (journald, varlink services such as nsresourced) and
	 * stopped at ENOPROTOOPT ("Failed to get cookie of connected stream"). */
	if (lv == SO_SOL_SOCKET && opt == 57) return sock_cookie_get(s, val, len, ulen);

	if (lv == SO_SOL_SOCKET && opt == SO_BINDTODEVICE) return sock_bound_name(s, val, len, ulen);

	long sr = sockopt_get_struct(s, lv, opt, val, ulen, len);
	if (sr != 1) return sr;
	if (lv == 58 /* IPPROTO_ICMPV6 */ && s->domain == AF_INET6) return icmp6_filter_get(s, opt, val, len, ulen);

	int out;
	if (lv == SO_SOL_SOCKET) {
		switch (opt) {
		case SO_TYPE:       out = s->unix_seqpacket ? 5 /* SOCK_SEQPACKET */ : s->type; break;
		case SO_ERROR:      out = arch_errno_value(__atomic_exchange_n(&s->so_error, 0, __ATOMIC_ACQ_REL)); break;
		case SO_ACCEPTCONN: out = (s->tcp_state == TCP_LISTEN); break;
		case SO_DOMAIN:     out = s->domain; break;
		case SO_PROTOCOL:   out = sock_protocol(s); break;
		case SO_RCVBUF:     out = (int)s->so_rcvbuf; break;
		case SO_SNDBUF:     out = (int)s->so_sndbuf; break;
		case SO_REUSEADDR:  out = s->so_reuseaddr; break;
		case SO_REUSEPORT:  out = s->so_reuseport; break;
		case SO_KEEPALIVE:  out = s->so_keepalive; break;
		case SO_NO_CHECK:   out = s->so_no_check; break;
		case SO_PASSCRED:   out = s->so_passcred; break;
		case SO_PASSSEC:    out = s->so_passsec; break;
		case SO_PASSPIDFD:  out = s->so_passpidfd; break;
		case SO_TIMESTAMP_OLD: case SO_TIMESTAMPNS_OLD:
		case SO_TIMESTAMP_NEW: case SO_TIMESTAMPNS_NEW:
		                    out = sock_get_tstamp(s, opt); break;
		case SO_OOBINLINE:  out = s->so_oobinline; break;
		case SO_BROADCAST:  out = s->so_broadcast; break;
		case SO_DONTROUTE:  out = s->so_dontroute; break;
		case SO_PRIORITY:   out = s->so_priority; break;
		default:            return -ENOPROTOOPT;
		}
	} else if (lv == SO_IPPROTO_TCP) {
		if (opt == SO_TCP_NODELAY) out = s->tcp_nodelay;
		else if (opt == SO_TCP_CORK) out = s->tcp_cork;
		else if (opt == SO_TCP_MAXSEG) out = (int)tcp_seg_size(s);
		else return -ENOPROTOOPT;
	} else if (lv == 41 && opt == 26 && (s->domain == AF_INET6 || s->v4mapped)) {
		out = s->v6only;
	} else if (lv == 41 && s->domain == AF_INET6 && ipv6_int_getopt(s, opt, &out) == 0) {
		/* out set */
	} else if (lv == 0 && opt == 8 /* IP_PKTINFO */) {
		out = s->ip4_recvpktinfo;
	} else if (lv == 0 && opt == 12 /* IP_RECVTTL */) {
		out = s->ip4_recvttl;
	} else if (lv == SOL_NETLINK && opt == NETLINK_PKTINFO && s->domain == AF_NETLINK) {
		out = s->nl_pktinfo;
	} else {
		return -ENOPROTOOPT;
	}

	uint32_t cp = ulen < sizeof(int) ? ulen : sizeof(int);
	if (cp && copy_to_user(val, &out, cp) != 0) return -EFAULT;
	uint32_t rl = sizeof(int);
	if (copy_to_user(len, &rl, sizeof(rl)) != 0) return -EFAULT;
	return 0;
}

static long sys_listen(int fd, int bl)
{
    FDGET(f, fd);
    socket_t *s = file_sock(f.file);
    if (!s) return sock_fd_err(f.file);
    if (s->type != SOCK_STREAM && !s->unix_seqpacket) return -EOPNOTSUPP;
    if (s->domain == AF_UNIX && s->unix_peer) return -EINVAL;   /* a connected socket cannot also accept */
    if (s->domain != AF_UNIX && (s->connect_inprog || (s->tcp_state != TCP_CLOSED && s->tcp_state != TCP_LISTEN)))
        return -EINVAL;   /* nor one whose connect is unanswered */
    /* a listener is a door: remember whose (SO_PEERCRED, /proc/net/tcp uid) */
    sock_cred_t cred;
    unix_cred_take(&cred);
    uint64_t rf = spin_lock_irq(&unix_reg_lock);   /* a connect copies it under this lock */
    if (s->domain == AF_UNIX && s->unix_peer) {    /* another thread connected it meanwhile */
        spin_unlock_irq(&unix_reg_lock, rf);
        groups_put(cred.groups);
        return -EINVAL;
    }
    group_list_t *was = s->own.groups;
    s->own = cred;
    if (s->domain == AF_UNIX) {
        s->backlog   = sock_backlog_of(bl);
        s->tcp_state = TCP_LISTEN;
    }
    spin_unlock_irq(&unix_reg_lock, rf);
    groups_put(was);
    if (s->domain == AF_UNIX) return 0;
    /* never bound: Linux binds it to the wildcard and a free port (inet_autobind) */
    if (!s->local_port && !(s->local_port = free_port(s, s->domain))) return -EADDRINUSE;
    return tcp_listen(s, bl);
}

static long sys_accept4(int fd, void *ua, uint32_t *al, int fl)
{
    FDGET(lf, fd);
    if (!lf.file) return -EBADF;
    if (fl & ~(SOCK_CLOEXEC | SOCK_NONBLOCK)) return -EINVAL;
    socket_t *ls = file_sock(lf.file);
    if (!ls) return -ENOTSOCK;
    /* a datagram socket has no connections to accept: EOPNOTSUPP, as Linux
     * (LTP accept01 got EINVAL); an AF_UNIX seqpacket one does */
    if (ls->type == SOCK_DGRAM && !ls->unix_seqpacket) return -EOPNOTSUPP;
    if (ls->tcp_state != TCP_LISTEN) return -EINVAL;
    int nonblock = sock_nonblocking(lf.file, 0);

    /* wait for a completed connection: the enqueue (tcp_input, unix connect)
     * happens under recv_lock and wakes accept_wq after, and sleep_on_locked
     * joins the queue before dropping recv_lock, so no wakeup is lost. Every
     * waiter wakes; the ones that find the queue empty again sleep again. */
    uint64_t af = spin_lock_irq(&ls->recv_lock);
    while (!ls->accept_head) {
        if (nonblock) { spin_unlock_irq(&ls->recv_lock, af); return -EAGAIN; }
        sleep_on_locked(&ls->accept_wq, &ls->recv_lock, af);
        if (task_has_actionable_signal()) return -EINTR;
        af = spin_lock_irq(&ls->recv_lock);
    }
    /* dequeue under the lock — the net RX thread enqueues under it concurrently */
    socket_t *ns = sock_acceptq_take_locked(ls);
    spin_unlock_irq(&ls->recv_lock, af);
    if (ls->domain == AF_UNIX) {
        wake_up(&ls->accept_wq);   /* a connect() waiting for room */
        /* what the listener asks of each message, its connections ask too, from
         * the first one on (Linux unix_sock_inherit_flags) */
        ns->so_passcred  |= ls->so_passcred;
        ns->so_passsec   |= ls->so_passsec;
        ns->so_passpidfd |= ls->so_passpidfd;
    }

    /* fill peer addr if requested */
    long nr = 0;
    if (ua) {
        if (ls->domain == AF_UNIX) {
            const char *name;
            uint32_t len = unix_peer_name(ns, &name);
            nr = sock_name_unix(name, len, ua, al);
        } else if (ns->v4mapped) {
            in6_addr_t a;
            in6_set_v4mapped(&a, ns->remote_ip);
            nr = sock_name6(&a, ns->remote_port, ua, al);
        } else if (ls->domain == AF_INET6) {
            nr = sock_name6(&ns->remote_ip6, ns->remote_port, ua, al);
        } else {
            sockaddr_in_t sa;
            memset(&sa, 0, sizeof(sa));
            sa.sin_family = AF_INET;
            sa.sin_port   = htons(ns->remote_port);
            sa.sin_addr   = htonl(ns->remote_ip);
            nr = sock_name_put_u(ua, &sa, sizeof(sa), al);
        }
    }

    int nfd = sock_to_fd(ns, fl & (SOCK_CLOEXEC | SOCK_NONBLOCK));
    if (nfd < 0) { sock_acceptq_untake(ls, ns); return nfd; }   /* no descriptor for it: it stays queued, as on Linux */
    if (nr) { vfs_close(nfd); return nr; }
    return nfd;
}

/* struct mmsghdr: a msghdr and how many bytes went through it. glibc's resolver
 * sends its A and AAAA queries with sendmmsg. */
typedef struct { k_msghdr hdr; unsigned int len; } k_mmsghdr;
#define MMSG_SIZE    sizeof(k_mmsghdr)
#define MMSG_LEN_OFF __builtin_offsetof(k_mmsghdr, len)
#define UIO_MAXIOV   1024

static long sys_sendmmsg(int fd, void *uvec, uint32_t vlen, int flags)
{
    FDGET(f, fd);
    if (!file_sock(f.file)) return sock_fd_err(f.file);
    if (vlen > UIO_MAXIOV) vlen = UIO_MAXIOV;
    for (uint32_t i = 0; i < vlen; i++) {
        char *h = (char *)uvec + (size_t)i * MMSG_SIZE;
        long r = net_sendmsg_file(f.file, h, flags);
        if (r < 0) return i ? (long)i : r;
        uint32_t n = (uint32_t)r;
        if (copy_to_user(h + MMSG_LEN_OFF, &n, sizeof(n)) != 0) return i ? (long)i : -14;
    }
    return (long)vlen;
}

#define MSG_WAITFORONE_ 0x10000

/* As Linux: every receive may block, until vlen messages are in, unless
 * MSG_WAITFORONE makes that the first one only. The timeout is looked at after
 * each message, so it ends the call when the next one comes too late and never
 * wakes a receive; the time left goes back to the caller. An error after some
 * messages is the next call's (SO_ERROR), these are the answer. */
static long sys_recvmmsg(int fd, void *uvec, uint32_t vlen, int flags, linux_timespec_t *uts)
{
    linux_timespec_t ts;
    uint64_t end = 0;
    if (uts) {
        if (copy_from_user(&ts, uts, sizeof(ts)) != 0) return -EFAULT;
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L) return -EINVAL;
        uint64_t now = mono_ns(), room = 0x7fffffffffffffffULL - now;
        end = (uint64_t)ts.tv_sec >= room / 1000000000ULL ? 0x7fffffffffffffffULL
            : now + (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    }
    FDGET(f, fd);
    socket_t *s = file_sock(f.file);
    if (!s) return sock_fd_err(f.file);
    if (vlen > UIO_MAXIOV) vlen = UIO_MAXIOV;
    int waitforone = flags & MSG_WAITFORONE_;
    flags &= ~MSG_WAITFORONE_;
    uint32_t got = 0;
    long r = 0;
    while (got < vlen) {
        char *h = (char *)uvec + (size_t)got * MMSG_SIZE;
        if ((r = net_recvmsg_file(f.file, h, flags)) < 0) break;
        uint32_t n = (uint32_t)r;
        if (copy_to_user(h + MMSG_LEN_OFF, &n, sizeof(n)) != 0) { r = -EFAULT; break; }
        r = 0;
        got++;
        if (waitforone) flags |= MSG_DONTWAIT;
        if (uts) {
            uint64_t now = mono_ns(), left = end > now ? end - now : 0;
            ts.tv_sec  = (int64_t)(left / 1000000000ULL);
            ts.tv_nsec = (int64_t)(left % 1000000000ULL);
            if (!left) break;
        }
    }
    if (got && r < 0 && r != -EAGAIN && r != -EINTR) s->so_error = (int)-r;
    if (uts && copy_to_user(uts, &ts, sizeof(ts)) != 0) return -EFAULT;
    return got ? (long)got : r;
}

static long sys_shutdown(int fd, int how)
{
    FDGET(f, fd);
    socket_t *s = file_sock(f.file);
    if (!s) return sock_fd_err(f.file);
    if (how < 0 || how > 2) return -EINVAL;
    /* as Linux's inet_shutdown: a socket in TCP_CLOSE (a stream not connected
     * or done, a datagram one never connect()ed) is ENOTCONN (LTP shutdown02;
     * Ranix said 0). Unix sockets take a shutdown connected or not, as Linux. */
    if ((s->domain == AF_INET || s->domain == AF_INET6) &&
        (s->type == SOCK_STREAM ? s->tcp_state == TCP_CLOSED : s->type == SOCK_DGRAM && s->remote_port == 0))
        return -ENOTCONN;
    if (s && s->domain == AF_UNIX) {
        socket_t *peer = s->unix_peer;
        if (how != 1 /* SHUT_WR */) {
            s->unix_rd_eof = 1;
            unix_wake_reader(s);
        }
        if (how != 0 /* SHUT_RD */) {
            s->unix_wr_shut = 1;
            if (peer) { peer->unix_rd_eof = 1; unix_wake_reader(peer); sock_notify(peer); }
        }
        sock_notify(s);
    } else if (s && s->type == SOCK_STREAM) {
        if (how != 1 /* SHUT_WR */) {   /* reads end: queued data stays, then EOF */
            s->rd_shut = 1;
            unix_wake_reader(s);
            sock_notify(s);
        }
        if (how != 0 /* SHUT_RD */) tcp_shutdown(s);   /* a FIN says we stopped sending */
    }
    return 0;
}

/* ── readlinkat via VFS ──────────────────────────────────── */

/* readlinkat(fd, "", ...): the link fd names itself (opened O_PATH|O_NOFOLLOW),
 * as Linux since 2.6.39; ENOENT when fd is not a link (LTP readlinkat01 got
 * ENOENT for a link too). Returns 1 with *r set when the path is empty. */
static int readlink_fd(int dirfd, const char *upath, char *ubuf, size_t bufsiz, long *r)
{
    char c;
    if (copy_from_user(&c, upath, 1) != 0 || c != '\0') return 0;
    process_t *p = task_current();
    vfs_file_t *f = dirfd == AT_FDCWD ? NULL : fget_raw(p->fds, dirfd);
    if (!f) { *r = dirfd == AT_FDCWD ? -ENOENT : -EBADF; return 1; }
    vfs_inode_t *in = f->inode;
    if (!in || !S_ISLNK(in->mode) || !in->iops || !in->iops->readlink) { fput(f); *r = -ENOENT; return 1; }
    char *kbuf = kmalloc(PATH_MAX);
    if (!kbuf) { fput(f); *r = -ENOMEM; return 1; }
    int n = in->iops->readlink(in, kbuf, PATH_MAX);
    fput(f);
    if (n < 0) { kfree(kbuf); *r = n; return 1; }
    size_t slen = strlen(kbuf);
    if (slen > bufsiz) slen = bufsiz;
    *r = copy_to_user(ubuf, kbuf, slen) ? -EFAULT : (long)slen;
    kfree(kbuf);
    return 1;
}

static long sys_readlinkat_vfs(int dirfd, const char *upath, char *ubuf, size_t bufsiz)
{
    if (!bufsiz) return -EINVAL;
    long er;
    if (readlink_fd(dirfd, upath, ubuf, bufsiz, &er)) return er;
    PATHBUF(kp);
    PATHBUF(kbuf);
    if (!kp || !kbuf) return -ENOMEM;
    int ro, ret = resolve_path(kp, dirfd, upath);
    if (ret) return ret;
    vfs_inode_t *in = vfs_lresolve(kp, &ro);
    if (!in) return -ENOENT;
    /* /dev/stdin and friends are devices that also read as links */
    int link = (S_ISLNK(in->mode) || S_ISCHR(in->mode)) && in->iops && in->iops->readlink;
    int n = link ? in->iops->readlink(in, kbuf, PATH_MAX) : -EINVAL;
    vfs_inode_free(in);
    if (n < 0) return n;
    size_t slen = strlen(kbuf);
    if (slen > bufsiz) slen = bufsiz;
    return copy_to_user(ubuf, kbuf, slen) ? -EFAULT : (long)slen;
}
