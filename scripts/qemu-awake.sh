# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# To be sourced. qemu_awake DIR: QEMU options in $AWAKE that have it asked something
# every few milliseconds until it ends. For its NVMe disk: after a reset with a
# request under way QEMU (11.2) may sleep on while commands wait, until anything
# else wakes it up, and a controller that answers after seconds is what the guest sees.
qemu_awake() {
	rm -f "$1/qmp.in" "$1/qmp.out"
	mkfifo "$1/qmp.in" "$1/qmp.out"
	cat "$1/qmp.out" > /dev/null &
	( trap '' PIPE; echo '{"execute":"qmp_capabilities"}'
	  while echo '{"execute":"query-version"}'; do sleep 0.002; done ) > "$1/qmp.in" 2>/dev/null &
	AWAKE="-qmp pipe:$1/qmp"
}
