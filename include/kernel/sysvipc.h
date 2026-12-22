/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_SYSVIPC_H
#define KERNEL_SYSVIPC_H

#include <uapi/types.h>
#include <asm/stat.h>   /* the ABI's exceptions to the generic layouts */

struct vfs_inode;

/* SysV IPC objects as procfs shows them (/proc/sysvipc/{shm,sem,msg}) and the
 * limits under /proc/sys/kernel. kernel/sys/syscall_ipc.c */
enum { SYSVIPC_SHM, SYSVIPC_SEM, SYSVIPC_MSG };

typedef struct {
	int32_t  key;
	int      id;
	uint32_t mode;
	uint64_t a, b;          /* shm: size, nattch;  sem: nsems;  msg: cbytes, qnum */
	int32_t  pid1, pid2;    /* shm: cpid, lpid;    msg: lspid, lrpid */
	uint32_t uid, gid, cuid, cgid;
	int64_t  t1, t2, t3;    /* shm: atime, dtime, ctime;  sem: otime, ctime;  msg: stime, rtime, ctime */
} sysvipc_row_t;

/* The 64-bit layouts of struct ipc64_perm (48 bytes), shmid64_ds, semid64_ds and
 * msqid64_ds, as the generic ABI has them: what kernel/sys/syscall_ipc.c
 * fills and reads. An ABI that lays them out its own way (mips o32) converts at
 * the user boundary: arch_ipc_ds_out / arch_ipc_ds_in, kind SYSVIPC_*; 0 or
 * -EFAULT. The default copies them as they are (kernel/optional.c). */
typedef struct {
    int32_t  key;
    uint32_t uid, gid, cuid, cgid, mode;
    uint16_t seq, _p0;
    uint32_t _p1;
    uint64_t _u1, _u2;
} ipc_perm_t;

typedef struct {
    ipc_perm_t shm_perm;
    size_t     shm_segsz;
    int64_t    shm_atime, shm_dtime, shm_ctime;
    int        shm_cpid, shm_lpid;
    uint64_t   shm_nattch;
    uint64_t   _u4, _u5;
} shmid_ds_t;

/* x86_64's semid64_ds has a spare word after each time (asm/stat.h), the
 * generic one has none */
#ifndef ARCH_SEMID_TIME_PAD
#define ARCH_SEMID_TIME_PAD(name)
#endif
typedef struct {
    ipc_perm_t sem_perm;
    int64_t    sem_otime;
    ARCH_SEMID_TIME_PAD(_u1)
    int64_t    sem_ctime;
    ARCH_SEMID_TIME_PAD(_u2)
    uint64_t   sem_nsems;
    uint64_t   _u3, _u4;
} semid_ds_t;

typedef struct {
    ipc_perm_t msg_perm;
    int64_t    msg_stime, msg_rtime, msg_ctime;
    uint64_t   msg_cbytes, msg_qnum, msg_qbytes;
    int        msg_lspid, msg_lrpid;
    uint64_t   _u4, _u5;
} msqid_ds_t;

/* shmctl IPC_INFO and SHM_INFO's answers, longs too (msg's and sem's are ints) */
typedef struct { uint64_t shmmax, shmmin, shmmni, shmseg, shmall, _u[4]; } shminfo_t;
typedef struct { int used_ids; uint64_t shm_tot, shm_rss, shm_swp, swap_attempts, swap_successes; } shm_info_t;
enum { SYSVIPC_SHMINFO = 3, SYSVIPC_SHM_INFO = 4 };   /* kinds for arch_ipc_ds_out only */

long arch_ipc_ds_out(int kind, void *ubuf, const void *kds);
long arch_ipc_ds_in(int kind, void *kds, const void *ubuf);

/* Slot idx of kind in the caller's IPC namespace: 1 filled in, 0 empty, -1 past the last */
int sysvipc_row(int kind, int idx, sysvipc_row_t *r);
/* A mapping of a SysV segment's file marked SHM_DEST is gone (munmap, shmdt,
 * exit): the segment goes if it was the last. Call holding no lock; in is only
 * compared, never read, so it may already be freed. */
void shm_mapping_gone(struct vfs_inode *in);

/* /proc/sys/kernel/<name>: shmmax shmmni shmall msgmax msgmnb msgmni, and sem's four */
uint64_t sysvipc_limit(const char *name);
int      sysvipc_set_msg(const char *name, uint64_t v);   /* kernel.msgmni, msgmax or msgmnb written */
int      sysvipc_next_id(int kind);                       /* kernel.shm_next_id / msg_next_id (SYSVIPC_SHM / _MSG) */
int      sysvipc_set_next_id(int kind, long v);           /* -1..IPCMNI-1, else -EINVAL */
int      sysvipc_set_shm(const char *name, uint64_t v);   /* kernel.shmmax, shmmni or shmall written */

#endif
