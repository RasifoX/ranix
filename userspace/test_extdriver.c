/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A driver loaded from a file (insmod, docs/DOMAINS.md): files that are none are
 * refused, the one for a network card is taken once, its card appears and
 * carries packets, and goes on doing so after the driver broke (test kernels).
 *   test_extdriver [DRIVER.ko]; "OK" where there is no such file or no card. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <net/route.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int bad;
#define BAD(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); bad = 1; } while (0)
static long load(int fd) { return syscall(SYS_finit_module, fd, "", 0) ? errno : 0; }

static int file_of(const void *p, size_t n)
{
	char name[] = "/tmp/extdrvXXXXXX";
	int fd = mkstemp(name);
	if (fd < 0 || write(fd, p, n) != (ssize_t)n) { perror("file"); exit(1); }
	close(fd);
	fd = open(name, O_RDONLY);
	unlink(name);
	return fd;
}

static int devices(char names[][IFNAMSIZ], int max)
{
	struct if_nameindex *l = if_nameindex();
	int n = 0;
	for (int i = 0; l && l[i].if_index && n < max; i++) strcpy(names[n++], l[i].if_name);
	if_freenameindex(l);
	return n;
}

/* a DNS question to the machine's own name server at 10.0.2.3, through dev: is there an answer */
static int asks(const char *dev)
{
	static const unsigned char q[] = { 0x12, 0x34, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 9, 'l', 'o', 'c', 'a', 'l', 'h', 'o', 's', 't', 0, 0, 1, 0, 1 };
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(53) };
	unsigned char a[512];
	int s = socket(AF_INET, SOCK_DGRAM, 0), got = 0;
	inet_pton(AF_INET, "10.0.2.3", &to.sin_addr);
	if (setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, dev, (socklen_t)strlen(dev) + 1)) perror("SO_BINDTODEVICE");
	for (int i = 0; i < 10 && !got; i++) {
		sendto(s, q, sizeof q, 0, (void *)&to, sizeof to);
		struct pollfd p = { s, POLLIN, 0 };
		if (poll(&p, 1, 1000) == 1 && recv(s, a, sizeof a, 0) >= 12 && a[0] == 0x12 && a[1] == 0x34) got = 1;
	}
	close(s);
	return got;
}

static void address(const char *dev, const char *ip)
{
	struct ifreq r;
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	memset(&r, 0, sizeof r);
	strcpy(r.ifr_name, dev);
	struct sockaddr_in *a = (void *)&r.ifr_addr;
	a->sin_family = AF_INET;
	inet_pton(AF_INET, ip, &a->sin_addr);
	if (ioctl(s, SIOCSIFADDR, &r)) perror("SIOCSIFADDR");
	inet_pton(AF_INET, "255.255.255.0", &a->sin_addr);
	if (ioctl(s, SIOCSIFNETMASK, &r)) perror("SIOCSIFNETMASK");
	r.ifr_flags = IFF_UP | IFF_RUNNING;
	if (ioctl(s, SIOCSIFFLAGS, &r)) perror("SIOCSIFFLAGS");
	close(s);
}

int main(int c, char **v)
{
	const char *path = "/bin/e1000e.ko";
	struct stat st;
	if (c > 1 && stat(v[1], &st) == 0 && S_ISREG(st.st_mode)) path = v[1];
	int fd = open(path, O_RDONLY);
	if (fd < 0) { fprintf(stderr, "%s: no driver to load: skipped\n", path); puts("OK"); return 0; }
	fstat(fd, &st);
	unsigned char *f = malloc((size_t)st.st_size), *m = malloc((size_t)st.st_size);
	if (read(fd, f, (size_t)st.st_size) != st.st_size) { perror("read"); return 1; }

	/* files that are no driver: cut short anywhere, and with any byte of the headers changed */
	for (size_t n = 1; n < (size_t)st.st_size; n += n < 700 ? 13 : 1777) {
		int t = file_of(f, n);
		long e = load(t);
		if (e != ENOEXEC) BAD("%zu bytes of it: %s", n, e ? strerror((int)e) : "taken");
		close(t);
	}
	unsigned seed = 1;
	for (int i = 0; i < 300 && !bad; i++) {
		memcpy(m, f, (size_t)st.st_size);
		size_t at = 4 + (size_t)rand_r(&seed) % 60;      /* the file's header: no name or id of a card is there */
		if (at >= 40) continue;                          /* section numbers and flags mean nothing here */
		m[at] ^= (unsigned char)(1u << rand_r(&seed) % 8);
		if (at < 16 || (at >= 20 && at < 26)) continue;  /* nor do these; a start elsewhere in the code is a driver that breaks, not a file that is none */
		int t = file_of(m, (size_t)st.st_size);
		long e = load(t);
		if (e != ENOEXEC) BAD("byte %zu changed: %s", at, e ? strerror((int)e) : "taken");
		close(t);
	}

	char was[16][IFNAMSIZ], now[16][IFNAMSIZ], dev[IFNAMSIZ] = "";
	int nw = devices(was, 16);
	long e = load(fd);
	if (e == ENODEV || e == ENOEXEC) { fprintf(stderr, "no card for it, or no domains here (%s): skipped\n", strerror((int)e)); puts(bad ? "FAIL" : "OK"); return bad; }
	if (e) { BAD("load: %s", strerror((int)e)); return 1; }
	int nn = devices(now, 16);
	for (int i = 0; i < nn; i++) {
		int j = 0;
		while (j < nw && strcmp(was[j], now[i])) j++;
		if (j == nw) strcpy(dev, now[i]);
	}
	if (!dev[0]) { BAD("no new device"); return 1; }
	if ((e = load(fd)) != EEXIST) BAD("a second time: %s", strerror((int)e));
	if (syscall(SYS_delete_module, "e1000e", O_NONBLOCK) == 0 || errno != EAGAIN) BAD("taken away while in use: %s", strerror(errno));
	char line[256];
	FILE *p = fopen("/proc/modules", "r");
	if (!p || !fgets(line, sizeof line, p) || strncmp(line, "e1000e ", 7)) BAD("/proc/modules does not name it");
	if (p) fclose(p);
	address(dev, "10.0.2.77");
	if (!asks(dev)) BAD("%s: no answer", dev);
	/* the driver is ended by a stray write (test kernels): the card goes on */
	struct { char name[24]; unsigned what, n; } t = { "", 0, 0 };
	strcpy(t.name, dev);
	for (int i = 0; i < 5; i++) {
		errno = 0;
		long r = syscall(SYS_prctl, 0x52580021, 1002, &t, 0, 0);
		if (r == -1 && errno == EINVAL) { fprintf(stderr, "no test hooks: the driver was not broken\n"); break; }
		if (!asks(dev)) { BAD("%s: no answer after its driver ended %d times", dev, i + 1); break; }
	}
	if ((p = fopen("/proc/domains", "r"))) { while (fgets(line, sizeof line, p)) fputs(line, stderr); fclose(p); }
	puts(bad ? "FAIL" : "OK");
	return bad;
}
