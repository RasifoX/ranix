/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Structs o32 lays out its own way (Linux's arch/mips/include/uapi/asm). */
#include <kernel/statfs.h>
#include <kernel/sysvipc.h>
#include <kernel/hal.h>
#include <kernel/errno.h>
#include <kernel/lib/string.h>

/* statfs (4099/4100): all longs; statfs64 (4255/4256): 64-bit counts. Both
 * put f_frsize third and the counts in the order blocks, bfree, files,
 * ffree, bavail (asm/statfs.h). */
struct mips_statfs {
	int32_t  f_type, f_bsize, f_frsize, f_blocks, f_bfree, f_files, f_ffree, f_bavail;
	int32_t  f_fsid[2];
	int32_t  f_namelen, f_flags, f_spare[5];
};
_Static_assert(sizeof(struct mips_statfs) == 68, "o32 struct statfs");

struct mips_statfs64 {
	uint32_t f_type, f_bsize, f_frsize, pad;
	uint64_t f_blocks, f_bfree, f_files, f_ffree, f_bavail;
	int32_t  f_fsid[2];
	uint32_t f_namelen, f_flags, f_spare[5];
};
_Static_assert(sizeof(struct mips_statfs64) == 96, "o32 struct statfs64");

long arch_statfs_out(void *ubuf, unsigned long want, const kernel_statfs_t *st)
{
	if (want) {
		if (want != sizeof(struct mips_statfs64)) return -EINVAL;
		struct mips_statfs64 o;
		memset(&o, 0, sizeof o);
		o.f_type = (uint32_t)st->f_type; o.f_bsize = (uint32_t)st->f_bsize;
		o.f_frsize = (uint32_t)st->f_frsize;
		o.f_blocks = st->f_blocks; o.f_bfree = st->f_bfree; o.f_bavail = st->f_bavail;
		o.f_files = st->f_files; o.f_ffree = st->f_ffree;
		memcpy(o.f_fsid, st->f_fsid, sizeof o.f_fsid);
		o.f_namelen = (uint32_t)st->f_namelen; o.f_flags = (uint32_t)st->f_flags;
		return copy_to_user(ubuf, &o, sizeof o) ? -EFAULT : 0;
	}
	/* 32-bit counts: one that does not fit is EOVERFLOW, as Linux */
	if ((st->f_blocks | st->f_bfree | st->f_bavail | st->f_files | st->f_ffree) >> 31) return -EOVERFLOW;
	struct mips_statfs o;
	memset(&o, 0, sizeof o);
	o.f_type = (int32_t)st->f_type; o.f_bsize = (int32_t)st->f_bsize; o.f_frsize = (int32_t)st->f_frsize;
	o.f_blocks = (int32_t)st->f_blocks; o.f_bfree = (int32_t)st->f_bfree; o.f_bavail = (int32_t)st->f_bavail;
	o.f_files = (int32_t)st->f_files; o.f_ffree = (int32_t)st->f_ffree;
	memcpy(o.f_fsid, st->f_fsid, sizeof o.f_fsid);
	o.f_namelen = (int32_t)st->f_namelen; o.f_flags = (int32_t)st->f_flags;
	return copy_to_user(ubuf, &o, sizeof o) ? -EFAULT : 0;
}

/* SysV IPC as o32 lays it out (asm/ipcbuf.h, msgbuf.h, shmbuf.h, sembuf.h):
 * longs are 32 bits; a time past 32 bits keeps its upper half in a _high field
 * (msg: high word first, big-endian; shm: unsigned shorts at the end; sem:
 * longs at the end). musl reads exactly this and joins the halves. */
struct mips_ipc_perm {
	int32_t  key;
	uint32_t uid, gid, cuid, cgid, mode;
	uint16_t seq, pad2;
	uint32_t unused1, unused2;
};
_Static_assert(sizeof(struct mips_ipc_perm) == 36, "o32 ipc64_perm");

struct mips_msqid_ds {
	struct mips_ipc_perm msg_perm;
	uint32_t stime_high, stime, rtime_high, rtime, ctime_high, ctime;
	uint32_t cbytes, qnum, qbytes;
	int32_t  lspid, lrpid;
	uint32_t unused4, unused5;
};
_Static_assert(sizeof(struct mips_msqid_ds) == 88, "o32 msqid64_ds");

struct mips_shmid_ds {
	struct mips_ipc_perm shm_perm;
	uint32_t segsz;
	uint32_t atime, dtime, ctime;
	int32_t  cpid, lpid;
	uint32_t nattch;
	uint16_t atime_high, dtime_high, ctime_high, unused1;
};
_Static_assert(sizeof(struct mips_shmid_ds) == 72, "o32 shmid64_ds");

struct mips_semid_ds {
	struct mips_ipc_perm sem_perm;
	uint32_t otime, ctime, nsems, otime_high, ctime_high;
};
_Static_assert(sizeof(struct mips_semid_ds) == 56, "o32 semid64_ds");

static void perm_out(struct mips_ipc_perm *o, const ipc_perm_t *k)
{
	o->key = k->key; o->uid = k->uid; o->gid = k->gid; o->cuid = k->cuid; o->cgid = k->cgid;
	o->mode = k->mode; o->seq = k->seq;
}

static void perm_in(ipc_perm_t *k, const struct mips_ipc_perm *o)
{
	k->key = o->key; k->uid = o->uid; k->gid = o->gid; k->cuid = o->cuid; k->cgid = o->cgid;
	k->mode = o->mode; k->seq = o->seq;
}

#define LO(t) ((uint32_t)(uint64_t)(t))
#define HI(t) ((uint32_t)((uint64_t)(t) >> 32))

long arch_ipc_ds_out(int kind, void *ubuf, const void *kds)
{
	if (kind == SYSVIPC_SHMINFO) {   /* struct shminfo64: nine longs */
		const shminfo_t *k = kds;
		uint32_t o[9] = { (uint32_t)k->shmmax, (uint32_t)k->shmmin, (uint32_t)k->shmmni,
		                  (uint32_t)k->shmseg, (uint32_t)k->shmall };
		return copy_to_user(ubuf, o, sizeof o) ? -EFAULT : 0;
	}
	if (kind == SYSVIPC_SHM_INFO) {   /* struct shm_info: an int, then longs */
		const shm_info_t *k = kds;
		int32_t o[6] = { k->used_ids, (int32_t)k->shm_tot, (int32_t)k->shm_rss, (int32_t)k->shm_swp,
		                 (int32_t)k->swap_attempts, (int32_t)k->swap_successes };
		return copy_to_user(ubuf, o, sizeof o) ? -EFAULT : 0;
	}
	if (kind == SYSVIPC_MSG) {
		const msqid_ds_t *k = kds;
		struct mips_msqid_ds o;
		memset(&o, 0, sizeof o);
		perm_out(&o.msg_perm, &k->msg_perm);
		o.stime_high = HI(k->msg_stime); o.stime = LO(k->msg_stime);
		o.rtime_high = HI(k->msg_rtime); o.rtime = LO(k->msg_rtime);
		o.ctime_high = HI(k->msg_ctime); o.ctime = LO(k->msg_ctime);
		o.cbytes = (uint32_t)k->msg_cbytes; o.qnum = (uint32_t)k->msg_qnum; o.qbytes = (uint32_t)k->msg_qbytes;
		o.lspid = k->msg_lspid; o.lrpid = k->msg_lrpid;
		return copy_to_user(ubuf, &o, sizeof o) ? -EFAULT : 0;
	}
	if (kind == SYSVIPC_SHM) {
		const shmid_ds_t *k = kds;
		struct mips_shmid_ds o;
		memset(&o, 0, sizeof o);
		perm_out(&o.shm_perm, &k->shm_perm);
		o.segsz = (uint32_t)k->shm_segsz;
		o.atime = LO(k->shm_atime); o.atime_high = (uint16_t)HI(k->shm_atime);
		o.dtime = LO(k->shm_dtime); o.dtime_high = (uint16_t)HI(k->shm_dtime);
		o.ctime = LO(k->shm_ctime); o.ctime_high = (uint16_t)HI(k->shm_ctime);
		o.cpid = k->shm_cpid; o.lpid = k->shm_lpid; o.nattch = (uint32_t)k->shm_nattch;
		return copy_to_user(ubuf, &o, sizeof o) ? -EFAULT : 0;
	}
	const semid_ds_t *k = kds;
	struct mips_semid_ds o;
	memset(&o, 0, sizeof o);
	perm_out(&o.sem_perm, &k->sem_perm);
	o.otime = LO(k->sem_otime); o.otime_high = HI(k->sem_otime);
	o.ctime = LO(k->sem_ctime); o.ctime_high = HI(k->sem_ctime);
	o.nsems = (uint32_t)k->sem_nsems;
	return copy_to_user(ubuf, &o, sizeof o) ? -EFAULT : 0;
}

/* IPC_SET reads the owner, the mode and (msg) the queue's byte limit */
long arch_ipc_ds_in(int kind, void *kds, const void *ubuf)
{
	if (kind == SYSVIPC_MSG) {
		struct mips_msqid_ds o;
		if (copy_from_user(&o, ubuf, sizeof o)) return -EFAULT;
		msqid_ds_t *k = kds;
		memset(k, 0, sizeof *k);
		perm_in(&k->msg_perm, &o.msg_perm);
		k->msg_qbytes = o.qbytes;
		return 0;
	}
	if (kind == SYSVIPC_SHM) {
		struct mips_shmid_ds o;
		if (copy_from_user(&o, ubuf, sizeof o)) return -EFAULT;
		shmid_ds_t *k = kds;
		memset(k, 0, sizeof *k);
		perm_in(&k->shm_perm, &o.shm_perm);
		return 0;
	}
	struct mips_semid_ds o;
	if (copy_from_user(&o, ubuf, sizeof o)) return -EFAULT;
	semid_ds_t *k = kds;
	memset(k, 0, sizeof *k);
	perm_in(&k->sem_perm, &o.sem_perm);
	return 0;
}

