#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
"""host_fetchapk.py: scripts/fetch-apk.py against a mirror made here.

A package comes down whole; one with a changed byte does not; two fetches at once
get over an index that names a file the mirror has replaced; and what is no
package ends in an error line, not in a traceback. Prints FAIL lines, then OK.
"""
import base64
import gzip
import hashlib
import http.server
import io
import os
import subprocess
import sys
import tarfile
import tempfile
import threading
import time

TOOL = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts', 'fetch-apk.py')
fails = 0


def check(ok, what):
    global fails
    if not ok:
        fails += 1
        print('FAIL', what)


def tgz(name, data):
    out = io.BytesIO()
    with tarfile.open(fileobj=out, mode='w') as t:
        info = tarfile.TarInfo(name)
        info.size = len(data)
        t.addfile(info, io.BytesIO(data))
    return gzip.compress(out.getvalue())


def package(version):
    """(the file, its checksum in the index)"""
    content = tgz('bin/hello', b'hello ' + version.encode())
    control = tgz('.PKGINFO', ('pkgname = hello\npkgver = %s\narch = x86_64\ndatahash = %s\n'
                               % (version, hashlib.sha256(content).hexdigest())).encode())
    checksum = 'Q1' + base64.b64encode(hashlib.sha1(control).digest()).decode()
    return tgz('.SIGN.RSA.test', b'none') + control + content, checksum


def index(version, checksum):
    return tgz('APKINDEX', ('C:%s\nP:hello\nV:%s\n\n' % (checksum, version)).encode())


files = {}                          # path -> what the mirror has
both = threading.Barrier(2)         # two fetches hear of a missing file together


class Mirror(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        data = files.get(self.path)
        if data is None:
            both.wait(30)
        elif self.path.endswith('APKINDEX.tar.gz'):
            time.sleep(0.5)         # and are at the index together, too
        self.send_response(200 if data is not None else 404)
        self.send_header('Content-Length', str(len(data or b'')))
        self.end_headers()
        self.wfile.write(data or b'')

    def log_message(self, *args):
        pass


def start(*args):
    return subprocess.Popen([sys.executable, '-I', TOOL, *args], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, env=dict(os.environ, APK_MIRROR='http://127.0.0.1:%d/' % server.server_port))


def end(p):
    said = p.communicate(timeout=60)[0]
    return p.returncode, said


server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Mirror)
threading.Thread(target=server.serve_forever, daemon=True).start()
with tempfile.TemporaryDirectory() as d:
    out = os.path.join(d, 'hello.apk')
    new, checksum = package('2-r0')
    files['/x86_64/APKINDEX.tar.gz'] = index('2-r0', checksum)
    files['/x86_64/hello-2-r0.apk'] = new
    r, said = end(start('x86_64', 'hello', out))
    check(r == 0 and open(out, 'rb').read() == new, 'a package: %d %s' % (r, said))
    r, said = end(start('--versions', out))
    check(r == 0 and said == 'hello 2-r0 x86_64\n', 'its version: %d %s' % (r, said))

    # the index of an hour ago names a build that is gone
    old = package('1-r0')[1]
    with open(os.path.join(d, 'APKINDEX-x86_64.tar.gz'), 'wb') as f:
        f.write(index('1-r0', old))
    two = [start('x86_64', 'hello', os.path.join(d, n)) for n in ('a.apk', 'b.apk')]
    for p, n in zip(two, ('a.apk', 'b.apk')):
        r, said = end(p)
        check(r == 0 and open(os.path.join(d, n), 'rb').read() == new, 'two fetches, one old index: %d %s' % (r, said))

    # a byte of the data differs, then a byte of the control part
    for at in (-20, len(new) // 2):
        bad = bytearray(new)
        bad[at] ^= 1
        files['/x86_64/hello-2-r0.apk'] = bytes(bad)
        r, said = end(start('x86_64', 'hello', os.path.join(d, 'c.apk')))
        check(r == 1 and said.startswith('ERROR') and not os.path.exists(os.path.join(d, 'c.apk')),
              'a changed byte: %d %s' % (r, said))

    # what a broken download may have left in the cache
    for what, data in (('empty', b''), ('cut short', new[:len(new) // 3]), ('text', b'<html>not here</html>')):
        with open(out, 'wb') as f:
            f.write(data)
        r, said = end(start('--versions', out))
        check(r == 1 and said.startswith('ERROR') and 'Traceback' not in said, '%s: %d %s' % (what, r, said))
if not fails:
    print('fetchapk: OK')
sys.exit(fails != 0)
