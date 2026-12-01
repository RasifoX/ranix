// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Which futex words are refused, as Linux's get_futex_key: a shared FUTEX_WAKE
 * on an unmapped or PROT_NONE word is EFAULT (Ranix woke nobody and said 0:
 * LTP futex_wake05), a private one is keyed by its address and answers 0, a
 * word not 4-aligned is EINVAL, a kernel address EFAULT. OK. */
#include <errno.h>
#include <linux/futex.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static long wake(void *a, int op) { return syscall(SYS_futex, a, op, 1, NULL, NULL, 0); }

int main(void)
{
	char *none = mmap(NULL, 8192, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	char *gone = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	munmap(gone, 4096);
	if (wake(none, FUTEX_WAKE) != -1 || errno != EFAULT) FAIL("shared wake on PROT_NONE: errno %d", errno);
	if (wake(gone, FUTEX_WAKE) != -1 || errno != EFAULT) FAIL("shared wake on an unmapped word: errno %d", errno);
	if (wake(none, FUTEX_WAKE_PRIVATE) != 0) FAIL("private wake on PROT_NONE: errno %d, want 0", errno);
	static uint32_t w[2];
	if (wake((char *)w + 1, FUTEX_WAKE_PRIVATE) != -1 || errno != EINVAL) FAIL("unaligned word: errno %d", errno);
	if (wake(w, FUTEX_WAKE) != 0) FAIL("shared wake on a good word: errno %d", errno);
	if (wake((void *)(uintptr_t)0xffff800000000000ULL, FUTEX_WAKE_PRIVATE) != -1 || errno != EFAULT)
		FAIL("kernel address: errno %d", errno);
	puts("OK");
	return 0;
}
