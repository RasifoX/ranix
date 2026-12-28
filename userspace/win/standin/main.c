/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * winstart: run a Windows program on Linux with Ranix's own DLLs.
 *
 *   winstart PROGRAM.EXE [ARGUMENTS]
 *
 * It does what the Ranix kernel does at execve of a PE file: maps the .exe and
 * ntdll.dll, makes PEB, TEB and stack, enters LdrInitializeThunk. The system
 * call stubs of ntdll are patched to jump into this program.
 */
#include "standin.h"
#include "../unix/table.h"
#include <fcntl.h>
#include <limits.h>
#include <link.h>
#include <locale.h>
#include <sys/auxv.h>
#include <sys/mman.h>

extern const struct call core_calls[], vm_calls[], image_calls[], thread_calls[], except_calls[], path_calls[], file_calls[], pipe_calls[], proc_calls[];
static const struct call *const tables[] = { core_calls, vm_calls, image_calls, thread_calls, except_calls, path_calls, file_calls, pipe_calls, proc_calls };

void thread_start(struct thread *t, uint64_t stack);
void threads_init(void);
void vm_limit_2g(void);
void *spawn_params(void);
const char *image_refused(const char *path);

void *exe_base, *peb;
void *ki_exception, *ki_apc;
char *exe_unix;
char g_dlldir[PATH_MAX];

static MSABI NTSTATUS missing(void)
{
	uint32_t nr;
	__asm__("mov %%eax, %0" : "=r"(nr));
	fprintf(stderr, "winstart: system call %#x is not in the stand-in\n", nr - RTX_CALL_BASE);
	return STATUS_NOT_IMPLEMENTED;
}

void *call_find(uint32_t nr)
{
	for (unsigned t = 0; t < sizeof tables / sizeof *tables; t++)
		for (const struct call *c = tables[t]; c->name; c++) if (c->nr == nr) return c->fn;
	return missing;
}

/* stub: mov r10,rcx / mov eax,nr / syscall / ret, 32 bytes: the syscall becomes a jump through the next 8 bytes */
static void patch_stubs(uint8_t *nt)
{
	uint32_t opt = *(uint32_t *)(nt + 0x3c) + 24, rva = *(uint32_t *)(nt + opt + 112), *d = (uint32_t *)(nt + rva);
	uint32_t *funs = (uint32_t *)(nt + d[7]);
	for (uint32_t i = 0; i < d[5]; i++) {
		uint8_t *s = nt + funs[i];
		uint32_t nr;
		if (!funs[i] || memcmp(s, "\x4c\x8b\xd1\xb8", 4)) continue;
		memcpy(&nr, s + 4, 4);
		void *fn = call_find(nr - RTX_CALL_BASE);
		void *page = (void *)DOWN((uint64_t)s, PAGE);
		mprotect(page, 2 * PAGE, PROT_READ | PROT_WRITE | PROT_EXEC);
		memcpy(s + 8, "\xff\x25\0\0\0\0", 6);
		memcpy(s + 14, &fn, 8);
		mprotect(page, 2 * PAGE, PROT_READ | PROT_EXEC);
	}
}

/* the documented page programs read the time and version from */
static void shared_data(void)
{
	uint8_t *p = mmap((void *)0x7ffe0000, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	if (p != (void *)0x7ffe0000) return;
#define PUT(off, type, v) *(type *)(p + (off)) = (v)
	int64_t mono = now_mono(), real = now_real();
	PUT(0x04, uint32_t, 0x0fa00000);
	PUT(0x08, int64_t, mono); PUT(0x10, int32_t, mono >> 32);
	PUT(0x14, uint32_t, real); PUT(0x18, int32_t, real >> 32); PUT(0x1c, int32_t, real >> 32);
	PUT(0x2c, uint16_t, 0x8664); PUT(0x2e, uint16_t, 0x8664);
	const char *root = "C:\\Windows";
	for (int i = 0; root[i]; i++) PUT(0x30 + i * 2, WCHAR, root[i]);
	PUT(0x260, uint32_t, 19045); PUT(0x264, uint32_t, 1); PUT(0x268, uint8_t, 1);
	PUT(0x26c, uint32_t, 10); PUT(0x270, uint32_t, 0);
	PUT(0x2d4, uint32_t, 0); PUT(0x2e8, uint32_t, sysconf(_SC_PHYS_PAGES));
	PUT(0x300, int64_t, 10000000);
	PUT(0x320, int64_t, mono / 156250);
	PUT(0x3c0, uint32_t, sysconf(_SC_NPROCESSORS_ONLN)); PUT(0x3c4, uint8_t, 1);
	mprotect(p, PAGE, PROT_READ);
	vm_note(p, PAGE, MEM_PRIVATE, PAGE_READONLY);
}

/* ---- start -------------------------------------------------------------------- */

static uint64_t head(void *base, int off, int size)
{
	uint8_t *b = base;
	uint64_t v = 0;
	memcpy(&v, b + *(uint32_t *)(b + 0x3c) + off, size);
	return v;
}

static void *map_file(const char *path, NTSTATUS *st)
{
	void *base = NULL;
	struct object *s = section_open_image(path, st);
	if (!s) return NULL;
	*st = image_map(&s->section, &base);
	ob_put(s);
	return *st < 0 ? NULL : base;
}

static void make_peb(void)
{
	uint8_t *p = vm_alloc(0, 0x2000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, MEM_PRIVATE);
	peb = p;
	PUT(0x10, void *, exe_base);
	PUT(0x20, void *, spawn_params());
	PUT(0xb8, uint32_t, sysconf(_SC_NPROCESSORS_ONLN));
	PUT(0x118, uint32_t, 10); PUT(0x11c, uint32_t, 0); PUT(0x120, uint16_t, 19045); PUT(0x124, uint32_t, 2);
	PUT(0x128, uint32_t, head(exe_base, 24 + 68, 2));
	PUT(0x12c, uint32_t, head(exe_base, 24 + 48, 2));
	PUT(0x130, uint32_t, head(exe_base, 24 + 50, 2));
}

static char *find_exe(char *name)
{
	char *r = realpath(name, NULL);
	if (r) return r;
	fprintf(stderr, "winstart: %s: %s\n", name, strerror(errno));
	exit(127);
}

static void enter(void *ntdll, RTX_START *start)
{
	void *thunk = image_export(ntdll, "LdrInitializeThunk"), *user = image_export(ntdll, "RtlUserThreadStart");
	ki_exception = image_export(ntdll, "KiUserExceptionDispatcher");
	ki_apc = image_export(ntdll, "KiUserApcDispatcher");
	if (!thunk || !user || !ki_exception) die("ntdll.dll lacks an entry point");
	uint64_t top = self->stackbase + self->stacksize - 0x40;
	CONTEXT *c = (void *)DOWN(top - sizeof(CONTEXT) - 0x40, 16);
	memset(c, 0, sizeof *c);
	c->ContextFlags = CONTEXT_FULL;
	c->Rip = (uint64_t)user;
	c->Rcx = (uint64_t)exe_base + head(exe_base, 24 + 16, 4);
	c->Rdx = (uint64_t)peb;
	c->Rsp = DOWN(top, 16);
	c->SegCs = 0x33; c->SegSs = 0x2b; c->EFlags = 0x202;
	c->MxCsr = 0x1f80;
	memcpy(c->FltSave + 24, &c->MxCsr, 4);
	*(uint16_t *)c->FltSave = 0x27f;
	self->start = (void *)c->Rcx;
	uint64_t sp = (uint64_t)c - 0x40;
	register void *r8 __asm__("r8") = start;
	__asm__("mov %0, %%rsp; xor %%ebp, %%ebp; jmp *%%rax" : : "D"(sp), "a"(thunk), "c"(c), "d"(ntdll), "r"(r8));
	__builtin_unreachable();
}

static void enter32(void *ntdll, uint32_t block)
{
	wow_thunk = image_export(ntdll, "LdrInitializeThunk");
	wow_user = image_export(ntdll, "RtlUserThreadStart");
	ki_exception = image_export(ntdll, "KiUserExceptionDispatcher");
	if (!wow_thunk || !wow_user || !ki_exception) die("the 32-bit ntdll.dll lacks an entry point");
	uint32_t start = (uint32_t)(uintptr_t)exe_base + head(exe_base, 24 + 16, 4);
	self->start = (void *)(uintptr_t)start;
	wow_start(start, (uint32_t)(uintptr_t)peb, (uint32_t)(uintptr_t)ntdll, block);
}

int main(int argc, char **argv)
{
	char path[PATH_MAX + 32];
	const char *t = getenv("RXWIN_NTTRACE"), *dir = getenv("RXWIN_DIR");
	NTSTATUS st;
	if (argc < 2) { fprintf(stderr, "usage: winstart PROGRAM.EXE [ARGUMENTS]\n"); return 2; }
	setlocale(LC_CTYPE, "C.UTF-8");
	g_trace = t ? atoi(t) : 0;
	if (dir) snprintf(g_dlldir, sizeof g_dlldir, "%s", dir);
	else {
		ssize_t n = readlink("/proc/self/exe", g_dlldir, sizeof g_dlldir - 1);
		g_dlldir[n < 0 ? 0 : n] = 0;
		*strrchr(g_dlldir, '/') = 0;
	}
	vm_init();
	exe_unix = find_exe(argv[1]);
	const char *why = image_refused(exe_unix);
	if (why) die("%s: %s", exe_unix, why);
	if (g_wow) {
		vm_limit_2g();
		strncat(g_dlldir, "/x86", sizeof g_dlldir - strlen(g_dlldir) - 1);
	}
	exe_base = map_file(exe_unix, &st);
	if (!exe_base) die("%s: not a Windows program (%08x)", exe_unix, st);
	if (!(head(exe_base, 22, 2) & 0x20)) vm_limit_2g();
	snprintf(path, sizeof path, "%s/ntdll.dll", g_dlldir);
	if (g_wow && access(path, F_OK)) die("%s: a 32-bit Windows program, and %s is not installed", exe_unix, path);
	void *ntdll = map_file(path, &st);
	if (!ntdll) die("%s: %08x", path, st);
	if (!g_wow) patch_stubs(ntdll);
	else wow_init();
	shared_data();
	make_peb();
	bool spawned = *(void **)((char *)peb + 0x20);
	if (g_wow) wow_peb();
	threads_init();
	exceptions_init();
	for (int i = 0; i < 3; i++) if (fcntl(i, F_GETFD) < 0) open("/dev/null", O_RDWR);
	struct thread *m = thread_new();
	thread_start(m, 0);
	((NTSTATUS (MSABI *)(uint32_t, const char *))path_calls[0].fn)('Z', "/");
	static RTX_START s;
	s = (RTX_START){ .size = sizeof s, .version = 1, .flags = RTX_START_STANDIN | (spawned ? RTX_START_SPAWN : RTX_START_EXECVE),
		.image_base = exe_base, .ntdll_base = ntdll, .argc = argc - 1, .argv = argv + 1, .envp = environ, .exe_path = exe_unix, .unixside = unix_table(g_dlldir), .dlldir = g_dlldir };
	for (int i = 0; i < 3; i++) file_from_fd(i, i ? 0x120196 : 0x120189, OBJ_INHERIT, &s.std_handle[i]);
	static uint64_t aux[4];
	aux[0] = AT_SYSINFO_EHDR;
	aux[1] = getauxval(AT_SYSINFO_EHDR);
	s.auxv = aux;
	if (g_wow) enter32(ntdll, wow_block(argc - 1, argv + 1, exe_unix, ntdll, s.std_handle, spawned));
	enter(ntdll, &s);
	return 0;
}
