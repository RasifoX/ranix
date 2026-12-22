/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_ESR_H
#define ASM_ESR_H

/* ESR_EL1, what an exception was for (Arm ARM, D17.2.37): the class in bits
 * 31:26, IL in bit 25, and the class's own syndrome below. */

#define ESR_EC_SHIFT  26
#define ESR_EC(esr)   ((uint32_t)((esr) >> ESR_EC_SHIFT) & 0x3F)
#define ESR_EC_MASK   (0x3FUL << 26)
#define ESR_IL        (1UL << 25)

#define EC_UNKNOWN    0x00
#define EC_WFX        0x01
#define EC_FP_ACCESS  0x07
#define EC_ILLEGAL    0x0E
#define EC_SVC64      0x15
#define EC_SYSREG     0x18
#define EC_IABT_EL0   0x20
#define EC_IABT_EL1   0x21
#define EC_PC_ALIGN   0x22
#define EC_DABT_EL0   0x24
#define EC_DABT_EL1   0x25
#define EC_SP_ALIGN   0x26
#define EC_FP_EXC     0x2C
#define EC_SERROR     0x2F
#define EC_BP_EL0     0x30
#define EC_BP_EL1     0x31
#define EC_STEP_EL0   0x32
#define EC_STEP_EL1   0x33
#define EC_WP_EL0     0x34
#define EC_WP_EL1     0x35
#define EC_BRK64      0x3C

/* An abort's syndrome */
#define ESR_WNR       (1UL << 6)   /* a write, or cache maintenance (then CM too) */
#define ESR_CM        (1UL << 8)
#define ESR_FSC(esr)  ((uint32_t)(esr) & 0x3F)
#define FSC_TRANSLATION_L0  0x04
#define FSC_EXTERNAL        0x10
#define FSC_PARITY          0x18
#define FSC_ALIGNMENT       0x21
#define FSC_IS_TRANSLATION(esr) ((ESR_FSC(esr) & 0x3C) == 0x04)
#define FSC_IS_PERMISSION(esr)  ((ESR_FSC(esr) & 0x3C) == 0x0C)

#endif
