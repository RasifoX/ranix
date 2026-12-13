#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# /etc/os-release for the Ranix images, with the version gen_ksyms.sh sets.
here=$(dirname "$0")
v=$(grep 'ranix_version\[\]' "$here/gen_ksyms.sh" | cut -d'"' -f3 | tr -d '\\')
printf 'NAME="Ranix"\n'
printf 'PRETTY_NAME="Ranix %s"\n' "$v"
printf 'ID=ranix\n'
printf 'VERSION_ID="%s"\n' "$v"
printf 'HOME_URL="https://ranix.org/"\n'
printf 'BUG_REPORT_URL="https://github.com/RasifoX/ranix/issues"\n'
