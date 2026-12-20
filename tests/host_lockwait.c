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

struct lk { uint32_t head; int owner; };

static int fails;
#define T(cond, ...) do { if (!(cond)) { printf("FAIL: " __VA_ARGS__); putchar('\n'); fails++; } } while (0)

static struct lockwait_cpu *cur_cpus;
static int own(const void *l) { return ((const struct lk *)l)->owner; }
static uint32_t hd(const void *l) { return ((const struct lk *)l)->head; }
static void cpu(int i, struct lockwait_cpu *out) { *out = cur_cpus[i]; }

static void set(struct lockwait_cpu *c, const void *wait, uint32_t ticket, int known)
{
	c->wait = wait; c->ticket = ticket; c->ticket_known = known;
}

static int judge(const void *l, int self, struct lockwait_cpu *c, int n, int *who)
{
	struct lockwait_ops ops = { own, hd, cpu, n };
	cur_cpus = c;
	return lockwait_judge(l, self, &ops, who);
}

int main(void)
{
	struct lockwait_cpu c[4] = { 0 };
	struct lk a = { 0, -1 }, b = { 0, -1 }, d = { 0, -1 };
	int who;

	/* 12-20 fail1: cpu1 holds the buddy lock and waits for nothing */
	a = (struct lk){ 4576, 1 };
	set(&c[0], &a, 4577, 1); set(&c[1], 0, 0, 0);
	T(judge(&a, 0, c, 2, &who) == LOCKWAIT_BUSY && who == 1, "holder running is busy");

	/* the same with cpu1 queued behind us again after its release (the stale
	 * report said "lost"): served ticket is ours now, that is progress */
	a = (struct lk){ 4735, -1 };
	set(&c[0], &a, 4735, 1); set(&c[1], &a, 4736, 1);
	T(judge(&a, 0, c, 2, &who) == LOCKWAIT_BUSY, "own ticket served is busy");

	/* AB-BA: cpu0 holds b and waits a, cpu1 holds a and waits b */
	a = (struct lk){ 7, 1 }; b = (struct lk){ 3, 0 };
	set(&c[0], &a, 8, 1); set(&c[1], &b, 4, 1);
	T(judge(&a, 0, c, 2, &who) == LOCKWAIT_CYCLE, "ab-ba is a cycle");

	/* recursion: we own the lock we wait for */
	a = (struct lk){ 7, 0 };
	set(&c[0], &a, 8, 1); set(&c[1], 0, 0, 0);
	T(judge(&a, 0, c, 2, &who) == LOCKWAIT_CYCLE, "recursion is a cycle");

	/* a cycle among others: cpu0 waits a (cpu1), cpu1 waits b (cpu2), cpu2 waits d (cpu1) */
	a = (struct lk){ 1, 1 }; b = (struct lk){ 1, 2 }; d = (struct lk){ 1, 1 };
	set(&c[0], &a, 2, 1); set(&c[1], &b, 2, 1); set(&c[2], &d, 2, 1);
	T(judge(&a, 0, c, 3, &who) == LOCKWAIT_CYCLE, "cycle among others");

	/* chain ending at a running CPU: cpu2 waits for nothing */
	set(&c[2], 0, 0, 0);
	T(judge(&a, 0, c, 3, &who) == LOCKWAIT_BUSY && who == 2, "chain to a running cpu is busy");

	/* lost ticket: nobody owns, served ticket 10 queued by nobody */
	a = (struct lk){ 10, -1 };
	set(&c[0], &a, 11, 1); set(&c[1], &a, 12, 1); set(&c[2], 0, 0, 0);
	T(judge(&a, 0, c, 3, &who) == LOCKWAIT_LOST, "lost ticket");

	/* the same while cpu2 is between taking a ticket and writing it down */
	set(&c[2], &a, 0, 0);
	T(judge(&a, 0, c, 3, &who) == LOCKWAIT_BUSY, "ticket window is not a loss");

	/* served but not taken: cpu1's ticket is up, its vCPU is not running */
	a = (struct lk){ 10, -1 };
	set(&c[0], &a, 11, 1); set(&c[1], &a, 10, 1); set(&c[2], 0, 0, 0);
	T(judge(&a, 0, c, 3, &who) == LOCKWAIT_BUSY && who == 1, "served cpu stalled is busy");

	printf("%s lockwait\n", fails ? "FAIL" : "ok");
	return fails != 0;
}
