#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# Builds the sound core natively into a simulated machine (world.c) with a simulated
# card (card.c) and runs the tests of /dev/snd and /dev/dsp there, the same programs as
# on a real one, and the tests in this directory; each in an even world and then in ROUGH
# rough ones (default 40), where interrupts and other tasks come at any moment. A failure
# is found again with its seed: PROGRAM SEED. Any host compiler works.
#   run.sh [PROGRAM...]
set -e
D=$(cd "$(dirname "$0")" && pwd)
T=$D/../..
O=$(mktemp -d)
trap 'rm -rf "$O"' EXIT
SAN="-fsanitize=address,undefined"
echo "int main(void){return 0;}" | ${CC:-gcc} $SAN -x c - -o "$O/probe" 2>/dev/null ||
	{ SAN=; echo "note: no sanitizer runtime in ${CC:-gcc}, the tests are built without it" >&2; }
K="-std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -g -O1 $SAN -I$D/stub -I$T/include -I$T/drivers/sound"
P="-std=gnu11 -Wall -Wno-format-truncation -g -O1 $SAN -Dmain=program_main"
for f in open close read write ioctl poll mmap munmap mprotect nanosleep usleep clock_gettime fopen access stat pthread_create pthread_join; do P="$P -D$f=prog_$f"; done
for f in "$T"/drivers/sound/snd_*.c "$D"/world.c "$D"/card.c "$D"/core.c; do ${CC:-gcc} $K -c "$f" -o "$O/$(basename "$f" .c).o" & done
wait
[ $# -gt 0 ] || set -- "$T"/userspace/test_snd*.c "$T"/userspace/test_dsp*.c "$T"/userspace/test_mixer.c
for f in "$@"; do
	n=$(basename "$f" .c)
	{ ${CC:-gcc} $P -I"$D/stub" -I"$T/userspace" -c "$f" -o "$O/$n.prog" && ${CC:-gcc} $SAN -o "$O/$n" "$O/$n.prog" "$O"/*.o -lpthread; } &
done
wait
# one world: its output is kept when the last line is not OK
one() {
	timeout 120 "$1" "$2" > "$1.$2.out" 2>&1 && [ "$(tail -1 "$1.$2.out")" = OK ] && rm -f "$1.$2.out"
	return 0
}
for seed in $(seq 0 "${ROUGH:-40}"); do for f in "$@"; do echo "$O/$(basename "$f" .c) $seed"; done; done > "$O/list"
split -n "r/${JOBS:-8}" "$O/list" "$O/part."
for p in "$O"/part.*; do while read -r prog seed; do one "$prog" "$seed"; done < "$p" & done
wait
rc=0
for f in "$@"; do
	n=$(basename "$f" .c)
	bad=$(ls "$O" | sed -n "s/^$n\\.\\([0-9]*\\)\\.out\$/\\1/p" | sort -n)
	[ -x "$O/$n" ] && [ -z "$bad" ] && { echo "$n OK"; continue; }
	rc=1
	echo "$n FAILED with the seeds" $bad
	for seed in $(echo "$bad" | head -"${SHOW:-1}"); do tail -"${LINES_SHOWN:-14}" "$O/$n.$seed.out" | sed "s/^/   $seed: /"; done
done
exit $rc
