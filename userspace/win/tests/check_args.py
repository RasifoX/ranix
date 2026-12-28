#!/usr/bin/env python3
# SPDX-License-Identifier: EUPL-1.2
"""check_args.py WINSTART T_ARGS.EXE: names and arguments with spaces, quotes and
letters outside ASCII reach the program as given, and a file that cannot run is
refused with a sentence. WINSTART "-" starts the programs as they are: execve and
the machine's binfmt_misc rule have to do it."""
import os, shutil, struct, subprocess, sys, tempfile

winstart, exe = sys.argv[1:3]
bad = 0


def run(prog, *args):
    cmd = [prog, *args] if winstart == "-" else [winstart, prog, *args]
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=60)


def check(what, got, want):
    global bad
    if got != want:
        bad += 1
        print(f"args-fail {what}: got {got!r}, want {want!r}")


def pe(machine, wide, dotnet=False, chars=0x22):
    """the first 1 KB of a PE file"""
    opt = struct.pack("<H", 0x20B if wide else 0x10B).ljust(112 if wide else 96, b"\0")
    opt = opt[:-4] + struct.pack("<I", 16)
    dirs = bytearray(128)
    if dotnet:
        struct.pack_into("<II", dirs, 14 * 8, 0x2008, 72)
    opt += bytes(dirs)
    head = b"MZ".ljust(0x3C, b"\0") + struct.pack("<I", 0x80) + bytes(0x40)
    return (head + b"PE\0\0" + struct.pack("<HHIIIHH", machine, 0, 0, 0, 0, len(opt), chars) + opt).ljust(1024, b"\0")


with tempfile.TemporaryDirectory() as top:
    os.chmod(top, 0o755)
    folder = os.path.join(top, "Program Files", "\u015f\u0131k\u011f \u00f6\u00fc 日本 😀")
    os.makedirs(folder)
    prog = os.path.join(folder, "bir iki \u00e7.exe")
    shutil.copy(exe, prog)
    data = os.path.join(folder, "i\u00e7erik \u0130.txt")
    with open(data, "w") as f:
        f.write("found\n")
    win = "Z:" + prog.replace("/", "\\")
    for args in ([], ["a"], ["two words", "", 'q"uote', "back\\", "sp ace\\", '\\\\"x', "tab\there"],
                 ["\u0130stanbul", "\u0131\u011f\u00fc\u015f\u00f6\u00e7", "日本語", "😀", "Ω≈"], ["*", "?.txt", "%PATH%", "-x=y"]):
        r = run(prog, *args)
        out = r.stdout.decode().split("\n")
        check(f"{args} exit", (r.returncode, r.stderr), (7, b""))
        check(f"{args} file", out[0], win)
        check(f"{args} argv[0]", out[1:2], [win] if out[1:2] == [win] else [prog])
        check(f"{args}", out[2:-1], args)
    r = run(prog, "-read", "Z:" + data.replace("/", "\\"))
    check("a file by its name", r.stdout.decode().split("\n")[-2:], ["found", ""])

    for name, content, text in (
        ("net.exe", pe(0x14C, False, True), ".NET programs are not supported yet"),
        ("net64.exe", pe(0x8664, True, True), ".NET programs are not supported yet"),
        ("arm.exe", pe(0xAA64, True), "Windows programs for ARM are not supported"),
        ("lib.exe", pe(0x8664, True, chars=0x2022), "a DLL, not a program"),
        ("dos.exe", b"MZ".ljust(512, b"\0"), "a DOS program, not a Windows one"),
        ("short.exe", b"MZ", "a DOS program, not a Windows one"),
        ("cut.exe", pe(0x8664, True)[:0x90], "a damaged Windows program"),
    ):
        path = os.path.join(folder, name)
        with open(path, "wb") as f:
            f.write(content)
        os.chmod(path, 0o755)
        r = run(path)
        check(name, (r.returncode, r.stderr.decode()), (127, f"winstart: {path}: {text}\n"))
print("FAIL" if bad else "OK")
sys.exit(bad != 0)
