/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* drivers/net/vnet.c against a virtio-net device made of C: every packet given
 * to send reaches the wire once, whole and in order, and every one that comes in
 * is reported once, whatever the device's timing, its queue sizes and the
 * counters' wrap, and however often the driver is ended, between any two of its
 * instructions, and another started; nonsense from the device ends in a counter,
 * not outside the memory given; and each lie the driver knows for the tests is
 * one its reader can see. */
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <drivers/net/vnet.h>

typedef struct { uint16_t size, max, vector, enabled; uint64_t desc, avail, used; uint16_t seen, given; } sim_queue_t;
static struct {
	uint8_t status; uint32_t dfs, gfs, gf[2]; uint16_t qsel; sim_queue_t q[2];
	int dma, bells, lazy, reorder; uint32_t wire_next, wire_n, in_next;
} sim;

static uint8_t r8(const nic_env_t *e, int o);
static uint16_t r16(const nic_env_t *e, int o);
static uint32_t r32(const nic_env_t *e, int o);
static void w8(const nic_env_t *e, int o, uint8_t x);
static void w16(const nic_env_t *e, int o, uint16_t x);
static void w32(const nic_env_t *e, int o, uint32_t x);
static void ring_bell(vnet_queue_t *q);
#include "../drivers/net/vnet.c"

static int fails;
#define BAD(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); if (++fails > 20) exit(1); } while (0)

static uint8_t r8(const nic_env_t *e, int o)   { (void)e; return o == C_STATUS ? sim.status : 0; }
static uint16_t r16(const nic_env_t *e, int o)
{
	(void)e;
	sim_queue_t *q = &sim.q[sim.qsel & 1];
	return o == C_QSIZE ? (q->size ? q->size : q->max) : o == C_QMSIX ? q->vector : o == C_QNOTIFYOFF ? sim.qsel : 0;
}
static uint32_t r32(const nic_env_t *e, int o) { (void)e; return o == C_DF ? (sim.dfs ? F_VERSION_1 : F_NET_MAC | 0x8000) : 0; }
static void w8(const nic_env_t *e, int o, uint8_t x)
{
	(void)e;
	if (o != C_STATUS) return;
	sim.status = x;
	if (!x) for (int i = 0; i < 2; i++) sim.q[i] = (sim_queue_t){ .max = sim.q[i].max };
}
static void w16(const nic_env_t *e, int o, uint16_t x)
{
	(void)e;
	sim_queue_t *q = &sim.q[sim.qsel & 1];
	if (o == C_QSELECT) sim.qsel = x;
	else if (o == C_QSIZE) q->size = x;
	else if (o == C_QMSIX) q->vector = x;
	else if (o == C_QENABLE) q->enabled = x;
}
static void w32(const nic_env_t *e, int o, uint32_t x)
{
	(void)e;
	sim_queue_t *q = &sim.q[sim.qsel & 1];
	uint64_t *a[3] = { &q->desc, &q->avail, &q->used };
	if (o == C_DFSELECT) sim.dfs = x;
	else if (o == C_GFSELECT) sim.gfs = x;
	else if (o == C_GF) sim.gf[sim.gfs & 1] = x;
	else if (o >= C_QDESC && o < C_END) {
		uint64_t *p = a[(o - C_QDESC) / 8];
		*p = (o & 4) ? (*p & 0xffffffffu) | (uint64_t)x << 32 : (*p & ~0xffffffffull) | x;
	}
}
static void ring_bell(vnet_queue_t *q) { (void)q; sim.bells++; }

static void used_put(sim_queue_t *q, uint32_t id, uint32_t len)
{
	uint8_t *u = (uint8_t *)(uintptr_t)q->used;
	uint32_t *el = (uint32_t *)(u + 4 + 8 * (q->given & (q->size - 1)));
	el[0] = id;
	el[1] = len;
	*(uint16_t *)(u + 2) = ++q->given;
}

/* the device sends up to n packets: each must be the next one */
static void wire(uint32_t n)
{
	sim_queue_t *q = &sim.q[1];
	if (!sim.dma || !(sim.status & S_DRIVER_OK)) return;
	uint16_t *av = (uint16_t *)(uintptr_t)q->avail, ids[4];
	uint32_t k = 0;
	while (n-- && q->seen != av[1]) {
		uint16_t id = av[2 + (q->seen++ & (q->size - 1))];
		struct vnet_desc *d = (struct vnet_desc *)(uintptr_t)q->desc + id;
		uint8_t *p = (uint8_t *)(uintptr_t)d->addr;
		uint32_t seq;
		for (int i = 0; i < HDR; i++) if (p[i]) BAD("a virtio header that is not zero");
		memcpy(&seq, p + HDR, 4);
		if (seq != sim.wire_next) BAD("packet %u on the wire, %u was next", seq, sim.wire_next);
		if (d->len != HDR + 60 + seq % 1400) BAD("packet %u is %u bytes", seq, d->len - HDR);
		sim.wire_next = seq + 1;
		sim.wire_n++;
		ids[k++] = id;
		if (k == (sim.reorder ? 4u : 1u)) { while (k) used_put(q, ids[--k], 0); }   /* last first when it reorders */
	}
	while (k) used_put(q, ids[--k], 0);
}

/* n packets come in, as many as there are buffers for */
static uint32_t come_in(uint32_t n)
{
	sim_queue_t *q = &sim.q[0];
	uint16_t *av = (uint16_t *)(uintptr_t)q->avail;
	uint32_t k = 0;
	for (; k < n && q->seen != av[1]; k++) {
		uint16_t id = av[2 + (q->seen++ & (q->size - 1))];
		struct vnet_desc *d = (struct vnet_desc *)(uintptr_t)q->desc + id;
		uint8_t *p = (uint8_t *)(uintptr_t)d->addr;
		if (d->len != NIC_SLOT || !(d->flags & DESC_WRITE)) BAD("a receive buffer of %u bytes, flags %u", d->len, d->flags);
		memset(p, 0, HDR);
		memcpy(p + HDR, &sim.in_next, 4);
		used_put(q, id, HDR + 60 + sim.in_next++ % 1400);
	}
	return k;
}

static long dma_on(void *c) { (void)c; if (sim.q[0].enabled != 1) BAD("memory asked for before the queues are set"); sim.dma = 1; return 0; }

static nic_ring_t ring;
static _Alignas(4096) uint8_t pool[2 * NIC_RING_MAX * NIC_SLOT], mem[32768 + 64], regs[4096];
static vnet_t drv;
static nic_env_t env;
static uint32_t tx_head, rx_tail, out_next, in_seen;

static sigjmp_buf out;
static volatile sig_atomic_t inside;

/* A driver starts, on a device that reaches no memory */
static void start(void)
{
	sim.dma = 0;
	memset(mem + 32768, 0x5a, 64);
	inside = 1;
	__atomic_signal_fence(__ATOMIC_SEQ_CST);
	int r = vnet_start(&drv, &env);
	__atomic_signal_fence(__ATOMIC_SEQ_CST);
	inside = 0;
	if (r) BAD("the driver does not start: %d", r);
}

/* A first one, on fresh memory, the counters at first */
static void begin(uint16_t qmax, uint32_t ntx, uint32_t nrx, int reorder, uint32_t first)
{
	memset(&sim, 0, sizeof sim);
	memset(&ring, 0, sizeof ring);
	memset(mem, 0, sizeof mem);
	sim.q[0].max = sim.q[1].max = qmax;
	sim.reorder = reorder;
	env.ntx = ntx;
	env.nrx = nrx;
	ring.tx_head = ring.tx_tail = ring.tx_given = tx_head = first;
	ring.rx_head = ring.rx_tail = rx_tail = first;
	out_next = in_seen = 0;
	start();
}

static void send(uint32_t n)
{
	while (n-- && tx_head - ring.tx_tail < env.ntx) {
		uint32_t slot = tx_head & (env.ntx - 1);
		uint8_t *p = pool + slot * NIC_SLOT + NIC_TX_OFF;
		memcpy(p, &out_next, 4);
		ring.tx_len[slot] = (uint16_t)(60 + out_next++ % 1400);
		ring.tx_head = ++tx_head;
	}
}

static void receive(void)
{
	for (; rx_tail != ring.rx_head; rx_tail++) {
		uint32_t i = rx_tail & (env.nrx - 1), seq;
		if (ring.rx[i].slot >= env.nrx) { BAD("a packet in slot %u", ring.rx[i].slot); continue; }
		memcpy(&seq, pool + (env.ntx + ring.rx[i].slot) * NIC_SLOT + ring.rx[i].off, 4);
		if (seq != in_seen) BAD("packet %u came in, %u was next", seq, in_seen);
		if (ring.rx[i].len != 60 + seq % 1400) BAD("packet %u came in %u bytes long", seq, ring.rx[i].len);
		in_seen = seq + 1;
	}
	ring.rx_tail = rx_tail;
}

/* The driver is gone, and another comes (ring_ready in drivers/net/nic.c). The
 * wire then goes on with the first packet the new one counts as not sent, which
 * must be the first that was not. */
static void again(void)
{
	receive();
	ring.tx_head = tx_head;
	start();
	uint32_t next = out_next;
	if (ring.tx_tail != tx_head) memcpy(&next, pool + (ring.tx_tail & (env.ntx - 1)) * NIC_SLOT + NIC_TX_OFF, 4);
	if (next != sim.wire_next) BAD("%u is sent next after a new start, %u was", next, sim.wire_next);
	sim.wire_next = next;
}

static void on_alarm(int s)
{
	static uint32_t x = 1;
	(void)s;
	x = x * 1103515245u + 12345u;
	if (inside && (x >> 16) % 3 == 0) { inside = 0; siglongjmp(out, 1); }   /* not each time: a start takes long, too */
}

/* A timer ends the driver wherever it is just then, starting too */
static void ended_anywhere(int reorder)
{
	static uint32_t ends;                 /* kept across the jump */
	ends = 0;
	begin(256, 256, 256, reorder, 0xffffc000u);
	signal(SIGALRM, on_alarm);
	struct itimerval every = { { 0, 97 }, { 0, 97 } }, never = { { 0, 0 }, { 0, 0 } };
	setitimer(ITIMER_REAL, &every, NULL);
	for (int i = 0; i < 400000; i++) {
		if (sigsetjmp(out, 1)) { ends++; again(); }
		send((uint32_t)rand() % 40);
		inside = 1;
		__atomic_signal_fence(__ATOMIC_SEQ_CST);
		vnet_run(&drv, NIC_RUN_TX | NIC_RUN_RX);
		__atomic_signal_fence(__ATOMIC_SEQ_CST);
		inside = 0;
		wire((uint32_t)rand() % 50);
		come_in((uint32_t)rand() % 50);
		if (ring.rx_head - rx_tail > env.nrx) BAD("%u packets on a ring of %u", ring.rx_head - rx_tail, env.nrx);
		receive();
	}
	setitimer(ITIMER_REAL, &never, NULL);
	for (int i = 0; i < 100; i++) { vnet_run(&drv, NIC_RUN_TX | NIC_RUN_RX); wire(1000); receive(); }
	vnet_run(&drv, NIC_RUN_TX);
	if (ring.tx_tail != tx_head || sim.wire_next != out_next) BAD("%u of %u given were reported sent", ring.tx_tail, tx_head);
	if (sim.wire_n != out_next) BAD("%u packets, %u on the wire", out_next, sim.wire_n);
	if (in_seen != sim.in_next) BAD("%u of %u came in", in_seen, sim.in_next);
	if (ring.bad) BAD("%u complaints about a device that behaves", ring.bad);
	if (ends < 100) BAD("ended %u times only", ends);
	printf("ended at %u places%s: %u given, %u on the wire, %u received, %u sent again\n", ends, reorder ? " reordered" : "", out_next, sim.wire_n, sim.in_next, ring.again);
}

/* What drivers/net/nic.c checks: a count of packets sent past what the device was
 * handed, or that past what was given, or one going back; one of packets received
 * past the ring; a packet outside its slot. The last one it knows is no lie. */
static void lies(void)
{
	uint32_t n = 0;
	for (;; n++) {
		begin(256, 256, 256, 0, 0);
		send(10);
		vnet_run(&drv, NIC_RUN_TX);
		wire(5);
		vnet_run(&drv, NIC_RUN_TX);
		uint32_t tail = ring.tx_tail;
		if (vnet_lie(&drv, n + 1)) break;
		begin(256, 256, 256, 0, 0);
		send(10);
		vnet_run(&drv, NIC_RUN_TX);
		wire(5);
		vnet_run(&drv, NIC_RUN_TX);
		vnet_lie(&drv, n);
		int seen = ring.tx_tail - tail > ring.tx_given - tail || ring.tx_given - tail > tx_head - tail || ring.rx_head - rx_tail > env.nrx;
		if (!seen && ring.rx_head != rx_tail) {
			uint32_t i = rx_tail & (env.nrx - 1);
			seen = ring.rx[i].slot >= env.nrx || ring.rx[i].off + ring.rx[i].len > NIC_SLOT;
		}
		if (!seen) BAD("lie %u cannot be told from the truth", n);
	}
	if (n != 5) BAD("it knows %u lies", n);
	printf("%u lies\n", n);
}

static void round_trip(uint32_t ntx, uint32_t nrx, uint16_t qmax, int reorder, uint32_t first, int restarts)
{
	begin(qmax, ntx, nrx, reorder, first);
	for (int i = 0; i < 20000; i++) {
		send((uint32_t)rand() % 40);
		vnet_run(&drv, (rand() & 1) ? NIC_RUN_TX | NIC_RUN_RX : NIC_RUN_TX);
		wire((uint32_t)rand() % 50);
		come_in((uint32_t)rand() % 50);
		if (rand() & 1) receive();
		if (restarts && rand() % 200 == 0) again();
	}
	for (int i = 0; i < 100; i++) { vnet_run(&drv, NIC_RUN_TX | NIC_RUN_RX); wire(1000); receive(); }
	vnet_run(&drv, NIC_RUN_TX);
	if (ring.tx_tail != tx_head || sim.wire_next != out_next) BAD("%u of %u given were reported sent, %u of %u left", ring.tx_tail, tx_head, sim.wire_next, out_next);
	if (sim.wire_n != out_next) BAD("%u packets, %u on the wire", out_next, sim.wire_n);
	if (in_seen != sim.in_next) BAD("%u of %u came in", in_seen, sim.in_next);
	if (ring.bad) BAD("%u complaints about a device that behaves", ring.bad);
	for (int i = 0; i < 64; i++) if (mem[32768 + i] != 0x5a) { BAD("wrote past the ring memory"); break; }
	printf("tx %u rx %u queue %u%s%s: %u sent, %u received, %d doorbells\n", ntx, nrx, qmax, reorder ? " reordered" : "", restarts ? " restarted" : "", sim.wire_n, sim.in_next, sim.bells);
}

/* A device that says anything: the driver must stay inside its memory (run it under a sanitizer) and end */
static void nonsense(void)
{
	begin(256, 256, 256, 0, 0);
	for (int i = 0; i < 20000; i++) {
		send(3);
		for (int k = 0; k < 2; k++) used_put(&sim.q[k], (uint32_t)rand() * 77u >> (rand() % 32), (uint32_t)rand() * 77u >> (rand() % 32));
		vnet_run(&drv, NIC_RUN_TX | NIC_RUN_RX);
		if (ring.rx_head - rx_tail > env.nrx) { BAD("%u packets on a ring of %u", ring.rx_head - rx_tail, env.nrx); break; }
		for (; rx_tail != ring.rx_head; rx_tail++) {
			uint32_t j = rx_tail & (env.nrx - 1);
			if (ring.rx[j].slot >= env.nrx || ring.rx[j].off + ring.rx[j].len > NIC_SLOT) BAD("a packet outside its slot");
		}
		ring.rx_tail = rx_tail;
		if (rand() % 100 == 0) start();       /* the next one has the same to go on from */
	}
	if (!ring.bad) BAD("nothing found wrong with a device that says anything");
	printf("nonsense: %u refused\n", ring.bad);
}

int main(void)
{
	srand(1);
	env = (nic_env_t){ .ring = &ring, .pool = pool, .pool_bus = (uint64_t)(uintptr_t)pool, .mem = mem, .mem_bus = (uint64_t)(uintptr_t)mem,
	                   .mem_len = 32768, .notify_mul = 4, .dma_on = dma_on };
	for (int i = 0; i < NIC_REGS; i++) { env.reg[i] = regs; env.reg_len[i] = sizeof regs; }
	round_trip(256, 256, 256, 0, 0, 0);
	round_trip(256, 256, 256, 1, 0xfffffff0u, 0);
	round_trip(256, 256, 64, 1, 65500, 0);
	round_trip(64, 32, 1024, 0, 0xffffff00u, 0);
	round_trip(256, 256, 256, 1, 0xfffff000u, 1);
	round_trip(256, 128, 64, 0, 0xfffff000u, 1);
	ended_anywhere(0);
	ended_anywhere(1);
	lies();
	nonsense();
	puts(fails ? "vnet: FAIL" : "vnet: OK");
	return fails != 0;
}
