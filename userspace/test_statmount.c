// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* statmount (457) and listmount (458), Linux 6.8, with statx's
 * STATX_MNT_ID_UNIQUE (6.8) that names mounts for them. Linux: a mount's
 * unique ID is above 2^31; statmount fills what the request mask asks for and
 * says so in mask (device and magic, IDs and attributes, fs type, mount point
 * and source as strings after the 512-byte struct); a buffer with no room for
 * the strings is EOVERFLOW; flags, a short request or an ID at or below 2^31
 * are EINVAL; an ID no mount has is ENOENT. listmount answers the mounts below
 * one (LSMT_ROOT: all, the root included) in ascending ID order after param,
 * descending with LISTMOUNT_REVERSE. Ranix answered ENOSYS. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define NR_STATMOUNT 457
#define NR_LISTMOUNT 458
#define MNT_ID_UNIQUE 0x4000
#define LSMT_ROOT 0xffffffffffffffffULL
#define SB_BASIC 0x1
#define MNT_BASIC 0x2
#define MNT_ROOT 0x8
#define MNT_POINT 0x10
#define FS_TYPE 0x20
#define SB_SOURCE 0x200
#define OFFSET (1ULL << 31)

struct req { uint32_t size, spare; uint64_t mnt_id, param; };
struct sm {
	uint32_t size, mnt_opts; uint64_t mask; uint32_t sb_dev_major, sb_dev_minor; uint64_t sb_magic;
	uint32_t sb_flags, fs_type; uint64_t mnt_id, mnt_parent_id; uint32_t mnt_id_old, mnt_parent_id_old;
	uint64_t mnt_attr, mnt_propagation, mnt_peer_group, mnt_master, propagate_from;
	uint32_t mnt_root, mnt_point; uint64_t mnt_ns_id; uint32_t fs_subtype, sb_source;
	uint64_t rest[48]; char str[];
};

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

/* statx by the raw call, the kernel's layout (stx_mask at 0, stx_mnt_id at
 * 0x90): the mount ID for mask, 0 if it is not in the answer */
static uint64_t statx_id(const char *path, unsigned mask)
{
	unsigned char sx[256];
	memset(sx, 0, sizeof sx);
	if (syscall(SYS_statx, AT_FDCWD, path, 0, mask, sx)) return 0;
	uint32_t got;
	uint64_t id;
	memcpy(&got, sx, sizeof got);
	memcpy(&id, sx + 0x90, sizeof id);
	return (got & mask) ? id : 0;
}

static uint64_t uid_of(const char *path, uint32_t *old)
{
	if (old) *old = (uint32_t)statx_id(path, 0x1000 /* STATX_MNT_ID */);
	return statx_id(path, MNT_ID_UNIQUE);
}

static long smount(uint64_t id, uint64_t mask, void *buf, size_t sz)
{
	struct req r = { sizeof r, 0, id, mask };
	return syscall(NR_STATMOUNT, &r, buf, sz, 0);
}

static long lmount(uint64_t id, uint64_t last, uint64_t *ids, size_t n, unsigned fl)
{
	struct req r = { sizeof r, 0, id, last };
	return syscall(NR_LISTMOUNT, &r, ids, n, fl);
}

static int has(const uint64_t *ids, long n, uint64_t id)
{
	for (long i = 0; i < n; i++) if (ids[i] == id) return 1;
	return 0;
}

static int errors(uint64_t root)
{
	char buf[4096];
	struct req r = { sizeof r, 0, root, SB_BASIC };
	if (syscall(NR_STATMOUNT, &r, buf, sizeof buf, 1) != -1 || errno != EINVAL) FAIL("flags 1: %s", strerror(errno));
	r.size = 8;
	if (syscall(NR_STATMOUNT, &r, buf, sizeof buf, 0) != -1 || errno != EINVAL) FAIL("short request: %s", strerror(errno));
	r.size = sizeof r; r.spare = 1;
	if (syscall(NR_STATMOUNT, &r, buf, sizeof buf, 0) != -1 || errno != EINVAL) FAIL("spare: %s", strerror(errno));
	if (smount(5, SB_BASIC, buf, sizeof buf) != -1 || errno != EINVAL) FAIL("old-style ID: %s", strerror(errno));
	if (smount(OFFSET + 0x7ffffff0, SB_BASIC, buf, sizeof buf) != -1 || errno != ENOENT) FAIL("no such ID: %s", strerror(errno));
	if (smount(root, FS_TYPE, buf, 512) != -1 || errno != EOVERFLOW) FAIL("no room for strings: %s", strerror(errno));
	struct sm *s = (struct sm *)buf;
	if (smount(root, SB_BASIC, buf, 512) || s->size != 512) FAIL("struct only: size %u %s", s->size, strerror(errno));
	uint64_t ids[4];
	if (lmount(LSMT_ROOT, 0, ids, 4, 2) != -1 || errno != EINVAL) FAIL("listmount flags 2: %s", strerror(errno));
	if (lmount(OFFSET + 0x7ffffff0, 0, ids, 4, 0) != -1 || errno != ENOENT) FAIL("listmount no such ID: %s", strerror(errno));
	return 0;
}

int main(void)
{
	uint32_t rold;
	uint64_t root = uid_of("/", &rold);
	if (root <= OFFSET) FAIL("statx STATX_MNT_ID_UNIQUE of /: %llx", (unsigned long long)root);
	static char buf[4096];
	struct sm *s = (struct sm *)buf;
	if (smount(root, SB_BASIC | MNT_BASIC | MNT_ROOT | MNT_POINT | FS_TYPE, buf, sizeof buf))
		FAIL("statmount /: %s", strerror(errno));
	if ((s->mask & 0x3b) != 0x3b || s->mnt_id != root || s->mnt_id_old != rold || strcmp(s->str + s->mnt_point, "/"))
		FAIL("statmount /: mask %llx id %llx old %u point %s", (unsigned long long)s->mask,
		     (unsigned long long)s->mnt_id, s->mnt_id_old, s->str + s->mnt_point);
	if (errors(root)) return 1;

	char dir[] = "/tmp/smntXXXXXX", sub[64];
	if (!mkdtemp(dir)) FAIL("mkdtemp");
	if (mount("statsrc", dir, "tmpfs", MS_RDONLY | MS_NOSUID, NULL)) FAIL("mount: %s", strerror(errno));
	uint64_t t = uid_of(dir, NULL);
	memset(buf, 0, sizeof buf);
	if (smount(t, SB_BASIC | MNT_BASIC | MNT_POINT | FS_TYPE | SB_SOURCE, buf, sizeof buf)) FAIL("statmount tmpfs: %s", strerror(errno));
	if (strcmp(s->str + s->fs_type, "tmpfs") || strcmp(s->str + s->mnt_point, dir) || s->sb_magic != 0x01021994 ||
	    !(s->mnt_attr & 1) || !(s->mnt_attr & 2) || !(s->sb_flags & 1) || s->mnt_id != t ||
	    s->mnt_parent_id != uid_of("/tmp", NULL) || !(s->mask & SB_SOURCE) || strcmp(s->str + s->sb_source, "statsrc"))
		FAIL("statmount tmpfs: type %s point %s magic %llx attr %llx", s->str + s->fs_type,
		     s->str + s->mnt_point, (unsigned long long)s->sb_magic, (unsigned long long)s->mnt_attr);
	if (s->size <= 512) FAIL("size %u holds no strings", s->size);

	umount(dir);
	if (mount("none", dir, "tmpfs", 0, NULL)) FAIL("mount: %s", strerror(errno));
	t = uid_of(dir, NULL);
	snprintf(sub, sizeof sub, "%s/in", dir);
	mkdir(sub, 0755);
	if (mount("none", sub, "tmpfs", 0, NULL)) FAIL("mount inside: %s", strerror(errno));
	uint64_t in = uid_of(sub, NULL);

	uint64_t all[512], one[512];
	long n = lmount(LSMT_ROOT, 0, all, 512, 0);
	if (n < 3 || !has(all, n, root) || !has(all, n, t) || !has(all, n, in)) FAIL("listmount root: %ld", n);
	for (long i = 1; i < n; i++) if (all[i] <= all[i - 1]) FAIL("listmount out of order");
	long m = 0;
	for (uint64_t last = 0; m < 512; m++) {   /* one at a time, param the last seen */
		if (lmount(LSMT_ROOT, last, one + m, 1, 0) != 1) break;
		last = one[m];
	}
	if (m != n || memcmp(one, all, n * sizeof *all)) FAIL("paged listmount: %ld of %ld", m, n);
	if (lmount(LSMT_ROOT, 0, one, 512, 1) != n || one[0] != all[n - 1] || one[n - 1] != all[0]) FAIL("reverse listmount");
	if (lmount(t, 0, one, 512, 0) != 1 || one[0] != in) FAIL("listmount below tmpfs");
	n = lmount(root, 0, one, 512, 0);
	if (has(one, n, root) || !has(one, n, in)) FAIL("listmount below /: %ld", n);

	umount(sub);
	umount(dir);
	if (smount(in, SB_BASIC, buf, sizeof buf) != -1 || errno != ENOENT) FAIL("unmounted: %s", strerror(errno));
	rmdir(dir);
	printf("OK\n");
	return 0;
}
