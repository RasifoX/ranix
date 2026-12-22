/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The console's built-in keymaps (US and Turkish Q) as tables of keysyms.
 * Pure: no kernel calls, so the kernel loads them at boot and on a write to
 * /sys/kernel/keymap, and scripts/mkbmap.c writes the same tables as the
 * binary keymaps busybox's loadkmap feeds to KDSKBENT (the try image's
 * loadkeys). One source for both, so `loadkeys tr` and
 * `echo tr > /sys/kernel/keymap` cannot disagree. */
#ifndef KERNEL_TTY_KEYMAPS_H
#define KERNEL_TTY_KEYMAPS_H

#ifdef HOST_TEST
#include <stddef.h>
#include <stdint.h>
#else
#include <uapi/types.h>
#endif

/* shift state bits: the keymap a key is looked up in */
#define KG_SHIFT  0
#define KG_ALTGR  1
#define KG_CTRL   2
#define KG_ALT    3
/* Ranix: the Windows (Super) key holds bit 4, Linux's KG_SHIFTL, which the
 * console's default keymaps leave unused; a keymap without Super entries
 * (any of kbd's) never selects the maps with it. */
#define KG_SUPER  4

/* keysym types and values, as <linux/keyboard.h> */
#define KT_LATIN  0
#define KT_FN     1
#define KT_SPEC   2
#define KT_PAD    3
#define KT_DEAD   4
#define KT_CONS   5
#define KT_CUR    6
#define KT_SHIFT  7
#define KT_META   8
#define KT_ASCII  9
#define KT_LOCK   10
#define KT_LETTER 11
#define KT_SLOCK  12
#define KT_DEAD2  13
#define KT_BRL    14

#define K(t, v)  ((uint16_t)(((t) << 8) | (v)))   /* as user space spells a keysym */
#define U(x)     ((uint16_t)((x) ^ 0xf000))         /* as the kernel keeps it */
#define KTYP(x)  ((x) >> 8)
#define KVAL(x)  ((x) & 0xff)
#define K_HOLE       K(KT_SPEC, 0)
#define K_ENTER      K(KT_SPEC, 1)
#define K_CAPS       K(KT_SPEC, 7)
#define K_NUM        K(KT_SPEC, 8)
#define K_HOLD       K(KT_SPEC, 9)
#define K_SCROLLFORW K(KT_SPEC, 10)
#define K_SCROLLBACK K(KT_SPEC, 11)
#define K_BOOT       K(KT_SPEC, 12)   /* Ctrl+Alt+Del: kernel ctrl_alt_del() */
#define K_CAPSON     K(KT_SPEC, 13)
#define K_COMPOSE    K(KT_SPEC, 14)
#define K_DECRCONSOLE K(KT_SPEC, 16)
#define K_INCRCONSOLE K(KT_SPEC, 17)
#define K_SPAWNCONSOLE K(KT_SPEC, 18)   /* KeyboardSignal: the signal KDSIGACCEPT asked for */
#define K_BARENUMLOCK K(KT_SPEC, 19)
#define K_LASTCONS   K(KT_SPEC, 6)

/* Function strings past Linux's named ones (KDGKBSENT 0-29): the desk's
 * chords, so they are keymap entries a loaded keymap can move or drop. */
#define KFN_DESK_CLOSE   240   /* Alt+F4: close the window */
#define KFN_DESK_COPY    241   /* Ctrl+Shift+C */
#define KFN_DESK_PASTE   242   /* Ctrl+Shift+V */
#define KFN_DESK_PRINT   243   /* Print Screen */
#define KFN_DESK_SPRINT  244   /* Shift+Print Screen */
#define KFN_DESK_APRINT  245   /* Alt+Print Screen: the window */
#define KFN_DESK_SINSERT 246   /* Shift+Insert */
#define KFN_DESK_LOCK    247   /* Super+L */
#define KFN_DESK_HOME    248   /* Super tapped alone */

#define KEYMAPS_NR_KEYS   256
#define KEYMAPS_NBUILTIN  10

/* Which of Linux's 256 shift-state maps the built-in tables fill: plain,
 * Shift, AltGr, Shift+AltGr, Ctrl, Shift+Ctrl, Ctrl+AltGr, Alt, Ctrl+Alt
 * (the KG_* bits Shift 1, AltGr 2, Ctrl 4, Alt 8), as Linux's defkeymap has
 * them, and Super (16). */
extern const uint8_t keymaps_builtin_ids[KEYMAPS_NBUILTIN];

/* A modifier key pressed and released with no other key between: the
 * function string it sends then (0 none), by keycode. Not part of a keymap,
 * so loading one keeps it. */
extern const uint8_t keymaps_tap_func[KEYMAPS_NR_KEYS];

/* Fills maps[j] (the map keymaps_builtin_ids[j]) in the kernel's form: a
 * value below 0xf000 a Unicode character, otherwise U(K(type, value)) with
 * U(x) = x ^ 0xf000, as Linux's keyboard.c keeps key_maps. tr: Turkish Q. */
void keymaps_build(int tr, uint16_t maps[KEYMAPS_NBUILTIN][KEYMAPS_NR_KEYS]);

#endif
