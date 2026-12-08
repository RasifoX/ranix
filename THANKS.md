# Thanks

Everyone who reports a bug in Ranix that gets fixed is listed here, by
name or handle, with what they found. Only with their consent; a handle
is enough.

| Who | What they found | Fix |
|---|---|---|
| Cagan Kutay Demirtas | Booting the try image on real PCs (a 2009 Xeon on a P55 board, an Asus laptop, a Pentium M Toshiba): `poweroff` without `-f` did nothing; Ventoy's normal mode stopped at "no suitable video mode found"; a 32-bit CPU hung without a word; no Turkish keyboard to pick; Realtek 8168D/8168GU chips and the P55's USB 1.1 controllers not supported | init answers BusyBox's poweroff and reboot; the boot menu falls back to text mode, explains a 32-bit CPU and offers the Turkish keyboard (try image 0.9.3-1). The network chips and USB are being worked on |
