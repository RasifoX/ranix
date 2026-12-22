/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* sigaltstack(2): a stack smaller than MINSIGSTKSZ must fail with ENOMEM
 * (the kernel gave EINVAL); a large enough one must succeed and read back.
 * The raw syscall is checked too: musl's wrapper rejects small sizes itself,
 * so only the raw call reaches the kernel's check. */
#define _GNU_SOURCE
#include <stdio.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <sys/syscall.h>

static char stk[65536];

int main(void)
{
	stack_t ss = { .ss_sp = stk, .ss_size = 1024, .ss_flags = 0 };
	errno = 0;
	if (syscall(SYS_sigaltstack, &ss, NULL) != -1 || errno != ENOMEM) {
		printf("sigaltstack-fail raw small errno=%d\n", errno);
		return 0;
	}
	errno = 0;
	if (sigaltstack(&ss, NULL) != -1 || errno != ENOMEM) {
		printf("sigaltstack-fail small errno=%d\n", errno);
		return 0;
	}
	/* flags: SS_ONSTACK, SS_DISABLE or none, each with SS_AUTODISARM or not (LTP sigaltstack02) */
	static const struct { unsigned flags; int err; } f[] = {
		{ 0, 0 }, { SS_ONSTACK, 0 }, { SS_DISABLE, 0 }, { 1U << 31, 0 }, { SS_ONSTACK | 1U << 31, 0 },
		{ SS_ONSTACK | SS_DISABLE, EINVAL }, { 4, EINVAL }, { SS_DISABLE | 4, EINVAL }, { 1U << 30, EINVAL }, { ~0U, EINVAL },
	};
	ss.ss_size = sizeof(stk);
	for (unsigned i = 0; i < sizeof f / sizeof f[0]; i++) {
		ss.ss_flags = (int)f[i].flags; errno = 0;
		long r = syscall(SYS_sigaltstack, &ss, NULL);
		if (r != (f[i].err ? -1 : 0) || errno != f[i].err) {
			printf("sigaltstack-fail flags %x: %ld errno=%d want %d\n", f[i].flags, r, errno, f[i].err);
			return 0;
		}
	}
	/* an address is not looked at before a signal needs it */
	ss.ss_flags = 0; ss.ss_sp = NULL; errno = 0;
	if (syscall(SYS_sigaltstack, &ss, NULL) != 0) {
		printf("sigaltstack-fail raw null errno=%d\n", errno);
		return 0;
	}
	ss.ss_sp = stk;
	if (sigaltstack(&ss, NULL) != 0) { printf("sigaltstack-fail set errno=%d\n", errno); return 0; }
	stack_t old;
	if (sigaltstack(NULL, &old) != 0 || old.ss_sp != stk || old.ss_size != sizeof(stk)) {
		printf("sigaltstack-fail readback\n");
		return 0;
	}
	printf("OK\n");
	return 0;
}
