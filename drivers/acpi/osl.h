/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef RANIX_ACPI_OSL_H
#define RANIX_ACPI_OSL_H
#include <kernel/sync.h>

/* The address spaces a method reaches (osl.c) */
ACPI_STATUS osl_memory(UINT32 function, ACPI_PHYSICAL_ADDRESS pa, UINT32 bits, UINT64 *value, void *ctx, void *region);
ACPI_STATUS osl_ec_space(UINT32 function, ACPI_PHYSICAL_ADDRESS at, UINT32 bits, UINT64 *value, void *ctx, void *region);
void osl_ec_ports(uint16_t data, uint16_t ctl);
int  osl_ec(void);
int  osl_ec_get(uint16_t *data, uint16_t *ctl);         /* 0: none */

/* The interpreter knows one thread (osl.c): whoever evaluates something holds this. */
extern mutex_t osl_one;
int  osl_running(void);                                 /* the tables are loaded */

/* what the controller says of itself (ec_events.c), on the interpreter's thread */
int  acpi_ec_events_start(const char *path, ACPI_HANDLE dev);
int  acpi_ec_events_look(void);
int  casper_ec_board(void);                             /* its controller is drivers/platform's */
int  acpi_take_events(void);                            /* arch/x86_64/acpi_events.c, both */
void acpi_power_pressed(void);                          /* arch/x86_64/acpi_events.c */

#endif
