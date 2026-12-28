/* SPDX-License-Identifier: EUPL-1.2 */
/* table.h: the functions of glibc our ntdll needs, see rx_unix_t in rxabi.h */
#ifndef RANIX_WIN_TABLE_H
#define RANIX_WIN_TABLE_H
#include "rxabi.h"

/* dir = where our DLLs are; the string stays in use */
const rx_unix_t *unix_table(const char *dir);

#endif
