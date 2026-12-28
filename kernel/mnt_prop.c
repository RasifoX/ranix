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
 * One event: a tree attached at dentry D under a parent P. If P is shared, the
 * tree becomes shared, and a copy of it goes to every mount T that is P's peer
 * or receives from P's group (directly or down a chain of groups) and whose
 * tree holds D. A copy in a peer joins the source's group. A copy in a slave
 * receives from the source, or from the copy made in the group T's own group
 * receives from, and is shared again (a group of its own per source mount)
 * when T is shared. Umount runs the same set: the copy at D in each such T
 * goes with it, unless something is mounted below the copy.
 *
 * Mounts are kept per dentry here: an entry on D with no view (under_id 0) is
 * seen by every walk of its namespace that reaches D, through whichever mount.
 * So a namespace gets one copy per view, and none for a view that the source,
 * or a viewless copy, already shows D in.
 */
#include <kernel/mnt_prop.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>

#define PROP_GROUPS 32    /* groups one event reaches */
#define PROP_TREE   32    /* mounts in one tree that is copied */
#define PROP_CANDS  128   /* mounts one event copies into */
#define PROP_DEPTH  512   /* dentry hops up from a mountpoint */

enum { REL_NONE, REL_SLAVE, REL_SHARED_SLAVE, REL_PEER };   /* the better the higher */

typedef struct { uint32_t g, up; } prop_grp_t;   /* a group and the group it receives from */
typedef struct {
	mnt_namespace_t *ns;
	vfs_mount_t     *t;
	uint32_t         key;   /* the view a copy in t lives in */
	int              rel, gi;
} prop_cand_t;
typedef struct {
	prop_grp_t   grp[PROP_GROUPS];
	int          ngrp;
	vfs_mount_t *tree[PROP_TREE];
	int          ntree;
	prop_cand_t  cand[PROP_CANDS];
	int          ncand;
	uint32_t     map[PROP_TREE][PROP_GROUPS];   /* the group of tree[i]'s copies in group grp[j] */
} prop_ctx_t;

static uint32_t group_next;

static uint32_t group_new(void) { return ++group_next; }

/* Is d in the tree of directories below top? Inside one filesystem: its root
 * has no parent (see mount_below for the mounts below a mount). */
static int dentry_below(const vfs_dentry_t *d, const vfs_dentry_t *top)
{
	for (int i = 0; d && i < PROP_DEPTH; i++) {
		if (d == top) return 1;
		if (d->parent == d) return 0;
		d = d->parent;
	}
	return 0;
}

/* Is the mount o somewhere below the directory top: on it, or on a mount that
 * is? Up from o's mountpoint; at its filesystem's root the way on is that
 * mount's own mountpoint in ns, as the table has it now. */
static int mount_below(mnt_namespace_t *ns, const vfs_mount_t *o, const vfs_dentry_t *top)
{
	for (int hop = 0; o && o->mountpoint && hop < PROP_DEPTH; hop++) {
		if (dentry_below(o->mountpoint, top)) return 1;
		o = mnt_prop_holder(ns, o->mountpoint, o->under_id, o);
	}
	return 0;
}

#define FOR_EACH_MOUNT(ns, m) \
	for (mnt_namespace_t *ns = &init_mnt_ns; ns; ns = ns->ns_next) \
		for (vfs_mount_t *m = ns->mounts; m; m = m->next)

static int group_has_member(uint32_t g)
{
	FOR_EACH_MOUNT(ns, m)
		if (m->prop_group == g) return 1;
	return 0;
}

static uint32_t group_master(uint32_t g)
{
	FOR_EACH_MOUNT(ns, m)
		if (m->prop_group == g) return m->prop_master;
	return 0;
}

/* those receiving from g receive from to */
static void group_retarget(uint32_t g, uint32_t to)
{
	FOR_EACH_MOUNT(ns, m)
		if (m->prop_master == g) m->prop_master = to;
}

/* does e receive from group g, or is it in it? */
static int receives_from(const vfs_mount_t *e, uint32_t g)
{
	if (!g) return 0;
	if (e->prop_group == g) return 1;
	uint32_t m = e->prop_master;
	for (int hop = 0; m && hop < PROP_GROUPS; hop++, m = group_master(m))
		if (m == g) return 1;
	return 0;
}

uint32_t mnt_prop_view(const vfs_mount_t *m)
{
	if (m->pin_root && m->mountpoint && m->root != m->mountpoint) return m->mnt_id;
	return m->under_id;
}

vfs_mount_t *mnt_prop_holder(mnt_namespace_t *ns, const vfs_dentry_t *d, uint32_t key,
                             const vfs_mount_t *skip)
{
	for (int i = 0; d && i < PROP_DEPTH; i++) {
		vfs_mount_t *best = NULL;
		int rank = -1;
		for (vfs_mount_t *m = ns->mounts; m; m = m->next) {
			if (m == skip || m->root != d) continue;
			/* the view itself, then a mount living in it that is not a bind
			 * into another place (a view of its own), then any in it */
			int r = (key && m->mnt_id == key) ? 4 : m->under_id != key ? !m->under_id :
			        mnt_prop_view(m) != m->mnt_id ? 3 : 2;
			if (r > rank) { best = m; rank = r; }
		}
		if (best) return best;
		if (d->parent == d) break;
		d = d->parent;
	}
	return NULL;
}

/* m leaves its group; if it had peers it receives from them */
static void make_slave(vfs_mount_t *m)
{
	uint32_t g = m->prop_group;
	if (!g) return;
	m->prop_group = 0;
	if (group_has_member(g)) m->prop_master = g;
	else group_retarget(g, m->prop_master);
}

void mnt_prop_change(vfs_mount_t *m, unsigned long type)
{
	if (type == MS_SHARED) {
		if (!m->prop_group) m->prop_group = group_new();
	} else {
		make_slave(m);
		if (type != MS_SLAVE) m->prop_master = 0;
	}
	m->unbindable = type == MS_UNBINDABLE;
}

/* The mount p is on, NULL for a root: a root pivot_root moved is on the mount over_id,
 * the one it made the root is on none, though its own mountpoint is still in the old
 * tree. A directory bound onto itself is on what its parent directory is on. */
static const vfs_mount_t *mount_above(mnt_namespace_t *ns, const vfs_mount_t *p)
{
	if (p->over) {
		const vfs_mount_t *on = ns->mounts;
		while (on && on->mnt_id != p->over_id) on = on->next;
		return on;
	}
	if (p->topped || !p->mountpoint) return NULL;
	const vfs_dentry_t *d = p->mountpoint;
	if (d == p->root && d->parent) d = d->parent;
	return mnt_prop_holder(ns, d, p->under_id, p);
}

int mnt_prop_holds(mnt_namespace_t *ns, const vfs_mount_t *m, const vfs_mount_t *o)
{
	for (int hop = 0; o && hop < 64; hop++, o = mount_above(ns, o))
		if (o == m) return 1;
	return 0;
}

void mnt_prop_change_tree(mnt_namespace_t *ns, vfs_mount_t *m, unsigned long type, int rec)
{
	mnt_prop_change(m, type);
	if (!rec) return;
	for (vfs_mount_t *o = ns->mounts; o; o = o->next)
		if (o != m && (mnt_prop_holds(ns, m, o) || (!m->over && mount_below(ns, o, m->root)))) mnt_prop_change(o, type);
}

void mnt_prop_bind_from(vfs_mount_t *b, const vfs_mount_t *src)
{
	b->prop_group  = src ? src->prop_group : 0;
	b->prop_master = src ? src->prop_master : 0;
	b->unbindable  = 0;
}

void mnt_prop_leave(vfs_mount_t *m)
{
	uint32_t g = m->prop_group;
	m->prop_group = 0;
	if (g && !group_has_member(g)) group_retarget(g, m->prop_master);
}

uint32_t mnt_prop_dominating(mnt_namespace_t *ns, const vfs_mount_t *m)
{
	uint32_t g = m->prop_master;
	for (int hop = 0; g && hop < PROP_GROUPS; hop++, g = group_master(g))
		for (vfs_mount_t *o = ns->mounts; o; o = o->next)
			if (o->prop_group == g) return g;
	return 0;
}

static int grp_index(const prop_ctx_t *x, uint32_t g)
{
	for (int i = 0; g && i < x->ngrp; i++)
		if (x->grp[i].g == g) return i;
	return -1;
}

/* g and every group below it, each after the group it receives from */
static void groups_below(prop_ctx_t *x, uint32_t g)
{
	x->ngrp = 1;
	x->grp[0] = (prop_grp_t){ g, 0 };
	for (int i = 0; i < x->ngrp; i++)
		FOR_EACH_MOUNT(ns, m)
			if (m->prop_group && m->prop_master == x->grp[i].g && grp_index(x, m->prop_group) < 0 &&
			    x->ngrp < PROP_GROUPS)
				x->grp[x->ngrp++] = (prop_grp_t){ m->prop_group, x->grp[i].g };
}

/* How t takes events from the groups found: *gi is t's own group for a peer or
 * a shared slave, the group it receives from for a plain slave. */
static int relation(const prop_ctx_t *x, const vfs_mount_t *t, int *gi)
{
	int i = grp_index(x, t->prop_group);
	if (i >= 0) { *gi = i; return i ? REL_SHARED_SLAVE : REL_PEER; }
	i = grp_index(x, t->prop_master);
	if (i >= 0) { *gi = i; return REL_SLAVE; }
	return REL_NONE;
}

static int in_tree(const prop_ctx_t *x, const vfs_mount_t *m)
{
	for (int i = 0; i < x->ntree; i++)
		if (x->tree[i] == m) return 1;
	return 0;
}

/* c and the mounts of ns below it that its view shows, parents first; an
 * unbindable one below c stays out with what is below it, as Linux's
 * copy_tree */
static void tree_gather(prop_ctx_t *x, mnt_namespace_t *ns, vfs_mount_t *c)
{
	vfs_mount_t *below[PROP_TREE], *out[8];
	int n = 0, nout = 0;
	for (vfs_mount_t *m = ns->mounts; m && n < PROP_TREE - 1; m = m->next)
		if (m != c && mount_below(ns, m, c->root)) below[n++] = m;
	x->ntree = 1;
	x->tree[0] = c;
	for (int i = n - 1; i >= 0; i--) {   /* the table is newest first */
		vfs_mount_t *m = below[i];
		int seen = !m->under_id || m->under_id == c->under_id, skip = 0;
		for (int j = 0; j < x->ntree && !seen; j++) seen = mnt_prop_view(x->tree[j]) == m->under_id;
		for (int j = 0; j < nout && !skip; j++) skip = mount_below(ns, m, out[j]->root);
		if (!seen || skip) continue;
		if (m->unbindable) { if (nout < 8) out[nout++] = m; continue; }
		x->tree[x->ntree++] = m;
	}
}

/* t, related as rel through group gi, is to get a copy in view key */
static void cand_add(prop_ctx_t *x, mnt_namespace_t *ns, vfs_mount_t *t, uint32_t key, int rel, int gi)
{
	for (int i = 0; i < x->ncand; i++) {
		prop_cand_t *c = &x->cand[i];
		if (c->ns != ns || c->key != key) continue;
		if (rel > c->rel) *c = (prop_cand_t){ ns, t, key, rel, gi };
		return;
	}
	if (x->ncand < PROP_CANDS) x->cand[x->ncand++] = (prop_cand_t){ ns, t, key, rel, gi };
}

/* The mounts that get a copy of a mount on d made under p (whose view, in
 * ns, is skip_key): one per namespace and view, none where the source or a
 * viewless copy shows d already (not in a bind made without MS_REC). Ordered so a copy's master is made first. */
static void cands_find(prop_ctx_t *x, mnt_namespace_t *src_ns, vfs_mount_t *p,
                       const vfs_dentry_t *d, uint32_t skip_key)
{
	x->ncand = 0;
	FOR_EACH_MOUNT(ns, t) {
		int gi, rel;
		if (t == p || in_tree(x, t) || (rel = relation(x, t, &gi)) == REL_NONE) continue;
		if (!dentry_below(d, t->root)) continue;
		uint32_t key = mnt_prop_view(t);
		if (ns == src_ns && (key == skip_key || (!skip_key && !t->alone))) continue;
		cand_add(x, ns, t, key, rel, gi);
	}
	int n = 0;
	for (int i = 0; i < x->ncand; i++) {   /* a viewless copy covers its namespace's views */
		int covered = 0;
		if (x->cand[i].t->alone) { x->cand[n++] = x->cand[i]; continue; }
		for (int j = 0; j < x->ncand && !covered; j++)
			covered = x->cand[i].key && !x->cand[j].key && x->cand[j].ns == x->cand[i].ns;
		if (!covered) x->cand[n++] = x->cand[i];
	}
	x->ncand = n;
	for (int i = 1; i < n; i++) {   /* masters first: by group, a group's own copies before its slaves' */
		prop_cand_t c = x->cand[i];
		int k = c.gi * 2 + (c.rel == REL_SLAVE), j = i;
		for (; j > 0 && x->cand[j - 1].gi * 2 + (x->cand[j - 1].rel == REL_SLAVE) > k; j--)
			x->cand[j] = x->cand[j - 1];
		x->cand[j] = c;
	}
}

/* the group tree[i]'s copy is to receive from, for a copy whose group (or
 * master) is grp[gi]: the copy made in gi, else the nearest one up, else the
 * source itself */
static uint32_t master_copy(const prop_ctx_t *x, int i, int gi)
{
	for (int hop = 0; gi > 0 && hop < PROP_GROUPS; hop++) {
		if (x->map[i][gi]) return x->map[i][gi];
		gi = grp_index(x, x->grp[gi].up);
	}
	return x->tree[i]->prop_group;
}

/* base, then the names from d up to top */
static void path_under(char *out, const char *base, const vfs_dentry_t *d, const vfs_dentry_t *top)
{
	const vfs_dentry_t *chain[32];
	int n = 0;
	for (; d && d != top && d->parent != d && n < 32; d = d->parent) chain[n++] = d;
	size_t p = strlen(base);
	if (p > 255) p = 255;
	memcpy(out, base, p);
	if (p == 1 && base[0] == '/') p = 0;
	for (int i = n - 1; i >= 0 && p < 254; i--) {
		out[p++] = '/';
		for (const char *s = chain[i]->name; *s && p < 255; s++) out[p++] = *s;
	}
	if (!p) out[p++] = '/';
	out[p] = '\0';
}

static void copy_prop(prop_ctx_t *x, vfs_mount_t *nm, int i, const prop_cand_t *c)
{
	const vfs_mount_t *src = x->tree[i];
	if (c->rel == REL_PEER) {
		nm->prop_group  = src->prop_group;
		nm->prop_master = src->prop_master;
	} else if (c->rel == REL_SHARED_SLAVE) {
		nm->prop_master = master_copy(x, i, grp_index(x, x->grp[c->gi].up));
		if (!x->map[i][c->gi]) x->map[i][c->gi] = group_new();
		nm->prop_group = x->map[i][c->gi];
	} else {
		nm->prop_group  = 0;
		nm->prop_master = master_copy(x, i, c->gi);
	}
	nm->unbindable = 0;
}

/* the tree, copied into c->t's namespace on the same dentries */
static int tree_copy(prop_ctx_t *x, const prop_cand_t *c)
{
	vfs_mount_t *cp[PROP_TREE];
	int made = 0;
	for (int i = 0; i < x->ntree; i++) {
		vfs_mount_t *src = x->tree[i];
		uint32_t key = c->key;   /* in the view of the mount it went to, or of a bind copied with it */
		for (int j = 0; j < i; j++)
			if (cp[j] && src->under_id && src->under_id == x->tree[j]->mnt_id) key = cp[j]->mnt_id;
		/* a mount below the tree's top that the namespace shows there already
		 * (dentries are shared: a bind of a tree shows what is mounted in it) */
		vfs_mount_t *have = NULL;
		for (vfs_mount_t *e = c->ns->mounts; e && i && !have; e = e->next)
			if (e->mountpoint == src->mountpoint && e->root == src->root && e->under_id == key) have = e;
		if (have) { cp[i] = have; continue; }
		vfs_mount_t *nm = vfs_mount_copy_locked(src);
		cp[i] = nm;
		if (!nm) continue;
		vfs_mount_sb_link(nm);
		nm->under_id = key;
		if (i == 0) path_under(nm->mnt_path, c->t->mnt_path, src->mountpoint, c->t->root);
		else if (cp[0]) path_under(nm->mnt_path, cp[0]->mnt_path, src->mountpoint, x->tree[0]->root);
		nm->path_root = c->t->path_root;
		copy_prop(x, nm, i, c);
		nm->next = c->ns->mounts;
		c->ns->mounts = nm;
		made++;
	}
	if (made) vfs_mounts_changed_in(c->ns);
	return made;
}

int mnt_prop_attach(mnt_namespace_t *ns, vfs_mount_t *c)
{
	if (!c->mountpoint) return 0;
	vfs_mount_t *p = mnt_prop_holder(ns, c->mountpoint, c->under_id, c);
	if (!p || !p->prop_group) return 0;
	prop_ctx_t *x = kmalloc(sizeof(*x));
	if (!x) return 0;
	memset(x, 0, sizeof(*x));
	tree_gather(x, ns, c);
	for (int i = 0; i < x->ntree; i++)   /* under a shared parent the tree is shared */
		if (!x->tree[i]->prop_group) x->tree[i]->prop_group = group_new();
	groups_below(x, p->prop_group);
	cands_find(x, ns, p, c->mountpoint, c->under_id);
	int made = 0;
	for (int i = 0; i < x->ncand; i++) made += tree_copy(x, &x->cand[i]);
	kfree(x);
	return made;
}

/* is anything of ns mounted below e, in e's view? */
static int has_below(mnt_namespace_t *ns, const vfs_mount_t *e)
{
	for (vfs_mount_t *f = ns->mounts; f; f = f->next)
		if (f != e && f->mountpoint && f->root != e->root && dentry_below(f->mountpoint, e->root) &&
		    ((!f->under_id && !e->alone) || f->under_id == e->under_id || f->under_id == mnt_prop_view(e)))
			return 1;
	return 0;
}

static void unlink_from(mnt_namespace_t *ns, vfs_mount_t *e)
{
	for (vfs_mount_t **pp = &ns->mounts; *pp; pp = &(*pp)->next)
		if (*pp == e) { *pp = e->next; break; }
	e->next = NULL;
	if (e->mountpoint) vfs_dentry_unpin_locked(e->mountpoint);
	if (e->over) vfs_dentry_unpin_locked(e->over);
	if (e->pin_root && e->root) vfs_dentry_unpin_locked(e->root);
	vfs_mounts_changed_in(ns);
}

/* Every view that a mount related to p sees d in gets its copy of c taken
 * away: p's own included, since a namespace that shows one tree through
 * several mounts of it may hold c's copy in any of them. */
int mnt_prop_umount(mnt_namespace_t *ns, vfs_mount_t *c, vfs_mount_t *p, int lazy,
                    vfs_mount_t **out, int cap)
{
	(void)ns;
	if (!p || !p->prop_group || !c->mountpoint || !c->prop_group) return 0;
	prop_ctx_t *x = kmalloc(sizeof(*x));
	if (!x) return 0;
	memset(x, 0, sizeof(*x));
	groups_below(x, p->prop_group);
	int n = 0;
	FOR_EACH_MOUNT(tns, t) {
		int gi;
		if (n == cap || relation(x, t, &gi) == REL_NONE || !dentry_below(c->mountpoint, t->root)) continue;
		uint32_t key = mnt_prop_view(t);
		for (vfs_mount_t *e = tns->mounts; e; e = e->next) {
			if (e == c || e == t || e->mountpoint != c->mountpoint || e->under_id != key ||
			    !receives_from(e, c->prop_group))
				continue;
			if (!lazy && (e->files || has_below(tns, e))) break;
			unlink_from(tns, e);
			out[n++] = e;
			break;
		}
	}
	kfree(x);
	return n;
}
