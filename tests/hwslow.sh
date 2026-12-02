#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# Tests too slow for the per-change suite (minutes each), run by hand on real
# hardware before a change that touches what they cover lands:
#   sh tests/hwslow.sh DIR    (DIR on the ext2 root, with 66000 free inodes)
# Each prints OK or FAIL on its last line; the script exits 1 if any failed.
dir=${1:-/work}
rc=0
run() {
	name=$1; shift
	out=$("$@" 2>&1 | tail -1)
	echo "$name: $out"
	case $out in OK*) ;; *) rc=1 ;; esac
}
# ext2's directory link limit, for mkdir and rename (32000 mkdirs: ~4 min on Casper)
run emlinkrename /bin/test_emlinkrename "$dir"
exit $rc
