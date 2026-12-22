// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* /proc/PID/io, as Linux (CONFIG_TASK_IO_ACCOUNTING): what read(2), write(2)
 * and their vectored and positional kin moved (rchar, wchar), how many calls
 * they were (one readv is one), and what reached a disk (read_bytes,
 * write_bytes, cancelled_write_bytes); a thread's own under task/TID, ended
 * threads and waited-for children in the process's; 0400, refused to who may
 * not trace the task; getrusage's ru_inblock and ru_oublock from the same
 * counts. An argument names a directory on a disk, for the disk's part. Ranix
 * had no such file (LTP readahead02 skipped itself). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); putchar('\n'); bad = 1; } } while (0)

struct io { unsigned long long rchar, wchar, syscr, syscw, rb, wb, cancelled; };

static int get(const char *path, struct io *o)
{
	char b[512];
	int fd = open(path, O_RDONLY);
	if (fd < 0) return -errno;
	ssize_t n = read(fd, b, sizeof b - 1);
	int e = errno;
	close(fd);
	if (n < 0) return -e;
	b[n] = 0;
	return sscanf(b, "rchar: %llu\nwchar: %llu\nsyscr: %llu\nsyscw: %llu\nread_bytes: %llu\nwrite_bytes: %llu\ncancelled_write_bytes: %llu\n",
	              &o->rchar, &o->wchar, &o->syscr, &o->syscw, &o->rb, &o->wb, &o->cancelled) == 7 ? 0 : -EINVAL;
}

static void *thr(void *a)
{
	char p[64], b[1000];
	struct io x = { 0 }, y = { 0 };
	(void)a;
	snprintf(p, sizeof p, "/proc/self/task/%ld/io", syscall(SYS_gettid));
	int z = open("/dev/zero", O_RDONLY);
	CHECK(get(p, &x) == 0 && x.rchar < 1000, "a new thread's own: rchar %llu", x.rchar);
	if (read(z, b, sizeof b) != sizeof b) bad = 1;
	CHECK(get(p, &y) == 0 && y.rchar - x.rchar >= 1000, "after its read: %llu", y.rchar - x.rchar);
	close(z);
	return NULL;
}

int main(int argc, char **argv)
{
	struct io a = { 0 }, b = { 0 };
	struct stat st;
	char buf[4096] = { 0 };
	int r = get("/proc/self/io", &a);
	if (r) { printf("FAIL /proc/self/io: %s\n", strerror(-r)); return 1; }
	CHECK(stat("/proc/self/io", &st) == 0 && (st.st_mode & 0777) == 0400, "mode %o", st.st_mode & 0777);

	int z = open("/dev/zero", O_RDONLY), n = open("/dev/null", O_WRONLY);
	struct iovec v[3] = { { buf, 10 }, { buf + 10, 20 }, { buf + 30, 30 } };
	get("/proc/self/io", &a);
	get("/proc/self/io", &b);
	unsigned long long own = b.rchar - a.rchar;   /* what reading the file itself costs */
	a = b;
	if (read(z, buf, 100) != 100 || readv(z, v, 3) != 60 || pread(z, buf, 40, 0) != 40) CHECK(0, "reads");
	if (write(n, buf, 70) != 70 || writev(n, v, 3) != 60 || pwrite(n, buf, 5, 0) != 5) CHECK(0, "writes");
	get("/proc/self/io", &b);
	CHECK(b.rchar - a.rchar >= 200 + own - 8 && b.rchar - a.rchar <= 200 + own + 8, "rchar +%llu (own %llu)", b.rchar - a.rchar, own);
	CHECK(b.wchar - a.wchar == 135, "wchar +%llu", b.wchar - a.wchar);
	CHECK(b.syscr - a.syscr == 4, "syscr +%llu", b.syscr - a.syscr);   /* and the one of the file */
	CHECK(b.syscw - a.syscw == 3, "syscw +%llu", b.syscw - a.syscw);

	/* an ended thread's and a waited-for child's stay with the process */
	pthread_t t;
	a = b;
	pthread_create(&t, NULL, thr, NULL);
	pthread_join(t, NULL);
	get("/proc/self/io", &b);
	CHECK(b.rchar - a.rchar >= 1000, "after the thread: +%llu", b.rchar - a.rchar);
	pid_t c = fork();
	if (!c) { if (write(n, buf, 3000) != 3000) _exit(1); _exit(0); }
	a = b;
	waitpid(c, NULL, 0);
	get("/proc/self/io", &b);
	CHECK(b.wchar - a.wchar == 3000, "after the child: +%llu", b.wchar - a.wchar);

	if (geteuid() == 0) {   /* another user's: not even open */
		c = fork();
		if (!c) {
			if (setgid(1000) || setuid(1000)) _exit(2);
			_exit(get("/proc/1/io", &a) == -EACCES ? 0 : 1);
		}
		int s = 0;
		waitpid(c, &s, 0);
		CHECK(s == 0, "another user's /proc/1/io: status %x", s);
	}

	if (argc > 1 && stat(argv[1], &st) == 0 && major(st.st_dev)) {   /* not a memory filesystem */
		char f[128];
		struct rusage u0, u1;
		snprintf(f, sizeof f, "%s/procio.tmp", argv[1]);
		int fd = open(f, O_CREAT | O_TRUNC | O_RDWR, 0600);
		CHECK(fd >= 0, "open %s: %s", f, strerror(errno));
		get("/proc/self/io", &a);
		getrusage(RUSAGE_SELF, &u0);
		for (int i = 0; i < 64; i++) if (write(fd, buf, sizeof buf) != sizeof buf) CHECK(0, "write: %s", strerror(errno));
		get("/proc/self/io", &b);
		getrusage(RUSAGE_SELF, &u1);
		CHECK(b.wb - a.wb >= 64 * 4096 && b.wb - a.wb < 128 * 4096, "write_bytes +%llu", b.wb - a.wb);
		CHECK(u1.ru_oublock - u0.ru_oublock >= 512, "ru_oublock +%ld", u1.ru_oublock - u0.ru_oublock);
		fsync(fd);
		posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
		get("/proc/self/io", &a);
		for (int i = 0; i < 64; i++) if (pread(fd, buf, sizeof buf, i * 4096) != sizeof buf) CHECK(0, "read back");
		get("/proc/self/io", &b);
		CHECK(b.rb - a.rb >= 60 * 4096 && b.rb - a.rb < 256 * 4096, "read_bytes +%llu from the disk", b.rb - a.rb);
		a = b;
		for (int i = 0; i < 64; i++) if (pread(fd, buf, sizeof buf, i * 4096) != sizeof buf) CHECK(0, "read again");
		get("/proc/self/io", &b);
		CHECK(b.rb == a.rb, "read_bytes +%llu from the cache", b.rb - a.rb);
		a = b;
		if (pwrite(fd, buf, sizeof buf, 0) != sizeof buf || ftruncate(fd, 0)) CHECK(0, "truncate");
		get("/proc/self/io", &b);
		CHECK(b.cancelled - a.cancelled >= 4096, "cancelled_write_bytes +%llu", b.cancelled - a.cancelled);
		close(fd);
		unlink(f);
	}
	puts(bad ? "FAIL" : "OK");
	return bad;
}
