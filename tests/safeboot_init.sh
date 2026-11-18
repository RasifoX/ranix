#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# The guest side of tests/safeboot.sh: the boot line has ranix.safe and no
# ranix.disk.rw, the AHCI disk is someone else's. Try what may touch it.
mount -t proc proc /proc 2>/dev/null
mount -t sysfs sysfs /sys 2>/dev/null
sleep 2
echo "SAFEBOOT:CMDLINE $(cat /proc/cmdline)"
/bin/test_safemode /dev/sata0
/bin/test_safemode /dev/sata0p0 | tail -1
sync
poweroff -f 2>/dev/null || halt -f 2>/dev/null
