# SPDX-License-Identifier: EUPL-1.2
# check_num.py WINSTART T_NUM.EXE ucrt|msvcrt [COUNT]: feeds t_num.exe with numbers and compares with exact arithmetic
import random, re, struct, subprocess, sys
from fractions import Fraction

start, exe, kind = sys.argv[1:4]
count = int(sys.argv[4]) if len(sys.argv) > 4 else 40000
ucrt = kind == 'ucrt'
rnd = random.Random(20261222)
bits = lambda d: struct.unpack('<Q', struct.pack('<d', d))[0]
real = lambda b: struct.unpack('<d', struct.pack('<Q', b))[0]
ERANGE = 34

def any_double():
    k = rnd.randrange(8)
    if k == 0: return real(rnd.getrandbits(64))
    if k == 1: return real(rnd.getrandbits(52))                             # subnormal
    if k == 2: return float(rnd.randrange(-10**6, 10**6)) / 2 ** rnd.randrange(12)      # ties
    if k == 3: return float('%de%d' % (rnd.randrange(10**rnd.randrange(1, 18)), rnd.randrange(-30, 30)))
    if k == 4: return rnd.choice([0.0, -0.0, 1.0, 0.5, 1.5, 2.5, 9.5, 99.5, 0.1, 1e22, 1e23, 5e-324, 1.7976931348623157e308, 2.2250738585072014e-308, 123456789.125])
    if k == 5: return rnd.random() * 10 ** rnd.randrange(-10, 20)
    if k == 6: return float(rnd.getrandbits(rnd.randrange(1, 80)))
    return -rnd.random() * 2 ** rnd.randrange(-1000, 1000)

def to_double(fr):                      # correctly rounded, from a Fraction; and errno
    if fr == 0: return 0.0, 0
    try: d = fr.numerator / fr.denominator
    except OverflowError: return float('inf'), ERANGE
    if d == 0: return 0.0, ERANGE
    return d, 0

def to_float(fr):                       # to 24 bits, half to even
    if fr == 0: return 0, 0
    e = 0
    a = abs(fr)
    n, d = a.numerator, a.denominator
    e = n.bit_length() - d.bit_length()
    if Fraction(2) ** e > a: e -= 1
    e = max(e, -126)
    m = a / Fraction(2) ** (e - 23)
    k = m.numerator // m.denominator
    r = m - k
    if r > Fraction(1, 2) or (r == Fraction(1, 2) and k & 1): k += 1
    if k == 1 << 24: k >>= 1; e += 1
    if e > 127: return 0x7f800000, ERANGE
    if k < 1 << 23: return k, ERANGE if k == 0 else 0
    return (e + 127) << 23 | (k & 0x7fffff), 0

def digits_text(d, conv, prec, flags, width):
    """what printf gives; exact value, ties to even in the new runtime and up in the old one"""
    neg = bits(d) >> 63
    a = Fraction(abs(d))
    def fix(v, p):                      # v rounded to p places, as digits
        x = v * 10 ** p
        k = x.numerator // x.denominator
        r = x - k
        if r > Fraction(1, 2) or (r == Fraction(1, 2) and (not ucrt or k & 1)): k += 1
        return k
    def fixed(p):
        s = str(fix(a, p)).rjust(p + 1, '0')
        return s[:-p] + '.' + s[-p:] if p else s
    def expo(p):
        if a == 0: k, e = 0, 0
        else:
            e = len(str(a.numerator)) - len(str(a.denominator))
            while Fraction(10) ** e > a: e -= 1
            while Fraction(10) ** (e + 1) <= a: e += 1
            k = fix(a / Fraction(10) ** e, p)
            if len(str(k)) > p + 1: e += 1; k = fix(a / Fraction(10) ** e, p)
        s = str(k).rjust(p + 1, '0')
        return s[0] + ('.' + s[1:] if p else ''), e
    ex = lambda e: ('e%+03d' if ucrt else 'e%+04d') % e
    if prec is None: prec = 6
    if conv == 'f': s = fixed(prec)
    elif conv == 'e': m, e = expo(prec); s = m + ex(e)
    else:
        p = prec or 1
        m, e = expo(p - 1)
        s = m if e < -4 or e >= p else fixed(p - 1 - e)
        if '#' not in flags and '.' in s: s = s.rstrip('0').rstrip('.')
        if '#' in flags and '.' not in s: s += '.'
        if e < -4 or e >= p: s += ex(e)
    if conv != 'g' and '#' in flags and '.' not in s: s = s.replace('e', '.e') if 'e' in s else s + '.'
    sign = '-' if neg else '+' if '+' in flags else ' ' if ' ' in flags else ''
    if '-' in flags: return (sign + s).ljust(width)
    if '0' in flags: return sign + s.rjust(width - len(sign), '0')
    return (sign + s).rjust(width)

ask, want = [], []
def number_text():
    k = rnd.randrange(6)
    if k == 0: return repr(any_double()).replace('inf', '1').replace('nan', '2')
    if k == 1: return '%d.%de%d' % (rnd.getrandbits(rnd.randrange(1, 100)), rnd.getrandbits(rnd.randrange(1, 100)), rnd.randrange(-340, 320))
    if k == 2:                          # exactly between two doubles, or just beside
        d = abs(any_double())
        if d != d or d in (float('inf'), 0.0) or d > 1e300: d = 1.5
        nxt = real(bits(d) + 1)
        m = (Fraction(d) + Fraction(nxt)) / 2
        p = 0
        while (m * 10 ** p).denominator != 1: p += 1
        s = str((m * 10 ** p).numerator)
        return s + rnd.choice(['', '0' * 5 + '1']).join(['', '']) + 'e-%d' % p if rnd.random() < .5 else s + '0000001e-%d' % (p + 7)
    if k == 3: return rnd.choice(['', '+', '-', '  ']) + rnd.choice(['.5', '5.', '0.000001', '1e5', '1e+5', '1E-5', '000123.4500', '1e', '1e+', '.', 'x', '-', '1.2.3', '12abc', '0', '-0', '1e400', '1e-400', '1e99999999999', '0e99999999999'])
    if k == 4: return '%d' % rnd.getrandbits(rnd.randrange(1, 2000))
    return '%.*e' % (rnd.randrange(0, 40), abs(any_double()) if rnd.random() < .9 else 1.0)
num = re.compile(r'\s*([+-]?)(\d*)(?:\.(\d*))?(?:[eE]([+-]?\d+))?')
def parse(t):
    m = re.match(r'\s*([+-]?)(\d+(?:\.\d*)?|\.\d+)(?:[eE]([+-]?\d+))?', t)
    if not m: return None
    i, _, f = m.group(2).partition('.')
    e = int(m.group(3) or 0) - len(f)
    n = int((i + f) or 0)
    if n == 0: fr = Fraction(0)
    elif e + len(str(n)) > 400: fr = Fraction(10) ** 400
    elif e + len(str(n)) < -400: fr = Fraction(1, 10 ** 400)
    else: fr = Fraction(n) * Fraction(10) ** e
    return m.group(1) == '-', fr, m.end()
for i in range(count):
    t = number_text()
    p = parse(t)
    if p:
        neg, fr, used = p
        d, er = to_double(fr)
        f, ef = to_float(fr)
    else: neg, d, er, f, ef, used = 0, 0.0, 0, 0, 0, 0
    ask.append('d ' + t); want.append('%016x %d %d' % (bits(d) | neg << 63, used, er))
    if ucrt: ask.append('f ' + t); want.append('%08x %d %d' % (f | neg << 31, used, ef))
for i in range(count):
    d = any_double()
    if d != d or d in (float('inf'), -float('inf')): continue
    conv = rnd.choice('efg')
    prec = rnd.choice([None, 0, 1, 2, 3, 6, 9, 15, 16, 17, 18, 20, 30, 60, 340])
    flags = ''.join(c for c in '+ #0-' if rnd.random() < .15)
    width = rnd.choice([0, 0, 0, 5, 20, 40])
    ask.append('p %x %%%s%s%s%s' % (bits(d), flags, width or '', '' if prec is None else '.%d' % prec, conv))
    want.append(digits_text(d, conv, prec, flags, width))
def ints(t, base):
    m = re.match(r'\s*([+-]?)(.*)', t, re.S)
    neg, s = m.group(1) == '-', m.group(2)
    at = m.start(2)
    if base in (0, 16) and s[:2].lower() == '0x' and re.match('[0-9a-fA-F]', s[2:3]): s = s[2:]; at += 2; base = 16
    elif base == 0: base = 8 if s[:1] == '0' else 10
    n = k = 0
    while k < len(s) and s[k].isalnum() and int(s[k], 36) < base: n = n * base + int(s[k], 36); k += 1
    r = []
    for b in (32, 64):
        lim = 2 ** (b - 1)
        x = (max(-n, -lim), n > lim) if neg else (min(n, lim - 1), n > lim - 1)
        r.append((x[0], ERANGE if x[1] else 0))
        big = n >= 2 ** b
        r.append((2 ** b - 1 if big else (-n) % 2 ** b if neg else n, ERANGE if big else 0))
    return ' '.join('%d %d' % x for x in r) + ' %d' % (at + k if k else 0)
for i in range(count // 4):
    base = rnd.choice([0, 0, 2, 8, 10, 10, 10, 16, 16, 36, 7])
    k = rnd.randrange(5)
    if k == 0: t = '%d' % rnd.randrange(-2 ** 33, 2 ** 33)
    elif k == 1: t = '%s0x%x' % (rnd.choice(['', '-', '+']), rnd.getrandbits(rnd.randrange(1, 70)))
    elif k == 2: t = '%d' % rnd.choice([2**31, 2**31-1, -2**31, -2**31-1, 2**32, 2**32-1, 2**63, 2**63-1, -2**63, -2**63-1, 2**64, 2**64-1, -2**64, 0])
    elif k == 3: t = '  0%o' % rnd.getrandbits(rnd.randrange(1, 70))
    else: t = ''.join(rnd.choice('0123456789abcxyzXYZ-+ ') for _ in range(rnd.randrange(1, 12)))
    ask.append('i %d %s' % (base, t)); want.append(ints(t, base))
r = subprocess.run([start, exe], input='\n'.join(ask) + '\n', capture_output=True, text=True, timeout=100)
got = r.stdout.split('\n')[:-1]
bad = 0
for a, w, g in zip(ask, want, got):
    if w != g:
        bad += 1
        if bad <= 12: print('%s\n  want %s\n  got  %s' % (a[:200], w[:200], g[:200]))
if len(got) != len(ask): print('answers: %d of %d, exit %d, %s' % (len(got), len(ask), r.returncode, r.stderr[-500:])); bad += 1
print('%s: %d questions, %d wrong' % (kind, len(ask), bad))
sys.exit(bad != 0)
