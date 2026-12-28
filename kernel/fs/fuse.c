/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* FUSE: file systems that are programs. A program opens /dev/fuse and mounts with
 * that descriptor (fd=N, usually by way of fusermount); from then on every
 * operation on the mount is a message it reads there, and its answer is one it
 * writes. AppImage, sshfs, ntfs-3g and the like are such programs. The messages
 * are those of Linux's <linux/fuse.h>, protocol 7.14; docs/FUSE.md says what of it
 * is here.
 *
 * - A node is what the program calls one file, by its number. Lookups count on it
 *   and are given back (FORGET) when no inode, child or open file uses it.
 *   An inode is made per dentry, as for the disk filesystems; those of one node
 *   are kept alike.
 * - A name found is trusted for as long as the program said, and while something
 *   at or below it is open, so that every open of a file meets in one inode and
 *   locks work between them.
 * - Reads and writes go to the program as they come: no page is cached, and a
 *   mapping holds copies (mm/filecopy.c).
 * - A request that waits for its answer ends early only for a signal that comes
 *   before the program has read it, or one that kills. Other signals are told
 *   (INTERRUPT), and the program answers sooner or not.
 * - When the program is gone (its last descriptor closed, or the mount), whoever
 *   waits gets ENOTCONN, and so does everyone after.
 *
 * conn->lock guards all of a connection: queues, nodes and their inodes' lists. It
 * may be taken under vfs_lock (an inode let go), and nothing is called under it
 * but wakes. */
#include <kernel/vfs.h>
#include <kernel/fscred.h>
#include <kernel/poll.h>
#include <kernel/proc.h>
#include <kernel/sync.h>
#include <kernel/ktimer.h>
#include <kernel/hal.h>
#include <kernel/kout.h>
#include <kernel/kprintf.h>
#include <kernel/errno.h>
#include <kernel/user_namespace.h>
#include <kernel/fs/devfs.h>
#include <kernel/lib/fsopts.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <uapi/fuse.h>

#define ROOT_ID      1
#define KIND         0170000u          /* of a mode: which kind of file */
#define DATA_MAX     (128u * 1024)   /* bytes one READ or WRITE carries */
#define DIR_CHUNK    32768u          /* what one READDIR may answer */
#define NODE_HASH    256
#define LINK_MAX_LEN 4095
#define DIR_MAX      (64u << 20)     /* bytes of one listing: above a million names */
#define DIRS_MAX     (128u << 20)    /* and of all that a connection's inodes keep */

struct conn;
typedef struct req {
	ktimer_t      limit;            /* first */
	struct req   *next, *inext;     /* pending or sent; interrupts to tell */
	struct conn  *c;
	uint32_t      refs;             /* the queue's and the caller's; under c->lock */
	volatile enum { R_NEW, R_PENDING, R_SENT, R_TAKEN, R_DONE } state;
	uint8_t       told;
	volatile uint8_t late;          /* limit is over */
	int           error;
	uint8_t      *in, *out;         /* the message with its header; room for the answer */
	uint32_t      inlen, cap, len;
	void        (*done)(struct conn *c, struct req *r);   /* nobody waits: called with the answer */
	wait_queue_t  wait;
	process_t    *deaf;             /* who waits and hears no signal but one that kills */
} req_t;

typedef struct handle {
	struct handle *next;            /* the node's */
	struct node   *node;
	uint64_t       fh;
	uint32_t       flags;
	uint8_t        wr, none;        /* none: the program keeps no open files, there is nothing to release */
} handle_t;

typedef struct node {
	struct conn  *c;
	struct node  *hnext, *parent;   /* parent: pinned, for ".."; NULL for the root */
	struct vnode *vnodes;
	handle_t     *handles;
	uint64_t      id, nlookup;
	uint32_t      pins, busy;       /* children in memory; files open at or below it */
	uint64_t      found, expires, attr_expires;   /* ns */
	fuse_attr_t   attr;
	char         *link;             /* a symlink's text: readlink is asked under vfs_lock */
	vfs_turn_t    turn;             /* of what moves its end, on every vfs_inode too */
} node_t;

/* the VFS frees it with kfree: the inode comes first */
typedef struct vnode {
	vfs_inode_t   vi;
	struct vnode *next;
	handle_t     *made;             /* open already, by the create that made the file, for the task that did */
	process_t    *maker;
	/* a directory's listing as last read from its start: answers, and where each entry is in them */
	uint8_t     **chunk;
	uint32_t     *ent, nchunk, nent, bytes;
} vnode_t;
#define ENT(chunk, off)  ((chunk) << 12 | (off) >> 3)
#define ENT_CHUNKS       (1u << 20)

typedef struct conn {
	spinlock_t   lock;
	uint32_t     refs;              /* nodes and inodes, descriptors, mounts, requests */
	uint32_t     devs, users;       /* descriptors; mounts and open files */
	uint8_t      connected, inited, blk, allow_other, default_perm, no_create, no_flush, atomic_trunc;
	uint8_t      no_xattr;          /* XATTR_BIT of each call the program does not know */
	uint32_t     user_id, group_id, max_read, max_write;
	uint64_t     uniq, distrust;    /* names found before distrust (ns) are asked again */
	req_t       *pend, **pend_end, *sent, *ints;
	node_t      *forget, *hash[NODE_HASH], *root;
	uint32_t     mounts, turn;
	uint32_t     dir_bytes;         /* all listings' */
	rename_turn_t rename;
	vfs_dentry_t *root_dentry;
	struct poll_src src;            /* the program waits here for work */
	wait_queue_t ready;             /* and everyone else for its answer to INIT */
} conn_t;

static vfs_iops_t fuse_iops;
static vfs_fops_t fuse_fops, dev_fops;

/* ── lifetime ─────────────────────────────────────────────── */
static void conn_get(conn_t *c) { atomic_fetch_add32(&c->refs, 1); }

static void conn_put(conn_t *c)
{
	if (atomic_sub_fetch32(&c->refs, 1)) return;
	atomic_sub_fetch32(&vfs_rename_turns, 1);
	kfree(c->root);                 /* it is there as long as the connection */
	kfree(c);
}

static void req_free(req_t *r)
{
	conn_t *c = r->c;
	kfree(r->in);
	kfree(r->out);
	kfree(r);
	conn_put(c);
}

static void req_put(req_t *r)
{
	uint64_t f = spin_lock_irq(&r->c->lock);
	int last = --r->refs == 0;
	spin_unlock_irq(&r->c->lock, f);
	if (last) req_free(r);
}

/* r's answer is there (or never comes). c->lock held; the queue's reference is the caller's to put */
static void req_done(req_t *r, int error)
{
	r->state = R_DONE;
	r->error = error;
	wake_up(&r->wait);
	if (r->deaf) task_wake(r->deaf);
}

static void unlink_req(req_t **list, req_t *r)
{
	for (; *list; list = &(*list)->next) if (*list == r) { *list = r->next; r->next = NULL; return; }
}

static void pend_remove(conn_t *c, req_t *r)
{
	unlink_req(&c->pend, r);
	c->pend_end = &c->pend;
	while (*c->pend_end) c->pend_end = &(*c->pend_end)->next;
}

/* no more requests: everyone who waits is told, the program reads ENODEV */
static void conn_abort(conn_t *c)
{
	req_t *all = NULL;
	node_t *n;
	uint64_t f = spin_lock_irq(&c->lock);
	c->connected = 0;
	for (int i = 0; i < 2; i++) {
		req_t **from = i ? &c->sent : &c->pend;
		while (*from) {
			req_t *r = *from;
			*from = r->next;
			req_done(r, -ENOTCONN);
			r->next = all;
			all = r;
		}
	}
	c->pend_end = &c->pend;
	req_t *ints = c->ints;
	c->ints = NULL;
	n = c->forget;
	c->forget = NULL;
	spin_unlock_irq(&c->lock, f);
	wake_up(&c->src);
	wake_up(&c->ready);
	while (ints) { req_t *r = ints; ints = r->inext; req_put(r); }
	while (all) { req_t *r = all; all = r->next; req_put(r); }
	while (n) { node_t *d = n; n = d->hnext; kfree(d->link); kfree(d); conn_put(c); }
}

/* ── nodes ────────────────────────────────────────────────── */
static node_t **node_slot(conn_t *c, uint64_t id) { return &c->hash[(id ^ id >> 8 ^ id >> 20) % NODE_HASH]; }

static node_t *node_find(conn_t *c, uint64_t id)
{
	node_t *n = *node_slot(c, id);
	while (n && n->id != id) n = n->hnext;
	return n;
}

/* n and each directory above it that nothing uses any more: out of the table, and to
 * the program what it counted. c->lock held. Returns those to free at once. */
static node_t *node_let_go(node_t *n)
{
	conn_t *c = n->c;
	node_t *dead = NULL;
	while (n && !n->vnodes && !n->pins && !n->handles && n != c->root) {
		node_t *up = n->parent, **pp = node_slot(c, n->id);
		while (*pp != n) pp = &(*pp)->hnext;
		*pp = n->hnext;
		if (up) up->pins--;
		node_t **to = c->connected ? &c->forget : &dead;
		n->hnext = *to;
		*to = n;
		n = up;
	}
	return dead;
}

static void nodes_free(conn_t *c, node_t *dead)
{
	while (dead) { node_t *d = dead; dead = d->hnext; kfree(d->link); kfree(d); conn_put(c); }
	if (c->forget) poll_src_wake(&c->src, POLLIN_SET);
}

static void busy_add(node_t *n, uint32_t by) { for (; n; n = n->parent) n->busy += by; }

/* n is a child of dir now. c->lock held. NULL or what to free */
static node_t *node_move(node_t *n, node_t *dir)
{
	node_t *was = n->parent;
	if (was == dir || n == n->c->root) return NULL;
	for (node_t *up = dir; up; up = up->parent) if (up == n) return NULL;   /* the program makes a ring of them: not here */
	if (was) { busy_add(was, 0u - n->busy); was->pins--; }
	n->parent = dir;
	dir->pins++;
	busy_add(dir, n->busy);
	return was ? node_let_go(was) : NULL;
}

/* what the program said of n into the inodes that show it. c->lock held */
static void node_show(node_t *n)
{
	const fuse_attr_t *a = &n->attr;
	for (vnode_t *v = n->vnodes; v; v = v->next) {
		vfs_inode_t *in = &v->vi;
		in->ino = a->ino ? a->ino : n->id;
		in->mode = a->mode;
		in->uid = a->uid;
		in->gid = a->gid;
		in->nlink = a->nlink;
		in->rdev = a->rdev;
		in->size = S_ISLNK(a->mode) && n->link ? strlen(n->link) : a->size;
		in->atime = (int64_t)a->atime; in->atime_nsec = a->atimensec;
		in->mtime = (int64_t)a->mtime; in->mtime_nsec = a->mtimensec;
		in->ctime = (int64_t)a->ctime; in->ctime_nsec = a->ctimensec;
	}
}

static uint64_t until(uint64_t sec, uint32_t nsec)
{
	uint64_t now = mono_ns();
	if (sec > (1ULL << 32)) sec = 1ULL << 32;
	return now + sec * 1000000000ULL + (nsec < 1000000000u ? nsec : 999999999u);
}

/* attributes that can be: a kind of file there is, and the one n had. */
static int attr_ok(const node_t *n, const fuse_attr_t *a)
{
	uint32_t k = a->mode & KIND;
	if (k != S_IFREG && k != S_IFDIR && k != S_IFLNK && k != S_IFCHR && k != S_IFBLK && k != S_IFIFO && k != S_IFSOCK) return 0;
	return (int64_t)a->size >= 0 && (!n || !((n->attr.mode ^ a->mode) & KIND));
}

static void node_attr(node_t *n, const fuse_attr_t *a, uint64_t sec, uint32_t nsec)
{
	uint64_t f = spin_lock_irq(&n->c->lock);
	n->attr = *a;
	n->attr_expires = until(sec, nsec);
	node_show(n);
	spin_unlock_irq(&n->c->lock, f);
}

/* an inode of n, which the caller keeps from going (c->lock not held) */
static vnode_t *vnode_new(void) { vnode_t *v = kmalloc(sizeof *v); if (v) memset(v, 0, sizeof *v); return v; }

static void vnode_join(vnode_t *v, node_t *n)   /* c->lock held */
{
	vfs_inode_t *in = &v->vi;
	conn_get(n->c);
	in->refcount = 1;
	in->priv = n;
	in->priv_static = 1;            /* fuse_release lets go of it */
	in->i_sb = n->c;
	in->iops = &fuse_iops;
	in->fops = S_ISREG(n->attr.mode) ? &fuse_fops : NULL;
	in->turn = S_ISREG(n->attr.mode) ? &n->turn : NULL;
	in->lookup_copy = 1;
	in->may_go = 1;
	v->next = n->vnodes;
	n->vnodes = v;
	node_show(n);
	/* a pipe or a device of its own is the VFS's to open, by its number */
}

static void listing_drop(conn_t *c, vnode_t *v)
{
	atomic_sub_fetch32(&c->dir_bytes, v->bytes);
	v->bytes = 0;
	for (uint32_t i = 0; i < v->nchunk; i++) kfree(v->chunk[i]);
	kfree(v->chunk);
	kfree(v->ent);
	v->chunk = NULL;
	v->ent = NULL;
	v->nchunk = v->nent = 0;
}

static void handle_release(conn_t *c, handle_t *h);

/* iops->release: the VFS frees the inode after it. May run under vfs_lock. */
static void fuse_release(vfs_inode_t *in)
{
	vnode_t *v = (vnode_t *)in;
	node_t *n = in->priv;
	conn_t *c = n->c;
	listing_drop(c, v);
	if (v->made) handle_release(c, v->made);
	uint64_t f = spin_lock_irq(&c->lock);
	for (vnode_t **pp = &n->vnodes; *pp; pp = &(*pp)->next) if (*pp == v) { *pp = v->next; break; }
	node_t *dead = node_let_go(n);
	spin_unlock_irq(&c->lock, f);
	nodes_free(c, dead);
	conn_put(c);                    /* vnode_join's */
}

/* iops->revalidate, under vfs_lock */
static int fuse_revalidate(vfs_inode_t *in)
{
	node_t *n = in->priv;
	if (n->busy || n == n->c->root || (n->found > n->c->distrust && mono_ns() < n->expires)) return 1;
	return vfs_renaming() && mono_ns() - n->found < 5000000000ULL;   /* found on the way to that lock, and not asked for under it */
}

/* ── requests ─────────────────────────────────────────────── */
static req_t *req_new(conn_t *c, uint32_t op, uint64_t node, uint32_t arglen, uint32_t cap)
{
	req_t *r = kmalloc(sizeof *r);
	if (!r) return NULL;
	memset(r, 0, sizeof *r);
	r->inlen = (uint32_t)sizeof(fuse_in_header_t) + arglen;
	r->in = kmalloc_buf(r->inlen);
	if (cap) r->out = kmalloc_buf(cap);
	if (!r->in || (cap && !r->out)) { kfree(r->in); kfree(r->out); kfree(r); return NULL; }
	process_t *p = task_current();
	fuse_in_header_t *h = (void *)r->in;
	*h = (fuse_in_header_t){ .len = r->inlen, .opcode = op, .nodeid = node, .uid = task_fsuid(p), .gid = task_fsgid(p),
	                         .pid = p ? (uint32_t)p->pid : 0 };
	r->cap = cap;
	r->c = c;
	r->refs = 1;
	conn_get(c);
	wait_queue_init(&r->wait);
	return r;
}
static void *req_arg(req_t *r) { return r->in + sizeof(fuse_in_header_t); }

/* r behind the others, with a reference of the queue's. c->lock held */
static void req_queue(conn_t *c, req_t *r)
{
	((fuse_in_header_t *)r->in)->unique = c->uniq += 2;   /* odd ones are the interrupts' */
	r->refs++;
	r->state = R_PENDING;
	r->next = NULL;
	*c->pend_end = r;
	c->pend_end = &r->next;
}

/* r goes out and nobody waits; the caller's reference goes with it */
static void req_post(req_t *r)
{
	conn_t *c = r->c;
	uint64_t f = spin_lock_irq(&c->lock);
	if (c->connected) req_queue(c, r);
	spin_unlock_irq(&c->lock, f);
	poll_src_wake(&c->src, POLLIN_SET);
	req_put(r);
}

/* Sleep on q once. c->lock is held, and dropped. -EINTR: a signal is there. */
static int sleep_once(conn_t *c, wait_queue_t *q, uint64_t f)
{
	sleep_on_locked(q, &c->lock, f);
	return task_has_actionable_signal() ? -EINTR : 0;
}

static void req_late(ktimer_t *t)
{
	req_t *r = (req_t *)t;
	uint64_t f = spin_lock_irq(&r->c->lock);
	r->late = 1;
	wake_up(&r->wait);
	wake_up(&r->c->ready);
	if (r->deaf) task_wake(r->deaf);
	spin_unlock_irq(&r->c->lock, f);
}

static long req_wait(req_t *r, uint32_t min)
{
	conn_t *c = r->c;
	process_t *me = task_current();
	uint64_t f = spin_lock_irq(&c->lock);
	while (c->connected && !c->inited) {
		if (r->late) { spin_unlock_irq(&c->lock, f); return -ETIMEDOUT; }
		if (sleep_once(c, &c->ready, f)) return -EINTR;
		f = spin_lock_irq(&c->lock);
	}
	if (!c->connected) { spin_unlock_irq(&c->lock, f); return -ENOTCONN; }
	req_queue(c, r);
	spin_unlock_irq(&c->lock, f);
	poll_src_wake(&c->src, POLLIN_SET);
	int signal = 0;
	for (;;) {
		f = spin_lock_irq(&c->lock);
		if (r->state == R_DONE) break;
		if (signal && r->state == R_PENDING) {      /* the program knows nothing of it */
			pend_remove(c, r);
			r->refs--;
			spin_unlock_irq(&c->lock, f);
			return -EINTR;
		}
		if (r->late || (signal && fatal_signal_pending(me))) {   /* the answer finds the queue's reference */
			r->deaf = NULL;
			c->distrust = mono_ns();        /* it may still do what it was asked for */
			spin_unlock_irq(&c->lock, f);
			return r->late ? -ETIMEDOUT : -EINTR;
		}
		if (signal && !r->told && r->state == R_SENT) {
			r->told = 1;
			r->refs++;
			r->inext = c->ints;
			c->ints = r;
			spin_unlock_irq(&c->lock, f);
			poll_src_wake(&c->src, POLLIN_SET);
			continue;
		}
		if (!signal) {
			if (sleep_once(c, &r->wait, f)) signal = 1;
			continue;
		}
		r->deaf = me;           /* a signal that is there already would end any other sleep at once */
		spin_unlock_irq(&c->lock, f);
		task_sleep_if(r->state != R_DONE && !r->late && !fatal_signal_pending(me));
	}
	int e = r->error;
	spin_unlock_irq(&c->lock, f);
	if (e) return e;
	return r->len < min ? -EIO : (long)r->len;
}

/* Send r and wait for the answer: its length (at least min), or -errno. The caller
 * puts r after it looked at r->out. While a path is walked, nothing that was removed
 * anywhere is freed (grave_advance in vfs.c), so there the waits of one call have a limit: a program
 * whose network is gone would take the machine's memory. */
static long req_call(req_t *r, uint32_t min)
{
	if (vfs_renaming()) return -EBUSY;      /* every rename of the machine would wait for this program */
	uint64_t end = vfs_walk_limit();
	if (!end) return req_wait(r, min);
	if (mono_ns() >= end) return -ETIMEDOUT;
	ktimer_setup(&r->limit, req_late);
	ktimer_start(&r->limit, end);
	long n = req_wait(r, min);
	ktimer_stop_sync(&r->limit);
	return n;
}

/* One with fixed arguments and up to two names or values behind them, answered into
 * out (outlen bytes, or nothing) */
static long call(conn_t *c, uint32_t op, uint64_t node, const void *arg, uint32_t arglen, const void *a, uint32_t alen,
                 const void *b, uint32_t blen, void *out, uint32_t outlen)
{
	req_t *r = req_new(c, op, node, arglen + alen + blen, outlen);
	if (!r) return -ENOMEM;
	uint8_t *p = req_arg(r);
	memcpy(p, arg, arglen);
	memcpy(p + arglen, a, alen);
	memcpy(p + arglen + alen, b, blen);
	long n = req_call(r, outlen);
	if (n >= 0 && outlen) memcpy(out, r->out, outlen);
	req_put(r);
	return n;
}
#define NAME(s) (s), (uint32_t)strlen(s) + 1

/* Whose mount it is: without allow_other nobody but the one who mounted it is let
 * near a program of theirs, root neither: it could hold up or mislead them. */
static int allowed(const conn_t *c)
{
	const process_t *p = task_current();
	if (c->allow_other || !p) return 1;
	return p->uid == c->user_id && p->euid == c->user_id && p->suid == c->user_id &&
	       p->gid == c->group_id && p->egid == c->group_id && p->sgid == c->group_id;
}

/* ── /dev/fuse ────────────────────────────────────────────── */
static int dev_work(const conn_t *c) { return c->ints || c->pend || c->forget || !c->connected; }

static ssize_t dev_read(vfs_file_t *f, void *buf, size_t len)
{
	conn_t *c = __atomic_load_n(&f->priv, __ATOMIC_ACQUIRE);
	if (!c) return -EPERM;
	if (len < FUSE_MIN_READ_BUFFER) return -EINVAL;
	for (;;) {
		uint64_t l = spin_lock_irq(&c->lock);
		if (!c->connected) { spin_unlock_irq(&c->lock, l); return -ENODEV; }
		if (c->ints) {
			req_t *r = c->ints;
			struct { fuse_in_header_t h; uint64_t unique; } m = { { .len = sizeof m, .opcode = FUSE_INTERRUPT }, 0 };
			c->ints = r->inext;
			m.unique = ((fuse_in_header_t *)r->in)->unique;
			m.h.unique = m.unique | 1;
			int still = r->state == R_SENT;
			spin_unlock_irq(&c->lock, l);
			req_put(r);
			if (!still) continue;
			return fop_copy_to(buf, &m, sizeof m) ? -EFAULT : (ssize_t)sizeof m;
		}
		/* both kinds wait: by turns, so that neither holds up the other */
		if (c->forget && (!c->pend || (++c->turn & 7) == 0) && c->inited) {
			node_t *n = c->forget;
			c->forget = n->hnext;
			struct { fuse_in_header_t h; uint64_t nlookup; } m =
				{ { .len = sizeof m, .opcode = FUSE_FORGET, .nodeid = n->id, .unique = c->uniq += 2 }, n->nlookup };
			spin_unlock_irq(&c->lock, l);
			kfree(n->link);
			kfree(n);
			conn_put(c);
			return fop_copy_to(buf, &m, sizeof m) ? -EFAULT : (ssize_t)sizeof m;
		}
		req_t *r = c->pend;
		if (r) {
			c->pend = r->next;
			if (!c->pend) c->pend_end = &c->pend;
			int small = r->inlen > len;
			r->next = NULL;
			if (small) req_done(r, -EIO);
			else { r->state = R_SENT; r->next = c->sent; c->sent = r; }
			r->refs++;                      /* while its bytes are copied: the answer may come first */
			int gone = small;
			spin_unlock_irq(&c->lock, l);
			ssize_t got = r->inlen;
			if (!small && fop_copy_to(buf, r->in, r->inlen)) {
				got = -EFAULT;
				l = spin_lock_irq(&c->lock);
				if (r->state == R_SENT) { unlink_req(&c->sent, r); req_done(r, -EIO); gone = 1; }
				spin_unlock_irq(&c->lock, l);
			}
			if (gone) req_put(r);
			req_put(r);
			if (small) continue;
			return got;
		}
		spin_unlock_irq(&c->lock, l);
		if (f->flags & O_NONBLOCK) return -EAGAIN;
		long w = poll_src_wait(&c->src, POLLIN, dev_work(c), POLL_FOREVER);
		if (w) return w;
	}
}

static ssize_t dev_write(vfs_file_t *f, const void *buf, size_t len)
{
	conn_t *c = __atomic_load_n(&f->priv, __ATOMIC_ACQUIRE);
	fuse_out_header_t h;
	if (!c) return -EPERM;
	if (len < sizeof h) return -EINVAL;
	if (fop_copy_from(&h, buf, sizeof h)) return -EFAULT;
	if (h.len != len) return -EINVAL;
	if (!h.unique) {                /* news: what it knows changed, a name or a file. All names are asked again */
		c->distrust = mono_ns();
		return (ssize_t)len;
	}
	if (h.error > 0 || h.error <= -1000 || (h.error && len != sizeof h)) return -EINVAL;
	if (h.unique & 1) return (ssize_t)len;   /* of an interrupt: nothing hangs on it */
	uint64_t l = spin_lock_irq(&c->lock);
	req_t *r = c->sent;
	while (r && ((fuse_in_header_t *)r->in)->unique != h.unique) r = r->next;
	if (!r) { int on = c->connected; spin_unlock_irq(&c->lock, l); return on ? -ENOENT : -ENODEV; }
	unlink_req(&c->sent, r);
	r->state = R_TAKEN;             /* its reference is this call's now */
	spin_unlock_irq(&c->lock, l);
	ssize_t ret = (ssize_t)len;
	int e = h.error;
	r->len = (uint32_t)(len - sizeof h);
	if (!e && r->len > r->cap) { e = -EIO; ret = -EINVAL; }
	else if (r->len && fop_copy_from(r->out, (const uint8_t *)buf + sizeof h, r->len)) { e = -EIO; ret = -EFAULT; }
	if (r->done) { r->error = e; r->done(c, r); }
	l = spin_lock_irq(&c->lock);
	req_done(r, e);
	spin_unlock_irq(&c->lock, l);
	req_put(r);
	return ret;
}

static int dev_poll(vfs_file_t *f)
{
	const conn_t *c = f->priv;
	if (!c || !c->connected) return POLLERR;
	return POLLOUT_SET | (dev_work(c) ? POLLIN_SET : 0);
}

static struct poll_src *dev_poll_src(vfs_file_t *f)
{
	conn_t *c = f->priv;
	return c ? &c->src : NULL;
}

static int dev_close(vfs_file_t *f)
{
	conn_t *c = f->priv;
	if (!c) return 0;
	if (atomic_sub_fetch32(&c->devs, 1) == 0) conn_abort(c);
	conn_put(c);
	return 0;
}

/* f, a /dev/fuse nobody mounted with yet, belongs to c from here on */
static int dev_attach(vfs_file_t *f, conn_t *c)
{
	void *none = NULL;
	conn_get(c);
	atomic_fetch_add32(&c->devs, 1);
	if (__atomic_compare_exchange_n(&f->priv, &none, c, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
	atomic_sub_fetch32(&c->devs, 1);
	conn_put(c);
	return -EINVAL;
}

static int dev_ioctl(vfs_file_t *f, uint32_t cmd, uint64_t arg)
{
	uint32_t fd;
	if (cmd != FUSE_DEV_IOC_CLONE) return -ENOTTY;
	if (copy_from_user(&fd, (void *)arg, sizeof fd)) return -EFAULT;
	FDGET(o, (int)fd);
	if (!o.file || !o.file->inode || o.file->inode->fops != &dev_fops || !o.file->priv) return -EINVAL;
	return dev_attach(f, o.file->priv);
}

static vfs_fops_t dev_fops = { .read = dev_read, .write = dev_write, .poll = dev_poll, .poll_src = dev_poll_src,
                               .close = dev_close, .ioctl = dev_ioctl, .write_record = DATA_MAX + 4096 };

/* ── names ────────────────────────────────────────────────── */
/* An answer names a file: its inode in *out, whose node counts the lookup. 0 or -errno;
 * -ENOENT for the answer that there is none. */
static int entry_inode(node_t *dir, const fuse_entry_out_t *e, vfs_inode_t **out)
{
	conn_t *c = dir->c;
	*out = NULL;
	if (!e->nodeid) return -ENOENT;
	if (e->nodeid == ROOT_ID || !attr_ok(NULL, &e->attr)) return -EIO;
	vnode_t *v = vnode_new();
	node_t *fresh = kmalloc(sizeof *fresh);
	char *link = NULL;
	if (!v || !fresh) { kfree(v); kfree(fresh); return -ENOMEM; }
	if (S_ISLNK(e->attr.mode)) {
		req_t *r = req_new(c, FUSE_READLINK, e->nodeid, 0, LINK_MAX_LEN);
		long n = r ? req_call(r, 0) : -ENOMEM;
		link = n >= 0 ? kmalloc_buf((size_t)n + 1) : NULL;
		if (link) { memcpy(link, r->out, (size_t)n); link[n] = 0; }
		if (r) req_put(r);
		/* the link is there though its text cannot be had: it reads as nothing */
	}
	memset(fresh, 0, sizeof *fresh);
	uint64_t f = spin_lock_irq(&c->lock);
	node_t *n = node_find(c, e->nodeid), *dead = NULL;
	if (n && ((n->attr.mode ^ e->attr.mode) & KIND)) {   /* a number used again while the old file is in use */
		n->nlookup++;
		spin_unlock_irq(&c->lock, f);
		kfree(v); kfree(fresh); kfree(link);
		return -EIO;
	}
	if (!n) {
		n = fresh;
		fresh = NULL;
		n->c = c;
		conn_get(c);
		n->id = e->nodeid;
		node_t **pp = node_slot(c, n->id);
		n->hnext = *pp;
		*pp = n;
	}
	n->nlookup++;
	n->attr = e->attr;
	n->found = mono_ns();
	n->expires = until(e->entry_valid, e->entry_valid_nsec);
	n->attr_expires = until(e->attr_valid, e->attr_valid_nsec);
	/* the text of a link that is in use stays where it is: readers have no lock */
	if (!n->link) { n->link = link; link = NULL; }
	vnode_join(v, n);
	dead = node_move(n, dir);
	spin_unlock_irq(&c->lock, f);
	nodes_free(c, dead);
	kfree(fresh);
	kfree(link);
	*out = &v->vi;
	return 0;
}

/* an answer whose file nobody asked for: the count goes back */
static void entry_drop(node_t *dir, const fuse_entry_out_t *e)
{
	vfs_inode_t *in;
	if (entry_inode(dir, e, &in) == 0) vfs_inode_free(in);
}

static vfs_inode_t *node_inode(node_t *n)
{
	vnode_t *v = vnode_new();
	if (!v) return NULL;
	uint64_t f = spin_lock_irq(&n->c->lock);
	vnode_join(v, n);
	spin_unlock_irq(&n->c->lock, f);
	return &v->vi;
}

static vfs_inode_t *fuse_lookup(vfs_inode_t *dv, const char *name)
{
	node_t *dir = dv->priv;
	vfs_inode_t *in = NULL;
	fuse_entry_out_t e;
	if (!allowed(dir->c)) { vfs_walk_refuse(EACCES); return NULL; }
	if (!strcmp(name, ".")) return node_inode(dir);
	if (!strcmp(name, "..")) return node_inode(dir->parent ? dir->parent : dir);
	long r = call(dir->c, FUSE_LOOKUP, dir->id, NULL, 0, NAME(name), NULL, 0, &e, sizeof e);
	if (r >= 0) r = entry_inode(dir, &e, &in);
	if (r < 0 && r != -ENOENT) vfs_walk_refuse((int)-r);
	return in;
}

static int fuse_readlink(vfs_inode_t *in, char *buf, size_t size)
{
	const node_t *n = in->priv;
	size_t len = n->link ? strlen(n->link) : 0;
	if (!len || len >= size) return -1;
	memcpy(buf, n->link, len + 1);
	return 0;
}

/* The answer to one that made name in dir */
static int made(node_t *dir, long r, const fuse_entry_out_t *e)
{
	if (r < 0) return r == -ENOSYS ? -EPERM : (int)r;
	entry_drop(dir, e);
	dir->attr_expires = 0;
	return 0;
}

static int fuse_mknod(vfs_inode_t *dv, const char *name, mode_t mode, dev_t dev)
{
	node_t *dir = dv->priv;
	fuse_entry_out_t e;
	const fuse_mknod_in_t a = { .mode = mode & KIND ? mode : mode | S_IFREG, .rdev = dev };
	return made(dir, call(dir->c, FUSE_MKNOD, dir->id, &a, sizeof a, NAME(name), NULL, 0, &e, sizeof e), &e);
}

static int fuse_create(vfs_inode_t *dv, const char *name, mode_t mode) { return fuse_mknod(dv, name, (mode & 07777) | S_IFREG, 0); }

static int fuse_mkdir(vfs_inode_t *dv, const char *name, mode_t mode)
{
	node_t *dir = dv->priv;
	fuse_entry_out_t e;
	const fuse_mkdir_in_t a = { .mode = mode & 07777 };
	return made(dir, call(dir->c, FUSE_MKDIR, dir->id, &a, sizeof a, NAME(name), NULL, 0, &e, sizeof e), &e);
}

static int fuse_symlink(vfs_inode_t *dv, const char *name, const char *target)
{
	node_t *dir = dv->priv;
	fuse_entry_out_t e;
	return made(dir, call(dir->c, FUSE_SYMLINK, dir->id, NULL, 0, NAME(name), NAME(target), &e, sizeof e), &e);
}

static int fuse_link(vfs_inode_t *dv, const char *name, vfs_inode_t *target)
{
	node_t *dir = dv->priv, *n = target->priv;
	fuse_entry_out_t e;
	const uint64_t old = n->id;
	long r = call(dir->c, FUSE_LINK, dir->id, &old, sizeof old, NAME(name), NULL, 0, &e, sizeof e);
	n->attr_expires = 0;
	return made(dir, r, &e);
}

static int fuse_remove(vfs_inode_t *dv, const char *name, int want_dir)
{
	node_t *dir = dv->priv;
	long r = call(dir->c, want_dir ? FUSE_RMDIR : FUSE_UNLINK, dir->id, NULL, 0, NAME(name), NULL, 0, NULL, 0);
	dir->attr_expires = 0;
	/* the file itself, when something still shows it: one name fewer. Its inodes are not at
	 * hand here, so all attributes are asked again by whoever wants them */
	return r < 0 ? (r == -ENOSYS ? -EPERM : (int)r) : 0;
}
static int fuse_unlink(vfs_inode_t *dv, const char *name) { return fuse_remove(dv, name, 0); }

static int fuse_rename2(vfs_inode_t *od, const char *on, vfs_inode_t *nd, const char *nn, unsigned flags)
{
	node_t *a = od->priv, *b = nd->priv;
	const fuse_rename2_in_t m = { .newdir = b->id, .flags = flags };
	/* without flags the older message, which every program knows */
	long r = call(a->c, flags ? FUSE_RENAME2 : FUSE_RENAME, a->id, &m, flags ? sizeof m : sizeof m.newdir, NAME(on), NAME(nn), NULL, 0);
	a->attr_expires = b->attr_expires = 0;
	return r < 0 ? (r == -ENOSYS ? -EINVAL : (int)r) : 0;
}
static int fuse_rename(vfs_inode_t *od, const char *on, vfs_inode_t *nd, const char *nn) { return fuse_rename2(od, on, nd, nn, 0); }

static int name_ok(const char *s, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) if (!s[i] || s[i] == '/') return 0;
	return 1;
}

/* One entry for each idx. A listing is read whole when it is asked for from the start,
 * so what is removed or made while a caller goes through it moves nothing. */
static int listing_read(vnode_t *v)
{
	node_t *n = v->vi.priv;
	conn_t *c = n->c;
	fuse_open_in_t oa = { .flags = O_RDONLY | O_DIRECTORY };
	fuse_open_out_t oo = { 0 };
	uint32_t ncap = 0, ecap = 0;
	int opened = 1;
	long r = call(c, FUSE_OPENDIR, n->id, &oa, sizeof oa, NULL, 0, NULL, 0, &oo, sizeof oo);
	if (r == -ENOSYS) { opened = 0; oo.fh = 0; }
	else if (r < 0) return (int)r;
	uint64_t off = 0;
	for (;;) {
		req_t *q = req_new(c, FUSE_READDIR, n->id, sizeof(fuse_read_in_t), DIR_CHUNK);
		if (!q) { r = -ENOMEM; break; }
		*(fuse_read_in_t *)req_arg(q) = (fuse_read_in_t){ .fh = oo.fh, .offset = off, .size = DIR_CHUNK };
		r = req_call(q, 0);
		if (r <= 0) { req_put(q); break; }
		if (v->nchunk == ncap) {
			uint8_t **to = ncap < ENT_CHUNKS ? kmalloc_buf((ncap ? ncap * 2 : 8) * sizeof *to) : NULL;
			if (!to) { req_put(q); r = -ENOMEM; break; }
			memcpy(to, v->chunk, ncap * sizeof *to);
			kfree(v->chunk);
			v->chunk = to;
			ncap = ncap ? ncap * 2 : 8;
		}
		uint8_t *b = q->out;            /* the answer is kept as it is, a short one in as much as it takes */
		if ((uint32_t)r < DIR_CHUNK / 2 && (b = kmalloc_buf((size_t)r))) memcpy(b, q->out, (size_t)r);
		else q->out = NULL;
		req_put(q);
		if (!b) { r = -ENOMEM; break; }
		uint32_t at = 0, len = (uint32_t)r, ch = v->nchunk;
		v->chunk[v->nchunk++] = b;
		r = 0;
		v->bytes += len;
		if (atomic_fetch_add32(&c->dir_bytes, len) + len > DIRS_MAX || v->bytes > DIR_MAX) { r = -ENOMEM; break; }
		while (len - at >= FUSE_DIRENT_HEAD) {
			const fuse_dirent_t *d = (const void *)(b + at);
			uint32_t nl = d->namelen;
			if (!nl || nl > 255 || nl > len - at - FUSE_DIRENT_HEAD) { if (!nl || nl > 255) r = -EIO; break; }
			if (!name_ok(d->name, nl)) { r = -EIO; break; }
			off = d->off;
			if (!(d->name[0] == '.' && (nl == 1 || (nl == 2 && d->name[1] == '.')))) {   /* those two are the VFS's */
				if (v->nent == ecap) {
					uint32_t *to = kmalloc_buf((ecap ? ecap * 2 : 128) * sizeof *to);
					if (!to) { r = -ENOMEM; break; }
					memcpy(to, v->ent, ecap * sizeof *to);
					kfree(v->ent);
					v->ent = to;
					ecap = ecap ? ecap * 2 : 128;
				}
				v->ent[v->nent++] = ENT(ch, at);
			}
			uint32_t step = (FUSE_DIRENT_HEAD + nl + 7) & ~7u;
			if (step > len - at) { at = len; break; }
			at += step;
		}
		if (r < 0) break;
		if (!at) { r = -EIO; break; }   /* an answer with no entry in it would come for ever */
	}
	if (opened) {
		req_t *q = req_new(c, FUSE_RELEASEDIR, n->id, sizeof(fuse_release_in_t), 0);
		if (q) {
			*(fuse_release_in_t *)req_arg(q) = (fuse_release_in_t){ .fh = oo.fh, .flags = oa.flags };
			req_post(q);
		}
	}
	if (r < 0) listing_drop(c, v);
	return (int)r;
}

static int fuse_readdir(vfs_inode_t *dv, uint32_t idx, vfs_dirent_t *out)
{
	static mutex_t listing = MUTEX_INIT;      /* the listings' own, short but for the reading of one */
	vnode_t *v = (vnode_t *)dv;
	conn_t *c = ((node_t *)dv->priv)->c;
	if (!S_ISDIR(dv->mode)) return -1;
	if (!allowed(c)) return -EACCES;
	if (idx == 0 || !v->chunk) {
		/* read apart, then put in place: the program may be slow, and other listings wait for nobody */
		vnode_t t = { .vi.priv = dv->priv };
		int r = listing_read(&t);
		if (r < 0) return r;
		if (mutex_lock_killable(&listing)) { listing_drop(c, &t); return -EINTR; }
		vnode_t old = { .chunk = v->chunk, .ent = v->ent, .nchunk = v->nchunk, .nent = v->nent, .bytes = v->bytes };
		v->chunk = t.chunk; v->ent = t.ent; v->nchunk = t.nchunk; v->nent = t.nent; v->bytes = t.bytes;
		mutex_unlock(&listing);
		listing_drop(c, &old);
	}
	if (mutex_lock_killable(&listing)) return -EINTR;
	int r = -1;
	if (idx < v->nent) {
		const fuse_dirent_t *d = (const void *)(v->chunk[v->ent[idx] >> 12] + ((v->ent[idx] & 0xFFF) << 3));
		uint32_t nl = d->namelen;
		memcpy(out->name, d->name, nl);
		out->name[nl] = 0;
		out->ino = d->ino;
		out->mode = (d->type & 15) << 12;
		out->next_off = idx + 1;
		r = 0;
	}
	mutex_unlock(&listing);
	return r;
}

/* ── attributes ───────────────────────────────────────────── */
static int node_getattr(node_t *n)
{
	const fuse_getattr_in_t a = { 0 };
	fuse_attr_out_t o;
	long r = call(n->c, FUSE_GETATTR, n->id, &a, sizeof a, NULL, 0, NULL, 0, &o, sizeof o);
	if (r < 0) return (int)r;
	if (!attr_ok(n, &o.attr)) return -EIO;
	node_attr(n, &o.attr, o.attr_valid, o.attr_valid_nsec);
	return 0;
}

static int fuse_stat(vfs_inode_t *in, vfs_stat_t *out)
{
	node_t *n = in->priv;
	if (!allowed(n->c)) return -EACCES;
	if (!n->c->connected) return -ENOTCONN;
	if (!vfs_renaming() && (mono_ns() >= n->attr_expires || n->found <= n->c->distrust)) {
		int r = node_getattr(n);
		if (r) return r;
	}
	uint64_t f = spin_lock_irq(&n->c->lock);
	const fuse_attr_t a = n->attr;
	uint64_t size = in->size;
	spin_unlock_irq(&n->c->lock, f);
	out->ino = a.ino ? a.ino : n->id;
	out->mode = a.mode; out->nlink = a.nlink; out->uid = a.uid; out->gid = a.gid; out->rdev = a.rdev;
	out->size = size;
	out->atime = (int64_t)a.atime; out->atime_nsec = a.atimensec;
	out->mtime = (int64_t)a.mtime; out->mtime_nsec = a.mtimensec;
	out->ctime = (int64_t)a.ctime; out->ctime_nsec = a.ctimensec;
	out->blocks = a.blocks;
	out->blocks_known = 1;
	out->blksize = a.blksize;
	if (!a.nlink && !S_ISDIR(a.mode)) out->unlinked = 1;
	return 0;
}

static int send_setattr(node_t *n, const fuse_setattr_in_t *a)
{
	fuse_attr_out_t o;
	long r = call(n->c, FUSE_SETATTR, n->id, a, sizeof *a, NULL, 0, NULL, 0, &o, sizeof o);
	if (r < 0) return r == -ENOSYS ? -EPERM : (int)r;
	if (!attr_ok(n, &o.attr)) return -EIO;
	node_attr(n, &o.attr, o.attr_valid, o.attr_valid_nsec);
	return 0;
}

#define XATTR_BIT(op) (uint8_t)(1u << ((op) - FUSE_SETXATTR))
static int xattr_errno(conn_t *c, uint32_t op, long r)
{
	if (r != -ENOSYS) return (int)r;
	__atomic_fetch_or(&c->no_xattr, XATTR_BIT(op), __ATOMIC_RELAXED);
	return -EOPNOTSUPP;
}

static int fuse_setattr(vfs_inode_t *in, const vfs_iattr_t *a)
{
	node_t *n = in->priv;
	conn_t *c = n->c;
	if (!allowed(c)) return -EACCES;
	if (a->valid & (ATTR_XATTR_SET | ATTR_XATTR_REMOVE)) {
		uint32_t op = a->valid & ATTR_XATTR_SET ? FUSE_SETXATTR : FUSE_REMOVEXATTR;
		if (c->no_xattr & XATTR_BIT(op)) return -EOPNOTSUPP;
		const fuse_setxattr_in_t s = { .size = (uint32_t)a->xlen, .flags = (uint32_t)a->xflags };
		n->attr_expires = 0;
		return xattr_errno(c, op, a->valid & ATTR_XATTR_SET
			? call(c, FUSE_SETXATTR, n->id, &s, sizeof s, NAME(a->xname), a->xval, (uint32_t)a->xlen, NULL, 0)
			: call(c, FUSE_REMOVEXATTR, n->id, NULL, 0, NAME(a->xname), NULL, 0, NULL, 0));
	}
	fuse_setattr_in_t s = { 0 };
	if (a->valid & ATTR_MODE)  { s.valid |= FATTR_MODE; s.mode = (n->attr.mode & KIND) | (a->mode & 07777); }
	if (a->valid & ATTR_UID)   { s.valid |= FATTR_UID; s.uid = a->uid; }
	if (a->valid & ATTR_GID)   { s.valid |= FATTR_GID; s.gid = a->gid; }
	if (a->valid & ATTR_ATIME) { s.valid |= FATTR_ATIME; s.atime = (uint64_t)a->atime; s.atimensec = a->atime_nsec; }
	if (a->valid & ATTR_MTIME) { s.valid |= FATTR_MTIME; s.mtime = (uint64_t)a->mtime; s.mtimensec = a->mtime_nsec; }
	return s.valid ? send_setattr(n, &s) : 0;   /* the change time is the program's */
}

/* an open file of n's for a message that needs one. c->lock held */
static const handle_t *any_handle(const node_t *n, int wr)
{
	const handle_t *h = n->handles;
	while (h && wr && !h->wr) h = h->next;
	return h;
}

static int fuse_truncate(vfs_inode_t *in, off_t len)
{
	node_t *n = in->priv;
	fuse_setattr_in_t s = { .valid = FATTR_SIZE, .size = (uint64_t)len };
	uint64_t f = spin_lock_irq(&n->c->lock);
	const handle_t *h = any_handle(n, 1);
	if (h) { s.valid |= FATTR_FH; s.fh = h->fh; }
	spin_unlock_irq(&n->c->lock, f);
	return send_setattr(n, &s);
}

static ssize_t xattr_get(vfs_inode_t *in, uint32_t op, const char *name, void *val, size_t size)
{
	node_t *n = in->priv;
	conn_t *c = n->c;
	fuse_getxattr_out_t o;
	if (!allowed(c)) return -EACCES;
	if (c->no_xattr & XATTR_BIT(op)) return -EOPNOTSUPP;
	const fuse_getxattr_in_t a = { .size = (uint32_t)(size > 65536 ? 65536 : size) };
	req_t *r = req_new(c, op, n->id, (uint32_t)(sizeof a + (name ? strlen(name) + 1 : 0)), a.size ? a.size : sizeof o);
	if (!r) return -ENOMEM;
	memcpy(req_arg(r), &a, sizeof a);
	if (name) memcpy((uint8_t *)req_arg(r) + sizeof a, name, strlen(name) + 1);
	long k = req_call(r, a.size ? 0 : sizeof o);
	if (k > 0 && op == FUSE_LISTXATTR && a.size && r->out[k - 1]) k = -EIO;   /* names, each with its end */
	if (k >= 0 && a.size) memcpy(val, r->out, (size_t)k);
	else if (k >= 0) { memcpy(&o, r->out, sizeof o); k = o.size <= 65536 ? (long)o.size : -EIO; }
	req_put(r);
	return k < 0 ? xattr_errno(c, op, k) : k;
}
static ssize_t fuse_getxattr(vfs_inode_t *in, const char *name, void *val, size_t size) { return xattr_get(in, FUSE_GETXATTR, name, val, size); }
static ssize_t fuse_listxattr(vfs_inode_t *in, char *list, size_t size) { return xattr_get(in, FUSE_LISTXATTR, NULL, list, size); }

static int fuse_statfs(vfs_inode_t *in, vfs_statfs_t *out)
{
	node_t *n = in->priv;
	fuse_statfs_out_t o;
	memset(out, 0, sizeof *out);
	if (!allowed(n->c)) return 0;   /* as Linux: nothing is said */
	long r = call(n->c, FUSE_STATFS, n->id, NULL, 0, NULL, 0, NULL, 0, &o, sizeof o);
	if (r < 0) return (int)r;
	out->bsize = o.frsize ? o.frsize : o.bsize;   /* what the counts are in */
	out->blocks = o.blocks; out->bfree = o.bfree; out->bavail = o.bavail;
	out->files = o.files; out->ffree = o.ffree;
	out->namelen = o.namelen;
	return 0;
}

/* ── open files ───────────────────────────────────────────── */
static void user_put(conn_t *c);

/* h goes: the program is told, and nobody waits for it. May run under vfs_lock. */
static void handle_release(conn_t *c, handle_t *h)
{
	node_t *n = h->node;
	req_t *r = h->none ? NULL : req_new(c, FUSE_RELEASE, n->id, sizeof(fuse_release_in_t), 0);
	if (r) {
		*(fuse_release_in_t *)req_arg(r) = (fuse_release_in_t){ .fh = h->fh, .flags = h->flags };
		req_post(r);
	}
	uint64_t f = spin_lock_irq(&c->lock);
	for (handle_t **pp = &n->handles; *pp; pp = &(*pp)->next) if (*pp == h) { *pp = h->next; break; }
	busy_add(n, ~0u);
	node_t *dead = node_let_go(n);
	conn_get(c);
	spin_unlock_irq(&c->lock, f);
	kfree(h);
	nodes_free(c, dead);
	conn_put(c);
}

static void handle_join(handle_t *h, node_t *n, uint64_t fh, uint32_t flags)
{
	h->node = n;
	h->fh = fh;
	h->flags = flags;
	h->wr = (flags & 3) != O_RDONLY;
	uint64_t f = spin_lock_irq(&n->c->lock);
	h->next = n->handles;
	n->handles = h;
	busy_add(n, 1);
	spin_unlock_irq(&n->c->lock, f);
}

static int fuse_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	vnode_t *v = (vnode_t *)in;
	node_t *n = in->priv;
	conn_t *c = n->c;
	if (!allowed(c)) return -EACCES;
	int cut = (flags & O_TRUNC) && c->atomic_trunc;      /* the program empties it as it opens it */
	handle_t *h = v->maker == task_current() ? __atomic_exchange_n(&v->made, NULL, __ATOMIC_ACQ_REL) : NULL;
	if (h) cut = 0;                 /* made by CREATE, which did not say so */
	if (!h) {
		const fuse_open_in_t a = { .flags = (uint32_t)flags & ~(uint32_t)(O_CREAT | O_EXCL | O_NOCTTY | (cut ? 0 : O_TRUNC)) };
		fuse_open_out_t o = { 0 };
		h = kmalloc(sizeof *h);
		if (!h) return -ENOMEM;
		memset(h, 0, sizeof *h);
		long r = call(c, FUSE_OPEN, n->id, &a, sizeof a, NULL, 0, NULL, 0, &o, sizeof o);
		if (r < 0 && r != -ENOSYS) { kfree(h); return (int)r; }
		h->none = r < 0;
		handle_join(h, n, o.fh, a.flags & ~(uint32_t)O_TRUNC);
		if (cut && !h->none) {
			int e = node_getattr(n);
			if (e) { handle_release(c, h); return e; }
		}
	}
	if ((flags & O_TRUNC) && n->attr.size && (!cut || h->none)) {
		const fuse_setattr_in_t t = { .valid = FATTR_SIZE | (h->none ? 0 : FATTR_FH), .fh = h->fh };
		int r = send_setattr(n, &t);
		if (r) { handle_release(c, h); return r; }
	}
	/* an append goes to the end as it is now, not as the name's lookup saw it */
	if ((flags & O_APPEND) && mono_ns() >= n->attr_expires) (void)node_getattr(n);
	atomic_fetch_add32(&c->users, 1);
	f->priv = h;
	return 0;
}

static int fuse_close(vfs_file_t *f)
{
	handle_t *h = f->priv;
	conn_t *c = h->node->c;
	int e = 0;
	conn_get(c);
	if (h->wr && !h->none && !c->no_flush) {   /* some programs write only now, and say here that they could not */
		const fuse_flush_in_t a = { .fh = h->fh };
		long r = call(c, FUSE_FLUSH, h->node->id, &a, sizeof a, NULL, 0, NULL, 0, NULL, 0);
		if (r == -ENOSYS) c->no_flush = 1;
		else if (r < 0) e = (int)r;
	}
	handle_release(c, h);
	user_put(c);
	conn_put(c);
	return e;
}

static ssize_t fuse_read(vfs_file_t *f, void *buf, size_t len)
{
	const handle_t *h = f->priv;
	node_t *n = h->node;
	conn_t *c = n->c;
	size_t done = 0;
	long k = 0;
	while (done < len) {
		uint32_t want = len - done > c->max_read ? c->max_read : (uint32_t)(len - done);
		req_t *r = req_new(c, FUSE_READ, n->id, sizeof(fuse_read_in_t), want);
		if (!r) { k = -ENOMEM; break; }
		*(fuse_read_in_t *)req_arg(r) = (fuse_read_in_t){ .fh = h->fh, .offset = (uint64_t)f->pos, .size = want, .flags = h->flags };
		k = req_call(r, 0);
		if (k > 0 && fop_copy_to((uint8_t *)buf + done, r->out, (size_t)k)) k = -EFAULT;
		req_put(r);
		if (k <= 0) break;
		f->pos += (off_t)k;
		done += (size_t)k;
		if ((uint32_t)k < want) break;
	}
	return done ? (ssize_t)done : (ssize_t)k;
}

static ssize_t fuse_write(vfs_file_t *f, const void *buf, size_t len)
{
	const handle_t *h = f->priv;
	node_t *n = h->node;
	conn_t *c = n->c;
	size_t done = 0;
	long k = 0;
	while (done < len) {
		uint32_t want = len - done > c->max_write ? c->max_write : (uint32_t)(len - done);
		req_t *r = req_new(c, FUSE_WRITE, n->id, (uint32_t)sizeof(fuse_write_in_t) + want, sizeof(fuse_write_out_t));
		if (!r) { k = -ENOMEM; break; }
		*(fuse_write_in_t *)req_arg(r) = (fuse_write_in_t){ .fh = h->fh, .offset = (uint64_t)f->pos, .size = want, .flags = h->flags };
		if (fop_copy_from((uint8_t *)req_arg(r) + sizeof(fuse_write_in_t), (const uint8_t *)buf + done, want)) k = -EFAULT;
		else k = req_call(r, sizeof(fuse_write_out_t));
		if (k >= 0) k = ((const fuse_write_out_t *)r->out)->size;
		req_put(r);
		if (k > (long)want) k = -EIO;
		if (k <= 0) { if (!k) k = -EIO; break; }
		f->pos += (off_t)k;
		done += (size_t)k;
		uint64_t l = spin_lock_irq(&c->lock);
		n->attr_expires = 0;
		if ((uint64_t)f->pos > n->attr.size) {
			n->attr.size = (uint64_t)f->pos;
			for (vnode_t *v = n->vnodes; v; v = v->next) v->vi.size = n->attr.size;
		}
		spin_unlock_irq(&c->lock, l);
		if ((uint32_t)k < want) break;
	}
	return done ? (ssize_t)done : (ssize_t)k;
}

/* O_CREAT: made and opened in one message, so that a file made read-only can still be
 * written through this descriptor. The open that follows takes the handle. */
static int fuse_create_open(vfs_inode_t *dv, const char *name, mode_t mode, vfs_inode_t **out)
{
	node_t *dir = dv->priv;
	conn_t *c = dir->c;
	struct { fuse_entry_out_t e; fuse_open_out_t o; } m;
	*out = NULL;
	if (c->no_create) return fuse_create(dv, name, mode);
	handle_t *h = kmalloc(sizeof *h);
	if (!h) return -ENOMEM;
	memset(h, 0, sizeof *h);
	const fuse_create_in_t a = { .flags = O_RDWR | O_CREAT | O_EXCL, .mode = (mode & 07777) | S_IFREG };
	long r = call(c, FUSE_CREATE, dir->id, &a, sizeof a, NAME(name), NULL, 0, &m, sizeof m);
	if (r == -ENOSYS) {
		kfree(h);
		c->no_create = 1;
		return fuse_create(dv, name, mode);
	}
	if (r >= 0) r = !m.e.nodeid || !S_ISREG(m.e.attr.mode) ? -EIO : entry_inode(dir, &m.e, out);
	if (r < 0) { kfree(h); return (int)r; }
	dir->attr_expires = 0;
	handle_join(h, (*out)->priv, m.o.fh, O_RDWR);
	((vnode_t *)*out)->maker = task_current();
	((vnode_t *)*out)->made = h;
	(*out)->open_refs = 1;          /* the hold the VFS lets go of once the file is open */
	return 0;
}

static int fuse_fsync(vfs_inode_t *in, int how)
{
	node_t *n = in->priv;
	fuse_fsync_in_t a = { .fsync_flags = how == VFS_SYNC_DATA };
	if (how >= VFS_SYNC_OUT) return 0;
	uint64_t f = spin_lock_irq(&n->c->lock);
	const handle_t *h = any_handle(n, 1);
	if (!h) h = any_handle(n, 0);
	if (h) a.fh = h->fh;
	spin_unlock_irq(&n->c->lock, f);
	if (!h) return 0;               /* a directory: what was done in it, the program has been told */
	long r = call(n->c, FUSE_FSYNC, n->id, &a, sizeof a, NULL, 0, NULL, 0, NULL, 0);
	return r == -ENOSYS || r >= 0 ? 0 : (int)r;
}

/* Who may: the program decides, on what it is asked, unless the mount leaves it to the
 * modes. Nobody is let in who is not to come near it (allowed). */
static int fuse_permission(vfs_inode_t *in, int mask)
{
	const conn_t *c = ((node_t *)in->priv)->c;
	if (!allowed(c)) return -EACCES;
	if (c->default_perm) return 1;
	return (mask & FS_MAY_EXEC) && S_ISREG(in->mode) && !(in->mode & 0111) ? -EACCES : 0;
}

static rename_turn_t *fuse_rename_turn(vfs_inode_t *dir) { return &((node_t *)dir->priv)->c->rename; }

static vfs_iops_t fuse_iops = {
	.rename_turn = fuse_rename_turn,
	.permission = fuse_permission,
	.lookup = fuse_lookup, .create = fuse_create, .create_open = fuse_create_open, .mkdir = fuse_mkdir, .mknod = fuse_mknod,
	.unlink = fuse_unlink, .remove = fuse_remove, .readdir = fuse_readdir, .stat = fuse_stat, .rename = fuse_rename,
	.rename2 = fuse_rename2, .readlink = fuse_readlink, .symlink = fuse_symlink, .truncate = fuse_truncate, .link = fuse_link,
	.statfs = fuse_statfs, .fsync = fuse_fsync, .revalidate = fuse_revalidate, .setattr = fuse_setattr,
	.getxattr = fuse_getxattr, .listxattr = fuse_listxattr, .release = fuse_release,
};
static vfs_fops_t fuse_fops = { .no_shared_write = 1, .open = fuse_open, .close = fuse_close, .read = fuse_read, .write = fuse_write };

/* ── mount ────────────────────────────────────────────────── */
static void root_attr(conn_t *c, req_t *r)
{
	fuse_attr_out_t o;
	if (r->error || r->len < sizeof o) return;
	memcpy(&o, r->out, sizeof o);
	if (attr_ok(c->root, &o.attr)) node_attr(c->root, &o.attr, o.attr_valid, o.attr_valid_nsec);
}

static void init_answer(conn_t *c, req_t *r)
{
	const fuse_init_out_t *o = (const void *)r->out;
	if (r->error || r->len < FUSE_INIT_OUT_MIN || o->major != 7 || o->minor < 9) {
		if (r->error || r->len < FUSE_INIT_OUT_MIN)      /* it went away, or did not want to: Linux says nothing */
			kprintf(KERN_INFO "fuse: no answer to the first request (error %d, %u bytes)\n", r->error, (unsigned)r->len);
		else
			kprintf(KERN_WARN "fuse: the program speaks protocol %u.%u, 7.9 is the oldest known here\n", o->major, o->minor);
		conn_abort(c);
		return;
	}
	c->atomic_trunc = (o->flags & FUSE_ATOMIC_O_TRUNC) != 0;
	c->max_write = o->max_write < 4096 ? 4096 : o->max_write > DATA_MAX ? DATA_MAX : o->max_write;
	/* the root's rights, before anyone is let in: the mount said only what kind it is */
	req_t *q = req_new(c, FUSE_GETATTR, ROOT_ID, sizeof(fuse_getattr_in_t), sizeof(fuse_attr_out_t));
	if (q) { memset(req_arg(q), 0, sizeof(fuse_getattr_in_t)); q->done = root_attr; req_post(q); }
	uint64_t f = spin_lock_irq(&c->lock);
	c->inited = 1;
	spin_unlock_irq(&c->lock, f);
	wake_up(&c->ready);
}

/* The last mount and open file is gone. A program that works on a disk is waited for:
 * what it kept is on the disk when umount returns. */
static void user_put(conn_t *c)
{
	if (atomic_sub_fetch32(&c->users, 1)) return;
	if (c->blk && c->inited) (void)call(c, FUSE_DESTROY, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
	conn_abort(c);
}

static void fuse_get_sb(void *priv)
{
	conn_t *c = priv;
	conn_get(c);
	atomic_fetch_add32(&c->mounts, 1);
	atomic_fetch_add32(&c->users, 1);
}

static void fuse_kill_sb(void *priv)
{
	conn_t *c = priv;
	int last = atomic_sub_fetch32(&c->mounts, 1) == 0;
	user_put(c);
	if (last) vfs_dentry_free_tree(c->root_dentry, 1);
	conn_put(c);
}

static size_t fuse_show(void *priv, char *buf, size_t sz)
{
	const conn_t *c = priv;
	kout_t o;
	kout_init(&o, buf, sz);
	kout_s(&o, ",user_id=");
	kout_u(&o, c->user_id);
	kout_s(&o, ",group_id=");
	kout_u(&o, c->group_id);
	if (c->default_perm) kout_s(&o, ",default_permissions");
	if (c->allow_other) kout_s(&o, ",allow_other");
	if (c->max_read < DATA_MAX) { kout_s(&o, ",max_read="); kout_u(&o, c->max_read); }
	if (c->blk) kout_s(&o, ",blksize=4096");
	return o.len;
}
static const vfs_sb_ops_t fuse_sb_ops = { .show = fuse_show };

static int fuse_fill(vfs_mount_t *mnt, const char *opts, int blk)
{
	uint32_t fd = 0, rootmode = 0, uid = 0, gid = 0, max_read = DATA_MAX, v;
	int have = 0, allow_other = 0, default_perm = 0, r = 0;
	fsopt_t a;
	/* a namespace's root is nobody here: a file system of their making would hand out devices and setuid programs */
	if (current_user_ns() != &init_user_ns) return -EPERM;
	while (!r && opts && fsopt_next(&opts, &a)) {
		if (fsopt_is(&a, "fd")) { r = fsopt_num(&a, 10, 0x7FFFFFFF, &fd); have |= 1; }
		else if (fsopt_is(&a, "rootmode")) { r = fsopt_num(&a, 8, 0177777, &rootmode); have |= 2; }
		else if (fsopt_is(&a, "user_id")) { r = fsopt_num(&a, 10, 0xFFFFFFFEu, &uid); have |= 4; }
		else if (fsopt_is(&a, "group_id")) { r = fsopt_num(&a, 10, 0xFFFFFFFEu, &gid); have |= 8; }
		else if (fsopt_is(&a, "max_read")) r = fsopt_num(&a, 10, 0xFFFFFFFFu, &max_read);
		else if (fsopt_is(&a, "blksize")) r = blk ? fsopt_num(&a, 10, 1u << 20, &v) : -EINVAL;
		else if (fsopt_flag(&a, "allow_other")) allow_other = 1;
		else if (fsopt_flag(&a, "default_permissions")) default_perm = 1;
		else if (!fsopt_is(&a, "subtype")) r = -EINVAL;
	}
	if (!r && have != 15) r = -EINVAL;
	if (!r && !S_ISDIR(rootmode)) r = -ENOTDIR;
	if (r) return r;
	FDGET(dev, (int)fd);
	if (!dev.file || !dev.file->inode || dev.file->inode->fops != &dev_fops) return -EINVAL;

	conn_t *c = kmalloc(sizeof *c);
	node_t *n = kmalloc(sizeof *n);
	vnode_t *root = vnode_new();
	if (!c || !n || !root) { kfree(c); kfree(n); kfree(root); return -ENOMEM; }
	memset(c, 0, sizeof *c);
	memset(n, 0, sizeof *n);
	c->lock = (spinlock_t)SPINLOCK_INIT;
	wait_queue_init(&c->rename.wait);
	c->rename.lock = (spinlock_t)SPINLOCK_INIT;
	atomic_fetch_add32(&vfs_rename_turns, 1);
	c->refs = 1;                    /* the mount's */
	c->mounts = c->users = 1;
	c->connected = 1;
	c->blk = (uint8_t)blk;
	c->allow_other = (uint8_t)allow_other;
	c->default_perm = (uint8_t)default_perm;
	c->user_id = uid;
	c->group_id = gid;
	c->max_read = max_read < 4096 ? 4096 : max_read > DATA_MAX ? DATA_MAX : max_read;
	c->max_write = 4096;
	c->pend_end = &c->pend;
	poll_src_init(&c->src);
	wait_queue_init(&c->ready);
	n->c = c;
	n->id = ROOT_ID;
	n->nlookup = 1;
	n->attr = (fuse_attr_t){ .ino = ROOT_ID, .mode = S_IFDIR | (rootmode & 07777 ? rootmode & 07777 : 0755), .nlink = 2, .uid = uid, .gid = gid };
	*node_slot(c, ROOT_ID) = n;
	c->root = n;
	vnode_join(root, n);
	c->root_dentry = vfs_dentry_create(NULL, "/", &root->vi);
	req_t *q = req_new(c, FUSE_INIT, 0, sizeof(fuse_init_in_t), sizeof(fuse_init_out_t));
	if (!c->root_dentry || !q) r = -ENOMEM;
	if (!r) r = dev_attach(dev.file, c);   /* EINVAL: it serves a mount already */
	if (r) {
		if (q) req_put(q);
		if (c->root_dentry) vfs_dentry_free_tree(c->root_dentry, 1);
		else { fuse_release(&root->vi); kfree(root); }
		conn_abort(c);
		conn_put(c);
		return r;
	}
	*(fuse_init_in_t *)req_arg(q) = (fuse_init_in_t){ .major = 7, .minor = 14, .max_readahead = DATA_MAX,
		.flags = FUSE_ASYNC_READ | FUSE_BIG_WRITES | FUSE_ATOMIC_O_TRUNC | FUSE_SPLICE_WRITE | FUSE_SPLICE_MOVE | FUSE_SPLICE_READ };
	q->done = init_answer;
	req_post(q);
	mnt->priv = c;
	mnt->root = c->root_dentry;
	mnt->get_sb = fuse_get_sb;
	mnt->kill_sb = fuse_kill_sb;
	mnt->sb_ops = &fuse_sb_ops;
	return 0;
}

static int fuse_mount(vfs_mount_t *mnt, void *data) { return fuse_fill(mnt, data, 0); }
static int fuseblk_mount(vfs_mount_t *mnt, void *data) { (void)data; return fuse_fill(mnt, mnt->fs_opts, 1); }

void fuse_register(void)
{
	static vfs_fstype_t types[] = {
		{ .name = "fuse", .fill = fuse_mount },
		{ .name = "fuseblk", .props = FS_ON_DISK, .fill = fuseblk_mount },
	};
	for (size_t i = 0; i < sizeof types / sizeof types[0]; i++) vfs_register_fstype(&types[i]);
	devfs_register_device("fuse", S_IFCHR | 0666, (dev_t)((10 << 8) | 229), &dev_fops);
}
