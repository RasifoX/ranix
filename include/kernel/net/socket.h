/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef _KERNEL_NET_SOCKET_H
#define _KERNEL_NET_SOCKET_H

#include <uapi/types.h>
#include <kernel/lib/string.h>
#include <kernel/net/net.h>
#include <kernel/sync.h>
#include <kernel/poll.h>

struct process;
typedef struct process process_t;

/* AF / type / proto */
#define AF_UNIX     1
#define AF_INET     2
#define AF_INET6    10
#define AF_NETLINK  16
#define AF_PACKET   17
#define NETLINK_ROUTE 0
#define SOL_NETLINK     270
#define NETLINK_PKTINFO 3
#define NETLINK_KOBJECT_UEVENT 15
#define SOCK_STREAM 1
#define SOCK_DGRAM  2
#define SOCK_RAW    3
/* receive buffer: Linux's net.core.rmem_default, and the most SO_RCVBUF
 * gives without CAP_NET_ADMIN (twice net.core.rmem_max, as Linux doubles it) */
#define SOCK_RCVBUF_DEFAULT 212992u
#define SOCK_RCVBUF_MAX     425984u
#define SOCK_NONBLOCK 0x800    /* == O_NONBLOCK; OR'd into type / accept4 flags */
#define SOCK_CLOEXEC  0x80000  /* == O_CLOEXEC */
#define SOCK_TYPE_MASK 0xff    /* low bits select the socket type */

#define IPPROTO_ICMPV6 58

/* TCP states */
#define TCP_CLOSED      0
#define TCP_LISTEN      1
#define TCP_SYN_SENT    2
#define TCP_SYN_RECV    3
#define TCP_ESTABLISHED 4
#define TCP_FIN_WAIT1   5
#define TCP_FIN_WAIT2   6
#define TCP_CLOSE_WAIT  7
#define TCP_CLOSING     8
#define TCP_LAST_ACK    9
#define TCP_TIME_WAIT   10

/* sockaddr_in */
typedef struct {
    uint16_t sin_family;
    uint16_t sin_port;    /* big-endian */
    uint32_t sin_addr;    /* big-endian */
    uint8_t  sin_zero[8];
} __attribute__((packed)) sockaddr_in_t;

/* sockaddr_in6 */
typedef struct {
    uint16_t   sin6_family;
    uint16_t   sin6_port;     /* big-endian */
    uint32_t   sin6_flowinfo;
    in6_addr_t sin6_addr;
    uint32_t   sin6_scope_id;
} __attribute__((packed)) sockaddr_in6_t;
#define SIN6_LEN_RFC2133 24     /* sockaddr_in6 without sin6_scope_id: still valid */
#define SOCK_ADDR_MAX    128    /* sizeof(struct sockaddr_storage): longest address */

/* sockaddr_un */
typedef struct {
    uint16_t sun_family;
    char     sun_path[108];
} __attribute__((packed)) sockaddr_un_t;

/* The kernel's copy of one. unix(7): a path may fill all of sun_path and then
 * has no NUL; here there is always room for it, so a name is a string to
 * whoever is handed sun_path. Its longest name is UNIX_NAME_MAX bytes. */
#define UNIX_NAME_MAX 109
typedef struct {
    uint16_t sun_family;
    char     sun_path[UNIX_NAME_MAX];
} __attribute__((packed)) unix_addr_t;

/* sockaddr_nl */
typedef struct {
    uint16_t nl_family;
    uint16_t nl_pad;
    uint32_t nl_pid;        /* port id; 0 is the kernel */
    uint32_t nl_groups;
} sockaddr_nl_t;

typedef struct { void *base; size_t len; } k_iovec;   /* the user's struct iovec */

/* so_tstamp: SO_TIMESTAMP* as Linux's SOCK_RCVTSTAMP, SOCK_RCVTSTAMPNS and
 * SOCK_TSTAMP_NEW flags. recvmsg then adds SCM_TIMESTAMP (a timeval),
 * SCM_TIMESTAMPNS (a timespec) or their _NEW forms (two 64-bit fields). */
#define SO_TS_ON  1
#define SO_TS_NS  2
#define SO_TS_NEW 4

/* A process's credentials as an AF_UNIX peer sees them (Linux's peer_cred):
 * global tgid, effective ids and supplementary groups (kernel ids), and the
 * last serial given by then (ino_serial_last), so a later process that reuses the pid is not taken
 * for the peer. */
struct group_list;
typedef struct sock_cred {
    int32_t   pid;
    uint32_t  uid, gid;
    uint64_t  since;
    struct group_list *groups;   /* held; NULL: none */
} sock_cred_t;

typedef struct socket {
    int       type;         /* SOCK_STREAM / SOCK_DGRAM */
    int       domain;       /* AF_INET */
    int       proto;
    uint32_t  refcount;     /* sock_hold/sock_put; the socket is freed at 0 */

    uint32_t  local_ip;
    uint16_t  local_port;
    uint32_t  remote_ip;
    uint16_t  remote_port;
    in6_addr_t local_ip6;       /* AF_INET6: local/remote address */
    in6_addr_t remote_ip6;

    netdev_t *dev;
    netdev_t *bound_dev;    /* SO_BINDTODEVICE: sends only through this device */
    void     *cg;           /* cgroup paying for the socket and what it receives */

    /* recv queue */
    spinlock_t  recv_lock;
    skb_t      *recv_head;
    skb_t      *recv_tail;
    wait_queue_t recv_wait;     /* who sleeps in a receive; each leaves it by itself, however it wakes */
    uint32_t    rcv_buffered;   /* bytes queued but unread — shrinks advertised window */

    /* TCP */
    spinlock_t  tcp_lk;         /* the connection's: all below but where it says another (tcp.c, tcp_lock) */
    int         tcp_state;
    uint8_t     port_locked;   /* bind asked for its port (Linux SOCK_BINDPORT_LOCK): a disconnect keeps it */
    uint8_t     addr_locked;   /* ... and for its address (SOCK_BINDADDR_LOCK); else connect picks one, each time */
    uint32_t    snd_nxt;
    uint32_t    rcv_nxt;
    uint32_t    snd_una;
    uint16_t    rcv_wnd;        /* advertised receive window */
    uint32_t    snd_wnd;        /* remote receive window (flow control), descaled */
    uint32_t    snd_wl1, snd_wl_ts;   /* the segment it came with: its number and its TSval (RFC 9293 SND.WL1) */
    uint32_t    fin_seq;        /* fin_early: the peer's FIN has come, with this number, before what is ahead of it */
    uint8_t     fin_early;
    uint64_t    old_ack_next;   /* no answer to an old empty segment before this tick */
    uint8_t     rcv_wscale;     /* window scale we advertise (RFC 1323) */
    uint8_t     snd_wscale;     /* window scale the peer advertised */
    uint8_t     sack_ok;        /* both ends negotiated SACK (RFC 2018) */
    uint8_t     ts_ok;          /* both ends negotiated timestamps (RFC 7323) */
    uint8_t     rcv_refused;    /* in-order data refused for budget: window reads 0 */
    uint8_t     orphan;         /* no file holds it: tcp_tick frees it when it ends */
    int         gslot;          /* its place in gsock[], from 1; 0: not registered (gsock_lock) */
    struct socket *conn_next, **conn_at;   /* its chain by ports (streams) or by port (datagrams), and what points to it (gsock_lock) */
    uint8_t     conn_lk;        /* the lock of that chain (sock_conn_lock) */
    uint16_t    hash_port;      /* the port a datagram socket is chained under */
    uint8_t     poll_out_blocked; /* tcp_send said -11: poll waits on an opening */
    uint8_t     probes;         /* zero-window probes unanswered */
    uint8_t     persist_n;      /* zero-window probes sent, for the backoff */
    uint16_t    snd_mss;        /* payload of a full segment on this connection */
    uint32_t    ts_recent;      /* peer's latest TSval, echoed back as TSecr */
    wait_queue_t conn_wait;     /* TCP: who waits for a connect's answer or for the window */
    uint8_t     connect_inprog; /* TCP: an attempt was made whose answer no connect() gave yet */

    /* listen: incoming connection queue, as Linux's sk_ack_backlog against
     * sk_max_ack_backlog (net.core.somaxconn caps it) */
    int         backlog;        /* listen()'s, capped: the queue holds backlog + 1 */
    uint32_t    acceptq_len;    /* connections in it now (sock_acceptq_*) */
    uint32_t    synq_len;       /* TCP handshakes under way towards it, as many at most */
    struct socket *syn_listener; /* a TCP child in SYN_RECV: the listener it counts on (held) */
    struct socket *accept_head; /* completed connections (ESTABLISHED) */
    struct socket *accept_tail;
    wait_queue_t accept_wq;     /* blocking accept()s: every one is woken (several processes
                                 * may wait on one listener, systemd's userdb workers do) */

    /* TCP send window: queue of unacked segments (sliding window + retransmit) */
    struct tcp_seg *unacked_head;
    struct tcp_seg *unacked_tail;
    uint64_t    retx_deadline;  /* RTO deadline for the oldest unacked segment */
    int         retx_count;     /* consecutive RTO firings (give up after a few) */
    uint64_t    retx_sent_tick; /* sent time of the segment being RTT-sampled */
    uint32_t    cwnd;           /* congestion window (bytes) */
    uint32_t    ssthresh;       /* slow-start threshold */
    uint32_t    dup_acks;       /* duplicate-ACK run, for fast retransmit */
    uint8_t     in_recovery;    /* fast-recovery (RFC 6582 NewReno) in progress */
    uint8_t     cc_cubic;       /* congestion algorithm: 1 = CUBIC, 0 = NewReno */
    uint32_t    recover;        /* NewReno recovery point: snd_nxt when loss detected */
    uint32_t    rtx_next;       /* recovery has resent everything before this */
    /* RACK and SACK recovery (tcp.c): times in ns, 0: none yet */
    uint64_t    rack_ns;        /* when the latest-sent segment that has arrived was sent */
    uint32_t    rack_end;       /* and where it ends */
    uint32_t    rack_rtt, min_rtt;
    uint32_t    fack;           /* the end of the highest segment that has arrived */
    uint32_t    pipe_less;      /* bytes past snd_una that are not under way: SACKed, or lost and not resent */
    uint32_t    nsacked;        /* segments SACKed */
    uint8_t     reordered;      /* this path was seen to change the order */
    uint8_t     tail_probed;    /* the last segment went again since the last new ACK */
    uint64_t    rack_deadline;  /* something may be lost by then */
    uint64_t    tail_deadline;  /* the last segment goes again then: nothing has come for two round trips */
    uint32_t    sack_new[3];    /* receiving: what came out of order last, newest first (RFC 2018) */
    uint64_t    persist_deadline; /* next zero-window probe */
    uint64_t    linger_deadline;  /* TIME_WAIT, or an orphan's FIN_WAIT2, ends */
    uint64_t    delack_deadline;  /* a delayed ACK is owed by then (0: none owed) */
    uint32_t    delack_bytes;     /* data taken in since the last ACK we sent */
    uint32_t    rx_segs;          /* data segments taken in: the first few are ACKed at once */

    /* CUBIC state (RFC 8312); windows in bytes */
    uint32_t    cubic_wmax;     /* window just before the last reduction (W_max) */
    uint32_t    cubic_origin;   /* plateau the cube grows toward (origin_point) */
    uint32_t    cubic_K;        /* ms from epoch to origin (the cube-root term) */
    uint32_t    cubic_cnt;      /* per-ACK counter gating the 1-MSS increase */
    uint32_t    cubic_tcp;      /* Reno-friendly window, so CUBIC never loses to Reno */
    uint64_t    cubic_epoch;    /* tick the current congestion epoch began (0 = none) */

    /* OOO reassembly: segments received ahead of rcv_nxt, ordered by seq */
    struct tcp_seg *ooo_head;

    /* RTT estimation / adaptive RTO (RFC 6298), all in timer ticks */
    uint32_t    srtt;           /* smoothed RTT, 0 until first sample */
    uint32_t    rttvar;         /* RTT variance */
    uint32_t    rto;            /* current retransmit timeout */
    uint32_t    total_retrans;  /* segments sent again, for TCP_INFO */

    /* socket options (setsockopt/getsockopt) */
    uint8_t   so_reuseaddr;
    uint8_t   so_reuseport;
    uint8_t   so_keepalive;
    uint8_t   tcp_nodelay;      /* disable Nagle: send small segments immediately */
    uint8_t   tcp_cork;         /* TCP_CORK: every send is held as if it had MSG_MORE */
    mutex_t   udp_cork_lock;    /* the next two: one sender at a time, for as long as its send lasts */
    uint8_t  *udp_cork;         /* UDP MSG_MORE: the datagram still being built (kmalloc) */
    struct poll_src src;        /* who polls it: sock_ready */
    uint32_t  udp_cork_len;
    uint8_t  *tcp_hold;         /* TCP MSG_MORE: bytes held for the next send (TCP_HOLD_MAX, kmalloc) */
    uint32_t  tcp_hold_len;
    uint8_t   tcp_hold_out;     /* a sender has them in hand (tcp_hold_take): nobody holds more meanwhile */
    uint64_t  tcp_hold_deadline;   /* tick by which held bytes go out anyway (200 ms) */
    uint32_t  so_rcvbuf;        /* receive buffer size (bytes): bounds a datagram queue */
    long      dgram_held;       /* what sock_queue_dgram put there and nobody took, at full size (recv_lock) */
    uint32_t  so_sndbuf;        /* advisory send buffer size (bytes) */
    uint32_t  rcv_timeo;        /* SO_RCVTIMEO in ticks, 0 = block forever */
    uint32_t  snd_timeo;        /* SO_SNDTIMEO in ticks, 0 = block forever */
    int       so_error;         /* pending error, read-and-cleared by SO_ERROR */
    uint8_t   so_passcred;      /* SO_PASSCRED as set; read back by getsockopt (crashpad checks it) */
    uint8_t   so_passsec;       /* SO_PASSSEC as set: no security module labels tasks here, so there is
                                 * no SCM_SECURITY to give, as on Linux without one */
    uint8_t   so_oobinline, so_broadcast, so_dontroute;   /* set, read back, no effect here */
    uint8_t   so_tstamp;        /* receive timestamps asked for: SO_TS_* bits */
    int       so_priority;
    int       so_linger_on, so_linger_secs;   /* SO_LINGER, as set */
    /* An AF_INET6 socket speaking IPv4 to ::ffff:a.b.c.d (RFC 4291 mapped):
     * it runs as AF_INET, and names read back as mapped IPv6. Java opens every
     * socket as IPv6 (Gradle's daemon, the JDT language server). */
    uint8_t   v4mapped;
    uint8_t   v6only;           /* IPV6_V6ONLY: a "::" listener takes no IPv4 */
    uint8_t   ip_freebind;      /* IP_FREEBIND/IP_TRANSPARENT: bind to an address not (yet) ours */
    uint8_t   mc4_n;            /* IPv4 multicast groups joined, under gsock_lock (nothing is received yet) */
    uint32_t  mc4[20];          /* host order; 20 is Linux's igmp_max_memberships */
    /* AF_INET6 (RFC 3542, ipv6(7), icmp6(7)) */
    uint32_t  icmp6_filt[8];    /* raw ICMPv6 ICMP6_FILTER: a set bit blocks that type, none set passes all */
    uint8_t   ip4_recvpktinfo;  /* IP_PKTINFO: recvmsg adds the address a datagram was for */
    uint8_t   ip4_recvttl;      /* IP_RECVTTL: recvmsg adds IP_TTL */
    uint8_t   ip6_recvpktinfo;  /* IPV6_RECVPKTINFO: recvmsg adds IPV6_PKTINFO */
    uint8_t   ip6_recvhoplimit; /* IPV6_RECVHOPLIMIT: recvmsg adds IPV6_HOPLIMIT */
    uint8_t   ip6_mloop_off;    /* IPV6_MULTICAST_LOOP 0: multicast sent does not come back here */
    int16_t   ip6_uhops, ip6_mhops;   /* IPV6_UNICAST_HOPS, IPV6_MULTICAST_HOPS: the value + 1, 0 when not set */
    int32_t   ip6_mcast_if;     /* IPV6_MULTICAST_IF: interface multicast leaves on, 0 = by route */
    struct ip6_group *mc6;      /* IPV6_JOIN_GROUP: groups joined, under gsock_lock (grows, no fixed limit) */
    uint32_t  mc6_n, mc6_cap;
    uint8_t   unix_seqpacket;   /* AF_UNIX SOCK_SEQPACKET (kept as SOCK_DGRAM): EOF when the peer goes */
    uint8_t   rd_shut;          /* TCP shutdown(SHUT_RD): reads end, poll says POLLRDHUP */
    uint8_t   rcv_end;          /* TCP: the peer's FIN was taken: reads end with 0, whatever becomes of the connection */
    uint8_t   so_no_check;      /* SO_NO_CHECK (UDP sends no checksum here either way) */
    uint16_t  pk_proto;         /* AF_PACKET: ethertype taken, network order (0: none, 0x0300: all) */
    int32_t   pk_ifindex;       /* AF_PACKET: bound interface, 0 = any */
    uint8_t   pk_version;       /* AF_PACKET: TPACKET_V1 (0) or V2 (1) */
    uint32_t  pk_reserve;       /* AF_PACKET: PACKET_RESERVE, room before each frame's data */
    uint8_t   pk_vnet_hdr;      /* AF_PACKET SOCK_RAW: PACKET_VNET_HDR, a virtio_net_hdr before each frame */
    uint32_t  pk_packets, pk_drops;   /* AF_PACKET: PACKET_STATISTICS since last read */
    struct pk_ring *pk_ring;    /* AF_PACKET: PACKET_RX_RING (kernel/net/packet.c) */
    struct sk_filter *filter;   /* SO_ATTACH_FILTER (classic BPF), under recv_lock; packet sockets run it */
    uint8_t   filter_locked;    /* SO_LOCK_FILTER: no attach or detach any more */

    /* AF_UNIX: the other end of a connection, from connect() or socketpair().
     * Set once (unix_link), and each end holds a reference on the other until it
     * closes itself (unix_close). So a call that has s open may use s->unix_peer
     * without a lock or a reference of its own, also after that end closed:
     * unix_closed says so then, and nothing is queued on it any more. */
    struct socket *unix_peer;
    uint8_t        unix_closed;     /* this end closed; set under its recv_lock */
    uint8_t        unix_peer_left;  /* a datagram end that sends to its peer no more: the peer closed
                                     * and a send said so, or connect() named another */
    char           unix_dst[UNIX_NAME_MAX];   /* a datagram socket connect()ed by name: where send() goes */
    uint8_t        unix_dst_len;
    uint32_t       unix_dst_sdev;   /* the file unix_dst led to then, as the registry knows it (unix_key_t) */
    uint64_t       unix_dst_ino;
    int            unix_rd_eof;   /* shutdown: reads end once the queue drains */
    int            unix_wr_shut;  /* shutdown: sends fail */
    /* its name, for life once it has one (unix_name_set): from bind(), or for the
     * end accept() gives its listener's; [0]=='\0' → abstract namespace */
    char           unix_path[UNIX_NAME_MAX];
    int            unix_path_len;   /* 0 = no name, >0 = length of unix_path (unix_name_len) */
    uint8_t        unix_bound;      /* the name registry has an entry for it, from its own bind() */
    /* SO_PEERCRED, SO_PEERGROUPS, SO_PEERPIDFD: the peer's credentials, fixed
     * when the connection was made (connect, socketpair), like Linux. own:
     * this end's, set at listen() so a connecting client can be given the
     * server's. */
    uint8_t        pc_set;
    sock_cred_t    pc;
    sock_cred_t    own;
    uint8_t        so_passpidfd;  /* SO_PASSPIDFD: recvmsg gives the sender as a pidfd (SCM_PIDFD) */

    /* AF_NETLINK */
    uint32_t  nl_pid;           /* bound port id, 0 until bind() or first send */
    uint32_t  nl_groups;        /* joined multicast groups 1..32, as a bit mask */
    uint8_t   nl_pktinfo;       /* NETLINK_PKTINFO: recvmsg names the group a message went to */

    struct net_namespace *net_ns;   /* network namespace this socket lives in */

    /* AF_UNIX garbage collection (socket.c, unix_gc): how many passed copies of
     * this socket's file wait in receive queues, and that file */
    uint32_t       unix_inflight;
    uint32_t       gc_refs;
    uint8_t        gc_state;
    struct socket *gc_next, *gc_prev;
    void          *gc_file;
    uint64_t       cookie;            /* SO_COOKIE: given on first ask, never 0, never reused */
} socket_t;

/* Per-process socket table — max 16 sockets per process for now */
#define SOCK_MAX_PER_PROC 16

/* Kernel socket API */
socket_t *sock_alloc(int domain, int type, int proto);
/* IPv4 egress device for dst from this socket (bound device, else the device
 * of its local address, else the table); the namespace's lo = unreachable */
netdev_t *sock_route4(socket_t *s, uint32_t dst);
void      sock_free(socket_t *s);
void      sock_hold(socket_t *s);   /* refcount++ */
struct netdev;
void      sock_packet_deliver(struct netdev *dev, const uint8_t *frame, uint16_t len);   /* AF_PACKET tap */
/* what the machine sends, to the ETH_P_ALL taps as PACKET_OUTGOING (netdev_tx) */
void      sock_packet_deliver_out(struct netdev *dev, const uint8_t *frame, uint16_t len);
extern volatile uint32_t packet_socks;   /* AF_PACKET sockets alive: 0 skips the tap */
/* kernel/net/packet.c: SOL_PACKET options and the TPACKET_V2 receive ring */
long     packet_setsockopt(socket_t *s, int opt, const void *uval, uint32_t len);
long     sock_filter_setopt(socket_t *s, int opt, const void *uval, uint32_t len);   /* SO_{ATTACH,DETACH,LOCK}_FILTER */
long     sock_filter_getopt(socket_t *s, void *uval, uint32_t *ulenp, uint32_t ulen);  /* SO_GET_FILTER */
long     packet_getsockopt(socket_t *s, int opt, void *uval, uint32_t *ulenp, uint32_t ulen);
int      packet_ring_put(socket_t *s, struct netdev *dev, int ifindex, const uint8_t *frame,
                         uint16_t len, uint8_t pkttype, uint32_t cap);   /* 1: the ring took (or dropped) it */
#define UDP_FILTER_DROP 0xFFFFFFFFu
uint32_t udp_filter_run(socket_t *s, uint16_t src_port, uint16_t dst_port, const uint8_t *data, uint16_t len);
uint32_t packet_filter_run(socket_t *s, struct netdev *dev, int ifindex, const uint8_t *frame,
                           uint16_t len, uint8_t pkttype);   /* bytes kept, 0 drops; under recv_lock */
uint64_t packet_ring_mmap(socket_t *s, uint64_t off);     /* page of the ring, held for the map */
int      packet_ring_readable(socket_t *s);
void     packet_ring_free(socket_t *s);
void      sock_put(socket_t *s);    /* refcount--; frees the socket at 0 (NULL-safe) */
/* AF_UNIX connections (unix_peer above) */
int       unix_link(socket_t *s, socket_t *fresh);   /* make them peers; -EISCONN when s has one */
void      unix_close(socket_t *s);   /* s closes: its peer sees the end, its unread data goes */
void      unix_wake_reader(socket_t *s);
/* s gets its name; whoever sees the length sees the whole of it */
static inline void unix_name_set(socket_t *s, const char *name, int len)
{
    memcpy(s->unix_path, name, (size_t)len);
    __atomic_store_n(&s->unix_path_len, len, __ATOMIC_RELEASE);
}
static inline int unix_name_len(const socket_t *s)
{
    return __atomic_load_n(&s->unix_path_len, __ATOMIC_ACQUIRE);
}
/* s has a peer that is still open */
static inline int unix_peer_open(const socket_t *s)
{
    const socket_t *p = __atomic_load_n(&s->unix_peer, __ATOMIC_ACQUIRE);
    return p && !__atomic_load_n(&p->unix_closed, __ATOMIC_ACQUIRE);
}
/* The listen queue, one model for TCP and AF_UNIX streams: */
extern int net_somaxconn;                           /* net.core.somaxconn */
int       sock_backlog_of(int backlog);              /* listen()'s argument as kept */
int       sock_acceptq_full(const socket_t *ls);     /* no room for one more */
void      sock_acceptq_add_locked(socket_t *ls, socket_t *c);   /* ls->recv_lock held */
void      sock_acceptq_untake(socket_t *ls, socket_t *c);       /* taken and not accepted: the next one again */
socket_t *sock_acceptq_take_locked(socket_t *ls);    /* ls->recv_lock held; NULL if empty */
socket_t *sock_acceptq_detach_locked(socket_t *ls);  /* the whole list, emptied */

/* SCM_RIGHTS files entering (sendmsg) and leaving (recvmsg, a dropped skb) a
 * receive queue, and the collector of AF_UNIX sockets only those queues keep */
void      unix_inflight_add(void **files, int n);
void      unix_inflight_del(void **files, int n);
void      unix_gc(void);

/* UDP delivery hook (ns = the receiving device's network namespace) */
void sock_udp_deliver(netdev_t *dev, uint32_t src_ip, uint32_t dst_ip, uint8_t ttl,
                      uint16_t src_port, uint16_t dst_port, struct skb *skb);
/* how well a socket on the right port fits a packet's addresses; -1: not at all */
int  sock_fit4(const socket_t *s, uint32_t dst, uint32_t src, uint16_t sport);
int  sock_fit6(const socket_t *s, const in6_addr_t *dst, const in6_addr_t *src, uint16_t sport);
void sock_udp6_deliver(netdev_t *dev, const in6_addr_t *src, const in6_addr_t *dst,
                       uint8_t hops, uint16_t src_port, uint16_t dst_port, struct skb *skb);
/* skb leaves s's queue (recv_lock held) */
static inline void sock_dgram_took(socket_t *s, const struct skb *skb)
{
    if (s->dgram_held) s->dgram_held -= SKB_TRUESIZE(skb);   /* 0: a queue that counts another way */
}

/* ICMP echo-reply delivery to RAW sockets */
void sock_icmp_deliver(struct net_namespace *ns, uint32_t src_ip, const void *data, uint16_t len);
/* an ICMPv6 message dev took in, from src to dst with hop limit hops, to the
 * raw ICMPv6 sockets that match, and an echo reply to a ping socket */
void sock_icmp6_deliver(netdev_t *dev, const in6_addr_t *src, const in6_addr_t *dst, uint8_t hops,
                        const void *data, uint32_t len);
/* a multicast group joined (IPV6_JOIN_GROUP) by a socket of ns on ifindex */
int  sock_mc6_joined(struct net_namespace *ns, int ifindex, const in6_addr_t *group);

/* one IPV6_JOIN_GROUP membership: the group and the interface (0: any) */
struct ip6_group { in6_addr_t addr; int32_t ifindex; };

/* Global socket table */
void      sock_register(socket_t *s);
spinlock_t *sock_conn_lock(uint16_t local_port, uint16_t remote_port);   /* of sock_conn_chain; gsock_lock does as well */
void      sock_register_locked(socket_t *s);   /* gsock_lock held */
void      sock_unregister(socket_t *s);
int       gsock_count(void);
/* dev, number ifindex there, has left namespace ns: a packet socket bound to it gets
 * ENETDOWN and is bound to nothing, another one sends nowhere until it is bound anew */
void sock_forget_dev(netdev_t *dev, net_namespace_t *ns, int ifindex);
extern socket_t **gsock;
extern int        gsock_cap;
extern spinlock_t gsock_lock;
/* The registered stream sockets whose ports may be these, oldest first: a listener
 * has remote_port 0. The chain is by a hash, so look at the ports. Under gsock_lock. */
socket_t *sock_conn_chain(uint16_t local_port, uint16_t remote_port);

/* TCP data delivery */
int  sock_tcp_deliver(socket_t *s, const void *data, uint16_t len);
int  sock_own(socket_t *s);                         /* the caller's cgroup pays for s */
int  sock_charge_skb(socket_t *s, skb_t *skb);      /* to s's owner; nonzero: drop it */
void sock_queue_skb(socket_t *s, skb_t *skb);

/* AF_NETLINK */
#define NETLINK_SEND_MAX 32768
int  netlink_bind(socket_t *s, uint32_t pid, uint32_t groups);
int  netlink_request(socket_t *s, const void *buf, size_t len);
int  netlink_post(socket_t *s, const void *data, uint32_t n);   /* raw datagram from the kernel */
/* who sent the datagram netlink_recv returned: recvmsg's name and credentials */
typedef struct { uint32_t portid, group; int32_t pid; uint32_t uid, gid; } nl_from_t;
long netlink_recv(socket_t *s, const k_iovec *iov, uint64_t niov, int flags,
                  int nonblock, int *out_flags, nl_from_t *from, int kind);   /* kind: hal.h BUF_* of iov */
/* NETLINK_KOBJECT_UEVENT: a datagram from userspace to dst_pid and/or group
 * (sockaddr_nl), and the kernel's own multicast to every listener of a group */
long netlink_uevent_send(socket_t *s, const void *buf, uint32_t len,
                         uint32_t dst_pid, uint32_t dst_groups);
void netlink_kernel_multicast(int proto, uint32_t group, const void *data, uint32_t len);
void netlink_link_notify(netdev_t *d);   /* RTM_NEWLINK to RTNLGRP_LINK */
void netlink_link_gone(netdev_t *d);     /* RTM_DELLINK: it leaves its namespace */
/* an address came to d or changed there, or (gone) left it: RTM_NEWADDR or
 * RTM_DELADDR to RTNLGRP_IPV4_IFADDR, RTNLGRP_IPV6_IFADDR. Not under a lock. */
void netlink_addr4_notify(netdev_t *d, uint32_t ip, uint32_t mask, int gone);
void netlink_addr6_notify(netdev_t *d, const netaddr6_t *a, int gone);
/* SOL_NETLINK options; 1 when opt is not handled here */
long netlink_setsockopt(socket_t *s, int opt, int val);

/* AF_UNIX send */
int unix_send(socket_t *s, const void *data, uint16_t len);
int unix_send_to(socket_t *s, socket_t *peer, const void *data, uint16_t len);   /* a datagram to a named socket */
int unix_can_send(socket_t *s);
int unix_send_scm(socket_t *s, const void *data, uint16_t len, void **files, int nfiles);
int unix_send_scm_to(socket_t *s, socket_t *peer, const void *data, uint16_t len, void **files, int nfiles);

/* The events (POLL*, kernel/poll.h) that may have come true on the socket, told after
 * the change is made: data in is POLLIN_SET, room to send POLLOUT_SET. Each one told is
 * an edge for EPOLLET, so what did not change is not told. */
static inline void sock_ready(socket_t *s, uint32_t events) { poll_src_wake(&s->src, events); }

/* Any of them: connected, refused, shut down, an error */
static inline void sock_notify(socket_t *s) { sock_ready(s, POLL_ANY); }

/* An event of our own, above the ABI's: the queue of an AF_UNIX datagram socket has
 * room again. Who sends to it by name waits for it on the socket itself. */
#define SOCK_ROOM 0x10000u

/* readv/writev on a socket go the message path: one datagram for all pieces */
struct vfs_file;
long sock_writev(struct vfs_file *f, const void *uiov, int cnt);

#endif
