/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /sys/class/backlight/intel_backlight as desktops and logind use it. Skipped where no
 * panel is. Leaves the brightness as it was. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DIR "/sys/class/backlight/intel_backlight/"
static int bad;
#define CHECK(c, what) do { int ok_ = (c); printf("%s: %s\n", ok_ ? "ok" : "FAIL", what); bad += !ok_; } while (0)

static long get(const char *f)
{
	char p[128], b[64] = "";
	snprintf(p, sizeof(p), DIR "%s", f);
	int fd = open(p, O_RDONLY);
	ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof(b) - 1);
	if (fd >= 0) close(fd);
	return n <= 0 ? -1 : atol(b);
}
static int put(const char *f, const char *v)
{
	char p[128];
	snprintf(p, sizeof(p), DIR "%s", f);
	int fd = open(p, O_WRONLY);
	if (fd < 0) return errno;
	int e = write(fd, v, strlen(v)) < 0 ? errno : 0;
	close(fd);
	return e;
}

int main(void)
{
	char v[32], link[256] = "";
	if (access(DIR, F_OK)) { printf("SKIP: no panel\n"); return 0; }
	long was = get("brightness"), max = get("max_brightness");
	printf("%ld of %ld\n", was, max);
	CHECK(max > 100 && was > 0 && was <= max, "a brightness within its range");
	CHECK(get("actual_brightness") > 0, "and what the panel has");
	CHECK(readlink(DIR "subsystem", link, sizeof(link) - 1) > 0 && strstr(link, "class/backlight"), "udev finds its class");
	CHECK(!access(DIR "uevent", R_OK), "and its uevent file");
	snprintf(v, sizeof(v), "%ld\n", max / 2);
	CHECK(put("brightness", v) == 0 && get("brightness") == max / 2 && get("actual_brightness") == max / 2, "half");
	CHECK(put("brightness", "0") == 0 && get("brightness") == 0 && get("actual_brightness") > 0, "0 is the least, not black");
	snprintf(v, sizeof(v), "%ld", max + 1);
	CHECK(put("brightness", v) == EINVAL && put("brightness", "x") == EINVAL && put("brightness", "") == 0, "nonsense is refused");
	CHECK(put("bl_power", "4") == 0 && get("actual_brightness") == 0 && get("bl_power") == 4, "off");
	snprintf(v, sizeof(v), "%ld", max / 4);
	CHECK(put("brightness", v) == 0 && get("actual_brightness") == 0, "a new value does not light it");
	CHECK(put("bl_power", "0") == 0 && get("actual_brightness") == max / 4, "on, with the new value");
	snprintf(v, sizeof(v), "%ld", was);
	CHECK(put("brightness", v) == 0 && get("brightness") == was, "as it was");
	printf(bad ? "FAIL: %d\n" : "OK\n", bad);
	return bad != 0;
}
