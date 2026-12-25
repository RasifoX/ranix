// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* NETLINK_KOBJECT_UEVENT as udev uses it (systemd's sd-device monitor):
 *  - a socket bound to group 1 gets the kernel's events: "ACTION@DEVPATH\0"
 *    then ACTION, DEVPATH, SUBSYSTEM, the device's uevent-file keys and SEQNUM,
 *    from port 0 with group mask 1 and, with SO_PASSCRED, credentials 0/0/0;
 *  - writing an action to a device's sysfs uevent file sends its event again
 *    (udevadm trigger), "ACTION UUID KEY=VALUE" adding SYNTH_UUID and
 *    SYNTH_ARG_KEY, other text EINVAL; DEVPATH is the device's directory below
 *    /sys and its "subsystem" link names SUBSYSTEM;
 *  - between userspace sockets: multicast to another group (root only, not
 *    back to the sender) and unicast to a port, with the sender's port and
 *    credentials; a port nobody has is ECONNREFUSED; a socket filter applies.
 *  - a datagram of any length up to 32768 is looked at with MSG_PEEK whole or
 *    cut to the buffer, by recvfrom and recvmsg, and is still there to take; to a port, too, only
 *    root sends.
 *  - root makes names in /dev as udev does for /dev/disk/by-uuid: a
 *    directory, a symlink by a temporary name renamed into place, a touch
 *    through an O_PATH fd (utimensat AT_EMPTY_PATH), removal; /dev's mount
 *    ID from statx and fdinfo matches mountinfo (systemd's dev_is_devtmpfs).
 * Uses groups 4 and 5 among user sockets, which nothing else listens on.
 * Optional argument: the block device to trigger (default: a loop device if
 * any, else the first in /sys/class/block). Run as root. Prints OK or FAIL. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/filter.h>
#include <linux/netlink.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

typedef struct {
	char buf[8192];
	int len;
	struct sockaddr_nl from;
	int have_cred;
	struct ucred cred;
} msg_t;

static int open_nl(unsigned groups)
{
	int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
	if (s < 0) return -1;
	struct sockaddr_nl a = { .nl_family = AF_NETLINK, .nl_groups = groups };
	if (bind(s, (struct sockaddr *)&a, sizeof a) < 0) { close(s); return -1; }
	int one = 1;
	setsockopt(s, SOL_SOCKET, SO_PASSCRED, &one, sizeof one);
	struct timeval tv = { 3, 0 };
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	return s;
}

static int recv_msg(int s, msg_t *m, int flags)
{
	struct iovec iov = { m->buf, sizeof m->buf - 1 };
	union { char b[CMSG_SPACE(sizeof(struct ucred))]; struct cmsghdr align; } ctl;
	struct msghdr h = { .msg_name = &m->from, .msg_namelen = sizeof m->from,
	                    .msg_iov = &iov, .msg_iovlen = 1,
	                    .msg_control = ctl.b, .msg_controllen = sizeof ctl.b };
	memset(&m->from, 0xaa, sizeof m->from);
	m->len = (int)recvmsg(s, &h, flags);
	if (m->len < 0) return -1;
	m->buf[m->len] = 0;
	m->have_cred = 0;
	for (struct cmsghdr *c = CMSG_FIRSTHDR(&h); c; c = CMSG_NXTHDR(&h, c))
		if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS) {
			memcpy(&m->cred, CMSG_DATA(c), sizeof m->cred);
			m->have_cred = 1;
		}
	return m->len;
}

/* the value of KEY in a received event, or NULL */
static const char *key(const msg_t *m, const char *k)
{
	size_t kl = strlen(k);
	for (int i = 0; i < m->len; i += (int)strlen(m->buf + i) + 1)
		if (!strncmp(m->buf + i, k, kl) && m->buf[i + kl] == '=') return m->buf + i + kl + 1;
	return NULL;
}

/* the next kernel event for devpath (another device's may come between) */
static int wait_event(int s, msg_t *m, const char *devpath)
{
	for (int i = 0; i < 64; i++) {
		if (recv_msg(s, m, 0) < 0) return -1;
		const char *dp = key(m, "DEVPATH");
		if (dp && !strcmp(dp, devpath)) return 0;
	}
	return -1;
}

static int slurp(const char *p, char *b, int n)
{
	int fd = open(p, O_RDONLY);
	if (fd < 0) return -1;
	int r = (int)read(fd, b, n - 1);
	close(fd);
	b[r < 0 ? 0 : r] = 0;
	return r;
}

static int put(const char *p, const char *text)
{
	int fd = open(p, O_WRONLY);
	if (fd < 0) return -errno;
	int r = (int)write(fd, text, strlen(text));
	int e = errno;
	close(fd);
	return r < 0 ? -e : r;
}

/* Trigger "action" on the device directory dir (a /sys/class/... path) and
 * check the event against the uevent file and the directory's real path. */
static void check_trigger(int s, const char *dir, const char *subsys, const char *text, const char *action)
{
	char p[PATH_MAX], real[PATH_MAX], ue[2048], lnk[PATH_MAX];
	msg_t m;
	CHECK(realpath(dir, real) != NULL, "realpath %s: %s", dir, strerror(errno));
	const char *devpath = real + 4;   /* below /sys */
	snprintf(p, sizeof p, "%s/subsystem", dir);
	ssize_t l = readlink(p, lnk, sizeof lnk - 1);
	CHECK(l > 0, "%s: no subsystem link", dir);
	if (l > 0) {
		lnk[l] = 0;
		const char *b = strrchr(lnk, '/');
		CHECK(!strcmp(b ? b + 1 : lnk, subsys), "%s/subsystem -> %s, not %s", dir, lnk, subsys);
	}
	snprintf(p, sizeof p, "%s/uevent", dir);
	CHECK(slurp(p, ue, sizeof ue) > 0, "%s unreadable", p);
	int r = put(p, text);
	CHECK(r == (int)strlen(text), "write '%s' to %s: %d", text, p, r);
	if (r < 0) return;
	if (wait_event(s, &m, devpath) < 0) { CHECK(0, "no event for %s after '%s'", devpath, text); return; }

	char head[PATH_MAX + 32];
	snprintf(head, sizeof head, "%s@%s", action, devpath);
	CHECK(!strcmp(m.buf, head), "header '%s', not '%s'", m.buf, head);
	CHECK(key(&m, "ACTION") && !strcmp(key(&m, "ACTION"), action), "ACTION is not %s", action);
	CHECK(key(&m, "SUBSYSTEM") && !strcmp(key(&m, "SUBSYSTEM"), subsys), "SUBSYSTEM is not %s", subsys);
	const char *seq = key(&m, "SEQNUM");
	char sq[64];
	CHECK(seq && atoll(seq) > 0, "no SEQNUM");
	if (seq && slurp("/sys/kernel/uevent_seqnum", sq, sizeof sq) > 0)
		CHECK(atoll(sq) >= atoll(seq), "uevent_seqnum %s below SEQNUM %s", sq, seq);
	/* every line of the uevent file is a key of the event */
	for (char *line = strtok(ue, "\n"); line; line = strtok(NULL, "\n")) {
		int found = 0;
		for (int i = 0; i < m.len; i += (int)strlen(m.buf + i) + 1) found |= !strcmp(m.buf + i, line);
		CHECK(found, "%s: '%s' of the uevent file is not in the event", dir, line);
	}
	CHECK(m.from.nl_family == AF_NETLINK && m.from.nl_pid == 0 && m.from.nl_groups == 1,
	      "event from pid %u groups %u, not the kernel's group 1", m.from.nl_pid, m.from.nl_groups);
	CHECK(m.have_cred && m.cred.pid == 0 && m.cred.uid == 0 && m.cred.gid == 0,
	      "kernel event credentials missing or not 0 (%d)", m.have_cred);
}

static const char *pick_block(const char *want, char *out)
{
	DIR *d = opendir("/sys/class/block");
	struct dirent *e;
	out[0] = 0;
	while (d && (e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		if (want) { if (!strcmp(e->d_name, want)) strcpy(out, e->d_name); continue; }
		if (!out[0] || (!strncmp(e->d_name, "loop", 4) && strncmp(out, "loop", 4))) strcpy(out, e->d_name);
	}
	if (d) closedir(d);
	return out[0] ? out : NULL;
}

static void check_user_traffic(void)
{
	int a = open_nl(0), b = open_nl(1u << 4), c = open_nl(1u << 4);   /* b, c on group 5 */
	CHECK(a >= 0 && b >= 0 && c >= 0, "user sockets: %s", strerror(errno));
	if (a < 0 || b < 0 || c < 0) return;
	struct sockaddr_nl na, nb;
	socklen_t al = sizeof na;
	CHECK(getsockname(a, (struct sockaddr *)&na, &al) == 0 && na.nl_pid != 0, "a has no port");
	al = sizeof nb;
	CHECK(getsockname(b, (struct sockaddr *)&nb, &al) == 0 && nb.nl_groups == 1u << 4,
	      "getsockname groups %u", nb.nl_groups);
	int grp = 5;   /* a joins group 5 too: its own sends must not come back */
	CHECK(setsockopt(a, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &grp, sizeof grp) == 0,
	      "NETLINK_ADD_MEMBERSHIP: %s", strerror(errno));

	static const char hello[] = "libudev-test\0KEY=1";
	struct sockaddr_nl to = { .nl_family = AF_NETLINK, .nl_groups = 1u << 4 };
	CHECK(sendto(a, hello, sizeof hello, 0, (struct sockaddr *)&to, sizeof to) == (ssize_t)sizeof hello,
	      "multicast send: %s", strerror(errno));
	msg_t m;
	CHECK(recv_msg(b, &m, 0) == (int)sizeof hello && !memcmp(m.buf, hello, sizeof hello),
	      "b did not get the multicast");
	CHECK(m.from.nl_pid == na.nl_pid && m.from.nl_groups == 1u << 4,
	      "multicast from pid %u groups %u, not %u/%u", m.from.nl_pid, m.from.nl_groups, na.nl_pid, 1u << 4);
	CHECK(m.have_cred && m.cred.pid == getpid() && m.cred.uid == getuid(),
	      "multicast credentials pid %d uid %u", m.cred.pid, m.cred.uid);
	CHECK(recv_msg(c, &m, 0) == (int)sizeof hello, "c did not get the multicast");
	CHECK(recv_msg(a, &m, MSG_DONTWAIT) < 0 && errno == EAGAIN, "the sender got its own multicast");

	/* unicast to b's port */
	struct sockaddr_nl ub = { .nl_family = AF_NETLINK, .nl_pid = nb.nl_pid };
	CHECK(sendto(a, "x@/y", 5, 0, (struct sockaddr *)&ub, sizeof ub) == 5, "unicast: %s", strerror(errno));
	CHECK(recv_msg(b, &m, 0) == 5 && m.from.nl_pid == na.nl_pid && m.from.nl_groups == 0,
	      "unicast from pid %u groups %u", m.from.nl_pid, m.from.nl_groups);
	CHECK(recv_msg(c, &m, MSG_DONTWAIT) < 0, "c got b's unicast");
	struct sockaddr_nl nobody = { .nl_family = AF_NETLINK, .nl_pid = 0x7ffffff0u };
	CHECK(sendto(a, "x", 1, 0, (struct sockaddr *)&nobody, sizeof nobody) < 0 && errno == ECONNREFUSED,
	      "unicast to no one: %s", strerror(errno));

	/* a filter dropping everything on c, as udev's monitors filter */
	struct sock_filter drop[] = { BPF_STMT(BPF_RET | BPF_K, 0) };
	struct sock_fprog fp = { 1, drop };
	CHECK(setsockopt(c, SOL_SOCKET, SO_ATTACH_FILTER, &fp, sizeof fp) == 0, "SO_ATTACH_FILTER: %s", strerror(errno));
	CHECK(sendto(a, hello, sizeof hello, 0, (struct sockaddr *)&to, sizeof to) == (ssize_t)sizeof hello, "send 2");
	CHECK(recv_msg(b, &m, 0) == (int)sizeof hello, "b missed the second multicast");
	CHECK(recv_msg(c, &m, MSG_DONTWAIT) < 0 && errno == EAGAIN, "c's filter did not drop");

	/* only root speaks on a group */
	pid_t k = fork();
	if (k == 0) {
		if (setuid(65534) != 0) _exit(2);
		ssize_t r = sendto(a, hello, sizeof hello, 0, (struct sockaddr *)&to, sizeof to);
		_exit(r < 0 && errno == EPERM ? 0 : 1);
	}
	int st = 0;
	waitpid(k, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "non-root multicast was not EPERM (%d)", st);
	close(a); close(b); close(c);
}

/* n bytes from a socket to itself, looked at twice and then taken */
static void check_peek(int s, const struct sockaddr_nl *me, int n)
{
	static unsigned char out[32768], in[32768 + 64];
	for (int i = 0; i < n; i++) out[i] = (unsigned char)(i * 7 + n);
	CHECK(sendto(s, out, n, 0, (const struct sockaddr *)me, sizeof *me) == n, "send of %d: %s", n, strerror(errno));
	for (int how = 0; how < 4; how++) {
		int fl = (how < 3 ? MSG_PEEK : 0) | MSG_DONTWAIT;
		size_t room = how == 2 ? 16 : sizeof in;
		struct iovec v = { in, room };
		struct msghdr h = { .msg_iov = &v, .msg_iovlen = 1 };
		memset(in, 0xee, sizeof in);
		int r = (int)(how == 1 || how == 2 ? recvmsg(s, &h, fl) : recvfrom(s, in, room, fl, NULL, NULL));
		int want = n < (int)room ? n : (int)room;
		CHECK(r == want && !memcmp(in, out, want) && in[want] == 0xee, "%d bytes, receive %d: %d (%s)", n, how, r,
		      r < 0 ? strerror(errno) : "content");
		if (how == 2) CHECK(!(h.msg_flags & MSG_TRUNC) == (n <= 16), "%d bytes in 16: flags %x", n, h.msg_flags);
	}
	CHECK(recv(s, in, sizeof in, MSG_DONTWAIT) < 0 && errno == EAGAIN, "%d bytes: still there after the receive", n);
}

static void check_peeks(void)
{
	static const int len[] = { 1, 16, 17, 1500, 1536, 1537, 2048, 4097, 20000, 32768 };
	pid_t k = fork();
	if (k == 0) {
		fails = 0;
		int s = open_nl(0);
		struct sockaddr_nl me;
		socklen_t l = sizeof me;
		CHECK(s >= 0 && getsockname(s, (struct sockaddr *)&me, &l) == 0, "socket: %s", strerror(errno));
		for (int round = 0; round < 8 && !fails; round++)
			for (unsigned i = 0; i < sizeof len / sizeof *len; i++) check_peek(s, &me, len[i]);
		CHECK(setuid(65534) == 0, "setuid: %s", strerror(errno));
		CHECK(sendto(s, "x", 1, 0, (struct sockaddr *)&me, sizeof me) < 0 && errno == EPERM,
		      "non-root unicast: %s", strerror(errno));
		fflush(stdout);
		_exit(fails != 0);
	}
	int st = 0;
	CHECK(waitpid(k, &st, 0) == k && WIFEXITED(st) && WEXITSTATUS(st) == 0, "peeks: status %x", st);
}

/* udev's node_symlink: mkdir -p, symlink to a temporary name, rename over */
static void check_dev_links(void)
{
	const char *d = "/dev/.uevent-test", *sub = "/dev/.uevent-test/by-x";
	char t[64];
	CHECK(mkdir(d, 0755) == 0, "mkdir %s: %s", d, strerror(errno));
	CHECK(mkdir(sub, 0755) == 0, "mkdir %s: %s", sub, strerror(errno));
	CHECK(symlink("../../null", "/dev/.uevent-test/by-x/.#tmp") == 0, "symlink: %s", strerror(errno));
	CHECK(rename("/dev/.uevent-test/by-x/.#tmp", "/dev/.uevent-test/by-x/n") == 0, "rename: %s", strerror(errno));
	ssize_t l = readlink("/dev/.uevent-test/by-x/n", t, sizeof t - 1);
	CHECK(l == 10 && !memcmp(t, "../../null", 10), "readlink: %zd", l);
	int fd = open("/dev/.uevent-test/by-x/n", O_WRONLY);
	CHECK(fd >= 0 && write(fd, "x", 1) == 1, "the link does not reach /dev/null");
	if (fd >= 0) close(fd);
	int seen = 0;
	DIR *dd = opendir("/dev");
	struct dirent *e;
	while (dd && (e = readdir(dd))) seen += !strcmp(e->d_name, ".uevent-test") + 2 * !strcmp(e->d_name, "null");
	if (dd) closedir(dd);
	CHECK(seen == 3, "/dev lists null and .uevent-test: %d", seen);
	/* udev's and systemd's touch: utimensat on an O_PATH fd with "" (AT_EMPTY_PATH) */
	int pf = open("/dev/.uevent-test/by-x", O_PATH | O_DIRECTORY | O_CLOEXEC);
	CHECK(pf >= 0 && utimensat(pf, "", NULL, AT_EMPTY_PATH) == 0, "utimensat AT_EMPTY_PATH: %s", strerror(errno));
	if (pf >= 0) close(pf);
	/* systemd's dev_is_devtmpfs: /dev's mount ID by statx and by fdinfo, as mountinfo lists it */
	struct statx sx;
	memset(&sx, 0, sizeof sx);
	CHECK(statx(AT_FDCWD, "/dev", AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT, 0x1000 /* STATX_MNT_ID */,
	            &sx) == 0 && (sx.stx_mask & 0x1000), "statx gives no mount ID (mask %x)", sx.stx_mask);
	unsigned long long sid;
	memcpy(&sid, (char *)&sx + 0x90, sizeof sid);   /* stx_mnt_id, past older headers' struct */
	char line[512], fi[64];
	int df = open("/dev", O_PATH | O_CLOEXEC), id_fd = -1, found = 0;
	snprintf(fi, sizeof fi, "/proc/self/fdinfo/%d", df);
	FILE *ff = fopen(fi, "r");
	while (ff && fgets(line, sizeof line, ff)) sscanf(line, "mnt_id: %d", &id_fd);
	if (ff) fclose(ff);
	if (df >= 0) close(df);
	ff = fopen("/proc/self/mountinfo", "r");
	while (ff && fgets(line, sizeof line, ff)) {
		unsigned long long mid; char mp[256];
		if (sscanf(line, "%llu %*u %*s %*s %255s", &mid, mp) == 2 && !strcmp(mp, "/dev")) found = mid == sid;
	}
	if (ff) fclose(ff);
	CHECK(found && sid != 0 && (unsigned long long)id_fd == sid, "/dev mount ID: statx %llu, fdinfo %d, mountinfo %s",
	      sid, id_fd, found ? "agrees" : "disagrees");
	CHECK(unlink("/dev/.uevent-test/by-x/n") == 0, "unlink: %s", strerror(errno));
	CHECK(rmdir(sub) == 0 && rmdir(d) == 0, "rmdir: %s", strerror(errno));
	CHECK(access(d, F_OK) < 0 && errno == ENOENT, "%s still there", d);
}

int main(int argc, char **argv)
{
	int s = open_nl(1);
	if (s < 0) { printf("FAIL kernel uevent socket: %s\n", strerror(errno)); return 1; }
	struct sockaddr_nl me;
	socklen_t ml = sizeof me;
	CHECK(getsockname(s, (struct sockaddr *)&me, &ml) == 0 && me.nl_family == AF_NETLINK &&
	      me.nl_groups == 1, "getsockname");

	char name[256], dir[PATH_MAX];
	if (!pick_block(argc > 1 ? argv[1] : NULL, name)) {
		CHECK(0, "no block device");
	} else {
		snprintf(dir, sizeof dir, "/sys/class/block/%s", name);
		check_trigger(s, dir, "block", "change\n", "change");
		check_trigger(s, dir, "block", "change 0b5bcbb3-7c1c-4a8a-9d70-3a3c1e1d2f00 A=1 Bc=x2",
		              "change");
		/* the synthetic keys */
		msg_t m;
		char real[PATH_MAX], p[PATH_MAX + 16];
		if (realpath(dir, real)) {
			snprintf(p, sizeof p, "%s/uevent", dir);
			CHECK(put(p, "change 0b5bcbb3-7c1c-4a8a-9d70-3a3c1e1d2f00 A=1") > 0, "synth write");
			if (wait_event(s, &m, real + 4) == 0) {
				CHECK(key(&m, "SYNTH_UUID") && !strcmp(key(&m, "SYNTH_UUID"), "0b5bcbb3-7c1c-4a8a-9d70-3a3c1e1d2f00"),
				      "SYNTH_UUID");
				CHECK(key(&m, "SYNTH_ARG_A") && !strcmp(key(&m, "SYNTH_ARG_A"), "1"), "SYNTH_ARG_A");
			} else CHECK(0, "no synthetic event");
			CHECK(put(p, "bogus") == -EINVAL, "'bogus' was not EINVAL");
			CHECK(put(p, "change 1234") == -EINVAL, "a bad UUID was not EINVAL");
			CHECK(put(p, "change 0b5bcbb3-7c1c-4a8a-9d70-3a3c1e1d2f00 A") == -EINVAL, "a key without value was not EINVAL");
		}
	}
	check_trigger(s, "/sys/class/net/lo", "net", "change", "change");
	{
		char ue[256];
		CHECK(slurp("/sys/class/net/lo/uevent", ue, sizeof ue) > 0 && strstr(ue, "INTERFACE=lo\n") &&
		      strstr(ue, "IFINDEX=1\n"), "lo's uevent: %s", ue);
	}
	check_user_traffic();
	check_peeks();
	check_dev_links();
	close(s);
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
