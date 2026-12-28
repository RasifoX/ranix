/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_CONTEXT_H
#define ASM_CONTEXT_H

#include <uapi/types.h>

/*
 * Saved on the stack by exceptions_asm.S before calling C handlers.
 * Hardware (CPU) pushes ss/rsp/rflags/cs/rip automatically.
 * We push the rest plus a vector number and error code slot.
 *
 *   offset 0   : fxsave area (512 bytes, 16-byte aligned)
 *   offset 512 : upper halves of ymm0-15 (256 bytes), when AVX is on
 *   offset 768 : r15-r8, rbp, rdi, rsi, rdx, rcx, rbx, rax  (15 * 8)
 *   offset 888 : vector
 *   offset 896 : error_code
 *   offset 904 : rip, cs, rflags, rsp, ss  (CPU-pushed, 5 * 8)
 *   total      : 944 bytes
 */
typedef struct {
	uint8_t  fxsave[512] __attribute__((aligned(16)));
	uint8_t  ymmh[256];
	uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
	uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
	uint64_t vector;
	uint64_t error_code;
	uint64_t rip, cs, rflags, rsp, ss;
} arch_context_t;

/* a task's FPU image (process_t.fpu): the fxsave area, then ymm0-15's upper halves */
#define ARCH_FPU_BYTES 768

#define ARCH_SPSR_KERNEL_TASK  0x202UL   /* RFLAGS kernel: IF=1 */
#define ARCH_SPSR_USER_TASK    0x202UL   /* RFLAGS user:   IF=1 */
/* The flags ring 3 can set for itself (POPF in the Intel SDM and the AMD APM):
 * CF PF AF ZF SF TF DF OF NT RF AC ID. A signal frame and a tracer may give
 * these; IF is always on, IOPL and the virtual-8086 ones always off. */
#define RFLAGS_USER            0x254DD5UL
#define RFLAGS_FROM_USER(v)    (((v) & RFLAGS_USER) | ARCH_SPSR_USER_TASK)

/* syscall register convention (x86_64 ABI) */
#define CTX_SYSCALL_N(ctx)      ((ctx)->rax)
#define CTX_SYSCALL_ARG0(ctx)   ((ctx)->rdi)
#define CTX_SYSCALL_ARG1(ctx)   ((ctx)->rsi)
#define CTX_SYSCALL_ARG2(ctx)   ((ctx)->rdx)
#define CTX_SYSCALL_ARG3(ctx)   ((ctx)->r10)
#define CTX_SYSCALL_ARG4(ctx)   ((ctx)->r8)
#define CTX_SYSCALL_ARG5(ctx)   ((ctx)->r9)
#define CTX_SYSCALL_RET(ctx, v) ((ctx)->rax = (uint64_t)(long)(v))
#define CTX_SYSCALL_RESULT(ctx) ((long)(ctx)->rax)   /* what a call its tracer skips returns */
#define CTX_SYSCALL_IP(ctx)     ((ctx)->rip)   /* just past the syscall instruction */
/* the return register as the call was made (Linux syscall_rollback): rax held the number */
#define CTX_SYSCALL_ROLLBACK(nr, arg0)  (nr)
/* the return register while the call runs: -ENOSYS (38), as Linux has it, so a
 * tracer reads that at the entry stop and the number only in orig_rax */
#define CTX_SYSCALL_ENTERED(ctx)  ((ctx)->rax = (uint64_t)-38L)
#define ARCH_SYSCALL_INSN_LEN  2               /* syscall: 0f 05 */

/* where a saved context was: program counter, stack, frame pointer, and
 * whether it was running in user mode */
#define CTX_PC(ctx)         ((ctx)->rip)
#define CTX_SP(ctx)         ((ctx)->rsp)
#define CTX_FP(ctx)         ((ctx)->rbp)
#define CTX_FROM_USER(ctx)  (((ctx)->cs & 3) == 3)

/* x86_64 syscall numbers */
/* Linux syscall numbers (sorted by number; the dispatch in syscall.c
 * references these names). */
#define SYS_ARCH_READ              0
#define SYS_ARCH_WRITE             1
#define SYS_ARCH_OPEN              2
#define SYS_ARCH_CLOSE             3
#define SYS_ARCH_STAT              4
#define SYS_ARCH_FSTAT             5
#define SYS_ARCH_LSTAT             6
#define SYS_ARCH_POLL              7
#define SYS_ARCH_LSEEK             8
#define SYS_ARCH_MMAP              9
#define SYS_ARCH_MPROTECT          10
#define SYS_ARCH_MUNMAP            11
#define SYS_ARCH_BRK               12
#define SYS_ARCH_RT_SIGACTION      13
#define SYS_ARCH_RT_SIGPROCMASK    14
#define SYS_ARCH_RT_SIGRETURN      15
#define SYS_ARCH_IOCTL             16
#define SYS_ARCH_PREAD64           17
#define SYS_ARCH_PWRITE64          18
#define SYS_ARCH_READV             19
#define SYS_ARCH_WRITEV            20
#define SYS_ARCH_ACCESS            21
#define SYS_ARCH_PIPE              22
#define SYS_ARCH_SELECT            23
#define SYS_ARCH_SCHED_YIELD       24
#define SYS_ARCH_MREMAP            25
#define SYS_ARCH_REMAP_FILE_PAGES 216
#define SYS_ARCH_MSYNC             26
#define SYS_ARCH_MADVISE           28
#define SYS_ARCH_FADVISE64         221
#define SYS_ARCH_PROCESS_VM_READV  310
#define SYS_ARCH_PROCESS_VM_WRITEV 311
#define SYS_ARCH_SHMGET            29
#define SYS_ARCH_SHMAT             30
#define SYS_ARCH_SHMCTL            31
#define SYS_ARCH_DUP               32
#define SYS_ARCH_DUP2              33
#define SYS_ARCH_PAUSE             34
#define SYS_ARCH_NANOSLEEP         35
#define SYS_ARCH_GETITIMER         36
#define SYS_ARCH_ALARM             37
#define SYS_ARCH_SETITIMER         38
#define SYS_ARCH_GETPID            39
#define SYS_ARCH_SENDFILE          40
#define SYS_ARCH_SOCKET            41
#define SYS_ARCH_CONNECT           42
#define SYS_ARCH_ACCEPT            43
#define SYS_ARCH_SENDTO            44
#define SYS_ARCH_RECVFROM          45
#define SYS_ARCH_SENDMSG           46
#define SYS_ARCH_RECVMSG           47
#define SYS_ARCH_SENDMMSG          307
#define SYS_ARCH_RECVMMSG          299
#define SYS_ARCH_SHUTDOWN          48
#define SYS_ARCH_BIND              49
#define SYS_ARCH_LISTEN            50
#define SYS_ARCH_GETSOCKNAME       51
#define SYS_ARCH_GETPEERNAME       52
#define SYS_ARCH_SOCKETPAIR        53
#define SYS_ARCH_SETSOCKOPT        54
#define SYS_ARCH_GETSOCKOPT        55
#define SYS_ARCH_CLONE             56
#define SYS_ARCH_FORK              57
#define SYS_ARCH_VFORK             58
#define SYS_ARCH_EXECVE            59
#define SYS_ARCH_EXIT              60
#define SYS_ARCH_WAIT4             61
#define SYS_ARCH_KILL              62
#define SYS_ARCH_UNAME             63
#define SYS_ARCH_SEMGET            64
#define SYS_ARCH_SEMOP             65
#define SYS_ARCH_SEMTIMEDOP        220
#define SYS_ARCH_SEMCTL            66
#define SYS_ARCH_SHMDT             67
#define SYS_ARCH_MSGGET            68
#define SYS_ARCH_MSGSND            69
#define SYS_ARCH_MSGRCV            70
#define SYS_ARCH_MSGCTL            71
#define SYS_ARCH_FCNTL             72
#define SYS_ARCH_FLOCK             73
#define SYS_ARCH_FSYNC             74
#define SYS_ARCH_FDATASYNC         75
#define SYS_ARCH_TRUNCATE          76
#define SYS_ARCH_FTRUNCATE         77
#define SYS_ARCH_GETCWD            79
#define SYS_ARCH_CHROOT            161
#define SYS_ARCH_PIVOT_ROOT        155
#define SYS_ARCH_CHDIR             80
#define SYS_ARCH_FCHDIR            81
#define SYS_ARCH_RENAME            82
#define SYS_ARCH_MKDIR             83
#define SYS_ARCH_RMDIR             84
#define SYS_ARCH_CREAT             85
#define SYS_ARCH_LINK              86
#define SYS_ARCH_UNLINK            87
#define SYS_ARCH_SYMLINK           88
#define SYS_ARCH_READLINK          89
#define SYS_ARCH_CHMOD             90
#define SYS_ARCH_FCHMOD            91
#define SYS_ARCH_CHOWN             92
#define SYS_ARCH_FCHOWN            93
#define SYS_ARCH_LCHOWN            94
#define SYS_ARCH_UMASK             95
#define SYS_ARCH_GETTIMEOFDAY      96
#define SYS_ARCH_SETTIMEOFDAY      164
#define SYS_ARCH_GETRLIMIT         97
#define SYS_ARCH_GETRUSAGE         98
#define SYS_ARCH_SYSINFO           99
#define SYS_ARCH_TIMES             100
#define SYS_ARCH_PTRACE            101
#define SYS_ARCH_GETUID            102
#define SYS_ARCH_SYSLOG            103
#define SYS_ARCH_GETGID            104
#define SYS_ARCH_SETUID            105
#define SYS_ARCH_SETGID            106
#define SYS_ARCH_GETEUID           107
#define SYS_ARCH_GETEGID           108
#define SYS_ARCH_SETPGID           109
#define SYS_ARCH_GETPPID           110
#define SYS_ARCH_GETPGRP           111
#define SYS_ARCH_SETSID            112
#define SYS_ARCH_SETREUID          113
#define SYS_ARCH_SETREGID          114
#define SYS_ARCH_GETGROUPS         115
#define SYS_ARCH_SETGROUPS         116
#define SYS_ARCH_SETRESUID         117
#define SYS_ARCH_GETRESUID         118
#define SYS_ARCH_SETRESGID         119
#define SYS_ARCH_GETRESGID         120
#define SYS_ARCH_GETPGID           121
#define SYS_ARCH_SETFSUID          122
#define SYS_ARCH_SETFSGID          123
#define SYS_ARCH_PERSONALITY       135
#define SYS_ARCH_GETCPU            309
#define SYS_ARCH_GETSID            124
#define SYS_ARCH_CAPGET            125
#define SYS_ARCH_CAPSET            126
#define SYS_ARCH_RT_SIGPENDING     127
#define SYS_ARCH_RT_SIGSUSPEND     130
#define SYS_ARCH_SIGALTSTACK       131
#define SYS_ARCH_MKNOD             133
#define SYS_ARCH_MKNODAT           259
#define SYS_ARCH_STATFS            137
#define SYS_ARCH_FSTATFS           138
#define SYS_ARCH_USTAT             136
#define SYS_ARCH_SYSFS             139
#define SYS_ARCH_VHANGUP           153
#define SYS_ARCH_GETPRIORITY       140
#define SYS_ARCH_SETPRIORITY       141
#define SYS_ARCH_MLOCK             149
#define SYS_ARCH_MUNLOCK           150
#define SYS_ARCH_MLOCKALL          151
#define SYS_ARCH_MUNLOCKALL        152
#define SYS_ARCH_SWAPON            167
#define SYS_ARCH_QUOTACTL          179
#define SYS_ARCH_QUOTACTL_FD       443
#define SYS_ARCH_ACCT              163
#define SYS_ARCH_SWAPOFF           168
#define SYS_ARCH_PRCTL             157
#define SYS_ARCH_ARCH_PRCTL        158
#define SYS_ARCH_IOPL              172
#define SYS_ARCH_IOPERM            173
#define SYS_ARCH_MODIFY_LDT        154
#define SYS_ARCH_SET_THREAD_AREA   205   /* by int $0x80 only, see exceptions_asm.S */
#define SYS_ARCH_GET_THREAD_AREA   211
#define SYS_ARCH_SETRLIMIT         160
#define SYS_ARCH_SYNC              162
#define SYS_ARCH_MOUNT             165
#define SYS_ARCH_UMOUNT2           166
#define SYS_ARCH_REBOOT            169
#define SYS_ARCH_KEXEC_LOAD               246
#define SYS_ARCH_KEXEC_FILE_LOAD          320
#define SYS_ARCH_SETHOSTNAME       170
#define SYS_ARCH_GETTID            186
#define SYS_ARCH_SETXATTR          188
#define SYS_ARCH_LSETXATTR         189
#define SYS_ARCH_GETXATTR          191
#define SYS_ARCH_LGETXATTR         192
#define SYS_ARCH_FGETXATTR         193
#define SYS_ARCH_LISTXATTR         194
#define SYS_ARCH_LLISTXATTR        195
#define SYS_ARCH_REMOVEXATTR       197
#define SYS_ARCH_TKILL             200
#define SYS_ARCH_TIME_SYSCALL      201
#define SYS_ARCH_FUTEX             202
#define SYS_ARCH_FUTEX_WAITV       449
#define SYS_ARCH_FUTEX_WAKE            454
#define SYS_ARCH_FUTEX_WAIT2           455
#define SYS_ARCH_FUTEX_REQUEUE         456
#define SYS_ARCH_CACHESTAT             451
#define SYS_ARCH_STATMOUNT             457
#define SYS_ARCH_LISTMOUNT             458
#define SYS_ARCH_SETXATTRAT            463
#define SYS_ARCH_GETXATTRAT            464
#define SYS_ARCH_LISTXATTRAT           465
#define SYS_ARCH_REMOVEXATTRAT         466
#define SYS_ARCH_LSM_GET_SELF_ATTR     459
#define SYS_ARCH_LSM_SET_SELF_ATTR     460
#define SYS_ARCH_LSM_LIST_MODULES      461
#define SYS_ARCH_SET_MEMPOLICY_HOME_NODE 450
#define SYS_ARCH_INIT_MODULE           175
#define SYS_ARCH_DELETE_MODULE         176
#define SYS_ARCH_FINIT_MODULE          313
#define SYS_ARCH_MAP_SHADOW_STACK      453
#define SYS_ARCH_MSEAL                 462
#define SYS_ARCH_LANDLOCK_CREATE_RULESET 444
#define SYS_ARCH_LANDLOCK_ADD_RULE       445
#define SYS_ARCH_LANDLOCK_RESTRICT_SELF  446
#define SYS_ARCH_ADD_KEY         248
#define SYS_ARCH_REQUEST_KEY     249
#define SYS_ARCH_KEYCTL          250
#define SYS_ARCH_SCHED_SETAFFINITY 203
#define SYS_ARCH_SCHED_SETPARAM        142
#define SYS_ARCH_SCHED_SETSCHEDULER    144
#define SYS_ARCH_SCHED_GETSCHEDULER    145
#define SYS_ARCH_KCMP                  312
#define SYS_ARCH_SCHED_SETATTR         314
#define SYS_ARCH_SCHED_GETATTR         315
#define SYS_ARCH_PROCESS_MRELEASE      448
#define SYS_ARCH_SCHED_GETPARAM        143
#define SYS_ARCH_SCHED_GET_PRIORITY_MAX 146
#define SYS_ARCH_SCHED_GET_PRIORITY_MIN 147
#define SYS_ARCH_SCHED_GETAFFINITY 204
#define SYS_ARCH_EPOLL_CREATE      213
#define SYS_ARCH_GETDENTS64        217
#define SYS_ARCH_GETDENTS          78
#define SYS_ARCH_SET_TID_ADDR      218
#define SYS_ARCH_CLOCK_SETTIME     227
#define SYS_ARCH_CLOCK_GETTIME     228
#define SYS_ARCH_CLOCK_GETRES      229
#define SYS_ARCH_ADJTIMEX          159
#define SYS_ARCH_CLOCK_ADJTIME     305
#define SYS_ARCH_CLOCK_NANOSLEEP   230
#define SYS_ARCH_EXIT_GROUP        231
#define SYS_ARCH_EPOLL_WAIT        232
#define SYS_ARCH_EPOLL_CTL         233
#define SYS_ARCH_TGKILL            234
#define SYS_ARCH_RT_SIGQUEUEINFO   129
#define SYS_ARCH_RT_TGSIGQUEUEINFO 297
#define SYS_ARCH_MQ_OPEN           240
#define SYS_ARCH_MQ_UNLINK         241
#define SYS_ARCH_MQ_TIMEDSEND      242
#define SYS_ARCH_MQ_TIMEDRECEIVE   243
#define SYS_ARCH_ASESS             2048   /* Ranix agent sessions, same number on every arch */
#define SYS_ARCH_MQ_NOTIFY         244
#define SYS_ARCH_MQ_GETSETATTR     245
#define SYS_ARCH_WAITID            247
#define SYS_ARCH_INOTIFY_INIT      253
#define SYS_ARCH_INOTIFY_ADD_WATCH 254
#define SYS_ARCH_INOTIFY_RM_WATCH  255
#define SYS_ARCH_OPENAT            257
#define SYS_ARCH_MKDIRAT           258
#define SYS_ARCH_FCHOWNAT          260
#define SYS_ARCH_NEWFSTATAT        262
#define SYS_ARCH_UNLINKAT          263
#define SYS_ARCH_RENAMEAT          264
#define SYS_ARCH_LINKAT            265
#define SYS_ARCH_SYMLINKAT         266
#define SYS_ARCH_READLINKAT        267
#define SYS_ARCH_FCHMODAT          268
#define SYS_ARCH_FACCESSAT         269
#define SYS_ARCH_PSELECT6          270
#define SYS_ARCH_PPOLL             271
#define SYS_ARCH_UNSHARE           272
#define SYS_ARCH_SET_ROBUST_LIST   273
#define SYS_ARCH_GET_ROBUST_LIST   274
#define SYS_ARCH_SPLICE            275
#define SYS_ARCH_TEE               276
#define SYS_ARCH_VMSPLICE          278
#define SYS_ARCH_SYNC_FILE_RANGE   277
#define SYS_ARCH_FUTIMENS          280 /* same number, used via fd path */
#define SYS_ARCH_UTIMENSAT         280
#define SYS_ARCH_EPOLL_PWAIT       281
#define SYS_ARCH_RT_SIGTIMEDWAIT   128
#define SYS_ARCH_PREADV 295
#define SYS_ARCH_PWRITEV 296
#define SYS_ARCH_PREADV2 327
#define SYS_ARCH_PWRITEV2 328
#define SYS_ARCH_MINCORE 27
#define SYS_ARCH_READAHEAD 187
#define SYS_ARCH_SYNCFS 306
#define SYS_ARCH_FSETXATTR 190
#define SYS_ARCH_FLISTXATTR 196
#define SYS_ARCH_LREMOVEXATTR 198
#define SYS_ARCH_FREMOVEXATTR 199
#define SYS_ARCH_SCHED_RR_GET_INTERVAL 148
#define SYS_ARCH_SETDOMAINNAME 171
#define SYS_ARCH_IOPRIO_SET 251
#define SYS_ARCH_IOPRIO_GET 252
#define SYS_ARCH_PKEY_ALLOC 330
#define SYS_ARCH_PKEY_FREE 331
#define SYS_ARCH_PKEY_MPROTECT 329
#define SYS_ARCH_OPENAT2 437
#define SYS_ARCH_FCHMODAT2 452
#define SYS_ARCH_RESTART_SYSCALL 219
#define SYS_ARCH_UTIME 132
#define SYS_ARCH_UTIMES 235
#define SYS_ARCH_FUTIMESAT 261
#define SYS_ARCH_SIGNALFD 282
#define SYS_ARCH_TIMER_CREATE      222
#define SYS_ARCH_TIMER_SETTIME     223
#define SYS_ARCH_TIMER_GETTIME     224
#define SYS_ARCH_TIMER_GETOVERRUN  225
#define SYS_ARCH_TIMER_DELETE      226
#define SYS_ARCH_TIMERFD_CREATE    283
#define SYS_ARCH_EVENTFD           284
#define SYS_ARCH_FALLOCATE         285
#define SYS_ARCH_TIMERFD_SETTIME   286
#define SYS_ARCH_TIMERFD_GETTIME   287
#define SYS_ARCH_ACCEPT4           288
#define SYS_ARCH_SIGNALFD4         289
#define SYS_ARCH_EVENTFD2          290
#define SYS_ARCH_EPOLL_CREATE1     291
#define SYS_ARCH_DUP3              292
#define SYS_ARCH_PIPE2             293
#define SYS_ARCH_INOTIFY_INIT1     294
#define SYS_ARCH_PRLIMIT64         302
#define SYS_ARCH_SETNS             308
#define SYS_ARCH_RENAMEAT2         316
#define SYS_ARCH_GETRANDOM         318
#define SYS_ARCH_MEMFD_CREATE      319
#define SYS_ARCH_MEMBARRIER        324
#define SYS_ARCH_MBIND              237
#define SYS_ARCH_SET_MEMPOLICY      238
#define SYS_ARCH_GET_MEMPOLICY      239
#define SYS_ARCH_MOVE_PAGES         279
#define SYS_ARCH_MIGRATE_PAGES      256
#define SYS_ARCH_PROCESS_MADVISE    440
#define SYS_ARCH_MEMFD_SECRET       447
#define SYS_ARCH_MLOCK2            325
#define SYS_ARCH_COPY_FILE_RANGE   326
#define SYS_ARCH_STATX             332
#define SYS_ARCH_NAME_TO_HANDLE_AT 303
#define SYS_ARCH_OPEN_BY_HANDLE_AT 304
#define SYS_ARCH_RSEQ              334
#define SYS_ARCH_FACCESSAT2        439
#define SYS_ARCH_EPOLL_PWAIT2      441
#define SYS_ARCH_EXECVEAT          322
#define SYS_ARCH_SECCOMP           317
#define SYS_ARCH_PIDFD_SEND_SIGNAL 424
#define SYS_ARCH_PIDFD_OPEN        434
#define SYS_ARCH_PIDFD_GETFD       438
#define SYS_ARCH_CLONE3            435
#define SYS_ARCH_CLOSE_RANGE       436
#define SYS_ARCH_IO_URING_SETUP    425
#define SYS_ARCH_IO_URING_ENTER    426
#define SYS_ARCH_IO_URING_REGISTER 427

/* Legacy calls this ABI still has, for kernel/asess.c's allow table: A(name)
 * allows a call, gate marks one whose arguments are checked */
#define ARCH_ASESS_LEGACY(A, gate) \
	A(OPEN), A(CREAT), A(STAT), A(LSTAT), A(ACCESS), A(READLINK), A(MKDIR), A(RMDIR), \
	A(UNLINK), A(RENAME), A(LINK), A(SYMLINK), A(CHMOD), A(CHOWN), A(LCHOWN), \
	A(PIPE), A(DUP2), A(POLL), A(SELECT), A(EPOLL_CREATE), A(EPOLL_WAIT), A(EVENTFD), \
	A(PAUSE), A(ALARM), A(FORK), A(VFORK), A(GETPGRP), A(ARCH_PRCTL), A(TIME_SYSCALL), \
	[SYS_ARCH_MKNOD] = gate,
#define ARCH_SYS_MKNOD_OR_NONE  SYS_ARCH_MKNOD

/* clone(2) argument order (x86_64: clone(flags, stack, ptid, ctid, tls)) */
#define ARCH_CLONE_ARG_TLS   4
#define ARCH_CLONE_ARG_CTID  3

/* the highest syscall number this ABI has (tables indexed by number) */
#define ARCH_SYSCALL_NR_MAX  SYS_ARCH_ASESS

#endif
