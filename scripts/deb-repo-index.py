#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
"""Index a flat Debian repository: Packages, Packages.gz and Release.

    deb-repo-index.py <repo-dir>      (the .debs are in <repo-dir>/pool)

What dpkg-scanpackages and apt-ftparchive release did for stage-apt.sh, without
either: a build host without dpkg-dev (Casper on Ranix) staged no apt at all, and
the image's apt-install test found no package. Each stanza is the package's own
control file (from dpkg-deb, which the dpkg staging already needs) plus Filename,
Size, MD5sum and SHA256, the fields apt reads from a Packages index."""
import gzip
import hashlib
import os
import subprocess
import sys
import time


def digests(path):
    md5, sha = hashlib.md5(), hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            md5.update(block)
            sha.update(block)
    return md5.hexdigest(), sha.hexdigest()


def stanza(repo, rel):
    path = os.path.join(repo, rel)
    control = subprocess.run(["dpkg-deb", "-f", path], check=True,
                             capture_output=True, text=True).stdout.rstrip("\n")
    md5, sha = digests(path)
    return (control + "\nFilename: %s\nSize: %d\nMD5sum: %s\nSHA256: %s\n"
            % (rel, os.path.getsize(path), md5, sha))


def main():
    repo = sys.argv[1]
    debs = sorted(f for f in os.listdir(os.path.join(repo, "pool")) if f.endswith(".deb"))
    if not debs:
        sys.exit("deb-repo-index: no .deb in %s/pool" % repo)
    text = "\n".join(stanza(repo, "pool/" + d) for d in debs)
    with open(os.path.join(repo, "Packages"), "w") as f:
        f.write(text)
    with gzip.GzipFile(os.path.join(repo, "Packages.gz"), "wb", mtime=0) as f:
        f.write(text.encode())

    lines = ["Date: " + time.strftime("%a, %d %b %Y %H:%M:%S UTC", time.gmtime()), "SHA256:"]
    for name in ("Packages", "Packages.gz"):
        p = os.path.join(repo, name)
        lines.append(" %s %d %s" % (digests(p)[1], os.path.getsize(p), name))
    with open(os.path.join(repo, "Release"), "w") as f:
        f.write("\n".join(lines) + "\n")


if __name__ == "__main__":
    main()
