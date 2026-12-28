/* SPDX-License-Identifier: EUPL-1.2 */
/* win_sys.c: what a Windows program asks of the desktop beside windows: open a document or a link, put a file into the waste bin */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define API __attribute__((visibility("default")))
extern char **environ;

/*
 * 0 = somebody took it. A shell starts the opener in the background and ends,
 * so nobody here has to wait for it, and this process is not copied. The name
 * goes as an argument, never as a part of the command.
 */
API int rx_open(const char *what)
{
	static const char cmd[] = "o=${RXWIN_OPEN:-xdg-open}; command -v \"$o\" >/dev/null 2>&1 || { o=gio; command -v gio >/dev/null 2>&1 || exit 127; set -- open \"$1\"; }; "
		"if command -v setsid >/dev/null 2>&1; then setsid \"$o\" \"$@\"; else \"$o\" \"$@\"; fi </dev/null >/dev/null 2>&1 &";
	char full[PATH_MAX + 2];
	posix_spawnattr_t a;
	posix_spawn_file_actions_t f;
	sigset_t none;
	pid_t c;
	int st = -1;
	if (!*what) return -1;
	/* a file name must not look like an option */
	if (*what == '-') { snprintf(full, sizeof full, "./%s", what); what = full; }
	char *const argv[] = { "sh", "-c", (char *)cmd, "sh", (char *)what, NULL };
	sigemptyset(&none);
	posix_spawnattr_init(&a);
	posix_spawnattr_setflags(&a, POSIX_SPAWN_SETSIGMASK);
	posix_spawnattr_setsigmask(&a, &none);
	posix_spawn_file_actions_init(&f);
	posix_spawn_file_actions_addclosefrom_np(&f, 3);
	int err = posix_spawn(&c, "/bin/sh", &f, &a, argv, environ);
	posix_spawn_file_actions_destroy(&f);
	posix_spawnattr_destroy(&a);
	if (err) return err;
	while (waitpid(c, &st, 0) < 0) if (errno != EINTR) return 0;   /* somebody else took the answer */
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* ---- the waste bin, as freedesktop.org describes it ------------------------------------------------------------------------------- */

static void enc(FILE *f, const char *s)
{
	for (; *s; s++) if ((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') || strchr("/-_.~", *s)) fputc(*s, f); else fprintf(f, "%%%02X", (unsigned char)*s);
}
static int bin_in(const char *dir, const char *top, const char *file)
{
	char d[PATH_MAX], to[PATH_MAX], info[PATH_MAX];
	const char *name = strrchr(file, '/');
	name = name ? name + 1 : file;
	if (snprintf(d, sizeof d, "%s/files", dir) >= (int)sizeof d) return -1;
	mkdir(dir, 0700);
	mkdir(d, 0700);
	snprintf(d, sizeof d, "%s/info", dir);
	mkdir(d, 0700);
	for (int i = 1; i < 10000; i++) {
		char n[NAME_MAX + 16];
		if (i == 1) snprintf(n, sizeof n, "%.200s", name); else snprintf(n, sizeof n, "%.200s.%d", name, i);
		if (snprintf(info, sizeof info, "%s/info/%s.trashinfo", dir, n) >= (int)sizeof info || snprintf(to, sizeof to, "%s/files/%s", dir, n) >= (int)sizeof to) return -1;
		int fd = open(info, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
		if (fd < 0) { if (errno == EEXIST) continue; return -1; }
		FILE *f = fdopen(fd, "w");
		time_t now = time(NULL);
		struct tm tm;
		char when[40];
		localtime_r(&now, &tm);
		strftime(when, sizeof when, "%Y-%m-%dT%H:%M:%S", &tm);
		fputs("[Trash Info]\nPath=", f);
		size_t tl = top ? strlen(top) : 0;
		enc(f, top && !strncmp(file, top, tl) && file[tl] == '/' ? file + tl + 1 : file);
		fprintf(f, "\nDeletionDate=%s\n", when);
		if (fclose(f) || access(to, F_OK) == 0 || rename(file, to)) { int e = errno; unlink(info); errno = e; return -1; }
		return 0;
	}
	return -1;
}
API int rx_trash(const char *file)
{
	char dir[PATH_MAX], top[PATH_MAX];
	struct stat f, s;
	const char *data = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
	if (*file != '/' || lstat(file, &f)) return -1;
	if (data && *data == '/') snprintf(dir, sizeof dir, "%s", data);
	else if (home && *home == '/') { snprintf(dir, sizeof dir, "%s/.local", home); mkdir(dir, 0700); snprintf(dir, sizeof dir, "%s/.local/share", home); }
	else return -1;
	mkdir(dir, 0700);
	if (strlen(dir) + 8 > sizeof dir) return -1;
	strcat(dir, "/Trash");
	if (!bin_in(dir, NULL, file)) return 0;
	if (errno != EXDEV) return -1;
	/* on another file system: a bin of the user at its top */
	snprintf(top, sizeof top, "%s", file);
	for (;;) {
		char *k = strrchr(top, '/');
		if (!k || k == top) return -1;
		char up[PATH_MAX];
		*k = 0;
		snprintf(up, sizeof up, "%s", top);
		char *u = strrchr(up, '/');
		if (!u) return -1;
		if (u == up) u[1] = 0; else *u = 0;
		if (stat(up, &s) || s.st_dev != f.st_dev) break;
	}
	if (snprintf(dir, sizeof dir, "%s/.Trash-%d", top, (int)getuid()) >= (int)sizeof dir) return -1;
	return bin_in(dir, top, file);
}
