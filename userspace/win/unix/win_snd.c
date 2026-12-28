/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * win_snd.c: sound for Windows programs. ALSA's default device, which is the
 * sound server where one runs; the OSS device /dev/dsp where there is no ALSA.
 * RXWIN_SOUND chooses: "none", "oss", "alsa:NAME", or "file:PATH": a WAV file
 * that fills at the speed of a clock, for tests on machines without a card.
 */
#include <alsa/asoundlib.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/soundcard.h>
#include <time.h>
#include <unistd.h>
#include "rxsnd.h"
#define API __attribute__((visibility("default")))

enum { NONE, ALSA, OSS, WAV };
struct dev {
	int kind, dir, gaps;
	rx_sndfmt f;
	int frame;                              /* bytes */
	snd_pcm_t *pcm;
	int fd;
	int64_t done;                           /* frames that have gone through */
	/* the file: since start, by the clock */
	struct timespec start;
	uint32_t bytes;
};

static void quiet(const char *f, int l, const char *fn, int e, const char *fmt, ...) { (void)f; (void)l; (void)fn; (void)e; (void)fmt; }
static const char *choice(void) { const char *s = getenv("RXWIN_SOUND"); return s && *s ? s : NULL; }
static const char *alsa_name(void) { const char *s = choice(); return s && !strncmp(s, "alsa:", 5) ? s + 5 : "default"; }
static int64_t since(const struct timespec *a) { struct timespec b; clock_gettime(CLOCK_MONOTONIC, &b); return (b.tv_sec - a->tv_sec) * 1000000000ll + b.tv_nsec - a->tv_nsec; }

/* ---- ALSA -------------------------------------------------------------------------------------------------- */

static int alsa_try(snd_pcm_t *p, rx_sndfmt *f, snd_pcm_format_t fmt)
{
	snd_pcm_hw_params_t *h;
	snd_pcm_sw_params_t *s;
	unsigned rate = (unsigned)f->rate, ch = (unsigned)f->channels;
	snd_pcm_uframes_t per = (snd_pcm_uframes_t)f->period, buf = (snd_pcm_uframes_t)f->buffer;
	snd_pcm_hw_params_alloca(&h);
	snd_pcm_sw_params_alloca(&s);
	if (snd_pcm_hw_params_any(p, h) < 0 || snd_pcm_hw_params_set_access(p, h, SND_PCM_ACCESS_RW_INTERLEAVED) < 0 || snd_pcm_hw_params_set_format(p, h, fmt) < 0
	    || snd_pcm_hw_params_set_channels_near(p, h, &ch) < 0 || ch < 1 || ch > 8 || snd_pcm_hw_params_set_rate_near(p, h, &rate, NULL) < 0) return -1;
	/* the length first: it decides how late the sound is */
	snd_pcm_hw_params_set_buffer_size_near(p, h, &buf);
	if (per > buf / 2) per = buf / 2;
	snd_pcm_hw_params_set_period_size_near(p, h, &per, NULL);
	if (snd_pcm_hw_params(p, h) < 0) return -1;
	snd_pcm_hw_params_get_buffer_size(h, &buf);
	snd_pcm_hw_params_get_period_size(h, &per, NULL);
	snd_pcm_sw_params_current(p, s);
	snd_pcm_sw_params_set_start_threshold(p, s, buf >= 2 * per ? buf / per * per - per : buf);
	snd_pcm_sw_params_set_avail_min(p, s, per);
	if (snd_pcm_sw_params(p, s) < 0) return -1;
	f->rate = (int)rate;
	f->channels = (int)ch;
	f->period = (int)per;
	f->buffer = (int)buf;
	return 0;
}
static int alsa_open(struct dev *d)
{
	static const struct { snd_pcm_format_t a; int f, bytes; } t[] = { { SND_PCM_FORMAT_FLOAT, RXSND_FLOAT, 4 }, { SND_PCM_FORMAT_S32, RXSND_S32, 4 }, { SND_PCM_FORMAT_S16, RXSND_S16, 2 } };
	snd_lib_error_set_handler(quiet);
	/* not blocking while it opens: a card somebody else holds must not stop the program */
	if (snd_pcm_open(&d->pcm, alsa_name(), d->dir == RXSND_IN ? SND_PCM_STREAM_CAPTURE : SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK) < 0) return -1;
	snd_pcm_nonblock(d->pcm, 0);
	for (unsigned i = 0; i < 3; i++) {
		rx_sndfmt f = d->f;
		if (alsa_try(d->pcm, &f, t[i].a)) continue;
		d->f = f;
		d->f.format = t[i].f;
		d->frame = t[i].bytes * f.channels;
		if (d->dir == RXSND_IN) snd_pcm_start(d->pcm);
		return 0;
	}
	snd_pcm_close(d->pcm);
	return -1;
}
static int alsa_mend(struct dev *d, int e)
{
	if (e == -EINTR || e == -EAGAIN) return 0;
	if (e == -EPIPE) { d->gaps++; e = snd_pcm_prepare(d->pcm); }
	else if (e == -ESTRPIPE) { for (int i = 0; i < 100 && (e = snd_pcm_resume(d->pcm)) == -EAGAIN; i++) usleep(20000); if (e < 0) e = snd_pcm_prepare(d->pcm); }
	if (e >= 0 && d->dir == RXSND_IN) snd_pcm_start(d->pcm);
	return e;
}
static int alsa_io(struct dev *d, char *p, int n)
{
	int k = 0, bad = 0;
	while (k < n) {
		snd_pcm_sframes_t r = d->dir == RXSND_IN ? snd_pcm_readi(d->pcm, p, (snd_pcm_uframes_t)(n - k)) : snd_pcm_writei(d->pcm, p, (snd_pcm_uframes_t)(n - k));
		if (r < 0) { if (alsa_mend(d, (int)r) < 0 || ++bad > 20) return -1; continue; }
		if (!r) { if (++bad > 1000) return -1; usleep(1000); continue; }
		bad = 0;
		k += (int)r;
		p += r * d->frame;
	}
	return k;
}

static int alsa_room(struct dev *d, int n)
{
	if (n > d->f.buffer) n = d->f.buffer;
	for (int bad = 0; bad < 20; ) {
		snd_pcm_sframes_t a = snd_pcm_avail_update(d->pcm);
		if (a >= n) return 0;
		if (a < 0) { if (alsa_mend(d, (int)a) < 0) return -1; bad++; continue; }
		int r = snd_pcm_wait(d->pcm, 1000);
		if (r < 0) { if (alsa_mend(d, r) < 0) return -1; bad++; }
		else if (!r) { if (snd_pcm_state(d->pcm) == SND_PCM_STATE_PREPARED) snd_pcm_start(d->pcm); bad++; }
		else if ((a = snd_pcm_avail_update(d->pcm)) >= 0 && a < n) usleep((useconds_t)((n - a) * 500000ll / d->f.rate) + 200);  /* woken too early */
	}
	return -1;
}

/* ---- OSS ------------------------------------------------------------------------------------------------------ */

static int oss_open(struct dev *d)
{
	int v, bits = 0;
	static int said;
	d->fd = open("/dev/dsp", (d->dir == RXSND_IN ? O_RDONLY : O_WRONLY) | O_CLOEXEC);
	if (d->fd < 0) {
		if (errno == EBUSY && !said++) fprintf(stderr, "sound: another program has the sound device, so this one is silent until it is closed\n");
		return -1;
	}
	/* pieces of a period, as many as the length wants */
	while ((1 << bits) < d->f.period * 4) bits++;
	int n = d->f.buffer * 4 / (1 << bits);
	v = (n < 2 ? 2 : n) << 16 | bits;
	ioctl(d->fd, SNDCTL_DSP_SETFRAGMENT, &v);
	v = AFMT_S16_LE;
	if (ioctl(d->fd, SNDCTL_DSP_SETFMT, &v) < 0 || v != AFMT_S16_LE) goto bad;
	v = d->f.channels;
	if (ioctl(d->fd, SNDCTL_DSP_CHANNELS, &v) < 0 || v < 1 || v > 8) goto bad;
	d->f.channels = v;
	v = d->f.rate;
	if (ioctl(d->fd, SNDCTL_DSP_SPEED, &v) < 0 || v < 4000) goto bad;
	d->f.rate = v;
	d->f.format = RXSND_S16;
	d->frame = 2 * d->f.channels;
	audio_buf_info i;
	if (d->dir == RXSND_OUT && ioctl(d->fd, SNDCTL_DSP_GETOSPACE, &i) >= 0 && i.fragstotal > 0) d->f.buffer = i.fragstotal * i.fragsize / d->frame;
	return 0;
bad:
	close(d->fd);
	return -1;
}
/* The write itself would wait too, but its caller holds the lock every program's
 * sound goes through: they could not bring the next piece while the card plays this. */
static int oss_room(struct dev *d, int n)
{
	audio_buf_info i;
	for (int waits = 0; waits < 1000; waits++) {
		if (ioctl(d->fd, SNDCTL_DSP_GETOSPACE, &i) < 0) return -1;
		int64_t want = (int64_t)n * d->frame, all = (int64_t)i.fragstotal * i.fragsize;
		if (want > all) want = all;
		if (i.bytes >= want) return 0;
		int64_t us = (want - i.bytes) * 1000000 / d->frame / d->f.rate;
		usleep((useconds_t)(us < 500 ? 500 : us));
	}
	return -1;
}
static int oss_io(struct dev *d, char *p, int n)
{
	int left_to_hear;
	if (d->dir == RXSND_OUT && d->done && ioctl(d->fd, SNDCTL_DSP_GETODELAY, &left_to_hear) >= 0 && left_to_hear <= 0) d->gaps++;
	d->done += n;
	size_t left = (size_t)n * (size_t)d->frame;
	while (left) {
		ssize_t r = d->dir == RXSND_IN ? read(d->fd, p, left) : write(d->fd, p, left);
		if (r < 0) { if (errno == EINTR || errno == EAGAIN) continue; return -1; }
		if (!r) return -1;
		p += r;
		left -= (size_t)r;
	}
	return n;
}

/* ---- a file -------------------------------------------------------------------------------------------------------- */

static void wav_head(struct dev *d)
{
	uint32_t rate = (uint32_t)d->f.rate, bps = rate * (uint32_t)d->frame, riff = 36 + d->bytes, sixteen = 16;
	uint16_t pcm = 1, ch = (uint16_t)d->f.channels, al = (uint16_t)d->frame, bits = 16;
	unsigned char h[44];
	memcpy(h, "RIFF", 4); memcpy(h + 4, &riff, 4); memcpy(h + 8, "WAVEfmt ", 8); memcpy(h + 16, &sixteen, 4); memcpy(h + 20, &pcm, 2); memcpy(h + 22, &ch, 2);
	memcpy(h + 24, &rate, 4); memcpy(h + 28, &bps, 4); memcpy(h + 32, &al, 2); memcpy(h + 34, &bits, 2); memcpy(h + 36, "data", 4); memcpy(h + 40, &d->bytes, 4);
	if (pwrite(d->fd, h, 44, 0)) {}
}
static int wav_open(struct dev *d)
{
	d->fd = -1;
	if (d->dir == RXSND_OUT) {
		d->fd = open(choice() + 5, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
		if (d->fd < 0) return -1;
	}
	d->f.format = RXSND_S16;
	d->frame = 2 * d->f.channels;
	if (d->fd >= 0) { wav_head(d); lseek(d->fd, 44, SEEK_SET); }
	clock_gettime(CLOCK_MONOTONIC, &d->start);
	return 0;
}
static void nap(const struct dev *d, int64_t frames) { if (frames > 0) { struct timespec t = { frames / d->f.rate, frames % d->f.rate * 1000000000 / d->f.rate }; nanosleep(&t, NULL); } }
static int wav_room(struct dev *d, int n) { nap(d, d->done + n - since(&d->start) * d->f.rate / 1000000000 - d->f.buffer); return 0; }
static int wav_io(struct dev *d, char *p, int n)
{
	int64_t now = since(&d->start) * d->f.rate / 1000000000;
	if (d->dir == RXSND_OUT) {
		/* it ran dry: the clock starts anew, as a card would */
		if (now > d->done) { if (d->done) d->gaps++; clock_gettime(CLOCK_MONOTONIC, &d->start); d->done = now = 0; }
		wav_room(d, n);
		if (write(d->fd, p, (size_t)n * (size_t)d->frame) > 0) { d->bytes += (uint32_t)(n * d->frame); wav_head(d); }
	} else {
		nap(d, d->done + n - now);
		/* what the microphone hears: a quiet tone, so that a test can tell it from nothing */
		for (int i = 0; i < n; i++) for (int c = 0; c < d->f.channels; c++) { int16_t v = (d->done + i) / 50 % 2 ? 3000 : -3000; memcpy(p + (i * d->f.channels + c) * 2, &v, 2); }
	}
	d->done += n;
	return n;
}

/* ---- what mmdevapi calls ------------------------------------------------------------------------------------------- */

static void *snd_do_open(int dir, rx_sndfmt *f)
{
	struct dev *d = calloc(1, sizeof *d);
	const char *c = choice();
	if (!d) return NULL;
	d->dir = dir;
	d->f = *f;
	if (c && !strcmp(c, "none")) d->kind = NONE;
	else if (c && !strncmp(c, "file:", 5)) d->kind = wav_open(d) ? NONE : WAV;
	else if (c && !strcmp(c, "oss")) d->kind = oss_open(d) ? NONE : OSS;
	else d->kind = !alsa_open(d) ? ALSA : c || oss_open(d) ? NONE : OSS;
	if (d->kind == NONE) { free(d); return NULL; }
	*f = d->f;
	return d;
}
static void snd_do_close(void *h)
{
	struct dev *d = h;
	if (d->kind == ALSA) { snd_pcm_drop(d->pcm); snd_pcm_close(d->pcm); }
	else if (d->fd >= 0) close(d->fd);
	free(d);
}
static int RX_SYSV api_there(int dir, char *name, int n)
{
	rx_sndfmt f = { 48000, 2, 0, 480, 1920 };
	const char *c = choice();
	if (n > 0) snprintf(name, (size_t)n, "%s", dir == RXSND_IN ? "Microphone" : "Speakers");
	if (c && !strncmp(c, "file:", 5)) return 1;
	void *h = snd_do_open(dir, &f);
	if (!h) return 0;
	struct dev *d = h;
	if (d->kind == ALSA && n > 0) {
		/* the first card's name; a sound server has no card to ask, then it keeps the general name */
		snd_pcm_info_t *i;
		int card;
		char *s;
		snd_pcm_info_alloca(&i);
		if (snd_pcm_info(d->pcm, i) >= 0 && (card = snd_pcm_info_get_card(i)) >= 0 && !snd_card_get_name(card, &s)) { snprintf(name, (size_t)n, "%s (%s)", dir == RXSND_IN ? "Microphone" : "Speakers", s); free(s); }
	}
	snd_do_close(h);
	return 1;
}
static void *RX_SYSV api_open(int dir, rx_sndfmt *f) { return snd_do_open(dir, f); }
static int RX_SYSV api_room(void *h, int n) { struct dev *d = h; return d->kind == ALSA ? alsa_room(d, n) : d->kind == WAV ? wav_room(d, n) : oss_room(d, n); }
static int RX_SYSV api_io(void *h, const void *p, int n) { struct dev *d = h; char *q = (char *)(uintptr_t)p; return d->kind == ALSA ? alsa_io(d, q, n) : d->kind == OSS ? oss_io(d, q, n) : wav_io(d, q, n); }
static int RX_SYSV api_read(void *h, void *p, int n) { return api_io(h, p, n); }
static int RX_SYSV api_delay(void *h)
{
	struct dev *d = h;
	snd_pcm_sframes_t v = 0;
	int b;
	if (d->kind == ALSA) return snd_pcm_delay(d->pcm, &v) < 0 || v < 0 ? 0 : (int)v;
	if (d->kind == OSS) return d->dir == RXSND_OUT && ioctl(d->fd, SNDCTL_DSP_GETODELAY, &b) >= 0 ? b / d->frame : 0;
	int64_t w = d->done - since(&d->start) * d->f.rate / 1000000000;
	return w < 0 ? 0 : (int)w;
}
static int RX_SYSV api_gaps(void *h) { return ((struct dev *)h)->gaps; }
static void RX_SYSV api_close(void *h) { snd_do_close(h); }
static void RX_SYSV api_urgent(void)
{
	struct sched_param p = { .sched_priority = 5 };
	pthread_setname_np(pthread_self(), "win-sound");
	if (sched_setscheduler(0, SCHED_RR | SCHED_RESET_ON_FORK, &p)) setpriority(PRIO_PROCESS, 0, -11);
}
static const rx_snd_t table = { api_there, api_open, api_room, api_io, api_read, api_delay, api_gaps, api_close, api_urgent };
API const rx_snd_t *rx_snd(void) { return &table; }
