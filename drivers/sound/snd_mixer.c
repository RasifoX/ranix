/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * One level from 0 to 100, for what knows nothing of a card's controls: the OSS
 * mixer /dev/mixer, /sys/kernel/volume and the keyboard's sound keys.
 *
 * A level is set on the card's own control ("Master Playback Volume" or what it
 * has nearest to it) and ALSA programs see it change there. The levels lie on
 * the curve other systems use, amplitude like the cube of the level: 50 is -18 dB
 * below the top, 15 is -49 dB. Where the control says nothing of decibels its
 * steps are taken as they are. 0 also mutes.
 */
#include <kernel/errno.h>
#include <kernel/hal.h>
#include <kernel/ioctl.h>
#include <kernel/lib/kfmt.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/sound.h>
#include <kernel/work.h>
#include "snd.h"

/* the OSS mixer's channels there is something for */
#define MIX_VOLUME 0
#define MIX_PCM    4
#define MIX_SPEAKER 5
#define MIX_IGAIN  12
static const struct { uint8_t channel; const char *name, *dir; } channels[] = {
	{ MIX_VOLUME, "Master", " Playback" }, { MIX_PCM, "PCM", " Playback" },
	{ MIX_SPEAKER, "Speaker", " Playback" }, { MIX_IGAIN, "Capture", "" },
};
#define NCHANNELS ((int)(sizeof channels / sizeof channels[0]))
_Static_assert(sizeof((snd_card_t *)0)->levels / sizeof((snd_card_t *)0)->levels[0] == sizeof channels / sizeof channels[0],
               "a card remembers one level for each channel");

/* ---- decibels ---- */

/* Level to 1/100 dB below the top: 6000 * log10(level / 100) every 5, straight lines between */
static const int16_t curve[21] = { -9600, -7806, -6000, -4943, -4194, -3612, -3137, -2736, -2388, -2081, -1806,
                                   -1558, -1331, -1123, -929, -750, -581, -423, -275, -134, 0 };

static int level_cdb(int level)
{
	if (level >= 100) return 0;
	return curve[level / 5] + (curve[level / 5 + 1] - curve[level / 5]) * (level % 5) / 5;
}

/* 1/100 dB of value v of e, from its TLV; 0 when it says nothing */
static int value_cdb(const snd_elem_t *e, int64_t v, int *cdb)
{
	const uint32_t *t = e->tlv;
	int64_t span = e->max - e->min;
	if (!t || span <= 0) return 0;
	if (t[0] == SND_TLV_DB_SCALE) *cdb = (int)((int32_t)t[2] + (v - e->min) * (int64_t)(t[3] & 0xFFFF));
	else if (t[0] == SND_TLV_DB_MINMAX || t[0] == SND_TLV_DB_MINMAX_MUTE)
		*cdb = (int)((int32_t)t[2] + (v - e->min) * ((int32_t)t[3] - (int32_t)t[2]) / span);
	else return 0;
	return 1;
}

static int64_t level_value(const snd_elem_t *e, int level)
{
	int top, one;
	if (!value_cdb(e, e->max, &top)) return e->min + ((e->max - e->min) * level + 50) / 100;
	int64_t best = e->min;
	int off = 1 << 30;
	for (int64_t v = e->min; v <= e->max; v++) {
		value_cdb(e, v, &one);
		int d = one - top - level_cdb(level);
		if (d < 0) d = -d;
		if (d < off) { off = d; best = v; }
	}
	return best;
}

static int value_level(const snd_elem_t *e, int64_t v)
{
	int top, one, best = 0, off = 1 << 30;
	if (!value_cdb(e, e->max, &top)) return e->max > e->min ? (int)((v - e->min) * 100 / (e->max - e->min)) : 100;
	value_cdb(e, v, &one);
	for (int l = 0; l <= 100; l++) {
		int d = one - top - level_cdb(l);
		if (d < 0) d = -d;
		if (d <= off) { off = d; best = l; }
	}
	return best;
}

/* ---- a card's controls; its ctl_lock held ---- */

static int ends_with(const char *s, const char *end)
{
	size_t n = strlen(s), m = strlen(end);           /* names have their NUL: snd_ctl_add saw to it */
	return n >= m && memcmp(s + n - m, end, m) == 0;
}

static snd_elem_t *elem_named(snd_card_t *c, const char *name, const char *dir, const char *kind)
{
	snd_elem_id_t id = { .iface = SND_IFACE_MIXER };
	uint32_t idx;
	ksnprintf(id.name, sizeof id.name, "%s%s %s", name, dir, kind);
	return snd_ctl_find(c, &id, &idx);
}

/* The volume and the switch behind channel k. The master is the nearest there is:
 * a card may have only a "PCM" or a volume named after its plug. */
static snd_elem_t *channel_elems(snd_card_t *c, int k, snd_elem_t **sw)
{
	char name[SND_ELEM_NAME];
	snd_elem_t *v = elem_named(c, channels[k].name, channels[k].dir, "Volume");
	if (!v && channels[k].channel == MIX_VOLUME) v = elem_named(c, "PCM", " Playback", "Volume");
	for (snd_elem_t *e = c->elems; !v && channels[k].channel == MIX_VOLUME && e; e = e->next)
		if (e->id.iface == SND_IFACE_MIXER && e->type == SND_ELEM_INTEGER && ends_with(e->id.name, " Playback Volume")) v = e;
	if (!v && channels[k].channel == MIX_PCM) return channel_elems(c, 0, sw);     /* one level for both */
	if (!v || v->type != SND_ELEM_INTEGER || !v->get || !v->put) return NULL;
	size_t n = strlen(v->id.name) - strlen(" Volume");
	uint32_t idx;
	snd_elem_id_t id = { .iface = SND_IFACE_MIXER };
	memcpy(name, v->id.name, n);
	name[n] = 0;
	ksnprintf(id.name, sizeof id.name, "%s Switch", name);
	*sw = snd_ctl_find(c, &id, &idx);
	if (*sw && ((*sw)->type != SND_ELEM_BOOLEAN || !(*sw)->put)) *sw = NULL;
	return v;
}

static int level_get(snd_card_t *c, int k, int lr[2])
{
	snd_elem_t *sw = NULL, *e;
	snd_elem_value_t *v = kmalloc(sizeof *v), *s = kmalloc(sizeof *s);
	int r = !v || !s ? -ENOMEM : 0;
	mutex_lock(&c->ctl_lock);
	e = r ? NULL : channel_elems(c, k, &sw);
	if (!r && !e) r = -ENXIO;
	if (!r) r = e->get(e, 0, v);
	if (r >= 0 && sw) sw->get(sw, 0, s);
	for (int i = 0; r >= 0 && i < 2; i++) {
		int at = i < (int)e->values ? i : 0;
		int64_t now = v->v.integer[at];
		int on = !sw || s->v.integer[i < (int)sw->values ? i : 0];
		snd_level_t *was = &c->levels[k];        /* what was asked for, while it is still so */
		lr[i] = !on ? 0 : was->value[i] == now && was->level[i] ? was->level[i] : value_level(e, now);
	}
	mutex_unlock(&c->ctl_lock);
	kfree(v);
	kfree(s);
	return r < 0 ? r : 0;
}

static int level_put(snd_card_t *c, int k, const int lr[2])
{
	snd_elem_t *sw = NULL, *e;
	snd_elem_value_t *v = kmalloc(sizeof *v), *s = kmalloc(sizeof *s);
	int r = !v || !s ? -ENOMEM : 0;
	mutex_lock(&c->ctl_lock);
	e = r ? NULL : channel_elems(c, k, &sw);
	if (!r && !e) r = -ENXIO;
	if (!r) r = e->get(e, 0, v);
	for (int i = 0; r >= 0 && i < 2; i++) {
		int level = lr[i] < 0 ? 0 : lr[i] > 100 ? 100 : lr[i];
		int64_t to = level || !sw ? level_value(e, level) : v->v.integer[i < (int)e->values ? i : 0];
		if (i < (int)e->values) v->v.integer[i] = to;
		if (sw && i < (int)sw->values) s->v.integer[i] = sw->values == 1 ? lr[0] || lr[1] : level > 0;
		c->levels[k] = i ? c->levels[k] : (snd_level_t){ { 0, 0 }, { 0, 0 } };
		c->levels[k].level[i] = level;
		c->levels[k].value[i] = to;
	}
	if (r >= 0) {
		r = e->put(e, 0, v);
		if (r > 0) snd_ctl_notify(c, SND_EV_VALUE, e, 0);
	}
	if (r >= 0 && sw) {
		r = sw->put(sw, 0, s);
		if (r > 0) snd_ctl_notify(c, SND_EV_VALUE, sw, 0);
	}
	mutex_unlock(&c->ctl_lock);
	kfree(v);
	kfree(s);
	return r < 0 ? r : 0;
}

/* ---- /sys/kernel/volume and the keys: the first card that has a volume ---- */

static snd_card_t *main_card(void)
{
	int lr[2];
	for (int i = 0; i < SND_CARDS; i++) {
		mutex_lock(&snd_reg_lock);
		snd_card_t *c = snd_card_at(i);
		int r = c ? snd_card_get(c) : -ENODEV;
		mutex_unlock(&snd_reg_lock);
		if (r) continue;
		if (level_get(c, 0, lr) == 0) return c;
		snd_card_put(c);
	}
	return NULL;
}

int sound_volume(void)
{
	int lr[2] = { 0, 0 };
	snd_card_t *c = main_card();
	if (!c) return 0;
	level_get(c, 0, lr);
	snd_card_put(c);
	return (lr[0] + lr[1] + 1) / 2;
}

void sound_set_volume(int v)
{
	int lr[2] = { v, v };
	snd_card_t *c = main_card();
	if (!c) return;
	level_put(c, 0, lr);
	snd_card_put(c);
}

static workq_t key_q = WORKQ_INIT(key_q);
static void keys_run(work_t *w);
static work_t key_work;
static volatile uint32_t key_steps, key_mutes;   /* pressed and not served; steps are off by STEP_ZERO */
#define STEP_ZERO 0x10000u
#define KEY_STEP  5

/* While a sound server listens to the card's controls, the desktop on top of it
 * answers the keys: twice would be a step of two. */
static void keys_run(work_t *w)
{
	static int muted_at;
	(void)w;
	int steps = (int)(__atomic_exchange_n(&key_steps, STEP_ZERO, __ATOMIC_ACQ_REL) - STEP_ZERO);
	uint32_t mutes = __atomic_exchange_n(&key_mutes, 0, __ATOMIC_ACQ_REL);
	snd_card_t *c = main_card();
	if (!c) return;
	int lr[2] = { 0, 0 };
	if (!snd_ctl_watched(c) && level_get(c, 0, lr) == 0) {
		int now = (lr[0] + lr[1] + 1) / 2, to = now;
		if (mutes & 1) {
			if (now) { muted_at = now; to = 0; }
			else to = muted_at ? muted_at : 60;
		}
		to += steps * KEY_STEP;
		to = to < 0 ? 0 : to > 100 ? 100 : to;
		lr[0] = lr[1] = to;
		if (to != now) level_put(c, 0, lr);
	}
	snd_card_put(c);
}

void sound_key(int key)
{
	if (!key_work.fn) return;                    /* no card yet */
	if (key == SOUND_KEY_MUTE) __atomic_fetch_add(&key_mutes, 1, __ATOMIC_ACQ_REL);
	else __atomic_fetch_add(&key_steps, key == SOUND_KEY_UP ? 1u : ~0u, __ATOMIC_ACQ_REL);
	work_queue(&key_q, &key_work);
}

void snd_level_init(void)
{
	if (key_work.fn) return;
	key_steps = STEP_ZERO;
	workq_start(&key_q, "sound_key", 1);
	work_init(&key_work, keys_run);
}

/* ---- /dev/mixer ---- */

#define MIXR(n)        (0x80044D00u | (n))
#define MIXW(n)        (0xC0044D00u | (n))
#define MIX_RECSRC     0xFF
#define MIX_DEVMASK    0xFE
#define MIX_RECMASK    0xFD
#define MIX_CAPS       0xFC
#define MIX_STEREODEVS 0xFB
#define OSS_GETVERSION 0x80044D76u
#define OSS_VERSION    0x030802
typedef struct { char id[16], name[32]; int changes, fillers[10]; } mixer_info_t;
typedef struct { char id[16], name[32]; } mixer_old_info_t;
#define MIX_INFO       _IOR('M', 101, mixer_info_t)
#define MIX_OLD_INFO   _IOR('M', 101, mixer_old_info_t)

static int channel_of(uint32_t n)
{
	for (int k = 0; k < NCHANNELS; k++) if (channels[k].channel == n) return k;
	return -1;
}

static int mixer_info(snd_card_t *c, uint32_t cmd, void *arg)
{
	mixer_info_t i;
	memset(&i, 0, sizeof i);
	ksnprintf(i.id, sizeof i.id, "%s", c->id);
	ksnprintf(i.name, sizeof i.name, "%s", c->mixername[0] ? c->mixername : c->shortname);
	i.changes = (int)c->mix_changes;
	return copy_to_user(arg, &i, cmd == MIX_INFO ? sizeof i : sizeof(mixer_old_info_t)) ? -EFAULT : 0;
}

static int mixer_ioctl(vfs_file_t *f, uint32_t cmd, uint64_t uarg)
{
	snd_card_t *c = f->priv;
	void *arg = (void *)(uintptr_t)uarg;
	int v = 0, lr[2], k = channel_of(cmd & 0xFF), r;
	if (c->gone) return -ENODEV;
	switch (cmd) {
	case MIX_INFO: case MIX_OLD_INFO: return mixer_info(c, cmd, arg);
	case OSS_GETVERSION: v = OSS_VERSION; break;
	case MIXR(MIX_DEVMASK): case MIXR(MIX_STEREODEVS):
		for (k = 0; k < NCHANNELS; k++) if (level_get(c, k, lr) == 0) v |= 1 << channels[k].channel;
		break;
	case MIXR(MIX_RECMASK): case MIXR(MIX_RECSRC): case MIXR(MIX_CAPS): case MIXW(MIX_RECSRC): break;
	default:
		if (k < 0 || (cmd != MIXR(cmd & 0xFF) && cmd != MIXW(cmd & 0xFF))) return -ENOTTY;
		if (cmd == MIXW(cmd & 0xFF)) {
			if (copy_from_user(&v, arg, sizeof v)) return -EFAULT;
			lr[0] = v & 0xFF;
			lr[1] = v >> 8 & 0xFF;
			r = level_put(c, k, lr);
			if (r) return r;
			c->mix_changes++;
		}
		r = level_get(c, k, lr);
		if (r) return r;
		v = lr[0] | lr[1] << 8;
	}
	return copy_to_user(arg, &v, sizeof v) ? -EFAULT : 0;
}

static int mixer_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)flags;
	mutex_lock(&snd_reg_lock);
	snd_card_t *c = snd_card_at(device_minor((uint32_t)in->rdev) / 16);
	int r = c ? snd_card_get(c) : -ENODEV;
	mutex_unlock(&snd_reg_lock);
	if (!r) f->priv = c;
	return r;
}

static int mixer_close(vfs_file_t *f)
{
	snd_card_put(f->priv);
	return 0;
}

vfs_fops_t snd_mixer_fops = { .open = mixer_open, .close = mixer_close, .ioctl = mixer_ioctl };
