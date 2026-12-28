/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/termios_abi.h>
#include <kernel/tty/tty_core.h>
#include <kernel/tty/fb_tty.h>
#include <kernel/tty/serial_core.h>
#include <kernel/tty/splash.h>
#include <kernel/kprintf.h>
#include <kernel/lib/kfmt.h>
#include <drivers/serial/uart.h>
#include <kernel/fs/devfs.h>
#include <kernel/proc.h>
#include <kernel/sync.h>
#include <kernel/lib/string.h>
#include <kernel/input.h>
#include <kernel/tick.h>
#include <kernel/hal.h>
#include <kernel/errno.h>
#include <kernel/tty/keyboard.h>
#include <kernel/mm/heap.h>
#include <kernel/capabilities.h>
#include <kernel/poll.h>

/* c_lflag bits */
#define ISIG    0x00000001
#define ICANON  0x00000002
#define ECHO    0x00000008
#define ECHOE   0x00000010
#define ECHOK   0x00000020
#define ECHOCTL 0x00000200
#define ECHOKE  0x00000800
#define TOSTOP  0x00000100
#define NOFLSH  0x00000080
#define IEXTEN  0x00008000

/* c_cc indices (termios) */
#define VINTR    0
#define VQUIT    1
#define VERASE   2
#define VKILL    3
#define VEOF     4
#define VTIME    5
#define VMIN     6
#define VSUSP   10
#define NCCS    19

#define TTY_BUF_SIZE 65536

typedef struct {
    char     input_buf[TTY_BUF_SIZE];
    int      in_head, in_tail;

    char     line_buf[TTY_BUF_SIZE];
    int      line_pos;
    int      esc_state;     /* 0=none 1=got-ESC 2=got-ESC-[ */

    uint32_t c_iflag, c_oflag, c_cflag, c_lflag;
    uint8_t  c_line;
    uint8_t  c_cc[NCCS];

    pid_t    fg_pgrp;
    uint16_t ws_row, ws_col;   /* TIOCSWINSZ override; 0 = use the framebuffer size */
    spinlock_t lock;
    struct poll_src src;       /* who waits for input */
    int      vt;               /* 1..FB_TTY_VTS */
} tty_t;

/* VT 1's line discipline, from boot; tty2..tty63 get theirs on first open
 * (as Linux's vc_allocate), each with its own input, termios and foreground
 * group. Keys go to the one in front. One shared line before this: Alpine's
 * six gettys (inittab tty1..tty6) read the same keys, each a few of them. */
static tty_t tty0 = {
    .c_iflag = 0x0500,
    .c_oflag = 0x0005,
    .c_cflag = 0x04BF,
    .c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN,
    .c_cc    = { 0x03, 0x1C, 0x7F, 0x15, 0x04,
                 0x00, 0x01, 0x00, 0x11, 0x13,
                 0x1A, 0x00, 0x12, 0x0F, 0x17,
                 0x16, 0x00, 0x00, 0x00 },
    .fg_pgrp = 1,
    .lock    = SPINLOCK_INIT,
    .src     = WAIT_QUEUE_INIT,
    .vt      = 1,
};
static tty_t *vts[FB_TTY_VTS + 1] = { [1] = &tty0 };
static spinlock_t vts_lock = SPINLOCK_INIT;

/* VT n's line discipline (1..FB_TTY_VTS), made on first use; NULL: no room */
static tty_t *vt_tty(int n)
{
    if (n < 1 || n > FB_TTY_VTS) n = 1;
    if (vts[n]) return vts[n];
    tty_t *t = kmalloc(sizeof *t);
    if (!t) return NULL;
    memset(t, 0, sizeof *t);
    t->c_iflag = tty0.c_iflag; t->c_oflag = tty0.c_oflag; t->c_cflag = tty0.c_cflag;
    t->c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN;
    static const uint8_t cc[NCCS] = { 0x03, 0x1C, 0x7F, 0x15, 0x04, 0x00, 0x01, 0x00, 0x11, 0x13,
                                      0x1A, 0x00, 0x12, 0x0F, 0x17, 0x16, 0x00, 0x00, 0x00 };
    memcpy(t->c_cc, cc, NCCS);
    static const spinlock_t unlocked = SPINLOCK_INIT;
    t->lock = unlocked;
    poll_src_init(&t->src);
    t->vt = n;
    uint64_t f = spin_lock_irq(&vts_lock);
    tty_t *had = vts[n];
    if (!had) vts[n] = t;
    spin_unlock_irq(&vts_lock, f);
    if (had) { kfree(t); return had; }
    return t;
}

static char vt_names[FB_TTY_VTS + 1][6];   /* "tty1".."tty63", for as long as the kernel runs */
const char *tty_vt_name(int n) { return vt_names[n]; }

/* Has VT n been opened since boot, or is it in front? VT 1 always */
int tty_vt_made(int n)
{
    return n == fb_tty_active() || __atomic_load_n(&vts[n], __ATOMIC_ACQUIRE) != NULL;
}

/* the VT in front: where the keys go, what /dev/tty0 and /dev/console open */
static tty_t *front_tty(void)
{
    tty_t *t = vts[fb_tty_active()];
    return t ? t : &tty0;
}

/* the line discipline a console file was opened on */
static tty_t *file_tty(vfs_file_t *f)
{
    return f && f->priv ? (tty_t *)f->priv : front_tty();
}

/* may_sleep: from a program's write (not an interrupt's echo). A VT behind
 * only keeps the text on its own screen; the serial line mirrors the one in
 * front, as it did the single console, until a program opens that port for
 * itself. cons: written to /dev/console. */
static void tty_out(tty_t *t, const char *s, int len, int may_sleep, int cons)
{
    if (t->vt != fb_tty_active()) {
        fb_tty_write_vt(t->vt, s, (size_t)len);
        return;
    }
    fb_tty_console_write(s, len);
    /* on the screen now: a keystroke's echo waited in the dirty region until
     * the next write (the serial input path flushed, the keyboard's did not) */
    fb_tty_flush();
    if (serial_console_mirror(cons)) uart_tty_write(s, (size_t)len, may_sleep);
}

static void tty_echo_str(tty_t *t, const char *s, int len)
{
    tty_out(t, s, len, 0, 0);
}

static void tty_echo_char(tty_t *t, char c)
{
    tty_echo_str(t, &c, 1);
}

static void buf_push(tty_t *t, char c)
{
    int next = (t->in_head + 1) % TTY_BUF_SIZE;
    if (next != t->in_tail) {
        t->input_buf[t->in_head] = c;
        t->in_head = next;
        poll_src_wake(&t->src, POLLIN_SET);
    }
}

/* With ISIG, the INTR, QUIT and SUSP characters are not input: as Linux's
 * n_tty, the terminal's foreground group gets SIGINT, SIGQUIT or SIGTSTP
 * (whether it reads or not), the input not read yet is dropped unless
 * NOFLSH (what was typed before Ctrl-C is not run after it), and with ECHO
 * and ECHOCTL "^C" is shown. Called with t->lock held; 1 when c was one. */
static int ldisc_signal_char(tty_t *t, unsigned char uc, uint64_t f)
{
    if (!(t->c_lflag & ISIG)) return 0;
    int sig = uc == t->c_cc[VINTR] ? SIGINT :
              uc == t->c_cc[VQUIT] ? SIGQUIT :
              uc == t->c_cc[VSUSP] ? SIGTSTP : 0;
    if (!sig) return 0;
    if (!(t->c_lflag & NOFLSH)) {
        t->in_tail = t->in_head;
        t->line_pos = 0;
        t->esc_state = 0;
    }
    if ((t->c_lflag & (ECHO | ECHOCTL)) == (ECHO | ECHOCTL)) {
        char e[2] = { '^', (char)(uc ^ 0x40) };
        tty_echo_str(t, e, 2);
    }
    pid_t pg = t->fg_pgrp;
    spin_unlock_irq(&t->lock, f);
    if (pg > 0) task_signal_pgrp(pg, sig);
    return 1;
}

/* One byte into t's line discipline, from the keyboard or TIOCSTI alike.
 * raw: a scancode or keycode byte (K_RAW, K_MEDIUMRAW), not a character.
 * 0, or 1 when it was a signal character (nothing else to do with it). */
static int ldisc_receive(tty_t *t, char c, int raw)
{
    uint64_t f = spin_lock_irq(&t->lock);
    (void)raw;
    if (ldisc_signal_char(t, (unsigned char)c, f)) return 1;

    if (!(t->c_lflag & ICANON)) {
        buf_push(t, c);
        spin_unlock_irq(&t->lock, f);
        return 0;
    }

    /* Filter terminal escape responses (e.g. \033[row;colR) */
    unsigned char uc = (unsigned char)c;
    if (t->esc_state == 1) {
        t->esc_state = (uc == '[' || uc == ']') ? 2 : 0;
        spin_unlock_irq(&t->lock, f);
        return 0;
    }
    if (t->esc_state == 2) {
        if ((uc >= 0x40 && uc <= 0x7E) || uc == 0x07) t->esc_state = 0;
        spin_unlock_irq(&t->lock, f);
        return 0;
    }
    if (uc == 0x1B) {
        t->esc_state = 1;
        spin_unlock_irq(&t->lock, f);
        return 0;
    }

    if (t->c_cc[VKILL] && c == t->c_cc[VKILL]) {
        /* line kill (Ctrl-U): erase the whole pending line, char by char so the
         * echo (and any multibyte run) unwinds exactly like repeated erase. */
        while (t->line_pos > 0) {
            int n = 1;
            while (n < t->line_pos && (t->line_buf[t->line_pos - n] & 0xC0) == 0x80)
                n++;
            t->line_pos -= n;
            if (t->c_lflag & ECHO) tty_echo_str(t, "\b \b", 3);
        }
    } else if (c == 127 || c == '\b' || (t->c_cc[VERASE] && c == t->c_cc[VERASE])) {
        if (t->line_pos > 0) {
            int n = 1;
            while (n < t->line_pos && (t->line_buf[t->line_pos - n] & 0xC0) == 0x80)
                n++;
            t->line_pos -= n;
            if (t->c_lflag & ECHO) tty_echo_str(t, "\b \b", 3);
        }
    } else if (c == '\r' || c == '\n') {
        if (t->c_lflag & ECHO) tty_echo_char(t, '\n');
        t->line_buf[t->line_pos++] = '\n';
        for (int i = 0; i < t->line_pos; i++)
            buf_push(t, t->line_buf[i]);
        t->line_pos = 0;
    } else {
        if (t->line_pos < TTY_BUF_SIZE - 1) {
            t->line_buf[t->line_pos++] = c;
            if (t->c_lflag & ECHO) tty_echo_char(t, c);
        }
    }
    spin_unlock_irq(&t->lock, f);
    return 0;
}

/* a key (or a serial byte) for the VT in front; the desk's input device
 * sees the characters that are not signals */
static void tty_receive(char c, int raw)
{
    if (!ldisc_receive(front_tty(), c, raw) && !raw) input_inject_ascii((uint8_t)c);
}

void tty_input_char(char c)
{
    tty_receive(c, 0);
}

void tty_input_raw(uint8_t b)
{
    tty_receive((char)b, 1);
}

void tty_input_str(const char *s)
{
    while (*s) tty_input_char(*s++);
}

/* typed input nobody will read: what a dead raw-mode program left */
void tty_flush_input(void)
{
    tty_t *t = front_tty();
    uint64_t f = spin_lock_irq(&t->lock);
    t->in_tail = t->in_head;
    t->line_pos = 0;
    t->esc_state = 0;
    spin_unlock_irq(&t->lock, f);
}

/* KDSKBMODE: what was typed in the old keyboard mode is not read in the new
 * one (Linux flushes the line discipline). VT n only, if it has one yet. */
void tty_vt_flush_input(int n)
{
    tty_t *t = n >= 1 && n <= FB_TTY_VTS ? vts[n] : NULL;
    if (!t) return;
    uint64_t f = spin_lock_irq(&t->lock);
    t->in_tail = t->in_head;
    t->line_pos = 0;
    t->esc_state = 0;
    spin_unlock_irq(&t->lock, f);
}

void *tty_console_obj(void)
{
    return front_tty();
}

/* Files open on each VT (Linux's tty->count): "in use" is open now, not
 * opened once. systemd-logind opens VTs 1-6 at start to allocate them and
 * closes them again; counted as used for ever, every VT looked busy and it
 * started no getty on the one Ctrl+Alt+F2 brought in front (vt_is_busy). */
static uint32_t vt_opens[FB_TTY_VTS + 1];

static int vt_index(const tty_t *t)
{
    for (int i = 1; i <= FB_TTY_VTS; i++)
        if (t && vts[i] == t) return i;
    return 0;
}

/* VT_OPENQRY: the first VT nobody has open, -1 when all are in use */
int tty_vt_unused(void)
{
    for (int i = 1; i <= FB_TTY_VTS; i++)
        if (!__atomic_load_n(&vt_opens[i], __ATOMIC_ACQUIRE)) return i;
    return -1;
}

/* VT_GETSTATE's v_state, 16 bits: bit n for each of VTs 1 to 15 in use, as on Linux */
int tty_vt_used_mask(void)
{
    int m = 0;
    for (int i = 1; i <= 15; i++)
        if (__atomic_load_n(&vt_opens[i], __ATOMIC_ACQUIRE)) m |= 1 << i;
    return m;
}

/* is obj one of the VTs' line disciplines (a controlling terminal on the console)? */
int tty_is_vt(const void *obj)
{
    return vt_index(obj) != 0;
}

/* the VT whose line discipline obj is, 0 when none */
int tty_vt_of(const void *obj)
{
    return vt_index(obj);
}

static spinlock_t rx_drain = SPINLOCK_INIT;
static int rx_driven;   /* the driver empties the port: from its interrupt, or its board's tick */
static int rx_look;     /* one look all the same: the driver was turned away, or a second went by */

int tty_rx_begin(uint64_t *flags)
{
    if (in_irq_ctx()) rx_driven = 1;
    if (spin_trylock_irq(&rx_drain, flags)) return 1;
    rx_look = 1;
    return 0;
}

void tty_rx_end(uint64_t flags)
{
    spin_unlock_irq(&rx_drain, flags);
}

/* The port read by the kernel, until its driver comes for the bytes by itself:
 * each look reads a register of the device, which in a guest is a trip to the
 * host, and the tick alone made a thousand a second. */
static void tty_poll_uart(void)
{
    int got = 0;
    uint64_t rf;
    if (rx_driven && !rx_look) return;
    if (!spin_trylock_irq(&rx_drain, &rf)) return;
    rx_look = 0;        /* before the look: a driver turned away from here on is for the next */
    while (uart_has_data()) {
        char c = uart_getc();
        if (!serial_console_input(c)) tty_input_char(c);
        got = 1;
    }
    serial_console_input_done();
    tty_rx_end(rf);
    if (got) fb_tty_flush();
}

static void tty_tick(void)
{
    static unsigned n;
    if (++n % TIMER_HZ == 0) rx_look = 1;   /* in case an interrupt was lost */
    tty_poll_uart();
}

static vfs_fops_t tty_fops;

static ssize_t tty_read(vfs_file_t *f, void *buf, size_t len)
{
    tty_t *t = file_tty(f);
    char *b = buf;
    size_t copied = 0;
    if (t->vt) splash_console_read();   /* a prompt is up: the boot screen goes */

    for (;;) {
        int jc = tty_jobctl_check(t, &tty_fops, t->fg_pgrp, SIGTTIN);
        if (jc < 0) return jc;
        if (jc == 0) break;
    }

    /* Drain into a kernel bounce buffer under the IRQ-off lock, then copy_to_user
     * outside it — a faulting user store cannot run inside the lock window. */
    while (copied < len) {
        tty_poll_uart();

        char chunk[64];
        size_t got = 0;
        uint64_t flags = spin_lock_irq(&t->lock);
        while (got < sizeof(chunk) && copied + got < len &&
               t->in_head != t->in_tail) {
            chunk[got++] = t->input_buf[t->in_tail];
            t->in_tail = (t->in_tail + 1) % TTY_BUF_SIZE;
        }
        spin_unlock_irq(&t->lock, flags);

        if (got) {
            if (fop_copy_to(b + copied, chunk, got))
                return copied ? (ssize_t)copied : -14;
            copied += got;
            continue;
        }
        if (copied > 0) break;
        if (f->flags & O_NONBLOCK) return -EAGAIN;
        fb_tty_flush();
        long r = poll_src_wait(&t->src, POLLIN, t->in_head != t->in_tail, POLL_FOREVER);
        if (r) return r;
    }
    return copied;
}

static void tty_inject_uint(tty_t *t, unsigned int v)
{
    char tmp[12]; int i = 0;
    if (v == 0) { buf_push(t, '0'); return; }
    while (v > 0 && i < 12) { tmp[i++] = (char)('0' + v % 10); v /= 10; }
    for (int j = i - 1; j >= 0; j--) buf_push(t, tmp[j]);
}

/* TIOCCONS: what is written to /dev/console goes to another terminal
 * instead, as Linux's tioccons/redirected_tty_write. plymouthd, started by
 * systemd with --attach-to-session, sends console output into its own pty
 * this way, and exited 69 (EX_UNAVAILABLE) when the ioctl was missing. Root
 * (CAP_SYS_ADMIN) only. On /dev/console itself it undoes the redirect; on
 * another terminal it sets one, EBUSY while one is set. The redirect holds a
 * reference to the file until it is undone or the terminal hangs up, as Linux.
 * A file of /dev/tty means another terminal for each who uses it: beside it is
 * kept which one it was for the caller. */
static spinlock_t   cons_redirect_lock;
static struct redirect {
    vfs_file_t *file;
    vfs_fops_t *fops;   /* of tty; NULL: file is the terminal's own */
    void       *tty;
    int         gone;   /* the terminal hung up: the file is dropped by who looks here next */
} cons_redirect;

/* The file of a redirect that is over, for the caller to drop; under cons_redirect_lock */
static vfs_file_t *redirect_take(void)
{
    vfs_file_t *f = cons_redirect.file;
    cons_redirect = (struct redirect){0};
    return f;
}

static int file_is_console(const vfs_file_t *f)
{
    return f->inode && f->inode->rdev == 0x0501;
}

static int redirect_ioctl(vfs_file_t *f, vfs_fops_t *fops, void *tty)
{
    if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -EPERM;
    vfs_file_t *old = NULL;
    int err = 0;
    uint64_t fl = spin_lock_irq(&cons_redirect_lock);
    if (cons_redirect.gone || file_is_console(f)) old = redirect_take();
    if (file_is_console(f)) {
        ;
    } else if ((f->flags & 3) == O_RDONLY) {
        err = -EBADF;
    } else if (cons_redirect.file) {
        err = -EBUSY;
    } else {
        atomic_fetch_add32((volatile uint32_t *)&f->refcount, 1);
        cons_redirect = (struct redirect){ f, fops, tty, 0 };
    }
    spin_unlock_irq(&cons_redirect_lock, fl);
    if (old) fput(old);
    return err;
}

int tty_tioccons(vfs_file_t *f) { return redirect_ioctl(f, NULL, NULL); }

/* tty hangs up: a redirect to it is over. The caller may hold what the file's close
 * waits for (a serial cable pulled), so the file is not dropped here. */
void tty_redirect_gone(const void *tty)
{
    uint64_t fl = spin_lock_irq(&cons_redirect_lock);
    struct redirect *r = &cons_redirect;
    if (r->file && (r->fops ? r->tty : r->file->priv) == tty) r->gone = 1;
    spin_unlock_irq(&cons_redirect_lock, fl);
}

/* the redirect, its file with a reference the caller drops; no file for none */
static struct redirect cons_redirect_get(void)
{
    uint64_t fl = spin_lock_irq(&cons_redirect_lock);
    vfs_file_t *old = cons_redirect.gone ? redirect_take() : NULL;
    struct redirect r = cons_redirect;
    if (r.file) atomic_fetch_add32((volatile uint32_t *)&r.file->refcount, 1);
    spin_unlock_irq(&cons_redirect_lock, fl);
    if (old) fput(old);
    return r;
}

static ssize_t tty_write_local(vfs_file_t *f, const void *buf, size_t len);

static ssize_t tty_write(vfs_file_t *f, const void *buf, size_t len)
{
    if (file_is_console(f)) {
        struct redirect r = cons_redirect_get();
        if (r.file) {
            ssize_t n;
            if (r.fops) {
                vfs_file_t tmp = *r.file; tmp.priv = r.tty;
                n = r.fops->write(&tmp, buf, len);
            } else {
                n = vfs_file_write(r.file, buf, len, NULL);
            }
            fput(r.file);
            return n;
        }
    }
    return tty_write_local(f, buf, len);
}

static ssize_t tty_write_local(vfs_file_t *f, const void *buf, size_t len)
{
    tty_t *t = file_tty(f);

    if (t->c_lflag & TOSTOP) {
        for (;;) {
            int jc = tty_jobctl_check(t, &tty_fops, t->fg_pgrp, SIGTTOU);
            if (jc < 0) return jc;
            if (jc == 0) break;
        }
    }

    /* Bounce the user buffer into kernel memory so the escape scan and the echo
     * path operate on a kernel copy (tty_echo_str is shared with kernel-string
     * callers and must not learn about user pointers). Chunk to bound the stack;
     * carry the last 3 bytes so the \033[6n probe is not split across chunks. */
    char kb[512];
    char carry[3];
    size_t carry_n = 0;
    size_t off = 0;
    while (off < len) {
        size_t want = len - off;
        if (want > sizeof(kb) - carry_n) want = sizeof(kb) - carry_n;
        char *p = kb;
        for (size_t i = 0; i < carry_n; i++) p[i] = carry[i];
        if (fop_copy_from(kb + carry_n, (const char *)buf + off, want)) return -EFAULT;
        size_t total = carry_n + want;

        for (size_t i = 0; i + 3 < total; i++) {
            if (p[i] == '\033' && p[i+1] == '[' && p[i+2] == '6' && p[i+3] == 'n') {
                int col = 1, row = 1;
                fb_tty_get_cursor_vt(t->vt, &col, &row);
                uint64_t flags = spin_lock_irq(&t->lock);
                const char *pre = "\033[";
                for (const char *s = pre; *s; s++) buf_push(t, *s);
                tty_inject_uint(t, (unsigned int)(row + 1));
                buf_push(t, ';');
                tty_inject_uint(t, (unsigned int)(col + 1));
                buf_push(t, 'R');
                spin_unlock_irq(&t->lock, flags);
                break;
            }
        }
        /* Echo all but the trailing bytes that may begin a probe split across the
         * next chunk; on the final chunk echo everything. */
        size_t emit = total;
        carry_n = 0;
        if (off + want < len && total >= 3) {
            emit = total - 3;
            for (size_t i = 0; i < 3; i++) carry[i] = p[emit + i];
            carry_n = 3;
        }
        tty_out(t, p, (int)emit, 1, file_is_console(f));
        off += want;
        /* a serial line that takes every byte at once never sleeps: the CPU is
         * given up here, and a signal ends the write short, as n_tty's */
        if (off < len) {
            if (task_has_actionable_signal()) {
                tty_out(t, carry, (int)carry_n, 1, file_is_console(f));
                break;
            }
            cond_resched();
        }
    }
    fb_tty_flush();
    return (ssize_t)off;
}

static int tty_poll(vfs_file_t *f)
{
    tty_poll_uart();
    tty_t *t = file_tty(f);
    if (t->vt) splash_console_read();
    return (t->in_head != t->in_tail ? POLLIN_SET : 0) | POLLOUT_SET;   /* the screen takes any output */
}
static struct poll_src *tty_poll_src(vfs_file_t *f) { return &file_tty(f)->src; }

#define TCGETS     0x5401
#define TCSETS     0x5402
#define TCSETSW    0x5403
#define TCSETSF    0x5404
#define TIOCGWINSZ 0x5413
#define TIOCSWINSZ 0x5414
#define TIOCGPGRP  0x540f
#define TIOCGSID   0x5429
#define TIOCSPGRP  0x5410
#define TIOCSCTTY  0x540e
#define TIOCCONS   0x541d
#define TIOCNOTTY  0x5422
#define TIOCSTI    0x5412
#define TIOCOUTQ   0x5411
#define FIONREAD   0x541B   /* = TIOCINQ */
#define TCFLSH     0x540B
int tty_ldisc_ioctl(uint32_t cmd, uint64_t arg, int *ret)
{
    int d;
    if (cmd == TIOCGETD) {
        d = 0;   /* N_TTY */
        *ret = copy_to_user((void *)(uintptr_t)arg, &d, sizeof d) ? -EFAULT : 0;
        return 1;
    }
    if (cmd != TIOCSETD) return 0;
    if (copy_from_user(&d, (const void *)(uintptr_t)arg, sizeof d)) *ret = -EFAULT;
    else *ret = d == 0 ? 0 : -EINVAL;   /* LTP pty05: ENOTTY broke it; EINVAL is its TCONF */
    return 1;
}

/* the console's termios from the packed kernel layout */
static int tty_termios_set(tty_t *t, const uint8_t *termios)
{
    uint64_t flags = spin_lock_irq(&t->lock);
    t->c_iflag = ((const uint32_t *)termios)[0];
    t->c_oflag = ((const uint32_t *)termios)[1];
    /* a VT has no line speed: its baud bits stay as they are (Linux: B38400) */
    t->c_cflag = (((const uint32_t *)termios)[2] & ~TERMIOS_CBAUD) | (t->c_cflag & TERMIOS_CBAUD);
    t->c_lflag = ((const uint32_t *)termios)[3];
    t->c_line  = termios[16];
    memcpy(t->c_cc, termios + 17, NCCS);
    spin_unlock_irq(&t->lock, flags);
    return 0;
}

/* TCGETS/TCSETS*, the old termio (TCGETA/TCSETA*) and termios2
 * (TCGETS2/TCSETS*2): 1 when cmd is one of them, its result in *ret */
static int tty_termios_ioctl(tty_t *t, uint32_t cmd, uint64_t arg, int *ret)
{
    uint8_t termios[TERMIOS2_K_SIZE];
    memset(termios, 0, sizeof(termios));
    ((uint32_t *)termios)[0] = t->c_iflag;
    ((uint32_t *)termios)[1] = t->c_oflag;
    ((uint32_t *)termios)[2] = t->c_cflag;
    ((uint32_t *)termios)[3] = t->c_lflag;
    termios[16] = t->c_line;
    memcpy(termios + 17, t->c_cc, NCCS);
    /* termios2's speeds: a VT has no line speed, so they are its CBAUD's and a
     * new one is not taken (tty_termios_set), as Linux's VTs keep B38400 */
    uint32_t sp = termios_cbaud_speed(t->c_cflag), sp2[2] = { sp, sp };
    memcpy(termios + TERMIOS_K_SIZE, sp2, sizeof sp2);
    switch (cmd) {
    case TCGETS:  *ret = termios_to_user((void *)(uintptr_t)arg, termios, 0); return 1;
    case TCGETS2: *ret = termios_to_user((void *)(uintptr_t)arg, termios, 1); return 1;   /* glibc 2.42's tcgetattr */
    case TCGETA:  *ret = termio_to_user((void *)(uintptr_t)arg, termios); return 1;      /* struct termio (LTP ioctl01) */
    case TCSETA: case TCSETAW: case TCSETAF:
        *ret = termio_from_user(termios, (const void *)(uintptr_t)arg) ? -EFAULT : tty_termios_set(t, termios);
        return 1;
    case TCSETS: case TCSETSW: case TCSETSF:
        *ret = termios_from_user(termios, (const void *)(uintptr_t)arg, 0) ? -EFAULT : tty_termios_set(t, termios);
        return 1;
    case TCSETS2: case TCSETSW2: case TCSETSF2:
        *ret = termios_from_user(termios, (const void *)(uintptr_t)arg, 1) ? -EFAULT : tty_termios_set(t, termios);
        return 1;
    }
    return 0;
}

static int tty_ioctl(vfs_file_t *f, uint32_t cmd, uint64_t arg)
{
    tty_t *t = file_tty(f);
    if (cmd == TIOCCONS) return tty_tioccons(f);

    int tr;
    if (tty_termios_ioctl(t, cmd, arg, &tr)) return tr;
    int lr;
    if (tty_ldisc_ioctl(cmd, arg, &lr)) return lr;
    if (cmd == TIOCGWINSZ) {
        int cols = 80, rows = 24;
        fb_tty_get_size(&cols, &rows);
        /* An explicit TIOCSWINSZ override wins over the framebuffer geometry. */
        if (t->ws_row && t->ws_col) { rows = t->ws_row; cols = t->ws_col; }
        uint16_t ws[4] = { (uint16_t)rows, (uint16_t)cols, 0, 0 };
        return copy_to_user((void *)(uintptr_t)arg, ws, sizeof(ws)) ? -14 : 0;
    }
    if (cmd == TIOCSWINSZ) {
        uint16_t ws[4];
        if (copy_from_user(ws, (const void *)(uintptr_t)arg, sizeof(ws))) return -EFAULT;
        uint64_t flags = spin_lock_irq(&t->lock);
        t->ws_row = ws[0]; t->ws_col = ws[1];
        pid_t pg = t->fg_pgrp;
        spin_unlock_irq(&t->lock, flags);
        if (pg > 0) task_signal_pgrp(pg, SIGWINCH);
        return 0;
    }
    if (cmd == TIOCGPGRP) {
        pid_t pgrp = pid_to_user(t->fg_pgrp);
        return copy_to_user((void *)(uintptr_t)arg, &pgrp, sizeof(pgrp)) ? -14 : 0;
    }
    if (cmd == TIOCGSID) {   /* tcgetsid: the session it controls; ENOTTY unless it is the caller's */
        process_t *cur = task_current();
        if (!cur || cur->ctty != t) return -ENOTTY;
        pid_t sid = pid_to_user(cur->sid);
        return copy_to_user((void *)(uintptr_t)arg, &sid, sizeof(sid)) ? -14 : 0;
    }
    if (cmd == TIOCSPGRP) {
        pid_t pgrp;
        if (copy_from_user(&pgrp, (const void *)(uintptr_t)arg, sizeof(pgrp))) return -EFAULT;
        pid_t fg;
        long r = tty_check_fg(t, 0, pgrp, &fg);
        if (r == 0) t->fg_pgrp = fg;
        return (int)r;
    }
    if (cmd == TIOCSCTTY) {
        process_t *cur = task_current();
        int r = tty_acquire(t, &tty_fops, arg == 1);
        if (r < 0) return r;
        if (r == 0 && cur->pgrp > 0) t->fg_pgrp = cur->pgrp;
        return 0;
    }
    if (cmd == TIOCSTI) {
        /* a byte into this terminal's input as if typed (Linux's tiocsti):
         * its own session, or CAP_SYS_ADMIN for another's */
        process_t *cur = task_current();
        if ((!cur || cur->ctty != t) && !capable_task(cur, CAP_SYS_ADMIN)) return -EPERM;
        char c;
        if (copy_from_user(&c, (const void *)(uintptr_t)arg, 1)) return -EFAULT;
        ldisc_receive(t, c, 0);
        return 0;
    }
    if (cmd == TIOCNOTTY) {
        process_t *cur = task_current();
        if (cur && cur->ctty == t) { cur->ctty = NULL; cur->ctty_fops = NULL; }
        return 0;
    }
    if (cmd == FIONREAD) {   /* committed input (a canonical line once it ends) */
        tty_poll_uart();
        uint64_t flags = spin_lock_irq(&t->lock);
        int n = (t->in_head - t->in_tail + TTY_BUF_SIZE) % TTY_BUF_SIZE;
        spin_unlock_irq(&t->lock, flags);
        return copy_to_user((void *)(uintptr_t)arg, &n, sizeof(n)) ? -14 : 0;
    }
    if (cmd == TIOCOUTQ) {   /* output is written out at once */
        int n = 0;
        return copy_to_user((void *)(uintptr_t)arg, &n, sizeof(n)) ? -14 : 0;
    }
    if (cmd == TCFLSH) {     /* TCIFLUSH/TCIOFLUSH drop typed input; output is already out */
        if (arg > 2) return -EINVAL;
        if (arg != 1) {
            tty_poll_uart();
            uint64_t flags = spin_lock_irq(&t->lock);
            t->in_tail = t->in_head;
            t->line_pos = 0;
            spin_unlock_irq(&t->lock, flags);
        }
        return 0;
    }
    /* TCXONC knows TCOOFF, TCOON, TCIOFF and TCION (0-3); Linux says EINVAL to
     * anything else (CPython's test_termios.test_tcflow_errors) */
    if (cmd == 0x540A && arg > 3) return -EINVAL;
    if (cmd == 0x5409 && arg) {              /* TCSBRK, nonzero: tcdrain */
        if (t->vt == fb_tty_active()) fb_tty_drain();
        return 0;
    }
    switch (cmd) {           /* line control with nothing to act on, as the pty */
    case 0x5409: case 0x540A:                /* TCSBRK, TCXONC */
    case 0x540C: case 0x540D:                /* TIOCEXCL, TIOCNXCL */
    case 0x5425: case 0x5427: case 0x5428:   /* TCSBRKP, TIOCSBRK, TIOCCBRK */
        return 0;
    }
    int vr;
    if (vt_ioctl(t->vt, cmd, arg, &vr)) return vr;   /* KD*, VT_*, TIOCLINUX: vt_ioctl.c */
    return -ENOTTY;
}

/* Opening a terminal makes it the controlling terminal of a session leader
 * that has none, unless O_NOCTTY or the terminal is another session's: Linux's
 * tty_open_proc_set_tty. /dev/console never does, as in Linux. A shell
 * started on the screen with setsid (busybox sh, getty) had no terminal, no
 * foreground group, and took no input. */
static int tty_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
    /* ttyN (4:N) is VT N; tty0 and console are the one in front at open, as
     * Linux's tty0 and its console redirect */
    int n = in && (in->rdev & 0xFF00) == 0x0400 && (in->rdev & 0xFF) ? (int)(in->rdev & 0xFF) : fb_tty_active();
    if (n > FB_TTY_VTS) return -ENXIO;
    int r = fb_tty_vt_ready(n);
    if (r) return r;
    tty_t *t = vt_tty(n);
    if (!t) return -ENOMEM;
    if (f) {
        f->priv = t;
        __atomic_add_fetch(&vt_opens[n], 1, __ATOMIC_RELEASE);   /* tty_close takes it back */
    }
    if ((flags & O_NOCTTY) || (in && in->rdev == 0x0501)) return 0;
    process_t *cur = task_current();
    if (cur && tty_acquire(t, &tty_fops, 0) == 0 && cur->pgrp > 0)
        t->fg_pgrp = cur->pgrp;
    return 0;
}

static int tty_close(vfs_file_t *f)
{
    int n = vt_index(f ? f->priv : NULL);
    if (n && __atomic_load_n(&vt_opens[n], __ATOMIC_ACQUIRE))
        __atomic_sub_fetch(&vt_opens[n], 1, __ATOMIC_RELEASE);
    return 0;
}

static void tty_ctty_info(void *tty, uint32_t *dev, pid_t *fg)
{
    tty_t *t = tty;
    *dev = 0x0400u | (uint32_t)t->vt;
    *fg = t->fg_pgrp;
}

static vfs_fops_t tty_fops = {
    .takes_async = 1,
    .open  = tty_open,
    .close = tty_close,
    .read  = tty_read,
    .write = tty_write,
    .poll  = tty_poll,
    .poll_src = tty_poll_src,
    .ioctl = tty_ioctl,
    .ctty_info = tty_ctty_info,
};

/* /dev/tty — the calling process's controlling terminal. Routes read/write/
 * ioctl/poll to whatever the session set via TIOCSCTTY (a pts slave or the
 * console); with no ctty it falls back to the console line discipline.
 * What they are given is a copy on the stack: nothing may keep it past the call. */
static vfs_fops_t *ctty_fops(void **obj)
{
    process_t *cur = task_current();
    if (cur && cur->ctty && cur->ctty_fops) { *obj = cur->ctty; return cur->ctty_fops; }
    *obj = front_tty();
    return &tty_fops;
}

static ssize_t ctty_read(vfs_file_t *f, void *buf, size_t len)
{
    void *obj; vfs_fops_t *fo = ctty_fops(&obj);
    if (!fo->read) return -EINVAL;
    vfs_file_t tmp = *f; tmp.priv = obj;
    return fo->read(&tmp, buf, len);
}
static ssize_t ctty_write(vfs_file_t *f, const void *buf, size_t len)
{
    void *obj; vfs_fops_t *fo = ctty_fops(&obj);
    if (!fo->write) return -EINVAL;
    vfs_file_t tmp = *f; tmp.priv = obj;
    return fo->write(&tmp, buf, len);
}
static int ctty_ioctl(vfs_file_t *f, uint32_t cmd, uint64_t arg)
{
    void *obj; vfs_fops_t *fo = ctty_fops(&obj);
    if (!fo->ioctl) return -ENOTTY;
    if (cmd == TIOCCONS) return redirect_ioctl(f, fo, obj);   /* it keeps the file */
    vfs_file_t tmp = *f; tmp.priv = obj;
    return fo->ioctl(&tmp, cmd, arg);
}
static int ctty_poll(vfs_file_t *f)
{
    void *obj; vfs_fops_t *fo = ctty_fops(&obj);
    if (!fo->poll) return 1;
    vfs_file_t tmp = *f; tmp.priv = obj;
    return fo->poll(&tmp);
}
/* A terminal's head outlives the terminal: consoles, ports and pty pairs are never freed */
static struct poll_src *ctty_poll_src(vfs_file_t *f)
{
    void *obj; vfs_fops_t *fo = ctty_fops(&obj);
    if (!fo->poll_src) return &poll_unnamed;
    vfs_file_t tmp = *f; tmp.priv = obj;
    return fo->poll_src(&tmp);
}

/* A session leader with no terminal has none to open: ENXIO, as on Linux.
 * "bash -i" (VS Code reads the login environment so) opens /dev/tty when
 * stderr is not one; handed the console it waited for the console's
 * foreground forever. Others keep the console: init starts its shell there
 * without a controlling terminal, but only as root, who may open the console
 * itself (0600). Anyone else with no terminal gets ENXIO, as on Linux: the
 * console's line holds what is typed at the machine, the lock screen's
 * password too, and a program another person left running (a desktop app,
 * setsid from a terminal) read it through /dev/tty, and could switch the
 * screen to text over the lock (KDSETMODE). */
static int ctty_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
    (void)in; (void)f; (void)flags;
    process_t *cur = task_current();
    if (cur && !cur->ctty && cur->pid > 1 && (cur->sid == (pid_t)cur->pid || cur->euid != 0))
        return -ENXIO;
    return 0;
}

static vfs_fops_t ctty_dev_fops = {
    .takes_async = 1,
    .open  = ctty_open,
    .read  = ctty_read,
    .write = ctty_write,
    .poll  = ctty_poll,
    .poll_src = ctty_poll_src,
    .ioctl = ctty_ioctl,
};

/* A program killed in graphics or raw keyboard mode must not leave an
 * invisible or deaf console. */
void tty_task_gone(pid_t pid)
{
    vt_task_gone(pid);
}

void tty_core_init(void)
{
    devfs_register_device("tty",     S_IFCHR | 0666, 0x0500, &ctty_dev_fops);
    devfs_register_device("console", S_IFCHR | 0600, 0x0501, &tty_fops);
    /* tty0 is the console itself (its keystrokes, its screen): root only, like tty1-63 */
    devfs_register_device("tty0",    S_IFCHR | 0620, 0x0400, &tty_fops);
    /* /dev/tty1..tty63: the virtual terminals, each its own screen and line. All
     * the nodes are there from the start, as on Linux: Plymouth's shutdown screen
     * opens tty63, and takes a serial port when it is missing */
    for (int i = 1; i <= FB_TTY_VTS; i++) {
        ksnprintf(vt_names[i], sizeof vt_names[i], "tty%d", i);
        devfs_register_device(vt_names[i], S_IFCHR | 0620, 0x0400 | i, &tty_fops);
    }
    vt_kbd_init();
    tick_register(tty_tick);
}
