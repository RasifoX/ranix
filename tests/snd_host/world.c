/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * A small world for the sound core to run in (stub/world.h). Its clock stands
 * still while a task runs and goes to the next thing that happens when all of them
 * sleep, so every run is the same and a second of sound takes no time. Tasks are
 * threads of which one has the word at a time.
 *
 * In a rough world (a seed is given) time also passes wherever a lock is let go,
 * now and then a lot of it, interrupts come there, and another task may get the
 * word: what a busy machine with several CPUs does.
 *
 * What the kernel would complain about ends the run: sleeping with a spinlock or in
 * an interrupt, a lock taken twice or left, memory used after it was freed or with
 * the wrong count, everybody asleep for ever.
 */
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "world.h"
#include "card.h"
#include <kernel/device.h>
#include <kernel/sound.h>

#define NEVER     (~0ull)
#define KEYS_MAX  16
#define RAM_PAGES 16384u
#define FDS       64
#define FD_FIRST  1000               /* the world's own, apart from the test's real ones */
#define BOOT_NS   5000000000ull

/* a call by a program: its -errno as programs see it */
#define PROG(r) ({ __typeof__(r) r_ = (r); if (r_ < 0) { errno = (int)-r_; r_ = -1; } r_; })

typedef struct sim_task {
	struct sim_task *next;
	pthread_t thread;
	sem_t     go;
	task_t    t;
	int       ready, done, polls, told, nkeys;
	const void *on, *keys[KEYS_MAX];   /* what it sleeps on */
	uint64_t  until;
	void *(*fn)(void *);
	void    (*kfn)(void);
	void     *arg, *ret;
} sim_task_t;

uint8_t *world_ram;
volatile uint64_t kernel_ticks;
static uint64_t now = BOOT_NS, seed;
static sim_task_t *tasks, *cur;
static int locks, in_irq;
static page_t pages[RAM_PAGES];
static uint8_t page_used[RAM_PAGES];

static void die(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	printf("WORLD at %llu.%06llu ms: ", (unsigned long long)((now - BOOT_NS) / 1000000), (unsigned long long)((now - BOOT_NS) % 1000000));
	vprintf(fmt, ap);
	printf("\n");
	va_end(ap);
	fflush(stdout);
	_Exit(3);
}

/* ---- chance ---- */

static uint64_t chance(uint64_t n)
{
	seed ^= seed << 13;
	seed ^= seed >> 7;
	seed ^= seed << 17;
	return seed % n;
}

/* ---- the clock, interrupts, and who has the word ---- */

static void interrupts(void)
{
	if (in_irq || locks) return;
	for (uint64_t at; (at = card_next()) <= now; ) {
		in_irq = 1;
		card_fire(at);
		if (locks) die("an interrupt left a lock taken");
		in_irq = 0;
	}
	kernel_ticks = now / 1000000;
}

/* the one after the last, or in a rough world any that is ready; NULL when none is */
static sim_task_t *next_ready(void)
{
	int n = 0;
	for (sim_task_t *t = tasks; t; t = t->next) {
		if (!t->ready && !t->done && t->until <= now) t->ready = 1;
		n += t->ready && !t->done;
	}
	if (!n) return NULL;
	int skip = seed ? (int)chance((uint64_t)n) : 0;
	for (sim_task_t *t = cur;;) {
		t = t->next ? t->next : tasks;
		if (t->ready && !t->done && skip-- == 0) return t;
	}
}

static void give_word(void)
{
	sim_task_t *me = cur, *t;
	while (!(t = next_ready())) {
		uint64_t at = card_next();
		for (sim_task_t *k = tasks; k; k = k->next) if (!k->done && k->until < at) at = k->until;
		if (at == NEVER) die("everybody sleeps for ever; the program on %p (%d keys)", tasks->on, tasks->nkeys);
		if (at > now) now = at;
		if (seed && chance(4) == 0) now += chance(chance(16) ? 200000 : 5000000);     /* nobody is on time */
		interrupts();
	}
	cur = t;
	if (t == me) return;
	sem_post(&t->go);
	if (!me->done) sem_wait(&me->go);
}

/* Time passes: work was done, or in a rough world anything at all */
static void moment(uint64_t ns)
{
	if (in_irq || locks) return;
	now += ns;
	if (seed && chance(4) == 0) now += chance(20000);
	if (seed && chance(300) == 0) now += chance(3000000);
	interrupts();
	if (seed && chance(6) == 0) give_word();
}

static void sleep_here(const void *on, uint64_t until)
{
	if (in_irq) die("sleeping in an interrupt");
	if (locks) die("sleeping with a spinlock taken");
	cur->on = on;
	cur->until = until;
	cur->ready = 0;
	give_word();
	cur->on = NULL;
	cur->until = NEVER;
}

static void *task_main(void *arg)
{
	sim_task_t *t = arg;
	sem_wait(&t->go);
	if (t->kfn) t->kfn();
	else t->ret = t->fn(t->arg);
	t->done = 1;
	for (sim_task_t *k = tasks; k; k = k->next) if (k->on == t) k->ready = 1;
	give_word();
	return NULL;
}

static sim_task_t *task_new(void *(*fn)(void *), void (*kfn)(void), void *arg)
{
	sim_task_t *t = calloc(1, sizeof *t), **at = &tasks;
	sem_init(&t->go, 0, 0);
	t->fn = fn;
	t->kfn = kfn;
	t->arg = arg;
	t->until = NEVER;
	t->ready = 1;
	t->t.tgid = getpid();
	while (*at) at = &(*at)->next;
	*at = t;
	if (fn || kfn) pthread_create(&t->thread, NULL, task_main, t);
	return t;
}

/* ---- what the kernel gives ---- */

uint64_t mono_ns(void) { if (!locks && !in_irq) now += 20; return now; }
void ranix_times_at(uint64_t mono, int64_t *ms, int64_t *mns, int64_t *rs, int64_t *rns)
{
	*ms = (int64_t)(mono / 1000000000); *mns = (int64_t)(mono % 1000000000);
	*rs = *ms + 1700000000; *rns = *mns;
}

uint64_t spin_lock_irq(spinlock_t *l)
{
	if (l->taken) die("a spinlock is taken twice");
	l->taken = 1;
	locks++;
	return 7;
}

void spin_unlock_irq(spinlock_t *l, uint64_t fl)
{
	if (!l->taken || fl != 7) die("a spinlock is let go that was not taken");
	l->taken = 0;
	locks--;
	moment(0);
}

void mutex_lock(mutex_t *m)
{
	if (in_irq || locks) die("a mutex in an interrupt or under a spinlock");
	if (m->owner == cur) die("a mutex is taken twice");
	while (m->owner) sleep_here(m, NEVER);
	m->owner = cur;
}

void mutex_unlock(mutex_t *m)
{
	if (m->owner != cur) die("a mutex is let go by another");
	m->owner = NULL;
	for (sim_task_t *t = tasks; t; t = t->next) if (t->on == m) t->ready = 1;
	moment(0);
}

void wait_queue_init(wait_queue_t *q) { q->wakes = 0; }
void wake_up(wait_queue_t *q)
{
	q->wakes++;
	for (sim_task_t *t = tasks; t; t = t->next) if (t->on == q) t->ready = 1;
}

void sleep_on_locked_until_ns(wait_queue_t *q, spinlock_t *l, uint64_t fl, uint64_t end)
{
	if (!l->taken || fl != 7) die("sleeping on a lock that is not taken");
	l->taken = 0;                        /* no moment between letting go and sleeping */
	locks--;
	sleep_here(q, end);
}
void sleep_on_locked(wait_queue_t *q, spinlock_t *l, uint64_t fl) { sleep_on_locked_until_ns(q, l, fl, NEVER); }
void task_sleep_until(uint64_t tick) { sleep_here(NULL, tick * 1000000); }
void ksleep_ms(unsigned ms) { sleep_here(NULL, now + ms * 1000000ull); }

void poll_note_key(const void *key)
{
	if (cur->polls && cur->nkeys < KEYS_MAX) cur->keys[cur->nkeys++] = key;
}

void poll_notify_key(const void *key)
{
	for (sim_task_t *t = tasks; t; t = t->next)
		for (int i = 0; i < t->nkeys; i++) if (t->keys[i] == key) { t->told = 1; if (!t->polls) t->ready = 1; }
}

task_t *task_current(void) { return &cur->t; }
int  task_has_actionable_signal(void) { return 0; }
int  proc_create(const char *name, void (*fn)(void)) { (void)name; task_new(NULL, fn, NULL); return 1; }
const char *ranix_uts_release(void) { return "6.6.0-ranix"; }
void kprintf(const char *fmt, ...) { (void)fmt; }
void pm_register(pm_ops_t *ops) { (void)ops; }

static int copy(void *to, const void *from, size_t n)
{
	if ((uintptr_t)to < 4096 || (uintptr_t)from < 4096) return -EFAULT;
	if (locks || in_irq) die("a program's memory touched under a spinlock");
	memcpy(to, from, n);
	moment(n / 8);
	return 0;
}
int copy_to_user(void *to, const void *from, size_t n)   { return copy(to, from, n); }
int copy_from_user(void *to, const void *from, size_t n) { return copy(to, from, n); }
int fop_copy_to(void *to, const void *from, size_t n)    { return copy(to, from, n); }
int fop_copy_from(void *to, const void *from, size_t n)  { return copy(to, from, n); }

/* ---- memory ---- */

void *kmalloc(size_t n) { return calloc(1, n); }
void kfree(void *p) { free(p); }

page_t *paddr_to_page(uint64_t phys)
{
	uint64_t i = (phys - PHYS_BASE) / PAGE_SIZE;
	if (phys < PHYS_BASE || i >= RAM_PAGES || !page_used[i]) die("no page at %#llx", (unsigned long long)phys);
	return &pages[i];
}

void *buddy_alloc(int order)
{
	uint32_t n = 1u << order;
	for (uint32_t i = n; i + n <= RAM_PAGES; i += n) {
		uint32_t k = 0;
		while (k < n && !page_used[i + k]) k++;
		if (k < n) continue;
		for (k = 0; k < n; k++) { page_used[i + k] = 1; pages[i + k].refcount = 1; }
		memset(world_ram + (uint64_t)i * PAGE_SIZE, 0xA5, (size_t)n * PAGE_SIZE);
		return (void *)(PHYS_BASE + (uint64_t)i * PAGE_SIZE);
	}
	return NULL;
}

void pmm_hold(void *phys) { paddr_to_page((uint64_t)phys)->refcount++; }
void pmm_free(void *phys)
{
	page_t *p = paddr_to_page((uint64_t)phys);
	if (--p->refcount) return;
	page_used[p - pages] = 0;
	memset(world_ram + (uint64_t)(p - pages) * PAGE_SIZE, 0x5A, PAGE_SIZE);
}
void pmm_free_block(uint64_t phys, int order)
{
	for (uint32_t i = 0; i < 1u << order; i++) pmm_free((void *)(phys + (uint64_t)i * PAGE_SIZE));
}
void buddy_free(uint64_t phys, int order) { pmm_free_block(phys, order); }

/* ---- work ---- */

static work_t *works;
static wait_queue_t works_wait;
static void work_thread(void)
{
	for (;;) {
		work_t *w = works;
		if (!w) { sleep_here(&works_wait, NEVER); continue; }
		works = w->next;
		w->queued = 0;
		w->fn(w);
	}
}
void work_init(work_t *w, void (*fn)(work_t *)) { memset(w, 0, sizeof *w); w->fn = fn; }
void workq_start(workq_t *q, const char *name, int n) { (void)name; (void)n; q->started = 1; task_new(NULL, work_thread, NULL); }
int  work_queue(workq_t *q, work_t *w)
{
	if (!q->started) die("work for a queue nobody serves");
	if (w->queued) return 0;
	w->queued = 1;
	w->next = works;
	works = w;
	wake_up(&works_wait);
	return 1;
}

/* ---- devices ---- */

static device_t *devices[64];
void device_init(device_t *d) { memset(d, 0, sizeof *d); d->refs = 1; }
device_t *device_get(device_t *d) { if (!d->refs) die("a freed device is taken"); d->refs++; return d; }
void device_put(device_t *d)
{
	if (!d->refs) die("a device is given back twice");
	if (--d->refs) return;
	if (d->added) die("%s is freed while it is there", d->name);
	device_t *up = d->holds_parent ? d->parent : NULL;
	d->release(d);
	if (up) device_put(up);
}
int device_add(device_t *d)
{
	for (int i = 0; i < 64; i++) {
		if (devices[i]) continue;
		devices[i] = d;
		d->added = 1;
		if (d->parent && !d->holds_parent) { device_get(d->parent); d->holds_parent = 1; }
		moment(1000);
		return 0;
	}
	return -ENOMEM;
}
void device_del(device_t *d)
{
	for (int i = 0; i < 64; i++) if (devices[i] == d) devices[i] = NULL;
	d->added = 0;
	moment(1000);
}

/* ---- files ---- */

static vfs_file_t *files[FDS];

vfs_file_t *fget(void *fds, int fd)
{
	(void)fds;
	vfs_file_t *f = fd >= FD_FIRST && fd < FD_FIRST + FDS ? files[fd - FD_FIRST] : NULL;
	if (f) f->refs++;
	return f;
}
void fput(vfs_file_t *f)
{
	if (--f->refs) return;
	if (f->inode->fops->close) f->inode->fops->close(f);
	free(f->inode);
	free(f);
}

/* /sys/kernel/volume, which kernel/fs/sysfs.c has */
static ssize_t volume_read(vfs_file_t *f, void *buf, size_t n)
{
	char t[16];
	int len = snprintf(t, sizeof t, "%d\n", sound_volume());
	if (f->pos || n < (size_t)len) return 0;
	f->pos = len;
	memcpy(buf, t, (size_t)len);
	return len;
}
static ssize_t volume_write(vfs_file_t *f, const void *buf, size_t n)
{
	(void)f;
	char t[16] = "";
	memcpy(t, buf, n < sizeof t - 1 ? n : sizeof t - 1);
	sound_set_volume(atoi(t));
	return (ssize_t)n;
}
static vfs_fops_t volume_fops = { .read = volume_read, .write = volume_write };

static vfs_inode_t *node_of(const char *path)
{
	if (!strcmp(path, "/sys/kernel/volume")) {
		vfs_inode_t *in = calloc(1, sizeof *in);
		in->fops = &volume_fops;
		return in;
	}
	for (int i = 0; i < 64 && !strncmp(path, "/dev/", 5); i++) {
		device_t *d = devices[i];
		if (!d || !d->devname || strcmp(d->devname, path + 5)) continue;
		vfs_inode_t *in = calloc(1, sizeof *in);
		in->rdev = d->devt;
		in->mode = S_IFCHR | d->devmode;
		in->gid = d->devgid;
		in->fops = d->fops;
		return in;
	}
	if (strncmp(path, "/proc/asound", 12)) return NULL;
	vfs_inode_t *in = snd_proc_root();
	char name[64];
	for (path += 12; in && *path == '/'; ) {
		size_t n = strcspn(++path, "/");
		snprintf(name, sizeof name, "%.*s", (int)n, path);
		path += n;
		vfs_inode_t *up = in;
		in = up->iops->lookup(up, name);
		free(up->priv);
		free(up);
	}
	return in;
}

int prog_open(const char *path, int flags, ...)
{
	moment(1000);
	vfs_inode_t *in = node_of(path);
	int fd = 0;
	if (!in) return PROG(-ENOENT);
	while (fd < FDS && files[fd]) fd++;
	if (fd == FDS) die("no more files");
	vfs_file_t *f = calloc(1, sizeof *f);
	f->inode = in;
	f->flags = flags;
	f->refs = 1;
	files[fd] = f;
	int r = in->fops->open ? in->fops->open(in, f, flags) : 0;
	if (r) { files[fd] = NULL; free(f); free(in); return PROG(r); }
	return FD_FIRST + fd;
}

int prog_close(int fd)
{
	vfs_file_t *f = fget(NULL, fd);
	moment(500);
	if (!f) return PROG(-EBADF);
	files[fd - FD_FIRST] = NULL;
	fput(f);
	fput(f);
	return 0;
}

ssize_t prog_read(int fd, void *buf, size_t n)
{
	vfs_file_t *f = fget(NULL, fd);
	moment(500);
	ssize_t r = !f ? -EBADF : !f->inode->fops->read ? -EINVAL : f->inode->fops->read(f, buf, n);
	if (f) fput(f);
	return PROG(r);
}

ssize_t prog_write(int fd, const void *buf, size_t n)
{
	vfs_file_t *f = fget(NULL, fd);
	moment(500);
	ssize_t r = !f ? -EBADF : !f->inode->fops->write ? -EINVAL : f->inode->fops->write(f, buf, n);
	if (f) fput(f);
	return PROG(r);
}

int prog_ioctl(int fd, unsigned long cmd, ...)
{
	va_list ap;
	va_start(ap, cmd);
	uint64_t arg = va_arg(ap, unsigned long);
	va_end(ap);
	vfs_file_t *f = fget(NULL, fd);
	moment(500);
	int r = !f ? -EBADF : !f->inode->fops->ioctl ? -ENOTTY : f->inode->fops->ioctl(f, (uint32_t)cmd, arg);
	if (f) fput(f);
	return PROG(r);
}

/* A task that polls sleeps until one of the keys its files named is told of, as the
 * kernel does it: a driver that forgets to tell leaves it asleep. */
int prog_poll(struct pollfd *p, nfds_t n, int ms)
{
	uint64_t end = ms < 0 ? NEVER : now + (uint64_t)ms * 1000000;
	moment(500);
	for (;;) {
		int hits = 0;
		cur->polls = 1;                  /* looking, not asleep; a key told of from here on counts */
		cur->nkeys = cur->told = 0;
		for (nfds_t i = 0; i < n; i++) {
			vfs_file_t *f = fget(NULL, p[i].fd);
			int r = !f ? POLLNVAL : f->inode->fops->poll ? f->inode->fops->poll(f) : POLLIN | POLLOUT;
			if (f) fput(f);
			p[i].revents = (short)(r & (p[i].events | POLLERR | POLLHUP | POLLNVAL));
			hits += p[i].revents != 0;
		}
		cur->polls = 0;
		if (hits || now >= end) { cur->nkeys = 0; return hits; }
		if (!cur->told) sleep_here(NULL, end);
	}
}

static void *read_only[8];                  /* mappings that stay so */

void *prog_mmap(void *at, size_t len, int prot, int flags, int fd, off_t off)
{
	vfs_file_t *f = fget(NULL, fd);
	(void)at;
	(void)flags;
	moment(500);
	len = (len + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
	int r = !f ? -EBADF : !f->inode->fops->mmap_page ? -ENODEV : 0, wr = (prot & PROT_WRITE) != 0;
	if (!r && f->inode->fops->mmap_check) r = f->inode->fops->mmap_check(f, (uint64_t)off, len, prot & PROT_READ, prot & PROT_WRITE);
	int fixed = r == VFS_MAP_NOWRITE;
	if (fixed) r = wr = 0;
	uint64_t first = 0;
	for (size_t o = 0; !r && o < len; o += PAGE_SIZE) {
		uint64_t p = f->inode->fops->mmap_page(f, off + (off_t)o, wr);
		if (!p) die("a mapping of %#lx was allowed and its page at %#zx is not there", (long)off, o);
		if (!o) first = p;
		else if (p != first + o) die("a mapping's pages do not follow each other");
	}
	if (f) fput(f);
	if (r) { errno = -r; return MAP_FAILED; }
	for (int i = 0; fixed && i < 8; i++)
		if (!read_only[i]) { read_only[i] = PHYS_TO_VIRT(first); break; }
	return PHYS_TO_VIRT(first);
}

int prog_mprotect(void *at, size_t len, int prot)
{
	(void)len;
	for (int i = 0; i < 8; i++)
		if (read_only[i] == at && prot & PROT_WRITE) { errno = EACCES; return -1; }
	return 0;
}

int prog_munmap(void *at, size_t len)
{
	uint64_t phys = PHYS_BASE + (uint64_t)((uint8_t *)at - world_ram);
	for (size_t o = 0; o < len; o += PAGE_SIZE) pmm_free((void *)(phys + o));
	for (int i = 0; i < 8; i++)
		if (read_only[i] == at) read_only[i] = NULL;
	moment(500);
	return 0;
}

/* ---- time and threads, for programs ---- */

int prog_nanosleep(const struct timespec *t, struct timespec *left)
{
	(void)left;
	sleep_here(NULL, now + (uint64_t)t->tv_sec * 1000000000 + (uint64_t)t->tv_nsec);
	return 0;
}
int prog_usleep(unsigned us) { sleep_here(NULL, now + us * 1000ull); return 0; }
int prog_clock_gettime(clockid_t c, struct timespec *t)
{
	(void)c;
	moment(100);
	t->tv_sec = (time_t)(now / 1000000000);
	t->tv_nsec = (long)(now % 1000000000);
	return 0;
}
int prog_pthread_create(pthread_t *t, const pthread_attr_t *a, void *(*fn)(void *), void *arg)
{
	(void)a;
	*t = (pthread_t)task_new(fn, NULL, arg);
	return 0;
}
int prog_pthread_join(pthread_t t, void **ret)
{
	sim_task_t *k = (sim_task_t *)t;
	while (!k->done) sleep_here(k, NEVER);
	if (ret) *ret = k->ret;
	return 0;
}
int prog_access(const char *path, int mode)
{
	(void)mode;
	vfs_inode_t *in = node_of(path);
	free(in);
	return in ? 0 : PROG(-ENOENT);
}
int prog_stat(const char *path, struct stat *st)
{
	vfs_inode_t *in = node_of(path);
	if (!in) return PROG(-ENOENT);
	memset(st, 0, sizeof *st);
	st->st_mode = in->mode;
	st->st_gid = in->gid;
	st->st_rdev = in->rdev;
	free(in);
	return 0;
}
FILE *prog_fopen(const char *path, const char *mode)
{
	static char text[1 << 16], group[] = "root:x:0:\naudio:x:29:somebody\n";
	if (!strcmp(path, "/etc/group")) return fmemopen(group, sizeof group - 1, "r");
	int fd = prog_open(path, O_RDONLY), n = 0;
	ssize_t r;
	(void)mode;
	if (fd < 0) return NULL;
	while ((r = prog_read(fd, text + n, sizeof text - (size_t)n)) > 0) n += (int)r;
	prog_close(fd);
	return n ? fmemopen(text, (size_t)n, "r") : NULL;
}

/* ---- the start ---- */

int program_main(int argc, char **argv);

/* world [SEED [the program's arguments]] */
int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	world_ram = mmap(NULL, (size_t)RAM_PAGES * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	seed = argc > 1 ? strtoull(argv[1], NULL, 0) * 0x9E3779B97F4A7C15ull : 0;
	cur = task_new(NULL, NULL, NULL);
	card_make();
	int r = program_main(argc > 1 ? argc - 1 : 1, argc > 1 ? argv + 1 : argv);
	for (int i = 0; i < FDS; i++) if (files[i]) prog_close(FD_FIRST + i);
	if (locks) die("a spinlock is still taken");
	card_unplug();
	for (int i = 0; i < 64; i++) if (devices[i] && devices[i]->devname && strcmp(devices[i]->devname, "snd/timer")) die("%s is still there", devices[i]->name);
	for (uint32_t i = 0; i < RAM_PAGES; i++) if (page_used[i]) die("page %u was not given back", i);
	fflush(stdout);
	_Exit(r);
}
