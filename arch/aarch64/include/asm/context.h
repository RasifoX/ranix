/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_CONTEXT_H
#define ASM_CONTEXT_H

#include <uapi/types.h>

/* What exceptions_asm.S saves of the code it interrupts, or of a task that gives the
 * CPU up inside the kernel (then only x19-x30, sp, elr and spsr are filled in). Its
 * offsets are in asm/offsets.h; the size is a multiple of 16, as sp has to be. The
 * FP/SIMD registers are not in it: they are the task's (arch/aarch64/fpsimd.c). */
typedef struct {
	uint64_t regs[31];
	uint64_t sp;
	uint64_t elr;
	uint64_t spsr;
	uint64_t link[2];   /* a frame record, {x29, elr} of what was interrupted; zero from user mode */
} arch_context_t;

#define ARCH_SPSR_KERNEL_TASK  0x00000005UL  /* EL1h, DAIF=0 */
#define ARCH_SPSR_USER_TASK    0x00000000UL  /* EL0t, I=0 F=0 (all unmasked) */

/* PSTATE from user memory (a signal frame, a tracer's registers) on its way to
 * SPSR_EL1: EL0 owns the condition flags, TCO, DIT, SSBS and BTYPE. The mode
 * and the interrupt masks are the kernel's; a value that sets one is refused
 * where the interface can say so, and never reaches the CPU. */
#define PSTATE_USER_BITS       0xF3001C00UL
#define PSTATE_BTYPE_TCO       0x02000C00UL  /* cleared where a new function starts */
#define PSTATE_I               (1UL << 7)    /* IRQs masked */
#define PSTATE_SS              (1UL << 21)   /* software step: run one instruction, then trap */
#define pstate_user_ok(v)      (((v) & 0x3DFUL) == 0)   /* M[4:0] EL0t, DAIF clear */

/* syscall register convention (aarch64 ABI) */
#define CTX_SYSCALL_N(ctx)      ((ctx)->regs[8])
#define CTX_SYSCALL_ARG0(ctx)   ((ctx)->regs[0])
#define CTX_SYSCALL_ARG1(ctx)   ((ctx)->regs[1])
#define CTX_SYSCALL_ARG2(ctx)   ((ctx)->regs[2])
#define CTX_SYSCALL_ARG3(ctx)   ((ctx)->regs[3])
#define CTX_SYSCALL_ARG4(ctx)   ((ctx)->regs[4])
#define CTX_SYSCALL_ARG5(ctx)   ((ctx)->regs[5])
#define CTX_SYSCALL_RET(ctx, v) ((ctx)->regs[0] = (uint64_t)(long)(v))
#define CTX_SYSCALL_RESULT(ctx) ((long)(ctx)->regs[0])   /* what a call its tracer skips returns */
#define CTX_SYSCALL_IP(ctx)     ((ctx)->elr)   /* just past the svc instruction */
/* the return register as the call was made (Linux syscall_rollback): x0 held arg0 */
#define CTX_SYSCALL_ROLLBACK(nr, arg0)  (arg0)
/* x0 keeps the first argument until the call returns */
#define CTX_SYSCALL_ENTERED(ctx)  ((void)(ctx))
#define ARCH_SYSCALL_INSN_LEN  4               /* svc #0 */

/* where a saved context was: program counter, stack, frame pointer, and
 * whether it was running in user mode (EL0t) */
#define CTX_PC(ctx)         ((ctx)->elr)
#define CTX_SP(ctx)         ((ctx)->sp)
#define CTX_FP(ctx)         ((ctx)->regs[29])
#define CTX_FROM_USER(ctx)  (((ctx)->spsr & 0xF) == 0)

/* aarch64 syscall numbers */
/* Linux syscall numbers (sorted by number; the dispatch in syscall.c
 * references these names). */
#define SYS_ARCH_SETXATTR          5
#define SYS_ARCH_LSETXATTR         6
#define SYS_ARCH_GETXATTR          8
#define SYS_ARCH_LGETXATTR         9
#define SYS_ARCH_FGETXATTR         10
#define SYS_ARCH_LISTXATTR         11
#define SYS_ARCH_LLISTXATTR        12
#define SYS_ARCH_REMOVEXATTR       14
#define SYS_ARCH_GETCWD            17
#define SYS_ARCH_EVENTFD2          19
#define SYS_ARCH_EPOLL_CREATE1     20
#define SYS_ARCH_EPOLL_CTL         21
#define SYS_ARCH_EPOLL_PWAIT       22
#define SYS_ARCH_DUP               23
#define SYS_ARCH_DUP3              24
#define SYS_ARCH_FCNTL             25
#define SYS_ARCH_INOTIFY_INIT1     26
#define SYS_ARCH_INOTIFY_ADD_WATCH 27
#define SYS_ARCH_INOTIFY_RM_WATCH  28
#define SYS_ARCH_IOCTL             29
#define SYS_ARCH_FLOCK             32
#define SYS_ARCH_MKNODAT           33
#define SYS_ARCH_MKDIRAT           34
#define SYS_ARCH_UNLINKAT          35
#define SYS_ARCH_SYMLINKAT         36
#define SYS_ARCH_LINKAT            37
#define SYS_ARCH_RENAMEAT          38
#define SYS_ARCH_UMOUNT2           39
#define SYS_ARCH_MOUNT             40
#define SYS_ARCH_STATFS            43
#define SYS_ARCH_FSTATFS           44
#define SYS_ARCH_TRUNCATE          45
#define SYS_ARCH_FTRUNCATE         46
#define SYS_ARCH_FALLOCATE         47
#define SYS_ARCH_FACCESSAT         48
#define SYS_ARCH_CHROOT            51
#define SYS_ARCH_PIVOT_ROOT        41
#define SYS_ARCH_CHDIR             49
#define SYS_ARCH_FCHDIR            50
#define SYS_ARCH_FCHMOD            52
#define SYS_ARCH_FCHMODAT          53
#define SYS_ARCH_FCHOWNAT          54
#define SYS_ARCH_FCHOWN            55
#define SYS_ARCH_OPENAT            56
#define SYS_ARCH_CLOSE             57
#define SYS_ARCH_VHANGUP           58
#define SYS_ARCH_PIPE2             59
#define SYS_ARCH_GETDENTS64        61
#define SYS_ARCH_LSEEK             62
#define SYS_ARCH_READ              63
#define SYS_ARCH_WRITE             64
#define SYS_ARCH_READV             65
#define SYS_ARCH_WRITEV            66
#define SYS_ARCH_PREAD64           67
#define SYS_ARCH_PWRITE64          68
#define SYS_ARCH_SENDFILE          71
#define SYS_ARCH_PSELECT6          72
#define SYS_ARCH_PPOLL             73
#define SYS_ARCH_SIGNALFD4         74
#define SYS_ARCH_SPLICE            76
#define SYS_ARCH_TEE               77
#define SYS_ARCH_VMSPLICE          75
#define SYS_ARCH_READLINKAT        78
#define SYS_ARCH_NEWFSTATAT        79
#define SYS_ARCH_FSTAT             80
#define SYS_ARCH_SYNC              81
#define SYS_ARCH_FSYNC             82
#define SYS_ARCH_FDATASYNC         83
#define SYS_ARCH_SYNC_FILE_RANGE   84
#define SYS_ARCH_RT_SIGTIMEDWAIT   137
#define SYS_ARCH_PREADV 69
#define SYS_ARCH_PWRITEV 70
#define SYS_ARCH_PREADV2 286
#define SYS_ARCH_PWRITEV2 287
#define SYS_ARCH_MINCORE 232
#define SYS_ARCH_READAHEAD 213
#define SYS_ARCH_SYNCFS 267
#define SYS_ARCH_FSETXATTR 7
#define SYS_ARCH_FLISTXATTR 13
#define SYS_ARCH_LREMOVEXATTR 15
#define SYS_ARCH_FREMOVEXATTR 16
#define SYS_ARCH_SCHED_RR_GET_INTERVAL 127
#define SYS_ARCH_SETDOMAINNAME 162
#define SYS_ARCH_IOPRIO_SET 30
#define SYS_ARCH_IOPRIO_GET 31
#define SYS_ARCH_PKEY_ALLOC 289
#define SYS_ARCH_PKEY_FREE 290
#define SYS_ARCH_PKEY_MPROTECT 288
#define SYS_ARCH_OPENAT2 437
#define SYS_ARCH_FCHMODAT2 452
#define SYS_ARCH_RESTART_SYSCALL 128
#define SYS_ARCH_TIMER_CREATE      107
#define SYS_ARCH_TIMER_GETTIME     108
#define SYS_ARCH_TIMER_GETOVERRUN  109
#define SYS_ARCH_TIMER_SETTIME     110
#define SYS_ARCH_TIMER_DELETE      111
#define SYS_ARCH_TIMERFD_CREATE    85
#define SYS_ARCH_TIMERFD_SETTIME   86
#define SYS_ARCH_TIMERFD_GETTIME   87
#define SYS_ARCH_UTIMENSAT         88
#define SYS_ARCH_CAPGET            90
#define SYS_ARCH_CAPSET            91
#define SYS_ARCH_EXIT              93
#define SYS_ARCH_EXIT_GROUP        94
#define SYS_ARCH_WAITID            95
#define SYS_ARCH_SET_TID_ADDR      96
#define SYS_ARCH_UNSHARE           97
#define SYS_ARCH_FUTEX             98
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
#define SYS_ARCH_INIT_MODULE           105
#define SYS_ARCH_DELETE_MODULE         106
#define SYS_ARCH_FINIT_MODULE          273
#define SYS_ARCH_MAP_SHADOW_STACK      453
#define SYS_ARCH_MSEAL                 462
#define SYS_ARCH_LANDLOCK_CREATE_RULESET 444
#define SYS_ARCH_LANDLOCK_ADD_RULE       445
#define SYS_ARCH_LANDLOCK_RESTRICT_SELF  446
#define SYS_ARCH_ADD_KEY         217
#define SYS_ARCH_REQUEST_KEY     218
#define SYS_ARCH_KEYCTL          219
#define SYS_ARCH_SET_ROBUST_LIST   99
#define SYS_ARCH_GET_ROBUST_LIST   100
#define SYS_ARCH_NANOSLEEP         101
#define SYS_ARCH_GETITIMER         102
#define SYS_ARCH_SETITIMER         103
#define SYS_ARCH_CLOCK_SETTIME     112
#define SYS_ARCH_CLOCK_GETTIME     113
#define SYS_ARCH_CLOCK_GETRES      114
#define SYS_ARCH_CLOCK_NANOSLEEP   115
#define SYS_ARCH_ADJTIMEX          171
#define SYS_ARCH_CLOCK_ADJTIME     266
#define SYS_ARCH_SYSLOG            116
#define SYS_ARCH_PTRACE            117
#define SYS_ARCH_SCHED_SETAFFINITY 122
#define SYS_ARCH_SCHED_SETPARAM        118
#define SYS_ARCH_SCHED_SETSCHEDULER    119
#define SYS_ARCH_SCHED_GETSCHEDULER    120
#define SYS_ARCH_KCMP                  272
#define SYS_ARCH_SCHED_SETATTR         274
#define SYS_ARCH_SCHED_GETATTR         275
#define SYS_ARCH_PROCESS_MRELEASE      448
#define SYS_ARCH_SCHED_GETPARAM        121
#define SYS_ARCH_SCHED_GET_PRIORITY_MAX 125
#define SYS_ARCH_SCHED_GET_PRIORITY_MIN 126
#define SYS_ARCH_SCHED_GETAFFINITY 123
#define SYS_ARCH_SCHED_YIELD       124
#define SYS_ARCH_KILL              129
#define SYS_ARCH_TKILL             130
#define SYS_ARCH_TGKILL            131
#define SYS_ARCH_SIGALTSTACK       132
#define SYS_ARCH_RT_SIGSUSPEND     133
#define SYS_ARCH_RT_SIGACTION      134
#define SYS_ARCH_RT_SIGPROCMASK    135
#define SYS_ARCH_RT_SIGPENDING     136
#define SYS_ARCH_RT_SIGQUEUEINFO   138
#define SYS_ARCH_RT_TGSIGQUEUEINFO 240
#define SYS_ARCH_RT_SIGRETURN      139
#define SYS_ARCH_SETPRIORITY       140
#define SYS_ARCH_GETPRIORITY       141
#define SYS_ARCH_REBOOT            142
#define SYS_ARCH_KEXEC_LOAD               104
#define SYS_ARCH_KEXEC_FILE_LOAD          294
#define SYS_ARCH_SETREGID          143
#define SYS_ARCH_SETGID            144
#define SYS_ARCH_SETREUID          145
#define SYS_ARCH_SETUID            146
#define SYS_ARCH_SETRESUID         147
#define SYS_ARCH_GETRESUID         148
#define SYS_ARCH_SETRESGID         149
#define SYS_ARCH_GETRESGID         150
#define SYS_ARCH_SETFSUID          151
#define SYS_ARCH_SETFSGID          152
#define SYS_ARCH_PERSONALITY       92
#define SYS_ARCH_GETCPU            168
#define SYS_ARCH_TIMES             153
#define SYS_ARCH_SETPGID           154
#define SYS_ARCH_GETPGID           155
#define SYS_ARCH_GETSID            156
#define SYS_ARCH_SETSID            157
#define SYS_ARCH_GETGROUPS         158
#define SYS_ARCH_SETGROUPS         159
#define SYS_ARCH_UNAME             160
#define SYS_ARCH_SETHOSTNAME       161
#define SYS_ARCH_GETRLIMIT         163
#define SYS_ARCH_SETRLIMIT         164
#define SYS_ARCH_GETRUSAGE         165
#define SYS_ARCH_UMASK             166
#define SYS_ARCH_PRCTL             167
#define SYS_ARCH_GETTIMEOFDAY      169
#define SYS_ARCH_SETTIMEOFDAY      170
#define SYS_ARCH_GETPID            172
#define SYS_ARCH_GETPPID           173
#define SYS_ARCH_GETUID            174
#define SYS_ARCH_GETEUID           175
#define SYS_ARCH_GETGID            176
#define SYS_ARCH_GETEGID           177
#define SYS_ARCH_GETTID            178
#define SYS_ARCH_SYSINFO           179
#define SYS_ARCH_MQ_OPEN           180
#define SYS_ARCH_MQ_UNLINK         181
#define SYS_ARCH_MQ_TIMEDSEND      182
#define SYS_ARCH_MQ_TIMEDRECEIVE   183
#define SYS_ARCH_ASESS             2048   /* Ranix agent sessions, same number on every arch */
#define SYS_ARCH_MQ_NOTIFY         184
#define SYS_ARCH_MQ_GETSETATTR     185
#define SYS_ARCH_MSGGET            186
#define SYS_ARCH_MSGCTL            187
#define SYS_ARCH_MSGRCV            188
#define SYS_ARCH_MSGSND            189
#define SYS_ARCH_SEMGET            190
#define SYS_ARCH_SEMCTL            191
#define SYS_ARCH_SEMOP             193
#define SYS_ARCH_SEMTIMEDOP        192
#define SYS_ARCH_SHMGET            194
#define SYS_ARCH_SHMCTL            195
#define SYS_ARCH_SHMAT             196
#define SYS_ARCH_SHMDT             197
#define SYS_ARCH_SOCKET            198
#define SYS_ARCH_SOCKETPAIR        199
#define SYS_ARCH_BIND              200
#define SYS_ARCH_LISTEN            201
#define SYS_ARCH_ACCEPT            202
#define SYS_ARCH_CONNECT           203
#define SYS_ARCH_GETSOCKNAME       204
#define SYS_ARCH_GETPEERNAME       205
#define SYS_ARCH_SENDTO            206
#define SYS_ARCH_RECVFROM          207
#define SYS_ARCH_SETSOCKOPT        208
#define SYS_ARCH_GETSOCKOPT        209
#define SYS_ARCH_SHUTDOWN          210
#define SYS_ARCH_SENDMSG           211
#define SYS_ARCH_RECVMSG           212
#define SYS_ARCH_SENDMMSG          269
#define SYS_ARCH_RECVMMSG          243
#define SYS_ARCH_BRK               214
#define SYS_ARCH_MUNMAP            215
#define SYS_ARCH_MREMAP            216
#define SYS_ARCH_REMAP_FILE_PAGES 234
#define SYS_ARCH_CLONE             220
#define SYS_ARCH_EXECVE            221
#define SYS_ARCH_MMAP              222
#define SYS_ARCH_MPROTECT          226
#define SYS_ARCH_MSYNC             227
#define SYS_ARCH_MLOCK             228
#define SYS_ARCH_MUNLOCK           229
#define SYS_ARCH_MLOCKALL          230
#define SYS_ARCH_MUNLOCKALL        231
#define SYS_ARCH_SWAPON            224
#define SYS_ARCH_QUOTACTL          60
#define SYS_ARCH_QUOTACTL_FD       443
#define SYS_ARCH_ACCT              89
#define SYS_ARCH_SWAPOFF           225
#define SYS_ARCH_FADVISE64         223
#define SYS_ARCH_MADVISE           233
#define SYS_ARCH_ACCEPT4           242
#define SYS_ARCH_PROCESS_VM_READV  270
#define SYS_ARCH_PROCESS_VM_WRITEV 271
#define SYS_ARCH_WAIT4             260
#define SYS_ARCH_PRLIMIT64         261
#define SYS_ARCH_SETNS             268
#define SYS_ARCH_RENAMEAT2         276
#define SYS_ARCH_GETRANDOM         278
#define SYS_ARCH_MEMFD_CREATE      279
#define SYS_ARCH_MEMBARRIER        283
#define SYS_ARCH_MBIND              235
#define SYS_ARCH_GET_MEMPOLICY      236
#define SYS_ARCH_MOVE_PAGES         239
#define SYS_ARCH_MIGRATE_PAGES      238
#define SYS_ARCH_PROCESS_MADVISE    440
#define SYS_ARCH_MEMFD_SECRET       447
#define SYS_ARCH_SET_MEMPOLICY      237
#define SYS_ARCH_MLOCK2            284
#define SYS_ARCH_COPY_FILE_RANGE   285
#define SYS_ARCH_STATX             291
#define SYS_ARCH_NAME_TO_HANDLE_AT 264
#define SYS_ARCH_OPEN_BY_HANDLE_AT 265
#define SYS_ARCH_RSEQ              293
#define SYS_ARCH_FACCESSAT2        439
#define SYS_ARCH_EPOLL_PWAIT2      441
#define SYS_ARCH_EXECVEAT          281
#define SYS_ARCH_SECCOMP           277
#define SYS_ARCH_PIDFD_SEND_SIGNAL 424
#define SYS_ARCH_PIDFD_OPEN        434
#define SYS_ARCH_PIDFD_GETFD       438
#define SYS_ARCH_CLONE3            435
#define SYS_ARCH_CLOSE_RANGE       436
#define SYS_ARCH_IO_URING_SETUP    425
#define SYS_ARCH_IO_URING_ENTER    426
#define SYS_ARCH_IO_URING_REGISTER 427

/* The generic ABI has none of the legacy calls (kernel/asess.c's allow table);
 * -1 is a number no call has */
#define ARCH_ASESS_LEGACY(A, gate)
#define ARCH_SYS_MKNOD_OR_NONE  (-1)

/* clone(2) argument order (generic: clone(flags, stack, ptid, tls, ctid)) */
#define ARCH_CLONE_ARG_TLS   3
#define ARCH_CLONE_ARG_CTID  4

/* the highest syscall number this ABI has (tables indexed by number) */
#define ARCH_SYSCALL_NR_MAX  SYS_ARCH_ASESS

/* the FP/SIMD registers and the CPU that has them (task_fpsimd_t, asm/fpsimd.h) */
#define ARCH_FPU_BYTES 544

#endif
