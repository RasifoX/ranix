/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The console keyboard's translation, as Linux's drivers/tty/vt/keyboard.c
 * does it, so loadkeys, dumpkeys, kbd_mode, Xorg and the games that read the
 * keyboard through the tty (fbDOOM, SDL's console backend) see what they see
 * on Linux:
 *
 *  - the mode (KDGKBMODE/KDSKBMODE): K_UNICODE at boot (Linux with
 *    vt.default_utf8=1), K_XLATE, K_MEDIUMRAW (keycodes, 0x80 on release,
 *    three bytes for a keycode above 127), K_RAW (the PC scancode bytes, E0/E1
 *    prefixes included), K_OFF (nothing reaches the tty; evdev still has it);
 *  - 256 keymaps of 256 keysyms, picked by the shift state (KDGKBENT/KDSKBENT),
 *    stored as Linux stores them (U(v) = v ^ 0xf000: a value below 0xf000 is a
 *    Unicode character, one above it a KT_* type and its value);
 *  - the function-key strings (KDGKBSENT/KDSKBSENT), the accent table for dead
 *    keys (KDGKBDIACR[UC]/KDSKBDIACR[UC]), the meta mode (KDGKBMETA/KDSKBMETA)
 *    and the lock flags (KDGKBLED/KDSKBLED, KDGETLED).
 *
 * What is not taken from the keymap: the modifiers and locks themselves (the
 * driver tracks Shift, Ctrl, Alt, AltGr, CapsLock, NumLock and ScrollLock by
 * key, so a keymap that moves Control onto CapsLock does not move it), the
 * keypad block, the arrows and the E0 editing keys (their strings are the
 * function strings below, so KDSKBSENT changes them), and Ranix's own
 * desktop chords (Super, Alt+Tab, Alt+F4, Ctrl+Shift+C/V, Print Screen).
 *
 * One deliberate difference: CapsLock also shifts a Unicode letter whose
 * shifted entry is a letter (Linux applies it to KT_LETTER only, so on a
 * Turkish map g-breve, s-cedilla and dotless i ignored CapsLock).
 *
 * A grabbing mode (K_RAW, K_MEDIUMRAW, K_OFF) is given back when the process
 * that set it exits: Linux leaves a crashed game's keyboard dead until
 * someone types kbd_mode -u blind; KDSETMODE already behaved so here. */
#include <kernel/tty/keyboard.h>
#include <kernel/tty/tty_core.h>
#include <kernel/tty/fb_tty.h>
#include <kernel/input.h>
#include <kernel/sync.h>
#include <kernel/proc.h>
#include <kernel/hal.h>
#include <kernel/errno.h>
#include <kernel/capabilities.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>

#define NR_KEYS         256
#define MAX_NR_KEYMAPS  256
#define MAX_NR_FUNC     256
#define MAX_DIACR       256
#define NR_TYPES        15

#define KDGKBTYPE    0x4B33
#define KDGETLED     0x4B31
#define KDGKBMODE    0x4B44
#define KDSKBMODE    0x4B45
#define KDGKBENT     0x4B46
#define KDSKBENT     0x4B47
#define KDGKBSENT    0x4B48
#define KDSKBSENT    0x4B49
#define KDGKBDIACR   0x4B4A
#define KDSKBDIACR   0x4B4B
#define KDGKBMETA    0x4B62
#define KDSKBMETA    0x4B63
#define KDGKBLED     0x4B64
#define KDSKBLED     0x4B65
#define KDGKBDIACRUC 0x4BFA
#define KDSKBDIACRUC 0x4BFB
#define KB_101       0x02
#define K_METABIT    0x03
#define K_ESCPREFIX  0x04

#define K_SAK        K(KT_SPEC, 15)
#define K_ALLOCATED  K(KT_SPEC, 126)
#define K_NOSUCHMAP  K(KT_SPEC, 127)

/* the largest value KDSKBENT takes per type: measured on Linux 5.15 */
static const uint8_t max_vals[NR_TYPES] = {
	255, 255, 19, 19, 26, 255, 3, 8, 255, 25, 8, 255, 8, 255, 10,
};

static spinlock_t kbd_lock = SPINLOCK_INIT;
static uint16_t *key_maps[MAX_NR_KEYMAPS];
/* the built-in maps live here (keymaps.c fills them); a map KDSKBENT
 * creates is allocated (K_ALLOCATED at [0]) */
static uint16_t builtin_maps[KEYMAPS_NBUILTIN][NR_KEYS];

/* Each VT has its own mode, as Linux's kbd_struct: X's VT is K_OFF while the
 * text VT beside it translates. Keys go by the front VT's (kbd_mode). */
static int kbd_modes[FB_TTY_VTS + 1] = { [0 ... FB_TTY_VTS] = K_UNICODE };
#define kbd_mode (kbd_modes[fb_tty_active()])
static int meta_mode = K_ESCPREFIX;
static pid_t mode_owner[FB_TTY_VTS + 1];   /* set a grabbing mode; 0 none */
static int mode_before[FB_TTY_VTS + 1];    /* what it was before that */

/* the VT an ioctl is about: the file's, or the front one for tty0 and console */
static int kvt(int vt) { return vt >= 1 && vt <= FB_TTY_VTS ? vt : fb_tty_active(); }
static unsigned cur_shift;        /* the driver's modifiers (KG_* bits) */
static uint8_t default_leds;      /* KDSKBLED's high nibble */

/* ---- function-key strings ----
 * F1-F12 as this console has always sent them (xterm's), the editing keys as
 * the E0 block sends them, the rest Linux's defaults. */
static const char *const func_default[] = {
	"\033OP", "\033OQ", "\033OR", "\033OS", "\033[15~", "\033[17~", "\033[18~",
	"\033[19~", "\033[20~", "\033[21~", "\033[23~", "\033[24~", "\033[25~",
	"\033[26~", "\033[28~", "\033[29~", "\033[31~", "\033[32~", "\033[33~",
	"\033[34~", "\033[H", "\033[2~", "\033[3~", "\033[F", "\033[5~", "\033[6~",
	"\033[M", NULL, NULL, "\033[P",
};
#define NFUNC_DEFAULT (int)(sizeof(func_default) / sizeof(func_default[0]))
static const char *func_table[MAX_NR_FUNC];
static uint8_t func_owned[MAX_NR_FUNC / 8];   /* kmalloc'd by KDSKBSENT */

struct kbdiacruc { uint32_t diacr, base, result; };
static struct kbdiacruc accent_table[MAX_DIACR];
static unsigned accent_n;
static uint32_t diacr;            /* a dead key waits for its letter; 0 none */

/* Linux's ret_diacr: the dead keys' accents, as KT_DEAD numbers them */
static const uint32_t dead_chars[] = { '`', '\'', '^', '~', '"', ',' };

int vt_kbd_mode(void) { return kbd_mode; }
int vt_kbd_translating(void) { return kbd_mode == K_XLATE || kbd_mode == K_UNICODE; }
unsigned vt_kbd_shift_state(void) { return cur_shift; }
void vt_kbd_set_shift(unsigned shift) { cur_shift = shift; }

/* Without a keyboard driver keeping them (no i8042 on this machine type) */
static uint8_t lockflags_soft;
__attribute__((weak)) uint8_t input_kbd_lockflags(void) { return lockflags_soft; }
__attribute__((weak)) void input_kbd_set_lockflags(uint8_t f) { lockflags_soft = f & 7; }

void vt_kbd_load_builtin(int which)
{
	uint16_t *gone[MAX_NR_KEYMAPS];
	int ngone = 0;
	uint64_t f = spin_lock_irq(&kbd_lock);
	keymaps_build(which == KEYMAP_TR, builtin_maps);
	for (int s = 0; s < MAX_NR_KEYMAPS; s++) {
		if (key_maps[s] && key_maps[s][0] == U(K_ALLOCATED)) gone[ngone++] = key_maps[s];
		key_maps[s] = NULL;
	}
	for (unsigned j = 0; j < KEYMAPS_NBUILTIN; j++) key_maps[keymaps_builtin_ids[j]] = builtin_maps[j];
	input_keymap = which;
	spin_unlock_irq(&kbd_lock, f);
	for (int i = 0; i < ngone; i++) kfree(gone[i]);
}

void vt_kbd_init(void)
{
	for (int i = 0; i < NFUNC_DEFAULT; i++) func_table[i] = func_default[i];
	vt_kbd_load_builtin(input_keymap);
}

/* ---- what the tty reads ---- */
static void put_utf8(uint32_t c)
{
	char b[5];
	if (c < 0x80) { b[0] = (char)c; b[1] = 0; }
	else if (c < 0x800) { b[0] = (char)(0xC0 | c >> 6); b[1] = (char)(0x80 | (c & 0x3F)); b[2] = 0; }
	else { b[0] = (char)(0xE0 | c >> 12); b[1] = (char)(0x80 | (c >> 6 & 0x3F));
	       b[2] = (char)(0x80 | (c & 0x3F)); b[3] = 0; }
	if (c == 0) { tty_input_char(0); return; }
	tty_input_str(b);
}

static void put_char(uint32_t c)   /* in the mode's encoding */
{
	if (kbd_mode == K_UNICODE) put_utf8(c);
	else if (c <= 0xff) tty_input_char((char)c);   /* K_XLATE: Latin-1 or nothing */
}

/* Linux's handle_diacr: the dead key's accent with this character */
static uint32_t compose(uint32_t ch)
{
	uint32_t d = diacr;
	diacr = 0;
	for (unsigned i = 0; i < accent_n; i++)
		if (accent_table[i].diacr == d && accent_table[i].base == ch) return accent_table[i].result;
	if (ch == ' ' || ch == d) return d;
	put_char(d);
	return ch;
}

static void put_typed(uint32_t c)
{
	if (diacr) c = compose(c);
	put_char(c);
}

static void put_str(const char *s)
{
	if (s && *s) tty_input_str(s);
}

void vt_kbd_func(int fn)
{
	char b[64];
	uint64_t f = spin_lock_irq(&kbd_lock);
	const char *s = fn >= 0 && fn < MAX_NR_FUNC ? func_table[fn] : NULL;
	size_t n = 0;
	if (s) { while (s[n] && n < sizeof(b) - 1) { b[n] = s[n]; n++; } }
	b[n] = 0;
	spin_unlock_irq(&kbd_lock, f);
	put_str(b);
}

void vt_kbd_rawbyte(uint8_t sc)
{
	if (kbd_mode == K_RAW) tty_input_raw(sc);
}

void vt_kbd_keycode(uint16_t code, int down)
{
	if (kbd_mode != K_MEDIUMRAW) return;
	uint8_t up = down ? 0 : 0x80;
	if (code < 128) { tty_input_raw((uint8_t)(code | up)); return; }
	tty_input_raw(up);                                 /* as Linux: 0, then 14 bits */
	tty_input_raw((uint8_t)((code >> 7) | 0x80));
	tty_input_raw((uint8_t)(code | 0x80));
}

static int unicode_letter(uint32_t c)
{
	return (c >= 0xC0 && c <= 0x24F && c != 0xD7 && c != 0xF7) || (c >= 0x370 && c <= 0x52F);
}

void vt_kbd_key(uint8_t keycode, unsigned shift, int caps)
{
	if (!vt_kbd_translating()) return;
	uint64_t f = spin_lock_irq(&kbd_lock);
	uint16_t *map = key_maps[shift & 0xff];
	if (!map) { spin_unlock_irq(&kbd_lock, f); return; }
	uint16_t ks = map[keycode];
	uint16_t *other = key_maps[(shift ^ (1u << KG_SHIFT)) & 0xff];
	uint16_t shifted = other ? other[keycode] : U(K_HOLE);
	spin_unlock_irq(&kbd_lock, f);

	if (ks < 0xf000) {                                /* a Unicode character */
		if (caps && (shifted < 0xf000 ? unicode_letter(shifted) && unicode_letter(ks)
		                              : KTYP(U(shifted)) == KT_LETTER))
			ks = shifted;
		if (ks < 0xf000) { put_typed(ks); return; }
		put_typed(KVAL(U(ks)));
		return;
	}
	int type = KTYP(U(ks)), val = KVAL(U(ks));
	if (type == KT_LETTER) {
		type = KT_LATIN;
		if (caps && other) {
			if (shifted < 0xf000) { put_typed(shifted); return; }
			val = KVAL(U(shifted));
		}
	}
	switch (type) {
	case KT_LATIN:
		put_typed((uint32_t)val);
		break;
	case KT_FN:
		vt_kbd_func(val);
		break;
	case KT_SPEC:
		/* Enter: the console has always delivered '\n' (no ICRNL step here) */
		if (val == KVAL(K_ENTER)) {
			if (diacr) { put_char(diacr); diacr = 0; }
			tty_input_char('\n');
		}
		break;
	case KT_PAD: {
		static const char pad_chars[] = "0123456789+-*/\n,.?()#";
		if (val < (int)sizeof(pad_chars) - 1) tty_input_char(pad_chars[val]);
		break;
	}
	case KT_DEAD:
		if (val < (int)(sizeof(dead_chars) / sizeof(dead_chars[0])))
			diacr = diacr ? compose(dead_chars[val]) : dead_chars[val];
		break;
	case KT_DEAD2:
		diacr = diacr ? compose((uint32_t)val) : (uint32_t)val;
		break;
	case KT_CUR: {
		static const char cur[] = "BDCA";
		char s[4] = { '\033', '[', cur[val & 3], 0 };
		tty_input_str(s);
		break;
	}
	case KT_META:
		if (meta_mode == K_ESCPREFIX) { tty_input_char('\033'); tty_input_char((char)val); }
		else tty_input_char((char)(val | 0x80));
		break;
	case KT_CONS:
		/* Alt+F1..F6: that VT in front (not over a program's graphics) */
		vt_switch(val + 1);
		break;
	/* KT_SHIFT, KT_LOCK, KT_SLOCK: the driver keeps the modifiers.
	 * KT_ASCII, KT_BRL: not done. */
	default:
		break;
	}
}

/* ---- ioctls ---- */
struct kbentry { uint8_t kb_table, kb_index; uint16_t kb_value; };

static int kd_skbent(const struct kbentry *e, int perm)
{
	unsigned s = e->kb_table, i = e->kb_index;
	uint16_t v = e->kb_value;
	if (!perm) return -EPERM;
	if (!i && v == K_NOSUCHMAP) {                     /* drop map s */
		uint16_t *gone = NULL;
		uint64_t f = spin_lock_irq(&kbd_lock);
		if (s && key_maps[s]) {
			if (key_maps[s][0] == U(K_ALLOCATED)) gone = key_maps[s];
			key_maps[s] = NULL;
		}
		spin_unlock_irq(&kbd_lock, f);
		if (gone) kfree(gone);
		return 0;
	}
	if (KTYP(v) < NR_TYPES) {
		if (KVAL(v) > max_vals[KTYP(v)]) return -EINVAL;
	} else if (kbd_mode != K_UNICODE) {
		return -EINVAL;
	}
	if (!i) return 0;                                 /* entry 0 only checks the value */
	if (v == K_SAK && !capable_task(task_current(), CAP_SYS_ADMIN)) return -EPERM;
	uint16_t *fresh = kmalloc(NR_KEYS * sizeof(uint16_t));
	if (!fresh) return -ENOMEM;
	uint64_t f = spin_lock_irq(&kbd_lock);
	uint16_t *map = key_maps[s];
	if (!map) {
		map = key_maps[s] = fresh;
		fresh = NULL;
		map[0] = U(K_ALLOCATED);
		for (int j = 1; j < NR_KEYS; j++) map[j] = U(K_HOLE);
	}
	uint16_t ov = U(map[i]);
	int r = 0;
	if (ov == K_SAK && v != K_SAK && !capable_task(task_current(), CAP_SYS_ADMIN)) r = -EPERM;
	else map[i] = U(v);
	spin_unlock_irq(&kbd_lock, f);
	if (fresh) kfree(fresh);
	return r;
}

static int kd_skbsent(uint8_t fn, const char *user, int perm)
{
	if (!perm) return -EPERM;
	char *s = kmalloc(512);
	if (!s) return -ENOMEM;
	size_t n = 0;
	for (; n < 512; n++) {
		if (copy_from_user(s + n, user + n, 1)) { kfree(s); return -EFAULT; }
		if (!s[n]) break;
	}
	if (n == 512) { kfree(s); return -EINVAL; }
	char *old = NULL;
	uint64_t f = spin_lock_irq(&kbd_lock);
	if (func_owned[fn / 8] & (1 << (fn % 8))) old = (char *)func_table[fn];
	func_table[fn] = s;
	func_owned[fn / 8] |= (uint8_t)(1 << (fn % 8));
	spin_unlock_irq(&kbd_lock, f);
	if (old) kfree(old);
	return 0;
}

__attribute__((noinline)) static int kd_diacr_get(uint64_t arg, int uc)
{
	uint32_t n = accent_n;
	if (uc) {
		if (copy_to_user((void *)(uintptr_t)arg, &n, 4)) return -EFAULT;
		if (n && copy_to_user((uint8_t *)(uintptr_t)arg + 4, accent_table, n * sizeof(accent_table[0])))
			return -EFAULT;
		return 0;
	}
	/* struct kbdiacrs: count, then {diacr, base, result} bytes; Latin-1 only */
	uint8_t out[MAX_DIACR * 3];
	uint32_t k = 0;
	for (uint32_t i = 0; i < n; i++) {
		struct kbdiacruc *a = &accent_table[i];
		if (a->diacr > 0xff || a->base > 0xff || a->result > 0xff) continue;
		out[k * 3] = (uint8_t)a->diacr; out[k * 3 + 1] = (uint8_t)a->base; out[k * 3 + 2] = (uint8_t)a->result;
		k++;
	}
	if (copy_to_user((void *)(uintptr_t)arg, &k, 4)) return -EFAULT;
	return copy_to_user((uint8_t *)(uintptr_t)arg + 4, out, k * 3) ? -EFAULT : 0;
}

__attribute__((noinline)) static int kd_diacr_set(uint64_t arg, int uc, int perm)
{
	if (!perm) return -EPERM;
	uint32_t n;
	if (copy_from_user(&n, (void *)(uintptr_t)arg, 4)) return -EFAULT;
	if (n > MAX_DIACR) return -EINVAL;
	struct kbdiacruc *tmp = kmalloc(MAX_DIACR * sizeof(*tmp));
	if (!tmp) return -ENOMEM;
	int r = 0;
	if (uc) {
		if (n && copy_from_user(tmp, (uint8_t *)(uintptr_t)arg + 4, n * sizeof(tmp[0]))) r = -EFAULT;
	} else {
		uint8_t in[MAX_DIACR * 3];
		if (n && copy_from_user(in, (uint8_t *)(uintptr_t)arg + 4, n * 3)) r = -EFAULT;
		for (uint32_t i = 0; !r && i < n; i++) {
			tmp[i].diacr = in[i * 3]; tmp[i].base = in[i * 3 + 1]; tmp[i].result = in[i * 3 + 2];
		}
	}
	if (!r) {
		uint64_t f = spin_lock_irq(&kbd_lock);
		memcpy(accent_table, tmp, n * sizeof(tmp[0]));
		accent_n = n;
		spin_unlock_irq(&kbd_lock, f);
	}
	kfree(tmp);
	return r;
}

static int put_int(uint64_t arg, int v)
{
	return copy_to_user((void *)(uintptr_t)arg, &v, sizeof v) ? -EFAULT : 0;
}

static int put_byte(uint64_t arg, uint8_t v)
{
	return copy_to_user((void *)(uintptr_t)arg, &v, 1) ? -EFAULT : 0;
}

int vt_kbd_ioctl(int vt, uint32_t cmd, uint64_t arg, int perm, int *ret)
{
	int v = kvt(vt);
	int tty_cfg = capable_task(task_current(), CAP_SYS_TTY_CONFIG);
	switch (cmd) {
	case KDGKBTYPE:
		*ret = put_byte(arg, KB_101);
		return 1;
	case KDGKBMODE:
		*ret = put_int(arg, kbd_modes[v]);
		return 1;
	case KDSKBMODE: {
		if (!perm) { *ret = -EPERM; return 1; }
		if (arg != K_RAW && arg != K_XLATE && arg != K_MEDIUMRAW && arg != K_UNICODE && arg != K_OFF) {
			*ret = -EINVAL;
			return 1;
		}
		int grab = arg == K_RAW || arg == K_MEDIUMRAW || arg == K_OFF;
		uint64_t f = spin_lock_irq(&kbd_lock);
		if (grab && (kbd_modes[v] == K_XLATE || kbd_modes[v] == K_UNICODE)) {
			mode_before[v] = kbd_modes[v];
			mode_owner[v] = (pid_t)task_current()->pid;
		} else if (!grab) {
			mode_owner[v] = 0;
		}
		kbd_modes[v] = (int)arg;
		diacr = 0;
		spin_unlock_irq(&kbd_lock, f);
		tty_vt_flush_input(v);   /* as Linux, typed input from before the change is gone */
		*ret = 0;
		return 1;
	}
	case KDGKBMETA:
		*ret = put_int(arg, meta_mode);
		return 1;
	case KDSKBMETA:
		if (!perm) *ret = -EPERM;
		else if (arg != K_METABIT && arg != K_ESCPREFIX) *ret = -EINVAL;
		else { meta_mode = (int)arg; *ret = 0; }
		return 1;
	case KDGKBENT: {
		struct kbentry e;
		if (copy_from_user(&e, (void *)(uintptr_t)arg, sizeof e)) { *ret = -EFAULT; return 1; }
		uint64_t f = spin_lock_irq(&kbd_lock);
		uint16_t *map = key_maps[e.kb_table];
		if (map) {
			e.kb_value = U(map[e.kb_index]);
			if (kbd_mode != K_UNICODE && KTYP(e.kb_value) >= NR_TYPES) e.kb_value = K_HOLE;
		} else {
			e.kb_value = e.kb_index ? K_HOLE : K_NOSUCHMAP;
		}
		spin_unlock_irq(&kbd_lock, f);
		*ret = copy_to_user((void *)(uintptr_t)arg, &e, sizeof e) ? -EFAULT : 0;
		return 1;
	}
	case KDSKBENT: {
		struct kbentry e;
		if (copy_from_user(&e, (void *)(uintptr_t)arg, sizeof e)) { *ret = -EFAULT; return 1; }
		*ret = kd_skbent(&e, perm && tty_cfg);
		return 1;
	}
	case KDGKBSENT: {
		uint8_t fn;
		if (copy_from_user(&fn, (void *)(uintptr_t)arg, 1)) { *ret = -EFAULT; return 1; }
		char b[512];
		uint64_t f = spin_lock_irq(&kbd_lock);
		const char *s = func_table[fn] ? func_table[fn] : "";
		size_t n = 0;
		while (s[n] && n < sizeof(b) - 1) { b[n] = s[n]; n++; }
		b[n] = 0;
		spin_unlock_irq(&kbd_lock, f);
		*ret = copy_to_user((uint8_t *)(uintptr_t)arg + 1, b, n + 1) ? -EFAULT : 0;
		return 1;
	}
	case KDSKBSENT: {
		uint8_t fn;
		if (copy_from_user(&fn, (void *)(uintptr_t)arg, 1)) { *ret = -EFAULT; return 1; }
		*ret = kd_skbsent(fn, (const char *)(uintptr_t)arg + 1, perm && tty_cfg);
		return 1;
	}
	case KDGKBDIACR: case KDGKBDIACRUC:
		*ret = kd_diacr_get(arg, cmd == KDGKBDIACRUC);
		return 1;
	case KDSKBDIACR: case KDSKBDIACRUC:
		*ret = kd_diacr_set(arg, cmd == KDSKBDIACRUC, perm && tty_cfg);
		return 1;
	case KDGKBLED:
		*ret = put_byte(arg, (uint8_t)(input_kbd_lockflags() | default_leds << 4));
		return 1;
	case KDSKBLED:
		if (!perm) { *ret = -EPERM; return 1; }
		if (arg & ~0x77ull) { *ret = -EINVAL; return 1; }
		default_leds = (uint8_t)(arg >> 4 & 7);
		input_kbd_set_lockflags((uint8_t)(arg & 7));
		*ret = 0;
		return 1;
	case KDGETLED:   /* the lights follow the lock flags (no KDSETLED override) */
		*ret = put_byte(arg, input_kbd_lockflags());
		return 1;
	}
	return 0;
}

void vt_kbd_task_gone(pid_t pid)
{
	int back = 0;
	uint64_t f = spin_lock_irq(&kbd_lock);
	for (int v = 1; v <= FB_TTY_VTS; v++)
		if (mode_owner[v] && mode_owner[v] == pid) {
			kbd_modes[v] = mode_before[v];
			mode_owner[v] = 0;
			back = 1;
		}
	spin_unlock_irq(&kbd_lock, f);
	if (back) tty_flush_input();   /* scancodes nobody will read, not keys for the shell */
}
