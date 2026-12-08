#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# demo_boot.sh ranix.iso: the try ISO as a person meets it, under QEMU with the
# console on serial. Each command the welcome text offers must do what it says
# (testers on real PCs typed "poweroff" and nothing happened), the Turkish
# keyboard must be one command away, and a 32-bit CPU must get a message, not a
# silent hang. Prints one line per check; exit 0 when all pass.
ISO=$1
fails=0
ck() { if [ "$2" = 0 ]; then echo "ok   $1"; else echo "FAIL $1"; fails=$((fails + 1)); fi; }
W=$(mktemp -d "${TMPDIR:-/tmp}/demoboot.XXXXXX"); trap 'rm -rf "$W"' EXIT
KVM="-enable-kvm -cpu host -machine kernel-irqchip=split"
# boot to the shell, type a line, and see whether QEMU ends by itself (-no-reboot
# turns a reboot into an exit)
run() {   # $1 name, $2 line to type, $3 seconds QEMU may take after it
	( sleep 40; printf '%s\n' "$2"; sleep "$3"; printf 'echo STILL-HERE\n'; sleep 5 ) |
		timeout $((60 + $3)) qemu-system-x86_64 $KVM -m 1G -display none -no-reboot -serial stdio \
		-cdrom "$ISO" > "$W/$1.log" 2>&1
}
run poweroff "poweroff" 15
grep -q "Leave: poweroff" "$W/poweroff.log" && ! grep -q STILL-HERE "$W/poweroff.log"; ck "poweroff (no -f) powers off" $?
run reboot "reboot" 15
! grep -q STILL-HERE "$W/reboot.log"; ck "reboot (no -f) reboots" $?
run kbd "echo tr > /sys/kernel/keymap; cat /sys/kernel/keymap; strace -f -o /tmp/st sh -c true && grep -c execve /tmp/st; poweroff -f" 10
grep -q "Turkish keyboard" "$W/kbd.log" && grep -qx "tr" "$(tr -d '\r' < "$W/kbd.log" > "$W/kbd.txt"; echo "$W/kbd.txt")"; ck "Turkish keyboard: offered and one command away" $?
grep -q "local demo repository only" "$W/kbd.log"; ck "the welcome text says what apt-get sees" $?
tr -d '\r' < "$W/kbd.log" | grep -qx "[1-9]"; ck "strace runs and traces an exec" $?
# a CPU without long mode (TCG pentium3): GRUB says why instead of hanging
timeout 60 qemu-system-x86_64 -cpu pentium3 -m 512M -display none -no-reboot -serial stdio -cdrom "$ISO" > "$W/cpu32.log" 2>&1
grep -q "needs a 64-bit CPU" "$W/cpu32.log"; ck "32-bit CPU gets a message" $?
exit $((fails != 0))
