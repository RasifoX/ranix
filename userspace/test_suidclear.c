/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A change of a file's contents by a task without CAP_FSETID drops S_ISUID and
 * S_ISGID (group execute set), as Linux file_remove_privs: write, pwrite,
 * ftruncate, truncate, fallocate and an open with O_TRUNC.
 * As nobody, on its own 06775 file in /tmp (group-writable, so the bits can be
 * checked after each call). A 02764 file (set-group-ID without group execute,
 * the mandatory-locking mark) keeps S_ISGID for a member of its group, as
 * Linux. Root (CAP_FSETID) keeps both bits: the control.
 * Run as root. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

#define F "/tmp/suidclear-f"

static int failed;

static void fail(const char *what, long r)
{
	printf("FAIL: %s: r=%ld errno=%d (%s)\n", what, r, errno, strerror(errno));
	fflush(stdout);
	failed = 1;
}

static void prep(mode_t m)
{
	unlink(F);
	int fd = open(F, O_CREAT | O_WRONLY | O_TRUNC, 0700);
	if (fd < 0 || write(fd, "#!/bin/sh\n", 10) != 10) fail("create", fd);
	if (fd >= 0) close(fd);
	if (chmod(F, m)) fail("chmod", -1);
}

static mode_t mode_of(void)
{
	struct stat st;
	return stat(F, &st) ? (mode_t)-1 : st.st_mode & 07777;
}

/* after what, the mode must be want */
static void expect(const char *what, mode_t want)
{
	mode_t m = mode_of();
	if (m != want) { errno = 0; printf("FAIL: %s: mode %04o, want %04o\n", what, (unsigned)m, (unsigned)want); failed = 1; }
}

static void as_nobody(void)
{
	if (setgroups(0, NULL) || setgid(65534) || setuid(65534)) { fail("drop to nobody", -1); return; }
	int fd;
	prep(06775);
	expect("chmod 06775 by the owner", 06775);
	fd = open(F, O_WRONLY | O_APPEND);
	if (fd < 0 || write(fd, "x", 1) != 1) fail("write", fd);
	if (fd >= 0) close(fd);
	expect("write", 0775);

	prep(06775);
	fd = open(F, O_WRONLY);
	if (fd < 0 || write(fd, "", 0) != 0) fail("write of 0 bytes", fd);
	if (fd >= 0) close(fd);
	expect("write of 0 bytes (nothing written: bits stay)", 06775);

	prep(06775);
	fd = open(F, O_WRONLY);
	if (fd < 0 || pwrite(fd, "y", 1, 3) != 1) fail("pwrite", fd);
	if (fd >= 0) close(fd);
	expect("pwrite", 0775);

	prep(06775);
	fd = open(F, O_WRONLY);
	if (fd < 0 || ftruncate(fd, 100)) fail("ftruncate", fd);
	if (fd >= 0) close(fd);
	expect("ftruncate", 0775);

	prep(06775);
	if (truncate(F, 50)) fail("truncate", -1);
	expect("truncate", 0775);

	prep(06775);
	fd = open(F, O_WRONLY | O_TRUNC);
	if (fd < 0) fail("open O_TRUNC", fd); else close(fd);
	expect("open O_TRUNC", 0775);

	prep(06775);
	fd = open(F, O_WRONLY);
	if (fd < 0) fail("open for fallocate", fd);
	else if (fallocate(fd, 0, 0, 8192) == 0) expect("fallocate", 0775);
	else if (errno != EOPNOTSUPP) fail("fallocate", -1);
	if (fd >= 0) close(fd);

	/* the mandatory-locking mark stays for a member of the file's group */
	prep(02764);
	fd = open(F, O_WRONLY | O_APPEND);
	if (fd < 0 || write(fd, "x", 1) != 1) fail("write 02764", fd);
	if (fd >= 0) close(fd);
	expect("write to 02764 by a group member", 02764);
	unlink(F);
}

int main(void)
{
	pid_t pid = fork();
	if (pid == 0) { as_nobody(); _exit(failed); }
	int st;
	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st)) failed = 1;
	/* control: root keeps the bits */
	prep(06755);
	int fd = open(F, O_WRONLY | O_APPEND);
	if (fd < 0 || write(fd, "x", 1) != 1) fail("root write", fd);
	if (fd >= 0) close(fd);
	expect("root's write", 06755);
	fd = open(F, O_WRONLY);
	if (fd < 0 || ftruncate(fd, 10)) fail("root ftruncate", fd);
	if (fd >= 0) close(fd);
	expect("root's ftruncate", 06755);
	unlink(F);
	puts(failed ? "FAIL" : "OK");
	return failed;
}
