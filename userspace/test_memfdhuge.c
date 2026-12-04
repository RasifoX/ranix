// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* memfd_create(MFD_HUGETLB), as Linux: with the default size or one that
 * /sys/kernel/mm/hugepages lists, a file; with a size it does not list, ENODEV.
 * Ranix refused every MFD_HUGETLB with EINVAL (LTP memfd_create03/04). Writes
 * no pool setting. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)
#define MFD_HUGETLB_ 4u

static int mfd(unsigned flags) { return (int)syscall(SYS_memfd_create, "huge", flags); }

int main(void)
{
	if (access("/sys/kernel/mm/hugepages", F_OK)) { puts("OK"); return 0; }   /* no huge pages here */
	int fd = mfd(MFD_HUGETLB_);
	if (fd < 0) FAIL("MFD_HUGETLB: %s", strerror(errno));
	close(fd);
	if (access("/sys/kernel/mm/hugepages/hugepages-2048kB", F_OK) == 0) {
		fd = mfd(MFD_HUGETLB_ | (21u << 26));
		if (fd < 0) FAIL("MFD_HUGETLB | MFD_HUGE_2MB: %s", strerror(errno));
		close(fd);
	}
	static const struct { unsigned shift; const char *dir; } odd[] = {
		{ 16, "/sys/kernel/mm/hugepages/hugepages-64kB" }, { 34, "/sys/kernel/mm/hugepages/hugepages-16777216kB" } };
	for (int i = 0; i < 2; i++) {
		if (access(odd[i].dir, F_OK) == 0) continue;
		errno = 0;
		fd = mfd(MFD_HUGETLB_ | (odd[i].shift << 26));
		if (fd >= 0 || errno != ENODEV) FAIL("MFD_HUGETLB with an absent size (2^%u): %s, Linux ENODEV", odd[i].shift, fd >= 0 ? "a file" : strerror(errno));
	}
	errno = 0;
	if (mfd(21u << 26) != -1 || errno != EINVAL) FAIL("a size without MFD_HUGETLB: %s, Linux EINVAL", strerror(errno));
	puts("OK");
	return 0;
}
