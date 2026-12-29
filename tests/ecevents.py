#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
"""Power button and lid by the embedded controller (drivers/acpi/ec_events.c), end to end.

tests/acpi_battery/events.asl has the controller. Its two ports are the scratch registers of
serial ports nobody uses, and this script plays it by QEMU's monitor, which reads and writes
ports: "an event waits", then the number once it is asked for (0x33 the button, 0x0D the
lid). The guest prints what /dev/input says, then
goes to sleep and has to be woken by the button.

  python3 tests/ecevents.py [ELF] [--crs]     --crs: no ECDT, the controller is found by its
                                      own resources, as on most laptops; needs gcc -static, cpio, qemu, iasl
                                      (or EVENTS_AML and EVENTS_ECDT, made elsewhere)
"""
import os, re, shutil, socket, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ELF = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 and sys.argv[1][0] != '-' else HERE + '/build/ranix.elf'
B = tempfile.mkdtemp(prefix='ecevents.')
INIT = r'''
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
static struct pollfd fd[16]; static int n;
static void look(int s) { time_t end = time(0) + s; struct input_event e; while (time(0) < end) { poll(fd, n, 500);
	for (int i = 0; i < n; i++) while (read(fd[i].fd, &e, sizeof e) == sizeof e)
		if (e.type == EV_KEY && e.code == KEY_POWER && e.value) puts("EV power"); else if (e.type == EV_SW) printf("EV lid %d\n", e.value); } }
static void nodes(void) { for (int i = 1; i < 16 && n < 16; i++) { char p[40], name[64] = ""; sprintf(p, "/dev/input/event%d", i); int f = open(p, O_RDONLY | O_NONBLOCK); if (f < 0) continue;
	ioctl(f, EVIOCGNAME(63), name); if (strstr(name, "Power") || strstr(name, "Lid")) { fd[n].events = POLLIN; fd[n++].fd = f; printf("EV has %s\n", name); } else close(f); } }
int main(void) { signal(SIGPWR, SIG_IGN); mkdir("/dev", 0755); mkdir("/proc", 0755); mkdir("/sys", 0755); mount("devtmpfs", "/dev", "devtmpfs", 0, 0); mount("proc", "/proc", "proc", 0, 0); mount("sysfs", "/sys", "sysfs", 0, 0);
	int c = open("/dev/console", O_RDWR); for (int i = 0; i < 3; i++) dup2(c, i); setvbuf(stdout, 0, _IONBF, 0);
	sleep(3); nodes(); puts("EV ready"); look(8); puts("EV sleeps");
	int s = open("/sys/power/state", O_WRONLY); ssize_t r = write(s, "freeze", 6); char b[128] = ""; int l = open("/sys/power/ranix_last", O_RDONLY); ssize_t k = read(l, b, 127); b[k > 0 ? k : 0] = 0;
	printf("EV back %d %s", (int)r, b); look(2); puts("EV end"); sleep(1); reboot(RB_POWER_OFF); for (;;) pause(); }
'''


def tables():
    if 'EVENTS_AML' in os.environ:
        return os.environ['EVENTS_AML'], os.environ['EVENTS_ECDT']
    src = open(HERE + '/tests/acpi_battery/ecdt.asl').read()
    src = src.replace('00000000000002FA', '00000000000002FF', 1).replace('00000000000002FF\n\n[0004]                UID', '00000000000003EF\n\n[0004]                UID')
    open(B + '/ec.asl', 'w').write(src.replace('"\\\\_SB"', '"\\\\_SB.EC0"'))
    shutil.copy(HERE + '/tests/acpi_battery/events.asl', B)
    for f in ('ec', 'events'):
        subprocess.run(['iasl', '-p', B + '/' + f, B + '/' + f + '.asl'], check=True, stdout=subprocess.DEVNULL)
    return B + '/events.aml', B + '/ec.aml'


def main():
    if sys.argv[1:] == ['--tables']:
        for f in tables():
            shutil.copy(f, '.')
        return 0
    aml, ecdt = tables()
    os.mkdir(B + '/root')
    open(B + '/init.c', 'w').write(INIT)
    subprocess.run(['gcc', '-static', '-O2', '-w', '-o', B + '/root/init', B + '/init.c'], check=True)
    subprocess.run('cd %s/root && echo init | cpio -o -H newc > ../initrd 2>/dev/null' % B, shell=True, check=True)
    kvm = ['-enable-kvm', '-cpu', 'host'] if os.access('/dev/kvm', os.W_OK) else []
    q = subprocess.Popen(['qemu-system-x86_64', *kvm, '-m', '512M', '-smp', '2', '-machine', 'q35', '-display', 'none', '-nic', 'none', '-no-reboot',
                          '-serial', 'file:' + B + '/log', '-serial', 'null', '-serial', 'null', '-monitor', 'unix:' + B + '/mon,server,nowait', '-kernel', ELF, '-initrd', B + '/initrd', '-acpitable', 'file=' + aml,
                          *([] if '--crs' in sys.argv else ['-acpitable', 'file=' + ecdt]), '-append', 'console=ttyS0 ranix.acpi_battery=1'], stdout=subprocess.DEVNULL)
    mon = socket.socket(socket.AF_UNIX)
    for _ in range(100):
        try:
            mon.connect(B + '/mon')
            break
        except OSError:
            time.sleep(.05)
    f = mon.makefile('rwb', 0)

    def hmp(c):
        f.write(c.encode() + b'\n')
        got = b''
        while not got.endswith(b'(qemu) '):
            got += f.read(1)
        return got.decode(errors='replace')

    def say(event, s=3):                   # True when it was asked for
        hmp('o/1b 0x2ff 0x20')
        end = time.time() + s
        while time.time() < end:
            if re.search(r'= 0x0*84\b', hmp('i/1xb 0x2ff')):
                hmp('o/1b 0x3ef 0x%x' % event)
                hmp('o/1b 0x2ff 0x01')
                return True
        hmp('o/1b 0x2ff 0x00')
        return False

    def text():
        try:
            return open(B + '/log', errors='replace').read().replace('\r', '')
        except OSError:
            return ''

    def wait(what, count, s):
        end = time.time() + s
        while time.time() < end and q.poll() is None:
            if text().count(what) >= count:
                return True
            time.sleep(.1)
        return text().count(what) >= count

    got = [('ready', wait('EV ready', 1, 40)), ('button', hmp('') and say(0x33) and wait('EV power', 1, 2)), ('lid closed', say(0x0D) and wait('EV lid 1', 1, 2)),
           ('lid open', say(0x0D) and wait('EV lid 0', 1, 2)),
           ('sleeps', wait('EV sleeps', 1, 12))]
    time.sleep(3)
    got.append(('still asleep', 'EV back' not in text()))
    got.append(('a battery does not wake it', say(0x24) and not wait('EV back', 1, 2) and 'EV back' not in text()))
    presses = text().count('EV power')
    got.append(('the button wakes it', say(0x33) and wait('wake=power', 1, 3)))
    wait('EV end', 1, 8)
    got.append(('that press is not told', text().count('EV power') == presses))
    q.kill()
    bad = [n for n, ok in got if not ok]
    for n, ok in got:
        print('ok  ' if ok else 'FAIL', n)
    if bad:
        print('\n'.join(l[:160] for l in text().split('\n') if re.search('EV |acpi: [^A]|anic|PM:', l))[-2500:])
    print('FAIL' if bad else 'OK')
    return len(bad) > 0


try:
    r = main()
finally:
    shutil.rmtree(B, ignore_errors=True)
sys.exit(r)
