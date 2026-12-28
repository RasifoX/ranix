/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * rxpad.h: between the controller DLLs (XInput, DirectInput, joy* of winmm)
 * and the ELF module win_pad.so, which reads Linux input devices. A device
 * keeps its slot while it is connected. Read by both compilers.
 */
#ifndef RANIX_WIN_RXPAD_H
#define RANIX_WIN_RXPAD_H
#include <stdint.h>
#ifndef RX_SYSV
#define RX_SYSV __attribute__((sysv_abi))
#endif
#define RXPAD_SLOTS 16
#define RXPAD_AXES 8
#define RXPAD_BUTTONS 32

/* places in axis[], in DirectInput's order */
enum { RXA_X, RXA_Y, RXA_Z, RXA_RX, RXA_RY, RXA_RZ, RXA_SL0, RXA_SL1 };

typedef struct {
	char name[128];                         /* UTF-8 */
	uint16_t bus, vendor, product, version;
	uint32_t gamepad;                       /* 1 = has the usual two sticks and buttons: the x* fields of the state are good */
	uint32_t rumble;                        /* 1 = has motors */
	uint32_t axes;                          /* bit i = axis[i] is there */
	uint32_t buttons, hats;                 /* how many */
	uint32_t id;                            /* another one when another device takes the slot */
} rx_padinfo;

typedef struct {
	uint32_t packet;                        /* changes when anything changes */
	uint32_t buttons;                       /* bit i = button i, in the order of the device */
	int32_t axis[RXPAD_AXES];               /* -32768..32767, up and left are negative */
	int32_t hat[4];                         /* hundredths of a degree clockwise from up, -1 = centre */
	/* as XInput has it: bits of XINPUT_GAMEPAD_*, 0x400 = the guide button; y goes up */
	uint32_t xbuttons;
	int32_t lt, rt;                         /* 0..255 */
	int32_t lx, ly, rx, ry;
} rx_padstate;

typedef struct {
	/* 1 = there is a device in the slot */
	int (RX_SYSV *info)(int slot, rx_padinfo *);
	int (RX_SYSV *state)(int slot, rx_padstate *);
	/* strength 0..65535 of the slow and the fast motor; stays until the next call */
	int (RX_SYSV *rumble)(int slot, uint32_t low, uint32_t high);
	/* waits until something happens on any device, at most ms; 1 = something did */
	int (RX_SYSV *wait)(int ms);
} rx_pad_t;
/* const rx_pad_t *rx_pad(void); */
#endif
