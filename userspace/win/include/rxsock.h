/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * rxsock.h: sockets between ws2_32.dll and the kernel side. A socket is an
 * ordinary file handle over a Linux socket. What finishes at once is a Linux
 * system call on its descriptor; what may finish later (overlapped requests)
 * goes through NtDeviceIoControlFile, so that events, completion ports, APCs
 * and CancelIoEx work as they do for every other file.
 */
#ifndef RANIX_WIN_RXSOCK_H
#define RANIX_WIN_RXSOCK_H

#include <stdint.h>

#define RTX_FD_OVERLAPPED 4u            /* NtRtxFdToHandle: requests may be left pending */
#define RTX_FD_BORROW     1u            /* NtRtxHandleToFd: the descriptor of the handle itself, not a copy */

#define RTX_IOCTL_SOCKET 0x00125200u

enum { RTX_SOCK_RECV = 1, RTX_SOCK_SEND, RTX_SOCK_ACCEPT, RTX_SOCK_CONNECT };

typedef struct { uint32_t len; void *buf; } RTX_SOCKBUF;        /* a WSABUF */

/* Addresses have the Windows form: only the number of AF_INET6 (23) differs from Linux. */
typedef struct {
	uint32_t size, op;
	const RTX_SOCKBUF *bufs;        /* read before the call returns; the memory they name is used until the end */
	uint32_t nbufs, flags;          /* flags of Linux: MSG_PEEK, MSG_OOB, MSG_WAITALL */
	void *name;                     /* RECV: gets the sender, or 0. SEND, CONNECT: the receiver, or 0 */
	int32_t *namelen;               /* RECV: in and out */
	uint32_t *flags_out;            /* RECV: gets 0, or MSG_PARTIAL of Windows for a cut datagram */
	uint32_t name_size;             /* SEND, CONNECT */
	/* SEND without bufs: so many bytes were sent already, and the request ends with this number */
	/* ACCEPT: the socket that becomes the new connection. bufs[0].buf gets first the data
	 * (`first` bytes at most, 0 = do not wait for any), then the two addresses, each a RTX_SOCKNAME */
	uint32_t first, local_size, remote_size;
	void *accept;
} RTX_SOCKET_IO;

typedef struct { int32_t len; uint8_t addr[28]; } RTX_SOCKNAME;

#endif
