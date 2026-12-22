/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Sound cards and their /dev/snd nodes.
 *
 * A card is made by its driver, filled with PCM devices and controls and then
 * registered, which puts its nodes in /dev/snd and tells udev: the PCM devices
 * first and the control node last, so a program that waits for the control node
 * finds the rest there. Who may use sound is for the system to say: its device
 * manager's "sound" rule names the audio group, whatever number that has there.
 *
 * A card whose device is unplugged leaves at once for new opens; its memory
 * goes with the last file still open on it. The number is free again right
 * away, so a device plugged in again is the card it was.
 */
#include <kernel/fs/devfs.h>
#include <kernel/kprintf.h>
#include <kernel/lib/kfmt.h>
#include <kernel/list.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/proc.h>
#include <kernel/sleep.h>
#include "snd.h"

#define MINOR_SEQ     1
#define MINOR_FIRST   2          /* the first of the ones given out in turn */
#define MINORS        256

mutex_t    snd_reg_lock = MUTEX_INIT;
spinlock_t snd_lock = SPINLOCK_INIT;

static snd_node_t *by_minor[MINORS];
static snd_card_t *cards[SND_CARDS];

/* ---- nodes ---- */

static int pcm_class_show(device_t *d, const dev_attr_t *a, char *buf, int cap)
{
	(void)d;
	(void)a;
	return ksnprintf(buf, (size_t)cap, "generic\n");
}

static const dev_attr_t pcm_attrs[] = {
	{ .name = "pcm_class", .mode = 0444, .show = pcm_class_show },
	{ .name = NULL },
};
static const dev_attr_t *const pcm_groups[] = { pcm_attrs, NULL };

/* The device manager's sound rule names the group. Until it has, and where there is
 * none, it is the system's audio group. */
void snd_node_owner(device_t *d)
{
	d->devmode = 0660;
	d->devgid = DEVFS_GID_AUDIO;
}

static void node_release(device_t *d)
{
	kfree(holder_of(d, snd_node_t, dev));
}

snd_node_t *snd_node_add(struct snd_card *card, const char *name, int kind, int minor, int dir,
                         void *obj, vfs_fops_t *fops)
{
	for (int m = MINOR_FIRST; minor < 0 && m < MINORS; m++)
		if (!by_minor[m] && m != MINOR_SEQ && m != SND_MINOR_TIMER) minor = m;
	snd_node_t *n = minor < 0 || by_minor[minor] ? NULL : kmalloc(sizeof *n);
	if (!n) return NULL;
	device_init(&n->dev);
	ksnprintf(n->dev.name, sizeof n->dev.name, "%s", name);
	ksnprintf(n->path, sizeof n->path, "snd/%s", name);
	n->minor = minor;
	n->kind = kind;
	n->dir = dir;
	n->card = card;
	n->obj = obj;
	n->dev.parent = card ? &card->dev : NULL;
	n->dev.cls = "sound";
	n->dev.type = kind == SND_NODE_PCM ? "pcm" : NULL;
	n->dev.groups = kind == SND_NODE_PCM ? pcm_groups : NULL;
	n->dev.devt = device_mkdev(SND_MAJOR, (unsigned)minor);
	n->dev.devt_valid = 1;
	n->dev.devname = n->path;
	snd_node_owner(&n->dev);
	n->dev.fops = fops;
	n->dev.release = node_release;
	by_minor[minor] = n;
	if (device_add(&n->dev) == 0) return n;
	by_minor[minor] = NULL;
	device_put(&n->dev);
	return NULL;
}

void snd_node_del(snd_node_t *n)
{
	if (!n) return;
	by_minor[n->minor] = NULL;
	device_del(&n->dev);
	device_put(&n->dev);
}

snd_node_t *snd_node_of(dev_t rdev)
{
	unsigned m = device_minor((uint32_t)rdev);
	return device_major((uint32_t)rdev) == SND_MAJOR && m < MINORS ? by_minor[m] : NULL;
}

snd_node_t *snd_node_from(int minor)
{
	for (; minor < MINORS; minor++)
		if (by_minor[minor]) return by_minor[minor];
	return NULL;
}

/* ---- cards ---- */

snd_card_t *snd_card_at(int number)
{
	return number >= 0 && number < SND_CARDS && cards[number] && cards[number]->registered ? cards[number] : NULL;
}

static int alnum(char ch)
{
	return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

static int id_taken(const char *id)
{
	for (int i = 0; i < SND_CARDS; i++)
		if (cards[i] && cards[i]->registered && strcmp(cards[i]->id, id) == 0) return 1;
	return 0;
}

static int id_show(device_t *d, const dev_attr_t *a, char *buf, int cap)
{
	(void)a;
	mutex_lock(&snd_reg_lock);
	int n = ksnprintf(buf, (size_t)cap, "%s\n", holder_of(d, snd_card_t, dev)->id);
	mutex_unlock(&snd_reg_lock);
	return n;
}

/* a udev rule may name a card (ATTR{id}="desk") */
static int id_store(device_t *d, const dev_attr_t *a, const char *buf, int len)
{
	(void)a;
	snd_card_t *c = holder_of(d, snd_card_t, dev);
	char id[sizeof c->id];
	int n = 0;
	for (; n < len && n < (int)sizeof id - 1; n++) {
		if (!alnum(buf[n]) && buf[n] != '_' && buf[n] != '-') return -EINVAL;
		id[n] = buf[n];
	}
	id[n] = 0;
	mutex_lock(&snd_reg_lock);
	int same = strcmp(id, c->id) == 0, r = !same && id_taken(id) ? -EEXIST : 0;
	if (r == 0) strcpy(c->id, id);
	mutex_unlock(&snd_reg_lock);
	return r;
}

static int number_show(device_t *d, const dev_attr_t *a, char *buf, int cap)
{
	(void)a;
	return ksnprintf(buf, (size_t)cap, "%d\n", holder_of(d, snd_card_t, dev)->number);
}

static const dev_attr_t card_attrs[] = {
	{ .name = "id", .mode = 0644, .show = id_show, .store = id_store },
	{ .name = "number", .mode = 0444, .show = number_show },
	{ .name = NULL },
};
static const dev_attr_t *const card_groups[] = { card_attrs, NULL };

static void card_release(device_t *d);

snd_card_t *snd_card_new(const char *id, const char *driver, device_t *parent, const char *base)
{
	snd_card_t *c = kmalloc(sizeof *c);
	if (!c) return NULL;
	c->elems_end = &c->elems;
	if (id) strncpy(c->id, id, sizeof c->id - 1);
	c->module = "snd";
	strncpy(c->driver, driver, sizeof c->driver - 1);
	device_init(&c->dev);
	c->dev.parent = parent;
	if (base) {
		strncpy(c->base, base, sizeof c->base - 1);
		c->dev.base = c->base;
	}
	c->dev.cls = "sound";
	c->dev.groups = card_groups;
	c->dev.release = card_release;
	mutex_lock(&snd_reg_lock);
	c->number = -1;
	for (int i = 0; i < SND_CARDS && c->number < 0; i++)
		if (!cards[i]) { cards[i] = c; c->number = i; }
	mutex_unlock(&snd_reg_lock);
	if (c->number < 0) { kfree(c); return NULL; }
	ksnprintf(c->dev.name, sizeof c->dev.name, "card%d", c->number);
	return c;
}

/* The card's short name for programs and config files (hw:Intel): the driver's
 * wish, or the last word of the card's name; letters and digits, not starting
 * with a digit; _1, _2... after one that is there already. */
static void card_set_id(snd_card_t *c)
{
	char want[sizeof c->id], id[sizeof c->id];
	const char *from = c->id;
	if (!from[0]) {
		from = c->shortname;
		for (const char *p = c->shortname; *p; p++)
			if (*p == ' ' && alnum(p[1])) from = p + 1;
	}
	size_t n = 0;
	for (; *from && n + 1 < sizeof want; from++) {
		if (!alnum(*from)) continue;
		if (n == 0 && *from >= '0' && *from <= '9') want[n++] = 'D';
		if (n + 1 < sizeof want) want[n++] = *from;
	}
	want[n] = 0;
	if (!n) strcpy(want, "Default");
	strcpy(id, want);
	for (int k = 1; id_taken(id); k++) {
		char tail[12];
		int n = ksnprintf(tail, sizeof tail, "_%d", k);
		ksnprintf(id, sizeof id, "%.*s%s", (int)sizeof id - 1 - n, want, tail);
	}
	strcpy(c->id, id);
}

static void card_nodes(snd_card_t *c)
{
	char name[24];
	for (snd_pcm_t *p = c->pcms; p; p = p->next)
		for (int d = 0; d < 2; d++) {
			if (!p->nsubs[d]) continue;
			ksnprintf(name, sizeof name, "pcmC%dD%d%c", c->number, p->device, d == SND_CAPTURE ? 'c' : 'p');
			p->node[d] = snd_node_add(c, name, SND_NODE_PCM, -1, d, p, &snd_pcm_fops);
		}
	ksnprintf(name, sizeof name, "controlC%d", c->number);
	c->ctl_node = snd_node_add(c, name, SND_NODE_CONTROL, -1, 0, c, &snd_ctl_fops);
}

/* A sleep stops every stream before the drivers let go of their hardware: they
 * register before their first card does this, and go after it. */
static int core_suspend(int kind)
{
	(void)kind;
	snd_pcm_hold(1);
	mutex_lock(&snd_reg_lock);
	for (int i = 0; i < SND_CARDS; i++)
		for (snd_pcm_t *p = cards[i] ? cards[i]->pcms : NULL; p; p = p->next) snd_pcm_suspend(p);
	mutex_unlock(&snd_reg_lock);
	return 0;
}

static void core_resume(int kind)
{
	(void)kind;
	snd_pcm_hold(0);
}

static pm_ops_t core_pm = { .name = "sound", .suspend = core_suspend, .resume = core_resume };

int snd_card_register(snd_card_t *c)
{
	static int known;
	mutex_lock(&snd_reg_lock);
	if (!known) pm_register(&core_pm);
	known = 1;
	snd_timer_init();
	card_set_id(c);
	c->registered = 1;
	int r = device_add(&c->dev);
	if (r == 0) snd_oss_register(c);
	if (r == 0) card_nodes(c);
	if (r == 0 && !c->ctl_node) r = -ENOMEM;
	snd_level_init();
	mutex_unlock(&snd_reg_lock);
	if (r == 0) kprintf(KERN_INFO "sound: card %d [%s]: %s\n", c->number, c->id, c->longname);
	return r;
}

void snd_card_proc(snd_card_t *c, const char *name, void (*show)(kout_t *, void *), void *priv)
{
	snd_proc_file_t *f = kmalloc(sizeof *f), **at = &c->proc;
	if (!f) return;
	strncpy(f->name, name, sizeof f->name - 1);
	f->show = show;
	f->priv = priv;
	while (*at) at = &(*at)->next;
	*at = f;
}

/* the last reference went */
static void card_release(device_t *d)
{
	snd_card_t *c = holder_of(d, snd_card_t, dev);
	while (c->pcms) {
		snd_pcm_t *p = c->pcms;
		c->pcms = p->next;
		snd_pcm_free(p);
	}
	snd_ctl_free_all(c);
	while (c->proc) {
		snd_proc_file_t *f = c->proc;
		c->proc = f->next;
		kfree(f);
	}
	if (c->release) c->release(c);
	kfree(c);
}

int snd_card_get(snd_card_t *c)
{
	if (c->gone) return -ENODEV;
	device_get(&c->dev);
	return 0;
}

void snd_card_put(snd_card_t *c)
{
	device_put(&c->dev);
}

void snd_card_gone(snd_card_t *c)
{
	mutex_lock(&snd_reg_lock);
	c->gone = 1;
	snd_oss_gone(c);
	snd_ctl_gone(c);
	snd_node_del(c->ctl_node);
	c->ctl_node = NULL;
	for (snd_pcm_t *p = c->pcms; p; p = p->next) {
		snd_pcm_gone(p);
		for (int d = 0; d < 2; d++) {
			snd_node_del(p->node[d]);
			p->node[d] = NULL;
		}
	}
	device_del(&c->dev);
	if (cards[c->number] == c) cards[c->number] = NULL;
	mutex_unlock(&snd_reg_lock);
	if (c->registered) kprintf(KERN_INFO "sound: card %d [%s] is gone\n", c->number, c->id);
	snd_card_put(c);
}
