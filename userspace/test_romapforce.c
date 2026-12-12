/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A forced write (/proc/<pid>/mem, process_vm_writev, PTRACE_POKEDATA) into a
 * mapping without write permission copies the page only in a private mapping.
 * A read-only MAP_SHARED mapping of a file opened O_RDONLY is refused, for root
 * and for nobody alike, and the file keeps its bytes, as Linux (FOLL_FORCE
 * works only on a COW mapping). So is a read-only shared anonymous mapping.
 * Controls: the same write into a read-only MAP_PRIVATE mapping succeeds (the
 * debugger's breakpoint) and leaves the file alone; into a writable MAP_SHARED
 * mapping it succeeds and reaches the file. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>

#define F  "/tmp/romapforce_f"
#define FW "/tmp/romapforce_w"

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } while (0)

static void mkfile(const char *p, const char *s)
{
	int fd = open(p, O_CREAT | O_TRUNC | O_WRONLY, 0644);
	if (fd < 0 || write(fd, s, strlen(s)) != (ssize_t)strlen(s)) FAIL("mkfile %s", p);
	if (fd >= 0) close(fd);
	chmod(p, 0644);
}

static int file_is(const char *p, const char *s)
{
	char b[32] = { 0 };
	int fd = open(p, O_RDONLY);
	if (fd < 0) return 0;
	ssize_t n = read(fd, b, sizeof b - 1);
	close(fd);
	return n == (ssize_t)strlen(s) && !memcmp(b, s, n);
}

static void self_writes(const char *who)
{
	int fd = open(F, O_RDONLY);
	if (fd < 0) { FAIL("%s open", who); return; }
	char *m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
	char *pv = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
	char *an = mmap(NULL, 4096, PROT_READ, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED || pv == MAP_FAILED || an == MAP_FAILED) { FAIL("%s mmap", who); return; }
	(void)*(volatile char *)m; (void)*(volatile char *)pv; (void)*(volatile char *)an;
	int mem = open("/proc/self/mem", O_RDWR);
	if (mem < 0) { FAIL("%s open /proc/self/mem errno=%d", who, errno); return; }

	if (pwrite(mem, "CHANGED!", 8, (off_t)(uintptr_t)m) == 8) FAIL("%s procmem write to ro shared accepted", who);
	if (!file_is(F, "ORIGINAL")) FAIL("%s file changed by procmem", who);
	if (memcmp(m, "ORIGINAL", 8)) FAIL("%s ro shared mapping changed by procmem", who);

	struct iovec l = { "CHANGED!", 8 }, r = { m, 8 };
	if (process_vm_writev(getpid(), &l, 1, &r, 1, 0) == 8) FAIL("%s process_vm_writev to ro shared accepted", who);
	if (!file_is(F, "ORIGINAL")) FAIL("%s file changed by process_vm_writev", who);

	if (pwrite(mem, "CHANGED!", 8, (off_t)(uintptr_t)an) == 8) FAIL("%s procmem write to ro shared anon accepted", who);
	if (an[0] != 0) FAIL("%s ro shared anon changed", who);

	if (pwrite(mem, "PATCHED!", 8, (off_t)(uintptr_t)pv) != 8) FAIL("%s procmem write to ro private refused errno=%d", who, errno);
	else if (memcmp(pv, "PATCHED!", 8)) FAIL("%s ro private write not visible", who);
	if (!file_is(F, "ORIGINAL")) FAIL("%s file changed through private mapping", who);
	if (memcmp(m, "ORIGINAL", 8)) FAIL("%s shared view changed through private mapping", who);

	close(mem);
	munmap(m, 4096); munmap(pv, 4096); munmap(an, 4096);
	close(fd);
}

int main(void)
{
	mkfile(F, "ORIGINAL");
	mkfile(FW, "WRITABLE");
	self_writes("root");

	pid_t pid = fork();
	if (pid == 0) {
		if (setresgid(65534, 65534, 65534) || setresuid(65534, 65534, 65534)) { printf("FAIL setuid nobody\n"); _exit(1); }
		prctl(PR_SET_DUMPABLE, 1);   /* else /proc/self is root's, as Linux */
		self_writes("nobody");
		_exit(fails ? 1 : 0);
	}
	int st;
	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st)) fails++;

	/* control: a writable shared mapping takes the forced write, into the file */
	{
		int fd = open(FW, O_RDWR);
		char *w = fd >= 0 ? mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
		int mem = open("/proc/self/mem", O_RDWR);
		if (w == MAP_FAILED || mem < 0) FAIL("rw shared setup");
		else {
			(void)*(volatile char *)w;
			if (pwrite(mem, "REPLACED", 8, (off_t)(uintptr_t)w) != 8) FAIL("procmem write to rw shared refused errno=%d", errno);
			msync(w, 4096, MS_SYNC);
			if (!file_is(FW, "REPLACED")) FAIL("rw shared forced write did not reach the file");
			munmap(w, 4096);
		}
		if (mem >= 0) close(mem);
		if (fd >= 0) close(fd);
	}

	/* ptrace: a stopped child holds the mapping; the tracer pokes it */
	int fd = open(F, O_RDONLY);
	char *m = fd >= 0 ? mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0) : MAP_FAILED;
	if (m == MAP_FAILED) FAIL("ptrace mmap");
	else {
		(void)*(volatile char *)m;
		pid = fork();
		if (pid == 0) {
			ptrace(PTRACE_TRACEME, 0, 0, 0);
			raise(SIGSTOP);
			_exit(0);
		}
		if (waitpid(pid, &st, 0) != pid || !WIFSTOPPED(st)) FAIL("ptrace stop");
		long word;
		memcpy(&word, "CHANGED!", sizeof word);
		errno = 0;
		if (ptrace(PTRACE_POKEDATA, pid, m, (void *)word) == 0) FAIL("pokedata to ro shared accepted");
		ptrace(PTRACE_CONT, pid, 0, 0);
		waitpid(pid, &st, 0);
		if (!file_is(F, "ORIGINAL")) FAIL("file changed by pokedata");
	}
	unlink(F);
	unlink(FW);
	printf(fails ? "FAIL\n" : "OK\n");
	return 0;
}
