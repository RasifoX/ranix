/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* File I/O buffers belong to the caller: every syscall that hands a buffer to
 * a file, a socket, a pipe or a device refuses an address outside user space
 * with EFAULT, whatever file is behind the descriptor (test_kbufcopy: the
 * kernel's own copies between descriptors).
 *   K. read/write and the p, v, pv and pv2 forms; pipes, /dev/zero,
 *      /dev/urandom, /dev/null, tmpfs and the root filesystem, unix stream and
 *      datagram sockets, UDP, netlink, eventfd, timerfd, signalfd, inotify,
 *      procfs (stat, uid_map, oom_score_adj, mem), a pty pair, a message
 *      queue, /dev/kmsg; send/recv, sendto/recvfrom, sendmsg/recvmsg,
 *      sendmmsg/recvmmsg; io_uring READ, WRITE, READV, WRITEV, SEND, RECV;
 *      vmsplice; getdents64, readlink, ioctl results; the offset pointers of
 *      sendfile, splice and copy_file_range.
 * Each case runs in a forked child so a kernel fault shows as one FAIL line.
 * Prints FAIL lines, then OK. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/sendfile.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

/* An address in the kernel image: outside user space on every port. Nothing
 * is written there unless a check is missing, and then the guest faults. */
#if UINTPTR_MAX > 0xffffffffu
#define KADDR ((void *)0xffffffff80100000ULL)
#else
#define KADDR ((void *)0x80100000UL)
#endif

#ifndef SYS_io_uring_setup
#define SYS_io_uring_setup 425
#define SYS_io_uring_enter 426
#endif
#ifndef RWF_NOWAIT
#define RWF_NOWAIT 0x08
#endif
/* musl has no wrappers: offset as two longs, as the syscall takes it */
static long pv2(long nr, int fd, const struct iovec *v, int n, long off, int flags)
{
	return syscall(nr, fd, v, n, off, off < 0 ? -1L : 0L, flags);
}
#define preadv2(fd, v, n, off, fl)  pv2(SYS_preadv2, fd, v, n, off, fl)
#define pwritev2(fd, v, n, off, fl) pv2(SYS_pwritev2, fd, v, n, off, fl)

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); fails++; } while (0)
/* r must be -1 with errno EFAULT */
#define EF(what, call) do { errno = 0; long r_ = (long)(call); \
	if (r_ != -1 || errno != EFAULT) FAIL("%s: %ld errno %d, want EFAULT", what, r_, errno); } while (0)

static const char *TMPF = "/tmp/fopkbuf.dat";
static const char DATA[] = "0123456789abcdefghijklmnopqrstuv";   /* 32 bytes */

static int mkfile(const char *p)
{
	int fd = open(p, O_CREAT | O_TRUNC | O_RDWR, 0644);
	if (fd < 0 || write(fd, DATA, 32) != 32) return -1;
	lseek(fd, 0, SEEK_SET);
	return fd;
}

/* the read and write family on one descriptor; rd/wr say which apply */
static void rw_family(const char *name, int fd, int rd, int wr, int positioned)
{
	char w[96];
	struct iovec kv = { KADDR, 16 };
	if (rd) {
		snprintf(w, sizeof w, "%s read", name);   EF(w, read(fd, KADDR, 16));
		snprintf(w, sizeof w, "%s readv", name);  EF(w, readv(fd, &kv, 1));
		snprintf(w, sizeof w, "%s preadv2 -1", name); EF(w, preadv2(fd, &kv, 1, -1, 0));
	}
	if (wr) {
		snprintf(w, sizeof w, "%s write", name);  EF(w, write(fd, KADDR, 16));
		snprintf(w, sizeof w, "%s writev", name); EF(w, writev(fd, &kv, 1));
		snprintf(w, sizeof w, "%s pwritev2 -1", name); EF(w, pwritev2(fd, &kv, 1, -1, 0));
	}
	if (!positioned) return;
	if (rd) {
		snprintf(w, sizeof w, "%s pread", name);  EF(w, pread(fd, KADDR, 16, 0));
		snprintf(w, sizeof w, "%s preadv", name); EF(w, preadv(fd, &kv, 1, 0));
		snprintf(w, sizeof w, "%s preadv2 nowait", name); EF(w, preadv2(fd, &kv, 1, 0, RWF_NOWAIT));
	}
	if (wr) {
		snprintf(w, sizeof w, "%s pwrite", name);  EF(w, pwrite(fd, KADDR, 16, 0));
		snprintf(w, sizeof w, "%s pwritev", name); EF(w, pwritev(fd, &kv, 1, 0));
	}
}

static void k_files(void)
{
	int fd = mkfile(TMPF);
	if (fd < 0) { FAIL("tmpfs file"); return; }
	rw_family("tmpfs", fd, 1, 1, 1);
	char b[32];
	if (pread(fd, b, 32, 0) != 32 || memcmp(b, DATA, 32)) FAIL("tmpfs file changed");
	close(fd);
	unlink(TMPF);
	const char *ro[] = { "/proc/self/exe", "/proc/self/stat", "/proc/self/uid_map", "/dev/zero", "/dev/urandom" };
	for (unsigned i = 0; i < sizeof ro / sizeof ro[0]; i++) {
		fd = open(ro[i], O_RDONLY);
		if (fd < 0) { FAIL("open %s: %d", ro[i], errno); continue; }
		rw_family(ro[i], fd, 1, 0, i < 3);   /* devices: no pread on some systems */
		close(fd);
	}
	fd = open("/dev/null", O_WRONLY);
	if (fd >= 0) { rw_family("/dev/null", fd, 0, 1, 0); close(fd); }
	fd = open("/proc/self/oom_score_adj", O_WRONLY);
	if (fd >= 0) { EF("oom_score_adj write", write(fd, KADDR, 2)); close(fd); }
	fd = open("/proc/self/mem", O_RDWR);
	if (fd >= 0) {
		EF("/proc/self/mem pread", pread(fd, KADDR, 16, (off_t)(uintptr_t)DATA));
		EF("/proc/self/mem pwrite", pwrite(fd, KADDR, 16, (off_t)(uintptr_t)b));
		close(fd);
	}
	if (geteuid() == 0 && (fd = open("/dev/kmsg", O_RDWR | O_NONBLOCK)) >= 0) {
		EF("/dev/kmsg write", write(fd, KADDR, 16));
		EF("/dev/kmsg read", read(fd, KADDR, 4096));
		close(fd);
	}
}

static void k_pipe(void)
{
	int p[2];
	if (pipe(p)) { FAIL("pipe"); return; }
	if (write(p[1], DATA, 32) != 32) FAIL("pipe fill");
	rw_family("pipe", p[0], 1, 0, 0);
	rw_family("pipe", p[1], 0, 1, 0);
	int n = -1;
	EF("FIONREAD", ioctl(p[0], FIONREAD, KADDR));
	if (ioctl(p[0], FIONREAD, &n) || n != 32) FAIL("pipe lost data: %d", n);
	struct iovec kv = { KADDR, 16 };
	EF("vmsplice", vmsplice(p[1], &kv, 1, 0));
	close(p[0]);
	close(p[1]);
}

static void sock_family(const char *name, int a, int b)
{
	char w[96];
	struct iovec kv = { KADDR, 16 };
	struct msghdr m = { .msg_iov = &kv, .msg_iovlen = 1 };
	struct mmsghdr mm = { .msg_hdr = m };
	snprintf(w, sizeof w, "%s send", name);    EF(w, send(a, KADDR, 16, 0));
	snprintf(w, sizeof w, "%s sendmsg", name); EF(w, sendmsg(a, &m, 0));
	snprintf(w, sizeof w, "%s sendmmsg", name); EF(w, sendmmsg(a, &mm, 1, 0));
	snprintf(w, sizeof w, "%s write", name);   EF(w, write(a, KADDR, 16));
	for (int i = 0; i < 6; i++)
		if (send(a, DATA, 32, 0) != 32) { FAIL("%s fill", name); break; }
	snprintf(w, sizeof w, "%s recv", name);    EF(w, recv(b, KADDR, 16, MSG_DONTWAIT));
	snprintf(w, sizeof w, "%s recvfrom", name); EF(w, recvfrom(b, KADDR, 16, MSG_DONTWAIT, NULL, NULL));
	snprintf(w, sizeof w, "%s recvmsg", name); EF(w, recvmsg(b, &m, MSG_DONTWAIT));
	snprintf(w, sizeof w, "%s recvmmsg", name); EF(w, recvmmsg(b, &mm, 1, MSG_DONTWAIT, NULL));
	snprintf(w, sizeof w, "%s read", name);    EF(w, read(b, KADDR, 16));
	snprintf(w, sizeof w, "%s readv", name);   EF(w, readv(b, &kv, 1));
}

static void k_sockets(void)
{
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0) { sock_family("unix stream", sv[0], sv[1]); close(sv[0]); close(sv[1]); }
	else FAIL("socketpair stream");
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0) { sock_family("unix dgram", sv[0], sv[1]); close(sv[0]); close(sv[1]); }
	else FAIL("socketpair dgram");
	int u = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t al = sizeof a;
	if (u < 0 || bind(u, (void *)&a, sizeof a) || getsockname(u, (void *)&a, &al) || connect(u, (void *)&a, sizeof a)) {
		FAIL("udp setup: %d", errno);
	} else {
		EF("udp sendto", sendto(u, KADDR, 16, 0, (void *)&a, sizeof a));
		sock_family("udp", u, u);
	}
	if (u >= 0) close(u);
}

static void k_netlink(void)
{
	int s = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (s < 0) { FAIL("netlink socket: %d", errno); return; }
	EF("netlink send", send(s, KADDR, 32, 0));
	EF("netlink write", write(s, KADDR, 32));
	struct { struct nlmsghdr h; struct rtgenmsg g; } req = {
		{ .nlmsg_len = sizeof req, .nlmsg_type = RTM_GETLINK, .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP, .nlmsg_seq = 1 },
		{ .rtgen_family = AF_UNSPEC } };
	for (int i = 0; i < 3; i++)
		if (send(s, &req, sizeof req, 0) != (ssize_t)sizeof req) FAIL("netlink request");
	EF("netlink recv", recv(s, KADDR, 4096, MSG_DONTWAIT));
	EF("netlink read", read(s, KADDR, 4096));
	struct iovec kv = { KADDR, 4096 };
	struct msghdr m = { .msg_iov = &kv, .msg_iovlen = 1 };
	EF("netlink recvmsg", recvmsg(s, &m, MSG_DONTWAIT));
	close(s);
}

static void k_eventfds(void)
{
	int e = eventfd(0, EFD_NONBLOCK);
	if (e < 0) { FAIL("eventfd"); return; }
	EF("eventfd write", write(e, KADDR, 8));
	uint64_t one = 1;
	if (write(e, &one, 8) != 8) FAIL("eventfd add");
	EF("eventfd read", read(e, KADDR, 8));
	close(e);

	int t = timerfd_create(CLOCK_MONOTONIC, 0);
	struct itimerspec its = { .it_value = { 0, 1000 } };
	if (t < 0 || timerfd_settime(t, 0, &its, NULL)) { FAIL("timerfd"); }
	else { usleep(2000); EF("timerfd read", read(t, KADDR, 8)); close(t); }

	sigset_t ss;
	sigemptyset(&ss);
	sigaddset(&ss, SIGUSR1);
	sigprocmask(SIG_BLOCK, &ss, NULL);
	int sf = signalfd(-1, &ss, 0);
	if (sf < 0) { FAIL("signalfd"); }
	else { raise(SIGUSR1); EF("signalfd read", read(sf, KADDR, sizeof(struct signalfd_siginfo))); close(sf); }

	int in = inotify_init1(IN_NONBLOCK);
	if (in < 0 || inotify_add_watch(in, "/tmp", IN_CREATE) < 0) { FAIL("inotify"); return; }
	int f = open("/tmp/fopkbuf.ino", O_CREAT | O_WRONLY, 0644);
	if (f >= 0) close(f);
	unlink("/tmp/fopkbuf.ino");
	EF("inotify read", read(in, KADDR, 4096));
	close(in);
}

static void k_pty_mq(void)
{
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0 || grantpt(m) || unlockpt(m)) { FAIL("pty"); return; }
	int s = open(ptsname(m), O_RDWR | O_NOCTTY);
	if (s < 0) { FAIL("pty slave"); close(m); return; }
	EF("pty master write", write(m, KADDR, 16));
	EF("pty slave write", write(s, KADDR, 16));
	EF("pty TCGETS", ioctl(s, TCGETS, KADDR));
	if (write(m, "line\n", 5) != 5) FAIL("pty feed");
	usleep(10000);
	EF("pty slave read", read(s, KADDR, 16));
	if (write(s, "back\n", 5) != 5) FAIL("pty feed back");
	usleep(10000);
	EF("pty master read", read(m, KADDR, 16));
	close(s);
	close(m);

	struct mq_attr at = { .mq_maxmsg = 4, .mq_msgsize = 32 };
	mq_unlink("/fopkbuf");
	mqd_t q = mq_open("/fopkbuf", O_CREAT | O_RDWR | O_NONBLOCK, 0600, &at);
	if (q == (mqd_t)-1) { FAIL("mq_open: %d", errno); return; }
	EF("mq_send", mq_send(q, KADDR, 16, 0));
	if (mq_send(q, DATA, 16, 0)) FAIL("mq fill");
	EF("mq_receive", mq_receive(q, KADDR, 32, NULL));
	EF("mq fd read", read((int)q, KADDR, 64));
	mq_close(q);
	mq_unlink("/fopkbuf");
}

static void k_dirs_offsets(void)
{
	int d = open("/", O_RDONLY | O_DIRECTORY);
	EF("getdents64", syscall(SYS_getdents64, d, KADDR, 4096));
	close(d);
	EF("readlink", readlink("/proc/self/exe", KADDR, 64));
	int in = mkfile(TMPF), out = open("/tmp/fopkbuf.out", O_CREAT | O_TRUNC | O_RDWR, 0644);
	int p[2];
	if (in < 0 || out < 0 || pipe(p)) { FAIL("offsets setup"); return; }
	EF("sendfile offset", sendfile(out, in, KADDR, 16));
	EF("splice offset", splice(in, KADDR, p[1], NULL, 16, 0));
	EF("copy_file_range offset", syscall(SYS_copy_file_range, in, KADDR, out, NULL, 16, 0));
	close(p[0]); close(p[1]); close(in); close(out);
	unlink(TMPF);
	unlink("/tmp/fopkbuf.out");
}

/* ── io_uring: one SQE at a time ─────────────────────────────── */
struct sqe { uint8_t opcode, flags; uint16_t ioprio; int32_t fd; uint64_t off, addr; uint32_t len, rw_flags;
             uint64_t user_data; uint16_t buf_index, personality; int32_t splice_fd_in; uint64_t pad[2]; };
struct cqe { uint64_t user_data; int32_t res; uint32_t flags; };
struct uparams { uint32_t sq_entries, cq_entries, flags, sq_thread_cpu, sq_thread_idle, features, wq_fd, resv[3];
                 uint32_t sq_off[10]; uint32_t cq_off[10]; };
static struct { int fd; struct uparams p; uint8_t *sq, *cq; struct sqe *sqes; } R;
#define SQ(i) ((volatile uint32_t *)(R.sq + R.p.sq_off[i]))
#define CQ(i) ((volatile uint32_t *)(R.cq + R.p.cq_off[i]))

static int ring_open(void)
{
	R.fd = (int)syscall(SYS_io_uring_setup, 4, &R.p);
	if (R.fd < 0) return -1;
	R.sq = mmap(NULL, R.p.sq_off[6] + R.p.sq_entries * 4, PROT_READ | PROT_WRITE, MAP_SHARED, R.fd, 0);
	R.cq = mmap(NULL, R.p.cq_off[5] + R.p.cq_entries * sizeof(struct cqe), PROT_READ | PROT_WRITE, MAP_SHARED, R.fd, 0x8000000);
	R.sqes = mmap(NULL, R.p.sq_entries * sizeof(struct sqe), PROT_READ | PROT_WRITE, MAP_SHARED, R.fd, 0x10000000);
	return R.sq == MAP_FAILED || R.cq == MAP_FAILED || R.sqes == MAP_FAILED ? -1 : 0;
}

static int run1(int op, int fd, uint64_t off, const void *addr, uint32_t len)
{
	uint32_t t = *SQ(1), mask = *SQ(2);
	memset(&R.sqes[0], 0, sizeof R.sqes[0]);
	R.sqes[0].opcode = (uint8_t)op; R.sqes[0].fd = fd; R.sqes[0].off = off;
	R.sqes[0].addr = (uintptr_t)addr; R.sqes[0].len = len;
	((volatile uint32_t *)(R.sq + R.p.sq_off[6]))[t & mask] = 0;
	__sync_synchronize();
	*SQ(1) = t + 1;
	if (syscall(SYS_io_uring_enter, R.fd, 1, 1, 1, NULL, 0) != 1) return 1000000;
	uint32_t h = *CQ(0);
	if (h == *CQ(1)) return 1000001;
	int res = ((struct cqe *)(R.cq + R.p.cq_off[5]))[h & *CQ(2)].res;
	*CQ(0) = h + 1;
	return res;
}

static void k_uring(void)
{
	if (ring_open()) { FAIL("io_uring setup: %d", errno); return; }
	int fd = mkfile(TMPF), sv[2];
	if (fd < 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) { FAIL("uring setup"); return; }
	struct iovec kv = { KADDR, 16 };
	struct { int op; int fd; const void *a; uint32_t len; const char *name; } c[] = {
		{ 22, fd, KADDR, 16, "READ" }, { 23, fd, KADDR, 16, "WRITE" },
		{ 1, fd, &kv, 1, "READV" }, { 2, fd, &kv, 1, "WRITEV" },
		{ 26, sv[0], KADDR, 16, "SEND" }, { 27, sv[1], KADDR, 16, "RECV" },
	};
	if (write(sv[0], DATA, 32) != 32) FAIL("uring socket fill");
	for (unsigned i = 0; i < sizeof c / sizeof c[0]; i++) {
		int r = run1(c[i].op, c[i].fd, 0, c[i].a, c[i].len);
		if (r != -EFAULT) FAIL("io_uring %s: %d, want %d", c[i].name, r, -EFAULT);
	}
	char b[32];
	if (pread(fd, b, 32, 0) != 32 || memcmp(b, DATA, 32)) FAIL("uring file changed");
	close(fd); close(sv[0]); close(sv[1]); close(R.fd);
	unlink(TMPF);
}

static void in_child(const char *name, void (*f)(void))
{
	fflush(stdout);
	pid_t p = fork();
	if (p == 0) { alarm(30); fails = 0; f(); _exit(fails ? 1 : 0); }
	int st = 0;
	waitpid(p, &st, 0);
	if (!WIFEXITED(st)) FAIL("%s: child status %#x", name, st);
	else if (WEXITSTATUS(st)) fails++;
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	in_child("files", k_files);
	in_child("pipe", k_pipe);
	in_child("sockets", k_sockets);
	in_child("netlink", k_netlink);
	in_child("eventfds", k_eventfds);
	in_child("pty-mq", k_pty_mq);
	in_child("dirs-offsets", k_dirs_offsets);
	in_child("uring", k_uring);
	if (!fails) printf("OK\n");
	return fails ? 1 : 0;
}
