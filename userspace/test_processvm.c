// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* process_vm_readv/writev iovecs, as Linux's import_iovec: an iov_len of -1 is
 * EINVAL and nothing is written (Ranix copied past the buffer: LTP
 * process_vm_readv01 had its heap overwritten), up to 1024 iovecs are taken
 * (Ranix refused more than 16), lengths of 0 copy nothing and return 0, and an
 * unreadable remote address is EFAULT. On the caller itself. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

int main(void)
{
	pid_t me = getpid();
	static char src[4096], dst[4096 + 64];
	for (int i = 0; i < 4096; i++) src[i] = (char)(i * 7 + 1);
	memset(dst, 0x5a, sizeof dst);

	struct iovec l = { dst, (size_t)-1 }, r = { src, (size_t)-1 };
	errno = 0;
	if (process_vm_readv(me, &l, 1, &r, 1, 0) != -1 || errno != EINVAL) FAIL("iov_len -1: %s, Linux EINVAL", errno ? strerror(errno) : "copied");
	for (size_t i = 0; i < sizeof dst; i++) if (dst[i] != 0x5a) FAIL("iov_len -1 wrote the buffer (at %zu)", i);

	static struct iovec lv[64], rv[64];
	for (int i = 0; i < 64; i++) { lv[i].iov_base = dst + i; lv[i].iov_len = 1; rv[i].iov_base = src + i; rv[i].iov_len = 1; }
	ssize_t n = process_vm_readv(me, lv, 64, rv, 64, 0);
	if (n != 64) FAIL("64 iovecs: %zd (%s), Linux 64", n, n < 0 ? strerror(errno) : "short");
	if (memcmp(dst, src, 64)) FAIL("64 iovecs copied the wrong bytes");

	struct iovec z1 = { dst, 0 }, z2 = { src, 0 };
	if (process_vm_readv(me, &z1, 1, &z2, 1, 0) != 0) FAIL("zero lengths: %s, Linux 0", strerror(errno));

	struct iovec good = { dst, 16 }, bad = { (void *)8, 16 };
	errno = 0;
	if (process_vm_readv(me, &good, 1, &bad, 1, 0) != -1 || errno != EFAULT) FAIL("unreadable remote: %s, Linux EFAULT", errno ? strerror(errno) : "copied");
	errno = 0;
	if (process_vm_readv(me, &good, 1, &good, 1, 1) != -1 || errno != EINVAL) FAIL("flags 1: %s, Linux EINVAL", strerror(errno));
	errno = 0;
	if (process_vm_readv(me, lv, 1025, rv, 1, 0) != -1 || errno != EINVAL) FAIL("1025 iovecs: %s, Linux EINVAL", strerror(errno));
	puts("OK");
	return 0;
}
