#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# The hardware watchdog ends with the system that armed it. Its timer runs on
# over a reset, so one left counting resets whatever starts next, a boot menu
# or another system, about a minute later.
#
#   restart   init restarts the machine in order
#   poweroff  init switches it off; it is switched on again
#   kexec     init jumps to another kernel (here: four instructions that wait)
#   panic     the kernel panics and restarts. During the panic the watchdog
#             stays on, on purpose: it is what resets a machine that hangs
#             while it reports. The reset at the end of the report stops it.
#
# All with ranix.watchdog=10. GRUB starts Ranix once and leaves a mark in the
# CMOS memory; the next time it finds the mark and waits, as a boot menu does,
# for 30 seconds. QEMU reports each expiry of the watchdog.
# Needs gcc (static), e2fsprogs with mkfs.ext4 -d, grub-mkrescue, qemu.
# Usage: bash tests/wdogcarryboot.sh [ELF]   (default build/ranix.elf)
set -u
cd "$(dirname "$0")/.."
ELF=${1:-build/ranix.elf}
ACCEL=""; [ -w /dev/kvm ] && ACCEL="-enable-kvm -cpu host"
B=$(mktemp -d "${TMPDIR:-/tmp}/wdogcarryboot.XXXXXX")
trap 'rm -rf "$B"' EXIT
export PATH="$PATH:/sbin:/usr/sbin"
FAIL=0
bad() { echo "[wdogcarryboot] FAIL $1"; FAIL=$((FAIL+1)); }

cat > "$B/init.c" <<'EOF'
#include <stdio.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <unistd.h>
enum { restart, poweroff, kexec, panic };
/* mov dx,0x3f8; mov al,'K'; out dx,al; mov al,'!'; out dx,al; cli; hlt; jmp back */
static const unsigned char next[] = { 0x66, 0xba, 0xf8, 0x03, 0xb0, 'K', 0xee, 0xb0, '!', 0xee, 0xfa, 0xf4, 0xeb, 0xfd };
static struct { const void *buf; size_t bufsz; unsigned long mem; size_t memsz; } seg = { next, sizeof next, 0x10000000, 4096 };
int main(void)
{
	sleep(2);
	sync();
	if (MODE == kexec && syscall(SYS_kexec_load, seg.mem, 1L, &seg, 0L)) perror("kexec_load");
	if (MODE != panic) reboot(MODE == restart ? RB_AUTOBOOT : MODE == poweroff ? RB_POWER_OFF : RB_KEXEC);
	for (;;) pause();
}
EOF
mkdir -p "$B/root/sbin" "$B/root/dev" "$B/root/proc" "$B/iso/boot/grub"
cp "$ELF" "$B/iso/boot/ranix.elf"

run() { # MODE "OPTIONS" EVENT (in QEMU's report) or @TEXT (on the serial line): the system ended as meant
	local on='' ended expired
	gcc -static -O2 "-DMODE=$1" -o "$B/root/sbin/init" "$B/init.c" || { bad "$1: gcc -static"; return; }
	rm -f "$B/disk.img"
	mkfs.ext4 -q -F -d "$B/root" "$B/disk.img" 64M >/dev/null || { bad "$1: mkfs.ext4 -d"; return; }
	printf 'insmod cmostest\nif cmostest 0x70:3; then sleep 1000; fi\ncmosset 0x70:3\nmultiboot2 /boot/ranix.elf root=/dev/vda console=ttyS0 ranix.watchdog=10 %s\nboot\n' "$2" > "$B/iso/boot/grub/grub.cfg"
	grub-mkrescue -o "$B/$1.iso" "$B/iso" >/dev/null 2>&1
	[ "$1" != poweroff ] || on='{"execute":"system_reset"}{"execute":"cont"}'
	{ echo '{"execute":"qmp_capabilities"}'; sleep 20; echo "$on"; sleep 30; echo '{"execute":"quit"}'; } |
		qemu-system-x86_64 -machine q35 $ACCEL -smp 2 -m 512 -no-shutdown -global ICH9-LPC.noreboot=false \
		-boot d -cdrom "$B/$1.iso" -drive "if=virtio,format=raw,file=$B/disk.img" -net none \
		-display none -serial "file:$B/$1.log" -chardev stdio,id=q -mon chardev=q,mode=control > "$B/$1.qmp" 2>&1
	grep -aq 'wdog: armed (tco)' "$B/$1.log" || { bad "$1: the watchdog was never armed"; tail -n 5 "$B/$1.log"; return; }
	case $3 in @*) ended=$(grep -ac "${3#@}" "$B/$1.log") ;; *) ended=$(grep -c "\"event\": \"$3\"" "$B/$1.qmp") ;; esac
	expired=$(grep -c '"event": "WATCHDOG"' "$B/$1.qmp")
	if [ "$ended" = 0 ]; then bad "$1: the system did not end that way"; tail -n 5 "$B/$1.log"
	elif [ "$expired" != 0 ]; then bad "$1: the watchdog left behind reset the next system"
	else echo "[wdogcarryboot] PASS $1: nothing resets the next system"; fi
}
run restart  ""                    RESET
run poweroff ""                    SHUTDOWN
run kexec    ""                    '@K!'
run panic    "ranix.wdtest=panic"  RESET
[ $FAIL = 0 ]
