/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * rxabi.h: what the kernel (or the Linux stand-in) and our ntdll agree on, and
 * the table through which the PE side reaches the ELF side of the process.
 * Only fixed-width types: both the mingw and the native compiler read it.
 */
#ifndef RANIX_WIN_RXABI_H
#define RANIX_WIN_RXABI_H

#include <stdint.h>

#define RTX_CALL_BASE 0x4E540000u       /* "NT": system call number of call 0 */

#define RTX_START_EXECVE  1u            /* started by execve */
/* NtRtxSignal(signal, what to do, LONG counts[4]): Ctrl+C, Ctrl+Break, close, and all of them, where a futex wake follows */
#define RTX_SIG_DEFAULT   0u
#define RTX_SIG_IGNORE    1u
#define RTX_SIG_COUNT     2u
#define RTX_START_SPAWN   2u            /* started by NtRtxCreateProcess */
#define RTX_START_STANDIN 0x80000000u   /* started by the stand-in: `unixside` is valid */

/* Handed to LdrInitializeThunk in r8 on the first thread, 0 on every other */
typedef struct {
	uint32_t size, version, flags, reserved;
	void *image_base, *ntdll_base;
	uint64_t argc;
	char **argv, **envp;
	char *exe_path;                 /* absolute Unix path of the .exe */
	void *std_handle[3];
	uint64_t *auxv;
	const void *unixside;           /* rx_unix_t, stand-in only; 0 in a 32-bit program */
	const char *dlldir;             /* Unix path of our DLLs for programs of this width */
} RTX_START;

typedef struct {
	uint32_t size, flags;           /* 1 = stay suspended until NtResumeThread, 2 = no stack: the caller fills in the TEB's */
	uint64_t stack_reserve, stack_commit;
	void *start, *arg;
	void *teb;                      /* out */
	void *thread;                   /* out: handle; stored last, then futex-woken */
	void *pid, *tid;                /* out: CLIENT_ID */
} RTX_ATTACH;
#define RTX_ATTACH_SUSPENDED 1u
#define RTX_ATTACH_NO_STACK  2u

typedef struct {
	uint32_t size, flags;           /* 1 = first thread suspended, 2 = inherit handles */
	void *image;                    /* UNICODE_STRING: NT path */
	void *params;
	uint64_t params_size;
	void *std_handle[3];
	int32_t unix_fd[3];
} RTX_SPAWN;
#define RTX_SPAWN_SUSPENDED 1u
#define RTX_SPAWN_INHERIT   2u

typedef struct {
	void *process, *thread;
	void *pid, *tid;
} RTX_SPAWNED;

#define RTX_FD_WAIT_READ  1u
#define RTX_FD_WAIT_WRITE 2u

/*
 * The ELF side. PE code calls these through sysv_abi pointers; everything else
 * (X11, GL, ALSA, FreeType, libm) is found with dlopen and dlsym.
 */
#ifdef __i386__
#define RX_SYSV                         /* 32-bit code cannot call these: it gets no table yet */
#else
#define RX_SYSV __attribute__((sysv_abi))
#endif
#define RX_UNIX_VERSION 1

typedef struct {
	uint32_t size, version;
	void *(RX_SYSV *open)(const char *path);                /* dlopen(RTLD_NOW | RTLD_GLOBAL) */
	void *(RX_SYSV *sym)(void *lib, const char *name);      /* lib 0 = RTLD_DEFAULT */
	const char *(RX_SYSV *error)(void);
	/* a detached glibc thread that runs entry(arg); returns 0 or an errno value */
	int (RX_SYSV *thread)(void (RX_SYSV *entry)(void *), void *arg, uint64_t stack);
	const char *unixdir;                                    /* our DLLs are there, our own ELF modules in unix/ below it */
	int (RX_SYSV *stack)(void **low, void **high);          /* of the calling thread; 0 or an errno value */
} rx_unix_t;

#endif
