/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The LSM calls of Linux 6.8: lsm_list_modules, lsm_get_self_attr and
 * lsm_set_self_attr (459-461). Ranix's security modules are the ones Linux
 * would list as capability (ID 100) and landlock (110): those two IDs are what
 * lsm_list_modules answers, in that order. Neither keeps process attributes
 * (the SELinux and AppArmor kind), so getting or setting one is EOPNOTSUPP
 * once the arguments pass Linux's checks, as on a Linux kernel with only
 * those modules. Included from kernel/syscall.c. */

#define LSM_ID_CAPABILITY 100
#define LSM_ID_LANDLOCK   110
#define LSM_FLAG_SINGLE   0x0001
#define LSM_CTX_HEADER    32   /* struct lsm_ctx: id, flags, len, ctx_len */

static const uint64_t lsm_ids[] = { LSM_ID_CAPABILITY, LSM_ID_LANDLOCK };

/* lsm_list_modules(ids, size, flags): *size too small is E2BIG with the size
 * needed written back; else the IDs, *size their bytes, and their number. */
static long sys_lsm_list_modules(uint64_t *uids, uint32_t *usize, uint32_t flags)
{
	if (flags) return -EINVAL;
	uint32_t have, need = sizeof lsm_ids;
	if (copy_from_user(&have, usize, sizeof have)) return -EFAULT;
	if (copy_to_user(usize, &need, sizeof need)) return -EFAULT;
	if (have < need) return -E2BIG;
	if (copy_to_user(uids, lsm_ids, sizeof lsm_ids)) return -EFAULT;
	return (long)(sizeof lsm_ids / sizeof lsm_ids[0]);
}

/* lsm_get_self_attr(attr, ctx, size, flags): no module has an attribute, so
 * *size becomes 0 and the answer is EOPNOTSUPP. attr 0 (LSM_ATTR_UNDEF), flags
 * other than LSM_FLAG_SINGLE, or LSM_FLAG_SINGLE without a context naming a
 * module are EINVAL first, as Linux's security_getselfattr. */
static long sys_lsm_get_self_attr(unsigned attr, const void *uctx, uint32_t *usize, uint32_t flags)
{
	if (!attr || (flags & ~(uint32_t)LSM_FLAG_SINGLE)) return -EINVAL;
	uint32_t left, zero = 0;
	if (copy_from_user(&left, usize, sizeof left)) return -EFAULT;
	if (flags) {
		uint64_t id;
		if (!uctx) return -EINVAL;
		if (copy_from_user(&id, uctx, sizeof id)) return -EFAULT;
		if (!id) return -EINVAL;
	}
	if (copy_to_user(usize, &zero, sizeof zero)) return -EFAULT;
	return -EOPNOTSUPP;
}

/* lsm_set_self_attr(attr, ctx, size, flags): the context is read and checked
 * as Linux's security_setselfattr does (EINVAL, E2BIG past a page, EFAULT);
 * no module takes it: EOPNOTSUPP. */
static long sys_lsm_set_self_attr(unsigned attr, const void *uctx, uint32_t size, uint32_t flags)
{
	if (!attr || flags) return -EINVAL;
	if (size < LSM_CTX_HEADER) return -EINVAL;
	if (size > PAGE_SIZE) return -E2BIG;
	uint64_t h[4];   /* id, flags, len, ctx_len */
	if (copy_from_user(h, uctx, sizeof h)) return -EFAULT;
	if (!access_ok(uctx, size)) return -EFAULT;
	if (size < h[2] || h[3] > size - LSM_CTX_HEADER || h[3] > h[2] || h[2] - h[3] < LSM_CTX_HEADER)
		return -EINVAL;
	return -EOPNOTSUPP;
}

static int syscall_lsm(long n, const long *a, long *ret)
{
	switch (n) {
	case SYS_ARCH_LSM_GET_SELF_ATTR: *ret = sys_lsm_get_self_attr((unsigned)a[0], (const void *)a[1], (uint32_t *)a[2], (uint32_t)a[3]); break;
	case SYS_ARCH_LSM_SET_SELF_ATTR: *ret = sys_lsm_set_self_attr((unsigned)a[0], (const void *)a[1], (uint32_t)a[2], (uint32_t)a[3]); break;
	case SYS_ARCH_LSM_LIST_MODULES:  *ret = sys_lsm_list_modules((uint64_t *)a[0], (uint32_t *)a[1], (uint32_t)a[2]); break;
	default:
		return 0;
	}
	return 1;
}
