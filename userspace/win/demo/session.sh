#!/bin/sh
# SPDX-License-Identifier: EUPL-1.2
# session.sh: what scripts/windemo.sh runs in the guest, as its first process
export PATH=/bin HOME=/tmp XDG_DATA_HOME=/tmp/data
mount -t proc proc /proc
mount -t devtmpfs devtmpfs /dev
exec < /dev/console > /dev/console 2>&1
mount -t binfmt_misc binfmt_misc /proc/sys/fs/binfmt_misc
cat /etc/binfmt.d/ranix-win.conf > /proc/sys/fs/binfmt_misc/register
mkdir -p /tmp/w /tmp/data; cd /tmp/w
dmesg -n 1; sleep 1                     # the last lines of the boot stay out of the picture
show() { echo; echo "\$ $*"; }

echo "DEMO-BEGIN"
show uname -srm;                        uname -srm
show "the first bytes of both programs";     for p in meter report.exe; do echo "$p: $(head -c 4 /demo/$p | od -An -c | tr -s ' ')"; done
show "meter | report.exe"
{ /demo/meter | /demo/report.exe; echo $? > ended; } &
sleep 2
show "ps      (while both run)";        ps -o pid,ppid,args | grep -e PID -e meter -e report.exe | grep -v grep | tee ps.txt
wait
show "cat report.txt      (written by report.exe)"; cat report.txt
echo

bad=
[ "$(cat ended)" = 0 ] || bad="$bad exit-code"
grep -q "/demo/meter" ps.txt || bad="$bad ps-meter"
grep -q "report.exe" ps.txt || bad="$bad ps-report.exe"
[ "$(tr -d '\r' < report.txt)" = "10 readings, sum 214, 4 above 25" ] || bad="$bad report.txt"
[ -z "$bad" ] && echo "DEMO-OK" || echo "DEMO-FAILED:$bad"
sleep 1
poweroff -f
