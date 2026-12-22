#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# On the host, next to QEMU: at each BFMARK line of the serial log, read every
# drive's completed flush count (QMP query-blockstats; for NVMe, which QEMU does
# not account, the flush lines of its trace log), and say how many each case
# made. Usage: blockflushhost.py SERIAL QMP_SOCKET TRACE_LOG N DISK...
import json, os, re, socket, sys, time

serial, qmp, trace, n, want = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4]), set(sys.argv[5:])
for _ in range(100):
    try:
        s = socket.socket(socket.AF_UNIX)
        s.connect(qmp)
        break
    except OSError:
        time.sleep(0.1)
f = s.makefile("rw")

def cmd(c):
    f.write(json.dumps({"execute": c}) + "\n")
    f.flush()
    while True:
        r = json.loads(f.readline())
        if "return" in r or "error" in r:
            return r.get("return")

def counts():
    c = {d["device"]: d["stats"]["flush_operations"] for d in cmd("query-blockstats") if d.get("device")}
    try:
        c["nvme"] = sum("flush_ns" in l for l in open(trace, errors="replace"))
    except OSError:
        pass
    return c

f.readline()
cmd("qmp_capabilities")
pos, buf, begin, bad, seen, done = 0, "", {}, 0, set(), False
while not done:
    time.sleep(0.05)
    try:
        with open(serial, errors="replace") as h:
            h.seek(pos)
            buf += h.read()
            pos = h.tell()
    except OSError:
        continue
    *lines, buf = buf.split("\n")
    try:
        for l in lines:
            l = l.strip()
            if re.match(r"BF(DISKS|CACHE|ERR|LOCK)", l):
                print(l)
                bad += (l.startswith("BFERR") or "STUCK" in l)
            m = re.match(r"BFMARK (begin|end) (\S+) (\S+)$", l)
            if m and m[1] == "begin":
                begin = counts()
            elif m:
                now = counts()
                d = {k: now[k] - begin.get(k, 0) for k in now}
                ok = d.get(m[2], 0) >= n and not (m[3] == "raw-other-disk-dirty" and d.get("usb", 0))
                bad += not ok
                seen.add(m[2])
                print("BF %-4s %-7s %-22s flushes %3d%s" % ("ok" if ok else "FAIL", m[2], m[3], d.get(m[2], 0),
                      " (usb %d)" % d["usb"] if m[3] == "raw-other-disk-dirty" else ""), flush=True)
            done |= l == "BFDONE"
    except (OSError, ValueError):
        print("BF the guest went away")
        bad += 1
        break
if want - seen:
    print("BF not tried:", " ".join(sorted(want - seen)))
    bad += 1
print("BLOCKFLUSH", "FAIL (%d)" % bad if bad else "PASS")
sys.exit(bad != 0)
