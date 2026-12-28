/* SPDX-License-Identifier: EUPL-1.2 */
/* ws2.h: what the files of ws2_32.dll share */
#ifndef RANIX_WIN_WS2_H
#define RANIX_WIN_WS2_H

#define WINSOCK_API_LINKAGE
#define _WINSOCK_DEPRECATED_NO_WARNINGS
#define INCL_WINSOCK_API_PROTOTYPES 1
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include "../small/small.h"
#include "rxabi.h"
#include "rxlx.h"
#include "rxsock.h"

NTDLL NTSTATUS NTAPI NtRtxFdToHandle(int, ACCESS_MASK, ULONG, HANDLE *);
NTDLL NTSTATUS NTAPI NtRtxHandleToFd(HANDLE, ULONG, int *);
NTDLL PVOID NTAPI RtxUnixOpen(const char *);
NTDLL PVOID NTAPI RtxUnixSym(PVOID, const char *);

/* names and numbers of Linux */
#define AF_INET6_LX 10
#define SOCK_NONBLOCK_LX 0x800
#define SOCK_CLOEXEC_LX 0x80000
enum { MSG_OOB_LX = 1, MSG_PEEK_LX = 2, MSG_DONTROUTE_LX = 4, MSG_TRUNC_LX = 0x20, MSG_DONTWAIT_LX = 0x40, MSG_WAITALL_LX = 0x100, MSG_NOSIGNAL_LX = 0x4000 };
enum { IN_LX = 1, PRI_LX = 2, OUT_LX = 4, ERR_LX = 8, HUP_LX = 0x10, NVAL_LX = 0x20, RDHUP_LX = 0x2000 };
enum { E_INTR = 4, E_IO = 5, E_BADF = 9, E_AGAIN = 11, E_NOMEM = 12, E_ACCES = 13, E_FAULT = 14, E_INVAL = 22, E_MFILE = 24, E_PIPE = 32, E_INPROGRESS = 115 };
struct lxpoll { int fd; SHORT events, revents; };
struct lxmsg { void *name; int namelen, pad; void *iov; SIZE_T niov; void *control; SIZE_T controllen; int flags, pad2; };
struct lxiov { void *base; SIZE_T len; };
struct lxevent { ULONG events; ULONG64 data; } __attribute__((packed));

/* what we know of a socket; one place for each handle, never freed */
struct sock {
	SOCKET h;
	LONG gen;                       /* another number whenever the handle became another socket */
	LONG known, users;              /* users: threads inside a call that may wait */
	int family, type, proto;
	BOOL nonblock, listening, connecting, shut_send;
	DWORD rcvtimeo, sndtimeo;
	/* WSAEventSelect */
	HANDLE event;
	HWND wnd; UINT msg;                     /* or a message to a window (WSAAsyncSelect) */
	LONG mask, want, seen;          /* want: conditions that may still be told; seen: told, not fetched yet */
	int errors[FD_MAX_EVENTS];
	BOOL watched;
};

int wsa_errno(int e);                   /* errno -> WSAE* */
int wsa_status(NTSTATUS st);
static inline int no(int e) { SetLastError(e); return SOCKET_ERROR; }
/* the descriptor of a socket and what we know of it; -1 with the error set */
int sock_fd(SOCKET s, struct sock **p);
BOOL listens(struct sock *k, int fd);
void events_start(struct sock *k, int fd);
/* until one of events is there: 0, or a WSAE* */
int sock_wait(int fd, struct sock *k, int events, DWORD ms);
SOCKET sock_adopt(int fd, int family, int type, int proto, BOOL overlapped);
void addr_out(void *a);                 /* the family, Linux to Windows */
/* a copy with the family of Linux; the length, or -1 */
int addr_in(const struct sockaddr *a, int n, struct sockaddr_storage *out);
void events_again(struct sock *k, int fd, LONG what);   /* these conditions may be told again */
void events_forget(struct sock *k);
BOOL started(void);
int ioctl_extension(const GUID *g, void **fn);
extern CRITICAL_SECTION evlock;

#endif
