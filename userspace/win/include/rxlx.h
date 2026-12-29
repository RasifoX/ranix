/* SPDX-License-Identifier: EUPL-1.2 */
/* rxlx.h: Linux system calls from PE code */
#ifndef RANIX_WIN_RXLX_H
#define RANIX_WIN_RXLX_H

/* ---- Linux system calls (they work beside the Windows ones) ------------- */

enum { LX_read = 0, LX_write = 1, LX_open = 2, LX_close = 3, LX_stat = 4, LX_fstat = 5, LX_poll = 7, LX_lseek = 8, LX_mmap = 9, LX_mprotect = 10,
	LX_munmap = 11, LX_ioctl = 16, LX_pread = 17, LX_access = 21, LX_sched_yield = 24, LX_madvise = 28, LX_getpid = 39, LX_uname = 63,
	LX_socket = 41, LX_connect = 42, LX_shutdown = 48, LX_bind = 49, LX_listen = 50, LX_getsockname = 51, LX_getpeername = 52,
	LX_socketpair = 53, LX_setsockopt = 54, LX_getsockopt = 55, LX_sendmsg = 46, LX_recvmsg = 47, LX_fcntl = 72, LX_getcwd = 79, LX_rename = 82, LX_mkdir = 83, LX_rmdir = 84, LX_chmod = 90, LX_fchmod = 91, LX_eventfd2 = 290, LX_getxattr = 191, LX_fgetxattr = 193, LX_unlink = 87, LX_symlink = 88, LX_readlink = 89, LX_sysinfo = 99, LX_getuid = 102, LX_getgid = 104, LX_geteuid = 107, LX_getegid = 108, LX_getgroups = 115, LX_prctl = 157,
	LX_arch_prctl = 158, LX_gettid = 186, LX_futex = 202, LX_getdents64 = 217, LX_clock_gettime = 228, LX_exit_group = 231, LX_openat = 257,
	LX_epoll_ctl = 233, LX_epoll_wait = 232, LX_accept4 = 288, LX_epoll_create1 = 291, LX_inotify_init1 = 294, LX_inotify_add_watch = 254,
	LX_getrandom = 318, LX_membarrier = 324, LX_pidfd_open = 434, LX_pidfd_getfd = 438 };

#ifdef __i386__
/*
 * 32-bit code: through the gate of the stand-in into 64-bit code, with the
 * 64-bit numbers. Pointers and values of 32 bits are sign-extended: all memory
 * of a 32-bit program is below 2 GB. Structures are the 64-bit kernel's.
 */
#define RX_GATE_LINUX 0x4C580000u
static inline LONG_PTR lx6(LONG64 n, LONG64 a, LONG64 b, LONG64 c, LONG64 d, LONG64 e, LONG64 f)
{
	LONG64 v[7] = { n, a, b, c, d, e, f }, r;
	void *p = v;
	__asm__ volatile("call *%%fs:0xC0" : "=A"(r), "+c"(p) : "a"(RX_GATE_LINUX) : "memory", "cc", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7");
	return (LONG_PTR)r;
}
#else
static inline LONG_PTR lx6(LONG_PTR n, LONG_PTR a, LONG_PTR b, LONG_PTR c, LONG_PTR d, LONG_PTR e, LONG_PTR f)
{
	register LONG_PTR r10 __asm__("r10") = d, r8 __asm__("r8") = e, r9 __asm__("r9") = f;
	LONG_PTR r;
	__asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
	return r;
}
#endif
#define LXN(_1, _2, _3, _4, _5, _6, _7, N, ...) N
#ifdef __i386__
#define LXA(x) (LONG64)__builtin_choose_expr(sizeof(x) == 8, (x), (LONG_PTR)(x))
#else
#define LXA(x) (LONG_PTR)(x)
#endif
#define lx1(n) lx6(n, 0, 0, 0, 0, 0, 0)
#define lx2(n, a) lx6(n, LXA(a), 0, 0, 0, 0, 0)
#define lx3(n, a, b) lx6(n, LXA(a), LXA(b), 0, 0, 0, 0)
#define lx4(n, a, b, c) lx6(n, LXA(a), LXA(b), LXA(c), 0, 0, 0)
#define lx5(n, a, b, c, d) lx6(n, LXA(a), LXA(b), LXA(c), LXA(d), 0, 0)
#define lx6a(n, a, b, c, d, e) lx6(n, LXA(a), LXA(b), LXA(c), LXA(d), LXA(e), 0)
#define lx7(n, a, b, c, d, e, f) lx6(n, LXA(a), LXA(b), LXA(c), LXA(d), LXA(e), LXA(f))
#define lx(...) LXN(__VA_ARGS__, lx7, lx6a, lx5, lx4, lx3, lx2, lx1)(__VA_ARGS__)

struct lx_timespec { LONG64 sec, nsec; };

#endif
