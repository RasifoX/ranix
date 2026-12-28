/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The virtual-terminal ioctls, as Linux's drivers/tty/vt/vt_ioctl.c answers
 * them, for VTs 1..FB_TTY_VTS.
 *
 * Each VT has its own display mode (KDSETMODE), switching mode (VT_SETMODE)
 * and keyboard mode (keyboard.c). Switching (Linux's change_console): away
 * from a VT_PROCESS VT its owner is sent relsig and the switch waits for its
 * VT_RELDISP (1 go, 0 refuse); onto one its owner is sent acqsig and answers
 * VT_ACKACQ. This is how an X server gives the screen back for Ctrl+Alt+F2
 * and takes it again. Away from a VT_AUTO VT in KD_GRAPHICS no switch is
 * made (nobody would redraw it), and an owner that died gives its VT back.
 * The screen shows the front VT's mode: its text, or the owner's pixels.
 * Numbers and answers measured on Linux 5.15 (tty1, as root). */
#include <kernel/tty/keyboard.h>
#include <kernel/tty/tty_core.h>
#include <kernel/tty/fb_tty.h>
#include <kernel/proc.h>
#include <kernel/hal.h>
#include <kernel/errno.h>
#include <kernel/capabilities.h>
#include <kernel/sync.h>
#include <kernel/poll.h>
#include <kernel/time.h>
#include <kernel/syscall.h>

#define KIOCSOUND        0x4B2F
#define KDMKTONE         0x4B30
#define KDSETMODE        0x4B3A
#define KDGETMODE        0x4B3B
#define KD_TEXT          0
#define KD_GRAPHICS      1
#define KD_TEXT0         2
#define KD_TEXT1         3
#define GIO_CMAP         0x4B70
#define PIO_CMAP         0x4B71
#define VT_OPENQRY       0x5600
#define VT_GETMODE       0x5601
#define VT_SETMODE       0x5602
#define VT_GETSTATE      0x5603
#define VT_RELDISP       0x5605
#define VT_ACTIVATE      0x5606
#define VT_WAITACTIVE    0x5607
#define VT_DISALLOCATE   0x5608
#define VT_GETHIFONTMASK 0x560D
#define TIOCLINUX        0x541C
#define VT_AUTO          0
#define VT_PROCESS       1
#define VT_ACKACQ        2
#define MAX_NR_CONSOLES  63

#define TIOCL_GETSHIFTSTATE     6
#define TIOCL_GETMOUSEREPORTING 7
#define TIOCL_SETVESABLANK      10
#define TIOCL_SETKMSGREDIRECT   11
#define TIOCL_GETFGCONSOLE      12
#define TIOCL_BLANKEDSCREEN     15
#define TIOCL_GETKMSGREDIRECT   17

struct vt_mode {
	char  mode;     /* VT_AUTO or VT_PROCESS */
	char  waitv;
	short relsig, acqsig, frsig;
};

static spinlock_t vt_lock = SPINLOCK_INIT;
static struct vt_mode vt_modes[FB_TTY_VTS + 1];
static pid_t vt_mode_owner[FB_TTY_VTS + 1];   /* set VT_PROCESS; 0 none */
static uint8_t kd_mode[FB_TTY_VTS + 1];       /* KD_TEXT or KD_GRAPHICS */
static pid_t kd_owner[FB_TTY_VTS + 1];        /* asked for KD_GRAPHICS; 0 none */
static int vt_want;                            /* a switch waiting for VT_RELDISP; 0 none */
static uint32_t vt_switches;                   /* switches made: tty0/active's change count */

uint32_t vt_switch_gen(void) { return __atomic_load_n(&vt_switches, __ATOMIC_ACQUIRE); }
struct poll_src vt_switch_src = WAIT_QUEUE_INIT;

/* the VT an ioctl is about: the file's, or the front one for tty0 and console */
static int vt_of(int vt) { return vt >= 1 && vt <= FB_TTY_VTS ? vt : fb_tty_active(); }

/* sig to pid; 0 if it is gone (Linux's kill_pid failing) */
static int vt_signal(pid_t pid, int sig)
{
	process_t *p = proc_get(pid);
	if (!p) return 0;
	if (sig > 0) task_signal_group(p, sig);
	proc_put(p);
	return 1;
}

static void vt_reset(int v)   /* Linux's reset_vc: back to VT_AUTO */
{
	uint64_t f = spin_lock_irq(&vt_lock);
	vt_modes[v].mode = VT_AUTO;
	vt_modes[v].waitv = 0;
	vt_modes[v].relsig = vt_modes[v].acqsig = vt_modes[v].frsig = 0;
	vt_mode_owner[v] = 0;
	spin_unlock_irq(&vt_lock, f);
}

/* the front VT shows text: a desktop had the screen, and the lights of the lock keys */
static void text_back(void)
{
	fb_tty_set_graphics(0);
	input_kbd_relight();
}

/* Linux's complete_change_console: VT n in front, its mode on the screen,
 * and a VT_PROCESS owner told it has the screen again */
static int vt_complete(int n)
{
	int r;
	vt_want = 0;
	if (kd_mode[n] == KD_GRAPHICS) {   /* its pixels: no text drawn first */
		fb_tty_set_graphics(1);
		r = fb_tty_switch(n);
	} else {
		r = fb_tty_switch(n);
		text_back();
	}
	if (!r && vt_modes[n].mode == VT_PROCESS && !vt_signal(vt_mode_owner[n], vt_modes[n].acqsig))
		vt_reset(n);
	if (!r) {   /* /sys/class/tty/tty0/active changed: logind starts a getty there */
		__atomic_add_fetch(&vt_switches, 1, __ATOMIC_RELEASE);
		poll_src_wake(&vt_switch_src, POLLPRI | POLLERR);
	}
	return r;
}
static uint8_t kmsg_redirect;     /* TIOCL_SETKMSGREDIRECT: kept, the kernel log stays on the console */
static uint8_t vesa_blank;

static int put_bytes(uint64_t arg, const void *v, size_t n)
{
	return copy_to_user((void *)(uintptr_t)arg, v, n) ? -EFAULT : 0;
}

static int tioclinux(uint64_t arg)
{
	uint8_t sub[2];
	if (copy_from_user(sub, (void *)(uintptr_t)arg, 1)) return -EFAULT;
	process_t *cur = task_current();
	switch (sub[0]) {
	case TIOCL_GETSHIFTSTATE: {
		uint8_t s = (uint8_t)vt_kbd_shift_state();
		return put_bytes(arg, &s, 1);
	}
	case TIOCL_GETMOUSEREPORTING: {
		uint8_t z = 0;               /* no program asked for mouse reports */
		return put_bytes(arg, &z, 1);
	}
	case TIOCL_SETVESABLANK:
		if (copy_from_user(sub, (void *)(uintptr_t)arg, 2)) return -EFAULT;
		vesa_blank = sub[1];
		return 0;
	case TIOCL_SETKMSGREDIRECT:
		if (!capable_task(cur, CAP_SYS_ADMIN)) return -EPERM;
		if (copy_from_user(sub, (void *)(uintptr_t)arg, 2)) return -EFAULT;
		kmsg_redirect = sub[1];
		return 0;
	case TIOCL_GETFGCONSOLE:
		return fb_tty_active() - 1;  /* fg_console counts from 0 */
	case TIOCL_BLANKEDSCREEN:
		return 0;
	case TIOCL_GETKMSGREDIRECT:
		return put_bytes(arg, &kmsg_redirect, 1);
	}
	/* selection (2, 3, 5), blanking (4, 14), scrolling (13): not here yet */
	return -EINVAL;
}

/* the 16 text colours of every VT: setvtrgb */
static int vt_cmap(uint32_t cmd, uint64_t arg, int perm)
{
	uint8_t rgb[FB_TTY_CMAP];
	if (cmd == GIO_CMAP) {
		fb_tty_get_cmap(rgb);
		return put_bytes(arg, rgb, sizeof rgb);
	}
	if (!perm) return -EPERM;
	if (copy_from_user(rgb, (void *)(uintptr_t)arg, sizeof rgb)) return -EFAULT;
	fb_tty_set_cmap(rgb);
	return 0;
}

/* Bring VT n in front (Linux's change_console): from a VT_PROCESS VT only
 * after its owner releases it, never from a VT_AUTO one in KD_GRAPHICS. */
int vt_switch(int n)
{
	if (n < 1 || n > FB_TTY_VTS) return -ENXIO;
	int cur = fb_tty_active();
	if (n == cur) return 0;
	if (vt_modes[cur].mode == VT_PROCESS) {
		if (vt_signal(vt_mode_owner[cur], vt_modes[cur].relsig)) {
			vt_want = n;            /* VT_RELDISP decides */
			return 0;
		}
		vt_reset(cur);              /* its owner is gone */
	} else if (kd_mode[cur] == KD_GRAPHICS) {
		return -EBUSY;
	}
	return vt_complete(n);
}

/* 1 when cmd is a VT/KD ioctl of the console; *ret its answer */
int vt_ioctl(int vt, uint32_t cmd, uint64_t arg, int *ret)
{
	process_t *cur = task_current();
	/* Linux's "perm": the caller's controlling terminal is this VT (another
	 * VT is not enough), or CAP_SYS_TTY_CONFIG */
	int v = vt_of(vt);
	int perm = (cur && cur->ctty && tty_vt_of(cur->ctty) == v) ||
	           capable_task(cur, CAP_SYS_TTY_CONFIG);
	if (vt_kbd_ioctl(vt, cmd, arg, perm, ret)) return 1;

	switch (cmd) {
	case KDSETMODE:
		if (!perm) { *ret = -EPERM; return 1; }
		if (arg == KD_TEXT0 || arg == KD_TEXT1) arg = KD_TEXT;
		if (arg != KD_TEXT && arg != KD_GRAPHICS) { *ret = -EINVAL; return 1; }
		kd_mode[v] = (uint8_t)arg;
		kd_owner[v] = arg == KD_GRAPHICS ? (pid_t)cur->pid : 0;
		if (v == fb_tty_active()) {
			if (arg == KD_GRAPHICS) fb_tty_set_graphics(1); else text_back();
			fb_tty_drain();             /* the text is back when this returns, as on Linux */
		}
		*ret = 0;
		return 1;
	case KDGETMODE: {
		int mode = kd_mode[v];
		*ret = put_bytes(arg, &mode, sizeof mode);
		return 1;
	}
	case GIO_CMAP:
	case PIO_CMAP:
		*ret = vt_cmap(cmd, arg, perm);
		return 1;
	case KIOCSOUND:
	case KDMKTONE:
		/* no PC speaker driver: Linux answers 0 when no input device beeps */
		*ret = perm ? 0 : -EPERM;
		return 1;
	case VT_OPENQRY: {
		int n = tty_vt_unused();     /* the first VT nobody has opened, -1 none */
		*ret = put_bytes(arg, &n, sizeof n);
		return 1;
	}
	case VT_GETSTATE: {
		/* v_active and v_state (bit 0 is tty0, always open; bit n VT n in
		 * use); as Linux, v_signal between them is not written */
		uint16_t active = (uint16_t)fb_tty_active(), state = (uint16_t)(1 | tty_vt_used_mask());
		*ret = put_bytes(arg, &active, sizeof active);
		if (!*ret) *ret = put_bytes(arg + 4, &state, sizeof state);
		return 1;
	}
	case VT_GETMODE: {
		struct vt_mode m;
		uint64_t f = spin_lock_irq(&vt_lock);
		m = vt_modes[v];
		spin_unlock_irq(&vt_lock, f);
		*ret = put_bytes(arg, &m, sizeof m);
		return 1;
	}
	case VT_SETMODE: {
		struct vt_mode m;
		if (!perm) { *ret = -EPERM; return 1; }
		if (copy_from_user(&m, (void *)(uintptr_t)arg, sizeof m)) { *ret = -EFAULT; return 1; }
		if (m.mode != VT_AUTO && m.mode != VT_PROCESS) { *ret = -EINVAL; return 1; }
		m.frsig = 0;
		uint64_t f = spin_lock_irq(&vt_lock);
		vt_modes[v] = m;
		vt_mode_owner[v] = (pid_t)cur->pid;
		spin_unlock_irq(&vt_lock, f);
		*ret = 0;
		return 1;
	}
	case VT_RELDISP:
		/* a release asked for: 1 lets the switch go on, 0 refuses it; none
		 * asked: only the acquire acknowledgement is taken */
		if (!perm) *ret = -EPERM;
		else if (vt_modes[v].mode != VT_PROCESS) *ret = -EINVAL;
		else if (vt_want && v == fb_tty_active()) {
			int to = vt_want;
			vt_want = 0;
			*ret = arg ? vt_complete(to) : 0;
		} else *ret = arg == VT_ACKACQ ? 0 : -EINVAL;
		return 1;
	case VT_ACTIVATE:
		if (!perm) *ret = -EPERM;
		else if (arg == 0 || arg > MAX_NR_CONSOLES) *ret = -ENXIO;
		else {
			/* a switch the front VT
			 * does not allow (VT_AUTO in KD_GRAPHICS) is not made, and as
			 * Linux's set_console that is still 0 to the caller. */
			int r = vt_switch((int)arg);
			*ret = r == -EBUSY ? 0 : r;
		}
		return 1;
	case VT_WAITACTIVE:
		if (!perm) { *ret = -EPERM; return 1; }
		if (arg == 0 || arg > MAX_NR_CONSOLES) { *ret = -ENXIO; return 1; }
		/* until it is in front, or a signal (Linux: vt_waitactive). That
		 * EINTR is final: Linux does not restart it under SA_RESTART. */
		*ret = 0;
		while (fb_tty_active() != (int)arg) {
			if (task_has_actionable_signal()) { *ret = -EINTR; syscall_eintr_final(); break; }
			task_sleep_until_ns(mono_ns() + 10000000ull);
		}
		return 1;
	case VT_DISALLOCATE:
		/* 0 frees the unused ones (none); VT 1 is busy; Linux 5.15 says EBUSY for
		 * an unallocated one too (its selection check matches the empty one) */
		if (arg > MAX_NR_CONSOLES) *ret = -ENXIO;
		else *ret = arg == 0 ? 0 : -EBUSY;
		return 1;
	case VT_GETHIFONTMASK: {
		uint16_t m = 0;              /* a 256-glyph font */
		*ret = put_bytes(arg, &m, sizeof m);
		return 1;
	}
	case TIOCLINUX:
		*ret = tioclinux(arg);
		return 1;
	}
	return 0;
}

/* A program that took the screen, the keyboard or VT switching and died
 * gives them back: the console must not stay invisible or deaf. */
void vt_task_gone(pid_t pid)
{
	for (int v = 1; v <= FB_TTY_VTS; v++) {
		if (kd_owner[v] && kd_owner[v] == pid) {
			kd_owner[v] = 0;
			kd_mode[v] = KD_TEXT;
			if (v == fb_tty_active()) text_back();
		}
		if (vt_mode_owner[v] && vt_mode_owner[v] == pid) {
			vt_reset(v);
			/* a switch away it never answered goes on */
			if (vt_want && v == fb_tty_active()) vt_complete(vt_want);
		}
	}
	vt_kbd_task_gone(pid);
}
