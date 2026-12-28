/* SPDX-License-Identifier: EUPL-1.2 */
/* jump.c: longjmp */
#include "crt.h"
#include <setjmp.h>

DECLSPEC_NORETURN void jump_plain(void *buf, int value);

EXPORT DECLSPEC_NORETURN void __cdecl longjmp(jmp_buf buf, int value)
{
	_JUMP_BUFFER *b = (void *)buf;
	if (!value) value = 1;
	if (!b->Frame) jump_plain(b, value);
	/* __finally blocks and destructors on the way run */
	EXCEPTION_RECORD r = { .ExceptionCode = STATUS_LONGJUMP, .NumberParameters = 1, .ExceptionInformation = { (ULONG_PTR)b } };
	CONTEXT c;
	RtlUnwindEx((void *)b->Frame, (void *)b->Rip, &r, (void *)(ULONG_PTR)value, &c, NULL);
	__builtin_unreachable();
}
