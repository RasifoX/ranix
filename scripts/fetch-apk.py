#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
"""fetch-apk.py ARCH PACKAGE OUT: download a package of Alpine's main repository.
fetch-apk.py --versions FILE...: name, version and architecture of such files.

The version is the one the repository's index names today: a mirror keeps only
the newest build of a stable branch, so a version written down here would stop
downloading with the next one. The file is checked against the index (sha1 of
its control part) and the control part (sha256 of the data) before it becomes
OUT. The index is kept beside OUT for an hour, for the next package; when it
names a file that is gone meanwhile, a new one is fetched, once. APK_MIRROR in
the environment names another mirror.
"""
import base64
import hashlib
import io
import os
import sys
import tarfile
import time
import urllib.error
import urllib.request
import zlib

BASE = os.environ.get('APK_MIRROR', 'https://dl-cdn.alpinelinux.org/alpine/v3.21/main/')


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


def index(arch, path, new=False):
    """name -> (version, checksum) of the repository's packages; new: as they are now."""
    if new or not os.path.exists(path) or time.time() - os.path.getmtime(path) > 3600:
        put(path, get(BASE + arch + '/APKINDEX.tar.gz'))
    with tarfile.open(path) as t:
        text = t.extractfile('APKINDEX').read().decode()
    found = {}
    for record in text.split('\n\n'):
        field = dict(line.split(':', 1) for line in record.split('\n') if line[1:2] == ':')
        if 'P' in field:
            found[field['P']] = (field['V'], field['C'])
    return found


def pkginfo(control):
    """The control part's description of the package: field -> value."""
    text = tarfile.open(fileobj=io.BytesIO(control)).extractfile('.PKGINFO').read().decode()
    return dict(line.split(' = ', 1) for line in text.split('\n') if ' = ' in line)


def download(arch, name, listing):
    """(version, checksum, file) of the package, by an index no older than the mirror's files."""
    url = BASE + arch + '/' + name + '-%s.apk'
    version, checksum = index(arch, listing)[name]
    try:
        return version, checksum, get(url % version)
    except urllib.error.HTTPError as e:
        if e.code != 404:
            raise
    version, checksum = index(arch, listing, new=True)[name]   # over the old one: another fetch may read it
    return version, checksum, get(url % version)


def fetch(arch, name, out):
    listing = os.path.join(os.path.dirname(out), 'APKINDEX-' + arch + '.tar.gz')
    version, checksum, data = download(arch, name, listing)
    _, control, content = members(data)
    if 'Q1' + base64.b64encode(hashlib.sha1(control[0]).digest()).decode() != checksum \
            or hashlib.sha256(content[0]).hexdigest() != pkginfo(control[1])['datahash']:
        sys.exit('ERROR: %s-%s: the checksum is not the one of the index' % (name, version))
    put(out, data)
    print('[OK] %s-%s for %s' % (name, version, arch))


def versions(files):
    for path in files:
        with open(path, 'rb') as f:
            info = pkginfo(list(members(f.read()))[1][1])
        print(info['pkgname'], info['pkgver'], info['arch'])


try:
    if sys.argv[1] == '--versions':
        versions(sys.argv[2:])
    else:
        fetch(*sys.argv[1:])
except (OSError, EOFError, LookupError, ValueError, tarfile.TarError, zlib.error) as e:   # not a package, or cut short
    sys.exit('ERROR: %s: %r' % (' '.join(sys.argv[1:3]), e))
