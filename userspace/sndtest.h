/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What the tests of /dev/snd share: a call's result as one number, and a stream's
 * parameters asked for the way alsa-lib asks. */
#ifndef SNDTEST_H
#define SNDTEST_H
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <sound/asound.h>

static int fails;
#define CHECK(ok, ...) do { if (!(ok)) { fails++; printf("FAIL: " __VA_ARGS__); puts(""); } } while (0)

/* the value, or -errno */
static inline int snd_io(int fd, unsigned long req, void *arg)
{
	int r = ioctl(fd, req, arg);
	return r < 0 ? -errno : r;
}

static inline void snd_ms(int ms)
{
	struct timespec t = { ms / 1000, ms % 1000 * 1000000L };
	nanosleep(&t, NULL);
}

static inline long snd_now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* every way a stream could be */
static inline void snd_any(struct snd_pcm_hw_params *p)
{
	memset(p, 0, sizeof *p);
	for (int i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_MASK; i++) memset(p->masks[i].bits, 0xff, sizeof p->masks[i].bits);
	for (int i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; i++) p->intervals[i].max = ~0u;
	p->rmask = ~0u;
	p->info = ~0u;
}

static inline struct snd_interval *snd_iv(struct snd_pcm_hw_params *p, int param)
{
	return &p->intervals[param - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
}

static inline void snd_one(struct snd_pcm_hw_params *p, int param, unsigned v)
{
	*snd_iv(p, param) = (struct snd_interval){ .min = v, .max = v, .integer = 1 };
}

static inline void snd_mask(struct snd_pcm_hw_params *p, int param, int bit)
{
	memset(p->masks[param].bits, 0, sizeof p->masks[param].bits);
	p->masks[param].bits[bit / 32] = 1u << (bit % 32);
}

/* 16-bit stereo through read and write calls */
static inline void snd_want(struct snd_pcm_hw_params *p, unsigned rate, unsigned period, unsigned periods)
{
	snd_any(p);
	snd_mask(p, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
	snd_mask(p, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
	snd_one(p, SNDRV_PCM_HW_PARAM_CHANNELS, 2);
	snd_one(p, SNDRV_PCM_HW_PARAM_RATE, rate);
	snd_one(p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, period);
	snd_one(p, SNDRV_PCM_HW_PARAM_PERIODS, periods);
}

static inline int snd_set(int fd, unsigned rate, unsigned period, unsigned periods)
{
	struct snd_pcm_hw_params p;
	snd_want(&p, rate, period, periods);
	return snd_io(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &p);
}

static inline int snd_sw(int fd, unsigned long start, unsigned long stop, unsigned long wake)
{
	struct snd_pcm_sw_params s = { .period_step = 1, .avail_min = wake, .start_threshold = start, .stop_threshold = stop };
	return snd_io(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &s);
}

static inline int snd_state(int fd)
{
	struct snd_pcm_status s;
	memset(&s, 0, sizeof s);
	int r = snd_io(fd, SNDRV_PCM_IOCTL_STATUS, &s);
	return r < 0 ? r : s.state;
}
#endif
