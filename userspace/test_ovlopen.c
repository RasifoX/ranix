/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A file is copied up out of a layer, and into one, whose files are read and written
 * through what their open made: /proc and cgroup2 below, a FUSE file system below and
 * above. The FUSE program here takes a read or a write only with the handle its open
 * gave. A layer the kernel refuses (Linux: /proc below, FUSE above) is left out.
 * overlayfs and fuse documentation. Root. Prints FAIL lines, then OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define AT "/tmp/ovlopen"
#define HANDLE 77
#define SIZE 5000

/* The answer to an open in the protocol spoken here; newer headers have a longer one */
#define OPEN_OUT 16

static int fails;
static void fail(const char *what, const char *step) { fails++; printf("FAIL %s: %s, errno %d\n", what, step, errno); fflush(stdout); }

/* ---- the FUSE program: a few files in memory ---- */

static struct node { int up; char name[32]; mode_t mode; size_t size; char data[8192]; } node[24];
static int dev;

static void answer(uint64_t unique, int err, const void *p, size_t n)
{
	static char b[70000];
	struct fuse_out_header h = { .len = sizeof h + (err ? 0 : n), .error = -err, .unique = unique };
	memcpy(b, &h, sizeof h);
	if (!err && n) memcpy(b + sizeof h, p, n);
	if (write(dev, b, h.len) < 0 && errno != ENOENT) _exit(1);
}

static int find(int up, const char *name)
{
	for (int i = 2; i < 24; i++) if (node[i].up == up && !strcmp(node[i].name, name)) return i;
	return 0;
}

static int make(int up, const char *name, mode_t mode)
{
	int i = 2;
	while (i < 23 && node[i].up) i++;
	node[i] = (struct node){ .up = up, .mode = mode };
	snprintf(node[i].name, sizeof node[i].name, "%s", name);
	return i;
}

static void attr(int i, struct fuse_attr *a)
{
	*a = (struct fuse_attr){ .ino = i, .size = node[i].size, .mode = node[i].mode, .nlink = 1, .blksize = 4096 };
}

static void entry(uint64_t unique, int i)
{
	struct fuse_entry_out e = { .nodeid = i };
	attr(i, &e.attr);
	answer(unique, i ? 0 : ENOENT, &e, sizeof e);
}

static void serve(void)
{
	static char b[200000];
	for (ssize_t n; (n = read(dev, b, sizeof b)) > 0 || errno == EINTR; ) {
		if (n <= 0) continue;
		struct fuse_in_header *h = (void *)b;
		char *arg = b + sizeof *h;
		int id = (int)h->nodeid, i;
		switch (h->opcode) {
		case FUSE_INIT: { struct fuse_init_out o = { .major = 7, .minor = 31, .max_write = 65536 }; answer(h->unique, 0, &o, sizeof o); break; }
		case FUSE_LOOKUP: entry(h->unique, find(id, arg)); break;
		case FUSE_SETATTR: {
			struct fuse_setattr_in *s = (void *)arg;
			if (s->valid & FATTR_MODE) node[id].mode = (node[id].mode & S_IFMT) | (s->mode & 07777);
			if (s->valid & FATTR_SIZE) node[id].size = s->size;
		}	/* fall through */
		case FUSE_GETATTR: { struct fuse_attr_out o = { 0 }; attr(id, &o.attr); answer(h->unique, 0, &o, sizeof o); break; }
		case FUSE_MKNOD: { struct fuse_mknod_in *m = (void *)arg; entry(h->unique, make(id, (char *)(m + 1), m->mode)); break; }
		case FUSE_MKDIR: { struct fuse_mkdir_in *m = (void *)arg; entry(h->unique, make(id, (char *)(m + 1), S_IFDIR | m->mode)); break; }
		case FUSE_UNLINK: case FUSE_RMDIR: if ((i = find(id, arg))) node[i].up = 0; answer(h->unique, i ? 0 : ENOENT, NULL, 0); break;
		case FUSE_RENAME: {
			struct fuse_rename_in *r = (void *)arg;
			char *old = (char *)(r + 1), *nu = old + strlen(old) + 1;
			int t = find((int)r->newdir, nu);
			if ((i = find(id, old))) {
				if (t) node[t].up = 0;
				node[i].up = (int)r->newdir;
				snprintf(node[i].name, sizeof node[i].name, "%s", nu);
			}
			answer(h->unique, i ? 0 : ENOENT, NULL, 0);
			break;
		}
		case FUSE_OPEN: case FUSE_OPENDIR: { struct fuse_open_out o = { .fh = HANDLE }; answer(h->unique, 0, &o, OPEN_OUT); break; }
		case FUSE_READ: {
			struct fuse_read_in *r = (void *)arg;
			size_t k = r->offset < node[id].size ? node[id].size - r->offset : 0;
			answer(h->unique, r->fh == HANDLE ? 0 : EBADF, node[id].data + r->offset, k < r->size ? k : r->size);
			break;
		}
		case FUSE_WRITE: {
			struct fuse_write_in *w = (void *)arg;
			struct fuse_write_out o = { .size = w->size };
			int bad = w->fh != HANDLE ? EBADF : w->offset + w->size > sizeof node[id].data ? EFBIG : 0;
			if (!bad) memcpy(node[id].data + w->offset, w + 1, w->size);
			if (!bad && node[id].size < w->offset + w->size) node[id].size = w->offset + w->size;
			answer(h->unique, bad, &o, sizeof o);
			break;
		}
		case FUSE_READDIR: case FUSE_FLUSH: case FUSE_RELEASE: case FUSE_RELEASEDIR: answer(h->unique, 0, NULL, 0); break;
		case FUSE_FORGET: case FUSE_BATCH_FORGET: break;
		default: answer(h->unique, ENOSYS, NULL, 0);
		}
	}
}

/* Mounted at path, with "f" of SIZE bytes 'f' and the directories "u" and "w" in it; its process, or 0 */
static pid_t fuse_up(const char *path)
{
	int p[2];
	char ok = 0, o[100];
	if (pipe(p)) return 0;
	pid_t c = fork();
	if (!c) {
		dev = open("/dev/fuse", O_RDWR);
		snprintf(o, sizeof o, "fd=%d,rootmode=40000,user_id=0,group_id=0,allow_other", dev);
		node[1].mode = S_IFDIR | 0755;
		int f = make(1, "f", S_IFREG | 0644);
		memset(node[f].data, 'f', node[f].size = SIZE);
		make(1, "u", S_IFDIR | 0755);
		make(1, "w", S_IFDIR | 0755);
		if (dev < 0 || mount("t", path, "fuse", 0, o) || write(p[1], "u", 1) != 1) _exit(1);
		serve();
		_exit(0);
	}
	close(p[1]);
	if (read(p[0], &ok, 1) != 1) { waitpid(c, NULL, 0); c = 0; }
	close(p[0]);
	return c;
}

/* ---- what is asked ---- */

/* name, in lower, is opened for writing through an overlay of it: the copy reads as the
 * file did. want: its bytes, or 0 for a text that is another each time */
static void copy(const char *what, const char *lower, const char *upper, const char *name, int want)
{
	char o[300], f[100], b[SIZE + 100];
	snprintf(o, sizeof o, "lowerdir=%s,upperdir=%s/u,workdir=%s/w", lower, upper, upper);
	if (mount("o", AT "/m", "overlay", 0, o)) { printf("%s: refused (errno %d)\n", what, errno); return; }
	snprintf(f, sizeof f, AT "/m/%s", name);
	int fd = open(f, O_RDWR);
	if (fd < 0) fail(what, "open for writing");
	ssize_t n = fd < 0 ? 0 : read(fd, b, sizeof b);
	if (fd >= 0 && (want ? n != want : n < 0)) fail(what, "read of the copy");
	for (ssize_t i = 0; want && i < n; i++) if (b[i] != 'f') { fail(what, "other bytes in the copy"); break; }
	if (want && fd >= 0 && (pwrite(fd, "g", 1, 1) != 1 || pread(fd, b, 3, 0) != 3 || memcmp(b, "fgf", 3))) fail(what, "a write to the copy");
	if (fd >= 0) close(fd);
	if (umount(AT "/m")) fail(what, "umount");
}

int main(void)
{
	mkdir(AT, 0755);
	if (mount("none", AT, "tmpfs", 0, NULL)) { fail("tmpfs", "mount"); return 1; }
	static const char *const dirs[] = { "m", "cg", "fuse", "l", "1", "1/u", "1/w", "2", "2/u", "2/w", "3", "3/u", "3/w" };
	for (unsigned i = 0; i < sizeof dirs / sizeof *dirs; i++) { char p[60]; snprintf(p, sizeof p, AT "/%s", dirs[i]); mkdir(p, 0755); }
	copy("/proc below", "/proc", AT "/1", "meminfo", 0);
	if (!mount("none", AT "/cg", "cgroup2", 0, NULL)) {
		copy("cgroup2 below", AT "/cg", AT "/2", "cgroup.controllers", 0);
		umount2(AT "/cg", MNT_DETACH);
	}
	pid_t c = fuse_up(AT "/fuse");
	if (c) {
		copy("FUSE below", AT "/fuse", AT "/3", "f", SIZE);
		char b[SIZE];
		memset(b, 'f', sizeof b);
		int fd = open(AT "/l/f", O_CREAT | O_WRONLY, 0644);
		if (write(fd, b, sizeof b) != sizeof b) fail("tmpfs", "write");
		close(fd);
		copy("FUSE above", AT "/l", AT "/fuse", "f", SIZE);
		umount2(AT "/fuse", MNT_DETACH);
		kill(c, SIGKILL);
		waitpid(c, NULL, 0);
	} else puts("no FUSE in this kernel");
	umount2(AT, MNT_DETACH);
	rmdir(AT);
	puts(fails ? "FAIL" : "OK");
	return !!fails;
}
