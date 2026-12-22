#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# ranix.deadline=N (drivers/watchdog/wdog_core.c): the machine resets by itself
# N seconds after boot, and what programs had written by then is on the disk.
#
#   A  a program appends a line to a file on the ext4 root ten times a second,
#      never syncing, until the deadline takes the machine. Read on the host:
#      the file system is clean, no journal to replay, and the file ends less
#      than half a second before the deadline.
#   B  the boot hangs before any thread runs (ranix.wdtest=boothang): there is
#      nobody to sync the disks, and the machine resets all the same.
#
# Needs gcc (static), e2fsprogs with mkfs.ext4 -d, grub-mkrescue, qemu.
# Usage: bash tests/deadlineboot.sh [ELF]   (default build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
ELF=${1:-build/ranix.elf}
QEMU=${QEMU_CMD:-qemu-system-x86_64}
ACCEL=""; [ -w /dev/kvm ] && ACCEL="-enable-kvm -cpu host"
B=$(mktemp -d "${TMPDIR:-/tmp}/deadlineboot.XXXXXX")
trap 'rm -rf "$B"' EXIT
export PATH="$PATH:/sbin:/usr/sbin"
PASS=0; FAIL=0
ok()  { echo "[deadlineboot] PASS $1"; PASS=$((PASS+1)); }
bad() { echo "[deadlineboot] FAIL $1"; FAIL=$((FAIL+1)); }

cat > "$B/init.c" <<'EOF'
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
int main(void)
{
	int fd = open("/beats", O_CREAT | O_WRONLY | O_TRUNC, 0644);
	char b[32];
	if (fd < 0) { printf("BEAT cannot open\n"); fflush(stdout); }
	for (;;) {
		struct timespec t;
		clock_gettime(CLOCK_BOOTTIME, &t);
		long ms = t.tv_sec * 1000 + t.tv_nsec / 1000000;
		int n = snprintf(b, sizeof b, "%ld\n", ms);
		if (write(fd, b, (size_t)n) != n) { printf("BEAT write failed\n"); fflush(stdout); }
		usleep(100000);
	}
}
EOF
gcc -static -O2 -o "$B/init" "$B/init.c" || { echo "[deadlineboot] FAIL: gcc -static"; exit 1; }
mkdir -p "$B/root/sbin" "$B/root/dev" "$B/root/proc"
cp "$B/init" "$B/root/sbin/init"
mkfs.ext4 -q -F -d "$B/root" "$B/disk.img" 64M >/dev/null || { echo "[deadlineboot] FAIL: mkfs.ext4 -d"; exit 1; }

# boot NAME LIMIT "CMDLINE": 0 when the machine reset by itself within LIMIT s
boot() {
	local I="$B/iso"
	rm -rf "$I"; mkdir -p "$I/boot/grub"; cp "$ELF" "$I/boot/ranix.elf"
	printf 'set timeout=0\nmenuentry "Ranix" {\n  multiboot2 /boot/ranix.elf %s\n}\n' "$3" > "$I/boot/grub/grub.cfg"
	grub-mkrescue -o "$B/$1.iso" "$I" >/dev/null 2>&1
	# -no-reboot: QEMU ends when the guest resets, 124 is the timeout's
	timeout "$2" $QEMU $ACCEL -smp 2 -m 512M -display none -no-reboot -serial file:"$B/$1.log" \
	    -boot d -cdrom "$B/$1.iso" -drive file="$B/disk.img",if=virtio,format=raw >"$B/$1.qemu" 2>&1
	local r=$?
	tr -d '\r' < "$B/$1.log" > "$B/$1.txt" 2>/dev/null
	return $r
}

boot A 90 "root=/dev/vda rw ranix.deadline=12 panic=5"; r=$?
grep -a "wdog: deadline\|rescue: synced\|BEAT\|Kernel panic" "$B/A.txt"
if [ $r = 0 ] && grep -aq "wdog: deadline reached" "$B/A.txt"; then ok "A: reset by the deadline"
else bad "A: no reset by the deadline (qemu $r); the log's end:"; tail -5 "$B/A.txt"; fi
feat=$(dumpe2fs -h "$B/disk.img" 2>/dev/null | grep "^Filesystem features")
case "$feat" in
*needs_recovery*) bad "A: the journal still has to be replayed" ;;
*) e2fsck -fn "$B/disk.img" >"$B/fsck.txt" 2>&1 && ok "A: the file system is clean" || { bad "A: e2fsck found errors:"; tail -5 "$B/fsck.txt"; } ;;
esac
last=$(debugfs -R "cat /beats" "$B/disk.img" 2>/dev/null | tail -1)
echo "[deadlineboot] the last line on the disk was written ${last:-never} ms after boot (deadline 12000)"
if [ "${last:-0}" -ge 11500 ] 2>/dev/null; then ok "A: what was written reached the disk"
else bad "A: writes before the deadline are lost"; fi

boot B 60 "root=/dev/vda ranix.deadline=5 ranix.wdtest=boothang"; r=$?
grep -a "wdog:" "$B/B.txt" | tail -4
if [ $r = 0 ]; then ok "B: a boot hung before the threads resets too"
else bad "B: still hung after 60 s (qemu $r)"; fi

echo "[deadlineboot] $PASS passed, $FAIL failed"
[ $FAIL = 0 ]
