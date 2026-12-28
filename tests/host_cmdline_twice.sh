#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# An option given twice: the later one holds. Runs on the build host.
set -e
cd "$(dirname "$0")/.."
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
awk '/^const char \*cmdline_get\(/ { on = 1 } on' kernel/cmdline.c > "$d/lookup.h"
cc -std=gnu11 -O2 -Wall -Wno-unused-function -DCMDLINE_LOOKUP="\"$d/lookup.h\"" tests/host_cmdline_twice.c -o "$d/t"
"$d/t"
