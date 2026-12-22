/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef SYSCALL_POLL_H
#define SYSCALL_POLL_H

/* poll and select (kernel/select.c) and epoll (kernel/epoll.c) as system calls:
 * the ABI's structures, and the calls. Pointers are the caller's memory. */
#include <kernel/poll.h>
#include <kernel/time.h>
#include <asm/arch.h>

typedef struct { int fd; short events; short revents; } linux_pollfd_t;

/* struct epoll_event as the ABI has it: data aligned to 8, 16 bytes in all, but
 * packed (12) where asm/arch.h says so (x86_64, Linux's EPOLL_PACKED) */
#ifndef ARCH_EPOLL_EVENT_BYTES
#define ARCH_EPOLL_EVENT_BYTES 16
#endif
typedef struct {
	uint32_t events;
	uint8_t  _pad[ARCH_EPOLL_EVENT_BYTES - 12];
	uint64_t data;
} __attribute__((packed, aligned(4))) linux_epoll_event_t;
_Static_assert(sizeof(linux_epoll_event_t) == ARCH_EPOLL_EVENT_BYTES, "struct epoll_event");

/* A wait's end on CLOCK_MONOTONIC from the timeout a call was given: POLL_FOREVER for
 * none, 0 for "do not wait". Ends are checked on the clock, not on the tick. */
uint64_t wait_end_ms(int ms);
long     wait_end_set(uint64_t *end, const linux_timespec_t *ts);     /* 0, -EINVAL */
long     wait_end_user(uint64_t *end, const linux_timespec_t *uts);   /* the same, or -EFAULT; NULL: no end */

/* The signal mask a pselect, ppoll or epoll_pwait waits under. make's jobserver blocks
 * SIGCHLD except in here, so a child's exit has no other way to wake it. Entered with
 * the caller's mask (NULL: none, nothing changes); leaving puts the old one back, but on
 * -EINTR that is left to signal delivery, as the handler has to run under the new one. */
long wait_mask_enter(const void *umask, size_t size);
long wait_mask_leave(long ret);

long sys_poll(linux_pollfd_t *fds, uint64_t nfds, int timeout_ms);
long sys_ppoll(linux_pollfd_t *fds, uint64_t nfds, linux_timespec_t *ts, void *sigmask, size_t sigsetsize);
long sys_select(int nfds, void *r, void *w, void *e, linux_timeval_t *tv);
long sys_pselect6(int nfds, void *r, void *w, void *e, linux_timespec_t *ts, void *sigarg);

long epoll_max_watches(void);         /* fs.epoll.max_user_watches */
void epoll_set_max_watches(long n);

long sys_epoll_create1(int flags);
long sys_epoll_ctl(int epfd, int op, int fd, linux_epoll_event_t *uev);
long sys_epoll_pwait(int epfd, linux_epoll_event_t *uev, int max, int timeout_ms, void *sigmask, size_t sigsetsize);
long sys_epoll_pwait2(int epfd, linux_epoll_event_t *uev, int max, const linux_timespec_t *ts, void *sigmask, size_t sigsetsize);

#endif
