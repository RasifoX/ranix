#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# Every kernel command-line option the code reads is described in
# docs/man/ranix-cmdline.7: lists the ones that are not and fails.
cd "$(dirname "$0")/.."
miss=0
for o in $(grep -rhoE 'cmdline_(get|has)\("[a-zA-Z0-9_.]+"' kernel drivers arch | sed -E 's/.*\("//; s/"//' | sort -u); do
	grep -q -- "$(printf '%s' "$o" | sed 's/\./\\./g')" docs/man/ranix-cmdline.7 || { echo "undocumented: $o"; miss=1; }
done
[ $miss = 0 ] && echo "cmdline_doc: OK"
exit $miss
