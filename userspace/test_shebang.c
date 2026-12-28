/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* execve(2) #! interpreter handling + execute-permission enforcement:
 *  - a #!/bin/sh script run via execve is handed to the interpreter;
 *  - argv[1] passed by the shebang line reaches the interpreter as the script;
 *  - a script without the execute bit fails EACCES;
 *  - a script whose interpreter is a script: the outer interpreter comes first,
 *    then its option, the inner script, that one's option, the script, the rest. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <sys/wait.h>
#include <sys/stat.h>

static int write_file(const char *path, const char *data, mode_t mode)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
	if (fd < 0) return -1;
	size_t n = strlen(data);
	if (write(fd, data, n) != (ssize_t)n) { close(fd); return -1; }
	close(fd);
	chmod(path, mode);
	return 0;
}

/* what av[0], run with av, says: this program prints its arguments, one a line */
static int says(char **av, const char *want)
{
	int p[2];
	char got[1024];
	size_t n = 0;
	if (pipe(p)) return 0;
	pid_t pid = fork();
	if (!pid) {
		dup2(p[1], 1);
		close(p[0]); close(p[1]);
		execv(av[0], av);
		printf("errno %d\n", errno);
		fflush(stdout);
		_exit(1);
	}
	close(p[1]);
	for (ssize_t k; n < sizeof(got) - 1 && (k = read(p[0], got + n, sizeof(got) - 1 - n)) > 0; ) n += (size_t)k;
	got[n] = '\0';
	close(p[0]);
	waitpid(pid, NULL, 0);
	if (strcmp(got, want)) { printf("shebang-fail %s: got\n%swant\n%s", av[0], got, want); return 0; }
	return 1;
}

int main(int argc, char **argv)
{
	for (int k = 1; k < argc; k++) if (!strcmp(argv[k], "-args")) {   /* wherever it came to be */
		for (int i = 0; i < argc; i++) puts(argv[i]);
		return 0;
	}
	const char *script = "/tmp/sb_script.sh";
	if (write_file(script, "#!/bin/sh\necho shebang-ran\n", 0755) != 0) {
		printf("shebang-fail write\n"); return 0;
	}

	pid_t pid = fork();
	if (pid == 0) {
		int dn = open("/dev/null", O_WRONLY);
		if (dn >= 0) { dup2(dn, 1); dup2(dn, 2); }
		char *av[] = { (char *)script, NULL };
		char *ev[] = { NULL };
		execve(script, av, ev);
		_exit(127);              /* execve failed */
	}
	int st;
	waitpid(pid, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
		printf("shebang-fail exec exit=%d\n", WIFEXITED(st) ? WEXITSTATUS(st) : -1);
		return 0;
	}

	/* non-executable script must be rejected with EACCES */
	const char *nox = "/tmp/sb_nox.sh";
	if (write_file(nox, "#!/bin/sh\necho nope\n", 0644) != 0) {
		printf("shebang-fail write2\n"); return 0;
	}
	chmod(nox, 0644);
	char *av2[] = { (char *)nox, NULL };
	char *ev2[] = { NULL };
	errno = 0;
	execve(nox, av2, ev2);
	if (errno != EACCES) { printf("shebang-fail noexec errno=%d\n", errno); return 0; }

	/* sb_1 is run by this program, sb_2 by sb_1, sb_3 by sb_2 */
	char self[200], line[300], want[600];
	ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
	if (n <= 0) { printf("shebang-fail self\n"); return 0; }
	self[n] = '\0';
	snprintf(line, sizeof(line), "#!%s -args\n", self);
	if (write_file("/tmp/sb_1", line, 0755) || write_file("/tmp/sb_2", "#!/tmp/sb_1 two words\n", 0755) ||
	    write_file("/tmp/sb_3", "#!/tmp/sb_2\n", 0755)) { printf("shebang-fail write3\n"); return 0; }
	snprintf(want, sizeof(want), "%s\n-args\n/tmp/sb_1\na\nb c\n", self);
	int ok = says((char *[]){ "/tmp/sb_1", "a", "b c", NULL }, want);
	snprintf(want, sizeof(want), "%s\n-args\n/tmp/sb_1\ntwo words\n/tmp/sb_2\na\n", self);
	ok &= says((char *[]){ "/tmp/sb_2", "a", NULL }, want);
	snprintf(want, sizeof(want), "%s\n-args\n/tmp/sb_1\ntwo words\n/tmp/sb_2\n/tmp/sb_3\na\n", self);
	ok &= says((char *[]){ "/tmp/sb_3", "a", NULL }, want);
	if (!ok) return 0;

	printf("OK\n");
	return 0;
}
