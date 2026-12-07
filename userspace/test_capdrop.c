// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Privilege is a capability, not uid 0. A root that dropped a capability loses
 * what it grants, and a non-root process holding it keeps it (setpriv --reuid
 * with --clear-groups failed on Ranix: setgroups asked euid == 0). Each case runs
 * in its own child, as root, after dropping one capability from the effective
 * set: setgroups (CAP_SETGID), exec of another user's 0700 file
 * (CAP_DAC_OVERRIDE), raising the hard RLIMIT_NOFILE (CAP_SYS_RESOURCE), lowering
 * oom_score_adj (CAP_SYS_RESOURCE), opening and removing another user's message
 * queue (CAP_IPC_OWNER, CAP_SYS_ADMIN); then the setpriv case itself; and the
 * sets capget shows: nothing past capability 40. Linux behaves so; run as root
 * (it only changes its own credentials, and removes what it makes). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/capability.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/msg.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static struct __user_cap_header_struct hdr = { _LINUX_CAPABILITY_VERSION_3, 0 };
static struct __user_cap_data_struct cd[2];

static void caps_get(void) { syscall(SYS_capget, &hdr, cd); }
static int caps_set(void) { return (int)syscall(SYS_capset, &hdr, cd); }

static void drop(int cap)
{
	caps_get();
	cd[cap / 32].effective &= ~(1u << (cap % 32));
	if (caps_set()) { printf("FAIL capset drop %d: %s\n", cap, strerror(errno)); _exit(1); }
}

/* Run fn in a child; its exit status is the verdict (0 good) */
static int child(const char *name, int (*fn)(void))
{
	fflush(stdout);
	pid_t p = fork();
	if (!p) _exit(fn());
	int st;
	waitpid(p, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("FAIL %s\n", name); return 1; }
	return 0;
}

static int c_setgroups(void)
{
	if (setgroups(0, NULL)) { printf("  with CAP_SETGID: %s\n", strerror(errno)); return 1; }
	drop(CAP_SETGID);
	if (setgroups(0, NULL) == 0 || errno != EPERM) { printf("  without CAP_SETGID setgroups was allowed\n"); return 1; }
	return 0;
}

static char exe[64];

static int c_exec(void)
{
	drop(CAP_DAC_OVERRIDE);
	if (execl(exe, exe, (char *)NULL) == 0 || errno != EACCES) { printf("  exec of another user's 0700 file: %s\n", strerror(errno)); return 1; }
	return 0;
}

static int c_rlimit(void)
{
	struct rlimit r;
	getrlimit(RLIMIT_NOFILE, &r);
	r.rlim_max = r.rlim_max / 2; r.rlim_cur = r.rlim_max;
	if (setrlimit(RLIMIT_NOFILE, &r)) return 1;
	drop(CAP_SYS_RESOURCE);
	r.rlim_max *= 2;
	if (setrlimit(RLIMIT_NOFILE, &r) == 0 || errno != EPERM) { printf("  raised the hard limit without CAP_SYS_RESOURCE\n"); return 1; }
	return 0;
}

static int c_oom(void)
{
	drop(CAP_SYS_RESOURCE);
	int fd = open("/proc/self/oom_score_adj", O_WRONLY);
	if (fd < 0) return 0;   /* no such file: nothing to check */
	int r = write(fd, "-100", 4);
	close(fd);
	if (r == 4) { printf("  lowered oom_score_adj without CAP_SYS_RESOURCE\n"); return 1; }
	return 0;
}

static int qid;

static int c_ipc(void)
{
	drop(CAP_IPC_OWNER);
	drop(CAP_SYS_ADMIN);
	struct msqid_ds ds;
	if (msgctl(qid, IPC_STAT, &ds) == 0) { printf("  read another user's 0600 queue without CAP_IPC_OWNER\n"); return 1; }
	if (msgctl(qid, IPC_RMID, NULL) == 0 || errno != EPERM) { printf("  removed another user's queue without CAP_SYS_ADMIN\n"); return 1; }
	return 0;
}

/* An inheritable capability kept across a drop to another uid is not a
 * permitted one after exec: without file capabilities only the ambient set
 * passes (Linux). Ranix gave the inheritable set back whole. */
static char self[64];

static int c_inherit(void)
{
	caps_get();
	cd[0].inheritable |= 1u << CAP_NET_RAW;
	if (caps_set()) { printf("  capset inheritable: %s\n", strerror(errno)); return 1; }
	prctl(PR_SET_KEEPCAPS, 1);   /* as setpriv --reuid does: the sets survive the uid change */
	if (setresuid(65534, 65534, 65534)) return 1;
	execl(self, self, "inh-check", (char *)NULL);
	printf("  exec %s as uid 65534: %s\n", self, strerror(errno));
	return 1;
}

/* setpriv --reuid=65534 --regid=65534 --clear-groups: keep the capabilities across
 * the uid change, then set the groups */
static int c_setpriv(void)
{
	prctl(PR_SET_KEEPCAPS, 1);
	if (setresuid(65534, 65534, 65534)) return 1;
	caps_get();
	cd[0].effective = cd[0].permitted;
	cd[1].effective = cd[1].permitted;
	if (caps_set()) { printf("  capset after the uid change: %s\n", strerror(errno)); return 1; }
	if (setresgid(65534, 65534, 65534)) return 1;
	if (setgroups(0, NULL)) { printf("  setgroups holding CAP_SETGID as uid 65534: %s\n", strerror(errno)); return 1; }
	return 0;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);   /* children leave by _exit */
	if (argc > 1 && !strcmp(argv[1], "inh-check")) {   /* the exec of c_inherit */
		caps_get();
		if (cd[0].permitted || cd[1].permitted || cd[0].effective || cd[1].effective) {
			printf("  after exec as uid %d: permitted %x/%x\n", getuid(), cd[0].permitted, cd[1].permitted);
			return 1;
		}
		return 0;
	}
	if (geteuid() != 0) { puts("OK (not root: nothing to check)"); return 0; }
	int fails = 0;
	caps_get();
	if (cd[1].permitted >> 9 || cd[1].effective >> 9) { printf("FAIL capget shows bits past 40: %x\n", cd[1].permitted); fails++; }
	fails += child("setgroups", c_setgroups);
	snprintf(exe, sizeof exe, "/tmp/capdrop.%d", getpid());
	int fd = open(exe, O_CREAT | O_WRONLY | O_TRUNC, 0700);
	if (fd >= 0 && write(fd, "#!/bin/sh\nexit 0\n", 17) == 17 && fchown(fd, 65534, 65534) == 0) {
		close(fd);
		fails += child("exec", c_exec);
	} else { printf("FAIL exec setup\n"); fails++; }
	unlink(exe);
	fails += child("rlimit", c_rlimit);
	fails += child("oom_score_adj", c_oom);
	/* another user's queue, made by that user: the creator gets the owner bits
	 * too (Linux ipcperms), so root must not be its creator */
	int pp[2];
	qid = -1;
	if (pipe(pp) == 0) {
		pid_t mk = fork();
		if (!mk) {
			int q = setresgid(65534, 65534, 65534) || setresuid(65534, 65534, 65534) ? -1 : msgget(IPC_PRIVATE, 0600);
			if (write(pp[1], &q, sizeof q) != sizeof q) _exit(1);
			_exit(0);
		}
		if (read(pp[0], &qid, sizeof qid) != sizeof qid) qid = -1;
		waitpid(mk, NULL, 0);
		close(pp[0]); close(pp[1]);
	}
	if (qid >= 0) {
		fails += child("ipc", c_ipc);
		msgctl(qid, IPC_RMID, NULL);   /* root with its capabilities */
	} else { printf("FAIL msgget as uid 65534\n"); fails++; }
	if (readlink("/proc/self/exe", self, sizeof self - 1) > 0) fails += child("inheritable", c_inherit);
	fails += child("setpriv", c_setpriv);
	if (!fails) puts("OK");
	return fails != 0;
}
