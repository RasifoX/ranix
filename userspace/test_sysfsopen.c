/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A sysfs file opens only for what its mode has a bit for, for root too: a file
 * of mode 0444 refuses a write open and one of mode 0200 a read open with EACCES,
 * as Linux. Ranix opened them and failed the first write with EINVAL, so a tool
 * that asks by opening ("can this be set here?") was told yes. O_PATH, and the
 * accesses the mode does have, are not refused. Root only. Prints OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int bad;

static void want(const char *path, int flags, const char *how, int err)
{
	int fd = open(path, flags);
	int got = fd < 0 ? errno : 0;
	if (fd >= 0) close(fd);
	if (got == err) return;
	printf("FAIL %s for %s: %s, want %s\n", path, how, got ? strerror(got) : "opened", err ? strerror(err) : "opened");
	bad = 1;
}

int main(void)
{
	static const char ro[] = "/sys/kernel/uevent_seqnum", rw[] = "/sys/class/net/lo/uevent", wo[] = "/sys/block/zram0/reset";
	struct stat st;
	want(ro, O_RDONLY, "reading", 0);
	want(ro, O_WRONLY, "writing", EACCES);
	want(ro, O_RDWR, "both", EACCES);
	want(ro, O_WRONLY | O_CREAT | O_TRUNC, "a shell's >", EACCES);
	want(ro, O_PATH, "O_PATH", 0);
	want(rw, O_RDONLY, "reading", 0);
	want(rw, O_WRONLY, "writing", 0);
	want(rw, O_RDWR, "both", 0);
	if (!stat(wo, &st)) {
		want(wo, O_RDONLY, "reading", EACCES);
		want(wo, O_RDWR, "both", EACCES);
		want(wo, O_WRONLY, "writing", 0);
	}
	if (!bad) puts("OK");
	return bad;
}
