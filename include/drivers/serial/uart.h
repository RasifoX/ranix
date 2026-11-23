/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef UART_H
#define UART_H

#include <uapi/types.h>

void uart_init(void);
void uart_putc(char c);
char uart_getc(void);
int  uart_has_data(void);
/* A program's console output, '\n' as "\r\n". A driver with an interrupt-driven
 * transmitter queues it and returns; may_sleep: the caller may wait for room
 * (not from an interrupt). kernel/optional.c has the polled default. */
void uart_tty_write(const char *s, size_t n, int may_sleep);

#endif
