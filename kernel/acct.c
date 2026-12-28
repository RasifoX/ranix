/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* BSD process accounting, version 3 records, as Linux writes them (struct
 * acct_v3, 64 bytes). When the last task of a process ends, the record goes to
 * the accounting file of its pid namespace and of each namespace above it,
 * with the pids as that namespace numbers them. Times are in AHZ (100) ticks;
 * CPU times, memory and fault counts are "comp_t", a 13-bit mantissa with a
 * 3-bit base-8 exponent; the elapsed time is an IEEE single. Linux also stops
 * writing while the file's filesystem is nearly full; Ranix writes until the
 * filesystem refuses. */
#include <kernel/acct.h>
#include <kernel/proc.h>
#include <kernel/pid_namespace.h>
#include <kernel/rlimit.h>
#include <kernel/sleep.h>
#include <kernel/sync.h>
#include <kernel/time.h>
#include <kernel/vfs.h>
#include <kernel/hal.h>
#include <kernel/lib/string.h>
#include <kernel/board.h>

typedef struct {
	uint8_t  ac_flag;
	uint8_t  ac_version;
	uint16_t ac_tty;
	uint32_t ac_exitcode;
	uint32_t ac_uid, ac_gid;
	uint32_t ac_pid, ac_ppid;
	uint32_t ac_btime;     /* start, seconds since the epoch */
	uint32_t ac_etime;     /* elapsed AHZ ticks, as an IEEE single */
	uint16_t ac_utime, ac_stime, ac_mem, ac_io, ac_rw, ac_minflt, ac_majflt, ac_swaps;
	char     ac_comm[16];
} acct_v3_t;

#define AHZ     100
#define AFORK   0x01   /* forked, never exec'd */
#define ACORE   0x08   /* dumped core */
#define AXSIG   0x10   /* killed by a signal */

static mutex_t acct_lock = MUTEX_INIT;   /* the namespaces' files, and one record at a time */

/* comp_t: shift by base-8 digits until the value fits 13 bits, rounding on
 * the last digit shifted out; past exponent 7 it saturates. */
static uint16_t comp_t_of(uint64_t v)
{
	unsigned e = 0;
	int up = 0;
	while (v > 0x1fff) {
		up = (v & 4) != 0;
		v >>= 3;
		e++;
	}
	if (up && ++v > 0x1fff) { v >>= 3; e++; }
	if (e > 7) return 0xffff;
	return (uint16_t)((e << 13) | v);
}

/* the IEEE single nearest below v, bit for bit */
static uint32_t float_bits_of(uint64_t v)
{
	if (!v) return 0;
	int top = 63 - __builtin_clzll(v);
	uint64_t frac = top > 23 ? v >> (top - 23) : v << (23 - top);
	return ((uint32_t)(127 + top) << 23) | (uint32_t)(frac & 0x7fffff);
}

void acct_set(process_t *p, vfs_file_t *f)
{
	pid_namespace_t *ns = p->pid_ns ? p->pid_ns : &init_pid_ns;
	mutex_lock(&acct_lock);
	vfs_file_t *old = ns->acct;
	ns->acct = f;
	mutex_unlock(&acct_lock);
	if (old) fput(old);
}

void acct_ns_release(pid_namespace_t *ns)
{
	if (ns->acct) fput(ns->acct);
	ns->acct = NULL;
}

/* The record of p's process with the ids of no namespace yet. */
static void acct_fill(process_t *p, acct_v3_t *a)
{
	memset(a, 0, sizeof(*a));
	process_t *lead = p->pid == p->tgid ? p : proc_get(p->tgid);
	process_t *g = lead ? lead : p;
	uint64_t c[7];
	proc_rusage_counts(p, 0, c, NULL);
	a->ac_flag = (g->execed ? 0 : AFORK) |
	             (p->killed_by_sig ? AXSIG | ((p->exit_code & 0x80) ? ACORE : 0) : 0);
#if defined(__MIPSEB__) || defined(__AARCH64EB__)
	a->ac_version = 3 | 0x80;   /* ACCT_BYTEORDER: written big-endian */
#else
	a->ac_version = 3;
#endif
	a->ac_exitcode = p->killed_by_sig ? (uint32_t)p->exit_code : (uint32_t)p->exit_code << 8;
	a->ac_uid = p->uid;
	a->ac_gid = p->gid;
	int64_t sec, nsec;
	ranix_walltime(&sec, &nsec);
	uint64_t now = clock_boottime_ns();
	int64_t boot = sec - (int64_t)(now / 1000000000ULL);
	a->ac_btime = (uint32_t)(boot + (int64_t)(g->start_boot_ns / 1000000000ULL));
	a->ac_etime = float_bits_of((now - g->start_boot_ns) / (1000000000ULL / AHZ));
	a->ac_utime = comp_t_of(c[5] / (TIMER_HZ / AHZ));
	a->ac_stime = comp_t_of(c[6] / (TIMER_HZ / AHZ));
	a->ac_mem = comp_t_of(p->vm ? p->vm->mapped / 1024 : 0);
	a->ac_minflt = comp_t_of(c[0]);
	a->ac_majflt = comp_t_of(c[1]);
	memcpy(a->ac_comm, g->name, sizeof(a->ac_comm) - 1);
	a->ac_comm[sizeof(a->ac_comm) - 1] = 0;
	if (lead && lead != p) proc_put(lead);
}

/* Append a to f as the kernel writes it: past any RLIMIT_FSIZE of the
 * process, as Linux lifts it for the record. */
static void acct_write(process_t *p, vfs_file_t *f, const acct_v3_t *a)
{
	uint64_t lim = p->rlim_cur[RLIMIT_FSIZE];
	p->rlim_cur[RLIMIT_FSIZE] = RLIM_INFINITY;
	int k = fop_kbuf_enter();   /* the record is kernel memory */
	VFS_TURN(turn);
	vfs_turn_wait(f->inode, &turn);   /* a killed task's record waits its turn too */
	vfs_file_write(f, a, sizeof(*a), NULL);
	fop_kbuf_leave(k);
	p->rlim_cur[RLIMIT_FSIZE] = lim;
}

void acct_group_exit(process_t *p)
{
	pid_namespace_t *own = p->pid_ns ? p->pid_ns : &init_pid_ns;
	int any = 0;
	for (pid_namespace_t *ns = own; ns && !any; ns = ns->parent)
		any = __atomic_load_n(&ns->acct, __ATOMIC_ACQUIRE) != NULL;
	if (!any) return;
	acct_v3_t a;
	acct_fill(p, &a);
	process_t *lead = p->pid == p->tgid ? p : proc_get(p->tgid);
	process_t *parent = proc_get(p->ppid);
	mutex_lock(&acct_lock);
	for (pid_namespace_t *ns = own; ns; ns = ns->parent) {
		if (!ns->acct) continue;
		a.ac_pid = (uint32_t)task_pid_nr_ns(lead ? lead : p, ns);
		a.ac_ppid = parent ? (uint32_t)task_pid_nr_ns(parent, ns) : 0;
		acct_write(p, ns->acct, &a);
	}
	mutex_unlock(&acct_lock);
	if (parent) proc_put(parent);
	if (lead && lead != p) proc_put(lead);
}
