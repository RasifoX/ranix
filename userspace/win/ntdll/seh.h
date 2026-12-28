/* SPDX-License-Identifier: EUPL-1.2 */
/* seh.h: dispatch.c and its half for one width: the tables of 64-bit code there, the list of 32-bit code in seh32.c */
#ifndef RANIX_WIN_SEH_H
#define RANIX_WIN_SEH_H

#define EH_UNWINDING    0x02
#define EH_EXIT_UNWIND  0x04
#define EH_STACK_BAD    0x08
#define EH_NESTED       0x10
#define EH_TARGET       0x20
#define EH_COLLIDED     0x40
#define EH_UNWIND_ANY   (EH_UNWINDING | EH_EXIT_UNWIND)

hidden void raise_code(NTSTATUS, EXCEPTION_RECORD *);
BOOLEAN NTAPI RtlDispatchException(EXCEPTION_RECORD *, CONTEXT *);
#ifndef _WIN64
hidden BOOL walk(EXCEPTION_RECORD *, CONTEXT *);
#endif

#endif
