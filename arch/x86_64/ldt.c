/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── modify_ldt(2): the per-process Local Descriptor Table on x86_64 ───────
 * Linux keeps an LDT per address space for programs that load their own code
 * and data segments (Wine's 16-bit code, DOSEMU, some old threading
 * libraries). Ranix runs every task on the flat GDT segments and never loads
 * an LDT, so every task's LDT is empty, as a Linux task's is until it writes
 * one:
 *   func 0 reads it: 0 bytes, Linux's answer while no LDT exists.
 *   func 2 reads the "default LDT": up to 128 zero bytes, as Linux.
 *   func 1 and 0x11 write one entry (struct user_desc, 16 bytes). The checks
 *   are Linux's (size, address, entry number, contents 3); clearing an entry
 *   succeeds, as there is nothing to clear. Installing a real descriptor is
 *   EINVAL: a segment the CPU would never see is worse than a clear refusal,
 *   and EINVAL is what Linux itself answers for a descriptor it will not
 *   install (16-bit segments switched off, contents 3). Callers already
 *   handle it: Wine reports the missing LDT and runs 32/64-bit code.
 * Any other func is ENOSYS, as Linux. The ABI's result is an int: Linux
 * returns it as (unsigned int), the upper half of rax clear, so an error is
 * 0xffffffea and not -22 as a long, and callers cast it to int. Loading real LDTs (a GDT slot per CPU,
 * lldt on switch, refreshing CPUs when an entry changes) can come later
 * behind this same interface.
 * ───────────────────────────────────────────────────────────────────────── */
#include <kernel/hal.h>
#include <kernel/errno.h>
#include <kernel/lib/string.h>
#include <uapi/types.h>
#include <asm/syscall_legacy.h>

#define LDT_ENTRIES      8192          /* Linux: 13 selector index bits */
#define LDT_DEFAULT_SIZE 128           /* what Linux's read of the default LDT zeroes, at most */

struct user_desc {                     /* Linux's <asm/ldt.h> layout, 16 bytes */
	uint32_t entry_number;
	uint32_t base_addr;
	uint32_t limit;
	uint32_t seg_32bit:1;
	uint32_t contents:2;
	uint32_t read_exec_only:1;
	uint32_t limit_in_pages:1;
	uint32_t seg_not_present:1;
	uint32_t useable:1;
	uint32_t lm:1;
};

/* Linux's LDT_empty: the all-clear pattern a caller writes to free an entry */
static int ldt_empty(const struct user_desc *u)
{
	return !u->base_addr && !u->limit && !u->contents && u->read_exec_only &&
	       !u->seg_32bit && !u->limit_in_pages && u->seg_not_present &&
	       !u->useable && !u->lm;
}

static long ldt_write(const void *ptr, unsigned long bytecount, int oldmode)
{
	struct user_desc u;
	if (bytecount != sizeof u) return -EINVAL;
	if (copy_from_user(&u, ptr, sizeof u)) return -EFAULT;
	if (u.entry_number >= LDT_ENTRIES) return -EINVAL;
	if (u.contents == 3 && (oldmode || !u.seg_not_present)) return -EINVAL;
	/* the old interface also clears with a zero base and limit */
	if ((oldmode && !u.base_addr && !u.limit) || ldt_empty(&u)) return 0;
	return -EINVAL;
}

static long ldt_read_default(void *ptr, unsigned long bytecount)
{
	static const uint8_t zero[LDT_DEFAULT_SIZE];
	if (bytecount > LDT_DEFAULT_SIZE) bytecount = LDT_DEFAULT_SIZE;
	if (copy_to_user(ptr, zero, bytecount)) return -EFAULT;
	return (long)bytecount;
}

long sys_modify_ldt(int func, void *ptr, unsigned long bytecount)
{
	long r;
	switch (func) {
	case 0:    r = 0; break;                         /* no LDT: nothing to read */
	case 1:    r = ldt_write(ptr, bytecount, 1); break;
	case 2:    r = ldt_read_default(ptr, bytecount); break;
	case 0x11: r = ldt_write(ptr, bytecount, 0); break;
	default:   r = -ENOSYS; break;
	}
	return (long)(unsigned int)r;
}
