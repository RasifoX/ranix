// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* timer_settime with no new setting (NULL) is EINVAL, as Linux; a bad pointer
 * is EFAULT. Ranix said EFAULT for NULL (LTP timer_settime02). The raw call:
 * libc may check. OK. */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include "new_sysnr.h"

int main(void)
{
	int id;
	struct sigevent ev = { .sigev_notify = SIGEV_NONE };
	if (syscall(SYS_timer_create, CLOCK_MONOTONIC, &ev, &id)) { puts("FAIL timer_create"); return 1; }
	struct itimerspec old;
	if (syscall(SYS_timer_settime, id, 0, NULL, &old) != -1 || errno != EINVAL) { printf("FAIL NULL new value: errno %d, want EINVAL\n", errno); return 1; }
	if (syscall(SYS_timer_settime, id, 0, (void *)8, &old) != -1 || errno != EFAULT) { printf("FAIL bad new value: errno %d, want EFAULT\n", errno); return 1; }
	syscall(SYS_timer_delete, id);
	puts("OK");
	return 0;
}
