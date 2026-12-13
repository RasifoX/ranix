/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_TERMIOS_ABI_H
#define KERNEL_TERMIOS_ABI_H

#include <uapi/types.h>

/* The kernel's termios, as every tty driver packs it: the generic layout
 * (iflag, oflag, cflag, lflag, c_line, c_cc[19] in the generic order: VMIN 6,
 * VEOF 4), 36 bytes; termios2 adds c_ispeed and c_ospeed, 44. An ABI that lays
 * it out otherwise (mips: c_cc[23] with VMIN 4, VEOF 16, and TOSTOP, IEXTEN,
 * FLUSHO on other bits) converts at the copy (arch_termios_out/in). */
#define TERMIOS_K_SIZE  36
#define TERMIOS2_K_SIZE 44

/* termios2's ioctls, the generic numbers (an ABI with others maps them) */
#define TCGETS2  0x802C542A
#define TCSETS2  0x402C542B
#define TCSETSW2 0x402C542C
#define TCSETSF2 0x402C542D
#define TERMIOS_CBAUD  0x100F
#define TERMIOS_BOTHER 0x1000

/* The baud rate a CBAUD value names (B38400 -> 38400), as Linux's
 * baud_table; BOTHER and anything unknown: 0 (the caller keeps its own). */
static inline uint32_t termios_cbaud_speed(uint32_t cflag)
{
	static const uint32_t lo[16] = { 0, 50, 75, 110, 134, 150, 200, 300, 600, 1200, 1800,
	                                 2400, 4800, 9600, 19200, 38400 };
	static const uint32_t hi[16] = { 0, 57600, 115200, 230400, 460800, 500000, 576000, 921600,
	                                 1000000, 1152000, 1500000, 2000000, 2500000, 3000000,
	                                 3500000, 4000000 };
	uint32_t b = cflag & TERMIOS_CBAUD;
	return (b & TERMIOS_BOTHER) ? hi[b & 0xF] : lo[b & 0xF];
}

/* two: termios2. 0, or -EFAULT. */
int termios_to_user(void *u, const uint8_t *k, int two);
int termios_from_user(uint8_t *k, const void *u, int two);

/* struct termio (TCGETA/TCSETA*): four 16-bit flags, c_line, c_cc[8], in the
 * ABI's order. to_user fills it from k; from_user changes k (the current
 * termios) as Linux's user_termio_to_kernel_termios: the low 16 bits of each
 * flag, c_line and the first eight control characters. 0, or -EFAULT. */
int termio_to_user(void *u, const uint8_t *k);
int termio_from_user(uint8_t *k, const void *u);
/* TIOCGETD/TIOCSETD: the line discipline. Only N_TTY (0) is there; another
 * in range is EINVAL, as Linux when its module cannot be loaded. 1 if cmd was
 * one of them (*ret its result), else 0. (tty_core.c) */
#define TIOCSETD 0x5423
#define TIOCGETD 0x5424
int tty_ldisc_ioctl(uint32_t cmd, uint64_t arg, int *ret);
#define TCGETA  0x5405
#define TCSETA  0x5406
#define TCSETAW 0x5407
#define TCSETAF 0x5408

/* The ABI's ioctl number for cmd, as the drivers know it (sys_ioctl calls it
 * first). Generic ABIs: cmd itself. */
uint32_t arch_ioctl_cmd(uint32_t cmd);

#endif
