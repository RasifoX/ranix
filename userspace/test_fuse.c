/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A file system that is this program: it answers the messages of /dev/fuse from a few
 * files in memory, and a child uses the mount as any program would. Then: who is let
 * in, a signal while the program is slow, bad answers, and the program's death.
 * "OK", also where the kernel has no /dev/fuse. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

/* The answer to an open in the protocol spoken here; newer headers have a longer one */
#define OPEN_OUT 16

#define AT "/tmp/fusetest"
static int bad;
#define BAD(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); bad = 1; } while (0)
#define SYS(e) do { if ((e) < 0) BAD("%s: %s", #e, strerror(errno)); } while (0)

/* ── the program ── */
#define FILES 1024
#define ROOM  (1u << 20)
static struct file { int used, dir, up; unsigned mode, uid, gid, nlink; char name[64], *data, link[128]; size_t len; long long looked; time_t mt; } fs[FILES];
static int dev, opens, releases, forgets, interrupts, flushes;
static int spliced, pipes[2], cuts;            /* messages by splice(2), as libfuse can; O_TRUNC in the open */
static volatile int slow_unique_on;            /* reads of "slow" are not answered but by an interrupt */
static unsigned long long slow_unique;
static volatile unsigned long long still_unique;   /* the rename of "still", not answered here */

static void answer(unsigned long long unique, int err, const void *p, size_t n)
{
	static char b[ROOM + 64];
	struct fuse_out_header h = { .len = (unsigned)(sizeof h + (err ? 0 : n)), .error = -err, .unique = unique };
	memcpy(b, &h, sizeof h);
	if (!err && n) memcpy(b + sizeof h, p, n);
	if (spliced) {          /* the head and the data are two pieces in the pipe, one answer to the device */
		struct iovec v[2] = { { b, sizeof h }, { b + sizeof h, h.len - sizeof h } };
		if (vmsplice(pipes[1], v, h.len > sizeof h ? 2 : 1, 0) != (ssize_t)h.len) BAD("vmsplice: %s", strerror(errno));
		ssize_t r = splice(pipes[0], NULL, dev, NULL, h.len, SPLICE_F_MOVE);
		if (r != (ssize_t)h.len && errno != ENOENT && n != 8) BAD("an answer of %u by splice: %zd %s", h.len, r, strerror(errno));
		int fl = fcntl(pipes[0], F_GETFL);      /* what was not taken is no part of the next */
		fcntl(pipes[0], F_SETFL, fl | O_NONBLOCK);
		while (read(pipes[0], b, sizeof b) > 0) ;
		fcntl(pipes[0], F_SETFL, fl);
		return;
	}
	if (write(dev, b, h.len) != (ssize_t)h.len && errno != ENOENT && n != 8) {   /* 8: the half answer */ perror("fuse answer"); }
}

static void attr(int i, struct fuse_attr *a)
{
	memset(a, 0, sizeof *a);
	a->ino = (unsigned)i; a->mode = fs[i].mode; a->nlink = fs[i].nlink; a->uid = fs[i].uid; a->gid = fs[i].gid;
	a->size = fs[i].len; a->blocks = (fs[i].len + 511) / 512; a->blksize = 4096;
	a->mtime = a->ctime = a->atime = (unsigned long long)fs[i].mt;
}

static int find(int up, const char *name)
{
	for (int i = 2; i < FILES; i++) if (fs[i].used == 1 && fs[i].up == up && !strcmp(fs[i].name, name)) return i;
	return 0;
}

static int new(int up, const char *name, unsigned mode, const struct fuse_in_header *h)
{
	if (find(up, name)) return -EEXIST;
	for (int i = 2; i < FILES; i++) if (!fs[i].used) {
		fs[i] = (struct file){ .used = 1, .up = up, .mode = mode, .uid = h->uid, .gid = h->gid, .nlink = S_ISDIR(mode) ? 2 : 1, .mt = time(NULL) };
		snprintf(fs[i].name, sizeof fs[i].name, "%s", name);
		return i;
	}
	return -ENOSPC;
}

static void entry(int i, struct fuse_entry_out *e)
{
	memset(e, 0, sizeof *e);
	e->nodeid = (unsigned)i; e->entry_valid = 1; e->attr_valid = 1;
	attr(i, &e->attr);
	fs[i].looked++;
}

static int serve_one(char *b)
{
	ssize_t n = spliced ? splice(dev, NULL, pipes[1], NULL, 200000, 0) : read(dev, b, ROOM + 8192);
	if (spliced && n > 0 && read(pipes[0], b, ROOM + 8192) != n) BAD("a message through the pipe");
	if (n < 0) return errno == EINTR ? 1 : 0;
	struct fuse_in_header *h = (void *)b;
	char *arg = b + sizeof *h;
	int me = (int)h->nodeid, r;
	struct fuse_entry_out e;
	struct fuse_attr_out ao = { .attr_valid = 1 };
	if ((size_t)n != h->len) BAD("a message of %zd bytes says %u", n, h->len);
	switch (h->opcode) {
	case FUSE_INIT: {
		struct fuse_init_in *in = (void *)arg;
		unsigned all = FUSE_ATOMIC_O_TRUNC | FUSE_SPLICE_READ | FUSE_SPLICE_WRITE | FUSE_SPLICE_MOVE;
		if ((in->flags & all) != all || in->minor < 14) BAD("offered: 7.%u, flags %x", in->minor, in->flags);
		struct fuse_init_out o = { .major = 7, .minor = in->minor, .max_write = 65536, .flags = spliced ? all : 0 };
		answer(h->unique, 0, &o, 24);
		break; }
	case FUSE_LOOKUP:
		if (!strcmp(arg, "badkind")) { entry(1, &e); e.nodeid = 900; e.attr.mode = 0; answer(h->unique, 0, &e, sizeof e); break; }
		if (!strcmp(arg, "short")) { answer(h->unique, 0, &e, 8); break; }
		if (!strcmp(arg, "rootagain")) { entry(1, &e); answer(h->unique, 0, &e, sizeof e); break; }
		r = find(me, arg);
		if (!r) { answer(h->unique, ENOENT, 0, 0); break; }
		entry(r, &e); answer(h->unique, 0, &e, sizeof e);
		break;
	case FUSE_FORGET:
		forgets++;
		fs[me].looked -= (long long)((struct fuse_forget_in *)arg)->nlookup;
		if (me != 1 && fs[me].looked < 0) BAD("node %d: forgotten more than looked up", me);
		if (fs[me].used == 2 && !fs[me].looked) { free(fs[me].data); fs[me] = (struct file){ 0 }; }
		break;
	case FUSE_GETATTR: attr(me, &ao.attr); answer(h->unique, 0, &ao, sizeof ao); break;
	case FUSE_SETATTR: {
		struct fuse_setattr_in *s = (void *)arg;
		if (s->valid & FATTR_MODE) fs[me].mode = s->mode;
		if (s->valid & FATTR_UID) fs[me].uid = s->uid;
		if (s->valid & FATTR_GID) fs[me].gid = s->gid;
		if (s->valid & FATTR_MTIME) fs[me].mt = (time_t)s->mtime;
		if (s->valid & FATTR_SIZE) {
			if (s->size > ROOM) { answer(h->unique, EFBIG, 0, 0); break; }
			if (!fs[me].data) fs[me].data = calloc(1, ROOM);
			if (s->size < fs[me].len) memset(fs[me].data + s->size, 0, fs[me].len - s->size);
			fs[me].len = s->size;
		}
		attr(me, &ao.attr); answer(h->unique, 0, &ao, sizeof ao);
		break; }
	case FUSE_READLINK: answer(h->unique, 0, fs[me].link, strlen(fs[me].link)); break;
	case FUSE_SYMLINK:
		r = new(me, arg, S_IFLNK | 0777, h);
		if (r > 0) { snprintf(fs[r].link, sizeof fs[r].link, "%s", arg + strlen(arg) + 1); fs[r].len = strlen(fs[r].link); entry(r, &e); }
		answer(h->unique, r < 0 ? -r : 0, &e, sizeof e);
		break;
	case FUSE_MKNOD: case FUSE_MKDIR: {
		int d = h->opcode == FUSE_MKDIR;
		r = d ? new(me, arg + sizeof(struct fuse_mkdir_in), S_IFDIR | ((struct fuse_mkdir_in *)arg)->mode, h)
		      : new(me, arg + sizeof(struct fuse_mknod_in), ((struct fuse_mknod_in *)arg)->mode, h);
		if (r > 0) entry(r, &e);
		answer(h->unique, r < 0 ? -r : 0, &e, sizeof e);
		break; }
	case FUSE_CREATE: {
		struct { struct fuse_entry_out e; struct fuse_open_out o; } m = { 0 };
		r = new(me, arg + sizeof(struct fuse_create_in), S_IFREG | (((struct fuse_create_in *)arg)->mode & 07777), h);
		if (r > 0) { entry(r, &m.e); m.o.fh = 7000 + (unsigned)r; opens++; }
		answer(h->unique, r < 0 ? -r : 0, &m, sizeof m.e + OPEN_OUT);
		break; }
	case FUSE_UNLINK: case FUSE_RMDIR:
		r = find(me, arg);
		if (!r) { answer(h->unique, ENOENT, 0, 0); break; }
		if (h->opcode == FUSE_RMDIR) {
			int full = 0;
			for (int i = 2; i < FILES; i++) if (fs[i].used == 1 && fs[i].up == r) full = 1;
			if (full) { answer(h->unique, ENOTEMPTY, 0, 0); break; }
		}
		fs[r].used = 2; fs[r].nlink = 0;     /* until it is forgotten */
		answer(h->unique, 0, 0, 0);
		break;
	case FUSE_LISTXATTR: {          /* of any file: a name without its end */
		struct fuse_getxattr_out o = { .size = 4 };
		if (((struct fuse_getxattr_in *)arg)->size) answer(h->unique, 0, "user", 4);
		else answer(h->unique, 0, &o, sizeof o);
		break;
	}
	case FUSE_RENAME: {
		if (!strcmp((char *)arg + sizeof(struct fuse_rename_in), "still")) { still_unique = h->unique; break; }
		struct fuse_rename_in *m = (void *)arg;
		char *on = arg + sizeof *m, *nn = on + strlen(on) + 1;
		int t = find((int)m->newdir, nn);
		r = find(me, on);
		if (t && t != r) { fs[t].used = 2; fs[t].nlink = 0; }
		fs[r].up = (int)m->newdir;
		snprintf(fs[r].name, sizeof fs[r].name, "%s", nn);
		answer(h->unique, r ? 0 : ENOENT, 0, 0);
		break; }
	case FUSE_OPEN: case FUSE_OPENDIR: {
		struct fuse_open_out o = { .fh = 7000 + (unsigned)me };
		if (h->opcode == FUSE_OPEN) opens++;
		if (((struct fuse_open_in *)arg)->flags & O_TRUNC) {
			if (!spliced) BAD("O_TRUNC in an open, not asked for");
			cuts++;
			fs[me].len = 0;
		}
		answer(h->unique, 0, &o, OPEN_OUT);
		break; }
	case FUSE_READ: {
		struct fuse_read_in *q = (void *)arg;
		if (q->fh != 7000 + (unsigned)me) BAD("read with handle %llu of node %d", (unsigned long long)q->fh, me);
		if (!strcmp(fs[me].name, "slow")) { slow_unique = h->unique; slow_unique_on = 1; break; }
		size_t k = q->offset >= fs[me].len ? 0 : fs[me].len - q->offset;
		if (k > q->size) k = q->size;
		answer(h->unique, 0, fs[me].data + q->offset, k);
		break; }
	case FUSE_WRITE: {
		struct fuse_write_in *w = (void *)arg;
		struct fuse_write_out o = { .size = w->size };
		if (w->size > 65536 || h->len != sizeof *h + sizeof *w + w->size) BAD("a write of %u in a message of %u", w->size, h->len);
		if (w->offset + w->size > ROOM) { answer(h->unique, ENOSPC, 0, 0); break; }
		if (!fs[me].data) fs[me].data = calloc(1, ROOM);
		memcpy(fs[me].data + w->offset, arg + sizeof *w, w->size);
		if (w->offset + w->size > fs[me].len) fs[me].len = w->offset + w->size;
		fs[me].mt = time(NULL);
		answer(h->unique, 0, &o, sizeof o);
		break; }
	case FUSE_READDIR: {
		static char d[65536];
		struct fuse_read_in *q = (void *)arg;
		size_t at = 0;
		for (int i = (int)q->offset; i < FILES; i++) {
			const char *nm = i == 0 ? "." : i == 1 ? ".." : fs[i].name;
			if (i > 1 && (fs[i].used != 1 || fs[i].up != me)) continue;
			struct fuse_dirent *x = (void *)(d + at);
			size_t nl = strlen(nm), rec = (24 + nl + 7) & ~7ul;
			if (at + rec > q->size) break;
			x->ino = i > 1 ? (unsigned)i : 1; x->off = (unsigned)i + 1; x->namelen = (unsigned)nl;
			x->type = i > 1 ? fs[i].mode >> 12 : 4;
			memcpy(x->name, nm, nl);
			at += rec;
		}
		answer(h->unique, 0, d, at);
		break; }
	case FUSE_RELEASE: releases++; answer(h->unique, 0, 0, 0); break;
	case FUSE_FLUSH: flushes++; answer(h->unique, 0, 0, 0); break;
	case FUSE_RELEASEDIR: case FUSE_FSYNC: answer(h->unique, 0, 0, 0); break;
	case FUSE_STATFS: {
		struct fuse_statfs_out o = { .st = { .blocks = 1000, .bfree = 500, .bavail = 400, .files = FILES, .ffree = 9, .bsize = 4096, .frsize = 4096, .namelen = 63 } };
		answer(h->unique, 0, &o, sizeof o);
		break; }
	case FUSE_INTERRUPT:
		interrupts++;
		if (((struct fuse_interrupt_in *)arg)->unique != slow_unique) BAD("an interrupt of something else");
		if (slow_unique_on) { slow_unique_on = 0; answer(slow_unique, EINTR, 0, 0); }
		break;
	default: answer(h->unique, ENOSYS, 0, 0);
	}
	return 1;
}

static void *serve(void *x)
{
	char *b = malloc(ROOM + 8192);
	(void)x;
	while (serve_one(b)) ;
	if (errno != ENODEV) BAD("the program's read ended with %s", strerror(errno));
	free(b);
	return NULL;
}

/* ── its user ── */
static void files(void)
{
	static char w[300000], r[300000], b[256];
	struct stat s, s2;
	struct statfs sf;
	for (size_t i = 0; i < sizeof w; i++) w[i] = (char)(i * 31 % 253);
	int fd = open(AT "/a", O_RDWR | O_CREAT | O_EXCL, 0444);       /* read-only by mode, written by this descriptor */
	SYS(fd);
	if (write(fd, w, sizeof w) != sizeof w) BAD("write: %s", strerror(errno));
	SYS(fsync(fd));
	if (pread(fd, r, sizeof r, 0) != sizeof r || memcmp(w, r, sizeof w)) BAD("read back");
	SYS(fstat(fd, &s));
	if (s.st_size != sizeof w || (s.st_mode & 07777) != 0444) BAD("fstat: %lld %o", (long long)s.st_size, s.st_mode);
	char *m = mmap(NULL, sizeof w, PROT_READ, MAP_PRIVATE, fd, 0);
	if (m == MAP_FAILED || memcmp(m, w, sizeof w)) BAD("mapping");
	if (m != MAP_FAILED) munmap(m, sizeof w);
	m = mmap(NULL, sizeof w, PROT_READ, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED || memcmp(m, w, sizeof w)) BAD("shared mapping");
	if (m != MAP_FAILED) munmap(m, sizeof w);
	m = mmap(NULL, sizeof w, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);     /* here: refused, not half done */
	if (m == MAP_FAILED && errno != ENODEV) BAD("shared mapping to write: %s", strerror(errno));
	if (m != MAP_FAILED) munmap(m, sizeof w);
	SYS(ftruncate(fd, 1000));
	if (pread(fd, r, sizeof r, 0) != 1000) BAD("after ftruncate");
	SYS(close(fd));
	if (open(AT "/a", O_RDWR | O_CREAT | O_EXCL, 0600) >= 0 || errno != EEXIST) BAD("O_EXCL: %s", strerror(errno));
	SYS(fd = open(AT "/a", O_WRONLY | O_APPEND));
	if (write(fd, "tail", 4) != 4) BAD("append");
	close(fd);
	SYS(stat(AT "/a", &s));
	if (s.st_size != 1004) BAD("size after append: %lld", (long long)s.st_size);
	SYS(fd = open(AT "/a", O_RDWR | O_TRUNC));
	SYS(fstat(fd, &s));
	if (s.st_size) BAD("O_TRUNC left %lld", (long long)s.st_size);
	close(fd);

	SYS(mkdir(AT "/d", 0755));
	SYS(rename(AT "/a", AT "/d/b"));
	if (stat(AT "/a", &s) == 0 || errno != ENOENT) BAD("the old name is still there");
	SYS(stat(AT "/d/b", &s));
	SYS(symlink("d/b", AT "/l"));
	if (readlink(AT "/l", b, sizeof b) != 3 || memcmp(b, "d/b", 3)) BAD("readlink");
	SYS(stat(AT "/l", &s2));
	if (s.st_ino != s2.st_ino) BAD("the link leads elsewhere");
	SYS(chmod(AT "/d/b", 0640));
	struct timespec ts[2] = { { 1000, 0 }, { 2000, 0 } };
	SYS(utimensat(AT_FDCWD, AT "/d/b", ts, 0));
	SYS(stat(AT "/d/b", &s));
	if ((s.st_mode & 07777) != 0640 || s.st_mtime != 2000) BAD("chmod, utimensat: %o %lld", s.st_mode, (long long)s.st_mtime);
	if (rmdir(AT "/d") == 0 || errno != ENOTEMPTY) BAD("rmdir of a full one: %s", strerror(errno));
	if (setxattr(AT "/d/b", "user.x", "1", 1, 0) == 0 || errno != EOPNOTSUPP) BAD("setxattr: %s", strerror(errno));
	SYS(statfs(AT, &sf));
	if (sf.f_blocks != 1000 || sf.f_bavail != 400 || sf.f_type != 0x65735546) BAD("statfs: %lld %lld %lx", (long long)sf.f_blocks, (long long)sf.f_bavail, (long)sf.f_type);

	/* open, and its name goes */
	SYS(fd = open(AT "/d/b", O_RDWR));
	SYS(unlink(AT "/d/b"));
	if (write(fd, "still", 5) != 5 || pread(fd, b, 5, 0) != 5 || memcmp(b, "still", 5)) BAD("a file without a name");
	close(fd);
	SYS(unlink(AT "/l"));
	SYS(rmdir(AT "/d"));

	/* a listing longer than one answer, and removing while it is read */
	char p[64];
	SYS(mkdir(AT "/many", 0755));
	for (int i = 0; i < 900; i++) { snprintf(p, sizeof p, AT "/many/a-name-that-takes-room-%d", i); fd = open(p, O_CREAT | O_WRONLY, 0644); if (fd < 0) { BAD("%s: %s", p, strerror(errno)); break; } close(fd); }
	DIR *d = opendir(AT "/many");
	int n = 0;
	for (struct dirent *x; d && (x = readdir(d));) if (x->d_name[0] != '.') { n++; snprintf(p, sizeof p, AT "/many/%.40s", x->d_name); if (unlink(p)) BAD("unlink %s: %s", p, strerror(errno)); }
	if (d) closedir(d);
	if (n != 900) BAD("the listing had %d of 900", n);
	SYS(rmdir(AT "/many"));

	/* answers that make no sense */
	if (stat(AT "/badkind", &s) == 0 || errno != EIO) BAD("a file of no kind: %s", strerror(errno));
	if (stat(AT "/short", &s) == 0 || errno != EIO) BAD("half an answer: %s", strerror(errno));
	if (stat(AT "/rootagain", &s) == 0 || errno != EIO) BAD("the root as a file: %s", strerror(errno));
}

static void none(int s) { (void)s; }

/* Whether a child that does this ends within five seconds. */
static int ends(int what)
{
	pid_t c = fork();
	if (!c) {
		if (what) { void *m = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0); memset(m, 1, 1 << 20); _exit(munmap(m, 1 << 20) != 0); }
		int fd = open("/tmp/fuse-a", O_CREAT | O_WRONLY, 0600);
		close(fd);
		int e = rename("/tmp/fuse-a", "/tmp/fuse-b");
		unlink("/tmp/fuse-b");
		_exit(e != 0);
	}
	int st = -1;
	for (int i = 0; i < 500; i++) { if (waitpid(c, &st, WNOHANG) == c) return st == 0; usleep(10000); }
	kill(c, SIGKILL);
	return 0;
}

/* The program does not answer a rename: that is the matter of who asked. */
static void silent(void)
{
	int st;
	close(open(AT "/still", O_CREAT | O_WRONLY, 0644));
	char l[64];
	if (listxattr(AT "/still", l, sizeof l) >= 0 || errno != EIO) BAD("a list of names without its end: %s", strerror(errno));
	pid_t c = fork();
	if (!c) _exit(rename(AT "/still", AT "/moved") == 0 ? 0 : errno);
	for (int i = 0; i < 500 && !still_unique; i++) usleep(10000);
	if (!still_unique) BAD("the rename was not asked for");
	if (!ends(0)) BAD("a rename elsewhere waits for the program");
	if (!ends(1)) BAD("a munmap elsewhere waits for the program");
	answer(still_unique, EPERM, 0, 0);
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st) != EPERM) BAD("the rename it refused: %x", st);
	SYS(unlink(AT "/still"));
}

static int as(unsigned u, int what)
{
	int st;
	fflush(stdout);
	pid_t c = fork();
	if (!c) {
		struct stat s;
		if (u && (setgid(u) || setuid(u))) _exit(200);
		alarm(20);
		int r = what == 0 ? stat(AT "/f", &s) : what == 1 ? open(AT "/f", O_RDONLY) : what == 2 ? chmod(AT, 0700) : unlink(AT "/f");
		_exit(r < 0 ? errno : 0);
	}
	waitpid(c, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 256;
}

static void *slow_read(void *x)
{
	char b[8];
	int fd = open(AT "/slow", O_RDONLY);
	long r = read(fd, b, sizeof b);
	*(int *)x = r < 0 ? errno : 0;
	close(fd);
	return NULL;
}

static int mounted(unsigned uid, const char *more, pthread_t *t)
{
	char o[200];
	for (int i = 2; i < FILES; i++) free(fs[i].data);
	memset(fs, 0, sizeof fs);
	fs[1] = (struct file){ .used = 1, .dir = 1, .up = 1, .mode = S_IFDIR | 0755, .nlink = 2, .uid = uid, .gid = uid };
	dev = open("/dev/fuse", O_RDWR);
	snprintf(o, sizeof o, "fd=%d,rootmode=40000,user_id=%u,group_id=%u%s", dev, uid, uid, more);
	if (mount("test", AT, "fuse", MS_NOSUID | MS_NODEV, o)) { BAD("mount \"%s\": %s", o, strerror(errno)); return 0; }
	pthread_create(t, NULL, serve, NULL);
	return 1;
}

int main(void)
{
	pthread_t t, s[2];
	struct stat st;
	int e;
	if ((dev = open("/dev/fuse", O_RDWR)) < 0) { perror("/dev/fuse"); puts("OK"); return 0; }
	char small[8192];
	if (read(dev, small, sizeof small) >= 0 || errno != EPERM) BAD("read before the mount: %s", strerror(errno));
	mkdir(AT, 0755);
	static const char *const no[] = { "", "fd=%d", "fd=%d,rootmode=100000,user_id=0,group_id=0", "fd=0,rootmode=40000,user_id=0,group_id=0", "fd=%d,rootmode=40000,user_id=0,group_id=0,nosuch" };
	for (size_t i = 0; i < sizeof no / sizeof no[0]; i++) {
		char o[200];
		snprintf(o, sizeof o, no[i], dev);
		if (mount("test", AT, "fuse", 0, o) == 0) { BAD("\"%s\" is taken", o); umount(AT); }
		else if (errno != (i == 2 ? ENOTDIR : EINVAL)) BAD("\"%s\": %s", o, strerror(errno));
	}
	close(dev);

	SYS(pipe(pipes));
	SYS(fcntl(pipes[1], F_SETPIPE_SZ, 1 << 19));
	spliced = 1;
	if (mounted(0, "", &t)) {
		files();
		SYS(umount(AT));
		pthread_join(t, NULL);
		close(dev);
		if (!cuts) BAD("no open said O_TRUNC");
	}
	spliced = opens = releases = forgets = flushes = 0;

	if (mounted(0, "", &t)) {
		files();
		silent();
		int fd = open(AT "/slow", O_CREAT | O_WRONLY, 0644);
		if (write(fd, "x", 1) != 1) BAD("slow");
		close(fd);
		struct sigaction a = { .sa_handler = none };
		sigaction(SIGUSR1, &a, NULL);
		pthread_create(&s[0], NULL, slow_read, &e);
		for (int i = 0; i < 500 && !slow_unique_on; i++) usleep(10000);
		pthread_kill(s[0], SIGUSR1);
		pthread_join(s[0], NULL);
		if (e != EINTR || !interrupts) BAD("a signal during a slow read: %s, %d interrupts", strerror(e), interrupts);
		SYS(unlink(AT "/slow"));
		if (umount(AT)) BAD("umount: %s", strerror(errno));
		pthread_join(t, NULL);
		close(dev);
		if (opens != releases) BAD("%d opened, %d released", opens, releases);
		if (!forgets || !flushes) BAD("%d forgotten, %d flushed", forgets, flushes);
	}

	/* user 1000's mount: theirs alone, unless it says otherwise */
	for (int all = 0; all < 2; all++) if (mounted(1000, all ? ",allow_other,default_permissions" : "", &t)) {
		struct fuse_in_header h = { .uid = 1000, .gid = 1000 };
		(void)new(1, "f", S_IFREG | 0600, &h);
		int own = as(1000, 1), other = as(1001, 1), look = as(1001, 0), root = as(0, 1), ch = as(1001, 2), rm = as(1001, 3);
		if (own || other != EACCES || look != (all ? 0 : EACCES) || root != (all ? 0 : EACCES) || (ch != EPERM && ch != EACCES) || rm != EACCES)
			BAD("%s: owner %d, other opens %d, looks %d, root %d, other's chmod %d, unlink %d", all ? "for all" : "for one", own, other, look, root, ch, rm);
		SYS(umount(AT));
		pthread_join(t, NULL);
		close(dev);
	}

	/* the program dies with a read on its hands */
	fflush(stdout);
	int up[2];
	SYS(pipe(up));
	pid_t c = fork();
	if (!c) {
		char *b = malloc(ROOM + 8192);
		if (!mounted(0, "", &t)) _exit(1);
		int i = new(1, "slow", S_IFREG | 0644, &(struct fuse_in_header){ 0 });
		fs[i].data = calloc(1, ROOM);
		fs[i].len = 1;       /* of an empty file Linux asks nothing */
		(void)!write(up[1], "u", 1);
		for (;;) { if (slow_unique_on) { usleep(200000); _exit(0); } usleep(1000); }
		free(b);
	}
	(void)!read(up[0], small, 1);
	e = -1;
	pthread_create(&s[0], NULL, slow_read, &e);
	pthread_join(s[0], NULL);
	waitpid(c, NULL, 0);
	if (e != ENOTCONN) BAD("the program died under a read: %s", strerror(e));
	errno = 0;
	if (stat(AT "/slow", &st) == 0 || errno != ENOTCONN) BAD("after it died: %s", strerror(errno));
	SYS(umount(AT));
	rmdir(AT);
	puts(bad ? "FAIL" : "OK");
	return bad;
}
