/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* How much a program can be given: its strings and their pointers together a quarter of
 * the stack's limit, 128 KB at least and 6 MB at most, one string less than 128 KB. All of
 * it arrives. It was 128 KB in all: "rm *" in a full directory said "Argument list too long". */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#define ONE 100
extern char **environ;
static int fails;

static void word(char *s, int i, int len)
{
	int n = snprintf(s, 16, "%d.", i);
	for (; n < len; n++) s[n] = (char)('a' + (i + n) % 26);
	s[len] = 0;
}

/* n words of len letters to ourselves: 0 when all arrived, else the errno of exec or 200 */
static int give(int n, int len)
{
	pid_t p = fork();
	if (!p) {
		char **a = calloc((size_t)n + 4, sizeof *a), *e[] = { "LAST=1", NULL }, *b = malloc((size_t)n * (size_t)(len + 1)), num[2][16];
		sprintf(num[0], "%d", n);
		sprintf(num[1], "%d", len);
		a[0] = "x"; a[1] = num[0]; a[2] = num[1];
		for (int i = 0; i < n; i++) word(a[i + 3] = b + (size_t)i * (size_t)(len + 1), i, len);
		execve("/proc/self/exe", a, e);
		_exit(errno);
	}
	int s;
	waitpid(p, &s, 0);
	return WIFEXITED(s) ? WEXITSTATUS(s) : 200;
}

static void expect(const char *what, int n, int len, int want)
{
	int r = give(n, len);
	if (r != want) { printf("FAIL %s: %d words of %d: %d, not %d\n", what, n, len, r, want); fails++; }
}

int main(int argc, char **argv)
{
	if (argc > 2) {
		int n = atoi(argv[1]), len = atoi(argv[2]);
		char *w = malloc((size_t)len + 16);
		if (argc != n + 3 || !environ[0] || strcmp(environ[0], "LAST=1") || environ[1]) return 200;
		for (int i = 0; i < n; i++) { word(w, i, len); if (strcmp(w, argv[i + 3])) return 201; }
		return 0;
	}
	struct rlimit was, l;
	getrlimit(RLIMIT_STACK, &was);
	l = was;
	l.rlim_cur = 8 << 20;
	if (setrlimit(RLIMIT_STACK, &l)) { printf("FAIL setrlimit: %s\n", strerror(errno)); return 1; }
	expect("a few", 10, ONE, 0);
	expect("some 100 KB", 1000, ONE, 0);
	expect("near 2 MB", 18000, ONE, 0);                   /* 18000 * (101 + 8) = 1.96 MB */
	expect("over 2 MB", 19500, ONE, E2BIG);               /* 2.13 MB */
	expect("over by its pointers", 200000, 6, E2BIG);     /* 1.4 MB of letters, 1.6 of pointers */
	expect("one long word", 1, 131000, 0);
	expect("one too long", 1, 131072, E2BIG);
	l.rlim_cur = 256 << 10;
	setrlimit(RLIMIT_STACK, &l);
	expect("a small stack, 100 KB", 900, ONE, 0);
	expect("a small stack, 200 KB", 1900, ONE, E2BIG);
	if (was.rlim_max == RLIM_INFINITY) {
		l.rlim_cur = 64 << 20;
		setrlimit(RLIMIT_STACK, &l);
		expect("a large stack, 5 MB", 46000, ONE, 0);
		expect("a large stack, 7 MB", 68000, ONE, E2BIG);
	}
	if (!fails) puts("OK");
	return fails != 0;
}
