#!/usr/bin/env python3
# SPDX-License-Identifier: EUPL-1.2
"""gencase.py: write ntdll/case.h, the upper and lower case tables for UTF-16
(simple one-to-one mappings of the Unicode character database)."""
import sys


def table(name, fn):
    blocks, index = [], []
    for hi in range(256):
        row = []
        for lo in range(256):
            c = hi << 8 | lo
            u = c if 0xd800 <= c < 0xe000 else None
            if u is None:
                m = fn(chr(c))
                u = ord(m) if len(m) == 1 and ord(m) < 0x10000 else c
            row.append((u - c) & 0xffff)
        t = tuple(row)
        if t not in blocks:
            blocks.append(t)
        index.append(blocks.index(t))
    print('static const unsigned char %s_index[256] = {%s};' % (name, ','.join(map(str, index))))
    print('static const unsigned short %s_delta[%d][256] = {' % (name, len(blocks)))
    for b in blocks:
        print('{%s},' % ','.join(map(str, b)))
    print('};')


def upper(c):
    # Windows leaves these alone: they would map to a different letter's range
    return c if c in '\u0131\u017f' else c.upper()


def lower(c):
    return c if c == '\u0130' else c.lower()


print('/* made by tools/gencase.py from the Unicode data of Python %s; do not edit */' % sys.version.split()[0])
table('upper', upper)
table('lower', lower)
