/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * proc.c: processes. A child is another winstart; its parameter block and
 * the list of inherited handles (share.c) travel in a memfd named in the environment.
 */
#include "standin.h"
#include <fcntl.h>
#include <sched.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>

extern char **environ;
extern char *exe_unix;
void threads_stop(void);

struct spawnhead { uint64_t size, base; int32_t suspended, wow; char image[4096]; };

NTSTATUS process_create(RTX_SPAWN *in, RTX_SPAWNED *out)
{
	struct spawnhead h = { .size = in->params_size, .base = (uint64_t)in->params, .suspended = in->flags & 1, .wow = g_wow };
	OBJECT_ATTRIBUTES oa = { sizeof oa, NULL, in->image, OBJ_CASE_INSENSITIVE, NULL, NULL };
	NTSTATUS st = nt_to_unix(&oa, h.image, sizeof h.image, false);
	uint8_t head[4096];
	if (st) return st;
	int fd = open(h.image, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return errno_status(errno);
	ssize_t got = pread(fd, head, sizeof head, 0);
	close(fd);
	if (got < 512 || head[0] != 'M' || head[1] != 'Z') return STATUS_INVALID_IMAGE_FORMAT;
	int mem = memfd_create("params", 0);
	if (write(mem, &h, sizeof h) != sizeof h || write(mem, in->params, in->params_size) != (ssize_t)in->params_size) { close(mem); return STATUS_NO_MEMORY; }
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	for (int i = 0; i < 3; i++) {
		struct object *ob;
		int f = in->unix_fd[i];
		if (in->std_handle[i] && !ob_ref(in->std_handle[i], OB_FILE, &ob)) { if (ob->file.fd >= 0) f = ob->file.fd; ob_put(ob); }
		if (f >= 0 && f != i) posix_spawn_file_actions_adddup2(&fa, f, i);
		else if (f == i) fcntl(f, F_SETFD, 0);
	}
	posix_spawnattr_t at;
	sigset_t none;
	sigemptyset(&none);
	posix_spawnattr_init(&at);
	posix_spawnattr_setsigmask(&at, &none);
	posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGMASK);
	struct inherit *inh = inherit_begin(in->flags & RTX_SPAWN_INHERIT, &fa, mem);
	char v[64];
	snprintf(v, sizeof v, "%d", mem);
	setenv("RXWIN_PARAMS", v, 1);
	char *argv[] = { "winstart", h.image, NULL };
	pid_t pid;
	int e = posix_spawn(&pid, "/proc/self/exe", &fa, &at, argv, environ);
	unsetenv("RXWIN_PARAMS");
	posix_spawn_file_actions_destroy(&fa);
	posix_spawnattr_destroy(&at);
	close(mem);
	if (inh) inherit_end(inh, e ? 0 : pid);
	if (e) return errno_status(e);
	struct object *p = ob_new(OB_PROCESS), *t = ob_new(OB_THREAD);
	p->process.pid = pid;
	p->process.pidfd = syscall(SYS_pidfd_open, pid, 0);
	p->process.exit = 0x103;
	t->thread = calloc(1, sizeof *t->thread);
	t->thread->tid = pid;
	t->thread->exit = 0x103;
	out->process = handle_new(p, 0x1fffff, 0);
	out->thread = handle_new(t, 0x1fffff, 0);
	out->pid = out->tid = (void *)(uintptr_t)pid;
	return STATUS_SUCCESS;
}

static MSABI NTSTATUS NtRtxCreateProcess(RTX_SPAWN *in, RTX_SPAWNED *out) { return process_create(in, out); }

/* the block a parent sent, moved to where it fits; 0 when started from a shell */
void *spawn_params(void)
{
	const char *v = getenv("RXWIN_PARAMS");
	struct spawnhead h;
	if (!v) return NULL;
	int fd = atoi(v);
	unsetenv("RXWIN_PARAMS");
	if (pread(fd, &h, sizeof h, 0) != sizeof h) return NULL;
	uint8_t *p = vm_alloc(h.base & ~(GRAN - 1), h.size + (h.base & (GRAN - 1)), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, MEM_PRIVATE);
	uint8_t *at = p ? (uint8_t *)h.base : (p = vm_alloc(0, h.size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, MEM_PRIVATE));
	if (!at || pread(fd, at, h.size, sizeof h) != (ssize_t)h.size) return NULL;
	inherit_receive(fd, sizeof h + h.size);
	close(fd);
	if ((uint64_t)at != h.base)
		for (uint64_t o = 0x38; o < 0xf0; o += 8) {             /* the pointers of the fixed part */
			uint64_t *q = (uint64_t *)(at + o);
			if (*q >= h.base && *q < h.base + h.size) *q += (uint64_t)at - h.base;
		}
	/* what the C runtime of the parent wrote about its files has handles of its width */
	if (h.wow != g_wow) *(uint32_t *)(at + 0xe0) = 0;
	return at;
}

#define NEED_(n) need = (n); if (len < need) { st = STATUS_INFO_LENGTH_MISMATCH; break; }

static void collect(struct object *p)
{
	if (!p->process.exited && !p->process.self) p->process.exited = child_ended(p->process.pid, &p->process.exit);
}

static MSABI NTSTATUS NtOpenProcess(HANDLE *out, uint32_t access, OBJECT_ATTRIBUTES *oa, CLIENT_ID *id)
{
	int pid = (int)(uintptr_t)id->UniqueProcess;
	struct object *p;
	if (pid == getpid()) ob_ref((HANDLE)-1, OB_PROCESS, &p);
	else {
		int fd = syscall(SYS_pidfd_open, pid, 0);
		if (fd < 0) return errno == ESRCH ? STATUS_INVALID_CID : errno_status(errno);
		p = ob_new(OB_PROCESS);
		p->process.pid = pid;
		p->process.pidfd = fd;
		p->process.exit = 0x103;
	}
	*out = handle_new(p, access, oa ? oa->Attributes : 0);
	return STATUS_SUCCESS;
}

/* the exit code Linux keeps has 8 bits; a code that would look like success must not */
static int exit8(NTSTATUS code) { return (code & 0xff) || !code ? code & 0xff : 1; }

static MSABI NTSTATUS NtTerminateProcess(HANDLE h, NTSTATUS code)
{
	struct object *p;
	if (!h) { threads_stop(); return STATUS_SUCCESS; }
	NTSTATUS st = ob_ref(h, OB_PROCESS, &p);
	if (st) return st;
	if (p->process.self) { fflush(NULL); syscall(SYS_exit_group, exit8(code)); }
	if (kill(p->process.pid, SIGKILL)) st = errno_status(errno);
	ob_put(p);
	return st;
}

static uint64_t statm(int field)
{
	uint64_t v[7] = { 0 };
	FILE *f = fopen("/proc/self/statm", "re");
	if (f) { if (fscanf(f, "%lu %lu %lu", &v[0], &v[1], &v[2]) != 3) v[0] = 0; fclose(f); }
	return v[field] * PAGE;
}

static MSABI NTSTATUS NtQueryInformationProcess(HANDLE h, int cls, void *buf, uint32_t len, uint32_t *ret)
{
	struct object *p;
	NTSTATUS st = ob_ref(h, OB_PROCESS, &p);
	if (st) return st;
	uint32_t need = 0;
	int64_t *q = buf;
	switch (cls) {
	case 0:
		NEED_(48)
		collect(p);
		memset(buf, 0, 48);
		*(NTSTATUS *)buf = p->process.exit;
		q[1] = p->process.self ? (int64_t)peb : 0;
		q[2] = (1ll << sysconf(_SC_NPROCESSORS_ONLN)) - 1;
		*(int *)(q + 3) = 8;
		q[4] = p->process.pid;
		q[5] = p->process.self ? getppid() : 0;
		break;
	case 3:
		NEED_(88)
		memset(buf, 0, len < 96 ? len : 96);
		q[0] = q[1] = statm(0); q[3] = q[4] = statm(1); q[9] = q[10] = statm(1) - statm(2);
		break;
	case 4: {
		struct rusage u;
		NEED_(32)
		memset(&u, 0, sizeof u);
		if (p->process.self) getrusage(RUSAGE_SELF, &u);
		collect(p);
		q[0] = now_real(); q[1] = p->process.exited ? now_real() : 0;
		q[2] = u.ru_stime.tv_sec * 10000000ll + u.ru_stime.tv_usec * 10;
		q[3] = u.ru_utime.tv_sec * 10000000ll + u.ru_utime.tv_usec * 10;
		break;
	}
	case 7: case 30: NEED_(8) q[0] = 0; if (cls == 30) st = (NTSTATUS)0xC0000353; break;
	case 12: NEED_(4) *(uint32_t *)buf = 0; break;
	case 18: NEED_(2) ((uint8_t *)buf)[0] = 0; ((uint8_t *)buf)[1] = 2; break;
	case 20: NEED_(4) *(uint32_t *)buf = 64; break;
	case 21: NEED_(8) q[0] = (1ll << sysconf(_SC_NPROCESSORS_ONLN)) - 1; break;
	case 26: NEED_(8) q[0] = 0; break;
	case 31: NEED_(4) *(uint32_t *)buf = 1; break;
	case 34: NEED_(4) *(uint32_t *)buf = 0xd; break;
	case 36: NEED_(4) *(uint32_t *)buf = 0x5a3c96f1; break;
	default: st = STATUS_INVALID_INFO_CLASS; trace("NtQueryInformationProcess class %d", cls);
	}
	if (ret) *ret = need;
	ob_put(p);
	return st;
}

static MSABI NTSTATUS NtSetInformationProcess(HANDLE h, int cls, void *buf, uint32_t len)
{
	(void)h; (void)buf; (void)len;
	if (cls == 21) {
		cpu_set_t s;
		CPU_ZERO(&s);
		for (int i = 0; i < 64; i++) if (*(uint64_t *)buf >> i & 1) CPU_SET(i, &s);
		return sched_setaffinity(0, sizeof s, &s) ? STATUS_INVALID_PARAMETER : STATUS_SUCCESS;
	}
	return STATUS_SUCCESS;
}

const struct call proc_calls[] = {
#define C(n, f) { n, #f, f }
	C(0x070, NtRtxCreateProcess), C(0x071, NtOpenProcess), C(0x072, NtTerminateProcess), C(0x073, NtQueryInformationProcess), C(0x074, NtSetInformationProcess),
	{ 0, NULL, NULL }
};
