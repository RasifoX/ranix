/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* mkbmap us|tr: writes the console's built-in keymap (kernel/tty/keymaps.c)
 * to stdout as a binary keymap, the format busybox's loadkmap reads and
 * dumpkmap writes: "bkeymap", one byte per keymap (1: present), then each
 * present map as 128 keysyms (busybox's NR_KEYS), little-endian (the images
 * that carry busybox, x86_64 and aarch64), in the form KDSKBENT takes. The
 * try image's loadkeys hands these to loadkmap, so the keymap reaches the
 * kernel through KDSKBENT as kbd's loadkeys does it.
 * Built and run on the build host. */
#include <stdio.h>
#include <string.h>
#include <kernel/tty/keymaps.h>

#define BMAP_KEYS       128
#define MAX_NR_KEYMAPS  256

int main(int argc, char **argv)
{
	static uint16_t maps[KEYMAPS_NBUILTIN][KEYMAPS_NR_KEYS];
	if (argc != 2 || (strcmp(argv[1], "us") && strcmp(argv[1], "tr"))) {
		fprintf(stderr, "usage: mkbmap us|tr > NAME.bmap\n");
		return 2;
	}
	keymaps_build(!strcmp(argv[1], "tr"), maps);

	unsigned char flags[MAX_NR_KEYMAPS] = {0};
	int slot[MAX_NR_KEYMAPS];
	for (int j = 0; j < KEYMAPS_NBUILTIN; j++) {
		flags[keymaps_builtin_ids[j]] = 1;
		slot[keymaps_builtin_ids[j]] = j;
	}
	fwrite("bkeymap", 1, 7, stdout);
	fwrite(flags, 1, sizeof flags, stdout);
	for (int i = 0; i < MAX_NR_KEYMAPS; i++) {
		if (!flags[i]) continue;
		unsigned char out[BMAP_KEYS * 2];
		for (int k = 0; k < BMAP_KEYS; k++) {
			uint16_t v = U(maps[slot[i]][k]);   /* the user form */
			out[2 * k] = (unsigned char)v;
			out[2 * k + 1] = (unsigned char)(v >> 8);
		}
		fwrite(out, 1, sizeof out, stdout);
	}
	return ferror(stdout) || fflush(stdout) ? 1 : 0;
}
