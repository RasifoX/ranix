/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The console keyboard's state machine (include/kernel/tty/kbd_model.h),
 * after Linux's drivers/tty/vt/keyboard.c (kbd_keycode, k_shift, k_lock,
 * k_slock) and the Alt+SysRq prefix of drivers/tty/sysrq.c. */
#include <kernel/tty/kbd_model.h>
#ifdef HOST_TEST
#include <string.h>
#else
#include <kernel/lib/string.h>
#endif

#define KG_CAPSSHIFT 8

static int held(const struct kbd_model *m, uint16_t k) { return m->down[k >> 3] >> (k & 7) & 1; }

static void set_held(struct kbd_model *m, uint16_t k, int d)
{
	if (d) m->down[k >> 3] |= (uint8_t)(1u << (k & 7));
	else m->down[k >> 3] &= (uint8_t)~(1u << (k & 7));
}

void kbd_model_reset(struct kbd_model *m)
{
	memset(m, 0, sizeof *m);
}

static uint16_t entry(uint16_t *const *maps, unsigned shift, uint16_t keycode)
{
	const uint16_t *map = maps[shift & 0xff];
	return map ? map[keycode] : U(K_HOLE);
}

/* Linux k_shift: a modifier key counts toward its bit; a repeat does not */
static void shift_key(struct kbd_model *m, unsigned v, int down, int repeat)
{
	if (repeat || v >= KBD_NR_SHIFT) return;
	if (v == KG_CAPSSHIFT) v = KG_SHIFT;
	if (down) m->shift_down[v]++;
	else if (m->shift_down[v]) m->shift_down[v]--;
	if (m->shift_down[v]) m->shift_state |= 1u << v;
	else m->shift_state &= ~(1u << v);
}

/* Alt+SysRq, as drivers/tty/sysrq.c: SysRq pressed under Alt opens it, the
 * keys pressed while it is held are SysRq's; let go unused, it was a plain
 * Print Screen and goes on as one. 1 when the event was taken. */
static int sysrq_key(struct kbd_model *m, uint16_t *const *maps, uint16_t keycode, int down,
                     int repeat, struct kbd_action *a)
{
	unsigned alt = 1u << KG_ALT | 1u << KG_ALTGR;
	if (keycode == KBD_KEY_SYSRQ) {
		if (down && !m->sysrq && (m->shift_state & alt)) { m->sysrq = 1; m->sysrq_used = 0; return 1; }
		if (!m->sysrq) return 0;
		if (down) return 1;                                /* its own repeat */
		m->sysrq = 0;
		if (m->sysrq_used) return 1;
		a->kind = KBD_SYM;                                 /* the press held back */
		a->ks = entry(maps, m->shift_state, keycode);
		a->ks_shift = entry(maps, m->shift_state ^ 1u, keycode);
		a->shift = m->shift_state;
		return 1;
	}
	if (!m->sysrq || !down) return 0;
	uint16_t ks = entry(maps, m->shift_state, keycode);
	if (ks >= 0xf000 && KTYP(U(ks)) == KT_SHIFT) return 0;  /* Alt itself, let go and pressed again */
	if (!repeat) {
		m->sysrq_used = 1;
		a->kind = KBD_SYSRQ;
		a->ks = entry(maps, 0, keycode);                   /* as sysrq_xlate: the plain map */
	}
	return 1;
}

/* The entry a key has under shift. A map the keymap does not have (Ctrl
 * with Super, say) still lets its modifier keys be modifiers: they are
 * looked up in the plain map, as Linux's compute_shiftstate does. */
static uint16_t lookup(uint16_t *const *maps, unsigned shift, uint16_t keycode)
{
	if (maps[shift & 0xff]) return maps[shift & 0xff][keycode];
	uint16_t k0 = entry(maps, 0, keycode);
	return k0 >= 0xf000 && KTYP(U(k0)) == KT_SHIFT ? k0 : U(K_HOLE);
}

/* A modifier key: counted on its press under the bit its entry names, let go
 * by the same bit whatever the maps say by then. Reports a tap. */
static int modifier_key(struct kbd_model *m, uint16_t keycode, uint16_t ks, int down, int repeat,
                        struct kbd_action *a)
{
	if (down) {
		if (repeat) return KBD_NONE;
		m->tap = m->shift_state ? 0 : (uint16_t)(keycode + 1);
		m->mod_of[keycode] = (uint8_t)(KVAL(U(ks)) + 1);
		shift_key(m, KVAL(U(ks)), 1, 0);
		return KBD_NONE;
	}
	shift_key(m, (unsigned)(m->mod_of[keycode] - 1), 0, 0);
	m->mod_of[keycode] = 0;
	if (m->tap == keycode + 1) {
		m->tap = 0;
		if (keymaps_tap_func[keycode]) { a->kind = KBD_TAP; return KBD_TAP; }
	}
	return KBD_NONE;
}

int kbd_model_key(struct kbd_model *m, uint16_t *const *maps, int caps,
                  uint16_t keycode, int down, struct kbd_action *a)
{
	memset(a, 0, sizeof *a);
	a->keycode = keycode;
	if (keycode >= KEYMAPS_NR_KEYS) return KBD_NONE;
	int repeat = down && held(m, keycode);
	if (!down && !held(m, keycode)) return KBD_NONE;   /* a release we never saw pressed */
	set_held(m, keycode, down);
	a->repeat = (uint8_t)repeat;

	unsigned shift_final = (m->shift_state | m->slockstate) ^ m->lockstate;
	uint16_t ks = lookup(maps, shift_final, keycode);
	int type = ks >= 0xf000 ? KTYP(U(ks)) : -1;
	if (m->mod_of[keycode] || (down && type == KT_SHIFT))
		return modifier_key(m, keycode, ks, down, repeat, a);
	if (down) m->tap = 0;

	if (sysrq_key(m, maps, keycode, down, repeat, a)) return a->kind;
	if (!down || ks == U(K_HOLE)) return KBD_NONE;   /* the rest act on presses (and repeats) */
	if (type == KT_LOCK) {
		if (!repeat && KVAL(U(ks)) < KBD_NR_SHIFT) m->lockstate ^= 1u << KVAL(U(ks));
		return KBD_NONE;
	}
	if (type == KT_SLOCK) {
		if (!repeat && KVAL(U(ks)) < KBD_NR_SHIFT) m->slockstate ^= 1u << KVAL(U(ks));
		return KBD_NONE;
	}
	a->ks_shift = lookup(maps, shift_final ^ (1u << KG_SHIFT), keycode);
	if (type == KT_LETTER && caps && a->ks_shift != U(K_HOLE)) ks = a->ks_shift;
	m->slockstate = 0;
	a->kind = KBD_SYM;
	a->ks = ks;
	a->shift = shift_final;
	return KBD_SYM;
}
