/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * unixside.c: the ELF world inside this process (glibc, libX11, libGL, ALSA)
 * and how our DLLs call into it.
 *
 * The stand-in hands it over ready. On Ranix it is started here, the first
 * time somebody needs it: a small ELF program, unix/host, and the ld.so it asks
 * for are mapped the way execve does it, and ld.so is entered on a stack of its
 * own. host's main gives us a table of functions and never returns, so the
 * thread that came here is glibc's main thread from then on.
 *
 * ELF code finds the thread block of glibc at FS. Threads made later are glibc
 * threads that became Windows threads (thread.c). An older one borrows the
 * block of a helper: a glibc thread that sleeps until the other one ends.
 */
#include "ntdll.h"
#include "fromunix.h"

const rx_unix_t *g_unix;
BOOL g_unixwant;                        /* a DLL that calls ELF code is loaded: start before the next thread is made */

/* ---- an ELF file in memory ------------------------------------------------------------------- */

struct ehdr { BYTE ident[16]; USHORT type, machine; ULONG version; ULONG64 entry, phoff, shoff; ULONG flags; USHORT ehsize, phentsize, phnum, shentsize, shnum, shstrndx; };
struct phdr { ULONG type, flags; ULONG64 off, vaddr, paddr, filesz, memsz, align; };
#define PT_LOAD 1
#define PT_INTERP 3
struct elf { ULONG64 base, entry, phdr; ULONG phnum; char interp[128]; };

#define PROT_R 1
#define PROT_W 2
#define PROT_X 4
#define MAP_PRIVATE_ 2
#define MAP_FIXED_ 0x10
#define MAP_ANON_ 0x20
#define MAP_NORESERVE_ 0x4000
#define O_CLOEXEC_ 0x80000
#define BAD(p) ((ULONG64)(p) > (ULONG64)-4096)

static BOOL segments_map(int fd, const struct phdr *ph, ULONG n, ULONG64 base)
{
	for (ULONG i = 0; i < n; i++, ph++) {
		if (ph->type != PT_LOAD) continue;
		int prot = (ph->flags & 4 ? PROT_R : 0) | (ph->flags & 2 ? PROT_W : 0) | (ph->flags & 1 ? PROT_X : 0);
		ULONG64 skew = ph->vaddr & 4095, at = base + ph->vaddr - skew;
		ULONG64 fileend = base + ph->vaddr + ph->filesz, end = base + ph->vaddr + ph->memsz, zero = UP(fileend, 4096);
		if (ph->filesz && BAD(lx(LX_mmap, at, ph->filesz + skew, prot, MAP_PRIVATE_ | MAP_FIXED_, fd, ph->off - skew))) return FALSE;
		if (end <= fileend) continue;
		if (prot & PROT_W) memset((void *)fileend, 0, (end < zero ? end : zero) - fileend);
		if (end > zero && BAD(lx(LX_mmap, zero, end - zero, prot, MAP_PRIVATE_ | MAP_FIXED_ | MAP_ANON_, -1, 0))) return FALSE;
	}
	return TRUE;
}

/* a position-independent program or ld.so */
static BOOL elf_map(const char *path, struct elf *e)
{
	union { struct ehdr h; BYTE b[2048]; } f;
	int fd = (int)lx(LX_open, path, O_CLOEXEC_, 0);
	if (fd < 0) return FALSE;
	LONG64 n = lx(LX_pread, fd, &f, sizeof f, 0);
	BOOL ok = n > (LONG64)sizeof f.h && !memcmp(f.h.ident, "\x7f" "ELF\2\1", 6) && f.h.type == 3 && f.h.machine == 62 &&
		f.h.phentsize == sizeof(struct phdr) && f.h.phoff + f.h.phnum * sizeof(struct phdr) <= (ULONG64)n;
	const struct phdr *ph = (const void *)(f.b + f.h.phoff);
	ULONG64 lo = ~0ull, hi = 0;
	e->interp[0] = 0;
	for (ULONG i = 0; ok && i < f.h.phnum; i++) {
		if (ph[i].type == PT_LOAD) {
			if (DOWN(ph[i].vaddr, 4096) < lo) lo = DOWN(ph[i].vaddr, 4096);
			if (ph[i].vaddr + ph[i].memsz > hi) hi = ph[i].vaddr + ph[i].memsz;
		} else if (ph[i].type == PT_INTERP && ph[i].filesz <= sizeof e->interp)
			ok = lx(LX_pread, fd, e->interp, ph[i].filesz, ph[i].off) == (LONG_PTR)ph[i].filesz;
	}
	if (ok && hi > lo) {
		LONG64 all = lx(LX_mmap, 0, UP(hi - lo, 4096), 0, MAP_PRIVATE_ | MAP_ANON_ | MAP_NORESERVE_, -1, 0);
		e->base = all - lo;
		e->entry = e->base + f.h.entry;
		e->phdr = e->base + f.h.phoff;
		e->phnum = f.h.phnum;
		ok = !BAD(all) && segments_map(fd, ph, f.h.phnum, e->base);
	} else ok = FALSE;
	lx(LX_close, fd);
	return ok;
}

/* ---- starting it -------------------------------------------------------------------------------- */

const rx_unix_t *host_enter(ULONG64 entry, void *stack);        /* entry.S */
void host_ready(void);

#define HOST_STACK 0x40000

/* what execve puts on a new stack: argc, argv, environment, auxiliary vector */
static ULONG64 *stack_make(char *path, const struct elf *host, const struct elf *ld)
{
	enum { PHDR = 3, PHENT = 4, PHNUM = 5, PAGESZ = 6, BASE = 7, FLAGS = 8, ENTRY = 9, RANDOM = 25, EXECFN = 31 };
	static char back[20];
	static ULONG64 seed[2];
	LONG64 low = lx(LX_mmap, 0, HOST_STACK, PROT_R | PROT_W, MAP_PRIVATE_ | MAP_ANON_ | MAP_NORESERVE_, -1, 0);
	ULONG nenv = 0, naux = 0;
	if (BAD(low)) return NULL;
	while (g_start->envp && g_start->envp[nenv]) nenv++;
	while (g_start->auxv && g_start->auxv[naux * 2]) naux++;
	SIZE_T words = 1 + 3 + nenv + 1 + (naux + 10) * 2;
	if (words > HOST_STACK / 16) return NULL;
	ULONG64 *sp = (ULONG64 *)DOWN(low + HOST_STACK - words * 8, 16), *p = sp;
	rx_snprintf(back, sizeof back, "%llx", (ULONG64)host_ready);
	*p++ = 2;
	*p++ = (ULONG64)path;
	*p++ = (ULONG64)back;
	*p++ = 0;
	for (ULONG i = 0; i < nenv; i++) *p++ = (ULONG64)g_start->envp[i];
	*p++ = 0;
	/* the kernel's, but for what describes the program */
	BOOL random = FALSE;
	for (ULONG i = 0; i < naux; i++) {
		ULONG64 k = g_start->auxv[i * 2];
		if ((k >= PHDR && k <= ENTRY) || k == EXECFN) continue;
		random |= k == RANDOM;
		*p++ = k;
		*p++ = g_start->auxv[i * 2 + 1];
	}
	const ULONG64 ours[][2] = { { PHDR, host->phdr }, { PHENT, sizeof(struct phdr) }, { PHNUM, host->phnum }, { PAGESZ, 4096 }, { BASE, ld->base },
		{ FLAGS, 0 }, { ENTRY, host->entry }, { EXECFN, (ULONG64)path }, { random ? 0 : RANDOM, (ULONG64)seed }, { 0, 0 } };
	if (!random) lx(LX_getrandom, seed, sizeof seed, 0);
	memcpy(p, ours, sizeof ours);
	return sp;
}

static const rx_unix_t *host_run(void)
{
	static char path[600];
	struct elf host, ld;
	rx_snprintf(path, sizeof path, "%s/unix/host", RtxSystemDir());
	if (!elf_map(path, &host) || !host.interp[0]) { RtxLog("%s: not there or no program", path); return NULL; }
	if (!elf_map(host.interp, &ld)) { RtxLog("%s: not there", host.interp); return NULL; }
	ULONG64 *sp = stack_make(path, &host, &ld);
	return sp ? host_enter(ld.entry, sp) : NULL;
}

/* ---- threads that are older ------------------------------------------------------------------------ */

#define NO_HELPER ((void *)1)           /* the thread has a block of its own */

static struct helper *helper_new(void)
{
	struct mail m = { 0 };
	int e = g_unix->thread(helper_main, &m, 0);
	while (!e && !m.there) futex_wait(&m.there, 0, NULL);
	return m.from;
}

static void unixtls_set(PTEB teb, ULONG64 fs)
{
	HANDLE t;
	CLIENT_ID id = teb->ClientId;
	OBJECT_ATTRIBUTES oa;
	CONTEXT c = { .ContextFlags = CONTEXT_CONTROL };
	InitializeObjectAttributes(&oa, NULL, 0, NULL, NULL);
	NTSTATUS st = NtOpenThread(&t, THREAD_ALL_ACCESS, &oa, &id);
	if (!NT_SUCCESS(st)) { RtxLog("thread %llu: %08x", (ULONG64)id.UniqueThread, st); return; }
	/* it is stopped for sure when its registers have been read, and takes the new FS on its way back */
	NtSuspendThread(t, NULL);
	NtRtxSetUnixTls(t, fs);
	NtGetContextThread(t, &c);
	NtResumeThread(t, NULL);
	NtClose(t);
}

static void lend(PTEB teb)
{
	if (InterlockedCompareExchangePointer(&teb->RxTls[RXTLS_HELPER], NO_HELPER, NULL) || teb->RxTls[RXTLS_UNIXSP]) return;
	struct helper *h = helper_new();
	if (!h) { RtxLog("thread %llu: no memory for a thread block of glibc", (ULONG64)teb->ClientId.UniqueThread); return; }
	teb->RxTls[RXTLS_HELPER] = h;
	if (teb == rx_teb()) NtRtxSetUnixTls(NtCurrentThread(), h->fs);
	else unixtls_set(teb, h->fs);
}

/* a new thread that was not made by glibc, once it is in the list of threads */
void unixside_thread(void) { if (g_unix) lend(rx_teb()); }

/* the last thing a thread does that has borrowed a block */
void unixside_thread_end(void)
{
	struct helper *h = rx_teb()->RxTls[RXTLS_HELPER];
	if (!h || h == NO_HELPER) return;
	NtRtxSetUnixTls(NtCurrentThread(), 0);
	h->run = 0;
	futex_wake(&h->run, 1);
}

BOOL unixside_start(void)
{
	static RTL_SRWLOCK lock;
	static BOOL ready, failed;
	if (ready) return TRUE;
	RtlAcquireSRWLockExclusive(&lock);
	if (!ready && !failed) {
		if (!g_unix) {
			const rx_unix_t *u = host_run();
			if (u) {
				rx_teb()->RxTls[RXTLS_HELPER] = NO_HELPER;
				/* first this, then the list: a thread that is just starting sees one or the other */
				InterlockedExchangePointer((void *volatile *)&g_unix, (void *)u);
				tls_each_thread(lend);
			}
		}
		if (g_unix) ready = TRUE; else failed = TRUE;
	}
	RtlReleaseSRWLockExclusive(&lock);
	return ready;
}

/* ---- for our DLLs ------------------------------------------------------------------------------------ */

/* ours: a library by name ("libX11.so.6") or one of our own modules ("win_x11.so"), NULL when it does not exist */
EXPORT PVOID NTAPI RtxUnixOpen(const char *name)
{
	char p[600];
	if (!unixside_start()) return NULL;
	if (!strncmp(name, "win_", 4)) { rx_snprintf(p, sizeof p, "%s/unix/%s", g_unix->unixdir, name); name = p; }
	void *h = g_unix->open(name);
	if (!h && (g_trace & TRACE_LOAD)) RtxLog("unix library %s: %s", name, g_unix->error());
	return h;
}

/* lib NULL = everything loaded so far */
EXPORT PVOID NTAPI RtxUnixSym(PVOID lib, const char *name) { return unixside_start() ? g_unix->sym(lib, name) : NULL; }

/* function name of one of our own modules, with whole numbers and pointers: the one way that is the same for 32-bit
 * programs. -1 when there is none */
EXPORT LONG64 NTAPI RtxUnixCall(const char *lib, const char *name, const LONG64 *a, ULONG n)
{
	LONG64 v[6] = { 0 };
	PVOID h = RtxUnixOpen(lib);
	LONG64 (RX_SYSV *fn)(LONG64, LONG64, LONG64, LONG64, LONG64, LONG64) = h ? (void *)RtxUnixSym(h, name) : NULL;
	if (!fn || n > 6) return -1;
	for (ULONG i = 0; i < n; i++) v[i] = a[i];
	return fn(v[0], v[1], v[2], v[3], v[4], v[5]);
}
