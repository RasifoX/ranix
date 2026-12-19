// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* init_module, finit_module, delete_module, as Linux answers them for a
 * module it cannot load: without CAP_SYS_MODULE all three are EPERM;
 * finit_module with unknown flags is EINVAL, a bad fd or one not open for
 * reading EBADF, a directory EINVAL, and a file that is no module for this
 * kernel (here an executable) ENOEXEC; init_module of an image shorter than
 * an ELF header or of an executable is ENOEXEC, of an unreadable one EFAULT;
 * delete_module of a name no loaded module has is ENOENT, of an unreadable
 * name EFAULT. Ranix has no loadable modules and answered ENOSYS. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_finit_module
#define SYS_finit_module 313
#endif
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)
#define EXPECT(call, err, what) do { errno = 0; long r_ = (call); \
	if (r_ != -1 || errno != (err)) FAIL("%s: %ld %s", what, r_, strerror(errno)); } while (0)

int main(void)
{
	int fd = open("/proc/self/exe", O_RDONLY);
	if (fd < 0) FAIL("open exe: %s", strerror(errno));
	EXPECT(syscall(SYS_finit_module, fd, "", 8), EINVAL, "finit flags 8");
	EXPECT(syscall(SYS_finit_module, 999, "", 0), EBADF, "finit bad fd");
	EXPECT(syscall(SYS_finit_module, fd, "", 0), ENOEXEC, "finit of an executable");
	int dir = open("/", O_RDONLY | O_DIRECTORY);
	EXPECT(syscall(SYS_finit_module, dir, "", 0), EINVAL, "finit of a directory");
	int wo = open("/dev/null", O_WRONLY);
	if (wo < 0) FAIL("open /dev/null: %s", strerror(errno));
	EXPECT(syscall(SYS_finit_module, wo, "", 0), EBADF, "finit of a write-only fd");

	char img[4096];
	lseek(fd, 0, SEEK_SET);
	if (read(fd, img, sizeof img) != (ssize_t)sizeof img) FAIL("read exe");
	EXPECT(syscall(SYS_init_module, img, 4UL, ""), ENOEXEC, "init of 4 bytes");
	EXPECT(syscall(SYS_init_module, img, sizeof img, ""), ENOEXEC, "init of an executable");
	EXPECT(syscall(SYS_init_module, (void *)8, 4096UL, ""), EFAULT, "init of an unreadable image");
	EXPECT(syscall(SYS_delete_module, "ranix_no_such_module", 0), ENOENT, "delete of no module");
	EXPECT(syscall(SYS_delete_module, (void *)8, 0), EFAULT, "delete of an unreadable name");

	pid_t c = fork();
	if (c == 0) {
		if (setgid(65534) || setuid(65534)) _exit(2);
		int ok = syscall(SYS_finit_module, fd, "", 0) == -1 && errno == EPERM &&
		         syscall(SYS_init_module, img, sizeof img, "") == -1 && errno == EPERM &&
		         syscall(SYS_delete_module, "ranix_no_such_module", 0) == -1 && errno == EPERM;
		_exit(ok ? 0 : 1);
	}
	int st;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) FAIL("without CAP_SYS_MODULE: status %x", st);
	printf("OK\n");
	return 0;
}
