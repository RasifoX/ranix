/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_LDT_H
#define ASM_LDT_H

#include <uapi/types.h>

/* A segment as modify_ldt(2) and set_thread_area(2) describe it, 16 bytes */
struct user_desc {
	uint32_t entry_number;
	uint32_t base_addr;
	uint32_t limit;
	uint32_t seg_32bit:1;
	uint32_t contents:2;           /* 0 data, 1 a stack, 2 and 3 code */
	uint32_t read_exec_only:1;
	uint32_t limit_in_pages:1;
	uint32_t seg_not_present:1;
	uint32_t useable:1;
	uint32_t lm:1;
};

/* the pattern a caller writes to free an entry */
static inline int user_desc_empty(const struct user_desc *u)
{
	return !u->base_addr && !u->limit && !u->contents && u->read_exec_only &&
	       !u->seg_32bit && !u->limit_in_pages && u->seg_not_present &&
	       !u->useable && !u->lm;
}

#endif
