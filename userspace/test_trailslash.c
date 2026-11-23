/* SPDX-License-Identifier: EUPL-1.2 */
/* A trailing slash names a directory, as in Linux: open("new/", O_CREAT) is
 * EISDIR and makes nothing; "file/" is ENOTDIR for open and stat; "dir/" works
 * (CPython's test_shutil.test_copyfile_nonexistent_dir). Prints OK. */
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

int main(void)
{
	mkdir("/tmp/ts_d", 0755);
	unlink("/tmp/ts_d/new");
	int fd = open("/tmp/ts_d/new/", O_CREAT | O_WRONLY, 0644);
	if (fd >= 0 || errno != EISDIR) { printf("FAIL: open(new/, O_CREAT) fd %d errno %d, want EISDIR\n", fd, errno); return 1; }
	struct stat st;
	if (lstat("/tmp/ts_d/new", &st) == 0) { printf("FAIL: open(new/, O_CREAT) made a file\n"); return 1; }

	fd = open("/tmp/ts_d/file", O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (fd < 0) { printf("FAIL: make file\n"); return 1; }
	close(fd);
	fd = open("/tmp/ts_d/file/", O_RDONLY);
	if (fd >= 0 || errno != ENOTDIR) { printf("FAIL: open(file/) fd %d errno %d, want ENOTDIR\n", fd, errno); return 1; }
	if (stat("/tmp/ts_d/file/", &st) == 0 || errno != ENOTDIR) { printf("FAIL: stat(file/) errno %d, want ENOTDIR\n", errno); return 1; }
	if (stat("/tmp/ts_d/", &st) != 0 || !S_ISDIR(st.st_mode)) { printf("FAIL: stat(dir/)\n"); return 1; }
	fd = open("/tmp/ts_d/", O_RDONLY | O_DIRECTORY);
	if (fd < 0) { printf("FAIL: open(dir/)\n"); return 1; }
	close(fd);
	printf("OK\n");
	return 0;
}
