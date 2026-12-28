/* SPDX-License-Identifier: EUPL-1.2 */
/* keyboard.c: keys, layouts and the characters they give */
#include "user.h"
#include "names.h"

/* ---- where a key is: evdev code -> scan code (set 1, 0x100 = extended) and virtual key of a US keyboard -------------- */

static const struct { WORD scan; BYTE vk; } keytab[256] = {
	[1] = { 0x01, VK_ESCAPE }, [2] = { 0x02, '1' }, [3] = { 0x03, '2' }, [4] = { 0x04, '3' }, [5] = { 0x05, '4' }, [6] = { 0x06, '5' }, [7] = { 0x07, '6' }, [8] = { 0x08, '7' }, [9] = { 0x09, '8' },
	[10] = { 0x0a, '9' }, [11] = { 0x0b, '0' }, [12] = { 0x0c, VK_OEM_MINUS }, [13] = { 0x0d, VK_OEM_PLUS }, [14] = { 0x0e, VK_BACK }, [15] = { 0x0f, VK_TAB }, [16] = { 0x10, 'Q' }, [17] = { 0x11, 'W' },
	[18] = { 0x12, 'E' }, [19] = { 0x13, 'R' }, [20] = { 0x14, 'T' }, [21] = { 0x15, 'Y' }, [22] = { 0x16, 'U' }, [23] = { 0x17, 'I' }, [24] = { 0x18, 'O' }, [25] = { 0x19, 'P' }, [26] = { 0x1a, VK_OEM_4 },
	[27] = { 0x1b, VK_OEM_6 }, [28] = { 0x1c, VK_RETURN }, [29] = { 0x1d, VK_LCONTROL }, [30] = { 0x1e, 'A' }, [31] = { 0x1f, 'S' }, [32] = { 0x20, 'D' }, [33] = { 0x21, 'F' }, [34] = { 0x22, 'G' },
	[35] = { 0x23, 'H' }, [36] = { 0x24, 'J' }, [37] = { 0x25, 'K' }, [38] = { 0x26, 'L' }, [39] = { 0x27, VK_OEM_1 }, [40] = { 0x28, VK_OEM_7 }, [41] = { 0x29, VK_OEM_3 }, [42] = { 0x2a, VK_LSHIFT },
	[43] = { 0x2b, VK_OEM_5 }, [44] = { 0x2c, 'Z' }, [45] = { 0x2d, 'X' }, [46] = { 0x2e, 'C' }, [47] = { 0x2f, 'V' }, [48] = { 0x30, 'B' }, [49] = { 0x31, 'N' }, [50] = { 0x32, 'M' },
	[51] = { 0x33, VK_OEM_COMMA }, [52] = { 0x34, VK_OEM_PERIOD }, [53] = { 0x35, VK_OEM_2 }, [54] = { 0x36, VK_RSHIFT }, [55] = { 0x37, VK_MULTIPLY }, [56] = { 0x38, VK_LMENU }, [57] = { 0x39, VK_SPACE },
	[58] = { 0x3a, VK_CAPITAL }, [59] = { 0x3b, VK_F1 }, [60] = { 0x3c, VK_F2 }, [61] = { 0x3d, VK_F3 }, [62] = { 0x3e, VK_F4 }, [63] = { 0x3f, VK_F5 }, [64] = { 0x40, VK_F6 }, [65] = { 0x41, VK_F7 },
	[66] = { 0x42, VK_F8 }, [67] = { 0x43, VK_F9 }, [68] = { 0x44, VK_F10 }, [69] = { 0x45, VK_NUMLOCK }, [70] = { 0x46, VK_SCROLL }, [71] = { 0x47, VK_HOME }, [72] = { 0x48, VK_UP }, [73] = { 0x49, VK_PRIOR },
	[74] = { 0x4a, VK_SUBTRACT }, [75] = { 0x4b, VK_LEFT }, [76] = { 0x4c, VK_CLEAR }, [77] = { 0x4d, VK_RIGHT }, [78] = { 0x4e, VK_ADD }, [79] = { 0x4f, VK_END }, [80] = { 0x50, VK_DOWN }, [81] = { 0x51, VK_NEXT },
	[82] = { 0x52, VK_INSERT }, [83] = { 0x53, VK_DELETE }, [86] = { 0x56, VK_OEM_102 }, [87] = { 0x57, VK_F11 }, [88] = { 0x58, VK_F12 }, [89] = { 0x73, 0xc1 }, [90] = { 0x78, 0 }, [92] = { 0x79, VK_CONVERT },
	[93] = { 0x70, VK_KANA }, [94] = { 0x7b, VK_NONCONVERT }, [96] = { 0x11c, VK_RETURN }, [97] = { 0x11d, VK_RCONTROL }, [98] = { 0x135, VK_DIVIDE }, [99] = { 0x137, VK_SNAPSHOT }, [100] = { 0x138, VK_RMENU },
	[102] = { 0x147, VK_HOME }, [103] = { 0x148, VK_UP }, [104] = { 0x149, VK_PRIOR }, [105] = { 0x14b, VK_LEFT }, [106] = { 0x14d, VK_RIGHT }, [107] = { 0x14f, VK_END }, [108] = { 0x150, VK_DOWN },
	[109] = { 0x151, VK_NEXT }, [110] = { 0x152, VK_INSERT }, [111] = { 0x153, VK_DELETE }, [113] = { 0x120, VK_VOLUME_MUTE }, [114] = { 0x12e, VK_VOLUME_DOWN }, [115] = { 0x130, VK_VOLUME_UP },
	[116] = { 0x15e, 0 }, [117] = { 0x59, VK_OEM_NEC_EQUAL }, [119] = { 0x45, VK_PAUSE }, [121] = { 0x7e, 0xc2 }, [122] = { 0x72, VK_HANGUL }, [123] = { 0x71, VK_HANJA }, [124] = { 0x7d, VK_OEM_5 },
	[125] = { 0x15b, VK_LWIN }, [126] = { 0x15c, VK_RWIN }, [127] = { 0x15d, VK_APPS }, [140] = { 0x121, VK_LAUNCH_APP2 }, [142] = { 0x15f, VK_SLEEP }, [155] = { 0x16c, VK_LAUNCH_MAIL },
	[156] = { 0x166, VK_BROWSER_FAVORITES }, [158] = { 0x16a, VK_BROWSER_BACK }, [159] = { 0x169, VK_BROWSER_FORWARD }, [163] = { 0x119, VK_MEDIA_NEXT_TRACK }, [164] = { 0x122, VK_MEDIA_PLAY_PAUSE },
	[165] = { 0x110, VK_MEDIA_PREV_TRACK }, [166] = { 0x124, VK_MEDIA_STOP }, [172] = { 0x132, VK_BROWSER_HOME }, [173] = { 0x167, VK_BROWSER_REFRESH }, [183] = { 0x64, VK_F13 }, [184] = { 0x65, VK_F14 },
	[185] = { 0x66, VK_F15 }, [186] = { 0x67, VK_F16 }, [187] = { 0x68, VK_F17 }, [188] = { 0x69, VK_F18 }, [189] = { 0x6a, VK_F19 }, [190] = { 0x6b, VK_F20 }, [191] = { 0x6c, VK_F21 }, [192] = { 0x6d, VK_F22 },
	[193] = { 0x6e, VK_F23 }, [194] = { 0x76, VK_F24 }, [217] = { 0x165, VK_BROWSER_SEARCH },
};
/* the numeric pad with Num Lock on */
static const BYTE padvk[13] = { VK_NUMPAD7, VK_NUMPAD8, VK_NUMPAD9, VK_SUBTRACT, VK_NUMPAD4, VK_NUMPAD5, VK_NUMPAD6, VK_ADD, VK_NUMPAD1, VK_NUMPAD2, VK_NUMPAD3, VK_NUMPAD0, VK_DECIMAL };

static rx_keymap map;
static BYTE vkof[256];                          /* evdev code -> VK in this layout */
static BOOL altgr;
static LANGID lang = 0x0409;

/* ---- the layout -------------------------------------------------------------------------------------------------------- */

static const struct { char xkb[8]; WORD lang; } layouts[] = {
	{ "us", 0x0409 }, { "tr", 0x041f }, { "de", 0x0407 }, { "gb", 0x0809 }, { "fr", 0x040c }, { "es", 0x040a }, { "it", 0x0410 }, { "pt", 0x0816 }, { "br", 0x0416 }, { "nl", 0x0413 }, { "be", 0x080c },
	{ "ch", 0x0807 }, { "at", 0x0c07 }, { "dk", 0x0406 }, { "no", 0x0414 }, { "se", 0x041d }, { "fi", 0x040b }, { "is", 0x040f }, { "pl", 0x0415 }, { "cz", 0x0405 }, { "sk", 0x041b }, { "hu", 0x040e },
	{ "ro", 0x0418 }, { "hr", 0x041a }, { "si", 0x0424 }, { "rs", 0x0c1a }, { "ba", 0x141a }, { "al", 0x041c }, { "mk", 0x042f }, { "bg", 0x0402 }, { "gr", 0x0408 }, { "ru", 0x0419 }, { "ua", 0x0422 },
	{ "by", 0x0423 }, { "ee", 0x0425 }, { "lv", 0x0426 }, { "lt", 0x0427 }, { "il", 0x040d }, { "ara", 0x0401 }, { "ir", 0x0429 }, { "in", 0x0439 }, { "th", 0x041e }, { "vn", 0x042a }, { "jp", 0x0411 },
	{ "kr", 0x0412 }, { "cn", 0x0804 }, { "ca", 0x1009 }, { "latam", 0x080a }, { "az", 0x042c }, { "kz", 0x043f }, { "ge", 0x0437 }, { "am", 0x042b }, { "ie", 0x1809 }, { "epo", 0x0409 },
};

/* letters have the virtual key of what they write, digits and signs that of their place */
static void vk_make(void)
{
	BYTE taken[256] = { 0 };
	for (int c = 0; c < 256; c++) vkof[c] = keytab[c].vk;
#define SIGNS(c) (((c) >= 12 && (c) <= 13) || ((c) >= 16 && (c) <= 27) || ((c) >= 30 && (c) <= 41) || (c) == 43 || ((c) >= 44 && (c) <= 53) || (c) == 86)
	BYTE set[256] = { 0 };
	for (int pass = 0; pass < 4; pass++) for (int c = 12; c <= 86; c++) {
		if (!SIGNS(c) || set[c]) continue;
		uint32_t b = map.ch[c][0], s = map.ch[c][RXK_SHIFT];
		BYTE vk = 0;
		if (pass == 0 && s >= 'A' && s <= 'Z') vk = (BYTE)s;
		else if (pass == 1 && b >= 'a' && b <= 'z') vk = (BYTE)(b - 32);
		else if (pass == 2) vk = b == ',' ? VK_OEM_COMMA : b == '.' ? VK_OEM_PERIOD : b == '-' ? VK_OEM_MINUS : b == '+' || b == '=' ? VK_OEM_PLUS : 0;
		else if (pass == 3) {
			static const BYTE oem[] = { VK_OEM_1, VK_OEM_2, VK_OEM_3, VK_OEM_4, VK_OEM_5, VK_OEM_6, VK_OEM_7, VK_OEM_102, VK_OEM_8, VK_OEM_PLUS, VK_OEM_MINUS, VK_OEM_COMMA, VK_OEM_PERIOD };
			vk = keytab[c].vk;
			for (int i = 0; taken[vk] && i < COUNT(oem); i++) vk = oem[i];
		}
		if (vk && (!taken[vk] || pass == 3)) { vkof[c] = vk; taken[vk] = set[c] = 1; }
	}
}

void keymap_load(void)
{
	static rx_keymap m;
	user_lock();
	if (!drv || !drv->keymap(&m, -1)) { user_unlock(); return; }
	map = m;
	altgr = FALSE;
	for (int c = 2; c < 54; c++) if (map.ch[c][RXK_ALTGR]) altgr = TRUE;
	lang = 0x0409;
	int n = 0;
	while (map.layout[n] && map.layout[n] != '(') n++;
	for (int i = 0; i < COUNT(layouts); i++) if ((int)strlen(layouts[i].xkb) == n && !strncmp(layouts[i].xkb, map.layout, n)) { lang = layouts[i].lang; break; }
	vk_make();
	user_unlock();
}
BOOL layout_altgr(void) { return altgr; }
static HKL layout_handle(void) { return (HKL)(ULONG_PTR)MAKELONG(lang, lang); }

void keymap_told(struct queue *q)
{
	struct wnd *w = q->in->focus ? q->in->focus : q->in->active;
	if (w) send(w, WM_INPUTLANGCHANGE, 0, (LPARAM)layout_handle());
}

void key_info(int code, UINT *scan, UINT *vk, BOOL *ext)
{
	code &= 255;
	*scan = keytab[code].scan & 0xff;
	*ext = keytab[code].scan >> 8;
	*vk = vkof[code] ? vkof[code] : keytab[code].vk;
	if (code >= 71 && code <= 83 && keys_now[VK_NUMLOCK] & 2 && !(keys_now[VK_SHIFT] & 0x80)) *vk = padvk[code - 71];
	if (code == 69) *ext = TRUE;
	if (code == 70 && keys_now[VK_CONTROL] & 0x80) { *vk = VK_CANCEL; *ext = TRUE; }
	if (code == 119 && keys_now[VK_CONTROL] & 0x80) { *vk = VK_CANCEL; *scan = 0x46; *ext = TRUE; }
}
static int code_of_scan(UINT scan, BOOL ext)
{
	if (scan == 0x45) return ext ? 69 : 119;
	for (int c = 1; c < 256; c++) if (keytab[c].scan == (scan | (ext ? 0x100 : 0))) return c;
	return 0;
}
static int code_of_vk(UINT vk)
{
	if (vk == VK_SHIFT) vk = VK_LSHIFT; else if (vk == VK_CONTROL) vk = VK_LCONTROL; else if (vk == VK_MENU) vk = VK_LMENU;
	for (int i = 0; i < 13; i++) if (padvk[i] == vk) return 71 + i;
	/* the keys apart from the numeric pad first; most programs mean those */
	for (int c = 96; c < 256; c++) if (keytab[c].vk == vk && vk != VK_RETURN) return c;
	for (int c = 1; c < 256; c++) if ((vkof[c] ? vkof[c] : keytab[c].vk) == vk) return c;
	return 0;
}
int key_of_scan(UINT scan, BOOL ext, UINT vk) { int c = scan ? code_of_scan(scan, ext) : 0; return c ? c : code_of_vk(vk); }
UINT vk_of_scan(UINT scan, BOOL ext) { int c = code_of_scan(scan, ext); return c ? (vkof[c] ? vkof[c] : keytab[c].vk) : 0; }

/* ---- characters ----------------------------------------------------------------------------------------------------------- */

static const struct { WORD ch, mark; } marks[] = {
	{ '`', 0x300 }, { 0xb4, 0x301 }, { '\'', 0x301 }, { '^', 0x302 }, { '~', 0x303 }, { 0xaf, 0x304 }, { 0x2d8, 0x306 }, { 0x2d9, 0x307 }, { 0xa8, 0x308 }, { '"', 0x308 }, { 0x309, 0x309 }, { 0x2da, 0x30a },
	{ 0x2dd, 0x30b }, { 0x2c7, 0x30c }, { 0x31b, 0x31b }, { '.', 0x323 }, { 0xb8, 0x327 }, { 0x2db, 0x328 }, { 0x37a, 0x345 },
};
static const WCHAR strokes[] = L"oøOØdđDĐlłLŁhħHĦtŧTŦbƀBɃiɨIƗuʉUɄ";

/* the letter with an accent, 0 = there is none */
static WCHAR accent(uint32_t dead, WCHAR c)
{
	if (c == ' ') return (WCHAR)dead;
	if (dead == '/') { for (const WCHAR *s = strokes; *s; s += 2) if (s[0] == c) return s[1]; return 0; }
	for (int i = 0; i < COUNT(marks); i++) if (marks[i].ch == dead) {
		WCHAR in[2] = { c, marks[i].mark }, out[4];
		return NormalizeString(NormalizationC, in, 2, out, 4) == 1 ? out[0] : 0;
	}
	return 0;
}

static int put32(uint32_t c, WCHAR *out, int max)
{
	if (c < 0x10000) { if (max > 0) out[0] = (WCHAR)c; return 1; }
	if (max > 1) { out[0] = (WCHAR)(0xd7c0 + (c >> 10)); out[1] = (WCHAR)(0xdc00 | (c & 0x3ff)); }
	return 2;
}

/* what a key writes: number of characters, 0 = nothing, -1 = a dead key, remembered in *dead */
int text_of_key(UINT vk, UINT scan, const BYTE *keys, WCHAR *out, int max, uint32_t *dead)
{
	BOOL ctrl = keys[VK_CONTROL] & 0x80, alt = keys[VK_MENU] & 0x80, shift = keys[VK_SHIFT] & 0x80;
	if (max < 1) return 0;
	if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) { out[0] = (WCHAR)('0' + vk - VK_NUMPAD0); return ctrl ? 0 : 1; }
	switch (vk) {
	case VK_BACK: out[0] = ctrl ? 0x7f : '\b'; return 1;
	case VK_TAB: if (ctrl) return 0; out[0] = '\t'; return 1;
	case VK_RETURN: if (ctrl && shift) return 0; out[0] = ctrl ? '\n' : '\r'; return 1;
	case VK_ESCAPE: out[0] = 0x1b; return 1;
	case VK_SPACE: if (*dead) { out[0] = (WCHAR)*dead; *dead = 0; return 1; } out[0] = ' '; return 1;
	case VK_ADD: out[0] = '+'; return ctrl ? 0 : 1;
	case VK_SUBTRACT: out[0] = '-'; return ctrl ? 0 : 1;
	case VK_MULTIPLY: out[0] = '*'; return ctrl ? 0 : 1;
	case VK_DIVIDE: out[0] = '/'; return ctrl ? 0 : 1;
	case VK_CANCEL: out[0] = 3; return 1;
	case VK_DECIMAL: { uint32_t c = map.ch[83][RXK_NUM]; out[0] = c == ',' ? ',' : '.'; return ctrl ? 0 : 1; }
	}
	int code = key_of_scan(scan & 0xff, FALSE, vk);
	/* a program may ask with a scan code that is not that of the key */
	if (code && (vkof[code] ? vkof[code] : keytab[code].vk) != vk) code = code_of_vk(vk);
	if (!code || code >= 96) return 0;
	if (ctrl && !alt) {
		if (vk >= 'A' && vk <= 'Z') { out[0] = (WCHAR)(vk - 'A' + 1); return 1; }
		uint32_t c = map.ch[code][shift ? RXK_SHIFT : 0] & ~RXK_DEAD;
		if (!shift && c == '[') out[0] = 0x1b; else if (!shift && c == '\\') out[0] = 0x1c; else if (!shift && c == ']') out[0] = 0x1d;
		else if (shift && c == '^') out[0] = 0x1e; else if (shift && c == '_') out[0] = 0x1f; else if (shift && c == '@') out[0] = 0; else return 0;
		return 1;
	}
	unsigned v = (shift ? RXK_SHIFT : 0) | (ctrl && alt ? RXK_ALTGR : 0) | (keys[VK_CAPITAL] & 1 ? RXK_CAPS : 0) | (keys[VK_NUMLOCK] & 1 ? RXK_NUM : 0);
	uint32_t c = map.ch[code][v];
	if (!c) return 0;
	if (c & RXK_DEAD) {
		c &= ~RXK_DEAD;
		if (*dead) {
			/* the same accent twice, or another: both as they are */
			out[0] = (WCHAR)*dead;
			if (max > 1) out[1] = (WCHAR)c;
			*dead = 0;
			return 2;
		}
		*dead = c;
		out[0] = (WCHAR)c;
		return -1;
	}
	if (*dead) {
		uint32_t d = *dead;
		*dead = 0;
		WCHAR a = c < 0x10000 ? accent(d, (WCHAR)c) : 0;
		if (a) { out[0] = a; return 1; }
		out[0] = (WCHAR)d;
		return max > 1 ? 1 + put32(c, out + 1, max - 1) : 1;
	}
	return put32(c, out, max);
}

/* ---- what programs ask -------------------------------------------------------------------------------------------------------- */

EXPORT WINBOOL WINAPI TranslateMessage(const MSG *m)
{
	if (m->message != WM_KEYDOWN && m->message != WM_SYSKEYDOWN) return m->message == WM_KEYUP || m->message == WM_SYSKEYUP;
	struct queue *q = queue_get();
	BOOL sys = m->message == WM_SYSKEYDOWN;
	WCHAR t[8];
	if (m->wParam == VK_PROCESSKEY) return TRUE;
	int n = text_of_key((UINT)m->wParam, HIWORD(m->lParam) & 0xff, q->in->keys, t, COUNT(t), &q->dead);
	if (n < 0) queue_post(q, m->hwnd, sys ? WM_SYSDEADCHAR : WM_DEADCHAR, t[0], m->lParam);
	for (int i = 0; i < n; i++) queue_post(q, m->hwnd, sys ? WM_SYSCHAR : WM_CHAR, t[i], m->lParam);
	return TRUE;
}
EXPORT WINBOOL WINAPI TranslateMessageEx(const MSG *m, UINT f) { UNUSED(f); return TranslateMessage(m); }

EXPORT int WINAPI ToUnicodeEx(UINT vk, UINT scan, const BYTE *keys, LPWSTR out, int max, UINT f, HKL l)
{
	struct queue *q = queue_get();
	UNUSED(l);
	if (scan & 0x8000 || !keys || !out) return 0;
	uint32_t d = q->dead;
	int n = text_of_key(vk, scan, keys, out, max, f & 4 ? &d : &q->dead);
	if (n > 0 && n < max) out[n] = 0;
	return n;
}
EXPORT int WINAPI ToUnicode(UINT vk, UINT scan, const BYTE *keys, LPWSTR out, int max, UINT f) { return ToUnicodeEx(vk, scan, keys, out, max, f, NULL); }
EXPORT int WINAPI ToAsciiEx(UINT vk, UINT scan, const BYTE *keys, LPWORD out, UINT f, HKL l)
{
	WCHAR w[4];
	char a[8] = { 0 };
	int n = ToUnicodeEx(vk, scan, keys, w, 2, f, l);
	if (!n) return 0;
	int k = WideCharToMultiByte(CP_ACP, 0, w, n < 0 ? 1 : n, a, 2, NULL, NULL);
	*out = (WORD)((BYTE)a[0] | (BYTE)a[1] << 8);
	return n < 0 ? -1 : k;
}
EXPORT int WINAPI ToAscii(UINT vk, UINT scan, const BYTE *keys, LPWORD out, UINT f) { return ToAsciiEx(vk, scan, keys, out, f, NULL); }

EXPORT SHORT WINAPI GetKeyState(int vk)
{
	struct queue *q = queue_get();
	BYTE v = vk >= 0 && vk < 256 ? q->in->keys[vk] : 0;
	return (SHORT)((v & 0x80 ? 0xff80 : 0) | (v & 1));
}
EXPORT WINBOOL WINAPI GetKeyboardState(PBYTE o)
{
	struct queue *q = queue_get();
	if (!o) return fail(ERROR_NOACCESS);
	memcpy(o, q->in->keys, 256);
	return TRUE;
}
EXPORT WINBOOL WINAPI SetKeyboardState(LPBYTE v) { struct queue *q = queue_get(); if (!v) return FALSE; memcpy(q->in->keys, v, 256); return TRUE; }

EXPORT UINT WINAPI MapVirtualKeyExW(UINT v, UINT how, HKL l)
{
	UNUSED(l);
	if (!drv) desk_open();
	switch (how) {
	case MAPVK_VK_TO_VSC: case MAPVK_VK_TO_VSC_EX: {
		int c = code_of_vk(v);
		if (v == VK_PAUSE && how == MAPVK_VK_TO_VSC) return 0x45;
		return !c ? 0 : how == MAPVK_VK_TO_VSC ? keytab[c].scan & 0xff : keytab[c].scan & 0x100 ? 0xe000 | (keytab[c].scan & 0xff) : keytab[c].scan;
	}
	case MAPVK_VSC_TO_VK: case MAPVK_VSC_TO_VK_EX: {
		UINT vk = vk_of_scan(v & 0xff, (v & 0xff00) == 0xe000 || (v & 0xff00) == 0x100);
		if ((v & 0xff) == 0x45 && !(v & 0xff00)) vk = VK_NUMLOCK;
		if (how == MAPVK_VSC_TO_VK) vk = vk == VK_LSHIFT || vk == VK_RSHIFT ? VK_SHIFT : vk == VK_LCONTROL || vk == VK_RCONTROL ? VK_CONTROL : vk == VK_LMENU || vk == VK_RMENU ? VK_MENU : vk;
		return vk;
	}
	case MAPVK_VK_TO_CHAR: {
		if (v >= 'A' && v <= 'Z') return v;
		if (v >= VK_NUMPAD0 && v <= VK_NUMPAD9) return '0' + v - VK_NUMPAD0;
		BYTE none[256] = { 0 };
		WCHAR t[4];
		uint32_t d = 0;
		int n = text_of_key(v, 0, none, t, 4, &d);
		return n < 0 ? 0x80000000u | t[0] : n > 0 ? t[0] : 0;
	}
	}
	return 0;
}
EXPORT UINT WINAPI MapVirtualKeyExA(UINT v, UINT how, HKL l) { return MapVirtualKeyExW(v, how, l); }
EXPORT UINT WINAPI MapVirtualKeyW(UINT v, UINT how) { return MapVirtualKeyExW(v, how, NULL); }
EXPORT UINT WINAPI MapVirtualKeyA(UINT v, UINT how) { return MapVirtualKeyExW(v, how, NULL); }

EXPORT SHORT WINAPI VkKeyScanExW(WCHAR c, HKL l)
{
	UNUSED(l);
	if (!drv) desk_open();
	if (c == '\r') return VK_RETURN;
	if (c == '\t') return VK_TAB;
	if (c == '\b') return VK_BACK;
	if (c == 0x1b) return VK_ESCAPE;
	if (c == ' ') return VK_SPACE;
	static const BYTE try[4] = { 0, RXK_SHIFT, RXK_ALTGR, RXK_ALTGR | RXK_SHIFT };
	for (int i = 0; i < 4; i++) for (int k = 2; k < 96; k++) if (map.ch[k][try[i]] == c && (k < 71 || k > 83)) return (SHORT)(vkof[k] | (try[i] & RXK_SHIFT ? 0x100 : 0) | (try[i] & RXK_ALTGR ? 0x600 : 0));
	if (c && c < 27) return (SHORT)(0x200 | (c + 'A' - 1));
	return -1;
}
EXPORT SHORT WINAPI VkKeyScanW(WCHAR c) { return VkKeyScanExW(c, NULL); }
EXPORT SHORT WINAPI VkKeyScanExA(CHAR c, HKL l) { WCHAR w = 0; MultiByteToWideChar(CP_ACP, 0, &c, 1, &w, 1); return VkKeyScanExW(w, l); }
EXPORT SHORT WINAPI VkKeyScanA(CHAR c) { return VkKeyScanExA(c, NULL); }
EXPORT DWORD WINAPI OemKeyScan(WORD c)
{
	char b = (char)c;
	WCHAR w = 0;
	MultiByteToWideChar(CP_OEMCP, 0, &b, 1, &w, 1);
	SHORT v = VkKeyScanW(w);
	return v == -1 ? 0xffffffff : MAKELONG(MapVirtualKeyW(LOBYTE(v), MAPVK_VK_TO_VSC), HIBYTE(v));
}

static const struct { WORD scan; const WCHAR *name; } keynames[] = {
	{ 0x01, L"Esc" }, { 0x0e, L"Backspace" }, { 0x0f, L"Tab" }, { 0x1c, L"Enter" }, { 0x1d, L"Ctrl" }, { 0x2a, L"Shift" }, { 0x36, L"Right Shift" }, { 0x37, L"Num *" }, { 0x38, L"Alt" }, { 0x39, L"Space" },
	{ 0x3a, L"Caps Lock" }, { 0x3b, L"F1" }, { 0x3c, L"F2" }, { 0x3d, L"F3" }, { 0x3e, L"F4" }, { 0x3f, L"F5" }, { 0x40, L"F6" }, { 0x41, L"F7" }, { 0x42, L"F8" }, { 0x43, L"F9" }, { 0x44, L"F10" },
	{ 0x45, L"Pause" }, { 0x46, L"Scroll Lock" }, { 0x47, L"Num 7" }, { 0x48, L"Num 8" }, { 0x49, L"Num 9" }, { 0x4a, L"Num -" }, { 0x4b, L"Num 4" }, { 0x4c, L"Num 5" }, { 0x4d, L"Num 6" }, { 0x4e, L"Num +" },
	{ 0x4f, L"Num 1" }, { 0x50, L"Num 2" }, { 0x51, L"Num 3" }, { 0x52, L"Num 0" }, { 0x53, L"Num Del" }, { 0x57, L"F11" }, { 0x58, L"F12" }, { 0x11c, L"Num Enter" }, { 0x11d, L"Right Ctrl" }, { 0x135, L"Num /" },
	{ 0x137, L"Prnt Scrn" }, { 0x138, L"Right Alt" }, { 0x145, L"Num Lock" }, { 0x146, L"Break" }, { 0x147, L"Home" }, { 0x148, L"Up" }, { 0x149, L"Page Up" }, { 0x14b, L"Left" }, { 0x14d, L"Right" },
	{ 0x14f, L"End" }, { 0x150, L"Down" }, { 0x151, L"Page Down" }, { 0x152, L"Insert" }, { 0x153, L"Delete" }, { 0x15b, L"Left Windows" }, { 0x15c, L"Right Windows" }, { 0x15d, L"Application" },
};
EXPORT int WINAPI GetKeyNameTextW(LONG lp, LPWSTR out, int max)
{
	WORD s = (WORD)((lp >> 16 & 0xff) | (lp >> 24 & 1) << 8);
	if (max <= 0) return 0;
	out[0] = 0;
	if (lp & 1 << 25) { if (s == 0x36) s = 0x2a; s = s == 0x11d ? 0x1d : s == 0x138 ? 0x38 : s; }    /* left and right are the same */
	for (int i = 0; i < COUNT(keynames); i++) if (keynames[i].scan == s) { wcs_copy(out, keynames[i].name, max); return (int)wcslen(out); }
	int c = code_of_scan(s & 0xff, s >> 8);
	uint32_t ch = c ? map.ch[c][RXK_SHIFT] && map.ch[c][0] >= 'a' ? map.ch[c][RXK_SHIFT] : map.ch[c][0] : 0;
	if (!(ch & ~RXK_DEAD) || max < 2) return 0;
	out[put32(ch & ~RXK_DEAD, out, max - 1)] = 0;
	return (int)wcslen(out);
}
EXPORT int WINAPI GetKeyNameTextA(LONG lp, LPSTR out, int max)
{
	WCHAR w[64];
	if (max <= 0 || !GetKeyNameTextW(lp, w, COUNT(w))) { if (max > 0) out[0] = 0; return 0; }
	int n = WideCharToMultiByte(CP_ACP, 0, w, -1, out, max, NULL, NULL);
	return n ? n - 1 : 0;
}

/* ---- layouts by handle ------------------------------------------------------------------------------------------------------------ */

EXPORT HKL WINAPI GetKeyboardLayout(DWORD tid) { UNUSED(tid); if (!drv) desk_open(); return layout_handle(); }
EXPORT int WINAPI GetKeyboardLayoutList(int n, HKL *o) { if (!drv) desk_open(); if (n > 0 && o) o[0] = layout_handle(); return 1; }
EXPORT WINBOOL WINAPI GetKeyboardLayoutNameW(LPWSTR o)
{
	static const WCHAR hex[] = L"0123456789ABCDEF";
	if (!drv) desk_open();
	for (int i = 0; i < 8; i++) o[i] = i < 4 ? '0' : hex[lang >> (4 * (7 - i)) & 15];
	o[8] = 0;
	return TRUE;
}
EXPORT WINBOOL WINAPI GetKeyboardLayoutNameA(LPSTR o) { WCHAR w[KL_NAMELENGTH]; GetKeyboardLayoutNameW(w); for (int i = 0; i < 9; i++) o[i] = (char)w[i]; return TRUE; }
EXPORT HKL WINAPI ActivateKeyboardLayout(HKL l, UINT f) { UNUSED(l); UNUSED(f); return GetKeyboardLayout(0); }
EXPORT HKL WINAPI LoadKeyboardLayoutW(LPCWSTR s, UINT f)
{
	unsigned v = 0;
	UNUSED(f);
	for (int i = 0; s && i < 8 && s[i]; i++) { WCHAR c = s[i] | 32; v = v << 4 | (unsigned)(c >= 'a' ? c - 'a' + 10 : c - '0'); }
	return v ? (HKL)(ULONG_PTR)MAKELONG(v, v) : NULL;
}
EXPORT HKL WINAPI LoadKeyboardLayoutA(LPCSTR s, UINT f) { AUTOFREE WCHAR *w = s ? wide_of(CP_ACP, s, -1) : NULL; return LoadKeyboardLayoutW(w, f); }
EXPORT WINBOOL WINAPI UnloadKeyboardLayout(HKL l) { UNUSED(l); return TRUE; }
EXPORT UINT WINAPI GetKBCodePage(void) { return GetOEMCP(); }
EXPORT int WINAPI GetKeyboardType(int k) { return k == 0 ? 4 : k == 2 ? 12 : 0; }
