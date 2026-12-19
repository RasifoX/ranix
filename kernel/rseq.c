/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── Restartable sequences, rseq(2) ───────────────────────────────────────────
 * A thread registers a struct rseq in its own memory. The kernel keeps the CPU
 * the thread runs on in it (cpu_id_start, cpu_id, node_id, mm_cid), so user code
 * reads it without a system call: glibc registers one for every thread and its
 * sched_getcpu reads cpu_id. The thread can also point rseq_cs at a descriptor
 * of a critical section [start_ip, start_ip + post_commit_offset). When the
 * thread was switched out (which covers a migration) or is about to run a signal
 * handler while its instruction pointer is inside that range, the kernel moves
 * it to abort_ip, so the section either commits on one CPU without interruption
 * or starts over. The four bytes before abort_ip must hold the signature given
 * at registration, so a stray pointer cannot redirect the thread.
 *
 * The work is done on the way back to user mode (rseq_user_return, called from
 * signal_dispatch on returns from system calls and interrupts, and after a page
 * fault that slept), and before a signal frame is built (rseq_signal_deliver),
 * so the frame saves abort_ip and the handler returns there. A context switch only marks the task (rseq_switch_out).
 *
 * mm_cid: Linux hands out small per-process ids, at most the number of CPUs or
 * threads. Ranix writes the CPU number there: it is just as unique among the
 * threads running at one moment and below the number of CPUs.
 * ─────────────────────────────────────────────────────────────────────────── */

#include <kernel/rseq.h>
#include <kernel/proc.h>
#include <kernel/hal.h>
#include <kernel/errno.h>
#include <kernel/lib/string.h>
#include <kernel/sigframe.h>   /* sig_kill_badframe */

/* the user ABI: struct rseq is 32-byte aligned; the original size is 32, and the
 * fields Ranix fills end at byte 28 (AT_RSEQ_FEATURE_SIZE) */
#define RSEQ_ORIG_SIZE          32
#define RSEQ_ALIGN              32
#define RSEQ_FLAG_UNREGISTER    1
#define RSEQ_CPU_ID_UNINITIALIZED ((uint32_t)-1)

struct rseq_area {
	uint32_t cpu_id_start;
	uint32_t cpu_id;
	uint64_t rseq_cs;          /* user pointer to a struct rseq_cs, or 0 */
	uint32_t flags;
	uint32_t node_id;
	uint32_t mm_cid;
};

struct rseq_cs {
	uint32_t version;
	uint32_t flags;
	uint64_t start_ip;
	uint64_t post_commit_offset;
	uint64_t abort_ip;
};

/* a 64-bit user value as a pointer the task may use, or NULL */
static void *user_ptr(uint64_t v, size_t n)
{
	if ((uint64_t)(uintptr_t)v != v) return NULL;   /* above a 32-bit CPU's reach */
	void *u = (void *)(uintptr_t)v;
	return access_ok(u, n) ? u : NULL;
}

static int rseq_write_ids(process_t *p, uint32_t cpu, uint32_t node, uint32_t cid)
{
	struct rseq_area *u = p->rseq;
	if (put_user(cpu, &u->cpu_id_start) || put_user(cpu, &u->cpu_id) ||
	    put_user(node, &u->node_id) || put_user(cid, &u->mm_cid))
		return -1;
	return 0;
}

static int rseq_clear_cs(process_t *p)
{
	return put_user((uint64_t)0, &((struct rseq_area *)p->rseq)->rseq_cs) ? -1 : 0;
}

/* Restart the critical section tf is in, if an event asks for it. Linux's rules:
 * a descriptor with a version other than 0, a range outside user space or
 * wrapping, an abort_ip inside the range, a wrong signature or any of the
 * retired no-restart flags is an error, which costs the task a SIGSEGV. Outside
 * the range the pointer is cleared, as Linux does, so the next check is cheap. */
static int rseq_fixup(arch_context_t *tf, process_t *p)
{
	struct rseq_area *u = p->rseq;
	uint64_t csp;
	if (get_user(csp, &u->rseq_cs)) return -1;
	int event = p->rseq_event;
	p->rseq_event = 0;
	if (!csp) return 0;

	struct rseq_cs cs;
	void *ucs = user_ptr(csp, sizeof(cs));
	if (!ucs || copy_from_user(&cs, ucs, sizeof(cs))) return -1;
	uint64_t end = cs.start_ip + cs.post_commit_offset;
	if (cs.version != 0 || end < cs.start_ip ||
	    !user_ptr(cs.start_ip, 1) || !user_ptr(end, 1) || !user_ptr(cs.abort_ip, 1) ||
	    cs.abort_ip - cs.start_ip < cs.post_commit_offset)
		return -1;
	uint32_t sig;
	void *usig = user_ptr(cs.abort_ip - sizeof(sig), sizeof(sig));
	if (!usig || get_user(sig, (uint32_t *)usig) || sig != p->rseq_sig) return -1;

	uint64_t ip = (uint64_t)CTX_PC(tf);
	if (ip - cs.start_ip >= cs.post_commit_offset) return rseq_clear_cs(p);

	uint32_t aflags;
	if (cs.flags || get_user(aflags, &u->flags) || aflags) return -1;
	if (!event) return 0;
	if (rseq_clear_cs(p)) return -1;
	CTX_PC(tf) = (__typeof__(CTX_PC(tf)))cs.abort_ip;
	return 0;
}

/* The fixup, then the ids of the CPU the task returns on. -1 on a bad area. */
static int rseq_resume(arch_context_t *tf, process_t *p)
{
	p->rseq_resume = 0;
	if (rseq_fixup(tf, p)) return -1;
	uint32_t cpu = (uint32_t)arch_get_cpu_ctx()->cpu_id;
	return rseq_write_ids(p, cpu, 0, cpu);   /* one NUMA node: 0, as getcpu says */
}

/* Linux sends SIGSEGV; here the task ends with it, as for a signal frame that
 * cannot be written (sig_kill_badframe): a handler for it would return to user
 * mode through the same broken area. */
void rseq_user_return(arch_context_t *tf, process_t *p)
{
	if (!p->rseq || !p->rseq_resume || p->exiting) return;
	if (rseq_resume(tf, p)) sig_kill_badframe(p);
}

int rseq_signal_deliver(arch_context_t *tf, process_t *p)
{
	if (!p->rseq || p->exiting) return 0;
	p->rseq_event = 1;
	return rseq_resume(tf, p);
}

/* Linux's checks, in its order: unregister needs the same area, length and
 * signature (EINVAL, EPERM); a second registration is EBUSY when it matches the
 * first, else EINVAL or EPERM; an area is at least 32 bytes and 32-byte aligned. */
long sys_rseq(void *rseq, uint32_t rseq_len, int flags, uint32_t sig)
{
	process_t *p = task_current();
	if (flags & RSEQ_FLAG_UNREGISTER) {
		if (flags & ~RSEQ_FLAG_UNREGISTER) return -EINVAL;
		if (!p->rseq || p->rseq != rseq) return -EINVAL;
		if (rseq_len != p->rseq_len) return -EINVAL;
		if (sig != p->rseq_sig) return -EPERM;
		/* the area says "no CPU" again, as before registration */
		if (rseq_write_ids(p, 0, 0, 0) ||
		    put_user(RSEQ_CPU_ID_UNINITIALIZED, &((struct rseq_area *)rseq)->cpu_id))
			return -EFAULT;
		p->rseq = NULL;
		p->rseq_len = p->rseq_sig = 0;
		p->rseq_resume = p->rseq_event = 0;
		return 0;
	}
	if (flags) return -EINVAL;
	if (p->rseq) {
		if (p->rseq != rseq || rseq_len != p->rseq_len) return -EINVAL;
		if (sig != p->rseq_sig) return -EPERM;
		return -EBUSY;
	}
	if (rseq_len < RSEQ_ORIG_SIZE || ((uintptr_t)rseq & (RSEQ_ALIGN - 1))) return -EINVAL;
	if (!access_ok(rseq, rseq_len)) return -EFAULT;
	p->rseq = rseq;
	p->rseq_len = rseq_len;
	p->rseq_sig = sig;
	p->rseq_event = 0;
	p->rseq_resume = 1;   /* the ids are there when the call returns */
	return 0;
}

void rseq_fork(process_t *child, const process_t *parent, uint64_t clone_flags)
{
	if (clone_flags & 0x00000100) return;   /* CLONE_VM: the area is the parent's */
	child->rseq = parent->rseq;
	child->rseq_len = parent->rseq_len;
	child->rseq_sig = parent->rseq_sig;
	child->rseq_resume = parent->rseq != NULL;
	child->rseq_event = child->rseq_resume;
}

void rseq_exec(process_t *p)
{
	p->rseq = NULL;   /* an address of the image that goes away */
	p->rseq_len = p->rseq_sig = 0;
	p->rseq_resume = p->rseq_event = 0;
}
