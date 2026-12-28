/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* named pipes (FIFO): mkfifo creates an S_IFIFO node; open() blocks until both
 * a reader and a writer are present (rendezvous), then data flows like a pipe.
 * Used by shells and assorted IPC. A reader that opened without waiting hears of a
 * hangup only once a writer came and went: crun's container waits for its start so. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/select.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

#define FIFO "/tmp/myfifo"

/* what poll and select say of r without waiting: poll's events, 0x1000 select's */
static int ready(int r)
{
	struct pollfd p = { r, POLLIN, 0 };
	struct timeval now = { 0, 0 };
	fd_set s;
	FD_ZERO(&s);
	FD_SET(r, &s);
	poll(&p, 1, 0);
	return p.revents | (select(r + 1, &s, NULL, NULL, &now) == 1 ? 0x1000 : 0);
}

static int no_wait(void)
{
	char c;
	int bad = 0, r = open(FIFO, O_RDONLY | O_NONBLOCK);
#define IS(what, want) do { int g = ready(r); if (g != (want)) { printf("fifo-fail %s: %x\n", what, g); bad = 1; } } while (0)
	IS("no writer yet", 0);
	if (read(r, &c, 1) != 0) { printf("fifo-fail read with no writer yet\n"); bad = 1; }
	int w = open(FIFO, O_WRONLY);
	IS("a writer", 0);
	if (write(w, "x", 1) != 1) bad = 1;
	IS("data", POLLIN | 0x1000);
	close(w);
	IS("data, writer gone", POLLIN | POLLHUP | 0x1000);
	if (read(r, &c, 1) != 1) bad = 1;
	IS("writer gone", POLLHUP | 0x1000);
	int r1 = r;
	r = open(FIFO, O_RDONLY | O_NONBLOCK);
	IS("a new reader", 0);
	close(r);
	r = r1;
	w = open(FIFO, O_WRONLY);
	IS("a writer again", 0);
	close(w);
	IS("gone again", POLLHUP | 0x1000);
	close(r);
	return bad;
}

int main(void)
{
	unlink(FIFO);
	if (mkfifo(FIFO, 0666) != 0) { printf("fifo-fail mkfifo\n"); return 0; }

	struct stat s;
	if (stat(FIFO, &s) != 0 || !S_ISFIFO(s.st_mode)) { printf("fifo-fail stat\n"); return 0; }

	if (no_wait()) return 0;

	pid_t pid = fork();
	if (pid == 0) {
		int w = open(FIFO, O_WRONLY);          /* blocks until reader present */
		if (w < 0) _exit(2);
		if (write(w, "hello fifo", 10) != 10) _exit(3);
		close(w);
		_exit(0);
	}

	int r = open(FIFO, O_RDONLY);              /* blocks until writer present */
	if (r < 0) { printf("fifo-fail open-rd\n"); return 0; }
	char buf[16] = {0};
	ssize_t n = read(r, buf, sizeof(buf));
	close(r);
	if (n != 10 || memcmp(buf, "hello fifo", 10) != 0) { printf("fifo-fail data n=%zd [%s]\n", n, buf); return 0; }

	int st; waitpid(pid, &st, 0);
	printf("%s\n", (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? "OK" : "fifo-fail child");
	return 0;
}
