/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/export.h>
#include <drivers/serial/uart.h>
#include <kernel/board.h>
#include <kernel/cmdline.h>
#include <kernel/hal.h>
#include <kernel/irq.h>
#include <kernel/kprintf.h>
#include <kernel/ksyms.h>
#include <kernel/proc.h>
#include <kernel/smp.h>
#include <kernel/pstore.h>
#include <kernel/net/netconsole.h>
#include <kernel/tty/fb_tty.h>
#include <kernel/tty/splash.h>
#include <kernel/watchdog.h>
#include <kernel/lib/string.h>
#include <kernel/sync.h>
#include <kernel/mm/pages.h>
#include <asm/context.h>
#include <kernel/time.h>
#include <kernel/errno.h>
#include <kernel/poll.h>

typedef __builtin_va_list va_list;
#define va_start(v, l) __builtin_va_start(v, l)
#define va_end(v)      __builtin_va_end(v)
#define va_arg(v, l)   __builtin_va_arg(v, l)

static int fb_ready        = 0;
static int at_line_start   = 1;
static spinlock_t kprintf_lock = SPINLOCK_INIT;
static volatile int kprintf_unlocked;   /* panic: the lock's holder may be wedged */

/* Lines that went to the console before the framebuffer console existed (the
 * shadow needs the heap). They are drawn first, so the screen starts with the
 * first kernel message, as the serial line does. Console level applies. */
#define EARLY_CON_SIZE 8192
static char   early_con[EARLY_CON_SIZE];
static size_t early_con_len;
static uint32_t early_con_lost;   /* bytes past the buffer: the screen says so */

void kprintf_set_fb(void)
{
    uint64_t flags = spin_lock_irq(&kprintf_lock);
    if (early_con_len) fb_tty_write(early_con, early_con_len);
    if (early_con_lost) {
        static const char m[] = "[... earlier lines not shown here; dmesg has them all]\n";
        fb_tty_write(m, sizeof(m) - 1);
    }
    early_con_len = 0;
    fb_ready = 1;
    spin_unlock_irq(&kprintf_lock, flags);
    fb_tty_flush();
}


/* ── kernel log ring buffer ───────────────────────────────── */

/* The first lines, before there is memory, go to a small ring in the image;
 * klog_grow moves them to one sized by the RAM. Sizes are powers of two, and a
 * byte's place is its position (log_total) modulo the size. */
#define LOG_EARLY (1 << 14)
#define LOG_LINE  16            /* one line number kept for this many bytes of log */

static char   log_early[LOG_EARLY];
static char  *log_buf  = log_early;
static size_t log_size = LOG_EARLY;
static size_t log_head = 0;
static size_t log_len  = 0;
static uint64_t log_total = 0;   /* bytes ever logged: /dev/kmsg positions count these */
/* The record number /dev/kmsg gives a line is its count since boot, as Linux's
 * sequence number: journald reads a jump as lost records. Lines are found by
 * the byte position of their '\n' in a ring of the newest line_ring of them. */
static uint64_t  line_early[LOG_EARLY / LOG_LINE];
static uint64_t *line_end_pos = line_early;
static size_t    line_ring = LOG_EARLY / LOG_LINE;
static uint64_t  log_lines = 0;   /* '\n's ever logged */

/* The page allocator runs: a ring for this machine, 1/1024 of its RAM, 16 KB to
 * 256 KB (all of it from 256 MB on), with what was logged so far. */
void klog_grow(void)
{
    size_t size = (size_t)ram_share(1024, LOG_EARLY, 1 << 18), lines = size / LOG_LINE;
    if (size <= log_size) return;
    char *b = pages_zalloc(size);
    uint64_t *l = pages_zalloc(lines * sizeof(*l));
    if (!b || !l) { pages_free(b, size); pages_free(l, lines * sizeof(*l)); return; }
    uint64_t f = spin_lock_irq(&kprintf_lock);
    for (uint64_t p = log_total - log_len; p < log_total; p++) b[p % size] = log_buf[p % log_size];
    for (uint64_t n = log_lines > line_ring ? log_lines - line_ring : 0; n < log_lines; n++)
        l[n % lines] = line_end_pos[n % line_ring];
    log_buf = b; log_size = size; log_head = (size_t)(log_total % size);
    line_end_pos = l; line_ring = lines;
    spin_unlock_irq(&kprintf_lock, f);
}

/* Who waits for the next line (/dev/kmsg). kprintf runs anywhere, under any lock, so
 * it only leaves the wake for poll_run_later. */
static poll_later_t log_later = POLL_LATER_INIT;
struct poll_src *kprintf_poll_src(void) { return &log_later.src; }

/* the record number of the line whose '\n' is at end (kprintf_lock held) */
static uint64_t line_seq(uint64_t end)
{
    uint64_t lo = log_lines > line_ring ? log_lines - line_ring : 0, hi = log_lines;
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2;
        uint64_t v = line_end_pos[mid % line_ring];
        if (v == end) return mid;
        if (v < end) lo = mid + 1; else hi = mid;
    }
    return lo;   /* older than the index holds: the oldest it has */
}

/* The newest max bytes of the log logged at or after byte position from (a
 * log_total value; 0: all the ring holds): a reader with a small buffer wants
 * what just happened, not the boot banner. */
static size_t read_log_from(char *dst, size_t max, uint64_t from)
{
    uint64_t have = log_total - from < log_len ? log_total - from : log_len;
    size_t n = have < max ? (size_t)have : max;
    size_t start = (log_head + log_size - n) % log_size;
    if (start + n <= log_size) {
        memcpy(dst, log_buf + start, n);
    } else {
        size_t first = log_size - start;
        memcpy(dst, log_buf + start, first);
        memcpy(dst + first, log_buf, n - first);
    }
    return n;
}

size_t kprintf_read_log(char *dst, size_t max) { return read_log_from(dst, max, 0); }

/* syslog(2)'s view, as Linux's clear_seq: SYSLOG_ACTION_CLEAR (and READ_CLEAR,
 * dmesg -c) hides what is logged so far from READ_ALL, nothing else; the ring,
 * /dev/kmsg and the crash dumps keep it. */
static uint64_t log_clear_at;

size_t kprintf_read_syslog(char *dst, size_t max, int clear)
{
    uint64_t f = spin_lock_irq(&kprintf_lock);
    uint64_t from = log_clear_at;
    if (clear) log_clear_at = log_total;
    spin_unlock_irq(&kprintf_lock, f);
    return dst ? read_log_from(dst, max, from) : 0;
}

size_t kprintf_syslog_len(void)
{
    uint64_t since = log_total - log_clear_at;
    return since < log_len ? (size_t)since : log_len;
}

size_t kprintf_log_len(void) { return log_len; }
uint64_t kprintf_log_total(void) { return log_total; }   /* /dev/kmsg SEEK_END */

/* One whole line of the log, for /dev/kmsg. *pos counts bytes ever logged, so
 * it means the same line however often the ring has wrapped since. The line
 * (without its '\n') goes to dst, cut at max bytes, and *pos moves past it.
 * Returns its length as copied, -EAGAIN when no whole line follows *pos yet,
 * or -EPIPE when the ring has overwritten *pos: *pos then moves to the oldest
 * whole line, so the next read goes on from there (a fresh reader, *pos 0,
 * just starts there). Only the one line is copied, under the log lock. */
long kprintf_read_line(uint64_t *pos, char *dst, size_t max, uint64_t *seq)
{
    uint64_t flags = spin_lock_irq(&kprintf_lock);
    uint64_t oldest = log_total - log_len;
    if (*pos < oldest) {
        /* past a wrap the oldest byte may sit inside a line: skip to the next */
        uint64_t p = oldest;
        while (p < log_total && log_buf[p % log_size] != '\n') p++;
        int fresh = (*pos == 0);
        *pos = p < log_total ? p + 1 : p;
        if (!fresh) { spin_unlock_irq(&kprintf_lock, flags); return -EPIPE; }
    }
    long rc = -EAGAIN;
    uint64_t end = *pos;
    while (end < log_total && log_buf[end % log_size] != '\n') end++;
    if (end < log_total) {                       /* a whole line */
        size_t n = 0;
        for (uint64_t p = *pos; p < end && n < max; p++)
            dst[n++] = log_buf[p % log_size];
        *pos = end + 1;
        if (seq) *seq = line_seq(end);
        rc = (long)n;
    }
    spin_unlock_irq(&kprintf_lock, flags);
    return rc;
}

/* What a /dev/kmsg reader at *pos may read now, for poll: 1 when a whole
 * line follows, 2 when the ring has overwritten pos (the next read is EPIPE),
 * 0 when nothing does yet. */
int kprintf_line_ready(uint64_t pos)
{
    uint64_t flags = spin_lock_irq(&kprintf_lock);
    int r = 0;
    if (pos && pos < log_total - log_len) {
        r = 2;
    } else {
        if (pos < log_total - log_len) pos = log_total - log_len;
        for (uint64_t p = pos; p < log_total; p++)
            if (log_buf[p % log_size] == '\n') { r = 1; break; }
    }
    spin_unlock_irq(&kprintf_lock, flags);
    return r;
}

static int console_level = KLOG_INFO;
static int line_level    = KLOG_INFO;   /* of the line being written */
static int console_on    = 1;           /* that line goes to the console too */

/* The boot screen shows the whole log when asked (splash.c). */
void klog_set_console_level(int level) { console_level = level; }
int  klog_get_console_level(void)      { return console_level; }

/* Linux's console_loglevel N lets through messages of priority below N (0
 * emergency .. 7 debug); Ranix's levels group those: critical 0-2, error 3,
 * warning 4, info 5-6, debug 7. A panic is shown at every level. dmesg -n and /proc/sys/kernel/printk speak Linux's. */
int klog_level_from_linux(int n)
{
	return n <= 3 ? KLOG_CRIT : n == 4 ? KLOG_ERR : n == 5 ? KLOG_WARN : n <= 7 ? KLOG_INFO : KLOG_DEBUG;
}

int klog_level_to_linux(int level)
{
	return level <= KLOG_CRIT ? 3 : level == KLOG_ERR ? 4 : level == KLOG_WARN ? 5 : level == KLOG_INFO ? 7 : 8;
}

void klog_setup(void)
{
    char b[8];
    /* quiet is Linux's console_loglevel 4: errors on the console, the rest in
     * the ring (dmesg). It kept warnings, and a NIC's "link down", DHCP retries
     * and a suppression summary landed in the middle of the try ISO's shell
     * after its prompt, where Linux shows nothing. */
    if (cmdline_has("quiet") && !cmdline_has("ranix.verbose")) console_level = klog_level_from_linux(4);
    /* loglevel=N as Linux's: what is below N reaches the console */
    if (cmdline_get("loglevel", b, sizeof(b)) && b[0] >= '0' && b[0] <= '9' && !b[1])
        console_level = klog_level_from_linux(b[0] - '0');
    if (cmdline_get("ranix.loglevel", b, sizeof(b)) && b[0] >= '0' && b[0] <= '9' && !b[1])
        console_level = b[0] - '0';
}

/* The VT's share of a kernel line goes to it in one piece, so a program
 * writing the same VT cannot land inside it (Linux holds the console lock
 * while it prints a record). A full buffer goes early and the rest follows;
 * it is a staging area, not a limit on a line. */
static char   con_line[256];
static size_t con_line_len;
static int    con_line_new;   /* what it holds begins a kernel line */

static void con_line_flush(void)
{
    if (!con_line_len) return;
    fb_tty_kernel_write(con_line, con_line_len, con_line_new);
    con_line_len = 0;
    con_line_new = 0;
}

static void _emit(char c)
{
    if (console_on) {
        if (c == '\n')
            uart_putc('\r');
        uart_putc(c);
        if (fb_ready) {
            con_line[con_line_len++] = c;
            if (c == '\n' || con_line_len == sizeof(con_line)) con_line_flush();
        }
        else if (early_con_len < EARLY_CON_SIZE)
            early_con[early_con_len++] = c;
        else
            early_con_lost++;
    }
    if (c == '\n') line_end_pos[log_lines++ % line_ring] = log_total;
    log_buf[log_head] = c;
    log_head = (log_head + 1) % log_size;
    if (log_len < log_size) log_len++;
    log_total++;
    if (c == '\n') poll_wake_later(&log_later, POLLIN_SET);
    pstore_putc(c);
    netconsole_putc(c, kprintf_unlocked);
}

static int suppress_ts = 0;   /* panic banner: no [   S.UUUUUU] prefix */

/* The rate limiter's slot whose line is being printed (kprintf_lock held), its
 * text kept for the summary: -1 when none */
#define RL_LAST 80
static int  cap_slot = -1, cap_len;
static char *cap_buf;
/* A line is its first kprintf and the KERN_CONT pieces after it up to '\n':
 * the rate limiter decides for the whole line, so the pieces of a dropped one
 * are dropped too (they printed as stray lines of their own) and the pieces of
 * a kept one go into the summary's text with it. */
static int  line_dropped;

static void _putc(char c)
{
    int stamp = 0;
    if (at_line_start && c != '\n') {
        con_line_flush();
        con_line_new = console_on;
        stamp = !suppress_ts;
        at_line_start = 0;
    }
    if (stamp) {
        /* prepend [    S.UUUUUU] timestamp: the monotonic clock, as Linux's
         * local_clock, so the log and /proc/uptime agree; the tick count
         * falls behind it where ticks are lost (4.4 s in 234 s in a KVM guest) */
        uint64_t t    = mono_ns();
        uint32_t secs = (uint32_t)(t / 1000000000ULL);
        uint32_t usec = (uint32_t)((t % 1000000000ULL) / 1000);
        int i;
        _emit('[');
        /* 5-digit seconds, space-padded */
        i = 0;
        char sbuf[6]; uint32_t s2 = secs;
        do { sbuf[i++] = '0' + s2 % 10; s2 /= 10; } while (s2);
        while (i < 5) sbuf[i++] = ' ';
        while (i--) _emit(sbuf[i]);
        _emit('.');
        /* 6-digit microseconds, zero-padded */
        i = 0;
        char ubuf[6]; uint32_t u2 = usec;
        do { ubuf[i++] = '0' + u2 % 10; u2 /= 10; } while (u2 && i < 6);
        while (i < 6) ubuf[i++] = '0';
        while (i--) _emit(ubuf[i]);
        _emit(']'); _emit(' ');
    }
    if (c == '\n')
        at_line_start = 1;
    else if (cap_slot >= 0 && cap_len < RL_LAST - 1)
        cap_buf[cap_len++] = c;
    _emit(c);
}

static void _puts(const char *s)
{
    while (*s)
        _putc(*s++);
}

/* A string argument is data: a name or path a user chose, read back from a
 * device, sent to /dev/kmsg. Its control bytes are written as \xNN, as Linux
 * prints them in /dev/kmsg records, so the text cannot end the line and start
 * one that looks like the kernel's own, nor drive the console. A tab stays. */
static void _puts_data(const char *s)
{
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c < 0x20 && c != '\t') || c == 0x7f) {
            _putc('\\'); _putc('x');
            _putc("0123456789abcdef"[c >> 4]); _putc("0123456789abcdef"[c & 15]);
        } else {
            _putc((char)c);
        }
    }
}

static void fmt_uint(uint64_t n, int base, int width, char pad, int upper)
{
    char buf[64];
    int  i = 0;
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";

    if (n == 0)
        buf[i++] = '0';
    else
        while (n) { buf[i++] = digits[n % (unsigned)base]; n /= (unsigned)base; }

    while (i < width)
        buf[i++] = pad;

    while (i--)
        _putc(buf[i]);
}

/* ── rate limit ───────────────────────────────────────────────
 * A call site is known by its format string: past RL_BURST calls in RL_WINDOW its
 * lines are dropped, and one summary line says how many once the window is over.
 * Nothing is counted before the timer runs: no window could ever end. */
#define RL_SLOTS   16
#define RL_BURST   10
#define RL_WINDOW  (5u * TIMER_HZ)

static struct {
    const char *fmt;
    uint64_t    start;
    uint32_t    seen, dropped;
    char        last[RL_LAST];   /* the last line of it that was printed */
} rl[RL_SLOTS];

static void rl_summary(int i)
{
    int saved_level = line_level, saved_on = console_on;
    line_level = KLOG_WARN;
    console_on = line_level <= console_level;
    if (!at_line_start) _putc('\n');
    _puts("log: ");
    fmt_uint(rl[i].dropped, 10, 0, ' ', 0);
    /* the last of them printed, as text: the format itself showed "%s" */
    _puts(" similar lines suppressed, like: ");
    for (const char *f = rl[i].last; *f; f++) _putc(*f);
    _putc('\n');
    rl[i].dropped = 0;
    line_level = saved_level;
    console_on = saved_on;
}

static int rl_drop(const char *fmt, int *slot)
{
    uint64_t now = kernel_ticks;
    int i = -1, oldest = 0;
    for (int k = 0; k < RL_SLOTS; k++) {
        if (rl[k].dropped && now - rl[k].start >= RL_WINDOW) rl_summary(k);
        if (rl[k].fmt == fmt) i = k;
        if (rl[k].start < rl[oldest].start) oldest = k;
    }
    /* Any free slot will do. By the address of the format two that take turns could
     * share one, each threw the other out, and neither was ever limited. */
    if (i < 0) i = oldest;
    if (rl[i].fmt != fmt || now - rl[i].start >= RL_WINDOW) {
        if (rl[i].dropped) rl_summary(i);
        rl[i].fmt = fmt;
        rl[i].start = now;
        rl[i].seen = 0;
    }
    *slot = i;
    if (++rl[i].seen <= RL_BURST) return 0;
    rl[i].dropped++;
    return 1;
}

void kprintf(const char *fmt, ...)
{
    int level = KLOG_INFO, cont = 0;
    if (fmt[0] == KLOG_TAG && fmt[1]) {
        cont = fmt[1] == 'c';
        if (!cont) level = fmt[1] - '0';
        fmt += 2;
    }

    int locked = !kprintf_unlocked;
    uint64_t flags = locked ? spin_lock_irq(&kprintf_lock) : 0;
    va_list args;
    va_start(args, fmt);

    int slot = -1;
    if (!cont) {
        cap_slot = -1;   /* before rl_drop: a summary it prints is no one's text */
        line_dropped = locked && kernel_ticks && rl_drop(fmt, &slot);
    }
    if (line_dropped) {
        va_end(args);
        con_line_flush();
        if (locked) spin_unlock_irq(&kprintf_lock, flags);
        return;
    }
    if (slot >= 0) { cap_slot = slot; cap_len = 0; cap_buf = rl[slot].last; }
    if (!cont || at_line_start) {
        line_level = level;
        if (level <= KLOG_ERR && level <= console_level) splash_error_line();   /* what comes to the screen is not hidden there */
    }
    console_on = !locked || line_level <= console_level;

    while (*fmt) {
        if (*fmt != '%') { _putc(*fmt++); continue; }
        fmt++;

        char pad = ' ';
        if (*fmt == '0') { pad = '0'; fmt++; }

        int width = 0;
        while (*fmt >= '0' && *fmt <= '9')
            width = width * 10 + (*fmt++ - '0');

        /* C's length modifiers at C's widths: l a long, ll a long long (uint64_t
         * everywhere), z a size_t; on a 32-bit CPU the three differ */
        int lng = 0;
        while (*fmt == 'l') { lng++; fmt++; }
        if (*fmt == 'z') { lng = sizeof(size_t) == sizeof(long long) ? 2 : 1; fmt++; }
#define ARG_S() (lng >= 2 ? (int64_t)va_arg(args, long long) : lng ? (int64_t)va_arg(args, long) : (int64_t)va_arg(args, int))
#define ARG_U() (lng >= 2 ? (uint64_t)va_arg(args, unsigned long long) : lng ? (uint64_t)va_arg(args, unsigned long) : (uint64_t)va_arg(args, unsigned int))

        switch (*fmt) {
        case 'd': case 'i': {
            int64_t v = ARG_S();
            if (v < 0) { _putc('-'); fmt_uint((uint64_t)-v, 10, width, pad, 0); }
            else        fmt_uint((uint64_t)v,  10, width, pad, 0);
            break;
        }
        case 'u':
            fmt_uint(ARG_U(), 10, width, pad, 0);
            break;
        case 'x':
            fmt_uint(ARG_U(), 16, width, pad, 0);
            break;
        case 'X':
            fmt_uint(ARG_U(), 16, width, pad, 1);
            break;
        case 'p': {
            uint64_t v = (uintptr_t)va_arg(args, void *);
            _puts("0x");
            fmt_uint(v, 16, 2 * (int)sizeof(void *), '0', 0);
            break;
        }
        case 's': {
            const char *s = va_arg(args, const char *);
            _puts_data(s ? s : "(null)");
            break;
        }
        case 'c':
            _putc((char)va_arg(args, int));
            break;
        case '%':
            _putc('%');
            break;
        default:
            _putc('%');
            _putc(*fmt);
            break;
        }
        fmt++;
    }

    va_end(args);
    if (cap_slot >= 0) {   /* the line goes on in KERN_CONT pieces: keep taking it */
        cap_buf[cap_len] = '\0';
        if (at_line_start) cap_slot = -1;
    }
    con_line_flush();
    pstore_commit();
    if (locked) spin_unlock_irq(&kprintf_lock, flags);
}
EXPORT(kprintf);

/* Header updates share the log's serialization: pstore has no lock of its own. */
void klog_pstore_beat(uint64_t ticks)
{
    uint64_t flags = spin_lock_irq(&kprintf_lock);
    pstore_beat(ticks);
    spin_unlock_irq(&kprintf_lock, flags);
}

void kprintf_flush(void)
{
    if (fb_ready)
        fb_tty_flush();
}

static void panic_sym(uint64_t pc)
{
    uint64_t off = 0;
    const char *s = ksym_lookup(pc, &off);
    if (s) kprintf("    %s+0x%llx  (0x%016llx)\n", s, off, pc);
    else   kprintf("    0x%016llx\n", pc);
}

/* Turn a raw fault address + access kind into a human reading: which region of
 * the address space it lands in and the most likely root cause. This is where we
 * go past a Linux oops — it dumps the numbers and leaves you to interpret them;
 * we name the region and venture a diagnosis. is_perm = permission/protection
 * fault (page present), else the page was not mapped. */
void panic_fault_detail(uint64_t fa, uint64_t sp, int is_write,
                        int is_perm, int is_fetch, int compact, int tiny)
{
    if (tiny) return;   /* tiniest screens: the decode line in the core is enough */

    const char *region;
    if (fa < 0x1000)                     region = "null page (NULL + small offset)";
    else if (fa < 0x10000)               region = "low memory (likely NULL-derived ptr)";
    else if (fa >= ARCH_KERNEL_VA_MIN) region = "kernel space";
    else                                 region = "user space";

    const char *cause;
    if (fa < 0x10000)
        cause = is_fetch ? "call through NULL/garbage function pointer"
                         : "NULL-pointer dereference";
    else if (sp && (fa > sp ? fa - sp : sp - fa) < 0x4000)
        cause = "stack overflow / out-of-bounds stack access";
    else if (is_perm && is_write)
        cause = "write to read-only page (W^X, .rodata, or un-COW'd)";
    else if (is_perm && is_fetch)
        cause = "execute from no-execute page (W^X violation)";
    else if (is_perm)
        cause = "protection violation on a mapped page";
    else
        cause = "unmapped memory (use-after-free, wild pointer, or unstack-grown)";

    /* Mid-size screens (80x25) get one combined line; big screens get both. */
    if (compact)
        kprintf("  analysis %s \xc2\xb7 likely %s\n", region, cause);
    else {
        kprintf("  region  %s\n", region);
        kprintf("  reason  likely %s\n", cause);
    }
}

/* Branded panic screen — plain ASCII, no color and no timestamps, so it reads
 * identically on a monochrome framebuffer and a serial line. Rich enough that a
 * photo of the screen is sufficient to diagnose: symbolized fault site and call
 * trace (kallsyms), full register file, and the exact build identity. */
/* The panic stops every other CPU where it stands, as Linux's
 * smp_send_stop: the screen says "state frozen", and a CPU still running
 * could change the state it shows, fill the log or keep driving a device.
 * The panicking CPU asks the arch to interrupt the others (an NMI on x86,
 * which reaches a CPU spinning with interrupts off); each one counts itself
 * and halts for good. A CPU can stop with a lock held (the screen's, a network
 * card's), so once all of them stopped the locks are open to the one CPU left
 * (spin_alone). One that does not answer is not running where the request cannot
 * be masked: the host has stopped it, and it takes the request before anything
 * else when it is back. Where it can be masked (arch_smp_stop_others says 0) that
 * CPU may still run, and the locks stay real. */
static volatile uint32_t panic_stopper;   /* the panicking CPU's id + 1, once it stops the rest */
static volatile uint32_t panic_stopped;
static int               panic_others;    /* CPUs asked to stop */

void kpanic_stop_check(void)
{
    uint32_t by = panic_stopper;
    /* the watchdog's NMI can land on the panicking CPU too: it goes on */
    if (!by || by == (uint32_t)arch_get_cpu_ctx()->cpu_id + 1) return;
    irq_disable();
    atomic_fetch_add32(&panic_stopped, 1);
    for (;;) arch_halt();
}

static void panic_stop_others(uint32_t me)
{
    int sure = 0;   /* a CPU that is late runs nothing of its own any more */
    panic_others = smp_ncpus - 1;
    if (panic_others > 0) {
        panic_stopper = me;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        sure = arch_smp_stop_others();
        /* a moment for them to answer; the report is written either way */
        for (uint64_t spin = 0; spin < 200000000ULL && panic_stopped < (uint32_t)panic_others; spin++)
            cpu_relax();
    }
    if (sure || panic_others <= 0 || panic_stopped >= (uint32_t)panic_others) spin_alone = 1;
}

/* Claim the panic for this CPU. A second panic on the same CPU (a fault while
 * painting) resets; another CPU halts quietly and lets the first one finish. */
static void panic_enter(const char *msg)
{
    static volatile uint32_t panic_owner = 0;   /* cpu id + 1 */

    irq_disable();
    uint32_t me = (uint32_t)arch_get_cpu_ctx()->cpu_id + 1;
    uint32_t prev = atomic_cmpxchg32(&panic_owner, 0, me);
    if (prev) {
        /* Same CPU: a fault while painting the panic. Other CPU: let the first
         * one finish. Neither may print. */
        if (prev == me) panic_reset_nested();
        for (;;) arch_halt();
    }
    cpu_unwatch();               /* the reset delay is spun with interrupts off */
    panic_stop_others(me);       /* nothing else may move while the state is shown */
    kprintf_unlocked = 1;
    fb_tty_sync();               /* every line on the screen before the next step */
    splash_panic();              /* no CPU's tick may paint over the panic screen */
    panic_reset_begin(msg);      /* before anything that can wedge or fault */
    suppress_ts = 1;
}

/* Code bytes and raw stack words, when the screen has room for them. */
static void panic_code_and_stack(const char *sym, uint64_t pc, uint64_t sp, int compact)
{
    /* Instruction bytes at the fault site — only when pc is a known text symbol,
     * so we never fetch from an unmapped page and double-fault. */
    if (sym && !compact) {
        kprintf("  code    ");
        const unsigned char *ip = (const unsigned char *)pc;
        for (int i = 0; i < 16; i++)
            kprintf("%02x ", ip[i]);
        kprintf("\n");
    }

    /* Raw stack words — a backstop when the frame-pointer unwind can't proceed. */
    /* a stack overflow's sp is in the guard page: start at the first word past it */
    while (!compact && sp >= ARCH_KERNEL_VA_MIN && arch_kaddr_unreadable(sp) && (sp & 0xFFF)) sp += 8;
    if (!compact && sp >= ARCH_KERNEL_VA_MIN && (sp & 7) == 0 && !arch_kaddr_unreadable(sp) &&
        !arch_kaddr_unreadable(sp + 40)) {
        const uint64_t *s = (const uint64_t *)sp;
        kprintf("  stack   %016llx %016llx %016llx\n          %016llx %016llx %016llx\n",
                s[0], s[1], s[2], s[3], s[4], s[5]);
    }
}

/* Walk the frame pointers and print each return address as a symbol. */
static void panic_call_trace(uint64_t pc, uint64_t fp)
{
    kprintf("  call trace\n");
    panic_sym(pc);
    uintptr_t f = (uintptr_t)fp, ret;   /* arch_frame_step: checked steps, none on mips */
    for (int i = 0; i < 24 && arch_frame_step(&f, &ret) && ret; i++)
        panic_sym(ret);
}

/* Lines a boot stop (no root device, no init) leaves for the panic screen:
 * what was looked for and what was there. The screen is cleared for the
 * panic, so the device list and the initramfs count printed before it were
 * not on the photo a tester sends. Kept as text: nothing is read at panic time. */
static char panic_notes[4096];
static size_t panic_notes_len;

void kpanic_note(const char *line)
{
    size_t n = strlen(line);
    if (panic_notes_len + n + 2 > sizeof panic_notes) return;
    memcpy(panic_notes + panic_notes_len, line, n);
    panic_notes_len += n;
    panic_notes[panic_notes_len++] = '\n';
    panic_notes[panic_notes_len] = '\0';
}

/* Text for the panic screen: its last rows lines that say something, without
 * escape sequences and control characters. from: where the first whole line starts. */
static void note_last_lines(const char *s, size_t n, size_t from, int rows, const char *head)
{
    size_t start = n;
    int found = 0, text = 0;
    for (size_t i = n; i > from && found < rows; i--) {
        if (s[i - 1] == '\n') { found += text; text = 0; }
        else if ((unsigned char)s[i - 1] > ' ') text = 1;
        if (found < rows) start = i - 1;
    }
    char line[132];
    size_t w = 0;
    int esc = 0;                      /* 1 after ESC, 2 in ESC [, 3 in ESC ], 4 one byte to go */
    for (size_t i = start; i <= n; i++) {
        unsigned char c = i < n ? (unsigned char)s[i] : '\n';
        if (c != '\n' && esc) {
            if (esc == 1) esc = c == '[' ? 2 : c == ']' ? 3 : c == '(' || c == ')' || c == '#' ? 4 : 0;
            else if (esc == 2) esc = c >= 0x40 && c <= 0x7E ? 0 : 2;
            else if (esc == 3) esc = c == 7 ? 0 : c == 27 ? 1 : 3;
            else esc = 0;
            continue;
        }
        if (c == 27) { esc = 1; continue; }
        if (c != '\n') {
            if (c == '\t') c = ' ';
            if (c >= ' ' && c != 127 && w < sizeof line - 3) {
                if (!w) { line[w++] = ' '; line[w++] = ' '; }
                line[w++] = (char)c;
            }
            continue;
        }
        esc = 0;
        while (w && line[w - 1] == ' ') w--;
        if (!w) continue;
        line[w] = '\0';
        if (head) { kpanic_note(head); head = NULL; }
        kpanic_note(line);
        w = 0;
    }
}

/* The first program's end is explained by what was said before it, a library that
 * is missing for one, and the panic screen is about to cover that. */
static int panic_last_words;
void kpanic_wants_last_words(void) { panic_last_words = 1; }

static void panic_note_last_words(void)
{
    static char buf[2048];
    if (!panic_last_words) return;
    int cols = 0, rows = 0;
    if (fb_ready) fb_tty_get_size(&cols, &rows);
    int want = rows > 0 && rows < 45 ? 3 : 8;      /* the rest of the report takes 27 rows */
    for (int log = 0; log < 2; log++) {
        size_t n = log ? kprintf_read_log(buf, sizeof buf) : fb_tty_console_tail(buf, sizeof buf), from = 0;
        while (n == sizeof buf && from < n && buf[from] != '\n') from++;     /* cut by the buffer */
        note_last_lines(buf, n, from, want,
                        log ? "log     the kernel's last lines:" : "console the last lines programs wrote:");
    }
}

static void panic_print_notes(void)
{
    for (const char *p = panic_notes; *p; ) {
        char line[160];
        size_t n = 0;
        while (*p && *p != '\n') {
            if (n < sizeof line - 1) line[n++] = *p;
            p++;
        }
        line[n] = '\0';
        kprintf("  %s\n", line);
        if (*p) p++;
    }
}

/* Branded panic screen — plain ASCII, no color and no timestamps, so it reads
 * identically on a monochrome framebuffer and a serial line. Rich enough that a
 * photo of the screen is sufficient to diagnose: symbolized fault site and call
 * trace (kallsyms), full register file, and the exact build identity. */
void panic_report(const char *msg, arch_context_t *ctx)
{
    panic_enter(msg);
    panic_note_last_words();     /* before this report's own lines */

    /* Fit the screen: clear it (start at the top, nothing scrolls off) and, if the
     * framebuffer console is short, drop the optional detail so the essentials —
     * banner, fault, location, build, call trace — are always fully visible and
     * photo-able. Serial (rows == 0) always gets the full dump. */
    int pcols = 0, prows = 0;
    if (fb_ready) {
        fb_tty_clear();
        fb_tty_get_size(&pcols, &prows);
    }
    /* Tiers by screen height (rows == 0 means serial → always full):
     *   >= 30 : everything (~27 lines)
     *   >= 20 : drop the optional stack + code dumps
     *   <  20 : also collapse the register file to one summary line
     * The always-shown core (banner, fault, location, build, call trace) is
     * ~16 lines, so it fits any console down to ~17 rows. */
    int compact = (prows > 0 && prows < 30);   /* drop stack + code */
    int tiny    = (prows > 0 && prows < 20);   /* collapse registers */

    process_t *p     = task_current();
    cpu_context_t *c = arch_get_cpu_ctx();
    int p_ok = ((uint64_t)p >= ARCH_KERNEL_VA_MIN);   /* kernel pointer? */

    uint64_t pc = ctx ? CTX_PC(ctx) : (uint64_t)__builtin_return_address(0);
    uint64_t fp = ctx ? CTX_FP(ctx) : (uint64_t)__builtin_frame_address(0);
    uint64_t sp = ctx ? CTX_SP(ctx) : (uint64_t)__builtin_frame_address(0);
    arch_panic_snapshot();   /* the fault registers, before anything below can change them */
    uint64_t up_s  = kernel_ticks / TIMER_HZ;
    uint64_t up_ms = (kernel_ticks % TIMER_HZ) * 1000 / TIMER_HZ;

    /* Essentials first — anything below that walks memory could itself fault and
     * trip the recursion guard, so the must-have facts are already on screen. */
    kprintf("\n  RANIX kernel panic\n\n");
    kprintf("  The good news: I caught it. The bad news: I can't continue.\n");
    kprintf("  Snap a photo of this screen and we'll know what happened.\n\n");

    kprintf("  stop    %s\n", msg);
    arch_panic_fault(ctx, sp, compact, tiny);
    uint64_t off = 0;
    const char *sym = ksym_lookup(pc, &off);
    if (sym) kprintf("  where   %s+0x%llx  (0x%016llx)\n", sym, off, pc);
    else     kprintf("  where   0x%016llx\n", pc);

    /* wd_where is the last region a breadcrumb marked, not where the CPU is: a
     * stack overflow in a watchdog test thread read "in signal_dispatch" */
    kprintf("  who     CPU %llu  PID %d (%s)  last mark %s\n",
            c ? c->cpu_id : 0, p_ok ? (int)p->pid : -1,
            p_ok ? p->name : "?", c && c->wd_where ? c->wd_where : "?");
    if (panic_others > 0)
        kprintf("  cpus    %u of %d others stopped\n", (unsigned)panic_stopped, panic_others);
    kprintf("  build   ranix %s [%s] %s  %s\n", ranix_version, ranix_gitrev, ranix_arch, ranix_builddate);
    kprintf("  uptime  %llu.%03llus\n", up_s, up_ms);

    /* A boot stop's notes take the room of the register and stack dumps,
     * which say nothing about a missing disk or init. */
    if (panic_notes_len) {
        kprintf("\n");
        panic_print_notes();
        kprintf("\n");
    } else {
        if (ctx) {
            kprintf("  registers\n");
            arch_panic_registers(ctx, tiny);
        }
        panic_code_and_stack(sym, pc, sp, compact);
    }

    panic_call_trace(pc, fp);

    if (panic_will_reset())
        kprintf("\n  rebooting...   [ end of panic ]\n");
    else
        kprintf("\n  state frozen -- please power-cycle the machine.   [ end of panic ]\n");
    if (fb_ready)
        fb_tty_flush();
    netconsole_flush(1);
    panic_reset_finish();
    for (;;)
        arch_halt();
}

void kpanic(const char *msg)
{
    panic_report(msg, 0);
}
EXPORT(kpanic);
