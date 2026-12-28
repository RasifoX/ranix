#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# What the ranix-kernel package's report leaves out of the kernel's log
# (scripts/deb/boot-check). Runs on the build host.
cd "$(dirname "$0")/.." || exit 1
f=$(mktemp)
trap 'rm -f "$f"' EXIT
sed -n '/^scrub()/,/^}/p; /^kernel_lines()/p' scripts/deb/boot-check > "$f"
. "$f"
bad=0
want() { # LINE RESULT
	got=$(printf '%s\n' "$1" | kernel_lines | scrub)
	if [ "$got" = "$2" ]; then echo "PASS $2"; else echo "FAIL $1: got $got, wanted $2"; bad=1; fi
}
want '[    0.079347] gpt: vda15 start=8192 size=253952 label=Ayse Yilmaz Backup' '[    0.079347] gpt: vda15 start=8192 size=253952 label=[removed]'
want '[    0.079347] gpt: vda15 start=8192 size=253952 label=' '[    0.079347] gpt: vda15 start=8192 size=253952 label='
want "[    1.2] xhci: port 3 keyboard \"Ayse's Keyboard\"" '[    1.2] xhci: port 3 keyboard "[name]"'
want '[    0.1] kvm: unrestricted guest' '[    0.1] kvm: unrestricted guest'
want 'cmdline: root=UUID=59afd750-18ea-47fb-ae09-c2e0e3318cd2 hostname=ayse-pc ro' 'cmdline: root=UUID=[id] hostname=[removed] ro'
want 'net: registered lo ip=10.0.2.15 mac=52:54:00:12:34:56' 'net: registered lo ip=[address] mac=[address]'
want '[    0.4] systemd[1]: Hostname set to <ayse-pc>.' ''
want '[    0.5] log: 5 similar lines suppressed, like: systemd[1]: Mounted home-ayse.mount' ''
exit $bad
