/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* One Landlock ruleset filled by several threads at once: every rule added is
 * in it. Each of ROUNDS rulesets gets a rule for DIRS directories from THREADS
 * threads, then a child puts itself under it and lists every directory; the
 * one without a rule stays closed. Prints OK, or FAIL lines (SKIP without
 * Landlock). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define THREADS 4
#define EACH    17
#define DIRS    (THREADS * EACH)
#define ROUNDS  400
#define READ_DIR (1ULL << 3)

struct rule { uint64_t allowed; int32_t fd; } __attribute__((packed));

static char top[64];
static int dfd[DIRS], ruleset, bad;
static pthread_barrier_t go;

static void *adder(void *p)
{
	int me = (int)(intptr_t)p;
	pthread_barrier_wait(&go);
	for (int i = 0; i < EACH; i++) {
		struct rule r = { READ_DIR, dfd[me * EACH + i] };
		if (syscall(445, ruleset, 1, &r, 0)) __atomic_store_n(&bad, errno, __ATOMIC_RELAXED);
	}
	return NULL;
}

/* how many of the directories the ruleset leaves closed; 1000 for a broken setup */
static int closed_under(void)
{
	pid_t p = fork();
	if (!p) {
		int n = 0;
		char d[96];
		if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || syscall(446, ruleset, 0)) _exit(200);
		for (int i = 0; i <= DIRS; i++) {
			snprintf(d, sizeof d, "%s/%d", top, i);
			int fd = open(d, O_RDONLY | O_DIRECTORY);
			if (i == DIRS) { if (fd >= 0) _exit(201); }   /* no rule names it */
			else if (fd < 0) n++;
			if (fd >= 0) close(fd);
		}
		_exit(n);
	}
	int st = 0;
	waitpid(p, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 1000;
}

int main(void)
{
	uint64_t attr = READ_DIR;
	char d[96];
	int fails = 0;
	if (syscall(444, NULL, 0, 1) < 1) { printf("SKIP no Landlock\nOK\n"); return 0; }
	snprintf(top, sizeof top, "/tmp/llmany.%d", getpid());
	mkdir(top, 0755);
	for (int i = 0; i <= DIRS; i++) {
		snprintf(d, sizeof d, "%s/%d", top, i);
		mkdir(d, 0755);
		if (i < DIRS && (dfd[i] = open(d, O_PATH | O_CLOEXEC)) < 0) { printf("FAIL open %s\n", d); return 1; }
	}
	pthread_barrier_init(&go, NULL, THREADS);
	for (int r = 0; r < ROUNDS && fails < 5; r++) {
		pthread_t t[THREADS];
		ruleset = (int)syscall(444, &attr, sizeof attr, 0);
		if (ruleset < 0) { printf("FAIL ruleset (errno %d)\n", errno); fails++; break; }
		for (int i = 0; i < THREADS; i++) pthread_create(&t[i], NULL, adder, (void *)(intptr_t)i);
		for (int i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
		int n = closed_under();
		if (bad || n) { printf("FAIL round %d: %d of %d rules not there, add errno %d\n", r, n, DIRS, bad); fflush(stdout); fails++; }
		close(ruleset);
	}
	for (int i = 0; i <= DIRS; i++) { snprintf(d, sizeof d, "%s/%d", top, i); rmdir(d); }
	rmdir(top);
	if (!fails) printf("OK\n");
	return fails != 0;
}
