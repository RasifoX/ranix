// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* chmod, chown and utimes of a FIFO and a socket stay, as for a file. On ext2
 * the change reached only an in-core copy of such a node and the next lookup
 * read the disk again: Fjord's control socket, chmod'ed 0666 under an ext2 test
 * root, stat'ed 0755. Usage: test_nodeattr DIR [DEV MNT] (DIR on ext2; with DEV
 * and MNT, MNT is unmounted and mounted again and the modes checked once more). */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

/* in a child of its own: a lookup of its own, not this process's last copy */
static int mode_of(const char *p)
{
	int fd[2];
	if (pipe(fd)) return -1;
	pid_t c = fork();
	if (c == 0) {
		struct stat st;
		int m = stat(p, &st) ? -1 : (int)(st.st_mode & 07777);
		if (write(fd[1], &m, sizeof m) != sizeof m) _exit(1);
		_exit(0);
	}
	int m = -1;
	close(fd[1]);
	if (read(fd[0], &m, sizeof m) != sizeof m) m = -1;
	close(fd[0]);
	waitpid(c, NULL, 0);
	return m;
}

static int chmod_child(const char *p, mode_t m)
{
	pid_t c = fork();
	if (c == 0) _exit(chmod(p, m) ? 1 : 0);
	int st = 1;
	waitpid(c, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

int main(int argc, char **argv)
{
	if (argc < 2) { puts("FAIL usage"); return 1; }
	char fifo[256], sock[256];
	snprintf(fifo, sizeof fifo, "%s/nodeattr-fifo", argv[1]);
	snprintf(sock, sizeof sock, "%s/nodeattr-sock", argv[1]);
	unlink(fifo); unlink(sock);
	if (mkfifo(fifo, 0640)) { printf("FAIL mkfifo errno %d\n", errno); return 1; }
	int s = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	strncpy(a.sun_path, sock, sizeof a.sun_path - 1);
	if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a)) { printf("FAIL bind errno %d\n", errno); return 1; }
	if (chmod_child(fifo, 0606) || chmod_child(sock, 0666)) { puts("FAIL chmod"); return 1; }
	if (mode_of(fifo) != 0606 || mode_of(sock) != 0666) {
		printf("FAIL after chmod: fifo %o, socket %o\n", mode_of(fifo), mode_of(sock));
		return 1;
	}
	close(s);
	if (argc >= 4) {
		sync();
		if (umount(argv[3]) || mount(argv[2], argv[3], "ext2", 0, NULL)) { printf("FAIL remount errno %d\n", errno); return 1; }
		if (mode_of(fifo) != 0606 || mode_of(sock) != 0666) {
			printf("FAIL after remount: fifo %o, socket %o\n", mode_of(fifo), mode_of(sock));
			return 1;
		}
	}
	unlink(fifo); unlink(sock);
	puts("OK");
	return 0;
}
