# shellcheck shell=sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# What ranix-try, ranix-keep, boot-check and the package's own scripts share.
# GRUB's environment block (/boot/grub/grubenv) carries the state, because it is
# the one place both GRUB and the running system can read and write:
#   ranix_pending=start   GRUB started Ranix; nothing has been heard since
#   ranix_pending=login   that Ranix reached the login and has not shut down
#   ranix_pending=secureboot, load   GRUB could not start it (40_ranix)
#   ranix_default=ID      ranix-keep: the menu entry to start by itself
#   ranix_args=...        options for the next start only (ranix-try -- ...)
#   ranix_reported=...    the log in RAM that a report was already made from
RANIX_STATE=/var/lib/ranix-kernel
RANIX_REPORT=/var/log/ranix-kernel/report.txt
RANIX_LOG_RAM='memmap=1M$0x20000000'
GRUBDIR=/boot/grub

say() { printf '%s\n' "$*"; }
die() { printf '%s: %s\n' "${0##*/}" "$*" >&2; exit 1; }
need_root() { [ "$(id -u)" = 0 ] || die "run this as root (sudo ${0##*/})"; }
on_ranix() { grep -q '^Ranix version' /proc/version; }

# The Ranix this package installed
ranix_version() { cat /usr/lib/ranix-kernel/version; }

# One build of the kernel: its version and what its file holds. $STATE/good has
# this line for the build that reached the login here.
build_id() { # VERSION
	[ -f "/boot/ranix-$1" ] && printf '%s %s\n' "$1" "$(sha256sum < "/boot/ranix-$1" | cut -d' ' -f1)"
}
build_is_good() {
	good=$(cat "$RANIX_STATE/good" 2>/dev/null) && [ -n "$good" ] && [ "$good" = "$(build_id "$(ranix_version)")" ]
}

env_get() { grub-editenv "$GRUBDIR/grubenv" list 2>/dev/null | sed -n "s/^$1=//p"; }
env_has() { grub-editenv "$GRUBDIR/grubenv" list 2>/dev/null | grep -q "^$1="; }
env_set() { grub-editenv "$GRUBDIR/grubenv" set "$@"; }
env_unset() { grub-editenv "$GRUBDIR/grubenv" unset "$@"; }

# Secure Boot is on when the firmware's SecureBoot variable ends in 1
secure_boot_on() {
	for v in /sys/firmware/efi/efivars/SecureBoot-*; do
		[ -f "$v" ] && [ "$(od -An -t u1 "$v" | tr -s ' \n' ' ' | sed 's/ $//; s/.* //')" = 1 ] && return 0
	done
	return 1
}

# GRUB writes grubenv in place, through the blocks the file already has. It can
# do that on a plain partition with a file system that keeps a file's blocks
# where they are; not through LVM, RAID or encryption, nor on btrfs or ZFS.
# Prints why it cannot, or nothing.
grubenv_trouble() {
	abstraction=$(grub-probe -t abstraction "$GRUBDIR" 2>/dev/null) || { say "grub-probe cannot tell where $GRUBDIR is"; return; }
	[ -z "$abstraction" ] || { say "$GRUBDIR is on $abstraction"; return; }
	case $(grub-probe -t fs "$GRUBDIR" 2>/dev/null) in
	ext2|fat|xfs) ;;
	*) say "$GRUBDIR is on a $(grub-probe -t fs "$GRUBDIR" 2>/dev/null) file system" ;;
	esac
}

# Ranix is started without an initramfs, so it has to find / by itself
root_trouble() {
	abstraction=$(grub-probe -t abstraction / 2>/dev/null) || { say "grub-probe cannot tell where / is"; return; }
	[ -z "$abstraction" ] || { say "/ is on $abstraction"; return; }
	[ "$(grub-probe -t fs / 2>/dev/null)" = ext2 ] || say "/ is a $(grub-probe -t fs / 2>/dev/null) file system, not ext4"
}

# What has to be true before GRUB may be told to start Ranix by itself
check_startable() {
	version=$(ranix_version)
	[ -f "/boot/ranix-$version" ] || die "/boot/ranix-$version is missing"
	[ -f "$GRUBDIR/grub.cfg" ] || die "this computer does not start with GRUB ($GRUBDIR/grub.cfg is missing)"
	grep -q "'ranix-$version'" "$GRUBDIR/grub.cfg" || die "GRUB's menu has no entry for Ranix $version; run update-grub"
	if secure_boot_on; then
		die "Secure Boot is on. With Secure Boot, the computer starts only kernels signed with a key it trusts, and Ranix is not signed. Nothing was changed. To try Ranix, turn Secure Boot off in the firmware setup of the computer; Linux starts without it as well. (If the disk is encrypted with a key kept in the TPM, have the recovery key ready first.)"
	fi
	why=$(grubenv_trouble)
	[ -z "$why" ] || die "GRUB cannot write its own state here: $why. A start of Ranix could then not be limited to one, and the computer would start it again and again. Nothing was changed. Ranix can still be chosen by hand in GRUB's menu."
	grub-editenv "$GRUBDIR/grubenv" list >/dev/null 2>&1 || [ ! -e "$GRUBDIR/grubenv" ] ||
		die "$GRUBDIR/grubenv is damaged. Nothing was changed. To make a new one: grub-editenv $GRUBDIR/grubenv create"
	why=$(root_trouble)
	[ -z "$why" ] || die "Ranix cannot use the root file system of this computer: $why. Nothing was changed."
}
