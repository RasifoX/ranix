/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Several threads write one open /dev/dsp at once, in pieces that do not
 * divide the ring, while its format is asked: every write takes all its bytes
 * and the device still plays afterwards. SKIP without a sound device. */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

static int fd;
static volatile int stop, bad;
static void *writer(void *a)
{
	static char b[60000];
	size_t n = 20011 + 13000 * (size_t)(long)a;
	while (!stop) {
		ssize_t r = write(fd, b, n);
		if (r != (ssize_t)n) bad = r < 0 ? errno : -1;
	}
	return NULL;
}

int main(void)
{
	fd = open("/dev/dsp", O_WRONLY);
	if (fd < 0) { printf("SKIP /dev/dsp: %s\n", strerror(errno)); return 0; }
	int rate = 192000;
	ioctl(fd, _IOWR('P', 2, int), &rate);
	pthread_t t[4];
	for (long i = 0; i < 4; i++) pthread_create(&t[i], NULL, writer, (void *)i);
	sleep(12);
	stop = 1;
	for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
	static char b[4096];
	if (write(fd, b, sizeof(b)) != (ssize_t)sizeof(b)) bad = errno;
	close(fd);
	if (bad) printf("FAIL a write: %d\n", bad); else puts("OK");
	return bad != 0;
}
