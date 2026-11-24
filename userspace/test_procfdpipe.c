// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* open("/proc/self/fd/N") (and /dev/fd/N) of a pipe end opens that pipe again,
 * as on Linux: bash's process substitution `cat <(echo x)` hands the command
 * /dev/fd/63, and `echo hi | cat /dev/fd/0` reads its own stdin that way. Ranix
 * said ENXIO. Checks: a reopened read end reads what was written; a reopened
 * write end writes, and holds the pipe open (no EOF) until it is closed too;
 * O_RDWR reopens; the original ends keep working. OK. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int reopen(const char *dir, int fd, int flags)
{
	char p[64];
	snprintf(p, sizeof p, "%s/%d", dir, fd);
	return open(p, flags);
}

int main(void)
{
	int bad = 0;
	const char *dirs[] = { "/proc/self/fd", "/dev/fd" };
	for (int d = 0; d < 2; d++) {
		int p[2];
		char b[16] = {0};
		if (pipe(p)) { puts("FAIL pipe"); return 1; }
		int r2 = reopen(dirs[d], p[0], O_RDONLY);
		if (r2 < 0) { printf("FAIL reopen %s read end: errno %d\n", dirs[d], errno); bad = 1; close(p[0]); close(p[1]); continue; }
		if (write(p[1], "abc", 3) != 3 || read(r2, b, sizeof b) != 3 || memcmp(b, "abc", 3)) {
			printf("FAIL %s: reopened read end did not read what was written\n", dirs[d]); bad = 1;
		}
		int w2 = reopen(dirs[d], p[1], O_WRONLY);
		if (w2 < 0) { printf("FAIL reopen %s write end: errno %d\n", dirs[d], errno); bad = 1; }
		else {
			close(p[1]);                        /* the reopened write end keeps it open */
			if (write(w2, "de", 2) != 2 || read(p[0], b, sizeof b) != 2 || memcmp(b, "de", 2)) {
				printf("FAIL %s: reopened write end\n", dirs[d]); bad = 1;
			}
			fcntl(p[0], F_SETFL, O_NONBLOCK);
			errno = 0;
			if (read(p[0], b, sizeof b) != -1 || errno != EAGAIN) {
				printf("FAIL %s: EOF while a reopened writer is still open\n", dirs[d]); bad = 1;
			}
			close(w2);
			if (read(p[0], b, sizeof b) != 0) { printf("FAIL %s: no EOF after the last writer closed\n", dirs[d]); bad = 1; }
		}
		int rw = reopen(dirs[d], p[0], O_RDWR);
		if (rw < 0) { printf("FAIL reopen %s O_RDWR: errno %d\n", dirs[d], errno); bad = 1; }
		else {
			if (write(rw, "f", 1) != 1 || read(r2, b, 1) != 1 || b[0] != 'f') { printf("FAIL %s: O_RDWR reopen\n", dirs[d]); bad = 1; }
			close(rw);
		}
		close(r2);
		close(p[0]);
		if (w2 < 0) close(p[1]);
	}
	if (bad) return 1;
	puts("OK");
	return 0;
}
