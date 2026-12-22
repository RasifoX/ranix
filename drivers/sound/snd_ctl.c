/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * /dev/snd/controlC*: a card's description, its PCM devices and its control
 * elements (volumes, switches, jacks). Elements are found by number or by
 * interface, device, name and index. Programs read and write them, lock one
 * against other writers, ask how its steps read in decibels (TLV), make
 * elements of their own (ALSA's softvol), and are told of every change once
 * they have subscribed.
 */
#include <kernel/hal.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/proc.h>
#include "snd.h"

#define USER_BYTES_MAX (8u << 20)        /* what a card's program-made elements may hold */
#define TLV_USER_MAX   (128u << 10)

typedef struct ctl_event {
	struct ctl_event *next;
	uint32_t mask;
	snd_elem_id_t id;
} ctl_event_t;

typedef struct snd_ctl_file {
	struct snd_ctl_file *next;
	snd_card_t *card;
	int   subscribed;
	int32_t pid;
	ctl_event_t *first, **end;           /* told, not read yet; one per element */
	wait_queue_t wait;
} snd_ctl_file_t;

static spinlock_t ctl_ev_lock = SPINLOCK_INIT;   /* every card's list of files, and their events */

/* ---- elements ---- */

static int id_same(const snd_elem_t *e, const snd_elem_id_t *id)
{
	return e->id.iface == id->iface && e->id.device == id->device && e->id.subdevice == id->subdevice &&
	       strncmp(e->id.name, id->name, SND_ELEM_NAME) == 0;
}

snd_elem_t *snd_ctl_find(snd_card_t *c, const snd_elem_id_t *id, uint32_t *idx)
{
	for (snd_elem_t *e = c->elems; e; e = e->next) {
		uint32_t off = id->numid ? id->numid - e->id.numid : id->index - e->id.index;
		if (off >= e->count || (!id->numid && !id_same(e, id))) continue;
		*idx = off;
		return e;
	}
	return NULL;
}

snd_elem_t *snd_ctl_add(snd_card_t *c, const snd_elem_t *from)
{
	snd_elem_t *e = kmalloc(sizeof *e);
	uint32_t idx, n = from->count ? from->count : 1;
	void **owner = kmalloc(n * sizeof *owner);
	int32_t *pids = kmalloc(n * sizeof *pids);
	if (!e || !owner || !pids) goto fail;
	*e = *from;
	e->next = NULL;
	e->id.name[SND_ELEM_NAME - 1] = 0;
	e->card = c;
	e->count = n;
	e->id.numid = 0;
	e->owner = owner;
	e->owner_pid = pids;
	mutex_lock(&c->ctl_lock);
	int taken = snd_ctl_find(c, &e->id, &idx) != NULL;
	if (!taken) {
		e->id.numid = c->last_numid + 1;
		c->last_numid += n;
		c->nelems += n;
		*c->elems_end = e;
		c->elems_end = &e->next;
	}
	mutex_unlock(&c->ctl_lock);
	if (taken) goto fail;
	for (uint32_t i = 0; i < n; i++) snd_ctl_notify(c, SND_EV_ADD, e, i);
	return e;
fail:
	kfree(e);
	kfree(owner);
	kfree(pids);
	return NULL;
}

static void elem_free(snd_elem_t *e)
{
	if (e->free) e->free(e);
	kfree(e->owner);
	kfree(e->owner_pid);
	kfree(e);
}

int snd_ctl_remove(snd_card_t *c, snd_elem_t *e)
{
	snd_elem_t **at = &c->elems;
	while (*at && *at != e) at = &(*at)->next;
	if (!*at) return -ENOENT;
	*at = e->next;
	if (c->elems_end == &e->next) c->elems_end = at;
	c->nelems -= e->count;
	for (uint32_t i = 0; i < e->count; i++) snd_ctl_notify(c, SND_EV_REMOVE, e, i);
	elem_free(e);
	return 0;
}

void snd_ctl_free_all(snd_card_t *c)
{
	while (c->elems) {
		snd_elem_t *e = c->elems;
		c->elems = e->next;
		elem_free(e);
	}
	c->elems_end = &c->elems;
}

static snd_elem_id_t elem_id(const snd_elem_t *e, uint32_t idx)
{
	snd_elem_id_t id = e->id;
	id.numid += idx;
	id.index += idx;
	return id;
}

/* ---- events ---- */

/* One entry per element: a second change before the first was read adds to it */
static void file_tell(snd_ctl_file_t *f, uint32_t mask, const snd_elem_id_t *id, ctl_event_t **spare)
{
	for (ctl_event_t *v = f->first; v; v = v->next)
		if (v->id.numid == id->numid) { v->mask |= mask; return; }
	ctl_event_t *v = *spare;
	if (!v) return;
	*spare = v->next;
	v->next = NULL;
	v->mask = mask;
	v->id = *id;
	*f->end = v;
	f->end = &v->next;
}

void snd_ctl_notify(snd_card_t *c, uint32_t mask, const snd_elem_t *e, uint32_t idx)
{
	snd_elem_id_t id = elem_id(e, idx);
	ctl_event_t *spare = NULL;
	int n = 0;
	uint64_t fl = spin_lock_irq(&ctl_ev_lock);
	for (snd_ctl_file_t *f = c->ctl_files; f; f = f->next) n += f->subscribed;
	spin_unlock_irq(&ctl_ev_lock, fl);
	for (; n > 0; n--) {
		ctl_event_t *v = kmalloc(sizeof *v);
		if (!v) break;
		v->next = spare;
		spare = v;
	}
	fl = spin_lock_irq(&ctl_ev_lock);
	for (snd_ctl_file_t *f = c->ctl_files; f; f = f->next) {
		if (!f->subscribed) continue;
		file_tell(f, mask, &id, &spare);
		wake_up(&f->wait);
	}
	spin_unlock_irq(&ctl_ev_lock, fl);
	while (spare) { ctl_event_t *v = spare; spare = v->next; kfree(v); }
}

int snd_ctl_watched(snd_card_t *c)
{
	int n = 0;
	uint64_t fl = spin_lock_irq(&ctl_ev_lock);
	for (snd_ctl_file_t *f = c->ctl_files; f; f = f->next) n |= f->subscribed;
	spin_unlock_irq(&ctl_ev_lock, fl);
	return n;
}

static ctl_event_t *file_take_events(snd_ctl_file_t *f)
{
	ctl_event_t *v = f->first;
	f->first = NULL;
	f->end = &f->first;
	return v;
}

static void events_free(ctl_event_t *v)
{
	while (v) { ctl_event_t *n = v->next; kfree(v); v = n; }
}

static int ctl_subscribe(snd_ctl_file_t *f, int32_t *arg)
{
	int32_t on;
	if (copy_from_user(&on, arg, sizeof on)) return -EFAULT;
	if (on < 0) {
		on = f->subscribed;
		return copy_to_user(arg, &on, sizeof on) ? -EFAULT : 0;
	}
	uint64_t fl = spin_lock_irq(&ctl_ev_lock);
	ctl_event_t *drop = on ? NULL : file_take_events(f);
	f->subscribed = on != 0;
	spin_unlock_irq(&ctl_ev_lock, fl);
	events_free(drop);
	return 0;
}

static ssize_t ctl_read(vfs_file_t *file, void *buf, size_t len)
{
	snd_ctl_file_t *f = file->priv;
	size_t done = 0;
	if (!f->subscribed) return -EBADFD;
	if (len < sizeof(snd_ctl_event_t)) return -EINVAL;
	while (len - done >= sizeof(snd_ctl_event_t)) {
		uint64_t fl = spin_lock_irq(&ctl_ev_lock);
		ctl_event_t *v = f->first;
		if (!v) {
			if (done || f->card->gone || (file->flags & O_NONBLOCK) || task_has_actionable_signal()) {
				spin_unlock_irq(&ctl_ev_lock, fl);
				if (done) break;
				return f->card->gone ? -ENODEV : (file->flags & O_NONBLOCK) ? -EAGAIN : -EINTR;
			}
			sleep_on_locked(&f->wait, &ctl_ev_lock, fl);
			continue;
		}
		f->first = v->next;
		if (!f->first) f->end = &f->first;
		spin_unlock_irq(&ctl_ev_lock, fl);
		snd_ctl_event_t out = { .type = 0, .mask = v->mask, .id = v->id };
		kfree(v);
		if (fop_copy_to((uint8_t *)buf + done, &out, sizeof out)) return done ? (ssize_t)done : -EFAULT;
		done += sizeof out;
	}
	return (ssize_t)done;
}

static int ctl_poll(vfs_file_t *file)
{
	snd_ctl_file_t *f = file->priv;
	if (f->card->gone) return SND_POLL_ERR;
	return f->subscribed && f->first ? SND_POLL_IN : 0;
}

static wait_queue_t *ctl_poll_src(vfs_file_t *file) { return &((snd_ctl_file_t *)file->priv)->wait; }

/* ---- the element ioctls ---- */

static int ctl_card_info(snd_card_t *c, void *arg)
{
	snd_card_info_t i;
	memset(&i, 0, sizeof i);
	i.card = c->number;
	memcpy(i.id, c->id, sizeof i.id);
	memcpy(i.driver, c->driver, sizeof i.driver);
	memcpy(i.name, c->shortname, sizeof i.name);
	memcpy(i.longname, c->longname, sizeof i.longname);
	memcpy(i.mixername, c->mixername, sizeof i.mixername);
	memcpy(i.components, c->components, sizeof i.components);
	return copy_to_user(arg, &i, sizeof i) ? -EFAULT : 0;
}

static int ctl_list(snd_card_t *c, void *arg)
{
	snd_elem_list_t l;
	if (copy_from_user(&l, arg, sizeof l)) return -EFAULT;
	int r = 0;
	uint32_t at = 0;
	mutex_lock(&c->ctl_lock);
	l.count = c->nelems;
	l.used = 0;
	for (snd_elem_t *e = c->elems; e && !r && l.used < l.space; e = e->next) {
		for (uint32_t i = 0; i < e->count && l.used < l.space && !r; i++) {
			if (at++ < l.offset) continue;
			snd_elem_id_t id = elem_id(e, i);
			uint64_t to = l.pids + (uint64_t)l.used * sizeof id;
			if (copy_to_user((void *)(uintptr_t)to, &id, sizeof id)) r = -EFAULT;
			else l.used++;
		}
	}
	mutex_unlock(&c->ctl_lock);
	return r ? r : copy_to_user(arg, &l, sizeof l) ? -EFAULT : 0;
}

static int elem_fill_info(snd_ctl_file_t *f, snd_elem_t *e, uint32_t idx, snd_elem_info_t *i)
{
	uint32_t item = i->v.enumerated.item;        /* which name an enumerated one is asked for */
	memset(&i->v, 0, sizeof i->v);
	i->id = elem_id(e, idx);
	i->type = e->type;
	i->access = e->access | (!(e->access & SND_ACC_USER) && e->access & SND_ACC_TLV_READ ? SND_ACC_TLV_CALLBACK : 0);
	i->count = e->values;
	i->owner = -1;
	if (e->owner[idx]) {
		i->access |= SND_ACC_LOCK | (e->owner[idx] == f ? SND_ACC_OWNER : 0);
		i->owner = e->owner_pid[idx];
	}
	i->v.enumerated.item = item;
	if (e->info) return e->info(e, idx, i);
	switch (e->type) {
	case SND_ELEM_BOOLEAN:
		i->v.integer.max = 1;
		break;
	case SND_ELEM_INTEGER: case SND_ELEM_INTEGER64:
		i->v.integer.min = e->min;
		i->v.integer.max = e->max;
		i->v.integer.step = e->step;
		break;
	case SND_ELEM_ENUMERATED:
		i->v.enumerated.items = (uint32_t)e->max;
		if (item >= (uint64_t)e->max) item = e->max ? (uint32_t)e->max - 1 : 0;
		i->v.enumerated.item = item;
		if (e->max) strncpy(i->v.enumerated.name, e->items[item], sizeof i->v.enumerated.name - 1);
		break;
	}
	return 0;
}

static int ctl_elem_info(snd_ctl_file_t *f, void *arg)
{
	snd_card_t *c = f->card;
	snd_elem_info_t *i = kmalloc(sizeof *i);
	uint32_t idx;
	if (!i) return -ENOMEM;
	int r = copy_from_user(i, arg, sizeof *i) ? -EFAULT : 0;
	if (!r) {
		mutex_lock(&c->ctl_lock);
		snd_elem_t *e = snd_ctl_find(c, &i->id, &idx);
		r = e ? elem_fill_info(f, e, idx, i) : -ENOENT;
		mutex_unlock(&c->ctl_lock);
	}
	if (!r && copy_to_user(arg, i, sizeof *i)) r = -EFAULT;
	kfree(i);
	return r;
}

/* A driver sees only values its element has: of numbers beyond its range it gets
 * the nearest, as a program expects that turns a knob too far. An element made by
 * a program has whoever watches it at its other end: there they are refused. */
static int value_fit(const snd_elem_t *e, snd_elem_value_t *v)
{
	int64_t min = e->type == SND_ELEM_BOOLEAN ? 0 : e->min, max = e->type == SND_ELEM_BOOLEAN ? 1 : e->max;
	for (uint32_t i = 0; i < e->values && i < 128; i++) {
		if (e->type == SND_ELEM_ENUMERATED) {
			if (v->v.item[i] >= (uint64_t)e->max) return 0;
		} else if (e->type == SND_ELEM_BOOLEAN || e->type == SND_ELEM_INTEGER) {
			int64_t was = v->v.integer[i];
			v->v.integer[i] = was < min ? min : was > max ? max : was;
			if (v->v.integer[i] != was && e->access & SND_ACC_USER) return 0;
		}
	}
	return 1;
}

static int elem_access(snd_ctl_file_t *f, snd_elem_t *e, uint32_t idx, snd_elem_value_t *v, int write)
{
	if (!(e->access & (write ? SND_ACC_WRITE : SND_ACC_READ)) || !(write ? (void *)e->put : (void *)e->get)) return -EPERM;
	if (write && e->owner[idx] && e->owner[idx] != f) return -EPERM;
	if (write && !value_fit(e, v)) return -EINVAL;
	if (!write) memset(&v->v, 0, sizeof v->v);
	v->id = elem_id(e, idx);
	return write ? e->put(e, idx, v) : e->get(e, idx, v);
}

static int ctl_elem_rw(snd_ctl_file_t *f, void *arg, int write)
{
	snd_card_t *c = f->card;
	snd_elem_value_t *v = kmalloc(sizeof *v);
	uint32_t idx;
	if (!v) return -ENOMEM;
	int r = copy_from_user(v, arg, sizeof *v) ? -EFAULT : 0;
	if (!r) {
		mutex_lock(&c->ctl_lock);
		snd_elem_t *e = snd_ctl_find(c, &v->id, &idx);
		r = e ? elem_access(f, e, idx, v, write) : -ENOENT;
		if (write && r > 0) snd_ctl_notify(c, SND_EV_VALUE, e, idx);
		mutex_unlock(&c->ctl_lock);
	}
	if (r >= 0) r = copy_to_user(arg, v, sizeof *v) ? -EFAULT : 0;
	kfree(v);
	return r;
}

static int ctl_elem_lock(snd_ctl_file_t *f, void *arg, int lock)
{
	snd_card_t *c = f->card;
	snd_elem_id_t id;
	uint32_t idx;
	if (copy_from_user(&id, arg, sizeof id)) return -EFAULT;
	mutex_lock(&c->ctl_lock);
	snd_elem_t *e = snd_ctl_find(c, &id, &idx);
	int r = 0;
	if (!e) r = -ENOENT;
	else if (lock && e->owner[idx]) r = -EBUSY;
	else if (!lock && !e->owner[idx]) r = -EINVAL;
	else if (!lock && e->owner[idx] != f) r = -EPERM;
	else {
		e->owner[idx] = lock ? f : NULL;
		e->owner_pid[idx] = lock ? task_current()->tgid : 0;
	}
	mutex_unlock(&c->ctl_lock);
	return r;
}

/* ---- elements made by programs ---- */

typedef struct {
	uint32_t bytes;                      /* of one element's value */
	uint32_t tlv_bytes;
	uint32_t *tlv;
	char    *names;
	const char **name;
	uint8_t  data[];                     /* bytes for each of count */
} user_elem_t;

static uint32_t value_bytes(uint32_t type, uint32_t values)
{
	switch (type) {
	case SND_ELEM_BOOLEAN: case SND_ELEM_INTEGER: return values <= 128 ? values * 8 : 0;
	case SND_ELEM_INTEGER64:  return values <= 64 ? values * 8 : 0;
	case SND_ELEM_ENUMERATED: return values <= 128 ? values * 4 : 0;
	case SND_ELEM_BYTES:      return values <= 512 ? values : 0;
	case SND_ELEM_IEC958:     return values == 1 ? 176 : 0;
	}
	return 0;
}

static int user_get(snd_elem_t *e, uint32_t idx, snd_elem_value_t *v)
{
	user_elem_t *u = e->ptr;
	memcpy(&v->v, u->data + (size_t)idx * u->bytes, u->bytes);
	return 0;
}

static int user_put(snd_elem_t *e, uint32_t idx, const snd_elem_value_t *v)
{
	user_elem_t *u = e->ptr;
	uint8_t *at = u->data + (size_t)idx * u->bytes;
	if (memcmp(at, &v->v, u->bytes) == 0) return 0;
	memcpy(at, &v->v, u->bytes);
	return 1;
}

static void user_free(snd_elem_t *e)
{
	user_elem_t *u = e->ptr;
	if (!u) return;
	kfree(u->tlv);
	kfree(u->names);
	kfree(u->name);
	kfree(u);
}

static uint32_t user_bytes_used(snd_card_t *c)
{
	uint32_t n = 0;
	for (snd_elem_t *e = c->elems; e; e = e->next) {
		if (!(e->access & SND_ACC_USER)) continue;
		user_elem_t *u = e->ptr;
		n += u->bytes * e->count + u->tlv_bytes + (uint32_t)sizeof *u + (uint32_t)sizeof *e;
	}
	return n;
}

/* The names of an enumerated element: NUL separated text of names_length bytes */
static int user_names(user_elem_t *u, const snd_elem_info_t *i)
{
	uint32_t len = i->v.enumerated.names_length, n = i->v.enumerated.items;
	if (len > 65536 || !len || !n || n > len) return -EINVAL;
	u->names = kmalloc(len + 1);
	u->name = kmalloc(n * sizeof *u->name);
	if (!u->names || !u->name) return -ENOMEM;
	if (copy_from_user(u->names, (void *)(uintptr_t)i->v.enumerated.names_ptr, len)) return -EFAULT;
	const char *p = u->names, *end = u->names + len;
	for (uint32_t k = 0; k < n; k++) {
		size_t l = p < end ? strlen(p) : 0;
		if (l == 0 || l >= 64 || p + l >= end) return -EINVAL;
		u->name[k] = p;
		p += l + 1;
	}
	return 0;
}

static int user_make(snd_ctl_file_t *f, snd_elem_info_t *i)
{
	snd_card_t *c = f->card;
	uint32_t count = i->owner ? (uint32_t)i->owner : 1, bytes = value_bytes(i->type, i->count);
	uint32_t acc = i->access & (SND_ACC_RW | SND_ACC_INACTIVE | SND_ACC_TLV_WRITE);
	if (!i->count || !bytes || !i->id.name[0] || i->id.name[SND_ELEM_NAME - 1]) return -EINVAL;
	if (count > USER_BYTES_MAX / bytes) return -ENOMEM;
	mutex_lock(&c->ctl_lock);
	uint32_t used = user_bytes_used(c);
	mutex_unlock(&c->ctl_lock);
	if (used + bytes * count > USER_BYTES_MAX) return -ENOMEM;
	if (!(acc & SND_ACC_RW)) acc |= SND_ACC_RW;
	if (acc & SND_ACC_TLV_WRITE) acc |= SND_ACC_TLV_READ;
	user_elem_t *u = kmalloc(sizeof *u + (size_t)bytes * count);
	if (!u) return -ENOMEM;
	u->bytes = bytes;
	int r = i->type == SND_ELEM_ENUMERATED ? user_names(u, i) : 0;
	snd_elem_t e = {
		.id = i->id, .type = i->type, .access = acc | SND_ACC_USER, .values = i->count, .count = count,
		.get = user_get, .put = user_put, .free = user_free, .ptr = u,
	};
	if (i->type == SND_ELEM_ENUMERATED) {
		e.max = i->v.enumerated.items;
		e.items = u->name;
	} else {
		e.min = i->v.integer.min;
		e.max = i->v.integer.max;
		e.step = i->v.integer.step;
	}
	snd_elem_t *made = r ? NULL : snd_ctl_add(c, &e);
	if (!made) { e.ptr = u; user_free(&e); return r ? r : -EBUSY; }
	for (uint32_t k = 0; k < count; k++) {       /* locked by its maker until it says otherwise */
		made->owner[k] = f;
		made->owner_pid[k] = task_current()->tgid;
	}
	i->id = made->id;
	return 0;
}

static int user_remove(snd_ctl_file_t *f, const snd_elem_id_t *id)
{
	snd_card_t *c = f->card;
	uint32_t idx;
	mutex_lock(&c->ctl_lock);
	snd_elem_t *e = snd_ctl_find(c, id, &idx);
	int r = e ? 0 : -ENOENT;
	if (e && !(e->access & SND_ACC_USER)) r = -EINVAL;
	for (uint32_t i = 0; e && !r && i < e->count; i++)
		if (e->owner[i] && e->owner[i] != f) r = -EBUSY;
	if (!r) r = snd_ctl_remove(c, e);
	mutex_unlock(&c->ctl_lock);
	return r;
}

static int ctl_elem_add(snd_ctl_file_t *f, void *arg, int replace)
{
	snd_elem_info_t *i = kmalloc(sizeof *i);
	if (!i) return -ENOMEM;
	int r = copy_from_user(i, arg, sizeof *i) ? -EFAULT : 0;
	if (!r && replace) r = user_remove(f, &i->id);
	if (r == -ENOENT) r = 0;                     /* nothing to replace: just add */
	if (!r) r = user_make(f, i);
	if (!r && copy_to_user(arg, i, sizeof *i)) r = -EFAULT;
	kfree(i);
	return r;
}

/* ---- TLV ---- */

static int tlv_read(snd_elem_t *e, uint8_t *to, uint32_t room)
{
	const uint32_t *t = e->tlv;
	if (e->access & SND_ACC_USER) t = ((user_elem_t *)e->ptr)->tlv;
	if (e->tlv_read) {
		uint32_t *buf = room > 65536 ? NULL : kmalloc(room ? room : 4);
		if (!buf) return -ENOMEM;
		int n = e->tlv_read(e, buf, room);
		if (n > 0 && copy_to_user(to, buf, (size_t)n)) n = -EFAULT;
		kfree(buf);
		return n < 0 ? n : 0;
	}
	if (!t) return -ENXIO;
	uint32_t n = t[1] + 8;
	if (e->access & SND_ACC_USER) n = ((user_elem_t *)e->ptr)->tlv_bytes;
	if (n > room) return (e->access & SND_ACC_USER) ? -ENOSPC : -ENOMEM;
	return copy_to_user(to, t, n) ? -EFAULT : 0;
}

static int tlv_write(snd_elem_t *e, const uint8_t *from, uint32_t len)
{
	user_elem_t *u = e->ptr;
	if (!(e->access & SND_ACC_USER)) return -ENXIO;
	if (len > TLV_USER_MAX) return -EINVAL;
	uint32_t *t = kmalloc(len ? len : 4);
	if (!t) return -ENOMEM;
	if (copy_from_user(t, from, len)) { kfree(t); return -EFAULT; }
	int same = u->tlv && u->tlv_bytes == len && memcmp(u->tlv, t, len) == 0;
	kfree(u->tlv);
	u->tlv = t;
	u->tlv_bytes = len;
	return !same;
}

static int ctl_tlv(snd_ctl_file_t *f, uint8_t *arg, uint32_t need, int write)
{
	snd_card_t *c = f->card;
	snd_ctl_tlv_t h;
	uint32_t idx;
	if (copy_from_user(&h, arg, sizeof h)) return -EFAULT;
	if (h.length < 8 || !h.numid) return -EINVAL;
	snd_elem_id_t id = { .numid = h.numid };
	mutex_lock(&c->ctl_lock);
	snd_elem_t *e = snd_ctl_find(c, &id, &idx);
	int r;
	if (!e) r = -ENOENT;
	else if (!(e->access & need)) r = -ENXIO;
	else if (write && e->owner[idx] && e->owner[idx] != f) r = -EPERM;
	else if (write) r = tlv_write(e, arg + sizeof h, h.length);
	else r = tlv_read(e, arg + sizeof h, h.length);
	if (write && r > 0) snd_ctl_notify(c, SND_EV_TLV, e, idx);
	mutex_unlock(&c->ctl_lock);
	return r;                                    /* 1: written, and it was not the same */
}

/* ---- PCM devices, seen from the control node ---- */

static int ctl_pcm_next(snd_card_t *c, int32_t *arg)
{
	int32_t d, next = -1;
	if (copy_from_user(&d, arg, sizeof d)) return -EFAULT;
	mutex_lock(&snd_reg_lock);
	for (snd_pcm_t *p = c->pcms; p; p = p->next)
		if (p->device > (d < 0 ? -1 : d) && (next < 0 || p->device < next)) next = p->device;
	mutex_unlock(&snd_reg_lock);
	return copy_to_user(arg, &next, sizeof next) ? -EFAULT : 0;
}

static int ctl_pcm_info(snd_card_t *c, void *arg)
{
	snd_pcm_info_t i;
	if (copy_from_user(&i, arg, sizeof i)) return -EFAULT;
	if (i.stream != SND_PLAYBACK && i.stream != SND_CAPTURE) return -EINVAL;
	mutex_lock(&snd_reg_lock);
	snd_pcm_t *p = c->pcms;
	while (p && p->device != (int)i.device) p = p->next;
	int r = p ? snd_pcm_fill_info(p, &i) : -ENXIO;
	mutex_unlock(&snd_reg_lock);
	return r ? r : copy_to_user(arg, &i, sizeof i) ? -EFAULT : 0;
}

/* ---- the file ---- */

static int ctl_open(vfs_inode_t *in, vfs_file_t *file, int flags)
{
	(void)flags;
	snd_ctl_file_t *f = kmalloc(sizeof *f);
	if (!f) return -ENOMEM;
	mutex_lock(&snd_reg_lock);
	snd_node_t *n = snd_node_of(in->rdev);
	snd_card_t *c = n ? n->card : NULL;
	int r = c ? snd_card_get(c) : -ENODEV;
	mutex_unlock(&snd_reg_lock);
	if (r) { kfree(f); return r; }
	f->card = c;
	f->end = &f->first;
	f->pid = task_current()->tgid;
	wait_queue_init(&f->wait);
	uint64_t fl = spin_lock_irq(&ctl_ev_lock);
	f->next = c->ctl_files;
	c->ctl_files = f;
	spin_unlock_irq(&ctl_ev_lock, fl);
	file->priv = f;
	return 0;
}

static int ctl_close(vfs_file_t *file)
{
	snd_ctl_file_t *f = file->priv;
	snd_card_t *c = f->card;
	mutex_lock(&c->ctl_lock);
	for (snd_elem_t *e = c->elems; e; e = e->next)
		for (uint32_t i = 0; i < e->count; i++)
			if (e->owner[i] == f) { e->owner[i] = NULL; e->owner_pid[i] = 0; }
	mutex_unlock(&c->ctl_lock);
	uint64_t fl = spin_lock_irq(&ctl_ev_lock);
	snd_ctl_file_t **at = &c->ctl_files;
	while (*at && *at != f) at = &(*at)->next;
	if (*at) *at = f->next;
	ctl_event_t *v = file_take_events(f);
	spin_unlock_irq(&ctl_ev_lock, fl);
	events_free(v);
	kfree(f);
	snd_card_put(c);
	return 0;
}

static int put_int(void *arg, int32_t v) { return copy_to_user(arg, &v, sizeof v) ? -EFAULT : 0; }

static int ctl_ioctl(vfs_file_t *file, uint32_t cmd, uint64_t uarg)
{
	snd_ctl_file_t *f = file->priv;
	snd_card_t *c = f->card;
	void *arg = (void *)(uintptr_t)uarg;
	if (c->gone) return -ENODEV;
	switch (cmd) {
	case SNDCTL_PVERSION:     return put_int(arg, SND_CTL_VERSION);
	case SNDCTL_CARD_INFO:    return ctl_card_info(c, arg);
	case SNDCTL_ELEM_LIST:    return ctl_list(c, arg);
	case SNDCTL_ELEM_INFO:    return ctl_elem_info(f, arg);
	case SNDCTL_ELEM_READ:    return ctl_elem_rw(f, arg, 0);
	case SNDCTL_ELEM_WRITE:   return ctl_elem_rw(f, arg, 1);
	case SNDCTL_ELEM_LOCK:    return ctl_elem_lock(f, arg, 1);
	case SNDCTL_ELEM_UNLOCK:  return ctl_elem_lock(f, arg, 0);
	case SNDCTL_ELEM_ADD:     return ctl_elem_add(f, arg, 0);
	case SNDCTL_ELEM_REPLACE: return ctl_elem_add(f, arg, 1);
	case SNDCTL_ELEM_REMOVE: {
		snd_elem_id_t id;
		return copy_from_user(&id, arg, sizeof id) ? -EFAULT : user_remove(f, &id);
	}
	case SNDCTL_SUBSCRIBE:    return ctl_subscribe(f, arg);
	case SNDCTL_TLV_READ:     return ctl_tlv(f, arg, SND_ACC_TLV_READ, 0);
	case SNDCTL_TLV_WRITE:    return ctl_tlv(f, arg, SND_ACC_TLV_WRITE, 1);
	case SNDCTL_TLV_COMMAND:  return ctl_tlv(f, arg, SND_ACC_TLV_COMMAND, 1);
	case SNDCTL_PCM_NEXT:     return ctl_pcm_next(c, arg);
	case SNDCTL_PCM_INFO:     return ctl_pcm_info(c, arg);
	case SNDCTL_PCM_PREFER:   return 0;          /* opens take the first free one */
	case SNDCTL_HWDEP_NEXT: case SNDCTL_RAWMIDI_NEXT: return put_int(arg, -1);
	case SNDCTL_POWER:        return -ENOPROTOOPT;
	case SNDCTL_POWER_STATE:  return put_int(arg, 0);
	}
	return -ENOTTY;
}

/* The card's device left: whoever waits for events is told */
void snd_ctl_gone(snd_card_t *c)
{
	uint64_t fl = spin_lock_irq(&ctl_ev_lock);
	for (snd_ctl_file_t *f = c->ctl_files; f; f = f->next) {
		wake_up(&f->wait);
	}
	spin_unlock_irq(&ctl_ev_lock, fl);
}

vfs_fops_t snd_ctl_fops = {
	.open = ctl_open, .close = ctl_close, .read = ctl_read, .poll = ctl_poll, .poll_src = ctl_poll_src, .ioctl = ctl_ioctl,
};
