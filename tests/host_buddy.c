/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kernel/mm/buddy.c against a plain array of who owns each page: 600,000 random
 * allocations and frees of 1 to 64 pages and of single pages by colour, on four
 * CPUs in turn. No block may hold a page that is owned, or lie across its size;
 * what is out, what is free and what the CPUs' own lists can hold must add up.
 * Pages are freed twice: the second free is refused and changes nothing, whether
 * the page lies on a CPU's list or has gone on to the free lists. A late write to
 * a freed page is named when that page is handed out again. */
#include <stub.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/pmm.h>

#define PAGES 16384
#define CPUS  4
#define MOST  4096                  /* blocks out at once */
#define KEPT  (CPUS * 62)           /* what the CPUs' own lists hold at most */
uint8_t *ram;
static uint32_t owner[PAGES + (RAM_BASE >> PAGE_SHIFT)];
static struct { uint64_t at; int ord; } out[MOST];
static long     nout, pages_out, fails, doubles, late, dry;
static uint64_t given;
static cpu_context_t cpu = { .magic = 0xCAFEBABE };
#define T(cond, ...) do { if (!(cond)) { printf("FAIL: " __VA_ARGS__); putchar('\n'); if (++fails > 20) exit(1); } } while (0)

uint64_t spin_lock_irq(spinlock_t *l) { T(!l->held, "lock taken twice"); l->held = 1; return 0; }
void spin_unlock_irq(spinlock_t *l, uint64_t f) { (void)f; T(l->held, "unlock of a free lock"); l->held = 0; }
cpu_context_t *arch_get_cpu_ctx(void) { return &cpu; }
void *kmalloc(size_t n) { return calloc(1, n); }
uint64_t mm_direct_reclaim(uint64_t want) { (void)want; return 0; }
void kprintf(const char *fmt, ...)
{
	char s[200];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(s, sizeof(s), fmt, ap);
	va_end(ap);
	if (strstr(s, "double free")) doubles++;
	else if (strstr(s, "use-after-free")) late++;
	else if (strstr(s, "out of memory")) dry++;
	else T(0, "unexpected: %s", s);
}

static uint32_t seed = 12345;
static uint32_t rnd(uint32_t n) { seed = seed * 1664525 + 1013904223; return (seed >> 8) % n; }

static void take(void)
{
	int ord = rnd(5) ? 0 : (int)rnd(7), colour = !ord && !rnd(16);
	uint32_t c = rnd(4);
	uint64_t at = (uint64_t)(uintptr_t)(colour ? buddy_alloc_colour(c, 3) : buddy_alloc(ord)), p = at >> PAGE_SHIFT;
	if (!at) return;
	T(!(p & ((1u << ord) - 1)), "page %lu for order %d", (unsigned long)p, ord);
	T(!colour || (p & 3) == c, "page %lu is not of colour %u", (unsigned long)p, c);
	T(mem_map[p].refcount == 1 && !(mem_map[p].flags & (PG_FREE | PG_CACHED)), "page %lu handed out as free", (unsigned long)p);
	for (uint64_t i = p; i < p + (1u << ord); i++) { T(!owner[i], "page %lu given out twice", (unsigned long)i); owner[i] = 1; }
	memset((void *)(uintptr_t)PHYS_TO_VIRT(at), 0x5A, PAGE_SIZE << ord);
	out[nout].at = at;
	out[nout++].ord = ord;
	pages_out += 1L << ord;
}

static uint64_t give(long i)
{
	uint64_t at = out[i].at, p = at >> PAGE_SHIFT;
	int ord = out[i].ord;
	for (uint64_t k = p; k < p + (1u << ord); k++) owner[k] = 0;
	pages_out -= 1L << ord;
	out[i] = out[--nout];
	buddy_free(at, ord);
	return at;
}

static void check(const char *when)
{
	uint64_t held = given - buddy_free_pages() - (uint64_t)pages_out;   /* on the CPUs' own lists */
	T(held <= KEPT, "%s: %ld pages out and %lu free of %lu", when, pages_out, (unsigned long)buddy_free_pages(), (unsigned long)given);
}

int main(void)
{
	uint64_t limit = RAM_BASE + PAGES * PAGE_SIZE, freed[64] = { 0 };
	long again[2] = { 0, 0 };           /* freed twice: on a CPU's list, on the free lists */
	ram = aligned_alloc(PAGE_SIZE, PAGES * PAGE_SIZE);
	memset(ram, 0xEE, PAGES * PAGE_SIZE);   /* not stamped, and not zero either */
	uint64_t meta = buddy_map_size(limit);
	buddy_init(RAM_BASE, limit);
	buddy_add_region(RAM_BASE + meta, limit - RAM_BASE - meta);
	buddy_init_percpu(CPUS);
	given = buddy_total_pages();
	T(given == PAGES - meta / PAGE_SIZE && buddy_free_pages() == given, "%lu pages given, %lu free", (unsigned long)given, (unsigned long)buddy_free_pages());
	for (long n = 0; n < 600000; n++) {
		cpu.cpu_id = rnd(CPUS);
		long want = (n / 20000) % 2 ? MOST * 7 / 8 : MOST / 8;   /* memory fills and empties in turn */
		if (nout < MOST && (!nout || rnd(MOST) >= (uint32_t)nout / 2 + (nout > want ? MOST / 2 : 0))) take();
		else freed[n % 64] = give((long)rnd((uint32_t)nout));
		if (!rnd(50)) {                     /* a page freed a while ago, once more */
			uint64_t at = freed[rnd(64)], p = at >> PAGE_SHIFT;
			uint32_t was = at ? mem_map[p].flags & (PG_CACHED | PG_FREE) : 0;
			if (was) {                  /* inside a larger free block it carries no mark */
				uint64_t free = buddy_free_pages();
				long d = doubles;
				buddy_free(at, 0);
				T(doubles == d + 1, "page %lu freed twice, %s, and nobody said so", (unsigned long)p, was & PG_FREE ? "on the free lists" : "on a CPU's list");
				T(buddy_free_pages() == free, "the second free of page %lu changed something", (unsigned long)p);
				again[(was & PG_FREE) != 0]++;
			}
		}
		if (n % 1000 == 0) check("on the way");
	}
	T(again[0] > 100 && again[1] > 100, "freed twice only %ld and %ld times", again[0], again[1]);
	T(!late, "%ld late writes named, there were none", late);
	T(!dry || nout, "out of memory with nothing out");
	/* a write to a page after its free */
	while (nout) give(nout - 1);
	check("at the end");
	uint64_t at = (uint64_t)(uintptr_t)buddy_alloc(0);
	buddy_free(at, 0);
	*(volatile uint32_t *)(uintptr_t)PHYS_TO_VIRT(at) = 7;
	T((uint64_t)(uintptr_t)buddy_alloc(0) == at && late == 1, "a late write to a free page was not named");
	printf("%s: %ld and %ld pages freed twice on a CPU's list and on the free lists, all refused\n", fails ? "FAIL" : "OK", again[0], again[1]);
	return fails != 0;
}
