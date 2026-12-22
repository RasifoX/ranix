/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc/config.gz, as Linux's CONFIG_IKCONFIG_PROC: kernel/linux.config, the
 * Linux options Ranix answers to, gzip'ed at build time ($(BUILD_DIR)/ikconfig.gz,
 * found through -I) and carried in the kernel image. */
#include <kernel/ikconfig.h>

__asm__(".section .rodata\n"
        ".balign 8\n"
        ".global ikconfig_gz\n"
        "ikconfig_gz:\n"
        ".incbin \"ikconfig.gz\"\n"
        ".global ikconfig_gz_end\n"
        "ikconfig_gz_end:\n"
        ".previous\n");
