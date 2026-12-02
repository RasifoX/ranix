// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* chown and the set-ID bits, as Linux's chown_common: a directory keeps its
 * set-group-ID bit (so a setgid directory chowned to a group still hands that
 * group to what is made in it, LTP mkdir02); another file loses set-user-ID
 * and loses set-group-ID only with group execute set (02700 is a mandatory
 * locking mark and stays for root: chown02, fchown02). Ranix cleared both
 * bits on every chown. Root only (it chowns and changes ids); in a fresh
 * directory under /tmp. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static mode_t mode_of(const char *p) { struct stat st; return stat(p, &st) ? (mode_t)-1 : st.st_mode & 07777; }

static int chown_keeps(const char *dir, const char *name, mode_t mode, mode_t want)
{
	char p[128];
	snprintf(p, sizeof p, "%s/%s", dir, name);
	int fd = open(p, O_CREAT | O_WRONLY, 0600);
	if (fd < 0) return -1;
	close(fd);
	if (chmod(p, mode) || chown(p, 0, 0)) return -1;
	mode_t m = mode_of(p);
	unlink(p);
	if (m != want) { printf("FAIL %s: %o after chown, want %o\n", name, m, want); return 1; }
	return 0;
}

int main(void)
{
	if (geteuid() != 0) { puts("OK"); return 0; }
	umask(0);
	char dir[] = "/tmp/chownsgid.XXXXXX", sub[128], made[160];
	if (!mkdtemp(dir) || chmod(dir, 0711)) FAIL("mkdtemp");   /* the child must pass through */
	snprintf(sub, sizeof sub, "%s/sgid", dir);
	if (mkdir(sub, 0777) || chmod(sub, 02777) || chown(sub, 0, 8)) FAIL("setup: errno %d", errno);
	if (mode_of(sub) != 02777) FAIL("a directory lost its set-group-ID bit to chown: %o", mode_of(sub));
	int r = 0;
	if ((r = chown_keeps(dir, "lock", 02700, 02700)) || (r = chown_keeps(dir, "gx", 02750, 0750)) ||
	    (r = chown_keeps(dir, "suid", 04755, 0755)) || (r = chown_keeps(dir, "both", 06755, 0755)))
		return r < 0 ? (puts("FAIL setup of a file"), 1) : 1;
	/* what someone outside group 8 makes there is the directory's group's */
	snprintf(made, sizeof made, "%s/d", sub);
	pid_t c = fork();
	if (c == 0) {
		if (setgid(65534) || setuid(65534)) _exit(2);
		_exit(mkdir(made, 0777) ? 3 : 0);
	}
	int st;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) FAIL("child mkdir: status %d", WEXITSTATUS(st));
	struct stat s;
	if (stat(made, &s)) FAIL("stat");
	if (s.st_gid != 8 || !(s.st_mode & S_ISGID)) FAIL("made in a setgid directory: gid %d mode %o", (int)s.st_gid, s.st_mode & 07777);
	rmdir(made);
	rmdir(sub);
	rmdir(dir);
	puts("OK");
	return 0;
}
