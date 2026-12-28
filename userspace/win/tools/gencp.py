#!/usr/bin/env python3
# SPDX-License-Identifier: EUPL-1.2
"""gencp.py > codepages.h: code page tables for ntdll, from the codecs of Python
(which come from the mapping tables of the Unicode consortium)."""

SINGLE = {437: 'cp437', 737: 'cp737', 775: 'cp775', 850: 'cp850', 852: 'cp852', 855: 'cp855', 857: 'cp857', 858: 'cp858', 860: 'cp860', 861: 'cp861',
          862: 'cp862', 863: 'cp863', 864: 'cp864', 865: 'cp865', 866: 'cp866', 869: 'cp869', 874: 'cp874',
          1250: 'cp1250', 1251: 'cp1251', 1252: 'cp1252', 1253: 'cp1253', 1254: 'cp1254', 1255: 'cp1255', 1256: 'cp1256', 1257: 'cp1257', 1258: 'cp1258',
          20127: 'ascii', 20866: 'koi8_r', 21866: 'koi8_u',
          28591: 'latin_1', 28592: 'iso8859_2', 28593: 'iso8859_3', 28594: 'iso8859_4', 28595: 'iso8859_5', 28596: 'iso8859_6', 28597: 'iso8859_7',
          28598: 'iso8859_8', 28599: 'iso8859_9', 28603: 'iso8859_13', 28605: 'iso8859_15'}
DOUBLE = {932: 'cp932', 936: 'gbk', 949: 'cp949', 950: 'cp950'}


def one(b, codec):
    try:
        s = b.decode(codec)
        return ord(s) if len(s) == 1 and ord(s) < 0x10000 else 0
    except UnicodeDecodeError:
        return 0


def rows(v, out):
    for i in range(0, len(v), 16):
        out.append('\t' + ', '.join('0x%04x' % x for x in v[i:i + 16]) + ',')


def main():
    out = ['/* made by tools/gencp.py; do not edit */']
    for cp, codec in SINGLE.items():
        # bytes without a meaning go to the control character of the same number, as in the best-fit tables
        v = [one(bytes([i]), codec) or i for i in range(256)]
        if cp == 20127:
            v = [i & 127 for i in range(256)]
        if cp == 28591:
            v = list(range(256))
        out.append('static const WCHAR cp%d_high[128] = {' % cp)
        rows(v[128:], out)
        out.append('};')
    for cp, codec in DOUBLE.items():
        lead = []
        body = []
        single = []
        for b in range(256):
            c = one(bytes([b]), codec)
            single.append(c if c or b == 0 else (b if b in (0x80, 0xff, 0xa0, 0xfd, 0xfe) and cp in (932, 936, 949, 950) else 0))
            row = [one(bytes([b, t]), codec) for t in range(0x40, 0x100)] if b >= 0x80 else []
            if any(row):
                lead.append((b, len(body) // 192))
                body += row
        out.append('static const WCHAR cp%d_single[256] = {' % cp)
        rows(single, out)
        out.append('};')
        idx = [0] * 256
        for b, k in lead:
            idx[b] = k + 1
        out.append('static const BYTE cp%d_lead[256] = {' % cp)
        out.append('\t' + ', '.join(map(str, idx)))
        out.append('};')
        out.append('static const WCHAR cp%d_pair[%d][192] = {' % (cp, len(lead)))
        for k in range(len(lead)):
            out.append('{')
            rows(body[k * 192:(k + 1) * 192], out)
            out.append('},')
        out.append('};')
    out.append('static struct page pages[] = {')
    for cp in SINGLE:
        out.append('\t{ .cp = %d, .high = cp%d_high },' % (cp, cp))
    for cp in DOUBLE:
        out.append('\t{ .cp = %d, .single = cp%d_single, .lead = cp%d_lead, .pair = cp%d_pair },' % (cp, cp, cp, cp))
    out.append('};')
    print('\n'.join(out))


main()
