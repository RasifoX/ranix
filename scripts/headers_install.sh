#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# Install Ranix's user ABI headers (include/uapi) for userspace, as <ranix/*.h>:
#   scripts/headers_install.sh SRC_DIR DST_DIR
# These are only what Ranix adds to the Linux ABI. A C library is built against
# the Linux 6.6 UAPI headers (linux-libc-dev and the like), which Ranix keeps.
# - uapi/types.h is left out: it is the kernel's own fixed-width types, which
#   would clash with the C library's; an installed header takes <stdint.h>.
# - #include <uapi/X.h> becomes #include <ranix/X.h>.
# - A header that uses uintN_t without including anything for it gets
#   #include <stdint.h> after its include guard, so each one compiles alone.
set -eu
src=$1
dst=$2
mkdir -p "$dst"
n=0
for f in "$src"/*.h; do
	name=$(basename "$f")
	[ "$name" = types.h ] && continue
	need=0
	if grep -Eq 'u?int(8|16|32|64)_t' "$f" && ! grep -q '#include <uapi/types.h>' "$f"; then
		need=1
	fi
	sed -e 's|^#include <uapi/types\.h>|#include <stdint.h>|' \
	    -e 's|^#include <uapi/\([a-z0-9_]*\.h\)>|#include <ranix/\1>|' "$f" |
	awk -v need="$need" '
		{ print }
		need && !done && /^#define _?UAPI_[A-Z0-9_]*_H[ \t]*$/ { print "#include <stdint.h>"; done = 1 }
	' > "$dst/$name.tmp"
	chmod 0644 "$dst/$name.tmp"
	mv "$dst/$name.tmp" "$dst/$name"
	echo "  HDRINST $dst/$name"
	n=$((n + 1))
done
echo "[OK] $n headers in $dst"
