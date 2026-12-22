/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
LINUX_2.6.39 {
global:
	__kernel_clock_gettime;
	__kernel_gettimeofday;
	__kernel_clock_getres;
	__kernel_rt_sigreturn;
local: *;
};
