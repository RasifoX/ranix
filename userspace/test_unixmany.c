/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * Many bound Unix sockets at once, as Linux allows (no fixed limit): 300
 * with abstract names and 300 on paths bind, listen and take a connect to
 * the last one; closed, their names are free again. Ranix had a table of 64
 * per network namespace, and on Arch (systemd 262) systemctl's bus socket
 * got ENOSPC from bind: "Failed to connect to system scope bus via local
 * transport: No space left on device". Measured the same on Linux 5.15.
 * FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define N 300
static int bad;

static socklen_t addr(struct sockaddr_un *a, int abstract, int i, const char *dir)
{
	memset(a, 0, sizeof *a);
	a->sun_family = AF_UNIX;
	if (abstract) {
		int n = snprintf(a->sun_path + 1, sizeof a->sun_path - 1, "ranix-unixmany-%d-%d", (int)getpid(), i);
		return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + n);
	}
	snprintf(a->sun_path, sizeof a->sun_path, "%s/s%d", dir, i);
	return sizeof *a;
}

static void run(int abstract, const char *dir)
{
	static int fd[N];
	struct sockaddr_un a;
	int made = 0;
	for (int i = 0; i < N; i++) {
		fd[i] = socket(AF_UNIX, SOCK_STREAM, 0);
		socklen_t l = addr(&a, abstract, i, dir);
		if (fd[i] < 0 || bind(fd[i], (struct sockaddr *)&a, l) || listen(fd[i], 4)) {
			printf("FAIL %s bind %d: %s\n", abstract ? "abstract" : "path", i, strerror(errno));
			bad = 1; break;
		}
		made++;
	}
	if (made == N) {
		int c = socket(AF_UNIX, SOCK_STREAM, 0);
		socklen_t l = addr(&a, abstract, N - 1, dir);
		if (connect(c, (struct sockaddr *)&a, l)) { printf("FAIL %s connect to the last: %s\n", abstract ? "abstract" : "path", strerror(errno)); bad = 1; }
		close(c);
	}
	for (int i = 0; i < made; i++) close(fd[i]);
	if (abstract && made == N) {   /* the names are free again */
		int s = socket(AF_UNIX, SOCK_STREAM, 0);
		socklen_t l = addr(&a, 1, 0, dir);
		if (bind(s, (struct sockaddr *)&a, l)) { printf("FAIL abstract name not freed: %s\n", strerror(errno)); bad = 1; }
		close(s);
	}
	if (!abstract) for (int i = 0; i < N; i++) { char p[128]; snprintf(p, sizeof p, "%s/s%d", dir, i); unlink(p); }
}

int main(void)
{
	struct rlimit r = { 4096, 4096 };
	setrlimit(RLIMIT_NOFILE, &r);
	char dir[] = "/tmp/unixmanyXXXXXX";
	if (!mkdtemp(dir)) { printf("FAIL mkdtemp\nFAIL\n"); return 1; }
	run(1, dir);
	run(0, dir);
	rmdir(dir);
	printf("%s\n", bad ? "FAIL" : "OK");
	return bad;
}
