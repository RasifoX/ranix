/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Batteries by ACPI methods (drivers/acpi/battery.c) on a machine whose tables have
 * tests/acpi_battery/bat.asl, started with ranix.acpi_battery=1. Skipped elsewhere. */
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int bad;
static const char *get(const char *dev, const char *f)
{
	static char b[256];
	char p[128];
	snprintf(p, sizeof(p), "/sys/class/power_supply/%s/%s", dev, f);
	int fd = open(p, O_RDONLY);
	ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof(b) - 1);
	if (fd >= 0) close(fd);
	b[n > 0 ? n : 0] = 0;
	b[strcspn(b, "\n")] = 0;
	return n < 0 ? "(none)" : b;
}
static void want(const char *dev, const char *f, const char *v)
{
	const char *g = get(dev, f);
	int ok = !strcmp(g, v);
	printf("%s: %s/%s = \"%s\"%s%s\n", ok ? "ok" : "FAIL", dev, f, g, ok ? "" : ", expected ", ok ? "" : v);
	bad += !ok;
}

int main(void)
{
	for (int i = 0; i < 50 && access("/sys/class/power_supply/AC2", F_OK) && access("/sys/class/power_supply/ACAD", F_OK); i++) usleep(100000);
	if (access("/sys/class/power_supply/BAT2", F_OK)) { printf("SKIP: not the test's machine\n"); return 0; }
	want("BAT1", "type", "Battery");
	want("BAT1", "present", "1");
	want("BAT1", "status", "Discharging");
	want("BAT1", "charge_full", "5000000");
	want("BAT1", "charge_full_design", "13620000");   /* 0x3534, from the controller */
	want("BAT1", "voltage_now", "11800000");
	want("BAT1", "current_now", "1500000");
	want("BAT1", "capacity", "59");          /* 2990 of 5000: the method ran once, read the HPET */
	want("BAT2", "energy_full", "48000000");
	want("BAT2", "status", "Unknown");       /* its _BST writes kernel RAM and is stopped there */
	want("BAT2", "capacity", "(none)");
	want("BAT3", "voltage_now", "12000000"); /* its _BIF fails: a number without a unit is not shown */
	want("BAT3", "status", "Discharging");
	want("BAT3", "energy_now", "(none)");
	want("BAT3", "charge_now", "(none)");
	want("BAT3", "current_now", "(none)");
	want("ACAD", "online", "1");
	want("AC2", "type", "(none)");           /* its _PSR writes the SMI port */
	/* the listing has each once */
	char names[128] = "";
	DIR *d = opendir("/sys/class/power_supply");
	for (struct dirent *e; d && (e = readdir(d));)
		if (e->d_name[0] != '.' && strlen(names) < 100) { strcat(names, e->d_name); strcat(names, " "); }
	int ok = !strcmp(names, "BAT1 BAT2 BAT3 ACAD ");
	printf("%s: listed: %s\n", ok ? "ok" : "FAIL", names);
	bad += !ok;
	printf(bad ? "FAIL: %d\n" : "OK\n", bad);
	return bad != 0;
}
