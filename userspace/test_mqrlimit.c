// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* RLIMIT_MSGQUEUE caps the bytes a user's POSIX message queues may hold, as
 * Linux: a queue costs maxmsg * (msgsize + two kernel records of six longs),
 * charged to its creator's real uid until it is gone (unlinked and closed);
 * past the limit mq_open is EMFILE. A limit of exactly one queue's cost lets
 * it be made, one byte less does not. Ranix did not count. Run as root:
 * each case drops to nobody first. OK. */
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); return 1; } while (0)
#define COST(m, s) ((rlim_t)(m) * ((rlim_t)(s) + 2 * 6 * sizeof(long)))

static char n1[64], n2[64];

static mqd_t mk(const char *n, long maxmsg, long size)
{
	struct mq_attr a = { 0, maxmsg, size, 0 };
	return mq_open(n, O_CREAT | O_EXCL | O_RDWR, 0600, &a);
}

static int setup(rlim_t lim)
{
	struct rlimit r = { lim, lim };
	if (setrlimit(RLIMIT_MSGQUEUE, &r)) return -1;
	return setgid(65534) || setuid(65534) ? -1 : 0;
}

static int case_exact(void)
{
	if (setup(COST(10, 8192))) FAIL("setup");
	mqd_t q = mk(n1, 10, 8192);
	if (q == (mqd_t)-1) FAIL("a queue costing exactly the limit (%lu): %s", (unsigned long)COST(10, 8192), strerror(errno));
	mq_close(q); mq_unlink(n1);
	return 0;
}

static int case_short(void)
{
	if (setup(COST(10, 8192) - 1)) FAIL("setup");
	mqd_t q = mk(n1, 10, 8192);
	if (q != (mqd_t)-1) { mq_close(q); mq_unlink(n1); FAIL("a queue costing one byte past the limit was made"); }
	if (errno != EMFILE) FAIL("one byte past the limit gave %s, not EMFILE", strerror(errno));
	return 0;
}

static int case_release(void)
{
	if (setup(COST(10, 8192) + COST(10, 1024))) FAIL("setup");
	mqd_t a = mk(n1, 10, 8192), b = mk(n2, 10, 1024);
	if (a == (mqd_t)-1 || b == (mqd_t)-1) FAIL("two queues within the limit: %s", strerror(errno));
	mq_close(b); mq_unlink(n2);
	mq_unlink(n1);   /* still open: still charged */
	errno = 0;
	b = mk(n2, 10, 8192);
	if (b != (mqd_t)-1) { mq_close(b); mq_unlink(n2); mq_close(a); FAIL("an unlinked but open queue was no longer charged"); }
	if (errno != EMFILE) { mq_close(a); FAIL("over the limit gave %s, not EMFILE", strerror(errno)); }
	mq_close(a);    /* gone: its bytes come back */
	b = mk(n2, 10, 8192);
	if (b == (mqd_t)-1) FAIL("after the last close the bytes did not come back: %s", strerror(errno));
	mq_close(b); mq_unlink(n2);
	return 0;
}

static int run(int (*f)(void))
{
	pid_t p = fork();
	if (p == 0) { int r = f(); fflush(stdout); _exit(r); }
	int st;
	return waitpid(p, &st, 0) == p && WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

int main(void)
{
	if (getuid() != 0) FAIL("needs root (drops to nobody)");
	snprintf(n1, sizeof n1, "/mqrl-a-%d", getpid());
	snprintf(n2, sizeof n2, "/mqrl-b-%d", getpid());
	int bad = run(case_exact) || run(case_short) || run(case_release);
	mq_unlink(n1); mq_unlink(n2);
	if (bad) return 1;   /* the child said why */
	puts("OK");
	return 0;
}
