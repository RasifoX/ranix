/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_SYSCALL_LEGACY_H
#define ASM_SYSCALL_LEGACY_H

/* The calls o32 keeps from before the *at forms: each the same kernel function
 * its successor reaches (kernel/syscall.c's dispatch; a, ret are its) */
#define ARCH_SYSCALL_LEGACY \
	case SYS_ARCH_PIPE: {   /* o32 pipe(): the two fds come back in v0 and v1 */ \
		int fds_[2] = { -1, -1 }; \
		*ret = sys_pipe2((int*)a[0], 0); \
		if (*ret == 0 && copy_from_user(fds_, (const void *)a[0], sizeof fds_) == 0) { \
			*ret = fds_[0]; task_current()->ctx->regs[3] = (uint32_t)fds_[1]; \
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
	case O32_NANOSLEEP:       *ret = sys_nanosleep_time32((const void *)a[0], (void *)a[1]); break; \
	case O32_CLOCK_GETTIME:   *ret = sys_clock_gettime_time32((int)a[0], (void *)a[1]); break; \
	case O32_CLOCK_SETTIME:   *ret = sys_clock_settime_time32((int)a[0], (const void *)a[1]); break; \
	case O32_CLOCK_GETRES:    *ret = sys_clock_getres_time32((int)a[0], (void *)a[1]); break; \
	case O32_CLOCK_NANOSLEEP: *ret = sys_clock_nanosleep_time32((int)a[0], (int)a[1], (const void *)a[2], (void *)a[3]); break; \
	case O32_GETTIMEOFDAY:    *ret = sys_gettimeofday_time32((void *)a[0], (void *)a[1]); break; \
	case O32_SETTIMEOFDAY:    *ret = sys_settimeofday_time32((const void *)a[0], (const void *)a[1]); break; \
	case O32_NEWSELECT:       *ret = sys_select_time32((int)a[0], (uint64_t *)a[1], (uint64_t *)a[2], (uint64_t *)a[3], (const void *)a[4]); break; \
	case O32_PSELECT6:        *ret = sys_pselect6_time32((int)a[0], (uint64_t *)a[1], (uint64_t *)a[2], (uint64_t *)a[3], (const void *)a[4], (void *)a[5]); break; \
	case O32_PPOLL:           *ret = sys_ppoll_time32((linux_pollfd_t *)a[0], (uint64_t)(unsigned long)a[1], (const void *)a[2], (void *)a[3]); break; \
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
	case SYS_ARCH_SET_THREAD_AREA: task_current()->tls_base = (uint64_t)(unsigned long)a[0]; *ret = 0; break;

#define ARCH_SYSCALL_LEGACY_FD_CASES   case SYS_ARCH_EPOLL_WAIT:
#define ARCH_SYSCALL_LEGACY_WAIT_CASES \
	case SYS_ARCH_POLL: case SYS_ARCH_PAUSE: case SYS_ARCH_EPOLL_WAIT: \
	case O32_NANOSLEEP: case O32_CLOCK_NANOSLEEP: case O32_NEWSELECT: case O32_PSELECT6: \
	case O32_PPOLL: case O32_FUTEX: case O32_WAIT4: case O32_RT_SIGTIMEDWAIT:

#endif
