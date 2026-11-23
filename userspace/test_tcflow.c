/* SPDX-License-Identifier: EUPL-1.2 */
/* tcflow (TCXONC) on a pty takes TCOOFF, TCOON, TCIOFF and TCION and says
 * EINVAL to anything else, as Linux (CPython's test_termios.test_tcflow_errors).
 * Prints OK. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <termios.h>
#include <sys/ioctl.h>

int main(void)
{
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0 || grantpt(m) || unlockpt(m)) { printf("FAIL: openpt\n"); return 1; }
	int s = open(ptsname(m), O_RDWR | O_NOCTTY);
	if (s < 0) { printf("FAIL: open slave\n"); return 1; }
	static const int ok[] = { TCOOFF, TCOON, TCIOFF, TCION };
	for (int i = 0; i < 4; i++)
		if (tcflow(s, ok[i])) { printf("FAIL: tcflow(%d): errno %d\n", ok[i], errno); return 1; }
	if (ioctl(s, TCXONC, -1L) != -1 || errno != EINVAL) { printf("FAIL: TCXONC -1 errno %d, want EINVAL\n", errno); return 1; }
	if (ioctl(s, TCXONC, 4L) != -1 || errno != EINVAL) { printf("FAIL: TCXONC 4 errno %d, want EINVAL\n", errno); return 1; }
	printf("OK\n");
	return 0;
}
