#!/usr/bin/env python3
# SPDX-License-Identifier: EUPL-1.2
"""implib32.py LIBDIR DLL: gives the forwarded exports in LIBDIR/DLL.def (HeapAlloc = ntdll.RtlAllocateHeap)
the @bytes of what they lead to, so that 32-bit callers find them in the import library."""
import re
import sys
from pathlib import Path

LINE = re.compile(r'^\s+"?([^\s"=@]+)(@\d+)?"?(?:\s*=\s*"?([^\s"]+)"?)?(.*)$')


def sizes(path):
    """name -> "@bytes" of the exports a .def names with them"""
    found = {}
    for line in path.read_text().splitlines():
        m = LINE.match(line)
        if m and m[2]:
            found[m[1]] = m[2]
    return found


def main():
    lib, dll = Path(sys.argv[1]), sys.argv[2]
    path = lib / (dll + '.def')
    known = {p.stem: sizes(p) for p in lib.glob('*.def')}
    out = []
    for line in path.read_text().splitlines():
        m = LINE.match(line)
        if m and not m[2] and m[3]:
            to = m[3].split('.')
            size = known.get(to[0] if len(to) == 2 else dll, {}).get(to[-1].split('@')[0])
            if size:
                line = f'    {m[1]}{size}{m[4]}'
        out.append(line)
    path.write_text('\n'.join(out) + '\n')


main()
