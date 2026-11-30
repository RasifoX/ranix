// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* getcwd's errors in Linux's order: a size too small for the path is ERANGE,
 * whatever the buffer (size 0, size 1, a NULL buffer); only a size that fits
 * with a bad buffer is EFAULT. Ranix said EFAULT for NULL or 0 (LTP getcwd01).
 * The raw syscall: libc getcwd(NULL, ...) allocates. OK. */
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(void)
{
	char b[PATH_MAX];
	static const struct { void *buf; size_t size; int err; const char *n; } t[] = {
		{ (void *)-1, PATH_MAX, EFAULT, "bad buffer" },
		{ NULL, (size_t)-1, EFAULT, "NULL, huge size" },
		{ (void *)1, 0, ERANGE, "size 0" },
		{ (void *)1, 1, ERANGE, "size 1" },
		{ NULL, 1, ERANGE, "NULL, size 1" },
	};
	for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
		void *buf = t[i].buf == (void *)1 ? b : t[i].buf;
		long r = syscall(SYS_getcwd, buf, t[i].size);
		if (r != -1 || errno != t[i].err) { printf("FAIL %s: %ld errno %d, want %d\n", t[i].n, r, errno, t[i].err); return 1; }
	}
	if (syscall(SYS_getcwd, b, sizeof b) <= 0) { puts("FAIL plain getcwd"); return 1; }
	puts("OK");
	return 0;
}
