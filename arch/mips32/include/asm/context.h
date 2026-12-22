/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_CONTEXT_H
#define ASM_CONTEXT_H

#include <uapi/types.h>

/* A saved MIPS32 context (exceptions.S keeps these offsets): the 32 general
 * registers, hi/lo, and the CP0 state of the exception. o32 passes syscall
 * arguments 5 and 6 on the user stack; the entry copies them into uarg[]. */
typedef struct {
	uint32_t regs[32];      /*   0: /bin/bash..1 */
	uint32_t hi, lo;        /* 128 */
	uint32_t epc;           /* 136 */
	uint32_t status;        /* 140 */
	uint32_t cause;         /* 144 */
	uint32_t badvaddr;      /* 148 */
	uint32_t uarg[2];       /* 152: syscall args 5, 6 from the user stack */
	uint32_t orig_a3;       /* 160: a3 as the call found it (restart) */
	uint32_t _pad;          /* 164 */
} arch_context_t;

#define ARCH_SPSR_KERNEL_TASK  0x00000001UL   /* Status: IE, kernel mode */
#define ARCH_SPSR_USER_TASK    0x00000011UL   /* Status: IE, KSU=user */

/* syscall register convention (o32): v0 the number, a0..a3 then the stack;
 * the result in v0 with a3 = 0, or the errno in v0 with a3 = 1 */
#define CTX_SYSCALL_N(ctx)      ((ctx)->regs[2])
#define CTX_SYSCALL_ARG0(ctx)   ((ctx)->regs[4])
#define CTX_SYSCALL_ARG1(ctx)   ((ctx)->regs[5])
#define CTX_SYSCALL_ARG2(ctx)   ((ctx)->regs[6])
#define CTX_SYSCALL_ARG3(ctx)   ((ctx)->regs[7])
#define CTX_SYSCALL_ARG4(ctx)   ((ctx)->uarg[0])
#define CTX_SYSCALL_ARG5(ctx)   ((ctx)->uarg[1])
/* the result in v0 with a3 = 0, or the errno (MIPS-numbered, errno.c) in v0
 * with a3 = 1 */
void mips_syscall_ret(arch_context_t *ctx, long v);
#define CTX_SYSCALL_RET(ctx, v) mips_syscall_ret((ctx), (long)(v))
#define CTX_SYSCALL_RESULT(ctx) ((long)(ctx)->regs[2])   /* what a call its tracer skips returns */
#define CTX_SYSCALL_IP(ctx)     ((ctx)->epc)   /* just past the syscall instruction */
/* the return register as the call was made: v0 held the number */
#define CTX_SYSCALL_ROLLBACK(nr, arg0)  (nr)
/* v0 keeps the number until the call returns */
#define CTX_SYSCALL_ENTERED(ctx)  ((void)(ctx))
#define ARCH_SYSCALL_INSN_LEN  4               /* syscall */

#define CTX_PC(ctx)         ((ctx)->epc)
#define CTX_SP(ctx)         ((ctx)->regs[29])
#define CTX_FP(ctx)         ((ctx)->regs[30])
#define CTX_FROM_USER(ctx)  (((ctx)->status & 0x18) == 0x10)   /* KSU = user */

/* o32 syscall numbers (Linux arch/mips/kernel/syscalls/syscall_o32.tbl) */
#define SYS_ARCH_ASESS                      2048
#define SYS_ARCH_EXIT                       4001
#define SYS_ARCH_FORK                       4002
#define SYS_ARCH_READ                       4003
#define SYS_ARCH_WRITE                      4004
#define SYS_ARCH_OPEN                       4005
#define SYS_ARCH_CLOSE                      4006
#define SYS_ARCH_CREAT                      4008
#define SYS_ARCH_LINK                       4009
#define SYS_ARCH_UNLINK                     4010
#define SYS_ARCH_EXECVE                     4011
#define SYS_ARCH_CHDIR                      4012
#define SYS_ARCH_TIME_SYSCALL               4013
#define SYS_ARCH_MKNOD                      4014
#define SYS_ARCH_CHMOD                      4015
#define SYS_ARCH_LCHOWN                     4016
#define SYS_ARCH_LSEEK                      4019
#define SYS_ARCH_GETPID                     4020
#define SYS_ARCH_MOUNT                      4021
#define SYS_ARCH_SETUID                     4023
#define SYS_ARCH_GETUID                     4024
#define SYS_ARCH_PTRACE                     4026
#define SYS_ARCH_ALARM                      4027
#define SYS_ARCH_PAUSE                      4029
#define SYS_ARCH_UTIME                      4030
#define SYS_ARCH_ACCESS                     4033
#define SYS_ARCH_SYNC                       4036
#define SYS_ARCH_KILL                       4037
#define SYS_ARCH_RENAME                     4038
#define SYS_ARCH_MKDIR                      4039
#define SYS_ARCH_RMDIR                      4040
#define SYS_ARCH_DUP                        4041
#define SYS_ARCH_PIPE                       4042
#define SYS_ARCH_TIMES                      4043
#define SYS_ARCH_BRK                        4045
#define SYS_ARCH_SETGID                     4046
#define SYS_ARCH_GETGID                     4047
#define SYS_ARCH_GETEUID                    4049
#define SYS_ARCH_GETEGID                    4050
#define SYS_ARCH_UMOUNT2                    4052
#define SYS_ARCH_IOCTL                      4054
#define SYS_ARCH_SETPGID                    4057
#define SYS_ARCH_UMASK                      4060
#define SYS_ARCH_CHROOT                     4061
#define SYS_ARCH_DUP2                       4063
#define SYS_ARCH_GETPPID                    4064
#define SYS_ARCH_GETPGRP                    4065
#define SYS_ARCH_SETSID                     4066
#define SYS_ARCH_SETREUID                   4070
#define SYS_ARCH_SETREGID                   4071
#define SYS_ARCH_SETHOSTNAME                4074
#define SYS_ARCH_SETRLIMIT                  4075
#define SYS_ARCH_GETRLIMIT                  4076
#define SYS_ARCH_GETRUSAGE                  4907   /* o32 has only the time32 form: asm/syscall_legacy.h */
#define SYS_ARCH_GETTIMEOFDAY               4902   /* o32 has only the time32 form: asm/syscall_legacy.h */
#define SYS_ARCH_SETTIMEOFDAY               4903   /* o32 has only the time32 form: asm/syscall_legacy.h */
#define SYS_ARCH_GETGROUPS                  4080
#define SYS_ARCH_SETGROUPS                  4081
#define SYS_ARCH_SYMLINK                    4083
#define SYS_ARCH_READLINK                   4085
#define SYS_ARCH_SWAPON                     4087
#define SYS_ARCH_QUOTACTL                   4131
#define SYS_ARCH_QUOTACTL_FD                4443
#define SYS_ARCH_ACCT                       4051
#define SYS_ARCH_REBOOT                     4088
#define SYS_ARCH_KEXEC_LOAD               4311
#define SYS_ARCH_MUNMAP                     4091
#define SYS_ARCH_FCHMOD                     4094
#define SYS_ARCH_FCHOWN                     4095
#define SYS_ARCH_GETPRIORITY                4096
#define SYS_ARCH_SETPRIORITY                4097
#define SYS_ARCH_SYSLOG                     4103
#define SYS_ARCH_SETITIMER                  4906   /* o32 has only the time32 form: asm/syscall_legacy.h */
#define SYS_ARCH_GETITIMER                  4905   /* o32 has only the time32 form: asm/syscall_legacy.h */
#define SYS_ARCH_WAIT4                      4908   /* o32 has only the time32 form: asm/syscall_legacy.h */
#define SYS_ARCH_SWAPOFF                    4115
#define SYS_ARCH_SYSINFO                    4116
#define SYS_ARCH_FSYNC                      4118
#define SYS_ARCH_CLONE                      4120
#define SYS_ARCH_SETDOMAINNAME              4121
#define SYS_ARCH_UNAME                      4122
#define SYS_ARCH_ADJTIMEX                   4124   /* struct timex in 32-bit longs */
#define SYS_ARCH_CLOCK_ADJTIME              4341   /* the same, with a clock */
#define SYS_ARCH_CLOCK_ADJTIME64            4405   /* clock_adjtime64: 64-bit fields (__kernel_timex) */
#define SYS_ARCH_MPROTECT                   4125
#define SYS_ARCH_GETPGID                    4132
#define SYS_ARCH_FCHDIR                     4133
#define SYS_ARCH_PERSONALITY                4136
#define SYS_ARCH_SETFSUID                   4138
#define SYS_ARCH_SETFSGID                   4139
#define SYS_ARCH_SELECT                     4904   /* unnumbered: o32 has only the time32 _newselect (O32_NEWSELECT) */
#define SYS_ARCH_FLOCK                      4143
#define SYS_ARCH_MSYNC                      4144
#define SYS_ARCH_READV                      4145
#define SYS_ARCH_WRITEV                     4146
#define SYS_ARCH_GETSID                     4151
#define SYS_ARCH_FDATASYNC                  4152
#define SYS_ARCH_MLOCK                      4154
#define SYS_ARCH_MUNLOCK                    4155
#define SYS_ARCH_MLOCKALL                   4156
#define SYS_ARCH_MUNLOCKALL                 4157
#define SYS_ARCH_SCHED_SETPARAM             4158
#define SYS_ARCH_SCHED_GETPARAM             4159
#define SYS_ARCH_SCHED_SETSCHEDULER         4160
#define SYS_ARCH_SCHED_GETSCHEDULER         4161
#define SYS_ARCH_SCHED_YIELD                4162
#define SYS_ARCH_SCHED_GET_PRIORITY_MAX     4163
#define SYS_ARCH_SCHED_GET_PRIORITY_MIN     4164
#define SYS_ARCH_SCHED_RR_GET_INTERVAL      4423   /* sched_rr_get_interval_time64: 64-bit time, as the kernel's structs */
#define SYS_ARCH_NANOSLEEP                  4901   /* o32 has only the time32 form: asm/syscall_legacy.h */
#define SYS_ARCH_MREMAP                     4167
#define SYS_ARCH_REMAP_FILE_PAGES         4251
#define SYS_ARCH_ACCEPT                     4168
#define SYS_ARCH_BIND                       4169
#define SYS_ARCH_CONNECT                    4170
#define SYS_ARCH_GETPEERNAME                4171
#define SYS_ARCH_GETSOCKNAME                4172
#define SYS_ARCH_GETSOCKOPT                 4173
#define SYS_ARCH_LISTEN                     4174
#define SYS_ARCH_RECVFROM                   4176
#define SYS_ARCH_RECVMSG                    4177
#define SYS_ARCH_SENDMSG                    4179
#define SYS_ARCH_SENDTO                     4180
#define SYS_ARCH_SETSOCKOPT                 4181
#define SYS_ARCH_SHUTDOWN                   4182
#define SYS_ARCH_SOCKET                     4183
#define SYS_ARCH_SOCKETPAIR                 4184
#define SYS_ARCH_SETRESUID                  4185
#define SYS_ARCH_GETRESUID                  4186
#define SYS_ARCH_POLL                       4188
#define SYS_ARCH_SETRESGID                  4190
#define SYS_ARCH_GETRESGID                  4191
#define SYS_ARCH_PRCTL                      4192
#define SYS_ARCH_RT_SIGRETURN               4193
#define SYS_ARCH_RT_SIGACTION               4194
#define SYS_ARCH_RT_SIGPROCMASK             4195
#define SYS_ARCH_RT_SIGPENDING              4196
#define SYS_ARCH_RT_SIGTIMEDWAIT            4421   /* rt_sigtimedwait_time64: 64-bit time, as the kernel's structs */
#define SYS_ARCH_RT_SIGQUEUEINFO            4198
#define SYS_ARCH_RT_SIGSUSPEND              4199
#define SYS_ARCH_PREAD64                    4909   /* o32 splits the 64-bit offset: asm/syscall_legacy.h */
#define SYS_ARCH_PWRITE64                   4910   /* o32 splits the 64-bit offset: asm/syscall_legacy.h */
#define SYS_ARCH_CHOWN                      4202
#define SYS_ARCH_GETCWD                     4203
#define SYS_ARCH_CAPGET                     4204
#define SYS_ARCH_CAPSET                     4205
#define SYS_ARCH_SIGALTSTACK                4206
#define SYS_ARCH_MMAP                       4090   /* old mmap: offset in bytes */
#define SYS_ARCH_MMAP2                      4210   /* mmap2: offset in 4096-byte units (musl's) */
#define SYS_ARCH_TRUNCATE                   4911   /* unnumbered: o32 has truncate (4092) and truncate64 (4211) instead, asm/syscall_legacy.h */
#define SYS_ARCH_FTRUNCATE                  4912   /* unnumbered: o32 has ftruncate (4093) and ftruncate64 (4212) instead */
#define SYS_ARCH_STAT                       4213
#define SYS_ARCH_LSTAT                      4214
#define SYS_ARCH_FSTAT                      4215
#define SYS_ARCH_PIVOT_ROOT                 4216
#define SYS_ARCH_MINCORE                    4217
#define SYS_ARCH_MADVISE                    4218
#define SYS_ARCH_GETDENTS64                 4219
#define SYS_ARCH_FCNTL                      4220
#define SYS_ARCH_GETTID                     4222
#define SYS_ARCH_READAHEAD                  4913   /* o32 splits the 64-bit offset: asm/syscall_legacy.h */
#define SYS_ARCH_SETXATTR                   4224
#define SYS_ARCH_LSETXATTR                  4225
#define SYS_ARCH_FSETXATTR                  4226
#define SYS_ARCH_GETXATTR                   4227
#define SYS_ARCH_LGETXATTR                  4228
#define SYS_ARCH_FGETXATTR                  4229
#define SYS_ARCH_LISTXATTR                  4230
#define SYS_ARCH_LLISTXATTR                 4231
#define SYS_ARCH_FLISTXATTR                 4232
#define SYS_ARCH_REMOVEXATTR                4233
#define SYS_ARCH_LREMOVEXATTR               4234
#define SYS_ARCH_FREMOVEXATTR               4235
#define SYS_ARCH_TKILL                      4236
#define SYS_ARCH_SENDFILE                   4237
#define SYS_ARCH_FUTEX                      4422   /* futex_time64: 64-bit time, as the kernel's structs */
#define SYS_ARCH_FUTEX_WAITV                4449
#define SYS_ARCH_FUTEX_WAKE            4454
#define SYS_ARCH_FUTEX_WAIT2           4455
#define SYS_ARCH_FUTEX_REQUEUE         4456
#define SYS_ARCH_CACHESTAT             4451
#define SYS_ARCH_STATMOUNT             4457
#define SYS_ARCH_LISTMOUNT             4458
#define SYS_ARCH_SETXATTRAT            4463
#define SYS_ARCH_GETXATTRAT            4464
#define SYS_ARCH_LISTXATTRAT           4465
#define SYS_ARCH_REMOVEXATTRAT         4466
#define SYS_ARCH_LSM_GET_SELF_ATTR     4459
#define SYS_ARCH_LSM_SET_SELF_ATTR     4460
#define SYS_ARCH_LSM_LIST_MODULES      4461
#define SYS_ARCH_SET_MEMPOLICY_HOME_NODE 4450
#define SYS_ARCH_INIT_MODULE           4128
#define SYS_ARCH_DELETE_MODULE         4129
#define SYS_ARCH_FINIT_MODULE          4348
#define SYS_ARCH_LANDLOCK_CREATE_RULESET 4444
#define SYS_ARCH_LANDLOCK_ADD_RULE       4445
#define SYS_ARCH_LANDLOCK_RESTRICT_SELF  4446
#define SYS_ARCH_ADD_KEY         4280
#define SYS_ARCH_REQUEST_KEY     4281
#define SYS_ARCH_KEYCTL          4282
#define SYS_ARCH_SCHED_SETAFFINITY          4239
#define SYS_ARCH_SCHED_GETAFFINITY          4240
#define SYS_ARCH_EXIT_GROUP                 4246
#define SYS_ARCH_EPOLL_CREATE               4248
#define SYS_ARCH_EPOLL_CTL                  4249
#define SYS_ARCH_EPOLL_WAIT                 4250
#define SYS_ARCH_SET_TID_ADDR               4252
#define SYS_ARCH_RESTART_SYSCALL            4253
#define SYS_ARCH_FADVISE64                  4254
#define SYS_ARCH_STATFS                     4099   /* MIPS's struct statfs, longs */
#define SYS_ARCH_FSTATFS                    4100
#define SYS_ARCH_STATFS64                   4255   /* (path, size, struct statfs64 *) */
#define SYS_ARCH_FSTATFS64                  4256
#define SYS_ARCH_USTAT                      4062
#define SYS_ARCH_VHANGUP                    4111
#define SYS_ARCH_SYSFS                      4135
#define SYS_ARCH_TIMER_CREATE               4257
#define SYS_ARCH_TIMER_SETTIME              4409   /* timer_settime64: 64-bit time, as the kernel's structs */
#define SYS_ARCH_TIMER_GETTIME              4408   /* timer_gettime64: 64-bit time, as the kernel's structs */
#define SYS_ARCH_TIMER_GETOVERRUN           4260
#define SYS_ARCH_TIMER_DELETE               4261
#define SYS_ARCH_CLOCK_SETTIME              4404   /* clock_settime64: 64-bit time, as the kernel's structs */
#define SYS_ARCH_CLOCK_GETTIME              4403   /* clock_gettime64: 64-bit time, as the kernel's structs */
#define SYS_ARCH_CLOCK_GETRES               4406   /* clock_getres_time64: 64-bit time, as the kernel's structs */
#define SYS_ARCH_CLOCK_NANOSLEEP            4407   /* clock_nanosleep_time64: 64-bit time, as the kernel's structs */
#define SYS_ARCH_TGKILL                     4266
#define SYS_ARCH_UTIMES                     4267
#define SYS_ARCH_MBIND                      4268
#define SYS_ARCH_GET_MEMPOLICY              4269
#define SYS_ARCH_MOVE_PAGES                 4308
#define SYS_ARCH_MIGRATE_PAGES              4287
#define SYS_ARCH_PROCESS_MADVISE            4440
#define SYS_ARCH_SET_MEMPOLICY              4270
#define SYS_ARCH_MQ_OPEN                    4271
#define SYS_ARCH_MQ_UNLINK                  4272
#define SYS_ARCH_MQ_TIMEDSEND               4418   /* mq_timedsend_time64: 64-bit time, as the kernel's structs */
#define SYS_ARCH_MQ_TIMEDRECEIVE            4419   /* mq_timedreceive_time64: 64-bit time, as the kernel's structs */
#define SYS_ARCH_MQ_NOTIFY                  4275
#define SYS_ARCH_MQ_GETSETATTR              4276
#define SYS_ARCH_WAITID                     4278
#define SYS_ARCH_INOTIFY_INIT               4284
#define SYS_ARCH_INOTIFY_ADD_WATCH          4285
#define SYS_ARCH_INOTIFY_RM_WATCH           4286
#define SYS_ARCH_OPENAT                     4288
#define SYS_ARCH_MKDIRAT                    4289
#define SYS_ARCH_MKNODAT                    4290
#define SYS_ARCH_FCHOWNAT                   4291
#define SYS_ARCH_FUTIMESAT                  4292
#define SYS_ARCH_NEWFSTATAT                 4293
#define SYS_ARCH_UNLINKAT                   4294
#define SYS_ARCH_RENAMEAT                   4295
#define SYS_ARCH_LINKAT                     4296
#define SYS_ARCH_SYMLINKAT                  4297
#define SYS_ARCH_READLINKAT                 4298
#define SYS_ARCH_FCHMODAT                   4299
#define SYS_ARCH_FACCESSAT                  4300
#define SYS_ARCH_PSELECT6                   4413   /* pselect6_time64: 64-bit time, as the kernel's structs */
#define SYS_ARCH_PPOLL                      4414   /* ppoll_time64: 64-bit time, as the kernel's structs */
#define SYS_ARCH_UNSHARE                    4303
#define SYS_ARCH_SPLICE                     4304
#define SYS_ARCH_TEE                        4306
#define SYS_ARCH_VMSPLICE                   4307
#define SYS_ARCH_SYNC_FILE_RANGE            4917   /* o32 splits both 64-bit arguments and puts flags 7th: asm/syscall_legacy.h */
#define SYS_ARCH_SET_ROBUST_LIST            4309
#define SYS_ARCH_GET_ROBUST_LIST            4310
#define SYS_ARCH_GETCPU                     4312
#define SYS_ARCH_EPOLL_PWAIT                4313
#define SYS_ARCH_IOPRIO_SET                 4314
#define SYS_ARCH_IOPRIO_GET                 4315
#define SYS_ARCH_UTIMENSAT                  4412   /* utimensat_time64: 64-bit time, as the kernel's structs */
#define SYS_ARCH_FUTIMENS                   4412   /* utimensat_time64: 64-bit time, as the kernel's structs */
#define SYS_ARCH_SIGNALFD                   4317
#define SYS_ARCH_EVENTFD                    4319
#define SYS_ARCH_FALLOCATE                  4914   /* o32 splits the 64-bit offset: asm/syscall_legacy.h */
#define SYS_ARCH_TIMERFD_CREATE             4321
#define SYS_ARCH_TIMERFD_GETTIME            4410   /* timerfd_gettime64: 64-bit time, as the kernel's structs */
#define SYS_ARCH_TIMERFD_SETTIME            4411   /* timerfd_settime64: 64-bit time, as the kernel's structs */
#define SYS_ARCH_SIGNALFD4                  4324
#define SYS_ARCH_EVENTFD2                   4325
#define SYS_ARCH_EPOLL_CREATE1              4326
#define SYS_ARCH_DUP3                       4327
#define SYS_ARCH_PIPE2                      4328
#define SYS_ARCH_INOTIFY_INIT1              4329
#define SYS_ARCH_PREADV                     4915   /* o32 splits the 64-bit offset: asm/syscall_legacy.h */
#define SYS_ARCH_PWRITEV                    4916   /* o32 splits the 64-bit offset: asm/syscall_legacy.h */
#define SYS_ARCH_RT_TGSIGQUEUEINFO          4332
#define SYS_ARCH_ACCEPT4                    4334
#define SYS_ARCH_RECVMMSG                   4417   /* recvmmsg_time64: 64-bit time, as the kernel's structs */
#define SYS_ARCH_PRLIMIT64                  4338
#define SYS_ARCH_SYNCFS                     4342
#define SYS_ARCH_SENDMMSG                   4343
#define SYS_ARCH_SETNS                      4344
#define SYS_ARCH_PROCESS_VM_READV           4345
#define SYS_ARCH_PROCESS_VM_WRITEV          4346
#define SYS_ARCH_KCMP                       4347
#define SYS_ARCH_SCHED_SETATTR              4349
#define SYS_ARCH_SCHED_GETATTR              4350
#define SYS_ARCH_RENAMEAT2                  4351
#define SYS_ARCH_SECCOMP                    4352
#define SYS_ARCH_GETRANDOM                  4353
#define SYS_ARCH_MEMFD_CREATE               4354
#define SYS_ARCH_EXECVEAT                   4356
#define SYS_ARCH_MEMBARRIER                 4358
#define SYS_ARCH_MLOCK2                     4359
#define SYS_ARCH_COPY_FILE_RANGE            4360
#define SYS_ARCH_PREADV2                    4361
#define SYS_ARCH_PWRITEV2                   4362
#define SYS_ARCH_PKEY_MPROTECT              4363
#define SYS_ARCH_PKEY_ALLOC                 4364
#define SYS_ARCH_PKEY_FREE                  4365
#define SYS_ARCH_STATX                      4366
#define SYS_ARCH_NAME_TO_HANDLE_AT          4339
#define SYS_ARCH_OPEN_BY_HANDLE_AT          4340
#define SYS_ARCH_RSEQ                       4367
#define SYS_ARCH_SEMGET                     4393
#define SYS_ARCH_SEMCTL                     4394
#define SYS_ARCH_SHMGET                     4395
#define SYS_ARCH_SHMCTL                     4396
#define SYS_ARCH_SHMAT                      4397
#define SYS_ARCH_SHMDT                      4398
#define SYS_ARCH_MSGGET                     4399
#define SYS_ARCH_MSGSND                     4400
#define SYS_ARCH_MSGRCV                     4401
#define SYS_ARCH_MSGCTL                     4402
#define SYS_ARCH_PIDFD_SEND_SIGNAL          4424
#define SYS_ARCH_IO_URING_SETUP             4425
#define SYS_ARCH_IO_URING_ENTER             4426
#define SYS_ARCH_IO_URING_REGISTER          4427
#define SYS_ARCH_PIDFD_OPEN                 4434
#define SYS_ARCH_PIDFD_GETFD                4438
#define SYS_ARCH_CLONE3                     4435
#define SYS_ARCH_CLOSE_RANGE                4436
#define SYS_ARCH_OPENAT2                    4437
#define SYS_ARCH_FACCESSAT2                 4439
#define SYS_ARCH_EPOLL_PWAIT2               4441
#define SYS_ARCH_PROCESS_MRELEASE           4448
#define SYS_ARCH_FCHMODAT2                  4452
#define SYS_ARCH_SEMOP                      4998   /* none on o32: a number no call has */
#define SYS_ARCH_SEMTIMEDOP                 4420   /* semtimedop_time64: 64-bit time, as the kernel's structs */

/* The legacy calls o32 keeps, for kernel/asess.c's allow table */
#define ARCH_ASESS_LEGACY(A, gate) 	A(OPEN), A(CREAT), A(STAT), A(LSTAT), A(ACCESS), A(READLINK), A(MKDIR), A(RMDIR), 	A(UNLINK), A(RENAME), A(LINK), A(SYMLINK), A(CHMOD), A(CHOWN), A(LCHOWN), 	A(PIPE), A(DUP2), A(POLL), A(SELECT), A(EPOLL_CREATE), A(EPOLL_WAIT), A(EVENTFD), 	A(PAUSE), A(ALARM), A(FORK), A(GETPGRP), A(TIME_SYSCALL), 	[SYS_ARCH_MKNOD] = gate,
#define ARCH_SYS_MKNOD_OR_NONE  SYS_ARCH_MKNOD

/* clone(2) argument order on MIPS: clone(flags, stack, ptid, tls, ctid)
 * (CLONE_BACKWARDS), tls in the 4th */
#define ARCH_CLONE_ARG_TLS   3
#define ARCH_CLONE_ARG_CTID  4

/* the time32 calls (kernel/sys/syscall_time32.c): 32-bit time fields */
#define O32_NANOSLEEP        4166
#define O32_CLOCK_GETTIME    4263
#define O32_CLOCK_SETTIME    4262
#define O32_CLOCK_GETRES     4264
#define O32_CLOCK_NANOSLEEP  4265
#define O32_GETTIMEOFDAY     4078
#define O32_SETTIMEOFDAY     4079
#define O32_NEWSELECT        4142
#define O32_PSELECT6         4301
#define O32_PPOLL            4302
#define O32_FUTEX            4238
#define O32_RT_SIGTIMEDWAIT  4197
#define O32_UTIMENSAT        4316
#define O32_TIMERFD_SETTIME  4323
#define O32_TIMERFD_GETTIME  4322
#define O32_TIMER_SETTIME    4258
#define O32_TIMER_GETTIME    4259
#define O32_SETITIMER        4104
#define O32_GETITIMER        4105
#define O32_GETRUSAGE        4077
#define O32_WAIT4            4114
#define O32_SCHED_RR_GET_INTERVAL 4165

/* the calls whose 64-bit offset o32 passes as two registers (an aligned
 * high/low pair, big-endian: high first) */
#define O32_LLSEEK       4140
#define O32_PREAD64      4200
#define O32_PWRITE64     4201
#define O32_SYSCALL      4000   /* syscall(n, ...): the call n with the rest (kernel/syscall.c) */
#define SYS_ARCH_INDIRECT                   4000   /* = O32_SYSCALL */
#define O32_TRUNCATE     4092   /* truncate(path, long) */
#define O32_IPC          4117   /* SysV IPC multiplexed, as musl reaches it (sys_ipc) */
#define O32_CACHEFLUSH   4147   /* cacheflush(addr, nbytes, cache): JITs, libffi */
#define O32_MQ_TIMEDSEND    4273   /* time32 forms: a 32-bit timespec */
#define O32_MQ_TIMEDRECEIVE 4274
#define O32_FTRUNCATE    4093
#define O32_TRUNCATE64   4211
#define O32_FTRUNCATE64  4212
#define O32_READAHEAD    4223
#define O32_FALLOCATE    4320
#define O32_SYNC_FILE_RANGE 4305
#define O32_PREADV       4330
#define O32_PWRITEV      4331

#define SYS_ARCH_SET_THREAD_AREA            4283   /* o32: the TLS pointer rdhwr $29 returns */

/* the highest syscall number this ABI has (tables indexed by number) */
#define ARCH_SYSCALL_NR_MAX  4999

/* no FPU image of its own yet: the frame carries what this arch saves */
#define ARCH_FPU_BYTES 16

#endif
