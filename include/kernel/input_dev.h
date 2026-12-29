/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_INPUT_DEV_H
#define KERNEL_INPUT_DEV_H

#include <uapi/types.h>

/*
 * One input device, one node: /dev/input/eventN (N from 1; event0 is the
 * system's merged keyboard stream, drivers/input/input_core.c) and, for
 * joysticks, /dev/input/jsN. Both 0660 root:input, char 13:64+N and 13:N as on
 * Linux. Each open gets every event from then on, so a game, the FRC Driver
 * Station under Wine and the desktop can all read one pad.
 *
 * Keyboards, mice, touchpads, the power button, the lid switch and gamepads
 * are each one of these, with Linux's capability bits, so libinput, Xorg's
 * evdev driver, SDL and udev's input_id see what they see on Linux. Each also
 * has its sysfs directory (/sys/class/input/inputK and eventN, with uevent,
 * name, phys, id/, capabilities/, properties, modalias) and a kernel uevent
 * when it comes and goes (drivers/input/input_sysfs.c).
 *
 * A driver fills the capabilities, adds the device, reports values and ends
 * each report with input_dev_sync. Keys, switches, LEDs and absolute axes pass
 * on changes only, except a key's value 2 (an autorepeat: the driver sends it
 * for a key that is held, as atkbd does); relative motion and EV_MSC pass every
 * non-zero value. A device with ABS_MT_SLOT among its axes (absmax: its last slot)
 * has the ABS_MT_* values once for each slot, those of the slot last reported
 * (Linux's multi-touch protocol B); a slot is named to the readers only when
 * something in it changed, and one without a contact has tracking ID -1. When the
 * hardware leaves, input_dev_gone hides the nodes; open
 * readers get ENODEV and the slot is reused once they close.
 */

#define INPUT_DEV_KEYS 0x300            /* KEY_CNT */
#define INPUT_DEV_MAX  16               /* event1..event16 */

/* event types and codes the drivers name; the numbers are Linux's */
#define INPUT_EV_SYN 0x00
#define INPUT_EV_KEY 0x01
#define INPUT_EV_REL 0x02
#define INPUT_EV_ABS 0x03
#define INPUT_EV_MSC 0x04
#define INPUT_EV_SW  0x05
#define INPUT_EV_LED 0x11
#define INPUT_EV_SND 0x12
#define INPUT_EV_REP 0x14
#define INPUT_EV_FF  0x15

#define INPUT_REL_X      0x00
#define INPUT_REL_Y      0x01
#define INPUT_REL_HWHEEL 0x06
#define INPUT_REL_WHEEL  0x08
#define INPUT_MSC_SCAN   0x04
#define INPUT_LED_NUML   0x00
#define INPUT_LED_CAPSL  0x01
#define INPUT_LED_SCROLLL 0x02
#define INPUT_PROP_POINTER   0x00
#define INPUT_PROP_BUTTONPAD 0x02

#define INPUT_BTN_LEFT   0x110
#define INPUT_BTN_RIGHT  0x111
#define INPUT_BTN_MIDDLE 0x112
#define INPUT_BTN_TOOL_FINGER    0x145
#define INPUT_BTN_TOUCH          0x14a
#define INPUT_BTN_TOOL_DOUBLETAP 0x14d
#define INPUT_BTN_TOOL_TRIPLETAP 0x14e
#define INPUT_BTN_TOOL_QUADTAP   0x14f
#define INPUT_BTN_TOOL_QUINTTAP  0x148
#define INPUT_ABS_X              0x00
#define INPUT_ABS_Y              0x01
#define INPUT_ABS_MT_SLOT        0x2f
#define INPUT_ABS_MT_FIRST       0x30     /* ..INPUT_ABS_MT_LAST: a value for each slot */
#define INPUT_ABS_MT_POSITION_X  0x35
#define INPUT_ABS_MT_POSITION_Y  0x36
#define INPUT_ABS_MT_TOOL_TYPE   0x37
#define INPUT_ABS_MT_TRACKING_ID 0x39
#define INPUT_ABS_MT_LAST        0x3d
#define INPUT_MT_TOOL_FINGER     0
#define INPUT_MT_TOOL_PALM       2
#define INPUT_MT_SLOTS           10       /* the most a device may have */

#define INPUT_BUS_I8042 0x11
#define INPUT_BUS_I2C   0x18
#define INPUT_BUS_HOST  0x19
#define INPUT_BUS_USB   0x03

typedef struct input_dev_info {
	char     name[80];                 /* uinput's longest */
	char     phys[64];                 /* "" = none: EVIOCGPHYS says ENOENT */
	char     uniq[32];                 /* "" = none */
	uint16_t bustype, vendor, product, version;
	uint64_t keybits[INPUT_DEV_KEYS / 64];
	uint64_t absbits;
	int32_t  absmin[64], absmax[64], absres[64];
	int32_t  absfuzz[64], absflat[64]; /* changes within fuzz are noise, smoothed out; flat: the stick's dead middle, told only */
	uint16_t relbits, ledbits;         /* REL_CNT 16, LED_CNT 16 */
	uint8_t  mscbits;                  /* MSC_CNT 8 */
	uint32_t swbits;                   /* SW_CNT 17: SW_LID is bit 0 */
	uint32_t propbits;                 /* INPUT_PROP_* */
	int      rep;                      /* EV_REP: a key held repeats (value 2) */
	int      joystick;                 /* also a /dev/input/jsN */
	/* What the system sends the device (a light, an EV_MSC): NULL for a driver that
	 * takes no such thing. Called with the device's lock held and interrupts off,
	 * never after input_dev_gone. */
	void   (*event)(void *ctx, uint16_t type, uint16_t code, int32_t value);
	void    *ctx;
} input_dev_info_t;

static inline void input_dev_setkey(input_dev_info_t *i, unsigned code)
{
	if (code < INPUT_DEV_KEYS) i->keybits[code / 64] |= 1ULL << (code % 64);
}

struct input_dev;
struct input_dev *input_dev_add(const input_dev_info_t *info);
int  input_dev_is_open(struct input_dev *d);    /* a program has it */
void input_dev_report(struct input_dev *d, uint16_t type, uint16_t code, int32_t value);
void input_dev_sync(struct input_dev *d);
void input_dev_gone(struct input_dev *d);

/* An open has EVIOCGRAB on it: its events go to that reader alone, so the
 * console, event0 and /dev/input/mice must not see them either (Linux: a grab
 * keeps every other handler off the device). 0 for NULL. */
int  input_dev_grabbed(struct input_dev *d);
/* K of the device's inputK */
int  input_dev_number(struct input_dev *d);
/* The key is down on the device (a driver's repeat test: value 2, not 1) */
int  input_dev_key_held(struct input_dev *d, unsigned code);
/* EVIOCGREP's values, milliseconds: what a driver that repeats keys itself uses */
void input_dev_rep(struct input_dev *d, int *delay, int *period);
/* The lock lights (bit 0 NumLock, 1 CapsLock, 2 ScrollLock) as EV_LED on every
 * device that has them, as Linux's keyboard handler sets them on all keyboards. */
void input_dev_set_leds(unsigned leds);

/* input_core_init, once the network is up: devices added from now on send uevents */
void input_dev_uevents_start(void);

/* /dev/uinput (drivers/input/uinput.c) */
void uinput_init(void);

/* The device's text as Linux's input core writes it: for sysfs and uevents */
int input_dev_bitmap_text(char *out, const uint64_t *bits, int nbits);   /* "402000002 3803078f800d001 ..." */
int input_dev_uevent_text(struct input_dev *d, char *out, int cap);      /* inputK's uevent */
int input_dev_proc_devices(char *out, int cap);                          /* /proc/bus/input/devices */
int input_dev_modalias(struct input_dev *d, char *out, int cap);         /* "input:b0011v0001..." */

#endif
