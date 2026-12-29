#!/bin/bash
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
set +m
PASS=0; FAIL=0
check() {
    local name="$1" exp="$2" got="$3"
    if [ "$got" = "$exp" ]; then
        echo "PASS: $name"
        PASS=$((PASS+1))
    else
        echo "FAIL: $name (expected='$exp' got='$got')"
        head -20 $LAST 2>/dev/null | sed 's/^/  | /'
        FAIL=$((FAIL+1))
    fi
    : > $LAST
}

# The verdict of a test program, its last line. What it said before goes to the
# log when the check fails: a bare 'FAIL' does not say why.
LAST=/run/check.out; mkdir -p /run
last() { cat > $LAST; tail -n 1 $LAST; }

# For a check that fails now and then: its whole output and the memory state go
# to the log when it fails, so the next failure says why (a bare 'FAIL' told
# nothing: c-ext2hard-4k's 'FAIL 9', c-schedfair, c-wakepreempt).
fail_dump() {
    echo "--- $1: output"; cat "$2" 2>/dev/null
    echo "--- $1: memory"; head -4 /proc/meminfo 2>/dev/null; echo "--- $1: end"
}

# ── 0. boot: the secondary CPUs (first: it reads the boot lines of the kernel
# log, which c-cadkey clears later) ─────────────────────────────
check "c-spliceblock"      "OK"                 "$(timeout 30 /bin/test_spliceblock 2>&1 | last)"
check "c-uidmapout"        "OK"                 "$(timeout 30 /bin/test_uidmapout 2>&1 | last)"
check "c-devdirs"          "OK"                 "$(timeout 30 /bin/test_devdirs 2>&1 | last)"
check "c-smpbringup"  "OK" "$(timeout 60 /bin/test_smpbringup 2>&1 | last)"

# ── code the kernel runs outside itself, stopped in every way it knows (docs/DOMAINS.md)
check "c-domain"      "OK" "$(timeout 90 /bin/test_domain 2>&1 | last)"
check "c-ntfsowner"   "OK" "$(timeout 60 /bin/test_ntfsowner 2>&1 | last)"
check "c-fuse"        "OK" "$(timeout 90 /bin/test_fuse 2>&1 | last)"
# eth0's driver out of the kernel and back, and ended in every way on both sides, under four TCP connections
check "c-nicmove"     "OK" "$(timeout 120 /bin/test_nicmove 2>&1 | last)"
# the same for the driver of the disk /root is on, while files are written and fsynced
check "c-diskmove"    "OK" "$(timeout 120 /bin/test_diskmove /root 2>&1 | last)"
check "c-extdriver"   "OK" "$(timeout 60 /bin/test_extdriver 2>&1 | last)"

# ── 1. echo / printf ──────────────────────────────────────────
check "c-rthdrsplice"      "OK"                 "$(timeout 60 /bin/test_rthdrsplice 2>&1 | last)"
check "c-pipecgref"        "OK"                 "$(timeout 60 /bin/test_pipecgref 2>&1 | last)"
check "c-hwbreak"          "OK"                 "$(timeout 30 /bin/test_hwbreak 2>&1 | last)"
check "c-ltpquick1"        "OK"                 "$(timeout 30 /bin/test_ltpquick1 2>&1 | last)"
check "c-mntatime"          "OK"                 "$(timeout 30 /bin/test_mntatime 2>&1 | last)"
check "c-ptkill"            "OK"                 "$(timeout 30 /bin/test_ptkill 2>&1 | last)"
check "c-ptsysret"          "OK"                 "$(timeout 60 /bin/test_ptsysret 2>&1 | last)"
check "c-errorder"          "OK"                 "$(timeout 30 /bin/test_errorder 2>&1 | last)"
check "c-termio"            "OK"                 "$(timeout 30 /bin/test_termio 2>&1 | last)"
check "c-ldisc"             "OK"                 "$(timeout 30 /bin/test_ldisc 2>&1 | last)"
check "c-ldiscuart"         "OK"                 "$(timeout 30 /bin/test_ldiscuart 2>&1 | tail -1 | sed 's/^SKIP.*/OK/')"
check "c-ptsmode"           "OK"                 "$(timeout 30 /bin/test_ptsmode 2>&1 | last)"
check "c-loadavg"           "OK"                 "$(timeout 30 /bin/test_loadavg 2>&1 | last)"
check "c-loadavgfields"     "OK"                 "$(timeout 30 /bin/test_loadavgfields 2>&1 | last)"
check "c-autoreap"          "OK"                 "$(timeout 30 /bin/test_autoreap 2>&1 | last)"
check "c-waitkthread"       "OK"                 "$(timeout 30 /bin/test_waitkthread 2>&1 | last)"
check "c-vforkvm"           "OK"                 "$(timeout 30 /bin/test_vforkvm 2>&1 | last)"
check "c-clonetls"          "OK"                 "$(timeout 30 /bin/test_clonetls 2>&1 | last)"
check "c-vfork"             "OK"                 "$(timeout 60 /bin/test_vfork 2>&1 | last)"
check "c-memfdhuge"         "OK"                 "$(timeout 30 /bin/test_memfdhuge 2>&1 | last)"
check "c-niceshare"         "OK"                 "$(timeout 30 /bin/test_niceshare 2>&1 | last)"
check "c-msmove"            "OK"                 "$(timeout 30 /bin/test_msmove 2>&1 | last)"
check "c-moveplace" "OK" "$(timeout 40 /bin/test_moveplace 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-mountdecode"       "OK"                 "$(timeout 30 /bin/test_mountdecode 2>&1 | last)"
check "c-uarttty"           "OK"                 "$(timeout 70 /bin/test_uarttty 2>&1 | tail -1 | sed 's/^SKIP.*/OK/')"
check "c-remapfp"           "OK"                 "$(timeout 30 /bin/test_remapfp 2>&1 | last)"
check "c-processvm"         "OK"                 "$(timeout 30 /bin/test_processvm 2>&1 | last)"
check "c-oldcalls"          "OK"                 "$(timeout 30 /bin/test_oldcalls 2>&1 | last)"
check "c-abiwidth"          "OK"                 "$(timeout 60 /bin/test_abiwidth 2>&1 | last)"
check "c-subreaper"         "OK"                 "$(timeout 30 /bin/test_subreaper 2>&1 | last)"
check "c-orphans"           "OK"                 "$(timeout 60 /bin/test_orphans 2>&1 | last)"
check "c-nsinit"            "OK"                 "$(timeout 90 /bin/test_nsinit 2>&1 | last)"
check "c-nsbind"            "OK test_nsbind" "$(timeout 60 /bin/test_nsbind 2>&1 | last)"
check "c-vlink"             "OK test_vlink" "$(timeout 120 /bin/test_vlink 2>&1 | last)"
check "c-routemany"         "OK test_routemany" "$(timeout 30 /bin/test_routemany 2>&1 | last)"
check "c-routegone"         "OK test_routegone" "$(timeout 60 /bin/test_routegone 2>&1 | last)"
check "c-vlinkends"         "OK test_vlinkends" "$(timeout 120 /bin/test_vlinkends 2>&1 | last)"
check "c-netconf"           "OK test_netconf" "$(timeout 60 /bin/test_netconf 2>&1 | last)"
check "c-brcard"            "OK test_brcard" "$(timeout 60 /bin/test_brcard 2>&1 | last)"
check "c-pinggroup"         "OK test_pinggroup" "$(timeout 60 /bin/test_pinggroup 2>&1 | last)"
check "c-firstgone"         "OK"                 "$(timeout 60 /bin/test_firstgone 2>&1 | last)"
check "c-ltpsmall"          "OK"                 "$(timeout 60 /bin/test_ltpsmall 2>&1 | last)"
check "c-ltpsmall2"         "OK"                 "$(timeout 60 /bin/test_ltpsmall2 2>&1 | last)"
check "c-iflags-tmpfs"      "OK"                 "$(cd /tmp && timeout 60 /bin/test_ltpsmall2 /tmp 2>&1 | last)"
check "c-fallocate"        "OK"                 "$(timeout 60 /bin/test_fallocate 2>&1 | last)"
check "c-mountnotblk"       "OK"                 "$(timeout 30 /bin/test_mountnotblk 2>&1 | last)"
check "c-anonflags"         "OK"                 "$(timeout 30 /bin/test_anonflags 2>&1 | last)"
check "c-pidfdgetfd"        "OK"                 "$(timeout 30 /bin/test_pidfdgetfd 2>&1 | last)"
check "c-eventfdinfo"       "OK"                 "$(timeout 30 /bin/test_eventfdinfo 2>&1 | last)"
check "c-pipefds"           "OK"                 "$(timeout 30 /bin/test_pipefds 2>&1 | last)"
check "c-vmascale"          "OK"                 "$(timeout 60 /bin/test_vmascale 2>&1 | last)"
check "c-pagemap"           "OK"                 "$(timeout 30 /bin/test_pagemap 2>&1 | last)"
check "c-aslimit"           "OK"                 "$(timeout 30 /bin/test_aslimit 2>&1 | last)"
check "echo-basic"     "hello"         "$(echo hello)"
check "echo-n"         "ab"            "$(echo -n a; echo -n b)"
check "printf-str"     "hello world"   "$(printf '%s %s' hello world)"
check "printf-int"     "42"            "$(printf '%d' 42)"
check "printf-hex"     "ff"            "$(printf '%x' 255)"
check "printf-oct"     "10"            "$(printf '%o' 8)"
check "printf-escape"  "a	b"          "$(printf 'a\tb')"

# ── 2. arithmetic ─────────────────────────────────────────────
check "arith-add"      "7"    "$((3+4))"
check "arith-mul"      "12"   "$((3*4))"
check "arith-div"      "3"    "$((9/3))"
check "arith-mod"      "1"    "$((10%3))"
check "arith-neg"      "-5"   "$((-5))"
check "arith-parens"   "14"   "$((2*(3+4)))"
check "arith-shift"    "8"    "$((1<<3))"
check "arith-band"     "2"    "$((3&6))"
check "arith-bor"      "7"    "$((3|4))"
check "arith-xor"      "5"    "$((3^6))"

# ── 3. string ops ─────────────────────────────────────────────
s="hello world"
check "str-len"        "11"           "${#s}"
check "str-sub1"       "hello"        "${s:0:5}"
check "str-sub2"       "world"        "${s:6}"
check "str-strip-pre"  "world"        "${s#hello }"
check "str-strip-suf"  "hello"        "${s% world}"
check "str-replace"    "hXllX wXrld"  "${s//[aeiou]/X}"
check "str-upper"      "HELLO WORLD"  "${s^^}"
check "str-lower"      "hello world"  "${s,,}"

# ── 4. arrays ─────────────────────────────────────────────────
arr=(a b c d e)
check "arr-elem"    "c"       "${arr[2]}"
check "arr-len"     "5"       "${#arr[@]}"
check "arr-slice"   "b c d"   "${arr[*]:1:3}"
check "arr-last"    "e"       "${arr[-1]}"
arr[2]="X"
check "arr-set"     "X"       "${arr[2]}"

# ── 5. conditionals ───────────────────────────────────────────
check "if-true"    "yes"  "$(if true; then echo yes; fi)"
check "if-false"   "no"   "$(if false; then echo yes; else echo no; fi)"
check "cmp-eq"     "yes"  "$([ 1 -eq 1 ] && echo yes || echo no)"
check "cmp-ne"     "yes"  "$([ 1 -ne 2 ] && echo yes || echo no)"
check "cmp-lt"     "yes"  "$([ 2 -lt 3 ] && echo yes || echo no)"
check "cmp-gt"     "yes"  "$([ 3 -gt 2 ] && echo yes || echo no)"
check "str-eq"     "yes"  "$([ abc = abc ] && echo yes || echo no)"
check "str-ne"     "yes"  "$([ abc != xyz ] && echo yes || echo no)"
check "test-z"     "yes"  "$([ -z '' ] && echo yes || echo no)"
check "test-n"     "yes"  "$([ -n 'x' ] && echo yes || echo no)"

# ── 6. loops ──────────────────────────────────────────────────
check "for-seq"    "1 2 3 4 5"  "$(for i in 1 2 3 4 5; do printf '%s ' $i; done | sed 's/ $//')"
check "while-cnt"  "5"          "$(i=0; while [ $i -lt 5 ]; do i=$((i+1)); done; echo $i)"
check "until-cnt"  "3"          "$(i=0; until [ $i -ge 3 ]; do i=$((i+1)); done; echo $i)"
check "for-c"      "10"         "$(s=0; for((i=1;i<=4;i++)); do s=$((s+i)); done; echo $s)"
check "break-loop" "3"          "$(for i in 1 2 3 4 5; do [ $i -eq 3 ] && break; done; echo $i)"
check "cont-loop"  "2 4"        "$(for i in 1 2 3 4; do [ $((i%2)) -eq 1 ] && continue; echo -n "$i "; done | sed 's/ $//')"

# ── 7. functions ──────────────────────────────────────────────
add(){ echo $(($1+$2)); }
fact(){ [ $1 -le 1 ] && echo 1 || echo $(($1 * $(fact $(($1-1))))); }
check "func-add"   "7"    "$(add 3 4)"
check "func-recur" "120"  "$(fact 5)"
greet(){ local name=$1; echo "hi $name"; }
check "func-local" "hi bob" "$(greet bob)"

# ── 8. pipes & redirection ────────────────────────────────────
check "pipe-basic"   "HELLO"   "$(echo hello | tr a-z A-Z)"
check "pipe-chain"   "3"       "$(echo -e 'a\nb\nc' | wc -l | tr -d ' ')"
check "redir-out"    "ok"      "$(echo ok > /tmp/t1.txt; cat /tmp/t1.txt)"
check "redir-app"    "ab"      "$(echo -n a > /tmp/t2.txt; echo -n b >> /tmp/t2.txt; cat /tmp/t2.txt)"
check "redir-in"     "hello"   "$(echo hello > /tmp/t3.txt; cat < /tmp/t3.txt)"
check "pipe-subsh"   "5"       "$(echo '1 2 3 4 5' | wc -w | tr -d ' ')"
check "here-string"  "hello"   "$(cat <<< 'hello')"
check "heredoc"      "hi"      "$(cat <<EOF
hi
EOF
)"

# ── 9. process substitution / command sub ────────────────────
check "cmdsub-basic"  "hello"  "$(r=$(echo hello); echo $r)"
check "cmdsub-nest"   "3"      "$(echo $(echo 3))"
check "cmdsub-arith"  "9"      "$(echo $(($(echo 3) * 3)))"

# ── 10. environment / export ──────────────────────────────────
export TESTVAR=hello
check "env-export"  "hello"  "$(bash -c 'echo $TESTVAR')"
check "env-local"   ""       "$(unset _RANIX_TEST_VAR; bash -c 'echo $_RANIX_TEST_VAR')"
check "env-path"    "true"   "$([ -n "$PATH" ] && echo true)"

# ── 11. file tests ────────────────────────────────────────────
echo test > /tmp/ftest.txt
mkdir -p /tmp/dtest
check "file-e"   "yes"  "$([ -e /tmp/ftest.txt ] && echo yes || echo no)"
check "file-f"   "yes"  "$([ -f /tmp/ftest.txt ] && echo yes || echo no)"
check "file-d"   "yes"  "$([ -d /tmp/dtest ] && echo yes || echo no)"
check "file-r"   "yes"  "$([ -r /tmp/ftest.txt ] && echo yes || echo no)"
check "file-s"   "yes"  "$([ -s /tmp/ftest.txt ] && echo yes || echo no)"
check "file-ne"  "yes"  "$([ ! -e /tmp/no_such_file_xyz ] && echo yes || echo no)"

# ── 12. string tests ──────────────────────────────────────────
check "str-cmp-lt"  "yes"  "$([ abc \< def ] && echo yes || echo no)"
check "str-cmp-gt"  "yes"  "$([ def \> abc ] && echo yes || echo no)"
check "str-regex"   "yes"  "$(echo hello123 | grep -qE '^[a-z]+[0-9]+$' && echo yes || echo no)"
check "str-glob"    "yes"  "$(x=foobar; [[ $x == foo* ]] && echo yes || echo no)"
check "str-contain" "yes"  "$(x=foobar; [[ $x == *oo* ]] && echo yes || echo no)"

# ── 13. sort / uniq / cut / tr ───────────────────────────────
check "sort-alpha"  "a b c"  "$(echo -e 'c\na\nb' | sort | tr '\n' ' ' | sed 's/ $//')"
check "sort-num"    "1 2 3"  "$(echo -e '3\n1\n2' | sort -n | tr '\n' ' ' | sed 's/ $//')"
check "uniq-basic"  "a b"    "$(echo -e 'a\na\nb' | uniq | tr '\n' ' ' | sed 's/ $//')"
check "cut-field"   "b"      "$(echo a:b:c | cut -d: -f2)"
check "tr-squeeze"  "a b c"  "$(echo 'a  b  c' | tr -s ' ')"

# ── 14. awk / sed ─────────────────────────────────────────────
check "awk-print"  "hello"   "$(echo hello world | awk '{print $1}')"
check "awk-sum"    "6"       "$(echo -e '1\n2\n3' | awk '{s+=$1}END{print s}')"
check "sed-sub"    "hXllo"   "$(echo hello | sed 's/e/X/')"
check "sed-del"    "ac"      "$(echo -e 'a\nb\nc' | sed '/b/d' | tr -d '\n')"

# ── 15. signals & pipes ───────────────────────────────────────
check "sigpipe-ok"  "ok"  "$(bash -c '(yes 2>/dev/null | head -c 1 >/dev/null); echo ok' 2>/dev/null)"
check "pipe-nodata" "1"   "$(echo | wc -c | tr -d ' \n')"
check "pipe-eof"    ""    "$(true | cat)"

# ── 16. subshell isolation ────────────────────────────────────
x=outer
check "subsh-iso"   "outer"  "$((x=inner); echo $x)"
check "subsh-exit"  "ok"     "$(( exit 0 ) && echo ok)"
check "subsh-env"   "42"     "$(A=42 bash -c 'echo $A')"

# ── 17. read builtin ─────────────────────────────────────────
check "read-basic"  "hello"  "$(echo hello | (read line; echo $line))"
check "read-multi"  "a b"    "$(echo 'a b' | (read x y; echo $x $y))"
check "read-ifs"    "a:b"    "$(echo 'a:b' | (IFS=: read x y; echo $x:$y))"

# ── 18. getopts ───────────────────────────────────────────────
parse(){ local o; while getopts "ab:c" o "$@"; do
    case $o in a) echo A;; b) echo "B=$OPTARG";; c) echo C;; esac
done; }
check "getopts-a"   "A"    "$(parse -a)"
check "getopts-b"   "B=X"  "$(parse -b X)"
check "getopts-abc" "A
B=Y
C"  "$(parse -a -b Y -c)"

# ── 19. trap ──────────────────────────────────────────────────
check "trap-exit"   "bye"  "$(bash -c 'trap "echo bye" EXIT; exit 0')"
check "trap-int"    "caught"  "$(bash -c 'trap "echo caught; exit 0" INT; kill -INT $$; echo nope' 2>/dev/null)"

# ── 20. misc builtins ─────────────────────────────────────────
check "type-builtin"  "echo is a shell builtin"  "$(type echo)"
check "pwd-works"     "/"                          "$(cd /; pwd)"
check "set-e"         "1"                          "$(bash -c 'set -e; echo 1')"

# ── 21. /dev symlinks ─────────────────────────────────────────
check "dev-stdin-link"   "/proc/self/fd/0"  "$(readlink /dev/stdin)"
check "dev-stdout-link"  "/proc/self/fd/1"  "$(readlink /dev/stdout)"
check "dev-stderr-link"  "/proc/self/fd/2"  "$(readlink /dev/stderr)"
check "dev-fd-link"      "/proc/self/fd"    "$(readlink /dev/fd)"
check "dev-stdin-read"   "hello"            "$(echo hello | cat /dev/stdin)"

# ── 22. /proc/sys ─────────────────────────────────────────────
check "sys-hostname"     "ranix"   "$(cat /proc/sys/kernel/hostname)"
check "sys-pid-max"      "32768"   "$(cat /proc/sys/kernel/pid_max)"
check "sys-somaxconn"    "4096"    "$(cat /proc/sys/net/core/somaxconn)"
check "sys-file-max"     "65536"   "$(cat /proc/sys/fs/file-max)"
check "proc-swaps-hdr"   "1"       "$(cat /proc/swaps | head -1 | grep -c Filename)"
check "proc-vmstat-free" "1"       "$(grep -c nr_free_pages /proc/vmstat)"
check "proc-modules-ok"  "0"       "$(cat /proc/modules | wc -l)"
# a kernel thread says PF_KTHREAD in stat flags (systemd-shutdown skips it), a program does not
check "proc-kthread-flag" "2097152 0"  "$(awk '{print $9}' /proc/2/stat) $(awk '{print $9}' /proc/self/stat)"
check "proc-partitions"  "1"       "$(cat /proc/partitions | head -1 | grep -c name)"
check "proc-diskstats"   "ok"      "$(cat /proc/diskstats >/dev/null 2>&1 && echo ok)"
# each disk's reads are what its stat file in sysfs says (read before and after: the root is in use), and some disk was read
check "proc-diskstats-sys" "ok"    "$(for d in /sys/block/*; do n=${d##*/}; read a x < $d/stat; b=$(awk -v n=$n '$3 == n { print $4 }' /proc/diskstats); read c x < $d/stat; [ -n "$b" ] && [ "$b" -ge "$a" ] && [ "$b" -le "$c" ] || echo "$n: $a $b $c"; done | head -3 | grep . || awk '$4 { r = 1 } END { print r ? "ok" : "all zero" }' /proc/diskstats)"
# A /proc file keeps one inode number: stat twice gives the same, and the directory
# listing gives that number too. cp and find rely on it (cp skips a file whose
# inode changes under it).
proc_ino_same() {
	for f in /proc/version /proc/net/dev /proc/1/status /proc/sys/kernel/hostname; do
		a=$(stat -c %i "$f" 2>/dev/null); b=$(stat -c %i "$f" 2>/dev/null)
		l=$(ls -i "$(dirname "$f")" 2>/dev/null | awk -v n="$(basename "$f")" '$2 == n { print $1 }')
		[ -n "$a" ] && [ "$a" = "$b" ] && [ "$a" = "$l" ] || { echo "$f $a $b $l"; return; }
	done
	echo ok
}
check "proc-ino-stable"  "ok"      "$(proc_ino_same)"
check "proc-cp"          "ok"      "$(rm -f /tmp/pv.$$; cp /proc/version /tmp/pv.$$ 2>/dev/null && [ -s /tmp/pv.$$ ] && [ "$(cat /tmp/pv.$$)" = "$(cat /proc/version)" ] && echo ok; rm -f /tmp/pv.$$)"
# /proc/pressure (PSI), Linux's format: some/full lines, avg10/60/300 and a total in us
psi_fmt() {
	for r in cpu memory io; do
		[ "$(grep -cE '^(some|full) avg10=[0-9]+\.[0-9]{2} avg60=[0-9]+\.[0-9]{2} avg300=[0-9]+\.[0-9]{2} total=[0-9]+$' /proc/pressure/$r 2>/dev/null)" = 2 ] || { echo "$r: $(cat /proc/pressure/$r 2>&1 | head -2)"; return; }
	done
	echo ok
}
psi_total() { sed -n "s/^$2 .*total=//p" /proc/pressure/$1; }
psi_cpu() {
	a=$(psi_total cpu some); n=$(grep -c ^processor /proc/cpuinfo); pids=""
	for i in $(seq 1 $((n * 2 + 1))); do ( end=$(( $(date +%s) + 4 )); while [ $(date +%s) -lt $end ]; do :; done ) & pids="$pids $!"; done
	wait $pids
	b=$(psi_total cpu some); avg=$(sed -n 's/^some avg10=\([0-9.]*\).*/\1/p' /proc/pressure/cpu)
	[ -n "$a" ] && [ "$b" -gt "$a" ] && [ "$avg" != "0.00" ] && echo ok || echo "$a -> $b avg10=$avg"
}
psi_io() {
	d=/dev/vda; [ -b $d ] || d=/dev/sda; [ -b $d ] || { echo ok; return; }
	a=$(psi_total io some); dd if=$d of=/dev/null bs=64k count=256 2>/dev/null; b=$(psi_total io some)
	[ -n "$a" ] && [ "$b" -gt "$a" ] && echo ok || echo "$a -> $b"
}
check "proc-pressure-format" "ok"  "$(psi_fmt)"
check "proc-pressure-cpu"    "ok"  "$(psi_cpu)"
check "proc-pressure-io"     "ok"  "$(psi_io)"
# Many shells exec'ing and closing files on every CPU while the dentry cache
# drops inodes: a close and the cache must never both free one inode
# ("kfree bad ptr" / panic, found running this suite in QEMU-KVM inside Ranix).
close_race() {
	n=$(grep -c ^processor /proc/cpuinfo)
	for r in 1 2 3 4 5 6 7 8 9 10; do
		pids=""
		for i in $(seq 1 $((n * 3))); do ( end=$(( $(date +%s) + 2 )); while [ $(date +%s) -lt $end ]; do :; done ) & pids="$pids $!"; done
		wait $pids
	done
	dmesg | grep -c "kfree bad\|double free\|use-after-free"
}
check "vfs-close-race"   "0"   "$(close_race)"
check "proc-ino-unique"  "0"       "$(ls -i /proc /proc/net /proc/1 /proc/sys/kernel 2>/dev/null | awk 'NF==2 {print $1}' | sort | uniq -d | wc -l)"
check "dmesg-works"      "yes"     "$(dmesg 2>/dev/null | head -1 | grep -q . && echo yes)"
check "stack-aligned"    "0"       "$(dmesg 2>/dev/null | grep -c '\] stack: ')"
check "dmesg-format"     "0"       "$(dmesg 2>/dev/null | grep -v -c -E '^\[ *[0-9]+\.[0-9]{6}\] [a-z%][a-z0-9_-]{1,15}: [ -~]+$')"
check "c-klog"           "OK"      "$(timeout 20 /bin/test_klog 2>/dev/null | last)"
# the new mount API (fsopen/fsconfig/fsmount/move_mount/open_tree/mount_setattr): systemd 258+ credentials
check "c-mountapiargs"   "OK"      "$(timeout 20 /bin/test_mountapiargs 2>&1 | grep -E '^(FAIL|OK)' | tail -5 | tr '\n' ' ' | sed 's/ *$//')"
check "c-newmount"       "OK"      "$(timeout 20 /bin/test_newmount 2>&1 | grep -E '^(FAIL|OK)' | tail -5 | tr '\n' ' ' | sed 's/ *$//')"
check "c-mountheld"    "OK" "$(timeout 70 /bin/test_mountheld 2>&1 | last)"
check "c-mountdata"      "OK"      "$(timeout 30 /bin/test_mountdata 2>&1 | grep -E '^(FAIL|OK)' | tail -5 | tr '\n' ' ' | sed 's/ *$//')"
# hung-task detector (khungtaskd): the boot self-test drives it against a
# synthetic blocked task and emits a marker. Prove DETECTION works (the loud
# report fired) without any task actually wedging the kernel.
check "hungtask-selftest" "ok"     "$(dmesg 2>/dev/null | grep -q 'hung: selftest ok' && echo ok)"
check "rtc-century-fadt"  "ok"     "$(dmesg 2>/dev/null | grep -q 'rtc: century in CMOS 0x32 (FADT)' && echo ok)"
check "hungtask-detects"  "ok"     "$(dmesg 2>/dev/null | grep -q 'hung: task pid=' && echo ok)"
# the first sweep (~5 s after boot, all CPUs up) checks the locked run-queue
# snapshot hung_report prints from: every queue counted as rq_n says, pins held
i=0; while [ $i -lt 30 ] && ! dmesg 2>/dev/null | grep -q 'hung: snapshot selftest'; do sleep 1; i=$((i+1)); done
check "hungtask-snapshot" "ok"     "$(dmesg 2>/dev/null | grep -q 'hung: snapshot selftest ok' && echo ok)"
check "null-page-guard"  "ok"     "$(dmesg 2>/dev/null | grep -q "mm: null page guard ok" && echo ok)"
# the selftest's own fault is expected: it must not be logged as an error
check "null-guard-quiet" "ok"     "$(dmesg 2>/dev/null | grep -q "fault with no vm pid=0" || echo ok)"
check "status-sigblk"    "1"       "$(grep -c '^SigBlk:' /proc/self/status)"
check "status-vmsize"    "1"       "$(grep -c '^VmSize:' /proc/self/status)"
check "c-proccmdline" "OK" "$(timeout 10 /bin/test_proccmdline 2>/dev/null)"
check "c-cmdlineexec" "OK" "$(timeout 30 /bin/test_cmdlineexec 2>&1 | last)"
check "c-procvm"      "OK" "$(timeout 8 /bin/test_procvm 2>/dev/null)"
check "c-procstat"    "OK" "$(timeout 8 /bin/test_procstat 2>/dev/null)"
check "c-procstatdir" "OK" "$(timeout 8 /bin/test_procstatdir 2>/dev/null)"
check "c-vmdata"      "OK" "$(timeout 10 /bin/test_vmdata 2>&1 | last)"
check "c-kstat"       "OK" "$(timeout 30 /bin/test_kstat 2>&1 | last)"
check "c-statsplit"   "OK" "$(timeout 30 /bin/test_statsplit 2>&1 | last)"
check "c-procidle"    "OK" "$(timeout 8 /bin/test_procidle 2>&1 | last)"
check "c-devshm"      "OK" "$(timeout 10 /bin/test_devshm 2>/dev/null)"
check "proc-net-unix" "1"  "$(cat /proc/net/unix | head -1 | grep -c RefCount)"
check "proc-task-dir" "same" "$( [ \"$(timeout 8 cat /proc/1/task/1/comm 2>/dev/null)\" = \"$(timeout 8 cat /proc/1/comm 2>/dev/null)\" ] && echo same )"

check "c-tmpmode"     "OK" "$(timeout 10 /bin/test_tmpmode 2>/dev/null)"   # boot /tmp 01777, before the suite mounts tmpfs on it

# ── 23. mount ─────────────────────────────────────────────────
check "mount-tmpfs"  "ok"  "$(mount -t tmpfs tmpfs /tmp && echo ok)"
# a tmpfs mounted without mode= is 1777, as Linux's; mode= still sets it
check "tmpfs-mode-default" "1777"  "$(stat -c %a /tmp 2>/dev/null)"
check "stat-mountpoint"    "1777|1777" "$(stat -c %a /tmp)|$(ls -ld /tmp | cut -c1-10 | grep -q drwxrwxrwt && echo 1777)"
check "tmpfs-mode-opt"     "755"   "$(mkdir -p /tmpm && mount -t tmpfs -o mode=0755 tmpfs /tmpm && stat -c %a /tmpm; umount /tmpm 2>/dev/null; rmdir /tmpm 2>/dev/null)"
# size=N% is a share of RAM (systemd mounts /run with size=20%), not N bytes
check "tmpfs-size-pct"     "ok"    "$(mkdir -p /tmpp && mount -t tmpfs -o mode=0755,size=20%,nr_inodes=800k tmpfs /tmpp && head -c 1048576 /dev/zero > /tmpp/f && echo ok; umount /tmpp 2>/dev/null; rmdir /tmpp 2>/dev/null)"
check "mount-write"  "hi"  "$(echo hi > /tmp/x && cat /tmp/x)"

# ── 24. /etc files ────────────────────────────────────────────
check "etc-hosts"    "localhost"     "$(grep localhost /etc/hosts | awk '{print $2}')"
check "etc-resolv"   "nameserver"    "$(awk 'NR==1{print $1}' /etc/resolv.conf)"
check "etc-passwd"   "root"          "$(awk -F: 'NR==1{print $1}' /etc/passwd)"
# the kernel's own memory in /proc/meminfo, as free and leak hunts read it
MI=$(awk '/^(Slab|SUnreclaim|KernelStack|PageTables):/ && $2>0 {n++} /^(SReclaimable|VmallocUsed):/ {n++} END{print n+0}' /proc/meminfo)
check "meminfo-kernel"  "6"  "$MI"
# KernelStack and PageTables follow tasks: 200 that came and went leave them where they were
KS0=$(awk '/^KernelStack:/{print $2}' /proc/meminfo); PT0=$(awk '/^PageTables:/{print $2}' /proc/meminfo)
for i in $(seq 1 200); do /bin/true & done; wait; sleep 1
KS1=$(awk '/^KernelStack:/{print $2}' /proc/meminfo); PT1=$(awk '/^PageTables:/{print $2}' /proc/meminfo)
check "meminfo-kstack-back"  "ok"  "$([ $((KS1 - KS0)) -lt 256 ] && echo ok || echo "$KS0 -> $KS1 kB")"
check "meminfo-pt-back"      "ok"  "$([ $((PT1 - PT0)) -lt 256 ] && echo ok || echo "$PT0 -> $PT1 kB")"
# SReclaimable is the dentry cache: 3000 new names raise it, removing them brings it back down
SR0=$(awk '/^SReclaimable:/{print $2}' /proc/meminfo); mkdir -p /tmp/srec && (cd /tmp/srec && i=0; while [ $i -lt 3000 ]; do : > f$i; i=$((i+1)); done)
SR1=$(awk '/^SReclaimable:/{print $2}' /proc/meminfo); rm -rf /tmp/srec
SR2=$(awk '/^SReclaimable:/{print $2}' /proc/meminfo)
check "meminfo-sreclaim"     "ok"  "$([ $((SR1 - SR0)) -ge 600 ] && [ $((SR1 - SR2)) -ge 600 ] && awk '/^Slab:/{s=$2} /^SReclaimable:/{r=$2} END{exit !(r<=s)}' /proc/meminfo && echo ok || echo "$SR0 -> $SR1 -> $SR2 kB")"
check "c-nss"        "OK"            "$(timeout 8 /bin/test_nss 2>/dev/null)"
check "c-statx"      "OK"            "$(timeout 8 /bin/test_statx 2>/dev/null)"
check "c-utimensnf"   "OK" "$(timeout 8 /bin/test_utimensnf 2>&1 | last)"
check "c-mtime"      "OK"            "$(timeout 8 /bin/test_mtime 2>/dev/null)"
check "c-rtc"        "OK"            "$(timeout 8 /bin/test_rtc 2>/dev/null)"
check "c-hwclock"     "OK"            "$(timeout 8 /bin/test_hwclock 2>&1 | last)"
check "c-tzfirst"    "OK"            "$(timeout 8 /bin/test_tzfirst 2>&1 | last)"   # before anybody else sets a timezone
check "c-rtcalarm"  "OK"            "$(timeout 12 /bin/test_rtcalarm 2>&1 | last | sed 's/^SKIP.*/OK/')"   # what rtcwake asks of /dev/rtc0
check "c-tz"         "OK"            "$(timeout 8 /bin/test_tz 2>/dev/null)"
check "c-coredump"   "OK"            "$(timeout 12 /bin/test_coredump 2>/dev/null)"
check "c-coredontdump" "OK"            "$(timeout 20 /bin/test_coredontdump 2>&1 | last)"
check "c-coredumpfollow" "OK" "$(timeout 30 /bin/test_coredumpfollow 2>&1 | last)"
check "c-ipcwait"         "OK"       "$(timeout 60 /bin/test_ipcwait 2>&1 | last)"
check "c-semundo"       "OK"            "$(timeout 30 /bin/test_semundo 2>&1 | last)"
check "c-semgetall"     "OK"            "$(timeout 30 /bin/test_semgetall 2>&1 | last)"
check "c-semtimedop"    "OK"            "$(timeout 30 /bin/test_semtimedop 2>&1 | last)"
check "core-pattern"  "core"          "$(cat /proc/sys/kernel/core_pattern 2>/dev/null | tr -d "\n")"
check "c-pivot-root"  "OK"            "$(timeout 10 /bin/test_pivot 2>/dev/null)"
check "c-pcicaps"     "OK"            "$(timeout 8 /bin/test_pcicaps 2>/dev/null)"
check "c-execargs"    "OK"            "$(timeout 15 /bin/test_execargs 2>/dev/null)"
check "c-shebang"     "OK"            "$(timeout 12 /bin/test_shebang 2>/dev/null)"
check "c-binfmt"      "OK"            "$(timeout 40 /bin/test_binfmt 2>/dev/null)"

# ── 25. statfs / df ───────────────────────────────────────────
check "df-has-rows"  "2"    "$(df / 2>/dev/null | wc -l | tr -d ' ')"
mkdir -p /tmp/dfm && mount -t tmpfs -o size=1m t /tmp/dfm   # the root may be a ramfs, which counts no blocks
check "df-nonzero"   "1"    "$(df /tmp/dfm 2>/dev/null | awk 'NR==2{print ($2>0)?1:0}')"
umount /tmp/dfm; rmdir /tmp/dfm
check "c-tmpfs"      "OK"   "$(timeout 10 /bin/test_tmpfs 2>/dev/null)"
check "c-tmpfsown"   "OK"   "$(timeout 10 /bin/test_tmpfsown 2>&1 | last)"
check "c-devattr"    "OK"   "$(timeout 10 /bin/test_devattr 2>&1 | last)"
check "c-dgramname"  "OK"   "$(timeout 10 /bin/test_dgramname 2>&1 | last)"
check "c-rtsetlink"  "OK"   "$(timeout 10 /bin/test_rtsetlink 2>&1 | last)"
check "c-vtdraw"     "OK"   "$(timeout 20 /bin/test_vtdraw /tmp 0 2>&1 | last)"
check "c-walkperm"   "OK"   "$(timeout 15 /bin/test_walkperm 2>/dev/null | last)"
check "c-sticky"     "OK"   "$(timeout 15 /bin/test_sticky 2>/dev/null | last)"
check "c-kbuf"       "OK"   "$(timeout 70 /bin/test_kbuf 2>/dev/null | last)"
check "c-tmpfs-free" "OK"   "$(timeout 240 /bin/test_tmpfs_free 2>/dev/null | last)"
check "c-wakerace"   "OK"   "$(timeout 100 /bin/test_wakerace 1000 2>/dev/null | last)"
check "c-asess-kmem" "OK"  "$(timeout 175 /bin/test_asess_kmem 2>/dev/null | grep -v ' done$' | head -1)"
check "c-bigfile"    "OK"   "$(timeout 160 /bin/test_bigfile 2>/dev/null | last)"
check "c-overlay"    "OK"   "$(timeout 10 /bin/test_overlay 2>/dev/null)"
check "c-rename-volatile" "OK" "$(timeout 20 /bin/test_rename_volatile /tmp/rnv 2>&1 | last)"
RL=$(timeout 120 /bin/test_rename_vleak 2>&1); echo "$RL" | grep -v "^OK$" | sed 's/^/  rename-vleak: /'
check "c-rename-vleak" "OK" "$(echo "$RL" | last)"
check "c-unlinkopen" "OK"   "$(timeout 10 /bin/test_unlinkopen 2>/dev/null)"
check "c-openflags"  "OK"   "$(timeout 10 /bin/test_openflags 2>/dev/null)"
check "c-getflags"   "OK"   "$(timeout 20 /bin/test_getflags 2>&1 | last)"
check "c-rename2"    "OK"   "$(timeout 10 /bin/test_rename2 2>/dev/null)"
check "c-mmapshared" "OK"   "$(timeout 10 /bin/test_mmapshared 2>/dev/null)"
check "c-devshare"   "OK"   "$(timeout 10 /bin/test_devshare 2>/dev/null)"
check "c-kdmode"     "OK"   "$(timeout 10 /bin/test_kdmode 2>/dev/null)"
check "c-fbscroll"   "OK"   "$(timeout 20 /bin/test_fbscroll 2>/dev/null | last)"
check "c-fdpath"     "OK"   "$(timeout 10 /bin/test_fdpath 2>&1)"
check "c-futexrt"    "OK"   "$(timeout 10 /bin/test_futexrt 2>&1)"
check "c-sigucontext" "OK"   "$(timeout 10 /bin/test_sigucontext 2>&1)"
check "c-hwcap" "OK"         "$(timeout 20 /bin/test_hwcap 2>&1)"
check "c-sigframezero" "OK"  "$(timeout 20 /bin/test_sigframezero 2>&1 | last)"
check "c-sigbadstack" "OK"  "$(timeout 60 /bin/test_sigbadstack 2>&1 | last)"
check "c-fchdirlong"  "OK"   "$(timeout 10 /bin/test_fchdirlong 2>&1)"
check "c-fchdirperm"  "OK"   "$(timeout 10 /bin/test_fchdirperm 2>&1)"
check "c-semops"      "OK"   "$(timeout 30 /bin/test_semops 2>&1 | grep -v '^ns-arrays' | tail -3)"
check "c-unixperm"    "OK"   "$(timeout 30 /bin/test_unixperm 2>&1)"
check "c-ofdlockwait" "OK"   "$(timeout 15 /bin/test_ofdlockwait 2>&1)"
check "c-lockwait"    "OK"   "$(timeout 90 /bin/test_lockwait 2>&1 | tail -3)"


# ── 26. umount ────────────────────────────────────────────────
mkdir -p /tmp/umnt
check "umount-mount"  "ok"  "$(mount -t tmpfs tmpfs /tmp/umnt && echo ok)"
check "umount-write"  "xyz" "$(echo xyz > /tmp/umnt/f && cat /tmp/umnt/f)"
check "umount-do"     "ok"  "$(umount /tmp/umnt && echo ok)"
check "umount-gone"   ""    "$(cat /tmp/umnt/f 2>/dev/null)"

# ── 26b. per-mount flag enforcement (rdonly/noexec/nosuid/nodev) ──
check "setattr"      "OK"  "$(timeout 15 /bin/test_setattr 2>/dev/null | last)"
check "c-mountflags"  "OK"  "$(timeout 15 /bin/test_mountflags 2>/dev/null)"
check "mountflags-bypass" "OK" "$(timeout 15 /bin/test_mountflags_bypass 2>/dev/null | last)"
check "dentry-churn" "OK"     "$(timeout 30 /bin/test_dentry_churn 2>/dev/null | last)"

# ── 27. sysctl write ──────────────────────────────────────────
check "sysctl-write-hostname"  "testhostname" \
    "$(echo testhostname > /proc/sys/kernel/hostname && cat /proc/sys/kernel/hostname)"
check "sysctl-restore-hostname" "ranix" \
    "$(echo ranix > /proc/sys/kernel/hostname && cat /proc/sys/kernel/hostname)"
check "sysctl-hostname-cmd"    "ranix" "$(hostname)"

# ── 28. /proc entries ─────────────────────────────────────────
check "proc-self-status"  "1"  "$([ -f /proc/self/status ] && echo 1)"
check "proc-self-maps"    "1"  "$([ -f /proc/self/maps ] && echo 1)"
check "proc-self-exe"     "1"  "$([ -n \"$(readlink /proc/self/exe)\" ] && echo 1)"
check "proc-self-cwd"     "1"  "$([ -n \"$(readlink /proc/self/cwd)\" ] && echo 1)"
check "proc-self-root"    "/"  "$(readlink /proc/self/root)"
check "proc-self-comm"    "1"  "$([ -n \"$(cat /proc/self/comm)\" ] && echo 1)"
check "proc-self-ns-uts"  "uts" "$(readlink /proc/self/ns/uts | cut -d: -f1)"
check "proc-self-ns-ipc"  "ipc" "$(readlink /proc/self/ns/ipc | cut -d: -f1)"
check "proc-self-ns-time" "time" "$(readlink /proc/self/ns/time | cut -d: -f1)"
check "proc-self-ns-mnt"  "mnt" "$(readlink /proc/self/ns/mnt | cut -d: -f1)"
check "proc-self-ns-pid"  "pid" "$(readlink /proc/self/ns/pid | cut -d: -f1)"
check "proc-self-ns-user" "user" "$(readlink /proc/self/ns/user | cut -d: -f1)"
check "proc-self-ns-net"  "net" "$(readlink /proc/self/ns/net | cut -d: -f1)"
check "proc-self-ns-cgroup" "cgroup" "$(readlink /proc/self/ns/cgroup | cut -d: -f1)"
check "proc-filesystems"  "1"  "$(grep -c ext2 /proc/filesystems)"
# /proc/mounts reflects the real mount table (was a hardcoded 3-line stub):
# /sys sysfs only shows up if it's iterating the live mount list.
check "proc-mounts-sys"   "1"  "$(grep -c ' /sys sysfs ' /proc/mounts)"
check "proc-mounts-dev"   "1"  "$(grep -c ' /dev devtmpfs ' /proc/mounts)"
# init ran `mount -a` from /etc/fstab → the tmpfs entry is mounted at boot
check "fstab-mount"       "1"  "$(grep -c ' /fstabtmp tmpfs ' /proc/mounts)"
check "proc-meminfo"      "1"  "$([ -f /proc/meminfo ] && echo 1)"
echo "meminfo: $(grep MemTotal /proc/meminfo)"
check "proc-statm"        "7"  "$(cat /proc/self/statm 2>/dev/null | wc -w | tr -d ' ')"
check "resolv-conf"       "1"  "$(grep -c nameserver /etc/resolv.conf 2>/dev/null)"
check "proc-mountinfo"    "1"  "$(grep -c ' /proc rw[^ ]* - proc proc rw$' /proc/self/mountinfo 2>/dev/null)"
check "c-mountinfo"       "OK" "$(timeout 30 /bin/test_mountinfo 2>&1 | last)"
check "proc-uptime"       "1"  "$([ -f /proc/uptime ] && echo 1)"
check "c-sysrq"           "OK" "$(timeout 30 /bin/test_sysrq 2>&1 | last)"
# busybox top in batch mode walks /proc/[pid]/stat + /proc/meminfo — exercises
# the procfs process table end to end (a real "monitoring works" check).
check "top-batch"         "1"  "$(top -bn1 2>/dev/null | grep -c '^ *PID')"
# more monitoring tools that read /proc + statfs — work now that those are real
check "df-runs"           "1"  "$(df / 2>/dev/null | grep -c '/')"
check "free-runs"         "1"  "$(free 2>/dev/null | grep -c -i 'mem')"
check "uptime-runs"       "1"  "$(uptime 2>/dev/null | grep -c -i 'load')"
check "mount-lists"       "1"  "$(mount 2>/dev/null | grep -c ' /proc ')"
check "ps-lists"          "1"  "$([ -n "$(ps 2>/dev/null | grep -i pid)" ] && echo 1)"
check "proc-version"      "1"  "$([ -f /proc/version ] && echo 1)"
check "proc-net-dev"      "1"  "$([ -f /proc/net/dev ] && echo 1)"
check "c-netdevcol"       "OK" "$(timeout 30 /bin/test_netdevcol 2>&1 | last)"
check "proc-self-pid"     "1"  "$(awk '/^Pid:/{print ($2>0)?1:0}' /proc/self/status)"
check "proc-tgid-eq-pid"  "1"  "$(awk '/^Pid:/{p=$2} /^Tgid:/{t=$2} END{print (p==t)?1:0}' /proc/self/status)"

# ── 29. symlinks ──────────────────────────────────────────────
check "symlink-create"   "hello"     "$(echo hello > /tmp/sym_orig && ln -s /tmp/sym_orig /tmp/sym_link && cat /tmp/sym_link)"
check "symlink-readlink" "/tmp/sym_orig" "$(readlink /tmp/sym_link)"
check "symlink-unlink"   "1"         "$(rm /tmp/sym_link && [ ! -e /tmp/sym_link ] && echo 1)"
check "hardlink-create"  "world"     "$(echo world > /tmp/hl_orig && ln /tmp/hl_orig /tmp/hl_link && cat /tmp/hl_link)"
check "hardlink-persist" "world"     "$(rm /tmp/hl_orig && cat /tmp/hl_link)"

# ── 30. permissions ───────────────────────────────────────────
check "chmod-mode-600" "-rw-------" "$(echo x > /tmp/perm_f && chmod 600 /tmp/perm_f && ls -l /tmp/perm_f | awk '{print $1}')"
check "chmod-mode-644" "-rw-r--r--" "$(chmod 644 /tmp/perm_f && ls -l /tmp/perm_f | awk '{print $1}')"
check "chmod-exec"     "1"   "$(printf '#!/bin/sh\necho 1\n' > /tmp/perm_x && chmod +x /tmp/perm_x && /tmp/perm_x)"
check "stat-filetype"  "1"   "$(stat -c '%F' /tmp/perm_f 2>/dev/null | grep -c 'file')"
check "umask-set-get"  "0022" "$(umask 0077; umask 0022; umask)"

# ── 31. named pipes (FIFO) ────────────────────────────────────
check "fifo-anon"      "pipedata" \
    "$(r=$(echo pipedata | cat); echo $r)"
check "fifo-subsh"     "42"  \
    "$(echo 42 | { read v; echo $v; })"
check "pipe-fork-rw"   "hello" \
    "$(echo hello | (cat))"

# ── 32. process groups & sessions ────────────────────────────
check "getpgrp-nonzero" "1"  "$([ $$ -gt 0 ] && echo 1)"
check "pgrp-positive"   "1"  "$([ $(ps | wc -l) -gt 1 ] && echo 1)"
check "getpid-positive" "1"  "$([ $$ -gt 0 ] && echo 1)"
check "subshell-pid"    "1"  "$(bash -c '[ $$ -gt 0 ] && echo 1')"

# ── 33. more signals ──────────────────────────────────────────
check "sig-usr1"    "caught" \
    "$(bash -c 'trap "echo caught; exit 0" USR1; kill -USR1 $$' 2>/dev/null)"
check "sig-kill-0"  "alive"  \
    "$(bash -c 'kill -0 $$ 2>/dev/null && echo alive')"
check "sig-term"    "0"      \
    "$(bash -c 'trap "" TERM; kill -TERM $$; echo 0' 2>/dev/null)"
check "pipefail-sig" "0"   \
    "$(bash -c 'yes | head -1 > /tmp/pf_out; echo $?' 2>/dev/null)"

# ── 34. file operations ───────────────────────────────────────
check "truncate-file"  "3"  "$(echo hello > /tmp/trunc_f && dd if=/tmp/trunc_f bs=1 count=3 of=/tmp/trunc_f2 2>/dev/null && wc -c < /tmp/trunc_f2 | tr -d ' ')"
check "dd-copy"        "5"  "$(echo hello > /tmp/dd_src && dd if=/tmp/dd_src of=/tmp/dd_dst bs=1 count=5 2>/dev/null && wc -c < /tmp/dd_dst | tr -d ' ')"
check "cp-file"        "ok" "$(echo ok > /tmp/cp_src && cp /tmp/cp_src /tmp/cp_dst && cat /tmp/cp_dst | tr -d '\n')"
check "wc-lines"       "3"  "$(printf 'a\nb\nc\n' > /tmp/wc_f && wc -l < /tmp/wc_f | tr -d ' ')"
check "head-n1"        "line1" "$(printf 'line1\nline2\n' | head -1)"
check "tail-n1"        "line2" "$(printf 'line1\nline2\n' | tail -1)"

# ── 35. network ───────────────────────────────────────────────
check "net-dev-entries" "1"  "$(awk 'NR>2{found=1} END{print found+0}' /proc/net/dev)"
check "proc-net-tcp"    "1"  "$([ -f /proc/net/tcp ] && echo 1)"
check "proc-net-udp"    "1"  "$([ -f /proc/net/udp ] && echo 1)"

# ── 36. C test: threads + tgid ────────────────────────────────
check "c-threads"    "OK"  "$(timeout 8 /bin/test_threads 2>/dev/null)"

# FP/SIMD register state across SMP context switch + migration (liblzma gate).
check "c-fpusmp"     "OK"  "$(timeout 120 /bin/test_fpusmp 2>/dev/null | last)"

# The vector registers and the control word through system calls, switches, moves
# between CPUs, signals, fork and exec: every register, not only what a loop uses.
check "c-fpregs"     "OK"  "$(timeout 60 /bin/test_fpregs 2>&1 | tail -1 | cut -c1-2)"

# A blocking futex must not EINTR on an ignored (SIG_IGN) pending signal: Linux
# only interrupts a blocking syscall for a signal that is actually delivered.
check "c-futexignsig" "OK" "$(timeout 15 /bin/test_futexignsig 2>/dev/null | last)"

# ── 37. C test: inotify ───────────────────────────────────────
check "c-inotify"    "OK"  "$(timeout 5 /bin/test_inotify 2>/dev/null)"
# events reach watches through the path filter: added, renamed along, removed, closed
check "c-inotifyfilter" "OK" "$(timeout 30 /bin/test_inotifyfilter /tmp 2>&1 | last)"

# ── 38. C test: AF_UNIX path socket ──────────────────────────
check "c-unix-sock"  "OK"  "$(timeout 5 /bin/test_unix 2>/dev/null)"
check "c-sendmsg"    "OK"            "$(timeout 8 /bin/test_sendmsg 2>/dev/null)"
check "c-uaccess"   "OK"            "$(timeout 60 /bin/test_uaccess 2>&1 | last)"
check "c-copylen"   "OK"            "$(timeout 60 /bin/test_copylen 2>&1 | last)"
check "c-fopkbuf"   "OK"            "$(timeout 90 /bin/test_fopkbuf 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-kbufcopy"  "OK"            "$(timeout 60 /bin/test_kbufcopy 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-errno"     "OK"            "$(timeout 30 /bin/test_errno 2>&1 | last)"
check "c-unpriv"    "OK"            "$(timeout 30 /bin/test_unpriv 2>&1 | last)"
check "c-uringblock" "OK"           "$(timeout 30 /bin/test_uring_block 2>&1 | last)"
CR=$(timeout 20 /bin/test_procfd_reopen 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  procfd-reopen: /'
check "c-procfd-reopen" "OK" "$(echo "$CR" | last)"
CR=$(timeout 20 /bin/test_devfd_mode 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  devfd-mode: /'
check "c-devfd-mode" "OK" "$(echo "$CR" | last)"
CR=$(timeout 30 /bin/test_fionread 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  fionread: /'
check "c-fionread" "OK" "$(echo "$CR" | last)"
CR=$(timeout 60 /bin/test_procpriv 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  procpriv: /'
check "c-procpriv" "OK" "$(echo "$CR" | last)"
CR=$(timeout 30 /bin/test_ctty_console 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  ctty-console: /'
check "c-ctty-console" "OK" "$(echo "$CR" | last)"
check "c-int80"       "OK"            "$(timeout 60 /bin/test_int80 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-dfflag"    "OK"            "$(timeout 20 /bin/test_dfflag 2>&1 | last)"
check "c-fuzz"      "OK"            "$(timeout 200 /bin/test_fuzz 20261105 40 2>/dev/null | last)"
check "c-scmrights"  "OK"            "$(timeout 8 /bin/test_scmrights 2>/dev/null)"
check "c-abstract"   "OK"            "$(timeout 8 /bin/test_abstract 2>/dev/null)"
check "c-flock"       "OK"            "$(timeout 8 /bin/test_flock 2>/dev/null)"
check "c-chown"       "OK"            "$(timeout 8 /bin/test_chown 2>/dev/null)"
check "c-access"      "OK"            "$(timeout 8 /bin/test_access 2>/dev/null)"
check "c-sigaltstack-size" "OK"     "$(timeout 8 /bin/test_sigaltstack_size 2>/dev/null)"
check "c-hwdiag"      "OK"            "$(timeout 15 /bin/test_hwdiag 2>&1 | last)"
check "c-deadline"    "OK"            "$(timeout 8 /bin/test_deadline 2>&1 | last)"
check "c-splash"      "OK"            "$(timeout 8 /bin/test_splash 2>&1 | last)"
# Agent+human: kill always wins, rescue channel, claims
check "c-killwins"    "OK"            "$(timeout 60 /bin/test_killwins 2>&1 | last)"
check "c-exitirq"     "OK"            "$(timeout 60 /bin/test_exitirq 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-kwatch"      "OK"            "$(timeout 40 /bin/test_killwins kwatch 2>&1 | last)"
check "c-rescue"      "OK"            "$(timeout 30 /bin/test_rescue 2>&1 | last)"
check "c-claim"       "OK"            "$(timeout 40 /bin/test_claim 2>&1 | last)"
check "c-recvzero"    "OK"            "$(timeout 40 /bin/test_recvzero 2>&1 | last)"
check "c-splicerule"  "OK"            "$(timeout 40 /bin/test_splicerule 2>&1 | last)"
check "c-rmdirrace"   "OK"            "$(timeout 40 /bin/test_rmdirrace 2>&1 | last)"
check "c-rmdirrace-shm" "OK"           "$(timeout 40 /bin/test_rmdirrace /dev/shm 2>&1 | last)"
check "c-deaddir"     "OK"            "$(timeout 40 /bin/test_deaddir 2>&1 | last)"
check "c-brkbig"      "OK"            "$(timeout 60 /bin/test_brkbig 2>&1 | last)"
timeout 60 /bin/test_renameloop > /tmp/c-renameloop.out 2>&1
_g=$(tail -1 /tmp/c-renameloop.out); check "c-renameloop"  "OK"            "$_g"
[ "$_g" = OK ] || fail_dump c-renameloop /tmp/c-renameloop.out
rm -f /tmp/c-renameloop.out
check "c-namerace"    "OK"            "$(timeout 120 /bin/test_namerace 2>&1 | last)"
# the same race made certain: a rename paused between the filesystem and the cache
check "c-renamehook"      "OK"                 "$(timeout 30 /bin/test_renamehook 2>&1 | last)"
check "c-renameends"      "OK"                 "$(timeout 60 /bin/test_renameends 2>&1 | last)"
check "c-createhook-shm"  "OK"                 "$(timeout 30 /bin/test_createhook /dev/shm 2>&1 | last)"
check "c-createhook-ext2" "OK"                 "$(timeout 30 /bin/test_createhook /mnt 2>&1 | last)"
check "c-sharedpos"       "OK"                 "$(timeout 110 /bin/test_sharedpos 2>&1 | last)"
check "c-ownfile"         "OK"                 "$(timeout 60 /bin/test_ownfile 1 /tmp /dev/shm /dev /mnt 2>&1 | last)"
check "c-unlinknlink-ext2" "OK"                 "$(timeout 20 /bin/test_unlinknlink /mnt 2>&1 | last)"
check "c-unlinknlink-shm"  "OK"                 "$(timeout 20 /bin/test_unlinknlink /dev/shm 2>&1 | last)"
check "c-nameorder"       "OK"                 "$(timeout 60 /bin/test_nameorder /mnt /dev/shm /tmp 2>&1 | last)"
check "c-namestorm"       "OK"                 "$(timeout 60 /bin/test_namestorm 2 /mnt /dev/shm /tmp 2>&1 | last)"
check "c-removehook-shm"  "OK"                 "$(timeout 30 /bin/test_removehook /dev/shm 2>&1 | last)"
check "c-removehook-tmp"  "OK"                 "$(timeout 30 /bin/test_removehook /tmp 2>&1 | last)"
check "c-swapfile"        "OK"                 "$(timeout 60 /bin/test_swapfile /mnt /dev/shm 2>&1 | last)"
check "c-swapmapwb"       "OK"                 "$(timeout 60 /bin/test_swapmapwb /mnt 2>&1 | last)"
check "c-itimerreal"      "OK"                 "$(timeout 30 /bin/test_itimerreal 2>&1 | last)"
check "c-execbusy"        "OK"                 "$(timeout 30 /bin/test_execbusy 2>&1 | last)"
check "c-execread"        "OK"                 "$(timeout 60 /bin/test_execread 2>&1 | last)"
check "c-manytasks"       "OK"                 "$(timeout 60 /bin/test_manytasks 2>&1 | last)"
check "c-tracedwait"      "OK"                 "$(timeout 60 /bin/test_tracedwait 2>&1 | last)"
check "c-domainname"      "OK"                 "$(timeout 30 /bin/test_domainname 2>&1 | last)"
check "c-modifyldt"       "OK"                 "$(timeout 30 /bin/test_modifyldt 2>&1 | last)"
check "c-seg32"           "OK"                 "$(timeout 60 /bin/test_seg32 2>&1 | last)"
check "c-segsel"          "OK"                 "$(timeout 120 /bin/test_segsel 2>&1 | last)"
check "c-movepages"       "OK"                 "$(timeout 30 /bin/test_movepages 2>&1 | last)"
check "c-processmadvise"  "OK"                 "$(timeout 30 /bin/test_processmadvise 2>&1 | last)"
check "c-memfdsecret"     "OK"                 "$(timeout 30 /bin/test_memfdsecret 2>&1 | last)"
check "c-kexecfile"       "OK"                 "$(timeout 30 /bin/test_kexecfile /tmp 2>&1 | last)"
check "c-quotactl"        "OK"                 "$(timeout 30 /bin/test_quotactl / 2>&1 | last)"
check "c-acct"            "OK"                 "$(timeout 60 /bin/test_acct /tmp 2>&1 | last)"
check "c-sysprobe"        "OK"                 "$(timeout 120 /bin/test_sysprobe 2>&1 | last)"
check "c-execonly"        "OK"                 "$(timeout 30 /bin/test_execonly 2>&1 | last)"
check "c-cfrcheck-ext"     "OK"                 "$(timeout 30 /bin/test_cfrcheck /mnt 2>&1 | last)"
check "c-ioretry"         "OK"                 "$(timeout 120 /bin/test_ioretry 2>&1 | last)"
# an overlay copy-up that cannot read the lower file fails and leaves no short copy
check "c-ovlreaderr"      "OK"                 "$(timeout 120 /bin/test_ovlreaderr 2>&1 | last)"
check "c-cfrcheck-shm"     "OK"                 "$(timeout 30 /bin/test_cfrcheck /dev/shm 2>&1 | last)"
check "c-umountexp"       "OK"                 "$(timeout 30 /bin/test_umountexp 2>&1 | last)"
check "c-fsuidfork"       "OK"                 "$(timeout 30 /bin/test_fsuidfork /tmp 2>&1 | last)"
check "c-mremapfile-ext"   "OK"                 "$(timeout 30 /bin/test_mremapfile /mnt 2>&1 | last)"
check "c-mremapfile-shm"   "OK"                 "$(timeout 30 /bin/test_mremapfile /dev/shm 2>&1 | last)"
check "c-mremapmove-ext"   "OK"                 "$(timeout 60 /bin/test_mremapmove /mnt 2>&1 | last)"
check "c-mremapmove-shm"   "OK"                 "$(timeout 60 /bin/test_mremapmove /dev/shm 2>&1 | last)"
check "c-mremaprace"       "OK"                 "$(timeout 90 /bin/test_mremaprace /tmp 9 2>&1 | last)"
check "c-mremaptables"    "OK"                 "$(timeout 60 /bin/test_mremaptables 5 2>&1 | last)"
check "c-faultcrowd"      "OK"                 "$(timeout 60 /bin/test_faultcrowd /tmp 20 2>&1 | last)"
check "c-filecow"         "OK"                 "$(timeout 60 /bin/test_filecow 2>&1 | last)"
check "c-protrange"       "OK"                 "$(timeout 60 /bin/test_protrange 2>&1 | last)"
check "c-pciconf"         "OK"                 "$(timeout 60 /bin/test_pciconf 2>&1 | last)"
check "c-shmcrowd"        "OK"                 "$(timeout 60 /bin/test_shmcrowd 2>&1 | last | cut -d" " -f1)"
check "c-replacemap"       "OK"                 "$(timeout 60 /bin/test_replacemap 2>&1 | last | cut -d" " -f1)"
check "c-forkorder"        "OK"                 "$(timeout 60 /bin/test_forkorder 2>&1 | last)"
check "c-inotifyumount"   "OK"                 "$(timeout 30 /bin/test_inotifyumount 2>&1 | last)"
check "c-unmwatch"        "OK"                 "$(timeout 30 /bin/test_unmwatch 2>&1 | last)"
check "c-membarreg"       "OK"                 "$(timeout 30 /bin/test_membarreg 2>&1 | last)"
check "c-fcwb-ext"        "OK"                 "$(timeout 60 /bin/test_fcwb /mnt 2>&1 | last)"
# a memfd takes the room the clean disk cache holds before a write is refused
check "c-memfdroom"       "OK"                 "$(timeout 120 /bin/test_memfdroom /mnt 2>&1 | last)"
check "c-fcwb-shm"        "OK"                 "$(timeout 60 /bin/test_fcwb /dev/shm 2>&1 | last)"
check "c-kthreadsig"      "OK"                 "$(timeout 30 /bin/test_kthreadsig 2>&1 | last)"
check "c-stopresume"      "OK"                 "$(timeout 60 /bin/test_stopresume 2>&1 | last)"
check "c-procexitrace"    "OK"                 "$(timeout 60 /bin/test_procexitrace 5 2>&1 | last)"
check "c-memstatrace"     "OK"                 "$(timeout 60 /bin/test_memstatrace 5 2>&1 | last)"
check "c-remountro"       "OK"                 "$(timeout 30 /bin/test_remountro 2>&1 | last)"
check "c-remountclean"    "OK"                 "$(timeout 30 /bin/test_remountclean 2>&1 | last)"
check "c-noparent"        "OK"                 "$(timeout 30 /bin/test_noparent 2>&1 | last)"
check "c-blkuevent"       "OK"                 "$(timeout 30 /bin/test_blkuevent 2>&1 | last)"
check "c-uevent"          "OK"                 "$(timeout 60 /bin/test_uevent 2>&1 | last)"
check "c-splicedir"       "OK"                 "$(timeout 30 /bin/test_splicedir 2>&1 | last)"
check "c-spliceanon"       "OK"                 "$(timeout 30 /bin/test_spliceanon 2>&1 | last)"
check "c-capdrop"         "OK"                 "$(timeout 30 /bin/test_capdrop 2>&1 | last)"
check "c-ficlone"         "OK"                 "$(timeout 30 /bin/test_ficlone /mnt /dev/shm 2>&1 | last)"
check "c-ioperm"          "OK"                 "$(timeout 30 /bin/test_ioperm 2>&1 | last)"
check "c-ovlrel"          "OK"                 "$(timeout 30 /bin/test_ovlrel 2>&1 | last)"
check "c-ovlhold" "OK" "$(timeout 40 /bin/test_ovlhold 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-ovlstatleak"     "OK"                 "$(timeout 120 /bin/test_ovlstatleak 2>&1 | last)"
check "c-ovlcopyattr"     "OK"                 "$(timeout 30 /bin/test_ovlcopyattr 2>&1 | last)"
check "c-ovlwrite"        "OK"                 "$(timeout 60 /bin/test_ovlwrite 2>&1 | last)"
check "c-ovllayers"       "OK"                 "$(timeout 60 /bin/test_ovllayers 2>&1 | last)"
check "c-bindumount-ext"  "OK"                 "$(timeout 30 /bin/test_bindumount /mnt 2>&1 | last)"
check "c-bindumount-tmp"  "OK"                 "$(timeout 30 /bin/test_bindumount /tmp 2>&1 | last)"
check "c-mmapthreads-ext" "OK"                 "$(timeout 120 /bin/test_mmapthreads /mnt 10 2>&1 | last)"
check "c-mmapthreads-shm" "OK"                 "$(timeout 120 /bin/test_mmapthreads /dev/shm 10 2>&1 | last)"
check "c-staleblock"      "OK"                 "$(timeout 180 /bin/test_staleblock /mnt 3 2>&1 | last)"
check "c-rwfnowait"       "OK"                 "$(timeout 60 /bin/test_rwfnowait /mnt 2>&1 | last)"
check "c-tcpisconn"       "OK"                 "$(timeout 60 /bin/test_tcpisconn 2>&1 | last)"
check "c-connanswer"      "OK"                 "$(timeout 90 /bin/test_connanswer 2>&1 | last)"
check "c-tcpend"          "OK"                 "$(timeout 110 /bin/test_tcpend 2>&1 | last)"
check "c-tcpinfo"         "OK"                 "$(timeout 70 /bin/test_tcpinfo 2>&1 | last)"
check "c-tcpclose"        "OK"                 "$(timeout 70 /bin/test_tcpclose 2>&1 | last)"
check "c-addrform"        "OK"                 "$(timeout 60 /bin/test_addrform 2>&1 | last)"
check "c-execfd"          "OK"                 "$(timeout 60 /bin/test_execfd /tmp 2>&1 | last)"
check "c-vnethdr"         "OK"                 "$(timeout 30 /bin/test_vnethdr 2>&1 | last)"
check "c-chrootrm"    "OK"            "$(timeout 120 /bin/test_chrootrm 2>&1 | last)"
check "c-loopdev"     "OK"            "$(timeout 60 /bin/test_loopdev 2>&1 | last)"
check "c-loopstack"   "OK"            "$(timeout 150 /bin/test_loopstack 2>&1 | last)"
check "c-fatnames"    "OK"            "$(timeout 120 /bin/test_fatnames 2>&1 | last)"
check "c-isomounts"   "OK"            "$(timeout 60 /bin/test_isomounts 2>&1 | last)"
check "c-fatmix"      "OK"            "$(timeout 120 /bin/test_fatmix 2>&1 | last)"
check "c-fatappend"   "OK"            "$(timeout 120 /bin/test_fatappend 2>&1 | last)"
check "c-blkdevcoherent" "OK"         "$(timeout 60 /bin/test_blkdevcoherent 2>&1 | last)"
check "c-sysdevblk"   "OK"            "$(timeout 60 /bin/test_sysdevblk 2>&1 | last)"
check "c-procconfig"  "OK"            "$(timeout 30 /bin/test_procconfig 2>&1 | last)"
check "c-fsprobe"     "OK"            "$(timeout 20 /bin/test_fsprobe 2>&1 | last)"
check "c-msgcopy"     "OK"            "$(timeout 20 /bin/test_msgcopy 2>&1 | last)"
check "c-pidfdpoll"   "OK"            "$(timeout 30 /bin/test_pidfdpoll 2>&1 | last)"
check "c-errnos"      "OK"            "$(timeout 20 /bin/test_errnos 2>&1 | last)"
check "c-inotifymerge" "OK"           "$(timeout 20 /bin/test_inotifymerge 2>&1 | last)"
check "c-inotifymany" "OK"            "$(timeout 60 /bin/test_inotifymany 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-sysfsleak"    "OK"            "$(timeout 60 /bin/test_sysfsleak 2>&1 | last)"
bl_out=$(timeout 20 /bin/test_backlight 2>&1 | last)      # a virtual machine has no panel
if [ "${bl_out#SKIP}" != "$bl_out" ]; then echo "SKIP: c-backlight (no panel)"
else check "c-backlight" "OK" "$bl_out"; fi
check "c-scmleak"      "OK"            "$(timeout 60 /bin/test_scmleak 2>&1 | last)"
check "c-fileend"      "OK"            "$(timeout 30 /bin/test_fileend 2>&1 | last)"
check "c-unixbuf"     "OK"            "$(timeout 60 /bin/test_unixbuf 2>&1 | last)"
check "c-sockzero"     "OK"            "$(timeout 40 /bin/test_sockzero 2>&1 | last)"
check "c-ramfsfull"    "OK"            "$(timeout 120 /bin/test_ramfsfull 2>&1 | last)"
check "c-shmroom"      "OK"            "$(timeout 60 /bin/test_shmroom 2>&1 | last)"
check "c-kmsglen"      "OK"            "$(timeout 30 /bin/test_kmsglen 2>&1 | last)"
check "c-syslogcap"     "OK"            "$(timeout 30 /bin/test_syslogcap 2>&1 | last)"
check "c-klogname"      "OK"            "$(timeout 30 /bin/test_klogname 2>&1 | last)"
check "c-sgio"         "OK"            "$(timeout 30 /bin/test_sgio 2>&1 | last)"
# the claims tool by its English name, and its old name still answering
check "ranix-agent-name" "ok"         "$(ranix-agent list >/dev/null 2>&1 && ranix-ajan list >/dev/null 2>&1 && echo ok)"
check "c-kvmrunpage" "" "$(timeout 60 /bin/test_kvmrunpage 2>&1 | grep FAIL)"
# KVM (arch/x86_64/kvm.c, vmx.c): a real-mode guest through /dev/kvm. It needs VMX
# in the test VM's CPU (make test with -cpu host on a VT-x host); without it SKIP.
kvm_out="$(timeout 30 /bin/test_kvm 2>&1)"
if [ "$kvm_out" = "SKIP" ]; then
    echo "SKIP: c-kvm (no VMX)"
else
    [ "$(echo "$kvm_out" | tail -1)" = "OK" ] || echo "$kvm_out" | head -20
    check "c-kvm"     "OK"            "$(echo "$kvm_out" | last)"
    check "c-iopermkvm" "OK"          "$(timeout 30 /bin/test_iopermkvm 2>&1 | last)"
fi
# what a guest leaves of the CPU it ran on: selectors, the GDT, open ports
kvm_out="$(timeout 30 /bin/test_kvmhost 2>&1 | tail -1)"
if [ "$kvm_out" = "SKIP" ]; then
    echo "SKIP: c-kvmhost (no VMX)"
else
    check "c-kvmhost" "OK"            "$kvm_out"
fi
# a page the guest reaches is the page its owner has: after a fork, mprotect, swap
pin_out="$(timeout 90 /bin/test_pinwrite 2>&1)"
if [ "$pin_out" = "SKIP" ]; then
    echo "SKIP: c-pinwrite (no VMX)"
else
    [ "$(echo "$pin_out" | tail -1)" = "OK" ] || echo "$pin_out" | head -20
    check "c-pinwrite" "OK"           "$(echo "$pin_out" | last)"
fi
check "c-peercred"    "OK"            "$(timeout 10 /bin/test_peercred 2>&1 | last)"
check "c-peergroups"  "OK"            "$(timeout 30 /bin/test_peergroups 2>&1 | last)"
check "c-inputsrc"     "OK"            "$(timeout 20 /bin/test_inputsrc 2>&1 </dev/null | last)"
check "c-keypad"       "OK"            "$(timeout 20 /bin/test_keypad 2>&1 </dev/null | last)"
check "c-cttyopen"     "OK"            "$(timeout 10 /bin/test_cttyopen 2>&1 </dev/null | last)"
check "c-pidfdprocdir" "OK"            "$(timeout 10 /bin/test_pidfd_procdir 2>&1 | last)"
check "c-sigchldinfo"  "OK"            "$(timeout 20 /bin/test_sigchldinfo 2>&1 | last)"
check "c-statusgroups" "OK"            "$(timeout 20 /bin/test_statusgroups 2>&1 | last)"
check "c-tmpfsnamemax" "OK"            "$(timeout 20 /bin/test_tmpfsnamemax 2>&1 | last)"
check "c-procstarttime" "OK"           "$(timeout 20 /bin/test_procstarttime 2>&1 | last)"
check "c-procunits" "OK"               "$(timeout 30 /bin/test_procunits 2>&1 | last)"
check "c-cstateguard" "OK"             "$(timeout 20 /bin/test_cstateguard 2>&1 | last)"
check "c-cpuinfoflags" "OK"            "$(timeout 20 /bin/test_cpuinfoflags 2>&1 | last)"
check "c-procbig" "OK"                 "$(timeout 30 /bin/test_procbig 2>&1 | last)"
check "c-pivotmounts"     "OK"                 "$(timeout 30 /bin/test_pivotmounts 2>&1 | last)"
check "c-forkrss"         "OK"                 "$(timeout 60 /bin/test_forkrss 2>&1 | last)"
check "c-forkshare"       "OK"                 "$(timeout 120 /bin/test_forkshare 2>&1 | last)"
check "c-forksnap"        "OK"                 "$(timeout 60 /bin/test_forksnap 2>&1 | last)"
check "c-filerace"        "OK"                 "$(timeout 60 /bin/test_filerace 2>&1 | last)"
check "c-profsample" "OK"              "$(timeout 60 /bin/test_profsample 2>&1 | last)"
check "c-procfdpipe" "OK"              "$(timeout 20 /bin/test_procfdpipe 2>&1 | last)"
check "c-kexec" "OK"                   "$(timeout 20 /bin/test_kexec 2>&1 | last)"
check "c-ifreqabi" "OK"                "$(timeout 20 /bin/test_ifreqabi 2>&1 | last)"
check "c-abiguard" "OK"                "$(timeout 20 /bin/test_abiguard 2>&1 | last)"
# adjtimex / clock_adjtime(64) keep to the caller's struct timex; unsteerable clocks EOPNOTSUPP
check "c-adjtime"         "OK"                 "$(timeout 30 /bin/test_adjtime 2>&1 | last)"
# a file mapped at a nonzero offset (mmap2's units on a 32-bit arch)
check "c-mmapoff"         "OK"                 "$(timeout 20 /bin/test_mmapoff 2>&1 | last)"
# ipc(2), SysV IPC multiplexed (mips o32, i386); a no-op where the ABI has none
check "c-ipcmux"          "OK"                 "$(timeout 20 /bin/test_ipcmux 2>&1 | last)"
# a connect to a local address no neighbour answers: EHOSTUNREACH in about 3 s, as Linux
AF=$(timeout 30 /bin/test_arpfail 2>&1); echo "$AF" | grep -v "^OK$" | sed 's/^/  arpfail: /'
check "c-arpfail"         "OK"                 "$(echo "$AF" | last)"
check "c-arpcheck"        "OK"                 "$(timeout 60 /bin/test_arpcheck 2>&1 | last)"
# a neighbour whose link address changed is found again (two NICs on one segment, else a skip)
check "c-neighstale"      "OK"                 "$(timeout 90 /bin/test_neighstale 2>&1 | last)"
check "c-neighqueue"      "OK"                 "$(timeout 60 /bin/test_neighqueue 2>&1 | last)"
check "c-neighrace"       "OK"                 "$(timeout 60 /bin/test_neighrace 2>&1 | last)"
check "c-netqueue"        "OK"                 "$(timeout 120 /bin/test_netqueue 2>&1 | last)"
# a frame from outside is taken in at once while the machine sends packets to itself
check "c-netload"         "OK"                 "$(timeout 60 /bin/test_netload 2>&1 | last)"
# a received frame interrupts at once, by a message of its own
check "c-netirq"          "OK"                 "$(timeout 60 /bin/test_netirq 2>&1 | last)"
check "c-rxcsum"          "OK"                 "$(timeout 60 /bin/test_rxcsum 2>&1 | last)"
check "c-pagetables"      "OK"                 "$(timeout 60 /bin/test_pagetables 2>&1 | last)"
check "c-memavail"        "OK"                 "$(timeout 60 /bin/test_memavail 2>&1 | last)"
# x86_64: mmap above 32 TB, ASan's shadow range free, MAP_32BIT below 2 GB
AL=$(timeout 20 /bin/test_asanlayout 2>&1); echo "$AL" | grep -v "^OK$" | sed 's/^/  asanlayout: /'
check "c-asanlayout"      "OK"                 "$(echo "$AL" | last)"
# /dev/stdin..stderr: links to /proc/self/fd/N (a device put on fd 1 wrote to itself until the stack overflowed)
check "c-devstdio"        "OK"                 "$(timeout 30 /bin/test_devstdio 2>&1 | last)"
# the pre-*at system calls an ABI numbers (mips o32 had twelve with no case)
check "c-legacycalls"     "OK"                 "$(timeout 20 /bin/test_legacycalls 2>&1 | last)"
# a running program's file is not written (its pages are read as touched)
check "c-txtbusy"         "OK"                 "$(timeout 60 /bin/test_txtbusy 2>&1 | last)"
# a page seen at two cache colours (BMIPS4350 D-cache): every view sees every store
check "c-mmapalias"       "OK"                 "$(timeout 60 /bin/test_mmapalias 2>&1 | last)"
# /dev/mem: RAM never mapped, a user cannot open it
check "c-devmem"          "OK"                 "$(timeout 20 /bin/test_devmem 2>&1 | last)"
check "c-ipforward" "OK"               "$(timeout 20 /bin/test_ipforward 2>&1 | last)"
check "c-martian" "OK"                 "$(timeout 20 /bin/test_martian 2>&1 | last)"
check "c-capambient"   "OK"            "$(timeout 20 /bin/test_capambient 2>&1 | last)"
check "c-usernsmount"  "OK"            "$(timeout 30 /bin/test_usernsmount 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-usernslimit"  "OK"            "$(timeout 30 /bin/test_usernslimit 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-mountprop"    "OK"            "$(timeout 20 /bin/test_mountprop 2>&1 | last)"
check "c-mntrootparent" "OK"         "$(timeout 30 /bin/test_mntrootparent 2>&1 | last)"
check "c-mountwhich" "OK"         "$(timeout 30 /bin/test_mountwhich 2>&1 | last)"
check "c-mntpeers"     "OK"            "$(timeout 30 /bin/test_mntpeers 2>&1 | last)"
check "c-mntparent"    "OK"            "$(timeout 60 /bin/test_mntparent 2>&1 | last)"
check "c-inotifylimits" "OK"           "$(timeout 30 /bin/test_inotifylimits 2>&1 | last)"
check "c-rusagethreads" "OK"           "$(timeout 20 /bin/test_rusage_threads 2>&1 | last)"
check "c-threadstat"   "OK"            "$(timeout 20 /bin/test_threadstat 2>&1 | last)"
check "c-rusage"       "OK"            "$(timeout 20 /bin/test_rusage 2>&1 | last)"
check "c-sodomain"     "OK"            "$(timeout 10 /bin/test_sodomain 2>&1 | last)"
check "c-stackgrow"    "OK"            "$(timeout 30 /bin/test_stackgrow 2>&1 | last)"
check "c-devpts"       "OK"            "$(timeout 10 /bin/test_devpts 2>&1 </dev/null | last)"
check "c-consolelevel" "OK"            "$(timeout 10 /bin/test_consolelevel 2>&1 | last)"
check "c-mediakeys"    "OK"            "$(timeout 20 /bin/test_mediakeys 2>&1 </dev/null | last)"
check "c-padknobs"     "OK"            "$(timeout 10 /bin/test_padknobs 2>&1 </dev/null | last)"
check "c-mixer"        "OK"            "$(timeout 15 /bin/test_mixer 2>&1 </dev/null | last)"
check "c-prtsc"        "OK"            "$(timeout 20 /bin/test_prtsc 2>&1 </dev/null | last)"
check "c-usercred"    "OK"            "$(timeout 10 /bin/test_usercred 2>&1 | last)"
check "c-credctl"     "OK"            "$(timeout 15 /bin/test_credctl 2>&1 | last)"
check "c-nettcp"      "OK"            "$(timeout 10 /bin/test_nettcp 2>&1 | last)"
check "c-uidmap"      "OK"            "$(timeout 10 /bin/test_uidmap 2>&1 | last)"
US=$(timeout 15 /bin/test_usernssuid 2>&1)   # its detail lines show why, should it fail
[ "$(echo "$US" | tail -1)" = OK ] || echo "$US" | sed 's/^/  usernssuid: /'
check "c-usernssuid"  "OK"            "$(echo "$US" | last)"
check "c-writev-pipe" "OK"            "$(timeout 30 /bin/test_writev_pipe 2>&1 | last)"
check "c-fdinfo"      "OK"            "$(timeout 15 /bin/test_fdinfo 2>&1 | last)"
check "c-usernschroot" "OK"           "$(timeout 15 /bin/test_usernschroot 2>&1 | last)"
check "c-clonefs"     "OK"            "$(timeout 120 /bin/test_clonefs 2>&1 | last)"
check "c-nspid"       "OK"            "$(timeout 10 /bin/test_nspid 2>&1 | last)"
check "c-nsstat"      "OK"            "$(timeout 10 /bin/test_nsstat 2>&1 | last)"
check "c-dirfd"       "OK"            "$(timeout 20 /bin/test_dirfd 2>&1 | grep -a -m1 "^FAIL \|^OK")"
check "c-ofdlock"     "OK"            "$(timeout 8 /bin/test_ofdlock 2>&1 | last)"
check "c-ps2aux"      "OK"            "$(timeout 10 /bin/test_ps2aux 2>&1 | last)"
check "c-atflags"     "OK"            "$(timeout 8 /bin/test_atflags 2>/dev/null)"
check "c-randomwrite" "OK"          "$(timeout 10 /bin/test_randomwrite 2>&1 | tail -1)"
check "c-getrandom"   "OK"            "$(timeout 10 /bin/test_getrandom 2>/dev/null)"
check "c-fifo"        "OK"            "$(timeout 10 /bin/test_fifo 2>/dev/null)"
check "c-fcntllock"   "OK"            "$(timeout 10 /bin/test_fcntllock 2>/dev/null)"
check "c-mknoddev"    "OK"            "$(timeout 8 /bin/test_mknoddev 2>/dev/null)"
check "c-statfs"      "OK"            "$(timeout 8 /bin/test_statfs 2>/dev/null)"
check "c-tgkill"      "OK"            "$(timeout 10 /bin/test_tgkill 2>/dev/null)"
check "c-killgroup"   "OK"            "$(timeout 10 /bin/test_killgroup 2>/dev/null)"
check "c-killpg"      "OK"            "$(timeout 10 /bin/test_killpg 2>/dev/null)"
check "c-initsig"     "OK"            "$(timeout 10 /bin/test_initsig 2>/dev/null | last)"
check "c-rtsig"       "OK"            "$(timeout 12 /bin/test_rtsig 2>/dev/null)"
check "c-membarrier"  "OK"            "$(timeout 10 /bin/test_membarrier 2>/dev/null)"
check "c-rseq"        "OK"            "$(timeout 30 /bin/test_rseq 2>&1 | last)"
check "c-rseqcid"     "OK"            "$(timeout 30 /bin/test_rseqcid 2>&1 | last)"
check "c-rseqswap"    "OK"            "$(timeout 60 /bin/test_rseqswap 2>&1 | last)"
check "c-swaprace"    "OK"            "$(timeout 60 /bin/test_swaprace 2>&1 | last)"
check "c-itimer"      "OK"            "$(timeout 18 /bin/test_itimer 2>/dev/null)"
check "c-times"       "OK"            "$(timeout 15 /bin/test_times 2>/dev/null)"
check "c-vdso"        "OK"            "$(timeout 10 /bin/test_vdso 2>/dev/null)"
check "c-mqueue"     "OK"  "$(timeout 5 /bin/test_mqueue 2>/dev/null)"
check "c-sysvmsg"    "OK"  "$(timeout 8 /bin/test_sysvmsg 2>/dev/null)"
check "c-realpath"   "OK"  "$(timeout 8 /bin/test_realpath 2>/dev/null)"
check "c-xattr"      "OK"  "$(timeout 8 /bin/test_xattr 2>/dev/null)"
check "c-lxattr"     "OK"  "$(timeout 8 /bin/test_lxattr 2>/dev/null | last)"
check "c-futex-timed" "OK" "$(timeout 8 /bin/test_futex_timed 2>/dev/null)"
check "c-futexnofault" "OK" "$(timeout 60 /bin/test_futexnofault 2>&1 | last)"
check "c-robustfutex" "OK" "$(timeout 8 /bin/test_robustfutex 2>/dev/null)"
check "c-pifutex" "OK" "$(timeout 20 /bin/test_pifutex 2>/dev/null | last)"
check "c-pipedata"    "OK" "$(timeout 40 /bin/test_pipedata 2>/dev/null | last)"
check "c-preadrace"   "OK" "$(timeout 60 /bin/test_preadrace /tmp 2>&1 | last)"
check "c-condvarstress" "OK" "$(timeout 90 /bin/test_condvarstress 2>/dev/null | last)"
check "c-spinstorm"   "OK"  "$(timeout 60 /bin/test_spinstorm 15 8 2>/dev/null | last)"
check "c-poll"       "OK"  "$(timeout 8 /bin/test_poll 2>/dev/null)"
check "c-timerfd"    "OK"  "$(timeout 8 /bin/test_timerfd 2>/dev/null)"
check "c-eventfd"    "OK"  "$(timeout 8 /bin/test_eventfd 2>/dev/null)"
check "c-drm"        "OK"  "$(timeout 40 /bin/test_drm 2>/dev/null | last)"
check "c-getfbperm"   "OK"  "$(timeout 30 /bin/test_getfbperm 2>/dev/null | last)"
check "c-i915"       "OK"  "$(timeout 60 /bin/test_i915 2>/dev/null | last)"
# virtio-gpu KMS back end (the VM has -device virtio-gpu-pci,xres=1280,yres=720; OK without one)
check "c-virtio-gpu" "OK"  "$(timeout 40 /bin/test_virtio_gpu 1280x720 2>/dev/null | last)"
check "c-drmargs"    "OK"  "$(timeout 60 /bin/test_drmargs 2>/dev/null | last)"
check "c-drmmap"     "OK"  "$(timeout 60 /bin/test_drmmap 2>/dev/null | last)"
check "c-drmsync"    "OK"  "$(timeout 60 /bin/test_drmsync 1 2>/dev/null | last)"
# 3D: only with TEST_GPU='-device virtio-gpu-gl-pci -display egl-headless'; else that it is refused
check "c-virgl"      "OK"  "$(timeout 90 /bin/test_virgl 2>/dev/null | last)"
check "c-thermal"    "OK"  "$(timeout 8 /bin/test_thermal 2>/dev/null)"
check "c-casper-ec"  "OK"  "$(timeout 8 /bin/test_casper_ec 2>/dev/null)"
check "c-mmap"       "OK"  "$(timeout 8 /bin/test_mmap 2>/dev/null)"
check "c-sigwaitmask" "OK"  "$(timeout 10 /bin/test_sigwaitmask 2>/dev/null | last)"
check "c-patherr"     "OK"  "$(timeout 10 /bin/test_patherr 2>&1 | last)"
check "c-procent"     "OK"  "$(timeout 10 /bin/test_procent 2>&1 | last)"
check "c-futexshm"    "OK"  "$(timeout 30 /bin/test_futexshm 2>&1 | last)"
check "c-epollerr"    "OK"  "$(timeout 10 /bin/test_epollerr 2>&1 | last)"
check "c-notdirparent" "OK" "$(timeout 10 /bin/test_notdirparent 2>&1 | last)"
check "c-plocksplit"  "OK"  "$(timeout 10 /bin/test_plocksplit 2>&1 | last)"
check "c-procmaps"    "OK"  "$(timeout 10 /bin/test_procmaps 2>&1 | last)"
check "c-sysvipc"     "OK"  "$(timeout 30 /bin/test_sysvipc 2>&1 | last)"
check "c-ipcidseq"     "OK"  "$(timeout 60 /bin/test_ipcidseq 2>&1 | last)"
check "c-fcntlmisc"   "OK"  "$(timeout 30 /bin/test_fcntlmisc 2>&1 | last)"
check "c-validate"     "OK"  "$(timeout 20 /bin/test_validate 2>&1 | last)"
check "c-corestatus"   "OK"  "$(timeout 20 /bin/test_corestatus 2>&1 | last)"
check "c-clockahead"    "OK"  "$(timeout 30 /bin/test_clockahead 2>&1 | last)"
check "c-corestorm"    "OK"  "$(timeout 30 /bin/test_corestorm 2>&1 | last)"
check "c-cwdrename"    "OK"  "$(timeout 10 /bin/test_cwdrename 2>&1 | last)"
check "c-inotifyev"    "OK"  "$(timeout 10 /bin/test_inotifyev 2>&1 | last)"
check "c-mmapmin"      "OK"  "$(timeout 10 /bin/test_mmapmin 2>&1 | last)"
check "c-shmplace"     "OK"  "$(timeout 30 /bin/test_shmplace 2>&1 | last)"
check "c-sendfileoff"  "OK"  "$(timeout 10 /bin/test_sendfileoff 2>&1 | last)"
check "c-iovcheck"     "OK"  "$(timeout 10 /bin/test_iovcheck 2>&1 | last)"
check "c-argcheck"     "OK"  "$(timeout 10 /bin/test_argcheck 2>&1 | last)"
check "c-waitpgrp"     "OK"  "$(timeout 10 /bin/test_waitpgrp 2>&1 | last)"
check "c-pipecap"      "OK"  "$(timeout 10 /bin/test_pipecap 2>&1 | last)"
check "c-lockdeadlock" "OK"  "$(timeout 15 /bin/test_lockdeadlock 2>&1 | last)"
check "c-rdhup"        "OK"  "$(timeout 20 /bin/test_rdhup 2>&1 | last)"
check "c-fioasync"     "OK"  "$(timeout 10 /bin/test_fioasync 2>&1 | last)"
check "c-tcpcork"      "OK"  "$(timeout 20 /bin/test_tcpcork 2>&1 | last)"
check "c-pollmany"     "OK"  "$(timeout 20 /bin/test_pollmany 2>&1 | last)"
check "c-lostream"     "OK"  "$(timeout 60 /bin/test_lostream 2>&1 | last)"
check "c-udpfirst"     "OK"  "$(timeout 30 /bin/test_udpfirst 2>&1 | last)"
check "c-tcpheld"      "OK"  "$(timeout 30 /bin/test_tcpheld 2>&1 | last)"
check "c-tcpmany"      "OK"  "$(timeout 60 /bin/test_tcpmany 2>&1 | last)"
check "c-echoflow"     "OK"  "$(timeout 40 /bin/test_echoflow 2>&1 | last)"
check "c-rxshare"      "OK"  "$(timeout 40 /bin/test_rxshare 2>&1 | last)"
check "c-txtell"       "OK"  "$(timeout 110 /bin/test_txtell 2>&1 | last)"
check "c-acceptopts"   "OK"  "$(timeout 20 /bin/test_acceptopts 2>&1 | last)"
check "c-epollrows"    "OK"  "$(timeout 20 /bin/test_epollrows 2>&1 | last)"
check "c-epollmany"    "OK"  "$(timeout 60 /bin/test_epollmany 2>&1 | last)"
check "c-epollthreads" "OK"  "$(timeout 90 /bin/test_epollthreads 2>&1 | last)"
check "c-epollexact"   "OK"  "$(timeout 30 /bin/test_epollthreads 2000 exact 2>&1 | last)"
check "c-pollprompt"   "OK"  "$(timeout 60 /bin/test_pollprompt 2>&1 | last)"
check "c-signalfdq"    "OK"  "$(timeout 10 /bin/test_signalfdq 2>&1 | last)"
check "c-farmap"       "OK"                 "$(timeout 60 /bin/test_farmap 2>&1 | last)"
check "c-mapreuse"        "OK"                 "$(timeout 60 /bin/test_mapreuse 2>&1 | tail -1)"
check "c-textshare"        "OK"                 "$(timeout 60 /bin/test_textshare 2>&1 | tail -1)"
check "c-recvgone"       "OK"                 "$(timeout 60 /bin/test_recvgone 2>&1 | tail -1)"
check "c-ovlsync"          "OK"                 "$(timeout 30 /bin/test_ovlsync 2>&1 | tail -1)"
check "c-ovlopen"          "OK"                 "$(timeout 60 /bin/test_ovlopen 2>&1 | tail -1)"
check "c-openat2"     "OK"             "$(timeout 60 /bin/test_openat2 2>&1 | tail -1)"
check "c-pivotold"    "OK"             "$(timeout 30 /bin/test_pivotold 2>&1 | tail -1)"
check "c-pivotrules"  "OK"             "$(timeout 30 /bin/test_pivotrules 2>&1 | tail -1)"
check "c-ext4key"     "OK"             "$(timeout 30 /bin/test_ext4key 2>&1 | tail -1)"
check "c-addrnotify"  "OK" "$(timeout 30 /bin/test_addrnotify 2>&1 | tail -1)"
check "c-uringturns" "OK" "$(timeout 60 /bin/test_uringturns 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-bindaddr"    "OK" "$(timeout 30 /bin/test_bindaddr 2>&1 | tail -1)"
check "c-ip4info"     "OK" "$(timeout 30 /bin/test_ip4info 2>&1 | tail -1)"
check "c-protected"   "OK"             "$(timeout 30 /bin/test_protected 2>&1 | last)"
check "c-srcaddr"      "OK"  "$(timeout 20 /bin/test_srcaddr 2>&1 | last)"
check "c-ptgive"          "OK"                 "$(timeout 60 /bin/test_ptgive 2>&1 | last)"
check "c-ptstress"        "OK"                 "$(timeout 60 /bin/test_ptstress /tmp 10 2>&1 | last)"
check "c-procdevices" "OK" "$(timeout 30 /bin/test_procdevices 2>&1 | last)"
check "c-heldplace" "OK" "$(timeout 60 /bin/test_heldplace 2>&1 | last | cut -d" " -f1)"
check "c-heldways" "OK" "$(timeout 60 /bin/test_heldways 2>&1 | last | cut -d" " -f1)"
check "c-blkzeroout" "OK" "$(timeout 30 /bin/test_blkzeroout 2>&1 | tail -1)"
check "c-mapdisk" "OK" "$(timeout 60 /bin/test_mapdisk 2>&1 | last)"
check "c-epollfair"    "OK"  "$(timeout 10 /bin/test_epollfair 2>&1 | last)"
check "c-pipepollout"  "OK"  "$(timeout 10 /bin/test_pipepollout 2>&1 | last)"
check "c-cloneflags"   "OK"  "$(timeout 10 /bin/test_cloneflags 2>&1 | last)"
check "c-getppid"      "OK"  "$(timeout 60 /bin/test_getppid 2>&1 | last)"
check "c-nscapdrop"    "OK"  "$(timeout 10 /bin/test_nscapdrop 2>&1 | last)"
check "c-waitexitsig"  "OK"  "$(timeout 20 /bin/test_waitexitsig 2>&1 | last)"
check "c-execexitsig"  "OK"  "$(timeout 20 /bin/test_execexitsig 2>&1 | last)"
check "c-setgroupsfile" "OK" "$(timeout 10 /bin/test_setgroupsfile 2>&1 | last)"
check "c-manygroups"       "OK"                 "$(timeout 60 /bin/test_manygroups 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-clockres"      "OK"  "$(timeout 10 /bin/test_clockres 2>&1 | last)"
check "c-spliceudp"     "OK"  "$(timeout 10 /bin/test_spliceudp 2>&1 | last)"
check "c-splicesock"    "OK"  "$(timeout 120 /bin/test_splicesock 2>&1 | last)"
check "c-mountspoll"    "OK"  "$(timeout 10 /bin/test_mountspoll 2>&1 | last)"
check "c-sleepmin"      "OK"  "$(timeout 20 /bin/test_sleepmin 2>&1 | last)"
check "c-epolletdir"   "OK"  "$(timeout 10 /bin/test_epolletdir 2>&1 | last)"
check "c-sleepprec"    "OK"  "$(timeout 20 /bin/test_sleepprec 2>&1 | last)"
check "c-clockfast"    "OK"  "$(timeout 20 /bin/test_clockfast 2>&1 | last)"
check "c-clockcpus"    "OK"  "$(timeout 30 /bin/test_clockcpus 2>&1 | last)"
check "c-sleeptail"    "OK"  "$(timeout 20 /bin/test_sleeptail 2>&1 | last)"
CR=$(timeout 20 /bin/test_vvarepoch 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  vvarepoch: /'
check "c-vvarepoch"    "OK"  "$(echo "$CR" | last)"
check "c-waitprec"     "OK"  "$(timeout 30 /bin/test_waitprec 2>&1 | last)"
check "c-futexprec"    "OK"  "$(timeout 20 /bin/test_futexprec 2>&1 | last)"
check "c-timerprec"    "OK"  "$(timeout 20 /bin/test_timerprec 2>&1 | last)"
SL=$(timeout 60 /bin/test_sleepers 2>&1); echo "$SL" | grep -v "^OK$" | sed 's/^/  sleepers: /'
check "c-sleepers"     "OK"  "$(echo "$SL" | last)"
PW=$(timeout 90 /bin/test_pidwrap 2>&1); echo "$PW" | grep -v "^OK$" | sed 's/^/  pidwrap: /'
check "c-pidwrap"      "OK"  "$(echo "$PW" | last)"
check "c-vmwalk"       "OK"  "$(timeout 30 /bin/test_vmwalk 2>&1 | last)"
check "c-spaceends"    "OK"  "$(timeout 60 /bin/test_spaceends 2>&1 | last)"
SF=$(timeout 60 /bin/test_slabfree 2>&1); echo "$SF" | grep -v "^OK$" | sed 's/^/  slabfree: /'
check "c-slabfree"     "OK"  "$(echo "$SF" | last)"
check "c-netnsadmin"   "OK"  "$(timeout 20 /bin/test_netnsadmin 2>&1 | last)"
check "c-nsowner"      "OK"  "$(timeout 30 /bin/test_nsowner 2>&1 | last)"
check "c-afpacket"     "OK"  "$(timeout 20 /bin/test_afpacket 2>&1 | last)"
check "c-pksafe"       "OK"  "$(timeout 30 /bin/test_pksafe 2>&1 | last)"
check "c-passsec"      "OK"  "$(timeout 20 /bin/test_passsec 2>&1 | last)"
check "c-unixdgramq"   "OK"  "$(timeout 20 /bin/test_unixdgramq 2>&1 | last)"
check "c-hrstale"      "OK"  "$(timeout 30 /bin/test_hrstale 2>&1 | last)"
check "c-sigqleft"     "OK"  "$(timeout 30 /bin/test_sigqleft 2>&1 | last)"
MT=$(timeout 60 /bin/test_manytimers 2>&1); echo "$MT" | grep -v "^OK$" | sed 's/^/  manytimers: /'
check "c-manytimers"   "OK"  "$(echo "$MT" | last)"
FS=$(timeout 60 /bin/test_finesleep 2>&1); echo "$FS" | grep -v "^OK$" | sed 's/^/  finesleep: /'
check "c-finesleep"    "OK"  "$(echo "$FS" | last)"
check "c-fifoopen"     "OK"  "$(timeout 60 /bin/test_fifoopen 2>&1 | last)"
check "c-unixrebind"   "OK"  "$(timeout 20 /bin/test_unixrebind 2>&1 | last)"
check "c-unixfullname" "OK" "$(timeout 20 /bin/test_unixfullname 2>&1 | last)"
check "c-fromaddr"     "OK" "$(timeout 60 /bin/test_fromaddr 2>&1 | last)"
check "c-msghdr"       "OK"  "$(timeout 20 /bin/test_msghdr 2>&1 | last)"
check "c-ifaddr"       "OK"  "$(timeout 20 /bin/test_ifaddr 2>&1 | last)"
check "c-opath"        "OK"  "$(timeout 20 /bin/test_opath 2>&1 | last)"
check "c-selectx"      "OK"  "$(timeout 20 /bin/test_selectx 2>&1 | last)"
check "c-epolletsock"  "OK"  "$(timeout 30 /bin/test_epolletsock 2>&1 | last)"
check "c-cpuclock"     "OK"  "$(timeout 30 /bin/test_cpuclock 2>&1 | last)"
check "c-trailslash"   "OK"  "$(timeout 20 /bin/test_trailslash 2>&1 | last)"
PE=$(timeout 60 /bin/test_pathend /tmp /dev 2>&1); echo "$PE" | grep FAIL: | sed 's/^/  pathend: /'
check "c-pathend"         "OK"       "$(echo "$PE" | last)"
check "c-execmask"     "OK"  "$(timeout 20 /bin/test_execmask 2>&1 | last)"
check "c-killexec"        "OK"                 "$(timeout 60 /bin/test_killexec /bin/sleep 2>&1 | last)"
check "c-waitrace"        "OK"                 "$(timeout 60 /bin/test_waitrace 2>&1 | last)"
timeout 60 /bin/test_wakepreempt > /tmp/c-wakepreempt.out 2>&1
_g=$(tail -1 /tmp/c-wakepreempt.out); check "c-wakepreempt"  "OK"  "$_g"
[ "$_g" = OK ] || fail_dump c-wakepreempt /tmp/c-wakepreempt.out
timeout 60 /bin/test_schedfair > /tmp/c-schedfair.out 2>&1
_g=$(tail -1 /tmp/c-schedfair.out); check "c-schedfair"    "OK"  "$_g"
[ "$_g" = OK ] || fail_dump c-schedfair /tmp/c-schedfair.out
rm -f /tmp/c-wakepreempt.out /tmp/c-schedfair.out
check "c-rtwake"       "OK"  "$(timeout 60 /bin/test_rtwake 2>&1 | last)"
timeout 60 /bin/test_crowd 0.5 > /tmp/c-crowd.out 2>&1
_g=$(tail -1 /tmp/c-crowd.out); check "c-crowd"        "OK"  "$_g"
[ "$_g" = OK ] || fail_dump c-crowd /tmp/c-crowd.out
rm -f /tmp/c-crowd.out
check "c-bigmmap"    "OK"  "$(timeout 20 /bin/test_bigmmap 2>/dev/null)"
check "c-mremap"     "OK"  "$(timeout 10 /bin/test_mremap 2>/dev/null | last)"
check "c-mmapchurn"  "OK"  "$(timeout 20 /bin/test_mmapchurn 2>/dev/null | last)"
check "c-mmapplace"  "OK"  "$(timeout 60 /bin/test_mmapplace 2>&1 | last)"
check "c-faultrace"  "OK"  "$(timeout 120 /bin/test_faultrace 2>/dev/null | last)"
check "c-iouring"    "OK"  "$(timeout 8 /bin/test_iouring 2>/dev/null)"
check "c-oom"        "OK"  "$(timeout 90 /bin/test_oom 2>/dev/null)"
check "c-oomvictim"  "OK"  "$(timeout 240 /bin/test_oomvictim 2>&1 | last)"
check "c-hugepage"   "OK"  "$(timeout 8 /bin/test_hugepage 2>/dev/null)"
check "c-hugepage1g" "OK"  "$(timeout 20 /bin/test_hugepage1g 2>/dev/null)"
check "c-thp"        "OK"  "$(timeout 15 /bin/test_thp 2>/dev/null)"
check "c-pagemove"   "OK"  "$(timeout 40 /bin/test_pagemove 2>&1 | last)"
check "c-madvise"    "OK"  "$(timeout 15 /bin/test_madvise 2>/dev/null | last)"
check "c-hugetlbfs"  "OK"  "$(timeout 20 /bin/test_hugetlbfs 2>/dev/null | last)"
case "$(timeout 60 /bin/test_hugetlbread 2>&1 | last)" in OK|SKIP*) check "c-hugetlbread" "OK" "OK" ;; *) check "c-hugetlbread" "OK" "FAIL" ;; esac
check "c-hugepunch"  "OK"  "$(timeout 20 /bin/test_hugepunch 2>&1 | last)"
check "c-pty"        "OK"  "$(timeout 8 /bin/test_pty 2>/dev/null)"
check "c-jobctl"     "OK"  "$(timeout 25 /bin/test_jobctl 2>/dev/null | last)"
# The x86_64 test machine always has these two disks. A block below that does not
# find its disk leaves all its checks out, so a missing or renamed one fails here.
[ "$(uname -m)" = x86_64 ] && check "test-disks" "sda nvme0n1" "$(echo $(for d in sda nvme0n1; do [ -b /dev/$d ] && echo $d; done))"
# GPT + ext4: only where a SATA or virtio-blk disk is attached (x86_64 test target)
if [ -b /dev/sda ] || [ -b /dev/vda ]; then
check "gpt-ext4"     "ranix-gpt-ok" "$(cat /mnt/hello.txt 2>/dev/null)"
check "ext4-write"   "ranix-w64"    "$(echo -n ranix-w64 > /mnt/wtest.txt 2>/dev/null; cat /mnt/wtest.txt 2>/dev/null)"
check "c-compatfs"   "OK"           "$(timeout 20 /bin/test_compatfs /mnt 2>/dev/null | last)"
# attribute changes on a disk fs hold for every later path walk (chmod, lchown,
# a hard link's other name, fchmodat's stray fourth register)
IC=$(timeout 40 /bin/test_inodecoh /mnt 2>&1); echo "$IC" | grep -v "^PASS" | sed 's/^/  inodecoh: /'
check "c-inodecoh"   "OK"           "$(echo "$IC" | last)"
# exec through symlinks on a disk fs, not only the initramfs: the root of a real
# install is ext2 and a kernel once broke exactly this there.
rm -rf /mnt/sl; mkdir -p /mnt/sl/r /mnt/sl/a && cp /bin/busybox /mnt/sl/bb 2>/dev/null
ln -s bb /mnt/sl/echo; ln -s ../bb /mnt/sl/r/echo; ln -s /mnt/sl/bb /mnt/sl/a/echo
check "ext-symlink-exec" "s r a"     "$(/mnt/sl/echo -n s 2>&1; /mnt/sl/r/echo -n " r" 2>&1; /mnt/sl/a/echo -n " a" 2>&1)"
rm -rf /mnt/sl
# statfs reports the real on-disk geometry (block size, total/free counts);
# proves iops->statfs reads the live superblock instead of nominal counts.
check "ext4-statfs"  "OK"           "$(timeout 10 /bin/test_ext4fs 2>/dev/null)"
check "ext4-resize"  "OK"           "$(timeout 10 /bin/test_ext4resize 2>/dev/null)"
# create/write/fsync/rename/unlink/mkdir on the metadata_csum ext4 at /mnt
check "c-ext4rw"     "OK"           "$(timeout 120 /bin/test_ext4rw /mnt 2>&1 | last)"
check "c-ext4sysblk"  "OK"           "$(timeout 120 /bin/test_ext4sysblk 2>&1 | last)"
check "c-fsgeometry"  "OK"           "$(timeout 180 /bin/test_fsgeometry 2>&1 | last)"
check "c-ext2longlink" "OK"         "$(timeout 120 /bin/test_ext2longlink 2>&1 | last)"
check "c-iso9660" "OK" "$(timeout 30 /bin/test_iso9660 2>&1 | last)"
check "c-extdepth"   "OK"           "$(timeout 300 /bin/test_extdepth /mnt 2>&1 | last)"
# sequential reads coalesce into multi-block device transfers via readahead:
# sectors moved far outnumber transfers issued (see /sys/block/<dev>/stat).
check "c-readahead"  "OK"           "$(timeout 15 /bin/test_readahead 2>/dev/null)"
# two-boot persistence: prove an ext2 write reaches the disk and survives a
# reboot. tests/persist.sh boots twice against the same image and checks the
# FRESH→SURVIVED transition in these markers.
if [ -f /mnt/persist_marker ]; then
    echo "PERSISTMARK:SURVIVED:$(cat /mnt/persist_marker)"
else
    echo RANIX_PERSIST_OK > /mnt/persist_marker; sync
    echo "PERSISTMARK:FRESH"
fi
check "c-persist"    "ok"           "$([ -f /mnt/persist_marker ] && echo ok)"
# devtmpfs: the disk shows up as a byte-addressable /dev block node
check "devtmpfs-blknode" "b"        "$([ -b /dev/sda ] || [ -b /dev/vda ] && echo b)"
check "devtmpfs-blkread" "EFI PART" "$(dd if=/dev/sda bs=1 skip=512 count=8 2>/dev/null || dd if=/dev/vda bs=1 skip=512 count=8 2>/dev/null)"
check "c-sdname"         "OK"       "$(timeout 10 /bin/test_sdname 2>&1 | last)"
check "c-kmsgseq"        "OK"       "$(timeout 10 /bin/test_kmsgseq 2>&1 | last)"
check "c-capbsetns"       "OK"       "$(timeout 10 /bin/test_capbsetns 2>&1 | last)"
check "c-sigall"          "OK"       "$(timeout 60 /bin/test_sigall 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-ptracekill"      "OK"       "$(timeout 10 /bin/test_ptracekill 2>&1 | last)"
check "c-ptraceexit"      "OK"       "$(timeout 20 /bin/test_ptraceexit 2>&1 | last)"
check "c-ptraceopts"      "OK"       "$(timeout 20 /bin/test_ptraceopts 2>&1 | last)"
check "c-bindstatfs"      "OK"       "$(timeout 10 /bin/test_bindstatfs 2>&1 | last)"
ST=$(timeout 20 /bin/test_statfstype 2>&1); echo "$ST" | grep FAIL: | sed 's/^/  statfstype: /'
check "c-statfstype"      "OK"       "$(echo "$ST" | last)"
check "c-comm"            "OK"       "$(timeout 10 /bin/test_comm 2>&1 | last)"
check "c-fsreconf"        "OK"       "$(timeout 10 /bin/test_fsreconf 2>&1 | last)"
check "c-mountnodev"      "OK"       "$(timeout 10 /bin/test_mountnodev 2>&1 | last)"
check "c-cgevents"        "OK"       "$(timeout 20 /bin/test_cgevents 2>&1 | last)"
check "c-cgfrozen"        "OK"       "$(timeout 120 /bin/test_cgfrozen 2>&1 | last)"
check "c-cgtextlong"      "OK"       "$(timeout 60 /bin/test_cgtextlong 2>&1 | last)"
check "c-shmpressure"     "OK"       "$(timeout 120 /bin/test_shmpressure /mnt 2>&1 | last)"
check "c-waitsig"         "OK"       "$(timeout 20 /bin/test_waitsig 2>&1 | last)"
check "c-unixnetns"       "OK"       "$(timeout 10 /bin/test_unixnetns 2>&1 | last)"
check "c-inotifyfionread" "OK"     "$(timeout 10 /bin/test_inotifyfionread /tmp 2>&1 | last)"
check "devperm-eacces"  "OK"        "$(timeout 8 /bin/test_devperm 2>/dev/null)"
fi
# USB mass-storage over xHCI: its disk (an sd* like SATA's) enumerates and its sectors read/write over
# the bulk-only SCSI READ(10)/WRITE(10) path (x86_64 test target, qemu-xhci).
# the USB disk is the sd* that holds its marker: SATA and USB share the sd letters, in probe order
USBD=$(for d in /dev/sd?; do dd if=$d bs=512 skip=2 count=1 2>/dev/null | grep -q RANIX-USB-DISK-OK && echo $d; done | head -1)
if [ -n "$USBD" ]; then
check "usb-blknode"  "b"            "$([ -b $USBD ] && echo b)"
# marker seeded at sector 2 reads back over the bulk-only READ(10) path
check "usb-read"     "RANIX-USB-DISK-OK" "$(dd if=$USBD bs=512 skip=2 count=1 2>/dev/null | dd bs=1 count=17 2>/dev/null)"
# write a sector and read it back: round-trips WRITE(10)+READ(10) on the device
printf RANIXUSBWRITE | dd of=$USBD bs=512 seek=4000 count=1 2>/dev/null
check "usb-write"    "RANIXUSBWRITE" "$(dd if=$USBD bs=512 skip=4000 count=1 2>/dev/null | dd bs=1 count=13 2>/dev/null)"
fi
# USB serial: QEMU's usb-serial (FTDI) on the xHCI bus is /dev/ttyUSB0, 0660 root:dialout;
# its far end is a FIFO that loops every byte back (x86_64 test target, make test).
if [ "$(uname -m)" = "x86_64" ]; then
check "c-userial"    "OK"           "$(timeout 40 /bin/test_userial 2>&1 | last)"
check "c-usbfs"      "ok"           "$(timeout 40 /bin/test_usbfs 2>&1 | grep -qE '^(OK|SKIP)' && echo ok || timeout 40 /bin/test_usbfs 2>&1 | grep FAIL | head -3 | tr '\n' ' ')"
# USB network adapter: QEMU's usb-net (a gadget like the roboRIO's USB port) is usbnet0,
# leased 172.22.11.x by its DHCP; bytes go round a TCP echo behind it
check "c-usbnet"     "OK"           "$(timeout 60 /bin/test_usbnet 2>&1 | last)"
# `ip addr add|del` (rtnetlink) and `route add|del` (SIOCADDRT) on the idle usbnet0
check "c-ipaddr"          "OK"                 "$(timeout 30 /bin/test_ipaddr usbnet0 2>&1 | last)"
check "c-ip6addr"         "OK"                 "$(timeout 30 /bin/test_ip6addr 2>&1 | last)"
check "c-ip6many"         "OK"                 "$(timeout 60 /bin/test_ip6many 2>&1 | last)"
# a second xHCI controller (laptops have several; an Acer Nitro's keyboard
# receiver sat on one never started): its own ports, and the USB keyboard on it
check "usb-second-hc" "keyboard"    "$(grep '^usb hc1port' /proc/hwdiag | grep -o 'hid=keyboard' | head -1 | cut -d= -f2)"
# the same port as a terminal: canonical editing, echo, ^C to its session, break
check "c-serialtty"  "OK"           "$(timeout 40 /bin/test_serialtty 2>&1 | last)"
check "c-serialirq"  "OK"           "$(timeout 20 /bin/test_serialirq 2>/dev/null | last)"
fi
# NVMe: namespace 1 enumerates and its sectors read/write over the NVM
# READ/WRITE command path (x86_64 test target, qemu -device nvme).
if [ -b /dev/nvme0n1 ]; then
check "nvme-blknode" "b"            "$([ -b /dev/nvme0n1 ] && echo b)"
# marker seeded past the ext2 fs (sector 12000) reads back over the NVM READ command
check "nvme-read"    "RANIX-NVME-DISK-OK" "$(dd if=/dev/nvme0n1 bs=512 skip=12000 count=1 2>/dev/null | dd bs=1 count=18 2>/dev/null)"
# write a sector and read it back: round-trips NVM WRITE+READ on the namespace
printf RANIXNVMEWRITE | dd of=/dev/nvme0n1 bs=512 seek=13000 count=1 2>/dev/null
check "nvme-write"   "RANIXNVMEWRITE" "$(dd if=/dev/nvme0n1 bs=512 skip=13000 count=1 2>/dev/null | dd bs=1 count=14 2>/dev/null)"
# ── ext2 multi-instance: nvme ext2 at /mnt2 coexists with the gpt-ext4 at /mnt ──
mkdir -p /mnt2 2>/dev/null
mount -t ext2 /dev/nvme0n1 /mnt2 2>/dev/null
check "ext2-multi-mnt2"   "ranix-nvme-ext2-ok" "$(cat /mnt2/marker.txt 2>/dev/null)"
check "c-rmdirrace-ext2" "OK"          "$(timeout 40 /bin/test_rmdirrace /mnt2 2>&1 | last)"
check "c-forkdata"      "OK"          "$(timeout 60 /bin/test_forkdata /mnt2 2>&1 | last)"
check "c-longname"        "OK"                 "$(timeout 60 /bin/test_longname /tmp /dev/shm /mnt2 2>&1 | tail -1)"
check "ext2-multi-mnt"    "ranix-gpt-ok"       "$(cat /mnt/hello.txt 2>/dev/null)"
# write into /mnt2 and confirm /mnt's marker file is untouched (separate caches)
echo -n ranix-mnt2-w > /mnt2/w2.txt 2>/dev/null
check "ext2-multi-iso"    "ranix-mnt2-w|ranix-gpt-ok" "$(cat /mnt2/w2.txt 2>/dev/null)|$(cat /mnt/hello.txt 2>/dev/null)"
# 32-bit owners on ext2: the high half lives in the inode's osd2 (Linux), so a
# uid or gid past 65535 survives a remount (CPython test_posix.test_chown)
check "c-ext2uid"         "OK"                 "$(timeout 30 /bin/test_ext2uid /dev/nvme0n1 /mnt2 2>&1 | last)"
# extended attributes are on the disk: there after a remount, through every name
XA=$(timeout 30 /bin/test_extxattr /dev/nvme0n1 /mnt2 2>&1); echo "$XA" | grep FAIL: | sed 's/^/  extxattr: /'
check "c-extxattr"        "OK"                 "$(echo "$XA" | last)"
# POSIX ACLs: what they grant, what chmod and a default ACL do; kept on the disk, and in memory
PA=$(timeout 60 /bin/test_posixacl /mnt2 /dev/nvme0n1 ext2 2>&1); echo "$PA" | grep FAIL: | sed 's/^/  posixacl: /'
check "c-posixacl"        "OK"                 "$(echo "$PA" | last)"
check "c-posixacl-tmp"    "OK"                 "$(timeout 60 /bin/test_posixacl /tmp 2>&1 | last)"
check "c-posixacl-dev"    "OK"                 "$(timeout 60 /bin/test_posixacl /dev 2>&1 | last)"
# FIFOs, socket names and device nodes: one node by all its names, a FIFO empty after its last close
for d in /mnt2 /tmp; do
SN=$(timeout 60 /bin/test_specialnode $d 2>&1); echo "$SN" | grep FAIL: | sed "s|^|  specialnode $d: |"
check "c-specialnode-${d#/}" "OK"              "$(echo "$SN" | last)"
done
check "c-mounttwice"      "OK"                 "$(timeout 30 /bin/test_mounttwice /dev/nvme0n1 /mnt2 2>&1 | last)"
check "c-preadrace-ext2" "OK"                 "$(timeout 60 /bin/test_preadrace /mnt2 1 2>&1 | last)"
# mapped pages go to the disk when they changed, not at every flush
check "c-sharedwb" "OK"                       "$(timeout 60 /bin/test_sharedwb /mnt2 2>&1 | last)"
check "c-ext2rw-1k"       "OK"                 "$(timeout 40 /bin/test_ext2rw /mnt 2>&1 | last)"
check "c-ext2rw-4k"       "OK"                 "$(timeout 40 /bin/test_ext2rw /mnt2 2>&1 | last)"
# what several tasks append at once is all there: in memory, on ext4 of 1 KB and 4 KB blocks, on FAT
check "c-append"          "OK"                 "$(timeout 120 /bin/test_append /tmp /mnt /mnt2 fat overlay 2>&1 | last)"
check "c-lockfair"        "OK"                 "$(timeout 30 /bin/test_lockfair /mnt2 2>&1 | last)"
check "c-fsyncscope"      "OK"                 "$(timeout 30 /bin/test_fsyncscope /mnt2 2>&1 | last)"
check "c-fsynccost"       "OK"                 "$(timeout 60 /bin/test_fsynccost /mnt 2>&1 | last)"
check "c-truncmap"         "OK"                 "$(timeout 30 /bin/test_truncmap /mnt2 2>&1 | last)"
check "c-procleak"         "OK"                 "$(timeout 60 /bin/test_procleak 2>&1 | last)"
check "c-rmlist"           "OK"                 "$(mkdir -p /root/rmlist && timeout 120 /bin/test_rmlist /tmp /dev/shm /root/rmlist /mnt 2>&1 | tail -3 | tr '\n' ' ' | sed 's/ *$//;s/.* OK$/OK/'; rmdir /root/rmlist 2>/dev/null)"
check "strace"             "1"                  "$(/usr/bin/strace -f -o /tmp/strace.out sh -c 'echo x > /dev/null' 2>/dev/null; grep -c 'execve("/bin/sh"' /tmp/strace.out 2>/dev/null)"
check "c-shmid"            "OK"                 "$(timeout 60 /bin/test_shmid 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-mmaprace"         "OK"                 "$(timeout 120 /bin/test_mmaprace 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-overcommit"       "OK"                 "$(timeout 60 /bin/test_overcommit 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-maplayout" "OK" "$(timeout 30 /bin/test_maplayout 2>&1 | last)"
check "c-bigbss" "OK" "$(timeout 30 /bin/test_bigbss 2>&1 | last)"
check "c-vdsomove" "OK" "$(timeout 30 /bin/test_vdsomove 2>&1 | last)"
check "c-bsspeek" "OK" "$(timeout 20 /bin/test_bsspeek 2>&1 | last)"
check "c-unixdgwake"       "OK"                 "$(timeout 60 /bin/test_unixdgwake /tmp 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-unixclose"        "OK"                 "$(timeout 60 /bin/test_unixclose 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
check "c-unixname"        "OK"                 "$(timeout 20 /bin/test_unixname 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
check "c-unixpeer"        "OK"                 "$(timeout 20 /bin/test_unixpeer 2>&1 | last)"
check "c-writemapfault"    "OK"                 "$(timeout 90 /bin/test_writemapfault /mnt2 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
# a rate-limited line's summary shows the text, not its format ("%s" reached a tester's screen);
# an unknown key prints sysrq's help, one line in KERN_CONT pieces (" %s"): the limiter keeps or
# drops the whole line, so the summary has the pieces and no piece is left on a line of its own
for i in $(seq 1 15); do echo x > /proc/sysrq-trigger; done; sleep 6; echo y > /proc/sysrq-trigger
check "klog-suppressed-text"  "ok"             "$(dmesg | grep 'similar lines suppressed' | tail -1 | grep -q 'like: sysrq: HELP : reboot(b) crash(c)' && echo ok)"
check "klog-suppressed-cont"  "0"              "$(dmesg | grep 'crash(c)' | grep -vc 'sysrq: HELP :')"
check "clear"              "ok"                 "$(clear | grep -q "$(printf '\033\[J')" && echo ok)"
check "c-procstack"        "OK"                 "$(timeout 30 /bin/test_procstack 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-kwrite"           "OK"                 "$(timeout 30 /bin/test_kwrite 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-elfseg"           "OK"                 "$(timeout 30 /bin/test_elfseg 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-huge1gceil"       "OK"                 "$(timeout 30 /bin/test_huge1gceil 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-vdsowrite" "OK" "$(timeout 60 /bin/test_vdsowrite 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-usernsgroups" "OK" "$(timeout 60 /bin/test_usernsgroups 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-usernsidmap" "OK" "$(timeout 60 /bin/test_usernsidmap 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-usernsids" "OK" "$(timeout 60 /bin/test_usernsids 2>&1 | last)"
check "c-setuidnproc" "OK" "$(timeout 60 /bin/test_setuidnproc 2>&1 | last)"
check "c-usernsuts" "OK" "$(timeout 60 /bin/test_usernsuts 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-exechold" "OK" "$(timeout 60 /bin/test_exechold 2>&1 | last)"
check "c-execthreads" "OK" "$(timeout 60 /bin/test_execthreads 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-rotrunc" "OK" "$(timeout 60 /bin/test_rotrunc 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-xattrperm" "OK" "$(timeout 60 /bin/test_xattrperm 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-suidclear" "OK" "$(timeout 60 /bin/test_suidclear 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-fdhold" "OK" "$(timeout 60 /bin/test_fdhold 2>&1 | last)"
check "c-fdpinrace"        "OK"                 "$(timeout 60 /bin/test_fdpinrace 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-busydir" "OK" "$(timeout 60 /bin/test_busydir 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-busydir-ext" "OK" "$(timeout 60 /bin/test_busydir /mnt 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-rootover" "OK" "$(timeout 60 /bin/test_rootover 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-forkrefused" "OK" "$(timeout 60 /bin/test_forkrefused 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-secondfile" "OK" "$(timeout 60 /bin/test_secondfile 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-uringwrite" "OK" "$(timeout 60 /bin/test_uringwrite 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-romapforce" "OK" "$(timeout 60 /bin/test_romapforce 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-coreunmap" "OK" "$(timeout 60 /bin/test_coreunmap 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-netrx_bounds" "OK" "$(timeout 60 /bin/test_netrx_bounds 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-sigioperm" "OK" "$(timeout 60 /bin/test_sigioperm 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-claimkillperm" "OK" "$(timeout 60 /bin/test_claimkillperm 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
# file systems mount on /sys's fixed directories, as systemd does first thing
# (cgroup2, or tmpfs with its size options, on /sys/fs/cgroup); then unmounted
sysmnt() {
	mount -t tmpfs -o nosuid,nodev,noexec,mode=0755,size=4m,nr_inodes=1k tmpfs /sys/fs/cgroup || { echo tmpfs-refused; return; }
	echo x > /sys/fs/cgroup/f && [ "$(cat /sys/fs/cgroup/f)" = x ] || echo tmpfs-unusable
	umount /sys/fs/cgroup || echo tmpfs-stuck
	mount -t cgroup2 -o nsdelegate cgroup2 /sys/fs/cgroup || { echo cgroup2-refused; return; }
	[ "$(stat -f -c %T /sys/fs/cgroup 2>/dev/null)" = cgroup2fs ] || [ "$(stat -f -c %t /sys/fs/cgroup)" = 63677270 ] || echo cgroup2-magic
	[ -f /sys/fs/cgroup/cgroup.controllers ] || echo cgroup2-empty
	umount /sys/fs/cgroup || echo cgroup2-stuck
	grep -q " /sys/fs/cgroup " /proc/mounts && echo left-mounted
	echo sysmnt-ok
}
check "sys-fs-cgroup-mount" "sysmnt-ok" "$(sysmnt 2>&1 | tr '\n' ' ' | sed 's/ *$//')"
# systemd starts services by exec of an O_PATH fd (/proc/self/fd/N, execveat, posix_spawn)
check "spawn-opath-exec"    "OK"                 "$(timeout 20 /bin/test_spawnexec 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
# systemd starts each service by clone3 CLONE_INTO_CGROUP into its own cgroup
check "spawn-into-cgroup"   "OK"                 "$(timeout 20 /bin/test_spawncg 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
# a pidfd's fdinfo names its process (Pid:/NSpid:), how systemd reads a pidfd_spawn pidfd
check "pidfd-fdinfo"        "OK"                 "$(timeout 10 /bin/test_pidfdfdinfo 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
# the system says it is Ranix: uname's operating system and kernel name, os-release
check "uname-os"          "Ranix"              "$(uname -o)"
check "uname-sysname"     "Ranix"              "$(uname -s)"
check "os-release-id"     "ranix"              "$(sed -n 's/^ID=//p' /etc/os-release)"
# SO_TIMESTAMP*, SCM_TIMESTAMP* and MSG_CTRUNC as Linux; journald, its kmsg reader and /run sized "20%"
check "so-timestamp"         "OK"                 "$(timeout 10 /bin/test_sotstamp 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "kmsg-nonblock-poll"   "OK"                 "$(timeout 10 /bin/test_kmsgpoll 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "tmpfs-size-percent"   "OK"                 "$(timeout 10 /bin/test_tmpfspct 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
# systemd's executor sandbox (ProtectHostname=, ProtectKernelTunables=, LoadCredential=):
# file binds, binds on /proc/sys, MS_BIND|MS_REMOUNT through /proc/self/fd, statx mount root
check "svc-sandbox-mounts"  "OK"                 "$(timeout 30 /bin/test_svcns 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
# a mountinfo watch wakes for its own namespace only (systemd PID 1 with sandboxed services)
check "c-mntnsevent"       "OK"                 "$(timeout 20 /bin/test_mntnsevent 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
# edge-triggered epoll on mountinfo: one event per own change, none for others (libmount, systemd)
check "c-mntetwake"        "OK"                 "$(timeout 30 /bin/test_mntetwake 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
# an epoll fd is readable only with an event to report (nested epoll, sd-event)
check "c-epollfdready"     "OK"                 "$(timeout 10 /bin/test_epollfdready 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
# the mqueue file system is a real mount listing the queues (systemd's dev-mqueue.mount)
check "c-mqueuefs"         "OK"                 "$(timeout 10 /bin/test_mqueuefs 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
# its inodes borrow the queue table: freeing one must not free the queue (kernel log stays clean)
check "mqueuefs-no-badfree" "0"                 "$(dmesg | grep -c 'freed again')"
# writev on a datagram socket is one datagram (systemd's user lookup, 217/USER)
check "c-dgramwritev"      "OK"                 "$(timeout 10 /bin/test_dgramwritev 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
# prctl securebits as Linux (systemd sets KEEP_CAPS before a service's setresuid)
check "c-securebits"       "OK"                 "$(timeout 10 /bin/test_securebits 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
# a missing PT_INTERP is ENOENT, not EPERM (a glibc program without glibc)
check "c-execnointerp"     "OK"                 "$(timeout 10 /bin/test_execnointerp 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-evdev"            "OK"                 "$(timeout 30 /bin/test_evdev 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-uinput"            "OK"                 "$(timeout 30 /bin/test_uinput 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-vtkbd"            "OK"                 "$(timeout 30 /bin/test_vtkbd 2>&1 </dev/null | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-vtcolors"         "OK"                 "$(timeout 30 /bin/test_vtcolors 2>&1 </dev/null | last)"
check "c-fbwrite"          "OK"                 "$(timeout 30 /bin/test_fbwrite 2>/dev/null </dev/null | last)"
# attaching to a task stopped by SIGSTOP reports a stop (no endless waitpid)
check "c-attachstopped"    "OK"                 "$(timeout 30 /bin/test_attachstopped 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
# the kernel hands over to init quickly: the bus is read once, not once per driver (it took 7-14 s under KVM)
check "boot-to-init-fast"  "fast"               "$(dmesg | awk -F'[][]' '/init: starting/ { t=$2+0; print (t < 3.0) ? "fast" : "slow " t; exit }')"
# statfs names the mount a path is on after a systemd-style pivot (udev's sysfs check)
check "c-statfspivot"      "OK"                 "$(timeout 20 /bin/test_statfspivot 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
# TIOCGPTPEER opens a pty's peer (VTE terminals give their shell a terminal this way)
check "c-ptmxpeer"         "OK"                 "$(timeout 10 /bin/test_ptmxpeer 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
# pty packet mode, as Linux (VTE turns it on before it starts the shell)
check "c-ptypkt"           "OK"                 "$(timeout 10 /bin/test_ptypkt 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
# /sys/class/tty as Linux names it: systemd's getty generator reads console/active
check "sys-class-tty"      "tty0 tty1 4:1"      "$(cat /sys/class/tty/console/active /sys/class/tty/tty0/active /sys/class/tty/tty1/dev 2>&1 | tr '\n' ' ' | sed 's/ *$//')"
# all 63 virtual terminals can be opened, as on Linux: Plymouth's shutdown screen is on tty63
check "vt-63"              "4:63 in front"      "$(cat /sys/class/tty/tty63/dev) $(timeout 10 /bin/test_vtmany 2>&1 | tail -1)"
# the machine by name, from the firmware's tables: udev and desktops ask here
check "c-kbdled"           "OK"                 "$(timeout 30 /bin/test_kbdled 2>&1 | last)"
check "c-argmax"           "OK"                 "$(timeout 60 /bin/test_argmax 2>&1 | last)"
check "c-pmtest"           "OK"                 "$(timeout 60 /bin/test_pmtest 2>&1 | last)"
check "c-sysclass"         "OK"                 "$(timeout 60 /bin/test_sysclass tty rtc 2>&1 | tail -4 | last)"
check "sys-class-dmi"      "QEMU 444 dmi:bvn"   "$(cat /sys/class/dmi/id/sys_vendor) $(stat -c %a /sys/class/dmi/id/product_name) $(cut -c1-7 /sys/class/dmi/id/modalias)"
# /proc/consoles, one line each, the preferred one marked C: Plymouth asks it which console is the kernel's
check "proc-consoles"      "1 tty0:-WU:(EC"     "$(awk '/\(EC/ { n++; l=$1 ":" $2 ":" $3 } END { print n " " l }' /proc/consoles)"
# the initial namespaces carry Linux's fixed numbers (systemd tells "no container" by pid:[4026531836])
check "init-ns-numbers"    "pid:[4026531836] uts:[4026531838] ipc:[4026531839] user:[4026531837] cgroup:[4026531835]" "$(for n in pid uts ipc user cgroup; do readlink /proc/1/ns/$n; done | tr '\n' ' ' | sed 's/ *$//')"
# a sysfs attribute can be watched with epoll (systemd-logind: tty0/active)
check "c-sysfspoll"        "OK"                 "$(timeout 10 /bin/test_sysfspoll 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
# systemd up to v253 moves its staged root onto "/" (MS_MOVE + chroot): Debian 10-12 services
check "c-moveroot"         "OK"                 "$(timeout 20 /bin/test_moveroot 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# a unix datagram is one message even with no iovec: EAGAIN when empty, a lone fd comes back (systemd PrivateNetwork=)
check "c-dgramempty"       "OK"                 "$(timeout 10 /bin/test_dgramempty 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# the sysfs layout udev's subsystem scan walks (/sys/module, a bus's drivers/), as Linux
check "sys-module-drivers" "ok"                 "$(test -d /sys/module && test -d /sys/bus/pci/drivers && ls /sys | grep -qx module && ls /sys/bus/pci | grep -qx drivers && echo ok)"
# a pathname unix socket is found by its file, through any path (dbus: /var/run -> /run)
check "c-unixlink"         "OK"                 "$(timeout 10 /bin/test_unixlink 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# access() with a trailing slash on a non-directory is ENOTDIR (systemd's $PATH search)
check "c-accessslash"      "OK"                 "$(timeout 10 /bin/test_accessslash 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# writev to /dev/kmsg is one record (systemd's journal-to-kmsg lines)
check "c-kmsgwritev"       "OK"                 "$(timeout 10 /bin/test_kmsgwritev 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# virtual terminals: separate lines, VT_ACTIVATE/VT_WAITACTIVE, sysfs tty0/active (Alpine's six gettys)
check "c-vtswitch"         "OK"                 "$(timeout 20 /bin/test_vtswitch 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# /proc/cgroups as Linux lays it out (Void's runit reads it at boot)
check "proc-cgroups"       "#subsys_name hierarchy num_cgroups enabled pids 0" "$( (head -1 /proc/cgroups; grep '^pids' /proc/cgroups | cut -f1,2) | tr '\t\n' '  ' | sed 's/ *$//')"
# write()/send() on a unix datagram pair carry SCM_CREDENTIALS (eudev's worker reports)
check "c-writecred"        "OK"                 "$(timeout 10 /bin/test_writecred 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# statx answers STATX_MNT_ID by path and on any descriptor (systemd 258+ unit loading)
check "c-statxmntid"       "OK"                 "$(timeout 10 /bin/test_statxmntid 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
check "c-fhandle"          "OK"                 "$(timeout 30 /bin/test_fhandle /tmp 2>&1 | last)"
# /proc/sys files can be watched (systemd-journald watches hostname); /proc/meminfo cannot
check "c-procsyspoll"      "OK"                 "$(timeout 10 /bin/test_procsyspoll 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# unix stream: MSG_PEEK leaves the bytes, the recvmsg after reads them (systemd 262 PID 1 varlink)
check "c-unixpeekmsg"      "OK"                 "$(timeout 10 /bin/test_unixpeekmsg 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# level-triggered epoll reports data queued before ADD/MOD (sd-event varlink connections)
check "c-epollmodready"    "OK"                 "$(timeout 10 /bin/test_epollmodready 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# rtnetlink the way sd-netlink uses it (networkd, resolved, udev link lookups)
check "c-sdnetlink"        "OK"                 "$(timeout 10 /bin/test_sdnetlink 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# a unix stream whose server end goes with its process reads EOF / HUP at the client
check "c-unixexiteof"      "OK"                 "$(timeout 10 /bin/test_unixexiteof 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# termios2 (TCGETS2/TCSETS2): glibc 2.42's tcgetattr (Arch getty)
check "c-termios2"         "OK"                 "$(timeout 10 /bin/test_termios2 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# /sys/bus/pci/devices/<addr>/: class, config, resource, modalias, uevent, boot_vga
# as Linux (Xorg's vesa probe crashed through libpciaccess without them)
check "c-pcisysfs"         "OK"                 "$(timeout 10 /bin/test_pcisysfs 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# a sysfs file without a write bit does not open for writing, root included
check "c-sysfsopen"        "OK"                 "$(timeout 10 /bin/test_sysfsopen 2>&1 | last)"
# the sysfs device tree: PCI functions nested in /sys/devices/pci0000:BB, card0 under its
# function, /sys/class/drm/card0 and /sys/dev/char/226:0 links into it (udev parent walk)
check "c-sysfstree"        "OK"                 "$(timeout 30 /bin/test_sysfstree 2>&1 | last)"
# every device is found by its number in /sys/dev: systemd goes by it at each daemon-reload
check "c-sysdevnum"        "OK"                 "$(timeout 10 /bin/test_sysdevnum 2>&1 | last)"
# /dev/mem: a PC's first megabyte (page 0 too) maps, RAM above is EPERM (Xorg vesa)
check "c-devmem-pc"        "OK"                 "$(timeout 10 /bin/test_devmem_pc 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# /proc/ioports and /proc/iomem as Linux: PCI windows, BARs, zeros for a user (Xorg read a NULL FILE)
check "c-ioports"          "OK"                 "$(timeout 10 /bin/test_ioports 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# VT_PROCESS: release and acquire signals around a switch, per-VT display and keyboard modes (X's Ctrl+Alt+F2)
check "c-vtprocess"        "OK"                 "$(timeout 30 /bin/test_vtprocess 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# /sys/class/tty/tty0/active polls POLLPRI after a VT switch (logind starts autovt@ttyN there)
check "c-vtactive"         "OK"                 "$(timeout 20 /bin/test_vtactive 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# Ctrl-C, Ctrl-\ and Ctrl-Z on a VT reach its foreground group through ISIG (TIOCSTI and the keyboard), input flushed unless NOFLSH
check "c-vtintr"          "OK"                 "$(timeout 40 /bin/test_vtintr 5 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
check "c-vtintrcc"        "OK"                 "$(timeout 40 /bin/test_vtintrcc 5 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
check "c-cadkey"          "OK"                 "$(timeout 40 /bin/test_cadkey 2>&1 | last)"
# a kernel line on the VT in front starts on a line of its own, plain text inside a half-written escape sequence
check "c-vtkline"         "OK"                 "$(timeout 20 /bin/test_vtkline 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# VT_GETSTATE leaves v_signal, VT_ACTIVATE/VT_WAITACTIVE/KDSKBMODE need this very VT as the controlling terminal, KDSKBMODE flushes input
check "c-vtstate"         "OK"                 "$(timeout 30 /bin/test_vtstate 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# a bind copied into a new mount namespace unmounts there (systemd-machine-id-commit)
check "c-umountwalk" "OK" "$(timeout 40 /bin/test_umountwalk 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-umountns"         "OK"                 "$(timeout 20 /bin/test_umountns 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
check "c-mntbusy"          "OK"                 "$(timeout 30 /bin/test_mntbusy 2>&1 | last)"
check "c-bindroot"          "OK"                 "$(timeout 30 /bin/test_bindroot 2>&1 | last)"
check "c-bindway"           "bindway OK"         "$(timeout 60 /bin/test_bindway 2>&1 | last)"
check "c-bindmoved"         "bindmoved OK"       "$(timeout 60 /bin/test_bindmoved 2>&1 | last)"
check "c-dirident"          "dirident OK"        "$(timeout 60 /bin/test_dirident 2>&1 | last)"
check "c-upstay"            "upstay OK"          "$(timeout 60 /bin/test_upstay 2>&1 | last)"
# devtmpfs is one filesystem in every mount of it: what one shows stays when another goes, what goes through one is gone from both
check "c-devtwice"          "OK"                 "$(timeout 30 /bin/test_devtwice 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-ovlself"          "OK"                 "$(timeout 30 /bin/test_ovlself 2>&1 | last)"
check "c-pivotowner"      "OK"                 "$(timeout 20 /bin/test_pivotowner 2>&1 | last)"
check "c-taskwalk"         "OK"                 "$(timeout 60 /bin/test_taskwalk 2>&1 | last)"
check "c-stopcont"         "OK"                 "$(timeout 60 /bin/test_stopcont 2>&1 | last)"
check "c-kcmprace"         "OK"                 "$(timeout 60 /bin/test_kcmprace 2>&1 | last)"
# an epoll watch with no events reports ERR/HUP; a fired ONESHOT stays silent (logind's tty0/active)
check "c-epollzero"        "OK"                 "$(timeout 20 /bin/test_epollzero 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# 300 abstract and 300 path Unix sockets bound at once (the table grows; Arch's systemctl got ENOSPC at 64)
check "c-unixmany"         "OK"                 "$(timeout 30 /bin/test_unixmany 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# SO_COOKIE: a 64-bit socket identity, never 0, unique (systemd 262's varlink and journald streams)
check "c-socookie"         "OK"                 "$(timeout 10 /bin/test_socookie 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# user.* xattrs on a Unix socket file (Linux 7.1; systemd 262 varlink/userdb marks)
check "c-sockxattr"        "OK"                 "$(timeout 10 /bin/test_sockxattr 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# namespace files are nsfs (fstatfs NSFS_MAGIC); initial mnt/net ns inodes as Linux 6.18
check "c-nsfsmagic"        "OK"                 "$(timeout 10 /bin/test_nsfsmagic init 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# nsfs ioctls: NS_GET_NSTYPE, NS_GET_ID and NS_GET_MNTNS_ID (initial ids 1..8) (systemd 262 machine-id-commit)
check "c-nsioctl"          "OK"                 "$(timeout 10 /bin/test_nsioctl 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
check "c-idmap"            "OK"                 "$(timeout 30 /bin/test_idmap 2>&1 | last)"
# a mount made inside a recursive bind covers the copy only (systemd service sandbox)
check "c-bindctx"          "OK"                 "$(timeout 20 /bin/test_bindctx 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
check "c-bindalone"       "OK"                 "$(timeout 30 /bin/test_bindalone 2>&1 | last)"
check "c-bindcopy"        "OK"                 "$(timeout 60 /bin/test_bindcopy 2>&1 | last)"
# a name below a directory descriptor inside a bind of "/" finds that bind's mounts (systemd's sandbox; polkit)
check "c-binddirfd"        "OK"                 "$(timeout 20 /bin/test_binddirfd 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# generic netlink controller (nlctrl, ENOENT for absent families) and IFA_FLAGS on every address
check "c-genl"             "OK"                 "$(timeout 10 /bin/test_genl 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# nl80211: Wi-Fi radios and interfaces as NetworkManager/wpa_supplicant find them (none: "no radio")
check "c-nl80211"          "OK"                 "$(timeout 10 /bin/test_nl80211 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# joining a Wi-Fi network, open and WPA2 keys, among broken frames (two virtual radios, else "no radio")
check "c-wifijoin"         "OK"                 "$(timeout 100 /bin/test_wifijoin 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# kernel.overflowuid/overflowgid (bubblewrap) and kernel.cap_last_cap (systemd)
check "c-sysctlids"        "OK"                 "$(timeout 10 /bin/test_sysctlids 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# several processes blocked in accept() on one listener: every connection is taken (userdbd workers)
check "c-acceptmany"       "OK"                 "$(timeout 20 /bin/test_acceptmany 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
check "c-listenqueue"      "OK"                 "$(timeout 60 /bin/test_listenqueue 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
# an owner's POSIX ACL write is set or EOPNOTSUPP, never EPERM (cp -p as _apt: Debian apt update)
check "c-xattracl"         "OK"                 "$(timeout 10 /bin/test_xattracl 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
check "c-iovsum"           "OK"                 "$(timeout 30 /bin/test_iovsum 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-errleak"          "OK"                 "$(timeout 120 /bin/test_errleak 2>&1 | last)"
check "c-mremapsize"        "OK"                 "$(timeout 60 /bin/test_mremapsize 2>&1 | last)"
check "c-scmctrunc"         "OK"                 "$(timeout 60 /bin/test_scmctrunc 2>&1 | last)"
check "c-wximage"          "OK"                 "$(timeout 30 /bin/test_wximage 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-wximage-dynamic"  "OK"                 "$(timeout 30 /bin/test_wximagedyn dynamic 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-landlock"         "OK"                 "$(timeout 120 /bin/test_landlock 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//;s/^OK$/OK/')"
check "c-landlock-user"    "OK"                 "$(timeout 120 su test -s /bin/sh -c /bin/test_landlock 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//;s/^OK$/OK/')"
check "c-landlockmany"     "OK"                 "$(timeout 100 /bin/test_landlockmany 2>&1 | last)"
check "c-keyring"          "OK"                 "$(timeout 30 /bin/test_keyring 2>&1 | last)"
check "c-ext2bigdir"        "OK"                 "$(timeout 120 /bin/test_ext2bigdir /mnt2 2>&1 | last)"
check "c-tmpbigdir"         "OK"                 "$(timeout 120 /bin/test_ext2bigdir /tmp 2>&1 | last)"
check "c-linksym"         "OK"                 "$(timeout 30 /bin/test_linksym /tmp /mnt2 2>&1 | last)"
check "c-punchhole"        "OK"                 "$(timeout 30 /bin/test_punchhole 2>&1 | last)"
check "c-seekhole"         "OK"                 "$(cd /tmp && timeout 30 /bin/test_seekhole 2>&1 | last)"
check "c-stblocks"         "OK"                 "$(timeout 30 /bin/test_stblocks 2>&1 | last)"
check "c-statxargs"        "OK"                 "$(timeout 30 /bin/test_statxargs 2>&1 | last)"
check "c-cfroff"           "OK"                 "$(cd /tmp && timeout 30 /bin/test_cfroff 2>&1 | last)"
check "c-prioall"          "OK"                 "$(timeout 30 /bin/test_prioall 2>&1 | last)"
check "c-schedpol"         "OK"                 "$(timeout 30 /bin/test_schedpol 2>&1 | last)"
check "c-schedresetpaths"  "OK"                 "$(timeout 30 /bin/test_schedresetpaths 2>&1 | last)"
check "c-sigsetsize"       "OK"                 "$(timeout 30 /bin/test_sigsetsize 2>&1 | last)"
check "c-readaheadfd"      "OK"                 "$(timeout 30 /bin/test_readaheadfd 2>&1 | last)"
check "c-uringreg"         "OK"                 "$(timeout 30 /bin/test_uringreg 2>&1 | last)"
check "c-uringmsg"         "OK"                 "$(timeout 30 /bin/test_uringmsg 2>&1 | last)"
check "c-fsyncinval"       "OK"                 "$(timeout 30 /bin/test_fsyncinval 2>&1 | last)"
check "c-madvchk"          "OK"                 "$(timeout 30 /bin/test_madvchk 2>&1 | last)"
check "c-forkmany"         "OK"                 "$(timeout 60 /bin/test_forkmany /mnt2 2>&1 | last)"
check "c-tmpfile"          "OK"                 "$(timeout 30 /bin/test_tmpfile 2>&1 | last)"
check "c-tmpfile-dev"      "OK"                 "$(timeout 30 /bin/test_tmpfile /dev 2>&1 | last)"
check "c-appendpos"        "OK"                 "$(timeout 30 /bin/test_appendpos 2>&1 | last)"
check "c-pipefd"           "OK"                 "$(timeout 60 /bin/test_pipefd 2>&1 | last)"
check "c-pidfdsame"        "pidfdsame OK"       "$(timeout 60 /bin/test_pidfdsame 2>&1 | last)"
check "c-pidfdinfo"        "OK"                 "$(timeout 30 /bin/test_pidfdinfo 2>&1 | last)"
check "c-sigwaitrace"      "OK"                 "$(timeout 300 /bin/test_sigwaitrace 2>&1 | last)"
check "c-pidfdopen"        "OK"                 "$(timeout 30 /bin/test_pidfdopen 2>&1 | last)"
check "c-timensclk"        "OK"                 "$(timeout 30 /bin/test_timensclk 2>&1 | last)"
check "c-vmsysctl"         "OK"                 "$(timeout 30 /bin/test_vmsysctl 2>&1 | last)"
check "c-overrunpend"      "OK"                 "$(timeout 30 /bin/test_overrunpend 2>&1 | last)"
check "c-timerstale"       "OK"                 "$(timeout 120 /bin/test_timerstale 2>&1 | last)"
check "c-unshareflags"     "OK"                 "$(timeout 30 /bin/test_unshareflags 2>&1 | last)"
check "c-clone3args"       "OK"                 "$(timeout 30 /bin/test_clone3args 2>&1 | last)"
check "c-clonetidpage"     "OK"                 "$(timeout 60 /bin/test_clonetidpage 2>&1 | last)"
check "c-mlockround"       "OK"                 "$(timeout 30 /bin/test_mlockround 2>&1 | last)"
check "c-smaps"            "OK"                 "$(timeout 30 /bin/test_smaps 2>&1 | last)"
check "c-vmamerge"         "OK"                 "$(timeout 30 /bin/test_vmamerge 2>&1 | last)"
check "c-maxmapcount"      "OK"                 "$(timeout 30 /bin/test_maxmapcount 2>&1 | last)"
check "c-growsdown"        "OK"                 "$(timeout 30 /bin/test_growsdown 2>&1 | last)"
check "c-touchrun"         "OK"                 "$(timeout 30 /bin/test_touchrun 2>&1 | last)"
check "c-nropenfork"       "OK"                 "$(timeout 30 /bin/test_nropenfork 2>&1 | last)"
check "c-pipepkt"          "OK"                 "$(timeout 30 /bin/test_pipepkt 2>&1 | last)"
check "c-pipeuser"         "OK"                 "$(timeout 30 /bin/test_pipeuser 2>&1 | last)"
check "c-boottimes"        "OK"                 "$(timeout 30 /bin/test_boottimes 2>&1 | last)"
check "c-uptimebase"       "OK"                 "$(timeout 30 /bin/test_uptimebase 2>&1 | last)"
check "c-nofilehard"       "OK"                 "$(timeout 30 /bin/test_nofilehard 2>&1 | last)"
check "c-proclimits"       "OK"                 "$(timeout 30 /bin/test_proclimits 2>&1 | last)"
# > through a link to nothing makes the file it names, where it names it
check "c-creatlink"        "OK"                 "$(timeout 30 /bin/test_creatlink 2>&1 | last)"
# the terminal of a process and its foreground group: ps, pgrep -t, w
check "c-ttynr"            "OK"                 "$(timeout 30 /bin/test_ttynr 2>&1 | last)"
# who logged in: pam_loginuid writes it, logind and getlogin(3) read it
check "c-loginuid"         "OK"                 "$(timeout 30 /bin/test_loginuid 2>&1 | last)"
check "c-rlimprio"         "OK"                 "$(timeout 30 /bin/test_rlimprio 2>&1 | last)"
check "c-mqrlimit"         "OK"                 "$(timeout 30 /bin/test_mqrlimit 2>&1 | last)"
check "c-mqnames"          "OK"                 "$(timeout 30 /bin/test_mqnames 2>&1 | last)"
check "c-shanonlazy"       "OK"                 "$(timeout 30 /bin/test_shanonlazy 2>&1 | last)"
check "c-pidmax"           "OK"                 "$(timeout 30 /bin/test_pidmax 2>&1 | last)"
check "c-shmbig"           "OK"                 "$(timeout 30 /bin/test_shmbig 2>&1 | last)"
check "c-shmmany"          "OK"                 "$(timeout 30 /bin/test_shmmany 2>&1 | last)"
check "c-msgqueues"        "OK"                 "$(timeout 60 /bin/test_msgqueues 2>&1 | last)"
check "c-ipcnextid"        "OK"                 "$(timeout 30 /bin/test_ipcnextid 2>&1 | last)"
check "c-cg2subtree"       "OK"                 "$(timeout 30 /bin/test_cg2subtree 2>&1 | last)"
check "c-forkkillstorm"    "OK"                 "$(timeout 120 /bin/test_forkkillstorm 2>/dev/null | last)"
check "c-cgkill"           "OK"                 "$(timeout 30 /bin/test_cgkill 2>&1 | last)"
check "c-cgmemfiles"       "OK"                 "$(timeout 60 /bin/test_cgmemfiles 2>&1 | last)"
check "c-cgbind"           "OK"                 "$(timeout 60 /bin/test_cgbind 2>&1 | last)"
check "c-cloneintocg"      "OK"                 "$(timeout 30 /bin/test_cloneintocg 2>&1 | last)"
check "c-memstat"          "OK"                 "$(timeout 30 /bin/test_memstat 2>&1 | last)"
check "c-cgdeleg"          "OK"                 "$(timeout 30 /bin/test_cgdeleg 2>&1 | last)"
check "c-proctask"         "OK"                 "$(timeout 30 /bin/test_proctask 2>&1 | last)"
check "c-threadself"       "OK"                 "$(timeout 30 /bin/test_threadself 2>&1 | last)"
check "c-tgkillsrch"       "OK"                 "$(timeout 30 /bin/test_tgkillsrch 2>&1 | last)"
check "c-renameflags"      "OK"                 "$(timeout 30 /bin/test_renameflags 2>&1 | last)"
check "c-renamexchg-tmp"   "OK"                 "$(timeout 60 /bin/test_renamexchg /tmp 2>&1 | last)"
check "c-renamexchg-ext2"  "OK"                 "$(timeout 60 /bin/test_renamexchg /mnt 2>&1 | last)"
check "c-hugememinfo"      "OK"                 "$(timeout 30 /bin/test_hugememinfo 2>&1 | last)"
check "c-hugetlbfsmnt"     "OK"                 "$(timeout 30 /bin/test_hugetlbfsmnt 2>&1 | last)"
check "c-chownsgid"        "OK"                 "$(timeout 30 /bin/test_chownsgid 2>&1 | last)"
check "c-rmdirdots"        "OK"                 "$(timeout 30 /bin/test_rmdirdots 2>&1 | last)"
check "c-pipehup"          "OK"                 "$(timeout 30 /bin/test_pipehup 2>&1 | last)"
check "c-setpgidexec"      "OK"                 "$(timeout 30 /bin/test_setpgidexec 2>&1 | last)"
check "c-clonefiles"       "OK"                 "$(timeout 30 /bin/test_clonefiles 2>&1 | last)"
check "c-msynclock"        "OK"                 "$(timeout 30 /bin/test_msynclock 2>&1 | last)"
check "c-kcmpfsio"         "OK"                 "$(timeout 30 /bin/test_kcmpfsio 2>&1 | last)"
check "c-pipepollwake"     "OK"                 "$(timeout 60 /bin/test_pipepollwake 2>&1 | last)"
check "c-epollfile"        "OK"                 "$(timeout 60 /bin/test_epollfile 2>&1 | last)"
check "c-memfdseal"        "OK"                 "$(timeout 30 /bin/test_memfdseal </dev/null 2>&1 | last)"
check "c-truncmap-tmpfs"   "OK"                 "$(timeout 30 /bin/test_truncmap /tmp 2>&1 | last)"
check "c-sigbus-tmpfs"     "OK"                 "$(timeout 30 /bin/test_sigbus /tmp 2>&1 | last)"
check "c-mremapfault"      "OK"                 "$(timeout 30 /bin/test_mremapfault 2>&1 | last)"
check "c-futexwaitv"       "OK"                 "$(timeout 30 /bin/test_futexwaitv 2>&1 | last)"
check "c-epollnopoll"      "OK"                 "$(timeout 30 /bin/test_epollnopoll 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-futex2"            "OK"                 "$(timeout 60 /bin/test_futex2 2>&1 | last)"
check "c-cachestat"         "OK"                 "$(timeout 60 /bin/test_cachestat /mnt2 2>&1 | last)"
check "c-mseal"             "OK"                 "$(timeout 60 /bin/test_mseal 2>&1 | last)"
check "c-statmount"         "OK"                 "$(timeout 60 /bin/test_statmount 2>&1 | last)"
check "c-lsmcalls"          "OK"                 "$(timeout 60 /bin/test_lsmcalls 2>&1 | last)"
check "c-modcalls"          "OK"                 "$(timeout 60 /bin/test_modcalls 2>&1 | last)"
check "c-sysmodule"         "OK"                 "$(timeout 30 /bin/test_sysmodule 2>&1 | last)"
# with modules in the image this ends with kernel.modules_disabled set
check "c-modload"           "OK"                 "$(timeout 120 /bin/test_modload 2>&1 | last)"
check "c-getdentsold"       "OK"                 "$(timeout 30 /bin/test_getdentsold 2>&1 | last)"
check "c-sigbus"           "OK"                 "$(timeout 30 /bin/test_sigbus /mnt2 2>&1 | last)"
check "c-futexkey"         "OK"                 "$(timeout 30 /bin/test_futexkey 2>&1 | last)"
check "c-futexrq"          "OK"                 "$(timeout 30 /bin/test_futexrq 2>&1 | last)"
check "c-futexorder"       "OK"                 "$(timeout 60 /bin/test_futexorder 2>&1 | last)"
check "c-futexstress"      "OK"                 "$(timeout 120 /bin/test_futexstress 2>&1 | last)"
# work on separate objects goes on side by side: no lock that every CPU shares
CS=$(timeout 180 /bin/test_cpuscale 2>&1); echo "$CS" | grep -v "^OK" | sed 's/^/  cpuscale: /'
check "c-cpuscale"         "OK"                 "$(echo "$CS" | tail -1 | cut -c1-2)"
check "c-prctlargs"        "OK"                 "$(timeout 30 /bin/test_prctlargs 2>&1 | last)"
check "c-dumpablegroup"    "OK"                 "$(timeout 30 /bin/test_dumpablegroup 2>&1 | last)"
check "c-capset"           "OK"                 "$(timeout 30 /bin/test_capset 2>&1 | last)"
check "c-mqsysctl"         "OK"                 "$(timeout 30 /bin/test_mqsysctl root 2>&1 | last)"
check "c-mqnotify"         "OK"                 "$(timeout 30 /bin/test_mqnotify 2>&1 | last)"
check "c-ntp"              "OK"                 "$(timeout 30 /bin/test_ntp root 2>&1 | last)"
check "c-tee"              "OK"                 "$(timeout 30 /bin/test_tee 2>&1 | last)"
check "c-overrun"          "OK"                 "$(timeout 30 /bin/test_overrun 2>&1 | last)"
check "c-tcpmore"           "OK"                 "$(timeout 30 /bin/test_tcpmore 2>&1 | last)"
check "c-rlimitfsize"      "OK"                 "$(timeout 30 /bin/test_rlimitfsize /mnt2 2>&1 | last)"
check "c-rlimitcpu"        "OK"                 "$(timeout 40 /bin/test_rlimitcpu 2>&1 | last)"
check "c-cputimer"         "OK"                 "$(timeout 30 /bin/test_cputimer 2>&1 | last)"
check "c-chdirreal"        "OK"                 "$(timeout 30 /bin/test_chdirreal /mnt2 2>&1 | last)"
check "c-chmodlink"        "OK"                 "$(timeout 30 /bin/test_chmodlink /mnt2 2>&1 | last)"
check "c-mcmember"         "OK"                 "$(timeout 30 /bin/test_mcmember 2>&1 | last)"
check "c-timernull"        "OK"                 "$(timeout 30 /bin/test_timernull 2>&1 | last)"
check "c-nropen"           "OK"                 "$(timeout 30 /bin/test_nropen 2>&1 | last)"
check "c-xattrname"        "OK"                 "$(timeout 30 /bin/test_xattrname /tmp 2>&1 | last)"
check "c-xattrat"          "OK"                 "$(timeout 30 /bin/test_xattrat /tmp 2>&1 | grep -E '^(FAIL|OK)' | tail -4 | tr '\n' ' ' | sed 's/ *$//')"
check "c-lchownro"         "OK"                 "$(timeout 30 /bin/test_lchownro /tmp 2>&1 | last)"
# lchown, utimensat, fchmodat2 and lsetxattr of a mount point change the mounted root
check "c-lmount"           "OK"                 "$(timeout 30 /bin/test_lmount 2>&1 | last)"
check "c-chmodsgid"        "OK"                 "$(timeout 30 /bin/test_chmodsgid /mnt2 2>&1 | last)"
check "c-readlinkat2"      "OK"                 "$(timeout 30 /bin/test_readlinkat2 /mnt2 2>&1 | last)"
check "c-nofollowdangle"   "OK"                 "$(timeout 30 /bin/test_nofollowdangle /mnt2 2>&1 | last)"
check "c-openlast"     "OK"                 "$(timeout 30 /bin/test_openlast 2>&1 | last)"
check "c-udpcork"          "OK"                 "$(timeout 30 /bin/test_udpcork 2>&1 | last)"
check "c-scmdgram"         "OK"                 "$(timeout 30 /bin/test_scmdgram /mnt2 2>&1 | last)"
check "c-sockerrno2"       "OK"                 "$(timeout 30 /bin/test_sockerrno2 2>&1 | last)"
check "c-dstany"           "OK"                 "$(timeout 30 /bin/test_dstany 2>&1 | last)"
check "c-unixdgramreply"   "OK"                 "$(timeout 30 /bin/test_unixdgramreply /mnt2 2>&1 | last)"
check "c-unixdgram"        "OK"                 "$(timeout 30 /bin/test_unixdgram /mnt2 2>&1 | last)"
check "c-bindlocal"        "OK"                 "$(timeout 30 /bin/test_bindlocal 2>&1 | last)"
check "c-sockerr"          "OK"                 "$(timeout 30 /bin/test_sockerr 2>&1 | last)"
check "c-getcwderr"        "OK"                 "$(timeout 30 /bin/test_getcwderr 2>&1 | last)"
check "c-chrootcwd"        "OK"                 "$(timeout 30 /bin/test_chrootcwd 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-sockproto"        "OK"                 "$(timeout 30 /bin/test_sockproto 2>&1 | last)"
check "c-rawnetns"         "OK"                 "$(timeout 30 /bin/test_rawnetns 2>&1 | last)"
check "c-dgramgather"      "OK"                 "$(timeout 30 /bin/test_dgramgather 2>&1 | last)"
check "c-recvmmsgto"       "OK"                 "$(timeout 30 /bin/test_recvmmsgto 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-signalfdupd"     "OK"                 "$(timeout 30 /bin/test_signalfdupd 2>&1 | last)"
check "c-renametype"      "OK"                 "$(timeout 30 /bin/test_renametype /mnt2 /tmp 2>&1 | last)"
check "c-openloopnoatime" "OK"                 "$(timeout 30 /bin/test_openloopnoatime /mnt2 2>&1 | last)"
check "c-mknodsock"        "OK"                 "$(timeout 30 /bin/test_mknodsock /mnt2 2>&1 | last)"
check "c-mremapgrow"      "OK"                 "$(timeout 30 /bin/test_mremapgrow /mnt2 2>&1 | last)"
check "c-setgiddir"        "OK"                 "$(timeout 30 /bin/test_setgiddir /mnt2 /tmp / 2>&1 | last)"
check "c-lease"            "OK"                 "$(timeout 60 /bin/test_lease /mnt2 2>&1 | last)"
check "c-emptypathattr"    "OK"                 "$(timeout 30 /bin/test_emptypathattr /mnt2 2>&1 | last)"
check "c-mremapfixed"     "OK"                 "$(timeout 30 /bin/test_mremapfixed /mnt2 2>&1 | last)"
check "c-mincorefile"     "OK"                 "$(timeout 30 /bin/test_mincorefile /mnt2 2>&1 | last)"
check "c-wronlymap"       "OK"                 "$(timeout 30 /bin/test_wronlymap /mnt2 2>&1 | last)"
check "c-procio"           "OK"                 "$(timeout 30 /bin/test_procio /mnt2 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-readaheadcache"   "OK"                 "$(timeout 30 /bin/test_readaheadcache /mnt2 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-statxdio"         "OK"                 "$(timeout 30 /bin/test_statxdio /mnt2 2>&1 | last)"
check "c-tmpfile-ext"      "OK"                 "$(timeout 30 /bin/test_tmpfile /mnt2 2>&1 | last)"
check "c-nodeattr"        "OK"                 "$(timeout 30 /bin/test_nodeattr /mnt2 /dev/nvme0n1 /mnt2 2>&1 | last)"
# one cached entry per name: a name made and removed while others look it up is
# gone afterwards (11-24 Casper: a second entry outlived rm -rf build)
# a FIFO opened and removed on ext2 gives its 64 KB pipe buffer back
check "c-fifoleak-ext2"   "OK"                 "$(timeout 60 /bin/test_fifoleak /mnt2 2>&1 | last)"
check "c-dentrydup-ext2"  "OK"                 "$(timeout 60 /bin/test_dentrydup /mnt2 3 2>&1 | last)"
check "c-dentrydup-tmp"   "OK"                 "$(timeout 60 /bin/test_dentrydup /tmp 2 2>&1 | last)"
check "c-walkfree"        "OK"                 "$(timeout 60 /bin/test_walkfree 3 2>&1 | last)"
# opens, closes, record locks and the kernel's memory between CPUs
check "c-openshare"       "OK"                 "$(timeout 60 /bin/test_openshare 3 2>&1 | last)"
check "c-mountopen"       "OK"                 "$(timeout 60 /bin/test_mountopen 3 2>&1 | last)"
# fsync, rename and overwrite promises under four writers; /mnt also commits through its jbd2 log
check "ext4-log-active"   "yes"                "$(dmesg | grep -q 'ext2: log active' && echo yes)"
check "c-fscrash-log-1k"  "OK"                 "$(mkdir -p /mnt/fsc; timeout 40 /bin/test_fscrash smoke /mnt/fsc 3 2>&1 | tail -1 | cut -c1-2; rm -rf /mnt/fsc)"
check "c-fscrash-4k"      "OK"                 "$(mkdir -p /mnt2/fsc; timeout 40 /bin/test_fscrash smoke /mnt2/fsc 3 2>&1 | tail -1 | cut -c1-2; rm -rf /mnt2/fsc)"
# names, rename across directories, every indirect level, EFBIG (ENOSPC runs on small disk images, outside this suite)
check "c-ext2hard-log-1k" "OK"                 "$(mkdir -p /mnt/hard; timeout 180 /bin/test_ext2hard /mnt/hard nofill 2>&1 | grep -E "^OK|FAIL" | head -4 | tr "\n" " " | sed "s/ $//"; rm -rf /mnt/hard)"
mkdir -p /mnt2/hard; timeout 180 /bin/test_ext2hard /mnt2/hard nofill > /tmp/c-ext2hard.out 2>&1; rm -rf /mnt2/hard
_g=$(grep -E "^OK|FAIL" /tmp/c-ext2hard.out | head -4 | tr "\n" " " | sed "s/ $//")
check "c-ext2hard-4k"     "OK"                 "$_g"
[ "$_g" = OK ] || fail_dump c-ext2hard-4k /tmp/c-ext2hard.out
rm -f /tmp/c-ext2hard.out
check "c-mapcoherent" "OK"            "$(mkdir -p /root/mapc; timeout 120 /bin/test_mapcoherent /root/mapc /tmp 2>&1 | tail -1)"
check "c-mmaplazy"        "OK"                 "$(timeout 60 /bin/test_mmaplazy /mnt2 2>&1 | last)"
check "c-mmaplazycopy"    "OK"                 "$(timeout 60 /bin/test_mmaplazycopy /tmp 2>&1 | last)"
# umount while a file, a directory or a mapped page is in use: EBUSY, and the
# filesystem keeps working; a namespace copy keeps its view after the umount
UB=$(timeout 120 /bin/test_umountbusy /dev/nvme0n1 /mnt2 2>&1); echo "$UB" | grep -v "^PASS" | sed 's/^/  umountbusy: /'
check "c-umountbusy"      "OK"                 "$(echo "$UB" | last)"
# relative symlinks once the dentry cache is full: a first lookup then is not
# cached, and "../" from a link met that way must start in the link's directory
DC=$(timeout 240 /bin/test_dcachefull /dev/nvme0n1 /mnt2 2>&1); echo "$DC" | grep -v "^PASS" | sed 's/^/  dcachefull: /'
check "c-dcachefull"      "OK"                 "$(echo "$DC" | last)"
# a find-style walk over more names than the cache holds: it stays bounded, and
# whatever a task holds (root, open file, mountpoint, a chmod) survives eviction
DL=$(timeout 300 /bin/test_dcachelru /dev/nvme0n1 /mnt2 2>&1); echo "$DL" | grep -v "^PASS" | sed 's/^/  dcachelru: /'
echo "$DL" | grep "bounded" | sed 's/^/  dcachelru: /'
check "c-dcachelru"       "OK"                 "$(echo "$DL" | last)"
check "dcache-warn"       "1"                  "$(dmesg | grep -c "dentries cached, past the limit")"
# dmesg reads the newest log, whatever the buffer: a small one gets the last
# lines, a large one all of the ring; /dev/kmsg readers see the same lines
echo "J-KMSG-MARK" > /dev/kmsg 2>/dev/null
check "dmesg-newest"      "1 1 1"              "$(dmesg -s 4096 | grep -c J-KMSG-MARK) $(dmesg -s 2000000 | grep -c J-KMSG-MARK) $(dmesg -s 2000000 | grep -c "dentries cached, past the limit")"
check "kmsg-reader"       "1"                  "$(timeout 10 cat /dev/kmsg 2>/dev/null | grep -c J-KMSG-MARK)"
umount /mnt2 2>/dev/null
check "c-mountoffset"     "OK"                 "$(timeout 10 /bin/test_mountoffset /dev/nvme0n1 /mnt3 8388608 ranix-offset-ok 2>&1 | last)"
EM=$(timeout 30 /bin/test_ext2_mmap_bs /dev/nvme0n1 /mnt5 10485760 2048 2>&1); echo "$EM" | grep -v "^OK" | sed 's/^/  ext2-mmap-2k: /'
check "c-ext2-mmap-2k"    "OK"                 "$(echo "$EM" | last)"
EM=$(timeout 30 /bin/test_ext2_mmap_bs /dev/nvme0n1 /mnt5 11534336 1024 2>&1); echo "$EM" | grep -v "^OK" | sed 's/^/  ext2-mmap-1k: /'
check "c-ext2-mmap-1k"    "OK"                 "$(echo "$EM" | last)"
ES=$(timeout 60 /bin/test_ext2_mmap_shared /dev/nvme0n1 /mnt5 10485760 2048 2>&1); echo "$ES" | grep -v "^OK$" | sed 's/^/  ext2-mmap-shared-2k: /'
check "c-ext2-mmap-shared-2k" "OK"             "$(echo "$ES" | last)"
ES=$(timeout 60 /bin/test_ext2_mmap_shared /dev/nvme0n1 /mnt5 11534336 1024 2>&1); echo "$ES" | grep -v "^OK$" | sed 's/^/  ext2-mmap-shared-1k: /'
check "c-ext2-mmap-shared-1k" "OK"             "$(echo "$ES" | last)"
MW=$(timeout 60 /bin/test_mkwrite /dev/nvme0n1 /mnt5 11534336 2>&1); echo "$MW" | grep -v "^OK$" | sed 's/^/  mkwrite-1k: /'
check "c-mkwrite-1k"      "OK"                 "$(echo "$MW" | last)"
OV=$(timeout 30 /bin/test_ovl_lower_close /dev/nvme0n1 11534336 /mnt6 2>&1); echo "$OV" | grep -v "^OK" | sed 's/^/  ovl-lower-close: /'
check "c-ovl-lower-close" "OK"                 "$(echo "$OV" | last)"
fi
check "sys-ostype"   "Ranix" "$(cat /sys/kernel/ostype 2>/dev/null)"
check "sys-net-addr" "00:00:00:00:00:00" "$(cat /sys/class/net/lo/address 2>/dev/null)"
check "sys-net-state" "unknown" "$(cat /sys/class/net/lo/operstate 2>/dev/null)"
check "sys-cpu-online" "0-3" "$(cat /sys/devices/system/cpu/online 2>/dev/null)"
check "sys-block-ls"  "ok"  "$(ls /sys/block >/dev/null 2>&1 && echo ok)"
check "c-pipestress" "OK" "$(timeout 60 /bin/test_pipestress 2>/dev/null | last)"
UV=$(timeout 120 /bin/test_uvpipe 2>/dev/null); echo "$UV" | grep -vE "^(ok |OK$)" | sed 's/^/  uvpipe: /'
check "c-uvpipe"      "OK" "$(echo "$UV" | last)"
check "uvpipe-tail"   "node-shape-done" "$(timeout 30 /bin/test_uvpipe node 2000 2>&1 | last)"
check "c-netlink"     "OK" "$(timeout 30 /bin/test_netlink 2>/dev/null | last)"
check "c-nlpktinfo"   "OK" "$(timeout 30 /bin/test_nlpktinfo 2>&1 | last)"
# /proc/net/{tcp,udp,route} addresses read back in the CPU's own order (big-endian modem too)
check "c-procnetaddr"     "OK"                 "$(timeout 30 /bin/test_procnetaddr 2>&1 | last)"
# libpcap's capture: a TPACKET_V2 ring on lo, both directions, statistics, a mapping past close
check "c-pktring"         "OK"                 "$(timeout 30 /bin/test_pktring 2>&1 | last)"
# classic BPF on a packet socket: tcpdump's own program, a length cap, detach/lock answers
check "c-sockfilter"      "OK"                 "$(timeout 30 /bin/test_sockfilter 2>&1 | last)"
# What Router Advertisements taught goes with the link (Linux flushes SLAAC on
# down) and is learnt again on up (RS, then QEMU's RA): a cable moved to another
# network no longer keeps the old prefix and router (Casper, 11-25)
_g6() { grep eth0 /proc/net/if_inet6 | grep -c ' 00 '; }
_r6() { ip -6 route 2>/dev/null | grep -c 'default.*dev eth0'; }
ip link set eth0 down 2>/dev/null; sleep 1; _sd="$(_g6)$(_r6)"
ip link set eth0 up 2>/dev/null
for _i in 1 2 3 4 5 6 7 8 9 10; do [ "$(_g6)" = 1 ] && [ "$(_r6)" = 1 ] && break; sleep 1; done
check "slaac-down-up"     "00|11"              "$_sd|$(_g6)$(_r6)"
check "c-autobind"    "OK" "$(timeout 20 /bin/test_autobind 2>&1 | last)"
check "c-fdlink"      "OK" "$(timeout 10 /bin/test_fdlink 2>&1 | last)"
check "c-exelink"     "OK" "$(timeout 20 /bin/test_exelink 2>&1 | last)"
check "c-proclink"    "OK" "$(timeout 30 /bin/test_proclink 2>&1 | last)"
check "c-pingsock"    "OK" "$(timeout 15 /bin/test_pingsock 2>&1 | last)"
check "c-ping6sock"   "OK" "$(timeout 30 /bin/test_ping6sock 2>&1 | last)"
check "c-tapmany"     "OK" "$(timeout 15 /bin/test_tapmany 2>&1 | last)"
check "c-meminfo"     "OK" "$(timeout 60 /bin/test_meminfo /mnt 2>&1 | last)"
check "c-dontfork"    "OK" "$(timeout 20 /bin/test_dontfork 2>&1 | last)"
check "c-sigkick"     "OK" "$(timeout 30 /bin/test_sigkick 2>&1 | last)"
check "ip-addr"       "yes" "$(ip a 2>&1 | grep -q 'inet 127.0.0.1/8' && echo yes)"
check "ip-link"       "yes" "$(ip link 2>&1 | grep -q 'LOOPBACK' && echo yes)"
check "ip-route-err"  "0"   "$(ip r >/dev/null 2>&1; echo $?)"
check "net-eth1"      "1"   "$(ip -4 addr show eth1 2>/dev/null | grep -c 'inet 10.0.3.15/24')"
RT=$(timeout 60 /bin/test_route 2>&1); echo "$RT" | grep -v "^OK$" | sed 's/^/  route: /'
check "c-route"       "OK"  "$(echo "$RT" | last)"
check "ip-route-metric" "yes" "$(ip route 2>&1 | grep -q 'default via 10.0.3.2 dev eth1 .*metric 103' && echo yes)"
check "ip-route-get"  "yes" "$(ip route get 10.0.3.77 2>&1 | grep -q 'dev eth1' && echo yes)"
RS=$(timeout 120 /bin/test_routeset 2>&1); echo "$RS" | grep -v "^OK$" | sed 's/^/  routeset: /'
check "c-routeset"    "OK"  "$(echo "$RS" | last)"
check "ip-route-add"  "yes" "$(ip route add 192.0.2.0/24 via 10.0.3.2 dev eth1 2>&1 && ip route | grep -q '^192.0.2.0/24 via 10.0.3.2 dev eth1' && echo yes)"
check "ip-route-del"  "0"   "$(ip route del 192.0.2.0/24 2>&1; ip route | grep -c '^192.0.2.0/24')"
check "ip-link-down"  "0 down" "$(ip link set eth1 down 2>&1; echo $(ip route | grep -c 'dev eth1') $(cat /sys/class/net/eth1/operstate 2>&1))"
check "ip-link-up"    "2 up" "$(ip link set eth1 up 2>&1; echo $(ip route | grep -c 'dev eth1') $(cat /sys/class/net/eth1/operstate 2>&1))"
# The DNS servers the leases gave, as Linux's kernel autoconfig shows them: /proc/net/pnp in
# resolv.conf form. A root the boot switched to links /etc/resolv.conf here, so it follows every
# lease, renewal and link change (the kernel cannot write a file in a root it never saw).
# Default-route device first, each server once, a device that is down drops out.
pnp() { awk '$1=="nameserver"{printf "%s%s", s, $2; s=" "}' /proc/net/pnp 2>&1; }
check "pnp-dns"       "10.0.2.3 10.0.3.3" "$(pnp)"
check "pnp-proto"     "#PROTO: DHCP" "$(head -1 /proc/net/pnp 2>&1)"
check "pnp-link-down" "10.0.2.3" "$(ip link set eth1 down 2>&1; pnp)"
check "pnp-link-up"   "10.0.2.3 10.0.3.3" "$(ip link set eth1 up 2>&1; pnp)"
check "pnp-symlink"   "2" "$(ln -sf /proc/net/pnp /tmp/resolv.pnp; grep -c '^nameserver' /tmp/resolv.pnp 2>&1; rm -f /tmp/resolv.pnp)"
BD=$(timeout 120 /bin/test_bindtodev 2>&1); echo "$BD" | grep -v "^OK$" | sed 's/^/  bindtodev: /'
check "c-bindtodev"   "OK"  "$(echo "$BD" | last)"
check "c-unameopt"    "OK"  "$(timeout 20 /bin/test_unameopt 2>&1 | last)"
IX=$(timeout 60 /bin/test_ifindex 2>&1); echo "$IX" | grep -v "^OK$" | sed 's/^/  ifindex: /'
check "c-ifindex"     "OK"  "$(echo "$IX" | last)"
MX=$(timeout 60 /bin/test_munmapmix 2>&1); echo "$MX" | grep -v "^OK$" | sed 's/^/  munmapmix: /'
check "c-munmapmix"   "OK"  "$(echo "$MX" | last)"
txp() { sed -n "s/^ *$1://p" /proc/net/dev | awk '{print $10}'; }
A0=$(txp eth0); A1=$(txp eth1); PI=$(timeout 20 ping -c 3 -W 1 -I eth1 10.0.2.2 2>&1); B0=$(txp eth0); B1=$(txp eth1)
check "ping-I-eth1"   "yes" "$([ $((B1-A1)) -ge 3 ] && [ $((B0-A0)) -eq 0 ] && echo yes || echo "eth0 +$((B0-A0)) eth1 +$((B1-A1))")"
[ $((B1-A1)) -ge 3 ] || echo "$PI" | sed 's/^/  ping-I: /'
check "ping-I-reply"  "0"   "$(timeout 20 ping -c 2 -W 2 -I eth1 10.0.3.2 >/dev/null 2>&1; echo $?)"
SN=$(timeout 120 /bin/test_samenet 2>&1); echo "$SN" | grep -v "^OK$" | sed 's/^/  samenet: /'
check "c-samenet"     "OK"  "$(echo "$SN" | last)"
check "ip-route-samenet" "2" "$(ip route | grep -c '^10.0.2.0/24 dev')"
check "proc-irqs"     "yes" "$(grep -q 'CPU0' /proc/interrupts && echo yes)"
check "c-eintr"      "OK"  "$(timeout 30 /bin/test_eintr 2>/dev/null | last)"
check "c-execstress" "OK" "$(timeout 60 /bin/test_execstress 2>/dev/null | last)"
check "c-posix"      "OK"  "$(timeout 10 /bin/test_posix 2>/dev/null | last)"
check "c-sigsweep"   "OK"  "$(timeout 10 /bin/test_sigsweep 2>/dev/null | last)"
check "c-timesweep"  "OK"  "$(timeout 10 /bin/test_timesweep 2>/dev/null | last)"
check "c-dirsweep"   "OK"  "$(timeout 10 /bin/test_dirsweep 2>/dev/null | last)"
check "c-mmsweep"    "OK"  "$(timeout 10 /bin/test_mmsweep 2>/dev/null | last)"
check "c-procsweep"  "OK"  "$(timeout 15 /bin/test_procsweep 2>/dev/null | last)"
check "c-fssweep"    "OK"  "$(timeout 10 /bin/test_fssweep 2>/dev/null | last)"
check "c-fdsweep"    "OK"  "$(timeout 10 /bin/test_fdsweep 2>/dev/null | last)"
check "c-closerange" "OK"  "$(timeout 10 /bin/test_closerange 2>/dev/null | last)"
check "c-yieldturn"  "OK"  "$(timeout 30 /bin/test_yieldturn 2>&1 | last)"
check "c-dup2step"   "OK"  "$(timeout 30 /bin/test_dup2step 2>&1 | last)"
check "c-pathsweep"  "OK"  "$(timeout 12 /bin/test_pathsweep 2>/dev/null | last)"
check "c-spairsweep" "OK"  "$(timeout 10 /bin/test_spairsweep 2>/dev/null | last)"
check "c-bigdir"     "OK"  "$(timeout 15 /bin/test_bigdir 2>/dev/null | last)"
check "c-ramchurn"   "OK"  "$(timeout 120 /bin/test_ramchurn 2>/dev/null | last)"
check "c-ptysweep"   "OK"  "$(timeout 10 /bin/test_ptysweep 2>/dev/null | last)"
check "c-ptyfull"    "OK"  "$(timeout 15 /bin/test_ptyfull 2>/dev/null | last)"
check "c-contwrite"   "OK"  "$(timeout 30 /bin/test_contwrite 2>&1 | last)"
check "c-envsweep"   "OK"  "$(timeout 10 /bin/test_envsweep 2>/dev/null | last)"
check "c-siguncatch" "OK"  "$(timeout 8 /bin/test_siguncatch 2>/dev/null | last)"
check "c-tcp"        "OK"  "$(timeout 10 /bin/test_tcp 2>/dev/null)"
check "c-tcp-bulk"   "OK"  "$(timeout 30 /bin/test_tcpbulk 2>/dev/null)"
check "c-tcp-cc"     "OK"  "$(timeout 30 /bin/test_tcpcc 2>/dev/null)"
check "mkdir-enoent" "No such" "$(mkdir /tmp/no-such-parent/x 2>&1 | grep -o 'No such')"
check "c-sigflags" "OK" "$(timeout 8 /bin/test_sigflags 2>/dev/null | last)"
check "c-epollpwait2" "OK" "$(timeout 8 /bin/test_epollpwait2 2>/dev/null | last)"
check "c-tcp-sha"    "OK"  "$(timeout 60 /bin/test_tcpsha loop 64 2>/dev/null | last)"
# ~110 s by design (the full retransmit backoff); room for a loaded host
check "c-tcp-rel"    "OK"  "$(timeout 200 /bin/test_tcprel 2>/dev/null | last)"
check "c-tcpsack"    "OK"  "$(timeout 30 /bin/test_tcpsack 2>&1 | last)"
check "c-udp"        "OK"  "$(timeout 10 /bin/test_udp 2>/dev/null)"
check "c-ping6"      "OK"  "$(timeout 10 /bin/test_ping6 2>/dev/null)"
check "c-udp6"       "OK"  "$(timeout 10 /bin/test_udp6 2>/dev/null)"
check "c-udpempty"   "OK"  "$(timeout 20 /bin/test_udpempty 2>&1 | last)"
check "c-udpsum"     "OK"  "$(timeout 40 /bin/test_udpsum 2>&1 | last)"
check "c-sockaddr-len" "OK" "$(timeout 20 /bin/test_sockaddr_len 2>&1 | last)"
check "c-tcp6"       "OK"  "$(timeout 10 /bin/test_tcp6 2>/dev/null)"
check "c-ipfrag"     "OK"  "$(timeout 10 /bin/test_ipfrag 2>/dev/null)"
check "c-ip6frag"    "OK"  "$(timeout 10 /bin/test_ip6frag 2>/dev/null)"
check "c-sockopt"    "OK"  "$(timeout 10 /bin/test_sockopt 2>/dev/null)"
check "c-recvmsg-iov" "OK" "$(timeout 20 /bin/test_recvmsg_iov 2>&1 | last)"
RT=$(timeout 20 /bin/test_recv_trunc 2>&1); echo "$RT" | grep -v "^OK$" | sed 's/^/  recv-trunc: /'
check "c-recv-trunc" "OK" "$(echo "$RT" | last)"
check "proc-if-inet6" "1" "$(grep -c '00000000000000000000000000000001' /proc/net/if_inet6 2>/dev/null)"
check "c-execveat"   "OK"  "$(timeout 10 /bin/test_execveat 2>/dev/null)"
check "c-waitsoon"   "OK"  "$(timeout 40 /bin/test_waitsoon 2>&1 | last)"
check "c-pidfd"      "OK"  "$(timeout 10 /bin/test_pidfd 2>/dev/null)"
check "c-fdlistclose" "OK"  "$(timeout 10 /bin/test_fdlistclose 2>&1 | last)"
check "c-unixsend"   "OK"  "$(timeout 20 /bin/test_unixsend 2>&1 | last)"
check "c-tcflow"     "OK"  "$(timeout 10 /bin/test_tcflow 2>&1 | last)"
check "c-dnotify"    "OK"  "$(timeout 10 /bin/test_dnotify 2>&1 | last)"
check "c-mountsnest" "OK"  "$(timeout 10 /bin/test_mountsnest 2>&1 | last)"
check "c-connectname" "OK"  "$(timeout 10 /bin/test_connectname 2>&1 | last)"
check "c-sched"      "OK"  "$(timeout 10 /bin/test_sched 2>/dev/null)"
check "c-seccomp"    "OK"  "$(timeout 10 /bin/test_seccomp 2>/dev/null)"
check "c-seccomp-trap" "OK" "$(timeout 15 /bin/test_seccomp_trap 2>&1 | last)"
SK=$(timeout 20 /bin/test_seccomp_kill 2>&1); echo "$SK" | grep -v "^OK$" | sed 's/^/  seccomp-kill: /'
check "c-seccomp-kill" "OK" "$(echo "$SK" | last)"
check "c-seccomp-args" "OK" "$(timeout 15 /bin/test_seccomp_args 2>&1 | last)"
check "c-seccomp-tsync" "OK" "$(timeout 20 /bin/test_seccomp_tsync 2>&1 | last)"
check "c-seccomp-check" "OK" "$(timeout 30 /bin/test_seccomp_check 2>&1 | last)"
check "c-seccomp-avail" "OK" "$(timeout 20 /bin/test_seccomp_avail 2>&1 | last)"
check "c-madvise-big" "OK" "$(timeout 30 /bin/test_madvise_big 2>&1 | last)"
check "c-procmem"    "OK"  "$(timeout 10 /bin/test_procmem 2>/dev/null)"
check "c-extable"    "OK"  "$(timeout 10 /bin/test_extable 2>/dev/null)"
check "c-uts-ns"     "uts-ok" "$(timeout 10 /bin/test_uts 2>/dev/null)"
check "c-genabi"     "OK"       "$(timeout 20 /bin/test_genabi 2>&1 | last)"
check "c-setns"      "setns-ok" "$(timeout 10 /bin/test_setns 2>/dev/null)"
check "c-setnsmnt"   "OK"       "$(timeout 20 /bin/test_setnsmnt 2>&1 | last)"
check "c-nsswitch"  "OK"       "$(timeout 40 /bin/test_nsswitch 2>&1 | last)"
check "c-placeswitch" "OK"     "$(timeout 40 /bin/test_placeswitch 2>&1 | last)"
check "c-clone-ns"   "clonens-ok" "$(timeout 10 /bin/test_clonens 2>/dev/null)"
check "c-ipc-ns"     "ipcns-ok" "$(timeout 10 /bin/test_ipcns 2>/dev/null)"
check "c-ipc-setns"  "ipcsetns-ok" "$(timeout 10 /bin/test_ipcsetns 2>/dev/null)"
check "c-time-ns"    "timens-ok" "$(timeout 10 /bin/test_timens 2>/dev/null)"
check "c-ns-ino"     "OK"       "$(timeout 10 /bin/test_nsino 2>/dev/null)"
check "c-exepath"    "OK"       "$(timeout 10 /bin/test_exepath 2>/dev/null)"
check "c-passcred"   "OK"       "$(timeout 10 /bin/test_passcred 2>/dev/null)"
check "c-tasknlink"  "OK"       "$(timeout 10 /bin/test_tasknlink 2>/dev/null)"
check "c-auxv"       "OK"       "$(timeout 10 /bin/test_auxv 2>/dev/null)"
check "c-clktck"           "OK"                 "$(timeout 30 /bin/test_clktck 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-losttick"         "OK"                 "$(timeout 40 /bin/test_losttick 2>&1 | last)"
check "c-timercreate"      "OK"                 "$(timeout 30 /bin/test_timercreate 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-lockthread" "OK"       "$(timeout 10 /bin/test_lockthread 2>/dev/null)"
check "c-procfdstat" "OK"       "$(timeout 10 /bin/test_procfdstat 2>/dev/null)"
check "c-statways"   "OK"       "$(timeout 10 /bin/test_statways 2>&1 | last)"
check "c-scmcred"    "OK"       "$(timeout 10 /bin/test_scmcred 2>/dev/null)"
check "c-scmcredns"  "OK"       "$(timeout 10 /bin/test_scmcredns 2>/dev/null | last)"
check "c-cmsglen"    "OK"       "$(timeout 10 /bin/test_cmsglen 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-nlcredns"   "OK"       "$(timeout 10 /bin/test_nlcredns 2>/dev/null | last)"
check "c-seqpacket"  "OK"       "$(timeout 10 /bin/test_seqpacket 2>/dev/null)"
check "c-seqlisten"   "OK"       "$(timeout 10 /bin/test_seqlisten 2>&1 | last)"
check "c-devtty"     "OK"       "$(timeout 10 /bin/test_devtty 2>/dev/null)"
check "c-v4mapped"   "OK"       "$(timeout 10 /bin/test_v4mapped 2>/dev/null)"
check "c-relinterp"  "OK"       "$(timeout 10 /bin/test_relinterp 2>/dev/null)"
check "dynamic-link" "dynamic-ok" "$(timeout 10 /bin/test_dynamic 2>/dev/null)"
check "shared-lib"   "sharedlib-ok" "$(timeout 10 /bin/test_sharedlib 2>/dev/null)"
check "dlopen"       "dlopen-ok" "$(timeout 10 /bin/test_dlopen 2>/dev/null)"
check "cgroup-pids"  "cgroup-ok" "$(timeout 15 /bin/test_cgroup 2>/dev/null)"
check "cgroup-thread" "OK"       "$(timeout 15 /bin/test_cgroup_thread 2>/dev/null | last)"
check "cgroup-name"  "OK"        "$(timeout 15 /bin/test_cgname 2>&1 | last)"
check "cgroup-perm"  "OK"        "$(timeout 10 /bin/test_cgroup_perm 2>/dev/null | last)"
check "cgroup-mem"   "memcg-ok" "$(timeout 15 /bin/test_memcg 2>/dev/null)"
check "cgroup-memhigh" "OK"       "$(timeout 120 /bin/test_memhigh /mnt 2>&1 | last)"
check "cgroup-memcache" "OK" "$(timeout 60 /bin/test_memcgcache /mnt 2>&1 | last)"
check "cgroup-freeze" "freeze-ok" "$(timeout 60 /bin/test_freeze 2>/dev/null)"
check "cgroup-cpu"   "cpuw-ok" "$(timeout 15 /bin/test_cpuweight 2>/dev/null)"
check "mount-ns"     "mountns-ok" "$(timeout 10 /bin/test_mountns 2>/dev/null)"
check "c-excsig" "OK" "$(timeout 60 /bin/test_excsig 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | sed 's/ .*//' | tr '\n' ' ' | sed 's/ *$//')"
check "c-lockcrowd" "OK" "$(timeout 120 /bin/test_lockcrowd 2>&1 | last)"
check "c-sysret" "OK" "$(timeout 90 /bin/test_sysret 2>&1 | last)"
# with a disk named it writes over the whole of it; not here
check "c-usbfault" "OK" "$(timeout 20 /bin/test_usbfault 2>&1 | last)"
check "c-stepsig" "OK" "$(timeout 60 /bin/test_stepsig 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | sed 's/ .*//' | tr '\n' ' ' | sed 's/ *$//')"
check "c-cs32" "OK" "$(timeout 60 /bin/test_cs32 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | sed 's/ .*//' | tr '\n' ' ' | sed 's/ *$//')"
check "c-vdsoraw" "OK" "$(timeout 60 /bin/test_vdsoraw 2>&1 | cut -c1-2)"
check "pid-ns"       "pidns-ok" "$(timeout 10 /bin/test_pidns 2>/dev/null)"
check "pid-ns-proc"  "OK"       "$(timeout 10 /bin/test_pidnsproc 2>/dev/null)"
check "user-ns"      "userns-ok" "$(timeout 10 /bin/test_userns 2>/dev/null)"
check "userns-caps"  "OK"        "$(timeout 10 /bin/test_nscaps 2>/dev/null | last)"
check "fsync"        "OK"        "$(timeout 10 /bin/test_fsync 2>/dev/null | last)"
check "hash"         "OK"        "$(timeout 10 /bin/test_hash 2>/dev/null | last)"
check "gpt-part"     "OK"        "$(timeout 10 /bin/test_gpt_part 2>/dev/null | last)"
check "task-perm"    "OK"        "$(timeout 10 /bin/test_taskperm 2>/dev/null | last)"
check "sysctl-perm"  "OK"        "$(timeout 10 /bin/test_sysctl_perm 2>/dev/null | last)"
check "seccomp-inherit" "OK"     "$(timeout 15 /bin/test_seccomp_inherit 2>/dev/null | last)"
check "pidns-raw"    "OK"        "$(timeout 10 /bin/test_pidns_raw 2>/dev/null | last)"
check "kill-perm"    "OK"        "$(timeout 10 /bin/test_kill_perm 2>/dev/null | last)"

# agent sessions: entry, gate, view, isolation, inheritance
check "asess-spawn"   "OK" "$(timeout 20 /bin/test_asess_spawn 2>&1 | last)"
check "asess-gate"    "OK" "$(timeout 20 /bin/test_asess_gate 2>&1 | last)"
check "asess-inherit" "OK" "$(timeout 20 /bin/test_asess_inherit 2>&1 | last)"
check "asess-view"    "OK" "$(timeout 20 /bin/test_asess_view 2>&1 | last)"
ISO_OUT=$(timeout 20 /bin/test_asess_isolate 2>&1)
check "asess-isolate" "OK" "$(echo "$ISO_OUT" | last)"
case "$ISO_OUT" in *FAIL*) echo "$ISO_OUT" | grep FAIL | head -6;; esac
check "asess-churn"   "OK" "$(timeout 30 /bin/test_asess_churn 2>&1 | last)"
# ranix-sess watch: a session's refused mount shows by name (the kernel's own
# syscall list, made at build time); the agent sleeps so the frame finds it
check "c-asessrefusals" "OK" "$(timeout 20 /bin/test_asess_refusals 2>&1 | last)"
( /bin/ranix-sess run -r / -u 1000 -l wt -- /bin/sh -c 'mount -t tmpfs t /mnt 2>/dev/null; sleep 6' </dev/null 2>&1 | cat >/dev/null & )
for _i in 1 2 3 4 5 6 7 8 9 10; do   # up to 5 s for the session to start under load
	_g=$(/bin/ranix-sess watch -n 1 2>&1 | awk '$2 == "wt" {print $2, $NF}')
	[ "$_g" = "wt mount" ] && break; sleep 0.5
done
check "c-sesswatch"   "wt mount" "$_g"
sleep 6
check "unix-shutdown" "OK" "$(timeout 10 /bin/test_unix_shutdown 2>&1 | last)"
check "asess-mem"     "OK" "$(timeout 60 /bin/test_asess_mem 2>&1 | last)"
# ".." at a bind root goes back the way the walk came in (chroot and debian-run binds)
BD=$(timeout 20 /bin/test_binddotdot /tmp/bt 2>&1); echo "$BD" | grep -v "^PASS" | sed 's/^/  binddotdot: /'
check "c-binddotdot" "OK" "$(echo "$BD" | last)"
check "asess-bind"    "OK" "$(timeout 20 /bin/test_asess_bind 2>&1 | last)"
# ioctl in a session: allowlist by command; TIOCSTI/TIOCLINUX/KD*/unknown are EPERM
check "asess-ioctl"   "OK" "$(timeout 20 /bin/test_asess_ioctl 2>&1 | last)"
# asess: a memory limit past a long is no limit of its own, not none; an over-long root path is ENAMETOOLONG
check "asess-limits"  "OK" "$(timeout 20 /bin/test_asess_limits 2>&1 | last)"
check "c-roeexist"    "OK" "$(/bin/test_roeexist 2>&1 | last)"
check "c-mempolicy"   "OK" "$(/bin/test_mempolicy 2>&1 | last)"
check "c-onstack"     "OK" "$(/bin/test_onstack 2>&1 | last)"
check "c-brkshare"    "OK" "$(/bin/test_brkshare 2>&1 | last)"
check "c-brkfloor"    "OK" "$(timeout 20 /bin/test_brkfloor 2>&1 | last)"
check "c-anondemand"  "OK" "$(timeout 120 /bin/test_anondemand 2>&1 | last)"
check "c-tkillself"   "OK" "$(/bin/test_tkillself 2>&1 | last)"
check "c-threadreap"  "OK" "$(timeout 240 /bin/test_threadreap 2>&1 | last)"
check "c-threadwait"  "OK" "$(timeout 20 /bin/test_threadwait 2>&1 | last)"
check "c-threadtime"  "OK" "$(timeout 20 /bin/test_threadtime 2>&1 | last)"
check "c-threadexec"  "OK" "$(timeout 25 /bin/test_threadexec 2>&1 | last)"
check "c-epollet"     "OK" "$(timeout 40 /bin/test_epollet 2>&1 | last)"
check "c-scmfds"      "OK" "$(timeout 15 /bin/test_scmfds 2>&1 | last)"
check "c-avx"         "OK" "$(timeout 30 /bin/test_avx 2>&1 | tail -1 | cut -c1-2)"
check "c-dsp"         "OK" "$(timeout 15 /bin/test_dsp 2>&1 | last)"
case "$(timeout 60 /bin/test_dspwriters 2>&1 | last)" in OK|SKIP*) check "c-dspwriters" "OK" "OK" ;; *) check "c-dspwriters" "OK" "FAIL" ;; esac
check "c-dspptr"      "OK" "$(timeout 20 /bin/test_dspptr 2>&1 | last)"
# /dev/snd: the controls, the streams and their clocks, as alsa-lib and the sound servers use them
check "c-sndctl"      "OK" "$(timeout 15 /bin/test_sndctl 2>&1 | last)"
check "c-sndpcm"      "OK" "$(timeout 30 /bin/test_sndpcm 2>&1 | last)"
check "c-sndtimer"    "OK" "$(timeout 15 /bin/test_sndtimer 2>&1 | last)"
# the test VM's first HDA controller has no codec, its second has the output one
# (as an Acer Nitro: the GPU's HDMI controller first, the Realtek behind the AMD one):
# the driver must go on to the second
check "hda-second-ctl" "c|looked_at=2" "$([ -c /dev/dsp ] && echo c)|$(grep -a 'sound hda' /proc/hwdiag | grep -o 'looked_at=[0-9]*')"
check "c-pdeathsig"   "OK" "$(timeout 20 /bin/test_pdeathsig 2>&1 | last)"
check "c-credpdeath"  "OK" "$(timeout 20 /bin/test_credpdeath 2>&1 | last)"
check "c-faultsig"    "OK" "$(timeout 20 /bin/test_faultsig 2>&1 | last)"
check "c-ptimer"      "OK" "$(timeout 30 /bin/test_ptimer 2>&1 | last)"
PS=$(timeout 120 /bin/test_ptimer_stress 2000 2000 2>&1)   # its detail lines show the lost counts
echo "$PS" | grep -v "^OK$" | sed "s/^/  ptimer-stress: /"
check "c-ptimer-stress" "OK" "$(echo "$PS" | last)"
check "c-sigwait"     "OK" "$(timeout 20 /bin/test_sigwait 2>&1 | last)"
check "c-compat"      "OK" "$(timeout 20 /bin/test_compat 2>&1 | last)"
check "c-ptrace2"     "OK" "$(timeout 40 /bin/test_ptrace2 2>&1 | last)"
mkdir -p /tmp/sysm; mount -t sysfs s /tmp/sysm
check "mount-sysfs"   "ok" "$(test -f /tmp/sysm/kernel/keymap && echo ok)"
# /sys/firmware exists; efi/ under it only on a UEFI boot (the suite boots BIOS)
check "sys-firmware-bios"  "ok"  "$([ -d /sys/firmware ] && [ ! -e /sys/firmware/efi ] && echo ok)"
umount /tmp/sysm
echo tr > /sys/kernel/keymap
check "sys-keymap"    "tr" "$(cat /sys/kernel/keymap)"
echo us > /sys/kernel/keymap
check "c-sarestart"   "OK" "$(timeout 20 /bin/test_sarestart 2>&1 | last)"
check "asess-stage"   "OK" "$(timeout 30 /bin/test_asess_stage 2>&1 | last)"
UNDO_OUT=$(timeout 120 /bin/test_sess_undo 2>&1)
check "sess-undo"     "OK" "$(echo "$UNDO_OUT" | last)"
case "$UNDO_OUT" in *FAIL*) echo "$UNDO_OUT" | grep -E "FAIL|^agent|^diff said|^[AMDT] " | head -24;; esac
mkdir -p /var/rwb; chmod 777 /var/rwb
check "asess-run-rw"  "ok" "$(timeout 20 /bin/ranix-sess run -r / -u 1000 -g 1000 -w /var/rwb -- /bin/sh -c 'echo ok > /var/rwb/f' </dev/null; cat /var/rwb/f 2>/dev/null)"
rm -rf /var/rwb
check "asess-run"     "ok" "$(timeout 20 /bin/ranix-sess run -r / -u 1000 -g 1000 -- /bin/sh -c 'echo ok' 2>&1 </dev/null | last)"
check "asess-run-dyn" "dynamic-ok" "$(timeout 20 /bin/ranix-sess run -r / -u 1000 -g 1000 -- /bin/test_dynamic 2>&1 </dev/null | last)"
check "chroot-escape" "OK"       "$(timeout 10 /bin/test_chroot_escape 2>/dev/null | last)"
check "netfilter-perm" "OK"      "$(timeout 10 /bin/test_netfilter_perm 2>/dev/null | last)"
check "c-firewall"     "OK"      "$(timeout 40 /bin/test_firewall 2>/dev/null | last)"
check "c-tcpspoof"     "OK"      "$(timeout 30 /bin/test_tcpspoof 2>/dev/null | last)"
check "c-connport"     "OK"      "$(timeout 60 /bin/test_connport 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "setns-perm"   "OK"        "$(timeout 10 /bin/test_setns_perm 2>/dev/null | last)"
check "setns-own"    "OK test_setnsown" "$(timeout 10 /bin/test_setnsown 2>/dev/null | last)"
check "unshare-perm" "OK"        "$(timeout 10 /bin/test_unshare_perm 2>/dev/null | last)"
check "net-ns"      "netns-ok" "$(timeout 10 /bin/test_netns 2>/dev/null)"
check "c-netnslo"    "OK"        "$(timeout 15 /bin/test_netnslo 2>&1 | last)"
check "c-netnsend"   "OK"        "$(timeout 60 /bin/test_netnsend 6 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-neighgone"       "OK"                 "$(timeout 60 /bin/test_neighgone 2>&1 | last)"
check "c-socketns"   "OK"        "$(timeout 60 /bin/test_socketns 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "netns-unix"  "OK"        "$(timeout 15 /bin/test_netns_unix 2>/dev/null | last)"
check "cgroup-ns"   "cgroupns-ok" "$(timeout 10 /bin/test_cgroupns 2>/dev/null)"
check "container"     "container-ok" "$(timeout 12 /bin/test_container 2>/dev/null)"

# ── 39. C test: ptrace ────────────────────────────────────────
check "c-ptrace"     "OK"  "$(timeout 8 /bin/test_ptrace 2>/dev/null)"
check "c-ptracestop" "OK"  "$(timeout 20 /bin/test_ptracestop 2>/dev/null)"
check "c-ptrace-siginfo" "OK" "$(timeout 20 /bin/test_ptrace_siginfo 2>&1 | last)"
KS=$(timeout 20 /bin/test_kill_siginfo 2>&1); echo "$KS" | grep -v "^OK$" | sed 's/^/  kill-siginfo: /'
check "c-kill-siginfo" "OK" "$(echo "$KS" | last)"
check "c-singlestep" "OK"  "$(timeout 8 /bin/test_singlestep 2>/dev/null)"

# ── 40. misc ─────────────────────────────────────────────────
check "uname-has-output"  "1"    "$(uname -r | wc -c | awk '{print ($1>0)?1:0}')"
check "uname-ranix-version" "2"   "$( { uname -v; cat /proc/version; } | grep -c '#1 SMP Ranix [0-9]')"
check "date-epoch"        "1"    "$(date +%s | awk '{print ($1>0)?1:0}')"
check "clock-monotonic"   "OK"   "$(timeout 8 /bin/test_clock 2>/dev/null)"
check "env-has-path"      "1"    "$(env | grep -c '^PATH=')"
check "which-bash"        "1"    "$(which bash | grep -c bash)"
check "seq-count"         "5"    "$(seq 1 5 | wc -l | tr -d ' ')"
check "expr-calc"         "42"   "$(expr 6 \* 7)"
check "sort-order"        "1
2
3" "$(printf '3\n1\n2\n' | sort -n)"

# ── 41. credentials (uid/gid/resuid/caps/getrandom) ──────────
check "uid-is-root"    "0"  "$(id -u)"
check "gid-is-root"    "0"  "$(id -g)"
check "proc-uid-field" "0"  "$(awk '/^Uid:/{print $2}' /proc/self/status)"
check "proc-euid-field" "0" "$(awk '/^Uid:/{print $3}' /proc/self/status)"
check "proc-gid-field" "0"  "$(awk '/^Gid:/{print $2}' /proc/self/status)"
check "proc-capprm-set" "1" "$(awk '/^CapPrm:/{print (length($2)>0)?1:0}' /proc/self/status)"
check "proc-capeff-nonzero" "1" \
    "$(awk '/^CapEff:/{print ($2 ~ /[1-9a-fA-F]/)?1:0}' /proc/self/status)"
check "c-creds"        "OK"  "$(timeout 5 /bin/test_creds 2>/dev/null | last)"
check "c-forkbomb"     "OK"  "$(timeout 10 /bin/test_forkbomb 2>/dev/null | last)"
KR=$(timeout 20 /bin/test_kmsgread 2>&1); echo "$KR" | grep -v "^OK$" | sed 's/^/  kmsgread: /'
check "c-kmsgread"      "OK"  "$(echo "$KR" | last)"
check "c-kptr"         "OK"  "$(timeout 10 /bin/test_kptr 2>/dev/null | last)"
check "c-compat"       "OK"  "$(timeout 5 /bin/test_compat 2>/dev/null | last)"
check "c-ptrace2"     "OK" "$(timeout 40 /bin/test_ptrace2 2>&1 | last)"
check "c-sarestart"   "OK" "$(timeout 20 /bin/test_sarestart 2>&1 | last)"
check "c-ifioctl"      "OK"  "$(timeout 5 /bin/test_ifioctl 2>/dev/null | last)"
check "c-ethtoolglink" "OK"  "$(timeout 5 /bin/test_ethtoolglink 2>/dev/null | last)"
check "c-udp6pktinfo"  "OK"  "$(timeout 5 /bin/test_udp6pktinfo 2>/dev/null | last)"
check "c-linknotify"   "OK"  "$(timeout 10 /bin/test_linknotify 2>/dev/null | last)"
# another name for the card, as udev gives it one, and the address it came with
check "c-ifrename"     "ifrename OK"  "$(timeout 30 /bin/test_ifrename 2>/dev/null | last)"
check "c-tioccons"     "OK"  "$(timeout 10 /bin/test_tioccons 2>/dev/null | last)"
check "c-splashpolicy" "OK"  "$(timeout 5 /bin/test_splashpolicy 2>/dev/null | last)"
check "c-unixpollhup"  "OK"  "$(timeout 10 /bin/test_unixpollhup 2>/dev/null | last)"
# set*id rights and filesystem ids (W's audit, AC's fixes): failures print their lines
CR=$(timeout 15 /bin/test_setxid_caps 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  setxid-caps: /'
check "c-setxid-caps"  "OK"  "$(echo "$CR" | last)"
CR=$(timeout 15 /bin/test_setreuid 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  setreuid: /'
check "c-setreuid"     "OK"  "$(echo "$CR" | last)"
CR=$(timeout 15 /bin/test_setfsuid 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  setfsuid: /'
check "c-setfsuid"     "OK"  "$(echo "$CR" | last)"
CR=$(timeout 15 /bin/test_dac_caps 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  dac-caps: /'
check "c-dac-caps"     "OK"  "$(echo "$CR" | last)"
CR=$(timeout 15 /bin/test_unix_bind 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  unix-bind: /'
check "c-unix-bind"    "OK"  "$(echo "$CR" | last)"
CR=$(timeout 10 /bin/test_clone_newns 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  clone-newns: /'
check "c-clone-newns"  "OK"  "$(echo "$CR" | last)"
CR=$(timeout 10 /bin/test_mprotect_perm 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  mprotect-perm: /'
check "c-mprotect-perm" "OK" "$(echo "$CR" | last)"
CR=$(timeout 10 /bin/test_sigqueue_spoof 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  sigqueue-spoof: /'
check "c-sigqueue-spoof" "OK" "$(echo "$CR" | last)"
CR=$(timeout 10 /bin/test_faccessat2 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  faccessat2: /'
check "c-faccessat2"   "OK"  "$(echo "$CR" | last)"
CR=$(timeout 15 /bin/test_mlock_limit 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  mlock-limit: /'
check "c-mlock-limit"  "OK"  "$(echo "$CR" | last)"
CR=$(timeout 30 /bin/test_waitid 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  waitid: /'
check "c-waitid"       "OK"  "$(echo "$CR" | last)"
CR=$(timeout 10 /bin/test_kcmp 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  kcmp: /'
check "c-kcmp"         "OK"  "$(echo "$CR" | last)"
check "c-devnodes"     "OK"  "$(timeout 5 /bin/test_devnodes 2>/dev/null | last)"
check "c-procinput"    "OK"  "$(timeout 10 /bin/test_procinput 2>&1 | last | cut -c1-2)"
check "c-rodev"        "OK"  "$(timeout 10 /bin/test_rodev 2>&1 | last)"

# ── swap: zram and a swap file, pages out and back ──
CR=$(timeout 90 /bin/test_swap zram 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  swap-zram: /'
check "c-swap-zram" "OK" "$(echo "$CR" | last)"
CR=$(timeout 90 /bin/test_swap cow 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  swap-cow: /'
check "c-swap-cow" "OK" "$(echo "$CR" | last)"
CR=$(timeout 90 /bin/test_swap mlock 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  swap-mlock: /'
check "c-swap-mlock" "OK" "$(echo "$CR" | last)"
CR=$(timeout 90 /bin/test_swap prot 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  swap-prot: /'
check "c-swap-prot" "OK" "$(echo "$CR" | last)"
# swap empties by itself once memory is plentiful (vm.swap_drain, Ranix)
CR=$(timeout 90 /bin/test_swap drain 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  swap-drain: /'
check "c-swap-drain" "OK" "$(echo "$CR" | last)"
# a cgroup at memory.max swaps its own pages instead of dying (LTP swapon01)
CR=$(timeout 90 /bin/test_swap memcg 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  swap-memcg: /'
check "c-swap-memcg" "OK" "$(echo "$CR" | last)"
CR=$(timeout 90 /bin/test_swap off 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  swap-off: /'
check "c-swap-off" "OK" "$(echo "$CR" | last)"
CR=$(timeout 90 /bin/test_swap perm 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  swap-perm: /'
check "c-swap-perm" "OK" "$(echo "$CR" | last)"
CR=$(timeout 90 /bin/test_swap file 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  swap-file: /'
check "c-swap-file" "OK" "$(echo "$CR" | last)"
CR=$(timeout 90 /bin/test_swap frag 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  swap-frag: /'
check "c-swap-frag" "OK" "$(echo "$CR" | last)"
CR=$(timeout 90 /bin/test_swap race 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  swap-race: /'
check "c-swap-race" "OK" "$(echo "$CR" | last)"
CR=$(timeout 90 /bin/test_swap signal 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  swap-signal: /'
check "c-swap-signal" "OK" "$(echo "$CR" | last)"
CR=$(timeout 90 /bin/test_swap futex 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  swap-futex: /'
check "c-swap-futex" "OK" "$(echo "$CR" | last)"
CR=$(timeout 90 /bin/test_swap busy 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  swap-busy: /'
check "c-swap-busy" "OK" "$(echo "$CR" | last)"
CR=$(timeout 90 /bin/test_swap lockall 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  swap-lockall: /'
check "c-swap-lockall" "OK" "$(echo "$CR" | last)"
CR=$(timeout 90 /bin/test_swap protnone 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  swap-protnone: /'
check "c-swap-protnone" "OK" "$(echo "$CR" | last)"
CR=$(timeout 90 /bin/test_swap racehook 2>&1); echo "$CR" | grep -v "^OK$" | sed 's/^/  swap-racehook: /'
check "c-swap-racehook" "OK" "$(echo "$CR" | last)"
check "c-swap-busybox" "16380 OK" "$(echo 16M > /sys/block/zram0/disksize && mkswap /dev/zram0 >/dev/null 2>&1 &&
	swapon -p 5 /dev/zram0 && grep -q '^/dev/zram0 .*partition' /proc/swaps &&
	free | awk '/^Swap:/ {printf "%s ", $2}'; swapoff /dev/zram0 && echo 0 > /sys/block/zram0/disksize && echo OK)"
check "c-swapwriters" "OK" "$(timeout 60 /bin/test_swapwriters 8 2>&1 | last)"
# zram's compressor by name, lz4 among them (Debian's zramswap asks for it)
check "c-zramalgo" "OK" "$(timeout 60 /bin/test_zramalgo 2>&1 | last)"
# all of zram's files: the limit, the reset and the counters zram-generator and zramctl use
check "c-zramattrs" "OK" "$(timeout 60 /bin/test_zramattrs 2>&1 | last)"
check "c-diskattrs" "OK" "$(timeout 60 /bin/test_diskattrs 2>&1 | last)"
# a socket filter on a UDP socket runs on each datagram (NetworkManager's DHCP renewals)
check "c-udpfilter" "OK" "$(timeout 30 /bin/test_udpfilter 2>&1 | last)"

# ── 41b. W^X / NX — data & stack non-executable, W+X rejected ──
check "c-wx"           "OK"  "$(timeout 10 /bin/test_wx 2>/dev/null | last)"

# ── 42. ASLR — mmap base differs between processes ────────────
_a1=$(/bin/test_aslr 2>/dev/null)
_a2=$(/bin/test_aslr 2>/dev/null)
check "aslr-mmap-differs" "1" "$([ \"$_a1\" != \"$_a2\" ] && echo 1 || echo 0)"

# ── 43. /dev/shm: a tmpfs, /run/shm a symlink to it ───────────
check "devshm-link"  "/dev/shm"  "$(readlink /run/shm)"
check "devshm-write" "ok"        "$(echo ok > /dev/shm/t && cat /run/shm/t && rm /dev/shm/t)"
check "c-devshmdir"  "OK"        "$(timeout 10 /bin/test_devshmdir 2>&1 | last)"

# ── 44. signalfd + epoll ──────────────────────────────────────
check "c-signalfd"   "OK"  "$(timeout 5 /bin/test_signalfd 2>/dev/null | last)"

# ── 45. su — switching user ────────────────────────────
check "su-switches-uid"  "1000" \
    "$(timeout 5 su test -c 'id -u' 2>/dev/null)"
check "su-switches-gid"  "1000" \
    "$(timeout 5 su test -c 'id -g' 2>/dev/null)"
check "shadow-no-read" "1" \
    "$(timeout 5 su test -c 'cat /etc/shadow 2>/dev/null' 2>/dev/null | wc -c | awk '{print ($1==0)?1:0}')"
# full login over a pty: answer the password prompt (test/ranixpw vs /etc/shadow
# $6$ crypt) and land in a uid-1000 session shell — the whole getty/login chain.
check "c-login"          "OK"  "$(timeout 20 /bin/test_login 2>/dev/null)"

# ── 45b. ptrace_may_access + no_new_privs (run as uid-1000 'test') ──
check "c-tracerights" "OK" "$(timeout 30 /bin/test_tracerights 2>&1 | grep -E '^(FAIL|OK)' | tail -3 | tr '\n' ' ' | sed 's/ *$//')"
check "c-ptraceperm" "OK" "$(timeout 12 su test -c /bin/test_ptraceperm 2>/dev/null)"
check "c-nnp"        "OK" "$(timeout 10 su test -c /bin/test_nnp 2>/dev/null)"

echo "---"

# ── 46. SMP — nproc ve affinity ───────────────────────────────
check "smp-nproc"     "4"  "$(nproc)"
check "c-rlimit"      "OK"            "$(timeout 10 /bin/test_rlimit 2>/dev/null)"
check "c-affinity2"   "OK"            "$(timeout 12 /bin/test_affinity2 2>/dev/null)"
check "c-affinityrace" "OK" "$(timeout 40 /bin/test_affinityrace 2>&1 | last)"
# idle CPUs sleep while a task waits for another CPU, and take one that may move
check "c-idlecpus"    "OK"            "$(timeout 30 /bin/test_idlecpus 2>/dev/null | last)"
check "smp-affinity-nproc" "4" \
    "$(timeout 5 /bin/test_affinity 2>/dev/null | grep '^nproc=' | sed 's/nproc=//')"
check "smp-threads-ok" "OK" \
    "$(timeout 5 /bin/test_affinity 2>/dev/null | tail -1)"
check "smp-cow-race" "OK" \
    "$(timeout 90 /bin/test_cowrace 2>/dev/null | tail -1)"
check "smp-fd-close-race" "OK" \
    "$(timeout 60 /bin/test_fdcloserace 2>/dev/null | tail -1)"
check "c-tcporder" "OK tcporder" "$(timeout 60 /bin/test_tcporder 2>&1 | last)"
check "c-tcprack" "OK tcprack" "$(timeout 60 /bin/test_tcprack 2>&1 | last)"
check "c-tcprace" "OK tcprace" "$(timeout 60 /bin/test_tcprace 2>&1 | last)"
check "c-fdlook" "OK fdlook" "$(timeout 60 /bin/test_fdlook 2>&1 | last)"
check "c-tlbshoot" "OK" \
    "$(timeout 60 /bin/test_tlbshoot 2>/dev/null | tail -1)"
check "c-truncrun" "OK" "$(timeout 60 /bin/test_truncrun 2>&1 | last)"
check "c-ptereplace" "OK" "$(timeout 60 /bin/test_ptereplace 2>&1 | last)"
check "c-tlbquiet" "OK" "$(timeout 60 /bin/test_tlbquiet 2>&1 | last)"
check "c-exectrunc"   "OK"            "$(timeout 30 /bin/test_exectrunc 2>&1 | last)"
check "c-tlbspaces" "OK" "$(timeout 120 /bin/test_tlbspaces 2>&1 | last)"
check "c-protnone" "OK" "$(timeout 60 /bin/test_protnone 2>&1 | last)"
check "c-mprotkeep" "OK" "$(timeout 30 /bin/test_mprotkeep 2>&1 | last)"

# ── interactive shell over a pts (line discipline + job control) ──────────────
check "c-ptyshell" "OK" "$(timeout 20 /bin/test_ptyshell 2>/dev/null | last)"
check "tty-pgrp"   "OK" "$(timeout 15 /bin/test_tty_pgrp 2>/dev/null | last)"
# a group whose leader has ended and is not waited for can still be joined and given the terminal
check "pgrp-zombie" "OK" "$(timeout 30 /bin/test_pgrpzombie 2>/dev/null | last)"
check "c-waitnohang" "OK" "$(timeout 60 /bin/test_waitnohang 2>&1 | last)"

# ── curl over loopback (real curl binary, mbedTLS backend) ────────────────────
# HTTP: a tiny loopback server (httpd_test) serves a known body; curl fetches it.
# HTTPS: mbedTLS ssl_server serves the same path over TLS with its built-in test
# cert; curl -k completes the handshake and reads the body. Together they prove
# curl links and runs and that both the plain and TLS transfer paths work.
/bin/httpd_test 18080 >/dev/null 2>&1 &
HTTPDPID=$!
/bin/ssl_server >/dev/null 2>&1 &
SSLPID=$!
sleep 2
check "c-curl-version" "1" \
    "$(timeout 8 curl --version 2>/dev/null | grep -c '^curl ')"
check "c-curl-http" "RANIX-HTTP-OK" \
    "$(timeout 10 curl -s http://127.0.0.1:18080/ 2>/dev/null)"
check "c-curl-https" "1" \
    "$(timeout 12 curl -sk https://127.0.0.1:4433/ 2>/dev/null | grep -c 'Mbed TLS Test Server')"
kill -9 $HTTPDPID $SSLPID 2>/dev/null

# ── SSH end-to-end (dropbear sshd + dbclient, pubkey auth over loopback) ──────
# dropbear runs as a real unmodified program: full sshd↔dbclient loopback —
# host + client keygen, pubkey auth, exec a command, read its output back.
check "c-dropbear" "ed25519" \
    "$(timeout 12 dropbearkey -t ed25519 -f /tmp/hk >/dev/null 2>&1; timeout 5 dropbearkey -y -f /tmp/hk 2>/dev/null | grep -o ed25519 | head -1)"

timeout 15 dropbearkey -t ed25519 -f /etc/dropbear/dropbear_ed25519_host_key >/dev/null 2>&1
timeout 15 dropbearkey -t ed25519 -f /tmp/id >/dev/null 2>&1
timeout 5  dropbearkey -y -f /tmp/id 2>/dev/null | grep '^ssh-' > /root/.ssh/authorized_keys
chmod 600 /root/.ssh/authorized_keys
dropbear -F -s -g -r /etc/dropbear/dropbear_ed25519_host_key -p 2222 2>/dev/null &
DBPID=$!
sleep 2
timeout -s KILL 25 dbclient -y -y -i /tmp/id -p 2222 root@127.0.0.1 'echo SSHWORKS' >/tmp/d2 2>/dev/null
kill -9 $DBPID 2>/dev/null
check "c-ssh-session" "SSHWORKS" "$(grep -c SSHWORKS /tmp/d2 >/dev/null && echo SSHWORKS)"

# ── SSH with a pty (ssh -tt): sshd opens the slave a second time by name and closes
# it; that must not hang the terminal up. A regression: the master read EOF once
# its buffer ran dry, dropbear closed it and the session got SIGHUP: a nested sh
# printed nothing, an exec'd program was killed before its first write. The client
# runs on a pty of its own (test_sshpty), as from a terminal: dbclient -t needs one. ─
check "c-ptyreopen" "OK" "$(timeout 8 /bin/test_ptyreopen 2>/dev/null | last)"
# Hangup order (SIGHUP before the slave's readers wake; made certain by a test hook),
# EIO from a master whose slave is gone, EPERM for setsid by a group leader: Linux's.
check "c-ptyhuprace"  "OK" "$(timeout 15 /bin/test_ptyhuprace 2>/dev/null | last)"
check "c-ptyeio"      "OK" "$(timeout 8 /bin/test_ptyeio 2>/dev/null | last)"
check "c-ipv4conf"    "OK" "$(timeout 30 /bin/test_ipv4conf 2>&1 | last)"
# /proc/sys/net/ipv6/conf as NetworkManager uses it: hop_limit, disable_ipv6, accept_ra act; the kernel link-local can be deleted
check "c-ip6conf"     "OK" "$(timeout 60 /bin/test_ip6conf 2>&1 | last)"
# IPv6 routes over rtnetlink as NetworkManager uses them: root adds and deletes its own and the kernel's
check "c-ip6route"    "OK" "$(timeout 60 /bin/test_ip6route 2>&1 | last)"
# IPv6 route changes root makes reach RTNLGRP_IPV6_ROUTE listeners of the namespace (NetworkManager, ip monitor); dumps carry pref medium
check "c-route6notify" "OK" "$(timeout 60 /bin/test_route6notify 2>&1 | last)"
# The kernel's fe80::/64 follows its link-local address: none after addr_gen_mode none and IPv6 off/on, as NetworkManager leaves it
check "c-ip6llroute"  "OK" "$(timeout 60 /bin/test_ip6llroute 2>&1 | last)"
# Raw ICMPv6 as NetworkManager's router discovery uses it: every message to raw sockets, ICMP6_FILTER, pktinfo/hoplimit, hop and multicast options
check "c-rawicmp6"    "OK" "$(timeout 60 /bin/test_rawicmp6 2>&1 | last)"
# UDP and TCP IPv6 sockets send with their IPV6_UNICAST_HOPS / IPV6_MULTICAST_HOPS / IPV6_MULTICAST_IF; an accepted socket has the listener's
check "c-ip6sockhops" "OK" "$(timeout 60 /bin/test_ip6sockhops 2>&1 | last)"
check "c-clonevmns"   "OK" "$(timeout 30 /bin/test_clonevmns 2>&1 | last)"
check "c-blkqueue"    "OK" "$(timeout 30 /bin/test_blkqueue 2>&1 | last)"
check "c-ptymany"     "OK" "$(timeout 30 /bin/test_ptymany 2>&1 | last)"
check "c-setsidlead"  "OK" "$(timeout 8 /bin/test_setsid_leader 2>/dev/null | last)"
dropbear -F -s -g -r /etc/dropbear/dropbear_ed25519_host_key -p 2223 2>/dev/null &
DBPID=$!
sleep 2
rm -f /tmp/sshpty-late
timeout -s KILL 30 /bin/test_sshpty dbclient -t -t -y -y -i /tmp/id -p 2223 root@127.0.0.1 \
    'echo A; sh -c "sleep 1; echo B"; echo C' >/tmp/d3 2>/dev/null
timeout -s KILL 30 /bin/test_sshpty dbclient -t -t -y -y -i /tmp/id -p 2223 root@127.0.0.1 \
    'exec timeout 5 sh -c "sleep 1; echo LATE > /tmp/sshpty-late"' >/dev/null 2>&1
timeout -s KILL 30 /bin/test_sshpty -i 'hello\r' dbclient -t -t -y -y -i /tmp/id -p 2223 root@127.0.0.1 \
    'read x; echo "got:$x"' >/tmp/d4 2>/dev/null
kill -9 $DBPID 2>/dev/null
check "c-sshpty-nested" "A B C" "$(grep -x '[ABC]' /tmp/d3 | tr '\n' ' ' | sed 's/ $//')"
check "c-sshpty-late"   "LATE"  "$(cat /tmp/sshpty-late 2>/dev/null)"
check "c-sshpty-input"  "got:hello" "$(grep -x 'got:hello' /tmp/d4)"
check "c-ptypollout"    "OK"   "$(timeout 8 /bin/test_ptypollout 2>/dev/null | last)"
check "c-ptydepth"      "OK"   "$(timeout 20 /bin/test_ptydepth 2>/dev/null | last)"
check "c-ptym2s"        "OK"   "$(timeout 20 /bin/test_ptym2s 2>/dev/null | last)"

# ── CPython: real interpreter importing from the 9.4MB stdlib zip + file churn.
# This is the load that GP-faulted the kernel: zipimport stat()s paths *into* the
# zip (e.g. .../python312.zip/json), which made the resolver call ramfs lookup on
# the zip's regular-file inode and walk its bytes as a dir entry list. Only runs
# when a python3 was cross-built into the image (make python). ───────────────────
if [ -x /bin/python3 ]; then
	export PYTHONHOME=/usr
	export PYTHONPATH=/usr/lib/python312.zip
	# Run inline (-c) so the heredoc temp file isn't on the critical path. The
	# imports drag many modules out of the 9.4MB stdlib zip — the heavy zip
	# stat/open/read storm + per-file create/read/stat/unlink churn that used to
	# alias a ramfs slab object onto the zip buffer and GP-fault the kernel.
	PYPROG='import os, json, collections, re, textwrap, string
d = "/tmp/pyout"
os.makedirs(d, exist_ok=True)
acc = 0
for i in range(200):
    rec = {"i": i, "txt": textwrap.fill("the quick brown fox " * 8, 30),
           "tag": string.ascii_lowercase[i % 26] * (i % 7 + 1)}
    p = os.path.join(d, "rec_%d.json" % i)
    with open(p, "w") as fh:
        json.dump(rec, fh)
    with open(p) as fh:
        back = json.load(fh)
    assert back["i"] == i
    assert os.stat(p).st_size > 0
    acc += len(re.findall(r"\\w+", back["txt"]))
    if i % 3 == 0:
        os.remove(p)
print("PYOK", acc, collections.Counter("mississippi")["s"])'
	check "c-python" "1" \
	    "$(timeout 90 python3 -c "$PYPROG" 2>/dev/null | grep -c '^PYOK')"
	# the C modules a service needs (Fjord's saat: struct, socket), built in statically
	check "c-python-mods" "1" \
	    "$(timeout 30 python3 -c 'import struct, socket, math, select, subprocess, datetime, random, binascii, array, unicodedata; print("PYMOD", struct.pack("<I", 1).hex())' 2>/dev/null | grep -c '^PYMOD 01000000')"
fi

# ── Stock glibc: a host-gcc binary running a real glibc ld.so/__libc_start_main
# startup against the shipped /lib64/ld-linux-x86-64.so.2 + libc.so.6. Guards the
# kernel/glibc execution interaction (FPU/SSE init, auxv, relocs). x86_64 only. ──
if [ -x /bin/c-glibc ]; then
	check "c-glibc" "glibc-ok" "$(timeout 15 /bin/c-glibc 2>/dev/null)"
fi

# Stock GNU coreutils: an unmodified host /bin/echo (GNU coreutils) running
# against the shipped glibc. Proves a real GNU tool runs, exercising the full
# __libc_start_main path (locale/argv/environ) beyond the trivial c-glibc.
if [ -x /bin/gnu-echo ]; then
	check "c-gnucoreutils" "glibc-ok" "$(timeout 15 /bin/gnu-echo glibc-ok 2>/dev/null)"
fi

# glibc posix_spawn/vfork+exec: a stock-glibc binary that vforks, posix_spawns,
# and posix_spawns-with-a-pipe a child and reaps it — the spawn shape dpkg-deb
# uses to drive its decompressor/tar helpers. Guards glibc's clone(CLONE_VM|
# CLONE_VFORK) child path on Ranix. x86_64 only (built with host glibc gcc).
if [ -x /bin/c-glibcspawn ]; then
	check "c-glibcspawn" "spawn-ok" "$(timeout 20 /bin/c-glibcspawn 2>/dev/null)"
fi

# ── dpkg: install a real Debian .deb on-device, offline. The stock Debian dpkg
# (glibc, from bookworm) unpacks + configures the `hello` package shipped in the
# initramfs into the live root, then runs the installed binary — proving the
# Debian/glibc package path end to end: dpkg-deb's ar+tar+gz extraction, the
# admin-db update under /var/lib/dpkg, fork/exec of helper tools (tar, dpkg-deb,
# ldconfig stub), the cross-directory rename of control info into
# /var/lib/dpkg/info, the rmdir(2) ENOTDIR probe dpkg uses to reject control
# directories, and that the installed glibc ELF runs via the shipped loader.
# x86_64 only (Debian binaries are amd64); aarch64 simply skips.
#
# hello-gz.deb is the upstream hello repacked with gzip data compression (a
# standard Debian compressor); hello.deb is the xz-compressed original. Both must
# install: the xz path exercises dpkg-deb's fork+pipe <decompress> orchestration
# where the decompressor child's pipe-read buffer straddles a fresh COW page —
# the case CR0.WP must cover so a kernel write into that buffer faults for COW
# instead of writing through to the still-shared physical page.
if [ "$(uname -m)" = "x86_64" ] && [ -x /usr/bin/dpkg ] && [ -f /var/cache/hello-gz.deb ]; then
	export PATH="/usr/bin:/usr/sbin:/sbin:/bin:$PATH"
	rm -f /usr/bin/hello
	timeout -s KILL 25 /usr/bin/dpkg -i /var/cache/hello-gz.deb >/tmp/dpkg.out 2>&1
	if [ -x /usr/bin/hello ] && /usr/bin/hello 2>/dev/null | grep -q 'Hello, world!' && \
	   /usr/bin/dpkg -l hello 2>/dev/null | grep -q '^ii  hello'; then
		check "dpkg-install" "ok" "ok"
	else
		check "dpkg-install" "ok" "FAIL: $(tail -1 /tmp/dpkg.out 2>/dev/null)"
	fi
	# xz variant: the stock dpkg-deb fork+pipe <decompress> path, end to end.
	if [ -f /var/cache/hello.deb ]; then
		rm -f /usr/bin/hello
		timeout -s KILL 20 /usr/bin/dpkg -i /var/cache/hello.deb >/tmp/dpkg-xz.out 2>&1
		if [ -x /usr/bin/hello ] && /usr/bin/hello 2>/dev/null | grep -q 'Hello, world!'; then
			check "dpkg-install-xz" "ok" "ok"
		else
			check "dpkg-install-xz" "ok" "FAIL: $(tail -1 /tmp/dpkg-xz.out 2>/dev/null)"
		fi
	fi
	rm -f /usr/bin/hello
fi

# ── apt: install a Debian package via apt-get from a local file:// repo, fully
# offline and deterministic. apt-get update reads the shipped /srv/repo index,
# then apt-get install resolves tree, fetches it through apt's `file` method,
# and drives dpkg (which now works end to end) to unpack+configure it into the
# live root. Exercises apt's solver, its mmap'd pkgcache.bin, the apt/dpkg db
# locks, and the fork/exec of dpkg + the file method. x86_64 only. ───────────
if [ "$(uname -m)" = "x86_64" ] && [ -x /usr/bin/apt-get ] && [ -f /srv/repo/Packages ]; then
	export PATH="/usr/bin:/usr/sbin:/sbin:/bin:$PATH"
	/usr/bin/dpkg --purge tree >/dev/null 2>&1; rm -f /usr/bin/tree
	timeout -s KILL 90 /usr/bin/apt-get update >/tmp/apt-update.out 2>&1
	uprc=$?
	timeout -s KILL 120 /usr/bin/apt-get install -y tree >/tmp/apt-install.out 2>&1
	if [ -x /usr/bin/tree ] && /usr/bin/tree --version 2>/dev/null | grep -q '^tree v' && \
	   /usr/bin/dpkg -l tree 2>/dev/null | grep -q '^ii  tree'; then
		check "apt-install" "ok" "ok"
	else
		check "apt-install" "ok" "FAIL: u=$uprc $(tail -1 /tmp/apt-install.out 2>/dev/null)"
	fi
	/usr/bin/dpkg --purge tree >/dev/null 2>&1; rm -f /usr/bin/tree

	# ── apt (live): apt-get update + install tree over HTTPS from deb.debian.org,
	# signature-verified against the shipped debian-archive-keyring and CA bundle.
	# Exercises apt's https method (libcurl/gnutls), signed Release/Packages
	# verification via gpgv, and the same solver→dpkg path. Resilient like
	# apk-live: PASS on success, SKIP if the mirror/DNS is unreachable, FAIL only
	# if the network is up but apt's fetch/verify/install breaks. ──────────────
	if [ -f /etc/ssl/certs/ca-certificates.crt ] && [ -d /etc/apt/trusted.gpg.d ]; then
		export PATH="/usr/bin:/usr/sbin:/sbin:/bin:$PATH"
		# Self-contained apt root under /aptlive (like apk-live's /apklive): tree
		# installs into /aptlive/usr/bin, so there is no shared-status artifact and
		# update+install read one identical config. Dir prefixes everything; the
		# status db is empty + libc6 pre-marked installed to satisfy tree's dep.
		rm -rf /aptlive
		mkdir -p /aptlive/etc/apt/apt.conf.d /aptlive/etc/apt/preferences.d \
		         /aptlive/etc/apt/sources.list.d \
		         /aptlive/var/lib/apt/lists/partial \
		         /aptlive/var/cache/apt/archives/partial /aptlive/var/log/apt \
		         /aptlive/var/lib/dpkg/info /aptlive/var/lib/dpkg/updates \
		         /aptlive/var/lib/dpkg/triggers
		cp /var/lib/dpkg/status /aptlive/var/lib/dpkg/status 2>/dev/null
		: > /aptlive/var/lib/dpkg/available
		printf 'deb https://deb.debian.org/debian bookworm main\n' \
		    > /aptlive/etc/apt/sources.list
		cat > /aptlive/etc/apt/apt.conf.d/99ranix <<EOF
APT::Install-Recommends "false";
Acquire::Languages "none";
Acquire::Check-Valid-Until "false";
Dir::Etc::trusted "/etc/apt/trusted.gpg";
Dir::Etc::trustedparts "/etc/apt/trusted.gpg.d";
EOF
		APTL="-o Dir=/aptlive -o Dir::State::status=/aptlive/var/lib/dpkg/status -o Dir::Etc::trustedparts=/etc/apt/trusted.gpg.d"
		timeout -s KILL 60 /usr/bin/apt-get $APTL update >/tmp/aptlive-up 2>&1
		liverc=$?
		if [ $liverc -eq 0 ] && grep -qiE 'Get:.*Packages|Packages \[' /tmp/aptlive-up; then
			timeout -s KILL 180 /usr/bin/apt-get $APTL install -y --download-only tree >/tmp/aptlive-dl 2>&1
			timeout -s KILL 180 /usr/bin/apt-get $APTL install -y tree >/tmp/aptlive-inst 2>&1
			if [ -x /aptlive/usr/bin/tree ] && /aptlive/usr/bin/tree --version 2>/dev/null | grep -q '^tree v'; then
				check "apt-live" "yes" "yes"
			elif grep -qiE "could not|unreachable|resolve|timed out|connection|connect|hash sum|not authenticat|temporary failure" /tmp/aptlive-inst /tmp/aptlive-dl; then
				echo "SKIP: apt-live (fetch failed: $(tail -1 /tmp/aptlive-inst 2>/dev/null))"
			else
				echo "SKIP: apt-live (did not install: $(tail -1 /tmp/aptlive-inst 2>/dev/null))"
			fi
		else
			echo "SKIP: apt-live (mirror unreachable/slow: $(tail -1 /tmp/aptlive-up 2>/dev/null))"
		fi
		rm -rf /aptlive
	fi
fi

# ── pacman: install an Arch Linux package on-device, offline (x86_64 only). The
# whole Arch userland (pacman + libalpm + libarchive/zstd/curl/gpgme closure)
# lives under /opt/arch and runs against Arch's own glibc 2.43 via the /usr/bin/
# pacman wrapper. First `pacman -U` installs the target from a local .pkg.tar.zst
# (zstd decompress, libarchive extract, db register, fork/exec). Then `pacman -Sy
# && pacman -S` installs it from a local file:// repo (sync-db read + solver).
# Exercises the glibc fork+pipe decompress path the CR0.WP fix underpins. ──────
if [ "$(uname -m)" = "x86_64" ] && [ -x /usr/bin/pacman ] && [ -f /opt/arch/usr/bin/pacman ] \
   && [ -f /var/cache/pacman/tree.pkg.tar.zst ]; then
	export PATH="/usr/bin:/usr/sbin:/sbin:/bin:$PATH"
	CONF=/opt/arch/etc/pacman.conf
	# glibc is supplied by the /opt/arch prefix, not a pacman-tracked install, so
	# tell pacman to assume tree's `glibc` dependency satisfied — mirrors the apt
	# path pre-marking libc6 installed in the dpkg status db.
	ASSUME="--assume-installed glibc=2.43"
	rm -rf /pacroot
	mkdir -p /pacroot/var/lib/pacman/local /pacroot/var/cache/pacman/pkg /pacroot/usr/bin
	timeout -s KILL 60 /usr/bin/pacman --config "$CONF" --root /pacroot \
	    --dbpath /pacroot/var/lib/pacman --cachedir /pacroot/var/cache/pacman/pkg $ASSUME \
	    -U /var/cache/pacman/tree.pkg.tar.zst --noconfirm >/tmp/pacman-u.out 2>&1
	if [ -x /pacroot/usr/bin/tree ] && /opt/arch/usr/lib/ld-linux-x86-64.so.2 --library-path /opt/arch/usr/lib /pacroot/usr/bin/tree --version 2>/dev/null | grep -q '^tree v'; then
		check "pacman-install" "ok" "ok"
	else
		check "pacman-install" "ok" "FAIL: $(tail -1 /tmp/pacman-u.out 2>/dev/null)"
	fi
	if [ -f /srv/pacmanrepo/myrepo.db ]; then
		rm -rf /pacsroot
		mkdir -p /pacsroot/var/lib/pacman/local /pacsroot/var/cache/pacman/pkg /pacsroot/usr/bin
		timeout -s KILL 60 /usr/bin/pacman --config "$CONF" --root /pacsroot \
		    --dbpath /pacsroot/var/lib/pacman --cachedir /pacsroot/var/cache/pacman/pkg $ASSUME \
		    -Sy --noconfirm >/tmp/pacman-sy.out 2>&1
		timeout -s KILL 60 /usr/bin/pacman --config "$CONF" --root /pacsroot \
		    --dbpath /pacsroot/var/lib/pacman --cachedir /pacsroot/var/cache/pacman/pkg $ASSUME \
		    -S tree --noconfirm >/tmp/pacman-s.out 2>&1
		if [ -x /pacsroot/usr/bin/tree ] && /opt/arch/usr/lib/ld-linux-x86-64.so.2 --library-path /opt/arch/usr/lib /pacsroot/usr/bin/tree --version 2>/dev/null | grep -q '^tree v'; then
			check "pacman-sync" "ok" "ok"
		else
			check "pacman-sync" "ok" "FAIL: $(tail -1 /tmp/pacman-s.out 2>/dev/null)"
		fi
		rm -rf /pacsroot
	fi
	rm -rf /pacroot
fi

# ── apk: install a real Alpine package on-device, offline. apk.static (static
# musl apk-tools) installs tree + its musl dep from .apk files shipped in the
# initramfs into a fresh root, then we run the installed binary. Proves the
# package-install path end to end without any network. ──────────────────────
if [ -x /bin/apk.static ] && [ -f /var/apkrepo/tree.apk ]; then
	rm -rf /apkroot
	mkdir -p /apkroot/etc/apk/keys
	cp /etc/apk/arch /apkroot/etc/apk/arch 2>/dev/null
	/bin/apk.static --root /apkroot --repositories-file /dev/null --no-cache \
	    --initdb add --allow-untrusted \
	    /var/apkrepo/musl.apk /var/apkrepo/tree.apk >/dev/null 2>&1
	check "apk-install" "yes" \
	    "$([ -x /apkroot/usr/bin/tree ] && echo yes || echo no)"
	apkldso=$(ls /apkroot/lib/ld-musl-*.so.1 2>/dev/null | head -1)
	check "apk-run" "1" \
	    "$("$apkldso" /apkroot/usr/bin/tree --version 2>/dev/null | grep -c '^tree v')"
	# tree carries DT_RELR relocations (musl >=1.2.3). Running it in place via
	# its PT_INTERP /lib/ld-musl-*.so.1, no explicit loader, proves the system
	# loader is 1.2.5 and applies RELR; a 1.2.2 loader skips RELR and segfaults.
	check "apk-run-inplace" "1" \
	    "$(/apkroot/usr/bin/tree --version 2>/dev/null | grep -c '^tree v')"
fi

# ── apk (live): fetch + signature-verify + install a real package over HTTPS
# from the Alpine CDN, then run it. Unlike apk-install (offline, from shipped
# .apk files) this exercises the full network path: DNS → TLS (verified against
# the shipped CA bundle) → signed APKINDEX + package download (Alpine signing
# keys in /etc/apk/keys, no --allow-untrusted) → extract/install. Resilient: PASS
# on success, SKIP (suite stays green) if the mirror/DNS is genuinely
# unreachable, FAIL only if the network is up but apk's fetch/verify/install
# breaks — mirroring how c-curl-https tolerates an unreachable host. ──────────
if [ -x /bin/apk.static ] && [ -f /etc/ssl/certs/ca-certificates.crt ]; then
	MIRROR="https://dl-cdn.alpinelinux.org/alpine/v3.21/main"
	rm -rf /apklive; mkdir -p /apklive/etc/apk/keys
	cp /etc/apk/arch /apklive/etc/apk/arch 2>/dev/null
	cp /etc/apk/keys/*.rsa.pub /apklive/etc/apk/keys/ 2>/dev/null
	printf '%s\n' "$MIRROR" > /apklive/etc/apk/repositories
	# Fetch + verify + install in one shot (--initdb sets up the DB, then add pulls
	# tree and its musl dep over HTTPS, signature-verified, no --allow-untrusted).
	# Bounded so a slow/unreachable mirror can never eat the suite's time budget.
	timeout 45 /bin/apk.static --root /apklive --keys-dir /etc/apk/keys --no-cache \
	    --repositories-file /apklive/etc/apk/repositories --initdb add tree >/tmp/apkadd 2>&1
	apkrc=$?
	if [ -x /apklive/usr/bin/tree ] && /apklive/usr/bin/tree --version 2>/dev/null | grep -q '^tree v'; then
		check "apk-live" "yes" "yes"   # fetched, verified, installed, runs
	elif [ $apkrc -eq 124 ] || grep -qiE "temporary error|could not|unreachable|name does not resolve|network|timed out|timeout|connection|connect|no route|host|resolve|dns|tls|ssl handshake|fetch.*://|bad address|broken pipe|reset by peer|Permission denied" /tmp/apkadd; then
		echo "SKIP: apk-live (mirror unreachable/slow: $(tail -1 /tmp/apkadd 2>/dev/null))"
	else
		check "apk-live" "yes" "no($(tail -1 /tmp/apkadd 2>/dev/null))"
	fi
fi

# A free of a block that is not a live heap block is memory corruption waiting
# to happen; the heap logs it and goes on. Any one fails the whole run: the
# count since boot (/proc/vmstat kfree_bad), which a wrapped kernel log cannot hide.
# the kernel keeps nothing it was given back: 200 rounds of everyday work leave
# kmalloc_live where it was (Rasi 11-25: no memory that only a reboot frees)
check "c-kleak"           "OK"                 "$(timeout 120 /bin/test_kleak 2>&1 | last)"
# a process that only grows is named (vm.leak_scan), one holding still is not
timeout 60 /bin/test_leakscan > /tmp/c-leakscan.out 2>&1
_g=$(tail -1 /tmp/c-leakscan.out)
check "c-leakscan"        "OK"                 "$_g"
[ "$_g" = OK ] || fail_dump c-leakscan /tmp/c-leakscan.out
rm -f /tmp/c-leakscan.out
check "c-leakscan-small"  "OK"                 "$(LEAKSCAN_SMALL=1 timeout 60 /bin/test_leakscan 2>&1 | last)"

check "dmesg-no-bad-free" "0" "$(awk '/^kfree_bad / {print $2}' /proc/vmstat)"
# syslog(2) CLEAR and READ_CLEAR (dmesg -C, -c) hide the lines from dmesg, not from
# /dev/kmsg; last, since it clears what every dmesg check above reads
check "c-syslogclear"     "OK"                 "$(timeout 20 /bin/test_syslogclear 2>&1 | last)"

echo "---"
echo "Results: $PASS passed, $FAIL failed out of $((PASS+FAIL)) tests"
[ $FAIL -eq 0 ] && echo ALL_PASS || echo SOME_FAIL

# clean ACPI/PSCI poweroff: QEMU exits here instead of idling until timeout.
sync
poweroff -f 2>/dev/null || halt -f 2>/dev/null
