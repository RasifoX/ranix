#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# userspace/win/winopen on any Linux, with a stand-in launcher, terminal and dialog.
set -u; W=$(cd "$(dirname "$0")/.." && pwd)/userspace/win/winopen; B=$(mktemp -d "${TMPDIR:-/tmp}/winopen_test.XXXXXX"); trap 'rm -rf "$B"' EXIT
U=$(printf 'win \303\274')      # a letter of two bytes
mkdir "$B/bin" "$B/a folder"; n=0
printf '#!/bin/sh\necho "in $PWD: $* admin=${RXWIN_ADMIN:-no}"; echo "gdi: no text" >&2; exit ${WANT:-0}\n' > "$B/start"
printf '#!/bin/sh\necho "DIALOG $*" >> %s; exit ${AGREE:-0}\n' "$B/said" > "$B/bin/kdialog"
printf '#!/bin/sh\necho "TERM $*" >> %s\n' "$B/said" > "$B/bin/konsole"; chmod +x "$B/start" "$B/bin/"*
exe() { head -c 512 /dev/zero > "$1"; printf MZ | dd of="$1" conv=notrunc status=none; printf '\200' | dd of="$1" bs=1 seek=60 conv=notrunc status=none; printf "\\$2" | dd of="$1" bs=1 seek=220 conv=notrunc status=none; }
exe "$B/a folder/$U.exe" 2; exe "$B/con.exe" 3; echo text > "$B/no.exe"
t() { w=$1 want=$2 say=$3; shift 3; : > "$B/said"; WANT=$want WINSTART=$B/start PATH=$B/bin:$PATH TMPDIR=$B sh "$W" "$@" > "$B/out" 2>&1 < /dev/null; r=$?; s=$(cat "$B/said" | tr '\n' ' ')
	case "$r|$s" in $say) echo "ok   $w";; *) echo "FAIL $w: $r|$s"; n=1;; esac; }
t "a window program" 0 "0|" "$B/a folder/$U.exe"
t "one that fails says why" 3 "3|DIALOG*$U.exe*error (3)*gdi: no text*" "$B/a folder/$U.exe"
cp "$B/a folder/$U.exe" "$B/setup.exe"; printf '<requestedExecutionLevel level="requireAdministrator" uiAccess="false"/>' >> "$B/setup.exe"
AGREE=0 t "one for an administrator asks" 3 "3|DIALOG*setup.exe wants to run as an administrator*admin=1*" "$B/setup.exe"
AGREE=2 t "and does not start without a yes" 3 "0|DIALOG*wants to run as an administrator*Run it? " "$B/setup.exe"
RXWIN_ADMIN=1 t "nor is it asked twice" 0 "0|" "$B/setup.exe"
printf '#!/bin/sh\nsleep 9 & echo "left one"; exit 5\n' > "$B/start"; T=$(date +%s)
t "one that leaves a child behind" 5 "5|DIALOG*left one*" "$B/a folder/$U.exe"
[ $(($(date +%s) - T)) -lt 5 ] || { echo "FAIL it waited for the child"; n=1; }
t "a console program gets a terminal" 0 "0|TERM -e sh -c*con.exe*" "$B/con.exe"
t "no program" 0 "1|DIALOG*not a Windows program*" "$B/no.exe"
t "no file" 0 "1|DIALOG*cannot be read*" "$B/gone.exe"
[ -z "$(ls "$B" | grep 'winopen\.')" ] || { echo "FAIL a file is left"; n=1; }
[ $n = 0 ] && echo OK; exit $n
