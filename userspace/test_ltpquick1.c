// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Small Linux behaviours the LTP survey of 12-04 found missing:
 * brk keeps the exact break asked for (brk01: Ranix rounded it up a page);
 * syslog's read actions with no buffer are EINVAL (syslog12); utimensat with
 * no name and AT_FDCWD is EFAULT (utimes01: EBADF); /proc/sys/kernel/osrelease
 * and version are what uname says (newuname01: missing); on x86_64 arch_prctl
 * gives the FS base back and answers ARCH_GET_CPUID 1 and ARCH_SET_CPUID
 * ENODEV with no CPUID faulting (arch_prctl01: EINVAL). Root. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static int file_is(const char *f, const char *want)
{
	char b[256] = {0};
	int fd = open(f, O_RDONLY);
	if (fd < 0) return -1;
	ssize_t n = read(fd, b, sizeof b - 1);
	close(fd);
	if (n > 0 && b[n - 1] == '\n') b[n - 1] = 0;
	return strcmp(b, want) == 0;
}

int main(void)
{
	uintptr_t cur = (uintptr_t)syscall(SYS_brk, 0);
	uintptr_t want = cur + 4095;
	uintptr_t got = (uintptr_t)syscall(SYS_brk, want);
	if (got != want) FAIL("brk(%#lx) gave %#lx: the exact break, as Linux", (unsigned long)want, (unsigned long)got);
	((volatile char *)want)[-1] = 1;
	syscall(SYS_brk, cur);

	errno = 0;
	if (syscall(SYS_syslog, 3 /* READ_ALL */, NULL, 16) != -1 || errno != EINVAL) FAIL("syslog READ_ALL with no buffer: %s, Linux EINVAL", errno ? strerror(errno) : "taken");

	errno = 0;
	if (syscall(SYS_utimensat, AT_FDCWD, NULL, NULL, 0) != -1 || errno != EFAULT) FAIL("utimensat(AT_FDCWD, NULL): %s, Linux EFAULT", errno ? strerror(errno) : "taken");

	struct utsname u;
	if (uname(&u)) FAIL("uname");
	if (file_is("/proc/sys/kernel/osrelease", u.release) != 1) FAIL("/proc/sys/kernel/osrelease is not uname's release %s", u.release);
	if (file_is("/proc/sys/kernel/version", u.version) != 1) FAIL("/proc/sys/kernel/version is not uname's version");

#if defined(__x86_64__)
	uint64_t fs = 0;
	if (syscall(SYS_arch_prctl, 0x1003 /* ARCH_GET_FS */, &fs) || !fs) FAIL("ARCH_GET_FS: %s", strerror(errno));
	if (syscall(SYS_arch_prctl, 0x1011 /* ARCH_GET_CPUID */, 0) != 1) FAIL("ARCH_GET_CPUID is not 1");
	errno = 0;
	if (syscall(SYS_arch_prctl, 0x1012 /* ARCH_SET_CPUID */, 0) != -1 || (errno != ENODEV && errno != 0)) FAIL("ARCH_SET_CPUID: %s, ENODEV with no CPUID faulting", strerror(errno));
#endif
	puts("OK");
	return 0;
}
