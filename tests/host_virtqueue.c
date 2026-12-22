/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* drivers/virtio/queue.c against a model of a device: it takes the chains it is
 * told of, checks them, finishes them in any order and asks for as few
 * notifications as the standard lets it. Every cookie must come back once with
 * the length written for it, over several turns of the 16-bit indices; a device
 * that answers with a chain nobody gave it must do no harm. */
#include <drivers/virtio/virtio.h>
#include "host_board/stub.h"

static int fails, checks;
#define T(cond, ...) do { checks++; if (!(cond)) { printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); if (++fails > 20) exit(1); } } while (0)

int virtio_net_attach(virtio_dev_t *d) { (void)d; return -1; }
int virtio_blk_attach(virtio_dev_t *d) { (void)d; return -1; }
void irq_register_shared(uint32_t irq, irq_action_t *a) { (void)irq; (void)a; }
void irqchip_enable_irq(uint32_t irq) { (void)irq; }

/* ── the device ─────────────────────────────────────────────────────────── */

#define MAXQ 256
typedef struct { uint64_t addr; uint32_t len; uint16_t flags, next; } desc_t;
static struct {
	uint8_t   status;
	uint64_t  offers, features;
	uint32_t  max, size;
	desc_t   *desc;
	uint16_t *avail, *used;
	uint16_t  seen;                      /* the available index it got to */
	int       bells, answered;           /* rung; rung when it last looked */
	uint16_t  held[MAXQ];                /* chains taken, not finished */
	int       nheld;
} dev;

static uint8_t  d_status(virtio_dev_t *d) { (void)d; return dev.status; }
static void     d_set_status(virtio_dev_t *d, uint8_t s) { (void)d; dev.status = s; }
static uint64_t d_features(virtio_dev_t *d) { (void)d; return dev.offers; }
static void     d_set_features(virtio_dev_t *d, uint64_t f) { (void)d; dev.features = f; }
static uint32_t d_queue_max(virtio_dev_t *d, unsigned i) { (void)d; return i ? 0 : dev.max; }
static int      d_queue_set(virtio_dev_t *d, unsigned i, uint32_t n, uint64_t desc, uint64_t avail, uint64_t used)
{
	(void)d; (void)i;
	dev.size  = n;
	dev.desc  = (desc_t *)(uintptr_t)desc;
	dev.avail = (uint16_t *)(uintptr_t)avail;
	dev.used  = (uint16_t *)(uintptr_t)used;
	T(!(desc & 15) && !(avail & 1) && !(used & 3), "alignment");
	T(!(used & (PAGE_SIZE - 1)), "the used ring starts a page, for devices of before 1.0");
	return 0;
}
static void     d_notify(virtio_dev_t *d, unsigned i) { (void)d; (void)i; dev.bells++; }
static uint32_t d_isr(virtio_dev_t *d) { (void)d; return 0; }
static void     d_config(virtio_dev_t *d, unsigned o, void *b, unsigned n) { (void)d; for (unsigned i = 0; i < n; i++) ((uint8_t *)b)[i] = (uint8_t)(o + i); }
static const virtio_ops_t ops = { d_status, d_set_status, d_features, d_set_features, d_queue_max, d_queue_set, d_notify, d_isr, d_config };

/* chains: the first piece's address says how many pieces there are and which are written */
#define PIECE(n, i) (0x100000000ULL | (uint64_t)(n) << 16 | (uint64_t)(i) << 12)

static void dev_take(int event_idx)
{
	while (dev.seen != dev.avail[1]) {
		uint16_t head = dev.avail[2 + dev.seen % dev.size], at = head;
		int n = 0, wrote = 0;
		for (;;) {
			desc_t *e = &dev.desc[at];
			T(at < dev.size, "descriptor %u", at);
			T((e->addr & 0xF000) >> 12 == (unsigned)n, "piece %d of the chain is %llx", n, (unsigned long long)e->addr);
			T(!(wrote && !(e->flags & 2)), "a piece to read after one to write");
			wrote |= e->flags & 2;
			n++;
			if (!(e->flags & 1)) break;
			at = e->next;
		}
		T((dev.desc[head].addr >> 16 & 0xFFFF) == (unsigned)n, "a chain of %d pieces, not %llu", n, (unsigned long long)(dev.desc[head].addr >> 16 & 0xFFFF));
		dev.held[dev.nheld++] = head;
		dev.seen++;
	}
	if (event_idx) dev.used[2 + 4 * dev.size] = dev.seen;       /* tell me of the next one */
	dev.answered = dev.bells;
}

static void dev_finish(uint32_t id, uint32_t len)
{
	uint32_t *e = (uint32_t *)(dev.used + 2) + 2 * (dev.used[1] % dev.size);
	e[0] = id;
	e[1] = len;
	dev.used[1]++;
}

/* ── the test ───────────────────────────────────────────────────────────── */

static uint32_t rng = 1;
static uint32_t rnd(uint32_t n) { rng = rng * 1103515245u + 12345u; return (rng >> 16) % n; }

static void run(uint32_t max, uint32_t want, int event_idx, long rounds)
{
	virtio_dev_t d = { .ops = &ops };
	vqueue_t q;
	static uint32_t len_of[1 << 16];         /* by cookie: what the device wrote, 0 not finished */
	static uint16_t cookie_of[MAXQ];         /* by head descriptor */
	uint32_t given = 0, back = 0;
	memset(&dev, 0, sizeof dev);
	dev.max = max;
	dev.offers = VIRTIO_F_VERSION_1 | (event_idx ? VIRTIO_F_EVENT_IDX : 0) | 1;
	T(virtio_start(&d, VIRTIO_F_EVENT_IDX) == 0, "start");
	T(dev.features == (VIRTIO_F_VERSION_1 | (event_idx ? VIRTIO_F_EVENT_IDX : 0)), "features %llx", (unsigned long long)dev.features);
	T(vq_init(&d, &q, 0, want) == 0, "init %u of %u", want, max);
	T(q.size == (max < want ? max : want) && dev.size == q.size, "size %u", q.size);
	T(vq_init(&d, &(vqueue_t){ 0 }, 1, want) != 0, "a queue the device does not have");
	virtio_ready(&d);
	T(dev.status == (VIRTIO_S_ACK | VIRTIO_S_DRIVER | VIRTIO_S_FEATURES_OK | VIRTIO_S_DRIVER_OK), "status %x", dev.status);
	if (event_idx) dev.used[2 + 4 * dev.size] = 0;

	for (long r = 0; r < rounds; r++) {
		for (int k = (int)rnd(4); k >= 0; k--) {     /* give */
			vq_piece_t p[8];
			int n = 1 + (int)rnd(8), out = (int)rnd((uint32_t)n + 1), had = q.nfree;
			for (int i = 0; i < n; i++) p[i] = (vq_piece_t){ PIECE(n, i), 512 };
			uint16_t head = q.free_head, c = (uint16_t)(given + 1);
			int ok = vq_add(&q, p, out, n - out, (void *)(uintptr_t)(c + 1u));
			T(ok == (n <= had ? 0 : -1), "add of %d with %d free: %d", n, had, ok);
			if (ok) continue;
			cookie_of[head] = c;
			len_of[c] = 0;
			given++;
		}
		vq_kick(&q);
		T(dev.seen == dev.avail[1] || dev.bells > dev.answered, "%u chains wait and the device was not told", (uint16_t)(dev.avail[1] - dev.seen));
		if (rnd(3)) dev_take(event_idx);
		while (dev.nheld && rnd(4)) {                 /* finish some, in any order */
			int i = (int)rnd((uint32_t)dev.nheld);
			uint16_t head = dev.held[i];
			dev.held[i] = dev.held[--dev.nheld];
			len_of[cookie_of[head]] = 1 + rnd(4096);
			dev_finish(head, len_of[cookie_of[head]]);
		}
		/* nobody's, where the ring has room beside the chains that are out */
		if (rnd(16) == 0 && (uint16_t)(dev.used[1] - q.last_used) + (q.size - q.nfree) < q.size)
			dev_finish(rnd(2) ? q.size + rnd(1000) : 0xFFFFFFFFu, 5);
		vq_irq(&q, (int)rnd(2));
		uint32_t len;
		void *c;
		while ((rnd(5) || dev.nheld == 0) && (c = vq_take(&q, &len)) != NULL) {
			uint16_t id = (uint16_t)((uintptr_t)c - 1);
			T(len == len_of[id] && len, "chain %u: length %u, not %u", id, len, len_of[id]);
			len_of[id] = 0;                       /* a second time would not match */
			back++;
		}
	}
	dev_take(event_idx);
	while (dev.nheld) { uint16_t h = dev.held[--dev.nheld]; len_of[cookie_of[h]] = 7; dev_finish(h, 7); }
	while (vq_take(&q, NULL)) back++;
	T(given == back, "%u given, %u back", given, back);
	T(q.nfree == q.size, "%u of %u free at the end", q.nfree, q.size);
	T(!vq_done(&q), "nothing left");
	dev_finish(q.free_head, 5);               /* a free descriptor: in range, but nobody's either */
	T(vq_take(&q, NULL) == NULL && q.nfree == q.size, "a chain nobody gave");
	T(given > 1 << 16, "the indices turned: %u", given);
	if (!event_idx) {                         /* a device that wants no bell gets none */
		vq_piece_t p = { PIECE(1, 0), 1 };
		dev.used[0] = 1;
		int before = dev.bells;
		vq_add(&q, &p, 1, 0, &q);
		vq_kick(&q);
		T(dev.bells == before, "told though it asked not to be");
	}
	vq_free(&q);
	vq_free(&q);                              /* a second time: nothing */
}

int main(void)
{
	run(256, 128, 1, 60000);
	run(16, 128, 1, 200000);
	run(256, 256, 0, 60000);
	run(8, 8, 0, 300000);
	run(1, 128, 1, 900000);
	virtio_dev_t d = { .ops = &ops };
	T(virtio_config(&d, 0x10, 4) == 0x13121110 && virtio_config(&d, 1, 2) == 0x0201, "configuration");
	printf("host_virtqueue: %d checks, %s\n", checks, fails ? "FAILED" : "OK");
	return fails != 0;
}
