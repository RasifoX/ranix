/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* MIPS numbers most errno values its own way (EAGAIN 11 as everywhere, but
 * ENOSYS 89, EDEADLK 45, ENOTEMPTY 93...). The kernel works in the generic
 * numbers; a syscall's error is renumbered here, on the way out, for o32's
 * libc. The table: generic errno -> MIPS errno (Linux's two errno.h). */
#include <asm/context.h>

static const unsigned short errno_mips[] = {
	0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24,
	25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 45, 78, 46, 89, 93, 90, 41, 35, 36, 37, 38, 39,
	40, 41, 42, 43, 44, 50, 51, 52, 53, 54, 55, 58, 59, 60, 61, 62, 63, 64, 65, 66, 67, 68,
	69, 70, 71, 74, 73, 77, 79, 80, 81, 82, 83, 84, 85, 86, 87, 88, 91, 92, 94, 95, 96, 97,
	98, 99, 120, 121, 122, 123, 124, 125, 126, 127, 128, 129, 130, 131, 132, 133, 134, 143,
	144, 145, 146, 147, 148, 149, 150, 151, 135, 137, 138, 139, 140, 1133, 159, 160, 158, 161,
	162, 163, 164, 165, 166, 167, 168
};

/* An errno value as mips numbers it, wherever it reaches the user: a call's
 * result, and the ones written as data (SO_ERROR, an io_uring completion,
 * si_errno). The bound counted bytes, not entries: past 134 it read beyond
 * the table. */
int arch_errno_value(int e)
{
	return e >= 0 && (unsigned)e < sizeof errno_mips / sizeof errno_mips[0] ? errno_mips[e] : e;
}

/* The other way: the generic errno that arch_errno_value turns into e, for an
 * errno the user wrote in the ABI's numbers (a seccomp filter's RET_ERRNO).
 * A number the table never gives stays as it is. */
int arch_errno_generic(int e)
{
	for (unsigned i = 0; i < sizeof errno_mips / sizeof errno_mips[0]; i++)
		if (errno_mips[i] == e) return (int)i;
	return e;
}

void mips_syscall_ret(arch_context_t *ctx, long v)
{
	if ((unsigned long)v >= (unsigned long)-4095L) {
		ctx->regs[2] = (uint32_t)arch_errno_value((int)-v);
		ctx->regs[7] = 1;
	} else {
		ctx->regs[2] = (uint32_t)v;
		ctx->regs[7] = 0;
	}
}

/* mmap flags: MIPS (Linux arch/mips uapi mman.h) -> generic */
int arch_mmap_flags(int f)
{
	static const struct { int abi, gen; } m[] = {
		{ 0x0400, 0x4000 },     /* NORESERVE */
		{ 0x0800, 0x0020 },     /* ANONYMOUS */
		{ 0x1000, 0x0100 },     /* GROWSDOWN */
		{ 0x2000, 0x0800 },     /* DENYWRITE */
		{ 0x4000, 0x1000 },     /* EXECUTABLE */
		{ 0x8000, 0x2000 },     /* LOCKED */
		{ 0x10000, 0x8000 },    /* POPULATE */
		{ 0x20000, 0x10000 },   /* NONBLOCK */
		{ 0x40000, 0x20000 },   /* STACK */
		{ 0x80000, 0x40000 },   /* HUGETLB */
	};
	int g = f & ~(0x0400 | 0x0800 | 0x1000 | 0x2000 | 0x4000 | 0x8000 | 0x10000 | 0x20000 | 0x40000 | 0x80000 | 0xe0);
	for (unsigned i = 0; i < sizeof m / sizeof m[0]; i++)
		if (f & m[i].abi) g |= m[i].gen;
	return g;   /* SHARED, PRIVATE, FIXED, FIXED_NOREPLACE, huge sizes: the same */
}

/* struct sigaction: o32 {flags, handler, mask[]} <-> the kernel's sigaction_t */
#include <kernel/proc.h>

static uint64_t sa_flags_in(uint32_t f)
{
	uint64_t g = f & ~(8u | 0x10000u);
	if (f & 8u)       g |= 4;          /* SA_SIGINFO */
	if (f & 0x10000u) g |= 2;          /* SA_NOCLDWAIT */
	return g;
}

static uint32_t sa_flags_out(uint64_t g)
{
	uint32_t f = (uint32_t)g & ~(4u | 2u);
	if (g & 4) f |= 8u;
	if (g & 2) f |= 0x10000u;
	return f;
}

void arch_sigaction_in(void *k, const void *u)
{
	const uint32_t *w = u;
	sigaction_t *a = k;
	a->sa_flags = sa_flags_in(w[0]);
	a->sa_handler = (void (*)(int))(uintptr_t)w[1];
	a->sa_restorer = 0;
	a->sa_mask = (uint64_t)w[2] | (uint64_t)w[3] << 32;   /* signals 1-32, then 33-64 */
}

void arch_sigaction_out(void *u, const void *k)
{
	uint32_t *w = u;
	const sigaction_t *a = k;
	w[0] = sa_flags_out(a->sa_flags);
	w[1] = (uint32_t)(uintptr_t)a->sa_handler;
	w[2] = (uint32_t)a->sa_mask;
	w[3] = (uint32_t)(a->sa_mask >> 32);
}

/* ── sockets ─────────────────────────────────────────────────────────── */
#include <kernel/hal.h>

/* type and flags: STREAM and DGRAM swap places; SOCK_NONBLOCK is O_NONBLOCK
 * (0x80) here, 0x800 generic; SOCK_CLOEXEC agrees */
int arch_sock_type(int t)
{
	int ty = t & 0xf, fl = t & ~0xf, g = ty;
	if (ty == 1) g = 2;        /* SOCK_DGRAM */
	else if (ty == 2) g = 1;   /* SOCK_STREAM */
	if (fl & 0x80) { fl &= ~0x80; fl |= 0x800; }
	return g | fl;
}

static const struct { int abi, gen; } so_map[] = {
	{ 0x0004, 2 },  { 0x1008, 3 },  { 0x1007, 4 },  { 0x0010, 5 },  { 0x0020, 6 },
	{ 0x1001, 7 },  { 0x1002, 8 },  { 0x0008, 9 },  { 0x0100, 10 }, { 0x0080, 13 },
	{ 0x0200, 15 }, { 17, 16 },     { 18, 17 },     { 0x1004, 18 }, { 0x1003, 19 },
	{ 0x1006, 20 }, { 0x1005, 21 }, { 0x1009, 30 }, { 0x1028, 38 }, { 0x1029, 39 },
};

void arch_sockopt(int *level, int *opt)
{
	if (*level != 0xffff) return;   /* IPPROTO_ levels agree */
	*level = 1;                     /* SOL_SOCKET */
	for (unsigned i = 0; i < sizeof so_map / sizeof so_map[0]; i++)
		if (*opt == so_map[i].abi) { *opt = so_map[i].gen; return; }
	/* 1 (DEBUG), 11, 12, 14 and from 22 up: the same numbers */
}

void arch_getsockopt_result(int level, int opt, void *uval)
{
	if (level != 1 || opt != 3) return;   /* SO_TYPE: the type in MIPS's numbering */
	int t;
	if (copy_from_user(&t, uval, sizeof t) != 0) return;
	if (t == 1) t = 2; else if (t == 2) t = 1;
	(void)copy_to_user(uval, &t, sizeof t);
}
