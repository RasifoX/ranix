/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * fromunix.c: the functions of ntdll that glibc's threads enter, in the calling
 * convention of ELF code. They are in a file of their own because gcc 12 breaks
 * down over calls into ELF code once it has compiled one of these.
 */
#include "ntdll.h"
#include "fromunix.h"

void enter_thread(void *start, void *arg, void *top, void **save);      /* entry.S */

RX_SYSV void born(void *p)
{
	struct birth *b = p;
	void *start = b->start, *arg = b->arg;
	/* no TEB yet: nothing but the call */
	NTSTATUS st = NtRtxAttachThread(&b->a);
	if (!NT_SUCCESS(st)) {
		b->failed = st;
		InterlockedExchange64((LONG64 *)&b->a.thread, -1);
		futex_wake((volatile LONG *)&b->a.thread, MAXLONG);
		return;
	}
	PTEB t = rx_teb();
	enter_thread(start, arg, t->NtTib.StackBase, &t->RxTls[RXTLS_UNIXSP]);
}

/* never gets a TEB */
RX_SYSV void helper_main(void *arg)
{
	struct mail *m = arg;
	struct helper h = { .run = 1 };
	__asm__("movq %%fs:0, %0" : "=r"(h.fs));
	m->from = &h;
	InterlockedExchange(&m->there, 1);      /* m may be gone from here on */
	futex_wake(&m->there, 1);
	while (h.run) futex_wait(&h.run, 1, NULL);
}
