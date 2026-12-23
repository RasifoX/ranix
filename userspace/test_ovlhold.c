/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What is open through an overlay outlives its name, whichever way that went:
 * in the overlay, or in the upper directory below it. After a lazy umount of the
 * overlay a file open there is still read and a directory open there still lists
 * its files; it may go while others walk through it; and once all is closed, the
 * filesystem below it goes with its data.
 * Root. Runs about two seconds. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SIZE 20000
#define WALKERS 3
#define ROUNDS 40
#define ROUND_MB 4

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } while (0)

static int make(const char *path, int fill, int blocks)
{
	static char buf[SIZE];
	int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644), ok = 1;
	if (fd < 0) return -1;
	memset(buf, fill, sizeof buf);
	while (blocks-- > 0) ok &= write(fd, buf, sizeof buf) == SIZE;
	close(fd);
	return ok ? 0 : -1;
}

/* every byte of the file open as fd is still fill */
static int holds(int fd, int fill)
{
	static char buf[SIZE];
	if (pread(fd, buf, sizeof buf, 0) != SIZE) return 0;
	for (int i = 0; i < SIZE; i++) if (buf[i] != (char)fill) return 0;
	return 1;
}

/* whatever was just freed is written over */
static void fill_memory(void)
{
	char p[64];
	for (int i = 0; i < 300; i++) { snprintf(p, sizeof p, "fill%d", i); make(p, 0x5a, 1); }
	for (int i = 0; i < 300; i++) { snprintf(p, sizeof p, "fill%d", i); unlink(p); }
}

static int overlay(void)
{
	mkdir("lower", 0755); mkdir("upper", 0755); mkdir("work", 0755); mkdir("ovl", 0755);
	return mount("none", "ovl", "overlay", 0, "lowerdir=lower,upperdir=upper,workdir=work");
}

static int count(DIR *d)
{
	int n = 0;
	for (struct dirent *e; (e = readdir(d)); ) n += e->d_name[0] != '.';
	return n;
}

static void names_go(void)
{
	if (make("ovl/x", 1, 1) || make("ovl/y", 2, 1) || mkdir("ovl/d", 0755)) FAIL("files in the overlay: %s", strerror(errno));
	int fx = open("ovl/x", O_RDONLY), fy = open("ovl/y", O_RDONLY);
	DIR *dd = opendir("ovl/d");
	if (unlink("ovl/x")) FAIL("unlink in the overlay: %s", strerror(errno));
	if (unlink("upper/y") || rmdir("upper/d")) FAIL("removal in the upper directory: %s", strerror(errno));
	fill_memory();
	if (fx < 0 || !holds(fx, 1)) FAIL("a file removed in the overlay lost its data while it was open there");
	if (fy < 0 || !holds(fy, 2)) FAIL("a file removed in the upper directory lost its data while it was open in the overlay");
	if (dd) { count(dd); closedir(dd); }
	close(fx);
	close(fy);
}

static void overlay_goes(void)
{
	if (mkdir("ovl/e", 0755) || make("ovl/e/z", 3, 1)) FAIL("a file in a directory: %s", strerror(errno));
	int fz = open("ovl/e/z", O_RDONLY);
	DIR *e = opendir("ovl/e");
	if (umount2("ovl", MNT_DETACH)) FAIL("lazy umount: %s", strerror(errno));
	fill_memory();
	if (!holds(fz, 3)) FAIL("a file open in the overlay lost its data with the umount");
	if (!e || count(e) != 1) FAIL("a directory open in the overlay lost its file with the umount");
	if (e) closedir(e);
	close(fz);
}

/* the overlay comes and goes for a second under those who walk through it */
static void walks(void)
{
	pid_t kid[WALKERS];
	for (int i = 0; i < WALKERS; i++)
		if ((kid[i] = fork()) == 0) {
			struct stat st;
			for (;;) {
				stat("ovl/e/z", &st);
				stat("ovl/none", &st);
				int fd = open("ovl/e", O_RDONLY | O_DIRECTORY);
				if (fd >= 0) close(fd);
			}
		}
	int n = 0;
	for (time_t end = time(NULL) + 2; time(NULL) < end; n++) {
		if (overlay()) { FAIL("overlay %d under walks: %s", n, strerror(errno)); break; }
		if (umount2("ovl", MNT_DETACH)) { FAIL("umount %d under walks: %s", n, strerror(errno)); break; }
	}
	for (int i = 0; i < WALKERS; i++) if (kid[i] > 0) { kill(kid[i], SIGKILL); waitpid(kid[i], NULL, 0); }
}

static long free_kb(void)
{
	char line[128];
	long kb = -1;
	FILE *f = fopen("/proc/meminfo", "r");
	while (f && fgets(line, sizeof line, f)) if (sscanf(line, "MemFree: %ld", &kb) == 1) break;
	if (f) fclose(f);
	return kb;
}

/* mounts and umounts an overlay with ROUND_MB of data on a tmpfs of its own */
static void rounds(const char *base)
{
	long before = free_kb();
	for (int i = 0; i < ROUNDS; i++) {
		if (chdir(base) || mount("none", base, "tmpfs", 0, NULL) || chdir(base)) { FAIL("tmpfs: %s", strerror(errno)); return; }
		if (overlay() || make("ovl/big", 4, ROUND_MB * 1000000 / SIZE)) FAIL("round %d: %s", i, strerror(errno));
		if (umount("ovl")) FAIL("umount of the overlay: %s", strerror(errno));
		if (chdir("/") || umount(base)) FAIL("umount of its filesystem: %s", strerror(errno));
	}
	long lost = (before - free_kb()) / 1024;
	if (lost > ROUNDS * ROUND_MB / 2) FAIL("%d overlays that are gone keep %ld MB", ROUNDS, lost);
}

int main(void)
{
	char base[64];
	setvbuf(stdout, NULL, _IONBF, 0);
	snprintf(base, sizeof base, "/tmp/ovlhold.%d", getpid());
	if (mkdir(base, 0755) || mount("none", base, "tmpfs", 0, NULL) || chdir(base)) { printf("FAIL %s: %s\nFAIL\n", base, strerror(errno)); return 1; }
	if (overlay()) FAIL("overlay: %s", strerror(errno));
	else { names_go(); overlay_goes(); walks(); }
	if (chdir("/") || umount(base)) FAIL("umount: %s", strerror(errno));
	if (!fails) rounds(base);
	rmdir(base);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
