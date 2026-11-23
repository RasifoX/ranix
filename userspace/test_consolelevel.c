/* SPDX-License-Identifier: EUPL-1.2 */
/* The console's log level, as Linux: dmesg -n (syslog action 8), -D and -E
 * (6, 7) change what reaches the console, /proc/sys/kernel/printk shows and
 * sets it. They answered 0 and changed nothing, so a boot script could not
 * quiet the console before giving it to a person. Prints OK. */
#include <stdio.h>
#include <errno.h>
#include <sys/klog.h>

static int level(void)
{
	FILE *f = fopen("/proc/sys/kernel/printk", "r");
	int v = -1;
	if (f) { if (fscanf(f, "%d", &v) != 1) v = -1; fclose(f); }
	return v;
}

static int set_proc(const char *s)
{
	FILE *f = fopen("/proc/sys/kernel/printk", "w");
	if (!f) return -1;
	int r = fputs(s, f) < 0 ? -1 : 0;
	return fclose(f) ? -1 : r;
}

int main(void)
{
	int start = level();
	if (start < 1) { printf("FAIL: /proc/sys/kernel/printk unreadable\n"); return 1; }
	int bad = 0;
	if (klogctl(8, NULL, 5) || level() != 5) { printf("FAIL: dmesg -n 5 gave %d\n", level()); bad = 1; }
	if (!bad && (klogctl(8, NULL, 9) != -1 || errno != EINVAL)) { printf("FAIL: dmesg -n 9 not EINVAL\n"); bad = 1; }
	if (!bad && (klogctl(6, NULL, 0) || level() != 4)) { printf("FAIL: console off gave %d, want 4\n", level()); bad = 1; }
	if (!bad && (klogctl(7, NULL, 0) || level() != 5)) { printf("FAIL: console on gave %d, want 5 back\n", level()); bad = 1; }
	if (!bad && (set_proc("8\n") || level() != 8)) { printf("FAIL: printk write 8 gave %d\n", level()); bad = 1; }
	char back[4] = { (char)('0' + start), '\n', 0, 0 };
	set_proc(back);
	if (bad) return 1;
	printf("OK\n");
	return 0;
}
