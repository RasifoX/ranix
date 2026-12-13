/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * The mqueue file system, as Linux's: mounting it is a real mount (in
 * mountinfo, as systemd checks for /dev/mqueue), a queue made by mq_open is a
 * file in it, reading the file gives "QSIZE:<bytes queued> ...", and removing
 * the file is mq_unlink. Root. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
	int bad = 0;
	const char *mp = "/tmp/mqfs";
	mkdir(mp, 0755);
	if (mount("mqueue", mp, "mqueue", 0, NULL)) { printf("FAIL mount mqueue: %s\nFAIL\n", strerror(errno)); return 1; }
	char line[512]; int seen = 0;
	FILE *mi = fopen("/proc/self/mountinfo", "r");
	while (mi && fgets(line, sizeof line, mi)) if (strstr(line, " /tmp/mqfs ") && strstr(line, " - mqueue ")) seen = 1;
	if (mi) fclose(mi);
	if (!seen) { printf("FAIL the mount is not in mountinfo\n"); bad = 1; }
	mq_unlink("/rx_mqfs");
	struct mq_attr a = { .mq_maxmsg = 4, .mq_msgsize = 64 };
	mqd_t q = mq_open("/rx_mqfs", O_CREAT | O_RDWR, 0640, &a);
	if (q == (mqd_t)-1) { printf("FAIL mq_open: %s\n", strerror(errno)); bad = 1; }
	else {
		if (mq_send(q, "hello", 5, 1)) { printf("FAIL mq_send\n"); bad = 1; }
		struct stat st;
		if (stat("/tmp/mqfs/rx_mqfs", &st)) { printf("FAIL the queue is not a file in the mount\n"); bad = 1; }
		else if ((st.st_mode & 0777) != 0640 || !S_ISREG(st.st_mode)) { printf("FAIL mode 0%o\n", st.st_mode); bad = 1; }
		int fd = open("/tmp/mqfs/rx_mqfs", O_RDONLY);
		char b[128] = {0};
		if (fd < 0 || read(fd, b, sizeof b - 1) <= 0) { printf("FAIL read the queue file\n"); bad = 1; }
		else if (strncmp(b, "QSIZE:5 ", 8) != 0) { printf("FAIL queue file reads '%s'\n", b); bad = 1; }
		if (fd >= 0) close(fd);
		if (unlink("/tmp/mqfs/rx_mqfs")) { printf("FAIL unlink: %s\n", strerror(errno)); bad = 1; }
		if (mq_open("/rx_mqfs", O_RDWR) != (mqd_t)-1 || errno != ENOENT) { printf("FAIL the name stayed after unlink\n"); bad = 1; }
		mq_close(q);
	}
	umount(mp);
	rmdir(mp);
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
