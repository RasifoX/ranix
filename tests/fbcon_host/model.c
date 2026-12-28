/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kernel/tty/fb_tty.c run natively, on screens of 32, 24, 16 and 15 bits a
 * pixel and glyphs one to three times their size. Random console output: text,
 * UTF-8, every escape sequence it knows and broken ones, to the VT in front and
 * to others, kernel lines in between, the cursor blinking, VTs switched, the
 * boot screen and programs taking the pixels and giving them back. The drawer
 * takes its steps at random moments. Checked:
 *   - drawn bit by bit, the screen ends up what a repaint from nothing gives,
 *     whatever was in the screen's memory: nothing is read back from there;
 *   - a step writes one row of pixels at most, and only the screen's own bytes;
 *   - while someone else has the pixels, not one of them changes;
 *   - text is on the screen once it is drained, and with nobody to draw it
 *     (sync: early boot, a panic) as soon as its line ends;
 *   - a line that changed nothing else costs its own cells, not the screen. */
#include "kernel/tty/fb_tty.c"

void *host_alloc(unsigned long n);
void  host_free(void *p);
void  host_say(const char *f, ...);
void  host_exit(int rc);

/* ── the kernel around it ── */
volatile uint64_t kernel_ticks;
static int depth, irqs_off;
static long seed;
#define FAIL(...) do { host_say("FAIL (seed %ld): ", seed); host_say(__VA_ARGS__); host_say("\n"); host_exit(1); } while (0)
uint64_t spin_lock_irq(spinlock_t *l)
{
	if (l->tail) FAIL("lock taken twice");
	if (l == &pix_lock && fb_tty_lock.tail) FAIL("pix_lock inside fb_tty_lock");
	l->tail = 1; depth++; irqs_off++;
	return 0;
}
void spin_unlock_irq(spinlock_t *l, uint64_t f) { (void)f; if (!l->tail) FAIL("lock not held"); l->tail = 0; depth--; irqs_off--; }
void *kmalloc(size_t n) { return host_alloc(n); }
void  kfree(void *p) { host_free(p); }
void  tick_register(tick_fn_t fn) { (void)fn; }
static char scale_arg[2];
const char *cmdline_get(const char *key, char *out, size_t n)
{
	if (strcmp(key, "ranix.fontscale") || !scale_arg[0] || n < 2) return NULL;
	out[0] = scale_arg[0]; out[1] = 0;
	return out;
}
int  splash_wanted(void) { return 0; }
void splash_display_taken(void) { }
void splash_display_back(void) { }
static int woken, threads;
void wake_up(wait_queue_t *q) { (void)q; woken = 1; }
void sleep_on_locked(wait_queue_t *q, spinlock_t *l, uint64_t f) { (void)q; spin_unlock_irq(l, f); }
void task_sleep_until_ns(uint64_t t) { (void)t; }
uint64_t mono_ns(void) { return 0; }
pid_t proc_create(const char *name, void (*fn)(void)) { (void)name; (void)fn; threads++; return 7; }

static int told;   /* one run, in every detail */

/* ── random output ── */
static uint64_t rs;
static u32 rnd(u32 n) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (u32)(rs >> 11) % n; }

static char  buf[4096];
static size_t bn;
static void put(const char *s) { while (*s && bn < sizeof(buf) - 1) buf[bn++] = *s++; }
static void num(u32 v) { char t[12]; int i = 0; do t[i++] = (char)('0' + v % 10); while (v /= 10); while (i-- && bn < sizeof(buf) - 1) buf[bn++] = t[i]; }

static void csi(const char *final, int params, u32 max)
{
	put("\033[");
	for (int i = 0; i < params; i++) { if (i) put(";"); if (rnd(8)) num(rnd(max)); }
	put(final);
}

static void piece(void)
{
	static const char *const word[] = { "Ranix ", "console", "\n", "\n", "\r", "\t", "\b", "\b \b", "naïve café € ", "┌──┐", "│▒▓│", "ok\n", "\a", "日本",
		"\xff", "\xc3", "\xe2\x82", "[    1.234567] eth0: link up\n" };
	switch (rnd(16)) {
	case 0: case 1: case 2: put(word[rnd(sizeof(word) / sizeof(*word))]); break;
	case 3: for (u32 n = rnd(2 * _cols + 3); n; n--) { char c[2] = { (char)(0x21 + rnd(94)), 0 }; put(c); } break;
	case 4: for (u32 n = rnd(_rows + 3); n; n--) put(rnd(3) ? "\n" : "x\n"); break;
	case 5: csi(rnd(2) ? "H" : "f", 2, _cols + 4); break;
	case 6: { static const char *const m[] = { "A", "B", "C", "D", "E", "F", "G", "d", "`" }; csi(m[rnd(9)], 1, _cols + 4); break; }
	case 7: { static const char *const m[] = { "J", "K" }; csi(m[rnd(2)], 1, 4); break; }
	case 8: { static const char *const m[] = { "L", "M", "S", "T", "@", "P", "X" }; csi(m[rnd(7)], 1, rnd(4) ? 5 : 200); break; }
	case 9: csi("r", 2, _rows + 3); break;
	case 10: put("\033["); num(rnd(110)); put("m"); break;
	case 11: put(rnd(2) ? "\033[38;5;" : "\033[48;5;"); num(rnd(256)); put("m"); break;
	case 12: put(rnd(2) ? "\033[38;2;" : "\033[48:2::"); { const char *s = buf[bn - 1] == ';' ? ";" : ":"; num(rnd(256)); put(s); num(rnd(256)); put(s); num(rnd(300)); } put("m"); break;
	case 13: put(rnd(2) ? "\033[?25l" : "\033[?25h"); break;
	case 14: { static const char *const m[] = { "\0337", "\0338", "\033M", "\033D", "\033E", "\033c", "\033(0", "\033(B", "\033)0", "\016", "\017", "\033[s", "\033[u",
		"\033[m", "\033[1m", "\033[7m", "\033[27m", "\033#8" }; put(m[rnd(18)]); break; }
	default: { static const char *const m[] = { "\033]0;title\a", "\033]", "\a", "\033[", "\033", "\033[2 q", "\033[>c", "\033[6n", "\033[1;2;3;4;5;6;7;8;9;10;11m", "\033[?1049h" }; put(m[rnd(10)]); break; }
	}
}

/* ── the screen ── */
static fb_info_t scr;
static u8 *mem, *before;
static size_t mem_n;
#define GUARD 256

static size_t changed(const u8 *a, const u8 *b, u32 *rows)
{
	size_t n = 0; u32 last = NO_ROW, r = 0;
	for (size_t i = 0; i < mem_n; i++) if (a[i] != b[i]) {
		n++;
		u32 y = (u32)((i - GUARD) / scr.pitch);
		if (y != last) { r++; last = y; }
	}
	if (rows) *rows = r;
	return n;
}

static void guards(void)
{
	for (u32 i = 0; i < GUARD; i++) if (mem[i] != 0xEE || mem[mem_n - 1 - i] != 0xEE) FAIL("written outside the screen");
	u32 used = scr.width * ((scr.depth + 7) / 8);
	for (u32 y = 0; y < scr.height; y++) for (u32 x = used; x < scr.pitch; x++) if (mem[GUARD + y * scr.pitch + x] != 0xEE) FAIL("written past row %u's pixels", y);
}

/* a display with memory of its own (fb_tty_mirror): mir is what the console writes,
 * glass what the display was told of, and so shows */
static fb_mirror_t mir;
static u32 *glass;
static int told_last;

static int glass_show(u32 x1, u32 y1, u32 x2, u32 y2, int last)
{
	if (depth || irqs_off) FAIL("the display told under a lock");
	if (_graphics || _covered) FAIL("the display told of text while someone else has it");
	if (x1 >= x2 || y1 >= y2 || x2 > mir.width || y2 > mir.height) FAIL("told of %u,%u to %u,%u", x1, y1, x2, y2);
	if (!last && rnd(5) == 0) return -1;
	told_last = last;
	for (u32 y = y1; y < y2; y++) memcpy(glass + y * mir.width + x1, mir.mem + y * mir.pitch + x1 * 4, (x2 - x1) * 4);
	return 0;
}

static void drain(void) { do fb_tty_drain(); while (_due); }

/* the glass has the screen's text at its top left, black around it */
static void glass_check(const char *when)
{
	if (!M.m.show) return;
	for (u32 y = 0; y < mir.height; y++) {
		for (u32 x = 0; x < mir.width; x++) {
			u32 want = x < scr.width && y < scr.height ? *(u32 *)(mem + GUARD + y * scr.pitch + x * 4) : 0;
			if (glass[y * mir.width + x] != want) FAIL("%s: the display's pixel %u,%u is %x, not %x", when, x, y, glass[y * mir.width + x], want);
		}
		for (u32 x = mir.width * 4; x < mir.pitch; x++) if (mir.mem[y * mir.pitch + x] != 0xEE) FAIL("written past the mirror's row %u", y);
	}
}

static void mirror_new(void)
{
	fb_tty_mirror(NULL);
	host_free(mir.mem); host_free(glass);
	mir.width = 1 + rnd(2 * scr.width); mir.height = 1 + rnd(2 * scr.height); mir.pitch = mir.width * 4 + 4 * rnd(9);
	mir.mem = host_alloc(mir.pitch * mir.height); glass = host_alloc(mir.width * mir.height * 4);
	memset(mir.mem, 0xEE, mir.pitch * mir.height);
	mir.show = glass_show;
	fb_tty_mirror(&mir);
	if (!M.m.show && scr.depth == 32 && !scr.blue_shift) FAIL("the mirror was not taken");
}

static void garbage(void)   /* only where pixels are */
{
	for (u32 y = 0; mir.mem && y < mir.height; y++) for (u32 x = 0; x < mir.width; x++)
		((u32 *)(mir.mem + y * mir.pitch))[x] = glass[y * mir.width + x] = rnd(1u << 24);
	u32 used = scr.width * ((scr.depth + 7) / 8);
	for (u32 y = 0; y < scr.height; y++) for (u32 x = 0; x < used; x++) mem[GUARD + y * scr.pitch + x] = (u8)rnd(256);
}

static void steps(u32 n)
{
	while (n--) {
		memcpy(before, mem, mem_n);
		int more = draw_step();
		u32 rows; size_t c = changed(before, mem, &rows);
		if (rows > 1) FAIL("a step wrote %u rows of pixels", rows);
		if ((_graphics || _covered) && c) FAIL("drawn into someone else's screen");
		if (!more) return;
	}
}

/* what is on the screen is what a repaint from nothing gives */
static void check(const char *when)
{
	if (_graphics || _covered) return;
	drain();
	if (draw_step()) FAIL("%s: not all drawn", when);
	glass_check(when);
	memcpy(before, mem, mem_n);
	fb_tty_set_graphics(1);
	garbage();
	fb_tty_set_graphics(0);
	drain();
	glass_check(when);
	u32 rows;
	size_t n = changed(before, mem, &rows);
	if (n) FAIL("%s: %lu bytes in %u rows differ from a repaint", when, (unsigned long)n, rows);
	guards();
	u32 bpp = (scr.depth + 7) / 8;
	for (u32 y = 0; y < scr.height; y++)
		for (u32 x = (y < _rows * FONT_H ? _cols * FONT_W : 0) * bpp; x < scr.width * bpp; x++)
			if (mem[GUARD + y * scr.pitch + x]) FAIL("%s: margin not black at row %u", when, y);
}

static void setup(void)
{
	static const u32 depths[] = { 32, 32, 24, 16, 15 };
	scr.depth = depths[rnd(5)];
	scale_arg[0] = rnd(3) ? 0 : (char)('1' + rnd(3));
	u32 s = scale_arg[0] ? (u32)(scale_arg[0] - '0') : 1;
	scr.width = 8 * s * (4 + rnd(40)) + rnd(8);
	scr.height = 16 * s * (3 + rnd(12)) + rnd(16);
	scr.pitch = scr.width * ((scr.depth + 7) / 8) + 4 * rnd(20);
	scr.pitch = (scr.pitch + 7) & ~7u;
	int bgr = scr.depth >= 24 && rnd(3) == 0;
	scr.red_shift = scr.depth >= 24 ? (bgr ? 0 : 16) : scr.depth == 16 ? 11 : 10;
	scr.green_shift = scr.depth >= 24 ? 8 : 5;
	scr.blue_shift = scr.depth >= 24 && bgr ? 16 : 0;
	mem_n = GUARD * 2 + (size_t)scr.pitch * scr.height;
	mem = host_alloc(mem_n); before = host_alloc(mem_n);
	memset(mem, 0xEE, mem_n);
	garbage();
	scr.fb = mem + GUARD;
	/* as at power on */
	memset(vcs, 0, sizeof(vcs)); memset(&D, 0, sizeof(D)); memset(&M, 0, sizeof(M)); memset(_dirty, 0, sizeof(_dirty));
	A = V = &vcs[1]; _dirty_all = _repaint = _due = _graphics = _covered = _blink_ticks = 0; _blink_state = 1; sync_draw = 1; con_total = 0;
	fb_tty_init(&scr);
	if (!_fb) FAIL("no console");
	if (_cols != scr.width / (8 * s) || _rows != scr.height / (16 * s)) FAIL("size");
}

static void done(void)
{
	for (int i = 0; i <= FB_TTY_VTS; i++) if (vcs[i].cells) host_free(vcs[i].cells);
	host_free(D.shown); host_free(D.want); host_free(D.line);
	host_free(mem); host_free(before); host_free(mir.mem); host_free(glass);
	memset(&mir, 0, sizeof(mir)); glass = NULL;
}

static void output(void)
{
	bn = 0;
	for (u32 n = 1 + rnd(rnd(6) ? 4 : 40); n; n--) piece();
	u32 how = rnd(8);
	if (told) {
		host_say("   %s \"", how == 0 ? "kernel" : how == 1 ? "another VT" : "write");
		for (size_t i = 0; i < bn; i++) host_say(buf[i] >= 0x20 && buf[i] < 0x7F ? "%c" : "\\x%02x", (u8)buf[i]);
		host_say("\" cursor %u,%u\n", A->cur_col, A->cur_row);
	}
	if (how == 0) { put("\n"); fb_tty_kernel_write(buf, bn, (int)rnd(2)); }
	else if (how == 1) fb_tty_write_vt((int)(1 + rnd(FB_TTY_VTS)), buf, bn);
	else fb_tty_write(buf, bn);
	if (rnd(4)) fb_tty_flush();
}

/* before the thread runs: a line is on the screen when it was written */
static void sync_phase(void)
{
	for (u32 i = rnd(5); i; i--) {
		output();
		fb_tty_kernel_write("line\n", 5, 1);
		if (!_graphics && !_covered && draw_step()) FAIL("a kernel line waits to be drawn");
		check("sync");
	}
}

static void line_cost(void)
{
	if (_graphics || _covered) return;
	fb_tty_write("\a\033c", 3);                  /* whatever sequence was left open */
	fb_tty_drain();
	memcpy(before, mem, mem_n);
	fb_tty_write("ab", 2);
	fb_tty_drain();
	u32 rows; size_t n = changed(before, mem, &rows), most = 3 * FONT_W * FONT_H * ((scr.depth + 7) / 8);
	if (n > most) FAIL("two letters changed %lu bytes", (unsigned long)n);
}

/* a program that clears the screen and fills it again and again, never idle: the
 * last row gets its turn as the first does */
static void clears(void)
{
	if (_graphics || _covered) return;
	fb_tty_write("\a\033c", 3);
	fb_tty_drain();
	fb_tty_set_graphics(1); garbage(); fb_tty_set_graphics(0);
	u32 last = (_rows - 1) * FONT_H, bpp = (scr.depth + 7) / 8, turns = 0;
	for (u32 n = 0; n < 8 * _rows * FONT_H; n++) {
		if (n % (FONT_H + 1) == 0) { fb_tty_write("\033[2J", 4); fb_tty_flush(); }
		memcpy(before, mem + GUARD + last * scr.pitch, scr.width * bpp);
		draw_step();
		if (memcmp(before, mem + GUARD + last * scr.pitch, scr.width * bpp)) turns++;
	}
	if (!turns) FAIL("cleared without a pause, the last row was never drawn");
}

static void run(void)
{
	setup();
	sync_phase();
	fb_tty_start();
	if (sync_draw || !threads) FAIL("no thread");
	for (u32 i = 20 + rnd(60); i; i--) {
		u32 what = rnd(14);
		int arg = (int)rnd(2);
		if (told) host_say("%u: %u/%d graphics %d covered %d vt %d due %d row %u y %u edge %u\n", i, what, arg, _graphics, _covered, fb_tty_active(), _due, D.row, D.y, D.edge);
		switch (what) {
		case 0: fb_tty_set_graphics(arg); break;
		case 1: fb_tty_set_cover(arg); break;
		case 2: { int n = (int)(1 + rnd(FB_TTY_VTS)); fb_tty_switch(n); if (fb_tty_active() != n) FAIL("switch"); break; }
		case 3: for (u32 n = rnd(3 * TIMER_HZ); n; n--) { kernel_ticks++; fb_tty_tick(); } break;
		case 4: if (rnd(4) == 0) fb_tty_clear(); break;
		case 5: check("midway"); break;
		case 6: if (rnd(3) == 0) mirror_new(); else output(); break;
		case 7: if (rnd(4) == 0) clears(); else line_cost(); break;
		case 8: case 9: steps(rnd(400)); break;
		default: output(); break;
		}
		if (depth || irqs_off) FAIL("a lock left held");
	}
	/* text waiting and no thread to draw it: the tick does */
	if (!_graphics && !_covered) {
		output(); fb_tty_flush();
		for (u32 n = 0; n < 4 * TIMER_HZ + scr.height; n++) { kernel_ticks++; fb_tty_tick(); }
		_blink_ticks = 0;
		memcpy(before, mem, mem_n);
		fb_tty_drain();
		if (changed(before, mem, NULL) > FONT_W * FONT_H * 4) FAIL("the tick left text undrawn");
	}
	fb_tty_sync();
	fb_tty_clear();
	fb_tty_kernel_write("  RANIX kernel panic\n", 21, 1);
	if (draw_step()) FAIL("a panic line waits to be drawn");
	if (M.m.show && !told_last) FAIL("the display was not told of the panic");
	told_last = 0;
	glass_check("panic");
	check("panic");
	done();
}

int console_model(int runs, long only)
{
	told = only >= 0;
	for (seed = only >= 0 ? only : 0; seed < (only >= 0 ? only + 1 : runs); seed++) {
		rs = 0x9E3779B97F4A7C15ULL * (uint64_t)(seed + 1);
		for (int i = 0; i < 8; i++) rnd(2);
		run();
	}
	host_say("fbcon: %d runs, the screen always what its text says\n", only >= 0 ? 1 : runs);
	return 0;
}
