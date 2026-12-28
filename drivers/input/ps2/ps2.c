/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <asm/bios.h>
#include <drivers/input/ps2.h>
#include <drivers/irqchip/irqchip.h>
#include <kernel/irq.h>
#include <asm/io.h>
#include <kernel/input.h>
#include <kernel/input_dev.h>
#include <kernel/cmdline.h>
#include "synaptics.h"
#include "set1.h"
#include <kernel/board.h>
#include <kernel/tick.h>
#include <kernel/lib/string.h>

#include <kernel/tty/tty_core.h>
#include <kernel/tty/keyboard.h>
#include <kernel/fs/devfs.h>
#include <kernel/mm/pages.h>
#include <kernel/sync.h>
#include <kernel/proc.h>
#include <kernel/hal.h>
#include <kernel/sound.h>
#include <kernel/kprintf.h>
#include <kernel/capabilities.h>
#include <kernel/lib/string.h>
#include <kernel/time.h>
#include <kernel/fb.h>
#include <kernel/poll.h>

#define PS2_DATA   0x60
#define PS2_STATUS 0x64
#define ST_OBF     0x01        /* output buffer full: a byte waits at 0x60 */
#define ST_IBF     0x02        /* input buffer full: controller busy */
#define ST_AUX     0x20        /* the waiting byte came from the aux port */

static int caps_lock     = 0;
static int num_lock      = 0;   /* at boot: as the BIOS left it (ps2_kbd_init) */
static int scroll_lock   = 0;

/* ---- the lock lights ----
 * One state for every keyboard: a lock key on any of them changes it, and
 * each shows it. In front of a desktop the lock keys are the desktop's: it writes
 * EV_LED to a keyboard's eventN, and what the lights show is what came last. USB keyboards are set by their host controller's thread
 * (input_kbd_leds, input_kbd_led_gen); the PS/2 one here, from the interrupt:
 * 0xED, its ACK (0xFA), the bits, its ACK, with the ACKs kept off the keys.
 * No answer in 100 ms (no keyboard on the port): given up until the next. */
static volatile uint32_t led_gen;
static volatile uint8_t lights;   /* what they show, in USB HID order */
static spinlock_t led_lock = SPINLOCK_INIT;   /* the three below; a program's write and an answer meet */
static int     led_step;          /* 0 idle, 1 waiting for 0xED's ACK, 2 for the bits' */
static uint8_t led_sent;
static uint64_t led_at;
static int     kbd_port;          /* an i8042 is there */
static int wait_write(void);

static uint8_t leds_ps2(void)     /* bit 0 Scroll, 1 Num, 2 Caps */
{
    uint8_t l = lights;
    return (uint8_t)((l >> 2 & 1) | (l & 3) << 1);
}

uint8_t input_kbd_leds(void) { return lights; }   /* USB HID order: bit 0 Num, 1 Caps, 2 Scroll */

uint32_t input_kbd_led_gen(void) { return led_gen; }

/* A command to the controller and the byte that goes with it stay together: the
 * lights' own bytes, from an interrupt on another CPU, came in between, went where
 * the command said, and the byte meant for it went to the keyboard. */
static spinlock_t ctl_lock = SPINLOCK_INIT;

static void ps2_led_send(uint8_t b)
{
    uint64_t f = spin_lock_irq(&ctl_lock);
    if (wait_write()) outb(0x60, b);
    spin_unlock_irq(&ctl_lock, f);
}

/* the lights onto the keyboards */
static void led_begin(void)       /* led_lock held */
{
    if (led_step && kernel_ticks - led_at < TIMER_HZ / 10) return;   /* the running one sends again */
    led_step = 1;
    led_at = kernel_ticks;
    ps2_led_send(0xED);
}

static void leds_send(void)
{
    __atomic_add_fetch(&led_gen, 1, __ATOMIC_RELEASE);
    if (!kbd_port) return;
    uint64_t f = spin_lock_irq(&led_lock);
    led_begin();
    spin_unlock_irq(&led_lock, f);
}

static uint8_t locks_now(void)    /* in the order of lights */
{
    return (uint8_t)(__atomic_load_n(&num_lock, __ATOMIC_SEQ_CST) | __atomic_load_n(&caps_lock, __ATOMIC_SEQ_CST) << 1 |
                     __atomic_load_n(&scroll_lock, __ATOMIC_SEQ_CST) << 2);
}

/* the locks changed: the lights show them */
static void leds_changed(void)
{
    uint8_t l;
    do {                          /* again when a key on another CPU changed them meanwhile */
        l = locks_now();
        __atomic_store_n(&lights, l, __ATOMIC_SEQ_CST);
        input_dev_set_leds(l);    /* EV_LED on every keyboard's eventN */
    } while (l != locks_now());
    leds_send();
}

/* EV_LED came to a keyboard's eventN, from a program or from above (then the light is
 * as it says already). The device's lock is held: no other device is told from here. */
static void led_event(void *ctx, uint16_t type, uint16_t code, int32_t value)
{
    (void)ctx;
    if (type != INPUT_EV_LED || code > 2) return;
    uint8_t bit = (uint8_t)(1u << code);
    uint8_t was = value ? __atomic_fetch_or(&lights, bit, __ATOMIC_ACQ_REL)
                        : __atomic_fetch_and(&lights, (uint8_t)~bit, __ATOMIC_ACQ_REL);
    if (!(was & bit) != !value) leds_send();
}

/* a byte that answers the LED command: 1 when it was one, not a key */
static int led_answer_locked(uint8_t sc)
{
    if (!led_step || (sc != 0xFA && sc != 0xFE)) return 0;
    if (sc == 0xFE || kernel_ticks - led_at > TIMER_HZ / 10) { led_step = 0; return 1; }
    if (led_step == 1) {
        led_step = 2;
        led_sent = leds_ps2();
        ps2_led_send(led_sent);
    } else {
        led_step = 0;
        if (led_sent != leds_ps2()) led_begin();   /* changed while it was going */
    }
    return 1;
}

static int led_answer(uint8_t sc)
{
    uint64_t f = spin_lock_irq(&led_lock);
    int r = led_answer_locked(sc);
    spin_unlock_irq(&led_lock, f);
    return r;
}

/* the text console is in front again, after a desktop that had the lights */
void input_kbd_relight(void) { leds_changed(); }

/* KDGKBLED's lock flags: LED_SCR 1, LED_NUM 2, LED_CAP 4 */
uint8_t input_kbd_lockflags(void)
{
    return (uint8_t)(scroll_lock | num_lock << 1 | caps_lock << 2);
}

void input_kbd_set_lockflags(uint8_t f)
{
    scroll_lock = f & 1;
    num_lock = (f >> 1) & 1;
    caps_lock = (f >> 2) & 1;
    leds_changed();
}

/* The laptop's own sound keys: what a key does outside the console, by keycode */
static const struct { uint16_t code, key; } key_actions[] = {
    { 113 /* KEY_MUTE */, SOUND_KEY_MUTE }, { 114 /* KEY_VOLUMEDOWN */, SOUND_KEY_DOWN },
    { 115 /* KEY_VOLUMEUP */, SOUND_KEY_UP },
};

/* One key for the console and event0, from any keyboard: what it types is the
 * keymap's business (vt_kbd_event), not this driver's. */
static void kbd_console_key(uint16_t code, int down)
{
    input_report_key(code, down);
    input_sync();
    vt_kbd_keycode(code, down);          /* K_MEDIUMRAW */
    if (down)
        for (unsigned i = 0; i < sizeof key_actions / sizeof key_actions[0]; i++)
            if (key_actions[i].code == code) sound_key(key_actions[i].key);
    vt_kbd_event(code, down);
}

/* ---- keyboards as evdev devices ----
 * atkbd_keycode (set1.c): what Linux's atkbd reports for each set 1 byte;
 * USB keyboards come through the same table (hid_kbd.c turns their usages
 * into these codes). */
#define KEY_HANGEUL 122                 /* bytes F2 and F1 of a Korean keyboard, no release */
#define KEY_HANJA   123

static void kbd_caps(input_dev_info_t *i)
{
    for (int k = 0; k < 256; k++)
        if (atkbd_keycode[k] && atkbd_keycode[k] != 255) input_dev_setkey(i, atkbd_keycode[k]);
    input_dev_setkey(i, KEY_HANGEUL);
    input_dev_setkey(i, KEY_HANJA);
    i->mscbits = 1u << INPUT_MSC_SCAN;
    i->ledbits = 1u << INPUT_LED_NUML | 1u << INPUT_LED_CAPSL | 1u << INPUT_LED_SCROLLL;
    i->rep = 1;
    i->event = led_event;
}

struct input_dev *input_kbd_dev_add(input_dev_info_t *i)
{
    kbd_caps(i);
    struct input_dev *d = input_dev_add(i);
    if (d) {                                /* the lights as they stand */
        uint8_t l = input_kbd_leds();
        for (uint16_t k = 0; k < 3; k++) input_dev_report(d, INPUT_EV_LED, k, l >> k & 1);
        input_dev_sync(d);
    }
    return d;
}

/* One key on a keyboard's device: index as atkbd_keycode, scan the EV_MSC
 * MSC_SCAN value that goes before it (0: none) */
static void kbd_dev_key(struct input_dev *d, unsigned idx, int release, uint32_t scan)
{
    if (!d) return;
    uint8_t code = atkbd_keycode[idx & 0xff];
    if (code == 255) return;
    if (scan) input_dev_report(d, INPUT_EV_MSC, INPUT_MSC_SCAN, (int32_t)scan);
    /* atkbd's value: 0 up, 1 down, 2 for a key already down (the keyboard's
     * typematic; and for USB the host's repeat, hid_kbd.c) */
    if (code) input_dev_report(d, EV_KEY, code, release ? 0 : 1 + input_dev_key_held(d, code));
    input_dev_sync(d);
}

/* The PS/2 keyboard's own reading of its bytes, kept apart from the console's
 * (kbd_legacy) so a USB key never lands between an E0 and its key. */
static struct input_dev *ps2_kbd_dev, *ps2_aux_dev;
static struct { int e0, e1; } kx;

static void ps2_kbd_evdev(uint8_t b)
{
    struct input_dev *d = ps2_kbd_dev;
    if (b == 0xE0) { kx.e0 = 1; return; }
    if (b == 0xE1) { kx.e1 = 2; return; }
    if ((b == 0xF1 || b == 0xF2) && !kx.e0 && !kx.e1) {   /* Hanja, Hangeul: one byte, a press and a release */
        uint16_t k = b == 0xF1 ? KEY_HANJA : KEY_HANGEUL;
        input_dev_report(d, EV_KEY, k, 1);
        input_dev_sync(d);
        input_dev_report(d, EV_KEY, k, 0);
        input_dev_sync(d);
        return;
    }
    unsigned idx = b & 0x7F;
    if (kx.e1) {                            /* Pause: E1 1D 45, the 45 counts, as E0 45 */
        if (--kx.e1) return;
        idx |= 0x80;
    } else if (kx.e0) {
        idx |= 0x80;
    }
    kx.e0 = 0;
    kbd_dev_key(d, idx, b >> 7, idx);
}

static void kbd_legacy(uint8_t sc);

/* A byte from the PS/2 keyboard: its device first; then, unless a reader
 * grabbed the device (EVIOCGRAB: an X server, a compositor), the console and
 * event0. */
static void kbd_byte(uint8_t sc)
{
    if (led_answer(sc)) return;
    backlight_unblank();
    ps2_kbd_evdev(sc);
    if (input_dev_grabbed(ps2_kbd_dev)) {
        if (sc != 0xE0 && sc != 0xE1) input_activity(input_get_source(), 0);
        return;
    }
    vt_kbd_rawbyte(sc);          /* K_RAW: every byte as it came, prefixes too */
    kbd_legacy(sc);
}

/* The console's and event0's reading of the PS/2 keyboard's bytes: the same
 * set 1 decoding as its evdev device (E0 and E1 prefixes, Pause as one key),
 * then keycodes by atkbd_keycode */
static struct set1_dec cx;

static void kbd_legacy(uint8_t sc)
{
    uint16_t code;
    int down;
    if (set1_decode(&cx, sc, &code, &down)) kbd_console_key(code, down);
}

/* ---- aux port: mouse or touchpad ----
 * A mouse stays in its power-on protocol, the 3-byte PS/2 packet. A Synaptics
 * touchpad goes to absolute mode, six bytes per packet, and synaptics.c makes
 * motion, taps and scrolling of them; ranix.touchpad=rel keeps it in mouse mode.
 * /dev/input/mice hands out whole packets, 3 bytes each, in arrival order.
 * A wheel step is a packet with both overflow bits set, so a reader that knows
 * nothing of it sees no motion: byte 1 the signed steps, byte 2 WHEEL_MARK.
 * Two-finger scrolling also goes as it happens, in 120ths of a notch, the same
 * way: byte 2 SCROLL_V (up) or SCROLL_H (right), byte 1 the signed amount;
 * SCROLL_STOP when the fingers lift. A reader that takes these drops the
 * touchpad's notches (WHEEL_MARK) so nothing scrolls twice. */
#define WHEEL_MARK 0x57
#define SCROLL_V    0x59
#define SCROLL_H    0x5A
#define SCROLL_STOP 0x5B
#define AUX_BUF 768                     /* bytes, a multiple of 3 */
static uint8_t aux_buf[AUX_BUF];
static int aux_head, aux_tail;
static uint8_t aux_pkt[3];
static int aux_n, aux_ready;
static uint32_t aux_packets, aux_dropped, aux_resync;
static spinlock_t aux_lock = SPINLOCK_INIT;
static int aux_absolute;
static uint8_t syn_pkt[6];
static int syn_n;
static uint64_t syn_last_ms;            /* when the pad's last byte came */
static syn_t syn;
/* What software writes into /dev/input/mice in absolute mode: framed and tracked
 * apart from the pad (see mice_write) */
static uint8_t inj_pkt[6];
static int inj_pn;
static syn_t syn_inj;
static uint32_t aux_caps[2];
static void mouse_dev_report(struct input_dev *d, int dx, int dy, int wheel, int buttons);

/* ---- the touchpad as an evdev device ----
 * What Linux's synaptics driver reports for a pad it does not drive in
 * multitouch: ABS_X, ABS_Y (y up turned to y down over the nominal range),
 * ABS_PRESSURE, ABS_TOOL_WIDTH, BTN_TOUCH with its 30/25 hysteresis, the finger
 * count as BTN_TOOL_FINGER/DOUBLETAP/TRIPLETAP and the buttons. libinput does
 * the pointer, taps and scrolling from these; synaptics.c keeps doing them for
 * /dev/input/mice. */
#define SYN_XMIN 1472
#define SYN_XMAX 5472
#define SYN_YMIN 1408
#define SYN_YMAX 4448
#define SYN_CAP_EXTENDED(c)    ((c) >> 23 & 1)
#define SYN_CAP_MIDDLE(c)      ((c) >> 18 & 1)
#define SYN_CAP_MULTIFINGER(c) ((c) >> 1 & 1)
#define SYN_CAP_PALMDETECT(c)  ((c) & 1)
#define SYN_CAP_CLICKPAD(e)    ((e) >> 20 & 1)
#define SYN_CAP_CLICKPAD2(e)   ((e) >> 8 & 1)
#define ABS_X_ 0x00
#define ABS_Y_ 0x01
#define ABS_PRESSURE_   0x18
#define ABS_TOOL_WIDTH_ 0x1c

static int syn_clickpad(void) { return SYN_CAP_CLICKPAD(aux_caps[1]) || SYN_CAP_CLICKPAD2(aux_caps[1]); }

static void syn_caps(input_dev_info_t *i)
{
    uint32_t c = aux_caps[0];
    input_dev_setkey(i, INPUT_BTN_LEFT);
    if (!syn_clickpad()) input_dev_setkey(i, INPUT_BTN_RIGHT);
    if (SYN_CAP_MIDDLE(c) && !syn_clickpad()) input_dev_setkey(i, INPUT_BTN_MIDDLE);
    input_dev_setkey(i, INPUT_BTN_TOUCH);
    input_dev_setkey(i, INPUT_BTN_TOOL_FINGER);
    if (SYN_CAP_EXTENDED(c) && SYN_CAP_MULTIFINGER(c)) {
        input_dev_setkey(i, INPUT_BTN_TOOL_DOUBLETAP);
        input_dev_setkey(i, INPUT_BTN_TOOL_TRIPLETAP);
    }
    i->absbits = 1ULL << ABS_X_ | 1ULL << ABS_Y_ | 1ULL << ABS_PRESSURE_;
    i->absmin[ABS_X_] = SYN_XMIN; i->absmax[ABS_X_] = SYN_XMAX;
    i->absmin[ABS_Y_] = SYN_YMIN; i->absmax[ABS_Y_] = SYN_YMAX;
    i->absmax[ABS_PRESSURE_] = 255;
    if (SYN_CAP_EXTENDED(c) && SYN_CAP_PALMDETECT(c)) {
        i->absbits |= 1ULL << ABS_TOOL_WIDTH_;
        i->absmax[ABS_TOOL_WIDTH_] = 15;
    }
    i->propbits = 1u << INPUT_PROP_POINTER | (syn_clickpad() ? 1u << INPUT_PROP_BUTTONPAD : 0);
}

static int syn_touch;

static void syn_evdev(const uint8_t *p)
{
    struct input_dev *d = ps2_aux_dev;
    if (!d) return;
    uint32_t c = aux_caps[0];
    int w = ((p[3] >> 2) & 1) | ((p[0] >> 1) & 2) | ((p[0] >> 2) & 4) | ((p[0] >> 2) & 8);
    if (w == 2 && SYN_CAP_EXTENDED(c)) return;       /* an extended packet: not a finger */
    int x = ((p[3] & 0x10) << 8) | ((p[1] & 0x0F) << 8) | p[4];
    int y = ((p[3] & 0x20) << 7) | ((p[1] & 0xF0) << 4) | p[5];
    int z = p[2], fingers = 0, width = 0;
    if (z > 0 && x > 1) {
        fingers = 1;
        width = 5;
        if (SYN_CAP_EXTENDED(c)) {
            if (w <= 1 && SYN_CAP_MULTIFINGER(c)) fingers = w + 2;
            else if (w >= 4 && SYN_CAP_PALMDETECT(c)) width = w;
        }
    }
    if (z > 0) {
        input_dev_report(d, EV_ABS, ABS_X_, x);
        input_dev_report(d, EV_ABS, ABS_Y_, SYN_YMAX + SYN_YMIN - y);
    }
    input_dev_report(d, EV_ABS, ABS_PRESSURE_, z);
    input_dev_report(d, EV_ABS, ABS_TOOL_WIDTH_, width);
    if (z > 30) syn_touch = 1;
    if (z < 25) syn_touch = 0;
    input_dev_report(d, EV_KEY, INPUT_BTN_TOUCH, syn_touch);
    input_dev_report(d, EV_KEY, INPUT_BTN_TOOL_FINGER, fingers == 1);
    input_dev_report(d, EV_KEY, INPUT_BTN_TOOL_DOUBLETAP, fingers == 2);
    input_dev_report(d, EV_KEY, INPUT_BTN_TOOL_TRIPLETAP, fingers == 3);
    if (syn_clickpad()) {
        input_dev_report(d, EV_KEY, INPUT_BTN_LEFT, (p[0] ^ p[3]) & 1);
    } else {
        input_dev_report(d, EV_KEY, INPUT_BTN_LEFT, p[0] & 1);
        input_dev_report(d, EV_KEY, INPUT_BTN_RIGHT, p[0] >> 1 & 1);
        if (SYN_CAP_MIDDLE(c)) input_dev_report(d, EV_KEY, INPUT_BTN_MIDDLE, (p[0] ^ p[3]) & 1);
    }
    input_dev_sync(d);
}

/* The last raw packets, 8 bytes each: milliseconds, then the six as received.
 * /dev/input/rawpad gives them to whoever tunes the pointer against a real finger.
 * Up to 8192 of them, fewer on a machine with less than 128 MB. */
static uint8_t *rawlog;
static uint32_t raw_max, rawlog_n;

static struct poll_src mice_src = WAIT_QUEUE_INIT;      /* readers and pollers of /dev/input/mice */

static void aux_put(uint8_t a, uint8_t b, uint8_t c)    /* aux_lock held */
{
    int used = (aux_head - aux_tail + AUX_BUF) % AUX_BUF;
    if (used + 3 >= AUX_BUF) { aux_dropped++; return; }
    aux_buf[aux_head] = a; aux_head = (aux_head + 1) % AUX_BUF;
    aux_buf[aux_head] = b; aux_head = (aux_head + 1) % AUX_BUF;
    aux_buf[aux_head] = c; aux_head = (aux_head + 1) % AUX_BUF;
    aux_packets++;
    poll_src_wake(&mice_src, POLLIN_SET);
    input_activity(input_get_source(), 1);
}

static void syn_emit(int dx, int dy, int wheel, int buttons)
{
    if (wheel) {
        wheel = wheel > 127 ? 127 : wheel < -127 ? -127 : wheel;
        aux_put((uint8_t)(0xC8 | buttons), (uint8_t)wheel, WHEEL_MARK);
    }
    do {                                /* one packet moves at most 255 */
        int sx = dx > 255 ? 255 : dx < -255 ? -255 : dx;
        int sy = dy > 255 ? 255 : dy < -255 ? -255 : dy;
        if (!wheel || sx || sy)
            aux_put((uint8_t)(0x08 | buttons | (sx < 0 ? 0x10 : 0) | (sy < 0 ? 0x20 : 0)),
                    (uint8_t)sx, (uint8_t)sy);
        dx -= sx; dy -= sy;
    } while (dx || dy);
}

static void syn_scroll(int v120, int h120, int stop)   /* aux_lock held */
{
    if (stop) { aux_put((uint8_t)(0xC8 | syn.buttons), 0, SCROLL_STOP); return; }
    for (int k = 0; k < 2; k++) {
        int v = k ? h120 : v120;
        while (v) {
            int part = v > 127 ? 127 : v < -127 ? -127 : v;
            aux_put((uint8_t)(0xC8 | syn.buttons), (uint8_t)part, k ? SCROLL_H : SCROLL_V);
            v -= part;
        }
    }
}

/* Header bits fix bytes 0 and 3 of the six: 10xx0xxx and 11xx0xxx. A packet's
 * bytes come within a couple of milliseconds; a gap longer than SYN_GAP_MS means
 * the rest was lost, and what is held is dropped instead of glued to the next
 * packet's head (Linux psmouse resyncs the same way). */
#define SYN_GAP_MS 50
static void syn_byte(uint8_t b)
{
    uint64_t f = spin_lock_irq(&aux_lock);
    uint64_t now_ms = kernel_ticks * (1000 / TIMER_HZ);
    if (syn_n && now_ms - syn_last_ms > SYN_GAP_MS) { aux_resync++; syn_n = 0; }
    syn_last_ms = now_ms;
    if ((syn_n == 0 && (b & 0xC8) != 0x80) || (syn_n == 3 && (b & 0xC8) != 0xC0)) {
        aux_resync++;
        syn_n = 0;
        spin_unlock_irq(&aux_lock, f);
        return;
    }
    syn_pkt[syn_n++] = b;
    uint8_t pk[6];
    int whole = syn_n == 6;
    if (whole) {
        syn_n = 0;
        memcpy(pk, syn_pkt, 6);
        if (rawlog) {
            uint8_t *r = rawlog + (rawlog_n++ % raw_max) * 8;
            uint32_t now = (uint32_t)(kernel_ticks * (1000 / TIMER_HZ));
            r[0] = (uint8_t)now; r[1] = (uint8_t)(now >> 8);
            memcpy(r + 2, syn_pkt, 6);
        }
        if (!input_dev_grabbed(ps2_aux_dev)) {
            syn.scroll = syn_scroll;
            syn_packet(&syn, syn_pkt, kernel_ticks * (1000 / TIMER_HZ), syn_emit);
        } else {
            input_activity(input_get_source(), 1);
        }
    }
    spin_unlock_irq(&aux_lock, f);
    if (whole) syn_evdev(pk);
}

uint32_t ps2_aux_bytes;
uint8_t  ps2_aux_last[8];
static uint8_t aux_modeback, aux_up, aux_cfg;

/* For /sys/kernel/touchpad: what the pad has really said */
int ps2_aux_report(char *out, int cap)
{
    static const char hex[] = "0123456789abcdef";
    int n = 0;
    uint32_t v[7] = {(uint32_t)aux_absolute, ps2_aux_bytes, aux_packets, aux_resync,
                     (uint32_t)aux_modeback << 16 | (uint32_t)aux_up << 8 | aux_cfg,
                     aux_caps[0], aux_caps[1]};
    for (int i = 0; i < 7 && n + 9 < cap; i++) {
        for (int s = 28; s >= 0; s -= 4) out[n++] = hex[(v[i] >> s) & 15];
        out[n++] = ' ';
    }
    for (int i = 0; i < 8 && n + 3 < cap; i++) {
        out[n++] = hex[ps2_aux_last[i] >> 4];
        out[n++] = hex[ps2_aux_last[i] & 15];
    }
    out[n++] = '\n';
    return n;
}

static void aux_byte(uint8_t b)
{
    backlight_unblank();
    ps2_aux_last[ps2_aux_bytes & 7] = b;
    ps2_aux_bytes++;
    if (aux_absolute) { syn_byte(b); return; }
    uint64_t f = spin_lock_irq(&aux_lock);
    if (aux_n == 0 && !(b & 0x08)) {    /* bit 3 is always set in byte 0 */
        aux_resync++;
        spin_unlock_irq(&aux_lock, f);
        return;
    }
    aux_pkt[aux_n++] = b;
    uint8_t pk[3];
    int whole = aux_n == 3;
    if (whole) {
        aux_n = 0;
        memcpy(pk, aux_pkt, 3);
        if (!input_dev_grabbed(ps2_aux_dev)) aux_put(aux_pkt[0], aux_pkt[1], aux_pkt[2]);
        else input_activity(input_get_source(), 1);
    }
    spin_unlock_irq(&aux_lock, f);
    if (whole && ps2_aux_dev) {         /* psmouse's bare PS/2: 9-bit signed motion, y down */
        int dx = pk[1] ? (int)pk[1] - (int)((pk[0] << 4) & 0x100) : 0;
        int dy = pk[2] ? (int)((pk[0] << 3) & 0x100) - (int)pk[2] : 0;
        mouse_dev_report(ps2_aux_dev, dx, dy, 0, pk[0] & 7);
    }
}

/* Bytes written into rawkbd/mice come back through the controller like a device's.
 * The writers count them here first; the next that many bytes on that line are
 * injected (source injected), as long as they come within 200 ms. A real key landing
 * in the same instant can be counted as injected; it is one byte. */
static spinlock_t inj_lock = SPINLOCK_INIT;
static int inj_n[2];                    /* 0 keyboard, 1 aux */
static uint64_t inj_at[2];

static void inj_expect(int line)
{
    uint64_t f = spin_lock_irq(&inj_lock);
    if (inj_n[line] && kernel_ticks - inj_at[line] > TIMER_HZ / 5) inj_n[line] = 0;
    inj_n[line]++;
    inj_at[line] = kernel_ticks;
    spin_unlock_irq(&inj_lock, f);
}

static int inj_take(int line)
{
    int injected = 0;
    uint64_t f = spin_lock_irq(&inj_lock);
    if (inj_n[line]) {
        if (kernel_ticks - inj_at[line] <= TIMER_HZ / 5) { inj_n[line]--; injected = 1; }
        else inj_n[line] = 0;
    }
    spin_unlock_irq(&inj_lock, f);
    return injected;
}

/* One byte from the controller, wherever the interrupt came from: both lines
 * share port 0x60, and the status register says whose byte it is. */
static void ps2_service(void)
{
    for (int i = 0; i < 16; i++) {
        uint8_t st = inb(PS2_STATUS);
        if (!(st & ST_OBF) || st == 0xFF)   /* empty, or no controller at all */
            return;
        uint8_t b = inb(PS2_DATA);
        int aux = (st & ST_AUX) != 0;
        input_set_source(inj_take(aux) ? INPUT_SRC_INJECTED : INPUT_SRC_HW);
        if (aux) {
            if (aux_ready)
                aux_byte(b);
        } else {
            kbd_byte(b);
        }
        input_set_source(INPUT_SRC_HW);
    }
}

static volatile uint32_t ps2_irqs;
static void kbd_irq_handler(void) { ps2_irqs++; ps2_service(); }
static void aux_irq_handler(void) { ps2_irqs++; ps2_service(); }

/* A keyboard whose interrupt never arrives. Many AMD Ryzen laptops wire IRQ1
 * active-low, which the 8259 cannot see (Linux takes it through the IO-APIC
 * with the polarity ACPI gives; Acer Nitro AN16-41: a dead keyboard). Until
 * Ranix routes ISA lines through the IO-APIC, the tick looks for a byte left
 * waiting in the controller: once a second, for a look is a trip to the host in
 * a guest, and every 10 ms while the keyboard owes an answer. A byte still
 * there after ten ticks with no interrupt has none, and the controller is read
 * every 10 ms from then on. The 8259 and the tick are both CPU0's, so this
 * never runs beside the handler. */
static void ps2_poll_tick(void)
{
    static unsigned n, waited;      /* ticks; those with a byte there */
    static uint32_t before;         /* the interrupts when it was first seen */
    static int dead;
    int owed = led_step && kernel_ticks - led_at < TIMER_HZ / 10;
    if (!waited && ++n % (dead || owed ? TIMER_HZ / 100 : TIMER_HZ)) return;
    if (!(inb(PS2_STATUS) & ST_OBF)) { waited = 0; return; }
    if (!dead) {
        if (!waited || ps2_irqs != before) { waited = 1; before = ps2_irqs; return; }
        if (++waited < 10) return;
        dead = 1;
        waited = 0;
        kprintf(KERN_WARN "ps2: no keyboard interrupt; reading the controller every 10 ms\n");
    }
    ps2_service();
}

/* Polled helpers for set-up only, before the interrupts are on. Each wait is
 * bounded: a missing controller or device costs at most a few hundred ms. */
static int wait_write(void)
{
    for (int i = 0; i < 200000; i++)
        if (!(inb(PS2_STATUS) & ST_IBF))
            return 1;
    return 0;
}

static int read_aux(uint8_t *out, int spins)
{
    for (int i = 0; i < spins; i++) {
        uint8_t st = inb(PS2_STATUS);
        if (st & ST_OBF) {
            uint8_t b = inb(PS2_DATA);
            if (st & ST_AUX) {
                *out = b;
                return 1;
            }
            kbd_byte(b);            /* a key pressed during boot stays a key */
        }
    }
    return 0;
}

static int ctl_cmd(uint8_t c)
{
    if (!wait_write()) return 0;
    outb(PS2_STATUS, c);
    return 1;
}

/* b back from the controller as if the keyboard (0xD2) or the mouse (0xD3) had sent it */
static int ctl_loop(uint8_t cmd, uint8_t b)
{
    uint64_t f = spin_lock_irq(&ctl_lock);
    int ok = ctl_cmd(cmd) && wait_write();
    if (ok) {
        inj_expect(cmd == 0xD3);
        outb(PS2_DATA, b);
    }
    spin_unlock_irq(&ctl_lock, f);
    return ok;
}

static int ctl_read(uint8_t *out)
{
    for (int i = 0; i < 200000; i++)
        if (inb(PS2_STATUS) & ST_OBF) {
            *out = inb(PS2_DATA);
            return 1;
        }
    return 0;
}

/* Sends one byte to the aux device; 1 when it answered ACK (0xFA). */
static int aux_send(uint8_t b)
{
    for (int tries = 0; tries < 3; tries++) {
        uint8_t r;
        if (!ctl_cmd(0xD4) || !wait_write()) return 0;
        outb(PS2_DATA, b);
        if (!read_aux(&r, 400000)) return 0;
        if (r == 0xFA) return 1;
        if (r != 0xFE) return 0;    /* 0xFE: resend */
    }
    return 0;
}

static vfs_fops_t mice_fops, rawpad_fops, rawkbd_fops;
static uint8_t aux_id, syn_info[3];
static int aux_present, aux_synaptics;

static void aux_init(void)
{
    uint8_t cfg, r;
    if (inb(PS2_STATUS) == 0xFF) {      /* no controller on the bus */
        kprintf(KERN_INFO "ps2: no i8042 controller, no aux port\n");
        return;
    }
    if (!ctl_cmd(0xA8)) return;         /* enable the aux port */
    if (!ctl_cmd(0x20) || !ctl_read(&cfg)) {
        kprintf(KERN_WARN "ps2: controller config unreadable, aux left off\n");
        return;
    }
    if (!aux_send(0xF5)) {              /* stop streaming while we ask */
        kprintf(KERN_INFO "ps2: no aux device answered\n");
        return;
    }
    aux_send(0xF6);                     /* defaults: 100 Hz, 4 counts/mm, stream */
    if (aux_send(0xF2) && read_aux(&r, 400000))
        aux_id = r;
    /* Synaptics identify: resolution 0 four times, then status request.
     * A Synaptics pad answers with 0x47 in the middle byte. */
    int ok = 1;
    for (int i = 0; i < 4 && ok; i++)
        ok = aux_send(0xE8) && aux_send(0x00);
    if (ok && aux_send(0xE9) && read_aux(&syn_info[0], 400000) &&
        read_aux(&syn_info[1], 400000) && read_aux(&syn_info[2], 400000))
        aux_synaptics = syn_info[1] == 0x47;
    aux_send(0xF6);                     /* the identify sequence changed resolution */
    if (aux_synaptics) {
        static const uint8_t qs[2] = {0x02, 0x0C};
        for (int k = 0; k < 2; k++) {
            int q = aux_send(0xE6);
            for (int shift = 6; shift >= 0 && q; shift -= 2)
                q = aux_send(0xE8) && aux_send((qs[k] >> shift) & 3);
            uint8_t m[3] = {0, 0, 0};
            if (q && aux_send(0xE9) && read_aux(&m[0], 400000) &&
                read_aux(&m[1], 400000) && read_aux(&m[2], 400000))
                aux_caps[k] = (uint32_t)m[0] << 16 | (uint32_t)m[1] << 8 | m[2];
        }
        aux_send(0xF6);
    }
    /* Absolute mode: the mode byte goes out two bits at a time as resolutions,
     * and sample rate 20 stores it. Absolute, 80 packets a second, W reported. */
    char tpm[8] = "";
    cmdline_get("ranix.touchpad", tpm, sizeof tpm);
    if (aux_synaptics && strcmp(tpm, "rel") != 0) {
        const uint8_t mode = 0xC5;   /* absolute, 80 Hz, no gestures of its own, W */
        int set = aux_send(0xE6);       /* the four that follow must be a clean run */
        for (int shift = 6; shift >= 0 && set; shift -= 2)
            set = aux_send(0xE8) && aux_send((mode >> shift) & 3);
        if (set && aux_send(0xF3) && aux_send(0x14))
            aux_absolute = 1;
        /* An image sensor counts a second finger only once told to report it */
        if (aux_absolute && (aux_caps[1] & (1u << 11 | 1u << 19))) {
            int q = aux_send(0xE6);
            for (int shift = 6; shift >= 0 && q; shift -= 2)
                q = aux_send(0xE8) && aux_send((0x03 >> shift) & 3);
            if (q && aux_send(0xF3)) aux_send(0xC8);
        }
        /* Ask for the mode back. A pad that did not take it is left relative,
         * where it is known to speak, rather than silent. */
        if (aux_absolute) {
            int q = aux_send(0xE6);
            for (int shift = 6; shift >= 0 && q; shift -= 2)
                q = aux_send(0xE8) && aux_send((0x01 >> shift) & 3);
            uint8_t m[3] = {0, 0, 0};
            q = q && aux_send(0xE9) && read_aux(&m[0], 400000) &&
                read_aux(&m[1], 400000) && read_aux(&m[2], 400000);
            aux_modeback = q ? m[2] : 0xFF;
            if (!q || m[2] != mode) {
                aux_absolute = 0;
                aux_send(0xF6);
            }
        }
    }
    /* 8 counts/mm: slow finger motion stops arriving as lone steps of two pixels */
    if (!aux_absolute && aux_send(0xE8)) aux_send(0x03);
    if (!aux_send(0xF4)) {
        kprintf(KERN_WARN "ps2: aux device did not enable streaming\n");
        return;
    }
    if (!ctl_cmd(0x20) || !ctl_read(&cfg)) return;
    cfg = (uint8_t)((cfg | 0x02) & ~0x20);  /* aux interrupt on, aux clock on */
    if (!ctl_cmd(0x60) || !wait_write()) return;
    outb(PS2_DATA, cfg);
    aux_present = 1;
    aux_up = 1;
    aux_cfg = cfg;
    if (aux_synaptics)
        kprintf(KERN_INFO "ps2: aux id %u, Synaptics touchpad v%u.%u, %s mode\n",
                aux_id, syn_info[2] & 0x0F, syn_info[0], aux_absolute ? "absolute" : "relative");
    else
        kprintf(KERN_INFO "ps2: aux id %u, mouse protocol\n", aux_id);
}

/* The keyboard and the aux device as Linux's atkbd and psmouse name them */
static void ps2_devices(void)
{
    static input_dev_info_t i;
    if (kbd_port) {
        memset(&i, 0, sizeof i);
        strcpy(i.name, "AT Translated Set 2 keyboard");
        strcpy(i.phys, "isa0060/serio0/input0");
        i.bustype = INPUT_BUS_I8042; i.vendor = 0x0001; i.product = 0x0001; i.version = 0xab41;
        ps2_kbd_dev = input_kbd_dev_add(&i);
    }
    if (!aux_present) return;
    memset(&i, 0, sizeof i);
    strcpy(i.phys, "isa0060/serio1/input0");
    i.bustype = INPUT_BUS_I8042;
    i.vendor = 0x0002;
    if (aux_absolute) {
        strcpy(i.name, "SynPS/2 Synaptics TouchPad");
        i.product = 0x0007;                 /* PSMOUSE_SYNAPTICS */
        i.version = (uint16_t)((syn_info[2] & 0x0F) << 8 | syn_info[0]);
        syn_caps(&i);
        ps2_aux_dev = input_dev_add(&i);
    } else {
        strcpy(i.name, "PS/2 Generic Mouse");
        i.product = 0x0001;                 /* PSMOUSE_PS2 */
        i.propbits = 1u << INPUT_PROP_POINTER;   /* psmouse_apply_defaults; USB HID mice have none */
        ps2_aux_dev = input_mouse_dev_add(&i, 0);
    }
}

void ps2_kbd_init(void)
{
    /* No i8042 on the bus (a legacy-free PC, QEMU's i8042=off): its status
     * port floats to 0xFF, whose "output full" bit never clears, and draining
     * it waited forever, which stopped the boot. Drain a bounded handful. */
    if (inb(PS2_STATUS) == 0xFF)
        kprintf(KERN_INFO "ps2: no i8042 controller\n");
    kbd_port = inb(PS2_STATUS) != 0xFF;
    num_lock = x86_bios_numlock();          /* as the BIOS left it, like Linux's kbd_status */
    lights = (uint8_t)num_lock;
    for (int i = 0; i < 16 && (inb(PS2_STATUS) & 0x01) && inb(PS2_STATUS) != 0xFF; i++)
        inb(PS2_DATA);

    aux_init();
    ps2_devices();
    irq_register(0x21, kbd_irq_handler, "i8042");
    irqchip_enable_irq(0x21);
    /* every mouse's packets, PS/2 and USB alike: there even with no PS/2 mouse */
    devfs_register_device_gid("input/mice", S_IFCHR | 0660, DEVFS_GID_INPUT, 0x0D3F, &mice_fops);
    if (aux_present) {
        size_t raw = (size_t)ram_share(2048, 4096, 65536);
        raw_max = (uint32_t)(raw / 8);
        rawlog = pages_zalloc(raw);
        irq_register(0x2C, aux_irq_handler, "i8042");
        irqchip_enable_irq(0x2C);
        aux_ready = 1;
        /* Ranix's own nodes: numbers above those Linux gives input devices */
        devfs_register_device_gid("input/rawpad", S_IFCHR | 0660, DEVFS_GID_INPUT, 0x0DF1, &rawpad_fops);
        devfs_register_device("input/rawkbd", S_IFCHR | 0600, 0x0DF2, &rawkbd_fops);
    }
    tick_register(ps2_poll_tick);
}

/* ---- /dev/input/mice ---- */
/* up to want bytes of the oldest packets: how many */
static size_t mice_take(uint8_t *to, size_t want)
{
    size_t n = 0;
    uint64_t f = spin_lock_irq(&aux_lock);
    for (; aux_head != aux_tail && n < want; aux_tail = (aux_tail + 1) % AUX_BUF)
        to[n++] = aux_buf[aux_tail];
    spin_unlock_irq(&aux_lock, f);
    return n;
}

static ssize_t mice_read(vfs_file_t *file, void *buf, size_t len)
{
    uint8_t tmp[96];
    size_t n = 0, want = len - len % 3;
    if (!want) return -22;
    if (want > sizeof tmp) want = sizeof tmp;
    if (file->flags & O_NONBLOCK) {
        n = mice_take(tmp, want);
        if (!n) return -11;
    } else {
        long r = poll_src_wait(&mice_src, POLLIN, (n = mice_take(tmp, want)) != 0, POLL_FOREVER);
        if (r) return r;
    }
    if (fop_copy_to(buf, tmp, n)) return -14;
    return (ssize_t)n;
}

static int mice_poll(vfs_file_t *file)
{
    (void)file;
    return aux_head != aux_tail ? POLLIN_SET : 0;
}
static struct poll_src *mice_poll_src(vfs_file_t *file) { (void)file; return &mice_src; }

/* Absolute mode: the written six-byte packets go straight to a finger state of
 * their own, marked injected. Sent through the controller they shared the IRQ12
 * byte stream with the real pad: with a finger on the pad the two interleaved
 * byte by byte, a mixed six passed the header check and the pointer leapt across
 * the screen and back (Casper, 12-07: rawpad held such packets), and the two
 * fingers shared one state, so a person's touch broke the written stroke. */
static void inj_abs_bytes(const uint8_t *b, size_t n)
{
    uint64_t now = kernel_ticks * (1000 / TIMER_HZ);
    uint64_t f = spin_lock_irq(&aux_lock);
    int was = input_get_source();
    input_set_source(INPUT_SRC_INJECTED);
    for (size_t i = 0; i < n; i++) {
        if ((inj_pn == 0 && (b[i] & 0xC8) != 0x80) || (inj_pn == 3 && (b[i] & 0xC8) != 0xC0)) {
            inj_pn = 0;
            continue;
        }
        inj_pkt[inj_pn++] = b[i];
        if (inj_pn == 6) {
            inj_pn = 0;
            syn_inj.scroll = syn_scroll;
            syn_packet(&syn_inj, inj_pkt, now, syn_emit);
        }
    }
    input_set_source(was);
    spin_unlock_irq(&aux_lock, f);
}

/* Self-test path, root only: in relative mode each byte written goes to the
 * controller's "write aux output buffer" command (0xD3) and comes back through
 * IRQ12 as if the device had sent it. Real i8042 parts and QEMU both have it.
 * In absolute mode (a Synaptics pad) the packets take inj_abs_bytes instead. */
static ssize_t mice_write(vfs_file_t *file, const void *buf, size_t len)
{
    (void)file;
    if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -1;
    uint8_t tmp[24];
    if (len > sizeof tmp) len = sizeof tmp;
    if (fop_copy_from(tmp, buf, len)) return -14;
    if (aux_absolute) { inj_abs_bytes(tmp, len); return (ssize_t)len; }
    for (size_t i = 0; i < len; i++) {
        if (!ctl_loop(0xD3, tmp[i])) return i ? (ssize_t)i : -5;
        for (int k = 0; k < 200000 && (inb(PS2_STATUS) & ST_OBF); k++)
            ;                           /* let IRQ12 take it before the next */
    }
    return (ssize_t)len;
}

/* Scancodes in through the controller's own "as from the keyboard" path: what a
 * person types and what this writes take the same road. For testing a live desk. */
static ssize_t rawkbd_write(vfs_file_t *file, const void *buf, size_t len)
{
    (void)file;
    if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -1;
    uint8_t tmp[24];
    if (len > sizeof tmp) len = sizeof tmp;
    if (fop_copy_from(tmp, buf, len)) return -14;
    for (size_t i = 0; i < len; i++) {
        if (!ctl_loop(0xD2, tmp[i])) return i ? (ssize_t)i : -5;
        for (int k = 0; k < 200000 && (inb(PS2_STATUS) & ST_OBF); k++)
            ;
    }
    return (ssize_t)len;
}

static vfs_fops_t rawkbd_fops = { .write = rawkbd_write };

static ssize_t rawpad_read(vfs_file_t *file, void *buf, size_t len)
{
    size_t have = (rawlog_n > raw_max ? raw_max : rawlog_n) * 8;
    if ((size_t)file->pos >= have) return 0;
    if (len > have - (size_t)file->pos) len = have - (size_t)file->pos;
    if (fop_copy_to(buf, rawlog + file->pos, len)) return -14;
    file->pos += (off_t)len;
    return (ssize_t)len;
}

static vfs_fops_t rawpad_fops = { .read = rawpad_read };

static vfs_fops_t mice_fops = {
    .takes_async = 1,
    .read  = mice_read,
    .write = mice_write,
    .poll  = mice_poll,
    .poll_src = mice_poll_src,
};

/* USB keyboards and mice speak through the same path as the PS/2 ones, so the console,
 * evdev and /dev/input/mice do not know the difference. */
static spinlock_t usb_key_lock = SPINLOCK_INIT;

/* A key software made (drivers/input/uinput.c), with Linux's code: the console and
 * event0 get it marked as injected. */
void input_console_key(uint16_t code, int down)
{
    uint64_t f = spin_lock_irq(&usb_key_lock);
    int src = input_get_source();
    input_set_source(INPUT_SRC_INJECTED);
    kbd_console_key(code, down ? 1 : 0);
    input_set_source(src);
    spin_unlock_irq(&usb_key_lock, f);
}

void input_usb_key(struct input_dev *d, uint16_t code, int down, uint32_t scan)
{
    backlight_unblank();
    uint64_t f = spin_lock_irq(&usb_key_lock);
    kbd_dev_key(d, (code & 0x100 ? 0x80u : 0) | (code & 0x7F), !down, scan);
    if (input_dev_grabbed(d)) {
        input_activity(input_get_source(), 0);
    } else {
        uint8_t k = atkbd_keycode[(code & 0x100 ? 0x80u : 0) | (code & 0x7F)];
        if (k && k != 255) kbd_console_key(k, down);
    }
    spin_unlock_irq(&usb_key_lock, f);
}

/* A mouse's eventN: buttons and motion as Linux's drivers report them, y down */
struct input_dev *input_mouse_dev_add(input_dev_info_t *i, int wheel)
{
    input_dev_setkey(i, INPUT_BTN_LEFT);
    input_dev_setkey(i, INPUT_BTN_RIGHT);
    input_dev_setkey(i, INPUT_BTN_MIDDLE);
    i->relbits = 1u << INPUT_REL_X | 1u << INPUT_REL_Y;
    if (wheel) i->relbits |= 1u << INPUT_REL_WHEEL;
    return input_dev_add(i);
}

static void mouse_dev_report(struct input_dev *d, int dx, int dy, int wheel, int buttons)
{
    input_dev_report(d, EV_KEY, INPUT_BTN_LEFT, buttons & 1);
    input_dev_report(d, EV_KEY, INPUT_BTN_RIGHT, buttons >> 1 & 1);
    input_dev_report(d, EV_KEY, INPUT_BTN_MIDDLE, buttons >> 2 & 1);
    input_dev_report(d, INPUT_EV_REL, INPUT_REL_X, dx);
    input_dev_report(d, INPUT_EV_REL, INPUT_REL_Y, dy);
    input_dev_report(d, INPUT_EV_REL, INPUT_REL_WHEEL, wheel);
    input_dev_sync(d);
}

/* dy and wheel as the USB report has them, up positive: the device gets
 * Linux's direction (REL_Y down), /dev/input/mice PS/2's (up) */
void input_usb_mouse(struct input_dev *d, int dx, int dy, int wheel, int buttons)
{
    backlight_unblank();
    mouse_dev_report(d, dx, -dy, wheel, buttons);
    if (input_dev_grabbed(d)) {
        input_activity(input_get_source(), 1);
        return;
    }
    uint64_t f = spin_lock_irq(&aux_lock);
    if (wheel) {          /* its own mark: "natural" scrolling is about fingers, not wheels */
        wheel = wheel > 127 ? 127 : wheel < -127 ? -127 : wheel;
        aux_put((uint8_t)(0xC8 | (buttons & 7)), (uint8_t)wheel, WHEEL_MARK + 1);
    }
    if (dx || dy || !wheel)
        syn_emit(dx, dy, 0, buttons & 7);
    spin_unlock_irq(&aux_lock, f);
}
