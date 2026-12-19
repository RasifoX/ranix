/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* cgroup.events says whether a cgroup's subtree has tasks ("populated 0/1")
 * and whether it is frozen, and an inotify watch on it sees IN_MODIFY when
 * that changes, as Linux: systemd stops a unit (and logind ends a session)
 * when its cgroup empties, learnt this way. Root, own cgroup2 mount. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define M "/tmp/cgevt"
static int bad;
static void get(const char *p, char *b, int n) { int fd = open(p, O_RDONLY); int r = fd < 0 ? -1 : (int)read(fd, b, n - 1); b[r < 0 ? 0 : r] = 0; if (fd >= 0) close(fd); }
static int put(const char *p, const char *v) { int fd = open(p, O_WRONLY); int r = fd < 0 ? -1 : (int)write(fd, v, strlen(v)); if (fd >= 0) close(fd); return r < 0; }
static int wait_mod(int in) { struct pollfd p = { in, POLLIN, 0 }; if (poll(&p, 1, 2000) != 1) return 0; char b[1024]; return read(in, b, sizeof b) > 0; }

int main(void)
{
	char b[128], C[128], E[160], P[160];
	mkdir(M, 0755);
	if (mount("none", M, "cgroup2", 0, NULL) && errno != EBUSY) { printf("FAIL mount: %s\n", strerror(errno)); return 1; }
	snprintf(C, sizeof C, M "/evt.%d", (int)getpid());
	snprintf(E, sizeof E, "%s/cgroup.events", C);
	snprintf(P, sizeof P, "%s/cgroup.procs", C);
	if (mkdir(C, 0755)) { printf("FAIL mkdir: %s\n", strerror(errno)); return 1; }
	get(E, b, sizeof b);
	if (!strstr(b, "populated 0") || !strstr(b, "frozen 0")) { printf("FAIL an empty cgroup's events: \"%s\"\n", b); bad = 1; }
	get(M "/cgroup.events", b, sizeof b);
	if (b[0]) { puts("FAIL the root has cgroup.events (Linux: not on the root)"); bad = 1; }
	int in = inotify_init1(IN_NONBLOCK);
	if (inotify_add_watch(in, E, IN_MODIFY) < 0) { printf("FAIL watch: %s\n", strerror(errno)); bad = 1; }
	int go[2]; if (pipe(go)) return 1;
	pid_t c = fork();
	if (!c) { char x; close(go[1]); if (read(go[0], &x, 1) < 0) {} pause(); _exit(0); }
	snprintf(b, sizeof b, "%d", (int)c);
	if (put(P, b)) { printf("FAIL moving the child in: %s\n", strerror(errno)); bad = 1; }
	if (!wait_mod(in)) { puts("FAIL no IN_MODIFY when a task came in"); bad = 1; }
	get(E, b, sizeof b);
	if (!strstr(b, "populated 1")) { printf("FAIL after a task came in: \"%s\"\n", b); bad = 1; }
	kill(c, SIGKILL); waitpid(c, NULL, 0);
	if (!wait_mod(in)) { puts("FAIL no IN_MODIFY when the last task left"); bad = 1; }
	get(E, b, sizeof b);
	if (!strstr(b, "populated 0")) { printf("FAIL after the last task left: \"%s\"\n", b); bad = 1; }
	rmdir(C);
	umount(M); rmdir(M);
	puts(bad ? "FAILED" : "OK");
	return bad;
}
