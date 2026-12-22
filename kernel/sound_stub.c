/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Machines without a sound driver: /sys/kernel/volume reads 0 and ignores writes */
#include <kernel/sound.h>
__attribute__((weak)) int  sound_volume(void) { return 0; }
__attribute__((weak)) void sound_set_volume(int v) { (void)v; }

/* For a driver whose level an interrupt may set: five steps of a hundred each */
__attribute__((weak)) void sound_key(int key)
{
	static int before;               /* what mute gives back */
	int v = sound_volume();
	if (key == SOUND_KEY_DOWN) v = v > 5 ? v - 5 : 0;
	else if (key == SOUND_KEY_UP) v = v < 95 ? v + 5 : 100;
	else if (v) { before = v; v = 0; }
	else v = before ? before : 60;
	sound_set_volume(v);
}
