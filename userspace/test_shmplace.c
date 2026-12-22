/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Where a mapping may be is one question, whatever makes it: shmat() and brk() are
 * told what mmap() is told, and so are a stack that grows and a program that is loaded.
 * - shmat at an address: EPERM below vm.mmap_min_addr without CAP_SYS_RAWIO, ENOMEM
 *   past user space, EINVAL over a mapping unless SHM_REMAP, which replaces it but
 *   not a sealed one; the caller's RLIMIT_AS, RLIMIT_MEMLOCK (after
 *   mlockall(MCL_FUTURE)) and PR_SET_MDWE hold for it too, the first two for brk();
 * - pages of 2 MB and 1 GB begin where the caller says or not at all (EINVAL);
 * - a MAP_GROWSDOWN mapping grows to vm.mmap_min_addr and no further, root's too;
 * - a program linked below it runs for root only, and has a heap there for root only.
 * Runs as root; prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/personality.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SHM_EXEC
#define SHM_EXEC 0100000
#endif
#define SEG (1 << 20)

static int fails, id;
static const char *who;
#define FAIL(...) do { printf("FAIL %s: ", who); printf(__VA_ARGS__); printf("\n"); fails++; } while (0)

/* shmat(at, flags) gives the address `want`, or -1 with errno want_e; returns whether it did */
static int attach(const char *what, uintptr_t at, int flags, uintptr_t want, int want_e)
{
	errno = 0;
	void *p = shmat(id, (void *)at, flags);
	int e = p == (void *)-1 ? errno : 0;
	int good = e == want_e && (e || !want || (uintptr_t)p == want);
	if (!good)
		FAIL("shmat %s: %p errno %d, not %#lx errno %d", what, p, e, (unsigned long)want, want_e);
	if (p != (void *)-1) shmdt(p);
	return good;
}

/* fn in a child: its exit status, or 256 + the signal that ended it */
static int in_child(void (*fn)(void))
{
	int st = 0;
	fflush(stdout);
	pid_t k = fork();
	if (!k) { fails = 0; fn(); fflush(stdout); _exit(fails != 0); }
	waitpid(k, &st, 0);
	return WIFSIGNALED(st) ? 256 + WTERMSIG(st) : WEXITSTATUS(st);
}

/* does the heap grow by a segment's size? */
static int heap_grows(void)
{
	uintptr_t was = (uintptr_t)syscall(SYS_brk, 0L);
	return (uintptr_t)syscall(SYS_brk, was + SEG) != was;
}

static void limits(void)
{
	struct rlimit r = { SEG, SEG };
	setrlimit(RLIMIT_AS, &r);
	attach("past RLIMIT_AS", 0, 0, 0, ENOMEM);
	if (heap_grows()) FAIL("brk past RLIMIT_AS");
}

static void locks(void)
{
	struct rlimit r = { 65536, 65536 };
	setrlimit(RLIMIT_MEMLOCK, &r);
	if (mlockall(MCL_FUTURE)) { FAIL("mlockall: errno %d", errno); return; }
	attach("past RLIMIT_MEMLOCK after MCL_FUTURE", 0, 0, 0, geteuid() ? EAGAIN : 0);
	if (heap_grows() != !geteuid()) FAIL("brk past RLIMIT_MEMLOCK after MCL_FUTURE");
}

static void no_wx(void)
{
	if (prctl(65 /* PR_SET_MDWE */, 1, 0, 0, 0)) return;   /* Linux before 6.3 has none */
	attach("writable and executable after PR_SET_MDWE", 0, SHM_EXEC, 0, EACCES);
	attach("read-only and executable after PR_SET_MDWE", 0, SHM_EXEC | SHM_RDONLY, 0, 0);
}

static char *volatile stop_at;
static void grows(void)
{
	char *g = mmap((void *)0x20000, 4096, PROT_READ | PROT_WRITE,
	               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_GROWSDOWN, -1, 0);
	if (g == MAP_FAILED) _exit(2);
	for (char *a = g; a >= stop_at; a -= 4096) *(volatile char *)a = 1;
}

#if defined(__x86_64__) || defined(__aarch64__)
#ifdef __x86_64__
typedef unsigned char insn_t;
#define MACHINE EM_X86_64
/* exit_group(7) */
static const insn_t ends[] = { 0xb8, 231, 0, 0, 0, 0xbf, 7, 0, 0, 0, 0x0f, 5 };
/* new = brk(0) + 4096; exit_group(brk(new) == new && new <= 0x10000 ? 1 : 7) */
static const insn_t heap[] = {
	0x31, 0xff, 0xb8, 12, 0, 0, 0, 0x0f, 5, 0x48, 0x8d, 0xb8, 0, 0x10, 0, 0, 0x48, 0x89, 0xfb, 0xb8, 12, 0, 0, 0,
	0x0f, 5, 0xbf, 7, 0, 0, 0, 0x48, 0x39, 0xd8, 0x75, 13, 0x48, 0x3d, 0, 0, 1, 0, 0x77, 5, 0xbf, 1, 0, 0, 0,
	0xb8, 231, 0, 0, 0, 0x0f, 5,
};
#else
typedef uint32_t insn_t;
#define MACHINE EM_AARCH64
static const insn_t ends[] = { 0xd2800bc8, 0xd28000e0, 0xd4000001 };
static const insn_t heap[] = {
	0xd2801ac8, 0xd2800000, 0xd4000001, 0x91400413, 0xaa1303e0, 0xd2801ac8, 0xd4000001,   /* x19 = brk(0) + 4096; brk(x19) */
	0xeb13001f, 0x540000a1, 0xf140401f, 0x54000068,   /* cmp x0, x19; b.ne; cmp x0, 0x10000; b.hi */
	0xd2800020, 0x14000002, 0xd28000e0, 0xd2800bc8, 0xd4000001,
};
#endif
struct prog { Elf64_Ehdr e; Elf64_Phdr p[2]; char body[96]; };

/* a program of one segment at vaddr, or of an empty one there and an interpreter.
 * Writable: Linux clears the rest of an interpreter's last page. */
static struct prog program(int type, uintptr_t vaddr, const void *body, size_t n, int interp)
{
	const size_t size = interp ? 0 : sizeof(struct prog), at = offsetof(struct prog, body);
	struct prog f = {
		.e = { .e_ident = { 0x7f, 'E', 'L', 'F', ELFCLASS64, ELFDATA2LSB, EV_CURRENT }, .e_type = (Elf64_Half)type,
		       .e_machine = MACHINE, .e_version = EV_CURRENT, .e_entry = vaddr + at, .e_phoff = sizeof f.e,
		       .e_ehsize = sizeof f.e, .e_phentsize = sizeof f.p[0], .e_phnum = interp ? 2 : 1 },
		.p = { { .p_type = PT_LOAD, .p_flags = PF_R | PF_W | PF_X, .p_vaddr = vaddr, .p_paddr = vaddr,
		         .p_filesz = size, .p_memsz = size, .p_align = 4096 },
		       { .p_type = PT_INTERP, .p_flags = PF_R, .p_offset = at, .p_filesz = n, .p_memsz = n, .p_align = 1 } },
	};
	memcpy(f.body, body, n);
	return f;
}

static void run(const struct prog *f)
{
	int fd = memfd_create("prog", MFD_CLOEXEC);
	if (write(fd, f, sizeof *f) != sizeof *f) _exit(3);
	char *const no[] = { NULL }, *const name[] = { "prog", NULL };
	syscall(SYS_execveat, fd, "", name, no, AT_EMPTY_PATH);
	_exit(4);
}

/* linked at 0x1000: exits with 7 */
static void low_program(void)
{
	struct prog f = program(ET_EXEC, 0x1000, ends, sizeof ends, 0);
	run(&f);
}

/* an empty segment at 0x1000 and an interpreter, which asks for more heap: it begins
 * where the program ends. Exits with 1 if there is memory there then, else 7. */
static void low_heap(void)
{
	char path[] = "/tmp/shmplaceXXXXXX";
	struct prog in = program(ET_DYN, 0, heap, sizeof heap, 0);
	int fd = mkstemp(path), st;
	if (fd < 0 || write(fd, &in, sizeof in) != sizeof in || fchmod(fd, 0755) || close(fd)) _exit(2);
	pid_t k = fork();
	if (!k) {
		struct prog f = program(ET_EXEC, 0x1000, path, sizeof path, 1);
		personality(ADDR_NO_RANDOMIZE);   /* Linux puts the heap at a random place else */
		run(&f);
	}
	waitpid(k, &st, 0);
	unlink(path);
	_exit(WIFSIGNALED(st) ? 5 : WEXITSTATUS(st));
}
#else
static void low_program(void) { _exit(geteuid() ? 4 : 7); }
static void low_heap(void) { _exit(geteuid() ? 7 : 1); }
#endif

/* a page of 2 MB or 1 GB at an address between two of them */
static void between_pages(void)
{
	static const struct { const char *what; int log, how; } t[] = {
		{ "2 MB, MAP_FIXED", 21, MAP_FIXED }, { "2 MB, MAP_FIXED_NOREPLACE", 21, MAP_FIXED_NOREPLACE },
		{ "1 GB, MAP_FIXED", 30, MAP_FIXED }, { "1 GB, MAP_FIXED_NOREPLACE", 30, MAP_FIXED_NOREPLACE },
	};
	for (int i = 0; i < 4; i++) {
		errno = 0;
		char *h = mmap((void *)0x100000, 4096, PROT_READ | PROT_WRITE,
		               MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB | t[i].log << 26 | t[i].how, -1, 0);
		if (h != MAP_FAILED || errno != EINVAL)
			FAIL("a page of %s at 1 MB: %p errno %d, not EINVAL", t[i].what, (void *)h, h == MAP_FAILED ? errno : 0);
		if (h != MAP_FAILED) munmap(h, 1L << t[i].log);
	}
}

static void all(void)
{
	const int root = geteuid() == 0;
	const uintptr_t lba = SHMLBA, half = lba / 2, high = sizeof(long) == 8 ? (uintptr_t)0xffff800000000000ull : 0xc0000000u;
	const uintptr_t ok = lba < 0x10000 ? 0x10000 : lba;

	if (lba < 0x10000) {   /* else no address shmat takes is below it */
		attach("below vm.mmap_min_addr", lba, 0, lba, root ? 0 : EPERM);
		attach("below it, SHM_REMAP", lba, SHM_REMAP, lba, root ? 0 : EPERM);
		attach("below it, SHM_RND", lba + half, SHM_RND, lba, root ? 0 : EPERM);
		attach("just below it", 0x10000 - lba, 0, 0x10000 - lba, root ? 0 : EPERM);
		if (!root) attach("rounded down to 0", half, SHM_RND, 0, EPERM);
	}
	attach("at it", ok, 0, ok, 0);
	attach("rounded down to 0, SHM_REMAP", half, SHM_RND | SHM_REMAP, 0, EINVAL);
	attach("nowhere, SHM_REMAP", 0, SHM_REMAP, 0, EINVAL);
	attach("between two pages", ok + half, 0, 0, EINVAL);
	attach("past user space", high, 0, 0, ENOMEM);
	attach("past user space, SHM_REMAP", high, SHM_REMAP, 0, ENOMEM);
	attach("around the end of all addresses", (uintptr_t)0 - lba, 0, 0, EINVAL);
	attach("around the end of all addresses, SHM_REMAP", (uintptr_t)0 - lba, SHM_REMAP, 0, ENOMEM);
	errno = 0;
	if (mmap((void *)high, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != MAP_FAILED || errno != ENOMEM)
		FAIL("mmap past user space: errno %d, not ENOMEM", errno);

	/* over something */
	char *room = mmap(NULL, 2 * SEG + lba, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	char *m = (char *)(((uintptr_t)room + lba - 1) / lba * lba);
	memset(m, 'm', 2 * SEG);
	if (attach("over a mapping", (uintptr_t)m, 0, 0, EINVAL) && m[0] != 'm')
		FAIL("a refused shmat changed what was there");
	char *s = shmat(id, m, SHM_REMAP);
	if (s != m || m[0] != 's' || m[SEG] != 'm') FAIL("shmat over a mapping, SHM_REMAP: %p, not %p", (void *)s, (void *)m);
	if (s == m) shmdt(s);
#ifndef SYS_mseal
#define SYS_mseal 462
#endif
	if (!syscall(SYS_mseal, m + SEG, 4096L, 0L)) {   /* Linux has it since 6.10 */
		if (attach("over a sealed mapping, SHM_REMAP", (uintptr_t)m + SEG, SHM_REMAP, 0, EPERM) && m[SEG] != 'm')
			FAIL("a sealed mapping was replaced");
	}

	static void (*const more[])(void) = { limits, locks, no_wx };
	for (int i = 0; i < 3; i++) if (in_child(more[i])) fails++;

	int r = in_child(between_pages);   /* one rounded down lands on the program */
	if (r) FAIL("large pages at 1 MB: status %d", r);
	stop_at = (char *)0x10000;
	if ((r = in_child(grows))) FAIL("a stack growing to vm.mmap_min_addr: status %d", r);
	stop_at = (char *)0xf000;
	if ((r = in_child(grows)) != 256 + SIGSEGV) FAIL("a stack growing below vm.mmap_min_addr: status %d, not SIGSEGV", r);
	r = in_child(low_heap);
	if (r != (root ? 1 : 7)) FAIL("the heap of a program that ends at 0x1000: status %d", r);
	r = in_child(low_program);   /* refused: Linux ends the process, or its exec fails */
	if (root ? r != 7 : r != 256 + SIGSEGV && r != 4) FAIL("a program linked at 0x1000: status %d", r);
}

static void as_nobody(void)
{
	who = "nobody";
	if (setgid(65534) || setuid(65534)) { FAIL("setuid: errno %d", errno); return; }
	all();
}

int main(void)
{
	who = "root";
	setvbuf(stdout, NULL, _IOLBF, 0);   /* a child that dies has said what it had to */
	if (geteuid()) { puts("skip: not root"); return 0; }
	id = shmget(IPC_PRIVATE, SEG, IPC_CREAT | 0777);
	char *s = shmat(id, NULL, 0);
	if (id < 0 || s == (void *)-1) { FAIL("a segment: errno %d", errno); return 1; }
	memset(s, 's', SEG);
	shmdt(s);
	all();
	if (in_child(as_nobody)) fails++;
	shmctl(id, IPC_RMID, NULL);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
