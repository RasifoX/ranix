// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* kexec_file_load(2) and kexec_load's flags, as Linux answers where no crash
 * kernel memory is set aside. kexec_file_load: CAP_SYS_BOOT or EPERM; a flag
 * past UNLOAD, ON_CRASH, NO_INITRAMFS and DEBUG is EINVAL; UNLOAD is 0; the
 * kernel fd must be open for reading (EBADF) and name a regular file (EINVAL)
 * nothing has open for writing (ETXTBSY) with something in it (EINVAL); a file no image loader of the kernel knows is
 * ENOEXEC. kexec_load: the arch field may be 0 or the running arch's ELF
 * machine (anything else EINVAL); ON_CRASH with segments is EADDRNOTAVAIL
 * (the entry is outside the empty crash region), with none it unloads (0).
 * kexec_file_load was ENOSYS and kexec_load refused every flag. Root; on a
 * machine with a kernel loaded for kexec or kdump the unload checks are left
 * out. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_kexec_file_load
#define SYS_kexec_file_load 320
#endif
#if defined(__x86_64__)
#define ARCH_SELF (62UL << 16)
#elif defined(__aarch64__)
#define ARCH_SELF (183UL << 16)
#else
#define ARCH_SELF 0UL
#endif
#define ON_CRASH      1UL
#define FILE_UNLOAD   1UL
#define FILE_CRASH    2UL
#define FILE_NOINITRD 4UL

static int bad;
#define CHECK(what, got, want) do { long g_ = (got); if (g_ != (want)) { \
	printf("FAIL %s: %ld, want %ld\n", what, g_, (long)(want)); bad = 1; } } while (0)

static long kfile(int fd, unsigned long flags)
{
	return syscall(SYS_kexec_file_load, fd, -1, 0UL, NULL, flags) < 0 ? -errno : 0;
}

struct seg { const void *buf; size_t bufsz; const void *mem; size_t memsz; };

static long kload(unsigned long nr, unsigned long flags)
{
	static char data[4096];
	struct seg s = { data, sizeof data, (void *)0x100000, 4096 };
	return syscall(SYS_kexec_load, 0x100000UL, nr, &s, flags) < 0 ? -errno : 0;
}

/* /sys/kernel/<name> says 1: a kernel is loaded that an unload would drop */
static int loaded(const char *name)
{
	char p[64], c = 0;
	snprintf(p, sizeof p, "/sys/kernel/%s", name);
	int fd = open(p, O_RDONLY);
	if (fd < 0) return 0;
	if (read(fd, &c, 1) != 1) c = 0;
	close(fd);
	return c == '1';
}

int main(int argc, char **argv)
{
	char path[256];
	snprintf(path, sizeof path, "%s/kexecfile.%d", argc > 1 ? argv[1] : "/tmp", (int)getpid());
	int w = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
	if (w < 0) { printf("FAIL create %s: %s\n", path, strerror(errno)); return 1; }
	int e = open(path, O_RDONLY);
	CHECK("a file open for writing", kfile(e, FILE_NOINITRD), -ETXTBSY);
	close(w);
	CHECK("an empty file", kfile(e, FILE_NOINITRD), -EINVAL);
	w = open(path, O_WRONLY);
	CHECK("write", write(w, "not a kernel image\n", 19), 19);
	CHECK("a write-only fd", kfile(w, FILE_NOINITRD), -EBADF);
	close(w);
	int r = open(path, O_RDONLY), d = open("/", O_RDONLY | O_DIRECTORY);
	CHECK("an unknown flag", kfile(r, 0x10), -EINVAL);
	CHECK("a closed fd", kfile(-1, FILE_NOINITRD), -EBADF);
	CHECK("a directory", kfile(d, FILE_NOINITRD), -EINVAL);
	CHECK("a file that is no kernel", kfile(r, FILE_NOINITRD), -ENOEXEC);
	CHECK("ON_CRASH: a file that is no kernel", kfile(r, FILE_CRASH | FILE_NOINITRD), -ENOEXEC);

	CHECK("kexec_load: an unknown flag", kload(1, 0x10), -EINVAL);
	CHECK("kexec_load: another arch", kload(1, 3UL << 16), -EINVAL);
	CHECK("kexec_load: ON_CRASH with no crash region", kload(1, ON_CRASH | ARCH_SELF), -EADDRNOTAVAIL);
	if (!loaded("kexec_loaded")) {
		CHECK("kexec_load: unload with this arch", kload(0, ARCH_SELF), 0);
		CHECK("UNLOAD", kfile(-1, FILE_UNLOAD), 0);
	}
	if (!loaded("kexec_crash_loaded")) {
		CHECK("kexec_load: ON_CRASH unload", kload(0, ON_CRASH), 0);
		CHECK("UNLOAD of the crash kernel", kfile(-1, FILE_UNLOAD | FILE_CRASH), 0);
	}

	pid_t c = fork();                          /* without CAP_SYS_BOOT */
	if (c == 0) {
		if (setgid(65534) || setuid(65534)) _exit(2);
		_exit(kfile(r, FILE_NOINITRD) == -EPERM && kfile(-1, FILE_UNLOAD) == -EPERM ? 0 : 1);
	}
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("FAIL unprivileged kexec_file_load is not EPERM: %x\n", st); bad = 1; }
	close(e); close(r); close(d);
	unlink(path);
	if (!bad) printf("OK\n");
	return bad;
}
