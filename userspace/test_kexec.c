// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* kexec_load(2) as Linux defines it: root only; segments page
 * aligned, not overlapping, bufsz <= memsz, no unknown flag (test_kexecfile
 * has the rest); a good image loads and nr 0
 * unloads it. reboot(LINUX_REBOOT_CMD_KEXEC) with nothing loaded is EINVAL;
 * with an image where the arch cannot start kernels it is ENOSYS, and the
 * machine keeps running (nothing shut first). /sys/kernel/kexec_loaded says
 * whether there is one. Ranix had no kexec_load: ENOSYS
 * for all. Root. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_kexec_load
#define SYS_kexec_load 246
#endif
#define CMD_KEXEC 0x45584543

struct seg { const void *buf; size_t bufsz; const void *mem; size_t memsz; };

static long kload(unsigned long entry, unsigned long nr, struct seg *s, unsigned long flags)
{
	return syscall(SYS_kexec_load, entry, nr, s, flags) < 0 ? -errno : 0;
}

static long loaded(void)
{
	char c = 0;
	int fd = open("/sys/kernel/kexec_loaded", O_RDONLY);
	if (fd < 0) return -errno;
	long r = read(fd, &c, 1) == 1 ? c : -EIO;
	close(fd);
	return r;
}

static long kreboot(void)
{
	return syscall(SYS_reboot, 0xfee1dead, 0x28121969, CMD_KEXEC, NULL) < 0 ? -errno : 0;
}

#define CHECK(what, got, want) do { long g_ = (got); if (g_ != (want)) { \
	printf("FAIL %s: %ld, want %ld\n", what, g_, (long)(want)); bad = 1; } } while (0)

int main(void)
{
	int bad = 0;
	static char data[8192];
	memset(data, 0x5a, sizeof data);
	struct seg good[2] = {
		{ data, 100, (void *)0x100000, 4096 },
		{ data, 8192, (void *)0x200000, 8192 },
	};
	CHECK("reboot(KEXEC) with nothing loaded", kreboot(), -EINVAL);
	CHECK("an unknown flag", kload(0x100000, 1, good, 0x10), -EINVAL);
	CHECK("too many segments", kload(0x100000, 17, good, 0), -EINVAL);
	struct seg odd = { data, 10, (void *)0x100800, 4096 };
	CHECK("unaligned destination", kload(0x100000, 1, &odd, 0), -EADDRNOTAVAIL);
	struct seg big = { data, 8192, (void *)0x100000, 4096 };
	CHECK("bufsz over memsz", kload(0x100000, 1, &big, 0), -EINVAL);
	struct seg over[2] = { { data, 10, (void *)0x100000, 8192 }, { data, 10, (void *)0x101000, 4096 } };
	CHECK("overlapping segments", kload(0x100000, 2, over, 0), -EINVAL);
	struct seg bad_buf = { (void *)8, 100, (void *)0x100000, 4096 };
	CHECK("unreadable buffer", kload(0x100000, 1, &bad_buf, 0), -EFAULT);
	CHECK("kexec_loaded with nothing loaded", loaded(), '0');
	CHECK("a good image loads", kload(0x100000, 2, good, 0), 0);
	CHECK("kexec_loaded with an image", loaded(), '1');
#if defined(__x86_64__)
	struct seg hole = { data, 10, (void *)0xfee00000, 4096 };
	struct utsname un;                         /* Linux takes it, and writes there at the switch */
	if (!uname(&un) && strcmp(un.sysname, "Linux"))
		CHECK("a destination that is not RAM", kload(0xfee00000, 1, &hole, 0), -EADDRNOTAVAIL);
#endif
#if defined(__aarch64__)   /* no jump there yet: refused, machine up */
	CHECK("reboot(KEXEC) where the arch cannot", kreboot(), -ENOSYS);
#endif
	CHECK("unload", kload(0, 0, NULL, 0), 0);
	CHECK("reboot(KEXEC) after unload", kreboot(), -EINVAL);

	pid_t c = fork();                          /* without CAP_SYS_BOOT */
	if (c == 0) {
		if (setgid(65534) || setuid(65534)) _exit(2);
		_exit(kload(0x100000, 2, good, 0) == -EPERM ? 0 : 1);
	}
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { puts("FAIL an unprivileged load was not EPERM"); bad = 1; }
	if (bad) return 1;
	puts("OK");
	return 0;
}
