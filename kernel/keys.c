/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The kernel key retention service, with Linux's system calls and numbers:
 * add_key, request_key and keyctl, the key types "user", "logon" and
 * "keyring", the special keyrings, the permission mask, per-user quotas,
 * /proc/keys and /proc/key-users.
 *
 * A key has a random serial, a type, a description, an owner and group, a
 * 32-bit permission mask (possessor, user, group, other; 6 rights each) and a
 * payload: bytes for "user" and "logon", links to other keys for a keyring.
 * A task holds up to three keyrings of its own: thread, process and session.
 * Each user id has a user keyring and a user-session keyring (which links the
 * user keyring); a task with no session keyring searches the user-session one.
 *
 * A key is "possessed" when it can be found by searching from the task's own
 * keyrings; the possessor bits of its mask then add to the others. Keys are
 * counted against the owner's quota (/proc/sys/kernel/keys/maxkeys and
 * maxbytes, the root_ ones for uid 0): one key each, and the bytes of its
 * description, its payload, and 4 per link a keyring holds.
 *
 * Lifetime: a key lives while it is held by a keyring link, a task, or a user's
 * keyring slot; the last put frees it and gives its quota back. Keyrings never
 * form a cycle (linking one under itself is EDEADLK), so freeing walks down
 * without loops. A revoked or expired key stays linked for gc_delay seconds,
 * then the next key system call unlinks it (Linux runs a collector thread for
 * the same thing).
 *
 * Not here yet: request_key's upcall (/sbin/request-key) to build a missing
 * key, so request_key only finds keys and answers ENOKEY otherwise; the
 * instantiation keys that upcall would use; persistent keyrings; keyring
 * restrictions; the asymmetric, DH and big_key types; per user namespace
 * key sets (one set for the whole system). */
#include <kernel/keys.h>
#include <kernel/proc.h>
#include <kernel/fscred.h>
#include <kernel/capabilities.h>
#include <kernel/csprng.h>
#include <kernel/sleep.h>
#include <kernel/hal.h>
#include <kernel/kout.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include <kernel/sync.h>
#include <kernel/errno.h>

/* keyctl operations */
#define KEYCTL_GET_KEYRING_ID       0
#define KEYCTL_JOIN_SESSION_KEYRING 1
#define KEYCTL_UPDATE               2
#define KEYCTL_REVOKE               3
#define KEYCTL_CHOWN                4
#define KEYCTL_SETPERM              5
#define KEYCTL_DESCRIBE             6
#define KEYCTL_CLEAR                7
#define KEYCTL_LINK                 8
#define KEYCTL_UNLINK               9
#define KEYCTL_SEARCH               10
#define KEYCTL_READ                 11
#define KEYCTL_INSTANTIATE          12
#define KEYCTL_NEGATE               13
#define KEYCTL_SET_REQKEY_KEYRING   14
#define KEYCTL_SET_TIMEOUT          15
#define KEYCTL_ASSUME_AUTHORITY     16
#define KEYCTL_GET_SECURITY         17
#define KEYCTL_REJECT               19
#define KEYCTL_INSTANTIATE_IOV      20
#define KEYCTL_INVALIDATE           21
#define KEYCTL_MOVE                 30
#define KEYCTL_CAPABILITIES         31

/* special key ids */
#define KEY_SPEC_THREAD_KEYRING       -1
#define KEY_SPEC_PROCESS_KEYRING      -2
#define KEY_SPEC_SESSION_KEYRING      -3
#define KEY_SPEC_USER_KEYRING         -4
#define KEY_SPEC_USER_SESSION_KEYRING -5
#define KEY_SPEC_GROUP_KEYRING        -6
#define KEY_SPEC_REQKEY_AUTH_KEY      -7
#define KEY_SPEC_REQUESTOR_KEYRING    -8

/* KEYCTL_SET_REQKEY_KEYRING settings */
#define KEY_REQKEY_DEFL_NO_CHANGE       -1
#define KEY_REQKEY_DEFL_THREAD_KEYRING   1
#define KEY_REQKEY_DEFL_PROCESS_KEYRING  2
#define KEY_REQKEY_DEFL_GROUP_KEYRING    6
#define KEY_REQKEY_DEFL_REQUESTOR_KEYRING 7

/* rights: each class has the same six bits, in its own byte */
#define KP_VIEW    0x01
#define KP_READ    0x02
#define KP_WRITE   0x04
#define KP_SEARCH  0x08
#define KP_LINK    0x10
#define KP_SETATTR 0x20
#define KP_ALL     0x3f
#define KEY_POS(x) ((uint32_t)(x) << 24)
#define KEY_USR(x) ((uint32_t)(x) << 16)
#define KEY_GRP(x) ((uint32_t)(x) << 8)
#define KEY_PERM_VALID (KEY_POS(KP_ALL) | KEY_USR(KP_ALL) | KEY_GRP(KP_ALL) | KP_ALL)

#define KEY_DESC_MAX     4096        /* with its NUL */
#define KEY_PAYLOAD_MAX  (1024 * 1024 - 1)
#define USER_PAYLOAD_MAX 32767
#define KEY_LINK_BYTES   4           /* quota a keyring pays per link */
#define KEYRING_MAX_DEPTH 6          /* nesting a search follows */
#define KEY_NO_GID       ((gid_t)-1)

#define KF_REVOKED 0x01
#define KF_INVALID 0x02   /* invalidated: unlinked everywhere, found by no one */
#define KF_UIDKR   0x04   /* a user or user-session keyring: never joined by name */

int keys_sysctl[KEYS_SYSCTL_N] = { 200, 20000, 1000000, 25000000, 300, 3 * 24 * 3600 };
#define MAXKEYS       keys_sysctl[0]
#define MAXBYTES      keys_sysctl[1]
#define ROOT_MAXKEYS  keys_sysctl[2]
#define ROOT_MAXBYTES keys_sysctl[3]
#define GC_DELAY      keys_sysctl[4]

struct key_type {
	const char *name;
	uint8_t keyring;    /* payload is links */
	uint8_t readable;   /* KEYCTL_READ gives the payload ("logon" never does) */
	uint8_t logon;      /* description must be "service:name" */
};
static const struct key_type kt_user    = { "user",    0, 1, 0 };
static const struct key_type kt_logon   = { "logon",   0, 0, 1 };
static const struct key_type kt_keyring = { "keyring", 1, 1, 0 };
static const struct key_type *const key_types[] = { &kt_user, &kt_logon, &kt_keyring };

struct key_user {
	struct key_user *next;
	uid_t     uid;
	int       nkeys;        /* its keys, all counted in the quota */
	uint32_t  qnbytes;
	struct key *uid_kr;     /* "_uid.N", held */
	struct key *uid_ses_kr; /* "_uid_ses.N", held, links uid_kr */
};

struct key {
	struct key  *hnext;     /* serial hash chain; the free list while dying */
	int32_t      serial;
	uint32_t     refs;
	const struct key_type *type;
	char        *desc;
	uid_t        uid;
	gid_t        gid;
	uint32_t     perm;
	uint32_t     flags;
	uint64_t     expiry;    /* boot-time second it expires at; 0: never */
	uint32_t     charged;   /* bytes counted on user */
	struct key_user *user;
	uint8_t     *data;      /* "user"/"logon" payload */
	uint32_t     datalen;
	struct key **link;      /* keyring payload */
	uint32_t     nlink, caplink;
};

#define KEY_HASH 256
static struct key *key_hash[KEY_HASH];
static struct key_user *key_users;
static mutex_t keys_lock = MUTEX_INIT;   /* every key, keyring and task keyring pointer */
static uint64_t keys_gc_at;              /* next second a dead key is due to go; 0: none */

static uint64_t now_s(void) { return clock_boottime_ns() / 1000000000ull; }
static int expired(const struct key *k) { return k->expiry && now_s() >= k->expiry; }

/* ── quota and owners ─────────────────────────────────────── */

static struct key_user *key_user_get(uid_t uid)
{
	for (struct key_user *u = key_users; u; u = u->next)
		if (u->uid == uid) return u;
	struct key_user *u = kmalloc(sizeof(*u));
	if (!u) return NULL;
	memset(u, 0, sizeof(*u));
	u->uid = uid;
	u->next = key_users;
	key_users = u;
	return u;
}

static void key_user_drop_if_empty(struct key_user *u)
{
	if (!u || u->nkeys) return;
	for (struct key_user **pp = &key_users; *pp; pp = &(*pp)->next)
		if (*pp == u) { *pp = u->next; kfree(u); return; }
}

/* may u take nkeys more keys and bytes more bytes (Linux key_alloc's check) */
static int quota_ok(const struct key_user *u, int nkeys, uint32_t bytes)
{
	uint32_t maxk = (uint32_t)(u->uid == 0 ? ROOT_MAXKEYS : MAXKEYS);
	uint32_t maxb = (uint32_t)(u->uid == 0 ? ROOT_MAXBYTES : MAXBYTES);
	if ((uint32_t)u->nkeys + (uint32_t)nkeys > maxk) return 0;
	if (u->qnbytes + bytes > maxb || u->qnbytes + bytes < u->qnbytes) return 0;
	return 1;
}

/* change what k costs its owner by delta bytes; growth past the quota is EDQUOT */
static int key_charge(struct key *k, int32_t delta)
{
	if (delta > 0 && !quota_ok(k->user, 0, (uint32_t)delta)) return -EDQUOT;
	k->user->qnbytes += (uint32_t)delta;
	k->charged += (uint32_t)delta;
	return 0;
}

/* ── the serial table ─────────────────────────────────────── */

static struct key **hash_slot(int32_t serial) { return &key_hash[(uint32_t)serial % KEY_HASH]; }

static struct key *key_by_serial(int32_t serial)
{
	for (struct key *k = *hash_slot(serial); k; k = k->hnext)
		if (k->serial == serial) return k;
	return NULL;
}

static void hash_remove(struct key *k)
{
	for (struct key **pp = hash_slot(k->serial); *pp; pp = &(*pp)->hnext)
		if (*pp == k) { *pp = k->hnext; return; }
}

/* A new key held once by the caller. overrun: the per-task keyrings, which
 * Linux lets past the key count so a full quota cannot stop a program from
 * having a session. desc is taken (freed on failure). */
static struct key *key_new(const struct key_type *t, char *desc, uid_t uid, gid_t gid,
                           uint32_t perm, int overrun, long *err)
{
	struct key_user *u = key_user_get(uid);
	struct key *k = u ? kmalloc(sizeof(*k)) : NULL;
	if (!k) { key_user_drop_if_empty(u); kfree(desc); *err = -ENOMEM; return NULL; }
	uint32_t bytes = (uint32_t)strlen(desc) + 1;
	if (!overrun && !quota_ok(u, 1, bytes)) {
		kfree(k); key_user_drop_if_empty(u); kfree(desc);
		*err = -EDQUOT;
		return NULL;
	}
	memset(k, 0, sizeof(*k));
	do {
		uint32_t r;
		csprng_bytes(&r, sizeof r);
		k->serial = (int32_t)(r & 0x7fffffff);
	} while (k->serial < 3 || key_by_serial(k->serial));
	k->refs = 1;
	k->type = t;
	k->desc = desc;
	k->uid = uid;
	k->gid = gid;
	k->perm = perm;
	k->user = u;
	k->charged = bytes;
	u->nkeys++;
	u->qnbytes += bytes;
	k->hnext = *hash_slot(k->serial);
	*hash_slot(k->serial) = k;
	return k;
}

static void key_data_free(struct key *k)
{
	if (k->data) { memset(k->data, 0, k->datalen); kfree(k->data); }
	k->data = NULL;
}

/* Drop one hold; the last frees the key and, through its links, the keys only
 * it held (a list, not recursion: keyrings nest). */
static void key_put(struct key *k)
{
	if (!k || --k->refs) return;
	hash_remove(k);
	k->hnext = NULL;
	struct key *todo = k;
	while (todo) {
		struct key *d = todo;
		todo = d->hnext;
		for (uint32_t i = 0; i < d->nlink; i++) {
			struct key *c = d->link[i];
			if (--c->refs == 0) { hash_remove(c); c->hnext = todo; todo = c; }
		}
		kfree(d->link);
		key_data_free(d);
		d->user->nkeys--;
		d->user->qnbytes -= d->charged;
		key_user_drop_if_empty(d->user);
		kfree(d->desc);
		kfree(d);
	}
}

static void key_hold(struct key *k) { k->refs++; }

/* replace a task's keyring slot, dropping what it held */
static void slot_set(struct key **slot, struct key *k)
{
	struct key *old = *slot;
	*slot = k;
	key_put(old);
}

/* ── permissions ──────────────────────────────────────────── */

static int in_groups(process_t *p, gid_t g)
{
	for (int i = 0; i < p->ngroups && i < 32; i++)
		if (p->groups[i] == g) return 1;
	return 0;
}

/* Linux key_task_permission: the owner's bits for the owner, else the group's
 * for a member, else the others'; the possessor's bits add to them. There is
 * no capability override. 0 or -EACCES. */
static int key_perm(process_t *p, const struct key *k, int poss, uint32_t need)
{
	uid_t fsuid = task_fsuid(p);
	gid_t fsgid = task_fsgid(p);
	uint32_t kp;
	if (k->uid == fsuid)
		kp = k->perm >> 16;
	else if (k->gid != KEY_NO_GID && (k->perm & KEY_GRP(KP_ALL)) &&
	         (k->gid == fsgid || in_groups(p, k->gid)))
		kp = k->perm >> 8;
	else
		kp = k->perm;
	if (poss) kp |= k->perm >> 24;
	return ((kp & need & KP_ALL) == need) ? 0 : -EACCES;
}

/* revoked, expired, or fine */
static long key_validate(const struct key *k)
{
	if (k->flags & (KF_REVOKED | KF_INVALID)) return -EKEYREVOKED;
	if (expired(k)) return -EKEYEXPIRED;
	return 0;
}

/* ── keyrings ─────────────────────────────────────────────── */

static int ring_find(const struct key *r, const struct key_type *t, const char *desc)
{
	for (uint32_t i = 0; i < r->nlink; i++)
		if (r->link[i]->type == t && strcmp(r->link[i]->desc, desc) == 0) return (int)i;
	return -1;
}

static int ring_index(const struct key *r, const struct key *k)
{
	for (uint32_t i = 0; i < r->nlink; i++)
		if (r->link[i] == k) return (int)i;
	return -1;
}

/* take link i out of r (the caller puts the key) */
static struct key *ring_remove_at(struct key *r, uint32_t i)
{
	struct key *k = r->link[i];
	r->link[i] = r->link[--r->nlink];
	key_charge(r, -KEY_LINK_BYTES);
	return k;
}

static void ring_clear(struct key *r)
{
	while (r->nlink) key_put(ring_remove_at(r, r->nlink - 1));
}

/* 1 when target is from or under it, -1 when from nests too deep to tell */
static int ring_reaches(const struct key *from, const struct key *target, int depth)
{
	if (from == target) return 1;
	if (depth >= KEYRING_MAX_DEPTH) return -1;
	for (uint32_t i = 0; i < from->nlink; i++) {
		if (!from->link[i]->type->keyring) continue;
		int r = ring_reaches(from->link[i], target, depth + 1);
		if (r) return r;
	}
	return 0;
}

/* Link k into keyring r, replacing a key of the same type and description
 * (Linux __key_link). The caller has checked the rights. */
static long key_link(struct key *r, struct key *k)
{
	if (k->type->keyring) {
		int c = ring_reaches(k, r, 0);
		if (c > 0) return -EDEADLK;
		if (c < 0) return -ELOOP;
	}
	int i = ring_find(r, k->type, k->desc);
	if (i >= 0) {
		struct key *old = r->link[i];
		if (old != k) { key_hold(k); r->link[i] = k; key_put(old); }
		return 0;
	}
	if (r->nlink == r->caplink) {
		uint32_t cap = r->caplink ? r->caplink * 2 : 8;
		struct key **n = kmalloc(cap * sizeof(*n));
		if (!n) return -ENOMEM;
		if (r->nlink) memcpy(n, r->link, r->nlink * sizeof(*n));
		kfree(r->link);
		r->link = n;
		r->caplink = cap;
	}
	long e = key_charge(r, KEY_LINK_BYTES);
	if (e) return e;
	key_hold(k);
	r->link[r->nlink++] = k;
	return 0;
}

/* Unlink dead keys from every keyring once they have been revoked or expired
 * for gc_delay seconds (Linux's key garbage collector). */
static void keys_gc(void)
{
	uint64_t now = now_s();
	if (!keys_gc_at || now < keys_gc_at) return;
	keys_gc_at = 0;
again:
	for (int b = 0; b < KEY_HASH; b++)
		for (struct key *r = key_hash[b]; r; r = r->hnext) {
			for (uint32_t i = 0; i < r->nlink; i++) {
				struct key *c = r->link[i];
				if (!c->expiry) continue;
				uint64_t due = c->expiry + (uint64_t)GC_DELAY;
				if (now >= due) {
					key_put(ring_remove_at(r, i));   /* may free other keys: start over */
					goto again;
				}
				if (!keys_gc_at || due < keys_gc_at) keys_gc_at = due;
			}
		}
}

static void gc_schedule(const struct key *k)
{
	uint64_t due = k->expiry + (uint64_t)GC_DELAY;
	if (!keys_gc_at || due < keys_gc_at) keys_gc_at = due;
}

/* ── searching ────────────────────────────────────────────── */

struct kmatch {
	const struct key_type *type;
	const char *desc;
	const struct key *want;   /* or this very key (possession) */
	int any_state;            /* revoked and expired keys match too */
	long err;                 /* why a matching key was passed over */
};

static int kmatch_hit(const struct kmatch *m, const struct key *k)
{
	if (m->want) return k == m->want;
	return k->type == m->type && strcmp(k->desc, m->desc) == 0;
}

static int kmatch_usable(process_t *p, struct kmatch *m, const struct key *k, int poss)
{
	if (!m->any_state) {
		if (k->flags & (KF_REVOKED | KF_INVALID)) { m->err = -EKEYREVOKED; return 0; }
		if (expired(k)) { m->err = -EKEYEXPIRED; return 0; }
	}
	if (key_perm(p, k, poss, KP_SEARCH)) { m->err = -EACCES; return 0; }
	return 1;
}

/* Linux search_nested_keyrings: the keyring itself (at the top), its keys,
 * then the keyrings in it the caller may search, down to KEYRING_MAX_DEPTH. */
static struct key *ring_search(process_t *p, struct key *r, int poss, struct kmatch *m, int depth)
{
	if (depth == 0 && kmatch_hit(m, r) && kmatch_usable(p, m, r, poss)) return r;
	for (uint32_t i = 0; i < r->nlink; i++) {
		struct key *c = r->link[i];
		if (kmatch_hit(m, c) && kmatch_usable(p, m, c, poss)) return c;
	}
	if (depth >= KEYRING_MAX_DEPTH) return NULL;
	for (uint32_t i = 0; i < r->nlink; i++) {
		struct key *c = r->link[i];
		if (!c->type->keyring || key_validate(c) || key_perm(p, c, poss, KP_SEARCH)) continue;
		struct key *f = ring_search(p, c, poss, m, depth + 1);
		if (f) return f;
	}
	return NULL;
}

static struct key_user *user_of(uid_t uid)
{
	for (struct key_user *u = key_users; u; u = u->next)
		if (u->uid == uid) return u;
	return NULL;
}

static int live(const struct key *k) { return k && !(k->flags & KF_INVALID); }

/* Linux search_cred_keyrings: thread, process, then session keyring (the
 * user-session keyring for a task without one), all possessed. */
static struct key *proc_search(process_t *p, struct kmatch *m)
{
	struct key *top[3] = { p->keys_thread, p->keys_process, p->keys_session };
	if (!live(top[2])) {
		struct key_user *u = user_of(p->uid);
		top[2] = u ? u->uid_ses_kr : NULL;
	}
	for (int i = 0; i < 3; i++) {
		if (!live(top[i])) continue;
		if (key_perm(p, top[i], 1, KP_SEARCH)) { m->err = -EACCES; continue; }
		struct key *f = ring_search(p, top[i], 1, m, 0);
		if (f) return f;
	}
	return NULL;
}

static int possessed(process_t *p, const struct key *k)
{
	struct kmatch m = { .want = k, .any_state = 1 };
	return proc_search(p, &m) != NULL;
}

/* ── the special keyrings ─────────────────────────────────── */

static char *kstrdup(const char *s)
{
	size_t n = strlen(s) + 1;
	char *d = kmalloc(n);
	if (d) memcpy(d, s, n);
	return d;
}

static char *uid_name(const char *prefix, uid_t uid)
{
	char b[32];
	kout_t o;
	kout_init(&o, b, sizeof b);
	kout_s(&o, prefix);
	kout_u(&o, uid);
	return kstrdup(b);
}

#define UID_KR_PERM  (KEY_POS(KP_ALL & ~KP_SETATTR) | KEY_USR(KP_ALL))
#define TASK_KR_PERM (KEY_POS(KP_ALL) | KEY_USR(KP_VIEW))

/* the user keyring and user-session keyring of uid, made on first use */
static struct key_user *user_keyrings(uid_t uid, long *err)
{
	struct key_user *u = key_user_get(uid);
	if (!u) { *err = -ENOMEM; return NULL; }
	if (!u->uid_kr) {
		char *n = uid_name("_uid.", uid);
		if (!n) { key_user_drop_if_empty(u); *err = -ENOMEM; return NULL; }
		struct key *k = key_new(&kt_keyring, n, uid, KEY_NO_GID, UID_KR_PERM, 0, err);
		if (!k) return NULL;
		k->flags |= KF_UIDKR;
		u->uid_kr = k;
	}
	if (!u->uid_ses_kr) {
		char *n = uid_name("_uid_ses.", uid);
		struct key *k = n ? key_new(&kt_keyring, n, uid, KEY_NO_GID, UID_KR_PERM, 0, err) : NULL;
		if (!n) *err = -ENOMEM;
		if (!k) return NULL;
		k->flags |= KF_UIDKR;
		long e = key_link(k, u->uid_kr);
		if (e) { key_put(k); *err = e; return NULL; }
		u->uid_ses_kr = k;
	}
	return u;
}

static struct key *task_keyring(process_t *p, const char *name, uint32_t perm, long *err)
{
	char *n = kstrdup(name);
	if (!n) { *err = -ENOMEM; return NULL; }
	return key_new(&kt_keyring, n, p->uid, p->gid, perm, 1, err);
}

/* KEYCTL_JOIN_SESSION_KEYRING: a new anonymous "_ses" keyring, or the named
 * keyring the caller may search, or a new one by that name. Joining the one
 * already held returns 0, as Linux does. */
static long join_session(process_t *p, char *name)
{
	struct key *k = NULL;
	long err = 0;
	if (!name) {
		k = task_keyring(p, "_ses", KEY_POS(KP_ALL) | KEY_USR(KP_VIEW | KP_READ), &err);
		if (!k) return err;
	} else {
		for (int b = 0; b < KEY_HASH && !k; b++)
			for (struct key *c = key_hash[b]; c; c = c->hnext)
				if (c->type->keyring && !(c->flags & (KF_UIDKR | KF_INVALID | KF_REVOKED)) &&
				    c->desc[0] != '.' && strcmp(c->desc, name) == 0 && !key_perm(p, c, 0, KP_SEARCH)) {
					k = c;
					break;
				}
		if (k) {
			kfree(name);
			if (k == p->keys_session) return 0;
			key_hold(k);
		} else {
			k = key_new(&kt_keyring, name, p->uid, p->gid,
			            KEY_POS(KP_ALL) | KEY_USR(KP_VIEW | KP_READ | KP_LINK), 0, &err);
			if (!k) return err;
		}
	}
	slot_set(&p->keys_session, k);
	return k->serial;
}

#define LK_CREATE  1   /* make a missing special keyring */
#define LK_NOVALID 2   /* a revoked or expired key is fine */

/* Linux lookup_user_key: a key id or special id to a key (not held: the
 * caller keeps keys_lock), whether the caller possesses it, and the rights
 * asked for checked. */
static struct key *key_lookup(process_t *p, int32_t id, int flags, uint32_t need, int *poss, long *err)
{
	struct key *k;
	struct key_user *u;
	*poss = 1;
	switch (id) {
	case KEY_SPEC_THREAD_KEYRING:
	case KEY_SPEC_PROCESS_KEYRING: {
		struct key **slot = id == KEY_SPEC_THREAD_KEYRING ? &p->keys_thread : &p->keys_process;
		if (!live(*slot)) {
			if (!(flags & LK_CREATE)) { *err = -ENOKEY; return NULL; }
			k = task_keyring(p, id == KEY_SPEC_THREAD_KEYRING ? "_tid" : "_pid", TASK_KR_PERM, err);
			if (!k) return NULL;
			slot_set(slot, k);
		}
		k = *slot;
		break;
	}
	case KEY_SPEC_SESSION_KEYRING:
		/* a task without one gets the user-session keyring, or with create a
		 * new anonymous one (also in place of the user-session keyring) */
		u = user_of(p->uid);
		if (!live(p->keys_session) || ((flags & LK_CREATE) && u && p->keys_session == u->uid_ses_kr)) {
			if (flags & LK_CREATE) {
				long r = join_session(p, NULL);
				if (r < 0) { *err = r; return NULL; }
			} else {
				if (!(u = user_keyrings(p->uid, err))) return NULL;
				key_hold(u->uid_ses_kr);
				slot_set(&p->keys_session, u->uid_ses_kr);
			}
		}
		k = p->keys_session;
		break;
	case KEY_SPEC_USER_KEYRING:
	case KEY_SPEC_USER_SESSION_KEYRING:
		if (!(u = user_keyrings(p->uid, err))) return NULL;
		k = id == KEY_SPEC_USER_KEYRING ? u->uid_kr : u->uid_ses_kr;
		break;
	case KEY_SPEC_REQKEY_AUTH_KEY:
	case KEY_SPEC_REQUESTOR_KEYRING:   /* only an upcall has these */
		*err = -ENOKEY;
		return NULL;
	default:
		if (id < 1) { *err = -EINVAL; return NULL; }
		k = key_by_serial(id);
		if (!live(k)) { *err = -ENOKEY; return NULL; }
		*poss = possessed(p, k);
		break;
	}
	if (!(flags & LK_NOVALID) && (*err = key_validate(k)) != 0) return NULL;
	if (need && (*err = key_perm(p, k, *poss, need)) != 0) return NULL;
	return k;
}

/* ── user memory ──────────────────────────────────────────── */

/* a key type name: 1..31 bytes, not starting with '.' (the kernel's own) */
static long type_from_user(const char *u, char t[32])
{
	long n = strncpy_from_user(t, u, 32);
	if (n < 0) return -EFAULT;
	if (n == 0 || n >= 32) return -EINVAL;
	if (t[0] == '.') return -EPERM;
	return 0;
}

static const struct key_type *type_find(const char *name)
{
	for (unsigned i = 0; i < sizeof(key_types) / sizeof(key_types[0]); i++)
		if (strcmp(key_types[i]->name, name) == 0) return key_types[i];
	return NULL;
}

/* a kmalloc'd copy of a user string shorter than KEY_DESC_MAX */
static char *str_from_user(const char *u, long *err)
{
	char *b = kmalloc(KEY_DESC_MAX);
	if (!b) { *err = -ENOMEM; return NULL; }
	long n = strncpy_from_user(b, u, KEY_DESC_MAX);
	char *d = NULL;
	if (n < 0) *err = -EFAULT;
	else if (n >= KEY_DESC_MAX) *err = -EINVAL;
	else if (!(d = kmalloc((size_t)n + 1))) *err = -ENOMEM;
	else memcpy(d, b, (size_t)n + 1);
	kfree(b);
	return d;
}

static long payload_from_user(const void *u, size_t len, uint8_t **out)
{
	*out = NULL;
	if (!len) return 0;
	uint8_t *b = kmalloc(len);
	if (!b) return -ENOMEM;
	if (copy_from_user(b, u, len) != 0) { kfree(b); return -EFAULT; }
	*out = b;
	return 0;
}

static void payload_free(uint8_t *b, size_t len)
{
	if (b) { memset(b, 0, len); kfree(b); }
}

/* Linux user_preparse (and logon's): 1..32767 bytes */
static long payload_check(const struct key_type *t, const uint8_t *data, size_t len)
{
	if (t->keyring) return len ? -EINVAL : 0;
	if (!data || len == 0 || len > USER_PAYLOAD_MAX) return -EINVAL;
	return 0;
}

/* a "user" or "logon" key takes a new payload (data is taken) */
static long key_set_payload(struct key *k, uint8_t *data, uint32_t len)
{
	long e = key_charge(k, (int32_t)len - (int32_t)k->datalen);
	if (e) { payload_free(data, len); return e; }
	key_data_free(k);
	k->data = data;
	k->datalen = len;
	k->expiry = 0;   /* Linux: an update makes the key current again */
	return 0;
}

/* ── add_key and request_key ──────────────────────────────── */

long sys_add_key(const char *utype, const char *udesc, const void *upayload, size_t plen, int32_t ringid)
{
	char tname[32];
	long err;
	if (plen > KEY_PAYLOAD_MAX) return -EINVAL;
	if ((err = type_from_user(utype, tname)) != 0) return err;
	char *desc = NULL;
	if (udesc) {
		if (!(desc = str_from_user(udesc, &err))) return err;
		if (!desc[0]) { kfree(desc); desc = NULL; }
		else if (desc[0] == '.' && strcmp(tname, "keyring") == 0) { kfree(desc); return -EPERM; }
	}
	if (plen > USER_PAYLOAD_MAX) { kfree(desc); return -EINVAL; }   /* no type here takes more */
	uint8_t *data;
	if ((err = payload_from_user(upayload, plen, &data)) != 0) { kfree(desc); return err; }

	process_t *p = task_current();
	mutex_lock(&keys_lock);
	keys_gc();
	int poss;
	const struct key_type *t;
	struct key *r = key_lookup(p, ringid, LK_CREATE, KP_WRITE, &poss, &err);
	if (!r) goto out;
	err = -ENODEV;
	if (!(t = type_find(tname))) goto out;
	err = -ENOTDIR;
	if (!r->type->keyring) goto out;
	if ((err = payload_check(t, data, plen)) != 0) goto out;
	err = -EINVAL;
	if (!desc) goto out;
	if (t->logon) {   /* Linux logon_vet_description: "service:..." */
		const char *c = strchr(desc, ':');
		if (!c || c == desc) goto out;
	}
	/* an existing key of an updatable type is updated in place */
	int i = t->keyring ? -1 : ring_find(r, t, desc);
	if (i >= 0 && !(r->link[i]->flags & (KF_REVOKED | KF_INVALID))) {
		struct key *k = r->link[i];
		if ((err = key_perm(p, k, poss, KP_WRITE)) != 0) goto out;
		err = key_set_payload(k, data, (uint32_t)plen);
		data = NULL;
		if (!err) err = k->serial;
		goto out;
	}
	uint32_t perm = KEY_POS(KP_VIEW | KP_SEARCH | KP_LINK | KP_SETATTR | KP_WRITE) | KEY_USR(KP_VIEW);
	if (t->readable) perm |= KEY_POS(KP_READ);
	struct key *k = key_new(t, desc, task_fsuid(p), task_fsgid(p), perm, 0, &err);
	desc = NULL;
	if (!k) goto out;
	if (!t->keyring && (err = key_set_payload(k, data, (uint32_t)plen)) != 0) { data = NULL; key_put(k); goto out; }
	data = NULL;
	err = key_link(r, k);
	if (!err) err = k->serial;
	key_put(k);   /* the keyring holds it now, or no one */
out:
	mutex_unlock(&keys_lock);
	kfree(desc);
	payload_free(data, plen);
	return err;
}

/* Find a key in the caller's keyrings and link it into dest if one is named.
 * Linux would then run /sbin/request-key to build a key not found; there is
 * no such upcall here yet, so a missing key is ENOKEY with or without
 * callout_info. */
long sys_request_key(const char *utype, const char *udesc, const char *ucallout, int32_t destid)
{
	char tname[32];
	long err;
	if ((err = type_from_user(utype, tname)) != 0) return err;
	char *desc = str_from_user(udesc, &err);
	if (!desc) return err;
	if (ucallout) {
		char *c = str_from_user(ucallout, &err);
		if (!c) { kfree(desc); return err; }
		kfree(c);
	}
	process_t *p = task_current();
	mutex_lock(&keys_lock);
	keys_gc();
	int poss;
	struct key *dest = NULL;
	if (destid && !(dest = key_lookup(p, destid, LK_CREATE, KP_WRITE, &poss, &err))) goto out;
	err = -ENODEV;
	const struct key_type *t = type_find(tname);
	if (!t) goto out;
	if (dest && !dest->type->keyring) { err = -ENOTDIR; goto out; }
	struct kmatch m = { .type = t, .desc = desc };
	struct key *k = proc_search(p, &m);
	if (!k) { err = m.err ? m.err : -ENOKEY; goto out; }
	if (dest) {
		if ((err = key_perm(p, k, 1, KP_LINK)) != 0) goto out;
		if ((err = key_link(dest, k)) != 0) goto out;
	}
	err = k->serial;
out:
	mutex_unlock(&keys_lock);
	kfree(desc);
	return err;
}

/* ── keyctl ───────────────────────────────────────────────── */

/* text or bytes a keyctl gives back: copied whole when buflen holds it (Linux
 * 5.x copies nothing into a short buffer and returns the length needed) */
static long give(void *ubuf, size_t buflen, const void *data, size_t len)
{
	if (ubuf && len <= buflen && len && copy_to_user(ubuf, data, len) != 0) return -EFAULT;
	return (long)len;
}

static void kout_desc(kout_t *o, const struct key *k)
{
	kout_s(o, k->type->name);
	kout_c(o, ';');
	kout_i(o, (int64_t)k->uid);
	kout_c(o, ';');
	kout_i(o, k->gid == KEY_NO_GID ? 65534 : (int64_t)k->gid);   /* an unset gid reads as the overflow gid */
	kout_c(o, ';');
	for (int s = 28; s >= 0; s -= 4) kout_c(o, "0123456789abcdef"[(k->perm >> s) & 15]);
	kout_c(o, ';');
	kout_s(o, k->desc);
}

static void key_revoke(struct key *k)
{
	if (k->flags & KF_REVOKED) return;
	k->flags |= KF_REVOKED;
	if (k->type->keyring) ring_clear(k);
	else { key_charge(k, -(int32_t)k->datalen); key_data_free(k); k->datalen = 0; }
	uint64_t now = now_s();
	if (!k->expiry || k->expiry > now) k->expiry = now;   /* shown as "expd", collected after gc_delay */
	gc_schedule(k);
}

/* KEYCTL_INVALIDATE: gone at once from every keyring and from lookups */
static void key_invalidate(struct key *k)
{
	k->flags |= KF_INVALID;
	key_hold(k);
	for (int b = 0; b < KEY_HASH; b++)
		for (struct key *r = key_hash[b]; r; r = r->hnext) {
			int i;
			while ((i = ring_index(r, k)) >= 0) key_put(ring_remove_at(r, (uint32_t)i));
		}
	for (struct key_user *u = key_users; u; u = u->next) {
		if (u->uid_kr == k) { u->uid_kr = NULL; key_put(k); }
		if (u->uid_ses_kr == k) { u->uid_ses_kr = NULL; key_put(k); }
	}
	key_put(k);
}

static long kc_chown(process_t *p, int32_t id, uid_t uid, gid_t gid)
{
	long err;
	int poss;
	struct key *k = key_lookup(p, id, LK_CREATE, KP_SETATTR, &poss, &err);
	if (!k) return err;
	int priv = (uid != (uid_t)-1 && uid != k->uid) ||
	           (gid != (gid_t)-1 && gid != k->gid && gid != task_fsgid(p) && !in_groups(p, gid));
	if (priv && !capable_task(p, CAP_SYS_ADMIN)) return -EACCES;
	if (uid != (uid_t)-1 && uid != k->uid) {
		/* the new owner takes over the key's quota */
		struct key_user *nu = key_user_get(uid);
		if (!nu) return -ENOMEM;
		if (!quota_ok(nu, 1, k->charged)) { key_user_drop_if_empty(nu); return -EDQUOT; }
		struct key_user *ou = k->user;
		ou->nkeys--;
		ou->qnbytes -= k->charged;
		nu->nkeys++;
		nu->qnbytes += k->charged;
		k->user = nu;
		k->uid = uid;
		key_user_drop_if_empty(ou);
	}
	if (gid != (gid_t)-1) k->gid = gid;
	return 0;
}

/* the keyctl calls that read or write user memory around the locked part */
static long kc_describe(process_t *p, int32_t id, void *ubuf, size_t buflen, int security)
{
	long err;
	int poss;
	mutex_lock(&keys_lock);
	struct key *k = key_lookup(p, id, 0, KP_VIEW, &poss, &err);
	char *b = NULL;
	size_t len = 0;
	if (k) {
		size_t cap = strlen(k->desc) + 64;
		if (security) cap = 1;   /* no security module: an empty label */
		if (!(b = kmalloc(cap))) err = -ENOMEM;
		else if (security) { b[0] = 0; len = 1; }
		else { kout_t o; kout_init(&o, b, cap); kout_desc(&o, k); len = o.len + 1; }
	}
	mutex_unlock(&keys_lock);
	if (b) err = give(ubuf, buflen, b, len);
	kfree(b);
	return err;
}

static long kc_read(process_t *p, int32_t id, void *ubuf, size_t buflen)
{
	long err;
	int poss;
	uint8_t *b = NULL;
	size_t len = 0;
	mutex_lock(&keys_lock);
	keys_gc();
	struct key *k = key_lookup(p, id, LK_NOVALID, 0, &poss, &err);
	if (!k) { err = -ENOKEY; goto out; }
	/* readable with the read right, or by a possessor (Linux keyctl_read_key) */
	if (key_perm(p, k, poss, KP_READ) && !poss) { err = -EACCES; goto out; }
	if (!k->type->readable) { err = -EOPNOTSUPP; goto out; }
	if ((err = key_validate(k)) != 0) goto out;
	len = k->type->keyring ? k->nlink * sizeof(int32_t) : k->datalen;
	if (len && !(b = kmalloc(len))) { err = -ENOMEM; goto out; }
	if (k->type->keyring)
		for (uint32_t i = 0; i < k->nlink; i++) memcpy(b + i * 4, &k->link[i]->serial, 4);
	else if (len)
		memcpy(b, k->data, len);
	err = 0;
out:
	mutex_unlock(&keys_lock);
	if (!err) err = give(ubuf, buflen, b, len);
	payload_free(b, len);
	return err;
}

static long kc_search(process_t *p, int32_t ringid, const char *utype, const char *udesc, int32_t destid)
{
	char tname[32];
	long err;
	if ((err = type_from_user(utype, tname)) != 0) return err;
	char *desc = str_from_user(udesc, &err);
	if (!desc) return err;
	mutex_lock(&keys_lock);
	keys_gc();
	int poss, dposs;
	struct key *r = key_lookup(p, ringid, 0, KP_SEARCH, &poss, &err), *dest = NULL;
	if (!r) goto out;
	if (destid && !(dest = key_lookup(p, destid, LK_CREATE, KP_WRITE, &dposs, &err))) goto out;
	const struct key_type *t = type_find(tname);
	err = -ENODEV;
	if (!t) goto out;
	err = -ENOTDIR;
	if (!r->type->keyring || (dest && !dest->type->keyring)) goto out;
	struct kmatch m = { .type = t, .desc = desc };
	struct key *k = ring_search(p, r, poss, &m, 0);
	if (!k) { err = m.err ? m.err : -ENOKEY; goto out; }
	if (dest) {
		if ((err = key_perm(p, k, poss, KP_LINK)) != 0) goto out;
		if ((err = key_link(dest, k)) != 0) goto out;
	}
	err = k->serial;
out:
	mutex_unlock(&keys_lock);
	kfree(desc);
	return err;
}

static long kc_update(process_t *p, int32_t id, const void *upayload, size_t plen)
{
	if (plen > 4096) return -EINVAL;   /* Linux: a page at most */
	uint8_t *data;
	long err = payload_from_user(upayload, plen, &data);
	if (err) return err;
	int poss;
	mutex_lock(&keys_lock);
	struct key *k = key_lookup(p, id, 0, KP_WRITE, &poss, &err);
	if (!k) goto out;
	err = -EOPNOTSUPP;
	if (k->type->keyring) goto out;
	if ((err = payload_check(k->type, data, plen)) != 0) goto out;
	err = key_set_payload(k, data, (uint32_t)plen);
	data = NULL;
out:
	mutex_unlock(&keys_lock);
	payload_free(data, plen);
	return err;
}

/* the operations that only change keys: all under keys_lock */
static long kc_locked(process_t *p, int op, unsigned long a2, unsigned long a3, unsigned long a4,
                      unsigned long a5)
{
	long err;
	int poss, rposs;
	struct key *k, *r, *to;
	int32_t id = (int32_t)a2;
	switch (op) {
	case KEYCTL_GET_KEYRING_ID:
		k = key_lookup(p, id, a3 ? LK_CREATE : 0, KP_SEARCH, &poss, &err);
		return k ? k->serial : err;
	case KEYCTL_REVOKE:
		k = key_lookup(p, id, LK_NOVALID, KP_WRITE, &poss, &err);
		if (!k && err == -EACCES) k = key_lookup(p, id, LK_NOVALID, KP_SETATTR, &poss, &err);
		if (!k) return err;
		key_revoke(k);
		return 0;
	case KEYCTL_INVALIDATE:
		if (!(k = key_lookup(p, id, LK_NOVALID, KP_SEARCH, &poss, &err))) return err;
		key_invalidate(k);
		return 0;
	case KEYCTL_CHOWN:
		return kc_chown(p, id, (uid_t)a3, (gid_t)a4);
	case KEYCTL_SETPERM:
		if ((uint32_t)a3 & ~KEY_PERM_VALID) return -EINVAL;
		if (!(k = key_lookup(p, id, LK_CREATE, KP_SETATTR, &poss, &err))) return err;
		if (k->uid != task_fsuid(p) && !capable_task(p, CAP_SYS_ADMIN)) return -EACCES;
		k->perm = (uint32_t)a3;
		return 0;
	case KEYCTL_SET_TIMEOUT:
		if (!(k = key_lookup(p, id, LK_CREATE, KP_SETATTR, &poss, &err))) return err;
		k->expiry = a3 ? now_s() + (uint64_t)(uint32_t)a3 : 0;
		if (k->expiry) gc_schedule(k);
		return 0;
	case KEYCTL_CLEAR:
		if (!(k = key_lookup(p, id, LK_CREATE, KP_WRITE, &poss, &err))) return err;
		if (!k->type->keyring) return -ENOTDIR;
		ring_clear(k);
		return 0;
	case KEYCTL_LINK:
		if (!(r = key_lookup(p, (int32_t)a3, LK_CREATE, KP_WRITE, &rposs, &err))) return err;
		if (!(k = key_lookup(p, id, LK_CREATE, KP_LINK, &poss, &err))) return err;
		if (!r->type->keyring) return -ENOTDIR;
		return key_link(r, k);
	case KEYCTL_UNLINK: {
		if (!(r = key_lookup(p, (int32_t)a3, 0, KP_WRITE, &rposs, &err))) return err;
		/* the key needs no rights of its own: only the keyring changes */
		if (!(k = key_lookup(p, id, LK_NOVALID, 0, &poss, &err))) return err;
		if (!r->type->keyring) return -ENOTDIR;
		int i = ring_index(r, k);
		if (i < 0) return -ENOENT;
		key_put(ring_remove_at(r, (uint32_t)i));
		return 0;
	}
	case KEYCTL_MOVE: {
		/* a2 key, a3 from, a4 to, a5 flags (KEYCTL_MOVE_EXCL) */
		if (a5 & ~1ul) return -EINVAL;
		if (!(k = key_lookup(p, id, LK_CREATE, KP_LINK, &poss, &err))) return err;
		if (!(r = key_lookup(p, (int32_t)a3, 0, KP_WRITE, &rposs, &err))) return err;
		int tposs;
		if (!(to = key_lookup(p, (int32_t)a4, LK_CREATE, KP_WRITE, &tposs, &err))) return err;
		if (!r->type->keyring || !to->type->keyring) return -ENOTDIR;
		int i = ring_index(r, k);
		if (i < 0) return -ENOENT;
		if (r == to) return 0;
		if ((a5 & 1) && ring_find(to, k->type, k->desc) >= 0) return -EEXIST;
		if ((err = key_link(to, k)) != 0) return err;
		key_put(ring_remove_at(r, (uint32_t)i));
		return 0;
	}
	case KEYCTL_SET_REQKEY_KEYRING: {
		int v = (int)a2, old = p->keys_reqdefl;
		if (v == KEY_REQKEY_DEFL_NO_CHANGE) return old;
		if (v < 0 || v > KEY_REQKEY_DEFL_REQUESTOR_KEYRING || v == KEY_REQKEY_DEFL_GROUP_KEYRING) return -EINVAL;
		if (v == KEY_REQKEY_DEFL_THREAD_KEYRING || v == KEY_REQKEY_DEFL_PROCESS_KEYRING) {
			k = key_lookup(p, v == KEY_REQKEY_DEFL_THREAD_KEYRING ? KEY_SPEC_THREAD_KEYRING : KEY_SPEC_PROCESS_KEYRING,
			               LK_CREATE, 0, &poss, &err);
			if (!k) return err;
		}
		p->keys_reqdefl = (int8_t)v;
		return old;
	}
	}
	return -EOPNOTSUPP;
}

long sys_keyctl(int op, unsigned long a2, unsigned long a3, unsigned long a4, unsigned long a5)
{
	process_t *p = task_current();
	long err;
	switch (op) {
	case KEYCTL_DESCRIBE:     return kc_describe(p, (int32_t)a2, (void *)a3, (size_t)a4, 0);
	case KEYCTL_GET_SECURITY: return kc_describe(p, (int32_t)a2, (void *)a3, (size_t)a4, 1);
	case KEYCTL_READ:         return kc_read(p, (int32_t)a2, (void *)a3, (size_t)a4);
	case KEYCTL_SEARCH:       return kc_search(p, (int32_t)a2, (const char *)a3, (const char *)a4, (int32_t)a5);
	case KEYCTL_UPDATE:       return kc_update(p, (int32_t)a2, (const void *)a3, (size_t)a4);
	case KEYCTL_JOIN_SESSION_KEYRING: {
		char *name = NULL;
		if (a2 && !(name = str_from_user((const char *)a2, &err))) return err;
		mutex_lock(&keys_lock);
		err = join_session(p, name);
		mutex_unlock(&keys_lock);
		return err;
	}
	case KEYCTL_CAPABILITIES: {
		/* caps0: CAPABILITIES, INVALIDATE, MOVE; no persistent keyrings, DH,
		 * public key, big_key or restrictions; caps1: nothing */
		static const uint8_t caps[2] = { 0x01 | 0x20 | 0x80, 0 };
		size_t n = a3 < sizeof caps ? (size_t)a3 : sizeof caps;
		if (n && copy_to_user((void *)a2, caps, n) != 0) return -EFAULT;
		return sizeof caps;
	}
	case KEYCTL_INSTANTIATE: case KEYCTL_NEGATE: case KEYCTL_REJECT: case KEYCTL_INSTANTIATE_IOV:
		return -EPERM;   /* only the upcall holding an authorisation key may */
	case KEYCTL_ASSUME_AUTHORITY:
		if ((long)(int32_t)a2 < 0) return -EINVAL;
		return a2 ? -ENOKEY : 0;
	}
	mutex_lock(&keys_lock);
	keys_gc();
	err = kc_locked(p, op, a2, a3, a4, a5);
	mutex_unlock(&keys_lock);
	return err;
}

/* ── tasks ────────────────────────────────────────────────── */

void keys_fork(process_t *child, process_t *parent, int thread)
{
	mutex_lock(&keys_lock);
	child->keys_session = live(parent->keys_session) ? parent->keys_session : NULL;
	if (child->keys_session) key_hold(child->keys_session);
	child->keys_process = thread && live(parent->keys_process) ? parent->keys_process : NULL;
	if (child->keys_process) key_hold(child->keys_process);
	child->keys_thread = NULL;
	if (thread && live(parent->keys_thread)) {
		/* Linux: a new thread gets a thread keyring of its own when its
		 * creator has one (never the creator's) */
		long err;
		child->keys_thread = task_keyring(child, "_tid", TASK_KR_PERM, &err);
	}
	child->keys_reqdefl = parent->keys_reqdefl;
	mutex_unlock(&keys_lock);
}

void keys_exec(process_t *p)
{
	mutex_lock(&keys_lock);
	slot_set(&p->keys_thread, NULL);
	slot_set(&p->keys_process, NULL);
	mutex_unlock(&keys_lock);
}

void keys_release(process_t *p)
{
	if (!p->keys_thread && !p->keys_process && !p->keys_session) return;
	mutex_lock(&keys_lock);
	slot_set(&p->keys_thread, NULL);
	slot_set(&p->keys_process, NULL);
	slot_set(&p->keys_session, NULL);
	mutex_unlock(&keys_lock);
}

/* ── /proc ────────────────────────────────────────────────── */

static void kout_pad(kout_t *o, const char *s, int width, int left)
{
	int n = (int)strlen(s);
	if (!left) for (int i = n; i < width; i++) kout_c(o, ' ');
	kout_s(o, s);
	if (left) for (int i = n; i < width; i++) kout_c(o, ' ');
}

static void kout_num(kout_t *o, int64_t v, int width)
{
	char b[24];
	kout_t t;
	kout_init(&t, b, sizeof b);
	kout_i(&t, v);
	kout_pad(o, b, width, 0);
}

static void kout_hex8(kout_t *o, uint32_t v)
{
	for (int s = 28; s >= 0; s -= 4) kout_c(o, "0123456789abcdef"[(v >> s) & 15]);
}

/* Linux proc_keys_show: the keys the reader may view, by serial */
int keys_proc_keys(char *buf, size_t sz)
{
	process_t *p = task_current();
	kout_t o;
	kout_init(&o, buf, sz);
	mutex_lock(&keys_lock);
	keys_gc();
	uint64_t now = now_s();
	/* the table is hashed: gather and sort by serial */
	uint32_t n = 0;
	for (int b = 0; b < KEY_HASH; b++)
		for (struct key *c = key_hash[b]; c; c = c->hnext) n++;
	struct key **all = n ? kmalloc(n * sizeof(*all)) : NULL;
	n = 0;
	for (int b = 0; all && b < KEY_HASH; b++)
		for (struct key *c = key_hash[b]; c; c = c->hnext) all[n++] = c;
	for (uint32_t gap = n / 2; gap; gap /= 2)   /* shell sort */
		for (uint32_t i = gap; i < n; i++)
			for (uint32_t j = i; j >= gap && all[j - gap]->serial > all[j]->serial; j -= gap) {
				struct key *t = all[j]; all[j] = all[j - gap]; all[j - gap] = t;
			}
	for (uint32_t idx = 0; idx < n; idx++) {
		struct key *k = all[idx];
		if (k->flags & KF_INVALID) continue;
		int poss = (k->perm & KEY_POS(KP_VIEW)) ? possessed(p, k) : 0;
		if (key_perm(p, k, poss, KP_VIEW)) continue;
		char tmo[24];
		kout_t t;
		kout_init(&t, tmo, sizeof tmo);
		if (!k->expiry) kout_s(&t, "perm");
		else if (now >= k->expiry) kout_s(&t, "expd");
		else {
			uint64_t s = k->expiry - now;
			if (s < 60) { kout_u(&t, s); kout_c(&t, 's'); }
			else if (s < 3600) { kout_u(&t, s / 60); kout_c(&t, 'm'); }
			else if (s < 86400) { kout_u(&t, s / 3600); kout_c(&t, 'h'); }
			else if (s < 7 * 86400) { kout_u(&t, s / 86400); kout_c(&t, 'd'); }
			else { kout_u(&t, s / (7 * 86400)); kout_c(&t, 'w'); }
		}
		kout_hex8(&o, (uint32_t)k->serial);
		kout_s(&o, " I");
		kout_c(&o, (k->flags & KF_REVOKED) ? 'R' : '-');
		kout_s(&o, "-Q---");   /* dead, in quota, under construction, negative, invalidated */
		kout_c(&o, ' ');
		kout_num(&o, k->refs, 5);
		kout_c(&o, ' ');
		kout_pad(&o, tmo, 4, 0);
		kout_c(&o, ' ');
		kout_hex8(&o, k->perm);
		kout_c(&o, ' ');
		kout_num(&o, (int64_t)k->uid, 5);
		kout_c(&o, ' ');
		kout_num(&o, k->gid == KEY_NO_GID ? 65534 : (int64_t)k->gid, 5);
		kout_c(&o, ' ');
		kout_pad(&o, k->type->name, 9, 1);
		kout_c(&o, ' ');
		kout_s(&o, k->desc);
		if (!k->type->keyring) { kout_s(&o, ": "); kout_u(&o, k->datalen); }
		else if (k->nlink) { kout_s(&o, ": "); kout_u(&o, k->nlink); }
		else kout_s(&o, ": empty");
		kout_c(&o, '\n');
		if (o.len + 1 >= sz) break;
	}
	mutex_unlock(&keys_lock);
	kfree(all);
	return o.len + 1 >= sz ? (int)sz : (int)o.len;
}

/* Linux proc_key_users_show: uid: usage nkeys/instantiated quota keys/max bytes/max */
int keys_proc_users(char *buf, size_t sz)
{
	kout_t o;
	kout_init(&o, buf, sz);
	mutex_lock(&keys_lock);
	int64_t last = -1;
	for (;;) {
		struct key_user *u = NULL;
		for (struct key_user *c = key_users; c; c = c->next)
			if ((int64_t)c->uid > last && (!u || c->uid < u->uid)) u = c;
		if (!u) break;
		last = u->uid;
		kout_num(&o, u->uid, 5);
		kout_s(&o, ": ");
		kout_num(&o, u->nkeys, 5);
		kout_c(&o, ' ');
		kout_u(&o, (uint64_t)u->nkeys); kout_c(&o, '/'); kout_u(&o, (uint64_t)u->nkeys); kout_c(&o, ' ');
		kout_u(&o, (uint64_t)u->nkeys); kout_c(&o, '/'); kout_u(&o, (uint64_t)(u->uid == 0 ? ROOT_MAXKEYS : MAXKEYS));
		kout_c(&o, ' ');
		kout_u(&o, u->qnbytes); kout_c(&o, '/'); kout_u(&o, (uint64_t)(u->uid == 0 ? ROOT_MAXBYTES : MAXBYTES));
		kout_c(&o, '\n');
		if (o.len + 1 >= sz) break;
	}
	mutex_unlock(&keys_lock);
	return o.len + 1 >= sz ? (int)sz : (int)o.len;
}
