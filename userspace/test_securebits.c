/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * prctl securebits, as Linux's cap_task_prctl: KEEP_CAPS is PR_SET_KEEPCAPS,
 * a lock bit freezes its flag, unknown bits and releasing a lock are EPERM,
 * NO_CAP_AMBIENT_RAISE refuses a raise, and with KEEP_CAPS a drop from root
 * to another uid keeps the permitted set (what systemd does before
 * setresuid for a service with AmbientCapabilities=; EINVAL here failed
 * dbus.service with 217/USER). Root. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/capability.h>
#include <stdio.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define KEEP (1 << 4)
#define KEEP_LOCKED (1 << 5)
#define NOAMB (1 << 6)

static int bad;
#define WANT(c, what) do { if (!(c)) { printf("FAIL %s (errno %d)\n", what, errno); bad = 1; } } while (0)

static unsigned long permitted(void)
{
	struct __user_cap_header_struct h = { _LINUX_CAPABILITY_VERSION_3, 0 };
	struct __user_cap_data_struct d[2] = { 0 };
	if (syscall(SYS_capget, &h, d)) return 0;
	return d[0].permitted | ((unsigned long)d[1].permitted << 32);
}

int main(void)
{
	pid_t c = fork();
	if (c == 0) {
		WANT(prctl(PR_GET_SECUREBITS) == 0, "securebits start at 0");
		WANT(prctl(PR_SET_SECUREBITS, KEEP) == 0, "set KEEP_CAPS");
		WANT(prctl(PR_GET_SECUREBITS) == KEEP, "get shows KEEP_CAPS");
		WANT(prctl(PR_GET_KEEPCAPS) == 1, "PR_GET_KEEPCAPS follows the bit");
		errno = 0;
		WANT(prctl(PR_SET_SECUREBITS, 1 << 12) == -1 && errno == EPERM, "an unknown bit is EPERM");
		/* the systemd order: keep caps, then the uid of the service */
		WANT(setresuid(997, 997, 997) == 0, "setresuid after KEEP_CAPS");
		WANT(permitted() != 0, "the permitted set stays with KEEP_CAPS");
		_exit(bad);
	}
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("FAIL keep-caps child 0x%x\n", st); bad = 1; }
	c = fork();
	if (c == 0) {
		WANT(prctl(PR_SET_SECUREBITS, KEEP | KEEP_LOCKED) == 0, "lock KEEP_CAPS");
		errno = 0;
		WANT(prctl(PR_SET_KEEPCAPS, 0) == -1 && errno == EPERM, "a locked KEEP_CAPS refuses PR_SET_KEEPCAPS");
		errno = 0;
		WANT(prctl(PR_SET_SECUREBITS, KEEP) == -1 && errno == EPERM, "a lock cannot be released");
		WANT(prctl(PR_SET_SECUREBITS, KEEP | KEEP_LOCKED | NOAMB) == 0, "add NO_CAP_AMBIENT_RAISE");
		errno = 0;
		WANT(prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, 13, 0, 0) == -1 && errno == EPERM, "ambient raise refused");
		_exit(bad);
	}
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("FAIL lock child 0x%x\n", st); bad = 1; }
	c = fork();
	if (c == 0) {   /* without KEEP_CAPS the drop clears the permitted set */
		WANT(setresuid(997, 997, 997) == 0, "setresuid");
		WANT(permitted() == 0, "the permitted set goes without KEEP_CAPS");
		_exit(bad);
	}
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("FAIL drop child 0x%x\n", st); bad = 1; }
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
