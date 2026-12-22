# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
echo NT-START
cat /proc/partitions
dmesg | grep -E "xhci|gpt:|block:" | head -20
fjord disk list
D=sda   # the stick, the only disk of this guest
mkdir -p /mnt/w
fjord disk mount /dev/${D}3 /mnt/w; echo mount=$?
echo NT-HASH-START
time fjord disk hash /mnt/w
echo NT-HASH-END rc=$?
fjord disk unmount /mnt/w
echo "denied=$(cat /sys/class/block/${D}3/ro_denied)"
time dd if=/dev/$D of=/dev/null bs=128k count=2000
cat /sys/class/block/$D/stat
echo NT-END
poweroff -f
