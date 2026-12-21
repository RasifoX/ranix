/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Ctrl+Alt+Del as Linux has it. reboot(LINUX_REBOOT_CMD_CAD_ON/OFF) is kept
 * (kernel.ctrl-alt-del reads 1/0) and refused inside a child pid namespace
 * (EINVAL) and without CAP_SYS_BOOT (EPERM). With CAD_OFF the keys send
 * SIGINT to kernel.cad_pid (here this test, written there for the while):
 * Ctrl, Alt, Del; Alt, Ctrl, keypad Del; right Ctrl with AltGr; a held Del
 * sends one per repeat; Ctrl let go before Del sends none. Alt+SysRq+h
 * prints the SysRq help to the kernel log, and with kernel.sysrq 0 it does
 * not. Keys go in as scancodes through /dev/input/rawkbd. Root. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CAD_ON  0x89ABCDEF
#define CAD_OFF 0

static int fail;
static void check(const char *n, int ok)
{
	if (!ok) { printf("  FAIL: %s\n", n); fail = 1; }
}

static void ms(int n)
{
	struct timespec ts = { n / 1000, (n % 1000) * 1000000L };
	nanosleep(&ts, 0);
}

static long rb(unsigned cmd) { return syscall(SYS_reboot, 0xfee1dead, 672274793, cmd, 0); }

static int read_int(const char *p)
{
	FILE *f = fopen(p, "r");
	int v = -1;
	if (f) { if (fscanf(f, "%d", &v) != 1) v = -1; fclose(f); }
	return v;
}

static int write_int(const char *p, int v)
{
	FILE *f = fopen(p, "w");
	if (!f) return -1;
	int r = fprintf(f, "%d\n", v) > 0 ? 0 : -1;
	return fclose(f) || r ? -1 : 0;
}

static int keys(const unsigned char *b, int n)
{
	int k = open("/dev/input/rawkbd", O_WRONLY);
	if (k < 0) return -1;
	int r = write(k, b, (size_t)n) == n ? 0 : -1;
	close(k);
	ms(300);
	return r;
}
#define KEYS(...) do { static const unsigned char k_[] = { __VA_ARGS__ }; keys(k_, (int)sizeof k_); } while (0)

static volatile int ints;
static void on_int(int s) { (void)s; ints++; }

static void flags(void)
{
	check("reboot(CAD_ON)", rb(CAD_ON) == 0);
	check("ctrl-alt-del 1", read_int("/proc/sys/kernel/ctrl-alt-del") == 1);
	check("reboot(CAD_OFF)", rb(CAD_OFF) == 0);
	check("ctrl-alt-del 0", read_int("/proc/sys/kernel/ctrl-alt-del") == 0);
	check("cad_pid is 1", read_int("/proc/sys/kernel/cad_pid") == 1);
	pid_t c = fork();
	if (c == 0) {
		if (unshare(CLONE_NEWPID)) _exit(2);
		pid_t g = fork();
		if (g == 0) _exit(rb(CAD_OFF) == -1 && errno == EINVAL ? 0 : 1);
		int st = 0;
		waitpid(g, &st, 0);
		_exit(WIFEXITED(st) ? WEXITSTATUS(st) : 3);
	}
	int st = 0;
	waitpid(c, &st, 0);
	check("CAD_OFF in a pid namespace is EINVAL", WIFEXITED(st) && WEXITSTATUS(st) == 0);
	c = fork();
	if (c == 0) {
		if (setuid(65534)) _exit(2);
		_exit(rb(CAD_ON) == -1 && errno == EPERM ? 0 : 1);
	}
	waitpid(c, &st, 0);
	check("CAD_ON unprivileged is EPERM", WIFEXITED(st) && WEXITSTATUS(st) == 0);
	check("ctrl-alt-del still 0", read_int("/proc/sys/kernel/ctrl-alt-del") == 0);
}

static void combos(void)
{
	signal(SIGINT, on_int);
	check("cad_pid = self", write_int("/proc/sys/kernel/cad_pid", getpid()) == 0 &&
	      read_int("/proc/sys/kernel/cad_pid") == getpid());
	check("cad_pid of nobody is refused", write_int("/proc/sys/kernel/cad_pid", 999999) != 0);
	ints = 0; KEYS(0x1d, 0x38, 0xe0, 0x53, 0xe0, 0xd3, 0xb8, 0x9d);
	check("Ctrl Alt Del: SIGINT", ints == 1);
	ints = 0; KEYS(0x38, 0x1d, 0x53, 0xd3, 0x9d, 0xb8);
	check("Alt Ctrl keypad-Del: SIGINT", ints == 1);
	ints = 0; KEYS(0xe0, 0x1d, 0xe0, 0x38, 0xe0, 0x53, 0xe0, 0xd3, 0xe0, 0xb8, 0xe0, 0x9d);
	check("RCtrl AltGr Del: SIGINT", ints == 1);
	/* the repeats apart, so the signals do not merge into one pending */
	ints = 0; KEYS(0x1d, 0x38, 0xe0, 0x53); KEYS(0xe0, 0x53); KEYS(0xe0, 0x53, 0xe0, 0xd3, 0xb8, 0x9d);
	if (ints != 3) printf("  held Del: %d SIGINTs\n", ints);
	check("held Del: one SIGINT per repeat", ints == 3);
	ints = 0; KEYS(0x1d, 0x38, 0x9d, 0xe0, 0x53, 0xe0, 0xd3, 0xb8);
	check("Ctrl let go first: none", ints == 0);
	write_int("/proc/sys/kernel/cad_pid", 1);
	signal(SIGINT, SIG_DFL);
}

/* A line of its own in the kernel log, so that only what comes after it counts:
 * the log is not cleared (that would hide the boot's lines from every later
 * reader of dmesg), and an older "sysrq: HELP" (a test of /proc/sysrq-trigger
 * before this one) must not count. */
static char mark[64];
static void log_mark(void)
{
	static int n;
	snprintf(mark, sizeof mark, "cadkey-mark-%d-%d", (int)getpid(), ++n);
	int fd = open("/dev/kmsg", O_WRONLY);
	if (fd >= 0) { dprintf(fd, "%s\n", mark); close(fd); }
}

static int log_has(const char *s)
{
	static char buf[1 << 17];
	int n = klogctl(3, buf, sizeof buf - 1);
	if (n <= 0) return 0;
	buf[n] = 0;
	char *from = NULL;
	for (char *p = strstr(buf, mark); p; p = strstr(p + 1, mark)) from = p;
	return from && strstr(from, s) != NULL;
}

static void sysrq(void)
{
	int was = read_int("/proc/sys/kernel/sysrq");
	write_int("/proc/sys/kernel/sysrq", 0);
	log_mark();
	KEYS(0x38, 0xe0, 0x37, 0x23, 0xa3, 0xe0, 0xb7, 0xb8);
	check("sysrq 0: Alt+SysRq+h does nothing", !log_has("sysrq: HELP"));
	write_int("/proc/sys/kernel/sysrq", 1);
	log_mark();
	KEYS(0x38, 0xe0, 0x37, 0x23, 0xa3, 0xe0, 0xb7, 0xb8);
	check("Alt+SysRq+h prints the help", log_has("sysrq: HELP"));
	write_int("/proc/sys/kernel/sysrq", was);
}

int main(void)
{
	setvbuf(stdout, 0, _IONBF, 0);
	if (access("/dev/input/rawkbd", W_OK)) { puts("SKIP no /dev/input/rawkbd"); return 0; }
	int was = read_int("/proc/sys/kernel/ctrl-alt-del");
	flags();
	combos();
	sysrq();
	rb(was == 1 ? CAD_ON : CAD_OFF);
	puts(fail ? "FAIL" : "OK");
	return fail;
}
