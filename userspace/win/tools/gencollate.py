#!/usr/bin/env python3
# SPDX-License-Identifier: EUPL-1.2
"""gencollate.py allkeys.txt > kernel32/collate.h

Sort weights of single characters from the default collation table of the
Unicode Collation Algorithm. Characters that fall apart into others are left
out: the code takes them apart first. Run by hand; the result is in the tree."""
import re
import sys
import unicodedata

BLOCK = 64
w = {}
for l in open(sys.argv[1], encoding='utf-8'):
    m = re.match(r'([0-9A-F]+) +; (.*?) *#', l)
    if not m: continue
    c = int(m.group(1), 16)
    if c > 0xffff or 0xac00 <= c <= 0xd7a3 or 0x4e00 <= c <= 0x9fff or 0x3400 <= c <= 0x4dbf: continue
    if unicodedata.decomposition(chr(c)): continue
    e = re.findall(r'\[([.*])([0-9A-F]+)\.([0-9A-F]+)\.([0-9A-F]+)\]', m.group(2))
    if not e: continue
    v, p, s, t = e[0]
    p, s, t = int(p, 16), int(s, 16), int(t, 16)
    # 15 bits primary, 9 secondary, 5 tertiary, 1 punctuation
    w[c] = p << 16 | s << 6 | t << 1 | (v == '*')
blocks, index = [tuple([0] * BLOCK)], []
for hi in range(0x10000 // BLOCK):
    t = tuple(w.get(hi * BLOCK + i, 0) for i in range(BLOCK))
    if t not in blocks: blocks.append(t)
    index.append(blocks.index(t))
print('/* SPDX-License-Identifier: EUPL-1.2 AND Unicode-3.0 */')
print('/* made by tools/gencollate.py from the Unicode collation table 14.0.0 (see NOTICE); do not edit.')
print(' * primary weight << 16 | secondary << 6 | tertiary << 1 | punctuation; 0 = not in the table */')
print('#define COLLATE_BLOCK %d' % BLOCK)
print('static const WORD collate_index[%d] = {' % len(index))
for i in range(0, len(index), 32): print('\t%s,' % ','.join(map(str, index[i:i + 32])))
print('};')
print('static const DWORD collate[%d] = {' % (len(blocks) * BLOCK))
for b in blocks:
    for i in range(0, BLOCK, 16): print('\t%s,' % ','.join(map(str, b[i:i + 16])))
print('};')
print('%d characters, %d blocks' % (len(w), len(blocks)), file=sys.stderr)
