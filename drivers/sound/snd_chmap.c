/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * "Playback Channel Map" and "Capture Channel Map": which loudspeaker each
 * channel of a stream is for. A PCM device has one element per substream; it
 * reads as the map of the stream that is set up, and its TLV lists the maps the
 * device knows.
 */
#include <kernel/lib/kfmt.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include "snd.h"

typedef struct {
	snd_pcm_t *pcm;
	const snd_chmap_t *maps;
	int dir, n;
} chmaps_t;

static int chmap_get(snd_elem_t *e, uint32_t idx, snd_elem_value_t *v)
{
	const chmaps_t *m = e->ptr;
	const snd_sub_t *s = &m->pcm->subs[m->dir][idx];
	uint32_t channels = s->channels;
	if (!s->users) return 0;                     /* nobody's: all "unknown" */
	for (int i = 0; s->rate && i < m->n; i++) {
		if (m->maps[i].channels != channels || channels > e->values) continue;
		for (uint32_t k = 0; k < channels; k++) v->v.integer[k] = m->maps[i].at[k];
		return 0;
	}
	return -EINVAL;
}

static int chmap_tlv(snd_elem_t *e, uint32_t *buf, uint32_t bytes)
{
	const chmaps_t *m = e->ptr;
	uint32_t words = 2, room = bytes / 4;
	if (room < 2) return -ENOMEM;
	for (int i = 0; i < m->n; i++) {
		uint32_t channels = m->maps[i].channels;
		if (channels > e->values) continue;
		if (words + 2 + channels > room) return -ENOMEM;
		buf[words++] = SND_TLV_CHMAP_FIXED;
		buf[words++] = channels * 4;
		for (uint32_t k = 0; k < channels; k++) buf[words++] = m->maps[i].at[k];
	}
	buf[0] = SND_TLV_CONTAINER;
	buf[1] = (words - 2) * 4;
	return (int)(words * 4);
}

static void chmap_free(snd_elem_t *e) { kfree(e->ptr); }

int snd_pcm_chmaps(snd_pcm_t *p, int dir, const snd_chmap_t *maps, int n, uint32_t channels_max)
{
	chmaps_t *m = p->nsubs[dir] ? kmalloc(sizeof *m) : NULL;
	if (!m) return p->nsubs[dir] ? -ENOMEM : 0;
	*m = (chmaps_t){ .pcm = p, .maps = maps, .dir = dir, .n = n };
	snd_elem_t e = {
		.id = { .iface = SND_IFACE_PCM, .device = (uint32_t)p->device }, .type = SND_ELEM_INTEGER,
		.access = SND_ACC_READ | SND_ACC_TLV_READ, .values = channels_max, .count = (uint32_t)p->nsubs[dir],
		.max = SND_POS_LAST, .get = chmap_get, .tlv_read = chmap_tlv, .ptr = m, .free = chmap_free,
	};
	ksnprintf(e.id.name, sizeof e.id.name, "%s Channel Map", dir == SND_CAPTURE ? "Capture" : "Playback");
	if (snd_ctl_add(p->card, &e)) return 0;
	kfree(m);
	return -ENOMEM;
}

/* the usual ones: a pair each for front, rear, center and bass, and the sides */
static const snd_chmap_t usual[] = {
	{ 2, { SND_POS_FL, SND_POS_FR } },
	{ 4, { SND_POS_FL, SND_POS_FR, SND_POS_RL, SND_POS_RR } },
	{ 6, { SND_POS_FL, SND_POS_FR, SND_POS_RL, SND_POS_RR, SND_POS_FC, SND_POS_LFE } },
	{ 8, { SND_POS_FL, SND_POS_FR, SND_POS_RL, SND_POS_RR, SND_POS_FC, SND_POS_LFE, SND_POS_SL, SND_POS_SR } },
};

int snd_pcm_usual_chmaps(snd_pcm_t *p, int dir, uint32_t channels_max)
{
	return snd_pcm_chmaps(p, dir, usual, (int)(sizeof usual / sizeof usual[0]), channels_max);
}
