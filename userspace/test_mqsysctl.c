// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* /proc/sys/fs/mqueue, as Linux: queues_max 256, msg_max 10, msgsize_max 8192,
 * msg_default 10, msgsize_default 8192 to start, and mq_open keeps to them: a
 * queue past msg_max is EINVAL for a user, and with "root" (it writes the
 * files) queues_max 1 makes a user's second queue ENOSPC. Ranix had no such
 * files (LTP mq_open01 broke). OK. */
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static long get(const char *n)
{
	char p[96]; long v = -1;
	snprintf(p, sizeof p, "/proc/sys/fs/mqueue/%s", n);
	FILE *f = fopen(p, "r");
	if (!f || fscanf(f, "%ld", &v) != 1) v = -1;
	if (f) fclose(f);
	return v;
}

static int put(const char *n, long v)
{
	char p[96];
	snprintf(p, sizeof p, "/proc/sys/fs/mqueue/%s", n);
	FILE *f = fopen(p, "w");
	if (!f) return -1;
	int r = fprintf(f, "%ld\n", v) > 0 && fclose(f) == 0 ? 0 : -1;
	return r;
}

int main(int argc, char **argv)
{
	const char *names[5] = { "queues_max", "msg_max", "msgsize_max", "msg_default", "msgsize_default" };
	const long want[5] = { 256, 10, 8192, 10, 8192 };
	for (int i = 0; i < 5; i++)
		if (get(names[i]) != want[i]) FAIL("%s is %ld, want %ld", names[i], get(names[i]), want[i]);
	/* an open that fails for want of a descriptor leaves no queue behind */
	struct rlimit old, none = { 0, 0 };
	getrlimit(RLIMIT_NOFILE, &old);
	none.rlim_max = old.rlim_max;
	setrlimit(RLIMIT_NOFILE, &none);
	int e = mq_open("/rxmqs-emfile", O_CREAT | O_RDWR, 0600, NULL) == (mqd_t)-1 ? errno : 0;
	setrlimit(RLIMIT_NOFILE, &old);
	if (e != EMFILE) FAIL("open with no descriptor free: errno %d, want EMFILE", e);
	if (mq_unlink("/rxmqs-emfile") != -1 || errno != ENOENT) FAIL("the EMFILE open left its queue behind");
	if (argc > 1 && !strcmp(argv[1], "root")) {
		if (put("queues_max", 1)) FAIL("writing queues_max: errno %d", errno);
		if (put("msg_max", 0) == 0) { put("msg_max", 10); FAIL("msg_max 0 accepted"); }
		pid_t c = fork();
		if (c == 0) {
			if (setuid(65534)) _exit(9);
			struct mq_attr big = { .mq_maxmsg = 11, .mq_msgsize = 64 };
			if (mq_open("/rxmqs-big", O_CREAT | O_RDWR, 0600, &big) != (mqd_t)-1 || errno != EINVAL) _exit(2);
			mqd_t a = mq_open("/rxmqs-a", O_CREAT | O_RDWR, 0600, NULL);
			if (a == (mqd_t)-1) _exit(3);
			int e = mq_open("/rxmqs-b", O_CREAT | O_RDWR, 0600, NULL) == (mqd_t)-1 && errno == ENOSPC ? 0 : 4;
			mq_unlink("/rxmqs-a"); mq_unlink("/rxmqs-b");
			_exit(e);
		}
		int st;
		waitpid(c, &st, 0);
		put("queues_max", 256);
		if (!WIFEXITED(st) || WEXITSTATUS(st)) FAIL("as a user: case %d", WIFEXITED(st) ? WEXITSTATUS(st) : -1);
	}
	puts("OK");
	return 0;
}
