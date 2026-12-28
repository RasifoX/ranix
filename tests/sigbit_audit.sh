#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
#
# A signal's bit in a 64-signal set is SIG_BIT(sig) (include/kernel/proc.h),
# never 1UL << (sig - 1) or 1L/1U/1 << ...: long is 32 bits on mips32 and the
# other 32-bit kernels, the shift wraps, and kill(pid, 38) arrived as SIGABRT
# on the modem. Flags a bare shift on any line that mentions a signal set
# (sig, pending, mask, SIG*). Prints the lines; exit 1 if any.
export LC_ALL=C   # [A-Z] has no I in a Turkish locale
cd "$(dirname "$0")/.." || exit 2
one='\b1(U|L|UL|LU)? *<<'
hits=$(grep -rnE "$one *\(?[A-Za-z_]*(sig|SIG)[A-Za-z_]*|(sig_pending|sig_mask|sig_from_valid|sigset|blocked)[^;]*$one" \
	kernel arch include drivers 2>/dev/null | grep -v 'SIG_BIT(sig)' | grep -v 'sigbit-ok' |
	grep -v '^drivers/net/iwx/if_iwxreg.h:')   # OpenBSD's register names, no signals
# The same wrap through the bit builtins: __builtin_ctzl and its kin take an
# unsigned long, so on a 32-bit kernel a 64-bit set lost its upper half
# (sigtimedwait returned 33 for a queued 37). Portable code uses the ll forms;
# linuxkpi's __ffs really is about an unsigned long.
lhits=$(grep -rnE '__builtin_(ctz|clz|popcount|ffs|parity)l\(' kernel drivers include 2>/dev/null |
	grep -v '^drivers/gpu/linuxkpi/' | grep -v 'long-ok')
[ -n "$lhits" ] && hits="$hits${hits:+
}$lhits"
if [ -n "$hits" ]; then
	echo "sigbit_audit: a 64-bit set handled as a word (use SIG_BIT, the ll builtins):"
	echo "$hits"
	exit 1
fi
echo "sigbit_audit: ok"
