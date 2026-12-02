// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* hugetlbfs mounts for real, and a file in it mapped past its end grows to the
 * mapping, as Linux's hugetlbfs_file_mmap: mount(2) said 0 for hugetlbfs and
 * mounted nothing, so a hugetlbfs program (LTP hugemmap01, 04) wrote to a
 * file on whatever was underneath (tmpfs: SIGBUS past its end). Mapped at a
 * 2 MB-aligned address, shared and private (LTP hugemmap07 maps next to the
 * break): its pages were mapped uncached while the kernel held them
 * write-back, and Casper rebooted at the first such mapping. A store through
 * the shared mapping is the file's (read sees it), one through the private
 * mapping is not. A file unlinked while open (LTP makes every file so) lives
 * on until its last close: unlink freed it at once, and the next mmap read
 * freed memory (Casper reset at once, a guest panicked). A directory with
 * entries is not removed (ENOTEMPTY). Mappings go in whole huge pages, as
 * Linux's (LTP hugemmap18, 19): the address chosen is aligned, a misaligned
 * hint is ignored, a misaligned MAP_FIXED address or offset is EINVAL and the
 * old mapping stays, a 4 KB length maps a whole huge page. A PROT_NONE
 * shared mapping cannot be read (it could: hugemmap23), and made readable
 * again it shows the file's data. On Ranix as root only: the mount and the pool change would
 * be the live system's on Linux. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/utsname.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); goto out; } while (0)

static sigjmp_buf jb;
static void on_segv(int s) { (void)s; siglongjmp(jb, 1); }
static int readable(volatile char *p)
{
	if (sigsetjmp(jb, 1)) return 0;
	(void)*p;
	return 1;
}

static long nr_get(void) { FILE *f = fopen("/proc/sys/vm/nr_hugepages", "r"); long v = -1; if (f) { if (fscanf(f, "%ld", &v) != 1) v = -1; fclose(f); } return v; }
static void nr_set(long v) { FILE *f = fopen("/proc/sys/vm/nr_hugepages", "w"); if (f) { fprintf(f, "%ld\n", v); fclose(f); } }

int main(void)
{
	struct utsname u;
	if (geteuid() != 0 || uname(&u) || !strstr(u.release, "ranix")) { puts("OK"); return 0; }
	int rc = 1, mounted = 0;
	long nr0 = nr_get();
	char dir[] = "/tmp/hugemnt.XXXXXX", path[64];
	if (!mkdtemp(dir)) { puts("FAIL mkdtemp"); return 1; }
	if (mount("none", dir, "hugetlbfs", 0, NULL)) FAIL("mount: errno %d", errno);
	mounted = 1;
	struct statfs sf;
	if (statfs(dir, &sf) || (unsigned long)sf.f_type != 0x958458f6UL) FAIL("not hugetlbfs there: type %lx", (unsigned long)sf.f_type);
	nr_set(nr0 + 2);
	snprintf(path, sizeof path, "%s/f", dir);
	int fd = open(path, O_RDWR | O_CREAT, 0600);
	if (fd < 0) FAIL("open: errno %d", errno);
	char *a = mmap(NULL, 2 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (a == MAP_FAILED) FAIL("mmap: errno %d", errno);
	a[0] = 1;
	a[(2 << 20) - 1] = 2;
	struct stat st;
	if (fstat(fd, &st) || st.st_size != 2 << 20) FAIL("size %ld after the mapping, want 2 MB", (long)st.st_size);
	munmap(a, 2 << 20);
	/* at a 2 MB boundary past the break, shared then private */
	unsigned long hp = 2UL << 20, at = (((unsigned long)sbrk(0) + hp - 1) & ~(hp - 1)) + hp;
	char *s = mmap((void *)at, hp, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
	if (s == MAP_FAILED || (unsigned long)s != at) FAIL("shared mmap at %lx: errno %d", at, errno);
	s[4096] = 7;
	char c = 0;
	if (pread(fd, &c, 1, 4096) != 1 || c != 7) FAIL("store through the shared mapping not in the file: %d", c);
	munmap(s, hp);
	char *q = mmap((void *)at, hp, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd, 0);
	if (q == MAP_FAILED || (unsigned long)q != at) FAIL("private mmap at %lx: errno %d", at, errno);
	if (q[4096] != 7) FAIL("private mapping reads %d, want the file's 7", q[4096]);
	q[4096] = 9;
	if (pread(fd, &c, 1, 4096) != 1 || c != 7) FAIL("store through the private mapping reached the file: %d", c);
	munmap(q, hp);
	/* whole huge pages */
	unsigned long pg = (unsigned long)getpagesize();
	char *h = mmap(NULL, hp, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	if (h == MAP_FAILED || (unsigned long)h % hp) FAIL("no-hint mapping at %p, not 2 MB aligned", (void *)h);
	munmap(h, hp);
	h = mmap((char *)at + pg, hp, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	if (h == MAP_FAILED || (unsigned long)h % hp) FAIL("misaligned hint gave %p", (void *)h);
	munmap(h, hp);
	h = mmap((void *)at, hp, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
	if (h == MAP_FAILED) FAIL("fixed mapping: errno %d", errno);
	h[0] = 42;
	errno = 0;
	if (mmap((char *)at + pg, hp, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd, 0) != MAP_FAILED || errno != EINVAL)
		FAIL("misaligned MAP_FIXED: errno %d, want EINVAL", errno);
	errno = 0;
	if (mmap((void *)at, hp, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd, pg) != MAP_FAILED || errno != EINVAL)
		FAIL("misaligned offset: errno %d, want EINVAL", errno);
	if (h[0] != 42) FAIL("refused mapping changed the old one: %d", h[0]);
	munmap(h, hp);
	h = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	if (h == MAP_FAILED) FAIL("4 KB length: errno %d", errno);
	h[hp - 1] = 1;   /* the whole huge page is mapped */
	munmap(h, hp);
	signal(SIGSEGV, on_segv);
	h = mmap(NULL, hp, PROT_NONE, MAP_SHARED, fd, 0);
	if (h == MAP_FAILED) FAIL("PROT_NONE mapping: errno %d", errno);
	if (readable(h)) FAIL("a PROT_NONE shared mapping could be read");
	if (mprotect(h, hp, PROT_READ)) FAIL("mprotect back: errno %d", errno);
	if (!readable(h + 4096) || h[4096] != 7) FAIL("made readable it shows %d, want the file's 7", h[4096]);
	munmap(h, hp);
	signal(SIGSEGV, SIG_DFL);
	close(fd);
	unlink(path);
	/* unlinked while open, then used, three times over */
	for (int i = 0; i < 3; i++) {
		int u = open(path, O_RDWR | O_CREAT, 0600);
		if (u < 0) FAIL("open %d: errno %d", i, errno);
		unlink(path);
		char *m = mmap(NULL, hp, PROT_READ | PROT_WRITE, MAP_SHARED, u, 0);
		if (m == MAP_FAILED) FAIL("mmap of an unlinked file: errno %d", errno);
		m[0] = 's';
		munmap(m, hp);
		m = mmap(NULL, hp, PROT_READ | PROT_WRITE, MAP_PRIVATE, u, 0);
		if (m == MAP_FAILED) FAIL("private mmap of an unlinked file: errno %d", errno);
		m[0] = 'p';
		munmap(m, hp);
		if (pread(u, &c, 1, 0) != 1 || c != 's') FAIL("unlinked file reads %d, want s", c);
		close(u);
	}
	char sub[80];
	snprintf(sub, sizeof sub, "%s/d", dir);
	snprintf(path, sizeof path, "%s/d/f", dir);
	if (mkdir(sub, 0700)) FAIL("mkdir: errno %d", errno);
	int g = open(path, O_RDWR | O_CREAT, 0600);
	if (g < 0) FAIL("open in a subdirectory: errno %d", errno);
	close(g);
	if (rmdir(sub) == 0 || errno != ENOTEMPTY) FAIL("rmdir of a directory with a file: errno %d, want ENOTEMPTY", errno);
	unlink(path);
	if (rmdir(sub)) FAIL("rmdir of the emptied directory: errno %d", errno);
	puts("OK");
	rc = 0;
out:
	if (mounted) umount(dir);
	rmdir(dir);
	if (nr0 >= 0) nr_set(nr0);
	return rc;
}
