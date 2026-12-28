/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Memory that lockless readers may still see (include/kernel/look.h).
 *
 * There is a generation. A CPU notes the one it reads whenever it is outside a look:
 * at a task switch (the kernel is not preemptible and a look does not sleep) and at a
 * tick that did not land in one. The generation moves on from g once every CPU has
 * noted g, or stands idle. What is retired reads the generation g after it has left
 * its structure; when g + 2 is there each CPU has been outside after g + 1 began, and
 * so after the retirement: no look that could have found it goes on. */
#include <kernel/look.h>
#include <kernel/smp.h>
#include <kernel/irq.h>
#include <kernel/percpu.h>
#include <kernel/mm/heap.h>
#include <asm/arch.h>

#define LOOK_BATCH 64   /* freed in one tick at most; and how often a retirement tries to move on */

typedef struct { void *head; uint32_t gen; } waiting_t;
typedef struct {
	uint32_t  seen;     /* the generation this CPU was last outside a look in */
	uint32_t  added;
	waiting_t w[4];     /* what this CPU retired, by generation modulo 4: 2^32 is a multiple of that */
} __attribute__((aligned(64))) look_cpu_t;

static DEFINE_PER_CPU(look_cpu_t, look_cpu);
static uint32_t look_gen __attribute__((aligned(64)));

void look_switched(void)
{
	look_cpu_t *c = this_cpu_ptr(&look_cpu);
	uint32_t g = __atomic_load_n(&look_gen, __ATOMIC_ACQUIRE);
	if (c->seen != g) __atomic_store_n(&c->seen, g, __ATOMIC_RELEASE);
}

/* An idle CPU's next task starts behind schedule()'s full barrier, so its looks find
 * what is retired by now gone. */
static void look_move_on(void)
{
	uint32_t g = __atomic_load_n(&look_gen, __ATOMIC_ACQUIRE);
	for (int i = 0; i < smp_ncpus; i++) {
		cpu_context_t *c = all_cpus[i];
		if (!c || !c->online || !percpu_present(i)) continue;
		if (__atomic_load_n(&per_cpu(look_cpu, i).seen, __ATOMIC_ACQUIRE) == g) continue;
		if (cpu_busy(c)) return;
	}
	__atomic_compare_exchange_n(&look_gen, &g, g + 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
}

/* Free up to max of this CPU's whose time has come */
static void look_free(int max)
{
	for (int i = 0; i < 4; i++) {
		for (;;) {
			uint64_t f = irq_save();
			waiting_t *w = &this_cpu_ptr(&look_cpu)->w[i];
			void *p = w->head;
			if (p && __atomic_load_n(&look_gen, __ATOMIC_ACQUIRE) - w->gen >= 2 && max-- > 0) w->head = *(void **)p;
			else p = NULL;
			irq_restore(f);
			if (!p) break;
			kfree(p);
		}
	}
}

void kfree_after_looks(void *p)
{
	if (!p) return;
	smp_mb();   /* out of its structure, then the generation */
	uint64_t f = irq_save();
	look_cpu_t *c = this_cpu_ptr(&look_cpu);
	uint32_t g = __atomic_load_n(&look_gen, __ATOMIC_ACQUIRE);
	waiting_t *w = &c->w[g & 3];
	void *ripe = w->gen == g ? NULL : w->head;   /* of g - 4 or before */
	*(void **)p = ripe ? NULL : w->head;
	w->head = p;
	w->gen = g;
	int often = ++c->added % LOOK_BATCH == 0;
	irq_restore(f);
	while (ripe) {
		void *next = *(void **)ripe;
		kfree(ripe);
		ripe = next;
	}
	if (!often) return;
	look_move_on();
	look_free(4 * LOOK_BATCH);
}

void look_tick(void)
{
	look_cpu_t *c = this_cpu_ptr(&look_cpu);
	if (!task_current() || !__atomic_load_n(&task_current()->looking, __ATOMIC_RELAXED)) look_switched();
	if (!c->w[0].head && !c->w[1].head && !c->w[2].head && !c->w[3].head) return;
	look_move_on();
	look_free(LOOK_BATCH);
}
