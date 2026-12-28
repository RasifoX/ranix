/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * unixside32.c: 32-bit programs have no ELF side yet: its functions would have
 * to be called through the gate. Threads come from winstart itself; what needs
 * X11, sound or OpenGL is told that there is none.
 */
#include "ntdll.h"

BOOL g_unixwant;
const rx_unix_t *g_unix;                /* stays 0 */

BOOL unixside_start(void) { return FALSE; }
void unixside_thread(void) { }
void unixside_thread_end(void) { }
EXPORT PVOID NTAPI RtxUnixOpen(const char *name) { (void)name; return NULL; }
EXPORT PVOID NTAPI RtxUnixSym(PVOID lib, const char *name) { (void)lib; (void)name; return NULL; }
