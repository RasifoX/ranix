/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Device events (uevents), as Linux's lib/kobject_uevent.c sends them: one
 * datagram per event on NETLINK_KOBJECT_UEVENT group 1,
 *
 *   ACTION@DEVPATH \0 ACTION= \0 DEVPATH= \0 SUBSYSTEM= \0 [SYNTH_*=] \0
 *   <the device's keys: MAJOR, MINOR, DEVNAME, DEVTYPE, INTERFACE, ...> \0
 *   SEQNUM= \0
 *
 * The device's keys are those its sysfs "uevent" file shows; a write of an
 * action to that file sends the event again, which is how udevadm trigger
 * replays the devices that appeared before udevd listened. */
#include <kernel/uevent.h>
#include <kernel/net/socket.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include <kernel/sync.h>
#include <kernel/errno.h>

#define UEVENT_BUFFER 2048   /* Linux's UEVENT_BUFFER_SIZE */
#define UUID_LEN      36

static spinlock_t seq_lock = SPINLOCK_INIT;
static uint64_t   seqnum;

uint64_t uevent_seqnum(void)
{
	uint64_t f = spin_lock_irq(&seq_lock);
	uint64_t v = seqnum;
	spin_unlock_irq(&seq_lock, f);
	return v;
}

typedef struct { char *b; size_t n; int over; } ubuf_t;

static void put(ubuf_t *u, const char *s, size_t n)
{
	if (u->over || u->n + n > UEVENT_BUFFER) { u->over = 1; return; }
	memcpy(u->b + u->n, s, n);
	u->n += n;
}
static void puts0(ubuf_t *u, const char *s) { put(u, s, strlen(s)); }
static void end(ubuf_t *u) { put(u, "", 1); }

static void put_u64(ubuf_t *u, uint64_t v)
{
	char t[20];
	int i = 0;
	do { t[i++] = (char)('0' + v % 10); v /= 10; } while (v);
	while (i) put(u, &t[--i], 1);
}

/* "KEY=VALUE\n" lines as NUL-ended strings; empty lines skipped */
static void put_lines(ubuf_t *u, const char *env, size_t len)
{
	size_t i = 0;
	while (i < len) {
		size_t j = i;
		while (j < len && env[j] != '\n' && env[j] != '\0') j++;
		if (j > i) { put(u, env + i, j - i); end(u); }
		i = j + 1;
	}
}

static void send_event(const char *action, const char *devpath, const char *subsystem,
                       const char *synth, size_t synthlen, const char *env, size_t envlen)
{
	char *b = kmalloc(UEVENT_BUFFER);
	if (!b) return;
	ubuf_t u = { b, 0, 0 };
	puts0(&u, action); put(&u, "@", 1); puts0(&u, devpath); end(&u);
	puts0(&u, "ACTION="); puts0(&u, action); end(&u);
	puts0(&u, "DEVPATH="); puts0(&u, devpath); end(&u);
	puts0(&u, "SUBSYSTEM="); puts0(&u, subsystem); end(&u);
	put_lines(&u, synth, synthlen);
	put_lines(&u, env, envlen);

	uint64_t f = spin_lock_irq(&seq_lock);
	uint64_t seq = ++seqnum;
	spin_unlock_irq(&seq_lock, f);
	puts0(&u, "SEQNUM="); put_u64(&u, seq); end(&u);

	if (!u.over) netlink_kernel_multicast(NETLINK_KOBJECT_UEVENT, 1, b, (uint32_t)u.n);
	kfree(b);
}

void uevent_emit(const char *action, const char *devpath, const char *subsystem,
                 const char *env, size_t envlen)
{
	send_event(action, devpath, subsystem, NULL, 0, env, envlen);
}

static const char *const actions[] = { "add", "remove", "change", "move", "online", "offline",
                                       "bind", "unbind" };

static int alnum(char c)
{
	return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static int hex(char c)
{
	return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static int uuid_ok(const char *s)
{
	for (int i = 0; i < UUID_LEN; i++) {
		if (i == 8 || i == 13 || i == 18 || i == 23) { if (s[i] != '-') return 0; }
		else if (!hex(s[i])) return 0;
	}
	return 1;
}

/* the end of an alphanumeric word ending at delim (or the text's end); NULL
 * for an empty word or any other character, as Linux's action_arg_word_end */
static const char *word_end(const char *p, const char *last, char delim)
{
	const char *s = p;
	while (p <= last && *p != delim)
		if (!alnum(*p++)) return NULL;
	return p == s ? NULL : p;
}

long uevent_synth(const char *buf, size_t len, const char *devpath, const char *subsystem,
                  const char *env, size_t envlen)
{
	size_t n = len;
	if (n && (buf[n - 1] == '\n' || buf[n - 1] == '\0')) n--;
	if (!n) return -EINVAL;
	size_t w = 0;
	while (w < n && buf[w] != ' ') w++;
	const char *action = NULL;
	for (unsigned i = 0; i < sizeof(actions) / sizeof(actions[0]); i++)
		if (strlen(actions[i]) == w && memcmp(actions[i], buf, w) == 0) action = actions[i];
	if (!action) return -EINVAL;
	if (w == n) {
		send_event(action, devpath, subsystem, NULL, 0, env, envlen);
		return (long)len;
	}

	/* "UUID [KEY=VALUE ...]" after the action */
	const char *a = buf + w + 1, *last = buf + n - 1;
	if ((size_t)(last - a + 1) < UUID_LEN || !uuid_ok(a)) return -EINVAL;
	char *synth = kmalloc(UEVENT_BUFFER);
	if (!synth) return -ENOMEM;
	ubuf_t u = { synth, 0, 0 };
	puts0(&u, "SYNTH_UUID="); put(&u, a, UUID_LEN); put(&u, "\n", 1);
	const char *p = a + UUID_LEN;
	long r = (long)len;
	while (p <= last) {
		if (*p != ' ' || ++p > last) { r = -EINVAL; break; }
		const char *key = p;
		const char *e = word_end(p, last, '=');
		if (!e || e > last || *e != '=') { r = -EINVAL; break; }
		const char *val = e + 1;
		if (val > last) { r = -EINVAL; break; }
		const char *ve = word_end(val, last, ' ');
		if (!ve) { r = -EINVAL; break; }
		puts0(&u, "SYNTH_ARG_"); put(&u, key, (size_t)(e - key)); put(&u, "=", 1);
		put(&u, val, (size_t)(ve - val)); put(&u, "\n", 1);
		p = ve;
	}
	if (r > 0 && u.over) r = -ENOMEM;
	if (r > 0) send_event(action, devpath, subsystem, synth, u.n, env, envlen);
	kfree(synth);
	return r;
}
