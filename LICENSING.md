# Licensing

Copyright (c) 2026 RasifoX. Ranix is licensed under the **European Union Public Licence v1.2** (SPDX: `EUPL-1.2`), starting with release 0.9.0. The licensor is RasifoX: Ranix is a personal project, developed under the Staz Labs umbrella; Staz Labs is not a party to the licence. The text is in `LICENSE`, taken unchanged from the European Commission (source and checksum in `NOTICE`).

This page is a plain-language summary written by the project. It is not legal advice and it is not the licence: where they differ, `LICENSE` wins. Nobody qualified in law has reviewed this page.

## What you may do

- Use Ranix for any purpose, privately or commercially (EUPL Article 2).
- Study it, change it, and keep your changes to yourself as long as you do not give the changed version to anyone else or let anyone else use it (Article 2; the duties in Article 5 apply only to "Distribution or Communication").
- Copy and pass it on, sell it, or build products with it, under the duties below.

## What you must do if you pass it on

"Distribution or Communication" in the EUPL (Article 1) includes giving, selling or lending copies, and also "providing access to its essential functionalities" to other people, for example over a network. If you do any of that with Ranix or a changed version:

- Keep every copyright, patent, trademark and licence notice, and include `LICENSE` and `NOTICE` (Article 5, attribution).
- State prominently that your version was changed, and when (Article 5).
- Offer the full source code of what you pass on, or point to a place where it can be fetched freely, for as long as you pass it on (Articles 3 and 5).
- Keep it under the EUPL v1.2 or a later EUPL version; you may not add terms that restrict it (Article 5, copyleft). The one exception: a combined work with code under a licence in the EUPL appendix (among them GPL-2.0, GPL-3.0, AGPL-3.0, LGPL, MPL-2.0 and EPL-1.0) may be passed on under that other licence (Article 5, compatibility).

Whoever licenses the work to you under the EUPL also grants you royalty-free use of any patents they hold, as far as needed to use the work (Article 2).

## Parts under other licences

Some files are not Ranix's own and keep their own licence: ACPICA (Intel, BSD-style), parts of the Intel i915 graphics driver (MIT), the Spleen font (BSD-2-Clause), the LinuxKPI headers (BSD-2-Clause), and the parts of the RTL8723BE Wi-Fi driver (ISC and BSD-2-Clause, from FreeBSD rtwn) and of the Raspberry Pi 4 Ethernet driver (BSD-2-Clause, from FreeBSD/NetBSD GENET) that were adapted from FreeBSD, and the parts of the MediaTek MT7922 Wi-Fi driver (ISC) adapted from Linux mt76, and the driver of the Intel AX211 Wi-Fi card in `drivers/net/iwx/` (ISC and BSD-3-Clause, from OpenBSD iwx), and most of the I2C touchpad driver in `drivers/i2c/` (ISC and BSD-2-Clause, from OpenBSD dwiic, ihidev and hidmt). The RTL8723BE and Ethernet drivers were rewritten clean-room in November 2026 to replace earlier versions derived from GPL code. `NOTICE` lists them, with paths. Each file states its licence in an `SPDX-License-Identifier` line or in its header. Files with no such line are Ranix's own and are under `EUPL-1.2`.

## Firmware

Ranix does not contain device firmware. The RTL8723BE Wi-Fi card needs Realtek's `rtlwifi/rtl8723befw_36.bin`, which the Fjord image takes from linux-firmware. It is under Realtek's own binary licence (`LICENCE.rtlwifi_firmware.txt`), not the GPL and not the EUPL: it may be passed on unmodified, in binary form, with its notice and disclaimer, and may not be reverse-engineered. An image that ships the file must ship that licence with it.

The MediaTek MT7922 Wi-Fi card needs `mediatek/WIFI_MT7922_patch_mcu_1_1_hdr.bin` and `mediatek/WIFI_RAM_CODE_MT7922_1.bin` from linux-firmware, under MediaTek's licence (`LICENSES/LICENCE.mediatek`): they may be passed on for use with devices containing MediaTek chipsets, but not as part of a work covered by the GPL or LGPL. An image that ships them must ship that licence with them.

The Intel AX211 Wi-Fi card needs `iwlwifi-so-a0-gf-a0-77.ucode` and `iwlwifi-so-a0-gf-a0.pnvm` from linux-firmware, under Intel's licence for binaries (`LICENCE.iwlwifi_firmware`). An image that ships them must ship that licence with them.

## Names and logos

The licence does not cover the names **Ranix** and **Baron**, or the Baron drawings (EUPL Article 5, "Legal Protection"). You may say truthfully that your work is based on Ranix. Do not name a changed version "Ranix", or present it as an official Ranix release, without permission.

## Contributing

Contributions are accepted under the same licence, `EUPL-1.2` ("inbound = outbound"). There is no contributor licence agreement. Instead every commit carries a `Signed-off-by:` line under the Developer Certificate of Origin 1.1 (<https://developercertificate.org/>). If an AI agent wrote part of a change, it is credited with `Co-Authored-By:` and a named human signs off and is responsible. See `CONTRIBUTING.md`.

## Earlier versions

Code published before 0.9.0 (for example at `github.com/RasifoX/ranix`, which the old ranix.org page described as "GPLv2") is not covered by this page. Rights someone may already have under an earlier statement are not changed by it.

## Questions

Licensing questions go to the contact address on <https://ranix.org/contact/>.
