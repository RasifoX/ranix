/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The console's built-in keymaps, US and Turkish Q (keymaps.h). Pure: the
 * kernel builds them into its key_maps, scripts/mkbmap.c into the binary
 * keymaps the try image's loadkeys loads. */
#include <kernel/tty/keymaps.h>

const uint8_t keymaps_builtin_ids[KEYMAPS_NBUILTIN] = { 0, 1, 2, 3, 4, 5, 6, 8, 12, 16 };
/* the index of each of them in the built-in tables */
enum { M_PLAIN, M_SHIFT, M_ALTGR, M_SALTGR, M_CTRL, M_SCTRL, M_CALTGR, M_ALT, M_CALT, M_SUPER };

const uint8_t keymaps_tap_func[KEYMAPS_NR_KEYS] = {
	[125] = KFN_DESK_HOME, [126] = KFN_DESK_HOME,   /* KEY_LEFTMETA, KEY_RIGHTMETA */
};

/* Generated from the console's own key tables (Ranix's, not a copied keymap
 * file): US, and Turkish Q as printed on the keys. */
static const char us_lower[] = {
	0,   27,  '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', '\b',
	'\t','q',  'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\n',
	0,   'a',  's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'','`',  0,  '\\',
	'z', 'x',  'c', 'v', 'b', 'n', 'm', ',', '.', '/', 0,   '*', 0,   ' '
};
static const char us_upper[] = {
	0,   27,  '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', '\b',
	'\t','Q',  'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\n',
	0,   'A',  'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~',  0,  '|',
	'Z', 'X',  'C', 'V', 'B', 'N', 'M', '<', '>', '?', 0,   '*', 0,   ' '
};
/* Turkish Q: keys not listed stay as in US. alt: what AltGr gives, NULL nothing */
static const struct { uint8_t key, letter; const char *lo, *up, *alt; } tr_keys[] = {
	{0x02, 0, "1", "!", ">"},  {0x03, 0, "2", "'", "\xC2\xA3"}, {0x04, 0, "3", "^", "#"},
	{0x05, 0, "4", "+", "$"},  {0x06, 0, "5", "%", "\xC2\xBD"}, {0x07, 0, "6", "&", NULL},
	{0x08, 0, "7", "/", "{"},  {0x09, 0, "8", "(", "["},  {0x0A, 0, "9", ")", "]"},
	{0x0B, 0, "0", "=", "}"},  {0x0C, 0, "*", "?", "\\"}, {0x0D, 0, "-", "_", "|"},
	{0x10, 1, "q", "Q", "@"},  {0x12, 1, "e", "E", "\xE2\x82\xAC"},
	{0x17, 1, "\xC4\xB1", "I", NULL},
	{0x1A, 1, "\xC4\x9F", "\xC4\x9E", NULL},
	{0x1B, 1, "\xC3\xBC", "\xC3\x9C", "~"},
	{0x27, 1, "\xC5\x9F", "\xC5\x9E", NULL},
	{0x28, 1, "i", "\xC4\xB0", NULL},
	{0x29, 0, "\"", "\xC3\xA9", "<"},
	{0x2B, 0, ",", ";", "`"},
	{0x33, 1, "\xC3\xB6", "\xC3\x96", NULL},
	{0x34, 1, "\xC3\xA7", "\xC3\x87", NULL},
	{0x35, 0, ".", ":", NULL},
	{0x56, 0, "<", ">", "|"},
};

static uint32_t utf8_one(const char *s)
{
	const uint8_t *p = (const uint8_t *)s;
	if (p[0] < 0x80) return p[0];
	if ((p[0] & 0xE0) == 0xC0) return (uint32_t)(p[0] & 0x1F) << 6 | (p[1] & 0x3F);
	return (uint32_t)(p[0] & 0x0F) << 12 | (uint32_t)(p[1] & 0x3F) << 6 | (p[2] & 0x3F);
}

/* a character as a kernel-form keysym: Latin-1 as KT_LATIN/KT_LETTER, others Unicode */
static uint16_t ks_char(uint32_t c, int letter)
{
	if (c > 0xff) return (uint16_t)c;
	return U(K(letter ? KT_LETTER : KT_LATIN, c));
}

static uint16_t ks_ctrl(char base)
{
	if (base >= 'a' && base <= 'z') return U(K(KT_LATIN, base - 'a' + 1));
	switch (base) {   /* Linux's default ctrl_map, the xterm control keys */
	case '2': case '`': case ' ': return U(K(KT_LATIN, 0));
	case '3': case '[': case 27: return U(K(KT_LATIN, 0x1b));
	case '4': case '\\': return U(K(KT_LATIN, 0x1c));
	case '5': case ']': return U(K(KT_LATIN, 0x1d));
	case '6': return U(K(KT_LATIN, 0x1e));
	case '7': case '-': return U(K(KT_LATIN, 0x1f));
	case '8': case '/': return U(K(KT_LATIN, 0x7f));
	case '\b': case '\t': return U(K(KT_LATIN, (uint8_t)base));
	}
	return U(K_HOLE);
}

static uint16_t ks_meta(uint16_t ks)   /* Alt: the plain key's Meta, ESC-prefixed */
{
	if (ks >= 0xf000 && (KTYP(U(ks)) == KT_LATIN || KTYP(U(ks)) == KT_LETTER))
		return U(K(KT_META, KVAL(U(ks))));
	return ks;
}

/* The keys every map has alike: modifiers, locks, the keypad, the E0 block */
static const struct { uint8_t key; uint16_t ks; } fixed_keys[] = {
	{0x1D, K(KT_SHIFT, KG_CTRL)}, {0x2A, K(KT_SHIFT, KG_SHIFT)}, {0x36, K(KT_SHIFT, KG_SHIFT)},
	{0x38, K(KT_SHIFT, KG_ALT)}, {0x3A, K_CAPS}, {0x45, K_NUM}, {0x46, K_HOLD},
	{0x37, K(KT_PAD, 12)},
	{0x47, K(KT_PAD, 7)}, {0x48, K(KT_PAD, 8)}, {0x49, K(KT_PAD, 9)}, {0x4A, K(KT_PAD, 11)},
	{0x4B, K(KT_PAD, 4)}, {0x4C, K(KT_PAD, 5)}, {0x4D, K(KT_PAD, 6)}, {0x4E, K(KT_PAD, 10)},
	{0x4F, K(KT_PAD, 1)}, {0x50, K(KT_PAD, 2)}, {0x51, K(KT_PAD, 3)}, {0x52, K(KT_PAD, 0)},
	{0x53, K(KT_PAD, 16)},
	/* the E0 keys by their keycodes */
	{96, K(KT_PAD, 14)}, {97, K(KT_SHIFT, KG_CTRL)}, {98, K(KT_PAD, 13)},
	{100, K(KT_SHIFT, KG_ALTGR)}, {102, K(KT_FN, 20)}, {103, K(KT_CUR, 3)},
	{104, K(KT_FN, 24)}, {105, K(KT_CUR, 1)}, {106, K(KT_CUR, 2)}, {107, K(KT_FN, 23)},
	{108, K(KT_CUR, 0)}, {109, K(KT_FN, 25)}, {110, K(KT_FN, 21)}, {111, K(KT_FN, 22)},
	{99, K(KT_FN, KFN_DESK_PRINT)},
	{125, K(KT_SHIFT, KG_SUPER)}, {126, K(KT_SHIFT, KG_SUPER)},
};

/* What one map has apart from the others: (map, key, keysym). Ctrl+Alt+Del
 * (and the keypad's Del) is Boot, as in Linux's defkeymap; the rest are the
 * desk's chords. */
static const struct { uint8_t map, key; uint16_t ks; } chord_keys[] = {
	{M_CALT, 0x53, K_BOOT}, {M_CALT, 111, K_BOOT}, {M_CALTGR, 0x53, K_BOOT}, {M_CALTGR, 111, K_BOOT},
	{M_ALT, 0x3E, K(KT_FN, KFN_DESK_CLOSE)},
	{M_SCTRL, 0x2E, K(KT_FN, KFN_DESK_COPY)}, {M_SCTRL, 0x2F, K(KT_FN, KFN_DESK_PASTE)},
	{M_SHIFT, 99, K(KT_FN, KFN_DESK_SPRINT)},
	{M_ALT, 99, K(KT_FN, KFN_DESK_APRINT)}, {M_ALTGR, 99, K(KT_FN, KFN_DESK_APRINT)},
	{M_SHIFT, 110, K(KT_FN, KFN_DESK_SINSERT)},
	{M_ALT, 105, K_DECRCONSOLE}, {M_ALT, 106, K_INCRCONSOLE}, {M_ALT, 103, K_SPAWNCONSOLE},
	{M_SUPER, 0x26, K(KT_FN, KFN_DESK_LOCK)},
};

static void build_chars(int tr, uint16_t m[KEYMAPS_NBUILTIN][KEYMAPS_NR_KEYS])
{
	for (int k = 1; k < (int)sizeof(us_lower); k++) {
		char lo = us_lower[k], up = us_upper[k];
		if (!lo) continue;
		int letter = lo >= 'a' && lo <= 'z';
		uint16_t p = ks_char((uint8_t)lo, letter), s = ks_char((uint8_t)up, letter);
		if (lo == '\n') p = s = U(K_ENTER);
		m[M_PLAIN][k] = p; m[M_SHIFT][k] = s; m[M_ALTGR][k] = p; m[M_SALTGR][k] = s;
		m[M_CTRL][k] = m[M_SCTRL][k] = ks_ctrl(lo);
		if (lo == '\n') m[M_CTRL][k] = m[M_SCTRL][k] = U(K_ENTER);
		m[M_ALT][k] = ks_meta(p);
		m[M_CALT][k] = ks_meta(m[M_CTRL][k]);
	}
	if (tr) {
		for (unsigned i = 0; i < sizeof(tr_keys) / sizeof(tr_keys[0]); i++) {
			int k = tr_keys[i].key, letter = tr_keys[i].letter;
			uint16_t p = ks_char(utf8_one(tr_keys[i].lo), letter);
			uint16_t s = ks_char(utf8_one(tr_keys[i].up), letter);
			uint16_t a = tr_keys[i].alt ? ks_char(utf8_one(tr_keys[i].alt), 0) : U(K_HOLE);
			m[M_PLAIN][k] = p; m[M_SHIFT][k] = s; m[M_ALTGR][k] = a; m[M_SALTGR][k] = a;
			m[M_ALT][k] = ks_meta(p);
		}
	}
	/* the 102nd key (<> on European keyboards); US has it as <> as well */
	if (!tr) {
		m[M_PLAIN][0x56] = m[M_ALTGR][0x56] = ks_char('<', 0);
		m[M_SHIFT][0x56] = m[M_SALTGR][0x56] = ks_char('>', 0);
	}
}

void keymaps_build(int tr, uint16_t m[KEYMAPS_NBUILTIN][KEYMAPS_NR_KEYS])
{
	for (unsigned i = 0; i < KEYMAPS_NBUILTIN; i++)
		for (int k = 0; k < KEYMAPS_NR_KEYS; k++) m[i][k] = U(K_HOLE);
	build_chars(tr, m);
	/* Super with a key the desk does not take types that key */
	for (int k = 0; k < KEYMAPS_NR_KEYS; k++) m[M_SUPER][k] = m[M_PLAIN][k];
	for (unsigned i = 0; i < sizeof(fixed_keys) / sizeof(fixed_keys[0]); i++)
		for (unsigned j = 0; j < KEYMAPS_NBUILTIN; j++) m[j][fixed_keys[i].key] = U(fixed_keys[i].ks);
	/* F1-F10, F11, F12: function strings; with Alt the console to switch to */
	static const uint8_t fkeys[] = { 0x3B, 0x3C, 0x3D, 0x3E, 0x3F, 0x40, 0x41, 0x42, 0x43, 0x44, 0x57, 0x58 };
	for (int f = 0; f < 12; f++)
		for (unsigned j = 0; j < KEYMAPS_NBUILTIN; j++)
			m[j][fkeys[f]] = U(keymaps_builtin_ids[j] & (1 << KG_ALT) ? K(KT_CONS, f) : K(KT_FN, f));
	for (unsigned i = 0; i < sizeof(chord_keys) / sizeof(chord_keys[0]); i++)
		m[chord_keys[i].map][chord_keys[i].key] = U(chord_keys[i].ks);
}
