/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Power supplies: what drivers tell of the mains adapter and the battery, each a
 * device of class power_supply (kernel/device.c): a directory, its links, "add",
 * "change" and "remove" events. The text of the files is kernel/lib/ps_format.c.
 * The class is empty on a machine whose driver has read nothing: no supply is ever
 * invented, and one the driver says is gone (a battery taken out) leaves, as on
 * Linux. The files are those a supply of its kind has; a value not known now reads
 * ENODATA. Doors: none, every value is read-only and world-readable. */
#include <kernel/device.h>
#include <kernel/list.h>
#include <kernel/power_supply.h>
#include <kernel/hal.h>
#include <kernel/sync.h>
#include <kernel/errno.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>

#define PS_MAX 4

typedef struct {
	device_t d;
	ps_t     p;                             /* under ps_lock */
	const dev_attr_t *groups[2];
} supply_t;

static supply_t *table[PS_MAX];                 /* changed with both locks held, read with one */
static mutex_t   list_lock = MUTEX_INIT;        /* one driver at a time adds, changes, removes */
static spinlock_t ps_lock = SPINLOCK_INIT;

static ps_t values(supply_t *s)
{
	uint64_t f = spin_lock_irq(&ps_lock);
	ps_t p = s->p;
	spin_unlock_irq(&ps_lock, f);
	return p;
}

static int show(device_t *d, const dev_attr_t *a, char *buf, int cap)
{
	ps_t p = values(holder_of(d, supply_t, d));
	int n = ps_attr_format(&p, a->name, buf, (size_t)cap);
	return n < 0 ? -ENODATA : n;
}

static int uevent(device_t *d, char *env, int cap)
{
	ps_t p = values(holder_of(d, supply_t, d));
	int n = ps_attr_format(&p, "uevent", env, (size_t)cap);
	return n < 0 ? 0 : n;
}

static void release(device_t *d) { kfree(holder_of(d, supply_t, d)); }

#define A(n) { .name = n, .mode = 0444, .show = show }
static const dev_attr_t mains[] = { A("type"), A("online"), { .name = NULL } };
#define BATTERY(unit) { A("type"), A("present"), A("status"), A("capacity"), A("capacity_level"), A("technology"), \
	A(unit "_now"), A(unit "_full"), A(unit "_full_design"), A("voltage_now"), A("current_now"), { .name = NULL } }
static const dev_attr_t by_charge[] = BATTERY("charge"), by_energy[] = BATTERY("energy");

static const dev_attr_t *files_of(const ps_t *p)
{
	return p->type != PS_BATTERY ? mains : p->energy ? by_energy : by_charge;
}

/* list_lock held */
static int find(const char *name)
{
	for (int i = 0; i < PS_MAX; i++)
		if (table[i] && !strncmp(table[i]->p.name, name, sizeof(table[i]->p.name) - 1)) return i;
	return -1;
}

static void put_in(int i, supply_t *s)
{
	uint64_t f = spin_lock_irq(&ps_lock);
	table[i] = s;
	spin_unlock_irq(&ps_lock, f);
}

static void drop(int i)
{
	supply_t *s = table[i];
	put_in(i, NULL);
	device_del(&s->d);
	device_put(&s->d);
}

static void add(const ps_t *p)
{
	int i = 0;
	while (i < PS_MAX && table[i]) i++;
	supply_t *s = i < PS_MAX ? kmalloc(sizeof(*s)) : NULL;
	if (!s) return;
	memset(s, 0, sizeof(*s));
	s->p = *p;
	s->p.name[sizeof(s->p.name) - 1] = 0;
	memcpy(s->d.name, s->p.name, sizeof(s->p.name));
	s->d.cls = "power_supply";
	s->d.groups = s->groups;
	s->groups[0] = files_of(p);
	s->d.uevent = uevent;
	s->d.release = release;
	device_init(&s->d);
	if (device_add(&s->d)) { device_put(&s->d); return; }
	put_in(i, s);
}

/* what a desktop shows changed: the charge itself moves with every reading */
static int is_news(const ps_t *a, const ps_t *b)
{
	return a->online != b->online || a->present != b->present || a->status != b->status ||
	       a->capacity != b->capacity || a->capacity_level_critical != b->capacity_level_critical;
}

void power_supply_set(const ps_t *p)
{
	if (!p->name[0]) return;
	mutex_lock(&list_lock);
	int i = find(p->name);
	/* another kind of battery in the bay; one of which nothing is known has no kind */
	int told = p->type != PS_BATTERY || p->now != PS_UNSET || p->full != PS_UNSET || p->design != PS_UNSET;
	if (i >= 0 && (p->type != table[i]->p.type || (told && files_of(p) != table[i]->groups[0]))) { drop(i); i = -1; }
	if (i < 0) add(p);
	else {
		supply_t *s = table[i];
		int news = is_news(&s->p, p);
		uint64_t f = spin_lock_irq(&ps_lock);
		s->p = *p;
		s->p.name[sizeof(s->p.name) - 1] = 0;
		spin_unlock_irq(&ps_lock, f);
		if (news) device_uevent(&s->d, "change", NULL);
	}
	mutex_unlock(&list_lock);
}

void power_supply_remove(const char *name)
{
	mutex_lock(&list_lock);
	int i = find(name);
	if (i >= 0) drop(i);
	mutex_unlock(&list_lock);
}

int power_supply_get(int idx, ps_t *out)
{
	int r = -1;
	uint64_t f = spin_lock_irq(&ps_lock);
	for (int i = 0; i < PS_MAX && r; i++)
		if (table[i] && idx-- == 0) { *out = table[i]->p; r = 0; }
	spin_unlock_irq(&ps_lock, f);
	return r;
}

/* the class is there before, and without, a supply */
void power_supply_init(void) { sysnode_dir("/class/power_supply"); }

/* The lid: -1 unknown, 0 closed, 1 open (/sys/kernel/lid). Set by the board driver. */
static volatile int lid_state = -1;
void power_lid_set(int open) { lid_state = open; }
int  power_lid_get(void) { return lid_state; }
