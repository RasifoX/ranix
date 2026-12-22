/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /dev/snd/controlC0, what mixers and sound servers ask of it: the card, its controls
 * with their kinds, limits and values, who hears of a change, who may make one while
 * another program holds the control, and controls a program adds itself. What it changes
 * it puts back. No sound card, nothing to test. */
#define _GNU_SOURCE
#include <poll.h>
#include <stdlib.h>
#include <sound/tlv.h>
#include "sndtest.h"

#define CARD "/dev/snd/controlC0"

static struct snd_ctl_elem_id ids[512];
static struct snd_ctl_elem_value val;

static int get(int fd, unsigned numid)
{
	memset(&val, 0, sizeof val);
	val.id.numid = numid;
	return snd_io(fd, SNDRV_CTL_IOCTL_ELEM_READ, &val);
}

static int set(int fd, unsigned numid, long a, long b)
{
	memset(&val, 0, sizeof val);
	val.id.numid = numid;
	val.value.integer.value[0] = a;
	val.value.integer.value[1] = b;
	return snd_io(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &val);
}

static struct snd_ctl_elem_info info(int fd, unsigned numid)
{
	struct snd_ctl_elem_info i;
	memset(&i, 0, sizeof i);
	i.id.numid = numid;
	int r = snd_io(fd, SNDRV_CTL_IOCTL_ELEM_INFO, &i);
	CHECK(r == 0, "about control %u: %d", numid, r);
	return i;
}

static unsigned list(int fd)
{
	struct snd_ctl_elem_list l;
	memset(&l, 0, sizeof l);
	int r = snd_io(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &l);
	CHECK(r == 0 && l.used == 0 && l.count > 0, "how many controls: %d, %u", r, l.count);
	l.space = sizeof ids / sizeof ids[0];
	l.pids = ids;
	r = snd_io(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &l);
	CHECK(r == 0 && l.used == l.count, "all of them: %d, %u of %u", r, l.used, l.count);
	return l.used;
}

static void card(int fd)
{
	struct snd_ctl_card_info c;
	int v = 0, r = snd_io(fd, SNDRV_CTL_IOCTL_PVERSION, &v);
	CHECK(r == 0 && SNDRV_PROTOCOL_MAJOR(v) == 2, "version %#x", v);
	memset(&c, 0, sizeof c);
	r = snd_io(fd, SNDRV_CTL_IOCTL_CARD_INFO, &c);
	CHECK(r == 0 && c.card == 0 && c.id[0] && c.driver[0] && c.name[0] && c.longname[0], "the card: %d, '%s' '%s'", r, c.id, c.name);
	char path[] = "/proc/asound/card0/id", id[20] = "";
	FILE *f = fopen(path, "r");
	CHECK(f && fscanf(f, "%19s", id) == 1 && !strcmp(id, (char *)c.id), "%s says '%s', the card '%s'", path, id, c.id);
	if (f) fclose(f);
	v = -1;
	r = snd_io(fd, SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE, &v);
	CHECK(r == 0 && v == 0, "its first stream device: %d, %d", r, v);
}

/* every control says what it is, and its value is within that */
static void each(int fd, unsigned n)
{
	for (unsigned k = 0; k < n; k++) {
		struct snd_ctl_elem_info i = info(fd, ids[k].numid);
		CHECK(!strcmp((char *)i.id.name, (char *)ids[k].name) && i.count >= 1, "control %u: '%s', '%s'", ids[k].numid, i.id.name, ids[k].name);
		if (!(i.access & SNDRV_CTL_ELEM_ACCESS_READ)) continue;
		CHECK(get(fd, ids[k].numid) == 0, "its value: %s", i.id.name);
		for (unsigned c = 0; i.type == SNDRV_CTL_ELEM_TYPE_INTEGER && c < i.count; c++)
			CHECK(val.value.integer.value[c] >= i.value.integer.min && val.value.integer.value[c] <= i.value.integer.max,
			      "%s is %ld, of %ld to %ld", i.id.name, val.value.integer.value[c], i.value.integer.min, i.value.integer.max);
		if (i.type == SNDRV_CTL_ELEM_TYPE_ENUMERATED)
			CHECK(val.value.enumerated.item[0] < i.value.enumerated.items && i.value.enumerated.name[0], "%s is number %u of %u", i.id.name, val.value.enumerated.item[0], i.value.enumerated.items);
		if (!(i.access & SNDRV_CTL_ELEM_ACCESS_TLV_READ)) continue;
		unsigned tlv[1026] = { ids[k].numid, 4096 };
		int r = snd_io(fd, SNDRV_CTL_IOCTL_TLV_READ, tlv);
		CHECK(r == 0 && tlv[3] > 0 && tlv[3] % 4 == 0 && tlv[3] <= 4088, "decibels of %s: %d, %u bytes", i.id.name, r, tlv[3]);
	}
}

/* A volume with two channels to try things on; 0: there is none */
static unsigned volume(int fd, unsigned n, struct snd_ctl_elem_info *i)
{
	for (unsigned k = 0; k < n; k++) {
		*i = info(fd, ids[k].numid);
		if (i->type == SNDRV_CTL_ELEM_TYPE_INTEGER && i->count == 2 && i->id.iface == SNDRV_CTL_ELEM_IFACE_MIXER && i->value.integer.max >= 8 &&
		    (i->access & SNDRV_CTL_ELEM_ACCESS_READWRITE) == SNDRV_CTL_ELEM_ACCESS_READWRITE) return ids[k].numid;
	}
	return 0;
}

static void changes(int fd, int ear, unsigned vol, long lo)
{
	struct snd_ctl_event e;
	int on = 1, r = (int)read(ear, &e, sizeof e);
	CHECK(r < 0 && errno == EBADFD, "events before asking for them: %d", r);
	r = snd_io(ear, SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS, &on);
	CHECK(r == 0, "asking for them: %d", r);
	struct pollfd pf = { ear, POLLIN, 0 };
	set(fd, vol, lo + 3, lo + 4);
	while (read(ear, &e, sizeof e) > 0) { }
	CHECK(set(fd, vol, lo + 3, lo + 4) == 0, "the same value again");
	CHECK(poll(&pf, 1, 0) == 0 && read(ear, &e, sizeof e) < 0 && errno == EAGAIN, "which is no change to tell of");
	r = set(fd, vol, lo + 5, lo + 6);
	CHECK(r == 0, "a new value: %d", r);
	CHECK(get(ear, vol) == 0 && val.value.integer.value[0] == lo + 5 && val.value.integer.value[1] == lo + 6, "another file reads %ld %ld", val.value.integer.value[0], val.value.integer.value[1]);
	CHECK(poll(&pf, 1, 100) == 1, "a change wakes who listens");
	r = (int)read(ear, &e, sizeof e);
	CHECK(r == sizeof e && e.type == SNDRV_CTL_EVENT_ELEM && e.data.elem.mask == SNDRV_CTL_EVENT_MASK_VALUE && e.data.elem.id.numid == vol, "the event: %d, mask %#x of %u", r, e.data.elem.mask, e.data.elem.id.numid);
}

/* a knob turned too far stops at its end */
static void beyond(int fd, unsigned vol, long hi)
{
	int r = set(fd, vol, hi + 1000, hi);
	CHECK(r == 0 && get(fd, vol) == 0 && val.value.integer.value[0] == hi, "%ld where %ld is the most: %d, %ld", hi + 1000, hi, r, val.value.integer.value[0]);
}

/* while one file holds a control, no other changes it */
static void held(int fd, int other, unsigned vol, long lo)
{
	struct snd_ctl_elem_id id = { .numid = vol };
	CHECK(snd_io(other, SNDRV_CTL_IOCTL_ELEM_UNLOCK, &id) == -EINVAL, "letting go of what nobody holds");
	CHECK(snd_io(other, SNDRV_CTL_IOCTL_ELEM_LOCK, &id) == 0, "holding it");
	CHECK(snd_io(fd, SNDRV_CTL_IOCTL_ELEM_LOCK, &id) == -EBUSY && snd_io(fd, SNDRV_CTL_IOCTL_ELEM_UNLOCK, &id) == -EPERM, "somebody else's hold");
	int r = set(fd, vol, lo + 1, lo + 1);
	CHECK(r == -EPERM, "changing what another holds: %d", r);
	struct snd_ctl_elem_info i = info(fd, vol);
	CHECK(i.access & SNDRV_CTL_ELEM_ACCESS_LOCK && i.owner == getpid(), "who holds it: %#x, %d", i.access, i.owner);
	CHECK(snd_io(other, SNDRV_CTL_IOCTL_ELEM_UNLOCK, &id) == 0 && set(fd, vol, lo + 1, lo + 1) == 0, "and free again");
}

/* alsa-lib's softvol and others add controls that live in the kernel only */
static void own(int fd, int other)
{
	struct snd_ctl_elem_info i;
	memset(&i, 0, sizeof i);
	i.id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	strcpy((char *)i.id.name, "Ranix Test Playback Volume");
	i.type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	i.count = 2;
	i.owner = 1;
	i.access = SNDRV_CTL_ELEM_ACCESS_READWRITE | SNDRV_CTL_ELEM_ACCESS_TLV_READWRITE;
	i.value.integer.max = 100;
	struct snd_ctl_elem_info again = i;
	int r = snd_io(fd, SNDRV_CTL_IOCTL_ELEM_ADD, &i);
	CHECK(r == 0 && i.id.numid, "a control of its own: %d, number %u", r, i.id.numid);
	unsigned mine = i.id.numid;
	r = snd_io(fd, SNDRV_CTL_IOCTL_ELEM_ADD, &again);
	CHECK(r == -EBUSY, "a second one of that name: %d", r);
	CHECK(set(fd, mine, 70, 30) == 0 && get(other, mine) == 0 && val.value.integer.value[0] == 70 && val.value.integer.value[1] == 30, "its value");
	r = set(fd, mine, 101, 0);
	CHECK(r == -EINVAL && get(fd, mine) == 0 && val.value.integer.value[0] == 70, "101 of 100: %d", r);
	unsigned tlv[6] = { mine, 16, SNDRV_CTL_TLVT_DB_SCALE, 8, (unsigned)-5000, 50 }, back[6] = { mine, 16 };
	CHECK(snd_io(fd, SNDRV_CTL_IOCTL_TLV_WRITE, tlv) == 1 && snd_io(other, SNDRV_CTL_IOCTL_TLV_READ, back) == 0 && !memcmp(tlv + 2, back + 2, 16), "its decibels");
	r = snd_io(fd, SNDRV_CTL_IOCTL_ELEM_REMOVE, &i.id);
	CHECK(r == 0 && get(fd, mine) == -ENOENT, "removed: %d", r);
	struct snd_ctl_elem_id id = { .numid = ids[0].numid };
	CHECK(snd_io(fd, SNDRV_CTL_IOCTL_ELEM_REMOVE, &id) < 0, "the card's own control is not removed");
}

int main(void)
{
	int fd = open(CARD, O_RDWR), other = open(CARD, O_RDWR | O_NONBLOCK);
	struct snd_ctl_elem_info i;
	if (fd < 0) { puts("OK"); return 0; }
	card(fd);
	unsigned n = list(fd), vol;
	each(fd, n);
	vol = volume(fd, n, &i);
	if (vol) {
		get(fd, vol);
		long a = val.value.integer.value[0], b = val.value.integer.value[1];
		changes(fd, other, vol, i.value.integer.min);
		beyond(fd, vol, i.value.integer.max);
		held(fd, other, vol, i.value.integer.min);
		set(fd, vol, a, b);
		CHECK(get(fd, vol) == 0 && val.value.integer.value[0] == a, "put back");
	}
	own(fd, other);
	CHECK(list(fd) == n, "as many controls as before");
	if (fails) { printf("FAILED %d\n", fails); return 1; }
	puts("OK");
	return 0;
}
