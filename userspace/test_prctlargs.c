// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* prctl options that take no arguments refuse them, as Linux:
 * PR_GET_NO_NEW_PRIVS with arg2 set is EINVAL (Ranix answered; LTP prctl02).
 * Without arguments it answers 0 or 1. OK. */
#include <errno.h>
#include <stdio.h>
#include <sys/prctl.h>

int main(void)
{
	if (prctl(PR_GET_NO_NEW_PRIVS, 1, 0, 0, 0) != -1 || errno != EINVAL) {
		printf("FAIL PR_GET_NO_NEW_PRIVS with arg2 1: errno %d, want EINVAL\n", errno);
		return 1;
	}
	int r = prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0);
	if (r != 0 && r != 1) { printf("FAIL PR_GET_NO_NEW_PRIVS: %d\n", r); return 1; }
	puts("OK");
	return 0;
}
