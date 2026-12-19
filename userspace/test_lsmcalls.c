// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* The last x86_64 calls the probe listed as missing: lsm_list_modules,
 * lsm_get_self_attr, lsm_set_self_attr (Linux 6.8: 461, 459, 460),
 * set_mempolicy_home_node (5.17: 450) and map_shadow_stack (6.6: 453).
 * Linux: lsm_list_modules writes the active modules' IDs (capability, 100,
 * always among them) and their size in bytes, E2BIG with the size needed when
 * the buffer is short, EINVAL for flags; with no module that keeps process
 * attributes (SELinux 101, Smack 102, AppArmor 104), getting one sets the
 * size to 0 and answers EOPNOTSUPP, and so does setting a well-formed one;
 * attr 0, bad flags or a malformed context are EINVAL, a context over a page
 * E2BIG. set_mempolicy_home_node takes an online node only, flags 0 and an
 * aligned start (EINVAL), and passes mappings without a policy by (0).
 * map_shadow_stack is EOPNOTSUPP where the CPU or kernel has no user shadow
 * stacks. Ranix answered ENOSYS to all five. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define NR_HOME_NODE 450
#define NR_MAP_SHADOW_STACK 453
#define NR_GET_SELF_ATTR 459
#define NR_SET_SELF_ATTR 460
#define NR_LIST_MODULES 461
#define LSM_ATTR_CURRENT 100

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static int lsm(void)
{
	uint64_t ids[32];
	uint32_t size = 0;
	if (syscall(NR_LIST_MODULES, ids, &size, 0) != -1 || errno != E2BIG || !size || size % 8)
		FAIL("list, no room: %s size %u", strerror(errno), size);
	if (syscall(NR_LIST_MODULES, ids, &size, 1) != -1 || errno != EINVAL) FAIL("list flags 1: %s", strerror(errno));
	size = sizeof ids;
	long n = syscall(NR_LIST_MODULES, ids, &size, 0);
	if (n < 1 || size != n * 8) FAIL("list: %ld (%s) size %u", n, strerror(errno), size);
	int cap = 0, attrs = 0;
	for (long i = 0; i < n; i++) {
		cap |= ids[i] == 100;
		attrs |= ids[i] == 101 || ids[i] == 102 || ids[i] == 104;
	}
	if (!cap) FAIL("capability (100) not listed");

	unsigned char ctx[256];
	size = sizeof ctx;
	if (syscall(NR_GET_SELF_ATTR, 0, ctx, &size, 0) != -1 || errno != EINVAL) FAIL("get attr 0: %s", strerror(errno));
	if (syscall(NR_GET_SELF_ATTR, LSM_ATTR_CURRENT, ctx, &size, 2) != -1 || errno != EINVAL) FAIL("get flags 2: %s", strerror(errno));
	if (syscall(NR_GET_SELF_ATTR, LSM_ATTR_CURRENT, NULL, &size, 1) != -1 || errno != EINVAL) FAIL("get single, no ctx: %s", strerror(errno));
	if (!attrs) {
		if (syscall(NR_GET_SELF_ATTR, LSM_ATTR_CURRENT, ctx, &size, 0) != -1 || errno != EOPNOTSUPP || size)
			FAIL("get current: %s size %u", strerror(errno), size);
	}

	uint64_t set[5] = { 100, 0, 40, 8, 0 };
	if (syscall(NR_SET_SELF_ATTR, LSM_ATTR_CURRENT, set, 8, 0) != -1 || errno != EINVAL) FAIL("set, short: %s", strerror(errno));
	if (syscall(NR_SET_SELF_ATTR, LSM_ATTR_CURRENT, set, 40, 1) != -1 || errno != EINVAL) FAIL("set flags: %s", strerror(errno));
	if (syscall(NR_SET_SELF_ATTR, LSM_ATTR_CURRENT, set, 8192, 0) != -1 || errno != E2BIG) FAIL("set, over a page: %s", strerror(errno));
	set[3] = 16;
	if (syscall(NR_SET_SELF_ATTR, LSM_ATTR_CURRENT, set, 40, 0) != -1 || errno != EINVAL) FAIL("set, ctx_len past len: %s", strerror(errno));
	set[3] = 8;
	if (!attrs && (syscall(NR_SET_SELF_ATTR, LSM_ATTR_CURRENT, set, 40, 0) != -1 || errno != EOPNOTSUPP))
		FAIL("set current: %s", strerror(errno));
	return 0;
}

int main(void)
{
	if (lsm()) return 1;
	char *p = mmap(NULL, 2 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (syscall(NR_HOME_NODE, p, 8192, 0, 0)) FAIL("home node 0: %s", strerror(errno));
	if (syscall(NR_HOME_NODE, p, 8192, 4096, 0) != -1 || errno != EINVAL) FAIL("home node 4096: %s", strerror(errno));
	if (syscall(NR_HOME_NODE, p, 8192, 0, 1) != -1 || errno != EINVAL) FAIL("home node flags: %s", strerror(errno));
	if (syscall(NR_HOME_NODE, p + 1, 8192, 0, 0) != -1 || errno != EINVAL) FAIL("home node unaligned: %s", strerror(errno));
	if (syscall(NR_HOME_NODE, p, 0, 0, 0)) FAIL("home node, len 0: %s", strerror(errno));
#ifdef __x86_64__
	if (syscall(NR_MAP_SHADOW_STACK, 0, 4096, 0) != -1 || errno != EOPNOTSUPP)
		FAIL("map_shadow_stack: %s", strerror(errno));
#endif
	printf("OK\n");
	return 0;
}
