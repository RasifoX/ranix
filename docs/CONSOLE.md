# The console: keyboard, virtual terminals, and the plan for more of them

The text console is what a machine without a desktop shows: the kernel's
framebuffer text (`kernel/tty/fb_tty.c`), one line discipline
(`kernel/tty/tty_core.c`), and the keyboard's translation
(`kernel/tty/keyboard.c`). Programs reach it through `/dev/console`,
`/dev/tty0` and `/dev/tty1` to `/dev/tty63`, and talk to it with the ioctls
Linux's `drivers/tty/vt/vt_ioctl.c` and `keyboard.c` answer
(`kernel/tty/vt_ioctl.c`). `userspace/test_vtkbd.c` (suite check `c-vtkbd`)
checks every answer below against numbers measured on Linux 5.15.

## The keyboard

- Modes (`KDGKBMODE`/`KDSKBMODE`): `K_UNICODE` at boot, `K_XLATE`,
  `K_MEDIUMRAW` (keycodes, bit 7 set on release, three bytes for a keycode
  above 127), `K_RAW` (the PC scancode bytes, E0/E1 prefixes included),
  `K_OFF` (nothing reaches the tty; evdev still has every key). fbDOOM, SDL's
  console backend and Xorg's keyboard driver read `K_MEDIUMRAW`; a Wayland
  compositor sets `K_OFF` and reads evdev.
- Keymaps (`KDGKBENT`/`KDSKBENT`): Linux's 256 shift-state maps of 256
  keysyms, stored as Linux stores them. Built in: US and Turkish Q
  (`kernel/tty/keymaps.c`), chosen with `ranix.kbd=tr` on the command line,
  `echo tr > /sys/kernel/keymap`, or `loadkeys`.
- `loadkeys tr` / `loadkeys trq` / `loadkeys us` in the busybox images
  (`userspace/loadkeys`) feed the binary keymaps `scripts/mkbmap.c` makes
  from the same tables to busybox `loadkmap`, which writes them with
  `KDSKBENT`, as kbd's `loadkeys` does. A distribution with kbd uses kbd's
  own `loadkeys` and keymap files; the kernel side is the same ioctl.
- Function-key strings (`KDGKBSENT`/`KDSKBSENT`), dead keys and the accent
  table (`KDGKBDIACR[UC]`/`KDSKBDIACR[UC]`), the meta mode (`KDGKBMETA`/
  `KDSKBMETA`), the lock flags (`KDGKBLED`/`KDSKBLED`, `KDGETLED`), and
  `KDGKBTYPE` (`KB_101`).
- Not taken from the keymap: the modifiers and locks (the driver tracks them
  by key), the keypad, the arrows and the E0 editing keys' strings come from
  the function-string table, and the desktop's own chords (Super, Alt+Tab,
  Alt+F4, Print Screen) stay as they were.

A program that put the keyboard in `K_RAW`, `K_MEDIUMRAW` or `K_OFF`, or the
screen in `KD_GRAPHICS`, or took `VT_PROCESS`, and then exits gives them back:
Linux leaves a crashed game's keyboard dead and its screen blank until someone
types `kbd_mode -u` blind; Ranix restores the console when the owner is gone.

## Virtual terminals: tty1 to tty63

`/dev/tty1` to `/dev/tty63` are terminals made when first opened, each with its own screen (a
shadow of the framebuffer, made on first use), cursor, colours, escape parser,
input line, termios and foreground group. The one in front is drawn and gets
the keys; a write to another only changes its own screen. `/dev/tty0` and
`/dev/console` are the one in front when they are opened, as on Linux. The
serial line mirrors the one in front. Alt+F1 to Alt+F6 switch.

| ioctl | answer |
|---|---|
| `VT_OPENQRY` | the first VT nobody has opened yet, -1 when all six are in use |
| `VT_GETSTATE` | the VT in front; state bit 0 and a bit for each VT in use |
| `VT_ACTIVATE` | 1-63 brings it in front, made if it was not there; 0 or above 63 `ENXIO` |
| `VT_WAITACTIVE` | returns once that VT is in front, `EINTR` on a signal |
| `VT_GETMODE` / `VT_SETMODE` | kept, `VT_AUTO` or `VT_PROCESS` with its signals; handed over as described below |
| `VT_RELDISP` | `VT_ACKACQ` accepted under `VT_PROCESS`; anything else `EINVAL` (nothing pending) |
| `VT_DISALLOCATE` | 0 succeeds (frees nothing), 1 `EBUSY`, above 63 `ENXIO` |
| `VT_GETHIFONTMASK` | 0 (256-glyph font) |
| `KDSETMODE` / `KDGETMODE` | `KD_TEXT` / `KD_GRAPHICS`, as on Linux |
| `KIOCSOUND` / `KDMKTONE` | 0: no speaker, as Linux without a beeping input device |
| `TIOCLINUX` | 6 shift state, 7 mouse reporting (0), 10 VESA blank, 11/17 kernel-message console, 12 the VT in front (from 0), 15 blanked (0); selection and scrolling `EINVAL` |

`/sys/class/tty/tty0/active` names the VT in front, `console/active` says
`tty0`. `/proc/consoles` has the same consoles in Linux's format, the preferred one
first and marked `C`.

A program that owns the pixels (`KD_GRAPHICS`: an X server, a compositor) hands
them over when another VT is brought in front, under `VT_PROCESS`, and gets them
back with its VT. A display that shows memory of its own once a program has drawn
on it (virtio-gpu) shows the text there too, a panic over a desktop included.
