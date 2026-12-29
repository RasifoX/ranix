/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/export.h>
#include <kernel/user_namespace.h>
#include <kernel/nsproxy.h>
#include <kernel/proc.h>
#include <kernel/capabilities.h>
#include <kernel/mm/heap.h>
#include <kernel/sync.h>
#include <kernel/lib/string.h>
#include <kernel/errno.h>


/* init ns: identity map (n_uid/n_gid == 0 means 1:1) */
user_namespace_t init_user_ns = { .refcount = 1, .inum = 0xEFFFFFFDUL /* PROC_USER_INIT_INO */, .level = 0,
	.max_made = 16384 /* half of kernel.threads-max, as Linux */ };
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

/* ── how many: as Linux's ucounts ──
 * A namespace counts for its maker in the parent, and there for the parent's own maker
 * one level up, and so on to the first: whoever sets a limit bounds all that is made
 * below, whatever is written further down. userns_lock held for all three. */
static struct userns_count *made_by(user_namespace_t *ns, uint32_t uid)
{
	struct userns_count *c = ns->made;
	while (c && c->uid != uid) c = c->next;
	return c;
}
/* is there room for one more in ns, made by uid? */
static int count_has_room(user_namespace_t *ns, uint32_t uid)
{
	struct userns_count *c = made_by(ns, uid);
	if ((c ? c->n : 0) >= ns->max_made) return 0;
	for (; ns->parent; ns = ns->parent)
		if (ns->counted->n >= ns->parent->max_made) return 0;
	return 1;
}
/* ns is going: the counts that fall to 0, to be freed without the lock */
static struct userns_count *count_drop(user_namespace_t *ns)
{
	struct userns_count *gone = NULL;
	for (; ns->parent; ns = ns->parent) {
		struct userns_count *c = ns->counted, **at = &ns->parent->made;
		if (--c->n) continue;
		while (*at != c) at = &(*at)->next;
		*at = c->next;
		c->next = gone;
		gone = c;
	}
	return gone;
}

int user_ns_max(void) { return __atomic_load_n(&current_user_ns()->max_made, __ATOMIC_RELAXED); }
int user_ns_set_max(int max)
{
	user_namespace_t *ns = current_user_ns();
	if (!ns_capable_task(task_current(), ns, CAP_SYS_RESOURCE)) return -EPERM;
	if (max < 0) return -EINVAL;
	__atomic_store_n(&ns->max_made, max, __ATOMIC_RELAXED);
	return 0;
}

void user_ns_put(user_namespace_t *ns)
{
	while (ns && ns != &init_user_ns) {
		uint64_t f = spin_lock_irq(&userns_lock);
		int last = (--ns->refcount == 0);
		struct userns_count *gone = last ? count_drop(ns) : NULL;
		spin_unlock_irq(&userns_lock, f);
		if (!last) return;
		while (gone) { struct userns_count *c = gone; gone = c->next; kfree(c); }
		user_namespace_t *parent = ns->parent;
		kfree(ns->uid_map.many);
		kfree(ns->gid_map.many);
		kfree(ns);
		ns = parent;
	}
}

/* As clone(2) has it. A parent past level 32 makes no child: each one holds its
 * parent, so the chain would otherwise grow without end. */
int user_ns_may_create(struct process *p)
{
	user_namespace_t *ns = p->user_ns ? p->user_ns : &init_user_ns;
	if (ns->level > USERNS_MAX_LEVEL) return -ENOSPC;
	uint64_t f = spin_lock_irq(&userns_lock);
	int room = count_has_room(ns, p->euid);
	spin_unlock_irq(&userns_lock, f);
	if (!room) return -ENOSPC;
	return kuid_has_mapping(ns, p->euid) && kgid_has_mapping(ns, p->egid) ? 0 : -EPERM;
}

user_namespace_t *user_ns_create_child(struct process *p)
{
	user_namespace_t *parent = p->user_ns ? p->user_ns : &init_user_ns;
	user_namespace_t *ns = kmalloc(sizeof(*ns));
	struct userns_count *fresh = kmalloc(sizeof(*fresh)), *c;
	if (!ns || !fresh) { kfree(ns); kfree(fresh); return NULL; }
	uint64_t f = spin_lock_irq(&userns_lock);
	int room = count_has_room(parent, p->euid);   /* another thread may have taken it since user_ns_may_create */
	if (room) {
		if (!(c = made_by(parent, p->euid))) {
			*fresh = (struct userns_count){ .next = parent->made, .uid = p->euid };
			parent->made = c = fresh;
			fresh = NULL;
		}
		ns->counted = c;
		c->n++;
		for (user_namespace_t *up = parent; up->parent; up = up->parent) up->counted->n++;
	}
	spin_unlock_irq(&userns_lock, f);
	kfree(fresh);
	if (!room) { kfree(ns); return NULL; }
	ns->made      = NULL;
	ns->max_made  = 0x7fffffff;                   /* those above bound it */
	ns->refcount  = 1;
	ns->inum      = ns_inum_alloc();
	ns->parent    = user_ns_get(parent);
	ns->level     = parent->level + 1;
	ns->owner_uid = p->euid;
	ns->setgroups_denied = __atomic_load_n(&parent->setgroups_denied, __ATOMIC_RELAXED);
	ns->maker_setfcap = cap_has(p->cap_effective, CAP_SETFCAP);
	return ns;
}

/* ── id translation (extents hold kuids in lower_first, flattened on write) ── */

/* The extent of m that holds all of [id, id + count), id being the namespace's
 * own or, for up, the kernel's. NULL: none does. */
static const uid_extent_t *map_find(const id_map_t *m, uint32_t id, uint32_t count, int up)
{
	int n = __atomic_load_n(&m->n, __ATOMIC_ACQUIRE), i = 0, end = n;
	const uid_extent_t *e = n <= IDMAP_FEW ? m->few : up ? m->many + n : m->many;
	while (n > IDMAP_FEW && end - i > 1) {   /* the last one that begins at id or before */
		int mid = (i + end) / 2;
		if ((up ? e[mid].lower_first : e[mid].first) <= id) i = mid;
		else end = mid;
	}
	for (; i < end; i++) {
		uint32_t from = up ? e[i].lower_first : e[i].first;
		if (id >= from && id - from < e[i].count && count <= e[i].count - (id - from)) return &e[i];
	}
	return NULL;
}

static const id_map_t *ns_map(const user_namespace_t *ns, int is_gid)
{
	return is_gid ? &ns->gid_map : &ns->uid_map;
}

/* the namespace's name for a kernel id, OVERFLOW_UID when it has none */
static uint32_t id_up(user_namespace_t *ns, uint32_t kid, int is_gid)
{
	if (!ns || ns == &init_user_ns) return kid;
	const uid_extent_t *e = map_find(ns_map(ns, is_gid), kid, 1, 1);
	return e ? e->first + (kid - e->lower_first) : OVERFLOW_UID;
}

/* the kernel's id for the first of count ids of the namespace that are mapped in
 * one piece, else -1 */
static uint32_t id_down(user_namespace_t *ns, uint32_t id, uint32_t count, int is_gid)
{
	if (!ns || ns == &init_user_ns) return id;
	const uid_extent_t *e = map_find(ns_map(ns, is_gid), id, count, 0);
	return e ? e->lower_first + (id - e->first) : (uint32_t)-1;
}

/* Does this kuid/kgid have a name in ns? (Linux kuid_has_mapping.) The
 * overflow id from from_kuid cannot answer it: 65534 may be mapped. */
int kuid_has_mapping(user_namespace_t *ns, uint32_t kuid)
{
	if (!ns || ns == &init_user_ns) return 1;
	return map_find(&ns->uid_map, kuid, 1, 1) != NULL;
}
int kgid_has_mapping(user_namespace_t *ns, uint32_t kgid)
{
	if (!ns || ns == &init_user_ns) return 1;
	return map_find(&ns->gid_map, kgid, 1, 1) != NULL;
}

uint32_t from_kuid(user_namespace_t *ns, uint32_t kuid) { return id_up(ns, kuid, 0); }
uint32_t from_kgid(user_namespace_t *ns, uint32_t kgid) { return id_up(ns, kgid, 1); }
uint32_t make_kuid(user_namespace_t *ns, uint32_t uid)  { return id_down(ns, uid, 1, 0); }
uint32_t make_kgid(user_namespace_t *ns, uint32_t gid)  { return id_down(ns, gid, 1, 1); }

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

/* ── /proc/<pid>/{uid,gid}_map and setgroups ─────────────────── */

/* One line of a map, three numbers; *s moves to the next line, or to NULL behind
 * the last one. */
static int map_parse_line(const char **s, uint32_t v[3])
{
	const char *p = *s;
	for (int i = 0; i < 3; i++) {
		uint64_t n = 0;
		while (*p == ' ' || *p == '\t') p++;
		if (*p < '0' || *p > '9') return -EINVAL;
		while (*p >= '0' && *p <= '9') {
			n = n * 10 + (uint64_t)(*p++ - '0');
			if (n > 0xffffffff) return -EINVAL;
		}
		v[i] = (uint32_t)n;
	}
	while (*p == ' ' || *p == '\t') p++;
	if (*p && *p != '\n') return -EINVAL;
	*s = *p && p[1] ? p + 1 : NULL;
	return 0;
}

static int ranges_meet(uint32_t a, uint32_t na, uint32_t b, uint32_t nb)
{
	return a < b ? b - a < na : a - b < nb;
}

/* The text of a map, as extents whose lower_first is still an id of the parent:
 * how many, or -EINVAL. No range is empty or runs past the last id, and no two
 * meet, inside or outside. */
static int map_parse(const char *s, uid_extent_t *e)
{
	int n = 0;
	while (s) {
		uint32_t v[3];
		if (n == IDMAP_MAX || map_parse_line(&s, v)) return -EINVAL;
		uint32_t in = v[0], out = v[1], count = v[2];
		if (in + count <= in || out + count <= out) return -EINVAL;
		for (int i = 0; i < n; i++)
			if (ranges_meet(e[i].first, e[i].count, in, count) || ranges_meet(e[i].lower_first, e[i].count, out, count)) return -EINVAL;
		e[n++] = (uid_extent_t){ in, out, count };
	}
	return n;
}

static int cred_capable(const user_namespace_t *mine, uint32_t euid, uint64_t caps, const user_namespace_t *ns, int cap);

int user_ns_opener_capable(const user_ns_opener_t *o, user_namespace_t *ns, int cap)
{
	return cred_capable(o->ns, o->euid, o->caps, ns, cap);
}

/* May the one who opened the file write this map, its ids outside still the
 * parent's? */
static int map_permitted(const user_ns_opener_t *o, user_namespace_t *ns, const uid_extent_t *e, int n, int is_gid)
{
	/* The parent's uid 0 is given only by one who may set file capabilities
	 * there: files of root inside will count as root's outside. */
	for (int i = 0; i < n && !is_gid; i++) {
		if (e[i].lower_first) continue;
		if (o->ns == ns ? !ns->maker_setfcap : !user_ns_opener_capable(o, ns->parent, CAP_SETFCAP)) return 0;
	}
	/* The maker maps its own id without any right; a group only where
	 * setgroups(2) is denied, which could otherwise drop groups that files
	 * deny access to. */
	if (n == 1 && e->count == 1 && o->euid == ns->owner_uid) {
		uint32_t k = id_down(ns->parent, e->lower_first, 1, is_gid);
		if (is_gid ? ns->setgroups_denied && k == o->egid : k == o->euid) return 1;
	}
	int cap = is_gid ? CAP_SETGID : CAP_SETUID;
	return ns_capable_task(task_current(), ns->parent, cap) && user_ns_opener_capable(o, ns->parent, cap);
}

static void map_sort(uid_extent_t *e, int n, int by_lower)
{
	for (int i = 1; i < n; i++) {
		uid_extent_t x = e[i];
		int j = i;
		for (; j && (by_lower ? e[j - 1].lower_first > x.lower_first : e[j - 1].first > x.first); j--) e[j] = e[j - 1];
		e[j] = x;
	}
}

long user_ns_write_map(user_namespace_t *ns, const user_ns_opener_t *o, const char *text, int is_gid)
{
	if (!ns->parent || (o->ns != ns && o->ns != ns->parent)) return -EPERM;
	id_map_t *m = is_gid ? &ns->gid_map : &ns->uid_map;
	if (__atomic_load_n(&m->n, __ATOMIC_ACQUIRE)) return -EPERM;   /* once */
	if (!user_ns_opener_capable(o, ns, CAP_SYS_ADMIN)) return -EPERM;
	uid_extent_t *e = kmalloc(IDMAP_MAX * sizeof(*e)), *many = NULL;
	if (!e) return -ENOMEM;
	int n = map_parse(text, e);
	long r = n < 0 ? n : map_permitted(o, ns, e, n, is_gid) ? 0 : -EPERM;
	for (int i = 0; i < n && !r; i++) {
		e[i].lower_first = id_down(ns->parent, e[i].lower_first, e[i].count, is_gid);
		if (e[i].lower_first == (uint32_t)-1) r = -EPERM;   /* the parent has no such ids */
	}
	if (!r && n > IDMAP_FEW) {
		many = kmalloc(2 * (size_t)n * sizeof(*many));
		if (!many) r = -ENOMEM;
		else {
			map_sort(e, n, 0);
			memcpy(many, e, (size_t)n * sizeof(*e));
			map_sort(e, n, 1);
			memcpy(many + n, e, (size_t)n * sizeof(*e));
		}
	}
	uint64_t f = spin_lock_irq(&userns_lock);
	if (!r && m->n) r = -EPERM;          /* another writer was first */
	if (!r) {
		if (many) m->many = many;
		else      memcpy(m->few, e, (size_t)n * sizeof(*e));
		many = NULL;
		__atomic_store_n(&m->n, n, __ATOMIC_RELEASE);
	}
	spin_unlock_irq(&userns_lock, f);
	kfree(many);
	kfree(e);
	return r;
}

/* The ids outside are the reader's; one inside the namespace itself is shown
 * the parent's. An id that has no name there reads as -1. */
int user_ns_map_line(user_namespace_t *ns, user_namespace_t *reader, int is_gid, int i, uint32_t v[3])
{
	static const uid_extent_t all = { 0, 0, 0xffffffff };
	const id_map_t *m = ns_map(ns, is_gid);
	int init = ns == &init_user_ns, n = init ? 1 : __atomic_load_n(&m->n, __ATOMIC_ACQUIRE);
	if (i >= n) return 0;
	const uid_extent_t *e = init ? &all : n <= IDMAP_FEW ? &m->few[i] : &m->many[i];
	if (reader == ns && ns->parent) reader = ns->parent;
	v[0] = e->first;
	v[1] = (is_gid ? kgid_has_mapping : kuid_has_mapping)(reader, e->lower_first) ? id_up(reader, e->lower_first, is_gid) : (uint32_t)-1;
	v[2] = e->count;
	return 1;
}

/* "deny" only before a gid_map is written (it would not take back groups
 * already settable); "allow" never after "deny". */
int user_ns_set_setgroups(user_namespace_t *ns, const char *s)
{
	int deny = !strncmp(s, "deny", 4);
	if (!deny && strncmp(s, "allow", 5)) return -EINVAL;
	s += deny ? 4 : 5;
	while (*s == ' ' || *s == '\t' || *s == '\n') s++;
	if (*s) return -EINVAL;
	/* under the lock the gid_map write takes, so "deny" and the map are ordered */
	int rc = 0;
	uint64_t f = spin_lock_irq(&userns_lock);
	if (!deny) rc = ns->setgroups_denied ? -EPERM : 0;
	else if (ns == &init_user_ns || ns->gid_map.n) rc = -EPERM;
	else ns->setgroups_denied = 1;
	spin_unlock_irq(&userns_lock, f);
	return rc;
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
	if (!__atomic_load_n(&ns->gid_map.n, __ATOMIC_ACQUIRE)) return 0;   /* setgroups_denied is fixed once the map is */
	return !ns->setgroups_denied;
}

/* Do these credentials give cap over namespace ns (user_namespaces(7))? In the
 * namespace they are of, the effective set counts, and so it does over every one
 * below it; the maker of one right below it holds everything there and further
 * down; over one above or beside it, nothing. */
static int cred_capable(const user_namespace_t *mine, uint32_t euid, uint64_t caps, const user_namespace_t *ns, int cap)
{
	for (;;) {
		if (ns == mine) return cap_has(caps, cap);
		if (ns->level <= mine->level) return 0;
		if (ns->parent == mine && ns->owner_uid == euid) return 1;
		ns = ns->parent;
	}
}

int ns_capable_task(struct process *p, user_namespace_t *ns, int cap)
{
	return cred_capable(p->user_ns ? p->user_ns : &init_user_ns, p->euid, p->cap_effective, ns ? ns : &init_user_ns, cap);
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
EXPORT(capable_task);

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
