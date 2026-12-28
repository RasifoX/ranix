/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef DRIVERS_GPU_NVIDIA_NV_RM_H
#define DRIVERS_GPU_NVIDIA_NV_RM_H

/* NVIDIA's own open kernel modules' core, started on the cards it knows
 * (drivers/gpu/nvidia/rm, built as nvidia.ko). With no such card: nothing. */
void nv_rm_init(void);

#endif
