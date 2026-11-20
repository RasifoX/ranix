/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* MIPS: no user-readable counter here, so nothing to serve faster than the
 * syscall: the vDSO exports nothing and musl takes the syscall path. */
LINUX_2.6 {
local: *;
};
