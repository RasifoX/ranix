/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * tmpfs "size=N%" is that share of RAM, as Linux's tmpfs reads it. systemd
 * mounts /run with "size=20%" (Debian /tmp "size=50%"); read as 20 bytes, /run
 * could hold no file data and journald stopped with "Failed to map main
 * seqnum file: No space left on device". Needs root. Prints FAIL lines, then
 * OK or FAIL. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysinfo.h>

static int bad;
#define FAIL(...) do { printf("FAIL "); printf(__VA_ARGS__); printf("\n"); bad = 1; } while (0)

static void one(const char *dir, const char *opt, int pct)
{
	if (mount("tmpfs", dir, "tmpfs", 0, opt) < 0) { FAIL("mount %s: %s", opt, strerror(errno)); return; }
	struct statfs s;
	struct sysinfo si;
	if (statfs(dir, &s) < 0 || sysinfo(&si) < 0) { FAIL("statfs/sysinfo: %s", strerror(errno)); umount(dir); return; }
	unsigned long long size = (unsigned long long)s.f_blocks * (unsigned long long)s.f_bsize;
	unsigned long long ram = (unsigned long long)si.totalram * si.mem_unit;
	unsigned long long want = ram / 100 * (unsigned long long)pct;
	/* rounding to pages, and RAM counted a little differently: within 2% */
	if (size + ram / 50 < want || size > want + ram / 50)
		FAIL("%s: %llu bytes, want about %llu (%d%% of %llu)", opt, size, want, pct, ram);
	char path[128];
	snprintf(path, sizeof path, "%s/f", dir);
	int fd = open(path, O_RDWR | O_CREAT, 0644);
	static char blk[65536];
	memset(blk, 'x', sizeof blk);
	if (fd < 0 || write(fd, blk, sizeof blk) != (ssize_t)sizeof blk)
		FAIL("%s: writing 64 KiB: %s", opt, strerror(errno));
	if (fd >= 0) close(fd);
	unlink(path);
	if (umount(dir) < 0) FAIL("umount: %s", strerror(errno));
}

int main(void)
{
	char dir[] = "/tmp/tmpfspct.XXXXXX";
	if (!mkdtemp(dir)) { printf("FAIL mkdtemp: %s\nFAIL\n", strerror(errno)); return 1; }
	one(dir, "mode=0755,size=20%,nr_inodes=800k", 20);
	one(dir, "size=5%", 5);
	rmdir(dir);
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
