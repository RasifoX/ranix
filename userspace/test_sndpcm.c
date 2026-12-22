/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A stream of /dev/snd/pcmC0D0p from its parameters to its end, as alsa-lib and the
 * sound servers drive it: what the hardware can do and what is agreed on, the states
 * and what each refuses, positions, waiting, the mapped ring, two streams as one, and
 * whether time passes at the sample rate. No sound card, nothing to test. */
#define _GNU_SOURCE
#include <poll.h>
#include <pthread.h>
#include <sys/mman.h>
#include "sndtest.h"

#define PLAY "/dev/snd/pcmC0D0p"
#define REC  "/dev/snd/pcmC0D0c"
#define FOREVER (1ul << 30)

static short buf[48000 * 2];

static long put(int fd, unsigned long frames)
{
	struct snd_xferi x = { 0, buf, frames };
	int r = snd_io(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x);
	return r < 0 ? r : x.result;
}

static struct snd_pcm_status status(int fd)
{
	struct snd_pcm_status s;
	memset(&s, 0, sizeof s);
	int r = snd_io(fd, SNDRV_PCM_IOCTL_STATUS, &s);
	CHECK(r == 0, "status: %d", r);
	return s;
}

/* a stream in state PREPARED: 48000 Hz, four periods of 1200 frames (100 ms) */
static int ready(int flags)
{
	int fd = open(PLAY, O_RDWR | flags);
	if (fd < 0) return -1;
	int r = snd_set(fd, 48000, 1200, 4);
	if (!r) r = snd_sw(fd, FOREVER, 4800, 1200);
	if (!r) r = snd_io(fd, SNDRV_PCM_IOCTL_PREPARE, NULL);
	CHECK(r == 0, "set up: %d", r);
	return fd;
}

/* ---- parameters ---- */

static unsigned value(struct snd_pcm_hw_params *p, int which) { return snd_iv(p, which)->min; }

static void parameters(void)
{
	int fd = open(PLAY, O_RDWR), r;
	struct snd_pcm_hw_params p;
	snd_any(&p);
	r = snd_io(fd, SNDRV_PCM_IOCTL_HW_REFINE, &p);
	CHECK(r == 0, "what it can do: %d", r);
	CHECK(snd_iv(&p, SNDRV_PCM_HW_PARAM_RATE)->max < ~0u && snd_iv(&p, SNDRV_PCM_HW_PARAM_CHANNELS)->min >= 1, "its rates and channels have ends");
	CHECK(p.rmask == 0 && p.cmask, "refine says what it changed");
	snd_mask(&p, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
	snd_one(&p, SNDRV_PCM_HW_PARAM_CHANNELS, 2);
	p.rmask = ~0u;
	r = snd_io(fd, SNDRV_PCM_IOCTL_HW_REFINE, &p);
	CHECK(r == 0 && value(&p, SNDRV_PCM_HW_PARAM_FRAME_BITS) == 32, "a frame of two 16-bit samples: %d, %u bits", r, value(&p, SNDRV_PCM_HW_PARAM_FRAME_BITS));
	snd_want(&p, 48000, 1200, 4);
	snd_one(&p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE, 4801);
	r = snd_io(fd, SNDRV_PCM_IOCTL_HW_REFINE, &p);
	CHECK(r == -EINVAL, "four periods of 1200 are not 4801 frames: %d", r);
	snd_want(&p, 48000, 1200, 4);
	memset(p.masks[SNDRV_PCM_HW_PARAM_FORMAT].bits, 0, sizeof p.masks[0].bits);
	r = snd_io(fd, SNDRV_PCM_IOCTL_HW_REFINE, &p);
	CHECK(r == -EINVAL, "no format at all: %d", r);

	CHECK(snd_state(fd) == SNDRV_PCM_STATE_OPEN, "just opened: %d", snd_state(fd));
	r = snd_io(fd, SNDRV_PCM_IOCTL_PREPARE, NULL);
	CHECK(r == -EBADFD, "prepare without parameters: %d", r);
	snd_want(&p, 48000, 1200, 4);
	r = snd_io(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &p);
	CHECK(r == 0 && snd_state(fd) == SNDRV_PCM_STATE_SETUP, "parameters: %d, state %d", r, snd_state(fd));
	CHECK(value(&p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE) == 4800 && value(&p, SNDRV_PCM_HW_PARAM_BUFFER_BYTES) == 19200 &&
	      value(&p, SNDRV_PCM_HW_PARAM_PERIOD_TIME) == 25000 && value(&p, SNDRV_PCM_HW_PARAM_PERIOD_BYTES) == 4800, "what follows from them");
	CHECK(p.rate_num == 48000 && p.rate_den == 1, "the exact rate: %u/%u", p.rate_num, p.rate_den);
	CHECK(put(fd, 10) == -EBADFD, "write before prepare: %ld", put(fd, 10));

	struct snd_pcm_sw_params s = { .period_step = 1, .avail_min = 0, .start_threshold = 1, .stop_threshold = 4800 };
	r = snd_io(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &s);
	CHECK(r == -EINVAL, "waking for nothing: %d", r);
	s.avail_min = 1200;
	r = snd_io(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &s);
	CHECK(r == 0 && s.boundary % 4800 == 0 && s.boundary > 1u << 30, "software parameters: %d, positions wrap at %#lx", r, s.boundary);
	r = snd_io(fd, SNDRV_PCM_IOCTL_HW_FREE, NULL);
	CHECK(r == 0 && snd_state(fd) == SNDRV_PCM_STATE_OPEN, "parameters given back: %d, state %d", r, snd_state(fd));
	close(fd);
}

/* ---- positions while nothing runs ---- */

static void still(void)
{
	int fd = ready(O_NONBLOCK), r;
	unsigned long n = 500;
	struct snd_pcm_status s = status(fd);
	CHECK(s.state == SNDRV_PCM_STATE_PREPARED && s.avail == 4800 && s.delay == 0, "prepared: state %d, room %lu, delay %ld", s.state, s.avail, s.delay);
	r = snd_io(fd, SNDRV_PCM_IOCTL_START, NULL);
	CHECK(r == -EPIPE, "start with nothing to play: %d", r);
	CHECK(put(fd, 2000) == 2000, "write");
	s = status(fd);
	CHECK(s.avail == 2800 && s.delay == 0 && s.appl_ptr == 2000, "after 2000 frames, not playing: room %lu, delay %ld, at %lu", s.avail, s.delay, s.appl_ptr);
	r = snd_io(fd, SNDRV_PCM_IOCTL_REWIND, &n);
	CHECK(r == 0 && n == 500 && status(fd).appl_ptr == 1500, "500 back: %d, %lu, at %lu", r, n, status(fd).appl_ptr);
	n = 1ul << 20;
	r = snd_io(fd, SNDRV_PCM_IOCTL_FORWARD, &n);
	CHECK(r == 0 && n == 3300 && status(fd).avail == 0, "forward no further than the ring: %d, %lu", r, n);
	CHECK(put(fd, 10) == -EAGAIN, "write into a full ring: %ld", put(fd, 10));
	struct pollfd pf = { fd, POLLOUT, 0 };
	CHECK(poll(&pf, 1, 0) == 0, "a full ring has no room: %#x", pf.revents);
	r = snd_io(fd, SNDRV_PCM_IOCTL_RESUME, NULL);
	CHECK(r == -EBADFD, "resume of what did not sleep: %d", r);
	r = snd_io(fd, SNDRV_PCM_IOCTL_DROP, NULL);
	CHECK(r == 0 && snd_state(fd) == SNDRV_PCM_STATE_SETUP, "drop: %d, state %d", r, snd_state(fd));
	n = 10;
	r = snd_io(fd, SNDRV_PCM_IOCTL_REWIND, &n);
	CHECK(r == -EBADFD && (long)n == -EBADFD, "back after the end: %d, %ld", r, (long)n);
	CHECK(put(fd, 0) == 0, "a write of nothing: %ld", put(fd, 0));
	snd_io(fd, SNDRV_PCM_IOCTL_PREPARE, NULL);
	r = snd_io(fd, SNDRV_PCM_IOCTL_DRAIN, NULL);
	CHECK(r == -EAGAIN && snd_state(fd) == SNDRV_PCM_STATE_SETUP, "drain that must not wait: %d, state %d", r, snd_state(fd));
	close(fd);
}

/* ---- running ---- */

static void running(void)
{
	int fd = ready(O_NONBLOCK), r;
	struct pollfd pf = { fd, POLLOUT, 0 };
	put(fd, 4800);
	/* 100 ms are written and a card takes some of them ahead: what a machine
	 * that stood still says after that is not looked at */
	long from = snd_now_ms();
#define IN_TIME(c, ...) CHECK((c) || snd_now_ms() - from > 40, __VA_ARGS__)
	r = snd_io(fd, SNDRV_PCM_IOCTL_START, NULL);
	IN_TIME(r == 0 && snd_state(fd) == SNDRV_PCM_STATE_RUNNING, "start: %d, state %d", r, snd_state(fd));
	r = poll(&pf, 1, 1000);
	CHECK(r == 1 && pf.revents & POLLOUT && status(fd).avail >= 1200, "room for a period: %d, %#x, %lu", r, pf.revents, status(fd).avail);
	r = snd_io(fd, SNDRV_PCM_IOCTL_PAUSE, (void *)1);
	if (r != -ENOSYS) {
		long rest = snd_now_ms();
		unsigned long at = status(fd).hw_ptr;
		snd_ms(50);
		IN_TIME(r == 0 && snd_state(fd) == SNDRV_PCM_STATE_PAUSED && status(fd).hw_ptr == at, "pause: %d, state %d, from %lu to %lu", r, snd_state(fd), at, status(fd).hw_ptr);
		from += snd_now_ms() - rest;
		r = snd_io(fd, SNDRV_PCM_IOCTL_PAUSE, (void *)0);
		IN_TIME(r == 0 && snd_state(fd) == SNDRV_PCM_STATE_RUNNING, "and on: %d, state %d", r, snd_state(fd));
	}
#undef IN_TIME
	snd_ms(200);                             /* nobody writes: it runs dry */
	CHECK(snd_state(fd) == SNDRV_PCM_STATE_XRUN, "run dry: state %d", snd_state(fd));
	CHECK(put(fd, 10) == -EPIPE, "write after that: %ld", put(fd, 10));
	r = poll(&pf, 1, 0);
	CHECK(r == 1 && pf.revents & POLLERR, "poll after that: %d, %#x", r, pf.revents);
	r = snd_io(fd, SNDRV_PCM_IOCTL_PREPARE, NULL);
	CHECK(r == 0 && put(fd, 10) == 10, "and it begins again: %d", r);
	close(fd);
}

/* Two seconds of sound take two seconds, whatever the size of a write. A virtual
 * card takes its first and last 40 ms at once, and a busy machine comes late: 800 ms
 * lie ahead. One that stood still for longer says nothing (0). */
static int two_seconds(void)
{
	int fd = open(PLAY, O_RDWR), r = snd_set(fd, 48000, 4800, 8);
	unsigned long done = 0;
	CHECK(r == 0 && snd_sw(fd, 4800, 38400, 4800) == 0 && snd_io(fd, SNDRV_PCM_IOCTL_PREPARE, NULL) == 0, "a long buffer: %d", r);
	long from = snd_now_ms(), n = 0;
	while (done < 96000 && (n = put(fd, 96000 - done < 1777 ? 96000 - done : 1777)) > 0) done += (unsigned long)n;
	r = n > 0 ? snd_io(fd, SNDRV_PCM_IOCTL_DRAIN, NULL) : (int)n;
	long took = snd_now_ms() - from;
	int state = snd_state(fd);
	close(fd);
	if (r == -EPIPE) return 0;
	CHECK(r == 0 && done == 96000 && state == SNDRV_PCM_STATE_SETUP, "after %lu frames: %d, state %d", done, r, state);
	CHECK(took >= 1800 && took <= 3000, "2000 ms of sound took %ld", took);
	return 1;
}

static void at_its_rate(void)
{
	CHECK(two_seconds() || two_seconds() || two_seconds(), "it ran dry each time");
}

/* ---- the mapped ring ---- */

static void mapped(void)
{
	int fd = open(PLAY, O_RDWR | O_NONBLOCK), r;
	struct snd_pcm_hw_params p;
	snd_want(&p, 48000, 1024, 4);
	snd_mask(&p, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_MMAP_INTERLEAVED);
	r = snd_io(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &p);
	if (r) { CHECK(r == -EINVAL, "mapped access: %d", r); close(fd); return; }
	snd_sw(fd, FOREVER, 4096, 1024);
	snd_io(fd, SNDRV_PCM_IOCTL_PREPARE, NULL);
	short *ring = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, fd, SNDRV_PCM_MMAP_OFFSET_DATA);
	CHECK(ring != MAP_FAILED, "the ring: %s", strerror(errno));
	CHECK(mmap(NULL, 20480, PROT_READ | PROT_WRITE, MAP_SHARED, fd, SNDRV_PCM_MMAP_OFFSET_DATA) == MAP_FAILED, "more than the ring");
	void *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, SNDRV_PCM_MMAP_OFFSET_STATUS);
	CHECK(page != MAP_FAILED && *(volatile int *)page == SNDRV_PCM_STATE_PREPARED, "the page with its state");
	CHECK(mprotect(page, 4096, PROT_READ | PROT_WRITE) == -1 && errno == EACCES, "the state can be made writable");
	if (page != MAP_FAILED) munmap(page, 4096);
	struct snd_pcm_sync_ptr sp = { .flags = 0 };
	if (ring != MAP_FAILED) memset(ring, 0, 16384);
	sp.c.control.appl_ptr = 4096;
	sp.c.control.avail_min = 1024;
	r = snd_io(fd, SNDRV_PCM_IOCTL_SYNC_PTR, &sp);
	CHECK(r == 0 && sp.s.status.state == SNDRV_PCM_STATE_PREPARED && status(fd).avail == 0, "a full ring by hand: %d, state %d", r, sp.s.status.state);
	r = snd_io(fd, SNDRV_PCM_IOCTL_START, NULL);
	snd_ms(40);
	sp.flags = SNDRV_PCM_SYNC_PTR_HWSYNC | SNDRV_PCM_SYNC_PTR_APPL | SNDRV_PCM_SYNC_PTR_AVAIL_MIN;
	int q = snd_io(fd, SNDRV_PCM_IOCTL_SYNC_PTR, &sp);
	CHECK(r == 0 && q == 0 && sp.s.status.hw_ptr > 0 && sp.c.control.appl_ptr == 4096, "it plays: %d %d, at %lu", r, q, sp.s.status.hw_ptr);
	r = snd_io(fd, SNDRV_PCM_IOCTL_DROP, NULL);
	CHECK(snd_io(fd, SNDRV_PCM_IOCTL_HW_FREE, NULL) == -EBADFD || ring == MAP_FAILED, "the ring goes while it is mapped");
	if (ring != MAP_FAILED) munmap(ring, 16384);
	r = snd_io(fd, SNDRV_PCM_IOCTL_HW_FREE, NULL);
	CHECK(r == 0, "and after that: %d", r);
	close(fd);
}

/* ---- two streams as one, and who comes second ---- */

static void linked(void)
{
	int p = ready(O_NONBLOCK), c = open(REC, O_RDWR | O_NONBLOCK);
	if (c < 0) { close(p); return; }         /* a card that only plays */
	CHECK(snd_set(c, 48000, 1200, 4) == 0 && snd_sw(c, FOREVER, 4800, 1200) == 0, "recording set up");
	int r = snd_io(p, SNDRV_PCM_IOCTL_LINK, (void *)(long)c);
	CHECK(r == -EBADFD, "linking a stream that is further: %d", r);
	snd_io(p, SNDRV_PCM_IOCTL_DROP, NULL);
	r = snd_io(p, SNDRV_PCM_IOCTL_LINK, (void *)(long)c);
	CHECK(r == 0, "link: %d", r);
	snd_io(p, SNDRV_PCM_IOCTL_PREPARE, NULL);
	CHECK(snd_state(c) == SNDRV_PCM_STATE_PREPARED, "one prepares both: %d", snd_state(c));
	put(p, 4800);
	r = snd_io(c, SNDRV_PCM_IOCTL_START, NULL);
	CHECK(r == 0 && snd_state(p) == SNDRV_PCM_STATE_RUNNING && snd_state(c) == SNDRV_PCM_STATE_RUNNING, "one starts both: %d", r);
	struct snd_pcm_status a = status(p), b = status(c);
	CHECK(a.trigger_tstamp.tv_sec == b.trigger_tstamp.tv_sec && a.trigger_tstamp.tv_nsec == b.trigger_tstamp.tv_nsec, "at one time");
	snd_io(p, SNDRV_PCM_IOCTL_DROP, NULL);
	CHECK(snd_state(c) == SNDRV_PCM_STATE_SETUP, "one stops both: %d", snd_state(c));
	r = snd_io(p, SNDRV_PCM_IOCTL_UNLINK, NULL);
	CHECK(r == 0 && snd_io(p, SNDRV_PCM_IOCTL_UNLINK, NULL) == -EALREADY, "unlink: %d", r);
	close(c);
	close(p);
}

static int first;
static void *leave(void *arg) { (void)arg; snd_ms(200); close(first); return NULL; }

static void second(void)
{
	pthread_t t;
	first = ready(O_NONBLOCK);
	int fd = open(PLAY, O_RDWR | O_NONBLOCK), e = errno;
	if (fd >= 0) { close(fd); close(first); return; }        /* a card that mixes */
	CHECK(e == EBUSY, "a second one that will not wait: %s", strerror(e));
	long from = snd_now_ms();
	pthread_create(&t, NULL, leave, NULL);
	fd = open(PLAY, O_RDWR);
	CHECK(fd >= 0 && snd_now_ms() - from >= 150, "one that waits, after %ld ms", snd_now_ms() - from);
	pthread_join(t, NULL);
	close(fd);
}

int main(void)
{
	int fd = open(PLAY, O_RDWR | O_NONBLOCK);
	if (fd < 0) { puts("OK"); return 0; }
	close(fd);
	parameters();
	still();
	running();
	at_its_rate();
	mapped();
	linked();
	second();
	if (fails) { printf("FAILED %d\n", fails); return 1; }
	puts("OK");
	return 0;
}
