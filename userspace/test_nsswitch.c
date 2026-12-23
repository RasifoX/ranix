/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* While a task goes from one namespace to the next (unshare), others open its
 * /proc/PID/ns files and join what they opened: it is always a whole namespace,
 * the one before or the one after, with the mounts, the devices and the name it
 * was made with. The same for tasks that end while others signal them and read
 * their timens_offsets. One that has ended and waits for its parent has let go of
 * its namespaces, all but the pid and the user one. Root. "test_nsswitch SECONDS" stays that long at each
 * part. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef CLONE_NEWTIME
#define CLONE_NEWTIME 0x00000080
#endif
#define READERS 3
#define MARK "/tmp/nsswitch/mark"

static struct shared {
	volatile int stop, ready, fails;
	volatile pid_t who;
	volatile long switched, joined;
} *sh;

#define FAIL(...) do { \
	if (__atomic_fetch_add(&sh->fails, 1, __ATOMIC_RELAXED) < 10) { printf("FAIL " __VA_ARGS__); printf("\n"); fflush(stdout); } \
	sh->stop = 1; } while (0)

static double secs = 1.5;

static void rest(double s)
{
	struct timespec t = { (time_t)s, (long)((s - (double)(time_t)s) * 1e9) };
	nanosleep(&t, NULL);
}

/* fd of /proc/WHO/ns/NAME, -1 if it is not there */
static int open_ns(const char *name)
{
	char p[64];
	snprintf(p, sizeof p, "/proc/%d/ns/%s", (int)sh->who, name);
	return open(p, O_RDONLY | O_CLOEXEC);
}

/* joined the mount namespace: the tmpfs with the mark is in every one */
static void look_mnt(void)
{
	if (access(MARK, F_OK)) FAIL("mnt: a joined namespace has no %s: %s", MARK, strerror(errno));
}

static void look_net(void)
{
	int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	struct ifreq r;
	memset(&r, 0, sizeof r);
	strcpy(r.ifr_name, "lo");
	if (s < 0) FAIL("net: socket: %s", strerror(errno));
	else if (ioctl(s, SIOCGIFFLAGS, &r)) FAIL("net: a joined namespace has no lo: %s", strerror(errno));
	close(s);
}

static void look_uts(void)
{
	struct utsname u;
	uname(&u);
	if (strcmp(u.nodename, "nsswitch")) FAIL("uts: a joined namespace is named \"%.40s\"", u.nodename);
}

static void look_none(void) {}

static const struct kind {
	const char *name;
	int flag;
	void (*look)(void);
} kinds[] = {
	{ "mnt", CLONE_NEWNS, look_mnt }, { "net", CLONE_NEWNET, look_net }, { "uts", CLONE_NEWUTS, look_uts },
	{ "ipc", CLONE_NEWIPC, look_none }, { "cgroup", CLONE_NEWCGROUP, look_none },
};

static void switcher(const struct kind *k)
{
	sh->who = getpid();
	if (unshare(k->flag)) { FAIL("%s: unshare: %s", k->name, strerror(errno)); _exit(0); }
	if (k->flag == CLONE_NEWUTS) sethostname("nsswitch", 8);
	sh->ready = 1;
	while (!sh->stop) {
		if (unshare(k->flag) == 0) sh->switched++;
		else if (errno != ENOMEM && errno != ENOSPC) FAIL("%s: unshare: %s", k->name, strerror(errno));
	}
	_exit(0);
}

static void joiner(const struct kind *k)
{
	while (!sh->ready && !sh->stop) sched_yield();
	while (!sh->stop) {
		int fd = open_ns(k->name);
		if (fd < 0) {
			if (!sh->stop) FAIL("%s: open: %s", k->name, strerror(errno));
			break;
		}
		struct stat st;
		if (fstat(fd, &st)) FAIL("%s: fstat: %s", k->name, strerror(errno));
		if (setns(fd, k->flag)) FAIL("%s: setns: %s", k->name, strerror(errno));
		else { k->look(); __atomic_fetch_add(&sh->joined, 1, __ATOMIC_RELAXED); }
		close(fd);
	}
	_exit(0);
}

static void begin(void)
{
	sh->stop = sh->ready = 0;
	sh->switched = sh->joined = 0;
	sh->who = 0;
}

static void end(const pid_t *kid, int n)
{
	for (double t = 0; t < secs && !sh->stop; t += 0.05) rest(0.05);
	sh->stop = 1;
	for (int i = 0; i < n; i++) {
		int st = 0;
		waitpid(kid[i], &st, 0);
		if (st) FAIL("a task ended with %#x", st);
	}
}

/* Tasks with a user and a time namespace of their own that end at once */
static void ender(void)
{
	while (!sh->stop) {
		int p[2];
		if (pipe(p)) break;
		pid_t k = fork();
		if (k == 0) {
			char c;
			int fd, r = unshare(CLONE_NEWUSER | CLONE_NEWTIME);
			if (r == 0 && (fd = open("/proc/self/timens_offsets", O_WRONLY)) >= 0) {
				if (write(fd, "monotonic 7777 0\n", 17) != 17) r = -1;
				close(fd);
			}
			close(p[1]);
			while (read(p[0], &c, 1) == 1) ;
			_exit(r ? 1 : 0);
		}
		close(p[0]);
		if (k < 0) { close(p[1]); continue; }
		sh->who = k;
		sh->ready = 1;
		for (volatile int i = 0; i < (int)(sh->switched % 64) * 1000; i++) ;
		close(p[1]);   /* and it ends */
		int st = 0;
		waitpid(k, &st, 0);
		if (st) FAIL("ending: a task with namespaces of its own: status %#x", st);
		sh->switched++;
	}
	_exit(0);
}

static void prober(void)
{
	while (!sh->ready && !sh->stop) sched_yield();
	while (!sh->stop) {
		char p[64], b[200];
		pid_t who = sh->who;
		snprintf(p, sizeof p, "/proc/%d/timens_offsets", (int)who);
		int fd = open(p, O_RDONLY | O_CLOEXEC);
		for (int i = 0; i < 20; i++) kill(who, SIGURG);   /* which it ignores */
		if (fd < 0) continue;
		for (int i = 0; i < 20; i++) {
			long mono = 0, nsec = 0;
			ssize_t n = pread(fd, b, sizeof b - 1, 0);
			if (n <= 0) break;
			b[n] = 0;
			if (sscanf(b, "monotonic %ld %ld", &mono, &nsec) != 2 || (mono != 0 && mono != 7777) || nsec)
				FAIL("ending: timens_offsets reads \"%.60s\"", b);
			__atomic_fetch_add(&sh->joined, 1, __ATOMIC_RELAXED);
		}
		close(fd);
	}
	_exit(0);
}

/* What a task that has ended still shows: no namespace of its own reads as
 * another's, the first one's least of all */
static void ended(void)
{
	static const char *const gone[] = { "uts", "ipc", "time", "time_for_children", "mnt", "net", "cgroup" };
	static const char *const kept[] = { "pid", "user" };
	char p[64], b[100];
	siginfo_t si;
	pid_t k = fork();
	if (k == 0) _exit(unshare(CLONE_NEWUSER | CLONE_NEWUTS | CLONE_NEWNET | CLONE_NEWNS) ? 1 : 0);
	waitid(P_PID, (id_t)k, &si, WEXITED | WNOWAIT);
	sh->who = k;
	for (size_t i = 0; i < sizeof gone / sizeof gone[0]; i++) {
		int fd = open_ns(gone[i]);
		if (fd >= 0 || errno != ENOENT) FAIL("ended: ns/%s opens: fd %d, errno %d", gone[i], fd, fd < 0 ? errno : 0);
		if (fd >= 0) close(fd);
		snprintf(p, sizeof p, "/proc/%d/ns/%s", (int)k, gone[i]);
		if (readlink(p, b, sizeof b) >= 0 || errno != ENOENT) FAIL("ended: ns/%s reads", gone[i]);
	}
	for (size_t i = 0; i < sizeof kept / sizeof kept[0]; i++) {
		struct stat his, mine;
		int fd = open_ns(kept[i]);
		if (fd < 0) { FAIL("ended: ns/%s: %s", kept[i], strerror(errno)); continue; }
		snprintf(p, sizeof p, "/proc/self/ns/%s", kept[i]);
		if (fstat(fd, &his) || stat(p, &mine)) FAIL("ended: ns/%s: stat: %s", kept[i], strerror(errno));
		else if ((his.st_ino == mine.st_ino) != (i == 0)) FAIL("ended: ns/%s is not the one it had", kept[i]);
		close(fd);
	}
	snprintf(p, sizeof p, "/proc/%d/timens_offsets", (int)k);
	int fd = open(p, O_RDONLY);
	ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof b);
	if (n) FAIL("ended: timens_offsets reads %zd bytes, errno %d", n, n < 0 ? errno : 0);
	if (fd >= 0) close(fd);
	int st = 0;
	waitpid(k, &st, 0);
	if (st) FAIL("ended: status %#x", st);
}

int main(int argc, char **argv)
{
	if (argc > 1) secs = atof(argv[1]);
	sh = mmap(NULL, sizeof *sh, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) { printf("FAIL mmap\nFAIL\n"); return 1; }
	/* a mount namespace of the test's own, with a tmpfs that all later ones get */
	mkdir("/tmp", 01777);
	mkdir("/tmp/nsswitch", 0700);
	if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) ||
	    mount("nsswitch", "/tmp/nsswitch", "tmpfs", 0, NULL) || close(open(MARK, O_CREAT | O_WRONLY, 0600))) {
		printf("FAIL setup: %s\nFAIL\n", strerror(errno));
		return 1;
	}
	pid_t kid[1 + READERS];
	ended();   /* first: Linux frees what the others leave in the background, and counts it until then (ENOSPC) */
	for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
		begin();
		if ((kid[0] = fork()) == 0) switcher(&kinds[i]);
		for (int r = 0; r < READERS; r++) if ((kid[1 + r] = fork()) == 0) joiner(&kinds[i]);
		end(kid, 1 + READERS);
		printf("%s: %ld switches, %ld joined\n", kinds[i].name, sh->switched, sh->joined);
		fflush(stdout);
	}
	begin();
	if ((kid[0] = fork()) == 0) ender();
	for (int r = 0; r < READERS; r++) if ((kid[1 + r] = fork()) == 0) prober();
	end(kid, 1 + READERS);
	printf("ending: %ld tasks, %ld reads\n", sh->switched, sh->joined);
	umount2("/tmp/nsswitch", MNT_DETACH);
	rmdir("/tmp/nsswitch");
	printf("%s\n", sh->fails ? "FAIL" : "OK");
	return sh->fails ? 1 : 0;
}
