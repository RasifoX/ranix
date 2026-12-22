/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef BCM63XX_UART_H
#define BCM63XX_UART_H
#include <uapi/types.h>

void bcm63xx_uart_setup(uintptr_t kseg1_base);
void bcm63xx_uart_register(void);   /* /dev/ttyS0 */
void bcm63xx_uart_poll(void);   /* RX from the tick */

#endif
