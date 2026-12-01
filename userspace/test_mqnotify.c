// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* POSIX message queues, as Linux: mq_open's attr sets the sizes, messages come
 * out by priority, a receive times out at its absolute time, mq_notify tells
 * one process (a signal with SI_MESGQ and the value, or a thread) of a message
 * in an empty queue and only once, a second registration is EBUSY, and after
 * mq_unlink the name is gone while the open queue still works. Ranix had no
 * mq_notify, fixed 32x512 queues, no priority (LTP mq_notify01-03, mq_open01,
 * mq_timedsend01, mq_timedreceive01, mq_unlink01). OK. */
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); mq_unlink("/rxmqn"); return 1; } while (0)

static volatile sig_atomic_t got, code, val;
static void on_sig(int s, siginfo_t *si, void *u) { (void)s; (void)u; got++; code = si->si_code; val = si->si_value.sival_int; }
static volatile int thread_ran;
static void on_thread(union sigval v) { thread_ran = v.sival_int; }

int main(void)
{
	mq_unlink("/rxmqn");
	struct mq_attr a = { .mq_maxmsg = 4, .mq_msgsize = 64 };
	mqd_t q = mq_open("/rxmqn", O_CREAT | O_RDWR, 0600, &a);
	if (q == (mqd_t)-1) FAIL("mq_open: errno %d", errno);
	struct mq_attr g;
	mq_getattr(q, &g);
	if (g.mq_maxmsg != 4 || g.mq_msgsize != 64) FAIL("attr %ld/%ld, want 4/64", g.mq_maxmsg, g.mq_msgsize);
	char b[64];
	unsigned prio;
	/* priority order, FIFO within one */
	mq_send(q, "low", 3, 1); mq_send(q, "hi1", 3, 9); mq_send(q, "hi2", 3, 9); mq_send(q, "mid", 3, 5);
	const char *want[4] = { "hi1", "hi2", "mid", "low" };
	for (int i = 0; i < 4; i++) {
		ssize_t n = mq_receive(q, b, sizeof b, &prio);
		if (n != 3 || memcmp(b, want[i], 3)) FAIL("message %d: '%.*s', want %s", i, (int)(n > 0 ? n : 0), b, want[i]);
	}
	if (mq_send(q, b, 65, 0) != -1 || errno != EMSGSIZE) FAIL("65 bytes into 64: errno %d", errno);
	if (mq_receive(q, b, 63, NULL) != -1 || errno != EMSGSIZE) FAIL("receive into 63: errno %d", errno);
	struct timespec t;
	clock_gettime(CLOCK_REALTIME, &t);
	t.tv_nsec += 100000000; if (t.tv_nsec >= 1000000000) { t.tv_sec++; t.tv_nsec -= 1000000000; }
	if (mq_timedreceive(q, b, sizeof b, NULL, &t) != -1 || errno != ETIMEDOUT) FAIL("timed receive: errno %d", errno);
	/* a signal, once, with the value */
	struct sigaction sa = { .sa_sigaction = on_sig, .sa_flags = SA_SIGINFO };
	sigaction(SIGUSR1, &sa, NULL);
	struct sigevent ev = { .sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGUSR1, .sigev_value.sival_int = 42 };
	if (mq_notify(q, &ev)) FAIL("mq_notify: errno %d", errno);
	if (mq_notify(q, &ev) != -1 || errno != EBUSY) FAIL("second registration: errno %d", errno);
	mq_send(q, "x", 1, 0);
	mq_send(q, "y", 1, 0);
	for (int i = 0; i < 100 && !got; i++) usleep(1000);
	if (got != 1 || code != SI_MESGQ || val != 42) FAIL("signal: %d times, code %d value %d", got, code, val);
	mq_receive(q, b, sizeof b, NULL); mq_receive(q, b, sizeof b, NULL);
	mq_send(q, "z", 1, 0);
	usleep(20000);
	if (got != 1) FAIL("a second signal without a new registration");
	mq_receive(q, b, sizeof b, NULL);
	/* registered and taken off */
	if (mq_notify(q, &ev) || mq_notify(q, NULL) || mq_notify(q, &ev) || mq_notify(q, NULL)) FAIL("register/unregister: errno %d", errno);
	/* a thread */
	ev = (struct sigevent){ .sigev_notify = SIGEV_THREAD, .sigev_notify_function = on_thread, .sigev_value.sival_int = 7 };
	if (mq_notify(q, &ev)) FAIL("mq_notify SIGEV_THREAD: errno %d", errno);
	mq_send(q, "t", 1, 0);
	for (int i = 0; i < 500 && !thread_ran; i++) usleep(1000);
	if (thread_ran != 7) FAIL("SIGEV_THREAD: the function did not run (%d)", thread_ran);
	mq_receive(q, b, sizeof b, NULL);
	ev.sigev_notify = 99;
	if (mq_notify(q, &ev) != -1 || errno != EINVAL) FAIL("bad sigev_notify: errno %d", errno);
	/* unlink: the name goes, the queue stays */
	if (mq_unlink("/rxmqn")) FAIL("mq_unlink: errno %d", errno);
	if (mq_open("/rxmqn", O_RDWR) != (mqd_t)-1 || errno != ENOENT) FAIL("unlinked name still opens: errno %d", errno);
	if (mq_unlink("/rxmqn") != -1 || errno != ENOENT) FAIL("second unlink: errno %d", errno);
	if (mq_send(q, "s", 1, 0) || mq_receive(q, b, sizeof b, NULL) != 1) FAIL("the open queue stopped working after unlink");
	mq_close(q);
	puts("OK");
	return 0;
}
