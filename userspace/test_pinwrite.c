// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A program's page that a device reaches by its physical address, here a KVM
 * guest, is one page for both for as long as the device has it: the program reads
 * what the guest wrote and the guest what the program wrote. Also after a fork,
 * after the page was read-only or closed for a while, after process_vm_writev,
 * MADV_PAGEOUT and MADV_HUGEPAGE, when the guest has it at two addresses or may
 * only read it, in memory of 2 MB blocks, and in memory that was read-only when the
 * guest came. What a child got at a fork is the child's: it does not change when
 * the guest writes on, also when the forks run while the guest touches its pages
 * for the first time. KVM_RUN gets its page even when other threads give the pages
 * back all the time (MADV_DONTNEED). A page the guest has given back is shared at a
 * fork as any other.
 * Arguments: seconds for each of the two timed parts (default 3), threads beside
 * the guest in them (4).
 * Prints OK, or SKIP where the CPU has no VMX (or is not x86), else FAIL lines. */
#define _GNU_SOURCE
#include <stdio.h>
#if defined(__x86_64__)
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/swap.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "../include/uapi/kvm.h"

#define PG     4096u
#define WORDS  (PG / 4)
#define BLOCK  (2u << 20)
#define RW     (PROT_READ | PROT_WRITE)
#define CODE   0x1000u          /* guest-physical: the two programs, */
#define BOX    0x2000u          /*   the mailbox, */
#define MEM    0x1000000u       /*   the memory under test, */
#define AGAIN  0x2000000u       /*   and the same memory once more */
#define ZRAM   "/dev/zram0"
#define ZSYS   "/sys/block/zram0/"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); putchar('\n'); fails++; } } while (0)

/* The guest, 32-bit and flat. store: EAX into the word EDX bytes into each of ECX
 * pages from ESI on, then the same with EAX + 1, until box->stop is set (EDI);
 * box->writes counts. load: EBP = how many of these words are not EAX. */
__asm__(".pushsection .rodata\n.code32\n"
	"store:	mov %esi, %ebx\n	mov %ecx, %ebp\n"
	"1:	mov %eax, (%ebx,%edx)\n	incl 4(%edi)\n	add $4096, %ebx\n	dec %ebp\n	jnz 1b\n"
	"	cmpl $0, (%edi)\n	jne 2f\n	inc %eax\n	jmp store\n"
	"2:	hlt\n"
	"load:	xor %ebp, %ebp\n"
	"1:	cmp %eax, (%esi,%edx)\n	je 2f\n	inc %ebp\n"
	"2:	add $4096, %esi\n	dec %ecx\n	jnz 1b\n	hlt\n"
	"guest_end:\n.code64\n.popsection\n");
extern const uint8_t store[], load[], guest_end[];

static struct box { volatile uint32_t stop, writes; } *box;
static int vm, vcpu;
static struct kvm_run *run;

static void slot(uint32_t nr, uint64_t gpa, void *m, uint64_t size, uint32_t flags)
{
	struct kvm_userspace_memory_region r = { .slot = nr, .flags = flags, .guest_phys_addr = gpa,
	                                         .memory_size = size, .userspace_addr = (uintptr_t)m };
	int e = ioctl(vm, KVM_SET_USER_MEMORY_REGION, &r);
	CHECK(!e, "memory slot %u: %s", nr, strerror(errno));
}

static int guest_make(void)
{
	int kvm = open("/dev/kvm", O_RDWR | O_CLOEXEC);
	if (kvm < 0) return 0;
	vm = ioctl(kvm, KVM_CREATE_VM, 0);
	if (vm < 0) { CHECK(0, "KVM_CREATE_VM: %s", strerror(errno)); return 0; }
	uint8_t *low = mmap(NULL, 2 * PG, RW, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	memcpy(low, store, (size_t)(guest_end - store));
	box = (struct box *)(low + PG);
	slot(0, CODE, low, 2 * PG, 0);
	vcpu = ioctl(vm, KVM_CREATE_VCPU, 0);
	run = mmap(NULL, (size_t)ioctl(kvm, KVM_GET_VCPU_MMAP_SIZE, 0), RW, MAP_SHARED, vcpu, 0);
	struct kvm_sregs s;
	ioctl(vcpu, KVM_GET_SREGS, &s);
	struct kvm_segment d = { .limit = 0xffffffff, .selector = 16, .type = 3, .present = 1, .db = 1, .s = 1, .g = 1 };
	s.ds = s.es = s.fs = s.gs = s.ss = d;
	d.selector = 8;
	d.type = 11;
	s.cs = d;
	s.cr0 |= 1;
	CHECK(ioctl(vcpu, KVM_SET_SREGS, &s) == 0, "KVM_SET_SREGS: %s", strerror(errno));
	return 1;
}

/* run prog over n pages at gpa; the registers it ends with in *r. 0, or an errno */
static int guest(const uint8_t *prog, uint32_t gpa, uint32_t n, uint32_t word, uint32_t value, struct kvm_regs *r)
{
	memset(r, 0, sizeof(*r));
	r->rip = CODE + (uint64_t)(prog - store);
	r->rflags = 2;
	r->rsi = gpa;
	r->rcx = n;
	r->rdx = 4 * word;
	r->rax = value;
	r->rdi = BOX;
	if (ioctl(vcpu, KVM_SET_REGS, r)) return errno;
	int e;
	do e = ioctl(vcpu, KVM_RUN, 0) ? errno : 0; while (e == EINTR);
	if (!e && run->exit_reason != KVM_EXIT_HLT) e = 1000 + (int)run->exit_reason;
	ioctl(vcpu, KVM_GET_REGS, r);
	return e;
}

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void *anon(size_t size) { return mmap(NULL, size, RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); }

/* the program writes to n pages at m, and the guest reads them at gpa */
static void program_writes(const char *when, uint32_t *m, uint32_t gpa, uint32_t n)
{
	static uint32_t v = 0x100;
	struct kvm_regs r;
	v++;
	for (uint32_t i = 0; i < n; i++) m[i * WORDS + 2] = v;
	int e = guest(load, gpa, n, 2, v, &r);
	CHECK(!e && r.rbp == 0, "%s: the program wrote %u pages, in %u the guest does not find it (%d)", when, n, (uint32_t)r.rbp, e);
}

static void both_write(const char *when, uint32_t *m, uint32_t n)
{
	static uint32_t v = 0x1000;
	struct kvm_regs r;
	uint32_t lost = 0;
	program_writes(when, m, MEM, n);
	box->stop = 1;
	int e = guest(store, MEM, n, 3, ++v, &r);
	for (uint32_t i = 0; i < n; i++) lost += m[i * WORDS + 3] != v;
	CHECK(!e && !lost, "%s: the guest wrote %u pages, in %u the program does not find it (%d)", when, n, lost, e);
}

/* Children of one parent: each says when it has looked, and looks again when told. */
static int ready[2], go[2];
static void gate_make(void) { CHECK(pipe(ready) == 0 && pipe(go) == 0, "pipe: %s", strerror(errno)); }
static void gate_pass(void)                /* in a child */
{
	char b = 0;
	close(go[1]);
	(void)!write(ready[1], &b, 1);
	(void)!read(go[0], &b, 1);         /* ends when the parent closes its end */
}
static void gate_ready(int n)
{
	char b;
	close(ready[1]);
	while (n-- > 0 && read(ready[0], &b, 1) == 1) ;
}
static void gate_open(void) { close(ready[0]); close(go[0]); close(go[1]); }

static int child_keeps(const volatile uint32_t *m, uint32_t n, uint32_t word)
{
	static uint32_t seen[BLOCK / PG];
	for (uint32_t i = 0; i < n; i++) seen[i] = m[i * WORDS + word];
	gate_pass();
	for (uint32_t i = 0; i < n; i++) if (m[i * WORDS + word] != seen[i]) return 1;
	return 0;
}

/* One round: the guest writes to n pages of m over and over in one thread, others fork. */
enum { MOST = 32 };                        /* children of one thread */
struct round { const char *when; uint32_t *m, n; int few; volatile int done; int e; struct kvm_regs r; };
struct forker { pthread_t t; struct round *in; int forks; pid_t c[MOST]; };

static void *store_on(void *p)
{
	struct round *o = p;
	o->e = guest(store, MEM, o->n, 0, 1, &o->r);
	o->done = 1;
	return NULL;
}

/* at least `few` children, and more spread over the guest's first way through at odd
 * moments: how far apart follows from the time the guest takes for a page */
static void *fork_on(void *p)
{
	struct forker *f = p;
	struct round *o = f->in;
	double began = now(), next = 0;
	unsigned seed = (unsigned)(uintptr_t)f;
	while (f->forks < o->few || (f->forks < MOST && box->writes < o->n && !o->done)) {
		if (f->forks >= o->few && now() < next) { sched_yield(); continue; }
		double page = (now() - began) / (box->writes + 1);
		next = now() + page * (o->n / MOST) * (rand_r(&seed) % 2000) / 1000;
		pid_t c = fork();
		if (!c) _exit(child_keeps(o->m, o->n, 0));
		CHECK(c > 0, "%s: fork: %s", o->when, strerror(errno));
		if (c < 0) break;
		f->c[f->forks++] = c;
	}
	return NULL;
}

/* The children look before and after the guest has written to every page again: what
 * they got must stay as it was. Returns how many children there were. */
static int children_look(const char *when, uint32_t *m, uint32_t n, int threads, int few, int *changed)
{
	struct round o = { .when = when, .m = m, .n = n, .few = few };
	struct forker f[8] = { 0 };
	pthread_t g;
	int forks = 0;
	gate_make();
	box->stop = box->writes = 0;
	pthread_create(&g, NULL, store_on, &o);
	for (int i = 0; i < threads; i++) { f[i].in = &o; pthread_create(&f[i].t, NULL, fork_on, &f[i]); }
	for (int i = 0; i < threads; i++) { pthread_join(f[i].t, NULL); forks += f[i].forks; }
	gate_ready(forks);
	uint32_t was = box->writes;
	double end = now() + 60;
	while (box->writes - was < 2 * n && !o.done && now() < end) usleep(10000);
	CHECK(o.done || box->writes - was >= 2 * n, "%s: the guest stands still", when);
	gate_open();
	for (int i = 0; i < threads; i++)
		for (int j = 0; j < f[i].forks; j++) {
			int st = 0;
			waitpid(f[i].c[j], &st, 0);
			*changed += st == 0x100;
			CHECK(st == 0 || st == 0x100, "%s: a child ended with %x", when, st);
		}
	box->stop = 1;
	pthread_join(g, NULL);
	CHECK(o.e == 0, "%s: KVM_RUN: %d (%s)", when, o.e, strerror(o.e));
	uint32_t lost = 0;
	for (uint32_t i = 0; i < n; i++) lost += m[i * WORDS] != (uint32_t)o.r.rax;
	CHECK(o.e || !lost, "%s: %u of %u pages do not have what the guest wrote last", when, lost, n);
	return forks;
}

/* The guest has nothing of m any more: from a fork on, each side has its own. */
static void given_back(const char *when, uint32_t *m, uint32_t n, int out)
{
	uint32_t wrong = 0;
	int st = 0;
	for (uint32_t i = 0; i < n; i++) m[i * WORDS + 6] = 1;
	if (out) madvise(m, n * PG, MADV_PAGEOUT);
	gate_make();
	pid_t c = fork();
	if (!c) {
		int r = child_keeps(m, n, 6);
		for (uint32_t i = 0; i < n; i++) m[i * WORDS + 6] = 3;
		_exit(r);
	}
	gate_ready(1);
	for (uint32_t i = 0; i < n; i++) wrong += m[i * WORDS + 6] != 1;
	for (uint32_t i = 0; i < n; i++) m[i * WORDS + 6] = 2;
	gate_open();
	waitpid(c, &st, 0);
	for (uint32_t i = 0; i < n; i++) wrong += m[i * WORDS + 6] != 2;
	CHECK(st == 0 && !wrong, "%s: parent and child see each other's writes (%x, %u)", when, st, wrong);
}

/* 16 MB of swap in zram0, where there is one and this program may */
static int swap_on(void)
{
	static uint32_t h[WORDS];
	int s = open(ZSYS "disksize", O_WRONLY), sized = s >= 0 && write(s, "16M", 3) == 3;
	close(s);
	h[256] = 1;                                     /* mkswap: the version and the last page */
	h[257] = (16u << 20) / PG - 1;
	memcpy((char *)h + PG - 10, "SWAPSPACE2", 10);
	int d = sized ? open(ZRAM, O_RDWR) : -1, made = d >= 0 && pwrite(d, h, PG, 0) == PG;
	close(d);
	return made && swapon(ZRAM, 0) == 0;
}

static void swap_off(void)
{
	CHECK(swapoff(ZRAM) == 0, "swapoff: %s", strerror(errno));
	int s = open(ZSYS "reset", O_WRONLY);
	CHECK(s >= 0 && write(s, "1", 1) == 1, "zram0 reset: %s", strerror(errno));
	close(s);
}

/* what may be done to pages that the guest has already, each to memory of its own */
enum { N = 8 };
static uint32_t *guest_has(void)
{
	uint32_t *m = anon(N * PG);
	slot(1, MEM, m, N * PG, 0);
	both_write("at first", m, N);
	return m;
}

static void guest_leaves(uint32_t *m)
{
	slot(1, MEM, m, 0, 0);
	munmap(m, N * PG);
}

static void forked(void)
{
	int changed = 0;
	uint32_t *m = guest_has();
	children_look("a fork", m, N, 1, 1, &changed);
	CHECK(!changed, "a fork: what the child got changed");
	both_write("after a fork", m, N);
	guest_leaves(m);
}

static void was_read_only(void)
{
	uint32_t *m = guest_has();
	mprotect(m, N * PG, PROT_READ);
	mprotect(m, N * PG, RW);
	both_write("after it was read-only", m, N);
	guest_leaves(m);
}

/* PROT_NONE keeps what the pages hold, and the guest keeps the pages */
static void was_closed(void)
{
	uint32_t *m = guest_has(), wrong = 0;
	int st = 0;
	mprotect(m, N * PG, PROT_NONE);
	pid_t c = fork();
	if (!c) {
		mprotect(m, N * PG, RW);
		for (uint32_t i = 0; i < N; i++) m[i * WORDS + 4] = 5;
		_exit(0);
	}
	waitpid(c, &st, 0);
	mprotect(m, N * PG, RW);
	for (uint32_t i = 0; i < N; i++) wrong += m[i * WORDS + 4] != 0;
	CHECK(!st && !wrong, "closed at a fork: what the child wrote is in %u pages of the parent (%x)", wrong, st);
	both_write("after PROT_NONE, a fork and back", m, N);
	guest_leaves(m);
}

static void written_from_outside(void)
{
	uint32_t *m = guest_has(), v = 0x5a5a;
	struct iovec here = { &v, 4 }, there = { m + 5, 4 };
	ssize_t w = process_vm_writev(getpid(), &here, 1, &there, 1, 0);
	struct kvm_regs r;
	int e = guest(load, MEM, 1, 5, v, &r);
	CHECK(w == 4 && m[5] == v && !e && r.rbp == 0, "process_vm_writev: %zd, the program reads %x, the guest %s", w, m[5], r.rbp ? "does not" : "does");
	both_write("after process_vm_writev", m, N);
	guest_leaves(m);
}

static void at_two_addresses(void)
{
	uint32_t *m = guest_has();
	slot(2, AGAIN, m, N * PG, 0);
	program_writes("at a second address", m, AGAIN, N);
	both_write("after it is at a second address", m, N);
	slot(2, AGAIN, m, 0, 0);
	both_write("after the second address is gone", m, N);
	guest_leaves(m);
}

static void paged_out(void)
{
	int on = swap_on();
	uint32_t *m = guest_has();
	madvise(m, N * PG, MADV_PAGEOUT);
	both_write("after MADV_PAGEOUT", m, N);
	slot(1, MEM, m, 0, 0);
	given_back("given back", m, N, 0);
	given_back("given back and out on swap", m, N, 1);
	munmap(m, N * PG);
	if (on) swap_off();
	else printf("no swap of its own\n");
}

/* the guest may only read: what the program writes still gets there */
static void read_only(void)
{
	uint32_t *m = anon(N * PG);
	for (uint32_t i = 0; i < N; i++) m[i * WORDS] = 1;
	gate_make();
	pid_t c = fork();                               /* the child has the pages too when the guest comes */
	if (!c) _exit(child_keeps(m, N, 2));
	gate_ready(1);
	slot(1, MEM, m, N * PG, KVM_MEM_READONLY);
	struct kvm_regs r;
	int e = guest(load, MEM, N, 0, 1, &r), st = 0;
	CHECK(!e && r.rbp == 0, "a read-only slot: the guest reads something else in %u pages (%d)", (uint32_t)r.rbp, e);
	program_writes("a read-only slot, shared with a child", m, MEM, N);
	gate_open();
	waitpid(c, &st, 0);
	CHECK(st == 0, "a read-only slot: the child's page changed (%x)", st);
	c = fork();
	if (!c) _exit(0);
	waitpid(c, NULL, 0);
	program_writes("a read-only slot, after a fork", m, MEM, N);
	guest_leaves(m);
	m = anon(N * PG);
	slot(1, MEM, m, N * PG, KVM_MEM_READONLY);
	e = guest(load, MEM, N, 2, 0, &r);
	CHECK(!e && r.rbp == 0, "a read-only slot, memory never touched: %u pages are not zero (%d)", (uint32_t)r.rbp, e);
	program_writes("a read-only slot, memory never touched before", m, MEM, N);
	guest_leaves(m);
}

/* The program itself may only read its memory when the guest gets the pages, and
 * writes to it later. m has zeros. before: a child has the pages too by then. */
static pid_t child_writes_later(uint32_t *m)
{
	pid_t c = fork();
	if (!c) {
		int r = child_keeps(m, N, 2);
		mprotect(m, N * PG, RW);
		for (uint32_t i = 0; i < N; i++) m[i * WORDS + 4] = 5;
		_exit(r);
	}
	return c;
}

static void written_later(const char *what, uint32_t *m, int before)
{
	char when[80];
	struct kvm_regs r;
	uint32_t wrong = 0;
	int st = 0, st2 = 0;
	snprintf(when, sizeof(when), "%s read-only at first%s", what, before ? ", shared with a child" : "");
	mprotect(m, N * PG, PROT_READ);
	gate_make();
	pid_t c = before ? child_writes_later(m) : 0;
	slot(1, MEM, m, N * PG, KVM_MEM_READONLY);
	int e = guest(load, MEM, N, 4, 0, &r);
	CHECK(!e && r.rbp == 0, "%s: the guest reads something else in %u pages (%d)", when, (uint32_t)r.rbp, e);
	pid_t d = child_writes_later(m);
	gate_ready(1 + before);
	mprotect(m, N * PG, RW);
	program_writes(when, m, MEM, N);
	gate_open();
	if (c) waitpid(c, &st, 0);
	waitpid(d, &st2, 0);
	for (uint32_t i = 0; i < N; i++) wrong += m[i * WORDS + 4] != 0;
	CHECK(!st && !st2 && !wrong, "%s: parent and child see each other's writes (%x, %x, %u)", when, st, st2, wrong);
	program_writes(when, m, MEM, N);
	slot(1, MEM, m, 0, 0);
	munmap(m, N * PG);
}

static void read_only_at_first(void)
{
	for (int before = 0; before < 2; before++) {
		uint32_t *m = anon(N * PG), of_file = 0;
		for (uint32_t i = 0; i < N; i++) m[i * WORDS] = 1;
		written_later("memory", m, before);
		int f = memfd_create("pinwrite", MFD_CLOEXEC);
		CHECK(f >= 0 && ftruncate(f, N * PG) == 0, "memfd: %s", strerror(errno));
		written_later("a file mapped private,", mmap(NULL, N * PG, PROT_READ, MAP_PRIVATE, f, 0), before);
		CHECK(pread(f, &of_file, 4, 8) == 4 && !of_file, "a file mapped private: a write went to the file (%x)", of_file);
		close(f);
	}
}

/* Some pages of a 2 MB block are the guest's, the rest of the block is not */
static void in_a_block(void)
{
	char *all = anon(3 * BLOCK), *at = (char *)(((uintptr_t)all + BLOCK - 1) & ~(uintptr_t)(BLOCK - 1));
	uint32_t *m = (uint32_t *)(at + 100 * PG), *rest = (uint32_t *)at;
	int changed = 0;
	memset(at, 0, BLOCK);
	slot(1, MEM, m, N * PG, 0);
	both_write("before MADV_HUGEPAGE", m, N);
	madvise(at, BLOCK, MADV_HUGEPAGE);
	both_write("after MADV_HUGEPAGE", m, N);
	slot(1, MEM, m, 0, 0);
	madvise(at, BLOCK, MADV_HUGEPAGE);              /* the guest has none now: a block it is */
	slot(1, MEM, m, N * PG, 0);
	both_write("in a 2 MB block", m, N);
	children_look("a 2 MB block and a fork", m, N, 1, 2, &changed);
	CHECK(!changed, "a 2 MB block: what a child got at a fork changed");
	both_write("in a 2 MB block, after a fork", m, N);
	rest[0] = 7;
	pid_t c = fork();
	if (!c) { rest[0] = 8; rest[200 * WORDS] = 9; _exit(rest[0] != 8); }
	waitpid(c, NULL, 0);
	CHECK(rest[0] == 7 && rest[200 * WORDS] == 0, "the rest of the block: %u %u", rest[0], rest[200 * WORDS]);
	both_write("in a 2 MB block, after a second fork", m, N);
	slot(1, MEM, m, 0, 0);
	munmap(all, 3 * BLOCK);
}

/* Forks while the guest touches each page for the first time. In every other round
 * the program has written to the memory before: then the first fork shares it, and
 * the guest's touch has to make a copy first. */
enum { FRESH = 128 };
static void at_first_touch(double seconds, int threads)
{
	int rounds = 0, forks = 0, changed = 0;
	uint32_t apart = 0;
	for (double end = now() + seconds; now() < end; rounds++) {
		uint32_t *m = anon(FRESH * PG), v = 0x1000 + (uint32_t)rounds;
		struct kvm_regs r;
		for (uint32_t i = 0; (rounds & 1) && i < FRESH; i++) m[i * WORDS] = 1u << 30;
		slot(1, MEM, m, FRESH * PG, 0);
		forks += children_look("at the first touch", m, FRESH, threads, 2, &changed);
		for (uint32_t i = 0; i < FRESH; i++) m[i * WORDS + 1] = v;
		int e = guest(load, MEM, FRESH, 1, v, &r);
		CHECK(!e, "KVM_RUN: %d", e);
		apart += (uint32_t)r.rbp;
		slot(1, MEM, m, 0, 0);
		munmap(m, FRESH * PG);
	}
	printf("%d forks at the first touch of %d pages\n", forks, rounds * FRESH);
	CHECK(!changed, "what %d of %d children got changed", changed, forks);
	CHECK(!apart, "%u of %d pages are not the guest's any more", apart, rounds * FRESH);
}

/* Other threads give the pages back all the time, also in the moment between their
 * coming in and the guest having them: it gets every one all the same. */
static volatile int giving;
static void *give_back(void *m)
{
	while (giving) madvise(m, N * PG, MADV_DONTNEED);
	return NULL;
}

static void given_back_meanwhile(double seconds, int threads)
{
	uint32_t *m = anon(N * PG), rounds = 0, failed = 0;
	struct kvm_regs r;
	pthread_t t[8];
	int e = 0;
	giving = 1;
	for (int i = 0; i < threads; i++) pthread_create(&t[i], NULL, give_back, m);
	for (double end = now() + seconds; now() < end; rounds++) {
		slot(1, MEM, m, N * PG, 0);
		box->stop = 1;
		int now_e = guest(store, MEM, N, 0, 1, &r);
		if (now_e) { e = now_e; failed++; }
		slot(1, MEM, m, 0, 0);
	}
	giving = 0;
	for (int i = 0; i < threads; i++) pthread_join(t[i], NULL);
	munmap(m, N * PG);
	printf("%u rounds of %d pages given back meanwhile\n", rounds, N);
	CHECK(!failed, "pages given back meanwhile: %u of %u KVM_RUNs failed: %d (%s)", failed, rounds, e, strerror(e));
}

int main(int argc, char **argv)
{
	double seconds = argc > 1 && atof(argv[1]) > 0 ? atof(argv[1]) : 3;
	int threads = argc > 2 && atoi(argv[2]) > 0 && atoi(argv[2]) <= 8 ? atoi(argv[2]) : 4;
	setvbuf(stdout, NULL, _IONBF, 0);
	if (!guest_make()) { puts(fails ? "FAIL" : "SKIP"); return fails != 0; }
	forked();
	was_read_only();
	was_closed();
	written_from_outside();
	at_two_addresses();
	paged_out();
	read_only();
	read_only_at_first();
	in_a_block();
	at_first_touch(seconds, threads);
	given_back_meanwhile(seconds, threads);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
#else
int main(void)
{
	puts("SKIP");
	return 0;
}
#endif
