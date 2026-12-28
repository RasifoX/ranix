/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * virtio-gpu: the command queue.
 *
 * A command is a request, maybe a payload (a command stream, a list of pages),
 * and room for the answer. All of them are described by one table (an indirect
 * descriptor), so the queue's 256 places are 256 commands in flight, however
 * long; without that feature the table is copied into the ring.
 *
 * The host reads commands in order. It answers a plain one as soon as it has
 * read it, and one with a fence when the GPU has done everything up to it: those
 * make up the timeline (drm_fence.h).
 *
 * Nobody spins. A sender without a free command and a waiter sleep, and the
 * queue's interrupt wakes them; it is on only while somebody waits, because an
 * answer nobody waits for can be taken off the ring by the next sender or the
 * tick. The host (QEMU) looks whether its GPU has finished when it is called and
 * otherwise every 10 ms, so while somebody waits the tick calls it. Calling it
 * may take long, and then a thread does it (the doorbell, below).
 */
#include <kernel/mm/heap.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/vm.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/hal.h>
#include <kernel/proc.h>
#include <kernel/tick.h>
#include <kernel/smp.h>
#include <asm/mmu.h>
#include "vgpu.h"

#ifdef __x86_64__

#define NCMD      VIRTQ_MAX
#define NKEEP     8                        /* commands and ring places only those who cannot sleep may take */
#define BLOCK     512                      /* a command's memory: request 128, answer 128, table 16 * 16 */
#define ANSWER    128
#define WAIT_NS   5000000000ULL            /* an answer that takes longer is not coming */

vgpu_t vgpu = { .lock = SPINLOCK_INIT };

static vcmd_t       cmds[NCMD];
static vcmd_t      *free_cmds;             /* under vgpu.lock, as the rest */
static uint32_t     nfree, nplaces;        /* free commands, free ring places */
static vcmd_t      *at[VIRTQ_MAX];         /* by ring place of its first descriptor */
static uint16_t     free_place;            /* the free ones, linked through desc.next */
static int          indirect, unrung;
static uint32_t     nsleep;                /* senders waiting for a command */
static wait_queue_t room_wq = WAIT_QUEUE_INIT;

/* ── the doorbell ─────────────────────────────────────────────── */

/* Ringing it can hold this processor for milliseconds: QEMU takes the call on the
 * vCPU that made it, and that waits until QEMU's own loop has a moment, which is
 * also where the pictures are drawn. Rung by the program that draws, the guest and
 * the graphics card would work in turns. So while the host has work of ours, a
 * thread rings and the program goes on. An idle host answers at once: the caller
 * rings, unless a call has taken long in the last second (its own work, then),
 * and so it does without a second processor. */
#define CTRL      1                        /* the queues */
#define CURSOR    2
#define QUICK_NS  20000                    /* more than handing it over costs */

static wait_queue_t bell_wq = WAIT_QUEUE_INIT;
static uint32_t     bell_asked;            /* the queues the thread is to ring; under vgpu.lock */
static int          bell_on, bell_busy;
static uint64_t     slow_until;            /* kernel_ticks: a second after the last call that took long */
static uint16_t     told;                  /* commands announced so far, as the ring counts them; under vgpu.lock */

static void ring(uint32_t queues)
{
	uint64_t t = drm_now_ns();
	if (queues & CTRL) virtq_ring(&vgpu.ctrl);
	if (queues & CURSOR) virtq_ring(&vgpu.curq);
	t = drm_now_ns() - t;
	if (t > QUICK_NS) slow_until = kernel_ticks + TIMER_HZ;
	if (t > vgpu.ring_max) vgpu.ring_max = t;
	__atomic_fetch_add(&vgpu.ring_ns, t, __ATOMIC_RELAXED);
	__atomic_fetch_add(&vgpu.rings, 1, __ATOMIC_RELAXED);
}

/* under vgpu.lock, before every ring of the command queue */
static void announce(void)
{
	told = virtq_offered(&vgpu.ctrl);
	unrung = 0;
}

/* under vgpu.lock: something announced has no answer yet */
static int host_works(void) { return (int16_t)(told - virtq_finished(&vgpu.ctrl)) > 0; }

static void bell_thread(void)
{
	process_t *me = task_current();
	me->rt_priority = 50;              /* the card has nothing to do until it has rung */
	me->sched_policy = SCHED_FIFO;
	bell_on = 1;                       /* from here on: at probe nothing else runs yet */
	for (;;) {
		uint64_t f = spin_lock_irq(&vgpu.lock);
		bell_busy = 0;
		while (!bell_asked) {
			sleep_on_locked(&bell_wq, &vgpu.lock, f);
			f = spin_lock_irq(&vgpu.lock);
		}
		uint32_t q = bell_asked;
		bell_asked = 0;
		bell_busy = 1;             /* what is asked from now on it finds when it is back */
		if (q & CTRL) announce();
		vgpu.handed++;
		spin_unlock_irq(&vgpu.lock, f);
		ring(q);
	}
}

/* any context, no lock held */
static void call_host(uint32_t queues)
{
	uint64_t f = spin_lock_irq(&vgpu.lock);
	int here = !bell_on || smp_ncpus == 1 || (!host_works() && kernel_ticks >= slow_until), wake = 0;
	if (!here) { wake = !bell_busy && !bell_asked; bell_asked |= queues; }
	else if (queues & CTRL) announce();
	spin_unlock_irq(&vgpu.lock, f);
	if (here) ring(queues);
	else if (wake) wake_up(&bell_wq);
}

void vgpu_ring(void) { if (__atomic_load_n(&unrung, __ATOMIC_ACQUIRE)) call_host(CTRL); }
void vgpu_ring_cursor(void) { call_host(CURSOR); }

void vgpu_ring_now(void)
{
	uint64_t f = spin_lock_irq(&vgpu.lock);
	announce();
	spin_unlock_irq(&vgpu.lock, f);
	ring(CTRL);
}

/* ── interrupts only while somebody waits ─────────────────────── */

static int waited_for(void) { return vgpu.want > vgpu.tl.done || vgpu.expected || nsleep; }

static void hear(void)                     /* under vgpu.lock, after one of these went up */
{
	if (vgpu.vp.irq) virtq_irq(&vgpu.ctrl, 1);
}

void vgpu_expect(int n)
{
	uint64_t f = spin_lock_irq(&vgpu.lock);
	vgpu.expected += (uint32_t)n;
	if (n > 0) hear();
	spin_unlock_irq(&vgpu.lock, f);
}

/* somebody waits for the fence f */
static void want(drm_fence_t *f)
{
	uint64_t fl = spin_lock_irq(&vgpu.lock);
	if (drm_fence_ctx(f) == vgpu.tl.ctx && f->seq > vgpu.want) vgpu.want = f->seq;
	hear();
	spin_unlock_irq(&vgpu.lock, fl);
	vgpu_reap();                       /* what ended before the interrupt was on */
	if (!drm_fence_done(f)) call_host(CTRL);   /* have it look now */
}

static const drm_fence_ops_t fence_ops = { .driver = "virtio_gpu", .timeline = "controlq", .want = want };

drm_fence_t *vgpu_fence(void) { return drm_fence_new(&fence_ops); }

/* ── commands ─────────────────────────────────────────────────── */

vcmd_t *vgpu_get(int now)
{
	uint64_t end = drm_now_ns() + WAIT_NS;
	for (;;) {
		uint64_t f = spin_lock_irq(&vgpu.lock);
		if (nfree > (now ? 0u : NKEEP)) {
			vcmd_t *c = free_cmds;
			free_cmds = c->next;
			nfree--;
			spin_unlock_irq(&vgpu.lock, f);
			memset(c->req, 0, BLOCK);
			c->resp = (hdr_t *)(c->req + VCMD_REQ);
			c->resp_len = ANSWER;
			c->tab = (virtq_desc_t *)(c->req + VCMD_REQ + ANSWER);
			c->tab_dma = c->dma + VCMD_REQ + ANSWER;
			c->ntab = 1;               /* the request */
			c->now = now != 0;
			c->big_tab = 0;
			c->fence = NULL;
			c->done = NULL;
			c->arg = NULL;
			return c;
		}
		if (now || drm_now_ns() > end) {
			vgpu.errors++;
			spin_unlock_irq(&vgpu.lock, f);
			return NULL;
		}
		nsleep++;
		hear();
		spin_unlock_irq(&vgpu.lock, f);
		vgpu_ring();                       /* the commands in our way may not have been announced yet */
		vgpu_reap();
		f = spin_lock_irq(&vgpu.lock);
		if (nfree <= NKEEP) {
			sleep_on_locked_until(&room_wq, &vgpu.lock, f, kernel_ticks + 2 + TIMER_HZ / 20);
			f = spin_lock_irq(&vgpu.lock);
		}
		nsleep--;
		spin_unlock_irq(&vgpu.lock, f);
	}
}

static void pages_free(const virtq_desc_t *d, uint32_t n, uint64_t table)
{
	for (uint32_t i = 0; i < n; i++)
		if (!(d[i].flags & VIRTQ_DESC_F_WRITE)) buddy_free(d[i].addr, 0);
	if (table) buddy_free(table, 0);
}

void vgpu_put(vcmd_t *c)
{
	pages_free(c->tab + 1, c->ntab - 1, c->big_tab);
	uint64_t f = spin_lock_irq(&vgpu.lock);
	c->next = free_cmds;
	free_cmds = c;
	nfree++;
	spin_unlock_irq(&vgpu.lock, f);
}

static uint32_t max_segs(void) { return indirect ? VIRTQ_MAX : vgpu.ctrl.size - 2u * NKEEP; }

void *vgpu_page(vcmd_t *c, uint32_t len)
{
	if (c->ntab + 2 > max_segs()) return NULL;
	if (c->ntab + 2 > VCMD_SEGS && !c->big_tab) {      /* this one and the answer: a table of its own */
		void *t = buddy_alloc(0);
		if (!t) return NULL;
		memcpy((void *)PHYS_TO_VIRT(t), c->tab, c->ntab * sizeof(*c->tab));
		c->big_tab = c->tab_dma = (uint64_t)t;
		c->tab = (virtq_desc_t *)PHYS_TO_VIRT(t);
	}
	void *p = buddy_alloc(0);
	if (!p) return NULL;                               /* what is there goes with vgpu_put */
	c->tab[c->ntab++] = (virtq_desc_t){ (uint64_t)p, len, 0, 0 };
	return (void *)PHYS_TO_VIRT(p);
}

static virtq_desc_t *payload_tab(vpayload_t *p) { return p->table ? (virtq_desc_t *)PHYS_TO_VIRT(p->table) + 1 : p->few; }

int vgpu_payload_read(vpayload_t *p, uint64_t src, uint32_t len)
{
	uint32_t n = (uint32_t)(((uint64_t)len + 4095) / 4096);
	p->n = 0;
	p->table = 0;
	if (n + 2 > max_segs()) return -ENOMEM_;
	if (n + 2 > VCMD_SEGS && !(p->table = (uint64_t)buddy_alloc(0))) return -ENOMEM_;   /* the command's whole table: request, these, answer */
	for (uint32_t off = 0; off < len; off += 4096) {
		uint32_t l = len - off < 4096 ? len - off : 4096;
		void *to = buddy_alloc(0);
		if (!to) return -ENOMEM_;
		payload_tab(p)[p->n++] = (virtq_desc_t){ (uint64_t)to, l, 0, 0 };
		if (copy_from_user((void *)PHYS_TO_VIRT(to), (void *)(uintptr_t)(src + off), l)) return -EFAULT_;
	}
	return 0;
}

void vgpu_payload_free(vpayload_t *p)
{
	pages_free(payload_tab(p), p->n, p->table);
	p->n = 0;
	p->table = 0;
}

void vgpu_payload_add(vcmd_t *c, vpayload_t *p)
{
	if (p->table) {
		c->big_tab = c->tab_dma = p->table;
		c->tab = (virtq_desc_t *)PHYS_TO_VIRT(p->table);
	} else memcpy(c->tab + 1, p->few, p->n * sizeof(*c->tab));
	c->ntab = 1 + p->n;
	p->n = 0;
	p->table = 0;
}

/* under vgpu.lock: ring places for c's table, -1 when too few are free */
static int place(vcmd_t *c)
{
	virtq_desc_t *d = vgpu.ctrl.desc;
	uint32_t n = indirect ? 1 : c->ntab;
	if (nplaces < n + (c->now ? 0 : 2 * NKEEP) && !(indirect && nplaces)) return -1;
	c->head = free_place;
	c->ndesc = (uint16_t)n;
	nplaces -= n;
	if (indirect) {
		free_place = d[c->head].next;
		d[c->head] = (virtq_desc_t){ c->tab_dma, c->ntab * (uint32_t)sizeof(*d), VIRTQ_DESC_F_INDIRECT, 0 };
		return 0;
	}
	uint16_t p = c->head;
	for (uint32_t i = 0; i < n; i++) {
		uint16_t next = d[p].next;
		d[p] = c->tab[i];
		d[p].next = next;              /* the free list's order is the chain's */
		p = next;
	}
	free_place = p;
	return 0;
}

static void unplace(vcmd_t *c)
{
	virtq_desc_t *d = vgpu.ctrl.desc;
	uint16_t last = c->head;
	for (uint32_t i = 1; i < c->ndesc; i++) last = d[last].next;
	d[last].next = free_place;
	free_place = c->head;
	nplaces += c->ndesc;
}

int vgpu_send(vcmd_t *c, uint32_t req_len, drm_fence_t *fence)
{
	c->req_len = req_len;
	uint64_t answer = c->resp == (hdr_t *)(c->req + VCMD_REQ) ? c->dma + VCMD_REQ : VIRT_TO_PHYS(c->resp);
	c->tab[0] = (virtq_desc_t){ c->dma, req_len, 0, 0 };
	c->tab[c->ntab++] = (virtq_desc_t){ answer, c->resp_len, VIRTQ_DESC_F_WRITE, 0 };
	for (uint32_t i = 0; i + 1 < c->ntab; i++) {
		c->tab[i].flags |= VIRTQ_DESC_F_NEXT;
		c->tab[i].next = (uint16_t)(i + 1);
	}
	for (;;) {
		uint64_t f = spin_lock_irq(&vgpu.lock);
		if (place(c) == 0) {
			if (fence) {               /* its number is the order in the ring */
				hdr_t *h = (hdr_t *)c->req;
				drm_timeline_add(&vgpu.tl, fence);
				c->fence = drm_fence_get(fence);
				h->flags |= VGPU_FLAG_FENCE;
				h->fence = fence->seq;
			}
			at[c->head] = c;
			virtq_add(&vgpu.ctrl, c->head);
			unrung = 1;
			vgpu.sent++;
			spin_unlock_irq(&vgpu.lock, f);
			return 0;
		}
		if (c->now) vgpu.errors++;
		spin_unlock_irq(&vgpu.lock, f);    /* only without indirect descriptors: long commands fill the ring */
		if (c->now) { vgpu_put(c); return -EBUSY_; }
		vgpu_ring();
		vgpu_reap();
		task_sleep_until(kernel_ticks + 1);
	}
}

/* ── answers ──────────────────────────────────────────────────── */

void vgpu_reap(void)
{
	if (!virtq_pending(&vgpu.ctrl) && !virtq_pending(&vgpu.curq)) return;
	vcmd_t *fin = NULL, **tail = &fin;
	uint64_t ended = 0;
	uint16_t head;
	uint64_t f = spin_lock_irq(&vgpu.lock);
	while (virtq_pop(&vgpu.ctrl, &head, NULL)) {
		vcmd_t *c = at[head];
		if (!c) continue;              /* a place nothing was sent from: the device's error */
		at[head] = NULL;
		unplace(c);
		if (c->resp->type >= RESP_ERR) {
			vgpu.errors++;
			vgpu.last_err = c->resp->type;
			vgpu.last_err_cmd = ((hdr_t *)c->req)->type;
		} else if (c->fence && c->fence->seq > ended) ended = c->fence->seq;
		*tail = c;
		tail = &c->next;
		c->next = NULL;
	}
	while (virtq_pop(&vgpu.curq, &head, NULL))
		if (head < NCUR) vgpu.cbusy[head] = 0;
	spin_unlock_irq(&vgpu.lock, f);

	/* a refused command is answered at once: it alone has ended, not those before it */
	for (vcmd_t *c = fin; c; c = c->next)
		if (c->fence && c->resp->type >= RESP_ERR) drm_fence_signal(c->fence, -EIO_);
	drm_timeline_done(&vgpu.tl, ended, 0);
	for (vcmd_t *c = fin, *n; c; c = n) {
		n = c->next;
		drm_fence_put(c->fence);
		c->fence = NULL;
		if (c->done) c->done(c);
		vgpu_put(c);
	}
	f = spin_lock_irq(&vgpu.lock);
	if (vgpu.vp.irq && !waited_for()) virtq_irq(&vgpu.ctrl, 0);
	int room = nsleep && nfree > NKEEP;
	spin_unlock_irq(&vgpu.lock, f);
	if (room) wake_up(&room_wq);
}

static void vgpu_irq(void)
{
	vgpu.irqs++;
	vgpu_reap();
}

/* 1 ms, interrupt context */
void vgpu_tick(void)
{
	vgpu_reap();
	if (unrung) { vgpu_ring(); return; }       /* sent, and left for whoever calls the host next */
	int open = vgpu.tl.last > vgpu.tl.done, waited = vgpu.want > vgpu.tl.done;
	if (waited || ((open || vgpu.expected) && !(kernel_ticks & 3))) call_host(CTRL);
}

/* ── a command with an answer to wait for ─────────────────────── */

typedef struct { spinlock_t lock; wait_queue_t wq; int done, r; void *to; uint32_t len; } call_t;

static spinlock_t call_lock = SPINLOCK_INIT;   /* c->arg against a caller that gives up */

static void call_done(vcmd_t *c)
{
	uint64_t f = spin_lock_irq(&call_lock);
	call_t *w = c->arg;
	if (w) {
		w->r = c->resp->type >= RESP_ERR || !c->resp->type ? -EIO_ : 0;
		if (w->to) memcpy(w->to, c->resp, w->len);
		w->done = 1;
		wake_up(&w->wq);
	}
	spin_unlock_irq(&call_lock, f);
	if (c->resp != (hdr_t *)(c->req + VCMD_REQ)) buddy_free(VIRT_TO_PHYS(c->resp), 0);
}

int vgpu_call(vcmd_t *c, uint32_t req_len, void *resp, uint32_t resp_len)
{
	call_t w = { .wq = WAIT_QUEUE_INIT, .to = resp, .len = resp_len };
	if (resp_len > ANSWER) {
		void *p = resp_len <= 4096 ? buddy_alloc(0) : NULL;
		if (!p) { vgpu_put(c); return -ENOMEM_; }
		c->resp = (hdr_t *)PHYS_TO_VIRT(p);
		memset(c->resp, 0, 4096);
		c->resp_len = resp_len;
	}
	uint32_t type = ((hdr_t *)c->req)->type;
	c->done = call_done;
	c->arg = &w;
	vgpu_expect(1);
	vgpu_send(c, req_len, NULL);
	vgpu_ring();
	uint64_t end = drm_now_ns() + WAIT_NS;
	int boot = !task_current() || task_current()->pid == 0;    /* at probe there is nothing else to run */
	uint64_t f = spin_lock_irq(&call_lock);
	while (!w.done && drm_now_ns() < end) {
		if (boot) {
			spin_unlock_irq(&call_lock, f);
			vgpu_reap();
			cpu_relax();
		} else {
			sleep_on_locked_until(&w.wq, &call_lock, f, kernel_ticks + 2 + TIMER_HZ / 20);
		}
		f = spin_lock_irq(&call_lock);
	}
	if (!w.done) { c->arg = NULL; w.r = -ETIME_; }             /* the host may still answer: c stays its own */
	spin_unlock_irq(&call_lock, f);
	vgpu_expect(-1);
	if (w.r == -ETIME_) kprintf(KERN_ERR "virtio_gpu: command %x got no answer\n", type);
	return w.r;
}

/* ── at probe ─────────────────────────────────────────────────── */

int vgpu_queues(void)
{
	int ord = 0;
	while ((4096u << ord) < NCMD * BLOCK) ord++;
	void *p = buddy_alloc(ord), *c = buddy_alloc(0);
	if (!p || !c) return -1;
	vgpu.cbuf_phys = (uint64_t)c;
	vgpu.cbuf = (uint8_t *)PHYS_TO_VIRT(c);
	memset(vgpu.cbuf, 0, 4096);
	indirect = (vgpu.vp.features & VIRTIO_F_INDIRECT_DESC) != 0;
	drm_timeline_init(&vgpu.tl);
	if (vgpu.virgl) {                              /* the few commands of a 2D display need neither */
		proc_create("virtio_gpu", bell_thread);    /* if not, every caller rings */
		virtio_pci_irq(&vgpu.vp, vgpu_irq, "virtio_gpu");   /* if not, the tick takes the answers */
	}
	if (virtio_pci_queue(&vgpu.vp, 0, VIRTQ_MAX, &vgpu.ctrl) || virtio_pci_queue(&vgpu.vp, 1, NCUR, &vgpu.curq)) return -1;
	if (vgpu.ctrl.size < 4 * NKEEP || vgpu.curq.size != NCUR) return -1;
	nplaces = vgpu.ctrl.size;
	for (uint32_t i = 0; i < nplaces; i++) vgpu.ctrl.desc[i].next = (uint16_t)(i + 1);
	uint32_t n = indirect ? nplaces : nplaces / 2;     /* a command takes a place, or two and more */
	for (uint32_t i = 0; i < n; i++) {
		cmds[i].dma = (uint64_t)p + (uint64_t)i * BLOCK;
		cmds[i].req = (uint8_t *)PHYS_TO_VIRT(cmds[i].dma);
		cmds[i].next = free_cmds;
		free_cmds = &cmds[i];
	}
	nfree = n;
	return 0;
}

#endif
