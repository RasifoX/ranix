#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# Make ranix-kernel_VERSION-REVISION_amd64.deb from a built x86_64 kernel:
#   scripts/deb/mkdeb.sh BUILD_DIR VERSION     (make deb)
# Needs ar, tar and xz, not dpkg, so any Linux can make it. The same sources
# give the same bytes: times come from SOURCE_DATE_EPOCH or the last commit.
set -eu
umask 022
build=$(cd "$1" && pwd) version=$2
rev=${DEB_REVISION:-1}
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../.." && pwd)
stage=$build/deb
root=$stage/root
name=ranix-kernel_$version-${rev}_amd64.deb
: "${SOURCE_DATE_EPOCH:=$(git -C "$top" log -1 --format=%ct 2>/dev/null || date +%s)}"

rm -rf "$stage"
mkdir -p "$root/usr/lib" "$stage/control"
make -s -C "$top" ARCH=x86_64 DESTDIR="$root" INSTALL_PATH=/boot install modules_install
[ ! -d "$build/module-kit" ] || make -s -C "$top" ARCH=x86_64 DESTDIR="$root" module_kit_install   # for ranix-nvidia
mv "$root/lib/modules" "$root/usr/lib/modules"    # /lib is a link to usr/lib
rmdir "$root/lib"

put() { install -D -m "$1" "$2" "$root/$3"; }
put 755 "$top/scripts/grub/40_ranix" etc/grub.d/42_ranix
put 755 "$here/06_ranix" etc/grub.d/06_ranix
put 644 "$here/99-ranix-kernel.cfg" etc/default/grub.d/99-ranix-kernel.cfg
put 755 "$here/ranix-try" usr/sbin/ranix-try
put 755 "$here/ranix-keep" usr/sbin/ranix-keep
put 644 "$here/common.sh" usr/lib/ranix-kernel/common.sh
put 755 "$here/boot-check" usr/lib/ranix-kernel/boot-check
put 755 "$top/scripts/ranix-lastlog.py" usr/lib/ranix-kernel/ranix-lastlog.py
put 644 "$here/ranix-boot-check.service" usr/lib/systemd/system/ranix-boot-check.service
echo "$version" > "$root/usr/lib/ranix-kernel/version"
chmod 644 "$root/usr/lib/ranix-kernel/version"
mkdir -p "$root/usr/lib/systemd/system/multi-user.target.wants"
ln -s ../ranix-boot-check.service "$root/usr/lib/systemd/system/multi-user.target.wants/"
put 644 "$top/docs/PACKAGE.md" usr/share/doc/ranix-kernel/README.md
put 644 "$top/docs/BOOT.md" usr/share/doc/ranix-kernel/BOOT.md
put 644 "$top/LICENSE" usr/share/doc/ranix-kernel/copyright

cat > "$stage/control/control" <<EOF
Package: ranix-kernel
Version: $version-$rev
Architecture: amd64
Maintainer: RasifoX <RasifoX@users.noreply.github.com>
Installed-Size: $(du -sk "$root" | cut -f1)
Depends: grub-common, grub2-common, systemd, python3
Section: kernel
Priority: optional
Homepage: https://ranix.org
Description: Ranix kernel, to try beside Linux
 Puts the Ranix kernel next to the installed Linux, which stays the default.
 ranix-try starts it once, ranix-keep makes it the default after a start that
 worked, and purging the package leaves the computer as it was.
EOF
printf '/%s\n' etc/grub.d/42_ranix etc/grub.d/06_ranix etc/default/grub.d/99-ranix-kernel.cfg > "$stage/control/conffiles"
(cd "$root" && find . -type f ! -path './etc/*' | sed 's,^\./,,' | LC_ALL=C sort | xargs md5sum) > "$stage/control/md5sums"
for s in postinst postrm; do install -m 755 "$here/$s" "$stage/control/$s"; done
sed "s/@BOOT_KB@/$(du -sk "$root/boot" | cut -f1)/" "$here/preinst" > "$stage/control/preinst"
chmod 755 "$stage/control/preinst"

pack() { tar -C "$1" --sort=name --owner=0 --group=0 --numeric-owner --mtime="@$SOURCE_DATE_EPOCH" --format=gnu -cf - . | xz -6 -T1 > "$2"; }
pack "$stage/control" "$stage/control.tar.xz"
pack "$root" "$stage/data.tar.xz"
echo 2.0 > "$stage/debian-binary"
rm -f "$build/$name"
(cd "$stage" && ar rcD "../$name" debian-binary control.tar.xz data.tar.xz)
echo "  DEB     $build/$name"
