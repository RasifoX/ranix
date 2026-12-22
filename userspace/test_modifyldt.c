// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* modify_ldt(2) as Linux answers it for a task that has no LDT: func 0 reads
 * 0 bytes, func 2 zeroes up to 128 bytes of the default LDT, a write of the
 * wrong size, past entry 8191 or of contents 3 is EINVAL, a bad pointer is
 * EFAULT, clearing an entry succeeds and an unknown func is ENOSYS. Installing
 * a real 32-bit data segment is 0 on Linux and EINVAL where the kernel loads
 * no LDT; both are accepted. Linux's ABI returns an int in eax with the upper
 * half clear, so an error is not a negative long: the result is taken as an
 * int and checked for that too. It was ENOSYS. Prints OK or FAIL lines. */
#ifndef __x86_64__
#include <stdio.h>
int main(void) { puts("OK"); return 0; }   /* no LDT here */
#else
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <asm/ldt.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static long mldt(int func, void *p, unsigned long n)
{
	errno = 0;
	long r = syscall(SYS_modify_ldt, func, p, n);
	if (r < 0) { printf("FAIL func %d: error %d as a negative long, not an int\n", func, errno); fails++; return -errno; }
	return (int)r;
}

static struct user_desc empty(unsigned nr)
{
	struct user_desc u;
	memset(&u, 0, sizeof u);
	u.entry_number = nr;
	u.read_exec_only = 1;
	u.seg_not_present = 1;
	return u;
}

int main(void)
{
	unsigned char buf[256];
	long r = mldt(0, buf, sizeof buf);
	CHECK(r == 0, "read of an unwritten LDT: %ld, want 0", r);

	memset(buf, 0x5a, sizeof buf);
	r = mldt(2, buf, sizeof buf);
	int zero = 1;
	for (int i = 0; i < 128; i++) if (buf[i]) zero = 0;
	CHECK(r == 128 && zero && buf[128] == 0x5a, "read of the default LDT: %ld, zeroed %d", r, zero);
	r = mldt(2, buf, 8);
	CHECK(r == 8, "default LDT read of 8 bytes: %ld", r);
	CHECK(mldt(2, (void *)8, 8) == -EFAULT, "default LDT into a bad pointer is not EFAULT");

	struct user_desc u = empty(0);
	CHECK(mldt(0x11, &u, sizeof u - 1) == -EINVAL, "write of 15 bytes is not EINVAL");
	CHECK(mldt(0x11, (void *)8, sizeof u) == -EFAULT, "write from a bad pointer is not EFAULT");
	u = empty(8192);
	CHECK(mldt(0x11, &u, sizeof u) == -EINVAL, "entry 8192 is not EINVAL");
	u = empty(3);
	u.contents = 3; u.seg_not_present = 0;
	CHECK(mldt(0x11, &u, sizeof u) == -EINVAL, "present contents-3 entry is not EINVAL");
	u = empty(3);
	u.contents = 3;
	CHECK(mldt(1, &u, sizeof u) == -EINVAL, "old-mode contents-3 entry is not EINVAL");

	u = empty(5);
	r = mldt(0x11, &u, sizeof u);
	CHECK(r == 0, "clearing entry 5: %ld", r);
	memset(&u, 0, sizeof u);
	u.entry_number = 6;
	r = mldt(1, &u, sizeof u);
	CHECK(r == 0, "old-mode clear (base and limit 0) of entry 6: %ld", r);

	u = empty(1);
	u.seg_not_present = 0; u.read_exec_only = 0; u.seg_32bit = 1;
	u.limit = 0xfffff; u.limit_in_pages = 1;
	r = mldt(0x11, &u, sizeof u);
	CHECK(r == 0 || r == -EINVAL, "write of a 32-bit data segment: %ld", r);

	CHECK(mldt(7, buf, sizeof buf) == -ENOSYS, "func 7 is not ENOSYS");
	if (!fails) printf("OK\n");
	return fails != 0;
}
#endif
