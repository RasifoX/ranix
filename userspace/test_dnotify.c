/* SPDX-License-Identifier: EUPL-1.2 */
/* dnotify (fcntl F_NOTIFY) as Linux has it: a directory fd asks for a signal
 * when an entry in it changes. SIGIO by default, F_SETSIG's otherwise; one
 * signal without DN_MULTISHOT, every time with it; DN_MULTISHOT alone (CPython's
 * test_fcntl.test_fcntl_64_bit) or 0 stops it; a non-directory is ENOTDIR;
 * closing the fd ends the watch. Prints OK. */
#define _GNU_SOURCE
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <sys/stat.h>

static volatile sig_atomic_t io_n, rt_n;
static void on_io(int s) { (void)s; io_n++; }
static void on_rt(int s) { (void)s; rt_n++; }

static void touch(const char *p) { int f = open(p, O_CREAT | O_WRONLY, 0644); if (f >= 0) close(f); }
static void settle(void) { for (int i = 0; i < 20; i++) usleep(1000); }

int main(void)
{
	signal(SIGIO, on_io);
	signal(SIGRTMIN + 1, on_rt);
	mkdir("/tmp/dnotify_d", 0755);
	unlink("/tmp/dnotify_d/a"); unlink("/tmp/dnotify_d/b"); unlink("/tmp/dnotify_d/c"); unlink("/tmp/dnotify_d/d");
	int d = open("/tmp/dnotify_d", O_RDONLY | O_DIRECTORY);
	if (d < 0) { printf("FAIL: open dir\n"); return 1; }

	if (fcntl(d, F_NOTIFY, (long)DN_MULTISHOT) != 0) { printf("FAIL: F_NOTIFY DN_MULTISHOT alone errno %d, want 0\n", errno); return 1; }

	/* one-shot: the first create signals, the second does not */
	if (fcntl(d, F_NOTIFY, DN_CREATE)) { printf("FAIL: F_NOTIFY DN_CREATE errno %d\n", errno); return 1; }
	touch("/tmp/dnotify_d/a"); settle();
	if (io_n != 1) { printf("FAIL: create gave %d SIGIO, want 1\n", (int)io_n); return 1; }
	touch("/tmp/dnotify_d/b"); settle();
	if (io_n != 1) { printf("FAIL: one-shot watch fired again (%d)\n", (int)io_n); return 1; }

	/* multishot, by F_SETSIG's signal; delete and modify are other bits */
	if (fcntl(d, F_SETSIG, SIGRTMIN + 1) || fcntl(d, F_NOTIFY, DN_DELETE | DN_MULTISHOT)) { printf("FAIL: setsig/notify\n"); return 1; }
	unlink("/tmp/dnotify_d/a"); settle();
	unlink("/tmp/dnotify_d/b"); settle();
	touch("/tmp/dnotify_d/c"); settle();                   /* not asked for */
	if (rt_n != 2 || io_n != 1) { printf("FAIL: multishot delete gave rt %d io %d, want 2 and 1\n", (int)rt_n, (int)io_n); return 1; }

	/* closing the fd ends the watch */
	close(d);
	unlink("/tmp/dnotify_d/c"); settle();
	if (rt_n != 2) { printf("FAIL: watch outlived close (%d)\n", (int)rt_n); return 1; }

	int f = open("/tmp/dnotify_f", O_CREAT | O_RDONLY, 0644);
	if (f < 0 || fcntl(f, F_NOTIFY, DN_CREATE) != -1 || errno != ENOTDIR) { printf("FAIL: F_NOTIFY on a file errno %d, want ENOTDIR\n", errno); return 1; }
	close(f);
	unlink("/tmp/dnotify_f");
	rmdir("/tmp/dnotify_d");
	printf("OK\n");
	return 0;
}
