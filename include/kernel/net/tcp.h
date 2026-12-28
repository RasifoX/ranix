/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef _KERNEL_NET_TCP_H
#define _KERNEL_NET_TCP_H

#include <kernel/net/net.h>
#include <kernel/net/ip.h>
#include <kernel/net/ipv6.h>
#include <kernel/net/socket.h>

/* TCP flags */
#define TCP_FIN  0x01
#define TCP_SYN  0x02
#define TCP_RST  0x04
#define TCP_PSH  0x08
#define TCP_ACK  0x10
#define TCP_URG  0x20

typedef struct {
    uint16_t src_port;
    uint16_t dst_port;
    uint32_t seq;
    uint32_t ack;
    uint8_t  data_off;   /* high 4 bits = header len in 32-bit words */
    uint8_t  flags;
    uint16_t window;
    uint16_t checksum;
    uint16_t urgent;
} __attribute__((packed)) tcp_hdr_t;

/* pseudo header for checksum */
typedef struct {
    uint32_t src;
    uint32_t dst;
    uint8_t  zero;
    uint8_t  proto;
    uint16_t tcp_len;
} __attribute__((packed)) tcp_pseudo_t;

void tcp_rx(netdev_t *dev, skb_t *skb, ip_hdr_t *iph);
void tcp6_rx(netdev_t *dev, skb_t *skb, ipv6_hdr_t *ip6);

/* Called by connect() — send SYN, move to SYN_SENT */
int tcp_connect(socket_t *s);
int tcp_disconnect(socket_t *s);   /* connect(AF_UNSPEC): reset to a fresh, closed socket */

/* Called by send() — send data segment */
int tcp_send(socket_t *s, const void *data, uint16_t len);
#define TCP_HOLD_MAX 4096
void     tcp_hold_flush(socket_t *s);   /* what is held goes out now */
int tcp_hold_put(socket_t *s, const void *k, uint32_t n, uint8_t **spare);
uint32_t tcp_hold_take(socket_t *s, uint8_t *dst);
void     tcp_hold_done(socket_t *s, const uint8_t *left, uint32_t n);

/* Can tcp_send take a full segment now? Sleep until it can, or -4 on a signal. */
int tcp_can_send(const socket_t *s);
int tcp_send_wait(socket_t *s);

/* shutdown(SHUT_WR): send FIN */
void tcp_shutdown(socket_t *s);

/* The last close(): a FIN, or a RST when data was lost. 1 if the caller frees the socket */
int tcp_release(socket_t *s);

/* getsockopt(TCP_INFO): Linux's struct tcp_info as the C libraries have it, as much
 * of it as buflen takes; returns the bytes written into buf. */
#define TCP_INFO_LEN 104
uint32_t tcp_get_info(socket_t *s, void *buf, uint32_t buflen);
/* getsockopt(TCP_MAXSEG): payload of a full segment sent on this connection */
uint32_t tcp_seg_size(const socket_t *s);
/* A state (TCP_*, socket.h) by Linux's number, for what programs read */
uint8_t tcp_state_abi(int state);

/* Called by close() on a LISTEN socket — RST and free every queued connection
 * that was never accept()ed (otherwise they leak in gsock[] and tcp_tick keeps
 * driving them). */
void tcp_listener_abort(socket_t *s);

/* Called by listen() — mark LISTEN, set backlog */
int tcp_listen(socket_t *s, int backlog);

/* Called from sched tick — retransmit expired segments */
void tcp_tick(void);

/* Deliver received data into socket's recv queue and wake waiter; bytes taken */
int sock_tcp_deliver(socket_t *s, const void *data, uint16_t len);
/* A stream to this machine itself, more than a segment at a time. fit: how much of
 * len to put into one buffer (skb_ext_alloc) now, 0 when it has to go segment by
 * segment (tcp_send). send: its return is tcp_send's. */
uint32_t tcp_burst_fit(const socket_t *s, size_t len);
int tcp_send_burst(socket_t *s, struct skb_ext *x, uint32_t len);

/* Find a SOCK_STREAM socket by 4-tuple */
socket_t *tcp_sock_find(struct net_namespace *ns, uint32_t local_ip, uint16_t local_port,
                        uint32_t remote_ip, uint16_t remote_port);
/* A packet of this connection could not reach its peer (no neighbour answered,
 * or an ICMP destination unreachable came back): a connect still waiting fails
 * with err, as Linux's tcp_v4_err in SYN_SENT; an open connection carries on.
 * Addresses and ports in host order. */
void tcp_unreachable(struct net_namespace *ns, uint32_t local_ip, uint16_t local_port,
                     uint32_t remote_ip, uint16_t remote_port, int err);
socket_t *tcp_sock_find6(struct net_namespace *ns, const in6_addr_t *local_ip6, uint16_t local_port,
                         const in6_addr_t *remote_ip6, uint16_t remote_port);

/* Find the LISTEN socket for a SYN to this address (dst6, or dst4 when it is NULL) and port */
socket_t *tcp_listen_find(struct net_namespace *ns, uint16_t local_port,
                          const in6_addr_t *dst6, uint32_t dst4);

void     tcp_rx_consumed(socket_t *s, uint32_t n);
uint16_t alloc_port(void);
void     tcp_sock_free(socket_t *s);

#endif
