/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Host test of the console keyboard: PC keyboard bytes (set 1) through the
 * decoder (drivers/input/ps2/set1.c) and the state machine
 * (kernel/tty/kbd_model.c) over the built-in keymaps (kernel/tty/keymaps.c):
 *   cc -DHOST_TEST -I. -Iinclude tests/host_kbd_model.c kernel/tty/kbd_model.c \
 *      kernel/tty/keymaps.c drivers/input/ps2/set1.c && ./a.out
 * Combinations in any press and release order, both Ctrls and both Shifts,
 * Ctrl+Alt+Del from both Del keys and with AltGr, a held Del's repeats, the
 * console switches, Alt+SysRq, the desk's chords, Super tapped alone, Pause,
 * CapsLock, the keyboard's faked shifts and a stray release. */
#include <stdio.h>
#include <string.h>
#include <kernel/tty/kbd_model.h>
#include "drivers/input/ps2/set1.h"

static int fails, passes;
#define CHECK(name, cond) do { if (cond) passes++; else { fails++; printf("FAIL: %s\n", name); } } while (0)

static uint16_t built[KEYMAPS_NBUILTIN][KEYMAPS_NR_KEYS];
static uint16_t *maps[256];
static struct kbd_model m;
static struct set1_dec dec;
static int caps;

static struct kbd_action acts[64];
static int nacts;

static void load(int tr)
{
	keymaps_build(tr, built);
	memset(maps, 0, sizeof maps);
	for (int j = 0; j < KEYMAPS_NBUILTIN; j++) maps[keymaps_builtin_ids[j]] = built[j];
	kbd_model_reset(&m);
	memset(&dec, 0, sizeof dec);
	caps = 0;
}

/* bytes in; the actions that are not KBD_NONE collected */
static void feed(const uint8_t *b, int n)
{
	nacts = 0;
	for (int i = 0; i < n; i++) {
		uint16_t code;
		int down;
		if (!set1_decode(&dec, b[i], &code, &down)) continue;
		struct kbd_action a;
		if (kbd_model_key(&m, maps, caps, code, down, &a) != KBD_NONE && nacts < 64) acts[nacts++] = a;
	}
}
#define FEED(...) do { static const uint8_t b_[] = { __VA_ARGS__ }; feed(b_, (int)sizeof b_); } while (0)

static int sym(int i, uint16_t usersym)   /* action i is a press giving the keysym K(t,v) */
{
	return i < nacts && acts[i].kind == KBD_SYM && acts[i].ks == U(usersym);
}
static int chr(int i, uint32_t c)         /* ... giving character c */
{
	if (i >= nacts || acts[i].kind != KBD_SYM) return 0;
	uint16_t ks = acts[i].ks;
	if (ks < 0xf000) return ks == c;
	int t = KTYP(U(ks));
	return (t == KT_LATIN || t == KT_LETTER) && KVAL(U(ks)) == c;
}

static void boot_combos(void)
{
	load(0);
	FEED(0x1D, 0x38, 0xE0, 0x53, 0xE0, 0xD3, 0xB8, 0x9D);          /* Ctrl, Alt, Del */
	CHECK("Ctrl Alt Del", nacts == 1 && sym(0, K_BOOT));
	FEED(0x38, 0x1D, 0xE0, 0x53, 0xE0, 0xD3, 0x9D, 0xB8);          /* Alt, Ctrl, Del */
	CHECK("Alt Ctrl Del", nacts == 1 && sym(0, K_BOOT));
	FEED(0xE0, 0x1D, 0x38, 0x53, 0xD3, 0xE0, 0x9D, 0xB8);          /* right Ctrl, Alt, keypad Del */
	CHECK("RCtrl Alt KP-Del", nacts == 1 && sym(0, K_BOOT));
	FEED(0x1D, 0xE0, 0x38, 0xE0, 0x53, 0xE0, 0xD3, 0xE0, 0xB8, 0x9D);   /* Ctrl, AltGr, Del */
	CHECK("Ctrl AltGr Del", nacts == 1 && sym(0, K_BOOT));
	FEED(0x1D, 0x38, 0xE0, 0x53, 0xE0, 0x53, 0xE0, 0x53, 0xE0, 0xD3, 0xB8, 0x9D);   /* Del held */
	CHECK("held Del repeats Boot", nacts == 3 && sym(0, K_BOOT) && sym(2, K_BOOT) &&
	      !acts[0].repeat && acts[1].repeat && acts[2].repeat);
	FEED(0x1D, 0x38, 0x9D, 0xE0, 0x53, 0xE0, 0xD3, 0xB8);          /* Ctrl let go before Del */
	CHECK("Alt Del is not Boot", nacts == 1 && !sym(0, K_BOOT) && sym(0, K(KT_FN, 22)));
	FEED(0xE0, 0x53, 0x1D, 0x38, 0xE0, 0xD3, 0xB8, 0x9D);          /* Del first, then the modifiers */
	CHECK("Del before Ctrl Alt", nacts == 1 && sym(0, K(KT_FN, 22)));
	CHECK("all modifiers let go", m.shift_state == 0);
}

static void modifiers(void)
{
	load(0);
	FEED(0x1D, 0xE0, 0x1D, 0x9D, 0x2E, 0xAE, 0xE0, 0x9D, 0x2E, 0xAE);   /* LCtrl, RCtrl, LCtrl up, c; RCtrl up, c */
	CHECK("one Ctrl still held", nacts == 2 && chr(0, 3) && chr(1, 'c'));
	FEED(0x2A, 0x36, 0xAA, 0x1E, 0x9E, 0xB6, 0x1E, 0x9E);          /* both Shifts, one let go */
	CHECK("one Shift still held", nacts == 2 && chr(0, 'A') && chr(1, 'a'));
	FEED(0x1D, 0x1D, 0x1D, 0x9D, 0x2E, 0xAE);                      /* Ctrl's repeats count once */
	CHECK("Ctrl repeat counts once", nacts == 1 && chr(0, 'c'));
	FEED(0xAE, 0x9D);                                               /* releases never pressed */
	CHECK("stray release", nacts == 0 && m.shift_state == 0);
	FEED(0xE0, 0x2A, 0xE0, 0x47, 0xE0, 0xC7, 0xE0, 0xAA);          /* Home inside the faked shifts */
	CHECK("faked shift ignored", nacts == 1 && sym(0, K(KT_FN, 20)) && m.shift_state == 0);
	FEED(0xE1, 0x1D, 0x45, 0xE1, 0x9D, 0xC5, 0x2E, 0xAE);           /* Pause, then c */
	CHECK("Pause is not Ctrl", nacts == 1 && chr(0, 'c'));
	caps = 1;
	FEED(0x1E, 0x9E, 0x2A, 0x1E, 0x9E, 0xAA, 0x02, 0x82);
	CHECK("CapsLock on letters only", nacts == 3 && chr(0, 'A') && chr(1, 'a') && chr(2, '1'));
	caps = 0;
}

static void consoles_and_desk(void)
{
	load(0);
	FEED(0x3C, 0xBC, 0x38, 0x3C, 0xBC, 0xB8, 0x1D, 0x38, 0x3C, 0xBC, 0xB8, 0x9D);
	CHECK("F2, Alt+F2, Ctrl+Alt+F2", nacts == 3 && sym(0, K(KT_FN, 1)) &&
	      sym(1, K(KT_CONS, 1)) && sym(2, K(KT_CONS, 1)));
	FEED(0x38, 0x3E, 0xBE, 0xB8, 0x1D, 0x38, 0x3E, 0xBE, 0xB8, 0x9D);
	CHECK("Alt+F4 closes, Ctrl+Alt+F4 switches", nacts == 2 &&
	      sym(0, K(KT_FN, KFN_DESK_CLOSE)) && sym(1, K(KT_CONS, 3)));
	FEED(0x1D, 0x2A, 0x2E, 0xAE, 0x2F, 0xAF, 0xAA, 0x9D);
	CHECK("Ctrl+Shift+C, V", nacts == 2 && sym(0, K(KT_FN, KFN_DESK_COPY)) && sym(1, K(KT_FN, KFN_DESK_PASTE)));
	FEED(0x38, 0x0F, 0x8F, 0xB8);
	CHECK("Alt+Tab is Meta-Tab", nacts == 1 && sym(0, K(KT_META, '\t')));
	FEED(0xE0, 0x5B, 0xE0, 0xDB);
	CHECK("Super tapped", nacts == 1 && acts[0].kind == KBD_TAP && acts[0].keycode == 125 &&
	      keymaps_tap_func[125] == KFN_DESK_HOME);
	FEED(0xE0, 0x5B, 0x26, 0xA6, 0xE0, 0xDB);
	CHECK("Super+L, no tap", nacts == 1 && sym(0, K(KT_FN, KFN_DESK_LOCK)));
	FEED(0x1D, 0xE0, 0x5B, 0xE0, 0xDB, 0x9D);
	CHECK("Super under Ctrl is no tap", nacts == 0);
	FEED(0x38, 0xE0, 0x4B, 0xE0, 0xCB, 0xB8);
	CHECK("Alt+Left", nacts == 1 && sym(0, K_DECRCONSOLE));
}

static void sysrq(void)
{
	load(0);
	FEED(0xE0, 0x37, 0xE0, 0xB7);
	CHECK("Print Screen", nacts == 1 && sym(0, K(KT_FN, KFN_DESK_PRINT)));
	FEED(0x38, 0xE0, 0x37, 0x1F, 0x9F, 0xE0, 0xB7, 0xB8);          /* Alt+SysRq+s */
	CHECK("Alt+SysRq+s", nacts == 1 && acts[0].kind == KBD_SYSRQ && chr(0, 's') == 0 &&
	      acts[0].ks == U(K(KT_LETTER, 's')));
	FEED(0x38, 0x54, 0x1F, 0x1F, 0x9F, 0xD4, 0xB8);                 /* SysRq as 54 under Alt; s repeats */
	CHECK("Alt+SysRq(54)+s once", nacts == 1 && acts[0].kind == KBD_SYSRQ);
	FEED(0x38, 0xE0, 0x37, 0xE0, 0xB7, 0xB8);                       /* Alt+Print Screen alone */
	CHECK("Alt+Print Screen", nacts == 1 && sym(0, K(KT_FN, KFN_DESK_APRINT)));
	FEED(0x38, 0xE0, 0x37, 0xB8, 0x38, 0x1F, 0x9F, 0xE0, 0xB7, 0xB8);   /* Alt let go and pressed again */
	CHECK("Alt again inside SysRq", nacts == 1 && acts[0].kind == KBD_SYSRQ);
	CHECK("SysRq over", !m.sysrq && m.shift_state == 0);
}

static void turkish(void)
{
	load(1);
	FEED(0xE0, 0x38, 0x10, 0x90, 0xE0, 0xB8);
	CHECK("TR AltGr+q", nacts == 1 && chr(0, '@'));
	caps = 1;
	FEED(0x17, 0x97);
	CHECK("TR CapsLock dotless i", nacts == 1 && acts[0].kind == KBD_SYM);
	caps = 0;
	FEED(0x1D, 0x38, 0xE0, 0x53, 0xE0, 0xD3, 0xB8, 0x9D);
	CHECK("TR Ctrl Alt Del", nacts == 1 && sym(0, K_BOOT));
}

int main(void)
{
	boot_combos();
	modifiers();
	consoles_and_desk();
	sysrq();
	turkish();
	printf("host_kbd_model: %d passed, %d failed\n", passes, fails);
	return fails ? 1 : 0;
}
