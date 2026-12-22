/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /dev/snd/timer: the clock every program that shares a sound card through dmix waits
 * for is the timer of the stream itself, a tick for each period. Its ticks are counted
 * against what was played, its events are read with their times, and the system's own
 * timer goes as fast as it says. No sound card, nothing to test. */
#define _GNU_SOURCE
#include <poll.h>
#include "sndtest.h"

#define TIMER "/dev/snd/timer"

static short buf[4800 * 2];

static int choose(int fd, int class, int card, int device, int sub)
{
	struct snd_timer_select s;
	memset(&s, 0, sizeof s);
	s.id = (struct snd_timer_id){ .dev_class = class, .dev_sclass = SNDRV_TIMER_SCLASS_NONE, .card = card, .device = device, .subdevice = sub };
	return snd_io(fd, SNDRV_TIMER_IOCTL_SELECT, &s);
}

static int params(int fd, unsigned flags, unsigned ticks, unsigned filter)
{
	struct snd_timer_params p;
	memset(&p, 0, sizeof p);
	p.flags = flags;
	p.ticks = ticks;
	p.queue_size = 64;
	p.filter = filter;
	return snd_io(fd, SNDRV_TIMER_IOCTL_PARAMS, &p);
}

/* Every timer there is, in order: the last class and device seen */
static void list(int fd)
{
	struct snd_timer_id id = { .dev_class = -1 };
	int n = 0, pcm = 0, system = 0, before = -1;
	while (snd_io(fd, SNDRV_TIMER_IOCTL_NEXT_DEVICE, &id) == 0 && id.dev_class >= 0 && n < 100) {
		CHECK(id.dev_class >= before, "class %d after class %d", id.dev_class, before);
		before = id.dev_class;
		system |= id.dev_class == SNDRV_TIMER_CLASS_GLOBAL && id.device == SNDRV_TIMER_GLOBAL_SYSTEM;
		pcm |= id.dev_class == SNDRV_TIMER_CLASS_PCM && id.card == 0;
		n++;
	}
	CHECK(system && pcm, "of %d timers: the system's %d, the stream's %d", n, system, pcm);
}

/* A stream that plays on whatever is written: its timer ticks when periods end, at
 * most once for each, and waiting for one is waiting for a period. A virtual card
 * that comes late ends several at once. */
static void of_a_stream(int with_events)
{
	int t = open(TIMER, O_RDWR | O_NONBLOCK), p = open("/dev/snd/pcmC0D0p", O_RDWR), r, on = 1;
	if (with_events) CHECK((r = snd_io(t, SNDRV_TIMER_IOCTL_TREAD, &on)) == 0, "with times: %d", r);
	CHECK((r = choose(t, SNDRV_TIMER_CLASS_PCM, 0, 0, 0)) == 0, "the stream's timer: %d", r);
	CHECK((r = params(t, SNDRV_TIMER_PSFLG_AUTO, 1, with_events ? 1 << SNDRV_TIMER_EVENT_TICK | 1 << SNDRV_TIMER_EVENT_MSTART | 1 << SNDRV_TIMER_EVENT_MSTOP : 0)) == 0, "its parameters: %d", r);
	CHECK((r = snd_io(t, SNDRV_TIMER_IOCTL_START, NULL)) == 0, "its start: %d", r);
	struct snd_pcm_sw_params s = { .period_step = 1, .avail_min = 480, .start_threshold = 4800, .stop_threshold = 4800 };
	CHECK(snd_set(p, 48000, 480, 10) == 0 && snd_io(p, SNDRV_PCM_IOCTL_SW_PARAMS, &s) == 0, "the stream");
	CHECK(snd_sw(p, 4800, s.boundary, 480) == 0 && snd_io(p, SNDRV_PCM_IOCTL_PREPARE, NULL) == 0, "it never ends by itself");
	struct pollfd pf = { t, POLLIN, 0 };
	CHECK(poll(&pf, 1, 0) == 0 || with_events, "a tick before it plays");
	struct snd_xferi x = { 0, buf, 4800 };
	CHECK((r = snd_io(p, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x)) == 0, "write: %d", r);
	int ticks = 0, starts = 0, stops = 0, wakes = 0;
	struct snd_pcm_status st;
	memset(&st, 0, sizeof st);
	long from = snd_now_ms();
	while (st.hw_ptr < 9600 && snd_now_ms() - from < 5000) {
		int got = poll(&pf, 1, 200);
		snd_io(p, SNDRV_PCM_IOCTL_STATUS, &st);
		if (got != 1) continue;
		wakes++;
		if (with_events) {
			struct snd_timer_tread e[16];
			int n = (int)read(t, e, sizeof e) / (int)sizeof e[0];
			for (int i = 0; i < n; i++) {
				ticks += e[i].event == SNDRV_TIMER_EVENT_TICK;
				starts += e[i].event == SNDRV_TIMER_EVENT_MSTART;
				CHECK(e[i].tstamp.tv_sec || e[i].tstamp.tv_nsec, "an event without a time");
			}
		} else {
			struct snd_timer_read e[16];
			int n = (int)read(t, e, sizeof e) / (int)sizeof e[0];
			for (int i = 0; i < n; i++) ticks += (int)e[i].ticks;
		}
	}
	snd_io(p, SNDRV_PCM_IOCTL_STATUS, &st);
	int periods = (int)(st.hw_ptr / 480);
	CHECK(periods >= 20 && ticks >= 4 && ticks <= periods && wakes <= ticks + 1, "%d periods in %ld ms: %d ticks, %d wakes", periods, snd_now_ms() - from, ticks, wakes);
	snd_io(p, SNDRV_PCM_IOCTL_DROP, NULL);
	if (with_events) {
		struct snd_timer_tread e[16];
		int n = (int)read(t, e, sizeof e) / (int)sizeof e[0];
		for (int i = 0; i < n; i++) stops += e[i].event == SNDRV_TIMER_EVENT_MSTOP;
		CHECK(starts == 1 && stops == 1, "the stream started %d and stopped %d times", starts, stops);
	}
	close(p);
	close(t);
}

static void of_the_system(void)
{
	int t = open(TIMER, O_RDWR | O_NONBLOCK), r;
	struct snd_timer_info in;
	memset(&in, 0, sizeof in);
	CHECK(snd_io(t, SNDRV_TIMER_IOCTL_INFO, &in) == -EBADFD, "told about no timer: %d", snd_io(t, SNDRV_TIMER_IOCTL_INFO, &in));
	CHECK((r = choose(t, SNDRV_TIMER_CLASS_GLOBAL, 0, SNDRV_TIMER_GLOBAL_SYSTEM, 0)) == 0, "the system's timer: %d", r);
	CHECK((r = snd_io(t, SNDRV_TIMER_IOCTL_INFO, &in)) == 0 && in.resolution > 0, "its step: %d, %lu ns", r, in.resolution);
	unsigned step = in.resolution ? (unsigned)(20000000 / in.resolution) : 1;
	CHECK((r = params(t, SNDRV_TIMER_PSFLG_AUTO, step ? step : 1, 0)) == 0, "20 ms of it: %d", r);
	long from = snd_now_ms();
	snd_io(t, SNDRV_TIMER_IOCTL_START, NULL);
	int n = 0;
	struct snd_timer_read e[16];
	struct pollfd pf = { t, POLLIN, 0 };
	while (n < 5 && snd_now_ms() - from < 1000)
		if (poll(&pf, 1, 200) == 1 && (r = (int)read(t, e, sizeof e)) > 0) n += r / (int)sizeof e[0];
	long took = snd_now_ms() - from;
	CHECK(n == 5 && took >= 80, "five times 20 ms: %d in %ld ms", n, took);
	CHECK((r = snd_io(t, SNDRV_TIMER_IOCTL_START, NULL)) == 0, "a start while it runs begins anew: %d", r);
	CHECK((r = snd_io(t, SNDRV_TIMER_IOCTL_STOP, NULL)) == 0, "its stop: %d", r);
	CHECK((r = snd_io(t, SNDRV_TIMER_IOCTL_STOP, NULL)) == -EBUSY, "a second stop: %d", r);
	while (read(t, e, sizeof e) > 0) { }
	CHECK(poll(&pf, 1, 60) == 0, "a tick after the stop");
	close(t);
}

int main(void)
{
	int fd = open(TIMER, O_RDWR | O_NONBLOCK), v = 0;
	if (fd < 0 || access("/dev/snd/pcmC0D0p", F_OK)) { puts("OK"); return 0; }
	CHECK(snd_io(fd, SNDRV_TIMER_IOCTL_PVERSION, &v) == 0 && SNDRV_PROTOCOL_MAJOR(v) == 2, "version %#x", v);
	list(fd);
	close(fd);
	of_a_stream(0);
	of_a_stream(1);
	of_the_system();
	if (fails) { printf("FAILED %d\n", fails); return 1; }
	puts("OK");
	return 0;
}
