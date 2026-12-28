/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef RANIX_ACPI_OSL_H
#define RANIX_ACPI_OSL_H

/* The address spaces a method reaches (osl.c) */
ACPI_STATUS osl_memory(UINT32 function, ACPI_PHYSICAL_ADDRESS pa, UINT32 bits, UINT64 *value, void *ctx, void *region);
ACPI_STATUS osl_ec_space(UINT32 function, ACPI_PHYSICAL_ADDRESS at, UINT32 bits, UINT64 *value, void *ctx, void *region);
void osl_ec_ports(uint16_t data, uint16_t ctl);
int  osl_ec(void);

#endif
