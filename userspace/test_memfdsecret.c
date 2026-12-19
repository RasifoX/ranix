// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* memfd_secret(2) as Linux's secretmem: only O_CLOEXEC is a flag (EINVAL
 * else); the fd is a regular 0600 file that ftruncate sizes but read and
 * write refuse (EINVAL) and fallocate does not take (EOPNOTSUPP); it maps
 * MAP_SHARED only (a private mapping is EINVAL), two mappings see the same
 * pages, and nothing but those mappings reaches them: /proc/self/mem and
 * process_vm_readv fail, from the owner and from a child. A mapping is locked,
 * so past RLIMIT_MEMLOCK without CAP_IPC_LOCK it is EAGAIN. It was ENOSYS
 * (Linux 5.14+ has it when secretmem is enabled). Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_memfd_secret   /* older libc headers; Linux gives mips none */
#define SYS_memfd_secret 447
#endif

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static int secret(unsigned flags)
{
	long r = syscall(SYS_memfd_secret, flags);
	return r < 0 ? -errno : (int)r;
}

/* can process pid read one byte at addr through process_vm_readv? */
static int vm_readable(pid_t pid, void *addr)
{
	char b;
	struct iovec l = { &b, 1 }, r = { addr, 1 };
	return process_vm_readv(pid, &l, 1, &r, 1, 0) == 1;
}

int main(void)
{
	long pg = sysconf(_SC_PAGESIZE);
	int fd = secret(0);
	if (fd == -ENOSYS) { printf("FAIL memfd_secret is ENOSYS\n"); return 1; }
	CHECK(fd >= 0, "memfd_secret(0): %d", fd);
	CHECK(secret(1) == -EINVAL, "flags 1 are not EINVAL");
	int cfd = secret(O_CLOEXEC);
	CHECK(cfd >= 0 && (fcntl(cfd, F_GETFD) & FD_CLOEXEC), "O_CLOEXEC: fd %d", cfd);
	if (cfd >= 0) close(cfd);
	if (fd < 0) return 1;

	struct stat st;
	CHECK(fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0600 && st.st_size == 0,
	      "fstat: mode %o size %lld", st.st_mode, (long long)st.st_size);
	CHECK(ftruncate(fd, 2 * pg) == 0, "ftruncate: %s", strerror(errno));
	char b[8] = "x";
	CHECK(read(fd, b, 1) == -1 && errno == EINVAL, "read is not EINVAL: %s", strerror(errno));
	CHECK(write(fd, b, 1) == -1 && errno == EINVAL, "write is not EINVAL: %s", strerror(errno));
	CHECK(fallocate(fd, 0, 0, pg) == -1 && errno == EOPNOTSUPP, "fallocate is not EOPNOTSUPP: %s", strerror(errno));

	CHECK(mmap(0, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0) == MAP_FAILED && errno == EINVAL,
	      "a private mapping is not EINVAL");
	char *m = mmap(0, 2 * pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	char *m2 = mmap(0, 2 * pg, PROT_READ, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED || m2 == MAP_FAILED) { printf("FAIL shared mapping: %s\n", strerror(errno)); return 1; }
	strcpy(m, "secret");
	m[pg] = 7;
	CHECK(!strcmp(m2, "secret") && m2[pg] == 7, "the second mapping does not see the pages");

	int mem = open("/proc/self/mem", O_RDONLY);
	char got[8] = { 0 };
	CHECK(mem >= 0 && pread(mem, got, 6, (off_t)(uintptr_t)m) != 6, "/proc/self/mem read the secret page");
	if (mem >= 0) close(mem);
	CHECK(!vm_readable(getpid(), m), "process_vm_readv of its own secret page worked");
	int plain = 5;
	CHECK(vm_readable(getpid(), &plain), "process_vm_readv of an ordinary page failed");

	pid_t c = fork();
	if (c == 0) _exit(vm_readable(getppid(), m) ? 1 : 0);
	int ws = 0;
	waitpid(c, &ws, 0);
	CHECK(WIFEXITED(ws) && WEXITSTATUS(ws) == 0, "a child read the parent's secret page: %x", ws);

	if (getuid() == 0) {
		c = fork();
		if (c == 0) {
			struct rlimit rl = { pg, pg };
			if (setrlimit(RLIMIT_MEMLOCK, &rl) || setgid(65534) || setuid(65534)) _exit(2);
			int f = secret(0);
			if (f < 0 || ftruncate(f, 4 * pg)) _exit(3);
			void *x = mmap(0, 4 * pg, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0);
			_exit(x == MAP_FAILED && errno == EAGAIN ? 0 : 4);
		}
		waitpid(c, &ws, 0);
		CHECK(WIFEXITED(ws) && WEXITSTATUS(ws) == 0, "4 pages past a 1-page RLIMIT_MEMLOCK: exit %x, want EAGAIN", ws);
	}
	munmap(m2, 2 * pg);
	munmap(m, 2 * pg);
	close(fd);
	if (!fails) printf("OK\n");
	return fails != 0;
}
