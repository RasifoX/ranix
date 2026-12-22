/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * /proc/asound: what cards there are and what their streams do, in the words
 * and the places Linux has them (alsa-info, users and bug reports read it).
 *
 *   cards devices hwdep modules pcm timers version
 *   ID -> cardN      cardN/id  cardN/pcmMp/info  cardN/pcmMp/subK/{info,
 *                    hw_params,sw_params,status}  and the driver's own (codec#0)
 *
 * Nothing here holds a card. A directory or file remembers which one it is
 * about by number and looks it up at each use under snd_reg_lock; a file's text
 * is made whole at the first read, so it is one moment's.
 */
#include <kernel/hal.h>
#include <kernel/ksyms.h>
#include <kernel/lib/kfmt.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/sound.h>
#include <kernel/time.h>
#include "snd.h"

#define TEXT_FIRST 4096
#define TEXT_MAX   (256u << 10)
#define NSEC       1000000000ull

enum { P_ROOT, P_CARD, P_PCM, P_SUB,                                    /* directories */
       P_LINK,                                                          /* ID -> cardN */
       P_CARDS, P_DEVICES, P_HWDEP, P_MODULES, P_PCMS, P_TIMERS, P_VERSION,
       P_ID, P_PCM_INFO, P_SUB_INFO, P_HW, P_SW, P_STATUS, P_PREALLOC, P_PREALLOC_MAX, P_DRIVER };

typedef struct {
	uint8_t  what, card, dir;
	uint16_t dev, sub;
	char     name[24];
} place_t;

static const struct { const char *name; int what; } root_files[] = {
	{ "cards", P_CARDS }, { "devices", P_DEVICES }, { "hwdep", P_HWDEP }, { "modules", P_MODULES },
	{ "pcm", P_PCMS }, { "timers", P_TIMERS }, { "version", P_VERSION },
};
static const struct { const char *name; int what; } sub_files[] = {
	{ "info", P_SUB_INFO }, { "hw_params", P_HW }, { "sw_params", P_SW }, { "status", P_STATUS },
	{ "prealloc", P_PREALLOC }, { "prealloc_max", P_PREALLOC_MAX },
};
#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

static vfs_iops_t place_iops;
static vfs_fops_t dir_fops, text_fops;

/* ---- what is where; snd_reg_lock held ---- */

static snd_pcm_t *pcm_at(const place_t *p)
{
	snd_card_t *c = snd_card_at(p->card);
	for (snd_pcm_t *m = c ? c->pcms : NULL; m; m = m->next)
		if (m->device == p->dev) return m->nsubs[p->dir] > p->sub ? m : NULL;
	return NULL;
}

static snd_sub_t *sub_at(const place_t *p)
{
	snd_pcm_t *m = pcm_at(p);
	return m ? &m->subs[p->dir][p->sub] : NULL;
}

static void put_name(place_t *o, int what, const char *name)
{
	o->what = (uint8_t)what;
	ksnprintf(o->name, sizeof o->name, "%s", name);
}

static int root_entry(int i, place_t *o)
{
	if (i < COUNT(root_files)) { put_name(o, root_files[i].what, root_files[i].name); return 1; }
	i -= COUNT(root_files);
	for (int k = 0; k < SND_CARDS * 2; k++) {
		snd_card_t *c = snd_card_at(k / 2);
		if (!c || i-- > 0) continue;
		o->card = (uint8_t)c->number;
		put_name(o, k % 2 ? P_LINK : P_CARD, k % 2 ? c->id : c->dev.name);
		return 1;
	}
	return 0;
}

static int card_entry(int i, place_t *o)
{
	snd_card_t *c = snd_card_at(o->card);
	if (!c) return 0;
	if (i-- == 0) { put_name(o, P_ID, "id"); return 1; }
	for (snd_pcm_t *m = c->pcms; m; m = m->next)
		for (int d = 0; d < 2; d++) {
			if (!m->nsubs[d] || i-- > 0) continue;
			o->what = P_PCM;
			o->dev = (uint16_t)m->device;
			o->dir = (uint8_t)d;
			ksnprintf(o->name, sizeof o->name, "pcm%d%c", m->device, d == SND_CAPTURE ? 'c' : 'p');
			return 1;
		}
	for (snd_proc_file_t *f = c->proc; f; f = f->next)
		if (i-- == 0) { put_name(o, P_DRIVER, f->name); return 1; }
	return 0;
}

/* The i-th thing in the directory dir */
static int entry(const place_t *dir, int i, place_t *o)
{
	*o = *dir;
	switch (dir->what) {
	case P_ROOT: return root_entry(i, o);
	case P_CARD: return card_entry(i, o);
	case P_PCM: {
		if (i == 0) { put_name(o, P_PCM_INFO, "info"); return 1; }
		o->sub = (uint16_t)(i - 1);
		if (!pcm_at(o)) return 0;
		o->what = P_SUB;
		ksnprintf(o->name, sizeof o->name, "sub%d", i - 1);
		return 1;
	}
	case P_SUB:
		if (i >= COUNT(sub_files)) return 0;
		put_name(o, sub_files[i].what, sub_files[i].name);
		return 1;
	}
	return 0;
}

static mode_t place_mode(const place_t *p)
{
	return p->what <= P_SUB ? S_IFDIR | 0555 : p->what == P_LINK ? S_IFLNK | 0777 : S_IFREG | 0444;
}

/* the same place has the same number; a card's number, stream and file fit */
static uint64_t place_ino(const place_t *p)
{
	uint64_t h = 14695981039346656037ull;
	if (p->what == P_ROOT) return SND_PROC_INO;
	const uint8_t key[] = { p->what, p->card, p->dir, (uint8_t)p->dev, (uint8_t)p->sub };
	for (size_t i = 0; i < sizeof key; i++) h = (h ^ key[i]) * 1099511628211ull;
	for (const char *n = p->what == P_DRIVER ? p->name : ""; *n; n++) h = (h ^ (uint8_t)*n) * 1099511628211ull;
	return SND_PROC_INO | (h & 0xffffff);
}

static vfs_inode_t *place_inode(const place_t *p)
{
	vfs_inode_t *in = kmalloc(sizeof *in);
	place_t *own = kmalloc(sizeof *own);
	if (!in || !own) { kfree(in); kfree(own); return NULL; }
	*own = *p;
	in->ino = place_ino(p);
	in->mode = place_mode(p);
	in->nlink = p->what <= P_SUB ? 2 : 1;
	in->refcount = 1;
	in->priv = own;
	in->iops = &place_iops;
	in->fops = p->what <= P_SUB ? &dir_fops : p->what == P_LINK ? NULL : &text_fops;
	in->no_cache = 1;                        /* cards come and go */
	return in;
}

static vfs_inode_t *place_lookup(vfs_inode_t *dir, const char *name)
{
	place_t p;
	int found = 0;
	mutex_lock(&snd_reg_lock);
	for (int i = 0; !found && entry(dir->priv, i, &p); i++) found = strcmp(p.name, name) == 0;
	mutex_unlock(&snd_reg_lock);
	return found ? place_inode(&p) : NULL;
}

static int place_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	place_t p;
	mutex_lock(&snd_reg_lock);
	int r = entry(dir->priv, (int)idx, &p);
	mutex_unlock(&snd_reg_lock);
	if (!r) return -1;
	out->ino = place_ino(&p);
	out->mode = place_mode(&p);
	out->next_off = idx + 1;
	strcpy(out->name, p.name);
	return 0;
}

static int place_readlink(vfs_inode_t *in, char *buf, size_t sz)
{
	return ksnprintf(buf, sz, "card%d", ((place_t *)in->priv)->card);
}

/* ---- the texts; snd_reg_lock held ---- */

static void cards_text(kout_t *o)
{
	int any = 0;
	for (int i = 0; i < SND_CARDS; i++) {
		snd_card_t *c = snd_card_at(i);
		if (!c) continue;
		any = 1;
		kout_f(o, "%2d [%-15s]: %s - %s\n                      %s\n", i, c->id, c->driver, c->shortname, c->longname);
	}
	if (!any) kout_s(o, "--- no soundcards ---\n");
}

static void devices_text(kout_t *o)
{
	for (snd_node_t *n = snd_node_from(0); n; n = snd_node_from(n->minor + 1)) {
		if (n->kind == SND_NODE_PCM)
			kout_f(o, "%3d: [%2d-%2d]: digital audio %s\n", n->minor, n->card->number, ((snd_pcm_t *)n->obj)->device,
			       n->dir == SND_CAPTURE ? "capture" : "playback");
		else if (n->card)
			kout_f(o, "%3d: [%2d]   : control\n", n->minor, n->card->number);
		else
			kout_f(o, "%3d:        : %s\n", n->minor, n->dev.name);
	}
}

static void pcms_text(kout_t *o)
{
	for (int i = 0; i < SND_CARDS; i++) {
		snd_card_t *c = snd_card_at(i);
		for (snd_pcm_t *m = c ? c->pcms : NULL; m; m = m->next) {
			kout_f(o, "%02d-%02d: %s : %s", i, m->device, m->id, m->name);
			for (int d = 0; d < 2; d++)
				if (m->nsubs[d]) kout_f(o, " : %s %d", d == SND_CAPTURE ? "capture" : "playback", m->nsubs[d]);
			kout_c(o, '\n');
		}
	}
}

static void modules_text(kout_t *o)
{
	for (int i = 0; i < SND_CARDS; i++)
		if (snd_card_at(i)) kout_f(o, "%2d %s\n", i, snd_card_at(i)->module);
}

static void info_text(kout_t *o, const place_t *p)
{
	snd_pcm_t *m = pcm_at(p);
	snd_pcm_info_t i = { .stream = p->dir, .subdevice = p->sub };
	if (!m || snd_pcm_fill_info(m, &i)) return;
	kout_f(o, "card: %d\ndevice: %u\nsubdevice: %u\nstream: %s\nid: %s\nname: %s\nsubname: %s\n"
	       "class: %d\nsubclass: %d\nsubdevices_count: %u\nsubdevices_avail: %u\n",
	       i.card, i.device, i.subdevice, p->dir == SND_CAPTURE ? "CAPTURE" : "PLAYBACK", i.id, i.name,
	       i.subname, i.dev_class, i.dev_subclass, i.subdevices_count, i.subdevices_avail);
}

/* a stream with parameters, or the word for what it is instead */
static snd_sub_t *set_up(kout_t *o, const place_t *p)
{
	snd_sub_t *s = sub_at(p);
	int open = s && s->users && !s->closing;
	if (open && s->state != SND_ST_OPEN) return s;
	if (s) kout_s(o, open ? "no setup\n" : "closed\n");
	return NULL;
}

static void hw_text(kout_t *o, const place_t *p)
{
	snd_sub_t *s = set_up(o, p);
	if (!s) return;
	kout_f(o, "access: %s\nformat: %s\nsubformat: STD\nchannels: %u\nrate: %u (%u/1)\n"
	       "period_size: %u\nbuffer_size: %u\n",
	       snd_access_name(s->access), snd_format_name(s->format), s->channels, s->rate, s->rate, s->period, s->buffer);
}

static void sw_text(kout_t *o, const place_t *p)
{
	snd_sub_t *s = set_up(o, p);
	if (!s) return;
	const snd_sw_params_t *w = &s->sw;
	kout_f(o, "tstamp_mode: %s\nperiod_step: %u\navail_min: %lu\nstart_threshold: %lu\nstop_threshold: %lu\n"
	       "silence_threshold: %lu\nsilence_size: %lu\nboundary: %lu\n",
	       w->tstamp_mode ? "ENABLE" : "NONE", w->period_step, (unsigned long)w->avail_min, (unsigned long)w->start_threshold,
	       (unsigned long)w->stop_threshold, (unsigned long)w->silence_threshold, (unsigned long)w->silence_size,
	       (unsigned long)s->boundary);
}

static void status_text(kout_t *o, const place_t *p)
{
	snd_sub_t *s = set_up(o, p);
	if (!s) return;
	uint64_t fl = spin_lock_irq(&snd_lock);
	if (s->state == SND_ST_OPEN || !s->boundary) {           /* it was closed meanwhile */
		spin_unlock_irq(&snd_lock, fl);
		kout_s(o, "closed\n");
		return;
	}
	if (snd_sub_running(s)) snd_sub_sync(s);
	uint64_t avail = snd_sub_avail(s), hw = s->hw_ptr, appl = snd_sub_appl(s), most = s->avail_max;
	int64_t delay = snd_sub_filled(s);
	int state = s->state;
	snd_ts_t now, trig = { 0, 0 };
	snd_stamp(mono_ns(), s->tstamp_type, &now);
	if (s->trigger_ns) snd_stamp(s->trigger_ns, s->tstamp_type, &trig);
	spin_unlock_irq(&snd_lock, fl);
	kout_f(o, "state: %s\nowner_pid   : %d\ntrigger_time: %ld.%09ld\ntstamp      : %ld.%09ld\n"
	       "delay       : %ld\navail       : %lu\navail_max   : %lu\n-----\nhw_ptr      : %lu\nappl_ptr    : %lu\n",
	       snd_state_name(state), s->pid, (long)trig.sec, (long)trig.nsec, (long)now.sec, (long)now.nsec, (long)delay,
	       (unsigned long)avail, (unsigned long)most, (unsigned long)hw, (unsigned long)appl);
}

static void driver_text(kout_t *o, const place_t *p)
{
	snd_card_t *c = snd_card_at(p->card);
	for (snd_proc_file_t *f = c ? c->proc : NULL; f; f = f->next)
		if (strcmp(f->name, p->name) == 0) { f->show(o, f->priv); return; }
}

static void place_text(kout_t *o, const place_t *p)
{
	snd_card_t *c = snd_card_at(p->card);
	switch (p->what) {
	case P_CARDS:    cards_text(o); break;
	case P_DEVICES:  devices_text(o); break;
	case P_MODULES:  modules_text(o); break;
	case P_PCMS:     pcms_text(o); break;
	case P_TIMERS:   snd_timer_list(o); break;
	case P_VERSION:
		kout_f(o, "Advanced Linux Sound Architecture Driver Version k%s.\n", ranix_uts_release());
		break;
	case P_ID:       if (c) kout_f(o, "%s\n", c->id); break;
	case P_PCM_INFO: case P_SUB_INFO: info_text(o, p); break;
	case P_HW:       hw_text(o, p); break;
	case P_SW:       sw_text(o, p); break;
	case P_STATUS:   status_text(o, p); break;
	case P_PREALLOC: kout_s(o, "0\n"); break;
	case P_PREALLOC_MAX: {
		snd_sub_t *s = sub_at(p);
		if (s) kout_f(o, "%u\n", s->pcm->ring_max >> 10);
		break;
	}
	case P_DRIVER:   driver_text(o, p); break;
	}
}

/* ---- the files ---- */

typedef struct { size_t len; char text[]; } text_t;

static text_t *text_make(const place_t *p)
{
	for (size_t cap = TEXT_FIRST; cap <= TEXT_MAX; cap *= 4) {
		text_t *t = kmalloc(sizeof *t + cap);
		if (!t) return NULL;
		kout_t o;
		kout_init(&o, t->text, cap);
		mutex_lock(&snd_reg_lock);
		place_text(&o, p);
		mutex_unlock(&snd_reg_lock);
		t->len = o.len;
		if (o.len + 1 < cap || cap * 4 > TEXT_MAX) return t;
		kfree(t);
	}
	return NULL;
}

static ssize_t text_read(vfs_file_t *f, void *buf, size_t len)
{
	if (f->pos == 0 || !f->priv) {           /* read again from the start: how it is now */
		kfree(f->priv);
		f->priv = text_make(f->inode->priv);
		if (!f->priv) return -ENOMEM;
	}
	text_t *t = f->priv;
	if (f->pos < 0 || (size_t)f->pos >= t->len) return 0;
	size_t n = t->len - (size_t)f->pos;
	if (n > len) n = len;
	if (fop_copy_to(buf, t->text + f->pos, n) != 0) return -EFAULT;
	f->pos += (off_t)n;
	return (ssize_t)n;
}

static int text_close(vfs_file_t *f)
{
	kfree(f->priv);
	return 0;
}

static int place_stat(vfs_inode_t *in, vfs_stat_t *out)
{
	out->ino = in->ino;
	out->mode = in->mode;
	out->nlink = in->nlink;
	return 0;
}

static vfs_iops_t place_iops = {
	.lookup = place_lookup, .readdir = place_readdir, .stat = place_stat, .readlink = place_readlink,
};
static vfs_fops_t dir_fops;
static vfs_fops_t text_fops = { .read = text_read, .close = text_close };

vfs_inode_t *snd_proc_root(void)
{
	static const place_t root = { .what = P_ROOT };
	return place_inode(&root);
}
