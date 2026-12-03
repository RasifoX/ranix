// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* mq_open and mq_unlink names the kernel refuses, as Linux 6.8 measured with
 * the raw calls: "" is ENOENT; a '/' anywhere, "." and ".." are EACCES.
 * Ranix said EACCES for "" and created queues named "." and "..". OK. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

int main(void)
{
	static const struct { const char *name; int err; } c[] = {
		{ "", ENOENT }, { "a/b", EACCES }, { "/abs", EACCES }, { "x/", EACCES }, { ".", EACCES }, { "..", EACCES },
	};
	for (unsigned i = 0; i < sizeof c / sizeof *c; i++) {
		errno = 0;
		long r = syscall(SYS_mq_open, c[i].name, O_CREAT | O_RDWR, 0600, NULL);
		if (r >= 0) { close((int)r); syscall(SYS_mq_unlink, c[i].name); FAIL("mq_open(\"%s\") made a queue", c[i].name); }
		if (errno != c[i].err) FAIL("mq_open(\"%s\"): %s, Linux says %s", c[i].name, strerror(errno), strerror(c[i].err));
		errno = 0;
		syscall(SYS_mq_unlink, c[i].name);
		if (errno != c[i].err) FAIL("mq_unlink(\"%s\"): %s, Linux says %s", c[i].name, strerror(errno), strerror(c[i].err));
	}
	puts("OK");
	return 0;
}
