/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kernel/lib/lockwait.c: a waiter is told "deadlock" only when the wait-for
 * graph proves it. The two 12-20 boot panics (holder running or off the host
 * CPU) must come out BUSY; a real AB-BA, a longer cycle and a lost ticket must
 * not; the ticket-taking window and a served-but-stalled CPU are not losses. */
#include <stdio.h>
#include <kernel/lib/lockwait.h>

struct lk { uint32_t head; int owner; uint32_t tail; };

static int fails;
#define T(cond, ...) do { if (!(cond)) { printf("FAIL: " __VA_ARGS__); putchar('\n'); fails++; } } while (0)

static struct lockwait_cpu *cur_cpus;
static int own(const void *l) { return ((const struct lk *)l)->owner; }
static uint32_t hd(const void *l) { return ((const struct lk *)l)->head; }
static uint32_t tl(const void *l) { return ((const struct lk *)l)->tail; }
static void cpu(int i, struct lockwait_cpu *out) { *out = cur_cpus[i]; }

static void set(struct lockwait_cpu *c, const void *wait, uint32_t ticket, int known)
{
	c->wait = wait; c->ticket = ticket; c->ticket_known = known;
}

static int judge(const void *l, int self, struct lockwait_cpu *c, int n, int *who)
{
	struct lockwait_ops ops = { own, hd, tl, cpu, n };
	cur_cpus = c;
	return lockwait_judge(l, self, &ops, who);
}

int main(void)
{
	struct lockwait_cpu c[4] = { 0 };
	struct lk a = { 0, -1, 0 }, b = { 0, -1, 0 }, d = { 0, -1, 0 };
	int who;

	/* 12-20 fail1: cpu1 holds the buddy lock and waits for nothing */
	a = (struct lk){ 4576, 1, 4577 };
	set(&c[0], &a, 4577, 1); set(&c[1], 0, 0, 0);
	T(judge(&a, 0, c, 2, &who) == LOCKWAIT_BUSY && who == 1, "holder running is busy");

	/* the same with cpu1 queued behind us again after its release (the stale
	 * report said "lost"): served ticket is ours now, that is progress */
	a = (struct lk){ 4735, -1, 4736 };
	set(&c[0], &a, 4735, 1); set(&c[1], &a, 4736, 1);
	T(judge(&a, 0, c, 2, &who) == LOCKWAIT_BUSY, "own ticket served is busy");

	/* AB-BA: cpu0 holds b and waits a, cpu1 holds a and waits b */
	a = (struct lk){ 7, 1, 8 }; b = (struct lk){ 3, 0, 4 };
	set(&c[0], &a, 8, 1); set(&c[1], &b, 4, 1);
	T(judge(&a, 0, c, 2, &who) == LOCKWAIT_CYCLE, "ab-ba is a cycle");

	/* recursion: we own the lock we wait for */
	a = (struct lk){ 7, 0, 8 };
	set(&c[0], &a, 8, 1); set(&c[1], 0, 0, 0);
	T(judge(&a, 0, c, 2, &who) == LOCKWAIT_CYCLE, "recursion is a cycle");

	/* a cycle among others: cpu0 waits a (cpu1), cpu1 waits b (cpu2), cpu2 waits d (cpu1) */
	a = (struct lk){ 1, 1, 2 }; b = (struct lk){ 1, 2, 2 }; d = (struct lk){ 1, 1, 2 };
	set(&c[0], &a, 2, 1); set(&c[1], &b, 2, 1); set(&c[2], &d, 2, 1);
	T(judge(&a, 0, c, 3, &who) == LOCKWAIT_CYCLE, "cycle among others");

	/* chain ending at a running CPU: cpu2 waits for nothing */
	set(&c[2], 0, 0, 0);
	T(judge(&a, 0, c, 3, &who) == LOCKWAIT_BUSY && who == 2, "chain to a running cpu is busy");

	/* lost ticket: nobody owns, served ticket 10 queued by nobody */
	a = (struct lk){ 10, -1, 11 };
	set(&c[0], &a, 11, 1); set(&c[1], &a, 12, 1); set(&c[2], 0, 0, 0);
	T(judge(&a, 0, c, 3, &who) == LOCKWAIT_LOST, "lost ticket");

	/* the same while cpu2 is between taking a ticket and writing it down */
	set(&c[2], &a, 0, 0);
	T(judge(&a, 0, c, 3, &who) == LOCKWAIT_BUSY && who == 2, "ticket window is not a loss, and names its cpu");

	/* waiters without a ticket. cpu1 holds a and waits for b; it has not run since
	 * b's ticket 5, and others have used b many times: not a loss, b is free */
	a = (struct lk){ 7, 1, 8 }; b = (struct lk){ 900, -1, 900 };
	set(&c[0], &a, 8, LOCKWAIT_NO_TICKET); set(&c[1], &b, 5, LOCKWAIT_NO_TICKET); set(&c[2], 0, 0, 0);
	T(judge(&a, 0, c, 3, &who) == LOCKWAIT_BUSY && who == -1, "a stopped waiter without a ticket is not a loss");
	/* b's ticket 900 is given out and its CPU has not written that down yet */
	b.tail = 901;
	T(judge(&a, 0, c, 3, &who) == LOCKWAIT_BUSY, "a lock being taken is not a loss");
	/* an unlock without a lock: the served ticket is past the last one */
	b.tail = 899;
	T(judge(&a, 0, c, 3, &who) == LOCKWAIT_LOST, "an unlock without a lock is a loss without tickets too");
	/* AB-BA goes by the owners */
	a = (struct lk){ 7, 1, 8 }; b = (struct lk){ 3, 0, 4 };
	set(&c[0], &a, 8, LOCKWAIT_NO_TICKET); set(&c[1], &b, 4, LOCKWAIT_NO_TICKET);
	T(judge(&a, 0, c, 2, &who) == LOCKWAIT_CYCLE, "ab-ba without tickets is a cycle");

	/* served but not taken: cpu1's ticket is up, its vCPU is not running */
	a = (struct lk){ 10, -1, 11 };
	set(&c[0], &a, 11, 1); set(&c[1], &a, 10, 1); set(&c[2], 0, 0, 0);
	T(judge(&a, 0, c, 3, &who) == LOCKWAIT_BUSY && who == 1, "served cpu stalled is busy");

	printf("%s lockwait\n", fails ? "FAIL" : "ok");
	return fails != 0;
}
