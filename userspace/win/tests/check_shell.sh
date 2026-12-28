#!/bin/bash
# SPDX-License-Identifier: EUPL-1.2
# check_shell.sh WINSTART t_shell.exe [32]: a shell and a Windows program take turns at
# one file or pipe; signals of the shell; what a program hears that has no display
export LC_ALL=C
unset DISPLAY WAYLAND_DISPLAY
S=$1 X=$2 bits=${3:-64} bad=0 n=0
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
cd "$W" || exit 1
r() { "$S" "$X" "$@"; }
is() { # NAME WANTED FILE
	n=$((n + 1))
	[ "$(tr -d '\r' < "$3")" = "$2" ] && return
	bad=$((bad + 1)); echo "$1: wanted:"; echo "$2"; echo "got:"; cat "$3"
}

{ r write one; echo two; } > o;                                 is "exe first" $'one\ntwo' o
{ echo one; r write two; } > o;                                 is "exe last" $'one\ntwo' o
{ echo one; r write two; echo three; r write four; echo five; } > o
is "exe between" $'one\ntwo\nthree\nfour\nfive' o
# the runtime keeps stdout until the end if it is a file, stderr never
{ r print one; echo two; r print three; } > o 2>&1;             is "C runtime, two streams" $'one, too\none\ntwo\nthree, too\nthree' o
echo zero > o; { r write one; echo two; } >> o;                 is "append" $'zero\none\ntwo' o
{ echo one; r write two; echo three; } | cat > o;               is "pipe" $'one\ntwo\nthree' o
echo 0123456789 > i; { r copy 4; echo; cat; } < i > o;          is "input, the rest for the shell" $'0123\n456789' o
{ head -c 0; read -r a; echo "$a"; r copy 3; echo; cat; } < <(printf 'ab\ncdefg\n') > o
is "input from a pipe" $'ab\ncde\nfg' o
printf 'ab\ncdefg\n' > i; { read -r a; echo "$a"; r copy 3; echo; cat; } < i > o
is "input, the shell first" $'ab\ncde\nfg' o
{ echo ab; r where; echo end; } > o;                            is "seek" $'aA\n012345xy89|3 2\nend' o
[ $bits = 32 ] || { { r child; echo end; } > o;                 is "a program of the program" $'before\nchild\nafter\nend' o; }

r box > o 2> e;                                                 is "message box" "yes/no 0 with an error, ok 0" o
is "text of the message box" $'Question: Overwrite?\nNote: Done' e
r clip > o;                                                     is "clipboard" "open 0 with an error, set 0" o

# NAME JOB SIGNAL WANTED: the signal comes when the program says that it is ready
signal() {
	: > o
	"$S" "$X" "$2" > o & p=$!
	for i in $(seq 200); do grep -q ready o && break; sleep 0.02; done
	kill -"$3" $p; wait $p 2> /dev/null; echo "exit $?" >> o
	is "$1" "$4" o
}
set -m                          # background jobs would ignore SIGINT otherwise
signal "Ctrl+C" event INT $'ready\nevent 0\nexit 0'
signal "Ctrl+Break" event QUIT $'ready\nevent 1\nexit 0'
signal "close" close HUP $'ready\nsaved 2\nexit 58'
signal "end" close TERM $'ready\nsaved 2\nexit 58'
signal "Ctrl+C, no" close INT $'ready\nsaved 0\nexit 58'
signal "Ctrl+C ignored" ignore INT $'ready\ngoes on\nexit 0'
echo "shell: $n checks, $bad wrong"
[ $bad = 0 ]
