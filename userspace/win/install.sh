#!/bin/sh
# SPDX-License-Identifier: EUPL-1.2
# install.sh: Windows programs start like any other program (docs/WINDOWS.md)
#
#   install.sh [BUILD]      copy winstart and the DLLs from BUILD (build/win) and
#                           tell the kernel that they run files starting with MZ
#   install.sh --remove     take all of it away
#
# DESTDIR=DIR installs into the tree at DIR, for an image; the running kernel is
# left alone then.
set -eu
LIB=/usr/lib/ranix/win
NAME=ranix-win
RULE=":$NAME:M::MZ::$LIB/winstart:"
MISC=/proc/sys/fs/binfmt_misc
D=${DESTDIR:-}
# systemd mounts binfmt_misc on first use where the kernel has autofs; this mounts it at boot
DROPIN=$D/etc/systemd/system/systemd-binfmt.service.d/$NAME.conf

DESKTOP=$D/usr/share/applications/ranix-winopen.desktop      # a double click on an .exe

fail() { echo "install.sh: $*" >&2; exit 1; }
[ -n "$D" ] || [ "$(id -u)" = 0 ] || fail "has to run as root"

forget() { if [ -z "$D" ] && [ -e $MISC/$NAME ]; then echo -1 > $MISC/$NAME; fi; }

if [ "${1:-}" = --remove ]; then
	forget
	rm -f "$D/etc/binfmt.d/$NAME.conf" "$DROPIN" "$DESKTOP" "$D/usr/bin/ranix-vcredist"
	rmdir "$(dirname "$DROPIN")" 2>/dev/null || :
	rm -rf "$D$LIB"
	exit 0
fi

B=${1:-$(dirname "$0")/../../build/win}
for f in winstart ntdll.dll kernel32.dll; do [ -f "$B/$f" ] || fail "$B/$f is not there: make -C userspace/win"; done
mkdir -p "$D$LIB/unix" "$D/etc/binfmt.d" "$(dirname "$DROPIN")" "$(dirname "$DESKTOP")"
# a new file each time: a running program keeps the one it has
put() { cp "$1" "$2.new"; chmod "$3" "$2.new"; mv -f "$2.new" "$2"; }
put "$B/winstart" "$D$LIB/winstart" 755
put "$(dirname "$0")/winopen" "$D$LIB/winopen" 755
mkdir -p "$D/usr/bin"
put "$(dirname "$0")/ranix-vcredist" "$D/usr/bin/ranix-vcredist" 755
put "$(dirname "$0")/ranix-winopen.desktop" "$DESKTOP" 644
mkdir -p "$D/usr/share/kio/servicemenus"
put "$(dirname "$0")/ranix-winadmin.desktop" "$D/usr/share/kio/servicemenus/ranix-winadmin.desktop" 755      # KDE runs one only if it may be executed
for f in "$B"/*.dll; do put "$f" "$D$LIB/$(basename "$f")" 644; done
if [ -d "$B/x86" ]; then
	mkdir -p "$D$LIB/x86"
	for f in "$B"/x86/*.dll; do put "$f" "$D$LIB/x86/$(basename "$f")" 644; done
fi
for f in "$B"/unix/*; do put "$f" "$D$LIB/unix/$(basename "$f")" 755; done
echo "$RULE" > "$D/etc/binfmt.d/$NAME.conf"
printf '[Unit]\nWants=proc-sys-fs-binfmt_misc.mount\nAfter=proc-sys-fs-binfmt_misc.mount\n' > "$DROPIN"

[ -n "$D" ] || ! command -v update-desktop-database > /dev/null || update-desktop-database -q /usr/share/applications || :
[ -z "$D" ] || exit 0
[ -e $MISC/register ] || mount -t binfmt_misc binfmt_misc $MISC || fail "the kernel has no binfmt_misc: only $LIB/winstart PROGRAM.EXE works"
forget
echo "$RULE" > $MISC/register
