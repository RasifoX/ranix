/* SPDX-License-Identifier: EUPL-1.2 */
/* O_PATH, as Linux has it: a descriptor that names a file without opening it.
 * Needs no read or write permission on the file (only search on the way), so a
 * user gets one for a mode-000 file; it reads, writes, seeks, maps and lists
 * nothing (EBADF), but fstat, fchdir, fcntl(F_GETFL), dup and use as the
 * directory of an *at call work; with O_NOFOLLOW a symlink itself is named.
 * Prints OK. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/wait.h>

static int fail(const char *what) { printf("FAIL: %s (%s)\n", what, strerror(errno)); return 1; }

static int as_user(void)
{
	char b[4];
	if (setgid(65534) || setuid(65534)) return fail("drop to nobody");
	int fd = open("/tmp/opath_d/secret", O_PATH);
	if (fd < 0) return fail("O_PATH of a mode-000 file");
	if (read(fd, b, 1) != -1 || errno != EBADF) return fail("read on O_PATH not EBADF");
	if (write(fd, "x", 1) != -1 || errno != EBADF) return fail("write on O_PATH not EBADF");
	if (lseek(fd, 0, SEEK_SET) != -1 || errno != EBADF) return fail("lseek on O_PATH not EBADF");
	if (mmap(0, 4096, PROT_READ, MAP_PRIVATE, fd, 0) != MAP_FAILED || errno != EBADF)
		return fail("mmap on O_PATH not EBADF");
	struct stat st;
	if (fstat(fd, &st) || st.st_size != 5) return fail("fstat on O_PATH");
	int fl = fcntl(fd, F_GETFL);
	if (fl < 0 || !(fl & O_PATH)) return fail("F_GETFL without O_PATH");
	int d2 = dup(fd);
	if (d2 < 0) return fail("dup of O_PATH");
	close(d2);
	if (open("/tmp/opath_d/secret", O_RDONLY) != -1 || errno != EACCES) return fail("plain open allowed");
	return 0;
}

int main(void)
{
	mkdir("/tmp/opath_d", 0755);
	int w = open("/tmp/opath_d/secret", O_CREAT | O_TRUNC | O_WRONLY, 0000);
	if (w < 0 || write(w, "hello", 5) != 5) return fail("make secret");
	close(w);
	chmod("/tmp/opath_d/secret", 0000);
	w = open("/tmp/opath_d/pub", O_CREAT | O_TRUNC | O_WRONLY, 0644);
	if (w < 0 || write(w, "pub", 3) != 3) return fail("make pub");
	close(w);
	unlink("/tmp/opath_d/link");
	if (symlink("pub", "/tmp/opath_d/link")) return fail("symlink");

	/* directory O_PATH as the base of openat, and fchdir to it */
	int dfd = open("/tmp/opath_d", O_PATH | O_DIRECTORY);
	if (dfd < 0) return fail("O_PATH directory");
	int f = openat(dfd, "pub", O_RDONLY);
	char b[4] = {0};
	if (f < 0 || read(f, b, 3) != 3 || memcmp(b, "pub", 3)) return fail("openat via O_PATH dirfd");
	close(f);
	char cwd[256];
	if (!getcwd(cwd, sizeof cwd)) return fail("getcwd");
	if (fchdir(dfd) || access("pub", F_OK)) return fail("fchdir to O_PATH dir");
	if (chdir(cwd)) return fail("chdir back");

	/* O_PATH | O_NOFOLLOW names the symlink itself */
	int lfd = open("/tmp/opath_d/link", O_PATH | O_NOFOLLOW);
	struct stat st;
	if (lfd < 0 || fstat(lfd, &st) || !S_ISLNK(st.st_mode)) return fail("O_PATH|O_NOFOLLOW symlink");

	pid_t pid = fork();
	if (pid == 0) _exit(as_user());
	int status = 0;
	waitpid(pid, &status, 0);
	if (!WIFEXITED(status) || WEXITSTATUS(status)) return 1;
	printf("OK\n");
	return 0;
}
