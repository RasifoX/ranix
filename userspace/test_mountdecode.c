/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* How mount(2) reads its flag word: the old magic number in the top half, one
 * operation per call when several are named, flags nobody defined, propagation
 * types that contradict each other, and which options the result has. Every row
 * starts from a fresh tmpfs (nosuid,nodev,noatime) at S and an empty T, and is
 * judged by the errno and by mountinfo's options of what then sits on T.
 * "-v" prints every row. Root, own mount namespace. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define S "/tmp/mdec.s"
#define T "/tmp/mdec.t"
#define MGC      0xC0ED0000UL
#define NOUSER   (1UL << 31)
#define STRICT   (1UL << 24)
#define LAZY     (1UL << 25)
#define UNKNOWN  (1UL << 9)          /* no flag has this bit */
#define HIGH     (1UL << 27)         /* nor this one */

struct row {
	const char *what, *src, *type;
	unsigned long flags;
	int pre;              /* 1: T is a mount already (tmpfs, nosuid,nodev,noatime) */
	int err;
	const char *opts;     /* of T afterwards; "-": nothing is mounted there */
};

static const struct row rows[] = {
	{ "new",                      "none", "tmpfs", 0, 0, 0, "rw,relatime" },
	{ "new, magic",               "none", "tmpfs", MGC, 0, 0, "rw,relatime" },
	{ "new, magic|ro",            "none", "tmpfs", MGC | MS_RDONLY, 0, 0, "ro,relatime" },
	{ "new, unknown bit 9",       "none", "tmpfs", UNKNOWN, 0, 0, "rw,relatime" },
	{ "new, unknown bit 27",      "none", "tmpfs", HIGH, 0, 0, "rw,relatime" },
	{ "new, half the magic",      "none", "tmpfs", 0xC0EC0000UL, 0, EINVAL, "-" },
	{ "new, NOUSER",              "none", "tmpfs", NOUSER, 0, EINVAL, "-" },
	{ "new, noatime|strictatime", "none", "tmpfs", MS_NOATIME | STRICT, 0, 0, "rw" },
	{ "new, noatime|relatime",    "none", "tmpfs", MS_NOATIME | MS_RELATIME, 0, 0, "rw,noatime" },
	{ "new, nodiratime",          "none", "tmpfs", MS_NODIRATIME, 0, 0, "rw,nodiratime,relatime" },
	{ "new, silent|rec|lazytime", "none", "tmpfs", MS_SILENT | MS_REC | LAZY, 0, 0, "rw,relatime" },
	{ "new, no type",             "none", NULL, 0, 0, EINVAL, "-" },
	{ "new, unknown type",        "none", "nosuchfs", 0, 0, ENODEV, "-" },

	{ "bind",                     S, NULL, MS_BIND, 0, 0, "rw,nosuid,nodev,noatime" },
	{ "bind, magic|silent|rec",   S, NULL, MGC | MS_BIND | MS_SILENT | MS_REC, 0, 0, "rw,nosuid,nodev,noatime" },
	{ "bind, ro|noexec",          S, NULL, MS_BIND | MS_RDONLY | MS_NOEXEC, 0, 0, "rw,nosuid,nodev,noatime" },
	{ "bind, private",            S, NULL, MS_BIND | MS_PRIVATE, 0, 0, "rw,nosuid,nodev,noatime" },
	{ "bind, private|shared",     S, NULL, MS_BIND | MS_PRIVATE | MS_SHARED, 0, 0, "rw,nosuid,nodev,noatime" },
	{ "bind, move",               S, NULL, MS_BIND | MS_MOVE, 0, 0, "rw,nosuid,nodev,noatime" },
	{ "bind, unknown bits",       S, NULL, MS_BIND | UNKNOWN | HIGH, 0, 0, "rw,nosuid,nodev,noatime" },
	{ "bind, unknown type",       S, "nosuchfs", MS_BIND, 0, 0, "rw,nosuid,nodev,noatime" },
	{ "bind, no source",          NULL, NULL, MS_BIND, 0, EINVAL, "-" },
	{ "bind, empty source",       "", NULL, MS_BIND, 0, EINVAL, "-" },
	{ "bind, source not there",   "/tmp/mdec.none", NULL, MS_BIND, 0, ENOENT, "-" },

	{ "type, private",            NULL, NULL, MS_PRIVATE, 1, 0, "rw,nosuid,nodev,noatime" },
	/* MS_PRIVATE's bit is one of the magic's, so it goes with it: a new mount with no type */
	{ "type, magic|private",      NULL, NULL, MGC | MS_PRIVATE, 1, EINVAL, "rw,nosuid,nodev,noatime" },
	{ "type, unbindable|rec",     NULL, NULL, MS_UNBINDABLE | MS_REC | MS_SILENT, 1, 0, "rw,nosuid,nodev,noatime unbindable" },
	{ "type, private|slave",      NULL, NULL, MS_PRIVATE | MS_SLAVE, 1, EINVAL, "rw,nosuid,nodev,noatime" },
	{ "type, private|ro",         NULL, NULL, MS_PRIVATE | MS_RDONLY, 1, EINVAL, "rw,nosuid,nodev,noatime" },
	{ "type, private|unknown",    NULL, NULL, MS_PRIVATE | UNKNOWN, 1, EINVAL, "rw,nosuid,nodev,noatime" },
	{ "type, private|move",       S, NULL, MS_PRIVATE | MS_MOVE, 1, EINVAL, "rw,nosuid,nodev,noatime" },
	{ "type, not a mount",        NULL, NULL, MS_PRIVATE, 0, EINVAL, "-" },

	{ "move",                     S, NULL, MS_MOVE, 0, 0, "rw,nosuid,nodev,noatime" },
	{ "move, magic|ro|rec",       S, NULL, MGC | MS_MOVE | MS_RDONLY | MS_REC, 0, 0, "rw,nosuid,nodev,noatime" },
	{ "move, no source",          NULL, NULL, MS_MOVE, 0, EINVAL, "-" },

	{ "remount, nothing kept",    NULL, NULL, MS_REMOUNT, 1, 0, "rw,noatime" },
	{ "remount, magic|ro",        NULL, NULL, MGC | MS_REMOUNT | MS_RDONLY, 1, 0, "ro,noatime" },
	{ "remount, private",         NULL, NULL, MS_REMOUNT | MS_PRIVATE | MS_NODEV, 1, 0, "rw,nodev,noatime" },
	{ "remount, move",            NULL, NULL, MS_REMOUNT | MS_MOVE, 1, 0, "rw,noatime" },
	{ "remount, relatime",        NULL, NULL, MS_REMOUNT | MS_RELATIME, 1, 0, "rw,relatime" },
	{ "remount, strictatime",     NULL, NULL, MS_REMOUNT | STRICT, 1, 0, "rw" },
	{ "remount, unknown bits",    NULL, NULL, MS_REMOUNT | UNKNOWN | HIGH, 1, 0, "rw,noatime" },
	{ "remount, bind|noexec",     NULL, NULL, MS_REMOUNT | MS_BIND | MS_NOEXEC, 1, 0, "rw,noexec,noatime" },
	{ "remount, not a mount",     NULL, NULL, MS_REMOUNT, 0, EINVAL, "-" },

	{ "source a bad pointer",     (char *)8, "tmpfs", 0, 0, EFAULT, "-" },
	{ "type a bad pointer",       S, (char *)8, MS_BIND, 0, EFAULT, "-" },
};

/* T's options, and " unbindable" when it is */
static void opts_of_t(char *out, size_t n)
{
	char line[1024], mp[256], opt[256];
	snprintf(out, n, "-");
	FILE *f = fopen("/proc/self/mountinfo", "r");
	while (f && fgets(line, sizeof line, f))
		if (sscanf(line, "%*d %*d %*s %*s %255s %255s", mp, opt) == 2 && !strcmp(mp, T))
			snprintf(out, n, "%s%s", opt, strstr(line, " unbindable") ? " unbindable" : "");
	if (f) fclose(f);
}

static int unprivileged(const char *what, const char *target, unsigned long flags, int want)
{
	pid_t p = fork();
	if (!p) {
		if (setgid(65534) || setuid(65534)) _exit(255);
		_exit(mount("none", target, "tmpfs", flags, NULL) ? errno : 0);
	}
	int st = 0;
	waitpid(p, &st, 0);
	int got = WEXITSTATUS(st);
	if (got != want) printf("FAIL user, %s: errno %d, want %d\n", what, got, want);
	return got != want;
}

int main(int argc, char **argv)
{
	int all = argc > 1 && !strcmp(argv[1], "-v"), bad = 0;
	if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) {
		printf("FAIL unshare: %s\n", strerror(errno));
		return 1;
	}
	mkdir(S, 0755);
	mkdir(T, 0755);
	for (unsigned i = 0; i < sizeof rows / sizeof *rows; i++) {
		const struct row *r = &rows[i];
		unsigned long base = MS_NOSUID | MS_NODEV | MS_NOATIME;
		if (mount("none", S, "tmpfs", base, NULL) || (r->pre && mount("none", T, "tmpfs", base, NULL))) {
			printf("FAIL %s: setup: %s\n", r->what, strerror(errno));
			return 1;
		}
		int e = mount(r->src, T, r->type, r->flags, NULL) ? errno : 0;
		char got[300];
		opts_of_t(got, sizeof got);
		int off = e != r->err || strcmp(got, r->opts);
		if (off || all)
			printf("%s %s: errno %d \"%s\", want %d \"%s\"\n", off ? "FAIL" : "ok", r->what, e, got, r->err, r->opts);
		bad += off;
		while (!umount2(T, MNT_DETACH)) ;
		while (!umount2(S, MNT_DETACH)) ;
	}
	/* names and flags are judged before the right to mount */
	bad += unprivileged("plain", T, 0, EPERM);
	bad += unprivileged("no such target", "/tmp/mdec.none", 0, ENOENT);
	bad += unprivileged("NOUSER", T, NOUSER, EINVAL);
	bad += unprivileged("bad target", (char *)8, 0, EFAULT);
	rmdir(S);
	rmdir(T);
	puts(bad ? "FAILED" : "OK");
	return bad != 0;
}
