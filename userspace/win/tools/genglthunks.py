#!/usr/bin/env python3
# SPDX-License-Identifier: EUPL-1.2
"""genglthunks.py GLAPI.TXT OUTDIR PARTS: the OpenGL entry points of opengl32.dll.

A Windows program calls OpenGL with the Windows calling convention, the system's
OpenGL has the System V one. Each thunk is a C function that calls through a
slot; the compiler writes the conversion. OpenGL 1.1 is exported by name, the
rest is what wglGetProcAddress gives out. OUTDIR gets glthunks_table.c and the
thunks in PARTS files, so that they compile side by side.
"""
import sys

CTYPE = {'v': 'void', 'i': 'unsigned', 'c': 'signed char', 'C': 'unsigned char', 's': 'short', 'S': 'unsigned short', 'l': 'unsigned long long', 'f': 'float', 'd': 'double'}
# written by hand in opengl32.c
SPECIAL = {'glFlush', 'glFinish', 'glGetPointerv', 'glGetPointervEXT', 'glGetPointervKHR', 'glDebugMessageCallback', 'glDebugMessageCallbackARB',
           'glDebugMessageCallbackKHR', 'glDebugMessageCallbackAMD'}


def old(providers):
    return any(p in ('1.0', '1.1') for p in providers.split(','))


def main():
    rows = [l.split() for l in open(sys.argv[1]) if l.strip() and l[0] != '#']
    rows.sort(key=lambda r: r[0].encode())
    head = ['/* made by tools/genglthunks.py from glapi.txt */', '#include "opengl32.h"', '']
    parts = int(sys.argv[3])
    first = [r for r in rows if old(r[3])]
    order = {r[0]: i for i, r in enumerate(first + [r for r in rows if not old(r[3])])}
    out = [list(head) for _ in range(parts)]
    table = head + ['void *gl_slot[%d] = { [0 ... %d] = gl_nothing };' % (len(rows), len(rows) - 1), '']
    for n, (name, ret, args, providers) in enumerate(rows):
        types = [CTYPE[a] for a in args] if args != '-' else []
        params = ', '.join('%s %s' % (t, chr(97 + i)) for i, t in enumerate(types)) or 'void'
        table.append('%s %s(%s);' % (CTYPE[ret], name, params))
        if name in SPECIAL:
            continue
        call = '((%s (RX_SYSV *)(%s))gl_slot[%d])(%s)' % (CTYPE[ret], ', '.join(types) or 'void', order[name], ', '.join(chr(97 + i) for i in range(len(types))))
        out[n % parts].append('%s%s %s(%s) { %s%s; }' % ('EXPORT ' if old(providers) else '', CTYPE[ret], name, params, '' if ret == 'v' else 'return ', call))
    table += ['', 'const struct gl_entry gl_entries[] = {']
    for name, ret, args, providers in rows:
        table.append('\t{ "%s", "%s", %s, %d },' % (name, providers, name, order[name]))
    table += ['};', 'const unsigned gl_nentries = %d, gl_nexported = %d;' % (len(rows), len(first))]
    for i, lines in enumerate([table] + out):
        open('%s/glthunks_%s.c' % (sys.argv[2], i - 1 if i else 'table'), 'w').write('\n'.join(lines) + '\n')


main()
