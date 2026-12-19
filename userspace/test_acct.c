// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* acct(2) as Linux keeps BSD process accounting: with CAP_SYS_PACCT (else
 * EPERM) a file is opened for appending (ENOENT, EISDIR as the open says;
 * a file that is no regular one EACCES), and each process of the pid
 * namespace that ends appends one 64-byte struct acct_v3: version 3, its
 * pid and parent's pid, real uid and gid, the exit code as wait sees it
 * (code << 8, or the signal), AFORK when it never exec'd, AXSIG when a signal
 * killed it, its name, its start time in seconds since the epoch, its elapsed
 * time as an IEEE single in 1/100 s, its memory as comp_t. A process of two
 * threads is one record, written past RLIMIT_FSIZE. acct(NULL) stops it. It
 * was ENOSYS. argv[1] names a writable directory. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct acct_v3 {
	uint8_t  ac_flag, ac_version;
	uint16_t ac_tty;
	uint32_t ac_exitcode, ac_uid, ac_gid, ac_pid, ac_ppid, ac_btime;
	float    ac_etime;
	uint16_t ac_utime, ac_stime, ac_mem, ac_io, ac_rw, ac_minflt, ac_majflt, ac_swaps;
	char     ac_comm[16];
};
#define AFORK 0x01
#define AXSIG 0x10

static int bad;
#define CHECK(what, got, want) do { long g_ = (got); if (g_ != (want)) { \
	printf("FAIL %s: %ld, want %ld\n", what, g_, (long)(want)); bad = 1; } } while (0)

static long acct_(const char *path)
{
	return syscall(SYS_acct, path) < 0 ? -errno : 0;
}

static void *thread_exit(void *a)
{
	(void)a;
	struct rlimit rl = { 1, 1 };   /* the record must go past this */
	setrlimit(RLIMIT_FSIZE, &rl);
	syscall(SYS_exit_group, 5);
	return NULL;
}

static pid_t child(int how)
{
	pid_t c = fork();
	if (c) return c;
	prctl(PR_SET_NAME, "acctkid");
	if (how == 0) _exit(7);
	if (how == 1) { pause(); _exit(0); }
	if (how == 2) {
		pthread_t t;
		pthread_create(&t, NULL, thread_exit, NULL);
		for (;;) pause();
	}
	execl("/proc/self/exe", "acctexec", "--exit3", (char *)NULL);
	_exit(99);
}

static int reap(pid_t c)
{
	int st = 0;
	waitpid(c, &st, 0);
	return st;
}

static const struct acct_v3 *find(const struct acct_v3 *r, int n, pid_t pid, int *count)
{
	const struct acct_v3 *hit = NULL;
	*count = 0;
	for (int i = 0; i < n; i++)
		if (r[i].ac_pid == (uint32_t)pid) { hit = &r[i]; (*count)++; }
	return hit;
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "--exit3")) return 3;
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char path[256];
	snprintf(path, sizeof path, "%s/acct.%d", dir, (int)getpid());
	int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0600);
	if (fd < 0) { printf("FAIL create %s: %s\n", path, strerror(errno)); return 1; }
	close(fd);

	CHECK("a missing file", acct_("/nonexistent-dir/acct"), -ENOENT);
	CHECK("a directory", acct_(dir), -EISDIR);
	CHECK("a device", acct_("/dev/null"), -EACCES);
	CHECK("a bad pointer", acct_((const char *)8), -EFAULT);
	pid_t u = fork();
	if (u == 0) _exit(setuid(65534) == 0 && acct_(path) == -EPERM && acct_(NULL) == -EPERM ? 0 : 1);
	CHECK("without CAP_SYS_PACCT", reap(u), 0);

	time_t t0 = time(NULL);
	CHECK("acct(path)", acct_(path), 0);
	pid_t c0 = child(0), c1 = child(1), c2 = child(2), c3 = child(3);
	CHECK("exit(7)", reap(c0), 7 << 8);
	kill(c1, SIGKILL);
	CHECK("SIGKILL", reap(c1), SIGKILL);
	CHECK("exit_group(5) from a thread", reap(c2), 5 << 8);
	CHECK("exec and exit 3", reap(c3), 3 << 8);
	CHECK("acct(NULL)", acct_(NULL), 0);
	pid_t c4 = child(0);
	reap(c4);

	struct acct_v3 r[256];
	fd = open(path, O_RDONLY);
	ssize_t got = read(fd, r, sizeof r);
	close(fd);
	unlink(path);
	if (got <= 0 || got % 64) { printf("FAIL the file holds %zd bytes\n", got); return 1; }
	int n = (int)(got / 64), k;
	const struct acct_v3 *a = find(r, n, c0, &k);
	CHECK("records of exit(7)", k, 1);
	if (a) {
		CHECK("version", a->ac_version & 0x7f, 3);
		CHECK("exit code", a->ac_exitcode, 7 << 8);
		CHECK("AFORK, no AXSIG", a->ac_flag & (AFORK | AXSIG), AFORK);
		CHECK("parent pid", a->ac_ppid, getpid());
		CHECK("uid", a->ac_uid, getuid());
		CHECK("gid", a->ac_gid, getgid());
		CHECK("name", strcmp(a->ac_comm, "acctkid"), 0);
		CHECK("start time within 5 s", a->ac_btime + 5 >= (uint32_t)t0 && a->ac_btime <= (uint32_t)time(NULL) + 1, 1);
		CHECK("elapsed under 60 s", a->ac_etime >= 0 && a->ac_etime < 6000, 1);
		CHECK("memory size given", a->ac_mem != 0, 1);
	}
	a = find(r, n, c1, &k);
	CHECK("records of the killed one", k, 1);
	if (a) {
		CHECK("killed: exit code", a->ac_exitcode, SIGKILL);
		CHECK("killed: AXSIG", a->ac_flag & AXSIG, AXSIG);
	}
	a = find(r, n, c2, &k);
	CHECK("records of the two-thread process", k, 1);
	if (a) CHECK("two threads: exit code", a->ac_exitcode, 5 << 8);
	a = find(r, n, c3, &k);
	CHECK("records of the exec'd one", k, 1);
	if (a) CHECK("exec'd: no AFORK", a->ac_flag & AFORK, 0);
	find(r, n, c4, &k);
	CHECK("records after acct(NULL)", k, 0);
	if (!bad) printf("OK\n");
	return bad;
}
