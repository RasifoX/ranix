/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The sound card of the simulated world (card.c) and what a test may ask of it */
#ifndef SND_CARD_H
#define SND_CARD_H
#include <stddef.h>
#include <stdint.h>

void     card_make(void);
void     card_unplug(void);              /* the device leaves; a second time: nothing */
uint64_t card_next(void);                /* when something happens in it next, ~0 never */
void     card_fire(uint64_t at);         /* that happens: from an interrupt */

/* What device dev played since the last call, every byte of it, also what it found in
 * the ring with nothing new there */
size_t   card_played(int dev, const uint8_t **data);
void     card_forget(int dev);
/* How the hardware misbehaves: its position is behind by late frames at the end of a
 * period, and its interrupts come after more_ns */
void     card_quirks(uint32_t late, uint64_t more_ns);
#endif
