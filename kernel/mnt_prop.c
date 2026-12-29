/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * Mount propagation (shared subtrees): what mount(2)'s MS_SHARED, MS_SLAVE,
 * MS_PRIVATE and MS_UNBINDABLE ask for, as Linux describes them in
 * Documentation/filesystems/sharedsubtree.rst. systemd builds every service's
 * namespace and credentials directory on it.
 *
 * A mount carries two group numbers. prop_group is the peer group it is in
 * (0: not shared), prop_master the group it receives from (0: not a slave).
 * Every member of a group receives from the same master, so a number names a
 * ring of peers (all mounts, in any namespace, that carry it) and a master
 * alike; the groups below a group are those whose members receive from it.
 *
 * One event: a tree put on directory D of a mount P. If P is shared, the tree
 * becomes shared, and a copy of it goes on D of every mount T that is P's peer
 * or receives from P's group (directly or down a chain of groups) and shows D.
 * A copy at a peer joins the source's groups. A copy at a slave receives from
 * the copy made at the group T's own group receives from (the source, if there
 * is none), and is shared again, one group for T and its peers, when T is
 * shared. Umount takes from the same set: what lies on D of each such T goes with it,
 * unless something is mounted in it. A whole tree of mounts is taken at once, so
 * what goes is found for all of them in one pass over the groups, each after the one
 * it receives from: the work is that of the mounts there are, not of each for each.
 */
#include <kernel/mnt_prop.h>
#include <kernel/mnt_tree.h>
#include <kernel/errno.h>
#include <kernel/lib/string.h>

/* The mounts by the numbers they carry, w: PROP_IN by prop_group, PROP_UNDER by prop_master.
 * The first of a number's mounts is in the hash (by more), the others follow it (next). */
#define PROP_HASH_N 2048
enum { PROP_IN, PROP_UNDER };
static vfs_mount_t *prop_hash[2][PROP_HASH_N];
static uint32_t group_next, event_next;

static uint32_t group_new(void) { return ++group_next; }

static uint32_t *number(vfs_mount_t *m, int w) { return w == PROP_IN ? &m->prop_group : &m->prop_master; }

static vfs_mount_t **first_link(int w, uint32_t g)
{
	vfs_mount_t **pp = &prop_hash[w][g % PROP_HASH_N];
	while (*pp && *number(*pp, w) != g) pp = &(*pp)->prop_links[w].more;
	return pp;
}

static void number_set(vfs_mount_t *m, int w, uint32_t g)
{
	vfs_mount_links_t *l = &m->prop_links[w];
	vfs_mount_t *next = l->next, *prev = l->prev;
	if (*number(m, w)) {
		if (prev) {
			prev->prop_links[w].next = next;
		} else {
			vfs_mount_t **pp = first_link(w, *number(m, w));
			*pp = next ? next : l->more;
			if (next) next->prop_links[w].more = l->more;
		}
		if (next) next->prop_links[w].prev = prev;
	}
	*number(m, w) = g;
	*l = (vfs_mount_links_t){ 0 };
	if (!g) return;
	vfs_mount_t **pp = first_link(w, g), *first = *pp;
	if (!first) { *pp = m; return; }
	l->prev = first;
	l->next = first->prop_links[w].next;
	if (l->next) l->next->prop_links[w].prev = m;
	first->prop_links[w].next = m;
}
static void group_set(vfs_mount_t *m, uint32_t g)  { number_set(m, PROP_IN, g); }
static void master_set(vfs_mount_t *m, uint32_t g) { number_set(m, PROP_UNDER, g); }

/* The members of group g, and the mounts that receive from it */
static vfs_mount_t *group_first(uint32_t g) { return g ? *first_link(PROP_IN, g) : NULL; }
static vfs_mount_t *slave_first(uint32_t g) { return g ? *first_link(PROP_UNDER, g) : NULL; }
#define FOR_EACH_MEMBER(m, g) \
	for (vfs_mount_t *m = group_first(g); m; m = m->prop_links[PROP_IN].next)
#define FOR_EACH_SLAVE(m, g) \
	for (vfs_mount_t *m = slave_first(g); m; m = m->prop_links[PROP_UNDER].next)

/* those receiving from g receive from to */
static void group_retarget(uint32_t g, uint32_t to)
{
	for (vfs_mount_t *m; (m = slave_first(g)); ) master_set(m, to);
}

/* m leaves its group: the last of it hands its slaves on. 1: it had peers */
static int group_leave(vfs_mount_t *m)
{
	uint32_t g = m->prop_group;
	group_set(m, 0);
	if (!g || group_first(g)) return g != 0;
	group_retarget(g, m->prop_master);
	return 0;
}

void mnt_prop_change(vfs_mount_t *m, unsigned long type)
{
	if (type == MS_SHARED) {
		if (!m->prop_group) group_set(m, group_new());
	} else {
		uint32_t g = m->prop_group;
		if (group_leave(m)) master_set(m, g);   /* it receives from its peers */
		if (type != MS_SLAVE) master_set(m, 0);
	}
	m->unbindable = type == MS_UNBINDABLE;
}

void mnt_prop_change_marked(vfs_mount_t *m, unsigned long type)
{
	m->prop_from = NULL;
	for (vfs_mount_t *q; m; ) {
		if ((q = group_first(m->prop_master)) && q->leaving) {
			q->prop_from = m;
			m = q;
			continue;
		}
		m->leaving = 0;
		mnt_prop_change(m, type);
		m = m->prop_from;
	}
}

void mnt_prop_change_tree(vfs_mount_t *top, unsigned long type)
{
	for (vfs_mount_t *m = top; m; m = mnt_next(m, top)) m->leaving = MNT_LEAVES;
	for (vfs_mount_t *m = top; m; m = mnt_next(m, top))
		if (m->leaving) mnt_prop_change_marked(m, type);
}

void mnt_prop_join(vfs_mount_t *b, const vfs_mount_t *src)
{
	group_set(b, src->prop_group);
	master_set(b, src->prop_master);
}

static int group_in(uint32_t g, const mnt_namespace_t *ns)
{
	FOR_EACH_MEMBER(o, g)
		if (o->ns == ns) return 1;
	return 0;
}

uint32_t mnt_prop_ask(void) { return ++event_next; }

uint32_t mnt_prop_dominating(const mnt_namespace_t *ns, const vfs_mount_t *m, uint32_t ask)
{
	uint32_t found = 0;
	vfs_mount_t *q;
	for (q = group_first(m->prop_master); q && !found; q = group_first(q->prop_master)) {
		if (q->prop_event == ask) { found = q->prop_n; break; }
		if (group_in(q->prop_group, ns)) found = q->prop_group;
	}
	/* the groups passed keep the answer: none of them is gone through twice */
	for (q = group_first(m->prop_master); q && q->prop_event != ask; q = group_first(q->prop_master)) {
		q->prop_event = ask;
		q->prop_n = found;
		if (q->prop_group == found) break;
	}
	return found;
}

/* m is in the event's list, after *last: lead stands for its group (or for m alone),
 * from for the group that one receives from */
static void receiver_add(vfs_mount_t **last, vfs_mount_t *m, vfs_mount_t *lead, vfs_mount_t *from, uint32_t event)
{
	m->prop_event = event;
	m->prop_lead  = lead;
	m->prop_from  = from;
	m->prop_copy  = m->prop_list = NULL;
	(*last)->prop_list = m;
	*last = m;
}

static void group_add(vfs_mount_t **last, vfs_mount_t *lead, vfs_mount_t *from, uint32_t event)
{
	if (!lead->prop_group) return;
	FOR_EACH_MEMBER(q, lead->prop_group)
		if (q->prop_event != event) receiver_add(last, q, lead, from, event);
}

/* p and all the mounts that hear of what is put on it, chained by prop_list, each group
 * after the one it receives from. What has event already is left out. */
static void receivers(vfs_mount_t *p, uint32_t event)
{
	vfs_mount_t *last = p;
	receiver_add(&last, p, p, p, event);
	p->prop_list = NULL;
	group_add(&last, p, p, event);
	for (vfs_mount_t *m = p; m; m = m->prop_list) {
		if (m->prop_lead != m || !m->prop_group) continue;
		FOR_EACH_SLAVE(s, m->prop_group) {
			if (s->prop_event == event) continue;
			receiver_add(&last, s, s, m, event);
			group_add(&last, s, m, event);
		}
	}
}

/* the copy c of tree src, made for the mount t, gets its groups: those of src at a peer
 * of where src is, else it receives from src's */
static void copy_groups(vfs_mount_t *c, int peer, int shared)
{
	if (peer) return;   /* as it was copied */
	for (vfs_mount_t *m = c; m; m = mnt_next(m, c)) {
		uint32_t g = m->prop_group;
		group_set(m, shared ? group_new() : 0);
		master_set(m, g);
	}
}

int mnt_prop_copies(vfs_place_t at, vfs_mount_t *tree, vfs_mount_t **copies, vfs_mount_t **gone)
{
	vfs_mount_t *p = at.m, *made = NULL;
	uint32_t event = ++event_next, first_new = group_next + 1;
	if (!p->prop_group) return 0;
	for (vfs_mount_t *m = tree; m; m = mnt_next(m, tree)) {
		if (!tree->ns) m->prop_event = event;   /* a new tree is no place for a copy of itself, a moved one is */
		if (!m->prop_group) group_set(m, group_new());
	}
	receivers(p, event);
	p->prop_copy = tree;
	int r = 0;
	for (vfs_mount_t *t = p->prop_list; t && !r; t = t->prop_list) {
		vfs_mount_t *lead = t->prop_lead;
		if (!t->prop_from->prop_copy) t->prop_from = t->prop_from->prop_from;   /* none was made there */
		if (!t->ns || !mnt_dir_below(at.d, t->root)) continue;
		int peer = lead->prop_copy != NULL;
		vfs_mount_t *src = peer ? lead->prop_copy : t->prop_from->prop_copy;
		uint32_t n = MNT_NS_MAX - mnt_ns_filled(t->ns);
		vfs_mount_t *c = mnt_copy_tree(src, src->root, 1, &n, gone);
		if (!c) { r = n ? -ENOMEM : -ENOSPC; break; }
		copy_groups(c, peer, t->prop_group != 0);
		if (!peer) lead->prop_copy = c;
		c->prop_to = t;
		c->next = made;
		made = c;
		c->prop_n = n;
		t->ns->coming += n;
	}
	for (vfs_mount_t *c = made; c; c = c->next) c->prop_to->ns->coming -= c->prop_n;
	if (!r) { *copies = made; return 0; }
	while (made) {
		vfs_mount_t *c = made;
		made = c->next;
		c->next = NULL;
		mnt_take_tree(c, 0, 0, gone);
	}
	for (vfs_mount_t *m = tree; m; m = mnt_next(m, tree))
		if (m->prop_group >= first_new) group_leave(m);
	return r;
}

/* Which mounts go with a tree that is taken. A group's first member stands for it: its
 * prop_event says what is known of the group. */
typedef struct {
	const vfs_mount_t *on;        /* what the tree is on: it stays */
	uint32_t           loses;     /* prop_event: something is taken off a member */
	uint32_t           above;     /* not so, nor for a group it receives from */
	uint32_t           done;
	vfs_mount_t       *places;    /* of the group being looked at and those it receives from: one mount
	                               * taken for each directory (dentry's going), by prop_list */
	uint32_t           nplaces;
	vfs_mount_t       *copies;    /* what lies there on those that stay, by prop_list */
} taking_t;

static void place_add(taking_t *t, vfs_mount_t *k)
{
	if (k->mountpoint->going) return;
	k->mountpoint->going = 1;
	k->prop_list = t->places;
	t->places = k;
	t->nplaces++;
}

static void copy_add(taking_t *t, vfs_mount_t *e)
{
	if (!e || e->leaving || e == t->on) return;
	e->leaving = MNT_LEAVES_WITH;
	e->prop_list = t->copies;
	t->copies = e;
}

/* m receives: what lies on it at the places. Asked by the fewer, of those and what is on m. */
static void copies_on(taking_t *t, const vfs_mount_t *m)
{
	uint32_t n = 0;
	const vfs_mount_t *k = m->kids;
	if (m->leaving == MNT_LEAVES) return;
	while (k && n < t->nplaces) { k = k->kid_next; n++; }
	if (k) {
		for (const vfs_mount_t *p = t->places; p; p = p->prop_list) copy_add(t, mnt_on(m, p->mountpoint));
	} else {
		for (vfs_mount_t *e = m->kids; e; e = e->kid_next)
			if (e->mountpoint->going) copy_add(t, e);
	}
}

/* m's group is looked at, with what is taken off its members and off those of the groups
 * up to from; group_close: and those that receive from it were */
static void group_open(taking_t *t, vfs_mount_t *m, vfs_mount_t *from)
{
	m->prop_from = from;
	m->prop_copy = t->places;
	m->prop_n    = t->nplaces;
	m->prop_lead = slave_first(m->prop_group);
	FOR_EACH_MEMBER(q, m->prop_group) {
		q->prop_event = t->done;
		for (vfs_mount_t *k = q->leaving == MNT_LEAVES || q == t->on ? q->kids : NULL; k; k = k->kid_next)
			if (k->leaving == MNT_LEAVES) place_add(t, k);
	}
	FOR_EACH_MEMBER(q, m->prop_group) copies_on(t, q);
}

static vfs_mount_t *group_close(taking_t *t, vfs_mount_t *m)
{
	for (; t->places != m->prop_copy; t->places = t->places->prop_list) t->places->mountpoint->going = 0;
	t->nplaces = m->prop_n;
	return m->prop_from;
}

/* top's group and all that receive from it, each after the one it receives from */
static void groups_walk(taking_t *t, vfs_mount_t *top)
{
	group_open(t, top, NULL);
	for (vfs_mount_t *m = top; m; ) {
		vfs_mount_t *s = m->prop_lead;
		if (!s) { m = group_close(t, m); continue; }
		m->prop_lead = s->prop_links[PROP_UNDER].next;
		if (!s->prop_group) copies_on(t, s);
		else if (s->prop_event != t->done) { group_open(t, s, m); m = s; }
	}
}

/* The farthest group m's receives from that loses something, or m's */
static vfs_mount_t *groups_top(const taking_t *t, vfs_mount_t *m)
{
	vfs_mount_t *top = m, *q;
	for (q = m; (q = group_first(q->prop_master)) && q->prop_event != t->above; )
		if (q->prop_event == t->loses) top = q;
	for (q = top; (q = group_first(q->prop_master)) && q->prop_event != t->above; ) q->prop_event = t->above;
	return top;
}

/* A locked mount goes only with the one it lies on, or when it is itself the copy of what is
 * unmounted (Linux propagate_umount): else what it hides would come to light. So all of the tree it
 * is in, from the highest that goes, has to go, and that one to be free, or such a copy. */
static int locked_may_go(const vfs_mount_t *e, const vfs_mount_t *top, int lazy)
{
	const vfs_mount_t *a = e;
	for (int deep = 0; a->parent && a->parent->leaving; a = a->parent) if (++deep > 256) return 0;
	if (a->locked && !(top->mountpoint && a->mountpoint == top->mountpoint)) return 0;
	/* asked once for each tree of an event: they are gone through one after the other. Under vfs_lock */
	static const vfs_mount_t *asked;
	static uint32_t asked_event;
	static int answer;
	if (asked == a && asked_event == event_next) return answer;
	asked = a;
	asked_event = event_next;
	answer = 1;
	for (const vfs_mount_t *m = a; m && answer; m = mnt_next(m, a))
		if (!m->leaving || (!lazy && m->files)) answer = 0;
	return answer;
}

/* e goes, unless something is on it but for what covers it whole, which then comes down
 * in its place, or it is busy */
static int copy_take(vfs_mount_t *e, const vfs_mount_t *top, int lazy, vfs_mount_t **gone)
{
	vfs_mount_t *over = mnt_on(e, e->root);
	mnt_namespace_t *ns = e->ns;
	vfs_place_t place = { e->parent, e->mountpoint };
	if (e->locked && !locked_may_go(e, top, lazy)) return 0;
	if ((!lazy && e->files) || e->kids != over || (over && over->kid_next)) return 0;
	if (over) mnt_unhang(over);
	if (e->parent && e->parent->leaving) mnt_tie_to(e, e->parent);
	mnt_take(e, gone);
	if (over) mnt_hang(over, place);
	vfs_mounts_changed_in(ns);
	return 1;
}

void mnt_prop_take(vfs_mount_t *top, int lazy, vfs_mount_t **gone)
{
	taking_t t = { .on = top->parent, .loses = event_next + 1, .above = event_next + 2, .done = event_next + 3 };
	vfs_mount_t *first = top->parent ? top->parent : top;
	event_next += 3;
	for (vfs_mount_t *m = first; m; m = m == t.on ? top : mnt_next(m, top))
		if (m->kids && m->prop_group) group_first(m->prop_group)->prop_event = t.loses;
	for (vfs_mount_t *m = first; m; m = m == t.on ? top : mnt_next(m, top))
		if (m->kids && m->prop_group && m->prop_event != t.done) groups_walk(&t, groups_top(&t, m));
	/* one that stays for what is on it is asked again when that has gone */
	for (vfs_mount_t *c = t.copies; c; c = c->prop_list)
		for (vfs_mount_t *e = c, *on; e->leaving == MNT_LEAVES_WITH; e = on) {
			on = e->parent;
			if (!copy_take(e, top, lazy, gone)) break;
		}
	for (vfs_mount_t *c = t.copies; c; c = c->prop_list)
		if (c->leaving == MNT_LEAVES_WITH) c->leaving = 0;
}
