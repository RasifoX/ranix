/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * vm.c: virtual memory with Windows rules (64 KB granularity, reserve and
 * commit, guard pages) on top of mmap. Each allocation is a region; its pages
 * are described by runs of equal protection, so a 256 GB reservation costs
 * as little as a small one.
 */
#include "standin.h"
#include <sys/mman.h>

struct run { uint32_t start, count, prot; };    /* prot 0 = reserved */

struct region {
	uint64_t base, size;
	uint32_t kind, allocprot;
	struct run *runs;
	int nruns, cap;
};

static struct region **regs;
static int nregs, capregs;
static pthread_mutex_t vmlock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t arena_lo = 0x10000000000ull, arena_hi = 0x7e0000000000ull, hint;

/* a program without the large-address flag gets nothing above 2 GB, as on Windows */
void vm_limit_2g(void) { arena_lo = 0x20000000; arena_hi = 0x7ffe0000; hint = 0; }

int win_to_prot(uint32_t p)
{
	if (p & PAGE_GUARD) return PROT_NONE;
	switch (p & 0xff) {
	case PAGE_READONLY: return PROT_READ;
	case PAGE_READWRITE: case PAGE_WRITECOPY: return PROT_READ | PROT_WRITE;
	case PAGE_EXECUTE: case PAGE_EXECUTE_READ: return PROT_READ | PROT_EXEC;
	case PAGE_EXECUTE_READWRITE: case PAGE_EXECUTE_WRITECOPY: return PROT_READ | PROT_WRITE | PROT_EXEC;
	default: return PROT_NONE;
	}
}

static bool prot_valid(uint32_t p)
{
	uint32_t b = p & 0xff;
	return b && !(b & (b - 1));
}

/* index of the first region that ends above addr */
static int reg_index(uint64_t addr)
{
	int lo = 0, hi = nregs;
	while (lo < hi) {
		int m = (lo + hi) / 2;
		if (regs[m]->base + regs[m]->size <= addr) lo = m + 1;
		else hi = m;
	}
	return lo;
}

static struct region *reg_find(uint64_t addr)
{
	int i = reg_index(addr);
	return i < nregs && regs[i]->base <= addr ? regs[i] : NULL;
}

static struct region *reg_add(uint64_t base, uint64_t size, uint32_t kind, uint32_t allocprot, uint32_t prot)
{
	struct region *r = calloc(1, sizeof *r);
	if (nregs == capregs) regs = realloc(regs, (capregs = capregs ? capregs * 2 : 256) * sizeof *regs);
	if (!r || !regs) die("out of memory");
	*r = (struct region){ .base = base, .size = size, .kind = kind, .allocprot = allocprot, .cap = 4 };
	r->runs = malloc(4 * sizeof *r->runs);
	r->runs[0] = (struct run){ 0, size / PAGE, prot };
	r->nruns = 1;
	int i = reg_index(base);
	memmove(regs + i + 1, regs + i, (nregs - i) * sizeof *regs);
	regs[i] = r;
	nregs++;
	return r;
}

static void reg_del(struct region *r)
{
	int i = reg_index(r->base);
	memmove(regs + i, regs + i + 1, (nregs - i - 1) * sizeof *regs);
	nregs--;
	if (r->base < hint) hint = r->base;
	free(r->runs);
	free(r);
}

static int run_index(struct region *r, uint32_t page)
{
	int lo = 0, hi = r->nruns - 1;
	while (lo < hi) {
		int m = (lo + hi + 1) / 2;
		if (r->runs[m].start <= page) lo = m;
		else hi = m - 1;
	}
	return lo;
}

/* make page the first page of a run */
static int run_split(struct region *r, uint32_t page)
{
	if (page >= r->size / PAGE) return r->nruns;
	int i = run_index(r, page);
	if (r->runs[i].start == page) return i;
	if (r->nruns == r->cap) r->runs = realloc(r->runs, (r->cap *= 2) * sizeof *r->runs);
	memmove(r->runs + i + 1, r->runs + i, (r->nruns - i) * sizeof *r->runs);
	r->nruns++;
	r->runs[i].count = page - r->runs[i].start;
	r->runs[i + 1].count -= r->runs[i].count;
	r->runs[i + 1].start = page;
	return i + 1;
}

static void run_set(struct region *r, uint32_t page, uint32_t n, uint32_t prot)
{
	int a = run_split(r, page), b = run_split(r, page + n);
	a = run_index(r, page);
	r->runs[a] = (struct run){ page, n, prot };
	memmove(r->runs + a + 1, r->runs + b, (r->nruns - b) * sizeof *r->runs);
	r->nruns -= b - a - 1;
	/* join equal neighbours */
	if (a + 1 < r->nruns && r->runs[a + 1].prot == prot) {
		r->runs[a].count += r->runs[a + 1].count;
		memmove(r->runs + a + 1, r->runs + a + 2, (r->nruns - a - 2) * sizeof *r->runs);
		r->nruns--;
	}
	if (a && r->runs[a - 1].prot == prot) {
		r->runs[a - 1].count += r->runs[a].count;
		memmove(r->runs + a, r->runs + a + 1, (r->nruns - a - 1) * sizeof *r->runs);
		r->nruns--;
	}
}

static void *try_map(uint64_t at, uint64_t size)
{
	void *p = mmap((void *)at, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
	if (p == MAP_FAILED) return NULL;
	if ((uint64_t)p != at) { munmap(p, size); return NULL; }        /* old kernels ignore the flag */
	return p;
}

/* reserve size bytes of address space at want (0 = anywhere), 64 KB aligned (vmlock held) */
static void *place(uint64_t want, uint64_t size)
{
	size = UP(size, PAGE);
	if (want) return try_map(want, size);
	uint64_t at = hint > arena_lo ? UP(hint, GRAN) : arena_lo;
	for (int i = reg_index(at); at + size <= arena_hi; ) {
		while (i < nregs && regs[i]->base < at + size) { at = UP(regs[i]->base + regs[i]->size, GRAN); i++; }
		if (at + size > arena_hi) break;
		void *p = try_map(at, size);
		if (p) { if (size <= GRAN) hint = at + UP(size, GRAN); return p; }
		at += GRAN * 16;                                        /* something of the ELF side is there */
		i = reg_index(at);
	}
	return NULL;
}

void *vm_place(uint64_t want, uint64_t size)
{
	mutex_lock(&vmlock);
	void *p = place(want, size);
	mutex_unlock(&vmlock);
	return p;
}

/* record a mapping made by the image loader or a section view */
void vm_note(void *base, uint64_t size, uint32_t kind, uint32_t allocprot)
{
	mutex_lock(&vmlock);
	reg_add((uint64_t)base, UP(size, PAGE), kind, allocprot, allocprot);
	mutex_unlock(&vmlock);
}

void vm_note_range(void *base, uint64_t size, uint32_t prot)
{
	mutex_lock(&vmlock);
	struct region *r = reg_find((uint64_t)base);
	if (r) run_set(r, ((uint64_t)base - r->base) / PAGE, UP(size, PAGE) / PAGE, prot);
	mutex_unlock(&vmlock);
}

void vm_forget(void *base)
{
	mutex_lock(&vmlock);
	struct region *r = reg_find((uint64_t)base);
	if (r) { munmap((void *)r->base, r->size); reg_del(r); }
	mutex_unlock(&vmlock);
}

/* reserve and commit in one go; used for TEBs, stacks and by NtAllocateVirtualMemory */
void *vm_alloc(uint64_t base, uint64_t size, uint32_t type, uint32_t prot, uint32_t kind)
{
	mutex_lock(&vmlock);
	size = UP(size, PAGE);
	void *p = place(base, size);
	if (p) {
		reg_add((uint64_t)p, size, kind, prot, type & MEM_COMMIT ? prot : 0);
		if (type & MEM_COMMIT) mprotect(p, size, win_to_prot(prot));
	}
	mutex_unlock(&vmlock);
	return p;
}

bool vm_guard_hit(uint64_t addr)
{
	bool hit = false;
	mutex_lock(&vmlock);
	struct region *r = reg_find(addr);
	if (r) {
		uint32_t page = (addr - r->base) / PAGE, prot = r->runs[run_index(r, page)].prot;
		if (prot & PAGE_GUARD) {
			prot &= ~PAGE_GUARD;
			run_set(r, page, 1, prot);
			mprotect((void *)DOWN(addr, PAGE), PAGE, win_to_prot(prot));
			hit = true;
		}
	}
	mutex_unlock(&vmlock);
	return hit;
}

NTSTATUS vm_probe(uint64_t addr, uint64_t size, bool write)
{
	uint64_t end = addr + size;
	NTSTATUS st = STATUS_SUCCESS;
	bool guard = false;
	if (!size) return st;
	if (end < addr) return STATUS_ACCESS_VIOLATION;
	mutex_lock(&vmlock);
	for (uint64_t at = addr; at < end && !st; ) {
		struct region *r = reg_find(at);
		if (!r) { st = STATUS_ACCESS_VIOLATION; break; }
		struct run *u = &r->runs[run_index(r, (at - r->base) / PAGE)];
		if (u->prot & PAGE_GUARD) { guard = true; st = STATUS_GUARD_PAGE_VIOLATION; addr = at; }
		else if (!(win_to_prot(u->prot) & (write ? PROT_WRITE : PROT_READ))) st = STATUS_ACCESS_VIOLATION;
		at = r->base + (u->start + (uint64_t)u->count) * PAGE;
	}
	mutex_unlock(&vmlock);
	if (guard) vm_guard_hit(addr);
	return st;
}

static MSABI NTSTATUS NtAllocateVirtualMemory(HANDLE proc, void **base, uint64_t zero, uint64_t *size, uint32_t type, uint32_t prot)
{
	uint64_t b = (uint64_t)*base, n = *size;
	NTSTATUS st = STATUS_SUCCESS;
	(void)zero;
	if (proc != (HANDLE)-1) return STATUS_NOT_SUPPORTED;
	if (!n) return STATUS_INVALID_PARAMETER;
	if (!prot_valid(prot)) return STATUS_INVALID_PAGE_PROTECTION;
	if (type & MEM_WRITE_WATCH) return STATUS_NOT_SUPPORTED;
	if (type & (MEM_RESET | MEM_RESET_UNDO)) return STATUS_SUCCESS;
	if (!(type & (MEM_COMMIT | MEM_RESERVE))) return STATUS_INVALID_PARAMETER;
	if ((type & MEM_RESERVE) || !b) {
		uint64_t at = DOWN(b, GRAN);
		n = UP(n + (b - at), PAGE);
		void *p = vm_alloc(at, n, type, prot, MEM_PRIVATE);
		if (!p) return b ? STATUS_CONFLICTING_ADDRESSES : STATUS_NO_MEMORY;
		*base = p;
		*size = n;
		return STATUS_SUCCESS;
	}
	n = UP(b + n, PAGE) - DOWN(b, PAGE);
	b = DOWN(b, PAGE);
	mutex_lock(&vmlock);
	struct region *r = reg_find(b);
	if (!r || b + n > r->base + r->size) st = STATUS_CONFLICTING_ADDRESSES;
	else if (mprotect((void *)b, n, win_to_prot(prot))) st = STATUS_NO_MEMORY;
	else run_set(r, (b - r->base) / PAGE, n / PAGE, prot);
	mutex_unlock(&vmlock);
	if (!st) { *base = (void *)b; *size = n; }
	return st;
}

static NTSTATUS release(struct region *r, uint64_t b, uint64_t n)
{
	uint64_t end = r->base + r->size;
	munmap((void *)b, n);
	if (b == r->base && n == r->size) { reg_del(r); return STATUS_SUCCESS; }
	if (b == r->base) {
		/* keep the tail as its own region, with its runs */
		uint32_t cut = n / PAGE;
		int i = run_split(r, cut);
		memmove(r->runs, r->runs + i, (r->nruns - i) * sizeof *r->runs);
		r->nruns -= i;
		for (int k = 0; k < r->nruns; k++) r->runs[k].start -= cut;
		r->base += n; r->size -= n;
		return STATUS_SUCCESS;
	}
	uint32_t keep = (b - r->base) / PAGE;
	int i = run_split(r, keep);
	if (b + n < end) {
		struct region *t = reg_add(b + n, end - b - n, r->kind, r->allocprot, 0);
		int k = run_split(r, keep + n / PAGE);
		t->runs = realloc(t->runs, (t->cap = r->nruns - k + 4) * sizeof *t->runs);
		t->nruns = r->nruns - k;
		memcpy(t->runs, r->runs + k, t->nruns * sizeof *t->runs);
		for (int j = 0; j < t->nruns; j++) t->runs[j].start -= keep + n / PAGE;
	}
	r->nruns = i;
	r->size = b - r->base;
	return STATUS_SUCCESS;
}

static MSABI NTSTATUS NtFreeVirtualMemory(HANDLE proc, void **base, uint64_t *size, uint32_t type)
{
	uint64_t b = DOWN((uint64_t)*base, PAGE), n = *size;
	NTSTATUS st = STATUS_SUCCESS;
	if (proc != (HANDLE)-1) return STATUS_NOT_SUPPORTED;
	mutex_lock(&vmlock);
	struct region *r = reg_find(b);
	if (!r) st = ((NTSTATUS)0xC00000A0);
	else if (r->kind != MEM_PRIVATE) st = STATUS_INVALID_PARAMETER;
	else if (n && b + n > r->base + r->size) st = STATUS_UNABLE_TO_FREE_VM;
	else if (!n && b != r->base) st = ((NTSTATUS)0xC000009F);
	else {
		n = n ? UP((uint64_t)*base + n, PAGE) - b : r->size;
		if (type == MEM_DECOMMIT) {
			mmap((void *)b, n, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
			run_set(r, (b - r->base) / PAGE, n / PAGE, 0);
		} else if (type == MEM_RELEASE) st = release(r, b, n);
		else st = STATUS_INVALID_PARAMETER;
	}
	mutex_unlock(&vmlock);
	if (!st) { *base = (void *)b; *size = n; }
	return st;
}

static MSABI NTSTATUS NtProtectVirtualMemory(HANDLE proc, void **base, uint64_t *size, uint32_t prot, uint32_t *old)
{
	uint64_t b = DOWN((uint64_t)*base, PAGE), n = UP((uint64_t)*base + *size, PAGE) - b;
	NTSTATUS st = STATUS_SUCCESS;
	if (proc != (HANDLE)-1) return STATUS_NOT_SUPPORTED;
	if (!prot_valid(prot)) return STATUS_INVALID_PAGE_PROTECTION;
	mutex_lock(&vmlock);
	struct region *r = reg_find(b);
	if (!r) {
		/* memory of the ELF side */
		if (mprotect((void *)b, n, win_to_prot(prot))) st = STATUS_CONFLICTING_ADDRESSES;
		*old = PAGE_READWRITE;
	} else if (b + n > r->base + r->size) st = STATUS_CONFLICTING_ADDRESSES;
	else {
		uint32_t p = (b - r->base) / PAGE;
		int i = run_index(r, p);
		*old = r->runs[i].prot;
		for (; i < r->nruns && r->runs[i].start < p + n / PAGE; i++) if (!r->runs[i].prot) st = STATUS_NOT_COMMITTED;
		if (!st && mprotect((void *)b, n, win_to_prot(prot))) st = STATUS_ACCESS_DENIED;
		if (!st) run_set(r, p, n / PAGE, prot);
	}
	mutex_unlock(&vmlock);
	if (!st) { *base = (void *)b; *size = n; }
	return st;
}

/* what Linux has at addr outside our regions; end of the hole or mapping in *end */
static uint32_t linux_map(uint64_t addr, uint64_t *start, uint64_t *end)
{
	FILE *f = fopen("/proc/self/maps", "re");
	char l[512], p[5];
	uint64_t a, b;
	uint32_t prot = 0;
	*end = 0x7fffffff0000ull;
	while (f && fgets(l, sizeof l, f)) {
		if (sscanf(l, "%lx-%lx %4s", &a, &b, p) != 3 || b <= addr) continue;
		if (a > addr) { *end = a; break; }
		*start = a; *end = b;
		prot = p[2] == 'x' ? (p[1] == 'w' ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ) : p[1] == 'w' ? PAGE_READWRITE : p[0] == 'r' ? PAGE_READONLY : PAGE_NOACCESS;
		break;
	}
	if (f) fclose(f);
	return prot;
}

static void query_basic(uint64_t a, MEMORY_BASIC_INFORMATION *m)
{
	int i = reg_index(a);
	struct region *r = i < nregs && regs[i]->base <= a ? regs[i] : NULL;
	memset(m, 0, sizeof *m);
	m->BaseAddress = (void *)a;
	if (r) {
		struct run *u = &r->runs[run_index(r, (a - r->base) / PAGE)];
		m->AllocationBase = (void *)r->base;
		m->AllocationProtect = r->allocprot;
		m->RegionSize = r->base + (u->start + (uint64_t)u->count) * PAGE - a;
		m->State = u->prot ? MEM_COMMIT : MEM_RESERVE;
		m->Protect = u->prot;
		m->Type = r->kind;
		return;
	}
	uint64_t start = 0, end;
	uint32_t prot = linux_map(a, &start, &end);
	if (i < nregs && regs[i]->base < end) end = regs[i]->base;
	m->RegionSize = end - a;
	if (!prot) { m->State = MEM_FREE; m->Protect = PAGE_NOACCESS; return; }
	m->AllocationBase = (void *)start;
	m->AllocationProtect = m->Protect = prot;
	m->State = MEM_COMMIT;
	m->Type = MEM_MAPPED;
}

/* the file mapped at a, as "\\Device\\HarddiskVolume1\\..." (the volumes of QueryDosDevice) in a UNICODE_STRING */
static NTSTATUS query_name(uint64_t a, void *buf, uint64_t len, uint64_t *ret)
{
	FILE *f = fopen("/proc/self/maps", "re");
	char l[4400], rest[4200], full[4300];
	uint64_t s, e;
	int at = 0;
	char drive = 0;
	while (f && !drive && fgets(l, sizeof l, f)) {
		if (sscanf(l, "%lx-%lx %*s %*s %*s %*s %n", &s, &e, &at) != 2 || a < s || a >= e || l[at] != '/') continue;
		l[strcspn(l, "\n")] = 0;
		drive = unix_to_dos(l + at, rest, sizeof rest);
	}
	if (f) fclose(f);
	if (!drive) return (NTSTATUS)0xC0000141;          /* STATUS_INVALID_ADDRESS */
	int n = snprintf(full, sizeof full, "\\Device\\HarddiskVolume%c%s%s", '1' + ((drive | 32) == 'z'), rest[0] == '\\' ? "" : "\\", rest);
	WCHAR w[4300];
	int k = (int)utf8_utf16(full, (size_t)n, w, 4299);
	uint64_t need = 16 + (uint64_t)k * 2 + 2;
	if (ret) *ret = need;
	if (len < need) return len < 16 ? STATUS_INFO_LENGTH_MISMATCH : STATUS_BUFFER_OVERFLOW;
	struct { uint16_t len, max; uint32_t pad; void *p; } *u = buf;
	u->len = (uint16_t)(k * 2); u->max = (uint16_t)(k * 2 + 2); u->p = (char *)buf + 16;
	w[k] = 0;
	memcpy(u->p, w, (size_t)k * 2 + 2);
	return STATUS_SUCCESS;
}

static MSABI NTSTATUS NtQueryVirtualMemory(HANDLE proc, void *addr, int cls, void *buf, uint64_t len, uint64_t *ret)
{
	uint64_t a = DOWN((uint64_t)addr, PAGE);
	if (proc != (HANDLE)-1) return STATUS_NOT_SUPPORTED;
	if (a >= 0x7fffffff0000ull) return STATUS_INVALID_PARAMETER;
	if (cls == 4) {
		/* working set: say "resident" for what is committed */
		struct { uint64_t va, attr; } *w = buf;
		for (uint64_t i = 0; i < len / 16; i++) w[i].attr = 1 | 1 << 1;
		return STATUS_SUCCESS;
	}
	if (cls == 2) return query_name(a, buf, len, ret);
	if (cls != 0) return STATUS_INVALID_INFO_CLASS;
	if (len < sizeof(MEMORY_BASIC_INFORMATION)) return STATUS_INFO_LENGTH_MISMATCH;
	mutex_lock(&vmlock);
	query_basic(a, buf);
	mutex_unlock(&vmlock);
	if (ret) *ret = sizeof(MEMORY_BASIC_INFORMATION);
	return STATUS_SUCCESS;
}

static MSABI NTSTATUS NtReadVirtualMemory(HANDLE proc, const void *from, void *to, uint64_t n, uint64_t *got)
{
	int p[2];
	NTSTATUS st = STATUS_SUCCESS;
	if (proc != (HANDLE)-1) return STATUS_NOT_SUPPORTED;
	/* a pipe finds unreadable pages without a fault */
	if (pipe(p)) return errno_status(errno);
	uint64_t done = 0;
	while (done < n) {
		uint64_t c = n - done > 4096 ? 4096 : n - done;
		if (write(p[1], (const char *)from + done, c) != (ssize_t)c || read(p[0], (char *)to + done, c) != (ssize_t)c) { st = (NTSTATUS)0x8000000d; break; }
		done += c;
	}
	close(p[0]); close(p[1]);
	if (got) *got = done;
	return st;
}

static MSABI NTSTATUS NtWriteVirtualMemory(HANDLE proc, void *to, const void *from, uint64_t n, uint64_t *got)
{
	return NtReadVirtualMemory(proc, from, to, n, got);
}

static MSABI NTSTATUS NtFlushInstructionCache(HANDLE proc, const void *a, uint64_t n) { (void)proc; (void)a; (void)n; return STATUS_SUCCESS; }

static MSABI void NtFlushProcessWriteBuffers(void)
{
	/* membarrier(PRIVATE_EXPEDITED); registered in vm_init */
	syscall(324, 8, 0, 0);
}

static MSABI NTSTATUS NtLockVirtualMemory(HANDLE proc, void **base, uint64_t *size, uint32_t type) { (void)proc; (void)base; (void)size; (void)type; return STATUS_SUCCESS; }

static MSABI NTSTATUS NtFlushVirtualMemory(HANDLE proc, void **base, uint64_t *size, IO_STATUS_BLOCK *io)
{
	(void)proc;
	uint64_t b = DOWN((uint64_t)*base, PAGE), n = *size;
	if (!n) {
		mutex_lock(&vmlock);
		struct region *r = reg_find(b);
		if (r) n = r->base + r->size - b;
		mutex_unlock(&vmlock);
	}
	io->Status = msync((void *)b, n, MS_SYNC) ? errno_status(errno) : 0;
	io_info(io, 0);
	return io->Status;
}

void vm_init(void) { syscall(324, 16, 0, 0); }

const struct call vm_calls[] = {
#define C(n, f) { n, #f, f }
	C(0x040, NtAllocateVirtualMemory), C(0x041, NtFreeVirtualMemory), C(0x042, NtProtectVirtualMemory), C(0x043, NtQueryVirtualMemory),
	C(0x044, NtReadVirtualMemory), C(0x045, NtWriteVirtualMemory), C(0x046, NtFlushInstructionCache), C(0x047, NtFlushProcessWriteBuffers),
	C(0x048, NtLockVirtualMemory), { 0x049, "NtUnlockVirtualMemory", NtLockVirtualMemory }, C(0x055, NtFlushVirtualMemory),
	{ 0, NULL, NULL }
};
