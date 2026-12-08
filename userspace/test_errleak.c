/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Error paths must give back what they took. A failing system call often
 * returns from the middle of its work, after a file, a buffer or an inode was
 * made: a /proc walk that did not end in an open leaked its inode on every
 * such call (fuzz found it, c1424). Here each group of failing calls (and a
 * few that succeed and are undone) runs 1000 times and the kernel's live
 * kmalloc count (/proc/vmstat kmalloc_live) must come back to where it was,
 * group by group, so a FAIL names the group that leaks. Open fds are counted
 * too (/proc/self/fd). Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <netinet/in.h>
#include <unistd.h>

#define ROUNDS 1000
static int fails;
static char dir[64];

static long live(void)
{
	FILE *f = fopen("/proc/vmstat", "r");
	char line[160];
	long r = -1;
	if (!f) return -1;
	while (fgets(line, sizeof line, f))
		if (!strncmp(line, "kmalloc_live ", 13)) r = atol(line + 13);
	fclose(f);
	return r;
}

static int nfds(void)
{
	DIR *d = opendir("/proc/self/fd");
	int n = 0;
	if (!d) return -1;
	while (readdir(d)) n++;
	closedir(d);
	return n;
}

static void g_open(void)
{
	char p[128];
	snprintf(p, sizeof p, "%s/exists", dir);
	(void)!open(p, O_CREAT | O_EXCL | O_WRONLY, 0600);        /* EEXIST */
	(void)!open("/nonexistent/x", O_RDONLY);                  /* ENOENT */
	(void)!open(dir, O_WRONLY);                               /* EISDIR */
	snprintf(p, sizeof p, "%s/exists/x", dir);
	(void)!open(p, O_RDONLY);                                 /* ENOTDIR */
	(void)!open("/proc/self/status", O_RDONLY | O_DIRECTORY); /* ENOTDIR on /proc */
	(void)!openat(12345, "x", O_RDONLY);                      /* EBADF */
	(void)!open((char *)1, O_RDONLY);                         /* EFAULT */
	int fd = open(p, O_RDONLY | O_CREAT, 0600);               /* ENOTDIR with O_CREAT */
	if (fd >= 0) close(fd);
}

static void g_fs(void)
{
	char p[128], q[128];
	struct stat st;
	snprintf(p, sizeof p, "%s/exists", dir);
	snprintf(q, sizeof q, "%s/sub", dir);
	(void)!mkdir(p, 0700);                  /* EEXIST */
	(void)!rmdir(p);                        /* ENOTDIR */
	(void)!rmdir(dir);                      /* ENOTEMPTY */
	(void)!unlink(q);                       /* EISDIR / EPERM */
	(void)!rename(q, p);                    /* ENOTDIR */
	(void)!rename(dir, q);                  /* EINVAL: into itself */
	(void)!link(q, "/tmp/x-link");          /* EPERM: a directory */
	(void)!symlink("x", p);                 /* EEXIST */
	(void)!readlink(p, q, 0);               /* EINVAL */
	(void)!truncate(q, 0);                  /* EISDIR */
	(void)!stat("/nonexistent/a/b", &st);
	(void)!setxattr(p, "user.x", "v", 1, XATTR_REPLACE);   /* ENODATA */
	(void)!getxattr(p, "user.none", q, sizeof q);
	(void)!chdir(p);                        /* ENOTDIR */
}

static void g_fd(void)
{
	int fds[2];
	(void)!dup3(0, 0, 0);                   /* EINVAL */
	(void)!dup2(12345, 3);                  /* EBADF */
	(void)!fcntl(12345, F_GETFL);
	(void)!pipe2(fds, 0x7fff0000);          /* EINVAL flags */
	if (pipe(fds) == 0) {
		(void)!write(fds[0], "x", 1);       /* EBADF: read end */
		close(fds[1]);
		char c;
		(void)!read(fds[0], &c, 1);         /* EOF */
		close(fds[0]);
	}
	(void)!eventfd(0, 0x7fff0000);
	int e = epoll_create1(0);
	if (e >= 0) {
		struct epoll_event ev = { .events = EPOLLIN };
		(void)!epoll_ctl(e, EPOLL_CTL_ADD, e, &ev);       /* EINVAL: itself */
		(void)!epoll_ctl(e, EPOLL_CTL_DEL, 0, &ev);       /* ENOENT */
		(void)!epoll_ctl(e, EPOLL_CTL_ADD, 12345, &ev);   /* EBADF */
		close(e);
	}
	int t = timerfd_create(CLOCK_MONOTONIC, 0);
	if (t >= 0) {
		struct itimerspec its = { .it_value = { .tv_nsec = 2000000000L } };
		(void)!timerfd_settime(t, 0, &its, NULL);         /* EINVAL nsec */
		close(t);
	}
	int in = inotify_init1(0);
	if (in >= 0) {
		(void)!inotify_add_watch(in, "/nonexistent", IN_ALL_EVENTS);
		(void)!inotify_add_watch(in, dir, 0);             /* EINVAL: no events */
		(void)!inotify_rm_watch(in, 999);
		close(in);
	}
	(void)!syscall(SYS_memfd_create, "x/y", 0x7fff0000);
}

static void g_sock(void)
{
	int s = socket(AF_UNIX, SOCK_STREAM, 0);
	if (s >= 0) {
		struct sockaddr_un a = { .sun_family = AF_UNIX };
		strcpy(a.sun_path, "/nonexistent/sock");
		(void)!connect(s, (struct sockaddr *)&a, sizeof a);   /* ENOENT */
		(void)!bind(s, (struct sockaddr *)&a, sizeof a);      /* ENOENT */
		(void)!accept(s, NULL, NULL);                         /* EINVAL: not listening */
		close(s);
	}
	(void)!socket(12345, SOCK_STREAM, 0);                     /* EAFNOSUPPORT */
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0) {
		/* SCM_RIGHTS with one good fd and one bad one: refused, nothing kept */
		char cb[CMSG_SPACE(2 * sizeof(int))];
		memset(cb, 0, sizeof cb);
		struct iovec io = { .iov_base = "x", .iov_len = 1 };
		struct msghdr m = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb };
		struct cmsghdr *c = CMSG_FIRSTHDR(&m);
		c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(2 * sizeof(int));
		int two[2] = { sv[0], 12345 };
		memcpy(CMSG_DATA(c), two, sizeof two);
		(void)!sendmsg(sv[0], &m, 0);                         /* EBADF */
		/* and one sent and never received: freed with the socket */
		two[1] = sv[0];
		memcpy(CMSG_DATA(c), two, sizeof two);
		(void)!sendmsg(sv[0], &m, 0);
		close(sv[0]); close(sv[1]);
	}
	int t = socket(AF_INET, SOCK_STREAM, 0);
	if (t >= 0) {
		struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(1), .sin_addr = { htonl(0x7f000001) } };
		(void)!connect(t, (struct sockaddr *)&a, sizeof a);   /* ECONNREFUSED */
		close(t);
	}
}

static void g_mem(void)
{
	(void)!mmap(NULL, 4096, PROT_READ, MAP_SHARED, 12345, 0);           /* EBADF */
	(void)!mmap(NULL, 0, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);  /* EINVAL */
	(void)!mmap((void *)1, 4096, PROT_READ, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	void *p = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p != MAP_FAILED) {
		(void)!mprotect(p, 8192, 0x7f);                       /* EINVAL */
		(void)!mremap(p, 8192, 4096, 0x7f);                   /* EINVAL */
		(void)!madvise(p, 8192, 12345);
		munmap(p, 8192);
	}
}

static void g_proc(void)
{
	pid_t c = fork();
	if (c == 0) {
		char *argv[] = { "x", NULL };
		execve("/nonexistent", argv, argv);                   /* ENOENT */
		execve("/proc/self/status", argv, argv);              /* EACCES */
		execve(dir, argv, argv);                              /* EACCES: a directory */
		_exit(0);
	}
	if (c > 0) waitpid(c, NULL, 0);
	(void)!kill(999999, 0);                                   /* ESRCH */
	(void)!waitpid(-1, NULL, WNOHANG);                        /* ECHILD */
	(void)!sigaction(SIGKILL, &(struct sigaction){ .sa_handler = SIG_IGN }, NULL);
}

static void run(const char *name, void (*g)(void))
{
	for (int i = 0; i < 30; i++) g();           /* caches, pools */
	long b = live();
	int fb = nfds();
	for (int i = 0; i < ROUNDS; i++) g();
	long a = live();
	int fa = nfds();
	/* each group makes 5-15 blocks a round: a leak shows as thousands */
	if (a - b > 200) { printf("FAIL %s: kmalloc_live %ld -> %ld (+%ld) after %d rounds\n", name, b, a, a - b, ROUNDS); fails++; }
	if (fa != fb) { printf("FAIL %s: open fds %d -> %d\n", name, fb, fa); fails++; }
}

int main(void)
{
	if (live() < 0) { puts("FAIL no kmalloc_live in /proc/vmstat"); return 1; }
	snprintf(dir, sizeof dir, "/tmp/errleak.%d", (int)getpid());
	mkdir(dir, 0700);
	char p[128];
	snprintf(p, sizeof p, "%s/exists", dir); close(open(p, O_CREAT | O_WRONLY, 0600));
	snprintf(p, sizeof p, "%s/sub", dir); mkdir(p, 0700);
	run("open", g_open);
	run("fs", g_fs);
	run("fd", g_fd);
	run("sock", g_sock);
	run("mem", g_mem);
	run("proc", g_proc);
	snprintf(p, sizeof p, "%s/exists", dir); unlink(p);
	snprintf(p, sizeof p, "%s/sub", dir); rmdir(p);
	rmdir(dir);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
