#!/usr/bin/env python3
# SPDX-License-Identifier: EUPL-1.2
"""genpow.py > pow10.h: 10^q as 128-bit numbers, rounded down, for the C runtime:
10^q = (hi * 2^64 + lo) * 2^(POW10_EXP(q) - 127), the highest bit of hi is set."""
LOW, HIGH = -345, 345


def log2_10(q):
    return (q * 217706) >> 16


print('/* made by tools/genpow.py; do not edit */')
print('#define POW10_LOW (%d)' % LOW)
print('#define POW10_HIGH %d' % HIGH)
print('#define POW10_EXP(q) (((q) * 217706) >> 16)')
print('static const struct { ULONG64 hi, lo; } pow10_tab[%d] = {' % (HIGH - LOW + 1))
for q in range(LOW, HIGH + 1):
    e = log2_10(q)
    if q >= 0:
        v = 10 ** q
        t = v << (127 - e) if e <= 127 else v >> (e - 127)
    else:
        t = (1 << (127 - e)) // 10 ** -q
    assert t >> 127 == 1, q
    print('\t{ 0x%016xull, 0x%016xull },' % (t >> 64, t & (1 << 64) - 1))
print('};')
