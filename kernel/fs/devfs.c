/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/export.h>
#include <kernel/vfs.h>
#include <kernel/vfs_acl.h>
#include <kernel/hal.h>
#include <kernel/kprintf.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include <kernel/sync.h>
#include <drivers/serial/uart.h>
#include <kernel/tty/fb_tty.h>
#include <kernel/proc.h>
#include <kernel/capabilities.h>
#include <kernel/asess.h>
#include <kernel/csprng.h>
#include <kernel/fs/devfs.h>
#include <kernel/fs/ramfs.h>
#include <kernel/errno.h>
#include <kernel/cmdline.h>
#include <kernel/time.h>
#include <kernel/sleep.h>
#include <kernel/board.h>
#include <kernel/mm/pmm.h>
#include <kernel/poll.h>

/*
 * devfs — virtual device filesystem at /dev.
 *
 * Devices:
 *   null      : reads return 0, writes discarded
 *   zero      : reads return zero bytes
 *   full      : writes return ENOSPC
 *   urandom   : reads return pseudo-random bytes
 *   random    : alias for urandom
 *   tty       : reads/writes to UART + framebuffer
 *   console   : alias for tty
 *   stdin, stdout, stderr, fd : links to /proc/self/fd/0, 1, 2 and /proc/self/fd,
 *               as Linux: opening one opens the file behind the fd
 */

/* ── /dev/null ───────────────────────────────────────────────── */

static ssize_t null_read(vfs_file_t *f, void *buf, size_t len)
{
	(void)f; (void)buf; (void)len;
	return 0;
}

static ssize_t null_write(vfs_file_t *f, const void *buf, size_t len)
{
	(void)f; (void)buf;
	return (ssize_t)len;
}

/* null, zero and full seek anywhere and stay at 0, as Linux's null_lseek:
 * Python's open(os.devnull, "r+") tells and seeks */
static off_t mem_dev_seek(vfs_file_t *f, off_t off, int whence)
{
	(void)off; (void)whence;
	f->pos = 0;
	return 0;
}

static vfs_fops_t null_fops = {
	.no_poll = 1,
	.read  = null_read,
	.write = null_write,
	.seek  = mem_dev_seek,
};

/* ── /dev/zero ───────────────────────────────────────────────── */

static ssize_t zero_read(vfs_file_t *f, void *buf, size_t len)
{
	(void)f;
	/* the kernel's buffer (splice, sendfile) in one pass; the kind decides, the
	 * address only has to agree with it, as in copy_to_buf */
	if (fop_kbuf() && !access_ok(buf, len)) { memset(buf, 0, len); return (ssize_t)len; }
	static const char z[1024];
	size_t done = 0;
	while (done < len) {
		size_t n = len - done < sizeof(z) ? len - done : sizeof(z);
		if (fop_copy_to((uint8_t *)buf + done, z, n) != 0) break;
		done += n;
	}
	return (ssize_t)done;
}

static vfs_fops_t zero_fops = {
	.no_poll = 1,
	.read  = zero_read,
	.write = null_write,
	.seek  = mem_dev_seek,
};

/* ── /dev/mem ────────────────────────────────────────────────── */
/* Physical memory, as Linux's with STRICT_DEVMEM: root (CAP_SYS_RAWIO) maps a
 * device's registers (busybox devmem, bring-up of a board), uncached; RAM is
 * not mapped, but for what the arch allows (arch_devmem_allowed 2: a PC's
 * first megabyte, where Xorg's vesa driver reads the interrupt table and the
 * VGA BIOS; mapping it failed and the driver went on with a NULL pointer).
 * read and write are not offered: devmem maps. */
struct devmem_probe { uint64_t pa; int ram; };

static void devmem_ram_cb(uint64_t base, uint64_t size, void *ud)
{
	struct devmem_probe *p = ud;
	if (p->pa >= base && p->pa - base < size) p->ram = 1;
}

static int devmem_page_ok(uint64_t pa)
{
	struct devmem_probe p = { pa & ~(uint64_t)(PAGE_SIZE - 1), 0 };
	/* the board's window first: a board without one (x86_64) never reaches the
	 * memory map, which there is the boot loader's and gone after boot */
	int a = arch_devmem_allowed(p.pa);
	if (a != 1) return a == 2;
	board_foreach_mem_region(devmem_ram_cb, &p);
	return !p.ram;
}

static int devmem_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)in; (void)f; (void)flags;
	return capable_task(task_current(), CAP_SYS_RAWIO) ? 0 : -EPERM;
}

static int devmem_mmap(vfs_file_t *f, off_t off, uint64_t *pa)
{
	(void)f;
	if (off < 0) return -EINVAL;
	if (!devmem_page_ok((uint64_t)off)) return -EPERM;   /* Linux's range_is_allowed */
	*pa = (uint64_t)off;
	return 0;
}

static ssize_t devmem_rw(vfs_file_t *f, void *buf, size_t len)
{
	(void)f; (void)buf; (void)len;
	return -EINVAL;
}

static ssize_t devmem_w(vfs_file_t *f, const void *buf, size_t len)
{
	(void)f; (void)buf; (void)len;
	return -EINVAL;
}

static off_t devmem_seek(vfs_file_t *f, off_t off, int whence)
{
	if (whence == 0) f->pos = off;          /* SEEK_SET */
	else if (whence == 1) f->pos += off;    /* SEEK_CUR */
	else return -EINVAL;
	return f->pos;
}

static vfs_fops_t mem_fops = {
	.open  = devmem_open,
	.read  = devmem_rw,
	.write = devmem_w,
	.seek  = devmem_seek,
	.mmap_pa = devmem_mmap,   /* mmap_cacheable 0: uncached, as registers want */
	.mmap_keep_pages = 1,     /* the machine's pages, not the process's: an unmap
	                           * must not hand the BIOS's tables to the allocator */
};

/* ── /dev/full ───────────────────────────────────────────────── */

static ssize_t full_write(vfs_file_t *f, const void *buf, size_t len)
{
	(void)f; (void)buf; (void)len;
	return -ENOSPC;
}

static vfs_fops_t full_fops = {
	.no_poll = 1,
	.read  = zero_read,
	.write = full_write,
	.seek  = mem_dev_seek,
};

/* ── /dev/urandom (and /dev/random) ──────────────────────────── */

static ssize_t urandom_read(vfs_file_t *f, void *buf, size_t len)
{
	(void)f;
	return csprng_read(buf, len);
}

/* What anyone writes is stirred in and credited with nothing, as random(4):
 * mixing known bytes into a state nobody knows tells its writer nothing. */
static ssize_t urandom_write(vfs_file_t *f, const void *buf, size_t len)
{
	(void)f;
	uint8_t tmp[256];
	size_t done = 0;
	while (done < len) {
		size_t n = len - done < sizeof(tmp) ? len - done : sizeof(tmp);
		if (fop_copy_from(tmp, (const uint8_t *)buf + done, n) != 0) return done ? (ssize_t)done : -EFAULT;
		csprng_add_entropy(tmp, n);
		done += n;
		if (fatal_signal_pending(task_current())) break;
	}
	return (ssize_t)done;
}

/* Linux random_ioctl (drivers/char/random.c, 5.18+: the entropy count is 256
 * once the pool is initialised, which the generator is by the time userspace
 * runs). RNDGETPOOL is gone there too. */
#define RNDGETENTCNT    0x80045200u
#define RNDADDTOENTCNT  0x40045201u
#define RNDADDENTROPY   0x40085203u
#define RNDZAPENTCNT    0x5204u
#define RNDCLEARPOOL    0x5206u
#define RNDRESEEDCRNG   0x5207u

static int urandom_ioctl(vfs_file_t *f, uint32_t cmd, uint64_t arg)
{
	(void)f;
	void *ua = (void *)(uintptr_t)arg;
	if (cmd == RNDGETENTCNT) {
		int v = 256;
		return copy_to_user(ua, &v, sizeof(v)) ? -EFAULT : 0;
	}
	if (cmd != RNDADDTOENTCNT && cmd != RNDADDENTROPY && cmd != RNDZAPENTCNT &&
	    cmd != RNDCLEARPOOL && cmd != RNDRESEEDCRNG)
		return -ENOTTY;
	if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -EPERM;
	if (cmd == RNDADDTOENTCNT) {
		int v;
		return copy_from_user(&v, ua, sizeof(v)) ? -EFAULT : 0;
	}
	if (cmd == RNDADDENTROPY) {
		int hdr[2];   /* entropy_count, buf_size; the bytes follow */
		if (copy_from_user(hdr, ua, sizeof(hdr))) return -EFAULT;
		if (hdr[1] < 0) return -EINVAL;
		uint8_t tmp[256];
		for (int done = 0; done < hdr[1]; ) {
			int n = hdr[1] - done < (int)sizeof(tmp) ? hdr[1] - done : (int)sizeof(tmp);
			if (copy_from_user(tmp, (uint8_t *)ua + sizeof(hdr) + done, (size_t)n)) return -EFAULT;
			csprng_add_entropy(tmp, (size_t)n);
			done += n;
		}
	}
	return 0;   /* zap/clear are no-ops, the reseed is continuous here */
}

static vfs_fops_t urandom_fops = {
	.takes_async = 1,
	.read  = urandom_read,
	.write = urandom_write,
	.ioctl = urandom_ioctl,
};

/* ── /dev/kmsg ───────────────────────────────────────────────── */
/* Each read returns one log line as one record, "level,seq,usec,flags;text\n"
 * (util-linux dmesg parses this). Past the last record an O_NONBLOCK reader
 * gets EAGAIN and poll reports nothing until more is logged, as on Linux;
 * journald reads it that way, and with EOF and a poll that was always
 * readable it spun on the kmsg event and never reached its sd_notify. A
 * blocking reader gets EOF there (Linux waits for the next record). The file
 * position counts bytes ever logged (kprintf_read_line), so it survives the
 * ring wrapping; a reader the ring overtook gets EPIPE once and goes on from
 * the oldest line, as on Linux. A buffer too small for the record is EINVAL
 * and the position stays. A line longer than KMSG_TEXT_MAX is cut, so a
 * 1024-byte buffer always holds a record. Each write is one line. */

#define KMSG_TEXT_MAX 976

static ssize_t kmsg_read(vfs_file_t *f, void *buf, size_t len)
{
	if (dmesg_restrict) {
		process_t *c = task_current();
		if (c && !capable_task(c, CAP_SYS_ADMIN))
			return -EPERM;
	}
	char text[KMSG_TEXT_MAX];
	uint64_t pos = (uint64_t)f->pos;
	uint64_t seq = 0;
	long ll = kprintf_read_line(&pos, text, sizeof(text), &seq);
	if (ll == -EAGAIN) return (f->flags & O_NONBLOCK) ? -EAGAIN : 0;
	if (ll < 0) { f->pos = (off_t)pos; return ll; }   /* EPIPE: moved on */
	const char *l = text;
	uint64_t us = 0;
	if (ll > 15 && l[0] == '[') {                  /* "[    1.234000] text" */
		long i = 1;
		uint64_t sec = 0, frac = 0;
		while (i < ll && l[i] == ' ') i++;
		while (i < ll && l[i] >= '0' && l[i] <= '9') sec = sec * 10 + (uint64_t)(l[i++] - '0');
		if (i < ll && l[i] == '.') i++;
		while (i < ll && l[i] >= '0' && l[i] <= '9') frac = frac * 10 + (uint64_t)(l[i++] - '0');
		us = sec * 1000000 + frac;
		if (i + 2 <= ll && l[i] == ']' && l[i + 1] == ' ') {
			l += i + 2;
			ll -= i + 2;
		}
	}
	char head[48];
	size_t h = 0;
	head[h++] = '6'; head[h++] = ',';
	char dig[24];
	int nd;
	uint64_t vals[2] = {seq, us};   /* the record number, one more each line */
	for (int k = 0; k < 2; k++) {
		uint64_t v = vals[k];
		nd = 0;
		do { dig[nd++] = (char)('0' + v % 10); v /= 10; } while (v);
		while (nd) head[h++] = dig[--nd];
		head[h++] = ',';
	}
	head[h++] = '-'; head[h++] = ';';
	if (h + (size_t)ll + 1 > len) return -EINVAL;   /* f->pos unchanged */
	char nl = '\n';
	if (fop_copy_to(buf, head, h) != 0 ||
	    fop_copy_to((char *)buf + h, l, (size_t)ll) != 0 ||
	    fop_copy_to((char *)buf + h + ll, &nl, 1) != 0) return -EFAULT;
	f->pos = (off_t)pos;
	return (ssize_t)(h + (size_t)ll + 1);
}

/* "<N>" at the start of a write is its level, as on Linux: 0-2 critical, 3 an error,
 * 4 a warning, 5-6 info, 7 debug. The console level and the boot screen
 * treat the line like the kernel's own (an error shows on the screen). */
/* "<N>" with up to 3 digits, facility * 8 + level as syslog writes it
 * ("<38>": auth, info, what glibc's syslog sends here when /dev/log fails);
 * *plen gets the prefix's length. -1: no prefix. */
static int kmsg_level(const char *kb, size_t n, size_t *plen)
{
	if (n < 3 || kb[0] != '<') return -1;
	size_t i = 1;
	int v = 0;
	while (i < n && i < 4 && kb[i] >= '0' && kb[i] <= '9') v = v * 10 + (kb[i++] - '0');
	if (i == 1 || i >= n || kb[i] != '>' || v > 191) return -1;
	*plen = i + 1;
	int l = v & 7;
	return l <= 2 ? KLOG_CRIT : l == 3 ? KLOG_ERR : l == 4 ? KLOG_WARN : l <= 6 ? KLOG_INFO : KLOG_DEBUG;
}

/* Every line of a write may start with its own "<N>"; a line with only the
 * prefix logs an empty line at that level, a line with none logs at info. */
#define KMSG_RECORD_MAX 1024

/* one whole line at its level: the console decides once for the line. It was
 * printed a character at a time, the first at the line's level and the rest
 * as continuations, and under quiet the console dropped the first character
 * and showed the rest ("ystemd[1]: ..."), every info line of every service. */
static void kmsg_emit(int lv, char *t, size_t n)
{
	char keep = t[n];
	t[n] = '\0';   /* kprintf has no precision: the line ends here for the call */
	switch (lv) {
	case 0:  kprintf(KERN_CRIT "%s\n", t); break;
	case 1:  kprintf(KERN_ERR "%s\n", t); break;
	case 2:  kprintf(KERN_WARN "%s\n", t); break;
	case 4:  kprintf(KERN_DEBUG "%s\n", t); break;
	default: kprintf(KERN_INFO "%s\n", t); break;
	}
	t[n] = keep;
}

static ssize_t kmsg_write(vfs_file_t *f, const void *buf, size_t len)
{
	(void)f;
	/* one write is one record, at most 1024 bytes (Linux PRINTKRB_RECORD_MAX) */
	if (len > KMSG_RECORD_MAX) return -EINVAL;
	static char kb[KMSG_RECORD_MAX + 1];
	static mutex_t kmsg_wlock = MUTEX_INIT;   /* for kb */
	mutex_lock(&kmsg_wlock);
	if (fop_copy_from(kb, buf, len) != 0) { mutex_unlock(&kmsg_wlock); return -EFAULT; }
	size_t i = 0;
	while (i < len) {
		size_t pl = 0;
		int lv = kmsg_level(kb + i, len - i, &pl);
		if (lv >= 0) i += pl;
		size_t e = i;
		while (e < len && kb[e] != '\n') e++;
		if (lv >= 0 || e > i) kmsg_emit(lv >= 0 ? lv : 3, kb + i, e - i);
		i = e + 1;
	}
	mutex_unlock(&kmsg_wlock);
	return (ssize_t)len;
}

/* POLLIN|POLLRDNORM while a record waits, POLLERR|POLLPRI as well once the
 * ring has overtaken the reader, nothing otherwise (Linux devkmsg_poll; no
 * POLLOUT there either). */
static int kmsg_poll(vfs_file_t *f)
{
	int r = kprintf_line_ready((uint64_t)f->pos);
	return r == 2 ? POLLIN_SET | POLLERR | POLLPRI : r ? POLLIN_SET : 0;
}
static struct poll_src *kmsg_poll_src(vfs_file_t *f) { (void)f; return kprintf_poll_src(); }

/* Linux's devkmsg_llseek: SEEK_SET 0 the oldest record, SEEK_END (and
 * SEEK_DATA) past the newest, so a reader takes only what comes next
 * (journald, dmesg -w); any other offset EINVAL, SEEK_CUR ESPIPE. */
static off_t kmsg_seek(vfs_file_t *f, off_t off, int whence)
{
	if (off) return -EINVAL;
	if (whence == 0) { f->pos = 0; return 0; }
	if (whence == 2 || whence == 3) { f->pos = (off_t)kprintf_log_total(); return 0; }
	return -ESPIPE;
}

static vfs_fops_t kmsg_fops = {
	.read  = kmsg_read,
	.seek  = kmsg_seek,
	.write = kmsg_write,
	.write_record = 65536,   /* systemd writev()s "<30>", "systemd", "[1]: ", text: one line */
	.poll  = kmsg_poll,
	.poll_src = kmsg_poll_src,
};

/* ── /dev/rtc0 ───────────────────────────────────────────────── */
/* The hardware clock, as Linux's rtc-cmos has it: RTC_RD_TIME reads the chip,
 * RTC_SET_TIME (hwclock --systohc) writes it, CAP_SYS_TIME. Nothing else writes
 * it: setting the system time leaves it alone. Under ranix.safe (a USB stick
 * booted on someone else's computer) it is not written at all: a Windows on
 * that machine keeps local time there. */

#define RTC_RD_TIME  0x80247009u   /* _IOR('p', 0x09, struct rtc_time) */
#define RTC_SET_TIME 0x4024700au   /* _IOW('p', 0x0a, struct rtc_time) */
#define RTC_AIE_ON   0x7001u       /* _IO('p', 0x01) */
#define RTC_AIE_OFF  0x7002u       /* _IO('p', 0x02) */
#define RTC_ALM_SET  0x40247007u   /* _IOW('p', 0x07, struct rtc_time): the next such hour */
#define RTC_ALM_READ 0x80247008u
#define RTC_WKALM_SET 0x4028700fu  /* _IOW('p', 0x0f, struct rtc_wkalrm): what rtcwake sets */
#define RTC_WKALM_RD 0x80287010u

struct rtc_time {
	int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year;
	int tm_wday, tm_yday, tm_isdst;
};

static void epoch_to_rtc(int64_t t, struct rtc_time *r)
{
	int64_t days = t / 86400, rem = t % 86400;
	if (rem < 0) { rem += 86400; days--; }
	r->tm_hour = (int)(rem / 3600);
	r->tm_min  = (int)((rem % 3600) / 60);
	r->tm_sec  = (int)(rem % 60);
	r->tm_wday = (int)((days + 4) % 7);   /* 1970-01-01 was a Thursday */
	if (r->tm_wday < 0) r->tm_wday += 7;
	int64_t y = 1970;
	for (;;) {
		int leap = (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
		int diy  = leap ? 366 : 365;
		if (days < diy) break;
		days -= diy; y++;
	}
	int leap = (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
	static const int mdays[] = { 31,28,31,30,31,30,31,31,30,31,30,31 };
	r->tm_yday = (int)days;
	int mon = 0;
	for (; mon < 12; mon++) {
		int dim = mdays[mon] + (mon == 1 && leap ? 1 : 0);
		if (days < dim) break;
		days -= dim;
	}
	r->tm_mon  = mon;
	r->tm_mday = (int)days + 1;
	r->tm_year = (int)(y - 1900);
	r->tm_isdst = 0;
}

/* struct rtc_time to Unix seconds; -1 for a field out of range */
static int64_t rtc_to_epoch(const struct rtc_time *r)
{
	static const int mdays[] = { 31,28,31,30,31,30,31,31,30,31,30,31 };
	if (r->tm_mon < 0 || r->tm_mon > 11 || r->tm_mday < 1 || r->tm_mday > 31 || r->tm_hour < 0 ||
	    r->tm_hour > 23 || r->tm_min < 0 || r->tm_min > 59 || r->tm_sec < 0 || r->tm_sec > 59 || r->tm_year < 70 ||
	    r->tm_year > 9999 - 1900)          /* the loop below goes year by year */
		return -1;
	int64_t y = 1900 + (int64_t)r->tm_year, days = 0;
	for (int64_t k = 1970; k < y; k++) days += (k % 4 == 0 && (k % 100 != 0 || k % 400 == 0)) ? 366 : 365;
	int leap = (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
	if (r->tm_mday > mdays[r->tm_mon] + (r->tm_mon == 1 && leap)) return -1;
	for (int m = 0; m < r->tm_mon; m++) days += mdays[m] + (m == 1 && leap ? 1 : 0);
	days += r->tm_mday - 1;
	return days * 86400 + r->tm_hour * 3600 + r->tm_min * 60 + r->tm_sec;
}

struct rtc_wkalrm {
	uint8_t enabled, pending;
	struct rtc_time time;
};

/* without CONFIG_SUSPEND, or a board that has none */
__attribute__((weak)) int rtc_wakealarm_set(int64_t at) { (void)at; return -EINVAL; }
__attribute__((weak)) int64_t rtc_wakealarm_get(void) { return -1; }

/* The alarm of /sys/class/rtc/rtc0/wakealarm by its older name. rtc_alarm keeps the
 * time while it is off (AIE_OFF, then AIE_ON). */
static int64_t rtc_alarm;

static int rtc_alarm_ioctl(uint32_t cmd, uint64_t arg)
{
	struct rtc_wkalrm w;
	void *u = (void *)(uintptr_t)arg;
	int64_t now = arch_rtc_read(), on = rtc_wakealarm_get();
	int enable = 0;

	if (on < 0) return -EINVAL;             /* this clock has none */
	if (on <= now) on = 0;                  /* it has rung */
	int64_t t = on ? on : rtc_alarm;        /* reading changes nothing: anybody may */
	memset(&w, 0, sizeof(w));
	if (cmd == RTC_WKALM_RD || cmd == RTC_ALM_READ) {
		w.enabled = on > 0;
		epoch_to_rtc(t, &w.time);
		if (cmd == RTC_ALM_READ) return copy_to_user(u, &w.time, sizeof(w.time)) ? -EFAULT : 0;
		return copy_to_user(u, &w, sizeof(w)) ? -EFAULT : 0;
	}
	/* the node can be opened by everybody, for the time */
	if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -EPERM;
	if (cmd == RTC_WKALM_SET) {
		if (copy_from_user(&w, u, sizeof(w))) return -EFAULT;
		t = rtc_to_epoch(&w.time);
		if (t < 0) return -EINVAL;
		enable = w.enabled != 0;
	} else if (cmd == RTC_ALM_SET) {
		if (copy_from_user(&w.time, u, sizeof(w.time))) return -EFAULT;
		struct rtc_time d;
		epoch_to_rtc(now, &d);          /* only its hour, minute and second count */
		d.tm_hour = w.time.tm_hour; d.tm_min = w.time.tm_min; d.tm_sec = w.time.tm_sec;
		t = rtc_to_epoch(&d);
		if (t < 0) return -EINVAL;
		if (t <= now) t += 86400;
	} else {
		enable = cmd == RTC_AIE_ON;
	}
	/* a time that has passed is an alarm that has rung */
	rtc_alarm = t;
	return rtc_wakealarm_set(enable && t > now ? t : 0);
}

static int rtc_ioctl(vfs_file_t *f, uint32_t cmd, uint64_t arg)
{
	(void)f;
	struct rtc_time r;
	switch (cmd) {
	case RTC_AIE_ON: case RTC_AIE_OFF: case RTC_ALM_SET: case RTC_ALM_READ:
	case RTC_WKALM_SET: case RTC_WKALM_RD:
		return rtc_alarm_ioctl(cmd, arg);
	}
	if (cmd == RTC_SET_TIME) {
		if (!capable_task(task_current(), CAP_SYS_TIME)) return -EPERM;
		if (copy_from_user(&r, (void *)(uintptr_t)arg, sizeof(r))) return -14;
		int64_t t = rtc_to_epoch(&r);
		if (t < 0) return -EINVAL;
		if (cmdline_has("ranix.safe")) return -EPERM;   /* not ours to change */
		arch_rtc_write(t);
		return 0;
	}
	if (cmd != RTC_RD_TIME) return -ENOTTY;
	memset(&r, 0, sizeof(r));
	epoch_to_rtc(arch_rtc_read(), &r);
	return copy_to_user((void *)(uintptr_t)arg, &r, sizeof(r)) ? -14 : 0;
}

static vfs_fops_t rtc_fops = {
	.ioctl = rtc_ioctl,
};

typedef struct devfs_entry {
	const char         *name;
	mode_t              mode;
	vfs_fops_t         *fops;
	dev_t               rdev;
	struct devfs_entry *next;
	void               *priv;
	gid_t               gid;     /* owning group */
	uid_t               uid;     /* root unless chown'd (udev, logind's seat ACLs) */
	int                 hidden;  /* hardware gone: not looked up, not listed */
	int                 can_go;  /* devfs_node_can_go: its cached names are asked each time */
	uint64_t            ino;     /* given once (devfs_entry_ino), the same in lookup and readdir */
	vfs_inode_t        *ea;      /* holds its extended attributes and ACL, NULL: never had one */
} devfs_entry_t;


typedef struct {
	const char *name;
	const char *target;
} devfs_symlink_t;

/* Links, as Linux's: /dev/stdout opens the file fd 1 names. They were devices
 * passing each read and write on to the fd; one put on fd 1 passed its writes
 * on to itself until the kernel stack overflowed. */
static devfs_symlink_t devfs_symlinks[] = {
	{ "fd",     "/proc/self/fd" },
	{ "stdin",  "/proc/self/fd/0" },
	{ "stdout", "/proc/self/fd/1" },
	{ "stderr", "/proc/self/fd/2" },
};
#define DEVFS_NSYMLINKS 4

/* Empty directories, there to be mounted on: shm (1777) takes a tmpfs, as on
 * Linux. Each devfs mount has its own, so a chroot's devtmpfs offers an empty
 * shm for its own tmpfs (a symlink to /run/shm led a chroot outside itself). */
#define DEVFS_SHM_INO 0xdf00
/* pts, always there as on Linux (devpts is mounted at boot): its nodes come and go with
 * their pty pairs, and with none open the directory was missing (12-07) */
#define DEVFS_PTS_INO 0xdf01

static devfs_entry_t devfs_builtins[] = {
	{ "null",    S_IFCHR | 0666, &null_fops,    0x0103, &devfs_builtins[1] },
	{ "zero",    S_IFCHR | 0666, &zero_fops,    0x0105, &devfs_builtins[2] },
	{ "full",    S_IFCHR | 0666, &full_fops,    0x0107, &devfs_builtins[3] },
	{ "urandom", S_IFCHR | 0666, &urandom_fops, 0x0109, &devfs_builtins[4] },
	{ "random",  S_IFCHR | 0666, &urandom_fops, 0x0108, &devfs_builtins[5] },
	{ "mem",     S_IFCHR | 0640, &mem_fops,     0x0101, NULL               },   /* 1:1, as Linux; root only */
};
static devfs_entry_t *devfs_list = devfs_builtins;
static spinlock_t     devfs_add_lock = SPINLOCK_INIT;   /* devfs_node_add's writers */

void devfs_register_device_priv(const char *name, mode_t mode, dev_t rdev,
                                vfs_fops_t *fops, void *priv)
{
	for (devfs_entry_t *e = devfs_list; e; e = e->next)
		if (strcmp(e->name, name) == 0) return;
	devfs_entry_t *e = kmalloc(sizeof(*e));
	if (!e) return;
	e->name = name;
	e->mode = mode;
	e->rdev = rdev;
	e->fops = fops;
	e->priv = priv;
	e->gid  = 0;
	e->uid  = 0;
	e->hidden = 0;
	e->can_go = 0;
	e->ino = 0;
	e->next = devfs_list;
	devfs_list = e;
}

static devfs_entry_t *devfs_entry_named(const char *name)
{
	devfs_entry_t *e = devfs_list;
	while (e && strcmp(e->name, name)) e = e->next;
	return e;
}

void devfs_node_can_go(const char *name)
{
	devfs_entry_t *e = devfs_entry_named(name);
	if (e) e->can_go = 1;
}

void devfs_node_leave(const char *name)
{
	devfs_entry_t *e = devfs_entry_named(name);
	if (!e) return;
	__atomic_store_n(&e->hidden, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&e->ino, 0, __ATOMIC_RELEASE);   /* the next one is another file */
}

void devfs_node_return(const char *name, mode_t mode)
{
	devfs_entry_t *e = devfs_entry_named(name);
	if (!e) return;
	e->uid = 0;
	e->gid = 0;
	e->mode = mode;
	__atomic_store_n(&e->hidden, 0, __ATOMIC_RELEASE);
}

int devfs_each(int (*fn)(void *arg, const char *name, mode_t mode, dev_t rdev), void *arg)
{
	int r = 0;
	for (devfs_entry_t *e = devfs_list; e && !r; e = e->next)
		if (!e->hidden) r = fn(arg, e->name, e->mode, e->rdev);
	return r;
}

void devfs_register_device_gid_priv(const char *name, mode_t mode, gid_t gid, dev_t rdev,
                                    vfs_fops_t *fops, void *priv)
{
	devfs_register_device_priv(name, mode, rdev, fops, priv);
	for (devfs_entry_t *e = devfs_list; e; e = e->next)
		if (strcmp(e->name, name) == 0) { e->gid = gid; return; }
}

void devfs_register_device_gid(const char *name, mode_t mode, gid_t gid, dev_t rdev,
                               vfs_fops_t *fops)
{
	devfs_register_device_gid_priv(name, mode, gid, rdev, fops, NULL);
}

/* A node added while the system runs (a pty pair's /dev/pts/N), returned so its
 * owner can show and hide it without a walk by name. Published whole, then linked:
 * lookups walk the list without a lock. Added nodes are never removed. */
void *devfs_node_add(const char *name, mode_t mode, dev_t rdev, vfs_fops_t *fops)
{
	devfs_entry_t *e = kmalloc(sizeof(*e));
	if (!e) return NULL;
	e->name = name;
	e->mode = mode;
	e->rdev = rdev;
	e->fops = fops;
	e->priv = NULL;
	e->gid  = 0;
	e->uid  = 0;
	e->hidden = 1;
	e->can_go = 0;
	e->ino = 0;
	uint64_t f = spin_lock_irq(&devfs_add_lock);
	e->next = devfs_list;
	__atomic_store_n(&devfs_list, e, __ATOMIC_RELEASE);
	spin_unlock_irq(&devfs_add_lock, f);
	return e;
}

void devfs_node_set_hidden(void *node, int hidden)
{
	__atomic_store_n(&((devfs_entry_t *)node)->hidden, hidden, __ATOMIC_RELEASE);
}

/* The entry stays when its device leaves, hidden, and is taken again by the next
 * device of that name: lookups walk the list without a lock, and the names a
 * machine ever has are few. */
void devfs_add(const char *path, mode_t mode, gid_t gid, dev_t rdev, vfs_fops_t *fops)
{
	size_t l = strlen(path);
	uint64_t f = spin_lock_irq(&devfs_add_lock);
	devfs_entry_t *e = devfs_list;
	while (e && !(e->hidden && strcmp(e->name, path) == 0)) e = e->next;
	spin_unlock_irq(&devfs_add_lock, f);
	if (!e) {
		char *name = kmalloc(l + 1);
		if (!name) return;
		memcpy(name, path, l + 1);
		if (!(e = devfs_node_add(name, mode, rdev, fops))) { kfree(name); return; }
	}
	e->mode = mode;
	e->uid = 0;
	e->gid = gid;
	e->rdev = rdev;
	e->fops = fops;
	e->ino = 0;                            /* another device: another inode number */
	devfs_node_set_hidden(e, 0);
}

void devfs_del(const char *path, dev_t rdev)
{
	for (devfs_entry_t *e = devfs_list; e; e = e->next)
		if (!e->hidden && e->rdev == rdev && strcmp(e->name, path) == 0) devfs_node_set_hidden(e, 1);
}

void devfs_set_hidden(const char *name, int hidden)
{
	for (devfs_entry_t *e = devfs_list; e; e = e->next)
		if (strcmp(e->name, name) == 0) { e->hidden = hidden; return; }
}

void devfs_register_device(const char *name, mode_t mode, dev_t rdev, vfs_fops_t *fops)
{
	devfs_register_device_priv(name, mode, rdev, fops, NULL);
}
EXPORT_STAY(devfs_register_device);

/* map a device number (major:minor) to its driver fops + priv — lets a node
 * created by mknod(2) in a regular fs route to the same device as /dev/<name>. */
vfs_fops_t *devfs_fops_for_rdev(dev_t rdev, void **priv_out)
{
	for (devfs_entry_t *e = devfs_list; e; e = e->next)
		if (e->rdev == rdev && !e->hidden && (S_ISCHR(e->mode) || S_ISBLK(e->mode))) {
			if (priv_out) *priv_out = e->priv;
			return e->fops;
		}
	return NULL;
}

/* ── iops ────────────────────────────────────────────────────── */

/* past the fixed numbers below 0x10000 (0xd800 links, 0xde00 subdirectories, 0xdf00
 * shm, 0xdf01 pts): thousands of pty nodes would have reached them from 0xd000 */
static uint64_t   dev_ino_next = 0x10000;
static spinlock_t dev_ino_lock = SPINLOCK_INIT;

static vfs_iops_t devfs_node_iops;   /* a device node's: stat only */
static vfs_iops_t devfs_plain_iops;  /* any other node: chown and chmod kept */
static vfs_iops_t devfs_going_iops;  /* one that can go: the same, and asked whether it is still there */
static unsigned attr_major;
static void (*attr_fn)(dev_t rdev, vfs_stat_t *out);
/* the major as new_encode_dev lays it out: a minor past 255 keeps its high bits
 * above the major (pts/300 is 136:300) */
static int attr_major_of(dev_t rdev) { return attr_fn && (((unsigned)rdev & 0xfff00) >> 8) == attr_major; }

/* A node's inode number, the same for every lookup and in readdir, as Linux's: a
 * fresh one per lookup made fstat(fd) and stat(path) disagree once a directory
 * was not cached, and ttyname() (which compares them) lost the terminal (ssh, 12-07). */
static uint64_t devfs_entry_ino(devfs_entry_t *e)
{
	uint64_t v = __atomic_load_n(&e->ino, __ATOMIC_ACQUIRE);
	if (v) return v;
	uint64_t f = spin_lock_irq(&dev_ino_lock);
	if (!e->ino) __atomic_store_n(&e->ino, dev_ino_next++, __ATOMIC_RELEASE);
	v = e->ino;
	spin_unlock_irq(&dev_ino_lock, f);
	return v;
}

static vfs_inode_t *devfs_inode_for(devfs_entry_t *e)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->ino = devfs_entry_ino(e);
	in->mode    = e->mode;
	in->gid     = e->gid;
	in->uid     = e->uid;
	in->nlink   = 1;
	in->rdev    = e->rdev;
	in->refcount= 1;
	in->fops    = e->fops;
	in->priv    = e->priv;
	in->priv_static = 1; /* e->priv is caller/driver-owned, not this inode's to free */
	in->iops = attr_major_of(e->rdev) ? &devfs_node_iops   /* its owner is live (pts) */
	         : e->can_go ? &devfs_going_iops : &devfs_plain_iops;
	in->may_go = in->iops == &devfs_going_iops;
	in->posixacl = in->may_go || in->iops == &devfs_plain_iops;
	if (e->ea) vfs_inode_copy_acl(in, e->ea);
	return in;
}

/* Directories: a device named "snd/controlC0" or "bus/usb/001/002" is found below /dev/snd,
 * /dev/bus/usb/001. One is known by the name of a device in it (priv) and by how many
 * directories it is down, which its inode number says from DEVFS_SUBDIR_INO on. */
#define DEVFS_SUBDIR_INO 0xde00u
#define DEVFS_DEPTH_MAX  0xffu
static size_t subdir_len(const vfs_inode_t *dir)
{
	const char *s = dir->priv;
	uint32_t deep = dir->ino >= DEVFS_SUBDIR_INO && dir->ino <= DEVFS_SUBDIR_INO + DEVFS_DEPTH_MAX ? (uint32_t)(dir->ino - DEVFS_SUBDIR_INO) : 0;
	size_t n = 0;
	for (; s[n] && (s[n] != '/' || deep--); n++) { }
	return n;
}

static int devfs_stat(vfs_inode_t *in, vfs_stat_t *out); /* forward */
static vfs_fops_t devfs_dir_fops;                        /* forward */
static vfs_iops_t devfs_subdir_iops;                     /* forward */

/* i_sb of all there is in /dev, whichever mount shows it: these directories and the
 * ramfs ones with what was made in them are one filesystem (linkat of an O_TMPFILE
 * file asks) */
static char devfs_sb;

static vfs_inode_t *devfs_subdir_make(const char *subdir_name)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->ino      = 0xde00;
	in->mode     = S_IFDIR | 0755;
	in->nlink    = 2;
	in->refcount = 1;
	in->iops     = &devfs_subdir_iops;
	in->fops     = &devfs_dir_fops;
	in->i_sb     = &devfs_sb;
	in->priv     = (void *)subdir_name;
	in->priv_static = 1; /* borrows the static subdir name string */
	/* Asked every time, never from the dentry cache: a node here can be hidden
	 * (a pty pair closed, hardware gone), and a cached name went on resolving
	 * after it was (/dev/pts/1 stat'ed after its pair closed, 12-07). */
	in->no_cache = 1;
	return in;
}

/* A devpts mounted by a less trusted user namespace is one of its own: it has a ptmx, and only the
 * terminals opened through that. i_sb is the number it goes by, never an address. */
static const void *pts_instance(const vfs_inode_t *dir) { return dir->i_sb == &devfs_sb ? NULL : dir->i_sb; }
static vfs_inode_t *pts_ptmx(void *inst)
{
	devfs_entry_t *e = devfs_list;
	while (e && strcmp(e->name, "ptmx")) e = e->next;
	vfs_inode_t *in = e ? devfs_inode_for(e) : NULL;
	if (in) in->i_sb = inst;                 /* its open makes the terminal one of them */
	return in;
}

static vfs_inode_t *devfs_subdir_lookup(vfs_inode_t *dir, const char *name)
{
	if (pts_instance(dir) && !strcmp(name, "ptmx")) return pts_ptmx(dir->i_sb);
	const char *ref = (const char *)dir->priv;
	size_t plen = subdir_len(dir), n = strlen(name);
	for (devfs_entry_t *e = devfs_list; e; e = e->next) {
		if (strncmp(e->name, ref, plen) || e->name[plen] != '/' || strncmp(e->name + plen + 1, name, n)) continue;
		if (!e->name[plen + 1 + n]) return e->hidden || (pts_instance(dir) && !pty_of_instance(e->rdev, pts_instance(dir))) ? NULL : devfs_inode_for(e);
		if (e->name[plen + 1 + n] != '/') continue;
		vfs_inode_t *in = devfs_subdir_make(e->name);
		uint64_t deep = dir->ino >= DEVFS_SUBDIR_INO && dir->ino < DEVFS_SUBDIR_INO + DEVFS_DEPTH_MAX ? dir->ino + 1 : DEVFS_SUBDIR_INO + 1;
		if (in) in->ino = deep;
		return in;
	}
	return NULL;
}

/* the first device below the directory of e that is plen characters long, of those in it */
static int subdir_first(const devfs_entry_t *e, size_t plen)
{
	const devfs_entry_t *k = devfs_list;
	while (k != e && (strncmp(k->name, e->name, plen) || k->name[plen] != '/')) k = k->next;
	return k == e;
}

static int devfs_subdir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	const char *ref = (const char *)dir->priv;
	size_t plen = subdir_len(dir);
	uint32_t count = 0;
	if (pts_instance(dir) && count++ == idx) {
		out->ino = 2;
		out->mode = S_IFCHR | 0666;
		out->next_off = idx + 1;
		memcpy(out->name, "ptmx", 5);
		return 0;
	}
	for (devfs_entry_t *e = devfs_list; e; e = e->next) {
		if (strncmp(e->name, ref, plen) == 0 && e->name[plen] == '/') {
			const char *shortname = e->name + plen + 1, *slash = strchr(shortname, '/');
			if (slash ? !subdir_first(e, (size_t)(slash - e->name)) : e->hidden) continue;
			if (pts_instance(dir) && !pty_of_instance(e->rdev, pts_instance(dir))) continue;
			if (count == idx && slash) {
				out->ino      = DEVFS_SUBDIR_INO + 1;
				out->mode     = S_IFDIR | 0755;
				out->next_off = idx + 1;
				memcpy(out->name, shortname, (size_t)(slash - shortname));
				out->name[slash - shortname] = '\0';
				return 0;
			}
			if (count == idx) {
				out->ino      = devfs_entry_ino(e);
				out->mode     = e->mode;
				out->next_off = idx + 1;
				int nlen = 0; while (shortname[nlen]) nlen++;
				memcpy(out->name, shortname, nlen); out->name[nlen] = '\0';
				return 0;
			}
			count++;
		}
	}
	return -1;
}

static vfs_iops_t devfs_symlink_iops; /* forward */

static vfs_inode_t *devfs_symlink_inode(const devfs_symlink_t *sl)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->ino = 0xd800 + (uint64_t)(sl - devfs_symlinks);   /* as readdir lists it */
	in->mode     = S_IFLNK | 0777;
	in->nlink    = 1;
	in->refcount = 1;
	in->priv     = (void *)sl->target;
	in->priv_static = 1; /* borrows the static symlink-target string */
	in->size     = (uint64_t)strlen(sl->target);
	in->iops     = &devfs_symlink_iops;
	return in;
}

static int devfs_readlink(vfs_inode_t *inode, char *buf, size_t bufsize)
{
	const char *tgt = (const char *)inode->priv;
	if (!tgt) return -1;
	size_t len = strlen(tgt);
	if (len >= bufsize) len = bufsize - 1;
	memcpy(buf, tgt, len);
	buf[len] = '\0';
	return 0;
}

static vfs_iops_t devfs_symlink_iops = {
	.readlink = devfs_readlink,
	.stat     = devfs_stat,
};


static vfs_inode_t *devfs_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	for (int i = 0; i < DEVFS_NSYMLINKS; i++)
		if (strcmp(devfs_symlinks[i].name, name) == 0)
			return devfs_symlink_inode(&devfs_symlinks[i]);
	if (strcmp(name, "shm") == 0) {
		vfs_inode_t *in = devfs_subdir_make("shm/");   /* no devices under it: empty */
		if (in) { in->mode = S_IFDIR | 01777; in->ino = DEVFS_SHM_INO; }
		return in;
	}
	if (strcmp(name, "pts") == 0) {
		vfs_inode_t *in = devfs_subdir_make("pts/");
		if (in) in->ino = DEVFS_PTS_INO;
		return in;
	}
	int nlen = 0; while (name[nlen]) nlen++;
	for (devfs_entry_t *e = devfs_list; e; e = e->next) {
		if (strncmp(e->name, name, (size_t)nlen) == 0 && e->name[nlen] == '/')
			return devfs_subdir_make(e->name);
	}
	for (devfs_entry_t *e = devfs_list; e; e = e->next)
		if (strcmp(e->name, name) == 0)
			return e->hidden ? NULL : devfs_inode_for(e);
	return NULL;
}

static int devfs_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	uint32_t count = 0;

	/* emit symlinks (fd, stdin, stdout, stderr → /proc/self/fd...) */
	for (int i = 0; i < DEVFS_NSYMLINKS; i++, count++) {
		if (count == idx) {
			out->ino      = 0xd800 + (uint64_t)i;
			out->mode     = S_IFLNK | 0777;
			out->next_off = idx + 1;
			int nlen = 0; while (devfs_symlinks[i].name[nlen]) nlen++;
			memcpy(out->name, devfs_symlinks[i].name, (size_t)nlen);
			out->name[nlen] = '\0';
			return 0;
		}
	}

	if (count++ == idx) {
		out->ino      = DEVFS_SHM_INO;
		out->mode     = S_IFDIR | 01777;
		out->next_off = idx + 1;
		memcpy(out->name, "shm", 4);
		return 0;
	}
	if (count++ == idx) {
		out->ino      = DEVFS_PTS_INO;
		out->mode     = S_IFDIR | 0755;
		out->next_off = idx + 1;
		memcpy(out->name, "pts", 4);
		return 0;
	}

	for (devfs_entry_t *e = devfs_list; e; e = e->next) {
		int slash = -1;
		for (int j = 0; e->name[j]; j++) if (e->name[j] == '/') { slash = j; break; }
		if (slash < 0 && e->hidden) continue;   /* hidden: not listed (a directory still is) */
		if (slash == 3 && strncmp(e->name, "pts", 3) == 0) continue;   /* listed above */
		if (slash >= 0) {
			/* Only emit subdir entry for the first device under that prefix */
			int is_first = 1;
			for (devfs_entry_t *k = devfs_list; k != e; k = k->next) {
				if (strncmp(k->name, e->name, (size_t)slash) == 0 &&
				    k->name[slash] == '/') { is_first = 0; break; }
			}
			if (!is_first) continue;
			if (count == idx) {
				out->ino      = 0xde00;
				out->mode     = S_IFDIR | 0755;
				out->next_off = idx + 1;
				memcpy(out->name, e->name, (size_t)slash); out->name[slash] = '\0';
				return 0;
			}
		} else {
			if (count == idx) {
				out->ino      = devfs_entry_ino(e);
				out->mode     = e->mode;
				out->next_off = idx + 1;
				int nlen = 0; while (e->name[nlen]) nlen++;
				memcpy(out->name, e->name, (size_t)nlen); out->name[nlen] = '\0';
				return 0;
			}
		}
		count++;
	}
	return -1;
}

static vfs_iops_t devfs_node_iops = { .stat = devfs_stat };

/* chown, chmod of a node (the VFS checked who may): kept on its entry, since
 * its inode is made afresh at each lookup. udev gives /dev/input/event* group
 * input, /dev/kvm group kvm, /dev/dri/card* group video, by the names in the
 * distribution's /etc/group; the change was lost, and with it the desktop's
 * access to the keyboard and the GPU (Casper Debian, 12-15). */
static devfs_entry_t *devfs_entry_of(const vfs_inode_t *in)
{
	for (devfs_entry_t *e = devfs_list; e; e = e->next)
		if (e->ino == in->ino) return e;
	return NULL;
}

/* Extended attributes and the ACL are kept there too, on an in-core list whose
 * inode only holds it: logind gives the seat's user the sound cards, /dev/kvm and
 * the GPU by an ACL (udev's uaccess), as on Linux's devtmpfs. */
static int devfs_node_setxattr(vfs_inode_t *in, devfs_entry_t *e, const vfs_iattr_t *a)
{
	vfs_inode_t *ea = __atomic_load_n(&e->ea, __ATOMIC_ACQUIRE), *none = NULL;
	if (!ea) {
		if (!(ea = kmalloc(sizeof(*ea)))) return -ENOMEM;
		memset(ea, 0, sizeof(*ea));
		if (!__atomic_compare_exchange_n(&e->ea, &none, ea, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			kfree(ea);
			ea = none;   /* another task's was first */
		}
	}
	vfs_iattr_t x = *a;
	x.valid &= ATTR_XATTR_SET | ATTR_XATTR_REMOVE;
	int r = vfs_iattr_apply(ea, &x);
	if (!r) vfs_inode_copy_acl(in, ea);
	return r;
}

static int devfs_node_setattr(vfs_inode_t *in, const vfs_iattr_t *a)
{
	devfs_entry_t *e = devfs_entry_of(in);
	vfs_iattr_t rest = *a;
	rest.valid &= ~(uint32_t)(ATTR_XATTR_SET | ATTR_XATTR_REMOVE);
	if (rest.valid != a->valid) {
		int r = e ? devfs_node_setxattr(in, e, a) : -ENOENT;
		if (r) return r;
	}
	vfs_iattr_apply(in, &rest);
	if (!e || !(a->valid & (ATTR_MODE | ATTR_UID | ATTR_GID))) return 0;
	uint64_t f = spin_lock_irq(&devfs_add_lock);
	e->uid = in->uid;
	e->gid = in->gid;
	e->mode = (e->mode & 0xF000) | (in->mode & 07777);
	spin_unlock_irq(&devfs_add_lock, f);
	return 0;
}

static ssize_t devfs_node_getxattr(vfs_inode_t *in, const char *name, void *val, size_t size)
{
	devfs_entry_t *e = devfs_entry_of(in);
	return e && e->ea ? vfs_inode_getxattr(e->ea, name, val, size) : -ENODATA;
}

static ssize_t devfs_node_listxattr(vfs_inode_t *in, char *list, size_t size)
{
	devfs_entry_t *e = devfs_entry_of(in);
	return e && e->ea ? vfs_inode_listxattr(e->ea, list, size) : 0;
}

static vfs_iops_t devfs_plain_iops = {
	.setattr   = devfs_node_setattr,
	.getxattr  = devfs_node_getxattr,
	.listxattr = devfs_node_listxattr,
};

static int devfs_node_there(vfs_inode_t *in)
{
	for (devfs_entry_t *e = devfs_list; e; e = e->next)
		if (__atomic_load_n(&e->ino, __ATOMIC_ACQUIRE) == in->ino) return !e->hidden;
	return 0;
}
static vfs_iops_t devfs_going_iops = {
	.setattr   = devfs_node_setattr,
	.getxattr  = devfs_node_getxattr,
	.listxattr = devfs_node_listxattr,
	.revalidate = devfs_node_there,
};
void devfs_set_major_attr(unsigned major, void (*attr)(dev_t rdev, vfs_stat_t *out))
{
	attr_major = major;
	attr_fn = attr;
}

static int devfs_stat(vfs_inode_t *in, vfs_stat_t *out)
{
	out->ino   = in->ino;
	out->mode  = in->mode;
	out->nlink = 1;
	out->uid   = in->uid;
	out->gid   = in->gid;
	out->rdev  = in->rdev;
	out->size  = 0;
	if (S_ISCHR(in->mode) && attr_major_of(in->rdev)) attr_fn(in->rdev, out);
	return 0;
}

static vfs_fops_t devfs_dir_fops = { 0 };

/* ── what root makes in /dev ─────────────────────────────────
 * Linux's devtmpfs is a tmpfs: udev makes /dev/disk/by-uuid/..., /dev/block/
 * MAJ:MIN and /dev/char links, systemd /dev/log and /dev/initctl. Those names
 * live in one ramfs directory shared by every devfs mount, as devtmpfs is one
 * instance; the kernel's own names above stay as they are and cannot be
 * replaced or removed (EEXIST, EPERM). Directories made here are plain ramfs
 * ones, so everything below them is ramfs's.
 *
 * The kernel's own directories (dri, input, snd...) take names the same way,
 * udev's by-path and by-id among them: what was made in one is in a directory
 * of devfs_subs called the same. Not pts, whose names are the PTYs. */
static vfs_inode_t *devfs_upper, *devfs_subs;
static spinlock_t   devfs_upper_lock = SPINLOCK_INIT;

static vfs_iops_t devfs_root_iops;

/* the kernel's own name in dir, the root or one of its directories */
static vfs_inode_t *lower_lookup(vfs_inode_t *dir, const char *name)
{
	return dir->iops == &devfs_root_iops ? devfs_lookup(dir, name) : devfs_subdir_lookup(dir, name);
}

static int lower_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	return dir->iops == &devfs_root_iops ? devfs_readdir(dir, idx, out) : devfs_subdir_readdir(dir, idx, out);
}

/* is it one of the kernel's names? (the lookup's copy is dropped again) */
static int devfs_static_has(vfs_inode_t *dir, const char *name)
{
	vfs_inode_t *in = lower_lookup(dir, name);
	if (!in) return 0;
	vfs_inode_free_xattrs(in);
	kfree(in);   /* a fresh copy whose priv the inode does not own */
	return 1;
}

/* The ramfs directory with what was made in dir; make: there from now on. A
 * directory further down is a ramfs one itself. NULL: none. */
static vfs_inode_t *upper_of(vfs_inode_t *dir, int make)
{
	if (dir->iops == &devfs_root_iops) return devfs_upper;
	if (dir->iops != &devfs_subdir_iops) return dir;
	const char *ref = dir->priv;
	char name[64];
	size_t n = subdir_len(dir);
	if (!devfs_subs || n >= sizeof(name) || (n == 3 && !memcmp(ref, "pts", 3))) return NULL;
	memcpy(name, ref, n);
	name[n] = '\0';
	for (char *c = name; *c; c++) if (*c == '/') *c = '!';     /* one flat list of them */
	vfs_inode_t *up = devfs_subs->iops->lookup(devfs_subs, name);
	if (up || !make) return up;
	devfs_subs->iops->mkdir(devfs_subs, name, 0755);   /* or another task has just */
	return devfs_subs->iops->lookup(devfs_subs, name);
}

static vfs_inode_t *devfs_dir_lookup(vfs_inode_t *dir, const char *name)
{
	vfs_inode_t *in = lower_lookup(dir, name), *up;
	if (in || !(up = upper_of(dir, 0))) return in;
	in = up->iops->lookup(up, name);
	if (in) in->dcache_ok = 1;   /* a ramfs inode, one for all: unlike the nodes beside it */
	return in;
}

static int devfs_dir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	if (lower_readdir(dir, idx, out) == 0) return 0;
	vfs_inode_t *up = upper_of(dir, 0);
	if (!up) return -1;
	uint32_t n = 0;   /* the kernel's names come first */
	vfs_dirent_t tmp;
	while (lower_readdir(dir, n, &tmp) == 0) n++;
	if (idx < n) return -1;
	int r = up->iops->readdir(up, idx - n, out);
	if (r == 0) out->next_off += n;
	return r;
}

/* where a new name goes: err is why not */
static vfs_inode_t *upper_for_new(vfs_inode_t *dir, const char *name, int *err)
{
	*err = -EEXIST;
	if (devfs_static_has(dir, name)) return NULL;
	*err = -EPERM;
	return upper_of(dir, 1);
}

static int devfs_dir_create(vfs_inode_t *dir, const char *name, mode_t mode)
{
	int err;
	vfs_inode_t *up = upper_for_new(dir, name, &err);
	return up ? up->iops->create(up, name, mode) : err;
}
static int devfs_dir_create_open(vfs_inode_t *dir, const char *name, mode_t mode, vfs_inode_t **out)
{
	int err;
	vfs_inode_t *up = upper_for_new(dir, name, &err);
	if (!up) return err;
	int r = up->iops->create_open(up, name, mode, out);
	if (!r) (*out)->dcache_ok = 1;   /* as in devfs_dir_lookup */
	return r;
}
static int devfs_dir_tmpfile(vfs_inode_t *dir, mode_t mode, vfs_inode_t **out)
{
	vfs_inode_t *up = upper_of(dir, 1);
	return up ? up->iops->tmpfile(up, mode, out) : -EOPNOTSUPP;
}
static int devfs_dir_mkdir(vfs_inode_t *dir, const char *name, mode_t mode)
{
	int err;
	vfs_inode_t *up = upper_for_new(dir, name, &err);
	return up ? up->iops->mkdir(up, name, mode) : err;
}
static int devfs_dir_mknod(vfs_inode_t *dir, const char *name, mode_t mode, dev_t dev)
{
	int err;
	vfs_inode_t *up = upper_for_new(dir, name, &err);
	return up ? up->iops->mknod(up, name, mode, dev) : err;
}
static int devfs_dir_symlink(vfs_inode_t *dir, const char *name, const char *target)
{
	int err;
	vfs_inode_t *up = upper_for_new(dir, name, &err);
	return up ? up->iops->symlink(up, name, target) : err;
}
static int devfs_dir_link(vfs_inode_t *dir, const char *name, vfs_inode_t *target)
{
	int err;
	vfs_inode_t *up = upper_for_new(dir, name, &err);
	return up ? up->iops->link(up, name, target) : err;
}
static int devfs_dir_unlink(vfs_inode_t *dir, const char *name)
{
	if (devfs_static_has(dir, name)) return -EPERM;
	vfs_inode_t *up = upper_of(dir, 0);
	return up ? up->iops->unlink(up, name) : -ENOENT;
}
static int devfs_dir_remove(vfs_inode_t *dir, const char *name, int want_dir)
{
	if (devfs_static_has(dir, name)) return -EPERM;
	vfs_inode_t *up = upper_of(dir, 0);
	return up ? up->iops->remove(up, name, want_dir) : -ENOENT;
}
static int devfs_layered(vfs_inode_t *dir) { return dir->iops == &devfs_root_iops || dir->iops == &devfs_subdir_iops; }
static int devfs_dir_rename2(vfs_inode_t *od, const char *on, vfs_inode_t *nd, const char *nn, unsigned fl)
{
	if ((devfs_layered(od) && devfs_static_has(od, on)) || (devfs_layered(nd) && devfs_static_has(nd, nn)))
		return -EPERM;
	vfs_inode_t *a = upper_of(od, 0), *b = upper_of(nd, 1);
	if (!a) return -ENOENT;
	if (!b) return -EPERM;
	return fl ? a->iops->rename2(a, on, b, nn, fl) : a->iops->rename(a, on, b, nn);
}
static int devfs_dir_rename(vfs_inode_t *od, const char *on, vfs_inode_t *nd, const char *nn)
{
	return devfs_dir_rename2(od, on, nd, nn, 0);
}

#define DEVFS_DIR_IOPS { \
	.lookup  = devfs_dir_lookup,  .readdir = devfs_dir_readdir, .stat    = devfs_stat, \
	.create  = devfs_dir_create,  .mkdir   = devfs_dir_mkdir,   .mknod   = devfs_dir_mknod, \
	.create_open = devfs_dir_create_open, .tmpfile = devfs_dir_tmpfile, \
	.symlink = devfs_dir_symlink, .link    = devfs_dir_link,    .unlink  = devfs_dir_unlink, \
	.remove  = devfs_dir_remove,  .rename  = devfs_dir_rename,  .rename2 = devfs_dir_rename2, }
static vfs_iops_t devfs_root_iops = DEVFS_DIR_IOPS, devfs_subdir_iops = DEVFS_DIR_IOPS;

/* The /dev of an agent session. The list applies to the mount, not to the caller,
 * and each mount keeps its own dentries, so a name cached by the host's /dev
 * cannot answer a lookup here. tty, ptmx and pts are left out: PTYs are one pool
 * shared with the host, and /dev/pts/N would reach host terminals. */
static int devfs_session_allows(const char *name)
{
	static const char *const allowed[] = {
		"null", "zero", "full", "random", "urandom", "fd", "stdin", "stdout", "stderr",
	};
	for (unsigned i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++)
		if (strcmp(allowed[i], name) == 0) return 1;
	return 0;
}

static vfs_inode_t *devfs_session_lookup(vfs_inode_t *dir, const char *name)
{
	return devfs_session_allows(name) ? devfs_lookup(dir, name) : NULL;
}

static int devfs_session_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	uint32_t seen = 0;
	for (uint32_t i = 0; devfs_readdir(dir, i, out) == 0; i++)
		if (devfs_session_allows(out->name) && seen++ == idx) {
			out->next_off = idx + 1;
			return 0;
		}
	return -1;
}

static vfs_iops_t devfs_session_iops = {
	.lookup  = devfs_session_lookup,
	.readdir = devfs_session_readdir,
	.stat    = devfs_stat,
};

/* ── mount ────────────────────────────────────────────────────── */

/* one of the ramfs directories every devfs mount shares, made once */
static vfs_inode_t *devfs_shared_dir(vfs_inode_t **at)
{
	vfs_inode_t *up = *at ? NULL : ramfs_dir_new();
	if (up) up->i_sb = &devfs_sb;
	uint64_t f = spin_lock_irq(&devfs_upper_lock);
	if (!*at) { *at = up; up = NULL; }
	spin_unlock_irq(&devfs_upper_lock, f);
	if (up) { kfree(up->priv); kfree(up); }
	return *at;
}

int devfs_mount(vfs_mount_t *mnt, void *data)
{
	vfs_inode_t *root_inode = kmalloc(sizeof(*root_inode));
	if (!root_inode) return -1;
	memset(root_inode, 0, sizeof(*root_inode));
	root_inode->ino     = 1;
	root_inode->mode    = S_IFDIR | 0755;
	root_inode->nlink   = 2;
	root_inode->refcount= 1;
	int session = data && strcmp(data, ASESS_MOUNT_OPT) == 0;
	root_inode->iops    = session ? &devfs_session_iops : &devfs_root_iops;
	if (!session && (!devfs_shared_dir(&devfs_upper) || !devfs_shared_dir(&devfs_subs))) {
		kfree(root_inode);
		return -1;
	}
	root_inode->i_sb    = session ? NULL : &devfs_sb;
	root_inode->fops    = &devfs_dir_fops;

	vfs_dentry_t *root_dentry = vfs_dentry_create(NULL, "/", root_inode);
	if (!root_dentry) { kfree(root_inode); return -1; }
	root_dentry->shared = !session;   /* what was made in /dev is in every such mount */

	mnt->root = root_dentry;
	return vfs_simple_sb(mnt, NULL);
}

/* devpts: the device list's pts/ directory as a filesystem of its own, for
 * `mount -t devpts devpts /dev/pts` (chroots, containers, init scripts). The machine's
 * own mounts share one pool of PTYs, as with Linux's single devpts instance; a less trusted
 * user namespace gets an instance. Options (gid=, mode=, ptmxmode=) are taken and not applied. */
static int devpts_mount(vfs_mount_t *mnt, void *data)
{
	static uint32_t instances;
	(void)data;
	vfs_inode_t *root = devfs_subdir_make("pts/");
	if (!root) return -1;
	if (!vfs_mount_trusted()) root->i_sb = (void *)(uintptr_t)(__atomic_add_fetch(&instances, 1, __ATOMIC_RELAXED) * 2u + 1);
	vfs_dentry_t *d = vfs_dentry_create(NULL, "/", root);
	if (!d) { kfree(root); return -1; }
	mnt->root = d;
	return vfs_simple_sb(mnt, NULL);
}

void devfs_register(void)
{
	vfs_register_fs("devfs", devfs_mount);
	vfs_register_fs("devtmpfs", devfs_mount);   /* keep the name for /proc/mounts + statfs */
	vfs_register_fs("devpts", devpts_mount);
	devfs_register_device("kmsg", S_IFCHR | 0644, 0x010b, &kmsg_fops);     /* 1:11 */
	devfs_register_device("rtc0", S_IFCHR | 0644, 0xfe00, &rtc_fops);      /* 254:0 */
}
