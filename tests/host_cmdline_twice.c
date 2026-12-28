/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * An option given twice on the kernel command line: the later one holds, as on
 * Linux (boot loaders and people add at the end to change what stands before).
 * sh tests/host_cmdline_twice.sh compiles this around the lookup functions of
 * kernel/cmdline.c. */
#include <stdio.h>
#include <string.h>

#define EXPORT(f)
static char _cmdline[2048];
static unsigned char asked[2048];
#include CMDLINE_LOOKUP

static int fails;
static void want(const char *line, const char *key, const char *val)
{
	char b[64] = "(none)";
	snprintf(_cmdline, sizeof(_cmdline), "%s", line);
	cmdline_get(key, b, sizeof(b));
	int bad = strcmp(b, val) != 0;
	fails += bad;
	printf("%s \"%s\": %s is \"%s\", wanted \"%s\"\n", bad ? "FAIL" : "PASS", line, key, b, val);
}

int main(void)
{
	want("root=/dev/a", "root", "/dev/a");
	want("root=/dev/a ro root=/dev/b", "root", "/dev/b");
	want("panic=10 quiet panic=30", "panic", "30");
	want("rootwait rootwait=5", "rootwait", "5");
	want("root=/dev/a root", "root", "/dev/a");
	return fails != 0;
}
