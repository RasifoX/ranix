/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── ids16: the calls an ABI keeps from when ids had 16 bits ─────────────────
 * 32-bit ARM and i386 have two of each call that takes or gives user and group
 * ids: the first with 16-bit ids, and a *32 successor. These are the ones whose
 * ids are in memory; where they are arguments, ID16_IN and ID16_OUT are the
 * whole difference (asm/syscall_legacy.h). As syscall_time32.c, compiled for
 * every arch, called by those that list them. */

#define ID16_UNUSED __attribute__((unused))

/* 0xffff says "leave it alone", as -1 does in 32 bits; an id past 16 bits reads
 * as nobody's */
#define ID16_IN(v)   ((uint16_t)(v) == 0xffff ? (uint32_t)-1 : (uint32_t)(uint16_t)(v))
#define ID16_OUT(v)  ((uint32_t)(v) > 0xffff ? 65534 : (uint16_t)(v))

static int id16_put(uint16_t *u, uint32_t id)
{
	uint16_t v = ID16_OUT(id);
	return copy_to_user(u, &v, sizeof v) != 0;
}

static ID16_UNUSED long sys_getresuid16(uint16_t *r, uint16_t *e, uint16_t *s)
{
	process_t *p = task_current();
	user_namespace_t *ns = current_user_ns();
	return id16_put(r, from_kuid(ns, p->uid)) || id16_put(e, from_kuid(ns, p->euid)) ||
	       id16_put(s, from_kuid(ns, p->suid)) ? -EFAULT : 0;
}

static ID16_UNUSED long sys_getresgid16(uint16_t *r, uint16_t *e, uint16_t *s)
{
	process_t *p = task_current();
	user_namespace_t *ns = current_user_ns();
	return id16_put(r, from_kgid(ns, p->gid)) || id16_put(e, from_kgid(ns, p->egid)) ||
	       id16_put(s, from_kgid(ns, p->sgid)) ? -EFAULT : 0;
}

static ID16_UNUSED long sys_getgroups16(int size, uint16_t *list)
{
	process_t *p = task_current();
	int n = p->ngroups;
	if (size == 0) return n;
	if (size < n) return -EINVAL;
	for (int i = 0; i < n; i++)
		if (id16_put(list + i, from_kgid(current_user_ns(), p->groups[i]))) return -EFAULT;
	return n;
}

static ID16_UNUSED long sys_setgroups16(int size, const uint16_t *list) { return setgroups_from(size, list, sizeof *list); }
