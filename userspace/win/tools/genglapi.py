#!/usr/bin/env python3
# SPDX-License-Identifier: EUPL-1.2
"""genglapi.py GL.XML > opengl32/glapi.txt: every OpenGL function in one line.

    name result arguments providers

Run by hand when the Khronos registry has new functions; the build reads only
glapi.txt. Types are what the calling convention sees: v nothing, i 32-bit
integer, c/C signed/unsigned 8-bit, s/S signed/unsigned 16-bit, l 64-bit integer
or pointer, f float, d double. Providers: "1.3" = OpenGL 1.3, "es3.0" = OpenGL ES
3.0, anything else an extension.
"""
import sys
import xml.etree.ElementTree as ET

TYPES = {
    'GLenum': 'i', 'GLint': 'i', 'GLuint': 'i', 'GLsizei': 'i', 'GLbitfield': 'i', 'GLfixed': 'i', 'GLclampx': 'i', 'GLhandleARB': 'i',
    'GLboolean': 'C', 'GLubyte': 'C', 'GLbyte': 'c', 'GLchar': 'c', 'GLshort': 's', 'GLushort': 'S', 'GLhalfNV': 'S',
    'GLfloat': 'f', 'GLclampf': 'f', 'GLdouble': 'd', 'GLclampd': 'd',
    'GLint64': 'l', 'GLuint64': 'l', 'GLint64EXT': 'l', 'GLuint64EXT': 'l', 'GLintptr': 'l', 'GLsizeiptr': 'l', 'GLintptrARB': 'l', 'GLsizeiptrARB': 'l',
    'GLsync': 'l', 'GLvdpauSurfaceNV': 'l', 'GLeglImageOES': 'l', 'GLeglClientBufferEXT': 'l',
    'GLDEBUGPROC': 'l', 'GLDEBUGPROCARB': 'l', 'GLDEBUGPROCKHR': 'l', 'GLDEBUGPROCAMD': 'l', 'GLVULKANPROCNV': 'l',
}


def code(node):
    text = ''.join(node.itertext())
    if '*' in text or '[' in text:
        return 'l'
    t = node.find('ptype')
    if t is None:
        return 'v'
    return TYPES[t.text]


def main():
    root = ET.parse(sys.argv[1]).getroot()
    commands = {}
    for c in root.find('commands'):
        proto = c.find('proto')
        commands[proto.find('name').text] = (code(proto), ''.join(code(p) for p in c.findall('param')) or '-')
    providers = {}

    def add(node, what):
        for r in node.findall('require'):
            for c in r.findall('command'):
                p = providers.setdefault(c.get('name'), [])
                if what not in p:
                    p.append(what)

    for f in root.findall('feature'):
        api = f.get('api')
        if 'gl' in api.split('|'):
            add(f, f.get('number'))
        elif api in ('gles1', 'gles2'):
            add(f, 'es' + f.get('number'))
    for e in root.find('extensions'):
        if set(e.get('supported').split('|')) & {'gl', 'glcore', 'gles1', 'gles2'}:
            add(e, e.get('name'))
    print('# OpenGL functions: name, result, arguments, providers. Made by tools/genglapi.py from the Khronos')
    print('# OpenGL registry (gl.xml, Copyright 2013-2026 The Khronos Group Inc., Apache-2.0).')
    for name in sorted(providers):
        ret, args = commands[name]
        print(name, ret, args, ','.join(providers[name]))


main()
