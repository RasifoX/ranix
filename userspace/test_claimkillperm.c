/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A claim STOP sends SIGTERM to the holder's group and SIGKILL 5 s later; both
 * reach only the processes the stopper may signal (kill(2)'s rule), the late
 * SIGKILL judged again when it is sent. Run as root:
 * - A (uid 1000, group claim) leads its own process group and ignores
 *   SIGTERM; B, a root process, stays in A's group;
 * - A takes a claim that stops A; another uid 1000 process STOPs it;
 * - after 7 s A must be dead by SIGKILL and B, which uid 1000 may not
 *   signal, must still be alive.
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define GID_CLAIM 950
#define CLAIM_F_DETACH 0x2
struct claim_req {
	char res[16]; char holder[32]; char purpose[80];
	uint32_t secs, flags; int32_t stop_pid; uint32_t slots; uint64_t id;
	char busy_holder[32]; char busy_purpose[80]; int64_t busy_until; uint64_t busy_id;
};
#define TAKE 0xC1A0
#define RELEASE 0xC1A1
#define STOP 0xC1A3

static int fails;
#define FAILF(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } while (0)

static void msleep(int ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
	while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
}

static void become_claim_user(void)
{
	gid_t g = GID_CLAIM;
	if (setgroups(1, &g) || setresgid(1000, 1000, 1000) || setresuid(1000, 1000, 1000)) _exit(99);
}

int main(void)
{
	if (getuid() != 0) { puts("FAIL needs root"); return 1; }
	int idp[2], alive[2];
	if (pipe(idp) || pipe(alive)) { puts("FAIL pipe"); return 1; }

	pid_t a = fork();
	if (a == 0) {
		setpgid(0, 0);
		pid_t b = fork();
		if (b == 0) {                  /* B: root, in A's group; holds alive[1] while it lives */
			close(alive[0]); close(idp[0]); close(idp[1]);
			for (;;) pause();
		}
		close(alive[1]);
		signal(SIGTERM, SIG_IGN);
		int c = open("/dev/claim", O_RDWR);
		become_claim_user();
		struct claim_req q;
		memset(&q, 0, sizeof q);
		strcpy(q.res, "test.killperm"); strcpy(q.holder, "Agent K"); strcpy(q.purpose, "job");
		q.secs = 600; q.flags = CLAIM_F_DETACH;
		uint64_t id = 0;
		if (c >= 0 && ioctl(c, TAKE, &q) == 0) id = q.id;
		if (write(idp[1], &id, sizeof id) != sizeof id) _exit(1);
		for (;;) pause();
	}
	close(alive[1]); close(idp[1]);
	uint64_t id = 0;
	if (read(idp[0], &id, sizeof id) != sizeof id || !id) {
		FAILF("take (no /dev/claim?)");
		kill(-a, SIGKILL); kill(a, SIGKILL); waitpid(a, NULL, 0);
		puts("FAIL");
		return 1;
	}

	pid_t s = fork();
	if (s == 0) {
		become_claim_user();
		int c = open("/dev/claim", O_RDWR);
		struct claim_req q;
		memset(&q, 0, sizeof q);
		q.id = id;
		_exit(c >= 0 && ioctl(c, STOP, &q) == 0 ? 0 : 1);
	}
	int st;
	waitpid(s, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) FAILF("STOP by uid 1000");

	msleep(7000);
	pid_t r = waitpid(a, &st, WNOHANG);
	if (r != a) FAILF("A (uid 1000) not killed 7 s after STOP");
	else if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL) FAILF("A ended otherwise than by SIGKILL");
	struct pollfd pf = { alive[0], POLLIN, 0 };
	if (poll(&pf, 1, 0) > 0 && (pf.revents & (POLLHUP | POLLIN)))
		FAILF("STOP by uid 1000 killed a root process in the holder's group");

	kill(-a, SIGKILL);                 /* B, whatever happened */
	if (r != a) { kill(a, SIGKILL); waitpid(a, NULL, 0); }
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
