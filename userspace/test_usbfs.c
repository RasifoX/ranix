/* SPDX-License-Identifier: EUPL-1.2 */
/* /dev/bus/usb and /sys/bus/usb/devices as libusb uses them. Without a USB device: SKIP.
 * With QEMU's usb-serial (0403:6001) the driver lets go, transfers go both ways if its other
 * end sends back what it gets (ECHO in argv[1]), and one that nobody answers is cancelled. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

struct urb { unsigned char type, endpoint; int status; unsigned flags; void *buffer; int buffer_length, actual_length, start_frame, packets, error_count; unsigned signr; void *context; };
struct ctrl { uint8_t rtype, req; uint16_t val, idx, len; uint32_t ms; void *data; };
struct bulk { unsigned ep, len, ms; void *data; };
struct deep { int iface, code; void *data; };
#define U_CONTROL _IOWR('U', 0, struct ctrl)
#define U_BULK    _IOWR('U', 2, struct bulk)
#define U_SUBMIT  _IOR('U', 10, struct urb)
#define U_DISCARD _IO('U', 11)
#define U_REAP    _IOW('U', 12, void *)
#define U_REAPND  _IOW('U', 13, void *)
#define U_CLAIM   _IOR('U', 15, unsigned)
#define U_RELEASE _IOR('U', 16, unsigned)
#define U_IOCTL   _IOWR('U', 18, struct deep)
#define U_RESET   _IO('U', 20)
#define U_CLEAR   _IOR('U', 21, unsigned)
#define U_CAPS    _IOR('U', 26, uint32_t)

static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf(" (errno %d)\n", errno); bad++; } } while (0)

static int text(const char *dev, const char *name, char *out, int cap)
{
	char p[300];
	snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/%s", dev, name);
	int fd = open(p, O_RDONLY), n = fd < 0 ? -1 : (int)read(fd, out, (size_t)cap - 1);
	if (fd >= 0) close(fd);
	out[n < 0 ? 0 : n] = 0;
	return n;
}
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }

static void serial(int fd, int echo)
{
	unsigned iface = 0;
	errno = 0;
	CHECK(ioctl(fd, U_CLAIM, &iface) == -1 && errno == EBUSY, "an interface a driver has can be claimed");
	struct deep off = { 0, _IO('U', 22), NULL }, on = { 0, _IO('U', 23), NULL };
	CHECK(!access("/dev/ttyUSB0", F_OK), "/dev/ttyUSB0 is not there");      /* asked for once: a remembered name must go too */
	CHECK(!ioctl(fd, U_IOCTL, &off), "the serial driver does not let go");
	CHECK(access("/dev/ttyUSB0", F_OK), "/dev/ttyUSB0 is still there");
	if (ioctl(fd, U_CLAIM, &iface)) { CHECK(0, "claim"); return; }
	struct ctrl c = { 0x40, 0, 0, 0, 0, 1000, NULL };
	CHECK(ioctl(fd, U_CONTROL, &c) == 0, "a request of the vendor's");
	static unsigned char in[3][512], out[4096];
	struct urb r[3], *got = NULL;
	for (int i = 0; i < 3; i++) {
		r[i] = (struct urb){ .type = 3, .endpoint = 0x81, .buffer = in[i], .buffer_length = 64, .context = &r[i] };
		CHECK(!ioctl(fd, U_SUBMIT, &r[i]), "submit %d", i);
	}
	errno = 0;
	/* the middle one first: the others must live on */
	CHECK(!ioctl(fd, U_DISCARD, &r[1]), "discard");
	CHECK(!ioctl(fd, U_REAP, &got) && got == &r[1] && got->status == -ENOENT, "the cancelled one comes back");
	struct pollfd p = { fd, POLLOUT, 0 };
	if (echo) {
		memcpy(out, "hello, wire", 11);
		struct bulk w = { 0x02, 11, 1000, out };
		CHECK(ioctl(fd, U_BULK, &w) == 11, "a bulk write");
		int n = 0;
		char all[256];
		while (n < 11 && poll(&p, 1, 3000) == 1) {
			if (ioctl(fd, U_REAPND, &got)) { CHECK(0, "reap"); break; }
			CHECK(got->status == 0, "status %d", got->status);
			for (int k = 2; k < got->actual_length && n < 200; k++) all[n++] = (char)((unsigned char *)got->buffer)[k];
			CHECK(!ioctl(fd, U_SUBMIT, got), "submit again");
		}
		CHECK(n == 11 && !memcmp(all, "hello, wire", 11), "what came back: %d bytes", n);
		/* more than one packet and more than one URB, ten times over the ring; QEMU's adapter holds 384 bytes and
		 * loses what comes on top, to its kernel driver too */
		for (int turn = 0, size = 300; turn < 10; turn++) {
			for (int i = 0; i < size; i++) out[i] = (unsigned char)(i * 7);
			w.len = (unsigned)size;
			CHECK(ioctl(fd, U_BULK, &w) == size, "a write of %d", size);
			int good = 0, wrong = 0;
			while (good + wrong < size && poll(&p, 1, 3000) == 1) {
				if (ioctl(fd, U_REAPND, &got)) { CHECK(0, "reap"); break; }
				for (int k = 2; k < got->actual_length; k++) if (((unsigned char *)got->buffer)[k] == (unsigned char)((good + wrong) * 7)) good++; else wrong++;
				if (ioctl(fd, U_SUBMIT, got)) { CHECK(0, "submit again, status %d, %d bytes", got->status, got->actual_length); break; }
			}
			CHECK(good == size, "answer %d: %d right, %d wrong", turn, good, wrong);
		}
	}
	int left = 0;
	for (int i = 0; i < 3; i += 2) left += !ioctl(fd, U_DISCARD, &r[i]);
	for (int i = 0; i < left; i++) CHECK(!ioctl(fd, U_REAP, &got), "reap at the end");
	errno = 0;
	CHECK(ioctl(fd, U_REAPND, &got) == -1 && errno == EAGAIN, "nothing is left");
	struct bulk q = { 0x81, 64, 200, in[0] };
	double t = now();
	errno = 0;
	CHECK(ioctl(fd, U_BULK, &q) == -1 && errno == ETIMEDOUT, "a read that nobody answers");
	CHECK(now() - t < 1, "it took %.1f s", now() - t);
	unsigned ep = 0x81;
	CHECK(!ioctl(fd, U_CLEAR, &ep), "clear halt");
	CHECK(!ioctl(fd, U_RESET), "reset");
	struct urb bad_urb = { .type = 0, .endpoint = 0x81, .buffer = in[0], .buffer_length = 64 };
	errno = 0;
	CHECK(ioctl(fd, U_SUBMIT, &bad_urb) == -1 && errno == EINVAL, "an isochronous one is refused");
	CHECK(!ioctl(fd, U_SUBMIT, &r[0]), "submit after the reset");      /* release ends it */
	CHECK(!ioctl(fd, U_RELEASE, &iface), "release");
	CHECK(!ioctl(fd, U_REAP, &got) && got == &r[0], "it ended with the release");
	CHECK(!ioctl(fd, U_IOCTL, &on), "the driver comes back");
	CHECK(!access("/dev/ttyUSB0", F_OK), "/dev/ttyUSB0 is not there again");
}

int main(int argc, char **argv)
{
	int seen = 0, tried = 0, echo = argc > 1 && !strcmp(argv[1], "ECHO");
	for (int i = 0; i < 30 && access("/sys/bus/usb/devices", F_OK); i++) usleep(100000);
	DIR *d = opendir("/sys/bus/usb/devices");
	struct dirent *e;
	while (d && (e = readdir(d))) {
		char s[64], v[64], q[64], path[64];
		static unsigned char a[32768], b[32768];
		if (e->d_name[0] == '.' || strchr(e->d_name, ':')) continue;
		seen++;
		text(e->d_name, "busnum", s, sizeof s);
		int bus = atoi(s);
		text(e->d_name, "devnum", s, sizeof s);
		int num = atoi(s);
		text(e->d_name, "idVendor", v, sizeof v);
		text(e->d_name, "idProduct", q, sizeof q);
		snprintf(path, sizeof path, "/dev/bus/usb/%03d/%03d", bus, num);
		int fd = open(path, O_RDWR);
		CHECK(fd >= 0, "%s: open %s", e->d_name, path);
		if (fd < 0) continue;
		struct stat st;
		fstat(fd, &st);
		CHECK(major(st.st_rdev) == 189 && (int)minor(st.st_rdev) == (bus - 1) * 128 + num - 1, "%s: number %u:%u", path, major(st.st_rdev), minor(st.st_rdev));
		int n = (int)read(fd, a, sizeof a), m = text(e->d_name, "descriptors", (char *)b, sizeof b);
		CHECK(n >= 27 && n == m && !memcmp(a, b, (size_t)n) && a[0] == 18 && a[1] == 1, "%s: descriptors %d and %d", path, n, m);
		CHECK(strtoul(v, NULL, 16) == (unsigned)(a[8] | a[9] << 8), "%s: vendor %s", path, v);
		uint32_t caps = 0;
		CHECK(!ioctl(fd, U_CAPS, &caps) && caps & 4, "%s: capabilities 0x%x", path, caps);
		struct ctrl c = { 0x80, 6, 0x0100, 0, 18, 1000, b };
		memset(b, 0, 18);
		CHECK(ioctl(fd, U_CONTROL, &c) == 18 && !memcmp(a, b, 18), "%s: its descriptor by a control transfer", path);
		unsigned char s8[8 + 18] = { 0x80, 6, 0, 1, 0, 0, 18, 0 };
		struct urb u = { .type = 2, .buffer = s8, .buffer_length = sizeof s8 }, *got = NULL;
		CHECK(!ioctl(fd, U_SUBMIT, &u) && !ioctl(fd, U_REAP, &got) && got == &u && u.actual_length == 18 && !memcmp(s8 + 8, a, 18), "%s: the same as a URB", path);
		printf("%s %.4s:%.4s %d bytes\n", e->d_name, v, q, n);
		if (!strncmp(v, "0403", 4) && !strncmp(q, "6001", 4)) { serial(fd, echo); tried = 1; }
		close(fd);
	}
	if (d) closedir(d);
	if (!seen) { printf("SKIP: no USB device\n"); return 0; }
	printf("%s\n", bad ? "FAIL" : tried ? "OK" : "OK (no serial adapter)");
	return bad != 0;
}
