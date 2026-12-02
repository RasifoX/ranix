// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* /proc/sys/vm/drop_caches and min_free_kbytes, as Linux: drop_caches is
 * write-only (0200), takes 1..4 (0 and 5 are EINVAL; 4 alone drops nothing);
 * min_free_kbytes reads a positive number and takes its own value back, but
 * not a negative one. Ranix had neither (LTP futex_wake04, cachestat03,
 * setsockopt11 broke opening them). Root; nothing here changes the machine.
 * OK. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/utsname.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static int put(const char *p, const char *v)
{
	int fd = open(p, O_WRONLY);
	if (fd < 0) return -errno;
	int r = write(fd, v, strlen(v)) == (ssize_t)strlen(v) ? 0 : -errno;
	close(fd);
	return r;
}

int main(void)
{
	if (geteuid() != 0) { puts("OK"); return 0; }
	struct stat st;
	if (stat("/proc/sys/vm/drop_caches", &st)) FAIL("no drop_caches: errno %d", errno);
	if ((st.st_mode & 0777) != 0200) FAIL("drop_caches mode %o", st.st_mode & 0777);
	if (put("/proc/sys/vm/drop_caches", "4\n")) FAIL("drop_caches 4: %d", put("/proc/sys/vm/drop_caches", "4\n"));
	if (put("/proc/sys/vm/drop_caches", "0\n") != -EINVAL) FAIL("drop_caches 0 not EINVAL");
	struct utsname u;
	if (uname(&u) == 0 && strstr(u.release, "ranix")) {   /* a real drop: on Ranix only, never on a live Linux box */
		/* with a block of an ext2 file mapped: a mapped block went round the
		 * eviction walk for ever when everything was asked */
		FILE *m = fopen("/proc/mounts", "r");
		char dev[128], dir[128], type[32], l[512];
		void *map = NULL;
		while (m && fgets(l, sizeof l, m))
			if (sscanf(l, "%127s %127s %31s", dev, dir, type) == 3 && !strcmp(type, "ext2") && !map) {
				char path[200];
				snprintf(path, sizeof path, "%s/.vmsysctl.%d", dir, getpid());
				int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
				if (fd < 0) continue;
				char blk[4096];
				memset(blk, 'v', sizeof blk);
				if (write(fd, blk, sizeof blk) == sizeof blk) {
					map = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
					if (map == MAP_FAILED) map = NULL; else (void)*(volatile char *)map;
				}
				close(fd);
				unlink(path);
			}
		if (m) fclose(m);
		sync();
		for (int i = 0; i < 3; i++)
			if (put("/proc/sys/vm/drop_caches", "3\n")) FAIL("drop_caches 3: %d", put("/proc/sys/vm/drop_caches", "3\n"));
		if (map && *(volatile char *)map != 'v') FAIL("the mapped page changed");
		if (map) munmap(map, 4096);
	}
	if (put("/proc/sys/vm/drop_caches", "5\n") != -EINVAL) FAIL("drop_caches 5 not EINVAL");
	FILE *f = fopen("/proc/sys/vm/min_free_kbytes", "r");
	long kb = 0;
	if (!f || fscanf(f, "%ld", &kb) != 1 || kb <= 0) FAIL("min_free_kbytes read %ld", kb);
	fclose(f);
	char v[32];
	snprintf(v, sizeof v, "%ld\n", kb);
	if (put("/proc/sys/vm/min_free_kbytes", v)) FAIL("min_free_kbytes write back: %d", put("/proc/sys/vm/min_free_kbytes", v));
	/* only a refused value: a valid one would change the running machine */
	if (put("/proc/sys/vm/min_free_kbytes", "-1\n") != -EINVAL) FAIL("min_free_kbytes -1 not EINVAL");
	puts("OK");
	return 0;
}
