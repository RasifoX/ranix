/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/input.h>
#include <kernel/input_dev.h>
#include <kernel/fs/devfs.h>
#include <kernel/sync.h>
#include <kernel/proc.h>
#include <kernel/lib/string.h>
#include <kernel/hal.h>
#include <kernel/kout.h>
#include <kernel/mm/heap.h>
#include <kernel/time.h>
#include <kernel/tty/splash.h>
#include <kernel/poll.h>

int input_keymap = KEYMAP_US;
static struct input_dev *pwr_dev, *lid_dev;     /* the power button's and the lid's eventN */

#define EV_BUF_SIZE 256

#define IOC_TYPE(c)  (((c) >> 8) & 0xff)
#define IOC_NR(c)    ((c) & 0xff)
#define IOC_SIZE(c)  (((c) >> 16) & 0x3fff)

static struct input_event event_buf[EV_BUF_SIZE];
static int ev_head = 0;
static int ev_tail = 0;
static spinlock_t ev_lock = SPINLOCK_INIT;
static struct poll_src ev_src = WAIT_QUEUE_INIT;    /* event0's readers and pollers */

#include <kernel/board.h>   /* TIMER_HZ: never redefine it locally */

/* ---- input source: hw (a device) or injected (written by software) ---- */
static volatile int input_source = INPUT_SRC_HW;
static spinlock_t src_lock = SPINLOCK_INIT;
static struct poll_src source_src = WAIT_QUEUE_INIT;   /* who polls /dev/input/source */
static struct {
    uint32_t hw_keys, hw_ptr, inj_keys, inj_ptr, inj_marks;
    uint64_t hw_at, inj_at;           /* kernel_ticks of the last one, 0 = never */
    int last;                           /* -1 none, else INPUT_SRC_* */
    uint64_t gen, hw_gen;               /* gen: anything changed; hw_gen: a person did something */
} st = { .last = -1 };

void input_set_source(int src) { input_source = src; }
int  input_get_source(void) { return input_source; }

void input_activity(int src, int pointer)
{
    uint64_t f = spin_lock_irq(&src_lock);
    if (src == INPUT_SRC_INJECTED) {
        if (pointer) st.inj_ptr++; else st.inj_keys++;
        st.inj_at = kernel_ticks ? kernel_ticks : 1;
    } else {
        if (pointer) st.hw_ptr++; else st.hw_keys++;
        st.hw_at = kernel_ticks ? kernel_ticks : 1;
        st.hw_gen++;
    }
    st.last = src;
    st.gen++;
    spin_unlock_irq(&src_lock, f);
    if (src != INPUT_SRC_INJECTED) poll_src_wake(&source_src, POLLIN_SET);
}

static void ev_put(uint16_t type, uint16_t code, int32_t value)   /* ev_lock held */
{
    int next = (ev_head + 1) % EV_BUF_SIZE;
    if (next == ev_tail) return;
    struct input_event *e = &event_buf[ev_head];
    e->time.tv_sec  = kernel_ticks / TIMER_HZ;
    e->time.tv_usec = (kernel_ticks % TIMER_HZ) * (1000000 / TIMER_HZ);
    e->type  = type;
    e->code  = code;
    e->value = value;
    ev_head  = next;
}

void input_report_key(uint16_t code, int32_t value)
{
    int src = input_source;
    input_activity(src, 0);
    if (code == 1 && value == 1 && src != INPUT_SRC_INJECTED)
        splash_key_esc();               /* Esc on a real keyboard: the boot log */
    uint64_t f = spin_lock_irq(&ev_lock);
    if (src == INPUT_SRC_INJECTED)
        ev_put(EV_MSC, MSC_RANIX_SOURCE, 1);
    ev_put(EV_KEY, code, value);
    spin_unlock_irq(&ev_lock, f);
}

/* A switch (EV_SW), Linux's way to say the lid is shut (SW_LID 1) or open (0).
 * Not a key press: it does not count as a person using the machine. */
void input_report_switch(uint16_t code, int32_t value)
{
    uint64_t f = spin_lock_irq(&ev_lock);
    ev_put(EV_SW, code, value);
    ev_put(EV_SYN, 0, 0);
    spin_unlock_irq(&ev_lock, f);
    if (code == SW_LID) {
        input_dev_report(lid_dev, EV_SW, code, value);
        input_dev_sync(lid_dev);
    }
    poll_src_wake(&ev_src, POLLIN_SET);
}

void input_sync(void)
{
    uint64_t f = spin_lock_irq(&ev_lock);
    ev_put(EV_SYN, 0, 0);
    spin_unlock_irq(&ev_lock, f);
    poll_src_wake(&ev_src, POLLIN_SET);
}

/* Map ASCII/escape sequences from serial input to evdev keycodes */
void input_inject_ascii(uint8_t c)
{
    static int esc_st = 0;

    uint16_t key = 0;
    int      pressed = 1;

    if (esc_st == 1) {
        if (c == '[') { esc_st = 2; return; }
        esc_st = 0;
        /* bare ESC */
        input_report_key(1 /* KEY_ESC */, 1);
        input_sync();
        input_report_key(1, 0);
        input_sync();
        if (c == 0x1B) { esc_st = 1; return; }
    } else if (esc_st == 2) {
        esc_st = 0;
        switch (c) {
        case 'A': key = 103; break; /* KEY_UP    */
        case 'B': key = 108; break; /* KEY_DOWN  */
        case 'C': key = 106; break; /* KEY_RIGHT */
        case 'D': key = 105; break; /* KEY_LEFT  */
        default:  return;
        }
        input_report_key(key, 1); input_sync();
        input_report_key(key, 0); input_sync();
        return;
    }

    if (c == 0x1B) { esc_st = 1; return; }

    switch (c) {
    case '\r': case '\n': key = 28; break; /* KEY_ENTER */
    case ' ':             key = 57; break; /* KEY_SPACE */
    case 0x7F: case 0x08: key = 14; break; /* KEY_BACKSPACE */
    case '\t':            key = 15; break; /* KEY_TAB */
    default: return;
    }

    if (key) {
        input_report_key(key, pressed); input_sync();
        input_report_key(key, 0);       input_sync();
    }
}

/* up to max of the oldest events: how many */
static int ev_take(struct input_event *evs, size_t max)
{
    size_t n = 0;
    uint64_t f = spin_lock_irq(&ev_lock);
    for (; ev_head != ev_tail && n < max; ev_tail = (ev_tail + 1) % EV_BUF_SIZE)
        evs[n++] = event_buf[ev_tail];
    spin_unlock_irq(&ev_lock, f);
    return (int)n;
}

static ssize_t evdev_read(vfs_file_t *file, void *buf, size_t len)
{
    struct input_event evs[8];
    size_t max = len / sizeof(evs[0]);
    if (!max) return -22;
    if (max > sizeof(evs) / sizeof(evs[0])) max = sizeof(evs) / sizeof(evs[0]);

    int n = 0;
    if (file->flags & O_NONBLOCK) {
        n = ev_take(evs, max);
        if (!n) return -11;
    } else {
        long r = poll_src_wait(&ev_src, POLLIN, (n = ev_take(evs, max)) != 0, POLL_FOREVER);
        if (r) return r;
    }
    if (fop_copy_to(buf, evs, (size_t)n * sizeof(evs[0]))) return -14;
    return n * (int)sizeof(evs[0]);
}

static int evdev_poll(vfs_file_t *file)
{
    (void)file;
    return ev_head != ev_tail ? POLLIN_SET : 0;
}
static struct poll_src *evdev_poll_src(vfs_file_t *file) { (void)file; return &ev_src; }

/* event0 is no device: the keys of every keyboard, the power key and the lid,
 * merged, for the Ranix desk. It has no /sys entry, so udev and libinput leave it
 * alone (the devices themselves are eventN, N >= 1). It still answers the
 * identity ioctls as a device would, with what it carries: keys, the
 * injected-input marks (EV_MSC) and the lid (EV_SW). */
#define EV0_NAME "Ranix merged keyboard events"
static int evdev_ioctl(vfs_file_t *file, uint32_t cmd, uint64_t arg)
{
    (void)file;
    if (IOC_TYPE(cmd) != 'E') return -22;

    int nr   = IOC_NR(cmd);
    int size = (int)IOC_SIZE(cmd);
    uint8_t *buf = (uint8_t *)(uintptr_t)arg;
    uint64_t w[12];
    int n = 8;

    switch (cmd) {
    case 0x80044501: { int v = 0x010001; return copy_to_user(buf, &v, 4) ? -14 : 0; }    /* GVERSION */
    case 0x80084502: {                                                                    /* GID: BUS_HOST */
        uint16_t id[4] = { 0x19, 0, 0, 0 };
        return copy_to_user(buf, id, 8) ? -14 : 0;
    }
    case 0x40044590: return 0;                                                            /* GRAB */
    case 0x400445a0: return 0;                                                            /* SCLOCKID */
    }
    if (!buf || (cmd >> 30) != 2) return -22;
    memset(w, 0, sizeof w);
    if (nr == 0x06) {                                                                     /* GNAME */
        n = (int)sizeof EV0_NAME;
        if (n > size) n = size;
        return copy_to_user(buf, EV0_NAME, (size_t)n) ? -14 : n;
    }
    if (nr == 0x07 || nr == 0x08) return -2;                                              /* GPHYS, GUNIQ */
    if (nr == 0x09 || nr == 0x19 || nr == 0x1a || nr == 0x1b) n = 8;                      /* GPROP, GLED, GSND, GSW */
    else if (nr == 0x18) n = 96;                                                          /* GKEY */
    else if (nr >= 0x20 && nr < 0x40) {
        switch (nr - 0x20) {
        case 0:      w[0] = 1u << EV_SYN | 1u << EV_KEY | 1u << EV_MSC | 1u << EV_SW; break;
        case EV_KEY: for (int k = 1; k < 256; k++) w[k / 64] |= 1ULL << (k % 64); n = 96; break;
        case EV_MSC: w[0] = 1u << MSC_RANIX_SOURCE; break;
        case EV_SW:  w[0] = 1u << SW_LID; break;
        case EV_REL: case EV_ABS: case 0x11: case 0x12: break;
        case 0x15:   n = 16; break;
        default:     return -22;
        }
    } else if (nr >= 0x40 && nr < 0x80) return -22;                                       /* GABS: no axes */
    else return -22;
    if (n > size) n = size;
    return copy_to_user(buf, w, (size_t)n) ? -14 : n;
}

static vfs_fops_t evdev_fops = {
    .takes_async = 1,
    .read  = evdev_read,
    .poll  = evdev_poll,
    .poll_src = evdev_poll_src,
    .ioctl = evdev_ioctl,
};

/* ---- /dev/input/source ----
 * One line of counters, no key contents:
 *   hw_keys=N hw_ptr=N inj_keys=N inj_ptr=N inj_marks=N hw_ms=MS inj_ms=MS last=hw|injected|none
 * *_ms is how long ago the last one was (-1: never). A read gives the line to EOF;
 * once consumed the next read gives a fresh line if anything changed, else EOF.
 * poll: readable when a person (source hw) did something since this fd's last read,
 * so a program that injects input can step back the moment a person touches a key.
 * write "injected": a program that delivers synthetic input itself (not through
 * rawkbd/mice, e.g. the desktop on behalf of a client) says so; counted as an
 * injected key. The word is the only thing accepted: nothing written here can make
 * input count as hw. Mode 0660 root:input, like the other input nodes: the timing
 * of key presses is not for everyone. */
struct srcfile { uint64_t seen_gen, seen_hw; size_t len; char line[224]; };

static void src_snapshot(struct srcfile *sf)
{
    kout_t o; kout_init(&o, sf->line, sizeof sf->line);
    uint64_t f = spin_lock_irq(&src_lock);
    typeof(st) c = st;
    uint64_t now = kernel_ticks;
    spin_unlock_irq(&src_lock, f);
    kout_s(&o, "hw_keys="); kout_u(&o, c.hw_keys);
    kout_s(&o, " hw_ptr="); kout_u(&o, c.hw_ptr);
    kout_s(&o, " inj_keys="); kout_u(&o, c.inj_keys);
    kout_s(&o, " inj_ptr="); kout_u(&o, c.inj_ptr);
    kout_s(&o, " inj_marks="); kout_u(&o, c.inj_marks);
    kout_s(&o, " hw_ms="); kout_i(&o, c.hw_at ? (int64_t)((now - c.hw_at) * 1000 / TIMER_HZ) : -1);
    kout_s(&o, " inj_ms="); kout_i(&o, c.inj_at ? (int64_t)((now - c.inj_at) * 1000 / TIMER_HZ) : -1);
    kout_s(&o, " last="); kout_s(&o, c.last < 0 ? "none" : c.last == INPUT_SRC_INJECTED ? "injected" : "hw");
    kout_c(&o, '\n');
    sf->len = o.len;
    sf->seen_gen = c.gen;
    sf->seen_hw = c.hw_gen;
}

static int src_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
    (void)in; (void)flags;
    struct srcfile *sf = kmalloc(sizeof *sf);
    if (!sf) return -12;
    memset(sf, 0, sizeof *sf);
    sf->seen_gen = (uint64_t)-1;
    f->priv = sf;
    return 0;
}

static int src_close(vfs_file_t *f)
{
    if (f->priv) { kfree(f->priv); f->priv = 0; }
    return 0;
}

static ssize_t src_read(vfs_file_t *f, void *buf, size_t len)
{
    struct srcfile *sf = f->priv;
    if (!sf) return -9;
    if (sf->seen_gen == (uint64_t)-1 || ((size_t)f->pos >= sf->len && sf->seen_gen != st.gen)) {
        src_snapshot(sf);
        f->pos = 0;
    }
    if ((size_t)f->pos >= sf->len) return 0;
    size_t n = sf->len - (size_t)f->pos;
    if (n > len) n = len;
    if (fop_copy_to(buf, sf->line + f->pos, n)) return -14;
    f->pos += (off_t)n;
    return (ssize_t)n;
}

static ssize_t src_write(vfs_file_t *f, const void *buf, size_t len)
{
    (void)f;
    char k[16] = {0};
    size_t n = len < sizeof k - 1 ? len : sizeof k - 1;
    if (fop_copy_from(k, buf, n)) return -14;
    if (strncmp(k, "injected", 8) != 0 || (k[8] && k[8] != '\n')) return -22;
    uint64_t fl = spin_lock_irq(&src_lock);
    st.inj_marks++;
    st.inj_at = kernel_ticks ? kernel_ticks : 1;
    st.last = INPUT_SRC_INJECTED;
    st.gen++;
    spin_unlock_irq(&src_lock, fl);
    return (ssize_t)len;
}

static int src_poll(vfs_file_t *f)
{
    struct srcfile *sf = f->priv;
    int news = !sf || sf->seen_gen == (uint64_t)-1 || (size_t)f->pos < sf->len || sf->seen_hw != st.hw_gen;
    return news ? POLLIN_SET : 0;
}
static struct poll_src *src_poll_src(vfs_file_t *f) { (void)f; return &source_src; }

static vfs_fops_t src_fops = {
    .open = src_open, .close = src_close, .read = src_read, .write = src_write,
    .poll = src_poll, .poll_src = src_poll_src,
};

/* ---- the power button and the lid: devices of their own, as Linux's ACPI
 * button driver makes them ("Power Button", "Lid Switch"), besides event0 ---- */

void input_thread_first(int on)
{
    process_t *me = task_current();
    me->rt_priority = on ? 50 : 0;
    me->sched_policy = on ? SCHED_FIFO : SCHED_NORMAL;
}

void input_power_button_add(void)
{
    if (pwr_dev) return;
    static input_dev_info_t i;
    memset(&i, 0, sizeof i);
    strcpy(i.name, "Power Button");
    strcpy(i.phys, "LNXPWRBN/button/input0");
    i.bustype = INPUT_BUS_HOST;
    i.product = 1;
    input_dev_setkey(&i, KEY_POWER);
    pwr_dev = input_dev_add(&i);
}

int input_power_button_heard(void) { return input_dev_is_open(pwr_dev); }

void input_power_button(int down)
{
    input_report_key(KEY_POWER, down);
    input_sync();
    input_dev_report(pwr_dev, EV_KEY, KEY_POWER, down);
    input_dev_sync(pwr_dev);
}

void input_lid_switch_add(int shut)
{
    if (lid_dev) return;
    static input_dev_info_t i;
    memset(&i, 0, sizeof i);
    strcpy(i.name, "Lid Switch");
    strcpy(i.phys, "PNP0C0D/button/input0");
    i.bustype = INPUT_BUS_HOST;
    i.product = 5;
    i.swbits = 1u << SW_LID;
    lid_dev = input_dev_add(&i);
    input_dev_report(lid_dev, EV_SW, SW_LID, shut);    /* the state it starts in */
    input_dev_sync(lid_dev);
}

void input_core_init(void)
{
    /* 13:64 is event0's number on Linux; source is Ranix's own, above the
     * numbers Linux gives input nodes */
    devfs_register_device_gid("input/event0", S_IFCHR | 0660, DEVFS_GID_INPUT, 0x0D40, &evdev_fops);
    devfs_register_device_gid("input/source", S_IFCHR | 0660, DEVFS_GID_INPUT, 0x0DF0, &src_fops);
    input_dev_uevents_start();
}
