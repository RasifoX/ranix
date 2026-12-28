/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* poll, ppoll, select and pselect6: wait for some of the files a call lists.
 *
 * Every listed file is asked once. Only if none is ready and the call may wait does it
 * go on their heads (kernel/poll.h), one entry for each file, and asks once more. From
 * then on it asks only those that told of an event: one that did not is as it was when
 * it was asked last. An entry pins its file, so a close meanwhile changes nothing for
 * the call, as on Linux. */
#include <kernel/syscall_poll.h>
#include <kernel/syscall.h>
#include <kernel/sigset.h>
#include <kernel/vfs.h>
#include <kernel/proc.h>
#include <kernel/errno.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>

/* ── a wait's end and its signal mask ── */

static uint64_t wait_end_after(uint64_t span_ns)
{
	uint64_t now = mono_ns();
	return span_ns >= POLL_FOREVER - 1 - now ? POLL_FOREVER - 1 : now + span_ns;
}

uint64_t wait_end_ms(int ms)
{
	return ms < 0 ? POLL_FOREVER : ms == 0 ? 0 : wait_end_after((uint64_t)ms * 1000000ULL);
}

static uint64_t wait_end_ts(const linux_timespec_t *ts)
{
	if (!ts->tv_sec && !ts->tv_nsec) return 0;
	if ((uint64_t)ts->tv_sec >= POLL_FOREVER / 2 / 1000000000ULL) return POLL_FOREVER - 1;
	return wait_end_after((uint64_t)ts->tv_sec * 1000000000ULL + (uint64_t)ts->tv_nsec);
}

long wait_end_set(uint64_t *end, const linux_timespec_t *ts)
{
	if (ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000) return -EINVAL;
	*end = wait_end_ts(ts);
	return 0;
}

long wait_end_user(uint64_t *end, const linux_timespec_t *uts)
{
	linux_timespec_t ts;
	*end = POLL_FOREVER;
	if (!uts) return 0;
	return copy_from_user(&ts, uts, sizeof(ts)) ? -EFAULT : wait_end_set(end, &ts);
}

long wait_mask_enter(const void *umask, size_t size)
{
	uint64_t m;
	if (!umask) return 0;
	if (!sigset_size_ok(size)) return -EINVAL;
	if (sigset_from_user(&m, umask)) return -EFAULT;
	process_t *p = task_current();
	p->sig_saved_mask = p->sig_mask;
	p->sig_mask = m & ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP));
	p->sig_mask_saved = 1;
	return 0;
}

long wait_mask_leave(long ret)
{
	process_t *p = task_current();
	if (ret != -EINTR && p->sig_mask_saved) {
		p->sig_mask = p->sig_saved_mask;
		p->sig_mask_saved = 0;
	}
	return ret;
}

/* The time that is left, as Linux gives it back. A timeout in memory that cannot be
 * written is no error, and one of zero is left alone. */
static linux_timespec_t wait_left(uint64_t end)
{
	uint64_t now = mono_ns(), left = end > now ? end - now : 0;
	return (linux_timespec_t){ (int64_t)(left / 1000000000ULL), (int64_t)(left % 1000000000ULL) };
}

/* ── a call asleep on many heads ── */

struct wait_call;
struct wait_ent {
	poll_ent_t        ent;
	struct wait_call *call;
	struct wait_ent  *next;     /* on call->told */
	volatile int      told;     /* it is on that stack */
	uint32_t          id;       /* which of the call's files: poll's index, select's number */
	vfs_file_t       *file;
	struct poll_src  *src;
};

#define WAIT_FEW 8   /* so many need no memory but the stack */
struct wait_more {
	struct wait_more *next;
	struct wait_ent   e[(4096 - sizeof(void *)) / sizeof(struct wait_ent)];
};
#define WAIT_MORE (sizeof(((struct wait_more *)0)->e) / sizeof(struct wait_ent))

struct wait_call {
	process_t        *task;
	volatile int      hit;      /* some file told of an event */
	struct wait_ent  *told;     /* those that did: pushed by any CPU */
	struct wait_ent  *todo;     /* those taken off told and not asked yet */
	unsigned          n;        /* entries in use */
	unsigned          unnamed;  /* of files that name no head */
	struct wait_more *more;     /* the newest piece first */
	struct wait_ent   few[WAIT_FEW];
};

static int call_wake(struct poll_src *s, poll_ent_t *e, uint32_t events)
{
	(void)s; (void)events;
	struct wait_ent *w = (struct wait_ent *)e;
	struct wait_call *c = w->call;
	if (__atomic_load_n(&w->told, __ATOMIC_RELAXED) || __atomic_exchange_n(&w->told, 1, __ATOMIC_SEQ_CST)) return 1;
	struct wait_ent *old = __atomic_load_n(&c->told, __ATOMIC_RELAXED);
	do w->next = old;
	while (!__atomic_compare_exchange_n(&c->told, &old, w, 1, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED));
	if (!__atomic_exchange_n(&c->hit, 1, __ATOMIC_SEQ_CST)) task_wake(c->task);
	return 1;
}

static void call_init(struct wait_call *c)
{
	c->task = task_current();
	c->hit  = 0;
	c->told = c->todo = NULL;
	c->n    = c->unnamed = 0;
	c->more = NULL;
}

static struct wait_ent *call_entry(struct wait_call *c)
{
	if (c->n < WAIT_FEW) return &c->few[c->n++];
	unsigned at = (c->n - WAIT_FEW) % WAIT_MORE;
	if (!at) {
		struct wait_more *m = kmalloc_buf(sizeof(*m));
		if (!m) return NULL;
		m->next = c->more;
		c->more = m;
	}
	c->n++;
	return &c->more->e[at];
}

/* The call waits for f too, whose reference it takes over. *bits: what f is ready for
 * now that no event is missed any more. */
static long call_add(struct wait_call *c, vfs_file_t *f, uint32_t want, uint32_t id, uint32_t *bits)
{
	struct wait_ent *w = call_entry(c);
	if (!w) {
		fput(f);
		return -ENOMEM;
	}
	*w = (struct wait_ent){ .ent = { .wake = call_wake, .want = want }, .call = c, .id = id, .file = f, .src = file_poll_src(f) };
	if (w->src == &poll_unnamed) c->unnamed++;
	if (w->src) poll_src_add(w->src, &w->ent);
	*bits = file_poll_bits(f) & want;
	return 0;
}

/* Sleep until a file tells of an event: 0, or -EINTR or -ETIMEDOUT */
static long call_sleep(struct wait_call *c, uint64_t end)
{
	if (task_has_actionable_signal()) return -EINTR;
	uint64_t stop = end;
	if (c->unnamed) {
		uint64_t again = mono_ns() + POLL_UNNAMED_NS;
		if (again < end) stop = again;
	}
	task_sleep_flag_until_ns(&c->hit, stop == POLL_FOREVER ? 0 : stop);
	if (!c->hit) {
		if (task_has_actionable_signal()) return -EINTR;
		int over = end != POLL_FOREVER && mono_ns() >= end;
		if (over && !c->unnamed) return -ETIMEDOUT;
		if (c->unnamed) poll_notify();   /* files without a head: look at them again, */
		if (over) c->unnamed = 0;        /*   the last time if the wait is over */
	}
	c->hit = 0;
	smp_mb();
	c->todo = __atomic_exchange_n(&c->told, NULL, __ATOMIC_SEQ_CST);
	return 0;
}

/* The next file that told of an event and is ready; NULL: no more */
static struct wait_ent *call_next(struct wait_call *c, uint32_t *bits)
{
	struct wait_ent *w;
	while ((w = c->todo)) {
		c->todo = w->next;
		__atomic_store_n(&w->told, 0, __ATOMIC_SEQ_CST);
		smp_mb();   /* an event from here on tells again; one before is seen by the look */
		*bits = file_poll_bits(w->file) & w->ent.want;
		if (*bits) return w;
	}
	return NULL;
}

static void entry_end(struct wait_ent *w)
{
	if (w->src) poll_src_del(w->src, &w->ent);
}

static void call_end(struct wait_call *c)
{
	unsigned few = c->n < WAIT_FEW ? c->n : WAIT_FEW, last = c->n - few;
	struct wait_more *m, *next;
	/* off every head first, then the files go: a last fput may take a while */
	for (unsigned i = 0; i < few; i++) entry_end(&c->few[i]);
	unsigned in = last ? (last - 1) % WAIT_MORE + 1 : 0;
	for (m = c->more, last = in; m; m = m->next, last = WAIT_MORE)
		for (unsigned i = 0; i < last; i++) entry_end(&m->e[i]);
	for (unsigned i = 0; i < few; i++) fput(c->few[i].file);
	for (m = c->more, last = in; m; m = next, last = WAIT_MORE) {
		next = m->next;
		for (unsigned i = 0; i < last; i++) fput(m->e[i].file);
		kfree(m);
	}
}

/* ── one look at a descriptor ── */

/* What fd is ready for, POLLNVAL if it is not open. */
static uint32_t fd_poll_bits(int fd)
{
	FDGET(f, fd);
	return f.file ? file_poll_bits(f.file) : POLLNVAL;
}

/* ── poll ── */

/* poll's numbers for room to write are other ones on mips (epoll's are the same on
 * every architecture) */
#ifndef ARCH_POLLWRNORM
#define ARCH_POLLWRNORM POLLWRNORM
#define ARCH_POLLWRBAND POLLWRBAND
#endif
#define POLL_WR_KERNEL (POLLWRNORM | POLLWRBAND)

static uint32_t poll_want(short events)
{
	uint32_t e = (uint16_t)events, k = e & ~(uint32_t)POLL_WR_KERNEL;
	if (e & ARCH_POLLWRNORM) k |= POLLWRNORM;
	if (e & ARCH_POLLWRBAND) k |= POLLWRBAND;
	return k | POLLERR | POLLHUP;
}

static short poll_result(uint32_t bits)
{
	uint32_t u = bits & ~(uint32_t)POLL_WR_KERNEL;
	if (bits & POLLWRNORM) u |= ARCH_POLLWRNORM;
	if (bits & POLLWRBAND) u |= ARCH_POLLWRBAND;
	return (short)u;
}

/* The files of p[0..n) one after the other; res gets what each is ready for. Their
 * number, or -ENOMEM. c: wait for them too, as long as none is ready. */
static long poll_look(fd_table_t *t, const linux_pollfd_t *p, unsigned n, short *res, struct wait_call *c)
{
	long ready = 0;
	for (unsigned i = 0; i < n; i++) {
		uint32_t bits = 0, want = poll_want(p[i].events);
		if (p[i].fd < 0) bits = 0;
		else if (c && !ready) {
			vfs_file_t *f = fget(t, p[i].fd);
			long r = f ? call_add(c, f, want, i, &bits) : 0;
			if (r) return r;
			if (!f) bits = POLLNVAL;
		}
		else bits = fd_poll_bits(p[i].fd) & (want | POLLNVAL);
		res[i] = poll_result(bits);
		if (bits) ready++;
	}
	return ready;
}

static long poll_sleep(fd_table_t *t, const linux_pollfd_t *p, unsigned n, short *res, uint64_t end)
{
	struct wait_call c;
	struct wait_ent *w;
	uint32_t bits;
	call_init(&c);
	long ready = poll_look(t, p, n, res, &c);
	while (!ready && !(ready = call_sleep(&c, end)))
		while ((w = call_next(&c, &bits))) {
			res[w->id] = poll_result(bits);
			ready++;
		}
	call_end(&c);
	return ready;
}

#define POLL_FEW 32

static long poll_until(linux_pollfd_t *ufds, uint64_t nfds, uint64_t end)
{
	end = wait_end_resume(end);
	fd_table_t *t = task_current()->fds;
	if (nfds > (uint64_t)t->rlim_nofile) return -EINVAL;
	unsigned n = (unsigned)nfds;
	struct { linux_pollfd_t p[POLL_FEW]; short res[POLL_FEW]; } few;
	linux_pollfd_t *p = few.p;
	short *res = few.res;
	if (n > POLL_FEW) {
		p = kmalloc_buf(n * (sizeof(*p) + sizeof(*res)));
		if (!p) return -ENOMEM;
		res = (short *)(p + n);
	}
	long r = -EFAULT;
	if (n && copy_from_user(p, ufds, n * sizeof(*p))) goto out;
	r = poll_look(t, p, n, res, NULL);
	if (!r && task_has_actionable_signal()) r = -EINTR;
	if (!r && end) r = poll_sleep(t, p, n, res, end);
	if (r == -ETIMEDOUT) r = 0;
	if (r < 0) goto out;
	/* only revents is the caller's to find changed, and most of them are as they were */
	for (unsigned i = 0; i < n; i++)
		if (p[i].revents != res[i] && put_user(res[i], &ufds[i].revents)) {
			r = -EFAULT;
			break;
		}
out:
	if (p != few.p) kfree(p);
	return r;
}

long sys_poll(linux_pollfd_t *fds, uint64_t nfds, int timeout_ms)
{
	return poll_until(fds, nfds, wait_end_ms(timeout_ms));
}

/* personality(2): what a call was given as its time stays as it was */
static int times_stay(void) { return !!(task_current()->personality & 0x4000000); }   /* STICKY_TIMEOUTS */

static void end_to_user(linux_timespec_t *uts, uint64_t end)
{
	if (times_stay()) return;
	if (!uts || !end) return;
	linux_timespec_t left = wait_left(end);
	(void)!copy_to_user(uts, &left, sizeof(left));
}

long sys_ppoll(linux_pollfd_t *fds, uint64_t nfds, linux_timespec_t *uts, void *sigmask, size_t sigsetsize)
{
	uint64_t end;
	long r = wait_end_user(&end, uts);
	if (!r) r = wait_mask_enter(sigmask, sigsetsize);
	if (r) return r;
	r = wait_mask_leave(poll_until(fds, nfds, end));
	end_to_user(uts, end);
	return r;
}

/* ── select ── */

/* The sets are arrays of the caller's unsigned long, descriptor i at word i / bits, bit
 * i % bits. Which events make a file count for each: as Linux's. */
#define SEL_BITS  (8 * sizeof(unsigned long))
#define SEL_IN    (POLLRDNORM | POLLRDBAND | POLLIN | POLLHUP | POLLERR)
#define SEL_OUT   (POLLWRBAND | POLLWRNORM | POLLOUT | POLLERR)
#define SEL_EX    POLLPRI
#define SEL_SETS  3
static const uint32_t sel_events[SEL_SETS] = { SEL_IN, SEL_OUT, SEL_EX };

struct sel {
	unsigned       n, words;
	unsigned long *in, *out;   /* SEL_SETS sets of words each */
};

static uint32_t sel_want(const struct sel *s, unsigned fd)
{
	uint32_t want = 0;
	for (int k = 0; k < SEL_SETS; k++)
		if (s->in[k * s->words + fd / SEL_BITS] >> (fd % SEL_BITS) & 1) want |= sel_events[k];
	return want;
}

/* fd is ready for bits: in how many sets that counts */
static long sel_result(struct sel *s, unsigned fd, uint32_t bits)
{
	long sets = 0;
	for (int k = 0; k < SEL_SETS; k++) {
		unsigned w = k * s->words + fd / SEL_BITS;
		if (!(s->in[w] >> (fd % SEL_BITS) & 1) || !(bits & sel_events[k])) continue;
		s->out[w] |= 1UL << (fd % SEL_BITS);
		sets++;
	}
	return sets;
}

/* As poll_look; -EBADF for one that is not open */
static long sel_look(fd_table_t *t, struct sel *s, struct wait_call *c)
{
	long ready = 0;
	for (unsigned w = 0; w < s->words; w++) {
		unsigned long any = s->in[w] | s->in[s->words + w] | s->in[2 * s->words + w];
		for (; any; any &= any - 1) {
			unsigned fd = w * SEL_BITS + (unsigned)__builtin_ctzll(any);
			uint32_t bits;
			if (fd >= s->n) break;
			if (c && !ready) {
				vfs_file_t *f = fget(t, (int)fd);
				if (!f) return -EBADF;
				long r = call_add(c, f, sel_want(s, fd), fd, &bits);
				if (r) return r;
			}
			else bits = fd_poll_bits((int)fd);
			if (bits & POLLNVAL) return -EBADF;
			ready += sel_result(s, fd, bits);
		}
	}
	return ready;
}

static long sel_sleep(fd_table_t *t, struct sel *s, uint64_t end)
{
	struct wait_call c;
	struct wait_ent *w;
	uint32_t bits;
	call_init(&c);
	long ready = sel_look(t, s, &c);
	while (!ready && !(ready = call_sleep(&c, end)))
		while ((w = call_next(&c, &bits))) ready += sel_result(s, w->id, bits);
	call_end(&c);
	return ready;
}

#define SEL_FEW 4   /* words of a set: 256 descriptors */

static long select_until(int nfds, void *const uset[SEL_SETS], uint64_t end)
{
	end = wait_end_resume(end);
	if (nfds < 0) return -EINVAL;
	fd_table_t *t = task_current()->fds;
	int cap = fd_table_cap(t);
	if (nfds > cap) nfds = cap;   /* past the table nothing can be open */
	unsigned long few[2 * SEL_SETS * SEL_FEW];
	struct sel s = { .n = (unsigned)nfds, .words = ((unsigned)nfds + SEL_BITS - 1) / SEL_BITS, .in = few };
	size_t bytes = s.words * sizeof(unsigned long);
	if (s.words > SEL_FEW && !(s.in = kmalloc_buf(2 * SEL_SETS * bytes))) return -ENOMEM;
	s.out = s.in + SEL_SETS * s.words;
	memset(s.in, 0, 2 * SEL_SETS * bytes);
	long r = -EFAULT;
	for (int k = 0; bytes && k < SEL_SETS; k++)
		if (uset[k] && copy_from_user(s.in + k * s.words, uset[k], bytes)) goto out;
	r = sel_look(t, &s, NULL);
	if (!r && task_has_actionable_signal()) r = -EINTR;
	if (!r && end) r = sel_sleep(t, &s, end);
	if (r == -ETIMEDOUT) r = 0;
	/* all three go back: a file that was asked about and is not ready reads 0 */
	for (int k = 0; r >= 0 && bytes && k < SEL_SETS; k++)
		if (uset[k] && copy_to_user(uset[k], s.out + k * s.words, bytes)) r = -EFAULT;
out:
	if (s.in != few) kfree(s.in);
	return r;
}

long sys_select(int nfds, void *r, void *w, void *e, linux_timeval_t *utv)
{
	uint64_t end = POLL_FOREVER;
	if (utv) {
		linux_timeval_t tv;
		if (copy_from_user(&tv, utv, sizeof(tv))) return -EFAULT;
		/* a million microseconds and more count as the seconds they are */
		uint64_t sec = (uint64_t)tv.tv_sec + (uint64_t)(tv.tv_usec / 1000000);
		long bad = wait_end_set(&end, &(linux_timespec_t){ (int64_t)sec, tv.tv_usec % 1000000 * 1000 });
		if (bad) return bad;
	}
	long ret = select_until(nfds, (void *const[]){ r, w, e }, end);
	if (utv && end && !times_stay()) {
		linux_timespec_t left = wait_left(end);
		linux_timeval_t tv = { left.tv_sec, left.tv_nsec / 1000 };
		(void)!copy_to_user(utv, &tv, sizeof(tv));
	}
	return ret;
}

long sys_pselect6(int nfds, void *r, void *w, void *e, linux_timespec_t *uts, void *sigarg)
{
	struct { const void *set; size_t len; } sa = { NULL, 0 };
	uint64_t end;
	if (sigarg && copy_from_user(&sa, sigarg, sizeof(sa))) return -EFAULT;
	long ret = wait_end_user(&end, uts);
	if (!ret) ret = wait_mask_enter(sa.set, sa.len);
	if (ret) return ret;
	ret = wait_mask_leave(select_until(nfds, (void *const[]){ r, w, e }, end));
	end_to_user(uts, end);
	return ret;
}
