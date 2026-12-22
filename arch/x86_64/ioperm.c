/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── ioperm(2) and iopl(2): user port access on x86_64 ─────────────────────
 * As Linux since 5.5: a task's ports are a bitmap (a set bit denies) that the
 * CPU reads from the TSS while the task runs at ring 3, and iopl(3) is
 * emulated as every port open, not as the EFLAGS.IOPL that would also let
 * the task disable interrupts. Raising either needs CAP_SYS_RAWIO; dropping
 * does not. A fork shares the parent's bitmap (counted) and the first change
 * on either side copies it, so a fork cannot fail for it; exec keeps it, as
 * Linux's man page says ("preserved across execve"). They were ENOSYS: LTP
 * ioperm01/02, iopl01/02, and any program driving a port (a parallel-port
 * relay board, a PC speaker, flash and sensor tools) could not run.
 * ───────────────────────────────────────────────────────────────────────── */
#include <kernel/proc.h>
#include <kernel/hal.h>
#include <kernel/errno.h>
#include <kernel/capabilities.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include <kernel/sync.h>
#include <kernel/irq.h>
#include <kernel/smp.h>
#include <asm/gdt.h>
#include <asm/cpu.h>

#define IO_BITMAP_BITS (TSS_IO_BITMAP_BYTES * 8)

typedef struct io_bitmap {
	uint32_t ref;    /* tasks sharing it */
	uint32_t max;    /* bytes up to the last open port: what a switch copies */
	uint8_t  bits[TSS_IO_BITMAP_BYTES];
} io_bitmap_t;

static const uint8_t io_all_open[TSS_IO_BITMAP_BYTES];   /* iopl(3): every port */

/* what each CPU's TSS holds past the first bytes it was last given, to put
 * back to ones when a task with a shorter bitmap follows */
static uint32_t io_loaded[MAX_CPUS];

static int io_cpu(void)
{
	uint64_t c;
	__asm__ volatile("movq %%gs:32, %0" : "=r"(c));
	return c < MAX_CPUS ? (int)c : -1;
}

/* Load p's ports into this CPU's TSS, or shut them all. At a switch, and
 * after ioperm/iopl change the running task's. */
void io_bitmap_switch(process_t *p)
{
	int c = io_cpu();
	if (c < 0) return;
	io_bitmap_t *b = p ? p->io_bitmap : NULL;
	if (p && p->iopl_emul == 3) {
		tss_io_bitmap_load(io_all_open, TSS_IO_BITMAP_BYTES, io_loaded[c]);
		io_loaded[c] = TSS_IO_BITMAP_BYTES;
	} else if (b && b->max) {
		tss_io_bitmap_load(b->bits, b->max, io_loaded[c]);
		io_loaded[c] = b->max;
	} else {
		tss_io_bitmap_load(NULL, 0, 0);   /* iopb past the limit: nothing to clean */
	}
}

static void io_bitmap_put(io_bitmap_t *b)
{
	if (b && atomic_sub_fetch32((volatile uint32_t *)&b->ref, 1) == 0) kfree(b);
}

void arch_task_fork(process_t *child, const process_t *parent)
{
	io_bitmap_t *b = parent->io_bitmap;
	if (b) atomic_fetch_add32((volatile uint32_t *)&b->ref, 1);
	child->io_bitmap = b;
	child->iopl_emul = parent->iopl_emul;
	seg_fork(child, (process_t *)parent);
}

void arch_task_release(process_t *p)
{
	io_bitmap_put(p->io_bitmap);
	p->io_bitmap = NULL;
}

/* p's own bitmap to change: a new one all denied, or a copy of a shared one.
 * NULL: out of memory. */
static io_bitmap_t *io_bitmap_own(process_t *p)
{
	io_bitmap_t *b = p->io_bitmap;
	if (b && __atomic_load_n(&b->ref, __ATOMIC_ACQUIRE) == 1) return b;
	io_bitmap_t *n = kmalloc(sizeof(*n));
	if (!n) return NULL;
	if (b) memcpy(n, b, sizeof(*n));
	else { memset(n->bits, 0xff, sizeof(n->bits)); n->max = 0; }
	n->ref = 1;
	io_bitmap_put(b);
	p->io_bitmap = n;
	return n;
}

long sys_ioperm(unsigned long from, unsigned long num, int turn_on)
{
	/* Linux: a range past the last port, or none at all, is EINVAL */
	if (from + num <= from || from + num > IO_BITMAP_BITS) return -EINVAL;
	process_t *p = task_current();
	if (turn_on && !capable_task(p, CAP_SYS_RAWIO)) return -EPERM;
	if (!turn_on && !p->io_bitmap) return 0;   /* nothing was open */
	io_bitmap_t *b = io_bitmap_own(p);
	if (!b) return -ENOMEM;
	for (unsigned long i = from; i < from + num; i++) {
		if (turn_on) b->bits[i / 8] &= (uint8_t)~(1u << (i % 8));
		else         b->bits[i / 8] |= (uint8_t)(1u << (i % 8));
	}
	uint32_t m = TSS_IO_BITMAP_BYTES;
	while (m && b->bits[m - 1] == 0xff) m--;
	b->max = m;
	uint64_t f = irq_save();
	io_bitmap_switch(p);
	irq_restore(f);
	return 0;
}

long sys_iopl(unsigned int level)
{
	if (level > 3) return -EINVAL;
	process_t *p = task_current();
	if (level > p->iopl_emul && !capable_task(p, CAP_SYS_RAWIO)) return -EPERM;
	p->iopl_emul = (uint8_t)level;
	uint64_t f = irq_save();
	io_bitmap_switch(p);
	irq_restore(f);
	return 0;
}
