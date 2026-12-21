/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Ids cross into and out of a user namespace through its map, as Linux's
 * make_kuid / from_kuid, on every call that carries one. A child that became
 * uid and gid 1000 and then made a new user namespace, mapped "0 1000 2" by
 * its root parent, is root there:
 *  - getresuid/getresgid say 0, setfsuid returns 0, stat of a file it made
 *    says 0, IPC_STAT's owner says 0;
 *  - setresuid(0,0,0) and setuid(0) work; setuid(5), which its map does not
 *    name, is EINVAL;
 *  - chown(file, 0, 0) gives the file to kuid 1000 (the parent sees 1000),
 *    never to the machine's root;
 *  - setresuid(1,1,1), leaving its namespace's root, drops its capabilities
 *    as the machine's root does.
 * Root. Prints FAIL lines, then OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/capability.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/fsuid.h>
#include <sys/ipc.h>
#include <sys/sem.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define D "/tmp/usernsids"
#define F D "/file"
static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fflush(stdout); fails++; } while (0)

static int put(pid_t p, const char *what, const char *s)
{
	char path[64];
	snprintf(path, sizeof path, "/proc/%d/%s", (int)p, what);
	int f = open(path, O_WRONLY);
	int ok = f >= 0 && write(f, s, strlen(s)) == (ssize_t)strlen(s);
	if (f >= 0) close(f);
	return ok ? 0 : -1;
}

static int child(int rd)
{
	char c;
	if (read(rd, &c, 1) != 1) return 1;
	uid_t r, e, s;
	gid_t gr, ge, gs;
	getresuid(&r, &e, &s);
	getresgid(&gr, &ge, &gs);
	if (r || e || s) FAIL("getresuid says %u %u %u, want 0 0 0", r, e, s);
	if (gr || ge || gs) FAIL("getresgid says %u %u %u, want 0 0 0", gr, ge, gs);
	if (setresuid(0, 0, 0)) FAIL("setresuid(0,0,0): %s", strerror(errno));
	if (setuid(0)) FAIL("setuid(0): %s", strerror(errno));
	if (setgid(0)) FAIL("setgid(0): %s", strerror(errno));
	int prev = setfsuid(0);
	if (prev != 0) FAIL("setfsuid returned %d, want 0", prev);
	errno = 0;
	if (setuid(5) == 0 || errno != EINVAL) FAIL("setuid(5), not in the map: %s, want EINVAL", errno ? strerror(errno) : "worked");
	int f = open(F, O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (f < 0) { FAIL("create: %s", strerror(errno)); return 1; }
	close(f);
	struct stat st;
	if (stat(F, &st) || st.st_uid != 0 || st.st_gid != 0) FAIL("stat of its own file: %u:%u, want 0:0", st.st_uid, st.st_gid);
	if (chown(F, 0, 0)) FAIL("chown(file, 0, 0): %s", strerror(errno));
	int id = semget(IPC_PRIVATE, 1, 0600);
	struct semid_ds ds;
	union { int v; struct semid_ds *b; } u = { .b = &ds };
	if (id < 0 || semctl(id, 0, IPC_STAT, u) || ds.sem_perm.uid != 0 || ds.sem_perm.cuid != 0)
		FAIL("IPC_STAT owner %u creator %u, want 0 0", ds.sem_perm.uid, ds.sem_perm.cuid);
	if (id >= 0) semctl(id, 0, IPC_RMID);
	if (setresuid(1, 1, 1)) FAIL("setresuid(1,1,1): %s", strerror(errno));
	struct __user_cap_header_struct h = { _LINUX_CAPABILITY_VERSION_3, 0 };
	struct __user_cap_data_struct d[2];
	if (syscall(SYS_capget, &h, d) == 0 && (d[0].effective || d[0].permitted))
		FAIL("after leaving its namespace's root: effective %#x permitted %#x, want 0", d[0].effective, d[0].permitted);
	return fails ? 1 : 0;
}

int main(void)
{
	int pp[2];
	if (pipe(pp)) return 1;
	unlink(F);
	mkdir(D, 01777);
	chmod(D, 01777);
	pid_t p = fork();
	if (p == 0) {
		close(pp[1]);
		if (setgroups(0, NULL) || setresgid(1000, 1000, 1000) || setresuid(1000, 1000, 1000)) { printf("FAIL becoming 1000: %s\n", strerror(errno)); _exit(1); }
		if (unshare(CLONE_NEWUSER)) { printf("FAIL unshare: %s\n", strerror(errno)); _exit(1); }
		_exit(child(pp[0]));
	}
	close(pp[0]);
	usleep(200000);
	if (put(p, "uid_map", "0 1000 2\n") || put(p, "gid_map", "0 1000 2\n")) FAIL("writing the maps: %s", strerror(errno));
	if (write(pp[1], "g", 1) != 1) return 1;
	int stt;
	waitpid(p, &stt, 0);
	if (!WIFEXITED(stt) || WEXITSTATUS(stt)) fails++;
	struct stat st;
	if (stat(F, &st)) FAIL("the file is gone");
	else if (st.st_uid != 1000 || st.st_gid != 1000) FAIL("after chown(0, 0) in the namespace the file is %u:%u, want 1000:1000", st.st_uid, st.st_gid);
	unlink(F);
	rmdir(D);
	if (fails) return 1;
	puts("OK");
	return 0;
}
