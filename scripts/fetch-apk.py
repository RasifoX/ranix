#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
"""fetch-apk.py ARCH PACKAGE OUT: download a package of Alpine's main repository.

The version is the one the repository's index names today: a mirror keeps only
the newest build of a stable branch, so a version written down here would stop
downloading with the next one. The file is checked against the index (sha1 of
its control part) and the control part (sha256 of the data) before it becomes
OUT. The index is kept beside OUT for an hour, for the next package.
"""
import base64
import hashlib
import io
import os
import sys
import tarfile
import time
import urllib.request
import zlib

BASE = 'https://dl-cdn.alpinelinux.org/alpine/v3.21/main/'


def get(url):
    with urllib.request.urlopen(url, timeout=60) as r:
        return r.read()


def put(path, data):
    """The whole file or none, whoever else is writing it."""
    part = '%s.%d' % (path, os.getpid())
    with open(part, 'wb') as f:
        f.write(data)
    os.rename(part, path)


def members(data):
    """The gzip members of an apk, as (compressed, plain): signature, control, data."""
    while data:
        z = zlib.decompressobj(31)
        plain = z.decompress(data) + z.flush()
        size = len(data) - len(z.unused_data)
        yield data[:size], plain
        data = data[size:]


def index(arch, path):
    """name -> (version, checksum) of the repository's packages."""
    if not os.path.exists(path) or time.time() - os.path.getmtime(path) > 3600:
        put(path, get(BASE + arch + '/APKINDEX.tar.gz'))
    with tarfile.open(path) as t:
        text = t.extractfile('APKINDEX').read().decode()
    found = {}
    for record in text.split('\n\n'):
        field = dict(line.split(':', 1) for line in record.split('\n') if line[1:2] == ':')
        if 'P' in field:
            found[field['P']] = (field['V'], field['C'])
    return found


def main():
    arch, name, out = sys.argv[1:]
    listing = os.path.join(os.path.dirname(out), 'APKINDEX-' + arch + '.tar.gz')
    version, checksum = index(arch, listing)[name]
    data = get('%s%s/%s-%s.apk' % (BASE, arch, name, version))
    _, control, content = members(data)
    info = tarfile.open(fileobj=io.BytesIO(control[1])).extractfile('.PKGINFO').read().decode()
    want = dict(line.split(' = ', 1) for line in info.split('\n') if ' = ' in line)['datahash']
    if 'Q1' + base64.b64encode(hashlib.sha1(control[0]).digest()).decode() != checksum \
            or hashlib.sha256(content[0]).hexdigest() != want:
        sys.exit('ERROR: %s-%s: the checksum is not the one of the index' % (name, version))
    put(out, data)
    print('[OK] %s-%s for %s' % (name, version, arch))


try:
    main()
except (OSError, KeyError, ValueError) as e:
    sys.exit('ERROR: %s for %s: %r' % (sys.argv[2], sys.argv[1], e))
