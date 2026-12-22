/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef EXCEPTIONS_H
#define EXCEPTIONS_H
#include <uapi/types.h>
#include <asm/context.h>

void exceptions_init(void);
/* from exceptions_asm.S, with the frame of what was interrupted */
void sync_dispatch(arch_context_t *tf);
void irq_entry(arch_context_t *tf);
void bad_vector(arch_context_t *tf);

#endif
