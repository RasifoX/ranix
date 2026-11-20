/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef MIPS_CPU_IRQ_H
#define MIPS_CPU_IRQ_H
#include <uapi/types.h>

void mips_timer_init(uint32_t hz);
void mips_timer_handler(void);

#endif
