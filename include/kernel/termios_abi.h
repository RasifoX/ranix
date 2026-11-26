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

/* two: termios2. 0, or -EFAULT. */
int termios_to_user(void *u, const uint8_t *k, int two);
int termios_from_user(uint8_t *k, const void *u, int two);

/* The ABI's ioctl number for cmd, as the drivers know it (sys_ioctl calls it
 * first). Generic ABIs: cmd itself. */
uint32_t arch_ioctl_cmd(uint32_t cmd);

#endif
