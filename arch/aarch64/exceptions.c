/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
    #include <arch/aarch64/exceptions.h>
    #include <kernel/kprintf.h>
    #include <kernel/proc.h>
    #include <kernel/hal.h>
    #include <kernel/extable.h>
    #include <kernel/mm/vm.h>
    #include <asm/cpu.h>


    void exceptions_init(void)
    {
        uint64_t vbar = (uint64_t)exception_vectors;
        if (vbar & 0x7FF)
            kpanic("vector table not 2048-byte aligned");
        __asm__ volatile("msr vbar_el1, %0; isb" :: "r"(vbar));
    }

    /* ESR_EL1 exception class descriptions */
    static const char *ec_name(uint32_t ec)
    {
        switch (ec) {
        case 0x01: return "WF* trap";
        case 0x07: return "SVE/SIMD access";
        case 0x0E: return "illegal execution state";
        case 0x15: return "SVC (AArch64)";
        case 0x20: return "instruction abort (EL0)";
        case 0x21: return "instruction abort (EL1)";
        case 0x22: return "PC alignment fault";
        case 0x24: return "data abort (EL0)";
        case 0x25: return "data abort (EL1)";
        case 0x26: return "SP alignment fault";
        case 0x30: return "breakpoint (EL0)";
        case 0x31: return "breakpoint (EL1)";
        case 0x32: return "software step (EL0)";
        case 0x33: return "software step (EL1)";
        case 0x34: return "watchpoint (EL0)";
        case 0x35: return "watchpoint (EL1)";
        default:   return "unknown";
        }
    }

    void sync_dispatch(arch_context_t *tf)
    {
        uint64_t esr, elr, far;
        __asm__ volatile("mrs %0, esr_el1"  : "=r"(esr));
        __asm__ volatile("mrs %0, elr_el1"  : "=r"(elr));
        __asm__ volatile("mrs %0, far_el1"  : "=r"(far));

        uint32_t ec  = (uint32_t)(esr >> 26) & 0x3F;
        uint32_t iss = (uint32_t)(esr & 0x1FFFFFF);

        int fault_bus = 0;   /* past a regular file's end: SIGBUS, as x86 (c1232) */
        if (ec == 0x20 || ec == 0x24 || ec == 0x25) {
            int is_write = (iss & (1 << 6)) != 0;
            uint32_t dfsc = iss & 0x3F;
            /* Translation fault (0x04-0x07) or Permission fault (0x0C-0x0F) */
            if ((dfsc >= 0x04 && dfsc <= 0x07) || (dfsc >= 0x0C && dfsc <= 0x0F)) {
                int fr = vm_handle_fault_irq(far, is_write, (tf->spsr & 0x80) == 0);   /* PSTATE.I */
                if (fr == 0) return;
                fault_bus = fr == VM_FAULT_SIGBUS;
            }
        }

        process_t *p = task_current();

        /* Classify by the faulting exception level (SPSR), NOT by the ELR value:
         * a kernel control-flow corruption can branch to a low (user-range)
         * address, and keying off "elr < kernel base" would misreport that EL1
         * fault as a user segfault and kill a random process instead of panicking.
         * EL0 fault → the process's signal (task_force_fault); EL1 → fall through
         * to panic_report. */
        if ((tf->spsr & 0xF) == 0) {
            kprintf(KERN_WARN "fault: segfault pid=%d (%s) elr=0x%llx far=0x%llx ec=0x%x iss=0x%x\n",
                    (int)p->pid, p->name, elr, far, ec, iss);
            kprintf(KERN_WARN "fault: x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx\n",
                    tf->regs[0], tf->regs[1], tf->regs[2], tf->regs[3]);
            kprintf(KERN_WARN "fault: x20=0x%llx x21=0x%llx fp=0x%llx lr=0x%llx sp=0x%llx\n",
                    tf->regs[20], tf->regs[21], tf->regs[29], tf->regs[30], tf->sp);
            {
              uint64_t fpa = (p && p->vm) ? arch_vm_get_paddr(p->vm->root, far & ~0xFFFUL) : 0;
              int hasvma = 0;
              for (vma_t *v = (p && p->vm) ? p->vm->vmas : 0; v; v = v->next)
                  if (far >= v->vaddr && far < v->vaddr + v->size) { hasvma = 1; break; }
              kprintf(KERN_WARN "fault: far pte_pa=0x%llx vma=%d\n", fpa, hasvma); }
            /* Walk frame pointer chain to get call stack */
            uint64_t fp = tf->regs[29];
            for (int _i = 0; _i < 6 && fp && fp < 0xFFFF000000000000UL && (fp & 7) == 0; _i++) {
                /* The faulting fp may itself be the bad pointer — never deref it
                 * blind, or the stack walk faults in EL1 and turns a survivable
                 * user segfault into a kernel panic. */
                if (!access_ok((void *)fp, 16) || !user_pages_mapped((void *)fp, 16)) break;
                uaccess_begin();
                uint64_t saved_fp  = *(uint64_t *)fp;
                uint64_t saved_lr  = *(uint64_t *)(fp + 8);
                uaccess_end();
                kprintf(KERN_WARN "fault: frame[%d] fp=0x%llx lr=0x%llx\n", _i, saved_fp, saved_lr);
                if (!saved_fp || saved_fp == fp) break;
                fp = saved_fp;
            }
            {
                int sig = SIGSEGV, code = 0x80;   /* SI_KERNEL */
                uint64_t addr = far;
                if (ec == 0x20 || ec == 0x24) {
                    uint32_t dfsc = iss & 0x3F;
                    code = (dfsc >= 0x0C && dfsc <= 0x0F) ? 2 /* SEGV_ACCERR */ : 1 /* SEGV_MAPERR */;
                    if (fault_bus) { sig = SIGBUS; code = 2 /* BUS_ADRERR */; }
                } else if (ec == 0x22 || ec == 0x26) {
                    sig = SIGBUS;  code = 1 /* BUS_ADRALN */;
                } else if (ec == 0x00 || ec == 0x0E) {
                    sig = SIGILL;  code = 1 /* ILL_ILLOPC */;  addr = elr;
                } else if (ec == 0x3C) {
                    sig = SIGTRAP; code = 1 /* TRAP_BRKPT */;  addr = elr;
                }
                task_force_fault(tf, sig, code, addr, esr, ec);
                return;
            }
        }

        unsigned long fixup = search_extable(elr);
        if (fixup) {
            tf->elr = fixup;
            return;
        }

        panic_report(ec_name(ec), tf);
    }

/* ── panic screen: what a fault looks like here ─────────────────────────── */
static uint64_t panic_esr, panic_far;

void arch_panic_snapshot(void)
{
	__asm__ volatile("mrs %0, far_el1" : "=r"(panic_far));
	__asm__ volatile("mrs %0, esr_el1" : "=r"(panic_esr));
}

/* Synchronous abort: decode ESR into the kind of fault and the access. */
void arch_panic_fault(arch_context_t *ctx, uint64_t sp, int compact, int tiny)
{
    uint64_t esr = panic_esr, far = panic_far;
    if (ctx) {
        kprintf("  fault   ESR 0x%08llx  FAR 0x%016llx\n", esr, far);
        uint32_t ec2 = (uint32_t)(esr >> 26) & 0x3F;
        if (ec2 == 0x20 || ec2 == 0x21 || ec2 == 0x24 || ec2 == 0x25) {
            uint32_t fsc = (uint32_t)esr & 0x3F;
            int      lvl = fsc & 3, has_lvl = 0, is_perm = 0;
            const char *kind;
            if      (fsc <= 0x03)                 { kind = "address size fault"; has_lvl = 1; }
            else if (fsc <= 0x07)                 { kind = "translation fault";  has_lvl = 1; }
            else if (fsc >= 0x08 && fsc <= 0x0B)  { kind = "access flag fault";  has_lvl = 1; }
            else if (fsc >= 0x0C && fsc <= 0x0F)  { kind = "permission fault";   has_lvl = 1; is_perm = 1; }
            else if (fsc == 0x10)                   kind = "external abort";
            else if (fsc == 0x21)                   kind = "alignment fault";
            else                                    kind = "fault";
            int is_fetch = (ec2 == 0x20 || ec2 == 0x21);
            int is_write = !is_fetch && (esr & (1u << 6));
            if (!tiny) {
                kprintf("  decode  %s", kind);
                if (has_lvl) kprintf(" L%d", lvl);
                kprintf(" \xc2\xb7 %s\n", is_fetch ? "instruction fetch" : (is_write ? "write" : "read"));
            }
            panic_fault_detail(far, sp, is_write, is_perm, is_fetch, compact, tiny);
        }
    }
}

void arch_panic_registers(arch_context_t *ctx, int tiny)
{
    kprintf("    ELR %016llx SP %016llx PSTATE %08llx\n", ctx->elr, ctx->sp, ctx->spsr);
    if (!tiny)
        for (int i = 0; i < 31; i += 4) {
            kprintf("    ");
            for (int j = i; j < i + 4 && j < 31; j++)
                kprintf("X%02d %016llx ", j, ctx->regs[j]);
            kprintf("\n");
        }
}
