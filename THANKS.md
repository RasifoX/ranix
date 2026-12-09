# Thanks

Everyone who reports a bug in Ranix that gets fixed is listed here, by
name or handle, with what they found. Only with their consent; a handle
is enough.

| Who | What they found | Fix |
|---|---|---|
| Cagan Kutay Demirtas | Booting the try image on real PCs (a 2009 Xeon on a P55 board, an Asus laptop, a Pentium M Toshiba): `poweroff` without `-f` did nothing; Ventoy's normal mode stopped at "no suitable video mode found"; a 32-bit CPU hung without a word; no Turkish keyboard to pick; Realtek 8168D/8168GU chips and the P55's USB 1.1 controllers not supported | init answers BusyBox's poweroff and reboot; the boot menu falls back to text mode, explains a 32-bit CPU and offers the Turkish keyboard (try image 0.9.3-1). Then from his photos: kernel lines landing in the shell after its prompt (quiet is now Linux's console level 4, the rest goes to dmesg), a log summary showing `%s` instead of its text, no `clear`. The P55's USB 1.1 controllers are being worked on |
| yagizz (Instagram) | A Dell N5110 whose Realtek 8168 (rev 0x05) Ranix did not drive | rtl8168 now knows the chip families by revision (8168D/E/G/H, 8101E); not yet confirmed on his machine |
