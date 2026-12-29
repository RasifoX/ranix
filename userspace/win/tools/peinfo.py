#!/usr/bin/env python3
# SPDX-License-Identifier: EUPL-1.2
"""peinfo.py: read PE32+ files (Microsoft PE/COFF specification).

  peinfo.py imports FILE...              imported functions, grouped by DLL
  peinfo.py exports FILE...              exported names
  peinfo.py missing DLLDIR FILE...       imports of FILE... that no DLL in DLLDIR
                                         (or beside the file) exports
"""
import os
import struct
import sys


class PE:
    def __init__(self, path):
        self.path = path
        self.d = d = open(path, 'rb').read()
        if d[:2] != b'MZ':
            raise ValueError('no MZ header')
        off = struct.unpack_from('<I', d, 0x3c)[0]
        if d[off:off + 4] != b'PE\0\0':
            raise ValueError('no PE header')
        self.machine, nsec, self.stamp, _, _, optsize, self.chars = struct.unpack_from('<HHIIIHH', d, off + 4)
        opt = off + 24
        self.magic = struct.unpack_from('<H', d, opt)[0]
        self.plus = self.magic == 0x20b
        self.entry = struct.unpack_from('<I', d, opt + 16)[0]
        self.base = struct.unpack_from('<Q' if self.plus else '<I', d, opt + (24 if self.plus else 28))[0]
        self.subsystem = struct.unpack_from('<H', d, opt + 68)[0]
        ddoff = opt + (112 if self.plus else 96)
        ndd = struct.unpack_from('<I', d, ddoff - 4)[0]
        self.dirs = [struct.unpack_from('<II', d, ddoff + 8 * i) for i in range(min(ndd, 16))]
        self.dirs += [(0, 0)] * (16 - len(self.dirs))
        self.sections = []
        for i in range(nsec):
            s = opt + optsize + 40 * i
            name = d[s:s + 8].rstrip(b'\0').decode('latin1')
            vsize, va, rsize, raw = struct.unpack_from('<IIII', d, s + 8)
            self.sections.append((name, va, max(vsize, rsize), raw, rsize, struct.unpack_from('<I', d, s + 36)[0]))

    def off(self, rva):
        for _, va, size, raw, rsize, _ in self.sections:
            if va <= rva < va + size:
                return raw + rva - va if rva - va < rsize else None
        return rva

    def cstr(self, rva):
        o = self.off(rva)
        return self.d[o:self.d.index(b'\0', o)].decode('latin1')

    def thunks(self, rva):
        o, size, top = self.off(rva), 8 if self.plus else 4, 1 << (63 if self.plus else 31)
        while True:
            v = int.from_bytes(self.d[o:o + size], 'little')
            if not v:
                return
            yield '#%d' % (v & 0xffff) if v & top else self.cstr((v & 0x7fffffff) + 2)
            o += size

    def imports(self):
        out = {}
        rva, _ = self.dirs[1]
        if rva:
            o = self.off(rva)
            while True:
                ilt, _, _, name, iat = struct.unpack_from('<IIIII', self.d, o)
                if not name:
                    break
                out.setdefault(self.cstr(name).lower(), []).extend(self.thunks(ilt or iat))
                o += 20
        return out

    def delay_imports(self):
        out = {}
        rva, _ = self.dirs[13]
        if rva:
            o = self.off(rva)
            while True:
                attr, name, _, _, names = struct.unpack_from('<IIIII', self.d, o)
                if not name:
                    break
                if attr & 1:
                    out.setdefault(self.cstr(name).lower(), []).extend(self.thunks(names))
                o += 32
        return out

    def exports(self):
        """name -> forwarder string or None; ordinals as '#n'"""
        out = {}
        rva, size = self.dirs[0]
        if not rva:
            return out
        o = self.off(rva)
        base, nfun, nname, funs, names, ords = struct.unpack_from('<IIIIII', self.d, o + 16)
        fo = self.off(funs)
        addr = struct.unpack_from('<%dI' % nfun, self.d, fo) if nfun else ()
        for i, a in enumerate(addr):
            if a:
                out['#%d' % (base + i)] = self.cstr(a) if rva <= a < rva + size else None
        if nname:
            no, oo = self.off(names), self.off(ords)
            for i in range(nname):
                n = self.cstr(struct.unpack_from('<I', self.d, no + 4 * i)[0])
                a = addr[struct.unpack_from('<H', self.d, oo + 2 * i)[0]]
                out[n] = self.cstr(a) if rva <= a < rva + size else None
        return out


# API set contract prefix -> the DLL that plays it here (keep in step with ntdll/apiset.c)
APISETS = [
    ('api-ms-win-crt-', 'ucrtbase.dll'),
    ('api-ms-win-core-registry-', 'advapi32.dll'),
    ('api-ms-win-security-', 'advapi32.dll'),
    ('api-ms-win-shcore-', 'shcore.dll'),
    ('api-ms-win-eventing-', 'advapi32.dll'),
    ('api-ms-win-core-com-', 'ole32.dll'),
    ('api-ms-win-core-winrt-', 'combase.dll'),
    ('api-ms-win-core-shlwapi-', 'shlwapi.dll'),
    ('api-ms-win-core-version-', 'version.dll'),
    ('api-ms-win-core-path-', 'kernel32.dll'),
    ('api-ms-win-core-rtlsupport-', 'ntdll.dll'),
    ('api-ms-win-core-', 'kernel32.dll'),
]


def apiset(name):
    for prefix, dll in APISETS:
        if name.startswith(prefix):
            return dll
    return name


def missing(dlldir, files):
    cache = {}

    def exports(dll, beside):
        key = (dll, beside)
        if key not in cache:
            cache[key] = None
            for d in (dlldir, beside):
                p = {f.lower(): f for f in os.listdir(d)} if os.path.isdir(d) else {}
                if dll in p:
                    cache[key] = set(PE(os.path.join(d, p[dll])).exports())
                    break
        return cache[key]

    want = {}
    for f in files:
        try:
            pe = PE(f)
        except (ValueError, OSError, struct.error):
            continue
        for late, table in ((0, pe.imports()), (1, pe.delay_imports())):
            for dll, names in table.items():
                real = apiset(dll)
                have = exports(real, os.path.dirname(os.path.abspath(f)))
                for n in names:
                    if have is None or n not in have:
                        want.setdefault((real, n), set()).add(os.path.basename(f) + ('(delay)' if late else ''))
    return want


def main(argv):
    if len(argv) < 3:
        sys.exit(__doc__)
    if argv[1] == 'imports':
        for f in argv[2:]:
            pe = PE(f)
            print('%s: machine %#x subsystem %d base %#x' % (f, pe.machine, pe.subsystem, pe.base))
            for late, table in (('', pe.imports()), (' (delay)', pe.delay_imports())):
                for dll, names in sorted(table.items()):
                    print('  %s%s: %s' % (dll, late, ' '.join(names)))
    elif argv[1] == 'exports':
        for f in argv[2:]:
            for n, fwd in PE(f).exports().items():
                print(n + (' -> ' + fwd if fwd else ''))
    elif argv[1] == 'missing':
        by = {}
        for (dll, n), users in missing(argv[2], argv[3:]).items():
            by.setdefault(dll, []).append((n, users))
        for dll, l in sorted(by.items()):
            print('%s (%d)' % (dll, len(l)))
            for n, users in sorted(l):
                print('    %-50s %s' % (n, ' '.join(sorted(users)[:4]) + (' +%d' % (len(users) - 4) if len(users) > 4 else '')))
    else:
        sys.exit(__doc__)


if __name__ == '__main__':
    main(sys.argv)
