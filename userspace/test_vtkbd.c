/* SPDX-License-Identifier: EUPL-1.2 */
/* The console's VT and keyboard ioctls, as Linux's vt_ioctl.c and keyboard.c
 * answer them (numbers and answers measured on Linux 5.15, tty1, as root):
 * KDGKBTYPE, KDGKBMODE/KDSKBMODE with K_MEDIUMRAW keycodes (0x80 on release),
 * K_RAW scancodes and K_OFF silence, KDGKBENT/KDSKBENT, KDGKBSENT/KDSKBSENT,
 * the accent table and a dead key, KDGKBLED/KDSKBLED, KDGKBMETA, VT_OPENQRY,
 * VT_GETSTATE, VT_GETMODE/VT_SETMODE, VT_RELDISP, VT_ACTIVATE, VT_WAITACTIVE,
 * VT_DISALLOCATE, TIOCLINUX, KDSIGACCEPT (Alt+Up sends the signal asked for),
 * and a raw mode given back when its owner dies.
 * Keys go in as scancodes through /dev/input/rawkbd (they come back from the
 * i8042 like a keyboard's), what the tty delivers is read from tty0.
 * Prints OK. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define KDGKBTYPE 0x4B33
#define KDGKBMODE 0x4B44
#define KDSKBMODE 0x4B45
#define KDGKBENT 0x4B46
#define KDSKBENT 0x4B47
#define KDGKBSENT 0x4B48
#define KDSKBSENT 0x4B49
#define KDSIGACCEPT 0x4B4E
#define KDGKBMETA 0x4B62
#define KDGKBLED 0x4B64
#define KDSKBLED 0x4B65
#define KDSKBDIACRUC 0x4BFB
#define KDGKBDIACRUC 0x4BFA
#define KIOCSOUND 0x4B2F
#define VT_OPENQRY 0x5600
#define VT_GETMODE 0x5601
#define VT_SETMODE 0x5602
#define VT_GETSTATE 0x5603
#define VT_RELDISP 0x5605
#define VT_ACTIVATE 0x5606
#define VT_WAITACTIVE 0x5607
#define VT_DISALLOCATE 0x5608
#define TIOCLINUX 0x541C
#define K_RAW 0
#define K_MEDIUMRAW 2
#define K_UNICODE 3
#define K_OFF 4

struct kbentry { unsigned char t, i; unsigned short v; };
struct kbsentry { unsigned char f; char s[512]; };
struct vt_mode { char mode, waitv; short relsig, acqsig, frsig; };
struct vt_stat { unsigned short active, signal, state; };
struct kbdiacruc { unsigned int diacr, base, result; };
struct kbdiacrsuc { unsigned int cnt; struct kbdiacruc d[256]; };

static int tty;

static int send_keys(const unsigned char *b, int n)
{
	int k = open("/dev/input/rawkbd", O_WRONLY);
	if (k < 0) return -1;
	int r = write(k, b, n) == n ? 0 : -1;
	close(k);
	return r;
}

/* what tty0 delivered within half a second after the last byte */
static int got(unsigned char *out, int max)
{
	int n = 0;
	struct pollfd p = { tty, POLLIN, 0 };
	while (n < max && poll(&p, 1, 500) > 0) {
		int r = read(tty, out + n, max - n);
		if (r <= 0) break;
		n += r;
	}
	return n;
}

static int fails;
static void fail(const char *what, const unsigned char *b, int n)
{
	printf("FAIL: %s, got %d bytes:", what, n);
	for (int i = 0; i < n; i++) printf(" %02x", b[i]);
	printf("\n");
	fails++;
}

static void keys_give(const char *what, const unsigned char *k, int nk, const void *want, int nw)
{
	unsigned char b[64];
	got(b, sizeof b);                                /* nothing stale */
	if (send_keys(k, nk)) { printf("FAIL: write rawkbd\n"); fails++; return; }
	int n = got(b, sizeof b);
	if (n != nw || memcmp(b, want, nw)) fail(what, b, n);
}

static void want_r(const char *what, int r, int want_errno)
{
	int e = r < 0 ? errno : 0;
	if ((want_errno == 0 && r != 0) || (want_errno && (r != -1 || e != want_errno))) {
		printf("FAIL: %s: r=%d errno=%d, want errno %d\n", what, r, e, want_errno);
		fails++;
	}
}

static unsigned short ent(int t, int i)
{
	struct kbentry e = { (unsigned char)t, (unsigned char)i, 0x1234 };
	if (ioctl(tty, KDGKBENT, &e)) return 0xffff;
	return e.v;
}

static int setent(int t, int i, unsigned short v)
{
	struct kbentry e = { (unsigned char)t, (unsigned char)i, v };
	return ioctl(tty, KDSKBENT, &e);
}

static volatile sig_atomic_t asked;
static void on_asked(int sig) { asked = sig; }

/* KeyboardSignal (Alt+Up on the default map): the one process that asked with
 * KDSIGACCEPT gets its signal, and the console no bytes */
static void keyboard_signal(void)
{
	static const unsigned char alt_up[] = { 0x38, 0xE0, 0x48, 0xE0, 0xC8, 0xB8 };
	want_r("KDSIGACCEPT 0", ioctl(tty, KDSIGACCEPT, 0), EINVAL);
	want_r("KDSIGACCEPT SIGKILL", ioctl(tty, KDSIGACCEPT, SIGKILL), EINVAL);
	want_r("KDSIGACCEPT 65", ioctl(tty, KDSIGACCEPT, 65), EINVAL);
	signal(SIGWINCH, on_asked);
	want_r("KDSIGACCEPT SIGWINCH", ioctl(tty, KDSIGACCEPT, SIGWINCH), 0);
	keys_give("Alt+Up", alt_up, 6, "", 0);
	if (asked != SIGWINCH) { printf("FAIL: Alt+Up sent signal %d\n", (int)asked); fails++; }
	signal(SIGWINCH, SIG_DFL);
}

int main(void)
{
	tty = open("/dev/tty0", O_RDONLY | O_NONBLOCK | O_NOCTTY);
	if (tty < 0) { printf("FAIL: open tty0\n"); return 1; }
	struct termios old, raw;
	tcgetattr(tty, &old);
	raw = old;
	raw.c_lflag &= ~(ICANON | ECHO | ISIG);
	raw.c_iflag &= ~(ICRNL | INLCR);
	tcsetattr(tty, TCSANOW, &raw);

	char c = 0;
	int m = -1;
	if (ioctl(tty, KDGKBTYPE, &c) || c != 2) { printf("FAIL: KDGKBTYPE %d\n", c); fails++; }
	if (ioctl(tty, KDGKBMODE, &m) || m != K_UNICODE) { printf("FAIL: KDGKBMODE %d\n", m); fails++; }
	want_r("KDSKBMODE 99", ioctl(tty, KDSKBMODE, 99), EINVAL);
	want_r("KDSKBMODE 5", ioctl(tty, KDSKBMODE, 5), EINVAL);
	if (ioctl(tty, KDGKBMETA, &m) || m != 4) { printf("FAIL: KDGKBMETA %d\n", m); fails++; }

	/* the default (us) keymaps, as Linux's defkeymap types them */
	static const struct { int t, i; unsigned short v; } e[] = {
		{0, 30, 0x0b61}, {1, 30, 0x0b41}, {4, 30, 0x0001}, {8, 30, 0x0861}, {12, 30, 0x0801},
		{0, 2, 0x0031}, {1, 2, 0x0021}, {0, 42, 0x0700}, {0, 29, 0x0702}, {0, 56, 0x0703},
		{0, 58, 0x0207}, {0, 28, 0x0201}, {0, 59, 0x0100}, {8, 59, 0x0500}, {0, 88, 0x010b},
		{0, 71, 0x0307}, {0, 103, 0x0603}, {8, 103, 0x0212}, {0, 100, 0x0701}, {0, 0, 0x0200},
		{255, 0, 0x027f}, {255, 30, 0x0200}, {0, 200, 0x0200},
	};
	for (unsigned i = 0; i < sizeof e / sizeof e[0]; i++) {
		unsigned short v = ent(e[i].t, e[i].i);
		if (v != e[i].v) { printf("FAIL: KDGKBENT %d/%d = %04x, want %04x\n", e[i].t, e[i].i, v, e[i].v); fails++; }
	}
	/* index 0 only checks the value: the largest per type, and one past it */
	want_r("KDSKBENT spec 19", setent(0, 0, 0x0213), 0);
	want_r("KDSKBENT spec 20", setent(0, 0, 0x0214), EINVAL);
	want_r("KDSKBENT shift 9", setent(0, 0, 0x0709), EINVAL);
	want_r("KDSKBENT brl 11", setent(0, 0, 0x0e0b), EINVAL);
	want_r("KDSKBENT unicode", setent(0, 0, 0xf0e9), 0);

	struct kbsentry s;
	memset(&s, 0, sizeof s); s.f = 0;
	if (ioctl(tty, KDGKBSENT, &s) || strcmp(s.s, "\033OP")) { printf("FAIL: KDGKBSENT F1\n"); fails++; }
	memset(&s, 0, sizeof s); s.f = 26;
	if (ioctl(tty, KDGKBSENT, &s) || strcmp(s.s, "\033[M")) { printf("FAIL: KDGKBSENT 26\n"); fails++; }
	memset(&s, 0x55, sizeof s); s.f = 255;
	if (ioctl(tty, KDGKBSENT, &s) || s.s[0]) { printf("FAIL: KDGKBSENT 255\n"); fails++; }

	/* VT 1 in front (a test before this one brought it back) */
	/* v_signal is not written (Linux): it keeps the 9 put there */
	struct vt_stat st = { 9, 9, 0 };
	if (ioctl(tty, VT_GETSTATE, &st) || st.active != 1 || st.signal != 9 || (st.state & 3) != 3) {
		printf("FAIL: VT_GETSTATE %d %d %#x\n", st.active, st.signal, st.state); fails++;
	}
	m = 0;
	/* the first VT nobody has opened: not VT 1 (this test holds it), 2 to 6 or -1 */
	if (ioctl(tty, VT_OPENQRY, &m) || m == 0 || m == 1 || m > 6 || m < -1) { printf("FAIL: VT_OPENQRY %d\n", m); fails++; }
	struct vt_mode vm;
	memset(&vm, 0x55, sizeof vm);
	if (ioctl(tty, VT_GETMODE, &vm) || vm.mode != 0 || vm.relsig || vm.acqsig) { printf("FAIL: VT_GETMODE\n"); fails++; }
	want_r("VT_RELDISP in VT_AUTO", ioctl(tty, VT_RELDISP, 2), EINVAL);
	vm.mode = 5; vm.waitv = 0; vm.relsig = 0; vm.acqsig = 0; vm.frsig = 0;
	want_r("VT_SETMODE 5", ioctl(tty, VT_SETMODE, &vm), EINVAL);
	vm.mode = 1; vm.relsig = 10; vm.acqsig = 12; vm.frsig = 7;
	want_r("VT_SETMODE VT_PROCESS", ioctl(tty, VT_SETMODE, &vm), 0);
	memset(&vm, 0, sizeof vm);
	if (ioctl(tty, VT_GETMODE, &vm) || vm.mode != 1 || vm.relsig != 10 || vm.acqsig != 12 || vm.frsig) {
		printf("FAIL: VT_GETMODE after VT_PROCESS\n"); fails++;
	}
	want_r("VT_RELDISP VT_ACKACQ", ioctl(tty, VT_RELDISP, 2), 0);
	want_r("VT_RELDISP 1, nothing pending", ioctl(tty, VT_RELDISP, 1), EINVAL);
	vm.mode = 0; vm.relsig = vm.acqsig = 0;
	want_r("VT_SETMODE VT_AUTO", ioctl(tty, VT_SETMODE, &vm), 0);
	want_r("VT_ACTIVATE 0", ioctl(tty, VT_ACTIVATE, 0), ENXIO);
	want_r("VT_ACTIVATE 64", ioctl(tty, VT_ACTIVATE, 64), ENXIO);
	want_r("VT_ACTIVATE 1", ioctl(tty, VT_ACTIVATE, 1), 0);
	want_r("VT_WAITACTIVE 1", ioctl(tty, VT_WAITACTIVE, 1), 0);
	want_r("VT_WAITACTIVE 0", ioctl(tty, VT_WAITACTIVE, 0), ENXIO);
	want_r("VT_DISALLOCATE 64", ioctl(tty, VT_DISALLOCATE, 64), ENXIO);
	want_r("VT_DISALLOCATE 1", ioctl(tty, VT_DISALLOCATE, 1), EBUSY);
	want_r("VT_DISALLOCATE 0", ioctl(tty, VT_DISALLOCATE, 0), 0);
	want_r("KIOCSOUND 0", ioctl(tty, KIOCSOUND, 0), 0);
	char tl[4] = { 12, 0, 0, 0 };
	want_r("TIOCL_GETFGCONSOLE", ioctl(tty, TIOCLINUX, tl), 0);
	tl[0] = 7;
	if (ioctl(tty, TIOCLINUX, tl) || tl[0]) { printf("FAIL: TIOCL_GETMOUSEREPORTING\n"); fails++; }
	tl[0] = 18;
	want_r("TIOCLINUX 18", ioctl(tty, TIOCLINUX, tl), EINVAL);

	/* what the keys deliver in each mode */
	static const unsigned char a[] = { 0x1E, 0x9E }, up[] = { 0xE0, 0x48, 0xE0, 0xC8 },
		f1[] = { 0x3B, 0xBB }, alt_a[] = { 0x38, 0x1E, 0x9E, 0xB8 },
		lbr_e[] = { 0x1A, 0x9A, 0x12, 0x92 }, minus_key[] = { 0x0D, 0x8D };
	keys_give("a in K_UNICODE", a, 2, "a", 1);
	keys_give("F1", f1, 2, "\033OP", 3);
	keys_give("Alt+a: ESC prefix", alt_a, 4, "\033a", 2);
	want_r("KDSKBMODE K_MEDIUMRAW", ioctl(tty, KDSKBMODE, K_MEDIUMRAW), 0);
	keys_give("a in K_MEDIUMRAW", a, 2, "\x1e\x9e", 2);
	keys_give("Up in K_MEDIUMRAW", up, 4, "\x67\xe7", 2);
	want_r("KDSKBMODE K_RAW", ioctl(tty, KDSKBMODE, K_RAW), 0);
	keys_give("a, Up in K_RAW", (const unsigned char *)"\x1e\x9e\xe0\x48\xe0\xc8", 6, "\x1e\x9e\xe0\x48\xe0\xc8", 6);
	want_r("KDSKBMODE K_OFF", ioctl(tty, KDSKBMODE, K_OFF), 0);
	keys_give("a in K_OFF", a, 2, "", 0);
	want_r("KDSKBMODE K_UNICODE", ioctl(tty, KDSKBMODE, K_UNICODE), 0);
	keys_give("a back in K_UNICODE", a, 2, "a", 1);

	/* a keymap entry and a function string, changed and put back */
	want_r("KDSKBENT a=z", setent(0, 30, 0x0b7a), 0);
	keys_give("a as z", a, 2, "z", 1);
	want_r("KDSKBENT a=U+00E9", setent(0, 30, 0xf0e9), 0);
	if (ent(0, 30) != 0xf0e9) { printf("FAIL: KDGKBENT unicode %04x\n", ent(0, 30)); fails++; }
	keys_give("a as e-acute", a, 2, "\xc3\xa9", 2);
	want_r("KDSKBENT a back", setent(0, 30, 0x0b61), 0);
	memset(&s, 0, sizeof s); s.f = 0; strcpy(s.s, "X1");
	want_r("KDSKBSENT F1", ioctl(tty, KDSKBSENT, &s), 0);
	keys_give("F1 as X1", f1, 2, "X1", 2);
	strcpy(s.s, "\033OP");
	want_r("KDSKBSENT F1 back", ioctl(tty, KDSKBSENT, &s), 0);
	/* a keymap made by KDSKBENT, then dropped */
	want_r("KDSKBENT new map 7", setent(7, 30, 0x0b62), 0);
	if (ent(7, 0) != 0x027e || ent(7, 30) != 0x0b62 || ent(7, 31) != 0x0200) { printf("FAIL: allocated map 7\n"); fails++; }
	want_r("KDSKBENT drop map 7", setent(7, 0, 0x027f), 0);
	if (ent(7, 0) != 0x027f) { printf("FAIL: map 7 not dropped\n"); fails++; }

	/* a dead key and the accent table: '[' as dead circumflex, then e */
	struct kbdiacrsuc dsave, dnew;
	memset(&dnew, 0, sizeof dnew);
	ioctl(tty, KDGKBDIACRUC, &dsave);
	dnew.cnt = 1; dnew.d[0].diacr = '^'; dnew.d[0].base = 'e'; dnew.d[0].result = 0xea;
	want_r("KDSKBDIACRUC", ioctl(tty, KDSKBDIACRUC, &dnew), 0);
	unsigned short lbr = ent(0, 0x1A);
	want_r("KDSKBENT [=dead_circumflex", setent(0, 0x1A, 0x0402), 0);
	keys_give("dead ^ then e", lbr_e, 4, "\xc3\xaa", 2);
	setent(0, 0x1A, lbr);
	ioctl(tty, KDSKBDIACRUC, &dsave);

	/* CapsLock through KDSKBLED */
	unsigned char led = 0xff;
	want_r("KDSKBLED caps", ioctl(tty, KDSKBLED, 0x04), 0);
	if (ioctl(tty, KDGKBLED, &led) || (led & 7) != 4) { printf("FAIL: KDGKBLED %#x\n", led); fails++; }
	keys_give("a with CapsLock", a, 2, "A", 1);
	want_r("KDSKBLED off", ioctl(tty, KDSKBLED, 0), 0);
	want_r("KDSKBLED 0x88", ioctl(tty, KDSKBLED, 0x88), EINVAL);

	keyboard_signal();

	/* the built-in Turkish map: the key right of 0 types '-' */
	int k = open("/sys/kernel/keymap", O_WRONLY);
	if (k >= 0) {
		if (write(k, "tr\n", 3) != 3) { printf("FAIL: keymap tr\n"); fails++; }
		if (ent(0, 0x0D) != 0x002d || ent(0, 0x1A) != 0xf11f) {
			printf("FAIL: tr map: %04x %04x\n", ent(0, 0x0D), ent(0, 0x1A)); fails++;
		}
		keys_give("tr: the key right of 0", minus_key, 2, "-", 1);
		if (write(k, "us\n", 3) != 3) { printf("FAIL: keymap us\n"); fails++; }
		keys_give("us: the key right of 0", minus_key, 2, "=", 1);
		close(k);
	}

	/* loadkeys: the same maps as binary keymaps, through busybox loadkmap's KDSKBENT */
	if (access("/bin/loadkeys", X_OK) == 0) {
		if (system("loadkeys -q trq") != 0) { printf("FAIL: loadkeys trq\n"); fails++; }
		if (ent(0, 0x0D) != 0x002d || ent(1, 0x03) != 0x0027 || ent(0, 0x17) != 0xf131) {
			printf("FAIL: after loadkeys trq: %04x %04x %04x\n", ent(0, 0x0D), ent(1, 0x03), ent(0, 0x17)); fails++;
		}
		keys_give("loadkeys trq: the key right of 0", minus_key, 2, "-", 1);
		keys_give("loadkeys trq: the i key", (const unsigned char *)"\x17\x97", 2, "\xc4\xb1", 2);
		if (system("loadkeys -q us") != 0) { printf("FAIL: loadkeys us\n"); fails++; }
		keys_give("loadkeys us: the key right of 0", minus_key, 2, "=", 1);
		if (system("loadkeys -q xx 2>/dev/null") == 0) { printf("FAIL: loadkeys xx succeeded\n"); fails++; }
	}

	/* a raw mode is given back when the program that set it dies */
	pid_t pid = fork();
	if (pid == 0) {
		ioctl(tty, KDSKBMODE, K_MEDIUMRAW);
		_exit(0);
	}
	waitpid(pid, NULL, 0);
	m = -1;
	if (ioctl(tty, KDGKBMODE, &m) || m != K_UNICODE) { printf("FAIL: mode after the owner died: %d\n", m); fails++; }
	keys_give("a after the owner died", a, 2, "a", 1);

	ioctl(tty, KDSKBMODE, K_UNICODE);
	tcsetattr(tty, TCSANOW, &old);
	if (fails) return 1;
	printf("OK\n");
	return 0;
}
