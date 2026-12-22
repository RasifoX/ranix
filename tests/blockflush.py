#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# In the guest: every call that promises stable storage, N times with a write
# before each, on every disk of the known sizes. The host (blockflushhost.py)
# reads each drive's flush counter at the BFMARK lines, so what is counted is
# what reached the device, not what the kernel says it did.
import ctypes, fcntl, mmap, os, struct, sys, time

N = 8
SIZES = {"virtio": 48, "sata": 49, "usb": 50, "nvme": 51, "vfat": 52}   # MiB: how a disk is told apart
FS_MB, RAW = 40, 44 << 20                                    # ext4 below, raw writes above it
libc = ctypes.CDLL(None, use_errno=True)

def say(s):
    print(s, flush=True)

def mark(what):
    say("BFMARK " + what)
    time.sleep(0.7)                                          # the host looks every 50 ms

def mount(src, dst, fs, data=None):
    os.makedirs(dst, exist_ok=True)
    if libc.mount(src.encode(), dst.encode(), fs.encode(), 0, data and data.encode()) != 0:
        raise OSError(ctypes.get_errno(), "mount %s" % dst)

def disks():
    out = {}
    for d in sorted(os.listdir("/sys/block")):
        mb = int(open("/sys/block/%s/size" % d).read()) >> 11
        for k, v in SIZES.items():
            if v == mb:
                out[k] = d
    return out

def case(disk, name, fn):
    try:
        mark("begin %s %s" % (disk, name))
        for i in range(N):
            fn(i)
        mark("end %s %s" % (disk, name))
    except OSError as e:
        say("BFERR %s %s %s" % (disk, name, e))

def raw_cases(k, dev):
    buf = os.urandom(4096)
    fd = os.open(dev, os.O_RDWR)
    w = lambda f, i: os.pwrite(f, buf, RAW + i * 4096)
    case(k, "raw-fsync", lambda i: (w(fd, i), os.fsync(fd)))
    case(k, "raw-fdatasync", lambda i: (w(fd, i), os.fdatasync(fd)))
    fs = os.open(dev, os.O_RDWR | os.O_DSYNC)
    case(k, "raw-odsync", lambda i: w(fs, i))
    os.close(fs)
    os.close(fd)

def fs_cases(k, top):
    buf = os.urandom(4096)
    f = top + "/file"
    fd = os.open(f, os.O_RDWR | os.O_CREAT, 0o644)
    os.pwrite(fd, bytes(N * 4096), 0)
    os.fsync(fd)
    w = lambda h, i: os.pwrite(h, buf, i * 4096)
    case(k, "ext4-fsync", lambda i: (w(fd, i), os.fsync(fd)))
    case(k, "ext4-fdatasync", lambda i: (w(fd, i), os.fdatasync(fd)))
    case(k, "ext4-append-fsync", lambda i: (os.pwrite(fd, buf, (N + i) * 4096), os.fsync(fd)))
    for name, fl in (("odsync", os.O_DSYNC), ("osync", os.O_SYNC)):
        h = os.open(f, os.O_RDWR | fl)
        case(k, "ext4-" + name, lambda i: w(h, i))
        case(k, "ext4-%s-write" % name, lambda i: os.write(h, buf))
        os.close(h)
    case(k, "ext4-rwf-dsync", lambda i: os.pwritev(fd, [buf], i * 4096, os.RWF_DSYNC))
    case(k, "ext4-rwf-sync", lambda i: os.pwritev(fd, [buf], i * 4096, os.RWF_SYNC))
    case(k, "ext4-sync", lambda i: (w(fd, i), os.sync()))
    case(k, "ext4-syncfs", lambda i: (w(fd, i), libc.syncfs(fd)))
    m = mmap.mmap(fd, N * 4096)
    def ms(i):
        m[i * 4096:i * 4096 + 8] = os.urandom(8)
        m.flush()
    case(k, "ext4-msync", ms)
    m.close()
    d = os.open(top, os.O_RDONLY)
    case(k, "ext4-dir-fsync", lambda i: (os.close(os.open("%s/d%d" % (top, i), os.O_CREAT | os.O_WRONLY)), os.fsync(d)))
    os.close(d)
    os.close(fd)

def overlay_case(k, top):
    for d in ("lower", "upper", "work", "merged"):
        os.makedirs("%s/%s" % (top, d), exist_ok=True)
    mount("overlay", top + "/merged", "overlay", "lowerdir=%s/lower,upperdir=%s/upper,workdir=%s/work" % (top, top, top))
    fd = os.open(top + "/merged/f", os.O_RDWR | os.O_CREAT, 0o644)
    case(k, "overlay-fsync", lambda i: (os.write(fd, os.urandom(4096)), os.fsync(fd)))
    os.close(fd)
    libc.umount2((top + "/merged").encode(), 0)

def loop_case(k, top):
    img = os.open(top + "/loop.img", os.O_RDWR | os.O_CREAT, 0o644)
    os.pwrite(img, bytes(1 << 20), 0)
    os.fsync(img)
    dev, lo = loop_attach(img)
    case(k, "loop-fsync", lambda i: (os.pwrite(lo, os.urandom(4096), i * 4096), os.fsync(lo)))
    fcntl.ioctl(lo, 0x4C01)
    os.close(lo)
    os.close(img)

def loop_attach(img):
    c = os.open("/dev/loop-control", os.O_RDWR)
    n = fcntl.ioctl(c, 0x4C82)
    os.close(c)
    lo = os.open("/dev/loop%d" % n, os.O_RDWR)
    fcntl.ioctl(lo, 0x4C00, img)
    return "/dev/loop%d" % n, lo

def loopfs_case(k, top):
    """ext4 in a file on ext4 (the host put loopfs.img there): its fsync must
    reach the disk below, and both filesystems at once must not lock up."""
    img = os.open(top + "/loopfs.img", os.O_RDWR)
    dev, lo = loop_attach(img)
    mount(dev, top + "/in", "ext4")
    fd = os.open(top + "/in/f", os.O_RDWR | os.O_CREAT, 0o644)
    case(k, "loop-ext4-fsync", lambda i: (os.write(fd, os.urandom(4096)), os.fsync(fd)))
    pids = []
    for path in (top + "/in/w1", top + "/in/w2", top + "/w3", None):
        pid = os.fork()
        if pid == 0:
            h = path and os.open(path, os.O_RDWR | os.O_CREAT, 0o644)
            end = time.time() + 6
            while time.time() < end:
                if path:
                    os.pwrite(h, os.urandom(8192), 0)
                    os.fsync(h)
                else:
                    os.sync()
            os._exit(0)
        pids.append(pid)
    end, left = time.time() + 40, set(pids)
    while left and time.time() < end:
        for pid in list(left):
            if os.waitpid(pid, os.WNOHANG)[0]:
                left.discard(pid)
        time.sleep(0.1)
    say("BFLOCK loop-ext4 %s" % ("ok" if not left else "STUCK %d" % len(left)))
    os.close(fd)
    libc.umount2((top + "/in").encode(), 0)
    fcntl.ioctl(lo, 0x4C01)
    os.close(lo)
    os.close(img)

def fat_case(k, top):
    """FAT writes straight to the device and has no journal whose commit would
    flush by the way: only the call itself can make the data safe."""
    fd = os.open(top + "/f", os.O_RDWR | os.O_CREAT, 0o644)
    os.write(fd, bytes(N * 4096))
    case(k, "vfat-fsync", lambda i: (os.pwrite(fd, os.urandom(4096), i * 4096), os.fsync(fd)))
    m = mmap.mmap(fd, N * 4096)
    def ms(i):
        m[i * 4096:i * 4096 + 8] = os.urandom(8)
        m.flush()
    case(k, "vfat-msync", ms)
    m.close()
    os.close(fd)

def fail_main():
    """The USB disk refuses every flush (the host's blkdebug): its own fsync says
    so, and the other disk's filesystem does not notice."""
    have = disks()
    usb = os.open("/dev/" + have["usb"], os.O_RDWR)
    top = "/tmp/bf-virtio"
    mount("/dev/" + have["virtio"], top, "ext4")
    bad = 0
    for i in range(20):
        os.pwrite(usb, os.urandom(4096), RAW)
        try:
            fd = os.open("%s/k%d" % (top, i), os.O_RDWR | os.O_CREAT, 0o644)
            os.write(fd, os.urandom(4096))
            os.fsync(fd)
            os.close(fd)
        except OSError as e:
            bad += 1
            say("BFERR other-disk fsync %d: %s" % (i, e))
        if i % 5 == 4:
            os.sync()
    with open("/dev/shm/bf" if os.path.isdir("/dev/shm") else "/tmp/bf", "w") as t:
        t.write("x")
        t.flush()
        os.pwrite(usb, os.urandom(4096), RAW)
        try:
            os.fsync(t.fileno())
        except OSError as e:
            bad += 1
            say("BFERR a tmpfs file's fsync: %s" % e)
    m = mmap.mmap(os.open(top + "/k0", os.O_RDWR), 4096)
    for i in range(5):
        os.pwrite(usb, os.urandom(4096), RAW)
        m[0:8] = os.urandom(8)
        try:
            m.flush()
        except OSError as e:
            bad += 1
            say("BFERR other-disk msync %d: %s" % (i, e))
    try:
        os.fsync(usb)
        say("BFERR the failing disk's own fsync said 0")
        bad += 1
    except OSError as e:
        say("BFNOTE the failing disk's own fsync: %s" % e)
    say("BFFAILDISK " + ("PASS" if not bad else "FAIL"))

def main():
    if sys.argv[1:] == ["fail"]:
        return fail_main()
    have = disks()
    say("BFDISKS " + " ".join("%s=%s" % kv for kv in have.items()))
    for k, d in have.items():
        p = "/sys/block/%s/queue/write_cache" % d
        say("BFCACHE %s %s" % (k, open(p).read().strip() if os.path.exists(p) else "-"))
    for k, d in have.items():
        if k != "vfat":
            raw_cases(k, "/dev/" + d)
    # one disk's fsync is not another's: the USB disk has writes behind it all the time
    if "virtio" in have and "usb" in have:
        a, b = (os.open("/dev/" + have[x], os.O_RDWR) for x in ("virtio", "usb"))
        z = bytes(4096)
        case("virtio", "raw-other-disk-dirty", lambda i: (os.pwrite(b, z, RAW), os.pwrite(a, z, RAW), os.fsync(a)))
        os.fsync(b)
        os.close(a)
        os.close(b)
    for k, d in have.items():
        top = "/tmp/bf-" + k
        try:
            mount("/dev/" + d, top, "vfat" if k == "vfat" else "ext4")
        except OSError as e:
            say("BFERR %s mount %s" % (k, e))
            continue
        (fat_case if k == "vfat" else fs_cases)(k, top)
        for fn in (overlay_case, loop_case, loopfs_case):
            if k == "virtio":
                try:
                    fn(k, top)
                except OSError as e:
                    say("BFERR %s %s %s" % (k, fn.__name__, e))
        libc.umount2(top.encode(), 0)
    say("BFDONE")

main()
