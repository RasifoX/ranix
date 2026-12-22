/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* SNDCTL_DSP_GETOPTR's ptr shows progress also when the whole buffer was heard
 * between two looks. It is a place in the buffer, so a full turn is the same
 * place again, and ALSA's oss plugin, which goes by ptr alone, waited for good
 * after any stall longer than its buffer. Every step adds up to what was heard:
 * for a buffer looked at once it is empty, and for a player that sleeps 200 ms
 * in the middle of its second. No sound device, nothing to test. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/soundcard.h>
#include <time.h>
#include <unistd.h>

static char buf[1 << 16];

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int dsp(int flags, int chans, int rate, int log2, int count)
{
	int fd = open("/dev/dsp", O_WRONLY | flags), v = count << 16 | log2, fmt = AFMT_S16_LE, c = chans, r = rate;
	if (fd < 0) return -1;
	if (ioctl(fd, SNDCTL_DSP_SETFRAGMENT, &v) || ioctl(fd, SNDCTL_DSP_SETFMT, &fmt) ||
	    ioctl(fd, SNDCTL_DSP_CHANNELS, &c) || ioctl(fd, SNDCTL_DSP_SPEED, &r) || c != chans || r != rate) {
		close(fd);
		return -1;
	}
	return fd;
}

/* the whole buffer is heard before anybody looks */
static int whole(int chans, int rate, int log2, int count)
{
	int fd = dsp(0, chans, rate, log2, count), v = 0, size = count << log2;
	struct count_info a, b, c;
	if (fd < 0) { printf("FAIL /dev/dsp errno %d\n", errno); return 1; }
	ioctl(fd, SNDCTL_DSP_SETTRIGGER, &v);                     /* held: nothing is heard yet */
	if (write(fd, buf, (size_t)size) != size || ioctl(fd, SNDCTL_DSP_GETOPTR, &a)) { puts("FAIL write"); return 1; }
	v = PCM_ENABLE_OUTPUT;
	ioctl(fd, SNDCTL_DSP_SETTRIGGER, &v);
	usleep((useconds_t)((long)size * 1000000 / (rate * chans * 2) + 150000));
	ioctl(fd, SNDCTL_DSP_GETOPTR, &b);
	ioctl(fd, SNDCTL_DSP_GETOPTR, &c);
	int s1 = (b.ptr - a.ptr + size) % size, s2 = (c.ptr - b.ptr + size) % size;
	struct pollfd p = { fd, POLLOUT, 0 };
	int room = poll(&p, 1, 0) == 1;
	close(fd);
	if (s1 && s1 + s2 == c.bytes - a.bytes && c.bytes - a.bytes == size && room) return 0;
	printf("FAIL %d channels %d Hz %d x %d: heard %d, steps %d + %d, room %d\n", chans, rate, count, 1 << log2, c.bytes - a.bytes, s1, s2, room);
	return 1;
}

/* one second, by a player that knows only ptr and stalls once for longer than its buffer lasts */
static int stalled(void)
{
	int fd = dsp(O_NONBLOCK, 2, 48000, 12, 4), last = 0, slept = 0;
	long size = 4 << 12, total = 12 * size, sent = 0, heard = 0;
	struct count_info o;
	double t0 = now(), took;
	if (fd < 0) { printf("FAIL /dev/dsp errno %d\n", errno); return 1; }
	while ((took = now() - t0) < 5 && heard < total) {
		ssize_t n = sent < total ? write(fd, buf, (size_t)(total - sent < size ? total - sent : size)) : 0;
		if (n > 0) sent += n;
		if (ioctl(fd, SNDCTL_DSP_GETOPTR, &o)) { printf("FAIL GETOPTR errno %d\n", errno); return 1; }
		heard += (o.ptr - last + size) % size;
		last = o.ptr;
		usleep(!slept && heard > total / 3 ? 200000 : 5000);
		if (heard > total / 3) slept = 1;
	}
	close(fd);
	if (heard == total && took < 2.5) return 0;
	printf("FAIL a 200 ms stall: %ld of %ld bytes heard by ptr, %d by bytes, %.2f s\n", heard, total, o.bytes, took);
	return 1;
}

int main(void)
{
	if (access("/dev/dsp", F_OK)) { puts("OK"); return 0; }
	if (whole(2, 44100, 12, 4) || whole(2, 48000, 11, 8) || whole(1, 48000, 12, 2) || stalled()) return 1;
	puts("OK");
	return 0;
}
