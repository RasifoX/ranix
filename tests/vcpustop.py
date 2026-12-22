#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# vcpustop.py LOG TEXT CPU SECONDS QEMU...: run QEMU, and from 3 s after TEXT is
# in LOG keep the host from running that CPU of the guest for SECONDS. Its thread
# alone is stopped (ptrace; SIGSTOP would stop them all), and QEMU is our child,
# so no privilege is needed. 0 seconds: only run it. QEMU is ended after 300 s,
# or 110 s after the stop.
import ctypes
import os
import subprocess
import sys
import time

SEIZE, INTERRUPT, DETACH, WALL = 0x4206, 0x4207, 17, 0x40000000
log, text, cpu, secs = sys.argv[1], sys.argv[2].encode(), sys.argv[3], float(sys.argv[4])
libc = ctypes.CDLL(None, use_errno=True)
libc.ptrace.argtypes = [ctypes.c_long] * 4
libc.ptrace.restype = ctypes.c_long


def ptrace(request, tid):
    if libc.ptrace(request, tid, 0, 0) != 0:
        raise OSError(ctypes.get_errno(), 'ptrace')


def seen():
    return os.path.exists(log) and text in open(log, 'rb').read()


end = time.time() + 300
qemu = subprocess.Popen(sys.argv[5:] + ['-name', 'guest,debug-threads=on'])
try:
    while qemu.poll() is None and secs and not seen() and time.time() < end:
        time.sleep(0.5)
    time.sleep(3)
    if qemu.poll() is None and secs and seen():
        tasks = '/proc/%d/task' % qemu.pid
        tid = next(int(t) for t in os.listdir(tasks)
                   if open('%s/%s/comm' % (tasks, t)).read().startswith('CPU %s/' % cpu))
        ptrace(SEIZE, tid)
        ptrace(INTERRUPT, tid)
        os.waitpid(tid, WALL)
        time.sleep(secs)
        ptrace(DETACH, tid)
        end = time.time() + 110
    qemu.wait(max(1, end - time.time()))
except subprocess.TimeoutExpired:
    pass
finally:
    if qemu.poll() is None:
        qemu.kill()
        qemu.wait()
