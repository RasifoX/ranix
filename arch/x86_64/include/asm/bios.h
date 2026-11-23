/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_BIOS_H
#define ASM_BIOS_H

/* 1 when the machine came up through a PC BIOS (no EFI tag from the loader)
 * and the BIOS left NumLock on (its keyboard flags at 0x417, bit 5), as
 * Linux's kbd_status; 0 otherwise */
int x86_bios_numlock(void);

#endif
