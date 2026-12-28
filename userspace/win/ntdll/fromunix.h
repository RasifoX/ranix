/* SPDX-License-Identifier: EUPL-1.2 */
/* fromunix.h: what thread.c and unixside.c hand to the glibc threads they make */
#ifndef RANIX_WIN_FROMUNIX_H
#define RANIX_WIN_FROMUNIX_H

/* a thread that becomes a Windows thread */
struct birth {
	RTX_ATTACH a;                   /* a.thread is stored last: then the creator goes on and this memory is gone */
	void *start, *arg;
	volatile LONG failed;
};
RX_SYSV void born(void *);

/* a thread that only lends its thread block */
struct helper { volatile LONG run; ULONG64 fs; };
struct mail { struct helper *from; volatile LONG there; };
RX_SYSV void helper_main(void *);

#endif
