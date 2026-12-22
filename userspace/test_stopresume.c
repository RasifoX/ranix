/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * A stop and a continue (Ctrl-Z, fg) are invisible to a task blocked in a call:
 * waitpid, read, poll, select, pause, nanosleep and a futex go on waiting, as on
 * Linux, to the end they had, and do not come back with EINTR. A handler that
 * ran does end poll, pause and nanosleep, SA_RESTART or not. While stopped,
 * /proc/PID/stat and status say T.
 * Prints FAIL lines, then OK or FAIL. */
#include <errno.h>
#include <linux/futex.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char *const names[] = { "waitpid", "read", "poll", "poll with a timeout", "pause", "nanosleep", "select", "futex" };
/* the wait: 0 none, else 1 s, then the result and errno it ends with */
static const struct { int timed, r, err, handler_ends; } want[] = {
	{ 0, 0, 0, 0 }, { 0, 0, 0, 0 }, { 0, 0, 0, 1 }, { 1, 0, 0, 1 }, { 0, 0, 0, 1 }, { 1, 0, 0, 1 }, { 1, 0, 0, 1 }, { 1, -1, ETIMEDOUT, 0 } };
#define NK ((int)(sizeof names / sizeof *names))

static char state(int pid, const char *file)
{
	char p[64], b[1024], *r;
	snprintf(p, sizeof p, "/proc/%d/%s", pid, file);
	FILE *f = fopen(p, "r");
	if (!f) return '-';
	b[fread(b, 1, sizeof b - 1, f)] = 0;
	fclose(f);
	if (!strcmp(file, "stat")) return (r = strrchr(b, ')')) ? r[2] : '-';
	return (r = strstr(b, "State:\t")) ? r[7] : '-';
}

static void blocked(int kind, int rp, int out)
{
	struct pollfd pf = { rp, POLLIN, 0 };
	struct timespec ts = { 1, 0 };
	struct { int r, err; } a;
	char c;
	pid_t g = -1;
	if (kind == 0 && (g = fork()) == 0) { alarm(3); for (;;) pause(); }
	errno = 0;
	switch (kind) {
	case 0: a.r = waitpid(g, NULL, 0); break;
	case 1: a.r = read(rp, &c, 1); break;
	case 2: a.r = poll(&pf, 1, -1); break;
	case 3: a.r = poll(&pf, 1, 1000); break;
	case 4: a.r = pause(); break;
	case 5: a.r = nanosleep(&ts, NULL); break;
	case 6: { struct timeval tv = { 1, 0 }; fd_set s; FD_ZERO(&s); FD_SET(rp, &s); a.r = select(rp + 1, &s, NULL, NULL, &tv); break; }
	default: { static int w; a.r = (int)syscall(SYS_futex, &w, FUTEX_WAIT_PRIVATE, 0, &ts, NULL, 0); break; }
	}
	a.err = errno;
	if (write(out, &a, sizeof a) < 0) _exit(1);
	_exit(0);
}

static void on_usr1(int s) { (void)s; }

static long ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 + t.tv_nsec / 1000000; }

int main(void)
{
	int bad = 0;
	setvbuf(stdout, NULL, _IONBF, 0);
	for (int k = 0; k < NK; k++) {
		int in[2], o[2], st;
		if (pipe(in) || pipe(o)) { puts("FAIL"); return 1; }
		long t0 = ms();
		pid_t t = fork();
		if (t == 0) blocked(k, in[0], o[1]);
		usleep(150000);
		kill(t, SIGSTOP);
		if (waitpid(t, &st, WUNTRACED) != t || !WIFSTOPPED(st)) { printf("FAIL %s: no stop reported\n", names[k]); bad = 1; }
		usleep(20000);
		char a = state(t, "stat"), b = state(t, "status");
		if (a != 'T' || b != 'T') { printf("FAIL %s: stopped, but stat says %c and status %c\n", names[k], a, b); bad = 1; }
		kill(t, SIGCONT);
		int timed = want[k].timed;
		struct pollfd p = { o[0], POLLIN, 0 };
		struct { int r, err; } res;
		int n = poll(&p, 1, timed ? 2500 : 250);
		long took = ms() - t0;
		if (n > 0 && read(o[0], &res, sizeof res) == sizeof res) {
			if (!timed || res.r != want[k].r || (res.r < 0 && res.err != want[k].err) || took < 950 || took > 1500) {
				printf("FAIL %s: back after %ld ms with %d, errno %d\n", names[k], took, res.r, res.err);
				bad = 1;
			}
		} else if (timed) { printf("FAIL %s: never came back\n", names[k]); bad = 1; }
		kill(t, SIGKILL);
		waitpid(t, NULL, 0);
		close(in[0]); close(in[1]); close(o[0]); close(o[1]);
	}
	for (int k = 0; k < NK; k++) {   /* a handler with SA_RESTART */
		if (!want[k].handler_ends) continue;
		int in[2], o[2];
		if (pipe(in) || pipe(o)) { puts("FAIL"); return 1; }
		pid_t t = fork();
		if (t == 0) {
			struct sigaction sa;
			memset(&sa, 0, sizeof sa);
			sa.sa_handler = on_usr1;
			sa.sa_flags = SA_RESTART;
			sigaction(SIGUSR1, &sa, NULL);
			blocked(k, in[0], o[1]);
		}
		usleep(150000);
		kill(t, SIGUSR1);
		struct pollfd p = { o[0], POLLIN, 0 };
		struct { int r, err; } res = { 0, 0 };
		if (poll(&p, 1, 400) <= 0 || read(o[0], &res, sizeof res) != sizeof res || res.r != -1 || res.err != EINTR) {
			printf("FAIL %s: a handler ran, and it said %d, errno %d\n", names[k], res.r, res.err);
			bad = 1;
		}
		kill(t, SIGKILL);
		waitpid(t, NULL, 0);
		close(in[0]); close(in[1]); close(o[0]); close(o[1]);
	}
	puts(bad ? "FAIL" : "OK");
	return bad;
}
