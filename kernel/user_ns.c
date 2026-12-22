/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/user_namespace.h>
#include <kernel/nsproxy.h>
#include <kernel/proc.h>
#include <kernel/capabilities.h>
#include <kernel/mm/heap.h>
#include <kernel/sync.h>
#include <kernel/lib/string.h>
#include <kernel/errno.h>


/* init ns: identity map (n_uid/n_gid == 0 means 1:1) */
user_namespace_t init_user_ns = { .refcount = 1, .inum = 0xEFFFFFFDUL /* PROC_USER_INIT_INO */, .level = 0 };
static spinlock_t userns_lock = SPINLOCK_INIT;

user_namespace_t *current_user_ns(void)
{
	process_t *p = task_current();
	return (p && p->user_ns) ? p->user_ns : &init_user_ns;
}

user_namespace_t *user_ns_get(user_namespace_t *ns)
{
	if (!ns) ns = &init_user_ns;
	if (ns != &init_user_ns) {
		uint64_t f = spin_lock_irq(&userns_lock);
		ns->refcount++;
		spin_unlock_irq(&userns_lock, f);
	}
	return ns;
}

void user_ns_put(user_namespace_t *ns)
{
	while (ns && ns != &init_user_ns) {
		uint64_t f = spin_lock_irq(&userns_lock);
		int last = (--ns->refcount == 0);
		spin_unlock_irq(&userns_lock, f);
		if (!last) return;
		user_namespace_t *parent = ns->parent;
		kfree(ns);
		ns = parent;
	}
}

/* How deep user namespaces nest, as Linux create_user_ns: a parent past level
 * 32 makes no child (ENOSPC). Each one holds its parent, so the chain would
 * otherwise grow without end. */
int user_ns_may_nest(user_namespace_t *parent)
{
	if (!parent) parent = &init_user_ns;
	return parent->level <= USERNS_MAX_LEVEL;
}

user_namespace_t *user_ns_create_child(user_namespace_t *parent, const struct process *creator)
{
	if (!parent) parent = &init_user_ns;
	if (!user_ns_may_nest(parent)) return NULL;
	user_namespace_t *ns = kmalloc(sizeof(*ns));
	if (!ns) return NULL;
	memset(ns, 0, sizeof(*ns));
	ns->refcount  = 1;
	ns->inum      = ns_inum_alloc();
	ns->parent    = user_ns_get(parent);
	ns->level     = parent->level + 1;
	ns->owner_uid = ((const process_t *)creator)->euid;
	ns->owner_setfcap = cap_has(((const process_t *)creator)->cap_effective, CAP_SETFCAP);
	return ns;
}

/* ── id translation (extents store kuid in lower_first, flattened on write) ── */

/* A map is published once: its extents are written, then its count with a
 * release store, so a reader that sees the count sees the extents. */
#define MAP_N(ns, is_gid) __atomic_load_n((is_gid) ? &(ns)->n_gid : &(ns)->n_uid, __ATOMIC_ACQUIRE)

static uint32_t map_down(uid_extent_t *m, int n, uint32_t local)  /* ns-local -> kuid */
{
	for (int i = 0; i < n; i++)
		if (local >= m[i].first && local - m[i].first < m[i].count)
			return m[i].lower_first + (local - m[i].first);
	return (uint32_t)-1;
}

static uint32_t map_up(uid_extent_t *m, int n, uint32_t kid)      /* kuid -> ns-local */
{
	for (int i = 0; i < n; i++)
		if (kid >= m[i].lower_first && kid - m[i].lower_first < m[i].count)
			return m[i].first + (kid - m[i].lower_first);
	return OVERFLOW_UID;
}

static int has_up(uid_extent_t *m, int n, uint32_t kid)
{
	for (int i = 0; i < n; i++)
		if (kid >= m[i].lower_first && kid - m[i].lower_first < m[i].count)
			return 1;
	return 0;
}

/* Does this kuid/kgid have a name in ns? (Linux kuid_has_mapping.) The
 * overflow id from from_kuid cannot answer it: 65534 may be mapped. */
int kuid_has_mapping(user_namespace_t *ns, uint32_t kuid)
{
	if (!ns || ns == &init_user_ns) return 1;
	return has_up(ns->uid_map, MAP_N(ns, 0), kuid);
}
int kgid_has_mapping(user_namespace_t *ns, uint32_t kgid)
{
	if (!ns || ns == &init_user_ns) return 1;
	return has_up(ns->gid_map, MAP_N(ns, 1), kgid);
}

uint32_t from_kuid(user_namespace_t *ns, uint32_t kuid)
{
	if (!ns || ns == &init_user_ns) return kuid;
	return map_up(ns->uid_map, MAP_N(ns, 0), kuid);
}
uint32_t make_kuid(user_namespace_t *ns, uint32_t uid)
{
	if (!ns || ns == &init_user_ns) return uid;
	return map_down(ns->uid_map, MAP_N(ns, 0), uid);
}
int uid_from_user(uint32_t *id)
{
	if (*id == (uint32_t)-1) return 0;
	*id = make_kuid(current_user_ns(), *id);
	return *id == (uint32_t)-1 ? -EINVAL : 0;
}

int gid_from_user(uint32_t *id)
{
	if (*id == (uint32_t)-1) return 0;
	*id = make_kgid(current_user_ns(), *id);
	return *id == (uint32_t)-1 ? -EINVAL : 0;
}

uint32_t from_kgid(user_namespace_t *ns, uint32_t kgid)
{
	if (!ns || ns == &init_user_ns) return kgid;
	return map_up(ns->gid_map, MAP_N(ns, 1), kgid);
}
uint32_t make_kgid(user_namespace_t *ns, uint32_t gid)
{
	if (!ns || ns == &init_user_ns) return gid;
	return map_down(ns->gid_map, MAP_N(ns, 1), gid);
}

/* ── /proc/<pid>/{uid,gid}_map parse + format ──────────────────── */

static uint32_t parse_u32(const char **s)
{
	while (**s == ' ' || **s == '\t') (*s)++;
	uint32_t v = 0;
	while (**s >= '0' && **s <= '9') { v = v * 10 + (uint32_t)(**s - '0'); (*s)++; }
	return v;
}

/* one number of a map line: digits that fit in 32 bits, else -1 */
static int parse_id(const char **s, uint32_t *out)
{
	while (**s == ' ' || **s == '\t') (*s)++;
	if (**s < '0' || **s > '9') return -1;
	uint64_t v = 0;
	while (**s >= '0' && **s <= '9') {
		v = v * 10 + (uint64_t)(**s - '0');
		if (v > 0xffffffffULL) return -1;
		(*s)++;
	}
	*out = (uint32_t)v;
	return 0;
}

static int ranges_overlap(uint32_t a, uint32_t b, uint32_t count_a, uint32_t count_b)
{
	return a < b ? b - a < count_a : a - b < count_b;
}

/* the whole range [id, id+count) inside one extent of a parent map, as Linux
 * map_id_range_down: the kuid of id, or -1 */
static uint32_t map_range_down(user_namespace_t *ns, uint32_t id, uint32_t count, int is_gid)
{
	if (!ns || ns == &init_user_ns) return id;
	uid_extent_t *m = is_gid ? ns->gid_map : ns->uid_map;
	int n = MAP_N(ns, is_gid);
	for (int i = 0; i < n; i++)
		if (id >= m[i].first && id - m[i].first < m[i].count &&
		    count <= m[i].count - (id - m[i].first))
			return m[i].lower_first + (id - m[i].first);
	return (uint32_t)-1;
}

/* "inside outside count" lines, as Linux map_write: every line three numbers,
 * a count that is not zero and does not wrap, no two lines overlapping inside
 * or outside (EINVAL); each outside range mapped whole in the parent (EPERM).
 * "outside" is flattened to a kuid so translation needs no recursion. The map
 * is written once (EPERM after), under the namespace lock, so two writers
 * cannot both install one. 0 or -errno. */
int user_ns_set_map(user_namespace_t *ns, const char *buf, int is_gid)
{
	if (!ns || ns == &init_user_ns) return -EPERM;
	uid_extent_t m[UIDMAP_MAX_EXTENTS];
	uid_extent_t outside_of[UIDMAP_MAX_EXTENTS];   /* first = outside id in the parent */
	const char *s = buf;
	int cnt = 0;
	for (;;) {
		while (*s == ' ' || *s == '\t' || *s == '\n') s++;
		if (!*s) break;
		if (cnt == UIDMAP_MAX_EXTENTS) return -EINVAL;
		uint32_t inside, outside, count;
		if (parse_id(&s, &inside) || parse_id(&s, &outside) || parse_id(&s, &count))
			return -EINVAL;
		while (*s == ' ' || *s == '\t') s++;
		if (*s && *s != '\n') return -EINVAL;
		if (count == 0 || inside == (uint32_t)-1 || outside == (uint32_t)-1 ||
		    inside + count - 1 < inside || outside + count - 1 < outside)
			return -EINVAL;
		for (int i = 0; i < cnt; i++)
			if (ranges_overlap(m[i].first, inside, m[i].count, count) ||
			    ranges_overlap(outside_of[i].first, outside, outside_of[i].count, count))
				return -EINVAL;
		uint32_t kbase = map_range_down(ns->parent, outside, count, is_gid);
		if (kbase == (uint32_t)-1) return -EPERM;   /* outside not mapped in parent */
		m[cnt].first = inside; m[cnt].lower_first = kbase; m[cnt].count = count;
		outside_of[cnt].first = outside; outside_of[cnt].count = count;
		cnt++;
	}
	if (cnt == 0) return -EINVAL;

	uid_extent_t *dst = is_gid ? ns->gid_map : ns->uid_map;
	int *n = is_gid ? &ns->n_gid : &ns->n_uid;
	int rc = 0;
	uint64_t f = spin_lock_irq(&userns_lock);
	if (*n != 0) rc = -EPERM;   /* write-once */
	else {
		memcpy(dst, m, (size_t)cnt * sizeof(m[0]));
		__atomic_store_n(n, cnt, __ATOMIC_RELEASE);
	}
	spin_unlock_irq(&userns_lock, f);
	return rc;
}

/* Who may write a namespace's id map (Linux's new_idmap_permitted): root of the
 * machine may map anything. Anyone else must hold CAP_SETUID/SETGID in the new
 * namespace (its creator does until exec), be inside it or its creator in the
 * parent, and may map exactly one id: their own. */
/* Does a line of the map start at the parent's uid 0? File capabilities written
 * in such a namespace count in the parent, so it takes CAP_SETFCAP there. */
static int maps_root(const char *s)
{
	while (*s) {
		parse_u32(&s);
		if (parse_u32(&s) == 0) return 1;
		while (*s && *s != '\n') s++;
		if (*s) s++;
	}
	return 0;
}

int user_ns_map_permitted(struct process *writer, user_namespace_t *ns, const char *buf, int is_gid)
{
	process_t *w = (process_t *)writer;
	int cap = is_gid ? CAP_SETGID : CAP_SETUID;
	if (!ns || ns == &init_user_ns) return 0;
	user_namespace_t *wns = w->user_ns ? w->user_ns : &init_user_ns;
	if (wns != ns && wns != ns->parent) return 0;
	/* over the namespace itself: a task in it, or its creator from outside
	 * (bubblewrap maps its child from the parent) */
	if (!ns_capable_task(writer, ns, CAP_SYS_ADMIN)) return 0;
	if (!is_gid && maps_root(buf) &&
	    !(wns == ns ? ns->owner_setfcap : ns_capable_task(writer, ns->parent, CAP_SETFCAP)))
		return 0;
	if (ns_capable_task(writer, ns->parent, cap)) return 1;
	if (w->euid != ns->owner_uid) return 0;
	const char *s = buf;
	parse_u32(&s);
	uint32_t outside = parse_u32(&s);
	uint32_t count   = parse_u32(&s);
	while (*s == ' ' || *s == '\t' || *s == '\n') s++;
	if (count != 1 || *s) return 0;          /* one line, one id */
	/* a gid map of one's own needs "deny" in /proc/<pid>/setgroups first, as
	 * Linux new_idmap_permitted: setgroups(2) there could otherwise drop the
	 * writer's other groups, which group-denied files rely on */
	if (is_gid && !ns->setgroups_denied) return 0;
	uint32_t k = is_gid ? make_kgid(ns->parent, outside) : make_kuid(ns->parent, outside);
	return k == (is_gid ? w->egid : w->euid);
}

/* "deny" only before a gid_map is written (it would not take back groups
 * already settable); "allow" never after "deny". The writer needs
 * CAP_SYS_ADMIN over the namespace. */
int user_ns_set_setgroups(struct process *writer, user_namespace_t *ns, const char *buf)
{
	int deny;
	while (*buf == ' ' || *buf == '\t') buf++;
	if (!strncmp(buf, "allow", 5)) { deny = 0; buf += 5; }
	else if (!strncmp(buf, "deny", 4)) { deny = 1; buf += 4; }
	else return -EINVAL;
	while (*buf == ' ' || *buf == '\t' || *buf == '\n') buf++;
	if (*buf) return -EINVAL;
	if (!ns_capable_task(writer, ns, CAP_SYS_ADMIN)) return -EPERM;
	if (ns == &init_user_ns) return deny ? -EPERM : 0;
	/* under the lock the gid_map write takes, so "deny" and the map are ordered */
	int rc = 0;
	uint64_t f = spin_lock_irq(&userns_lock);
	if (!deny) rc = ns->setgroups_denied ? -EPERM : 0;
	else if (ns->n_gid) rc = -EPERM;
	else ns->setgroups_denied = 1;
	spin_unlock_irq(&userns_lock, f);
	return rc;
}

int user_ns_format_map(user_namespace_t *ns, char *buf, int sz, int is_gid)
{
	uid_extent_t *m = is_gid ? ns->gid_map : ns->uid_map;
	int n = MAP_N(ns, is_gid);
	int pos = 0;
	for (int i = 0; i < n && pos < sz - 40; i++) {
		uint32_t outside = ns->parent
		    ? (is_gid ? from_kgid(ns->parent, m[i].lower_first) : from_kuid(ns->parent, m[i].lower_first))
		    : m[i].lower_first;
		uint32_t vals[3] = { m[i].first, outside, m[i].count };
		for (int k = 0; k < 3; k++) {
			uint32_t v = vals[k]; char r[12]; int ri = 0;
			if (v == 0) r[ri++] = '0';
			while (v) { r[ri++] = '0' + (int)(v % 10); v /= 10; }
			while (ri) buf[pos++] = r[--ri];
			buf[pos++] = (k < 2) ? ' ' : '\n';
		}
	}
	return pos;
}

/* May p call setgroups(2) in its user namespace? As Linux may_setgroups and
 * userns_may_setgroups: CAP_SETGID there, a gid_map already written (the
 * groups are stored as kgids, so they must have names), and setgroups not
 * denied. The initial namespace maps every id. */
int user_ns_may_setgroups(struct process *p)
{
	process_t *t = (process_t *)p;
	if (!capable_own_ns(p, CAP_SETGID)) return 0;
	user_namespace_t *ns = t->user_ns;
	if (!ns || ns == &init_user_ns) return 1;
	if (!MAP_N(ns, 1)) return 0;   /* setgroups_denied is fixed once the map is */
	return !ns->setgroups_denied;
}

/* Does p hold cap over namespace ns, as Linux ns_capable / cap_capable? In
 * its own user namespace its effective set counts; over a namespace below
 * it, the creator of that namespace's top holds everything; over one above
 * or beside it, nothing. */
int ns_capable_task(struct process *p, user_namespace_t *ns, int cap)
{
	process_t *t = (process_t *)p;
	user_namespace_t *mine = t->user_ns ? t->user_ns : &init_user_ns;
	if (!ns) ns = &init_user_ns;
	for (;;) {
		if (ns == mine) return cap_has(t->cap_effective, cap);
		if (ns->level <= mine->level) return 0;
		if (ns->parent == mine && ns->owner_uid == t->euid) return 1;
		ns = ns->parent;
	}
}

/* Does p hold cap in its own user namespace? (Linux ns_capable with
 * current_user_ns.) Capabilities gained by making a namespace count only for
 * what stays inside it, such as a chroot; capable_task asks for the machine. */
int capable_own_ns(struct process *p, int cap)
{
	return cap_has(((process_t *)p)->cap_effective, cap);
}

int capable_task(struct process *p, int cap)
{
	process_t *t = (process_t *)p;
	return cap_has(t->cap_effective, cap) &&
	       (!t->user_ns || t->user_ns == &init_user_ns);
}

/* CLONE_NEWUSER needs no privilege, and a task in a user namespace could stack a
 * new one first: exec there drops the capabilities of a non-root uid, which must
 * not stop `unshare -U` followed by a shell that unshares more. */
int may_create_ns(struct process *p, unsigned long flags)
{
	process_t *t = (process_t *)p;
	if (!(flags & (CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWPID |
	               CLONE_NEWNET | CLONE_NEWCGROUP | CLONE_NEWTIME)))
		return 1;
	/* Linux ns_capable(current_user_ns(), CAP_SYS_ADMIN): the effective set
	 * counts in the caller's own user namespace, so a process there that
	 * dropped CAP_SYS_ADMIN (or lost it at exec) makes none. A new user
	 * namespace comes first and gives the rest its full set. */
	return (flags & CLONE_NEWUSER) || cap_has(t->cap_effective, CAP_SYS_ADMIN);
}

/* May p give itself the uid or gid id it does not already hold (set*id)? The
 * right is CAP_SETUID / CAP_SETGID, never the numbers themselves (Linux
 * ns_capable_setid). Ids arrive as kuids, so a capability gained inside a user
 * namespace reaches only ids that namespace maps: otherwise setuid(0) there
 * would make the machine's root. */
int capable_setid(struct process *p, int cap, uint32_t id)
{
	process_t *t = (process_t *)p;
	if (capable_task(p, cap)) return 1;
	if (!t->user_ns || t->user_ns == &init_user_ns || !capable_own_ns(p, cap)) return 0;
	return cap == CAP_SETGID ? kgid_has_mapping(t->user_ns, id) : kuid_has_mapping(t->user_ns, id);
}

int task_may_control(struct process *t, int cap)
{
	process_t *cur = task_current(), *tg = (process_t *)t;
	/* Linux (prlimit, setpriority, sched_*, cgroup.procs): the caller's uid must
	 * be all three of the target's. A setuid-root program a user started
	 * (uid=user, euid=0) is not the user's to renice, re-limit or move. Not
	 * dumpable is no part of it on Linux: a daemon that dropped root (and so is
	 * not dumpable, setid_dumpable) still renices and re-limits its own workers.
	 * What reads or compares a task's insides (ptrace, kcmp, /proc/<pid>/mem)
	 * goes by ptrace_may_access, which does ask for dumpable. */
	if (cur == tg || cur->tgid == tg->tgid) return 1;
	if (cur->euid == tg->uid && cur->euid == tg->euid && cur->euid == tg->suid)
		return 1;
	return capable_task((struct process *)cur, cap);
}
