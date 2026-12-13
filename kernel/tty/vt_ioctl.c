/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The virtual-terminal ioctls, as Linux's drivers/tty/vt/vt_ioctl.c answers
 * them, for a machine with one virtual terminal.
 *
 * Ranix has one console: /dev/tty0, /dev/console and /dev/tty1-tty6 are all
 * it (the tty1-6 nodes exist for getty and openvt). So VT 1 is the only VT
 * and it is always in front: VT_OPENQRY answers 1 (Linux answers the first
 * VT nobody has open; here that is the shared one, and an X server or openvt
 * that asks for a free VT gets the console instead of giving up), VT_ACTIVATE
 * and VT_WAITACTIVE take 1 and say ENXIO for any other (Linux would allocate
 * that VT, which does not exist here). VT_SETMODE keeps the mode and the
 * signals; with nothing to switch to no release or acquire is ever asked for.
 * Real VTs are planned in docs/CONSOLE.md.
 *
 * Numbers and answers measured on Linux 5.15 (tty1, as root). */
#include <kernel/tty/keyboard.h>
#include <kernel/tty/tty_core.h>
#include <kernel/tty/fb_tty.h>
#include <kernel/proc.h>
#include <kernel/hal.h>
#include <kernel/errno.h>
#include <kernel/capabilities.h>
#include <kernel/sync.h>
#include <kernel/time.h>

#define KIOCSOUND        0x4B2F
#define KDMKTONE         0x4B30
#define KDSETMODE        0x4B3A
#define KDGETMODE        0x4B3B
#define KD_TEXT          0
#define KD_GRAPHICS      1
#define KD_TEXT0         2
#define KD_TEXT1         3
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
static struct vt_mode vt_mode;    /* VT 1's */
static pid_t vt_mode_owner;       /* set VT_PROCESS; 0 none */
static pid_t kd_owner;            /* asked for KD_GRAPHICS; 0 none */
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

/* 1 when cmd is a VT/KD ioctl of the console; *ret its answer */
/* Bring VT n in front, as Linux's set_console under VT_AUTO. Refused while a
 * program owns the pixels (KD_GRAPHICS): there is one graphics owner and no
 * VT_PROCESS hand-over yet, so a switch would draw text over its screen. */
int vt_switch(int n)
{
	if (n < 1 || n > FB_TTY_VTS) return -ENXIO;
	if (n == fb_tty_active()) return 0;
	if (fb_tty_get_graphics()) return -EBUSY;
	return fb_tty_switch(n);
}

int vt_ioctl(int vt, uint32_t cmd, uint64_t arg, int *ret)
{
	process_t *cur = task_current();
	/* Linux's "perm": the caller's controlling terminal is this VT, or CAP_SYS_TTY_CONFIG */
	(void)vt;
	int perm = (cur && cur->ctty && tty_is_vt(cur->ctty)) ||
	           capable_task(cur, CAP_SYS_TTY_CONFIG);
	if (vt_kbd_ioctl(cmd, arg, perm, ret)) return 1;

	switch (cmd) {
	case KDSETMODE:
		if (!perm) { *ret = -EPERM; return 1; }
		if (arg == KD_TEXT0 || arg == KD_TEXT1) arg = KD_TEXT;
		if (arg != KD_TEXT && arg != KD_GRAPHICS) { *ret = -EINVAL; return 1; }
		fb_tty_set_graphics(arg == KD_GRAPHICS);
		kd_owner = arg == KD_GRAPHICS ? (pid_t)cur->pid : 0;
		*ret = 0;
		return 1;
	case KDGETMODE: {
		int mode = fb_tty_get_graphics() ? KD_GRAPHICS : KD_TEXT;
		*ret = put_bytes(arg, &mode, sizeof mode);
		return 1;
	}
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
		/* v_active, v_signal, v_state: bit 0 is tty0 (always open), bit n VT n in use */
		uint16_t st[3] = { (uint16_t)fb_tty_active(), 0, (uint16_t)(1 | tty_vt_used_mask()) };
		*ret = put_bytes(arg, st, sizeof st);
		return 1;
	}
	case VT_GETMODE: {
		struct vt_mode m;
		uint64_t f = spin_lock_irq(&vt_lock);
		m = vt_mode;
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
		vt_mode = m;
		vt_mode_owner = (pid_t)cur->pid;
		spin_unlock_irq(&vt_lock, f);
		*ret = 0;
		return 1;
	}
	case VT_RELDISP:
		/* no switch is ever pending: only the acquire acknowledgement is taken */
		if (!perm) *ret = -EPERM;
		else if (vt_mode.mode != VT_PROCESS) *ret = -EINVAL;
		else *ret = arg == VT_ACKACQ ? 0 : -EINVAL;
		return 1;
	case VT_ACTIVATE:
		if (!perm) *ret = -EPERM;
		else if (arg == 0 || arg > MAX_NR_CONSOLES) *ret = -ENXIO;
		else *ret = vt_switch((int)arg);   /* above FB_TTY_VTS: ENXIO, none made */
		return 1;
	case VT_WAITACTIVE:
		if (!perm) { *ret = -EPERM; return 1; }
		if (arg == 0 || arg > MAX_NR_CONSOLES) { *ret = -ENXIO; return 1; }
		/* until it is in front, or a signal (Linux: vt_waitactive) */
		*ret = 0;
		while (fb_tty_active() != (int)arg) {
			if (task_has_actionable_signal()) { *ret = -EINTR; break; }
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
	if (kd_owner && kd_owner == pid) {
		kd_owner = 0;
		fb_tty_set_graphics(0);
	}
	vt_kbd_task_gone(pid);
	if (vt_mode_owner && vt_mode_owner == pid) {
		uint64_t f = spin_lock_irq(&vt_lock);
		if (vt_mode_owner == pid) {
			vt_mode.mode = VT_AUTO;
			vt_mode.waitv = 0;
			vt_mode.relsig = vt_mode.acqsig = vt_mode.frsig = 0;
			vt_mode_owner = 0;
		}
		spin_unlock_irq(&vt_lock, f);
	}
}
