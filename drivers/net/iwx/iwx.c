/* SPDX-License-Identifier: ISC AND BSD-3-Clause */
/*
 * Adapted for Ranix from OpenBSD sys/dev/pci/if_iwx.c, revision 1.230
 * (2026/09/19), OpenBSD git mirror commit 65596250e064. The Intel parts are
 * used under the BSD licence of the two they are offered under. What was
 * changed: drivers/net/iwx/NOTICE. The notices of the original:
 */
/*
 * Copyright (c) 2014, 2016 genua gmbh <info@genua.de>
 *   Author: Stefan Sperling <stsp@openbsd.org>
 * Copyright (c) 2014 Fixup Software Ltd.
 * Copyright (c) 2017, 2019, 2020 Stefan Sperling <stsp@openbsd.org>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*-
 * Based on BSD-licensed source modules in the Linux iwlwifi driver,
 * which were used as the reference documentation for this implementation.
 *
 ******************************************************************************
 *
 * This file is provided under a dual BSD/GPLv2 license.  When using or
 * redistributing this file, you may do so under either license.
 *
 * GPL LICENSE SUMMARY
 *
 * Copyright(c) 2017 Intel Deutschland GmbH
 * Copyright(c) 2018 - 2019 Intel Corporation
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of version 2 of the GNU General Public License as
 * published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * BSD LICENSE
 *
 * Copyright(c) 2017 Intel Deutschland GmbH
 * Copyright(c) 2018 - 2019 Intel Corporation
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 *  * Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *  * Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 *  * Neither the name Intel Corporation nor the names of its
 *    contributors may be used to endorse or promote products derived
 *    from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 *****************************************************************************
 */

/*-
 * Copyright (c) 2007-2010 Damien Bergamini <damien.bergamini@free.fr>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/* The card: its registers, its memory, the send and receive rings, commands to
 * the firmware, the interrupt. Only the AX210 family with the MAC named "So"
 * (AX211 and its like) is here; what OpenBSD does for the others is left out. */
#include "iwx_var.h"
#include <kernel/init.h>
#include <kernel/irq.h>
#include <kernel/proc.h>
#include <kernel/time.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/vm.h>
#include <asm/mmu.h>

/* the interrupt handler gets no argument: one card */
static struct iwx_softc *iwx_card;

/* ---- memory ---- */

int
iwx_dma_contig_alloc(struct iwx_dma_info *dma, uint32_t size)
{
	int order = 0;
	void *phys;

	while (((uint32_t)4096 << order) < size) {
		if (++order > 10)
			return -EINVAL;
	}
	phys = buddy_alloc(order);
	if (!phys)
		return -ENOMEM;
	dma->paddr = (uint64_t)phys;
	dma->vaddr = (uint8_t *)PHYS_TO_VIRT(dma->paddr);
	dma->size = size;
	dma->order = order;
	memset(dma->vaddr, 0, (size_t)4096 << order);
	return 0;
}

/* Only after iwx_stop_device: the card does not write to it any more. If it
 * could not be stopped, the memory is not given to anybody else. */
void
iwx_dma_contig_free(struct iwx_softc *sc, struct iwx_dma_info *dma)
{
	if (dma->vaddr && !sc->leak)
		buddy_free(dma->paddr, dma->order);
	dma->vaddr = NULL;
	dma->paddr = 0;
}

/* ---- registers ---- */

static void
iwx_delay(uint32_t us)
{
	uint64_t end = mono_ns() + (uint64_t)us * 1000;

	if (us >= 1000 && may_sleep()) {
		ksleep_ms(howmany(us, 1000));
		return;
	}
	while (mono_ns() < end)
		cpu_relax();
}

static int
iwx_poll_bit(struct iwx_softc *sc, int reg, uint32_t bits, uint32_t mask, int timo)
{
	uint64_t end = mono_ns() + (uint64_t)timo * 1000;

	for (;;) {
		int late = mono_ns() >= end;
		if ((IWX_READ(sc, reg) & mask) == (bits & mask))
			return 1;
		if (late)
			return 0;
		iwx_delay(10);
	}
}

/* The card's inner registers: an address, then the data, so they belong to the
 * task that holds the radio. The card must be awake: iwx_nic_lock. */
static uint32_t
iwx_read_prph(struct iwx_softc *sc, uint32_t addr)
{
	IWX_WRITE(sc, IWX_HBUS_TARG_PRPH_RADDR, (addr & 0x00ffffff) | (3 << 24));
	return IWX_READ(sc, IWX_HBUS_TARG_PRPH_RDAT);
}

static void
iwx_write_prph(struct iwx_softc *sc, uint32_t addr, uint32_t val)
{
	IWX_WRITE(sc, IWX_HBUS_TARG_PRPH_WADDR, (addr & 0x00ffffff) | (3 << 24));
	IWX_WRITE(sc, IWX_HBUS_TARG_PRPH_WDAT, val);
}

#define IWX_UMAC_PRPH_OFFSET 0x300000

static uint32_t
iwx_read_umac_prph(struct iwx_softc *sc, uint32_t addr)
{
	return iwx_read_prph(sc, addr + IWX_UMAC_PRPH_OFFSET);
}

void
iwx_write_umac_prph(struct iwx_softc *sc, uint32_t addr, uint32_t val)
{
	iwx_write_prph(sc, addr + IWX_UMAC_PRPH_OFFSET, val);
}

int
iwx_nic_lock(struct iwx_softc *sc)
{
	if (sc->sc_nic_locks > 0) {
		sc->sc_nic_locks++;
		return 1;
	}
	IWX_SETBITS(sc, IWX_CSR_GP_CNTRL, IWX_CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ);
	iwx_delay(2);
	if (iwx_poll_bit(sc, IWX_CSR_GP_CNTRL, IWX_CSR_GP_CNTRL_REG_VAL_MAC_ACCESS_EN,
	    IWX_CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY |
	    IWX_CSR_GP_CNTRL_REG_FLAG_GOING_TO_SLEEP, 150000)) {
		sc->sc_nic_locks++;
		return 1;
	}
	iwx_err("the card does not wake up (GP_CNTRL 0x%08x)\n", IWX_READ(sc, IWX_CSR_GP_CNTRL));
	return 0;
}

void
iwx_nic_unlock(struct iwx_softc *sc)
{
	if (sc->sc_nic_locks > 0 && --sc->sc_nic_locks == 0)
		IWX_CLRBITS(sc, IWX_CSR_GP_CNTRL, IWX_CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ);
}

static int
iwx_read_mem(struct iwx_softc *sc, uint32_t addr, uint32_t *vals, int dwords)
{
	if (!iwx_nic_lock(sc))
		return -EBUSY;
	IWX_WRITE(sc, IWX_HBUS_TARG_MEM_RADDR, addr);
	for (int i = 0; i < dwords; i++)
		vals[i] = IWX_READ(sc, IWX_HBUS_TARG_MEM_RDAT);
	iwx_nic_unlock(sc);
	return 0;
}

/* ---- rings ---- */

static void
iwx_free_tx_ring(struct iwx_softc *sc, struct iwx_tx_ring *ring)
{
	iwx_dma_contig_free(sc, &ring->desc_dma);
	iwx_dma_contig_free(sc, &ring->cmd_dma);
	iwx_dma_contig_free(sc, &ring->bc_tbl);
	for (size_t i = 0; i < nitems(ring->body); i++)
		iwx_dma_contig_free(sc, &ring->body[i]);
}

static int
iwx_alloc_tx_ring(struct iwx_tx_ring *ring, int qid)
{
	int err;

	ring->qid = qid;
	err = iwx_dma_contig_alloc(&ring->desc_dma,
	    IWX_TX_RING_COUNT * sizeof(struct iwx_tfh_tfd));
	if (!err)
		err = iwx_dma_contig_alloc(&ring->bc_tbl,
		    sizeof(struct iwx_gen3_bc_tbl_entry) * IWX_TFD_QUEUE_BC_SIZE_GEN3_AX210);
	if (!err)
		err = iwx_dma_contig_alloc(&ring->cmd_dma,
		    IWX_TX_RING_COUNT * sizeof(struct iwx_device_cmd));
	for (int i = 0; !err && qid != IWX_DQA_CMD_QUEUE && i < IWX_TX_BODIES; i++)
		err = iwx_dma_contig_alloc(&ring->body[i], 4096);
	ring->desc = (struct iwx_tfh_tfd *)ring->desc_dma.vaddr;
	ring->cmd = (struct iwx_device_cmd *)ring->cmd_dma.vaddr;
	return err;
}

/* with sc->lock, or before the card runs */
void
iwx_reset_tx_ring(struct iwx_tx_ring *ring)
{
	memset(ring->data, 0, sizeof(ring->data));
	memset(ring->bc_tbl.vaddr, 0, ring->bc_tbl.size);
	memset(ring->desc_dma.vaddr, 0, ring->desc_dma.size);
	ring->queued = 0;
	ring->cur = ring->cur_hw = 0;
	ring->tail = ring->tail_hw = 0;
}

static void
iwx_free_rx_ring(struct iwx_softc *sc, struct iwx_rx_ring *ring)
{
	iwx_dma_contig_free(sc, &ring->free_desc_dma);
	iwx_dma_contig_free(sc, &ring->stat_dma);
	iwx_dma_contig_free(sc, &ring->used_desc_dma);
	for (int i = 0; i < IWX_RX_MQ_RING_COUNT; i++)
		iwx_dma_contig_free(sc, &ring->buf[i]);
}

static int
iwx_alloc_rx_ring(struct iwx_rx_ring *ring)
{
	int err;

	err = iwx_dma_contig_alloc(&ring->free_desc_dma,
	    sizeof(struct iwx_rx_transfer_desc) * IWX_RX_MQ_RING_COUNT);
	if (!err)
		err = iwx_dma_contig_alloc(&ring->stat_dma, sizeof(uint16_t));
	if (!err)
		err = iwx_dma_contig_alloc(&ring->used_desc_dma,
		    sizeof(struct iwx_rx_completion_desc) * IWX_RX_MQ_RING_COUNT);
	for (int i = 0; !err && i < IWX_RX_MQ_RING_COUNT; i++)
		err = iwx_dma_contig_alloc(&ring->buf[i], IWX_RBUF_SIZE);
	return err;
}

/* put buffer rbid at place idx of the ring of free ones */
static void
iwx_update_rx_desc(struct iwx_rx_ring *ring, int idx, int rbid)
{
	struct iwx_rx_transfer_desc *desc = (struct iwx_rx_transfer_desc *)ring->free_desc_dma.vaddr;

	desc[idx].rbid = htole16(rbid);
	desc[idx].addr = htole64(ring->buf[rbid].paddr);
}

static void
iwx_disable_rx_dma(struct iwx_softc *sc)
{
	if (!iwx_nic_lock(sc))
		return;
	iwx_write_umac_prph(sc, IWX_RFH_RXF_DMA_CFG_GEN3, 0);
	for (int n = 0; n < 1000; n++) {
		if (iwx_read_umac_prph(sc, IWX_RFH_GEN_STATUS_GEN3) & IWX_RXF_DMA_IDLE)
			break;
		iwx_delay(10);
	}
	iwx_nic_unlock(sc);
}

static void
iwx_free_all(struct iwx_softc *sc)
{
	iwx_dma_contig_free(sc, &sc->ctxt_info_dma);
	iwx_dma_contig_free(sc, &sc->prph_scratch_dma);
	iwx_dma_contig_free(sc, &sc->prph_info_dma);
	iwx_dma_contig_free(sc, &sc->bigcmd);
	for (int i = 0; i < IWX_NRINGS; i++)
		iwx_free_tx_ring(sc, &sc->txq[i]);
	iwx_free_rx_ring(sc, &sc->rxq);
}

static int
iwx_alloc_all(struct iwx_softc *sc)
{
	int err;

	/* The card keeps indexes of its own in the second half of the page of
	 * prph_info; nothing here reads them, but it must have a place to write. */
	_Static_assert(sizeof(struct iwx_prph_info) < 2048, "iwx: prph_info");
	err = iwx_dma_contig_alloc(&sc->ctxt_info_dma, sizeof(struct iwx_context_info_gen3));
	if (!err)
		err = iwx_dma_contig_alloc(&sc->prph_scratch_dma, sizeof(struct iwx_prph_scratch));
	if (!err)
		err = iwx_dma_contig_alloc(&sc->prph_info_dma, 4096);
	if (!err)
		err = iwx_dma_contig_alloc(&sc->bigcmd, 4096);
	for (int i = 0; !err && i < IWX_NRINGS; i++)
		err = iwx_alloc_tx_ring(&sc->txq[i], i);
	if (!err)
		err = iwx_alloc_rx_ring(&sc->rxq);
	if (err)
		iwx_free_all(sc);
	return err;
}

/* ---- interrupts: which causes are let through (a set bit masks one) ---- */

static void
iwx_int_mask(struct iwx_softc *sc, uint32_t fh, uint32_t hw)
{
	uint64_t f = spin_lock_irq(&sc->lock);

	sc->sc_fh_mask = fh;
	sc->sc_hw_mask = hw;
	IWX_WRITE(sc, IWX_CSR_MSIX_FH_INT_MASK_AD, ~fh);
	IWX_WRITE(sc, IWX_CSR_MSIX_HW_INT_MASK_AD, ~hw);
	spin_unlock_irq(&sc->lock, f);
}

void
iwx_enable_interrupts(struct iwx_softc *sc)
{
	iwx_int_mask(sc, sc->sc_fh_init_mask, sc->sc_hw_init_mask);
}

/* the firmware starts: its word that it lives, and the notification of it */
void
iwx_enable_fwload_interrupt(struct iwx_softc *sc)
{
	iwx_int_mask(sc, sc->sc_fh_init_mask, IWX_MSIX_HW_INT_CAUSES_REG_ALIVE |
	    IWX_MSIX_HW_INT_CAUSES_REG_SW_ERR | IWX_MSIX_HW_INT_CAUSES_REG_SW_ERR_V2 |
	    IWX_MSIX_HW_INT_CAUSES_REG_HW_ERR);
}

static void
iwx_check_rfkill(struct iwx_softc *sc)
{
	/* the bit is set while the switch lets the radio run */
	int off = !(IWX_READ(sc, IWX_CSR_GP_CNTRL) & IWX_CSR_GP_CNTRL_REG_FLAG_HW_RF_KILL_SW);

	if (off)
		__atomic_or_fetch(&sc->sc_flags, IWX_FLAG_RFKILL, __ATOMIC_RELAXED);
	else
		__atomic_and_fetch(&sc->sc_flags, ~IWX_FLAG_RFKILL, __ATOMIC_RELAXED);
	sc->w.rfkill_hard = off;
}

/* every cause to vector 0 of the MSI-X table */
static void
iwx_conf_msix_hw(struct iwx_softc *sc)
{
	static const uint8_t causes[] = {
		IWX_MSIX_IVAR_CAUSE_D2S_CH0_NUM, IWX_MSIX_IVAR_CAUSE_D2S_CH1_NUM,
		IWX_MSIX_IVAR_CAUSE_S2D, IWX_MSIX_IVAR_CAUSE_FH_ERR,
		IWX_MSIX_IVAR_CAUSE_REG_ALIVE, IWX_MSIX_IVAR_CAUSE_REG_WAKEUP,
		IWX_MSIX_IVAR_CAUSE_REG_RESET_DONE, IWX_MSIX_IVAR_CAUSE_REG_CT_KILL,
		IWX_MSIX_IVAR_CAUSE_REG_RF_KILL, IWX_MSIX_IVAR_CAUSE_REG_PERIODIC,
		IWX_MSIX_IVAR_CAUSE_REG_SW_ERR, IWX_MSIX_IVAR_CAUSE_REG_SW_ERR_V2,
		IWX_MSIX_IVAR_CAUSE_REG_SCD, IWX_MSIX_IVAR_CAUSE_REG_FH_TX,
		IWX_MSIX_IVAR_CAUSE_REG_HW_ERR, IWX_MSIX_IVAR_CAUSE_REG_HAP,
	};

	if (iwx_nic_lock(sc)) {
		iwx_write_umac_prph(sc, IWX_UREG_CHICK, IWX_UREG_CHICK_MSIX_ENABLE);
		iwx_nic_unlock(sc);
	}
	IWX_WRITE(sc, IWX_CSR_MSIX_FH_INT_MASK_AD, ~0u);
	IWX_WRITE(sc, IWX_CSR_MSIX_HW_INT_MASK_AD, ~0u);
	IWX_WRITE_1(sc, IWX_CSR_MSIX_RX_IVAR(0), IWX_MSIX_NON_AUTO_CLEAR_CAUSE);
	IWX_WRITE_1(sc, IWX_CSR_MSIX_RX_IVAR(1), IWX_MSIX_NON_AUTO_CLEAR_CAUSE);
	for (size_t i = 0; i < nitems(causes); i++)
		IWX_WRITE_1(sc, IWX_CSR_MSIX_IVAR(causes[i]), IWX_MSIX_NON_AUTO_CLEAR_CAUSE);

	sc->sc_fh_init_mask = IWX_MSIX_FH_INT_CAUSES_Q0 | IWX_MSIX_FH_INT_CAUSES_Q1 |
	    IWX_MSIX_FH_INT_CAUSES_D2S_CH0_NUM | IWX_MSIX_FH_INT_CAUSES_D2S_CH1_NUM |
	    IWX_MSIX_FH_INT_CAUSES_S2D | IWX_MSIX_FH_INT_CAUSES_FH_ERR;
	sc->sc_hw_init_mask = IWX_MSIX_HW_INT_CAUSES_REG_ALIVE |
	    IWX_MSIX_HW_INT_CAUSES_REG_WAKEUP | IWX_MSIX_HW_INT_CAUSES_REG_RESET_DONE |
	    IWX_MSIX_HW_INT_CAUSES_REG_CT_KILL | IWX_MSIX_HW_INT_CAUSES_REG_RF_KILL |
	    IWX_MSIX_HW_INT_CAUSES_REG_PERIODIC | IWX_MSIX_HW_INT_CAUSES_REG_SW_ERR |
	    IWX_MSIX_HW_INT_CAUSES_REG_SW_ERR_V2 | IWX_MSIX_HW_INT_CAUSES_REG_SCD |
	    IWX_MSIX_HW_INT_CAUSES_REG_FH_TX | IWX_MSIX_HW_INT_CAUSES_REG_HW_ERR |
	    IWX_MSIX_HW_INT_CAUSES_REG_HAP;
}

/* ---- power up and down ---- */

static int
iwx_set_hw_ready(struct iwx_softc *sc)
{
	int ready;

	IWX_SETBITS(sc, IWX_CSR_HW_IF_CONFIG_REG, IWX_CSR_HW_IF_CONFIG_REG_BIT_NIC_READY);
	ready = iwx_poll_bit(sc, IWX_CSR_HW_IF_CONFIG_REG,
	    IWX_CSR_HW_IF_CONFIG_REG_BIT_NIC_READY,
	    IWX_CSR_HW_IF_CONFIG_REG_BIT_NIC_READY, 50);
	if (ready)
		IWX_SETBITS(sc, IWX_CSR_MBOX_SET_REG, IWX_CSR_MBOX_SET_REG_OS_ALIVE);
	return ready;
}

/* take the card from the management firmware, if that has it */
static int
iwx_prepare_card_hw(struct iwx_softc *sc)
{
	uint64_t end;

	if (iwx_set_hw_ready(sc))
		return 0;
	iwx_delay(1000);
	for (int n = 0; n < 10; n++) {
		IWX_SETBITS(sc, IWX_CSR_HW_IF_CONFIG_REG, IWX_CSR_HW_IF_CONFIG_REG_PREPARE);
		end = mono_ns() + 150000000ull;
		do {
			if (iwx_set_hw_ready(sc))
				return 0;
			iwx_delay(200);
		} while (n == 0 && mono_ns() < end);
		iwx_delay(25000);
	}
	return -ETIMEDOUT;
}

static int
iwx_apm_init(struct iwx_softc *sc)
{
	uint16_t dcsr2;

	/* L0s off (it is not sound on these cards), L1 as it is */
	IWX_SETBITS(sc, IWX_CSR_GIO_CHICKEN_BITS, IWX_CSR_GIO_CHICKEN_BITS_REG_BIT_L1A_NO_L0S_RX);
	/* the longest wait for the host's bus */
	/* an interrupt from the management bus wakes the link */
	IWX_SETBITS(sc, IWX_CSR_HW_IF_CONFIG_REG, IWX_CSR_HW_IF_CONFIG_REG_BIT_HAP_WAKE_L1A);
	IWX_SETBITS(sc, IWX_CSR_GIO_REG, IWX_CSR_GIO_REG_VAL_L0S_DISABLED);
	dcsr2 = pci_read16(sc->pci.bus, sc->pci.dev, sc->pci.fn, (uint8_t)(sc->sc_cap_off + 0x28));
	sc->sc_ltr_enabled = !!(dcsr2 & 0x0400);

	/* powered up; then the clock has to be steady */
	IWX_SETBITS(sc, IWX_CSR_GP_CNTRL, IWX_CSR_GP_CNTRL_REG_FLAG_INIT_DONE);
	if (!iwx_poll_bit(sc, IWX_CSR_GP_CNTRL, IWX_CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY,
	    IWX_CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY, 25000)) {
		iwx_err("the card's clock does not get steady\n");
		return -ETIMEDOUT;
	}
	return 0;
}

static void
iwx_apm_stop(struct iwx_softc *sc)
{
	IWX_SETBITS(sc, IWX_CSR_HW_IF_CONFIG_REG,
	    IWX_CSR_HW_IF_CONFIG_REG_PREPARE | IWX_CSR_HW_IF_CONFIG_REG_ENABLE_PME);
	iwx_delay(1000);
	iwx_delay(5000);

	/* no more writes to the host's memory */
	IWX_SETBITS(sc, IWX_CSR_RESET, IWX_CSR_RESET_REG_FLAG_STOP_MASTER);
	if (!iwx_poll_bit(sc, IWX_CSR_RESET, IWX_CSR_RESET_REG_FLAG_MASTER_DISABLED,
	    IWX_CSR_RESET_REG_FLAG_MASTER_DISABLED, 100))
		iwx_err("the card's bus master does not stop by itself\n");

	IWX_CLRBITS(sc, IWX_CSR_GP_CNTRL, IWX_CSR_GP_CNTRL_REG_FLAG_INIT_DONE);
}

static void
iwx_sw_reset(struct iwx_softc *sc)
{
	IWX_SETBITS(sc, IWX_CSR_RESET, IWX_CSR_RESET_REG_FLAG_SW_RESET);
	iwx_delay(5000);
}

/* Bus mastering is the switch that counts: with it off the card reaches no
 * memory. Off, it waits until what was on the way has arrived. */
static void
iwx_bus_master(struct iwx_softc *sc, int on)
{
	const pci_fn_t *p = &sc->pci;
	uint16_t cmd = pci_read16(p->bus, p->dev, p->fn, PCI_COMMAND);

	cmd = (uint16_t)(on ? cmd | PCI_CMD_MASTER | PCI_CMD_MEM : cmd & ~PCI_CMD_MASTER);
	pci_write16(p->bus, p->dev, p->fn, PCI_COMMAND, cmd);
	if (on)
		return;
	for (int i = 0; i < 100; i++) {
		cmd = pci_read16(p->bus, p->dev, p->fn, PCI_COMMAND);
		if (cmd == 0xffff)
			return;         /* it is not there any more */
		/* device status, transactions pending */
		if (!(cmd & PCI_CMD_MASTER) &&
		    !(pci_read16(p->bus, p->dev, p->fn, (uint8_t)(sc->sc_cap_off + 0x0a)) & 0x20))
			return;
		iwx_delay(1000);
	}
	if (!sc->leak)
		iwx_err("the card does not leave the bus: its memory stays reserved\n");
	sc->leak = 1;
}

int
iwx_start_hw(struct iwx_softc *sc)
{
	int err;

	if (sc->leak)
		return -EIO;
	iwx_bus_master(sc, 1);
	err = iwx_prepare_card_hw(sc);
	if (err) {
		iwx_err("the card does not get ready\n");
		return err;
	}
	iwx_sw_reset(sc);
	err = iwx_apm_init(sc);
	if (err)
		return err;
	iwx_conf_msix_hw(sc);
	iwx_int_mask(sc, 0, 0);
	IWX_SETBITS(sc, IWX_CSR_GP_CNTRL, IWX_CSR_GP_CNTRL_REG_FLAG_RFKILL_WAKE_L1A_EN);
	iwx_check_rfkill(sc);
	return 0;
}

int
iwx_nic_init(struct iwx_softc *sc)
{
	int err = iwx_apm_init(sc);

	if (err)
		return err;
	/* the firmware sets the receive ring up itself, and says when */
	IWX_WRITE_1(sc, IWX_CSR_INT_COALESCING, IWX_HOST_INT_TIMEOUT_DEF);
	IWX_SETBITS(sc, IWX_CSR_MAC_SHADOW_REG_CTRL, 0x800fffff);
	return 0;
}

/* The card off. When this returns it reaches no memory of ours (or sc->leak). */
void
iwx_stop_device(struct iwx_softc *sc)
{
	uint64_t f;

	iwx_int_mask(sc, 0, 0);
	f = spin_lock_irq(&sc->lock);
	sc->up = 0;
	spin_unlock_irq(&sc->lock, f);

	iwx_disable_rx_dma(sc);
	IWX_CLRBITS(sc, IWX_CSR_GP_CNTRL, IWX_CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ);
	sc->sc_nic_locks = 0;
	iwx_apm_stop(sc);
	iwx_sw_reset(sc);
	iwx_bus_master(sc, 0);

	f = spin_lock_irq(&sc->lock);
	sc->rxq.cur = 0;
	*(uint16_t *)sc->rxq.stat_dma.vaddr = 0;
	for (int i = 0; i < IWX_NRINGS; i++)
		iwx_reset_tx_ring(&sc->txq[i]);
	sc->sc_flags &= IWX_FLAG_RFKILL | IWX_FLAG_SCANNING;
	spin_unlock_irq(&sc->lock, f);

	iwx_ctxt_info_free(sc);
	iwx_ctxt_info_free_paging(sc);
}

/* ---- commands ---- */

/* The firmware or the card is not there any more. With sc->lock, any context. */
void
iwx_gone(struct iwx_softc *sc)
{
	if (sc->dead)
		return;
	sc->dead = 1;
	wake_up(&sc->wait);
	if (sc->registered)
		work_queue(&sc->wq, &sc->dead_work);
}

/* Until (*what & bits) == bits. With sc->lock and interrupts off by *f, and so
 * it returns. 0, -ETIMEDOUT, or -EIO when the firmware died. A signal to the
 * task does not end it: the firmware's answer must have its place. */
static int
iwx_wait_locked(struct iwx_softc *sc, const int *what, int bits, uint32_t ms, uint64_t *f)
{
	uint64_t end = mono_ns() + (uint64_t)ms * 1000000;

	while ((__atomic_load_n(what, __ATOMIC_ACQUIRE) & bits) != bits) {
		if (sc->dead)
			return -EIO;
		if (mono_ns() >= end)
			return -ETIMEDOUT;
		if (task_has_actionable_signal()) {
			spin_unlock_irq(&sc->lock, *f);
			ksleep_ms(1);
			*f = spin_lock_irq(&sc->lock);
			continue;
		}
		sleep_on_locked_until_ns(&sc->wait, &sc->lock, *f, end);
		*f = spin_lock_irq(&sc->lock);
	}
	return 0;
}

int
iwx_wait(struct iwx_softc *sc, const int *what, int bits, uint32_t ms)
{
	uint64_t f = spin_lock_irq(&sc->lock);
	int err = iwx_wait_locked(sc, what, bits, ms, &f);

	spin_unlock_irq(&sc->lock, f);
	return err;
}

/* One command, and its answer. The holder of the radio alone sends them, so
 * there is one under way at a time. */
int
iwx_send_cmd(struct iwx_softc *sc, struct iwx_host_cmd *hcmd)
{
	struct iwx_tx_ring *ring = &sc->txq[IWX_DQA_CMD_QUEUE];
	const uint32_t hdrlen = sizeof(struct iwx_cmd_header_wide);
	uint32_t code = hcmd->id, paylen = hcmd->len[0] + hcmd->len[1], tot = hdrlen + paylen;
	struct iwx_device_cmd *cmd;
	struct iwx_tfh_tfd *desc;
	uint64_t paddr, f;
	int err, idx;

	hcmd->resp_len = 0;
	if (paylen > IWX_MAX_CMD_PAYLOAD_SIZE)
		return -EINVAL;
	/* the firmware takes the old commands of group 0 only as the long group's */
	if (iwx_cmd_groupid(code) == 0)
		code = IWX_WIDE_ID(IWX_LONG_GROUP, code);

	f = spin_lock_irq(&sc->lock);
	if (!sc->up || sc->dead) {
		spin_unlock_irq(&sc->lock, f);
		return -EIO;
	}
	idx = ring->cur;
	desc = &ring->desc[idx];
	if (paylen > sizeof(cmd->data_wide)) {
		cmd = (struct iwx_device_cmd *)sc->bigcmd.vaddr;
		paddr = sc->bigcmd.paddr;
	} else {
		cmd = &ring->cmd[idx];
		paddr = ring->cmd_dma.paddr + (uint64_t)idx * sizeof(*cmd);
	}
	memset(cmd, 0, sizeof(*cmd));
	cmd->hdr_wide.opcode = iwx_cmd_opcode(code);
	cmd->hdr_wide.group_id = iwx_cmd_groupid(code);
	cmd->hdr_wide.qid = (uint8_t)ring->qid;
	cmd->hdr_wide.idx = (uint8_t)idx;
	cmd->hdr_wide.length = htole16(paylen);
	cmd->hdr_wide.version = iwx_cmd_version(code);
	for (uint32_t i = 0, off = hdrlen; i < IWX_MAX_CMD_TBS_PER_TFD; i++) {
		if (hcmd->len[i])
			memcpy((uint8_t *)cmd + off, hcmd->data[i], hcmd->len[i]);
		off += hcmd->len[i];
	}

	desc->tbs[0].tb_len = htole16(tot < IWX_FIRST_TB_SIZE ? tot : IWX_FIRST_TB_SIZE);
	desc->tbs[0].addr = htole64(paddr);
	if (tot > IWX_FIRST_TB_SIZE) {
		desc->tbs[1].tb_len = htole16(tot - IWX_FIRST_TB_SIZE);
		desc->tbs[1].addr = htole64(paddr + IWX_FIRST_TB_SIZE);
	}
	desc->num_tbs = htole16(tot > IWX_FIRST_TB_SIZE ? 2 : 1);

	sc->cmd_idx = idx;
	sc->cmd_done = sc->cmd_failed = 0;
	sc->cmd_resp = hcmd->resp;
	sc->cmd_resp_max = hcmd->resp_max;
	ring->cur = (idx + 1) % IWX_TX_RING_COUNT;
	ring->cur_hw = (ring->cur_hw + 1) % IWX_TFD_QUEUE_SIZE_MAX_GEN3;
	smp_wmb();
	IWX_WRITE(sc, IWX_HBUS_TARG_WRPTR, (uint32_t)(ring->qid << 16 | ring->cur_hw));

	err = iwx_wait_locked(sc, &sc->cmd_done, 1, 2000, &f);
	sc->cmd_idx = -1;
	sc->cmd_resp = NULL;
	if (err == -ETIMEDOUT) {
		iwx_err("no answer to command 0x%04x\n", code & 0xffff);
		iwx_gone(sc);
	} else if (!err && sc->cmd_failed) {
		iwx_err("command 0x%04x refused\n", code & 0xffff);
		err = -EIO;
	}
	hcmd->resp_len = err ? 0 : sc->cmd_resp_len;
	spin_unlock_irq(&sc->lock, f);
	return err;
}

int
iwx_send_cmd_pdu(struct iwx_softc *sc, uint32_t id, uint16_t len, const void *data)
{
	struct iwx_host_cmd cmd = { .id = id, .len = { len }, .data = { data } };

	return iwx_send_cmd(sc, &cmd);
}

int
iwx_send_cmd_pdu_status(struct iwx_softc *sc, uint32_t id, uint16_t len,
    const void *data, uint32_t *status)
{
	uint8_t buf[sizeof(struct iwx_rx_packet) + sizeof(struct iwx_cmd_response)]
	    __attribute__((aligned(8)));
	struct iwx_rx_packet *pkt = (struct iwx_rx_packet *)buf;
	struct iwx_host_cmd cmd = {
		.id = id, .len = { len }, .data = { data },
		.resp = pkt, .resp_max = sizeof(buf),
	};
	int err = iwx_send_cmd(sc, &cmd);

	if (!err && cmd.resp_len != sizeof(struct iwx_cmd_response))
		err = -EIO;
	if (!err)
		*status = le32toh(((const struct iwx_cmd_response *)pkt->data)->status);
	return err;
}

/* ---- the interrupt ---- */

static void
iwx_notif_intr(struct iwx_softc *sc)
{
	const struct iwx_rx_completion_desc *used =
	    (const struct iwx_rx_completion_desc *)sc->rxq.used_desc_dma.vaddr;
	struct iwx_rx_ring *ring = &sc->rxq;
	int hw, rbid;

	hw = le16toh(__atomic_load_n((uint16_t *)ring->stat_dma.vaddr, __ATOMIC_ACQUIRE));
	hw &= IWX_RX_MQ_RING_COUNT - 1;
	while (ring->cur != hw) {
		rbid = le16toh(used[ring->cur].rbid);
		if (rbid != ring->cur) {
			/* the card gives them back in the order it got them; if not,
			 * go by the place, as every buffer stays at its own */
			if (ring->odd++ == 0)
				iwx_err("receive buffer %d came at place %d\n", rbid, ring->cur);
			rbid = ring->cur;
		}
		iwx_rx_pkt(sc, ring->buf[rbid].vaddr);
		iwx_update_rx_desc(ring, ring->cur, rbid);
		ring->cur = (ring->cur + 1) % IWX_RX_MQ_RING_COUNT;
	}
	/* they are free again; the card wants the index in eights */
	hw = hw == 0 ? IWX_RX_MQ_RING_COUNT - 1 : hw - 1;
	smp_wmb();
	IWX_WRITE(sc, IWX_RFH_Q0_FRBDCB_WIDX_TRG, (uint32_t)(hw & ~7));
}

static void
iwx_intr_msix(void)
{
	struct iwx_softc *sc = iwx_card;
	uint32_t fh, hw;
	uint64_t f;

	if (!sc)
		return;
	f = spin_lock_irq(&sc->lock);
	fh = IWX_READ(sc, IWX_CSR_MSIX_FH_INT_CAUSES_AD);
	hw = IWX_READ(sc, IWX_CSR_MSIX_HW_INT_CAUSES_AD);
	if (fh == ~0u && hw == ~0u) {
		iwx_gone(sc);
		goto out;
	}
	IWX_WRITE(sc, IWX_CSR_MSIX_FH_INT_CAUSES_AD, fh);
	IWX_WRITE(sc, IWX_CSR_MSIX_HW_INT_CAUSES_AD, hw);
	fh &= sc->sc_fh_mask;
	hw &= sc->sc_hw_mask;

	if (sc->up && (fh & (IWX_MSIX_FH_INT_CAUSES_Q0 | IWX_MSIX_FH_INT_CAUSES_Q1)))
		iwx_notif_intr(sc);

	if ((fh & IWX_MSIX_FH_INT_CAUSES_FH_ERR) || (hw & (IWX_MSIX_HW_INT_CAUSES_REG_SW_ERR |
	    IWX_MSIX_HW_INT_CAUSES_REG_SW_ERR_V2 | IWX_MSIX_HW_INT_CAUSES_REG_HW_ERR))) {
		if (!sc->dead)
			iwx_err("the firmware stopped (causes 0x%x 0x%x)\n", fh, hw);
		iwx_gone(sc);
		goto out;               /* no more interrupts from it */
	}
	if (hw & IWX_MSIX_HW_INT_CAUSES_REG_RF_KILL) {
		iwx_check_rfkill(sc);
		iwx_info("the radio switch is %s\n", sc->w.rfkill_hard ? "off" : "on");
	}
	if (hw & IWX_MSIX_HW_INT_CAUSES_REG_ALIVE) {
		/* the firmware has the receive ring ready: give it the buffers */
		for (int i = 0; i < IWX_RX_MQ_RING_COUNT; i++)
			iwx_update_rx_desc(&sc->rxq, i, i);
		smp_wmb();
		IWX_WRITE(sc, IWX_RFH_Q0_FRBDCB_WIDX_TRG, 8);
	}
	/* the card masked the vector when it sent the interrupt */
	IWX_WRITE(sc, IWX_CSR_MSIX_AUTOMASK_ST_AD, 1);
out:
	spin_unlock_irq(&sc->lock, f);
}

/* ---- what the firmware left behind when it died ---- */

struct iwx_error_event_table {
	uint32_t valid;		/* (nonzero) valid, (0) log is empty */
	uint32_t error_id;		/* type of error */
	uint32_t trm_hw_status0;	/* TRM HW status */
	uint32_t trm_hw_status1;	/* TRM HW status */
	uint32_t blink2;		/* branch link */
	uint32_t ilink1;		/* interrupt link */
	uint32_t ilink2;		/* interrupt link */
	uint32_t data1;		/* error-specific data */
	uint32_t data2;		/* error-specific data */
	uint32_t data3;		/* error-specific data */
	uint32_t bcon_time;		/* beacon timer */
	uint32_t tsf_low;		/* network timestamp function timer */
	uint32_t tsf_hi;		/* network timestamp function timer */
	uint32_t gp1;		/* GP1 timer register */
	uint32_t gp2;		/* GP2 timer register */
	uint32_t fw_rev_type;	/* firmware revision type */
	uint32_t major;		/* uCode version major */
	uint32_t minor;		/* uCode version minor */
	uint32_t hw_ver;		/* HW Silicon version */
	uint32_t brd_ver;		/* HW board version */
	uint32_t log_pc;		/* log program counter */
	uint32_t frame_ptr;		/* frame pointer */
	uint32_t stack_ptr;		/* stack pointer */
	uint32_t hcmd;		/* last host command header */
	uint32_t isr0;		/* isr status register LMPM_NIC_ISR0:
				 * rxtx_flag */
	uint32_t isr1;		/* isr status register LMPM_NIC_ISR1:
				 * host_flag */
	uint32_t isr2;		/* isr status register LMPM_NIC_ISR2:
				 * enc_flag */
	uint32_t isr3;		/* isr status register LMPM_NIC_ISR3:
				 * time_flag */
	uint32_t isr4;		/* isr status register LMPM_NIC_ISR4:
				 * wico interrupt */
	uint32_t last_cmd_id;	/* last HCMD id handled by the firmware */
	uint32_t wait_event;		/* wait event() caller address */
	uint32_t l2p_control;	/* L2pControlField */
	uint32_t l2p_duration;	/* L2pDurationField */
	uint32_t l2p_mhvalid;	/* L2pMhValidBits */
	uint32_t l2p_addr_match;	/* L2pAddrMatchStat */
	uint32_t lmpm_pmg_sel;	/* indicate which clocks are turned on
				 * (LMPM_PMG_SEL) */
	uint32_t u_timestamp;	/* indicate when the date and time of the
				 * compilation */
	uint32_t flow_handler;	/* FH read/write pointers, RX credit */
} __packed /* LOG_ERROR_TABLE_API_S_VER_3 */;

struct iwx_umac_error_event_table {
	uint32_t valid;		/* (nonzero) valid, (0) log is empty */
	uint32_t error_id;	/* type of error */
	uint32_t blink1;	/* branch link */
	uint32_t blink2;	/* branch link */
	uint32_t ilink1;	/* interrupt link */
	uint32_t ilink2;	/* interrupt link */
	uint32_t data1;		/* error-specific data */
	uint32_t data2;		/* error-specific data */
	uint32_t data3;		/* error-specific data */
	uint32_t umac_major;
	uint32_t umac_minor;
	uint32_t frame_pointer;	/* core register 27*/
	uint32_t stack_pointer;	/* core register 28 */
	uint32_t cmd_header;	/* latest host cmd sent to UMAC */
	uint32_t nic_isr_pref;	/* ISR status register */
} __packed;

void
iwx_nic_error(struct iwx_softc *sc)
{
	struct iwx_error_event_table t;
	struct iwx_umac_error_event_table u;
	uint32_t base = sc->uc_lmac_error_event_table;

	if (base >= 0x400000 && !iwx_read_mem(sc, base, (uint32_t *)&t, sizeof(t) / 4))
		iwx_err("lmac log: valid %u error 0x%08x data 0x%x 0x%x 0x%x command 0x%x last 0x%x\n",
		    t.valid, t.error_id, t.data1, t.data2, t.data3, t.hcmd, t.last_cmd_id);
	base = sc->uc_umac_error_event_table;
	if (base >= 0x400000 && !iwx_read_mem(sc, base, (uint32_t *)&u, sizeof(u) / 4))
		iwx_err("umac log: valid %u error 0x%08x data 0x%x 0x%x 0x%x command 0x%x\n",
		    u.valid, u.error_id, u.data1, u.data2, u.data3, u.cmd_header);
}

/* ---- finding the card ---- */

static int
iwx_map(struct iwx_softc *sc)
{
	const pci_fn_t *p = &sc->pci;
	uint64_t start, size;
	uint32_t flags;

	sc->sc_cap_off = pci_find_cap(p->bus, p->dev, p->fn, PCI_CAP_PCIE);
	if (!sc->sc_cap_off || sc->sc_cap_off > 0xd0) {
		iwx_err("no PCI Express capability\n");
		return -ENODEV;
	}
	if (pci_func_resource(pci_func_index(p->bus, p->dev, p->fn), 0, &start, &size, &flags) ||
	    !(flags & PCI_RES_MEM) || !start || size < 0x4000) {
		iwx_err("no registers\n");
		return -ENODEV;
	}
	sc->sc_sh = ioremap(start, 0x4000, VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE);
	return sc->sc_sh ? 0 : -ENOMEM;
}

/* Which one it is. Only the one kind this was written for and tried on. */
static int
iwx_identify(struct iwx_softc *sc)
{
	const pci_fn_t *p = &sc->pci;

	sc->sc_sdev = pci_read16(p->bus, p->dev, p->fn, 0x2e);
	sc->sc_hw_rev = IWX_READ(sc, IWX_CSR_HW_REV);
	sc->sc_hw_rf_id = IWX_READ(sc, IWX_CSR_HW_RF_ID);
	iwx_info("Intel Wi-Fi 8086:%04x (%04x) at %02x:%02x.%u, revision 0x%x, radio 0x%x\n",
	    p->device, sc->sc_sdev, p->bus, p->dev, p->fn, sc->sc_hw_rev, sc->sc_hw_rf_id);
	if (IWX_CSR_HW_REV_TYPE(sc->sc_hw_rev) != IWX_CFG_MAC_TYPE_SO ||
	    IWX_CSR_HW_RFID_TYPE(sc->sc_hw_rf_id) != IWX_CFG_RF_TYPE_GF) {
		iwx_info("this kind is not supported\n");
		return -ENODEV;
	}
	sc->sc_fwname = "/lib/firmware/iwlwifi-so-a0-gf-a0-77.ucode";
	sc->sc_pnvm_name = "/lib/firmware/iwlwifi-so-a0-gf-a0.pnvm";
	sc->sc_integrated = 1;
	sc->sc_ltr_delay = IWX_SOC_FLAGS_LTR_APPLY_DELAY_2500;
	sc->sc_low_latency_xtal = 1;
	sc->sc_xtal_latency = 12000;
	sc->sc_imr_enabled = 1;
	sc->sc_uhb_supported = 1;
	return 0;
}

static int
iwx_probe(const pci_fn_t *p)
{
	struct iwx_softc *sc;
	uint16_t cmd;
	int err;

	if (iwx_card)
		return -EBUSY;          /* one card: the interrupt has no argument */
	sc = kmalloc(sizeof(*sc));
	if (!sc)
		return -ENOMEM;
	memset(sc, 0, sizeof(*sc));
	sc->pci = *p;
	sc->lock = (spinlock_t)SPINLOCK_INIT;
	sc->cmd_idx = -1;
	wait_queue_init(&sc->wait);
	workq_init(&sc->wq);
	work_init(&sc->dead_work, iwx_dead_work);
	work_init(&sc->scan_watch, iwx_scan_watch);

	cmd = pci_read16(p->bus, p->dev, p->fn, PCI_COMMAND);
	pci_write16(p->bus, p->dev, p->fn, PCI_COMMAND, (uint16_t)(cmd | PCI_CMD_MEM | PCI_CMD_INTX_OFF));
	/* no retry timeout: it upsets the processor's deep sleep */
	pci_write8(p->bus, p->dev, p->fn, 0x41, 0);
	err = iwx_map(sc);
	if (!err)
		err = iwx_identify(sc);
	if (!err)
		err = iwx_alloc_all(sc);
	if (err) {
		kfree(sc);              /* the registers stay mapped */
		return err;
	}
	iwx_card = sc;
	sc->irq = pci_msix_attach(p->bus, p->dev, p->fn, 0, iwx_intr_msix, IWX_NAME);
	if (sc->irq >= 0)
		err = kthread_run("iwx", iwx_attach_thread, sc);
	else
		iwx_err("no MSI-X interrupt\n");
	if (sc->irq >= 0 && !err)
		return 0;
	if (sc->irq >= 0)
		pci_msix_detach(p->bus, p->dev, p->fn, sc->irq);
	iwx_card = NULL;
	iwx_bus_master(sc, 0);
	iwx_free_all(sc);
	kfree(sc);
	return -EIO;
}

/* the cards of the So kind that OpenBSD's table has with this firmware */
static const pci_id_t iwx_ids[] = {
	{ 0x8086, 0x51f0 }, { 0x8086, 0x51f1 }, { 0x8086, 0x54f0 },
	{ 0x8086, 0x7a70 }, { 0x8086, 0x7af0 }, { 0, 0 },
};
static const pci_driver_t iwx_driver = { .name = "iwlwifi", .ids = iwx_ids, .probe = iwx_probe };

void
iwx_init(void)
{
	pci_register_driver(&iwx_driver);
}
