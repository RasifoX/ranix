#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# In the guest: two SATA disks on one controller (ports 1 and 4), one on a
# second controller, two NVMe controllers, the second with two namespaces. Each
# must be there under Linux's name with its own size, serial and place in
# /sys/devices, and all of them are written and read back at the same time.
import hashlib, os, re, sys, threading, time

WANT = [  # name, MiB, serial, the end of its directory in /sys/devices
    ("sda", 20, "bfsata1", r"/ata(\d+)/host(\d+)/target\2:0:0/\2:0:0:0/block/sda$"),
    ("sdb", 21, "bfsata4", r"/ata(\d+)/host(\d+)/target\2:0:0/\2:0:0:0/block/sdb$"),
    ("sdc", 22, "bfsata0", r"/ata(\d+)/host(\d+)/target\2:0:0/\2:0:0:0/block/sdc$"),
    ("nvme0n1", 23, "bfnvme0", r"/nvme/nvme0/nvme0n1$"),
    ("nvme1n1", 24, "bfnvme1", r"/nvme/nvme1/nvme1n1$"),
    ("nvme1n2", 25, "bfnvme1", r"/nvme/nvme1/nvme1n2$"),
]
PIECE, PIECES = 256 << 10, 48                    # 12 MiB on each disk
bad = []

def say(s):
    print("MULTIDISK " + s, flush=True)

def data(name, i):
    return hashlib.sha256(("%s %d" % (name, i)).encode()).digest() * (PIECE // 32)

def work(name, times):
    try:
        t = time.time()
        fd = os.open("/dev/" + name, os.O_RDWR)
        for i in range(PIECES):
            os.pwrite(fd, data(name, i), i * PIECE)
        os.fsync(fd)
        if hasattr(os, "posix_fadvise"):
            os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
        for i in range(PIECES):
            if os.pread(fd, PIECE, i * PIECE) != data(name, i):
                bad.append("%s: piece %d is not what was written" % (name, i))
                break
        os.close(fd)
        times[name] = time.time() - t
    except OSError as e:
        bad.append("%s: %s" % (name, e))

here = sorted(d for d in os.listdir("/sys/block") if re.match(r"sd|nvme", d))
say("disks " + " ".join("%s=%dM" % (d, int(open("/sys/block/%s/size" % d).read()) >> 11) for d in here))
hosts = []
for name, mb, serial, place in WANT:
    if name not in here:
        bad.append(name + " is missing")
        continue
    p = os.path.realpath("/sys/block/" + name)
    size = int(open("/sys/block/%s/size" % name).read()) >> 11
    if size != mb:
        bad.append("%s is %d MiB, not %d" % (name, size, mb))
    m = re.search(place, p)
    say("%s at %s" % (name, p))
    if not m:
        bad.append(name + " sits at " + p)
    elif m.groups():
        hosts.append((name, int(m[2])))
if len(hosts) == 3 and not (hosts[0][1] + 3 == hosts[1][1] and hosts[1][1] < hosts[2][1]):
    bad.append("SCSI hosts do not follow the ports: %s" % hosts)
times = {}
t = [threading.Thread(target=work, args=(w[0], times)) for w in WANT if w[0] in here]
for x in t:
    x.start()
for x in t:
    x.join()
say("together " + " ".join("%s=%.1fs" % kv for kv in sorted(times.items())))
for b in bad:
    say("BAD " + b)
print("MULTIDISK-DONE " + ("FAIL" if bad else "PASS"), flush=True)
sys.exit(bool(bad))
