/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The configuration space of each PCI function, read by several threads at once
 * through /sys/bus/pci/devices/ADDRESS/config: every read gives that function's own
 * ids and class, never another one's. Written from sysfs-pci and PCI 3.0, 6.1. */
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define DIR_ "/sys/bus/pci/devices"
#define MAXF 32
#define NT   4
#define ROUNDS 1000   /* each read is up to 128 port accesses, a way out of a virtual machine each */

static int fd[MAXF], n;
static uint32_t id[MAXF], cls[MAXF];
static atomic_ulong wrong, failed;
static pthread_barrier_t bar;

static void *reader(void *arg)
{
	unsigned k = (unsigned)(uintptr_t)arg;
	pthread_barrier_wait(&bar);
	for (unsigned r = 0; r < ROUNDS; r++) {
		unsigned i = (k + r) % (unsigned)n;
		uint32_t w[4];
		if (pread(fd[i], w, sizeof(w), 0) != (ssize_t)sizeof(w)) { failed++; continue; }
		if (w[0] != id[i] || w[2] != cls[i]) wrong++;
	}
	return NULL;
}

int main(void)
{
	DIR *d = opendir(DIR_);
	struct dirent *e;
	pthread_t t[NT];
	if (!d) { puts("skipped: no " DIR_); return 0; }
	while (n < MAXF && (e = readdir(d))) {
		char p[300];
		uint32_t w[4];
		if (e->d_name[0] == '.') continue;
		snprintf(p, sizeof(p), DIR_ "/%s/config", e->d_name);
		if ((fd[n] = open(p, O_RDONLY)) < 0) continue;
		if (pread(fd[n], w, sizeof(w), 0) != (ssize_t)sizeof(w)) { close(fd[n]); continue; }
		id[n] = w[0];
		cls[n++] = w[2];
	}
	closedir(d);
	if (n < 2) { puts("skipped: fewer than two PCI functions"); return 0; }
	pthread_barrier_init(&bar, NULL, NT);
	for (unsigned k = 0; k < NT; k++) pthread_create(&t[k], NULL, reader, (void *)(uintptr_t)k);
	for (unsigned k = 0; k < NT; k++) pthread_join(t[k], NULL);
	if (wrong || failed) {
		printf("FAIL %lu of %d reads gave another function's registers, %lu failed\n", (unsigned long)wrong, NT * ROUNDS, (unsigned long)failed);
		return 1;
	}
	puts("OK");
	return 0;
}
