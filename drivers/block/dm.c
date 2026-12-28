/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The device mapper: /dev/dm-N is a disk whose sectors are ranges of other
 * disks, as a table says, one line a range:
 *
 *   linear   DEVICE START                       the range lies there, in one piece
 *   striped  N CHUNK (DEVICE START) x N         spread over N, CHUNK sectors at a time
 *   error                                       every read and write fails
 *   zero                                        reads as zeros, writes go nowhere
 *
 * LVM's volumes are such disks. The interface is that of <linux/dm-ioctl.h> on
 * /dev/mapper/control, version 4, as dmsetup(8) and lvm(8) use it; what a call
 * answers was measured with userspace/test_mapdisk.c. crypt, thin, snapshot,
 * mirror, cache and the other targets are not here: a table that names one is
 * refused with EINVAL, and DM_LIST_VERSIONS does not list it.
 *
 * A device has two tables: the live one, which its reads and writes go through,
 * and one loaded to take its place. Resume puts the loaded one in while the
 * device is suspended: no request is under way then, and new ones wait at the
 * door, so each sees one table from its beginning to its end.
 *
 * Locks. dm_lock (a mutex): names, tables, which devices there are; never held
 * while a request is waited for, nor while a disk below is let go (its last
 * close may be another mapped disk's). dm_t.lock (a spinlock): what a request
 * looks at. dm_t.busy: one suspend or resume at a time. A device that was
 * removed keeps its memory and its place, and the next one of its number gets
 * them, so a pointer to its block device never dangles (block_device_retire). */
#include <kernel/block.h>
#include <kernel/capabilities.h>
#include <kernel/cmdline.h>
#include <kernel/dm.h>
#include <kernel/errno.h>
#include <kernel/fs/devfs.h>
#include <kernel/hal.h>
#include <kernel/kout.h>
#include <kernel/kprintf.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/vmalloc.h>
#include <kernel/proc.h>
#include <kernel/vfs.h>
#include <kernel/poll.h>

/* <linux/dm-ioctl.h> */
#define DM_IOCTL_TYPE   0xfd
#define DM_NAME_LEN     128
#define DM_UUID_LEN     129
#define DM_TYPE_LEN     16
#define DM_V_MAJOR      4
#define DM_V_MINOR      48
#define DM_CTL_MINOR    236   /* of the misc major, 10 */

enum { DMC_VERSION, DMC_REMOVE_ALL, DMC_LIST_DEVICES, DMC_DEV_CREATE, DMC_DEV_REMOVE, DMC_DEV_RENAME,
       DMC_DEV_SUSPEND, DMC_DEV_STATUS, DMC_DEV_WAIT, DMC_TABLE_LOAD, DMC_TABLE_CLEAR, DMC_TABLE_DEPS,
       DMC_TABLE_STATUS, DMC_LIST_VERSIONS, DMC_TARGET_MSG, DMC_SET_GEOMETRY, DMC_ARM_POLL,
       DMC_TARGET_VERSION };

#define DMF_READONLY        (1u << 0)
#define DMF_SUSPEND         (1u << 1)
#define DMF_PERSISTENT_DEV  (1u << 3)
#define DMF_STATUS_TABLE    (1u << 4)
#define DMF_ACTIVE          (1u << 5)
#define DMF_INACTIVE        (1u << 6)
#define DMF_BUFFER_FULL     (1u << 8)
#define DMF_QUERY_INACTIVE  (1u << 12)
#define DMF_UEVENT_SENT     (1u << 13)
#define DMF_UUID            (1u << 14)
#define DMF_DEFERRED        (1u << 17)
#define DMF_OUT (DMF_READONLY | DMF_SUSPEND | DMF_ACTIVE | DMF_INACTIVE | DMF_BUFFER_FULL | \
                 DMF_UEVENT_SENT | DMF_DEFERRED)   /* what an answer says anew */

struct dm_ioctl {
	uint32_t version[3];
	uint32_t data_size;      /* of the whole buffer, this struct included */
	uint32_t data_start;     /* where what follows it begins */
	uint32_t target_count;
	int32_t  open_count;
	uint32_t flags;
	uint32_t event_nr;       /* in: the udev cookie of a remove, rename or resume */
	uint32_t padding;
	uint64_t dev;
	char     name[DM_NAME_LEN];
	char     uuid[DM_UUID_LEN];
	char     data[7];
};
struct dm_target_spec {
	uint64_t sector_start, length;
	int32_t  status;
	uint32_t next;           /* in: from this one to the next; out: from the first */
	char     target_type[DM_TYPE_LEN];
};
struct dm_target_deps { uint32_t count, padding; uint64_t dev[]; };
struct dm_target_versions { uint32_t next, version[3]; char name[]; };
_Static_assert(sizeof(struct dm_ioctl) == 312, "dm_ioctl is the ABI's");
_Static_assert(sizeof(struct dm_target_spec) == 40, "dm_target_spec is the ABI's");

#define DM_HEAD     __builtin_offsetof(struct dm_ioctl, data)   /* the least a caller gives, and gets back */
#define DM_BUF_MAX  (4u << 20)                        /* the most: some 40000 ranges */
#define DM_MINORS   256
#define DM_LEGS_MAX 1024

/* ── tables ─────────────────────────────────────────────────── */

typedef struct { block_device_t *bd; uint64_t start; } dm_leg_t;

struct dm_kind;
typedef struct {
	uint64_t  start, len;
	const struct dm_kind *kind;
	uint32_t  nlegs;
	uint32_t  chunk;         /* striped: sectors */
	dm_leg_t *leg;
} dm_range_t;

typedef struct dm_table {
	uint32_t    n;
	uint32_t    ndisks;      /* the disks below, each once, claimed by the table */
	uint32_t    disks_cap;
	int         readonly;    /* loaded with DM_READONLY_FLAG */
	uint64_t    size;
	uint32_t    lba_size;    /* the largest logical block below, 0: 512 */
	uint8_t     cache;       /* BLOCK_CACHE_* of the disks below */
	dm_range_t *range;
	block_device_t **disk;
	struct dm_table *next_dead;
} dm_table_t;

/* What a range of its kind does. */
typedef struct dm_kind {
	const char *name;
	uint32_t    version[3];
	/* the arguments, split: 0 or -errno; the legs are filled with dm_leg() */
	int  (*parse)(dm_table_t *t, dm_range_t *r, int argc, char **argv);
	/* sector off of the range, *n sectors wanted: where it is, and in *n how many
	 * lie there in one piece. NULL: no disk has it, see hole */
	const dm_leg_t *(*map)(const dm_range_t *r, uint64_t off, uint64_t *n, uint64_t *at);
	int  hole;               /* what a request to no disk answers: 0 (zeros) or -errno */
	void (*args)(const dm_range_t *r, kout_t *o);     /* as the table line has them */
	void (*status)(const dm_range_t *r, kout_t *o);   /* how it is */
} dm_kind_t;

typedef struct dm {
	block_device_t bd;
	spinlock_t    lock;      /* live, next, suspended, inflight, event_nr */
	int           minor;
	int           used;      /* created and not removed */
	int           shown;     /* its disk is registered: from its first table on */
	int           registered;/* ever: block.c keeps what it has seen */
	uint32_t      life;      /* counts its removals: a waiter sees that its device went */
	char          name[DM_NAME_LEN];
	char          uuid[DM_UUID_LEN];
	dm_table_t   *live, *next;
	int           suspended;
	int           inflight;  /* requests in a table */
	int           busy;      /* a suspend or resume is under way */
	int           deferred;  /* goes with its last close */
	int           is_root;   /* root= names it: takes writes though the disk below is protected */
	uint32_t      event_nr;
	wait_queue_t  door;      /* requests while it is suspended */
	wait_queue_t  idle;      /* whoever waits for inflight or busy to end */
	wait_queue_t  events;    /* DM_DEV_WAIT */
} dm_t;

static dm_t    *dms[DM_MINORS];
static mutex_t  dm_lock = MUTEX_INIT;
static uint32_t dm_events;         /* of all devices together: poll on the control node */
static const char dm_holder[] = "device-mapper";   /* whose the disks below are (block_excl_claim) */

static size_t strnlen(const char *s, size_t max)
{
	size_t n = 0;
	while (n < max && s[n]) n++;
	return n;
}

static dm_t *dm_of(block_device_t *bd) { return bd->priv; }

/* Number text to *v; no sign, no space, nothing after it. */
static int num_of(const char *s, uint64_t *v)
{
	uint64_t n = 0;
	if (!*s) return -EINVAL;
	for (; *s; s++) {
		if (*s < '0' || *s > '9') return -EINVAL;
		unsigned d = (unsigned)(*s - '0');
		if (n > (~0ULL - d) / 10) return -EINVAL;
		n = n * 10 + d;
	}
	*v = n;
	return 0;
}

/* The disk that text names: MAJOR:MINOR or a path. */
static block_device_t *disk_named(const char *s, int *err)
{
	const char *c = strchr(s, ':');
	uint64_t ma, mi;
	char num[12];
	if (c && c > s && (size_t)(c - s) < sizeof num) {
		memcpy(num, s, (size_t)(c - s));
		num[c - s] = '\0';
		if (num_of(num, &ma) == 0 && num_of(c + 1, &mi) == 0) {
			block_device_t *bd = ma < 4096 && mi < 256 ? block_device_by_devno((uint32_t)(ma << 8 | mi)) : NULL;
			if (!bd) *err = -ENXIO;
			return bd;
		}
	}
	return block_device_at(s, err);
}

/* bd joins the disks of t: claimed for the device mapper, once a table. */
static int table_disk(dm_table_t *t, block_device_t *bd)
{
	for (uint32_t i = 0; i < t->ndisks; i++) if (t->disk[i] == bd) return 0;
	if (t->ndisks == t->disks_cap) {
		uint32_t cap = t->disks_cap ? t->disks_cap * 2 : 4;
		block_device_t **nd = vmalloc(cap * sizeof *nd);
		if (!nd) return -ENOMEM;
		if (t->ndisks) memcpy(nd, t->disk, t->ndisks * sizeof *nd);
		vfree(t->disk);
		t->disk = nd;
		t->disks_cap = cap;
	}
	int r = block_hold(bd, dm_holder);
	if (r) return r;
	t->disk[t->ndisks++] = bd;
	if (bd->lba_size > t->lba_size) t->lba_size = bd->lba_size;
	if (bd->cache == BLOCK_CACHE_BACK) t->cache = BLOCK_CACHE_BACK;
	return 0;
}

/* The next leg of r: len sectors of the disk dev names, from start on. */
static int dm_leg(dm_table_t *t, dm_range_t *r, const char *dev, const char *start, uint64_t len)
{
	uint64_t at;
	int err = num_of(start, &at);
	if (err) return err;
	block_device_t *bd = disk_named(dev, &err);
	if (!bd) return err;
	if (at > bd->size_blocks || len > bd->size_blocks - at) return -EINVAL;
	uint64_t lb = bd->lba_size > BLOCK_SIZE ? bd->lba_size / BLOCK_SIZE : 1;
	if (at % lb || len % lb || r->start % lb) return -EINVAL;
	if ((err = table_disk(t, bd))) return err;
	r->leg[r->nlegs++] = (dm_leg_t){ bd, at };
	return 0;
}

static void put_disk(const block_device_t *bd, kout_t *o)
{
	kout_u(o, bd->devno >> 8);
	kout_c(o, ':');
	kout_u(o, bd->devno & 0xff);
}

static int legs_alloc(dm_range_t *r, uint64_t n)
{
	r->leg = vzalloc(n * sizeof *r->leg);
	return r->leg ? 0 : -ENOMEM;
}

static int linear_parse(dm_table_t *t, dm_range_t *r, int argc, char **argv)
{
	if (argc != 2) return -EINVAL;
	int e = legs_alloc(r, 1);
	return e ? e : dm_leg(t, r, argv[0], argv[1], r->len);
}

static const dm_leg_t *linear_map(const dm_range_t *r, uint64_t off, uint64_t *n, uint64_t *at)
{
	(void)n;
	*at = r->leg[0].start + off;
	return &r->leg[0];
}

static void linear_args(const dm_range_t *r, kout_t *o)
{
	put_disk(r->leg[0].bd, o);
	kout_c(o, ' ');
	kout_u(o, r->leg[0].start);
}

static int striped_parse(dm_table_t *t, dm_range_t *r, int argc, char **argv)
{
	uint64_t n, chunk;
	if (argc < 2 || num_of(argv[0], &n) || num_of(argv[1], &chunk)) return -EINVAL;
	if (!n || n > DM_LEGS_MAX || !chunk || chunk > 0xffffffffu) return -EINVAL;
	if ((uint64_t)argc != 2 + 2 * n || r->len % n || (r->len / n) % chunk) return -EINVAL;
	int e = legs_alloc(r, n);
	r->chunk = (uint32_t)chunk;
	for (uint64_t i = 0; !e && i < n; i++) e = dm_leg(t, r, argv[2 + 2 * i], argv[3 + 2 * i], r->len / n);
	/* a chunk ends on a logical block of every disk */
	return !e && t->lba_size > BLOCK_SIZE && chunk % (t->lba_size / BLOCK_SIZE) ? -EINVAL : e;
}

static const dm_leg_t *striped_map(const dm_range_t *r, uint64_t off, uint64_t *n, uint64_t *at)
{
	uint64_t chunk = off / r->chunk, in = off % r->chunk;
	const dm_leg_t *l = &r->leg[chunk % r->nlegs];
	if (*n > r->chunk - in) *n = r->chunk - in;
	*at = l->start + chunk / r->nlegs * r->chunk + in;
	return l;
}

static void striped_args(const dm_range_t *r, kout_t *o)
{
	kout_u(o, r->nlegs);
	kout_c(o, ' ');
	kout_u(o, r->chunk);
	for (uint32_t i = 0; i < r->nlegs; i++) {
		kout_c(o, ' ');
		put_disk(r->leg[i].bd, o);
		kout_c(o, ' ');
		kout_u(o, r->leg[i].start);
	}
}

/* the disks, then one group of letters: A for each that is alive */
static void striped_status(const dm_range_t *r, kout_t *o)
{
	kout_u(o, r->nlegs);
	for (uint32_t i = 0; i < r->nlegs; i++) { kout_c(o, ' '); put_disk(r->leg[i].bd, o); }
	kout_s(o, " 1 ");
	for (uint32_t i = 0; i < r->nlegs; i++) kout_c(o, 'A');
}

static int none_parse(dm_table_t *t, dm_range_t *r, int argc, char **argv)
{
	(void)t; (void)r; (void)argv;
	return argc ? -EINVAL : 0;
}

/* error takes, and leaves alone, whatever a tool keeps in its arguments */
static int any_parse(dm_table_t *t, dm_range_t *r, int argc, char **argv)
{
	(void)t; (void)r; (void)argc; (void)argv;
	return 0;
}

static const dm_kind_t dm_kinds[] = {
	{ "linear",  { 1, 4, 0 }, linear_parse,  linear_map,  0,    linear_args,  NULL },
	{ "striped", { 1, 6, 0 }, striped_parse, striped_map, 0,    striped_args, striped_status },
	{ "error",   { 1, 6, 0 }, any_parse,     NULL,        -EIO, NULL,         NULL },
	{ "zero",    { 1, 2, 0 }, none_parse,    NULL,        0,    NULL,         NULL },
};
#define DM_KINDS ((int)(sizeof dm_kinds / sizeof dm_kinds[0]))

static const dm_kind_t *kind_named(const char *name)
{
	for (int i = 0; i < DM_KINDS; i++) if (strcmp(dm_kinds[i].name, name) == 0) return &dm_kinds[i];
	return NULL;
}

/* The table and its hold on the disks go. Not under dm_lock: see the top. */
static void table_free(dm_table_t *t)
{
	while (t) {
		dm_table_t *next = t->next_dead;
		for (uint32_t i = 0; i < t->ndisks; i++) block_let_go(t->disk[i], dm_holder);
		for (uint32_t i = 0; t->range && i < t->n; i++) vfree(t->range[i].leg);
		vfree(t->range);
		vfree(t->disk);
		kfree(t);
		t = next;
	}
}

static void table_bury(dm_table_t **dead, dm_table_t *t)
{
	if (t) { t->next_dead = *dead; *dead = t; }
}

/* text, changed in place, as words; a backslash takes the next character as it
 * is. How many (max of them put in argv), or -EINVAL when there are more. */
static int words_of(char *text, char **argv, int max)
{
	int n = 0;
	char *in = text, *out;
	for (;;) {
		while (*in == ' ' || *in == '\t' || *in == '\n') in++;
		if (!*in) return n;
		if (n == max) return -EINVAL;
		argv[n++] = out = in;
		while (*in && *in != ' ' && *in != '\t' && *in != '\n') {
			if (*in == '\\' && in[1]) in++;
			*out++ = *in++;
		}
		int end = !*in;
		*out = '\0';
		if (end) return n;
		in++;
	}
}

/* The lines behind p, whole and inside its buffer, as a table. The buffer is the
 * kernel's own copy. */
static int table_parse(struct dm_ioctl *p, dm_table_t **res)
{
	uint32_t size = p->data_size, at = p->data_start;
	if (!p->target_count || at < DM_HEAD || at > size) return -EINVAL;
	if (p->target_count > (size - at) / sizeof(struct dm_target_spec)) return -EINVAL;
	dm_table_t *t = kmalloc(sizeof *t);
	char **argv = vmalloc((2 + 2 * DM_LEGS_MAX) * sizeof *argv);
	int e = 0;
	if (t) memset(t, 0, sizeof *t);
	if (t) t->range = vzalloc(p->target_count * sizeof *t->range);
	if (!t || !argv || !t->range) e = -ENOMEM;
	else {
		t->readonly = (p->flags & DMF_READONLY) != 0;
		t->cache = BLOCK_CACHE_THROUGH;
	}
	uint32_t step = 0;
	for (uint32_t i = 0; !e && i < p->target_count; i++) {
		struct dm_target_spec s;
		if (i && (step < sizeof s || step > size - at)) { e = -EINVAL; break; }
		at += step;
		if (size - at < sizeof s) { e = -EINVAL; break; }
		memcpy(&s, (char *)p + at, sizeof s);
		s.target_type[DM_TYPE_LEN - 1] = '\0';
		char *text = (char *)p + at + sizeof s;
		size_t room = size - at - sizeof s;
		/* the text ends inside its line, or it would be cut up twice */
		if (i + 1 < p->target_count && s.next >= sizeof s && s.next - sizeof s < room) room = s.next - sizeof s;
		if (strnlen(text, room) == room) { e = -EINVAL; break; }
		step = s.next;
		const dm_kind_t *k = kind_named(s.target_type);
		if (!k || !s.length || s.sector_start != t->size || s.length > (~0ULL >> 10) - t->size) { e = -EINVAL; break; }
		dm_range_t *r = &t->range[t->n++];
		r->kind = k;
		r->start = s.sector_start;
		r->len = s.length;
		int argc = words_of(text, argv, 2 + 2 * DM_LEGS_MAX);
		e = argc < 0 ? argc : k->parse(t, r, argc, argv);
		t->size += s.length;
	}
	vfree(argv);
	if (e) { if (t) table_free(t); return e; }
	*res = t;
	return 0;
}

/* ── requests ───────────────────────────────────────────────── */

static const dm_range_t *range_at(const dm_table_t *t, uint64_t lba)
{
	uint32_t lo = 0, hi = t->n;
	while (hi - lo > 1) {
		uint32_t mid = lo + (hi - lo) / 2;
		if (t->range[mid].start <= lba) lo = mid; else hi = mid;
	}
	return &t->range[lo];
}

static int table_io(const dm_t *d, const dm_table_t *t, uint64_t lba, uint8_t *buf, uint64_t count, int write)
{
	if (lba > t->size || count > t->size - lba) return -EIO;
	while (count) {
		const dm_range_t *r = range_at(t, lba);
		uint64_t off = lba - r->start, n = r->len - off, at = 0;
		if (n > count) n = count;
		const dm_leg_t *l = r->kind->map ? r->kind->map(r, off, &n, &at) : NULL;
		int e = 0;
		if (!l) {
			e = r->kind->hole;
			if (!e && !write) memset(buf, 0, n * BLOCK_SIZE);
		} else if (!write) {
			e = block_read(l->bd, at, buf, n);
		} else if (l->bd->ro && !d->is_root) {
			e = -EROFS;
		} else {
			/* this disk's own flag has passed, as a partition's: see block.h */
			e = block_write_through(l->bd, at, buf, n);
		}
		if (e) return e;
		lba += n; buf += n * BLOCK_SIZE; count -= n;
	}
	return 0;
}

/* Wait at the door while d is suspended. As with every disk that does not
 * answer, there is no way out but the answer. Caller holds d->lock. */
static uint64_t door_wait(dm_t *d, uint64_t f)
{
	while (d->suspended) {
		sleep_on_locked(&d->door, &d->lock, f);
		f = spin_lock_irq(&d->lock);
	}
	return f;
}

/* Before a request takes the disk's lock: whoever waits here sleeps, whoever
 * waits for that lock does not (mutex_lock yields). */
static void dm_ready(block_device_t *bd)
{
	dm_t *d = dm_of(bd);
	if (!__atomic_load_n(&d->suspended, __ATOMIC_RELAXED)) return;
	uint64_t f = door_wait(d, spin_lock_irq(&d->lock));
	spin_unlock_irq(&d->lock, f);
}

static dm_table_t *table_enter(dm_t *d)
{
	uint64_t f = door_wait(d, spin_lock_irq(&d->lock));
	d->inflight++;
	dm_table_t *t = d->live;
	spin_unlock_irq(&d->lock, f);
	return t;
}

static void table_leave(dm_t *d)
{
	uint64_t f = spin_lock_irq(&d->lock);
	int last = !--d->inflight;
	spin_unlock_irq(&d->lock, f);
	if (last) wq_wake(&d->idle);
}

static int dm_read(block_device_t *bd, uint64_t lba, void *buf, uint64_t count)
{
	dm_t *d = dm_of(bd);
	dm_table_t *t = table_enter(d);
	int r = t ? table_io(d, t, lba, buf, count, 0) : -EIO;
	table_leave(d);
	return r;
}

static int dm_write(block_device_t *bd, uint64_t lba, const void *buf, uint64_t count)
{
	dm_t *d = dm_of(bd);
	dm_table_t *t = table_enter(d);
	int r = t ? table_io(d, t, lba, (uint8_t *)buf, count, 1) : -EIO;
	table_leave(d);
	return r;
}

static int table_flush(dm_table_t *t)
{
	int r = 0;
	for (uint32_t i = 0; t && i < t->ndisks; i++) {
		int e = block_flush(t->disk[i]);
		if (e && !r) r = e;
	}
	return r;
}

static int dm_flush(block_device_t *bd)
{
	dm_t *d = dm_of(bd);
	int r = table_flush(table_enter(d));
	table_leave(d);
	return r;
}

/* The disks below, of both tables (block_device_t.lower) */
static block_device_t *dm_lower(block_device_t *bd, int i)
{
	dm_t *d = dm_of(bd);
	block_device_t *r = NULL;
	uint64_t f = spin_lock_irq(&d->lock);
	uint32_t a = d->live ? d->live->ndisks : 0, b = d->next ? d->next->ndisks : 0, k = (uint32_t)i;
	if (k < a) r = d->live->disk[k];
	else if (k - a < b) r = d->next->disk[k - a];
	spin_unlock_irq(&d->lock, f);
	return r;
}

/* ── devices ────────────────────────────────────────────────── */

static dm_t *dm_by(const char *name, const char *uuid)
{
	for (int i = 0; i < DM_MINORS; i++) {
		dm_t *d = dms[i];
		if (!d || !d->used) continue;
		if (name && strcmp(d->name, name) == 0) return d;
		if (uuid && uuid[0] && strcmp(d->uuid, uuid) == 0) return d;
	}
	return NULL;
}

/* The device p means: by its uuid, its name or its number, one of the three. */
static dm_t *dm_find(const struct dm_ioctl *p, int *err)
{
	*err = -ENXIO;
	if (p->uuid[0]) {
		if (p->name[0] || p->dev) { *err = -EINVAL; return NULL; }
		return dm_by(NULL, p->uuid);
	}
	if (p->name[0]) {
		if (p->dev) { *err = -EINVAL; return NULL; }
		return dm_by(p->name, NULL);
	}
	if (p->dev >> 8 != DM_MAJOR) return NULL;
	dm_t *d = dms[p->dev & 0xff];
	return d && d->used ? d : NULL;
}

static int name_ok(const char *n)
{
	return n[0] && !strchr(n, '/') && strcmp(n, "control") && strcmp(n, ".") && strcmp(n, "..");
}

static void copy_str(char *to, const char *from, size_t cap)
{
	size_t n = strnlen(from, cap - 1);
	memcpy(to, from, n);
	memset(to + n, 0, cap - n);
}

/* What every answer about a device says of it. */
static void dm_say(dm_t *d, struct dm_ioctl *p)
{
	int query_next = (p->flags & DMF_QUERY_INACTIVE) != 0;
	p->flags &= ~DMF_OUT | (p->flags & DMF_UEVENT_SENT);
	uint64_t f = spin_lock_irq(&d->lock);
	if (d->suspended) p->flags |= DMF_SUSPEND;
	if (d->deferred) p->flags |= DMF_DEFERRED;
	if (d->live) p->flags |= DMF_ACTIVE;
	if (d->next) p->flags |= DMF_INACTIVE;
	const dm_table_t *t = query_next ? d->next : d->live;
	p->target_count = t ? t->n : 0;
	if (t && (query_next ? t->readonly : d->bd.ro)) p->flags |= DMF_READONLY;
	p->event_nr = d->event_nr;
	spin_unlock_irq(&d->lock, f);
	p->dev = (uint64_t)DM_MAJOR << 8 | (unsigned)d->minor;
	p->open_count = d->shown ? d->bd.users : 0;
	copy_str(p->name, d->name, sizeof p->name);
	copy_str(p->uuid, d->uuid, sizeof p->uuid);
}

/* Something happened to d: DM_DEV_WAIT and poll return. */
static void dm_event(dm_t *d)
{
	uint64_t f = spin_lock_irq(&d->lock);
	d->event_nr++;
	spin_unlock_irq(&d->lock, f);
	__atomic_add_fetch(&dm_events, 1, __ATOMIC_RELEASE);
	wake_up(&d->events);
	poll_notify();
}

/* An event for udev; cookie (0: none) tells dmsetup which of its calls it is. */
static void dm_uevent(dm_t *d, const char *action, uint32_t cookie)
{
	char env[32];
	kout_t o;
	kout_init(&o, env, sizeof env);
	if (cookie) { kout_s(&o, "DM_COOKIE="); kout_u(&o, cookie); kout_c(&o, '\n'); }
	sysfs_block_uevent_env(&d->bd, action, env);
}

static int attr_name(block_device_t *bd, char *buf, int cap)
{
	kout_t o;
	kout_init(&o, buf, (size_t)cap);
	kout_sn(&o, dm_of(bd)->name, DM_NAME_LEN);
	kout_c(&o, '\n');
	return (int)o.len;
}
static int attr_uuid(block_device_t *bd, char *buf, int cap)
{
	kout_t o;
	kout_init(&o, buf, (size_t)cap);
	kout_sn(&o, dm_of(bd)->uuid, DM_UUID_LEN);
	kout_c(&o, '\n');
	return (int)o.len;
}
static int attr_suspended(block_device_t *bd, char *buf, int cap)
{
	if (cap < 2) return -EINVAL;
	buf[0] = dm_of(bd)->suspended ? '1' : '0';
	buf[1] = '\n';
	return 2;
}
static const block_attr_t dm_attrs[] = {
	{ "name",      0444, attr_name,      NULL },
	{ "uuid",      0444, attr_uuid,      NULL },
	{ "suspended", 0444, attr_suspended, NULL },
	{ 0 }
};

/* The device leaves: its name is free, its disk is out of /dev and /sys. Its
 * tables go to *dead. Caller holds dm_lock and has seen that it is not busy. */
static int dm_remove(dm_t *d, uint32_t cookie, dm_table_t **dead, int *sent)
{
	if (d->shown) {
		int r = block_device_retire(&d->bd);   /* -EBUSY while it is open */
		if (r) return r;
		dm_uevent(d, "remove", cookie);
		*sent = 1;
		d->shown = 0;
	}
	uint64_t f = spin_lock_irq(&d->lock);
	dm_table_t *a = d->live, *b = d->next;
	d->live = d->next = NULL;
	d->used = 0;
	d->suspended = d->deferred = d->is_root = 0;
	d->life++;
	d->bd.size_blocks = 0;
	spin_unlock_irq(&d->lock, f);
	table_bury(dead, a);
	table_bury(dead, b);
	d->name[0] = d->uuid[0] = '\0';
	wake_up(&d->door);
	wake_up(&d->events);
	return 0;
}

/* The last close or umount: a device told to go meanwhile goes now. */
static void dm_last_close(block_device_t *bd)
{
	dm_t *d = dm_of(bd);
	if (!d->deferred) return;
	dm_table_t *dead = NULL;
	int sent = 0;
	mutex_lock(&dm_lock);
	if (d->used && d->deferred && !d->busy) dm_remove(d, 0, &dead, &sent);
	mutex_unlock(&dm_lock);
	table_free(dead);
}

/* One suspend or resume of d at a time; -EINTR for a signal while another is
 * under way, -ENXIO when d went. Takes and leaves with dm_lock held. */
static int busy_begin(dm_t *d)
{
	uint32_t life = d->life;
	while (d->busy) {
		uint64_t f = spin_lock_irq(&d->lock);
		mutex_unlock(&dm_lock);
		if (d->busy) { sleep_on_locked(&d->idle, &d->lock, f); }
		else spin_unlock_irq(&d->lock, f);
		mutex_lock(&dm_lock);
		if (d->life != life) return -ENXIO;
		if (d->busy && task_has_actionable_signal()) return -EINTR;
	}
	d->busy = 1;
	return 0;
}

static void busy_end(dm_t *d)
{
	uint64_t f = spin_lock_irq(&d->lock);
	d->busy = 0;
	spin_unlock_irq(&d->lock, f);
	wake_up(&d->idle);
}

/* No request in d from here on, new ones wait at the door. -EINTR for a signal
 * before the last one under way was done: then all is as it was. Caller has
 * busy_begin's turn and holds dm_lock, which is dropped meanwhile. */
static int dm_quiesce(dm_t *d)
{
	uint64_t f = spin_lock_irq(&d->lock);
	if (d->suspended) { spin_unlock_irq(&d->lock, f); return 0; }
	d->suspended = 1;
	mutex_unlock(&dm_lock);
	int r = 0;
	while (d->inflight) {
		sleep_on_locked(&d->idle, &d->lock, f);
		f = spin_lock_irq(&d->lock);
		if (d->inflight && task_has_actionable_signal()) { d->suspended = 0; r = -EINTR; break; }
	}
	spin_unlock_irq(&d->lock, f);
	if (r) wake_up(&d->door);
	mutex_lock(&dm_lock);
	return r;
}

/* Is d the device root= names? root=/dev/mapper/NAME, or LVM's /dev/VG/LV, whose
 * device is VG-LV with each - of the two doubled. That names the system's disk,
 * the owner's decision as ranix.disk.rw is (kernel/rootfs.c): the first device
 * of that name takes writes. Not under ranix.safe. */
static int dm_names_root(const dm_t *d)
{
	static int given;
	char spec[DM_NAME_LEN + 16], want[2 * DM_NAME_LEN + 40];
	if (given || cmdline_has("ranix.safe") || !cmdline_get("root", spec, sizeof spec)) return 0;
	if (strncmp(spec, "/dev/", 5)) return 0;
	const char *s = spec + 5;
	if (!strncmp(s, "mapper/", 7)) {
		if (strcmp(s + 7, d->name)) return 0;
	} else {
		size_t n = 0;
		int slash = 0;
		for (; *s; s++) {
			if (*s == '/') { if (slash++) return 0; want[n++] = '-'; }
			else { if (*s == '-') want[n++] = '-'; want[n++] = *s; }
		}
		want[n] = '\0';
		if (slash != 1 || strcmp(want, d->name)) return 0;
	}
	given = 1;
	return 1;
}

/* The loaded table becomes the live one. d is quiet. */
static void table_swap(dm_t *d, dm_table_t **dead)
{
	dm_table_t *t = d->next;
	int ro = t->readonly;
	if (!d->is_root && !ro) d->is_root = dm_names_root(d);
	for (uint32_t i = 0; i < t->ndisks && !d->is_root; i++) if (t->disk[i]->ro) ro = 1;
	uint64_t f = spin_lock_irq(&d->lock);
	dm_table_t *old = d->live;
	uint64_t was = d->bd.size_blocks;
	d->live = t;
	d->next = NULL;
	d->bd.size_blocks = t->size;
	d->bd.lba_size = t->lba_size;
	d->bd.cache = t->cache;
	d->bd.ro = ro;
	d->bd.ro_user = 0;
	spin_unlock_irq(&d->lock, f);
	table_bury(dead, old);
	if (was && was != t->size) sysfs_block_uevent_env(&d->bd, "change", "RESIZE=1\n");
}

/* The first table of d: its disk appears, empty until the resume. */
static int dm_show(dm_t *d)
{
	block_device_t *bd = &d->bd;
	if (d->shown) return 0;
	int r = d->registered ? block_device_return(bd) : block_device_register(bd);
	if (r) return -ENOMEM;
	bd->ro = 0;
	d->registered = d->shown = 1;
	return 0;
}

/* ── the calls ──────────────────────────────────────────────── */

/* What a call works on: the caller's struct with what followed it, room for
 * size bytes in all; out is how much of what follows it goes back. */
typedef struct {
	struct dm_ioctl *p;
	uint32_t size;
	uint32_t out;
	int      whole;          /* out is 0 because there is nothing, not because nothing was asked */
	dm_table_t *dead;
	vfs_file_t *file;
} dm_call_t;

static char  *out_buf(dm_call_t *c)  { return (char *)(c->p + 1); }
static size_t out_room(dm_call_t *c) { return c->size > sizeof *c->p ? c->size - sizeof *c->p : 0; }
static uint32_t up8(size_t n)        { return (uint32_t)((n + 7) & ~(size_t)7); }

static int out_full(dm_call_t *c)
{
	c->p->flags |= DMF_BUFFER_FULL;
	return 0;
}

static int do_remove_all(dm_call_t *c)
{
	int deferred = (c->p->flags & DMF_DEFERRED) != 0, went, sent = 0;
	/* one on another: again while one goes. A pass lets go what the gone ones held. */
	do {
		went = 0;
		for (int i = 0; i < DM_MINORS; i++) {
			dm_t *d = dms[i];
			if (!d || !d->used || d->busy) continue;
			if (dm_remove(d, 0, &c->dead, &sent) == 0) went = 1;
			else if (deferred) d->deferred = 1;
		}
		dm_table_t *dead = c->dead;
		c->dead = NULL;
		mutex_unlock(&dm_lock);
		table_free(dead);
		mutex_lock(&dm_lock);
	} while (went && !fatal_signal_pending(task_current()));
	c->p->flags &= ~DMF_OUT;
	return 0;
}

static int do_list_devices(dm_call_t *c)
{
	struct dm_ioctl *p = c->p;
	int want_uuid = (p->flags & DMF_UUID) != 0;
	size_t nl = strlen(p->name), ul = strlen(p->uuid), at = 0;
	uint32_t *last_next = NULL;
	char *o = out_buf(c);
	p->flags &= ~DMF_OUT;
	const char *after = "";
	for (;;) {
		dm_t *d = NULL;                 /* the next in the order of names */
		for (int i = 0; i < DM_MINORS; i++) {
			dm_t *e = dms[i];
			if (e && e->used && strcmp(e->name, after) > 0 && (!d || strcmp(e->name, d->name) < 0)) d = e;
		}
		if (!d) break;
		after = d->name;
		if (strncmp(d->name, p->name, nl) || strncmp(d->uuid, p->uuid, ul)) continue;
		/* dev, next, name; then, aligned, the event number and what is known of the uuid */
		size_t ln = strlen(d->name) + 1, lu = want_uuid && d->uuid[0] ? strlen(d->uuid) + 1 : 0;
		size_t tail = up8(12 + ln), end = up8(tail + 8 + lu);
		if (at + end > out_room(c)) return out_full(c);
		if (last_next) *last_next = (uint32_t)(o + at - (char *)last_next + 8);
		char *e = o + at;
		memset(e, 0, end);
		uint64_t dev = (uint64_t)DM_MAJOR << 8 | (unsigned)d->minor;
		uint32_t fl = !want_uuid ? 0 : lu ? 1 : 2;
		memcpy(e, &dev, 8);
		last_next = (uint32_t *)(e + 8);
		memcpy(e + 12, d->name, ln);
		memcpy(e + tail, &d->event_nr, 4);
		memcpy(e + tail + 4, &fl, 4);
		memcpy(e + tail + 8, d->uuid, lu);
		at += end;
	}
	c->out = (uint32_t)at;
	c->whole = 1;
	return 0;
}

static int do_create(dm_call_t *c)
{
	struct dm_ioctl *p = c->p;
	int m = -1;
	if (!name_ok(p->name)) return -EINVAL;
	if (dm_by(p->name, p->uuid)) return -EBUSY;
	if (p->flags & DMF_PERSISTENT_DEV) {
		uint64_t n = (p->dev & 0xff) | ((p->dev >> 12) & 0xfff00);   /* new_encode_dev's minor */
		if (n >= DM_MINORS) return -EINVAL;
		if (dms[n] && dms[n]->used) return -EBUSY;
		m = (int)n;
	}
	for (int i = 0; i < DM_MINORS && m < 0; i++) if (!dms[i] || !dms[i]->used) m = i;
	if (m < 0) return -EBUSY;
	dm_t *d = dms[m];
	if (!d) {
		d = kmalloc(sizeof *d);
		if (!d) return -ENOMEM;
		memset(d, 0, sizeof *d);
		d->lock = (spinlock_t)SPINLOCK_INIT;
		wait_queue_init(&d->door);
		wait_queue_init(&d->idle);
		wait_queue_init(&d->events);
		d->minor = m;
		block_device_t *bd = &d->bd;
		kout_t o;
		kout_init(&o, bd->name, sizeof bd->name);
		kout_s(&o, "dm-");
		kout_u(&o, (uint64_t)m);
		bd->read = dm_read;
		bd->write = dm_write;
		bd->flush = dm_flush;
		bd->ready = dm_ready;
		bd->lower = dm_lower;
		bd->lists_lower = 1;
		bd->last_close = dm_last_close;
		bd->cache = BLOCK_CACHE_THROUGH;
		bd->stacked = 1;
		bd->can_go = 1;
		bd->no_part = 1;             /* kpartx maps a mapped disk's partitions */
		bd->attr_dir = "dm";
		bd->attrs = dm_attrs;
		bd->priv = d;
		bd->devno = DM_MAJOR << 8 | (uint32_t)m;
		dms[m] = d;
	}
	copy_str(d->name, p->name, sizeof d->name);
	copy_str(d->uuid, p->uuid, sizeof d->uuid);
	d->event_nr = 0;
	d->used = 1;
	dm_say(d, p);
	return 0;
}

static int do_remove(dm_call_t *c, dm_t *d)
{
	struct dm_ioctl *p = c->p;
	int sent = 0, r = d->busy ? -EBUSY : dm_remove(d, p->event_nr, &c->dead, &sent);
	if (r == -EBUSY && (p->flags & DMF_DEFERRED)) {
		d->deferred = 1;
		p->flags = (p->flags & ~DMF_OUT) | DMF_DEFERRED;
		return 0;
	}
	if (r) return r;
	p->flags = (p->flags & ~DMF_OUT) | (sent ? DMF_UEVENT_SENT : 0);
	return 0;
}

/* The string behind p, whole and inside its buffer; NULL if it is not */
static const char *arg_str(const struct dm_ioctl *p, uint32_t skip)
{
	uint32_t at = p->data_start;
	if (at < DM_HEAD || at > p->data_size || p->data_size - at <= skip) return NULL;
	const char *s = (const char *)p + at + skip;
	size_t room = p->data_size - at - skip;
	return strnlen(s, room) < room ? s : NULL;
}

/* A new name; or with DM_UUID_FLAG a uuid, for a device that has none */
static int do_rename(dm_call_t *c, dm_t *d)
{
	struct dm_ioctl *p = c->p;
	int uuid = (p->flags & DMF_UUID) != 0;
	const char *s = arg_str(p, 0);
	if (!s || !s[0] || strlen(s) > (size_t)(uuid ? DM_UUID_LEN : DM_NAME_LEN) - 1) return -EINVAL;
	if (uuid ? d->uuid[0] != '\0' : !name_ok(s)) return -EINVAL;
	if (dm_by(uuid ? NULL : s, uuid ? s : NULL)) return -EBUSY;
	char was[DM_NAME_LEN];
	copy_str(was, d->name, sizeof was);
	copy_str(uuid ? d->uuid : d->name, s, uuid ? sizeof d->uuid : sizeof d->name);
	dm_event(d);
	uint32_t cookie = p->event_nr;
	dm_say(d, p);
	copy_str(p->name, was, sizeof p->name);   /* the answer still goes to the old name */
	if (d->shown) { dm_uevent(d, "change", cookie); p->flags |= DMF_UEVENT_SENT; }
	return 0;
}

static int do_suspend(dm_call_t *c, dm_t *d)
{
	struct dm_ioctl *p = c->p;
	int r = busy_begin(d);
	if (r) return r;
	if (p->flags & DMF_SUSPEND) {
		r = dm_quiesce(d);
		if (!r) dm_say(d, p);
		busy_end(d);
		return r;
	}
	uint32_t cookie = p->event_nr;
	int sent = 0;
	if (d->next) {
		r = dm_quiesce(d);
		if (!r && d->live && d->bd.dirty) {
			/* what was written through the old table is made durable on its disks:
			 * a later fsync reaches only those of the new one. The table stays, as
			 * d is busy; a disk below may be suspended itself: not under dm_lock. */
			mutex_unlock(&dm_lock);
			if (table_flush(d->live) == 0) d->bd.dirty = 0;
			mutex_lock(&dm_lock);
		}
		if (!r) table_swap(d, &c->dead);
	}
	if (!r && d->suspended) {
		if (!d->live) r = -EINVAL;
		else {
			uint64_t f = spin_lock_irq(&d->lock);
			d->suspended = 0;
			spin_unlock_irq(&d->lock, f);
			wake_up(&d->door);
			dm_uevent(d, "change", cookie);
			sent = 1;
		}
	}
	if (!r) {
		p->flags &= ~DMF_UEVENT_SENT;
		dm_say(d, p);
		if (sent) p->flags |= DMF_UEVENT_SENT;
	}
	busy_end(d);
	/* its last close came while it was busy (dm_last_close) */
	if (d->deferred && !d->bd.users) dm_remove(d, 0, &c->dead, &sent);
	return r;
}

static int do_load(dm_call_t *c, dm_t *d)
{
	dm_table_t *t = NULL;
	uint32_t life = d->life;
	/* reading the table opens its disks, by path too */
	mutex_unlock(&dm_lock);
	int r = table_parse(c->p, &t);
	mutex_lock(&dm_lock);
	if (r) return r;
	if (d->life != life || !d->used) r = -ENXIO;
	if (!r) r = dm_show(d);
	if (!r) {
		/* not on itself, whatever lies between, and not too deep */
		mutex_lock(&block_stack_lock);
		r = block_stack_check(&d->bd, t->disk, (int)t->ndisks);
		if (!r) {
			uint64_t f = spin_lock_irq(&d->lock);
			dm_table_t *old = d->next;
			d->next = t;
			spin_unlock_irq(&d->lock, f);
			table_bury(&c->dead, old);
		}
		mutex_unlock(&block_stack_lock);
	}
	if (r) { table_bury(&c->dead, t); return r; }
	dm_say(d, c->p);
	return 0;
}

static int do_clear(dm_call_t *c, dm_t *d)
{
	uint64_t f = spin_lock_irq(&d->lock);
	dm_table_t *old = d->busy ? NULL : d->next;
	if (old) d->next = NULL;
	spin_unlock_irq(&d->lock, f);
	table_bury(&c->dead, old);
	dm_say(d, c->p);
	return 0;
}

static int do_deps(dm_call_t *c, dm_t *d)
{
	dm_table_t *t = c->p->flags & DMF_QUERY_INACTIVE ? d->next : d->live;
	dm_say(d, c->p);
	if (!t) return 0;
	size_t need = sizeof(struct dm_target_deps) + t->ndisks * sizeof(uint64_t);
	if (need > out_room(c)) return out_full(c);
	struct dm_target_deps *q = (struct dm_target_deps *)out_buf(c);
	q->count = t->ndisks;
	q->padding = 0;
	for (uint32_t i = 0; i < t->ndisks; i++) q->dev[i] = t->disk[i]->devno;
	c->out = (uint32_t)need;
	return 0;
}

/* Each range with its state, or with DM_STATUS_TABLE_FLAG its table line */
static int do_table_status(dm_call_t *c, dm_t *d)
{
	struct dm_ioctl *p = c->p;
	int line = (p->flags & DMF_STATUS_TABLE) != 0;
	dm_table_t *t = p->flags & DMF_QUERY_INACTIVE ? d->next : d->live;
	dm_say(d, p);
	size_t at = 0;
	for (uint32_t i = 0; t && i < t->n; i++) {
		const dm_range_t *r = &t->range[i];
		struct dm_target_spec s;
		if (out_room(c) - at < sizeof s + 1) return out_full(c);
		char *text = out_buf(c) + at + sizeof s;
		size_t room = out_room(c) - at - sizeof s;
		kout_t o;
		kout_init(&o, text, room);
		void (*say)(const dm_range_t *, kout_t *) = line ? r->kind->args : r->kind->status;
		if (say) say(r, &o);
		if (o.len + 1 >= room) return out_full(c);   /* it may have been cut */
		size_t end = up8(at + sizeof s + o.len + 1);
		if (end > out_room(c)) return out_full(c);
		memset(text + o.len, 0, end - at - sizeof s - o.len);
		memset(&s, 0, sizeof s);
		s.sector_start = r->start;
		s.length = r->len;
		s.next = (uint32_t)end;
		memcpy(s.target_type, r->kind->name, strlen(r->kind->name));
		memcpy(out_buf(c) + at, &s, sizeof s);
		at = end;
	}
	c->out = (uint32_t)at;
	return 0;
}

/* Until something happened to d since the caller's event_nr; then its status */
static int do_wait(dm_call_t *c, dm_t *d)
{
	uint32_t life = d->life, seen = c->p->event_nr;
	mutex_unlock(&dm_lock);
	int r = 0;
	uint64_t f = spin_lock_irq(&d->lock);
	while (d->life == life && d->event_nr == seen) {
		if (task_has_actionable_signal()) { r = -EINTR; break; }
		sleep_on_locked(&d->events, &d->lock, f);
		f = spin_lock_irq(&d->lock);
	}
	spin_unlock_irq(&d->lock, f);
	mutex_lock(&dm_lock);
	if (!r && d->life != life) r = -ENXIO;
	return r ? r : do_table_status(c, d);
}

/* The kinds of ranges there are; only: the one called so, or NULL for all */
static int do_versions(dm_call_t *c, const dm_kind_t *only)
{
	size_t at = 0;
	char *o = out_buf(c);
	c->p->flags &= ~DMF_OUT;
	for (int i = 0; i < DM_KINDS; i++) {
		const dm_kind_t *k = &dm_kinds[i];
		if (only && k != only) continue;
		size_t end = up8(at + sizeof(struct dm_target_versions) + strlen(k->name) + 1);
		if (end > out_room(c)) return out_full(c);
		memset(o + at, 0, end - at);
		struct dm_target_versions *v = (struct dm_target_versions *)(o + at);
		v->next = only || i == DM_KINDS - 1 ? 0 : (uint32_t)(end - at);
		memcpy(v->version, k->version, sizeof v->version);
		memcpy(v->name, k->name, strlen(k->name));
		at = end;
	}
	c->out = (uint32_t)at;
	return 0;
}

/* The kinds here take no messages; the device itself takes one. */
static int do_message(dm_call_t *c, dm_t *d)
{
	uint64_t sector;
	const char *s = arg_str(c->p, sizeof sector);
	if (!s) return -EINVAL;
	memcpy(&sector, (const char *)c->p + c->p->data_start, sizeof sector);
	if (sector || strcmp(s, "@cancel_deferred_remove")) return -EINVAL;
	d->deferred = 0;
	dm_say(d, c->p);
	return 0;
}

/* One call on c->p, a copy of the caller's; dm_lock is held. */
static int dm_do(dm_call_t *c, unsigned nr)
{
	struct dm_ioctl *p = c->p;
	switch (nr) {
	case DMC_REMOVE_ALL:     return do_remove_all(c);
	case DMC_LIST_DEVICES:   return do_list_devices(c);
	case DMC_LIST_VERSIONS:  return do_versions(c, NULL);
	case DMC_TARGET_VERSION: {
		const dm_kind_t *k = kind_named(p->name);
		return k ? do_versions(c, k) : -EINVAL;
	}
	case DMC_ARM_POLL:
		c->file->priv = (void *)(uintptr_t)__atomic_load_n(&dm_events, __ATOMIC_ACQUIRE);
		p->flags &= ~DMF_OUT;
		return 0;
	case DMC_DEV_CREATE:     return do_create(c);
	}
	int err;
	dm_t *d = dm_find(p, &err);
	if (!d) return err;
	switch (nr) {
	case DMC_DEV_REMOVE:   return do_remove(c, d);
	case DMC_DEV_RENAME:   return do_rename(c, d);
	case DMC_DEV_SUSPEND:  return do_suspend(c, d);
	case DMC_DEV_STATUS:   dm_say(d, p); return 0;
	case DMC_DEV_WAIT:     return do_wait(c, d);
	case DMC_TABLE_LOAD:   return do_load(c, d);
	case DMC_TABLE_CLEAR:  return do_clear(c, d);
	case DMC_TABLE_DEPS:   return do_deps(c, d);
	case DMC_TABLE_STATUS: return do_table_status(c, d);
	case DMC_TARGET_MSG:   return do_message(c, d);
	}
	return -ENOTTY;   /* DM_DEV_SET_GEOMETRY: nobody asks a disk for its cylinders here */
}

static int dmctl_ioctl(vfs_file_t *f, uint32_t cmd, uint64_t arg)
{
	struct dm_ioctl head;
	void *ua = (void *)(uintptr_t)arg;
	unsigned nr = cmd & 0xff;
	if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -EACCES;
	if (((cmd >> 8) & 0xff) != DM_IOCTL_TYPE) return -ENOTTY;
	if (copy_from_user(head.version, ua, sizeof head.version)) return -EFAULT;
	int bad = head.version[0] != DM_V_MAJOR || head.version[1] > DM_V_MINOR;
	const uint32_t mine[3] = { DM_V_MAJOR, DM_V_MINOR, 0 };
	if (copy_to_user(ua, mine, sizeof mine)) return -EFAULT;
	if (bad) return -EINVAL;
	if (nr == DMC_VERSION) return 0;
	if (nr > DMC_TARGET_VERSION || nr == DMC_SET_GEOMETRY) return -ENOTTY;

	if (copy_from_user(&head, ua, DM_HEAD)) return -EFAULT;
	if (head.data_size < DM_HEAD) return -EINVAL;
	if (head.data_size > 0x7fffffffu) return -EINVAL;
	if (head.data_size > DM_BUF_MAX) return -ENOMEM;
	uint32_t size = head.data_size;
	dm_call_t c = { .size = size, .file = f };
	c.p = vzalloc(size < sizeof head ? sizeof head : size);
	if (!c.p) return -ENOMEM;
	int r = copy_from_user(c.p, ua, size) ? -EFAULT : 0;
	if (!r) {
		/* what was looked at is what is worked with, whatever the caller's
		 * memory says the second time */
		c.p->data_size = size;
		memcpy(c.p->version, mine, sizeof mine);
		c.p->name[DM_NAME_LEN - 1] = '\0';
		c.p->uuid[DM_UUID_LEN - 1] = '\0';
		c.p->flags &= ~(DMF_BUFFER_FULL | DMF_UEVENT_SENT);
		r = mutex_lock_killable(&dm_lock);
		if (!r) {
			r = dm_do(&c, nr);
			mutex_unlock(&dm_lock);
		}
		table_free(c.dead);
	}
	if (!r) {
		size_t n = c.out || (c.whole && size >= sizeof *c.p) ? sizeof *c.p + c.out : DM_HEAD;
		c.p->data_size = (uint32_t)n;
		if (c.out) c.p->data_start = sizeof *c.p;
		if (copy_to_user(ua, c.p, n)) r = -EFAULT;
	}
	vfree(c.p);
	return r;
}

/* Readable once something happened to any device since the open or the last
 * DM_DEV_ARM_POLL */
static int dmctl_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)in; (void)flags;
	f->priv = (void *)(uintptr_t)__atomic_load_n(&dm_events, __ATOMIC_ACQUIRE);
	return 0;
}

static int dmctl_poll(vfs_file_t *f)
{
	return (uint32_t)(uintptr_t)f->priv != __atomic_load_n(&dm_events, __ATOMIC_ACQUIRE);
}

static int dmctl_close(vfs_file_t *f)
{
	f->priv = NULL;
	return 0;
}

static vfs_fops_t dmctl_fops = { .open = dmctl_open, .ioctl = dmctl_ioctl, .poll = dmctl_poll, .close = dmctl_close };

void dm_init(void)
{
	block_major_name(DM_MAJOR, "device-mapper");
	devfs_register_device("mapper/control", S_IFCHR | 0600, (dev_t)((10 << 8) | DM_CTL_MINOR), &dmctl_fops);
}
