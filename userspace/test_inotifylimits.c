// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* inotify limits as on Linux (Chromium, Node and desktop file watchers need
 * many): /proc/sys/fs/inotify/{max_user_instances,max_user_watches,
 * max_queued_events}; 20 instances at once (was 8 for the whole system); 200
 * watches in one instance (was 32); a path longer than 255 can be watched; a
 * full queue ends with one IN_Q_OVERFLOW (wd -1); rm_watch queues IN_IGNORED;
 * the sysctl caps instances (EMFILE) and watches (ENOSPC). Root only. OK. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#define D "/tmp/test_inotifylimits"
#define P "/proc/sys/fs/inotify/"

static long rd(const char *n)
{
	char p[128], b[32] = {0}; snprintf(p, sizeof p, P "%s", n);
	int fd = open(p, O_RDONLY); if (fd < 0) return -1;
	read(fd, b, sizeof b - 1); close(fd); return atol(b);
}
static int wr(const char *n, long v)
{
	char p[128], b[32]; snprintf(p, sizeof p, P "%s", n);
	int fd = open(p, O_WRONLY); if (fd < 0) return -1;
	int l = snprintf(b, sizeof b, "%ld\n", v); int r = write(fd, b, l) == l ? 0 : -1;
	close(fd); return r;
}
#define FAIL(m) do { printf("FAIL %s (errno %d)\n", m, errno); return 1; } while (0)

int main(void)
{
	long inst = rd("max_user_instances"), wat = rd("max_user_watches"), q = rd("max_queued_events");
	if (inst < 128 || wat < 8192 || q < 16384) { printf("FAIL sysctl %ld %ld %ld\n", inst, wat, q); return 1; }

	int fds[20];
	for (int i = 0; i < 20; i++) if ((fds[i] = inotify_init1(IN_CLOEXEC)) < 0) FAIL("20 instances");
	for (int i = 1; i < 20; i++) close(fds[i]);
	int in = fds[0];

	mkdir(D, 0755);
	char f[512];
	for (int i = 0; i < 200; i++) {
		snprintf(f, sizeof f, D "/f%03d", i); close(open(f, O_CREAT | O_WRONLY, 0644));
		if (inotify_add_watch(in, f, IN_MODIFY) < 0) FAIL("200 watches");
	}
	/* three 100-byte components: a 330-byte path (the old limit was 255) */
	char lp[400], c[101]; memset(c, 'x', 100); c[100] = 0;
	snprintf(lp, sizeof lp, D "/%s", c); mkdir(lp, 0755);
	snprintf(lp + strlen(lp), sizeof lp - strlen(lp), "/%s", c); mkdir(lp, 0755);
	snprintf(lp + strlen(lp), sizeof lp - strlen(lp), "/%s", c);
	if (mkdir(lp, 0755)) FAIL("mkdir the 330-byte path");
	if (inotify_add_watch(in, lp, IN_CREATE) < 0) FAIL("watch on a 330-byte path");
	for (int i = 0; i < 3; i++) { rmdir(lp); *strrchr(lp, '/') = 0; }

	/* overflow: queue capped at 8, 20 events made */
	if (wr("max_queued_events", 8)) FAIL("write max_queued_events");
	int qi = inotify_init1(IN_NONBLOCK);
	if (qi < 0) FAIL("inotify_init1");
	if (inotify_add_watch(qi, D, IN_CREATE) < 0) FAIL("watch dir");
	for (int i = 0; i < 20; i++) { snprintf(f, sizeof f, D "/o%02d", i); close(open(f, O_CREAT | O_WRONLY, 0644)); unlink(f); }
	char buf[8192] __attribute__((aligned(8)));
	ssize_t n = read(qi, buf, sizeof buf);
	int cnt = 0, last_ovf = 0;
	for (char *p = buf; n > 0 && p < buf + n; ) {
		struct inotify_event *e = (struct inotify_event *)p;
		cnt++; last_ovf = (e->mask & IN_Q_OVERFLOW) && e->wd == -1;
		p += sizeof *e + e->len;
	}
	wr("max_queued_events", q);
	if (cnt != 9 || !last_ovf) { printf("FAIL overflow: %d events, last overflow %d\n", cnt, last_ovf); return 1; }

	int wd = inotify_add_watch(qi, D "/f000", IN_MODIFY);
	if (wd < 0 || inotify_rm_watch(qi, wd)) FAIL("add/rm watch");
	n = read(qi, buf, sizeof buf);
	if (n < (ssize_t)sizeof(struct inotify_event) || !(((struct inotify_event *)buf)->mask & IN_IGNORED)) FAIL("rm_watch without IN_IGNORED");
	close(qi);

	/* the sysctls are limits: instances, then watches */
	if (wr("max_user_instances", 2)) FAIL("write max_user_instances");
	int a = inotify_init1(0), b = inotify_init1(0), e1 = errno;
	wr("max_user_instances", inst);
	if (a < 0 || b != -1 || e1 != EMFILE) { printf("FAIL instance cap: %d %d errno %d\n", a, b, e1); return 1; }
	close(a);
	if (wr("max_user_watches", 200)) FAIL("write max_user_watches");
	int w = inotify_add_watch(in, D, IN_CREATE), e2 = errno;
	wr("max_user_watches", wat);
	if (w != -1 || e2 != ENOSPC) { printf("FAIL watch cap: %d errno %d\n", w, e2); return 1; }

	close(in);
	for (int i = 0; i < 200; i++) { snprintf(f, sizeof f, D "/f%03d", i); unlink(f); }
	rmdir(D);
	puts("OK");
	return 0;
}
