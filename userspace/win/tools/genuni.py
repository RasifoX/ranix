#!/usr/bin/env python3
# SPDX-License-Identifier: EUPL-1.2
"""genuni.py: write gen/unicode.h: character types (GetStringType), decomposition
and composition (NormalizeString), from the Unicode data of Python."""
import sys
import unicodedata as u

C1 = dict(UPPER=1, LOWER=2, DIGIT=4, SPACE=8, PUNCT=0x10, CNTRL=0x20, BLANK=0x40, XDIGIT=0x80, ALPHA=0x100, DEFINED=0x200)
C2 = {'L': 1, 'R': 2, 'AL': 2, 'EN': 3, 'ES': 4, 'ET': 5, 'AN': 6, 'CS': 7, 'B': 8, 'S': 9, 'WS': 10, 'ON': 11}


def types(c):
    ch = chr(c)
    cat = u.category(ch)
    if 0xd800 <= c < 0xe000: return (0x200, 0, 0x800 if c < 0xdc00 else 0x1000)
    if cat == 'Cn': return (0, 0, 0)
    a = C1['DEFINED']
    if cat in ('Lu', 'Lt'): a |= C1['UPPER'] | C1['ALPHA']
    elif cat == 'Ll' or c in (0xaa, 0xba): a |= C1['LOWER'] | C1['ALPHA']
    elif cat[0] == 'L' or cat == 'Nl': a |= C1['ALPHA']
    elif cat == 'Nd': a |= C1['DIGIT']
    elif cat[0] in 'PS': a |= C1['PUNCT']
    elif cat[0] == 'Z': a |= C1['SPACE'] | (C1['BLANK'] if cat == 'Zs' else 0)
    elif cat == 'Cc': a |= C1['CNTRL'] | (C1['SPACE'] if 9 <= c <= 13 or c == 0x85 else 0) | (C1['BLANK'] if c == 9 else 0)
    elif cat == 'Cf': a |= C1['CNTRL']
    if ch in '0123456789ABCDEFabcdef': a |= C1['XDIGIT']
    b = C2.get(u.bidirectional(ch), 0)
    d = 0
    if cat == 'Mn' and u.combining(ch): d |= 1 if u.combining(ch) != 230 else 2
    if cat[0] == 'S' or (cat[0] == 'P' and c >= 128): d |= 8
    if 0x30a0 <= c <= 0x30ff or 0xff66 <= c <= 0xff9f: d |= 0x10
    if 0x3040 <= c <= 0x309f: d |= 0x20
    if 0xff61 <= c <= 0xffdc: d |= 0x40
    elif 0xff01 <= c <= 0xff60 or 0xffe0 <= c <= 0xffe6: d |= 0x80
    if 0x4e00 <= c <= 0x9fff or 0x3400 <= c <= 0x4dbf or 0xf900 <= c <= 0xfaff or 0x3005 <= c <= 0x3007: d |= 0x100
    if a & C1['ALPHA']: d |= 0x8000
    if c == 0x640: d |= 0x200
    return (a, b, d)


kinds, stage2, stage1 = [], [], []
for hi in range(256):
    row = []
    for lo in range(256):
        t = types(hi << 8 | lo)
        if t not in kinds: kinds.append(t)
        row.append(kinds.index(t))
    if row not in stage2: stage2.append(row)
    stage1.append(stage2.index(row))
assert len(kinds) < 256
ccc2, ccc1 = [], []
for hi in range(256):
    row = [u.combining(chr(hi << 8 | lo)) for lo in range(256)]
    if row not in ccc2: ccc2.append(row)
    ccc1.append(ccc2.index(row))


def rows(name, typ, t):
    print('static const %s %s[%d][256] = {' % (typ, name, len(t)))
    for r in t: print('{%s},' % ','.join(map(str, r)))
    print('};')


print('/* made by tools/genuni.py from the Unicode data %s of Python; do not edit */' % u.unidata_version)
print('static const struct { WORD c1, c2, c3; } type_kinds[%d] = {%s};' % (len(kinds), ','.join('{%d,%d,%d}' % k for k in kinds)))
print('static const BYTE type_stage1[256] = {%s};' % ','.join(map(str, stage1)))
rows('type_stage2', 'BYTE', stage2)
print('static const BYTE ccc_stage1[256] = {%s};' % ','.join(map(str, ccc1)))
rows('ccc_stage2', 'BYTE', ccc2)

# decomposition, one step: from, first, length and kind; the code repeats it
pool, index, dec = [], {}, []
for c in range(0x10000):
    if 0xd800 <= c < 0xe000: continue
    d = u.decomposition(chr(c))
    if not d: continue
    compat = d.startswith('<')
    t = [int(x, 16) for x in d.split() if not x.startswith('<')]
    s = []
    for x in t: s += [x] if x < 0x10000 else [0xd800 + ((x - 0x10000) >> 10), 0xdc00 + ((x - 0x10000) & 0x3ff)]
    k = tuple(s)
    if k not in index:
        index[k] = len(pool)
        pool += s
    dec.append((c, index[k], len(s), compat))
print('static const WCHAR dec_pool[%d] = {%s};' % (len(pool), ','.join(map(str, pool))))
print('static const struct { WCHAR c; WORD at; BYTE n, compat; } dec[%d] = {%s};' % (len(dec), ','.join('{%d,%d,%d,%d}' % d for d in dec)))
comp = []
for c, at, n, compat in dec:
    if not compat and n == 2 and u.normalize('NFC', chr(c)) == chr(c): comp.append((pool[at], pool[at + 1], c))
comp.sort()
print('static const struct { WCHAR a, b, c; } comp[%d] = {%s};' % (len(comp), ','.join('{%d,%d,%d}' % c for c in comp)))
print('%d kinds, %d type rows, %d decompositions, %d compositions' % (len(kinds), len(stage2), len(dec), len(comp)), file=sys.stderr)
