/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2 */
/* FIFOs, socket names and device nodes on a filesystem:
 *   - what is left in a FIFO goes with its last open file (Ranix kept it, and a
 *     writer that came back found the FIFO full and slept: LTP gf12);
 *   - several names of one node are one node: the ends of a FIFO meet, mode,
 *     owner and link count are the same through each name, a server is reached
 *     by any name of its socket;
 *   - a FIFO that was removed while open is not the new one with its number.
 * Root. Usage: test_specialnode DIR. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <unistd.h>

static int bad;
#define CHECK(c, ...) do { if (!(c)) { int e_ = errno; bad++; printf("FAIL: " __VA_ARGS__); printf(" (%s)\n", strerror(e_)); } } while (0)

static void on_alarm(int s) { (void)s; }

static void leftovers(void)
{
	static char b[4096];
	int n = 0, fd;
	CHECK(!mkfifo("f", 0600), "mkfifo");
	for (int i = 0; i < 40; i++) {   /* 160 KB, into 64 */
		fd = open("f", O_RDWR);
		alarm(5);
		if (write(fd, b, sizeof b) == (ssize_t)sizeof b) n++;
		else i = 40;
		alarm(0);
		close(fd);
	}
	CHECK(n == 40, "a FIFO opened, written and closed 40 times: %d", n);
	fd = open("f", O_RDONLY | O_NONBLOCK);
	CHECK(read(fd, b, 1) == 0, "nothing is left for the next reader");
	close(fd);
	/* while one end is open it stays */
	int r = open("f", O_RDONLY | O_NONBLOCK), w = open("f", O_WRONLY | O_NONBLOCK);
	CHECK(write(w, "abc", 3) == 3 && !close(w), "write");
	CHECK(read(r, b, 10) == 3 && !memcmp(b, "abc", 3), "a reader still has it");
	CHECK(fcntl(r, F_SETPIPE_SZ, 4096) == 4096, "F_SETPIPE_SZ");
	close(r);
	r = open("f", O_RDWR);
	CHECK(fcntl(r, F_GETPIPE_SZ) == 65536, "a new pipe has the usual size: %d", fcntl(r, F_GETPIPE_SZ));
	close(r);
	errno = 0;
	CHECK(open("f", O_WRONLY | O_NONBLOCK) == -1 && errno == ENXIO, "no reader: ENXIO");
}

static void names(void)
{
	struct stat a, b;
	char c[8] = "";
	CHECK(!mkfifo("n1", 0600) && !link("n1", "n2"), "two names of a FIFO");
	int r = open("n1", O_RDONLY | O_NONBLOCK), w = open("n2", O_WRONLY | O_NONBLOCK);
	CHECK(r >= 0 && w >= 0, "its ends by two names");
	CHECK(write(w, "hey", 3) == 3 && read(r, c, 8) == 3, "and through it");
	close(r); close(w);
	const char *mk[4] = { "fifo", "sock", "null", "zero" };
	for (int i = 0; i < 4; i++) {
		char x[16], y[16];
		snprintf(x, sizeof x, "%s.1", mk[i]);
		snprintf(y, sizeof y, "%s.2", mk[i]);
		int k = i == 0 ? mknod(x, S_IFIFO | 0600, 0) : i == 1 ? mknod(x, S_IFSOCK | 0600, 0) :
		        mknod(x, (i == 2 ? S_IFCHR : S_IFBLK) | 0600, i == 2 ? makedev(1, 3) : makedev(7, 200));
		CHECK(!k && !stat(x, &a), "mknod %s", x);
		CHECK(!link(x, y) && !stat(y, &b), "link %s", x);
		CHECK(a.st_ino == b.st_ino && b.st_nlink == 2 && a.st_rdev == b.st_rdev, "%s: one node of two links: %lu", mk[i], (unsigned long)b.st_nlink);
		CHECK(!chmod(x, 0640) && !chown(y, 3, 4) && !stat(x, &a) && !stat(y, &b), "chmod, chown %s", mk[i]);
		CHECK((a.st_mode & 07777) == 0640 && a.st_mode == b.st_mode && a.st_uid == 3 && b.st_uid == 3 && a.st_gid == 4,
		      "%s: the change is on both names: %o %o", mk[i], a.st_mode, b.st_mode);
		struct timespec t[2] = { { 1000, 0 }, { 2000, 0 } };
		CHECK(!utimensat(AT_FDCWD, y, t, 0) && !stat(x, &a) && a.st_mtime == 2000, "%s: and the times", mk[i]);
		CHECK(!unlink(x) && !stat(y, &b) && b.st_nlink == 1, "%s: one name left: %lu", mk[i], (unsigned long)b.st_nlink);
		CHECK(!rename(y, x) && !stat(x, &b) && b.st_ino == a.st_ino, "%s: renamed", mk[i]);
		CHECK(!unlink(x) && stat(x, &b) == -1, "%s: gone", mk[i]);
	}
}

static void sockets(void)
{
	struct sockaddr_un s1 = { .sun_family = AF_UNIX, .sun_path = "s1" }, s2 = { .sun_family = AF_UNIX, .sun_path = "s2" };
	int s = socket(AF_UNIX, SOCK_STREAM, 0), c = socket(AF_UNIX, SOCK_STREAM, 0);
	CHECK(!bind(s, (struct sockaddr *)&s1, sizeof s1) && !listen(s, 4), "bind");
	CHECK(!link("s1", "s2") && !unlink("s1"), "another name");
	CHECK(!connect(c, (struct sockaddr *)&s2, sizeof s2), "connect by it");
	close(c); close(s);
	c = socket(AF_UNIX, SOCK_STREAM, 0);
	errno = 0;
	CHECK(connect(c, (struct sockaddr *)&s2, sizeof s2) == -1 && errno == ECONNREFUSED, "a name whose server has gone");
	close(c);
}

static void reused(void)
{
	char c[8];
	struct stat a, b;
	int same = 0;
	for (int i = 0; i < 20; i++) {
		CHECK(!mkfifo("old", 0600) && !stat("old", &a), "mkfifo");
		int o = open("old", O_RDWR);
		CHECK(write(o, "old", 3) == 3 && !unlink("old") && !mkfifo("new", 0600) && !stat("new", &b), "a new one");
		same += a.st_ino == b.st_ino;
		int r = open("new", O_RDONLY | O_NONBLOCK);
		CHECK(read(r, c, 8) == 0, "the new FIFO is empty");
		CHECK(!fstat(o, &b) && b.st_nlink == 0 && read(o, c, 8) == 3, "the old one goes on: %lu links", (unsigned long)b.st_nlink);
		close(o); close(r);
		CHECK(!unlink("new"), "unlink");
	}
	(void)same;
}

int main(int argc, char **argv)
{
	char top[256], cmd[300];
	struct sigaction sa = { .sa_handler = on_alarm };   /* no SA_RESTART: it ends a write that hangs */
	sigaction(SIGALRM, &sa, NULL);
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc < 2) { printf("FAIL: usage\n"); return 1; }
	snprintf(top, sizeof top, "%s/specialnode", argv[1]);
	snprintf(cmd, sizeof cmd, "rm -rf %s", top);
	if (system(cmd) || mkdir(top, 0755) || chdir(top)) { printf("FAIL: %s: %s\n", top, strerror(errno)); return 1; }
	leftovers();
	names();
	sockets();
	reused();
	if (chdir("/") || system(cmd)) printf("not removed: %s\n", top);
	printf(bad ? "FAIL\n" : "OK\n");
	return bad != 0;
}
