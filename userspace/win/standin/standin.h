/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * standin.h: a user space stand-in for the Windows system calls of the Ranix
 * kernel (win ABI, see ../include/rxabi.h), so that the same ntdll.dll and
 * everything above it can be built and tested on Linux. Children inherit
 * handles and get duplicated ones (share.c); names and share modes do not
 * reach another process.
 */
#ifndef RANIX_WIN_STANDIN_H
#define RANIX_WIN_STANDIN_H

#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <ucontext.h>
#include "wintypes.h"
#include "rxabi.h"

#define PAGE 4096ul
#define GRAN 65536ul
#define UP(x, a) (((x) + (a) - 1) & ~((uint64_t)(a) - 1))
#define DOWN(x, a) ((x) & ~((uint64_t)(a) - 1))
#define MAXWAIT 64
#define TICKS_1970 116444736000000000ll    /* 1601-01-01 to 1970-01-01 in 100 ns */

enum obtype { OB_EVENT = 1, OB_MUTANT, OB_SEMAPHORE, OB_TIMER, OB_FILE, OB_SECTION, OB_THREAD, OB_PROCESS, OB_IOCP, OB_FD, OB_PIPE };

struct thread;
struct object;

/* one thread waiting for one object; lives on the waiting thread's stack */
struct wblock {
	struct object *ob;
	struct wait *wait;
	struct wblock *next, **prev;
};

struct wait {
	struct thread *thread;
	int n, all, done;               /* done: result is set, thread may go on */
	bool take;                      /* a packet of the port is kept for it */
	NTSTATUS result;
	struct wblock blocks[MAXWAIT];
};

struct apc {
	struct apc *next;
	void *routine, *a1, *a2, *a3;
	struct object *timer;           /* freed with the queue, 0 = none */
};

struct iopacket {
	struct iopacket *next;
	void *key, *ctx;
	NTSTATUS status;
	uint64_t info;
};

struct file {
	int fd;
	char *path;                     /* Unix path */
	uint32_t access, share, options, attrs;
	int kind;                       /* FILE_DEVICE_* */
	bool seekable, append, sync, isdir, deleted, shared_entry;
	uint64_t dev, ino;
	void *dirbuf;                   /* directory listing being read */
	int dirn, diri;
	struct object *port;
	void *portkey;
	uint32_t portflags;
	struct pipe_end *pipe;
	struct sock *sock;              /* requests that wait, sock.c */
	bool issock;
	struct file *sharenext;
};

struct section {
	int fd;                         /* backing file or memfd */
	uint64_t size;
	uint32_t attrs, prot;
	bool image, owns_fd;
	char *path;
	uint8_t head[4096];             /* image: first page of the file */
	uint64_t filesize;
};

struct object {
	enum obtype type;
	int refs;
	int handles;                    /* locked */
	int signalled;                  /* events, threads, processes, files */
	struct wblock *waiters;
	char *name;
	struct object *nextname;
	struct shared *sh;              /* event, mutant, semaphore: other processes may have it, share.c */
	union {
		struct { int manual; } event;
		struct { struct thread *owner; int count; bool abandoned; } mutant;
		struct { int count, max; } sema;
		struct { int manual; int64_t due, period; struct thread *apcthread; void *apc, *apcarg; struct object *nextapc; } timer;
		struct file file;
		struct section section;
		struct thread *thread;
		struct { int pidfd, pid; NTSTATUS exit; bool self, exited; } process;
		struct { struct iopacket *head, **tail; int count, kept; } iocp;            /* kept: for threads that were woken and have not come yet */
		struct { int fd; uint32_t flags; } fd;
	};
};

struct thread {
	struct thread *next;
	void *teb;
	int tid;
	pthread_t pthread;
	struct object *ob;              /* the thread object, one reference */
	NTSTATUS exit;
	void *start;
	int wake;                       /* futex word: a wait of this thread is done */
	int eventfd;                    /* same, for waits that poll */
	bool polling;
	int alerted;                    /* NtAlertThread */
	int alertid;                    /* futex word of NtWaitForAlertByThreadId */
	struct apc *apcs, **apctail;
	struct object *apctimers;
	int in_wait;                    /* blocked inside the stand-in: counts as suspended */
	int suspend;                    /* suspend count */
	int suspended;                  /* futex word: 1 = stopped in the signal handler */
	ucontext_t *uc;                 /* registers while suspended */
	int prio;
	volatile int idle;              /* inside a call, blocked where nothing is held: may be stopped */
	volatile int held;              /* locks of the stand-in it has or waits for */
	int hurry;                      /* 1, 2: it was asked to stop long ago */
	int ending;                     /* 1: it ends itself, 2: another thread wants its end */
	NTSTATUS endcode;
	bool frozen;                    /* the process is ending: stopped for good */
	const uint32_t *gate;           /* 32-bit: the program's stack at the call that is running */
	uint64_t stackbase, stacksize;
	WCHAR *name;
	void *altstack;
	void *user_rip, *user_rsp;      /* where the current blocking call came from */
};

extern __thread struct thread *self;
extern struct thread *threads;
extern int g_trace;
extern void *ki_exception, *ki_apc;     /* entry points found in ntdll */
extern void *g_teb_pool;
extern char g_dlldir[];
extern void *peb;

/* core.c */
void mutex_lock(pthread_mutex_t *m);
void mutex_unlock(pthread_mutex_t *m);
void lock(void);
void unlock(void);
void futex_wait(int *word, int val, const struct timespec *abs);
void futex_wake(int *word, int n);
int64_t now_mono(void);                 /* 100 ns, CLOCK_MONOTONIC */
int64_t now_real(void);                 /* 100 ns since 1601 */
struct object *ob_new(enum obtype type);
void ob_get(struct object *ob);
void ob_put(struct object *ob);
HANDLE handle_new(struct object *ob, uint32_t access, uint32_t attrs);
NTSTATUS ob_ref(HANDLE h, enum obtype type, struct object **out);   /* takes a reference */
uint32_t handle_access(HANDLE h);
void ob_signal(struct object *ob);      /* state became signalled: let waiters look (locked) */
void event_set(struct object *ob);      /* locked */
NTSTATUS wait_objects(struct object **obs, int n, bool all, bool alertable, const LARGE_INTEGER *timeout);
NTSTATUS deliver_apcs(void);
void mutants_abandon(struct thread *t);
void die(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
void trace(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
NTSTATUS errno_status(int e);
char *name_utf8(const OBJECT_ATTRIBUTES *oa);
size_t utf16_utf8(const WCHAR *s, size_t n, char *out, size_t max);
size_t utf8_utf16(const char *s, size_t n, WCHAR *out, size_t max);
void iocp_post(struct object *port, void *key, void *ctx, NTSTATUS st, uint64_t info);   /* locked */

void thread_kick(struct thread *t);     /* locked */
/* share.c needs these: the table of handles, locked but for handle_at */
int handle_count(void);
struct object *handle_nth(int i, uint64_t *h, uint32_t *access, uint32_t *attrs);
void handle_at(HANDLE h, struct object *ob, uint32_t access, uint32_t attrs);

/* share.c */
#define SENT_HANDLES 0x10000000ull      /* handles a parent put into this process start here */
struct inherit;
void shared_close(struct object *ob);
bool shared_ready(struct object *ob, struct thread *t);
bool shared_take(struct object *ob, struct thread *t, bool *abandoned);
void shared_untake(struct object *ob, bool abandoned);
void shared_event(struct object *ob, bool on);
bool shared_signalled(struct object *ob);
int shared_count(struct object *ob);
bool shared_release(struct object *ob, int n, int *prev);
void shared_free(struct object *ob, bool abandoned);
int shared_poll(struct object *ob, int fd[2]);
bool child_ended(int pid, NTSTATUS *code);
struct inherit *inherit_begin(bool handles, posix_spawn_file_actions_t *fa, int mem);
void inherit_end(struct inherit *in, int pid);
void inherit_receive(int mem, off_t at);
NTSTATUS handle_send(int pid, struct object *ob, uint32_t access, uint32_t attrs, HANDLE *out);
bool handle_receive(uint32_t *index, struct object **ob, uint32_t *access, uint32_t *attrs);

/* vm.c */
void vm_init(void);
void *vm_alloc(uint64_t base, uint64_t size, uint32_t type, uint32_t prot, uint32_t kind);
void *vm_place(uint64_t want, uint64_t size);
void vm_note(void *base, uint64_t size, uint32_t kind, uint32_t allocprot);
void vm_note_range(void *base, uint64_t size, uint32_t prot);
void vm_forget(void *base);
NTSTATUS vm_probe(uint64_t addr, uint64_t size, bool write);   /* may the program read or write there? */
bool vm_guard_hit(uint64_t addr);       /* true when addr was in a guard page (now removed) */
int win_to_prot(uint32_t prot);

/* image.c */
NTSTATUS image_map(struct section *s, void **base);
void *image_export(void *base, const char *name);
struct object *section_open_image(const char *path, NTSTATUS *st);

/* file.c */
struct object *file_object(int fd, uint32_t access);   /* takes fd */
NTSTATUS file_from_fd(int fd, uint32_t access, uint32_t attrs, HANDLE *out);
void file_close(struct object *ob);
NTSTATUS nt_to_unix(const OBJECT_ATTRIBUTES *oa, char *out, size_t max, bool create);

/* a request that is over: status block, object, event, port, APC. late: the caller was told STATUS_PENDING before */
NTSTATUS io_complete(struct object *ob, HANDLE event, void *apc, void *ctx, struct thread *t, IO_STATUS_BLOCK *io, NTSTATUS st, uint64_t info, bool late);

/* sock.c */
NTSTATUS sock_rw(struct object *ob, bool write, HANDLE event, void *apcctx, void *apc, IO_STATUS_BLOCK *io, void *buf, uint32_t len);
NTSTATUS sock_control(struct object *ob, HANDLE event, void *apc, void *apcctx, IO_STATUS_BLOCK *io, const void *in, uint32_t inlen);
bool sock_cancel(struct object *ob, IO_STATUS_BLOCK *io);
void sock_close(struct file *f);

/* pipe.c */
void pipe_close(struct file *f);
NTSTATUS pipe_open(const char *name, uint32_t access, uint32_t options, struct object **out);
NTSTATUS pipe_rw(struct object *ob, bool write, HANDLE event, void *apcctx, void *apc, IO_STATUS_BLOCK *io, void *buf, uint32_t len);
NTSTATUS pipe_control(struct object *ob, uint32_t code, HANDLE event, void *apcctx, IO_STATUS_BLOCK *io, void *in, uint32_t inlen, void *out, uint32_t outlen);
NTSTATUS pipe_query(struct file *f, int cls, void *buf, uint32_t len, IO_STATUS_BLOCK *io);
bool pipe_cancel(struct object *ob, IO_STATUS_BLOCK *io);

/* thread.c */
struct thread *thread_new(void);
void thread_enter(struct thread *t, void *teb);
void thread_gone(struct thread *t, NTSTATUS code);
void thread_start(struct thread *t, uint64_t stack);
void suspend_point(void);
void thread_leave(struct thread *t);    /* give back what a glibc thread got to be a Windows thread */
void exceptions_init(void);
void altstack_init(struct thread *t);
void restore_context(const CONTEXT *c) __attribute__((noreturn));

/* wow.c: 32-bit programs */
extern bool g_wow;
extern void *exe_base, *wow_thunk, *wow_user;
void wow_init(void);
void wow_peb(void);
char unix_to_dos(const char *path, char *rest, size_t max);     /* drive letter, 0 = none */
NTSTATUS process_create(RTX_SPAWN *in, RTX_SPAWNED *out);
uint8_t *params_widen(const void *old, uint32_t size, uint64_t *newsize);   /* free() it */
uint32_t params_narrow(const void *old);
uint32_t wow_block(int argc, char **argv, const char *exe, void *ntdll, void *const std[3], bool spawned);
void wow_enter(struct thread *t, void *teb);
bool wow_leave(void);                   /* end this thread; false if it cannot return to where it came from */
NTSTATUS wow_context(struct thread *t, ucontext_t *uc, void *context, bool set);
void wow_start(uint32_t start, uint32_t arg, uint32_t ntdll, uint32_t block) __attribute__((noreturn));
void wow_fault(ucontext_t *uc, const EXCEPTION_RECORD *e);
uint32_t wow_callback(void *fn, void *a1, void *a2, void *a3);
#define SIGSTOPME (SIGRTMIN + 4)        /* thread.c */
void sig_fault(int, siginfo_t *, void *), sig_stop(int, siginfo_t *, void *), sig_count(int, siginfo_t *, void *);
void *call_find(uint32_t nr);           /* main.c */

/* the second word of a status block has the width of the program's pointers */
static inline void io_info(IO_STATUS_BLOCK *io, uint64_t v)
{
	if (g_wow) ((uint32_t *)io)[1] = v;
	else io->Information = v;
}

/* the call table: call.c */
struct call { uint32_t nr; const char *name; void *fn; };
extern const struct call calls[];
extern const int ncalls;

#endif
