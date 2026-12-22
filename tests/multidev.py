# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
"""Guest side of tests/multidevboot.sh: several disks and network cards of the
same kind in one machine, each used at the same time as the others. Runs on any
Linux userland with python3 and iproute2, so the same file is the Linux control.

Card n (from 0) has the MAC 52:54:00:00:77:0n and its own network 10.77.n.0/24
with a TCP echo at 10.77.n.100:7; test disks are the 16 MiB virtio ones."""
import glob, hashlib, mmap, os, socket, subprocess, sys, threading, time

NICS = 4
DISK_BYTES = 16 << 20
NET_BYTES = 2 << 20
fails = []

def say(name, ok, note=""):
    print("MULTIDEV %-14s %s %s" % (name, "OK" if ok else "FAIL", note), flush=True)
    if not ok:
        fails.append(name)

def pattern(seed, n):
    return b"".join(hashlib.sha256(b"%s %d" % (seed.encode(), i)).digest() for i in range(n // 32))

def rd(path):
    with open(path) as f:
        return f.read().strip()

# -- what is there
disks = sorted(os.path.basename(d) for d in glob.glob("/sys/block/vd*"))
test_disks = [d for d in disks if int(rd("/sys/block/%s/size" % d)) * 512 == DISK_BYTES]
want = int(sys.argv[1]) if len(sys.argv) > 1 else 3
say("disks", len(disks) == want and disks == ["vd" + "abcdefgh"[i] for i in range(want)], " ".join(disks))
numbers = [rd("/sys/block/%s/dev" % d) for d in disks]
say("disk-numbers", len(set(numbers)) == len(disks), " ".join(numbers))

nics = {}
for d in glob.glob("/sys/class/net/*"):
    mac = rd(d + "/address")
    if mac.startswith("52:54:00:00:77:0"):
        nics[int(mac[-1])] = os.path.basename(d)
say("nics", sorted(nics) == list(range(NICS)) and sorted(nics.values()) == ["eth%d" % i for i in range(NICS)],
    " ".join("%d=%s" % x for x in sorted(nics.items())))

def rx_bytes(dev):
    for l in open("/proc/net/dev"):
        if l.strip().startswith(dev + ":"):
            return int(l.split(":", 1)[1].split()[0])
    return 0

def irqs():
    """interrupts taken by the virtio devices, all lines together"""
    n = 0
    for l in open("/proc/interrupts"):
        if "virtio" in l:
            n += sum(int(w) for w in l.split(":", 1)[1].split() if w.isdigit())
    return n

for n, dev in nics.items():
    subprocess.run(["ip", "addr", "flush", "dev", dev])
    subprocess.run(["ip", "link", "set", dev, "up"], check=True)
    subprocess.run(["ip", "addr", "add", "10.77.%d.15/24" % n, "dev", dev], check=True)
time.sleep(3)

# -- all of them at once
def disk_job(d):
    data = pattern(d, 1 << 20)
    try:
        fd = os.open("/dev/" + d, os.O_RDWR | os.O_DIRECT)
        buf = mmap.mmap(-1, 1 << 20)
        for off in range(0, DISK_BYTES, 1 << 20):
            buf[:] = data[off >> 20:] + data[:off >> 20]     # each MiB its own content
            assert os.pwritev(fd, [buf], off) == 1 << 20
        os.fsync(fd)
        bad = 0
        for off in range(0, DISK_BYTES, 1 << 20):
            assert os.preadv(fd, [buf], off) == 1 << 20
            bad += buf[:] != data[off >> 20:] + data[:off >> 20]
        os.close(fd)
        say("rw-" + d, bad == 0, "%d of 16 MiB wrong" % bad)
    except Exception as e:
        say("rw-" + d, False, repr(e))

def net_job(n, dev):
    data = pattern("nic%d" % n, NET_BYTES)
    try:
        rx0 = rx_bytes(dev)
        s = socket.create_connection(("10.77.%d.100" % n, 7), timeout=60)
        t = threading.Thread(target=s.sendall, args=(data,))
        t.start()
        got = bytearray()
        while len(got) < NET_BYTES:
            b = s.recv(65536)
            if not b:
                break
            got += b
        t.join(60)
        rx = rx_bytes(dev) - rx0
        say("echo-%d" % n, bytes(got) == data and rx >= NET_BYTES, "%s %d bytes back, %d on this card" % (dev, len(got), rx))
    except Exception as e:
        say("echo-%d" % n, False, "%s %r" % (dev, e))

i0 = irqs()
jobs = [threading.Thread(target=disk_job, args=(d,)) for d in test_disks]
jobs += [threading.Thread(target=net_job, args=x) for x in nics.items()]
for j in jobs:
    j.start()
for j in jobs:
    j.join()
say("test-disks", len(test_disks) == 2, " ".join(test_disks))
say("interrupts", irqs() > i0, "%d more" % (irqs() - i0))
for l in open("/proc/interrupts"):
    if "virtio" in l:
        print("MULTIDEV-LINE " + " ".join(l.split()))
print("MULTIDEV-DONE %s" % ("PASS" if not fails else "FAIL " + " ".join(fails)), flush=True)
sys.exit(1 if fails else 0)
