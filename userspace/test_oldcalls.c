// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* ustat, sysfs and vhangup: three old calls that were ENOSYS. ustat reports the
 * free counts of the filesystem a st_dev names; sysfs numbers the filesystem
 * types /proc/filesystems lists; vhangup needs CAP_SYS_TTY_CONFIG. Called by
 * number where the ABI has one (x86_64, mips o32), else skipped.
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__x86_64__)
#define N_USTAT   136
#define N_SYSFS   139
#define N_VHANGUP 153
#elif defined(__mips__)
#define N_USTAT   4062
#define N_SYSFS   4135
#define N_VHANGUP 4111
#endif

#ifndef PR_RANIX_GET_UNAME_LINUX
#define PR_RANIX_GET_UNAME_LINUX 0x52580011
#endif

struct k_ustat {
	int           f_tfree;
	unsigned long f_tinode;
	char          f_fname[6];
	char          f_fpack[6];
};

static int fails;
#define FAIL(...) do { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } while (0)

/* On Ranix an ENOSYS is the failure this test is for; on Linux the call may
 * be compiled out (ustat is gone from new kernels), which is a skip. */
static int on_ranix(void)
{
	return prctl(PR_RANIX_GET_UNAME_LINUX, 0, 0, 0, 0) >= 0;
}

#ifdef N_USTAT
static void t_ustat(void)
{
	struct stat st;
	if (stat("/", &st) != 0) { FAIL("stat /"); return; }
	struct k_ustat u;
	memset(&u, 0x55, sizeof(u));
	long r = syscall(N_USTAT, (long)st.st_dev, &u);
	if (r < 0 && errno == ENOSYS && !on_ranix()) { printf("note: ustat not in this kernel, skipped\n"); return; }
	if (r != 0) { FAIL("ustat(/) = %ld errno %d", r, errno); return; }
	if (u.f_tfree < 0) FAIL("ustat f_tfree %d", u.f_tfree);
	if (u.f_tinode == (unsigned long)0x5555555555555555ULL || (long)u.f_tinode < 0) FAIL("ustat f_tinode %lu", u.f_tinode);
	for (int i = 0; i < 6; i++)
		if (u.f_fname[i] || u.f_fpack[i]) { FAIL("ustat name/pack not zeroed"); break; }

	errno = 0;
	r = syscall(N_USTAT, 0xfff00L, &u);   /* major 0xfff, minor 0: no such mount */
	if (r != -1 || errno != EINVAL) FAIL("ustat(bad dev) = %ld errno %d, want EINVAL", r, errno);
	errno = 0;
	r = syscall(N_USTAT, (long)st.st_dev, (void *)1);
	if (r != -1 || errno != EFAULT) FAIL("ustat(bad buf) = %ld errno %d, want EFAULT", r, errno);
}
#else
static void t_ustat(void) { printf("note: no ustat number on this arch, skipped\n"); }
#endif

#ifdef N_SYSFS
static void t_sysfs(void)
{
	long n = syscall(N_SYSFS, 3L);
	if (n < 0 && errno == ENOSYS && !on_ranix()) { printf("note: sysfs not in this kernel, skipped\n"); return; }
	if (n <= 0) { FAIL("sysfs(3) = %ld errno %d", n, errno); return; }
	char buf[256];
	for (long i = 0; i < n; i++) {
		memset(buf, 0, sizeof(buf));
		if (syscall(N_SYSFS, 2L, i, buf) != 0) { FAIL("sysfs(2, %ld) errno %d", i, errno); continue; }
		if (!buf[0]) { FAIL("sysfs(2, %ld) empty name", i); continue; }
		long back = syscall(N_SYSFS, 1L, buf);
		if (back != i) FAIL("sysfs(1, \"%s\") = %ld, want %ld", buf, back, i);
	}
	errno = 0;
	if (syscall(N_SYSFS, 1L, "nosuchfs") != -1 || errno != EINVAL) FAIL("sysfs(1, nosuchfs) not EINVAL (errno %d)", errno);
	errno = 0;
	if (syscall(N_SYSFS, 2L, n, buf) != -1 || errno != EINVAL) FAIL("sysfs(2, count) not EINVAL (errno %d)", errno);
	errno = 0;
	if (syscall(N_SYSFS, 99L) != -1 || errno != EINVAL) FAIL("sysfs(99) not EINVAL (errno %d)", errno);
}
#else
static void t_sysfs(void) { printf("note: no sysfs number on this arch, skipped\n"); }
#endif

#ifdef N_VHANGUP
static void t_vhangup(void)
{
	if (geteuid() != 0) { printf("note: not root, vhangup EPERM case skipped\n"); return; }
	pid_t c = fork();
	if (c < 0) { FAIL("fork"); return; }
	if (c == 0) {
		if (setuid(65534) != 0) _exit(10);
		errno = 0;
		long r = syscall(N_VHANGUP);
		if (r == -1 && errno == ENOSYS) _exit(11);
		_exit(r == -1 && errno == EPERM ? 0 : 12);
	}
	int status = 0;
	waitpid(c, &status, 0);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) FAIL("vhangup as non-root: child status 0x%x", status);
}
#else
static void t_vhangup(void) { printf("note: no vhangup number on this arch, skipped\n"); }
#endif

int main(void)
{
	t_ustat();
	t_sysfs();
	t_vhangup();
	puts(fails ? "FAIL" : "OK");
	return fails ? 1 : 0;
}
