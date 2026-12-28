#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# The ranix-kernel package (docs/PACKAGE.md) on an installed Debian or Ubuntu,
# in a guest with KVM: install, one start, starts that fail in five ways, keep,
# off, upgrades, a number in GRUB_DEFAULT, a missing and a damaged grubenv, a
# full /boot, and purge with a comparison of every file. All the while the
# guest's default is an entry of its owner's in custom.cfg, given by number.
#   tests/debpkgboot.sh CLOUD_IMAGE bios|uefi|sb PACKAGE.deb
# sb is UEFI with Secure Boot on (OVMF_CODE= and OVMF_VARS= with Microsoft's
# keys): the package installs, and both ways to start Ranix say why they do not.
# CLOUD_IMAGE is the maker's own (debian-13-generic-amd64.qcow2,
# noble-server-cloudimg-amd64.img); it is not written to.
# Needs qemu-system-x86_64, qemu-img, xorriso, ssh, ar, sfdisk, e2fsprogs
# and python3. WORK= (a new directory),
# PORT= (ssh on 127.0.0.1), OVMF_CODE=, OVMF_VARS= (uefi).
set -u
image=$(realpath "$1") fw=$2 deb=$(realpath "$3")
work=${WORK:-$(mktemp -d)} port=${PORT:-2399}
code=${OVMF_CODE:-/usr/share/OVMF/x64/OVMF_CODE.4m.fd}
vars=${OVMF_VARS:-/usr/share/OVMF/x64/OVMF_VARS.4m.fd}
fails=0 qemu=
mkdir -p "$work"
trap 'if [ -n "$qemu" ]; then kill "$qemu" 2>/dev/null; fi' EXIT

ok() { if [ "$1" = 0 ]; then echo "PASS $2"; else echo "FAIL $2"; fails=$((fails + 1)); fi; }
g() { timeout "${T:-120}" ssh -n -q -i "$work/key" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
	-o ConnectTimeout=5 -p "$port" root@127.0.0.1 "$@"; }
send() { ssh -q -i "$work/key" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
	-p "$port" root@127.0.0.1 "cat > $2" < "$1"; }

start_guest() {
	ssh-keygen -q -t ed25519 -N '' -f "$work/key"
	mkdir -p "$work/seed"
	printf 'instance-id: t1\nlocal-hostname: ayse-pc\n' > "$work/seed/meta-data"
	cat > "$work/seed/user-data" <<-EOF
	#cloud-config
	disable_root: false
	users:
	  - name: root
	    ssh_authorized_keys: ["$(cat "$work/key.pub")"]
	EOF
	xorriso -as mkisofs -quiet -V cidata -J -r -o "$work/seed.iso" "$work/seed" 2>/dev/null
	qemu-img create -q -f qcow2 -F qcow2 -b "$image" "$work/disk.qcow2" 6G
	flash=()
	if [ "$fw" != bios ]; then
		cp "$vars" "$work/vars.fd"
		[ "$fw" = uefi ] || flash=(-global driver=cfi.pflash01,property=secure,value=on)
		flash+=(-drive "if=pflash,format=raw,readonly=on,file=$code" -drive "if=pflash,format=raw,file=$work/vars.fd")
	fi
	qemu-system-x86_64 -machine q35,smm=on,accel=kvm -cpu host -smp 2 -m "${MEM:-2048}" \
		-global ICH9-LPC.noreboot=false "${flash[@]}" \
		-drive "if=virtio,format=qcow2,file=$work/disk.qcow2" \
		-drive "if=virtio,format=raw,readonly=on,file=$work/seed.iso" \
		-netdev "user,id=n,restrict=on,hostfwd=tcp:127.0.0.1:$port-:22" -device virtio-net-pci,netdev=n \
		-display none -monitor "unix:$work/mon,server,nowait" -serial "file:$work/serial.log" </dev/null >"$work/qemu.log" 2>&1 &
	qemu=$!
}

# until the named kernel answers in a start other than $boot, its start noted
wait_for() { # Linux|Ranix SECONDS
	local end=$((SECONDS + $2)) b
	while [ $SECONDS -lt $end ]; do
		b=$(T=12 g "grep -q '^$1 version' /proc/version && systemctl is-active -q ranix-boot-check && cat /proc/sys/kernel/random/boot_id")
		if [ -n "$b" ] && [ "$b" != "$boot" ]; then boot=$b; return 0; fi
		sleep 1
	done
	tail -n 30 "$work/serial.log" | tr -d '\r'
	return 1
}
restart_to() { # Linux|Ranix SECONDS WHAT
	t0=$SECONDS
	g 'systemctl reboot'
	wait_for "$1" "$2"; ok $? "$3 ($((SECONDS - t0)) s)"
}

# ESC on the guest's keyboard once GRUB asks for it
press_esc() {
	local from=$1 end=$((SECONDS + 60))
	until tail -c "+$from" "$work/serial.log" | grep -aq 'Press ESC'; do [ $SECONDS -lt $end ] || return 1; sleep 0.5; done
	sleep 1
	python3 -c 'import socket, sys, time
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); time.sleep(0.2)
s.send(b"sendkey esc\n"); time.sleep(0.5)' "$work/mon"
}
mine() { g 'grep -q " mine=1" /proc/cmdline'; ok $? "$1"; }
# the owner's GRUB_DEFAULT: a number in the menu
number() { g "sed -i 's/^GRUB_DEFAULT=.*/GRUB_DEFAULT=$1/' /etc/default/grub.d/95-mine.cfg; update-grub 2>/dev/null"; }

# another package of the same: VERSION-REVISION, its kernel one byte longer
repack() {
	local d=$work/re-$1 v=${1%-*}
	mkdir -p "$d/c" "$d/r"
	(cd "$d" && ar x "$deb" && tar -C c -xf control.tar.xz && tar -C r -xf data.tar.xz
	old=$(cat r/usr/lib/ranix-kernel/version)
	printf x >> "r/boot/ranix-$old"
	if [ "$old" != "$v" ]; then
		mv "r/boot/ranix-$old" "r/boot/ranix-$v"; mv "r/boot/System.map-ranix-$old" "r/boot/System.map-ranix-$v"
		echo "$v" > r/usr/lib/ranix-kernel/version
	fi
	rm c/md5sums; sed -i "s/^Version: .*/Version: $1/" c/control
	tar -C c --owner=0 --group=0 -cJf control.tar.xz . && tar -C r --owner=0 --group=0 -cJf data.tar.xz .
	ar rc "../p-$1.deb" debian-binary control.tar.xz data.tar.xz)
	send "$work/p-$1.deb" "/root/p-$1.deb"
}

cat > "$work/snap.sh" <<'EOF'
{ find /boot /etc -xdev -type f -printf '%p %m %u:%g ' -exec sh -c 'sha256sum < "$1"' _ {} \;
  find /boot /etc -xdev ! -type f -printf '%p %y %m %u:%g %l\n'
  find /boot/efi -type f -exec sha256sum {} +; } | sort > "$1.etc-boot"
find / -xdev \( -path /proc -o -path /sys -o -path /run -o -path /tmp -o -path /dev -o -path /etc \
  -o -path /boot -o -path /root -o -path /var/log/journal \) -prune -o -printf '%p %y %m %u:%g\n' | sort > "$1.rest"
EOF

# A start that must fail: Linux comes back by itself, with a report that says why
failing() { # NAME SECONDS REPORT_WORDS OPTION...
	local name=$1 secs=$2 words=$3; shift 3
	g "rm -f /var/log/ranix-kernel/report.txt; ranix-try -- $* >/dev/null"; ok $? "$name: ranix-try"
	restart_to Linux "$secs" "$name: Linux comes back by itself"
	g 'cat /var/log/ranix-kernel/report.txt' > "$work/report.$name"
	grep -q "$words" "$work/report.$name"; ok $? "$name: the report says \"$words\""
	! grep -Eq "([0-9A-Fa-f]{2}:){5}|$(g 'blkid -s UUID -o value | paste -sd"|"; cat /sys/class/dmi/id/product_serial' | grep . | paste -sd'|')" "$work/report.$name"
	ok $? "$name: the report has no IDs of this computer"
	! grep -Eq 'ayse-pc|systemd\[' "$work/report.$name"; ok $? "$name: nor its name, nor what programs wrote"
	[ -z "$(g 'grub-editenv list | grep -E "^ranix_(pending|default)=."')" ]; ok $? "$name: Linux stays the default"
}

boot=none
# The end of every run: the guest goes off in order, and e2fsck finds each ext4
# partition of its disk undamaged (free totals are settled by any mount).
at_rest() {
	g 'systemctl poweroff'
	local end=$((SECONDS + 120)) start size n=0
	while kill -0 "$qemu" 2>/dev/null && [ $SECONDS -lt $end ]; do sleep 1; done
	kill -0 "$qemu" 2>/dev/null && { ok 1 "disk: the guest goes off"; return; }
	qemu=
	qemu-img convert -O raw "$work/disk.qcow2" "$work/d.raw"
	while read -r start size; do
		dd if="$work/d.raw" of="$work/p.img" bs=1M iflag=skip_bytes,count_bytes skip=$((start * 512)) count=$((size * 512)) conv=sparse status=none
		dumpe2fs -h "$work/p.img" >/dev/null 2>&1 || continue
		n=$((n + 1)); e2fsck -fy "$work/p.img" > "$work/fsck.$n" 2>&1
		grep -vE '^$|^Pass |^Fix|^e2fsck |recovering journal|MODIFIED|could be (shorter|narrower)|files \(|[Oo]rphan(ed)? inode|^Free (blocks|inodes) count wrong \(' "$work/fsck.$n" > "$work/damage.$n"
		[ ! -s "$work/damage.$n" ]; ok $? "disk: e2fsck finds no damage in ext4 partition $n"; head -n 8 "$work/damage.$n"
	done < <(sfdisk -d "$work/d.raw" | sed -n 's/.*start= *\([0-9]*\), size= *\([0-9]*\).*/\1 \2/p')
	rm -f "$work/d.raw" "$work/p.img"
	[ $n -gt 0 ]; ok $? "disk: $n ext4 partitions read"
	! grep -aqE 'EXT4-fs error|ext2: .*(corrupt|bad )' "$work/serial.log"; ok $? "disk: no kernel reported an ext4 error"
	echo "     starts of Ranix that found a log to play: $(grep -acE 'ext2: log (replayed|holds)' "$work/serial.log")"
}

start_guest
end=$((SECONDS + 200)); until [ $SECONDS -gt $end ] || T=10 g true; do sleep 2; done
g 'cloud-init status --wait >/dev/null; update-grub 2>/dev/null; systemctl reboot'
sleep 10; until [ $SECONDS -gt $end ] || T=30 g 'systemctl is-system-running --wait >/dev/null; true'; do sleep 2; done
send "$work/snap.sh" /root/snap.sh; send "$deb" "/root/${deb##*/}"
# Debian's hourly apt-listchanges.timer turns itself off after its first run,
# which would be a difference in /etc that is not the package's: have it now
g 'systemctl start apt-listchanges.service' 2>/dev/null
# and fwupd, which a timer starts at any time, sets the mode of its fwupd.conf at its first start
g 'systemctl start fwupd.service' 2>/dev/null
# the owner's own entry, the first of the menu with one more word, by number
cat > "$work/mine.sh" <<'EOF'
awk '/^menuentry/ { on = 1 } on; on && /^}/ { exit }' /boot/grub/grub.cfg |
	sed -E "1s/'[^']*'/'mine'/; 1s/gnulinux-simple/mine/; s/^(\s+linux\s.*)/\1 mine=1 \$ranix_log/" > /boot/grub/custom.cfg
cat > /etc/default/grub.d/95-mine.cfg <<'EOC'
GRUB_DEFAULT=0
GRUB_TERMINAL="serial console"
GRUB_SERIAL_COMMAND="serial --speed=115200"
EOC
EOF
send "$work/mine.sh" /root/mine.sh; g 'sh /root/mine.sh'
nr=$(g 'grep -c "^menuentry\|^submenu" /boot/grub/grub.cfg')
[ "$fw" = bios ] || nr=$((nr + $(g 'grep -c "^[[:space:]]*menuentry .UEFI" /boot/grub/grub.cfg')))
number "$nr"
boot=$(g cat /proc/sys/kernel/random/boot_id); g 'systemctl reboot'
end=$((SECONDS + 150)); until [ $SECONDS -gt $end ] || T=60 g "test \$(cat /proc/sys/kernel/random/boot_id) != $boot && { systemctl is-system-running --wait >/dev/null; true; }"; do sleep 2; done
mine "before: the owner's entry starts, GRUB_DEFAULT=$nr"
boot=$(g cat /proc/sys/kernel/random/boot_id)
g 'sh /root/snap.sh /root/a; . /etc/os-release; echo "$PRETTY_NAME, $(uname -r), grub $(dpkg-query -W -f "\${Version}" grub-common), $(findmnt -no FSTYPE /)"'

g 'fallocate -l $(($(df -Pk /boot | awk "NR == 2 { print \$4 }") - 3000))K /boot/filler'
T=300 g "apt-get install -y /root/${deb##*/}" > "$work/full.log" 2>&1; [ $? != 0 ] && grep -q 'Nothing was changed' "$work/full.log"
ok $? "full /boot: the package says so and does not install"
g 'rm /boot/filler; sh /root/snap.sh /root/f; cmp /root/a.etc-boot /root/f.etc-boot'; ok $? "full /boot: /boot and /etc as before"

T=300 g "apt-get install -y /root/${deb##*/}" > "$work/install.log" 2>&1; ok $? "install: apt install"
g 'sh /root/snap.sh /root/b; diff /root/a.etc-boot /root/b.etc-boot' > "$work/install.diff"
[ "$(grep -c '^<' "$work/install.diff")" = 1 ] && grep -q '^< /boot/grub/grub.cfg ' "$work/install.diff"
ok $? "install: of the files there were, only grub.cfg is another"
restart_to Linux 100 "install: Linux is still the default"
mine "install: and it is the owner's entry"

if [ "$fw" = sb ]; then
	g ranix-try > "$work/try.log" 2>&1; [ $? = 1 ] && grep -q '^ranix-try: Secure Boot is on' "$work/try.log"; ok $? "secure boot: ranix-try says so"
	g 'grub-reboot "ranix-$(cat /usr/lib/ranix-kernel/version)"'
	from=$(stat -c %s "$work/serial.log")
	restart_to Linux 120 "secure boot: Linux after the entry was chosen"
	tail -c "+$from" "$work/serial.log" | grep -aq 'Ranix is not signed, so it cannot start'; ok $? "secure boot: the entry says so"
	g 'grep -q "because Secure Boot is on" /var/log/ranix-kernel/report.txt'; ok $? "secure boot: and the report"
	at_rest
echo "$fails failed"
	[ "$fails" = 0 ]; exit
fi

number $((nr + 1))
from=$(stat -c %s "$work/serial.log")
restart_to Linux 120 "number: GRUB_DEFAULT=$((nr + 1)), Ranix's place in the menu, starts Linux"
tail -c "+$from" "$work/serial.log" | grep -aq 'Neither ranix-try nor'; ok $? "number: the entry was reached and waited for a key"
from=$(stat -c %s "$work/serial.log")
g 'rm /boot/grub/grubenv; systemctl reboot'
press_esc "$from"; wait_for Ranix 100; ok $? "no grubenv: Ranix, chosen with ESC, reaches the login"
[ "$(g cat /proc/sys/kernel/ranix_deadline)" = 0 ]; ok $? "no grubenv: the 5-minute deadline is off after the login"
g 'rm -f /var/lib/ranix-kernel/good'
number "$nr"; restart_to Linux 100 "no grubenv: then Linux"
g ranix-keep >/dev/null 2>&1; [ $? = 1 ]; ok $? "keep: refused before a start that worked"

g ranix-try > "$work/try.log"; grep -q 'writes to it' "$work/try.log"; ok $? "try: it says that the disk is written"
g 'cp /boot/ranix-$(cat /usr/lib/ranix-kernel/version) /boot/ranix-99.9; update-grub 2>/dev/null'
restart_to Ranix 100 "try: Ranix reaches the login"
[ "$(g cat /proc/sys/kernel/ranix_deadline)" = 0 ]; ok $? "try: the 5-minute deadline is off after the login"
[ "$(g 'cut -d" " -f1 /var/lib/ranix-kernel/good')" = "$(g cat /usr/lib/ranix-kernel/version)" ]; ok $? "try: the version noted is the one that ran, not a newer file"
g 'rm /boot/ranix-99.9; update-grub 2>/dev/null'
restart_to Linux 100 "try: the start after it is Linux"
g 'test ! -e /var/log/ranix-kernel/report.txt'; ok $? "try: no report of a start that ended well"

failing panic 100 'Reason: wdtest: injected panic' ranix.wdtest=panic
failing root 100 'VFS: Unable to mount root fs' root=UUID=00000000-1111-2222-3333-444444444444
# a hang ends by the watchdog, or by the other CPU noticing it
failing hang 260 'no orderly end\|cpu wedged' ranix.wdtest=hang
failing nologin 200 'never reached the login' ranix.deadline=40 systemd.unit=emergency.target

g ranix-keep >/dev/null; ok $? "keep: accepted after a start that worked"
restart_to Ranix 100 "keep: Ranix starts by itself"
restart_to Ranix 100 "keep: and again"
boot=$(g cat /proc/sys/kernel/random/boot_id)
g 'echo c > /proc/sysrq-trigger' ; wait_for Linux 100; ok $? "keep: a panic after the login brings Linux once"
g 'grep -q "reached the login, and later stopped" /var/log/ranix-kernel/report.txt'; ok $? "keep: with a report"
restart_to Ranix 100 "keep: then Ranix again"
g 'grub-editenv /boot/grub/grubenv set ranix_args=ranix.wdtest=boothang'
restart_to Linux 260 "keep: a start that hangs before the login brings Linux"
restart_to Linux 100 "keep: and Linux stays the default after it"
g 'ranix-keep >/dev/null && ranix-keep --off >/dev/null'; restart_to Linux 100 "off: Linux is the default"
mine "off: and it is the owner's entry"

ver=$(g cat /usr/lib/ranix-kernel/version)
for new in "$ver-2" "$ver.1-1"; do
	repack "$new"
	g ranix-keep >/dev/null; ok $? "upgrade: keep before $new"
	T=300 g "apt-get install -y /root/p-$new.deb" > "$work/up-$new.log" 2>&1; ok $? "upgrade: to $new"
	g ranix-keep > "$work/keep.log" 2>&1; [ $? = 1 ] && grep -q 'not reached the login' "$work/keep.log"; ok $? "upgrade: keep refused, $new was not tried"
	g 'ranix-try --status' > "$work/status.log"; grep -q 'not Ranix' "$work/status.log" && ! grep -q 'is the default (' "$work/status.log"; ok $? "upgrade: --status says Linux"
	restart_to Linux 100 "upgrade: Linux starts"; mine "upgrade: and it is the owner's entry"
	g ranix-try >/dev/null; restart_to Ranix 100 "upgrade: the try of $new"
	restart_to Linux 100 "upgrade: Linux after it"
done

T=300 g 'ranix-try >/dev/null; apt-get purge -y ranix-kernel' > "$work/purge.log" 2>&1; ok $? "purge: apt purge, with a try still set"
g 'sh /root/snap.sh /root/c; diff /root/a.etc-boot /root/c.etc-boot' | tee "$work/purge.diff"
[ ! -s "$work/purge.diff" ]; ok $? "purge: /boot and /etc byte for byte as before"
g 'diff /root/a.rest /root/c.rest' | grep '^[<>]' > "$work/purge.rest"
! grep -i 'ranix\|pstore' "$work/purge.rest"; ok $? "purge: no file of the package anywhere"
g 'systemctl reboot'; sleep 8; end=$((SECONDS + 100)); until [ $SECONDS -gt $end ] || T=10 g 'grep -q "^Linux" /proc/version'; do sleep 2; done
[ $SECONDS -le $end ]; ok $? "purge: Linux starts"

T=300 g "apt-get install -y /root/${deb##*/}" >/dev/null 2>&1
g 'echo damaged > /boot/grub/grubenv; ranix-try' > "$work/try.log" 2>&1; [ $? = 1 ] && grep -q 'grubenv is damaged' "$work/try.log"; ok $? "damaged grubenv: ranix-try refuses"
T=300 g 'apt-get purge -y ranix-kernel' > "$work/purge2.log" 2>&1; ok $? "damaged grubenv: apt purge works"
[ "$(g 'grep -ci ranix- /boot/grub/grub.cfg; ls /boot | grep -c ranix; dpkg -l ranix-kernel 2>/dev/null | grep -c ^i' | paste -sd' ')" = "0 0 0" ]; ok $? "damaged grubenv: nothing is left"
at_rest
echo "$fails failed"
[ "$fails" = 0 ]
