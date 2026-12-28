#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# A disk goes from Linux to Ranix and back with work left in ext4's log: Linux
# makes and removes directories (so that the log holds revoke records), the
# power goes, Ranix starts from that disk, writes and shuts down in order, Linux
# starts again. Nothing may be damaged, and what Ranix said it wrote is there.
#   tests/ext4handover.sh CLOUD_IMAGE ranix.elf      (or "linux" for the control)
# CLOUD_IMAGE: noble-server-cloudimg-amd64.img; it is not written to. Ranix is
# started as docs/DISTRO.md says: 40_ranix, root=UUID=, ro. Each start is one
# QEMU; after each, e2fsck runs on a copy, with the log played first as any
# Linux start would. Needs KVM, qemu, xorriso, ssh, sfdisk and e2fsprogs.
# CUT=power (default): QEMU is killed. CUT=watchdog: Ranix runs first with
# ranix.watchdog=60 and restarts in order, and Linux works until what Ranix left
# counting resets it; when nothing does within 90 seconds, the power goes.
# ROUNDS= (1): how often the disk goes round; it ends at the first damage.
# WORK= (a new directory; the disk after every start of the last
# round stays there), PORT=.
# Exit code 0: nothing damaged. 1: damage. 2: the test itself did not get there.
set -u
image=$(realpath "$1") kernel=$2; [ "$kernel" = linux ] || kernel=$(realpath "$kernel")
top=$(cd "$(dirname "$0")/.." && pwd)
work=${WORK:-$(mktemp -d)} port=${PORT:-2398} qemu='' n=0 fails=0 how=${CUT:-power} rounds=${ROUNDS:-1}
mkdir -p "$work"; prev=$image
trap 'if [ -n "$qemu" ]; then kill "$qemu" 2>/dev/null; fi' EXIT
opt=(-i "$work/key" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=5)
g() { timeout "${T:-120}" ssh -n -q "${opt[@]}" -p "$port" root@127.0.0.1 "$@"; }
send() { ssh -q "${opt[@]}" -p "$port" root@127.0.0.1 "cat > $2" < "$1"; }
lost() { echo "TEST $1"; tail -n 15 "$work/serial.$n" | tr -d '\r'; exit 2; }
ok() { if [ "$1" = 0 ]; then echo "PASS $2"; else echo "FAIL $2"; fails=$((fails + 1)); fi; }

start() { # Linux|Ranix [QEMU options]
	local want=$1 end; shift
	n=$((n + 1))
	qemu-img create -q -f qcow2 -F qcow2 -b "$prev" "$work/disk.$n" 6G; prev=$work/disk.$n
	qemu-system-x86_64 "${@:--no-reboot}" -machine q35,accel=kvm -cpu host -smp 2 -m 2048 \
		-drive "if=virtio,format=qcow2,file=$prev" -drive "if=virtio,format=raw,readonly=on,file=$work/seed.iso" \
		-netdev "user,id=n,restrict=on,hostfwd=tcp:127.0.0.1:$port-:22" -device virtio-net-pci,netdev=n \
		-display none -serial "file:$work/serial.$n" <&9 >"$work/qemu.log" 2>&1 &
	qemu=$!
	login "$want"
}
login() { # Linux|Ranix
	local end=$((SECONDS + 240))
	until T=15 g "grep -q '^$1 version' /proc/version"; do [ $SECONDS -lt $end ] || lost "start $n: no login to $1"; sleep 1; done
	T=200 g 'systemctl is-system-running --wait' >/dev/null
}
finish() { # in order
	g 'systemctl reboot'
	local end=$((SECONDS + 240))
	while kill -0 "$qemu" 2>/dev/null; do [ $SECONDS -lt $end ] || lost "start $n: does not end"; sleep 1; done
	qemu=''
}
cut_power() { kill -9 "$qemu" 2>/dev/null; wait "$qemu" 2>/dev/null; qemu=''; }

root_copy() { # the root partition of the disk as it is now, in $work/p.img
	local o
	qemu-img convert -O raw "$prev" "$work/d.raw"
	o=$(sfdisk -d "$work/d.raw" | sed -n 's/.*raw1 : start= *\([0-9]*\), size= *\([0-9]*\).*/\1 \2/p')
	dd if="$work/d.raw" of="$work/p.img" bs=1M iflag=skip_bytes,count_bytes skip=$((${o% *} * 512)) count=$((${o#* } * 512)) conv=sparse status=none
	rm "$work/d.raw"
}
check() { # WHAT: free totals and orphans are settled by every mount, the rest is damage
	root_copy
	e2fsck -fy "$work/p.img" > "$work/fsck.$n" 2>&1
	rm "$work/p.img"
	grep -vE '^$|^Pass |^Fix|^e2fsck |recovering journal|MODIFIED|could be (shorter|narrower)|files \(|[Oo]rphan(ed)? inode|^Free (blocks|inodes) count wrong \(' "$work/fsck.$n" > "$work/damage.$n"
	[ ! -s "$work/damage.$n" ]; ok $? "$1: e2fsck finds no damage"
	head -n 12 "$work/damage.$n" | cut -c1-160
}

mkfifo "$work/qmp"; exec 9<>"$work/qmp"      # QEMU's orders, for CUT=watchdog
[ -f "$work/key" ] || ssh-keygen -q -t ed25519 -N '' -f "$work/key"
mkdir -p "$work/seed"
printf 'instance-id: t1\nlocal-hostname: guest\n' > "$work/seed/meta-data"
printf '#cloud-config\ndisable_root: false\nusers:\n  - name: root\n    ssh_authorized_keys: ["%s"]\n' "$(cat "$work/key.pub")" > "$work/seed/user-data"
xorriso -as mkisofs -quiet -V cidata -J -r -o "$work/seed.iso" "$work/seed" 2>/dev/null

next_ranix() { [ "$kernel" = linux ] || g 'grub-reboot ranix-1'; }
# /boot is put away in order, because GRUB reads it without playing a log. The
# cut comes while directories are made and removed, each round of them committed
# by an fsync: the log then holds more than has reached its place on the disk,
# and what is in its place is older in some blocks than in others.
# Beside it large files are cut short all the time, as journald does with its
# own: one under way at the cut is on the orphan list with a name still on it.
cat > "$work/busy" <<'B'
cd /var/w; k=0
for t in 1 2 3; do
	while :; do dd if=/dev/zero of=long$t bs=1M count=200 2>/dev/null; sync long$t; truncate -s 5000 long$t; sync long$t; done &
done
while :; do
	k=$((k + 1)); d=$((k % 4))
	for i in $(seq 120); do mkdir -p $d/$k.$i/a; echo $k > $d/$k.$i/a/f; done
	rm -r $((k % 4))/$((k - 4)).* $(((k + 2) % 4))/$((k - 2)).*[13579] 2>/dev/null
	echo $k > round; sync round
done
B
work_until_cut() {
	next_ranix
	send "$work/busy" /root/busy
	g 'umount /boot/efi /boot; sysctl -qw vm.dirty_expire_centisecs=100 vm.dirty_writeback_centisecs=100; rm -rf /var/w /var/stay; mkdir /var/w /var/stay; for i in $(seq 200); do echo $i > /var/stay/$i; done; sync -f /var; nohup bash /root/busy >/dev/null 2>&1 & sleep 12; for i in $(seq 201 300); do echo $i > /var/stay/$i; done; sync /var/stay/* /var/stay; cat /var/w/round' > "$work/round"
	[ -s "$work/round" ] || lost "start $n: the work before the cut did not get far enough"
	if [ "$how" = watchdog ]; then
		local end=$((SECONDS + 90))
		while kill -0 "$qemu" 2>/dev/null && [ $SECONDS -lt $end ]; do sleep 1; done
		kill -0 "$qemu" 2>/dev/null; ok $? "2 Linux: nothing left by Ranix resets it"
	fi
	cut_power
	root_copy
	local revokes replay
	revokes=$(debugfs -c -R logdump "$work/p.img" 2>/dev/null | grep -c 'revoke table'); replay=$(dumpe2fs -h "$work/p.img" 2>/dev/null | grep -c needs_recovery)
	[ "$revokes" -gt 0 ] && [ "$replay" = 1 ] || lost "the cut left no revoke records in the log ($revokes, $replay)"
	echo "     cut after $(cat "$work/round") rounds or more; the log to be played holds $revokes revoke blocks"
	check "2 Linux, cut"
	echo "     truncates under way at the cut: $(grep -c "Truncating orphaned inode" "$work/fsck.$n")"
}
other_writes() { # Ranix, in the very directories the log is about
	local want=Ranix; [ "$kernel" != linux ] || want=Linux
	start $want
	echo "     / is $(g "awk '\$2 == \"/\" { print \$1, \$3, \$4 }' /proc/mounts" | tail -n 1)"
	grep -aoE 'ext2: .*(revoke|recover|read-only|replay)[^\r]*' "$work/serial.$n" | sed 's/^/     /'
	[ "$(g 'cat /var/stay/* | sort -n | cksum')" = "$(seq 300 | cksum)" ]
	ok $? "3 $want: what Linux had fsynced before the cut is there"
	g 'mkdir -p /var/w && cd /var/w && for d in 0 1 2 3; do mkdir -p $d; rm -rf $d/*[02468]; for i in $(seq 100); do mkdir $d/new$i && echo $i > $d/new$i/f || exit 1; done; done && dd if=/dev/zero of=big bs=1M count=40 2>/dev/null && sync'
	wrote=$?; echo "     writing to it: exit $wrote"
	echo "     fsck of / under $want: $(g 'journalctl -b -u systemd-fsck-root -o cat --no-pager | grep -E "recovering|clean," | tr "\n" " "')"
	finish; check "3 $want, on that disk"
}
linux_again() {
	start Linux
	if [ $wrote = 0 ]; then
		[ "$(g 'cat /var/w/?/new*/f | sort -n | cksum; ls -d /var/w/?/[1-9]*[02468] 2>/dev/null; stat -c %s /var/w/big')" = "$(for d in 0 1 2 3; do seq 100; done | sort -n | cksum; echo 41943040)" ]
		ok $? "4 Linux: what was written there last is there"
	fi
	! grep -aq 'EXT4-fs error' "$work/serial.$n"; ok $? "4 Linux: no ext4 error in its log"
	[ "$how" != watchdog ] || next_ranix
	finish; check "4 Linux again"
}

start Linux
if [ "$kernel" != linux ]; then
	send "$kernel" /boot/ranix-1; send "$top/scripts/grub/40_ranix" /etc/grub.d/40_ranix
	g 'chmod 755 /etc/grub.d/40_ranix; echo "export GRUB_CMDLINE_RANIX=ranix.watchdog=60" > /etc/default/grub.d/99-ranix-test.cfg'
fi
g 'update-grub' >/dev/null 2>&1
[ "$how" != watchdog ] || next_ranix
finish; check "1 Linux, installed"
for round in $(seq "$rounds"); do
	echo "== round $round of $rounds"
	if [ "$how" = watchdog ]; then
		start Ranix -global ICH9-LPC.noreboot=false -chardev stdio,id=q -mon chardev=q,mode=control
		g 'systemctl reboot'; login Linux
		echo '{"execute":"qmp_capabilities"}{"execute":"set-action","arguments":{"reboot":"shutdown"}}' >&9
	else start Linux; fi
	work_until_cut
	other_writes
	linux_again
	[ "$fails" = 0 ] || break      # the disks of the round that did damage stay
	[ "$round" != "$rounds" ] || break
	qemu-img convert -O qcow2 "$prev" "$work/flat" && rm "$work"/disk.* && mv "$work/flat" "$work/disk.$n"
	prev=$work/disk.$n
done
echo "$fails failed"
[ "$fails" = 0 ]
