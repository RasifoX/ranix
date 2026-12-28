/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Random numbers: the key stream of ChaCha20 under a key nobody knows, by the rule
 * of "Fast-key-erasure random-number generators" (D. J. Bernstein, 2017). A request
 * takes one block. Its first half is the key from then on, so what was given out
 * cannot be computed again from what is in memory later. The other half is the
 * request's own: the bytes it asked for, or the key of a stream as long as it
 * likes. The lock is held for that one block, whatever the length. */
#include <kernel/export.h>
#include <kernel/csprng.h>
#include <kernel/errno.h>
#include <kernel/hal.h>
#include <kernel/lib/chacha20poly1305.h>
#include <kernel/lib/ct.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/pmm.h>
#include <kernel/proc.h>
#include <kernel/sync.h>
#include <kernel/time.h>

#define STIR_TICKS 8192              /* fresh entropy as often as this */
#define READ_MAX   0x7ffff000u       /* the most one read(2) gives */

static chacha20_t state;             /* w[4] to w[11] are the key */
static spinlock_t lock = SPINLOCK_INIT;
static uint64_t   stir_at;           /* kernel_ticks */
static int        ready;

static const uint8_t zeros[CHACHA20_KEY_SIZE];

/* Whatever entropy there is goes into the key: the CPU's random numbers where it
 * has them (asm/arch.h), and the jitter of its counter in every case, so that two
 * words differ although the former failed. */
static void stir(void)
{
	for (int i = 4; i < 12; i += 2) {
		uint64_t h;
		if (!arch_hw_random64(&h)) h = arch_counter() ^ (kernel_ticks << 16);
		h ^= arch_counter();
		state.w[i]     ^= (uint32_t)h;
		state.w[i + 1] ^= (uint32_t)(h >> 32);
	}
	state.w[14] ^= (uint32_t)kernel_ticks;
	state.w[15] ^= (uint32_t)(arch_counter() >> 17);
	stir_at = kernel_ticks + STIR_TICKS;
}

static void start(void)
{
	chacha20_init(&state, zeros, zeros, 0);
	for (int i = 0; i < 4; i++) stir();
	ready = 1;
}

void csprng_init(void)
{
	uint64_t f = spin_lock_irq(&lock);
	start();
	spin_unlock_irq(&lock, f);
}

void csprng_add_entropy(const void *data, size_t len)
{
	const uint8_t *p = data;
	if (!p) return;
	uint64_t f = spin_lock_irq(&lock);
	for (size_t i = 0; i < len; i++) state.w[4 + i / 4 % 8] ^= (uint32_t)p[i] << i % 4 * 8;
	spin_unlock_irq(&lock, f);
}

/* a request's half of a block */
#define OWN CHACHA20_KEY_SIZE
static void take(uint8_t own[OWN])
{
	uint8_t b[CHACHA20_BLOCK_SIZE];
	uint64_t f = spin_lock_irq(&lock);
	if (!ready) start();             /* somebody asks before csprng_init() */
	if ((int64_t)(kernel_ticks - stir_at) >= 0) stir();
	chacha20_stream(&state, b, sizeof(b));
	for (int i = 0; i < 8; i++) state.w[4 + i] = le32_load(b + 4 * i);
	spin_unlock_irq(&lock, f);
	memcpy(own, b + sizeof(b) - OWN, OWN);
	ct_wipe(b, sizeof(b));
}

void csprng_bytes(void *out, size_t len)
{
	uint8_t own[OWN];
	take(own);
	if (len <= OWN) {
		memcpy(out, own, len);
	} else {
		chacha20_t c;
		chacha20_init(&c, own, zeros, 0);
		chacha20_stream(&c, out, len);
		ct_wipe(&c, sizeof(c));
	}
	ct_wipe(own, sizeof(own));
}
EXPORT(csprng_bytes);

/* How many of n bytes reach the caller's buffer. Page by page: one is there or it
 * is not, so the number is exact. */
static size_t give(uint8_t *to, const uint8_t *from, size_t n)
{
	size_t done = 0;
	while (done < n) {
		size_t k = PAGE_SIZE - ((uintptr_t)(to + done) & (PAGE_SIZE - 1));
		if (k > n - done) k = n - done;
		if (fop_copy_to(to + done, from + done, k)) break;
		done += k;
	}
	return done;
}

long csprng_read(void *buf, size_t len)
{
	uint8_t own[OWN], few[256], *b = few;
	size_t cap = sizeof(few), done = 0;
	chacha20_t c;
	if (len > READ_MAX) len = READ_MAX;
	take(own);
	chacha20_init(&c, own, zeros, 0);
	if (len > cap && (b = kmalloc(PAGE_SIZE))) cap = PAGE_SIZE;
	if (!b) b = few;
	while (done < len) {
		size_t n = len - done < cap ? len - done : cap, got;
		if (len > OWN) chacha20_stream(&c, b, n);
		else           memcpy(b, own, n);
		got = give((uint8_t *)buf + done, b, n);
		done += got;
		if (got < n || done == len) break;
		cond_resched();
		if (task_has_actionable_signal()) break;
	}
	ct_wipe(b, len < cap ? len : cap);
	if (b != few) kfree(b);
	ct_wipe(&c, sizeof(c));
	ct_wipe(own, sizeof(own));
	return done || !len ? (long)done : -EFAULT;
}
