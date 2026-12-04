/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_SYSCALL_LEGACY_H
#define ASM_SYSCALL_LEGACY_H

#include <asm/cpu.h>   /* mips_cache_sync_all, for cacheflush */

/* The calls o32 keeps from before the *at forms: each the same kernel function
 * its successor reaches (kernel/syscall.c's dispatch; ctx, a, ret are its:
 * ctx is the call's own frame, task->ctx is stale once it has slept) */
/* a 64-bit value from its two 32-bit halves */
#define O32_LL(hi, lo) (((uint64_t)(uint32_t)(hi) << 32) | (uint32_t)(lo))

#define ARCH_SYSCALL_LEGACY \
	case SYS_ARCH_PIPE: {   /* o32 pipe(): the two fds come back in v0 and v1 */ \
		int fds_[2] = { -1, -1 }; \
		*ret = sys_pipe2((int*)a[0], 0); \
		if (*ret == 0 && copy_from_user(fds_, (const void *)a[0], sizeof fds_) == 0) { \
			*ret = fds_[0]; ctx->regs[3] = (uint32_t)fds_[1]; \
		} \
		break; } \
	case SYS_ARCH_OPEN:    *ret = sys_open((const char*)a[0], (int)a[1], (mode_t)a[2]); break; \
	case SYS_ARCH_STAT:    *ret = sys_stat_path((const char*)a[0], (linux_stat_t*)a[1]); break; \
	case SYS_ARCH_LSTAT:   *ret = sys_lstat_path((const char*)a[0], (linux_stat_t*)a[1]); break; \
	case SYS_ARCH_ACCESS:  *ret = sys_access((const char*)a[0], (int)a[1]); break; \
	case SYS_ARCH_POLL:    *ret = sys_poll((linux_pollfd_t*)a[0], (uint64_t)a[1], (int)a[2]); break; \
	case SYS_ARCH_DUP2:    *ret = sys_dup2((int)a[0], (int)a[1]); break; \
	case SYS_ARCH_MKDIR:   *ret = sys_mkdir((const char*)a[0], (mode_t)a[1]); break; \
	case SYS_ARCH_RMDIR:   *ret = sys_rmdir((const char*)a[0]); break; \
	case SYS_ARCH_UNLINK:  *ret = sys_unlink((const char*)a[0]); break; \
	case SYS_ARCH_RENAME:  *ret = sys_rename((const char*)a[0], (const char*)a[1]); break; \
	case SYS_ARCH_CHMOD:   *ret = sys_chmod((const char*)a[0], (mode_t)a[1]); break; \
	case SYS_ARCH_GETPGRP: *ret = sys_getpgrp(); break; \
	case SYS_ARCH_LINK:    *ret = sys_linkat(AT_FDCWD, (const char*)a[0], AT_FDCWD, (const char*)a[1], 0); break; \
	case SYS_ARCH_SYMLINK: *ret = sys_symlink((const char*)a[0], (const char*)a[1]); break; \
	case SYS_ARCH_READLINK: *ret = sys_readlinkat_vfs(AT_FDCWD, (const char*)a[0], (char*)a[1], (size_t)a[2]); break; \
	case SYS_ARCH_CREAT:   *ret = sys_creat((const char*)a[0], (mode_t)a[1]); break; \
	case SYS_ARCH_CHOWN:   *ret = sys_chown((const char*)a[0], (uid_t)a[1], (gid_t)a[2]); break; \
	case SYS_ARCH_LCHOWN:  *ret = sys_lchown((const char*)a[0], (uid_t)a[1], (gid_t)a[2]); break; \
	case O32_TRUNCATE:     *ret = sys_truncate((const char*)a[0], (off_t)(int32_t)a[1]); break;   /* a long */ \
	case O32_FTRUNCATE:    *ret = sys_ftruncate((int)a[0], (off_t)(int32_t)a[1]); break; \
	case SYS_ARCH_ALARM:   *ret = sys_alarm((unsigned int)a[0]); break; \
	case SYS_ARCH_TIME_SYSCALL: *ret = sys_time_syscall((long*)a[0]); break; \
	case SYS_ARCH_EPOLL_CREATE: *ret = (int)a[0] <= 0 ? -EINVAL : sys_epoll_create1(0); break; \
	case SYS_ARCH_EVENTFD: *ret = sys_eventfd2((unsigned int)a[0], 0); break;   /* eventfd(initval): no flags argument */ \
	case SYS_ARCH_INOTIFY_INIT: *ret = sys_inotify_init1(0); break; \
	case SYS_ARCH_PAUSE:   *ret = sys_pause(); break; \
	case O32_IPC:          *ret = sys_ipc((unsigned int)a[0], (long)a[1], (unsigned long)a[2], (unsigned long)a[3], (void*)a[4], (long)a[5]); break; \
	case O32_CACHEFLUSH:   mips_cache_sync_all(); *ret = 0; break;   /* every view, I and D */ \
	case O32_MQ_TIMEDSEND: *ret = sys_mq_timedsend32((int)a[0], (const char*)a[1], (size_t)a[2], (uint32_t)a[3], (const void*)a[4]); break; \
	case O32_MQ_TIMEDRECEIVE: *ret = sys_mq_timedreceive32((int)a[0], (char*)a[1], (size_t)a[2], (uint32_t*)a[3], (const void*)a[4]); break; \
	case SYS_ARCH_MKNOD:   *ret = sys_mknod((const char*)a[0], (mode_t)a[1], (uint64_t)(uint32_t)a[2]); break; \
	case SYS_ARCH_EPOLL_WAIT: *ret = sys_epoll_pwait((int)a[0], (linux_epoll_event_t*)a[1], (int)a[2], (int)a[3], NULL, 0); break; \
	case O32_NANOSLEEP:       *ret = sys_nanosleep_time32((const void *)a[0], (void *)a[1]); break; \
	case O32_CLOCK_GETTIME:   *ret = sys_clock_gettime_time32((int)a[0], (void *)a[1]); break; \
	case O32_CLOCK_SETTIME:   *ret = sys_clock_settime_time32((int)a[0], (const void *)a[1]); break; \
	case O32_CLOCK_GETRES:    *ret = sys_clock_getres_time32((int)a[0], (void *)a[1]); break; \
	case O32_CLOCK_NANOSLEEP: *ret = sys_clock_nanosleep_time32((int)a[0], (int)a[1], (const void *)a[2], (void *)a[3]); break; \
	case O32_GETTIMEOFDAY:    *ret = sys_gettimeofday_time32((void *)a[0], (void *)a[1]); break; \
	case O32_SETTIMEOFDAY:    *ret = sys_settimeofday_time32((const void *)a[0], (const void *)a[1]); break; \
	case O32_NEWSELECT:       *ret = sys_select_time32((int)a[0], (uint64_t *)a[1], (uint64_t *)a[2], (uint64_t *)a[3], (const void *)a[4]); break; \
	case O32_PSELECT6:        *ret = sys_pselect6_time32((int)a[0], (uint64_t *)a[1], (uint64_t *)a[2], (uint64_t *)a[3], (const void *)a[4], (void *)a[5]); break; \
	case O32_PPOLL:           *ret = sys_ppoll_time32((linux_pollfd_t *)a[0], (uint64_t)(unsigned long)a[1], (const void *)a[2], (void *)a[3], (size_t)a[4]); break; \
	case O32_FUTEX:           *ret = sys_futex_time32((uint32_t *)a[0], (int)a[1], (uint32_t)a[2], (const void *)a[3], (uint32_t *)a[4], (uint32_t)a[5]); break; \
	case O32_RT_SIGTIMEDWAIT: *ret = sys_rt_sigtimedwait_time32((const uint64_t *)a[0], (void *)a[1], (const void *)a[2], (size_t)a[3]); break; \
	case O32_UTIMENSAT:       *ret = sys_utimensat_time32((int)a[0], (const char *)a[1], (const void *)a[2], (int)a[3]); break; \
	case O32_TIMERFD_SETTIME: *ret = sys_timerfd_settime_time32((int)a[0], (int)a[1], (const void *)a[2], (void *)a[3]); break; \
	case O32_TIMERFD_GETTIME: *ret = sys_timerfd_gettime_time32((int)a[0], (void *)a[1]); break; \
	case O32_TIMER_SETTIME:   *ret = sys_timer_settime_time32((int)a[0], (int)a[1], (const void *)a[2], (void *)a[3]); break; \
	case O32_TIMER_GETTIME:   *ret = sys_timer_gettime_time32((int)a[0], (void *)a[1]); break; \
	case O32_SETITIMER:       *ret = sys_setitimer_time32((int)a[0], (const void *)a[1], (void *)a[2]); break; \
	case O32_GETITIMER:       *ret = sys_getitimer_time32((int)a[0], (void *)a[1]); break; \
	case O32_GETRUSAGE:       *ret = sys_getrusage_time32((int)a[0], (void *)a[1]); break; \
	case O32_WAIT4:           *ret = sys_wait4_time32((pid_t)a[0], (int *)a[1], (int)a[2], (void *)a[3]); break; \
	case O32_SCHED_RR_GET_INTERVAL: *ret = sys_sched_rr_get_interval_time32((pid_t)a[0], (void *)a[1]); break; \
	case O32_LLSEEK: { /* _llseek(fd, high, low, loff_t *result, whence) */ \
		int64_t r_ = sys_lseek((int)a[0], (off_t)O32_LL(a[1], a[2]), (int)a[4]); \
		if (r_ >= 0) *ret = copy_to_user((void *)a[3], &r_, sizeof r_) ? -EFAULT : 0; \
		else *ret = (long)r_; \
		break; } \
	case O32_PREAD64:     *ret = sys_pread64((int)a[0], (void*)a[1], (size_t)a[2], (off_t)O32_LL(a[4], a[5])); break; \
	case O32_PWRITE64:    *ret = sys_pwrite64((int)a[0], (void*)a[1], (size_t)a[2], (off_t)O32_LL(a[4], a[5])); break; \
	case O32_TRUNCATE64:  *ret = sys_truncate((const char*)a[0], (off_t)O32_LL(a[2], a[3])); break; \
	case O32_FTRUNCATE64: *ret = sys_ftruncate((int)a[0], (off_t)O32_LL(a[2], a[3])); break; \
	case O32_READAHEAD:   *ret = sys_readahead((int)a[0], (off_t)O32_LL(a[2], a[3]), (size_t)a[4]); break; \
	case O32_FALLOCATE:   *ret = sys_fallocate((int)a[0], (int)a[1], (off_t)O32_LL(a[2], a[3]), (off_t)O32_LL(a[4], a[5])); break; \
	case O32_SYNC_FILE_RANGE: { /* fd, pad, offset (a2:a3), nbytes (stack 16:20), flags (stack 24) */ \
		uint32_t fl_ = 0; \
		if (copy_from_user(&fl_, (const void *)(uintptr_t)(ctx->regs[29] + 24), sizeof fl_)) { *ret = -EFAULT; break; } \
		*ret = sys_sync_file_range((int)a[0], (off_t)O32_LL(a[2], a[3]), (off_t)O32_LL(a[4], a[5]), fl_); \
		break; } \
	case O32_PREADV:      *ret = sys_preadv((int)a[0], (const iovec_t *)a[1], (int)a[2], (off_t)O32_LL(a[4], a[3])); break; \
	case O32_PWRITEV:     *ret = sys_pwritev((int)a[0], (const iovec_t *)a[1], (int)a[2], (off_t)O32_LL(a[4], a[3])); break; \
	case SYS_ARCH_SET_THREAD_AREA: task_current()->tls_base = (uint64_t)(unsigned long)a[0]; *ret = 0; break;

/* Every older number and the call that replaced it, for rules that go by the
 * call (syscall_successor: the restart rule, a session's gate). musl on
 * o32 reaches pselect6, ppoll and the other time calls by their time32 numbers
 * whenever the time fits, truncate by truncate64, pread by its pair form: the
 * restart rule restarted pselect where Linux says EINTR, and a session's gate,
 * knowing only the generic numbers, refused truncate, pwrite, wait4 and the rest
 * with EPERM. The ipc(2) multiplexer carries semop, msgrcv and msgsnd (and the
 * shm and msg calls, which the gate allows alike). */
#define ARCH_SYSCALL_SUCCESSORS(X) \
	X(O32_NANOSLEEP, SYS_ARCH_NANOSLEEP) X(O32_CLOCK_NANOSLEEP, SYS_ARCH_CLOCK_NANOSLEEP) \
	X(O32_NEWSELECT, SYS_ARCH_PSELECT6) X(O32_PSELECT6, SYS_ARCH_PSELECT6) \
	X(O32_PPOLL, SYS_ARCH_PPOLL) X(O32_RT_SIGTIMEDWAIT, SYS_ARCH_RT_SIGTIMEDWAIT) \
	X(O32_IPC, SYS_ARCH_SEMOP) \
	X(O32_CLOCK_GETTIME, SYS_ARCH_CLOCK_GETTIME) X(O32_CLOCK_SETTIME, SYS_ARCH_CLOCK_SETTIME) \
	X(O32_CLOCK_GETRES, SYS_ARCH_CLOCK_GETRES) X(O32_GETTIMEOFDAY, SYS_ARCH_GETTIMEOFDAY) \
	X(O32_SETTIMEOFDAY, SYS_ARCH_SETTIMEOFDAY) X(O32_FUTEX, SYS_ARCH_FUTEX) \
	X(O32_UTIMENSAT, SYS_ARCH_UTIMENSAT) X(O32_TIMERFD_SETTIME, SYS_ARCH_TIMERFD_SETTIME) \
	X(O32_TIMERFD_GETTIME, SYS_ARCH_TIMERFD_GETTIME) X(O32_TIMER_SETTIME, SYS_ARCH_TIMER_SETTIME) \
	X(O32_TIMER_GETTIME, SYS_ARCH_TIMER_GETTIME) X(O32_SETITIMER, SYS_ARCH_SETITIMER) \
	X(O32_GETITIMER, SYS_ARCH_GETITIMER) X(O32_GETRUSAGE, SYS_ARCH_GETRUSAGE) \
	X(O32_WAIT4, SYS_ARCH_WAIT4) X(O32_SCHED_RR_GET_INTERVAL, SYS_ARCH_SCHED_RR_GET_INTERVAL) \
	X(O32_LLSEEK, SYS_ARCH_LSEEK) X(O32_PREAD64, SYS_ARCH_PREAD64) X(O32_PWRITE64, SYS_ARCH_PWRITE64) \
	X(O32_TRUNCATE, SYS_ARCH_TRUNCATE) X(O32_TRUNCATE64, SYS_ARCH_TRUNCATE) \
	X(O32_FTRUNCATE, SYS_ARCH_FTRUNCATE) X(O32_FTRUNCATE64, SYS_ARCH_FTRUNCATE) \
	X(O32_READAHEAD, SYS_ARCH_READAHEAD) X(O32_FALLOCATE, SYS_ARCH_FALLOCATE) \
	X(O32_SYNC_FILE_RANGE, SYS_ARCH_SYNC_FILE_RANGE) \
	X(O32_PREADV, SYS_ARCH_PREADV) X(O32_PWRITEV, SYS_ARCH_PWRITEV) \
	X(O32_MQ_TIMEDSEND, SYS_ARCH_MQ_TIMEDSEND) X(O32_MQ_TIMEDRECEIVE, SYS_ARCH_MQ_TIMEDRECEIVE)

#define ARCH_SYSCALL_LEGACY_FD_CASES   case SYS_ARCH_EPOLL_WAIT:
#define ARCH_SYSCALL_LEGACY_WAIT_CASES \
	case SYS_ARCH_POLL: case SYS_ARCH_PAUSE: case SYS_ARCH_EPOLL_WAIT: \
	case O32_NANOSLEEP: case O32_CLOCK_NANOSLEEP: case O32_NEWSELECT: case O32_PSELECT6: \
	case O32_PPOLL: case O32_FUTEX: case O32_WAIT4: case O32_RT_SIGTIMEDWAIT:

#endif
