/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Every refusal of a session's call is recorded, not only the gate's: a write
 * to the read-only view (EROFS) as rule=fs, a connect with no network
 * (ENETUNREACH) as rule=net, beside rule=gate. Only the gate's were in
 * /proc/asess/ID/denied, so a watcher saw an agent's mount but not its attempt
 * to write /etc or to reach the network. Root only. Prints OK. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include "asess_test.h"

int main(void)
{
	long sfd = sess_create("/", UID, NULL, 0, 0);
	if (sfd < 0) { printf("FAIL create: errno %d\n", errno); return 1; }
	struct asess_info info;
	memset(&info, 0, sizeof info);
	if (asess(ASESS_INFO, (int)sfd, &info, sizeof info) != 0) { puts("FAIL info"); return 1; }
	pid_t c = (pid_t)sess_must_spawn(sfd);
	if (c == 0) {
		open("/etc/asess-refusal-test", O_WRONLY | O_CREAT, 0644);     /* EROFS */
		int s = socket(AF_INET, SOCK_STREAM, 0);
		struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(80) };
		a.sin_addr.s_addr = htonl(0x01010101);
		connect(s, (struct sockaddr *)&a, sizeof a);                  /* ENETUNREACH */
		syscall(SYS_reboot, 0, 0, 0, 0);                               /* the gate */
		sleep(2);
		_exit(0);
	}
	sleep(1);
	char path[64], buf[2048] = {0};
	snprintf(path, sizeof path, "/proc/asess/%llu/denied", info.id);
	int fd = open(path, O_RDONLY);
	if (fd < 0) { printf("FAIL open %s\n", path); return 1; }
	if (read(fd, buf, sizeof buf - 1) < 0) buf[0] = 0;
	close(fd);
	sess_reap(c);
	const char *bad = !strstr(buf, "rule=fs") ? "no rule=fs for the write to /etc"
	                : !strstr(buf, "rule=net") ? "no rule=net for the connect"
	                : !strstr(buf, "rule=gate") ? "no rule=gate for reboot" : NULL;
	if (bad) { printf("FAIL %s:\n%s", bad, buf); return 1; }
	return finish();
}
