#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# The light of Caps Lock when a desktop asks for it: test_kbdled writes EV_LED to the
# keyboard's eventN, and QEMU's own keyboard says (its trace) that it was told: on, then off.
# Needs gcc (static), cpio, qemu. Usage: bash tests/kbdledboot.sh [ELF]   (default build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
ELF=${1:-build/ranix.elf}
ACCEL=""; [ -w /dev/kvm ] && ACCEL="-enable-kvm -cpu host"
B=$(mktemp -d "${TMPDIR:-/tmp}/kbdledboot.XXXXXX")
trap 'rm -rf "$B"' EXIT
cat > "$B/init.c" <<'EOF'
#include <fcntl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
int main(void)
{
	mkdir("/dev", 0755);
	mount("devtmpfs", "/dev", "devtmpfs", 0, 0);
	int fd = open("/dev/console", O_RDWR);
	for (int i = 0; i < 3; i++) dup2(fd, i);
	sleep(1);
	if (!fork()) { execl("/test_kbdled", "test_kbdled", (char *)0); _exit(127); }
	wait(0);
	sleep(1);
	reboot(RB_POWER_OFF);
	for (;;) pause();
}
EOF
mkdir "$B/root"
gcc -static -O2 -o "$B/root/init" "$B/init.c" && gcc -static -O2 -o "$B/root/test_kbdled" userspace/test_kbdled.c || { echo "[kbdledboot] FAIL: gcc -static"; exit 1; }
(cd "$B/root" && find . | cpio -o -H newc 2>/dev/null) > "$B/initrd"
timeout 60 ${QEMU_CMD:-qemu-system-x86_64} $ACCEL -m 512M -display none -nic none -no-reboot -serial "file:$B/log" \
	-kernel "$ELF" -initrd "$B/initrd" -append "console=ttyS0 quiet" -trace ps2_set_ledstate -D "$B/trace" > /dev/null 2>&1
said=$(tr -d '\r' < "$B/log" | grep -a "^OK\|^FAIL" | tail -1)
# the Caps bit (4) of each word sent, repeats left out
seen=$(grep -o 'ledstate [0-9]*' "$B/trace" | awk '{ v = int($2 / 4) % 2; if (NR == 1 || v != was) printf "%d ", v; was = v }')
case "$said|$seen" in
"OK|1 0 "|"OK|0 1 0 ") echo "[kbdledboot] PASS the keyboard was told: $seen"; echo "[kbdledboot] OK";;
*) echo "[kbdledboot] FAIL program: ${said:-nothing}, keyboard told: ${seen:-nothing}"; exit 1;;
esac
