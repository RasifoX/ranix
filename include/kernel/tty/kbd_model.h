/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The console keyboard's state machine, as Linux's kbd_keycode() keeps it:
 * which keys are held, the modifiers they hold (each bit counts its keys, so
 * both Ctrls, both Shifts and any press order work, and one side let go
 * keeps the bit while the other is held), the locking and sticky modifiers,
 * key repeat (a press of a key already down), and the keymap entry a press
 * selects. Every combination is a keymap entry: Ctrl+Alt+Del is K_BOOT
 * there, Alt+Fn a KT_CONS, the desk's chords function strings; nothing here
 * knows a particular key, except Linux's Alt+SysRq prefix (the SysRq
 * keycode, as drivers/tty/sysrq.c) and a modifier tapped alone
 * (keymaps_tap_func).
 * Pure: no kernel calls, so tests/host_kbd_model.c runs it on the host. */
#ifndef KERNEL_TTY_KBD_MODEL_H
#define KERNEL_TTY_KBD_MODEL_H

#include <kernel/tty/keymaps.h>

#define KBD_KEY_SYSRQ 99   /* KEY_SYSRQ: Print Screen, SysRq with Alt */
#define KBD_NR_SHIFT  9    /* KG_SHIFT .. KG_CAPSSHIFT */

struct kbd_model {
	uint8_t  down[KEYMAPS_NR_KEYS / 8];   /* keys held now */
	uint8_t  shift_down[KBD_NR_SHIFT];    /* per modifier bit, the keys holding it */
	unsigned shift_state;                 /* the bits some key holds */
	unsigned lockstate;                   /* KT_LOCK: toggled modifiers */
	unsigned slockstate;                  /* KT_SLOCK: for the next key only */
	uint8_t  mod_of[KEYMAPS_NR_KEYS];     /* a held key's modifier bit + 1 (0: not one), let go by it */
	uint16_t tap;                         /* keycode+1 of a modifier pressed alone so far */
	uint8_t  sysrq;                       /* SysRq went down under Alt: keys are SysRq's */
	uint8_t  sysrq_used;                  /* a key was given to SysRq meanwhile */
};

enum { KBD_NONE, KBD_SYM, KBD_TAP, KBD_SYSRQ };

struct kbd_action {
	int      kind;      /* KBD_NONE, KBD_SYM (ks), KBD_TAP (a modifier tapped), KBD_SYSRQ */
	uint16_t keycode;
	uint16_t ks;        /* the map entry, kernel form (below 0xf000 Unicode, else U(K(t,v))) */
	uint16_t ks_shift;  /* the same key with Shift flipped (CapsLock on a letter) */
	unsigned shift;     /* the map the entry came from */
	uint8_t  repeat;    /* the key was already down */
};

/* One key event; maps: the 256 shift-state maps (NULL: none). caps: CapsLock
 * is on (KT_LETTER takes the shifted entry, as Linux). Returns a->kind. */
int kbd_model_key(struct kbd_model *m, uint16_t *const *maps, int caps,
                  uint16_t keycode, int down, struct kbd_action *a);

/* Forget held keys and modifiers (the keyboard went away, a VT switched) */
void kbd_model_reset(struct kbd_model *m);

#endif
