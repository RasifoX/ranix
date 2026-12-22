/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/hal.h>
#include <kernel/smp.h>
#include <kernel/kprintf.h>
#include <kernel/board.h>
#include <kernel/fdt.h>
#include <kernel/lib/string.h>
#include <drivers/irqchip/irqchip.h>
#include <asm/mmu.h>
#include <asm/cpu.h>
#include <asm/cpufeature.h>
#include <asm/tlb.h>

#define PSCI_CPU_ON  0xC4000003UL
#define NO_CPU       (~0UL)

/* The CPUs by slot (kernel/smp.c): the one that booted, then the others in the device
 * tree's order, each by the affinity fields of its MPIDR. A secondary CPU looks its slot
 * up here with its MMU off (boot.S), so the table is where .bss.boot is. */
__attribute__((section(".bss.boot"))) uint64_t cpu_slots[MAX_CPUS];
static uint64_t slot_release[MAX_CPUS];      /* a spin table's entry; 0: PSCI starts it */
static uint64_t cpu_affinity[MAX_CPUS];      /* by CPU number */

uint64_t arch_cpu_affinity(int cpu_id) { return cpu_affinity[cpu_id]; }

uint64_t arch_cpu_affinity_self(void)
{
	uint64_t m;
	__asm__ volatile("mrs %0, mpidr_el1" : "=r"(m));
	return m & MPIDR_AFFINITY;
}

/* The device tree's CPU nodes. The page tables must be in memory, not just in this
 * CPU's cache, before a secondary walks them with its caches off. */
int arch_smp_cpu_count(void)
{
	int n = 1, cpus = fdt_find(fdt_next(-1), "cpus");
	uint64_t me = arch_cpu_affinity_self();
	for (int i = 0; i < MAX_CPUS; i++) cpu_slots[i] = NO_CPU;
	cpu_slots[0] = cpu_affinity[0] = me;
	for (int c = fdt_child(cpus, -1); c >= 0 && n < MAX_CPUS; c = fdt_child(cpus, c)) {
		uint32_t len;
		const char *type = fdt_prop(c, "device_type", NULL), *status = fdt_prop(c, "status", NULL);
		const void *reg = fdt_prop(c, "reg", &len);
		if (!type || strcmp(type, "cpu") || !reg || (len != 4 && len != 8)) continue;
		if (status && strncmp(status, "fail", 4) == 0) continue;     /* "disabled" waits to be started */
		uint64_t affinity = fdt_cells(reg, len / 4) & MPIDR_AFFINITY;
		if (affinity == me) continue;
		const void *release = fdt_prop(c, "cpu-release-addr", &len);
		slot_release[n] = release && (len == 4 || len == 8) ? fdt_cells(release, len / 4) : 0;
		cpu_slots[n++] = affinity;
	}
	arch_clean_dcache((uintptr_t)cpu_slots, sizeof cpu_slots);
	mmu_clean_tables_poc();
	if (tlb_cpus_init(n)) kprintf(KERN_WARN "smp: no memory for TLB tags, every switch flushes\n");
	return n;
}

int arch_smp_cpu_assign(int id, int slot)
{
	cpu_affinity[id] = cpu_slots[slot];
	return 0;
}

void arch_smp_boot_cpu(int slot)
{
	uint64_t entry_phys = (uint64_t)secondary_trampoline;

	/* Prefer the spin-table release address the firmware actually published
	 * in the DTB (dynamic, per-board); fall back to the board's static hint. */
	const board_config_t *board = board_get_config();
	const size_t hints = sizeof board->smp_release_addr / sizeof board->smp_release_addr[0];
	uint64_t rel = slot_release[slot];
	if (!rel && (size_t)slot < hints) rel = board->smp_release_addr[slot];

	if (rel) {
		/* Spin-table (some Pi4 firmware): the secondary spins with caches/MMU
		 * off, polling its release address. Publish the entry point to the
		 * point of coherency, then wake it with SEV. */
		volatile uint64_t *at = (volatile uint64_t *)PHYS_TO_VIRT(rel);
		*at = entry_phys;
		__asm__ volatile("dc cvac, %0\n dsb sy\n sev\n" :: "r"(at) : "memory");
		return;
	}

	/* PSCI CPU_ON. Conduit comes from the DTB /psci method: real Pi4 firmware
	 * provides PSCI at EL3 via SMC; QEMU virt uses HVC. (Ranix took over EL2,
	 * so hvc on Pi4 would trap into our own empty EL2 vector — must use smc.) */
	register uint64_t r0 __asm__("x0") = PSCI_CPU_ON;
	register uint64_t r1 __asm__("x1") = cpu_slots[slot];
	register uint64_t r2 __asm__("x2") = entry_phys;
	register uint64_t r3 __asm__("x3") = 0;
	if (fdt_get_info()->psci_use_smc)
		__asm__ volatile("smc #0" : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3) :: "memory");
	else
		__asm__ volatile("hvc #0" : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3) :: "memory");
}

void arch_secondary_init(int cpu_id)
{
	/* all_cpus[cpu_id] is already set by secondary_cpu_main */
	cpu_context_t *cpu = all_cpus[cpu_id];
	__asm__ volatile("msr tpidr_el1, %0" :: "r"(cpu));

	/* Install exception vector table */
	exceptions_init();

	uint64_t cpacr;
	__asm__ volatile("mrs %0, cpacr_el1" : "=r"(cpacr));
	cpacr |= (0x3ULL << 20);
	__asm__ volatile("msr cpacr_el1, %0" :: "r"(cpacr));
	__asm__ volatile("isb");
	cpu_features_init(cpu_id);
}

/* what this CPU stored before (a queued task, a flag) is there when the other looks */
void arch_smp_ipi_send(int cpu_id)
{
	__asm__ volatile("dsb ishst" ::: "memory");
	irqchip_ipi(cpu_id);
}

/* No NMI here: the ordinary IPI, which a CPU spinning with interrupts off does
 * not take (smp_ipi_handler calls kpanic_stop_check) */
int arch_smp_stop_others(void)
{
	int me = (int)arch_get_cpu_ctx()->cpu_id;
	for (int i = 0; i < smp_ncpus; i++)
		if (i != me) arch_smp_ipi_send(i);
	return 0;   /* an interrupt: one with interrupts off runs on */
}

void arch_smp_ipi_ack(void)
{
	/* EOI for SGI is handled by the GIC irq_dispatch path */
}

/* the 4-level L0 roots the trampoline loads into TTBR0/TTBR1 */
void arch_smp_ap_roots(uint64_t *root0, uint64_t *root1)
{
	*root0 = (uint64_t)kernel_l0;
	*root1 = (uint64_t)kernel_l0_high;
}
