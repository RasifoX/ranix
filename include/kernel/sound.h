/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_SOUND_H
#define KERNEL_SOUND_H
void hda_init(void);
/* The machine's level, 0-100. Task context. */
int  sound_volume(void);
void sound_set_volume(int v);
/* The keyboard's sound keys, from any context */
enum { SOUND_KEY_MUTE, SOUND_KEY_DOWN, SOUND_KEY_UP };
void sound_key(int key);

/* /proc/asound (drivers/sound/snd_proc.c) */
#define SND_PROC_INO 0xa5000000ull
struct vfs_inode *snd_proc_root(void);
#endif
