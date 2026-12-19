# Thanks

Everyone who reports a bug in Ranix that gets fixed is listed here, by
name or handle, with what they found. Only with their consent; a handle
is enough.

| Who | What they found | Fix |
|---|---|---|
| Cagan Kutay Demirtas | Booting the try image on real PCs (a 2009 Xeon on a P55 board, an Asus laptop, a Pentium M Toshiba): `poweroff` without `-f` did nothing; Ventoy's normal mode stopped at "no suitable video mode found"; a 32-bit CPU hung without a word; no Turkish keyboard to pick; Realtek 8168D/8168GU chips and the P55's USB 1.1 controllers not supported | init answers BusyBox's poweroff and reboot; the boot menu falls back to text mode, explains a 32-bit CPU and offers the Turkish keyboard (try image 0.9.3-1). Then from his photos: kernel lines landing in the shell after its prompt (quiet is now Linux's console level 4, the rest goes to dmesg), a log summary showing `%s` instead of its text, no `clear`. The P55's USB 1.1 controllers are being worked on |
| yagizz (Instagram) | A Dell N5110 whose Realtek 8168 (rev 0x05) Ranix did not drive | rtl8168 now knows the chip families by revision (8168D/E/G/H, 8101E); not yet confirmed on his machine |
| Shahmammadov Nihad (GitHub: shahmammadovnihad) | Two issues in agent sessions, found by reading the source | Fixed in c1465, with a test for each |
| txtisalie | Three memory-safety issues in the packet capture ring and /dev/claim, found by reading the source | Fixed in c1468, with a test |

## Tried it and told us

People outside the project who ran Ranix on their own and reported what worked.

| Who | What they ran |
|---|---|
| Musab Küçük (@musabkucuk) | Built his own compiled language, Rapid, to native ELF64 and ran it on the try image; a Rapid program linked statically with musl and libcurl made an HTTP GET from inside Ranix and got 200 with the page |
| droothe | Wrote dpm, a static package manager in Rust for Debian packages, and ran its whole cycle on the try image: updated a 63,436-package index, installed `tree` and ran it; dpm is his own project |
| @bilalynrr | Booted the 0.9.3 try image from USB on a Dell Vostro 1015 (Core 2 Duo T6570): both cores up, Python 3.12 ran, `poweroff -f` shut it down |
