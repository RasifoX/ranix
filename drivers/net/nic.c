/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── network drivers that run on either side of the wall ─────────────────────
 * The kernel's half of a driver written to drivers/net/nic.h: the ring of
 * packets, the pool they lie in, the network device in front of them, and the
 * PCI function behind. The driver itself is a domain (kernel/domain.c), placed
 * outside the kernel or in it; whoever has work for it runs it, and nothing here
 * depends on where. The network device is the one the system knew before:
 * addresses, routes and sockets do not notice when its driver moves, stops or
 * starts again.
 *
 * A packet is copied into the pool to be sent and out of it when received. The
 * driver can change what lies there at any time, so what the kernel looks at is
 * its own copy, and what the driver writes on the ring is checked before use.
 *
 * What is under way is counted in nic_t, by the kernel alone. A driver ends
 * because it is moved, breaks a rule outside, says what cannot be, or sends
 * nothing any more. Another then starts in one way, whatever it was: from those
 * counts, and from the device's own rings, where what the device did last still
 * stands (ring_ready, and take_over in drivers/net/vnet.c).
 *
 * Sending only queues: tx() may be called with locks held, where nobody can go
 * into a domain. The driver runs when the sender has let go of them
 * (net_tx_flush), once for all it queued. What the ring has no room for, as
 * while no driver is there, waits in a list behind it.
 * ───────────────────────────────────────────────────────────────────────── */
#include <kernel/net/net.h>
#include <kernel/domain.h>
#include <kernel/errno.h>
#include <kernel/irq.h>
#include <kernel/kprintf.h>
#include <kernel/lib/string.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/mmu.h>
#include <kernel/mm/vm.h>
#include <kernel/pci.h>
#include <kernel/proc.h>
#include <kernel/time.h>
#include <drivers/net/vnet.h>
#include <drivers/net/virtio_net.h>
#include <drivers/virtio/virtio_pci.h>

#define NTX          256
#define NRX          256
#define MEM_BYTES    32768        /* the device's own rings: two queues of 256 take 13 KB */
#define FRAME_MAX    1514
#define NLATE        1024         /* packets that wait for room on the ring, at most */
#define ROUNDS       8            /* runs in a row for what others keep queueing; then it is the net thread's */
#define FULL_NS      2000000ULL   /* full queues are waited on this long, then the packet is dropped */
#define LOOK_NS      10000ULL     /* between two looks at what the device has sent meanwhile: it needs about 1 us for one */
#define STANDS_NS    100000000ULL    /* packets wait and none is sent for this long: the driver is started again. Twice as */
#define STANDS_MAX   8000000000ULL   /* long each time that did not help, up to this: a peer may hold a device back */

typedef struct nic {
	netdev_t    *dev;
	domain_t    *d;               /* the driver: where it runs, and whether it does */
	nic_env_t    env;             /* placed in the kernel: what it was given, and its state */
	vnet_t       drv;
	spinlock_t   tx_lock;         /* tx_head, tx_tail, the transmit slots and the late ones */
	spinlock_t   rx_lock;         /* rx_tail: taking packets off the ring, and starting it anew */
	nic_ring_t  *ring;
	uint8_t     *pool;
	/* given to send, and of them known to be sent; received and taken off the
	 * ring. The ring holds what the driver is told and what it says. */
	uint32_t     tx_head, tx_tail, rx_tail;
	uint32_t     nlate;
	skb_t       *late, **late_end;        /* packets the ring had no room for, the oldest first */
	volatile uint32_t poll_next;          /* the net thread waits for the driver: senders leave it to that one */
	uint32_t     still_tail;              /* tx_tail when it was last seen to move, or nothing waited; and when */
	uint64_t     still_ns, stands_ns;     /* ... and how long it may stand from then on */
	uint8_t      bus, devn, fn;
	uint8_t      loaded;                  /* its driver came from a file: outside is the only place it has */
	virtio_pci_t vp;
} nic_t;

/* ── running the driver ───────────────────────────────────── */

static long nic_dma_on(void *cookie)
{
	nic_t *n = cookie;
	pci_write16(n->bus, n->devn, n->fn, PCI_COMMAND,
	            (uint16_t)(pci_read16(n->bus, n->devn, n->fn, PCI_COMMAND) | PCI_CMD_MASTER));
	return 0;
}

static void nic_dma_off(nic_t *n)
{
	pci_write16(n->bus, n->devn, n->fn, PCI_COMMAND,
	            (uint16_t)(pci_read16(n->bus, n->devn, n->fn, PCI_COMMAND) & ~PCI_CMD_MASTER));
	(void)pci_read16(n->bus, n->devn, n->fn, PCI_COMMAND);   /* the write has arrived */
}

/* The driver as the kernel has it built in: the operations of domain/virtio_net.c */
static long nic_inside(void *priv, uint32_t op, uint64_t arg)
{
	nic_t *n = priv;
	switch (op) {
	case DOM_OP_INIT: return vnet_start(&n->drv, &n->env);
	case NIC_OP_RUN:  return vnet_run(&n->drv, (uint32_t)arg);
	case DOM_OP_LIE:  return vnet_lie(&n->drv, (uint32_t)arg);
	}
	return -ENOSYS;
}

/* What the driver says is sent, into the kernel's own count. It only goes up,
 * and not past what the driver says the device was handed, nor that past what it
 * was given; 0 when it says anything else. Under tx_lock. */
static int tx_settle(nic_t *n)
{
	uint32_t tail = __atomic_load_n(&n->ring->tx_tail, __ATOMIC_ACQUIRE) - n->tx_tail;
	uint32_t given = __atomic_load_n(&n->ring->tx_given, __ATOMIC_ACQUIRE) - n->tx_tail;
	if (tail > given || given > n->tx_head - n->tx_tail) return 0;
	n->tx_tail += tail;
	return 1;
}

/* A packet onto the ring, which has room for it. Under tx_lock. */
static void tx_put(nic_t *n, const skb_t *skb)
{
	uint32_t slot = n->tx_head & (NTX - 1);
	memcpy(n->pool + slot * NIC_SLOT + NIC_TX_OFF, skb->data, skb->len);
	n->ring->tx_len[slot] = skb->len;
	__atomic_store_n(&n->tx_head, n->tx_head + 1, __ATOMIC_RELEASE);
	__atomic_store_n(&n->ring->tx_head, n->tx_head, __ATOMIC_RELEASE);
}

/* Late ones onto the ring, as many as it has room for. Under tx_lock; the
 * packets to free afterwards. */
static skb_t *tx_late(nic_t *n)
{
	skb_t *done = NULL;
	while (n->late && n->tx_head - n->tx_tail < NTX) {
		skb_t *s = n->late;
		n->late = s->next;
		if (!n->late) n->late_end = &n->late;
		n->nlate--;
		tx_put(n, s);
		s->next = done;
		done = s;
	}
	return done;
}

/* One run of the driver. -EBUSY: someone is running it and looks again
 * afterwards; -EDEADLK: not from here; another error: it is not there now.
 * *more: it wants another run. */
static int nic_enter(nic_t *n, uint32_t what, int64_t *more)
{
	*more = 0;
	int r = domain_call(n->d, NIC_OP_RUN, what, more);
	/* Whoever queued a packet and found the driver busy has left it to this
	 * task: the look at tx_head that follows must not come before the port was
	 * seen free. */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (r) return r;
	uint64_t f = spin_lock_irq(&n->tx_lock);
	int ok = tx_settle(n);
	skb_t *done = ok ? tx_late(n) : NULL;
	spin_unlock_irq(&n->tx_lock, f);
	while (done) { skb_t *next = done->next; skb_free(done); done = next; }
	if (ok) return 0;
	domain_reject(n->d, "send counter");
	return -ENODEV;
}

static uint32_t tx_queued(nic_t *n) { return __atomic_load_n(&n->tx_head, __ATOMIC_ACQUIRE); }

static void pause_ns(uint64_t ns)
{
	uint64_t end = mono_ns() + ns;
	while (mono_ns() < end) cpu_relax();
}

/* What tx() queued, to the device. Who sends faster than the device does waits
 * here, holding no lock, until half the ring is free: tx() cannot wait. The net
 * thread's run, when it is waiting for one, sends them too, and what comes in
 * would be lost if senders took the driver from it again and again. */
static int nic_flush(netdev_t *dev)
{
	nic_t *n = dev->nic;
	int64_t more;
	uint64_t give_up = 0;
	for (int i = 0; i < ROUNDS; ) {
		uint32_t head = tx_queued(n);
		__atomic_thread_fence(__ATOMIC_SEQ_CST);     /* what was queued, before the look at who sends it */
		int r = n->poll_next ? -EBUSY : nic_enter(n, NIC_RUN_TX, &more);
		if (r == -EBUSY) return 0;
		if (r == -EDEADLK) break;       /* not from this deep: the net thread's */
		if (r) return r;                /* the ring keeps them for the next instance */
		if (head - __atomic_load_n(&n->tx_tail, __ATOMIC_ACQUIRE) > NTX / 2 || __atomic_load_n(&n->nlate, __ATOMIC_RELAXED)) {
			uint64_t now = mono_ns();
			if (!give_up) give_up = now + FULL_NS;
			if (now < give_up) { pause_ns(LOOK_NS); continue; }
		}
		if (tx_queued(n) == head) return 0;
		i++;
	}
	net_rx_wake();
	return 0;
}

/* ── the network device ───────────────────────────────────── */

/* Room for one more packet? Under tx_lock. */
static int tx_room(nic_t *n)
{
	if (n->tx_head - n->tx_tail >= NTX) tx_settle(n);   /* nonsense there is found at the next run */
	return n->tx_head - n->tx_tail < NTX;
}

static int nic_tx(netdev_t *dev, skb_t *skb)
{
	nic_t *n = dev->nic;
	if (skb->len > FRAME_MAX) { skb_free(skb); return -1; }
	uint64_t give_up = 0;
	for (;;) {
		uint64_t f = spin_lock_irq(&n->tx_lock);
		int now_on = !n->late && tx_room(n), waits = !now_on && n->nlate < NLATE;
		if (now_on) tx_put(n, skb);
		if (waits) {
			skb->next = NULL;
			*n->late_end = skb;
			n->late_end = &skb->next;
			n->nlate++;
		}
		spin_unlock_irq(&n->tx_lock, f);
		if (now_on) skb_free(skb);
		if (now_on || waits) return 0;
		/* full: what was sent is collected by a run; from here, if one is possible */
		uint64_t now = mono_ns();
		if (!give_up) give_up = now + FULL_NS;
		if (now > give_up || !domain_enterable()) break;
		if (nic_flush(dev)) break;
		cpu_relax();
	}
	skb_free(skb);
	return -1;
}

/* Received packets off the ring and up, under rx_lock. NULL, or what about the
 * ring cannot be; how many in *got. */
static const char *rx_take(nic_t *n, uint32_t *got)
{
	uint32_t head = __atomic_load_n(&n->ring->rx_head, __ATOMIC_ACQUIRE), first = n->rx_tail;
	if (head - n->rx_tail > NRX) return "receive counter";
	for (; n->rx_tail != head; n->rx_tail++) {
		volatile const typeof(n->ring->rx[0]) *e = &n->ring->rx[n->rx_tail & (NRX - 1)];
		uint32_t slot = e->slot, off = e->off, len = e->len;    /* once each: it may be changed meanwhile */
		if (slot >= NRX || off + len > NIC_SLOT) return "received packet";
		if (len > SKB_DATA_MAX) len = SKB_DATA_MAX;
		skb_t *skb = len ? skb_alloc() : NULL;       /* 0: the device said what cannot be */
		if (!skb) { netdev_rx_drop(n->dev); continue; }
		memcpy(skb->data, n->pool + (NTX + slot) * NIC_SLOT + off, len);
		skb->len = (uint16_t)len;
		netdev_rx_enqueue(n->dev, skb);
	}
	__atomic_store_n(&n->ring->rx_tail, n->rx_tail, __ATOMIC_RELEASE);
	*got += n->rx_tail - first;
	return NULL;
}

static void nic_drain(nic_t *n, uint32_t *got)
{
	spin_lock(&n->rx_lock);
	const char *bad = rx_take(n, got);
	spin_unlock(&n->rx_lock);
	if (bad) domain_reject(n->d, bad);   /* nothing it says is believed any more */
}

/* Do packets wait, and has none been sent for too long? A driver can be wrong
 * about where it stands without breaking any rule, and a device can miss a
 * doorbell; starting again helps against both and costs nothing but time. */
static int tx_stands(nic_t *n)
{
	uint64_t now = mono_ns();
	uint32_t tail = __atomic_load_n(&n->tx_tail, __ATOMIC_ACQUIRE);
	if (tail == n->still_tail && tail != tx_queued(n)) {
		if (now - n->still_ns <= n->stands_ns) return 0;
		if (n->stands_ns < STANDS_MAX) n->stands_ns *= 2;
		return 1;
	}
	n->stands_ns = STANDS_NS;
	n->still_tail = tail;
	n->still_ns = now;
	return 0;
}

/* From the net thread, which looks every 10 ms at least: what came in, and what
 * waits to go out */
static void nic_poll(netdev_t *dev)
{
	nic_t *n = dev->nic;
	if (!domain_enterable()) return;     /* the idle loop looks too; the thread is woken by the interrupt */
	if (tx_stands(n)) { domain_reject(n->d, "sends nothing"); return; }
	int64_t more = 1;
	uint32_t got = 0;
	for (int i = 0; more && i < ROUNDS; i++) {
		uint32_t head = tx_queued(n);
		int r;
		n->poll_next = 1;
		while ((r = nic_enter(n, NIC_RUN_TX | NIC_RUN_RX, &more)) == -EBUSY) cpu_relax();
		n->poll_next = 0;
		__atomic_thread_fence(__ATOMIC_SEQ_CST);     /* and only then the look for more to send */
		if (r) return;
		nic_drain(n, &got);
		/* slots taken off the ring go back to the device at a run: soon
		 * enough with the next one, unless they become many */
		if (got > NRX / 4) { more = 1; got = 0; }
		if (tx_queued(n) != head) more = 1;
	}
	if (more) net_rx_wake();
}

static void nic_irq(void) { net_rx_wake(); }   /* MSI-X: nothing to acknowledge */

/* ── moving ───────────────────────────────────────────────── */

/* Before a driver starts, wherever it runs and whatever ended the one before:
 * nobody runs one now, and the device reaches no memory. What the last one said
 * is taken, and what it left for the next is made to fit the kernel's counts.
 * When some of it cannot be, none of it is gone on from (live): all that was not
 * reported sent is sent again, and what the device had received is lost, as on a
 * wire. */
static void ring_ready(nic_t *n)
{
	nic_ring_t *r = n->ring;
	uint32_t got = 0;
	uint64_t f = spin_lock_irq(&n->tx_lock);
	int ok = tx_settle(n);
	r->tx_head = n->tx_head;
	r->tx_tail = n->tx_tail;
	if (!ok) r->tx_given = n->tx_head;
	n->still_tail = n->tx_tail;
	n->still_ns = mono_ns();
	spin_unlock_irq(&n->tx_lock, f);
	spin_lock(&n->rx_lock);
	if (rx_take(n, &got)) ok = 0;
	r->rx_head = r->rx_tail = n->rx_tail;
	spin_unlock(&n->rx_lock);
	if (!ok) r->live = 0;
	r->ntx = NTX;
	r->nrx = NRX;
	r->notify_mul = n->vp.notify_mul;
}

/* The device's owner, around a start (kernel/domain.h) */
static void nic_quiet(void *priv) { nic_dma_off(priv); ring_ready(priv); }
static void nic_up(void *priv)    { (void)priv; net_rx_wake(); }   /* frames were queued meanwhile */

/* Where everything stands, for whoever asks why nothing moves: what the kernel
 * counts, and what the driver last said of the device's two queues */
static void nic_show(void *priv, kout_t *o)
{
	const nic_t *n = priv;
	const nic_ring_t *r = n->ring;
	const struct { const char *name; uint64_t v; } f[] = {
		{ "  send given=", n->tx_head }, { " device=", r->tx_given }, { " sent=", n->tx_tail }, { " late=", n->nlate },
		{ " again=", r->again }, { " again_bytes=", r->again_bytes },
		{ "\n  receive ring=", r->rx_head }, { " taken=", n->rx_tail }, { " refused=", r->bad },
		{ "\n  queues tx=", r->note[0] }, { "/", r->note[1] }, { " rx=", r->note[2] }, { "/", r->note[3] },
	};
	for (size_t i = 0; i < sizeof f / sizeof f[0]; i++) { kout_s(o, f[i].name); kout_u(o, f[i].v); }
	kout_c(o, '\n');
}

static const domain_ops_t nic_loaded_ops = { .quiet = nic_quiet, .dma_on = nic_dma_on, .up = nic_up, .show = nic_show };
static const domain_ops_t nic_domain_ops = {
	.quiet = nic_quiet, .dma_on = nic_dma_on, .up = nic_up, .inside = nic_inside, .show = nic_show,
};

/* What a driver has besides its device's registers. 0 or -errno. */
static int nic_grants(nic_t *n)
{
	int r = domain_grant(n->d, DOM_GRANT_SHARED, NIC_TAG_RING, VIRT_TO_PHYS(n->ring), PAGE_SIZE);
	if (!r) r = domain_grant(n->d, DOM_GRANT_DMA, NIC_TAG_POOL, n->env.pool_bus, (NTX + NRX) * NIC_SLOT);
	return r ? r : domain_grant(n->d, DOM_GRANT_DMA, NIC_TAG_MEM, n->env.mem_bus, MEM_BYTES);
}

/* The driver, with everything it needs granted; not started. 0 or -errno. */
static int nic_domain(nic_t *n)
{
	const uint64_t regs[NIC_REGS] = { n->vp.common_phys, n->vp.notify_phys, n->vp.device_phys };
	uint64_t tp = 0;
	uint32_t tl = 0;
	/* the page with the interrupt table is not given away (pci_msix_table) */
	if (pci_msix_table(n->bus, n->devn, n->fn, &tp, &tl) != 0) return -ENODEV;
	for (int i = 0; i < NIC_REGS; i++)
		if ((regs[i] & PAGE_MASK) < tp + tl && (tp & PAGE_MASK) < regs[i] + n->env.reg_len[i]) return -EPERM;
	domain_t *d = n->d = domain_new(n->dev->name, "virtio_net");
	if (!d) return -ENOMEM;
	domain_set_ops(d, &nic_domain_ops, n);
	domain_place(d, 1);
	int r = nic_grants(n);
	for (uint32_t i = 0; i < NIC_REGS && !r; i++)
		r = domain_grant(d, DOM_GRANT_MMIO, NIC_TAG_REG + i, regs[i], n->env.reg_len[i]);
	return r;
}

/* The device's registers by the modern interface. 0, or -ENODEV with nothing changed. */
static int nic_registers(nic_t *n)
{
	uint16_t cmd = pci_read16(n->bus, n->devn, n->fn, PCI_COMMAND);
	uint64_t tp;
	uint32_t tl;
	n->vp.bus = n->bus;
	n->vp.dev = n->devn;
	n->vp.fn = n->fn;
	if (pci_msix_table(n->bus, n->devn, n->fn, &tp, &tl) == 0 && virtio_pci_open(&n->vp) == 0) {
		n->env.reg[NIC_REG_COMMON] = n->vp.common;
		n->env.reg[NIC_REG_NOTIFY] = n->vp.notify;
		n->env.reg[NIC_REG_DEVICE] = n->vp.device;
		n->env.reg_len[NIC_REG_COMMON] = n->vp.common_len;
		n->env.reg_len[NIC_REG_NOTIFY] = n->vp.notify_len;
		n->env.reg_len[NIC_REG_DEVICE] = n->vp.device_len;
		n->env.notify_mul = n->vp.notify_mul;
		return 0;
	}
	pci_write16(n->bus, n->devn, n->fn, PCI_COMMAND, cmd);
	return -ENODEV;
}

/* The memory a driver works with, for the device at where (as netdev_t.sysfs_pci
 * less one) of dev. NULL: there is none. */
static nic_t *nic_alloc(netdev_t *dev, int where)
{
	_Static_assert(sizeof(nic_ring_t) <= PAGE_SIZE && MEM_BYTES == PAGE_SIZE << 3 && (NTX + NRX) * NIC_SLOT == PAGE_SIZE << 8,
	               "the blocks allocated here");
	nic_t *n = kmalloc(sizeof *n);
	void *ring = buddy_alloc(0), *mem = buddy_alloc(3), *pool = buddy_alloc(8);
	if (!n || !ring || !mem || !pool) {
		kfree(n);
		if (ring) buddy_free((uint64_t)ring, 0);
		if (mem) buddy_free((uint64_t)mem, 3);
		if (pool) buddy_free((uint64_t)pool, 8);
		return NULL;
	}
	memset(n, 0, sizeof *n);
	n->dev = dev;
	n->stands_ns = STANDS_NS;
	n->bus = (uint8_t)(where >> 8);
	n->devn = (uint8_t)(where >> 3) & 31;
	n->fn = (uint8_t)where & 7;
	n->tx_lock = (spinlock_t)SPINLOCK_INIT;
	n->rx_lock = (spinlock_t)SPINLOCK_INIT;
	n->ring = (nic_ring_t *)PHYS_TO_VIRT(ring);
	n->pool = (uint8_t *)PHYS_TO_VIRT(pool);
	memset(n->ring, 0, PAGE_SIZE);
	memset(n->pool, 0, PAGE_SIZE << 8);
	n->env = (nic_env_t){ .ring = n->ring, .ntx = NTX, .nrx = NRX, .pool = n->pool, .pool_bus = (uint64_t)pool,
	                      .mem = (uint8_t *)PHYS_TO_VIRT(mem), .mem_bus = (uint64_t)mem, .mem_len = MEM_BYTES,
	                      .dma_on = nic_dma_on, .cookie = n };
	memset(n->env.mem, 0, MEM_BYTES);
	n->late_end = &n->late;
	return n;
}

/* One whose driver never started */
static void nic_free(nic_t *n)
{
	domain_free(n->d);
	buddy_free(VIRT_TO_PHYS(n->ring), 0);
	buddy_free(n->env.mem_bus, 3);
	buddy_free(n->env.pool_bus, 8);
	kfree(n);
}

/* dev's function from the driver it has to this one: memory, registers,
 * interrupt; the new driver is not started. Once for each device. NULL: it
 * stays with the driver it has. In the net thread, no poll running. Packets to
 * send wait on the new ring from before the old driver lets go of the device. */
static nic_t *nic_take(netdev_t *dev)
{
	int where = dev->sysfs_pci - 1;
	if (where < 0 || !virtio_net_pci_owns(dev)) return NULL;
	nic_t *n = nic_alloc(dev, where);
	if (!n) return NULL;
	if (nic_registers(n) != 0 || nic_domain(n) != 0) { nic_free(n); return NULL; }
	dev->nic = n;
	netdev_set_flush(dev, nic_flush);
	__atomic_store_n(&dev->tx, nic_tx, __ATOMIC_RELEASE);
	virtio_net_pci_release(dev);
	__atomic_store_n(&dev->poll, nic_poll, __ATOMIC_RELEASE);
	if (pci_msix_attach(n->bus, n->devn, n->fn, 0, nic_irq, "virtio-net") < 0)
		kprintf(KERN_WARN "%s: no interrupt to be had, looked at every 10 ms\n", dev->name);
	return n;
}

typedef struct { const char *name; int inside; uint64_t us; } move_t;

/* A device's driver to the other side of the wall. In the net thread, no poll
 * running; sends go on meanwhile and wait in the ring. */
static int nic_move_work(void *arg)
{
	move_t *m = arg;
	netdev_t *dev;
	for (int i = 0; (dev = net_dev_in(&init_net_ns, i)) && strcmp(dev->name, m->name) != 0; i++) { }
	if (!dev) return -ENODEV;
	nic_t *n = dev->tx == nic_tx ? dev->nic : NULL;
	int was = n ? domain_inside(n->d) : 1;
	if (n && n->loaded && m->inside) return -EOPNOTSUPP;
	if (n && was == m->inside) return 0;
	uint64_t t0 = mono_ns();
	if (n) domain_stop(n->d);
	else if (!(n = nic_take(dev))) return -EOPNOTSUPP;
	domain_place(n->d, m->inside);
	int r = domain_start(n->d);
	if (r && was != m->inside) {           /* not there: back to where it was, and there it is tried until it runs */
		domain_stop(n->d);
		domain_place(n->d, was);
		domain_start(n->d);
	}
	m->us = (mono_ns() - t0) / 1000;
	return r;
}

/* The log line is the caller's to print: a serial console would hold up the net
 * thread for longer than the move took */
static int nic_move(const char *name, int out)
{
	move_t m = { name, !out, 0 };
	int r = net_thread_run(nic_move_work, &m);
	const char *to = out ? "outside the kernel" : "in the kernel";
	if (r && r != -ENODEV) kprintf(KERN_ERR "%s: driver does not run %s (%d)\n", name, to, r);
	else if (m.us) kprintf(KERN_INFO "%s: driver runs %s, moved in %lu us\n", name, to, (unsigned long)m.us);
	return r;
}

/* ── drivers from files (insmod) ──────────────────────────────
 * A file is a domain image that says which cards it drives (dom_driver_t). Each
 * one of them that no driver has gets a domain of its own and a network device.
 * The file is code nobody here has seen: it runs outside the kernel or not at
 * all, and is given the card's registers whole pages at a time, never the ones
 * with the interrupt table. What it can do is what docs/DOMAINS.md says of a
 * driver without an IOMMU. */
#define REGION_MAX (16ULL << 20)

typedef struct loaded {
	struct loaded *next;
	domain_image_t img;
	dom_driver_t   drv;
	int            devices;
} loaded_t;
static loaded_t *loaded_list;            /* those that drive something: they stay */
static mutex_t   loaded_lock = MUTEX_INIT;
static loaded_t *loading;                /* the one pci_register_driver probes for, under the lock */

/* The memory regions the driver asks for. 0 or -errno. */
static int loaded_regions(nic_t *n, const dom_driver_t *drv)
{
	uint64_t tp = 0;
	uint32_t tl = 0, tag = NIC_TAG_REG;
	(void)pci_msix_table(n->bus, n->devn, n->fn, &tp, &tl);
	for (int i = 0; i < 6; i++) {
		uint64_t at, size;
		uint32_t flags;
		if (!(drv->bars & (1u << i))) continue;
		if (tag >= NIC_TAG_REG + NIC_REGS || pci_func_resource(pci_func_index(n->bus, n->devn, n->fn), i, &at, &size, &flags) ||
		    !(flags & PCI_RES_MEM) || !at || !size) return -ENODEV;
		/* a page shared with another device, or with this one's interrupt table, is not given away */
		if (((at | size) & (PAGE_SIZE - 1)) || size > REGION_MAX || (tl && at < tp + tl && tp < at + size)) return -EPERM;
		int r = domain_grant(n->d, DOM_GRANT_MMIO, tag++, at, size);
		if (r) return r;
	}
	return tag == NIC_TAG_REG || drv->bars >> 6 ? -EINVAL : 0;
}

static int loaded_probe(const pci_fn_t *f)
{
	loaded_t *l = loading;
	int where = f->bus << 8 | f->dev << 3 | f->fn, vec = -1, r = -ENOMEM;
	/* an Ethernet card and nothing else: some of the kernel's own drivers (IDE,
	 * the boot screen, one of the wifi ones) do not say what they hold */
	if (pci_read32(f->bus, f->dev, f->fn, 0x08) >> 16 != 0x0200) return -ENODEV;
	netdev_t *dev = kmalloc(sizeof *dev);
	if (!dev) return r;
	memset(dev, 0, sizeof *dev);
	nic_t *n = nic_alloc(dev, where);
	if (!n) { kfree(dev); return r; }
	n->loaded = 1;
	netdev_alloc_name(dev, "eth");
	n->d = domain_new_from(dev->name, &l->img);
	if (n->d) {
		domain_set_ops(n->d, &nic_loaded_ops, n);
		r = nic_grants(n);
		if (!r) r = loaded_regions(n, &l->drv);
	}
	if (r) {
		nic_free(n);
		kfree(dev);
		kprintf(KERN_ERR "%s: %02x:%02x.%u cannot be given to it (%d)\n", l->drv.name, f->bus, f->dev, f->fn, r);
		return r;
	}
	pci_write16(f->bus, f->dev, f->fn, PCI_COMMAND, (uint16_t)(pci_read16(f->bus, f->dev, f->fn, PCI_COMMAND) | PCI_CMD_MEM));
	if (pci_find_cap(f->bus, f->dev, f->fn, PCI_CAP_MSIX)) vec = pci_msix_attach(f->bus, f->dev, f->fn, 0, nic_irq, l->drv.name);
	l->devices++;                                /* from here on its image is in use: a domain that was started is not taken apart */
	r = domain_start(n->d);
	if (r == 0 && !(n->ring->mac[0] & 1)) memcpy(dev->mac, n->ring->mac, 6);
	if (r || !(dev->mac[0] | dev->mac[1] | dev->mac[2] | dev->mac[3] | dev->mac[4] | dev->mac[5])) {
		domain_stop(n->d);
		if (vec >= 0) pci_msix_detach(f->bus, f->dev, f->fn, vec);
		kprintf(KERN_ERR "%s: %02x:%02x.%u does not start (%d)\n", l->drv.name, f->bus, f->dev, f->fn, r);
		return -EIO;
	}
	dev->tx = nic_tx;
	dev->poll = nic_poll;
	dev->nic = n;
	dev->rx_lock = (spinlock_t)SPINLOCK_INIT;
	dev->sysfs_pci = 1 + where;
	netdev_set_flush(dev, nic_flush);
	net_register(dev);
	kprintf(KERN_INFO "%s: %04x:%04x at %02x:%02x.%u is %s, driver outside the kernel, %s\n", l->drv.name, f->vendor, f->device,
	        f->bus, f->dev, f->fn, dev->name, vec >= 0 ? "msi-x" : "looked at every 10 ms");
	return 0;
}

int domain_driver_load(unsigned char *elf, size_t len)
{
	loaded_t *l = kmalloc(sizeof *l);
	if (!l) return -ENOMEM;
	memset(l, 0, sizeof *l);
	int r = domain_driver_read(elf, len, &l->drv);
	if (!r && l->drv.kind != DOM_DRIVER_NET) r = -ENOEXEC;
	if (r) { kfree(l); return r; }
	l->img = (domain_image_t){ l->drv.name, elf, len };
	pci_id_t ids[DOM_DRIVER_IDS + 1];
	memset(ids, 0, sizeof ids);
	for (int i = 0; i < DOM_DRIVER_IDS && l->drv.id[i].vendor; i++) ids[i] = (pci_id_t){ l->drv.id[i].vendor, l->drv.id[i].device };
	const pci_driver_t drv = { l->drv.name, ids, loaded_probe, 0 };
	mutex_lock(&loaded_lock);
	for (loaded_t *o = loaded_list; o && !r; o = o->next)
		if (strcmp(o->drv.name, l->drv.name) == 0) r = -EEXIST;
	int took = 0;
	if (!r) {
		loading = l;
		took = pci_register_driver(&drv);
		loading = NULL;
		if (!took) r = -ENODEV;
	}
	if (took) { l->next = loaded_list; loaded_list = l; }
	mutex_unlock(&loaded_lock);
	if (r && !l->devices) kfree(l);
	else if (r) return 1;                        /* a domain that failed keeps the image */
	return r;
}

int domain_drivers_report(char *buf, size_t sz)
{
	kout_t o;
	kout_init(&o, buf, sz);
	mutex_lock(&loaded_lock);
	for (loaded_t *l = loaded_list; l; l = l->next) {
		kout_s(&o, l->drv.name);
		kout_c(&o, ' ');
		kout_u(&o, l->img.len);
		kout_c(&o, ' ');
		kout_u(&o, (uint64_t)l->devices);
		kout_s(&o, " - Live 0x0000000000000000\n");
	}
	mutex_unlock(&loaded_lock);
	return (int)o.len;
}

int domain_driver_loaded(const char *name)
{
	mutex_lock(&loaded_lock);
	loaded_t *l = loaded_list;
	while (l && strcmp(l->drv.name, name) != 0) l = l->next;
	mutex_unlock(&loaded_lock);
	return l != NULL;
}

void nic_init(void) { domains_add_mover(nic_move); }
