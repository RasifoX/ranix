/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * wow.c: 32-bit programs in this 64-bit process. Their code runs with cs 0x23
 * and the TEB in fs; every call of theirs comes through one gate (fs:[0xC0]),
 * is widened after the table below and goes to the same functions that serve
 * 64-bit programs. glibc has its thread block in fs too, so fs changes with the
 * width of the code; the gs base stays the thread's struct wowt.
 */
#include "standin.h"
#include "../unix/table.h"
#include <asm/ldt.h>
#include <asm/prctl.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/syscall.h>

#define GATE_LINUX 0x4C580000u          /* rxlx.h */
#define GATE_UNIX  0x58550000u          /* ntdll/unixside32.c */
#define P(v) ((void *)(uintptr_t)(uint32_t)(v))
#define SX(v) ((void *)(intptr_t)(int32_t)(v))

struct wowt { struct wowt *me; uint64_t fsbase, callsp; uint32_t sel, fast; ucontext_t *home; };    /* offsets: the assembly below */

typedef struct { uint16_t len, max; uint32_t buf; } STR32;
typedef struct { uint32_t len, root, name, attrs, sd, qos; } OA32;
typedef struct { uint32_t code, flags, rec, addr, n, info[15]; } REC32;
typedef struct {
	uint32_t flags, dr[6], fcw, fsw, ftw, fip, fcs, fdp, fds;
	uint8_t st[80];
	uint32_t npx, gs, fs, es, ds, edi, esi, ebx, edx, ecx, eax, ebp, eip, cs, eflags, esp, ss;
	uint8_t fx[512];
} CTX32;
_Static_assert(sizeof(CTX32) == 0x2cc && offsetof(CTX32, eip) == 0xb8, "CONTEXT of 32 bits");
struct regs32 { uint64_t di, si, bx, bp, dx, cx, ax, ip, cs, fl, sp, ss; };

bool g_wow;
static uint8_t *page;                   /* below 2 GB: the far jumps */
void *wow_thunk, *wow_user;             /* LdrInitializeThunk, RtlUserThreadStart */

void gate64(void), gate64_ready(void), callback64(void);
uint64_t call32_asm(uint32_t fn, const uint32_t *args, uint64_t n, uint32_t ret);
void go32(const struct regs32 *r, uint32_t sel) __attribute__((noreturn));

__asm__(".text\n"
	/* set the fs base of glibc: rax = base; may change rcx, r11, r12, r13 */
	".macro FSBASE\n"
	"	xorl %ecx, %ecx; movl %ecx, %fs; movq %gs:8, %rax\n"
	"	cmpl $0, %gs:28; je 8f; wrfsbase %rax; jmp 9f\n"
	"8:	movq %rdi, %r12; movq %rsi, %r13; movq %rax, %rsi; movl $0x1002, %edi; movl $158, %eax; syscall\n"
	"	movq %r12, %rdi; movq %r13, %rsi\n"
	"9:\n.endm\n"
	/* eax = number, ecx = pointer to the values of a Linux call; the stack is the program's: return into the stub, into its caller, arguments */
	".globl gate64, gate64_ready, callback64, call32_asm, go32, sig_fault, sig_stop, sig_count\n"
	"gate64:	movl %esp, %esp; pushq %rbx; pushq %rbp; pushq %rsi; pushq %rdi\n"
	"	movl %eax, %edi; movl %ecx, %edx; leaq 32(%rsp), %rsi; movq %rsp, %rbx; andq $-16, %rsp; cld\n"
	"	FSBASE\n"
	"gate64_ready: call wow_call\n"
	"	movq %rax, %rdx; shrq $32, %rdx; movl $0x2b, %ecx; movl %ecx, %ds; movl %ecx, %es\n"
	"	movl %gs:24, %ecx; movl %ecx, %fs\n"
	"	movq %rbx, %rsp; popq %rdi; popq %rsi; popq %rbp; popq %rbx\n"
	"	movl (%rsp), %ecx; movl $0x23, (%rsp); subq $4, %rsp; movl %ecx, (%rsp); lretl\n"
	/* a stdcall function of the program: edi = fn, rsi = arguments, rdx = how many, ecx = where it returns to */
	"call32_asm: pushq %rbx; pushq %rbp; pushq %r12; pushq %r13; pushq %r14; pushq %r15; pushq %gs:16; movq %rsp, %gs:16\n"
	"	leaq 15(,%rdx,4), %rax; andq $-16, %rax; subq %rax, %rsp; andq $-16, %rsp\n"
	"1:	subq $1, %rdx; js 2f; movl (%rsi,%rdx,4), %eax; movl %eax, (%rsp,%rdx,4); jmp 1b\n"
	"2:	subq $4, %rsp; movl %ecx, (%rsp); movl $0x2b, %ecx; movl %ecx, %ds; movl %ecx, %es; movl %gs:24, %ecx; movl %ecx, %fs\n"
	"	subq $8, %rsp; movl %edi, (%rsp); movl $0x23, 4(%rsp); lretl\n"
	"callback64: movl %eax, %eax; movq %rax, %r14; movq %gs:16, %rsp; cld\n"
	"	FSBASE\n"
	"callback64_ready: movq %r14, %rax; popq %gs:16; popq %r15; popq %r14; popq %r13; popq %r12; popq %rbp; popq %rbx; ret\n"
	"go32:	movl $0x2b, %ecx; movl %ecx, %ds; movl %ecx, %es; movl %esi, %fs; movq %rdi, %rsp\n"
	"	popq %rdi; popq %rsi; popq %rbx; popq %rbp; popq %rdx; popq %rcx; popq %rax; iretq\n"
	/* signal handlers: glibc's fs while they run. A signal between the two halves of FSBASE finds fs 0 and no base */
	".macro SIGNAL name, to\n"
	"\\name:	pushq %rbx; movl %fs, %ebx; testl %ebx, %ebx; jnz 2f\n"
	"	movq 168(%rdx), %rax; leaq gate64(%rip), %rcx; cmpq %rcx, %rax; jb 1f; leaq gate64_ready(%rip), %rcx; cmpq %rcx, %rax; jb 2f\n"
	"	leaq callback64(%rip), %rcx; cmpq %rcx, %rax; jb 1f; leaq callback64_ready(%rip), %rcx; cmpq %rcx, %rax; jae 1f\n"
	"2:	pushq %r12; pushq %r13; movq %rdx, %r8\n"
	"	FSBASE\n"
	"	movq %r8, %rdx; popq %r13; popq %r12\n"
	"1:	call \\to\n"
	"	testl %ebx, %ebx; jz 3f; movl %ebx, %fs\n"
	"3:	popq %rbx; ret\n"
	".endm\n"
	"SIGNAL sig_fault, fault\nSIGNAL sig_stop, stop_handler\nSIGNAL sig_count, count_handler\n");

/* ---- the calls ------------------------------------------------------------------ */

/*
 * One letter per 32-bit argument. Pointers are looked at before the call: a bad
 * one is answered with STATUS_ACCESS_VIOLATION and nothing has happened yet.
 *  v  value, or a pointer nobody follows         h  handle or signed value
 *  H  handle returned                            C  CLIENT_ID
 *  Z  size or pointer changed in place           z  size returned, may be 0
 *  O  OBJECT_ATTRIBUTES                          U  UNICODE_STRING
 *  A  array of as many handles as argument 0 says
 *  I  IO_STATUS_BLOCK, only filled before the return
 *  S  IO_STATUS_BLOCK, filled at any time (io_info)
 *  R  memory read, W memory written, as long as the next argument says
 *  the rest is memory of the same form in both widths: see shapes
 * What does not fit has a function of its own; its letters are only looked at.
 */
static const struct { char letter; bool write, may_be_0; uint16_t size; } shapes[] = {
	{ 'H', true, false, 4 }, { 'Z', true, false, 4 }, { 'z', true, true, 4 }, { 'C', false, false, 8 }, { 'I', true, false, 8 }, { 'S', true, false, 8 },
	{ 'O', false, true, 24 }, { 'U', false, true, 8 },
	{ 'l', false, false, 8 }, { 'L', false, true, 8 },      /* LARGE_INTEGER */
	{ 'M', true, true, 8 }, { 'T', true, false, 8 },        /* ... changed, returned */
	{ 'n', true, true, 4 }, { 'N', true, false, 4 },        /* ULONG returned */
	{ 'b', true, true, 1 },                                 /* BOOLEAN returned */
	{ 'i', true, false, 40 }, { 'f', true, false, 56 },     /* FILE_BASIC_INFORMATION, FILE_NETWORK_OPEN_INFORMATION */
	{ 'X', false, false, 0xcc }, { 'E', false, false, 80 }, /* CONTEXT without its last field, EXCEPTION_RECORD */
};

typedef NTSTATUS special(const uint32_t *a);
static special query_object, remove_completions, query_section, query_process, query_thread, set_thread, query_memory, set_file, create_thread, go_on, raise32, create_process;

static const struct { uint16_t nr; const char *args; } forms[] = {
	{ 0x000, "" }, { 0x001, "h" }, { 0x002, "hhhHvvv" }, { 0x003, "hvWvn" }, { 0x004, "hvRv" }, { 0x005, "hvL" }, { 0x006, "vAvvL" },
	{ 0x007, "hhvL" }, { 0x008, "vl" }, { 0x009, "" },
	{ 0x010, "HvOvv" }, { 0x011, "HvO" }, { 0x012, "hn" }, { 0x013, "hn" }, { 0x014, "h" }, { 0x015, "hn" }, { 0x016, "hvWvn" },
	{ 0x018, "HvOv" }, { 0x019, "HvO" }, { 0x01A, "hn" }, { 0x01B, "hvWvn" }, { 0x01C, "HvOvv" }, { 0x01D, "HvO" }, { 0x01E, "hvn" }, { 0x01F, "hvWvn" },
	{ 0x020, "HvOv" }, { 0x021, "HvO" }, { 0x022, "hlvvvvb" }, { 0x023, "hb" }, { 0x024, "hvWvn" },
	{ 0x028, "vL" }, { 0x029, "v" }, { 0x02A, "h" }, { 0x02B, "" }, { 0x030, "HvOv" }, { 0x031, "hvvhv" }, { 0x032, "hZZIL" }, { 0x033, "hvvNLv" },
	{ 0x040, "hZvZvv" }, { 0x041, "hZZv" }, { 0x042, "hZZvN" }, { 0x043, "hvvWvn" }, { 0x044, "hvvvz" }, { 0x045, "hvvvz" }, { 0x046, "hvv" },
	{ 0x047, "" }, { 0x048, "hZZv" }, { 0x049, "hZZv" },
	{ 0x050, "HvOLvvh" }, { 0x051, "HvO" }, { 0x052, "hhZvvMZvvv" }, { 0x053, "hv" }, { 0x054, "hvWvn" }, { 0x055, "hZZS" },
	{ 0x060, "HvOhvvvvvvv" }, { 0x061, "HvOC" }, { 0x062, "hh" }, { 0x063, "hn" }, { 0x064, "hn" }, { 0x065, "hX" }, { 0x066, "hX" },
	{ 0x067, "hvWvn" }, { 0x068, "hvRv" }, { 0x069, "hvvvv" }, { 0x06A, "Xv" }, { 0x06B, "EXv" }, { 0x06D, "h" },
	{ 0x070, "vv" }, { 0x071, "HvOC" }, { 0x072, "hh" }, { 0x073, "hvWvn" }, { 0x074, "hvRv" },
	{ 0x080, "HvOSLvvvvRv" }, { 0x081, "HvOSvv" }, { 0x082, "hhvvSWvLn" }, { 0x083, "hhvvSRvLn" }, { 0x084, "hSWvv" }, { 0x085, "hSRvv" },
	{ 0x086, "hhvvSWvvvUv" }, { 0x087, "Oi" }, { 0x088, "Of" }, { 0x089, "hSWvv" }, { 0x08A, "hS" }, { 0x08B, "hhvvSllvvv" }, { 0x08C, "hSllv" }, { 0x08D, "hvS" },
	{ 0x08E, "O" }, { 0x08F, "HvOSvvvvvvvvvL" },
	{ 0x090, "hhvvSvRvWv" }, { 0x091, "hhvvSvRvWv" }, { 0x0A0, "T" }, { 0x0A1, "TM" }, { 0x0F0, "vvvH" }, { 0x0F1, "hvN" }, { 0x0F2, "vv" }, { 0x0F3, "Ovv" }, { 0x0F4, "vvv" },
};

static const struct { uint16_t nr; special *fn; } specials[] = {
	{ 0x003, query_object }, { 0x033, remove_completions }, { 0x043, query_memory }, { 0x054, query_section },
	{ 0x060, create_thread }, { 0x067, query_thread }, { 0x068, set_thread }, { 0x06A, go_on }, { 0x06B, raise32 }, { 0x070, create_process }, { 0x073, query_process }, { 0x085, set_file },
};

static NTSTATUS probe_string(uint32_t p)
{
	const STR32 *s = P(p);
	NTSTATUS st = p ? vm_probe(p, sizeof *s, false) : 0;
	return st || !p ? st : vm_probe(s->buf, s->len, false);
}

static NTSTATUS probe_args(const char *form, const uint32_t *a)
{
	NTSTATUS st = 0;
	for (int i = 0; form[i] && !st; i++) {
		if (form[i] == 'v' || form[i] == 'h') continue;
		if (form[i] == 'R' || form[i] == 'W') st = vm_probe(a[i], a[i + 1], form[i] == 'W');
		if (form[i] == 'A' && a[0] <= MAXWAIT) st = vm_probe(a[i], a[0] * 4, false);
		for (unsigned k = 0; k < sizeof shapes / sizeof *shapes; k++)
			if (shapes[k].letter == form[i] && (a[i] || !shapes[k].may_be_0)) st = vm_probe(a[i], shapes[k].size, shapes[k].write);
		if (form[i] == 'U' && !st) st = probe_string(a[i]);
		if (form[i] == 'O' && !st && a[i]) st = probe_string(((const OA32 *)P(a[i]))->name);
	}
	return st;
}

typedef NTSTATUS (MSABI *ntfn)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
#define NT(nr, ...) NT_(nr, __VA_ARGS__, 0, 0, 0, 0, 0)
#define NT_(nr, a, b, c, d, e, f, ...) ((ntfn)call_find(nr))((uint64_t)(a), (uint64_t)(b), (uint64_t)(c), (uint64_t)(d), (uint64_t)(e), (uint64_t)(f), 0, 0, 0, 0, 0, 0, 0, 0)

static UNICODE_STRING *str64(uint32_t p, UNICODE_STRING *u)
{
	STR32 *s = P(p);
	if (!s) return NULL;
	*u = (UNICODE_STRING){ s->len, s->max, P(s->buf) };
	return u;
}

static OBJECT_ATTRIBUTES *oa64(uint32_t p, OBJECT_ATTRIBUTES *o, UNICODE_STRING *u)
{
	OA32 *a = P(p);
	if (!a) return NULL;
	*o = (OBJECT_ATTRIBUTES){ sizeof *o, SX(a->root), str64(a->name, u), a->attrs, NULL, NULL };
	return o;
}

static NTSTATUS plain(uint32_t nr, const char *form, const uint32_t *a)
{
	uint64_t v[14] = { 0 }, tmp[14];
	OBJECT_ATTRIBUTES oa;
	UNICODE_STRING name;
	HANDLE many[MAXWAIT];
	int n = strlen(form);
	for (int i = 0; i < n; i++) {
		uint32_t x = a[i];
		v[i] = x;
		if (strchr("HZzCI", form[i]) && x) v[i] = (uint64_t)(tmp + i);
		switch (form[i]) {
		case 'h': v[i] = (int64_t)(int32_t)x; break;
		case 'U': v[i] = (uint64_t)str64(x, &name); break;
		case 'O': v[i] = (uint64_t)oa64(x, &oa, &name); break;
		case 'Z': case 'z': if (x) tmp[i] = *(uint32_t *)P(x); break;
		case 'C': if (x) { many[0] = P(((uint32_t *)P(x))[0]); many[1] = P(((uint32_t *)P(x))[1]); v[i] = (uint64_t)many; } break;
		case 'I': if (x) v[i] = (uint64_t)many; break;
		case 'A':
			if (a[0] > MAXWAIT) return STATUS_INVALID_PARAMETER;
			for (uint32_t k = 0; k < a[0]; k++) many[k] = SX(((uint32_t *)P(x))[k]);
			v[i] = (uint64_t)many;
			break;
		}
	}
	for (int i = 0; i < n; i++) if (form[i] == 'H') tmp[i] = 0;
	NTSTATUS st = ((ntfn)call_find(nr))(v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11], v[12], v[13]);
	for (int i = 0; i < n; i++) {
		if (!a[i]) continue;
		if (form[i] == 'Z' || form[i] == 'z' || (form[i] == 'H' && st >= 0)) *(uint32_t *)P(a[i]) = tmp[i];
		if (form[i] == 'I' && st >= 0) { ((uint32_t *)P(a[i]))[0] = (uint32_t)(uintptr_t)many[0]; ((uint32_t *)P(a[i]))[1] = (uint32_t)(uintptr_t)many[1]; }
	}
	return st;
}

/* information of pointer-sized fields: asked for in the 64-bit form, given in the other */
static NTSTATUS query_words(uint32_t nr, const uint32_t *a, int words)
{
	uint64_t b[16] = { 0 };
	uint32_t got;
	NTSTATUS st = NT(nr, SX(a[0]), a[1], b, words * 8, &got);
	if (st < 0) return st;
	if (a[3] < (uint32_t)words * 4) return STATUS_INFO_LENGTH_MISMATCH;
	for (int i = 0; i < words; i++) ((uint32_t *)P(a[2]))[i] = b[i];
	if (a[4]) *(uint32_t *)P(a[4]) = words * 4;
	return st;
}

/* OBJECT_NAME_INFORMATION and OBJECT_TYPE_INFORMATION begin with a UNICODE_STRING, 8 bytes shorter here; the letters follow the structure */
static NTSTATUS query_object(const uint32_t *a)
{
	if (a[1] != 1 && a[1] != 2) return NT(0x003, SX(a[0]), a[1], a[2], a[3], a[4]);
	uint32_t len = a[3] > 0x20000 ? 0x20000 : a[3], got = 0;
	uint8_t *b = calloc(1, len + 8);
	if (!b) return STATUS_NO_MEMORY;
	NTSTATUS st = NT(0x003, SX(a[0]), a[1], b, len + 8, &got);
	if (a[4] && got) *(uint32_t *)P(a[4]) = got - 8;
	if (st >= 0) {
		const UNICODE_STRING *u = (void *)b;
		uint32_t head = a[1] == 1 ? 8 : 0x60;
		memcpy(P(a[2]), b + 8, got - 8);
		*(STR32 *)P(a[2]) = (STR32){ u->Length, u->MaximumLength, a[2] + head };
	}
	free(b);
	return st;
}

static NTSTATUS remove_completions(const uint32_t *a)
{
	struct { void *key, *ctx; IO_STATUS_BLOCK io; } b[MAXWAIT];
	uint32_t n = a[2] > MAXWAIT ? MAXWAIT : a[2], got = 0, *o = P(a[1]);            /* it may give fewer than asked for */
	NTSTATUS st = vm_probe(a[1], n * 16, true);
	if (st) return st;
	st = NT_(0x033, SX(a[0]), b, n, &got, a[4], a[5], 0, 0);
	*(uint32_t *)P(a[3]) = got;
	for (uint32_t i = 0; st == STATUS_SUCCESS && i < got; i++) {
		o[i * 4] = (uint32_t)(uintptr_t)b[i].key; o[i * 4 + 1] = (uint32_t)(uintptr_t)b[i].ctx;
		o[i * 4 + 2] = b[i].io.Status; o[i * 4 + 3] = b[i].io.Information;
	}
	return st;
}

static NTSTATUS query_section(const uint32_t *a)
{
	struct { void *base; uint32_t attrs; int64_t size; } b;
	uint64_t got;
	uint32_t *o = P(a[2]);
	if (a[1]) return a[1] == 1 ? STATUS_NOT_SUPPORTED : STATUS_INVALID_INFO_CLASS;
	NTSTATUS st = NT(0x054, SX(a[0]), 0, &b, sizeof b, &got);
	if (st < 0) return st;
	if (a[3] < 16) return STATUS_INFO_LENGTH_MISMATCH;
	o[0] = (uint32_t)(uintptr_t)b.base; o[1] = b.attrs; memcpy(o + 2, &b.size, 8);
	if (a[4]) *(uint32_t *)P(a[4]) = 16;
	return st;
}

static NTSTATUS query_process(const uint32_t *a)
{
	if (a[1] == 0) return query_words(0x073, a, 6);
	if (a[1] == 26) {                       /* ProcessWow64Information: this process is one */
		if (a[3] < 4) return STATUS_INFO_LENGTH_MISMATCH;
		*(uint32_t *)P(a[2]) = (int32_t)a[0] == -1 ? (uint32_t)(uintptr_t)peb : 0;
		if (a[4]) *(uint32_t *)P(a[4]) = 4;
		return STATUS_SUCCESS;
	}
	return a[1] == 7 || a[1] == 30 || a[1] == 27 || a[1] == 43 ? STATUS_NOT_SUPPORTED : NT(0x073, SX(a[0]), a[1], a[2], a[3], a[4]);
}

static NTSTATUS query_thread(const uint32_t *a)
{
	if (a[1] == 9) return query_words(0x067, a, 1);
	if (a[1] == 30) {                       /* GROUP_AFFINITY */
		uint32_t g[4] = { 0 };
		NTSTATUS s = NT(0x067, SX(a[0]), 30, g, 16, 0);
		if (s < 0) return s;
		if (a[3] < 12) return STATUS_INFO_LENGTH_MISMATCH;
		uint32_t *o = P(a[2]);
		o[0] = g[0]; o[1] = g[2]; o[2] = g[3];
		if (a[4]) *(uint32_t *)P(a[4]) = 12;
		return s;
	}
	if (a[1] == 38) {                       /* the name: a UNICODE_STRING and its letters */
		uint32_t len = a[3] > 0x20000 ? 0x20000 : a[3], need = 0;
		uint8_t *b = calloc(1, len + 8);
		if (!b) return STATUS_NO_MEMORY;
		NTSTATUS s = NT(0x067, SX(a[0]), 38, b, len + 8, &need);
		if (a[4] && need) *(uint32_t *)P(a[4]) = need - 8;
		if (s >= 0) { memcpy(P(a[2]), b + 8, need - 8); *(STR32 *)P(a[2]) = (STR32){ need - 16, need - 16, a[2] + 8 }; }
		free(b);
		return s;
	}
	if (a[1]) return NT(0x067, SX(a[0]), a[1], a[2], a[3], a[4]);
	struct { int32_t exit; uint64_t teb; uint64_t pid, tid, mask; int32_t prio, base; } b;
	uint32_t got, *o = P(a[2]);
	NTSTATUS st = NT(0x067, SX(a[0]), 0, &b, sizeof b, &got);
	if (st < 0) return st;
	if (a[3] < 28) return STATUS_INFO_LENGTH_MISMATCH;
	o[0] = b.exit; o[1] = b.teb; o[2] = b.pid; o[3] = b.tid; o[4] = b.mask; o[5] = b.prio; o[6] = b.base;
	if (a[4]) *(uint32_t *)P(a[4]) = 28;
	return st;
}

static NTSTATUS set_thread(const uint32_t *a)
{
	const uint32_t *p = P(a[2]);
	uint64_t b[2] = { 0 };
	UNICODE_STRING name;
	NTSTATUS st;
	uint32_t need = a[1] == 30 ? 12 : a[1] == 38 ? 8 : 4;
	if (a[1] != 3 && a[1] != 4 && a[1] != 9 && a[1] != 30 && a[1] != 38) return NT(0x068, SX(a[0]), a[1], a[2], a[3]);
	if (a[3] < need) return STATUS_INFO_LENGTH_MISMATCH;
	b[0] = p[0];
	if (a[1] == 30) b[1] = p[1] & 0xffff;
	if (a[1] != 38) return NT(0x068, SX(a[0]), a[1], b, 8);
	if ((st = probe_string(a[2]))) return st;
	return NT(0x068, SX(a[0]), 38, str64(a[2], &name), sizeof name);
}

static NTSTATUS query_memory(const uint32_t *a)
{
	if (a[2] != 0) return STATUS_INVALID_INFO_CLASS;
	if (a[1] >= 0x7fff0000) return STATUS_INVALID_PARAMETER;        /* the end of what a 32-bit program may have */
	MEMORY_BASIC_INFORMATION m;
	uint64_t got;
	uint32_t *o = P(a[3]);
	NTSTATUS st = NT(0x043, SX(a[0]), a[1], 0, &m, sizeof m, &got);
	if (st < 0) return st;
	if (a[4] < 28) return STATUS_INFO_LENGTH_MISMATCH;
	uint64_t end = (uint64_t)m.BaseAddress + m.RegionSize;
	if (end > 0x7fff0000) end = 0x7fff0000;
	o[0] = (uint32_t)(uintptr_t)m.BaseAddress; o[1] = (uint32_t)(uintptr_t)m.AllocationBase; o[2] = m.AllocationProtect; o[3] = end - o[0]; o[4] = m.State; o[5] = m.Protect; o[6] = m.Type;
	if (a[5]) *(uint32_t *)P(a[5]) = 28;
	return st;
}

static NTSTATUS set_file(const uint32_t *a)
{
	if (a[4] == 30) {                       /* FILE_COMPLETION_INFORMATION: port, key */
		const uint32_t *c = P(a[2]);
		if (a[3] < 8) return STATUS_INFO_LENGTH_MISMATCH;
		void *b[2] = { SX(c[0]), P(c[1]) };
		return NT(0x085, SX(a[0]), a[1], b, sizeof b, 30);
	}
	if (a[4] != 10 && a[4] != 11 && a[4] != 65) return NT(0x085, SX(a[0]), a[1], a[2], a[3], a[4]);
	/* a new name: flags, directory, length, letters */
	const uint32_t *r = P(a[2]);
	if (a[3] < 12 || r[2] > 65534 || r[2] > a[3] - 12) return STATUS_INFO_LENGTH_MISMATCH;
	uint8_t *b = calloc(1, 24 + r[2]);
	if (!b) return STATUS_NO_MEMORY;
	int64_t root = (int32_t)r[1];
	memcpy(b, r, 4); memcpy(b + 8, &root, 8); memcpy(b + 16, r + 2, 4); memcpy(b + 20, r + 3, r[2]);
	NTSTATUS st = NT(0x085, SX(a[0]), a[1], b, 20 + r[2], a[4]);
	free(b);
	return st;
}

/* ---- registers, threads ------------------------------------------------------------- */

static struct wowt *mine(void) { struct wowt *w; __asm__("movq %%gs:0, %0" : "=r"(w)); return w; }

static NTSTATUS go_on(const uint32_t *a)
{
	const CTX32 *c = P(a[0]);
	NTSTATUS st = (c->flags & 0x20) == 0x20 ? vm_probe(a[0], sizeof *c, false) : 0;
	if (st) return st;
	if (a[1] && self->apcs) deliver_apcs();
	if ((c->flags & 0x20) == 0x20) {
		uint8_t fx[512] __attribute__((aligned(16)));
		memcpy(fx, c->fx, 512);
		*(uint32_t *)(fx + 24) &= 0xffff;
		__asm__ volatile("fxrstor %0" : : "m"(fx));
	}
	struct regs32 r = { c->edi, c->esi, c->ebx, c->ebp, c->edx, c->ecx, c->eax, c->eip, 0x23, (c->eflags & 0xcd5) | 0x202, c->esp, 0x2b };
	go32(&r, mine()->sel);
}

/* registers of a thread that stopped: in its own code (uc), or in a call, where the gate has put them (stack) */
NTSTATUS wow_context(struct thread *t, ucontext_t *uc, void *context, bool set)
{
	CTX32 *c = context;
	greg_t *g = uc ? uc->uc_mcontext.gregs : NULL;
	bool own = g && (g[REG_CSGSFS] & 0xffff) == 0x23, whole = (c->flags & 3) == 3;
	uint32_t *s = (uint32_t *)t->gate;
	uint64_t *k = (uint64_t *)s;            /* k[-1..-4]: rbx rbp rsi rdi, see gate64 */
	bool fx = (c->flags & 0x20) == 0x20;
	NTSTATUS st = vm_probe((uintptr_t)c, fx ? sizeof *c : offsetof(CTX32, fx), !set);
	if (st) return st;
	if (!own && !s) return STATUS_NOT_SUPPORTED;                    /* it has not begun yet */
	if (!set) {
		CTX32 r;
		if (own) r = (CTX32){ .edi = g[REG_RDI], .esi = g[REG_RSI], .ebx = g[REG_RBX], .edx = g[REG_RDX], .ecx = g[REG_RCX], .eax = g[REG_RAX], .ebp = g[REG_RBP], .eip = g[REG_RIP], .eflags = g[REG_EFL], .esp = g[REG_RSP] };
		else r = (CTX32){ .edi = k[-4], .esi = k[-3], .ebx = k[-1], .ebp = k[-2], .eip = s[0], .eflags = 0x202, .esp = (uintptr_t)(s + 1) };
		if (c->flags & 1) { c->ebp = r.ebp; c->eip = r.eip; c->esp = r.esp; c->eflags = r.eflags; c->cs = 0x23; c->ss = 0x2b; }
		if (c->flags & 2) memcpy(&c->edi, &r.edi, offsetof(CTX32, ebp) - offsetof(CTX32, edi));
		if (c->flags & 4) { c->gs = c->es = c->ds = 0x2b; c->fs = mine()->sel; }
		if (fx && uc && uc->uc_mcontext.fpregs) memcpy(c->fx, uc->uc_mcontext.fpregs, 512);
		return STATUS_SUCCESS;
	}
	if (!uc) {                              /* of the thread that asks */
		uint32_t a[2] = { (uint32_t)(uintptr_t)c, 0 };
		return whole ? go_on(a) : STATUS_NOT_SUPPORTED;
	}
	if (!own && ((c->flags & 1 && c->esp != (uintptr_t)(s + 1)) || (c->flags & 2 && (c->eax || c->ecx || c->edx)))) return STATUS_NOT_SUPPORTED;     /* the call that runs gives those */
	if (c->flags & 1) {
		if (own) { g[REG_RBP] = c->ebp; g[REG_RIP] = c->eip; g[REG_RSP] = c->esp; g[REG_EFL] = (g[REG_EFL] & ~0xcd5ull) | (c->eflags & 0xcd5); }
		else { k[-2] = c->ebp; s[0] = c->eip; }
	}
	if (c->flags & 2) {
		if (own) { g[REG_RDI] = c->edi; g[REG_RSI] = c->esi; g[REG_RBX] = c->ebx; g[REG_RDX] = c->edx; g[REG_RCX] = c->ecx; g[REG_RAX] = c->eax; }
		else { k[-4] = c->edi; k[-3] = c->esi; k[-1] = c->ebx; }
	}
	if (fx && uc->uc_mcontext.fpregs) memcpy(uc->uc_mcontext.fpregs, c->fx, 416);
	return STATUS_SUCCESS;
}

/* REC32 and CTX32 below sp, their addresses below them: what KiUserExceptionDispatcher finds */
static uint32_t exception_frame(uint64_t sp, const REC32 *r, const CTX32 *c)
{
	sp = DOWN(sp - sizeof *c, 16);
	uint32_t *f = (void *)(sp - sizeof *r - 16);
	memmove((void *)sp, c, sizeof *c);
	memmove(f + 2, r, sizeof *r);
	f[0] = (uint32_t)(uintptr_t)(f + 2);
	f[1] = sp;
	return (uint32_t)(uintptr_t)f;
}

void wow_fault(ucontext_t *uc, const EXCEPTION_RECORD *e)
{
	greg_t *g = uc->uc_mcontext.gregs;
	CTX32 c = { .flags = 0x1003f, .gs = 0x2b, .fs = mine()->sel, .es = 0x2b, .ds = 0x2b, .edi = g[REG_RDI], .esi = g[REG_RSI], .ebx = g[REG_RBX], .edx = g[REG_RDX],
		.ecx = g[REG_RCX], .eax = g[REG_RAX], .ebp = g[REG_RBP], .eip = g[REG_RIP], .cs = 0x23, .eflags = g[REG_EFL], .esp = g[REG_RSP], .ss = 0x2b };
	REC32 r = { e->ExceptionCode, e->ExceptionFlags, 0, (uint32_t)(uintptr_t)e->ExceptionAddress, e->NumberParameters, { e->ExceptionInformation[0], e->ExceptionInformation[1], e->ExceptionInformation[2] } };
	if (uc->uc_mcontext.fpregs) {
		memcpy(c.fx, uc->uc_mcontext.fpregs, 512);
		c.fcw = 0xffff0000u | *(uint16_t *)c.fx;
		c.fsw = 0xffff0000u | *(uint16_t *)(c.fx + 2);
		c.ftw = 0xffffffffu;
	}
	g[REG_RSP] = exception_frame(g[REG_RSP] & 0xffffffff, &r, &c);
	g[REG_RIP] = (greg_t)ki_exception;
	g[REG_EFL] &= ~0x500ull;
}

static NTSTATUS raise32(const uint32_t *a)
{
	const REC32 *r = P(a[0]);
	if (!a[2]) {
		fprintf(stderr, "winstart: unhandled exception %08x at %08x (%x %x)\n", r->code, r->addr, r->info[0], r->info[1]);
		syscall(SYS_exit_group, r->code & 0xff ? r->code & 0xff : 1);
	}
	struct regs32 g = { .ip = (uint64_t)ki_exception, .cs = 0x23, .fl = 0x202, .ss = 0x2b };
	g.sp = exception_frame((uint64_t)__builtin_frame_address(0) - 2048, r, P(a[1]));
	go32(&g, mine()->sel);
}

/* the thread block the 32-bit code sees, and ours */
void wow_enter(struct thread *t, void *teb)
{
	uint32_t *b = teb;
	struct user_desc *d = (void *)(page + 64);                      /* its pointer has to fit into 32 bits */
	static int entry = -1;                                          /* the same in every thread: a new one has its creator's entries */
	struct wowt *w = calloc(1, sizeof *w);
	if (!w) die("out of memory");
	b[0] = 0xffffffff;                                              /* no exception handlers */
	b[1] = t->stackbase + t->stacksize;
	b[2] = t->stackbase + 6 * PAGE;
	b[6] = (uint32_t)(uintptr_t)teb;
	b[8] = getpid();
	b[9] = t->tid;
	b[12] = (uint32_t)(uintptr_t)peb;
	b[0xc0 / 4] = (uint32_t)(uintptr_t)page;
	b[0xe0c / 4] = t->stackbase;
	w->me = w;
	w->fast = getauxval(AT_HWCAP2) >> 1 & 1;                        /* the kernel lets us write fs with one instruction */
	syscall(SYS_arch_prctl, ARCH_GET_FS, &w->fsbase);
	lock();
	*d = (struct user_desc){ .entry_number = entry, .base_addr = b[6], .limit = 0xfffff, .seg_32bit = 1, .limit_in_pages = 1, .useable = 1 };
	long r;
	__asm__ volatile("int $0x80" : "=a"(r) : "a"(243L), "b"((long)d), "c"(0L), "d"(0L) : "memory", "r8", "r9", "r10", "r11");
	entry = d->entry_number;
	w->sel = entry * 8 + 3;
	unlock();
	if (r) die("no segment for the thread block of a 32-bit program: %ld", r);
	syscall(SYS_arch_prctl, ARCH_SET_GS, w);
}

void __attribute__((noreturn)) wow_start(uint32_t start, uint32_t arg, uint32_t ntdll, uint32_t block)
{
	CTX32 *c = (void *)DOWN(self->stackbase + self->stacksize - 0x40 - sizeof *c, 16);
	*c = (CTX32){ .flags = 0x10007, .eip = (uint32_t)(uintptr_t)wow_user, .eax = start, .ebx = arg, .esp = (uint32_t)(uintptr_t)c + sizeof *c, .eflags = 0x202 };
	uint32_t *f = (uint32_t *)c - 8;
	f[0] = 0; f[1] = (uint32_t)(uintptr_t)c; f[2] = ntdll; f[3] = block;
	struct regs32 r = { .ip = (uint64_t)wow_thunk, .cs = 0x23, .fl = 0x202, .sp = (uint64_t)f, .ss = 0x2b };
	go32(&r, mine()->sel);
}

/* the end of a thread: back onto the stack of glibc, whose thread it is; all it had as a Windows thread goes */
bool wow_leave(void)
{
	if (!mine()->home) return false;
	setcontext(mine()->home);
	return false;
}

struct newthread { uint32_t start, arg, flags; uint64_t stack; struct thread *volatile t; int up; };

static void *thread_main(void *p)
{
	struct newthread *n = p;
	uint32_t start = n->start, arg = n->arg;
	struct thread *t = thread_new();
	t->start = P(start);
	if (n->flags & 1) t->suspend = 1;
	thread_start(t, n->stack);
	ob_get(t->ob);
	n->t = t;
	__atomic_store_n(&n->up, 1, __ATOMIC_RELEASE);
	futex_wake(&n->up, 1);
	suspend_point();
	ucontext_t home;
	volatile bool over = false;
	getcontext(&home);
	if (!over) {
		over = true;
		mine()->home = &home;
		wow_start(start, arg, 0, 0);
	}
	struct wowt *w = mine();
	thread_leave(t);
	free(w);
	return NULL;
}

/* out, access, attributes, process, start, argument, flags, zero bits, commit, reserve, list of attributes */
static NTSTATUS create_thread(const uint32_t *a)
{
	struct newthread n = { a[4], a[5], a[6], a[9], NULL, 0 };
	pthread_attr_t at;
	pthread_t id;
	pthread_attr_init(&at);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	pthread_attr_setstacksize(&at, 0x40000);
	int e = pthread_create(&id, &at, thread_main, &n);
	pthread_attr_destroy(&at);
	if (e) return STATUS_INSUFFICIENT_RESOURCES;
	while (!__atomic_load_n(&n.up, __ATOMIC_ACQUIRE)) futex_wait(&n.up, 0, NULL);
	const OA32 *oa = P(a[2]);
	const uint32_t *p = P(a[10]);
	/* { size, { attribute, size, value, returned }... } */
	for (uint32_t i = 0; p && i < (p[0] - 4) / 16; i++) {
		const uint32_t *q = p + 1 + i * 4;
		if (q[0] == 0x10003) { ((uint32_t *)P(q[2]))[0] = getpid(); ((uint32_t *)P(q[2]))[1] = n.t->tid; }
		else if (q[0] == 0x10004) *(uint32_t *)P(q[2]) = (uint32_t)(uintptr_t)n.t->teb;
	}
	*(uint32_t *)P(a[0]) = (uint32_t)(uintptr_t)handle_new(n.t->ob, 0x1fffff, oa ? oa->attrs & OBJ_INHERIT : 0);
	return STATUS_SUCCESS;
}

uint32_t wow_callback(void *fn, void *a1, void *a2, void *a3)
{
	uint32_t a[3] = { (uint32_t)(uintptr_t)a1, (uint32_t)(uintptr_t)a2, (uint32_t)(uintptr_t)a3 };
	const uint32_t *gate = self->gate;
	uint32_t r = call32_asm((uint32_t)(uintptr_t)fn, a, 3, (uint32_t)(uintptr_t)page + 32);
	self->gate = gate;
	return r;
}

/* The ELF modules for 32-bit code, which cannot call them: a function with up to eight
 * values, none of them a floating point number, and memory above what it can reach */
static int64_t unix_side(const int64_t *v)
{
	const rx_unix_t *u = unix_table(g_dlldir);
	char p[600];
	switch (v[0]) {
	case 0:
		snprintf(p, sizeof p, "%s/../unix/%s", u->unixdir, (const char *)v[1]);      /* ours are in x86/ */
		return (int64_t)(uintptr_t)u->open(p);
	case 1: return (int64_t)(uintptr_t)u->sym((void *)v[1], (const char *)v[2]);
	case 2: return ((int64_t (*)(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t))v[1])(v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9]);
	case 3: memcpy((void *)v[1], (const void *)v[2], (size_t)v[3]); return 0;
	case 4: return (int64_t)strlen((const char *)v[1]);
	}
	return 0;
}

/* ---- the gate -------------------------------------------------------------------------- */

__attribute__((used)) uint64_t wow_call(uint32_t nr, const uint32_t *stack, const int64_t *v)
{
	const uint32_t *a = stack + 2;
	self->gate = stack;
	if (nr == GATE_LINUX) {
		register int64_t r10 __asm__("r10") = v[4], r8 __asm__("r8") = v[5], r9 __asm__("r9") = v[6];
		int64_t r;
		self->idle = 1;
		__asm__ volatile("syscall" : "=a"(r) : "a"(v[0]), "D"(v[1]), "S"(v[2]), "d"(v[3]), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
		self->idle = 0;
		return r;
	}
	if (nr == GATE_UNIX) return (uint64_t)unix_side(v);      /* not idle: it may hold locks of glibc or Xlib */
	nr -= RTX_CALL_BASE;
	if (g_trace > 1) trace("32: call %#x (%x %x %x %x)", nr, a[0], a[1], a[2], a[3]);
	for (unsigned i = 0; i < sizeof forms / sizeof *forms; i++) {
		if (forms[i].nr != nr) continue;
		NTSTATUS st = probe_args(forms[i].args, a);
		if (st) return (uint32_t)st;
		for (unsigned k = 0; k < sizeof specials / sizeof *specials; k++) if (specials[k].nr == nr) return (uint32_t)specials[k].fn(a);
		return (uint32_t)plain(nr, forms[i].args, a);
	}
	fprintf(stderr, "winstart: system call %#x is not there for 32-bit programs\n", nr);
	return (uint32_t)STATUS_NOT_IMPLEMENTED;
}

static void far_jump(uint8_t *at, void (*to)(void))
{
	uint32_t next = (uint32_t)(uintptr_t)at + 16;
	at[0] = 0xea; memcpy(at + 1, &next, 4); at[5] = 0x33; at[6] = 0;
	memcpy(at + 16, "\xff\x25\0\0\0\0", 6); memcpy(at + 22, &to, 8);
}

void wow_init(void)
{
	page = vm_alloc(0, PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE, MEM_PRIVATE);
	if (!page) die("no room below 2 GB");
	far_jump(page, gate64);
	far_jump(page + 32, callback64);
}

/* what the first thread is told, in low memory: RTX_START of 32 bits */
uint32_t wow_block(int argc, char **argv, const char *exe, void *ntdll, void *const std[3], bool spawned)
{
	struct { uint32_t size, version, flags, reserved, image, ntdll; uint64_t argc; uint32_t argv, envp, exe, std[3], auxv, unixside, dlldir; } *b;
	size_t n = sizeof *b + strlen(exe) + strlen(g_dlldir) + 2 + 32, ne = 0;
	for (int i = 0; i < argc; i++) n += strlen(argv[i]) + 5;
	for (; environ[ne]; ne++) n += strlen(environ[ne]) + 5;
	uint8_t *m = vm_alloc(0, UP(n + 8, PAGE), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, MEM_PRIVATE);
	if (!m) die("no room for arguments of %zu bytes", n);
	b = (void *)m;
	uint32_t *w = (uint32_t *)(b + 1), at;
	char *s = (char *)(w + argc + ne + 2);
#define LOW(p) (uint32_t)(uintptr_t)(p)
	*b = (typeof(*b)){ sizeof *b, 1, RTX_START_STANDIN | (spawned ? RTX_START_SPAWN : RTX_START_EXECVE), 0, LOW(exe_base), LOW(ntdll), argc, LOW(w), LOW(w + argc + 1), 0,
		{ LOW(std[0]), LOW(std[1]), LOW(std[2]) }, 0, 0, 0 };
	for (int i = 0; i < argc; i++) { at = LOW(s); w[i] = at; s = stpcpy(s, argv[i]) + 1; }
	for (size_t i = 0; i < ne; i++) { w[argc + 1 + i] = LOW(s); s = stpcpy(s, environ[i]) + 1; }
	b->exe = LOW(s);
	s = stpcpy(s, exe) + 1;
	b->dlldir = LOW(s);
	strcpy(s, g_dlldir);
	return LOW(b);
}

/* RTX_SPAWN and RTX_SPAWNED of 32 bits */
static NTSTATUS create_process(const uint32_t *a)
{
	const struct { uint32_t size, flags, image, params; uint64_t bytes; uint32_t std[3]; int32_t fd[3]; } *i = P(a[0]);
	NTSTATUS st = vm_probe(a[0], sizeof *i, false);
	if (!st) st = vm_probe(a[1], 16, true);
	if (!st) st = probe_string(i->image);
	if (!st) st = i->bytes >> 31 ? STATUS_INVALID_PARAMETER : vm_probe(i->params, i->bytes, false);
	if (st) return st;
	const STR32 *s = P(i->image);
	UNICODE_STRING image = { s->len, s->max, P(s->buf) };
	RTX_SPAWN in = { .size = sizeof in, .flags = i->flags, .image = &image };
	RTX_SPAWNED out;
	in.params = params_widen(P(i->params), i->bytes, &in.params_size);
	if (!in.params) return STATUS_NO_MEMORY;
	for (int k = 0; k < 3; k++) { in.std_handle[k] = SX(i->std[k]); in.unix_fd[k] = i->fd[k]; }
	st = process_create(&in, &out);
	free(in.params);
	if (st) return st;
	void *const v[4] = { out.process, out.thread, out.pid, out.tid };
	for (int k = 0; k < 4; k++) ((uint32_t *)P(a[1]))[k] = (uint32_t)(uintptr_t)v[k];
	return STATUS_SUCCESS;
}

/* PEB: the fields main.c fills, where 32-bit programs have them */
void wow_peb(void)
{
	static const uint8_t from[][3] = { { 0x10, 0x08, 4 }, { 0xb8, 0x64, 4 } };
	uint8_t *p = peb, old[0x200];
	memcpy(old, p, sizeof old);
	memset(p, 0, sizeof old);
	for (int i = 0; i < 2; i++) memcpy(p + from[i][1], old + from[i][0], 4);
	memcpy(p + 0xa4, old + 0x118, 28);
	const void *params = *(void **)(old + 0x20);
	if (params) *(uint32_t *)(p + 0x10) = params_narrow(params);
}
