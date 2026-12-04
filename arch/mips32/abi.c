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


/* ── ioctl numbers and termios (Linux arch/mips/include/uapi/asm/ioctls.h,
 * termbits.h) ────────────────────────────────────────────────────────── */
#include <kernel/termios_abi.h>

/* The tty and socket calls mips numbers its own way, and the encoded ones it
 * gives other numbers than the generic ABI does (TIOCGWINSZ is _IOR('t', 104)
 * here, 0x5413 there). Read as generic, mips's TCSETS (0x540e) was TIOCSCTTY. */
static const struct { uint32_t abi, generic; } ioctl_map[] = {   /* "mips" is a predefined macro here */
	{ 0x5401, 0x5405 }, { 0x5402, 0x5406 }, { 0x5403, 0x5407 }, { 0x5404, 0x5408 },   /* TCGETA..TCSETAF */
	{ 0x5405, 0x5409 }, { 0x5406, 0x540A }, { 0x5407, 0x540B },                       /* TCSBRK, TCXONC, TCFLSH */
	{ 0x540D, 0x5401 }, { 0x540E, 0x5402 }, { 0x540F, 0x5403 }, { 0x5410, 0x5404 },   /* TCGETS..TCSETSF */
	{ 0x740D, 0x540C }, { 0x740E, 0x540D }, { 0x7472, 0x5411 }, { 0x5472, 0x5412 },   /* TIOCEXCL, NXCL, OUTQ, STI */
	{ 0x741D, 0x5415 }, { 0x741B, 0x5416 }, { 0x741C, 0x5417 }, { 0x741A, 0x5418 },   /* TIOCMGET, MBIS, MBIC, MSET */
	{ 0x5470, 0x5420 }, { 0x80087467, 0x5414 }, { 0x40087468, 0x5413 },               /* TIOCPKT, TIOCSWINSZ, TIOCGWINSZ */
	{ 0x5471, 0x5422 }, { 0x7401, 0x5423 }, { 0x7400, 0x5424 },                       /* TIOCNOTTY, SETD, GETD */
	{ 0x6601, 0x5451 }, { 0x6602, 0x5450 }, { 0x667D, 0x5452 }, { 0x667E, 0x5421 }, { 0x667F, 0x5460 },  /* FIOCLEX..FIOQSIZE */
	{ 0x80047476, 0x5410 }, { 0x40047477, 0x540F }, { 0x80047478, 0x541D },           /* TIOCSPGRP, GPGRP, CONS */
	{ 0x467F, 0x541B },                                                               /* FIONREAD */
	{ 0x5427, 0x5427 }, { 0x5428, 0x5428 }, { 0x7416, 0x5429 }, { 0x5437, 0x5437 },   /* TIOCSBRK, CBRK, GSID, VHANGUP */
	{ 0x5480, 0x540E }, { 0x5481, 0x5419 }, { 0x5482, 0x541A }, { 0x5483, 0x541C },   /* TIOCSCTTY, G/SSOFTCAR, LINUX */
	{ 0x5484, 0x541E }, { 0x5485, 0x541F }, { 0x5486, 0x5425 },                       /* TIOCG/SSERIAL, TCSBRKP */
	{ 0x5491, 0x545C }, { 0x5492, 0x545D },                                           /* TIOCMIWAIT, GICOUNT */
	{ 0x4004667B, 0x8903 }, { 0x8004667C, 0x8901 },                                   /* FIOGETOWN, FIOSETOWN */
	{ 0x40047307, 0x8905 }, { 0x80047308, 0x8902 }, { 0x40047309, 0x8904 },           /* SIOCATMARK, S/GPGRP */
	{ 0x4030542A, 0x802C542A }, { 0x8030542B, 0x402C542B },                           /* TCGETS2, TCSETS2: the */
	{ 0x8030542C, 0x402C542C }, { 0x8030542D, 0x402C542D },                           /* size is termios2's */
	{ 0x4020542E, 0x542E }, { 0xC020542F, 0x542F },                                   /* TIOCGRS485, TIOCSRS485 */
};

uint32_t arch_ioctl_cmd(uint32_t cmd)
{
	for (unsigned i = 0; i < sizeof ioctl_map / sizeof ioctl_map[0]; i++)
		if (ioctl_map[i].abi == cmd) return ioctl_map[i].generic;
	/* _IOC: three direction bits at 29 (none 1, read 2, write 4), 13 of size;
	 * generic: two at 30 (write 1, read 2), 14 of size */
	uint32_t dir = cmd >> 29;
	if (dir == 1 || dir == 2 || dir == 4 || dir == 6) {
		uint32_t g = (dir & 2 ? 2u : 0) | (dir & 4 ? 1u : 0);
		return g << 30 | ((cmd >> 16) & 0x1fff) << 16 | (cmd & 0xffff);
	}
	return cmd;
}

/* struct termios here: the four flags, c_line, c_cc[23]: 40 bytes (termios2:
 * then c_ispeed, c_ospeed). The control characters in mips's order and
 * TOSTOP, IEXTEN and FLUSHO on mips's bits; iflag, oflag, cflag agree. */
#define M_TERMIOS 40
static const uint8_t cc_to_mips[17] = { 0, 1, 2, 3, 16, 5, 4, 7, 8, 9, 10, 17, 12, 13, 14, 15, 6 };
static const struct { uint32_t g, m; } lflag_moved[] = { { 0x100, 0x8000 }, { 0x8000, 0x100 }, { 0x1000, 0x2000 } };

static uint32_t lflag_conv(uint32_t v, int to_mips)
{
	uint32_t moved = 0, out = 0;
	for (unsigned i = 0; i < 3; i++) moved |= to_mips ? lflag_moved[i].g : lflag_moved[i].m;
	out = v & ~moved;
	for (unsigned i = 0; i < 3; i++) {
		uint32_t from = to_mips ? lflag_moved[i].g : lflag_moved[i].m;
		uint32_t to   = to_mips ? lflag_moved[i].m : lflag_moved[i].g;
		if (v & from) out |= to;
	}
	return out;
}

int termios_to_user(void *u, const uint8_t *k, int two)
{
	uint8_t m[M_TERMIOS + 8];
	memset(m, 0, sizeof m);
	memcpy(m, k, 12);                                   /* iflag, oflag, cflag */
	uint32_t l;
	memcpy(&l, k + 12, 4);
	l = lflag_conv(l, 1);
	memcpy(m + 12, &l, 4);
	m[16] = k[16];                                      /* c_line */
	for (unsigned i = 0; i < sizeof cc_to_mips; i++) m[17 + cc_to_mips[i]] = k[17 + i];
	if (two) memcpy(m + M_TERMIOS, k + TERMIOS_K_SIZE, 8);
	return copy_to_user(u, m, two ? M_TERMIOS + 8 : M_TERMIOS) ? -EFAULT : 0;
}

int termios_from_user(uint8_t *k, const void *u, int two)
{
	uint8_t m[M_TERMIOS + 8];
	if (copy_from_user(m, u, two ? M_TERMIOS + 8 : M_TERMIOS)) return -EFAULT;
	memset(k, 0, two ? TERMIOS2_K_SIZE : TERMIOS_K_SIZE);
	memcpy(k, m, 12);
	uint32_t l;
	memcpy(&l, m + 12, 4);
	l = lflag_conv(l, 0);
	memcpy(k + 12, &l, 4);
	k[16] = m[16];
	for (unsigned i = 0; i < sizeof cc_to_mips; i++) k[17 + i] = m[17 + cc_to_mips[i]];
	if (two) memcpy(k + TERMIOS_K_SIZE, m + M_TERMIOS, 8);
	return 0;
}

/* struct termio here: the same 16-bit flags (lflag on mips's bits), c_line,
 * c_cc[8] in mips's order (VMIN 4, VTIME 5) */
int termio_to_user(void *u, const uint8_t *k)
{
	uint8_t t[17];
	memset(t, 0, sizeof t);
	for (int i = 0; i < 4; i++) {
		uint32_t v; memcpy(&v, k + 4 * i, 4);
		if (i == 3) v = lflag_conv(v, 1);
		uint16_t h = (uint16_t)v; memcpy(t + 2 * i, &h, 2);
	}
	t[8] = k[16];
	for (unsigned g = 0; g < sizeof cc_to_mips; g++)
		if (cc_to_mips[g] < 8) t[9 + cc_to_mips[g]] = k[17 + g];
	return copy_to_user(u, t, sizeof t) ? -EFAULT : 0;
}

int termio_from_user(uint8_t *k, const void *u)
{
	uint8_t t[17];
	if (copy_from_user(t, u, sizeof t)) return -EFAULT;
	for (int i = 0; i < 4; i++) {
		uint32_t v; uint16_t h;
		memcpy(&v, k + 4 * i, 4); memcpy(&h, t + 2 * i, 2);
		if (i == 3) {   /* merge on mips's bits, then back */
			v = lflag_conv(v, 1);
			v = lflag_conv((v & 0xffff0000u) | h, 0);
		} else v = (v & 0xffff0000u) | h;
		memcpy(k + 4 * i, &v, 4);
	}
	k[16] = t[8];
	for (unsigned g = 0; g < sizeof cc_to_mips; g++)
		if (cc_to_mips[g] < 8) k[17 + g] = t[9 + cc_to_mips[g]];
	return 0;
}
