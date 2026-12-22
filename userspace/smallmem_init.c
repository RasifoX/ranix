/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* smallmem_init: run as the boot's only program by tests/smallmemboot.sh, on a
 * machine with 8 MB of memory or less. It checks that the machine is not just up
 * but of use: a shell runs a pipeline of three processes, /big (a file that does
 * not fit in memory next to its own archive) came through whole, a hundred
 * processes leave no memory behind, and half of what is free can be written.
 * One line each, then SMALLMEM-OK or SMALLMEM-FAIL, and the power goes off. */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int bad;
#define T(c, ...) do { int ok = (c); printf("SMALLMEM: %s ", ok ? "ok  " : "FAIL"); printf(__VA_ARGS__); putchar('\n'); bad |= !ok; } while (0)

static long meminfo(const char *key)
{
	char b[2048], *p;
	int fd = open("/proc/meminfo", O_RDONLY);
	ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof b - 1);
	if (fd >= 0) close(fd);
	if (n <= 0) return -1;
	b[n] = 0;
	return (p = strstr(b, key)) ? atol(p + strlen(key)) : -1;
}

/* the text /bin/sh prints when it is given cmd on its standard input */
static int shell_says(const char *cmd, const char *want)
{
	int in[2], out[2], st;
	static char got[4096];
	size_t n = 0;
	ssize_t r;
	if (pipe(in) || pipe(out)) return 0;
	pid_t p = fork();
	if (!p) {
		dup2(in[0], 0); dup2(out[1], 1); dup2(out[1], 2);
		close(in[0]); close(in[1]); close(out[0]); close(out[1]);
		execl("/bin/sh", "sh", (char *)0);
		_exit(127);
	}
	close(in[0]); close(out[1]);
	if (p < 0 || write(in[1], cmd, strlen(cmd)) < 0) return 0;
	while (n < sizeof got - 1 && (r = read(out[0], got + n, sizeof got - 1 - n)) > 0) n += (size_t)r;
	close(in[1]); close(out[0]);
	return waitpid(p, &st, 0) == p && WIFEXITED(st) && !WEXITSTATUS(st) && strstr(got, want) != 0;
}

/* /big: 32-bit words that count up (tests/smallmemboot.sh writes it) */
static void big_file(void)
{
	static uint32_t w[1024];
	int fd = open("/big", O_RDONLY);
	if (fd < 0) { T(0, "/big is there"); return; }
	uint32_t next = 0;
	int same = 1;
	ssize_t r;
	while ((r = read(fd, w, sizeof w)) > 0)
		for (size_t i = 0; i < (size_t)r / 4; i++) same &= w[i] == next++;
	close(fd);
	struct stat s;
	T(same && !stat("/big", &s) && s.st_size == (off_t)next * 4, "/big is whole, %u KB", next / 256);
}

static int processes(int n)
{
	int good = 0, st;
	for (int i = 0; i < n; i++) {
		pid_t p = fork();
		if (!p) { execl("/init", "init", "child", (char *)0); _exit(1); }
		good += p > 0 && waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 42;
	}
	return good;
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "child")) return 42;
	if (argc > 1 && !strcmp(argv[1], "copy")) {      /* a filter: userspace/sh.c has none */
		static char b[512];
		for (ssize_t n; (n = read(0, b, sizeof b)) > 0; ) if (write(1, b, (size_t)n) != n) return 1;
		return 0;
	}
	setvbuf(stdout, 0, _IONBF, 0);
	mkdir("/proc", 0555);
	mount("proc", "/proc", "proc", 0, 0);
	long total = meminfo("MemTotal:"), at_start = meminfo("MemFree:");
	printf("SMALLMEM: MemTotal %ld kB, MemFree %ld kB\n", total, at_start);

	T(shell_says("cat /hello | /init copy | /init copy; exit\n", "hello from a small machine"), "a shell and a pipeline");
	big_file();

	processes(5);                              /* what the first ones set up stays */
	long before = meminfo("MemFree:");
	int good = processes(100);
	long after = meminfo("MemFree:");
	T(good == 100 && after > before - 64, "100 processes, %ld kB free before and %ld after", before, after);

	size_t half = (size_t)after / 2 * 1024;
	unsigned char *m = mmap(0, half, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	int held = m != MAP_FAILED;
	for (size_t i = 0; held && i < half; i += 4096) m[i] = (unsigned char)(i >> 12);
	for (size_t i = 0; held && i < half; i += 4096) held = m[i] == (unsigned char)(i >> 12);
	T(held && !munmap(m, half), "half of the free memory written, %zu kB", half / 1024);

	puts(bad ? "SMALLMEM-FAIL" : "SMALLMEM-OK");
	sync();
	reboot(RB_POWER_OFF);
	for (;;) pause();
}
