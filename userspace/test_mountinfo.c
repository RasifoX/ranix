// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* The mount table as Linux writes it, which lsblk, findmnt and df read:
 * /proc/mounts "source mountpoint type options 0 0", source being what
 * mount(2) was given (a disk's /dev path, not the type), options the mount's
 * own (rw,nosuid,nodev,relatime...); /proc/self/mountinfo with a fixed ID per
 * mount, the parent's ID, and MAJ:MIN equal to st_dev of what is mounted, a
 * disk filesystem going by its disk's number (st_dev 8:3, the node's st_rdev).
 * Ranix wrote "ext2 / ext2 rw 0 0", parent 1 and 0:N for every mount, so lsblk
 * showed no mount points. Names with spaces come out as \040. Oldest first.
 * Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

#define MAXM 128
static struct ent { unsigned id, par, ma, mi; char mp[256], fs[32], src[160], opts[128]; } e[MAXM];
static int ne;

/* \040 and friends back to characters, in place */
static void unmangle(char *s)
{
	char *o = s;
	for (; *s; s++) {
		if (s[0] == '\\' && s[1] >= '0' && s[1] <= '3' && s[2] >= '0' && s[2] <= '7' && s[3] >= '0' && s[3] <= '7') {
			*o++ = (char)((s[1] - '0') * 64 + (s[2] - '0') * 8 + (s[3] - '0'));
			s += 3;
		} else {
			*o++ = *s;
		}
	}
	*o = 0;
}

static void read_mountinfo(void)
{
	FILE *f = fopen("/proc/self/mountinfo", "r");
	char l[1024];
	ne = 0;
	while (f && fgets(l, sizeof l, f) && ne < MAXM) {
		struct ent *x = &e[ne];
		char root[256];
		if (sscanf(l, "%u %u %u:%u %255s %255s %127s - %31s %159s", &x->id, &x->par, &x->ma, &x->mi,
		           root, x->mp, x->opts, x->fs, x->src) != 9) { CHECK(0, "mountinfo line: %s", l); continue; }
		unmangle(x->mp);
		unmangle(x->src);
		ne++;
	}
	if (f) fclose(f);
}

static int shadowed(int i)   /* a later mount on the same place hides this one */
{
	for (int j = i + 1; j < ne; j++) if (!strcmp(e[j].mp, e[i].mp)) return 1;
	return 0;
}

static void check_table(void)
{
	read_mountinfo();
	CHECK(ne > 2, "only %d mounts in mountinfo", ne);
	CHECK(ne && !strcmp(e[0].mp, "/"), "the first mount is %s, not /", ne ? e[0].mp : "");
	for (int i = 0; i < ne; i++) {
		int par = 0;
		for (int j = 0; j < ne; j++) {
			if (j != i && e[j].id == e[i].id) CHECK(0, "mount ID %u twice", e[i].id);
			if (e[j].id == e[i].par) par = 1;
		}
		CHECK(par || i == 0, "%s: parent ID %u not in the table", e[i].mp, e[i].par);
		struct stat st;
		if (shadowed(i) || stat(e[i].mp, &st)) continue;
		CHECK(major(st.st_dev) == e[i].ma && minor(st.st_dev) == e[i].mi, "%s: st_dev %u:%u, mountinfo %u:%u",
		      e[i].mp, major(st.st_dev), minor(st.st_dev), e[i].ma, e[i].mi);
		int disk = !strncmp(e[i].fs, "ext", 3) || !strcmp(e[i].fs, "vfat") || !strcmp(e[i].fs, "exfat") ||
		           !strcmp(e[i].fs, "iso9660") || !strcmp(e[i].fs, "ntfs");
		if (!disk) continue;
		struct stat ds;
		CHECK(!strncmp(e[i].src, "/dev/", 5) && stat(e[i].src, &ds) == 0 && S_ISBLK(ds.st_mode) && ds.st_rdev == st.st_dev,
		      "%s: source '%s' is not the disk it is on (st_dev %u:%u)", e[i].mp, e[i].src, major(st.st_dev), minor(st.st_dev));
		CHECK(e[i].ma != 0, "%s: a disk filesystem with major 0", e[i].mp);
	}
}

/* a mount of our own: what it shows in both tables */
static void check_own(void)
{
	char dir[] = "/tmp/mi a.XXXXXX";
	if (!mkdtemp(dir)) { CHECK(0, "mkdtemp"); return; }
	if (mount("mi-src", dir, "tmpfs", MS_NOSUID | MS_NODEV, "size=1m")) { CHECK(0, "mount tmpfs: errno %d", errno); rmdir(dir); return; }
	char want[400], esc[300], l[600];
	/* the space of the name as \040 */
	snprintf(esc, sizeof esc, "/tmp/mi\\040a.%s", dir + 10);
	/* Linux goes on with the superblock's options (",size=1024k,inode64") */
	snprintf(want, sizeof want, "mi-src %s tmpfs rw,nosuid,nodev,relatime", esc);
	size_t wl = strlen(want);
	FILE *f = fopen("/proc/mounts", "r");
	int seen = 0;
	while (f && fgets(l, sizeof l, f))
		if (!strncmp(l, want, wl) && (l[wl] == ' ' || l[wl] == ',') && strstr(l, " 0 0\n")) seen++;
	if (f) fclose(f);
	CHECK(seen == 1, "/proc/mounts lacks: %s", want);
	read_mountinfo();
	int me = -1, tmp = -1;
	for (int i = 0; i < ne; i++) {
		if (!strcmp(e[i].mp, dir)) me = i;
		if (!strcmp(e[i].mp, "/tmp") || (tmp < 0 && !strcmp(e[i].mp, "/"))) tmp = i;
	}
	CHECK(me >= 0 && me == ne - 1, "the new mount is not last in mountinfo (%d of %d)", me, ne);
	if (me >= 0) {
		CHECK(!strcmp(e[me].src, "mi-src") && !strcmp(e[me].fs, "tmpfs") && !strcmp(e[me].opts, "rw,nosuid,nodev,relatime"),
		      "mountinfo: source '%s' type '%s' options '%s'", e[me].src, e[me].fs, e[me].opts);
		CHECK(tmp >= 0 && e[me].par == e[tmp].id, "parent ID %u, the mount holding /tmp is %u", e[me].par, tmp >= 0 ? e[tmp].id : 0);
		unsigned id = e[me].id;
		read_mountinfo();
		CHECK(ne && e[ne - 1].id == id, "the mount ID changed between two reads");
	}
	umount(dir);
	rmdir(dir);
}

int main(void)
{
	check_table();
	check_own();
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
