# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# Real hardware (a Casper Nirvana), read-only checks: nothing here may touch sda, sda1 or sda2.
sleep 12
{
echo ==BLACKBOX last
uname -a; cat /proc/uptime
dmesg | grep -E "xhci|block:|gpt:|ahci|nvme" | cut -c1-100
cat /proc/partitions
fjord disk list
for d in sda sda1 sda2 sda3; do echo "$d ro=$(cat /sys/class/block/$d/ro) id=$(cat /sys/class/block/$d/id | tr '\n' ' ')"; done
sig=$(dd if=/dev/sda1 bs=1 skip=3 count=8 2>/dev/null); echo "sda1 oem=[$sig]"
echo ==BLACKBOX-END
} > /tmp/diag 2>&1
# blocks 256 to 511 of the /home disk are set aside as the black box
dd if=/tmp/diag of=/dev/sda3 bs=4096 seek=256 conv=fsync 2>/dev/null; echo BLACKBOX written rc=$?
