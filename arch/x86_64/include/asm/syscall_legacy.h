/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_SYSCALL_LEGACY_H
#define ASM_SYSCALL_LEGACY_H

/* The calls x86_64's ABI keeps from before the *at and generic forms. Expanded
 * inside kernel/syscall.c's dispatch, so each is the same kernel function its
 * successor reaches; a, ret and the sys_* helpers are that file's. */
long sys_arch_prctl(int code, uint64_t addr);   /* arch/x86_64/segment.c */
long sys_ioperm(unsigned long from, unsigned long num, int turn_on);   /* arch/x86_64/ioperm.c */
long sys_iopl(unsigned int level);
long sys_thread_area(const arch_context_t *ctx, int set);   /* arch/x86_64/segment.c */
long sys_modify_ldt(int func, void *ptr, unsigned long bytecount);   /* arch/x86_64/ldt.c */

#define ARCH_SYSCALL_LEGACY \
	case SYS_ARCH_PIPE:    *ret = sys_pipe2((int*)a[0], 0); break; \
	case SYS_ARCH_OPEN:       *ret = sys_open((const char*)a[0], (int)a[1], (mode_t)a[2]); break; \
	case SYS_ARCH_STAT:    *ret = sys_stat_path((const char*)a[0], (linux_stat_t*)a[1]); break; \
	case SYS_ARCH_LSTAT:   *ret = sys_lstat_path((const char*)a[0], (linux_stat_t*)a[1]); break; \
	case SYS_ARCH_ACCESS:  *ret = sys_access((const char*)a[0], (int)a[1]); break; \
	case SYS_ARCH_SELECT:  *ret = sys_select((int)a[0], (uint64_t*)a[1], (uint64_t*)a[2], (uint64_t*)a[3], (linux_timeval_t*)a[4]); break; \
	case SYS_ARCH_POLL:    *ret = sys_poll((linux_pollfd_t*)a[0], (uint64_t)a[1], (int)a[2]); break; \
	case SYS_ARCH_DUP2:    *ret = sys_dup2((int)a[0], (int)a[1]); break; \
	case SYS_ARCH_VFORK:   *ret = sys_vfork(0, CLONE_VM | CLONE_VFORK | SIGCHLD); break; \
	case SYS_ARCH_MKDIR:   *ret = sys_mkdir((const char*)a[0], (mode_t)a[1]); break; \
	case SYS_ARCH_RMDIR:   *ret = sys_rmdir((const char*)a[0]); break; \
	case SYS_ARCH_UNLINK:  *ret = sys_unlink((const char*)a[0]); break; \
	case SYS_ARCH_LINK:    *ret = sys_linkat(AT_FDCWD, (const char*)a[0], AT_FDCWD, (const char*)a[1], 0); break; \
	case SYS_ARCH_SYMLINK: *ret = sys_symlink((const char*)a[0], (const char*)a[1]); break; \
	case SYS_ARCH_READLINK: *ret = sys_readlinkat_vfs(AT_FDCWD, (const char*)a[0], (char*)a[1], (size_t)a[2]); break; \
	case SYS_ARCH_RENAME:  *ret = sys_rename((const char*)a[0], (const char*)a[1]); break; \
	case SYS_ARCH_CHMOD:   *ret = sys_chmod((const char*)a[0], (mode_t)a[1]); break; \
	case SYS_ARCH_CHOWN:   *ret = sys_chown((const char*)a[0], (uid_t)a[1], (gid_t)a[2]); break; \
	case SYS_ARCH_ARCH_PRCTL: *ret = sys_arch_prctl((int)a[0], (uint64_t)a[1]); break; \
	case SYS_ARCH_IOPL:       *ret = sys_iopl((unsigned int)a[0]); break; \
	case SYS_ARCH_IOPERM:     *ret = sys_ioperm((unsigned long)a[0], (unsigned long)a[1], (int)a[2]); break; \
	case SYS_ARCH_SET_THREAD_AREA: *ret = sys_thread_area(ctx, 1); break; \
	case SYS_ARCH_GET_THREAD_AREA: *ret = sys_thread_area(ctx, 0); break; \
	case SYS_ARCH_MODIFY_LDT: *ret = sys_modify_ldt((int)a[0], (void*)a[1], (unsigned long)a[2]); break; \
	case SYS_ARCH_EPOLL_CREATE: *ret = (int)a[0] <= 0 ? -EINVAL : sys_epoll_create1(0); break; \
	case SYS_ARCH_EPOLL_WAIT:   *ret = sys_epoll_pwait((int)a[0], (linux_epoll_event_t*)a[1], (int)a[2], (int)a[3], NULL, 0); break; \
	case SYS_ARCH_GETPGRP:    *ret = sys_getpgrp(); break; \
	case SYS_ARCH_EVENTFD:    *ret = sys_eventfd2((unsigned int)a[0], 0); break;   /* eventfd(initval): no flags argument */ \
	case SYS_ARCH_INOTIFY_INIT: *ret = sys_inotify_init1(0); break; \
	case SYS_ARCH_PAUSE:       *ret = sys_pause(); break; \
	case SYS_ARCH_ALARM:       *ret = sys_alarm((unsigned int)a[0]); break; \
	case SYS_ARCH_CREAT:       *ret = sys_creat((const char*)a[0], (mode_t)a[1]); break; \
	case SYS_ARCH_LCHOWN:      *ret = sys_lchown((const char*)a[0], (uid_t)a[1], (gid_t)a[2]); break; \
	case SYS_ARCH_MKNOD:       *ret = sys_mknod((const char*)a[0], (mode_t)a[1], (uint64_t)a[2]); break; \
	case SYS_ARCH_TIME_SYSCALL: *ret = sys_time_syscall((long*)a[0]); break; \
	case SYS_ARCH_GETDENTS:    *ret = sys_getdents((int)a[0], (void*)a[1], (size_t)a[2]); break;

/* legacy calls that exist to wait (slowsys leaves them out) */
#define ARCH_SYSCALL_LEGACY_WAIT_CASES \
	case SYS_ARCH_POLL: case SYS_ARCH_SELECT: case SYS_ARCH_PAUSE: case SYS_ARCH_EPOLL_WAIT:

#endif
