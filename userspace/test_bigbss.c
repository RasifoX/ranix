/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A bss costs nothing until it is touched: a program with 512 MB more of it starts
 * as fast as the same program without. The test writes both programs, copies of
 * itself of which one asks for more memory after its last segment's bytes, starts
 * them in turn and compares the fastest start of each. Prints the two, then OK or FAIL. */
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define RUNS 40
#define MORE (512UL << 20)
#define MAY_COST_NS 300000   /* page by page, the empty 512 MB took over a millisecond */

static int64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000000LL + t.tv_nsec;
}

/* this program into path, its last segment's memory `more` bytes longer */
static int write_program(const char *path, size_t more)
{
	struct stat st;
	int in = open("/proc/self/exe", O_RDONLY), out = -1;
	if (in < 0 || fstat(in, &st)) return -1;
	char *b = malloc((size_t)st.st_size);
	ssize_t n = 0, k;
	while (b && n < st.st_size && (k = read(in, b + n, (size_t)(st.st_size - n))) > 0) n += k;
	close(in);
	if (!b || n != st.st_size) return -1;
	ElfW(Ehdr) *e = (void *)b;
	ElfW(Phdr) *p = (void *)(b + e->e_phoff), *last = NULL;
	for (int i = 0; i < e->e_phnum; i++)
		if (p[i].p_type == PT_LOAD && (!last || p[i].p_vaddr > last->p_vaddr)) last = &p[i];
	if (last) last->p_memsz += more;
	unlink(path);
	out = open(path, O_WRONLY | O_CREAT | O_EXCL, 0755);
	int bad = !last || out < 0 || write(out, b, (size_t)n) != n;
	if (out >= 0) close(out);
	free(b);
	return bad ? -1 : 0;
}

/* start to end in ns; -1: it did not run */
static int64_t start(const char *path)
{
	int st = 0;
	int64_t t0 = now_ns();
	pid_t p = vfork();
	if (!p) { execl(path, path, "child", (char *)NULL); _exit(127); }
	waitpid(p, &st, 0);
	return st ? -1 : now_ns() - t0;
}

int main(int ac, char **av)
{
	(void)av;
	if (ac > 1) return 0;
	char path[2][64];
	int64_t best[2] = { INT64_MAX, INT64_MAX };
	int bad = 0;
	for (int k = 0; k < 2; k++) {
		snprintf(path[k], sizeof path[k], "/tmp/bigbss.%d.%d", (int)getpid(), k);
		if (write_program(path[k], k ? MORE : 0)) { puts("FAIL cannot write the programs"); bad = 1; }
	}
	for (int i = 0; i < RUNS && !bad; i++)
		for (int k = 0; k < 2; k++) {
			int64_t t = start(path[k]);
			if (t < 0) { printf("FAIL the program %s 512 MB of bss did not start\n", k ? "with" : "without"); bad = 1; break; }
			if (t < best[k]) best[k] = t;
		}
	for (int k = 0; k < 2; k++) unlink(path[k]);
	if (!bad) {
		printf("fastest start: %lld us, with 512 MB more bss %lld us\n", (long long)best[0] / 1000, (long long)best[1] / 1000);
		bad = best[1] > best[0] + MAY_COST_NS;
	}
	puts(bad ? "FAIL" : "OK");
	return bad;
}
