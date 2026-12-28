/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef UAPI_DOMAIN_H
#define UAPI_DOMAIN_H

/* What the kernel (kernel/domain.c) and a domain (domain/rt.c) agree on. A
 * domain is code the kernel runs outside itself: at user privilege, in an
 * address space that holds its image, its stack and what it was granted. It is
 * entered with an operation and one argument, and leaves with a result. */

#include <uapi/types.h>

/* The calls a domain may make, by the CPU's system call instruction: a number
 * and up to two arguments. Any other number ends the domain. */
#define DOM_SYS_RETURN   0       /* (result): the operation is over */
#define DOM_SYS_LOG      1       /* (text, length): a kernel log line under the domain's name */
#define DOM_LOG_MAX      120     /* bytes of it that are taken */
#define DOM_SYS_DMA_ON   2       /* (): its device is reset and knows no address of an earlier instance: let it
                                  * reach memory. 0, or a negative errno */

/* Operations. Every instance is first entered with DOM_OP_INIT, its argument
 * the address of the dom_boot_t; a result of 0 says it is ready. An image
 * numbers its own from DOM_OP_FIRST. */
#define DOM_OP_INIT      0
/* These two only test kernels ask for */
#define DOM_OP_BREAK     1       /* a stray write, by the runtime of every image */
#define DOM_OP_LIE       2       /* (which): leave in shared memory what cannot be. 0, or -EINVAL: no such lie */
#define DOM_OP_FIRST     16

/* What a grant is */
#define DOM_GRANT_SHARED 1       /* memory the kernel works on too */
#define DOM_GRANT_DMA    2       /* contiguous memory, its device's address for it in bus */
#define DOM_GRANT_MMIO   3       /* device registers */
#define DOM_GRANT_RO     0x100   /* with one of the above: the domain may only read it */

typedef struct {
	uint64_t va;             /* where the domain sees it */
	uint64_t len;            /* bytes */
	uint64_t bus;            /* the address a device uses for it, 0 when none may */
	uint32_t kind;           /* DOM_GRANT_* */
	uint32_t tag;            /* which one it is, by the name both sides use */
} dom_grant_t;

/* What an instance was granted: one page, read-only to it. The kernel keeps
 * its own list and never reads this one back. */
typedef struct {
	uint32_t    abi;         /* DOM_ABI */
	uint32_t    ngrants;
	dom_grant_t grant[];
} dom_boot_t;
#define DOM_ABI          1

/* A driver in a file of its own (insmod): a domain image with an ELF note that
 * says what it is. Name DOM_NOTE_NAME, type DOM_NOTE_DRIVER, content a
 * dom_driver_t. DOMAIN_DRIVER in domain/rt.h writes it. */
#define DOM_NOTE_NAME    "Ranix"
#define DOM_NOTE_DRIVER  1
#define DOM_DRIVER_IDS   16
#define DOM_DRIVER_NET   1       /* a network card: include/drivers/net/nic.h */
typedef struct {
	uint32_t abi;            /* DOM_ABI */
	uint32_t kind;           /* DOM_DRIVER_* */
	uint32_t bars;           /* bit n: it needs the PCI function's memory region n, granted in this order */
	char     name[24];
	struct { uint16_t vendor, device; } id[DOM_DRIVER_IDS];   /* the functions it drives, vendor 0 after the last */
} dom_driver_t;

/* The self-test image's operations (domain/selftest.c), asked for with
 * PR_RANIX_DOMAIN_TEST. The first ones return; each of the others breaks a
 * rule on purpose, and the domain is stopped for it. */
enum {
	DOMT_PING = DOM_OP_FIRST,    /* arg + 1 */
	DOMT_SPIN,                   /* busy for arg microseconds, then arg */
	DOMT_SHARED,                 /* the words of the shared page summed, the sum left in its last word */
	DOMT_COUNT,                  /* how often this instance was asked: a fresh one says 1 */
	DOMT_LOG,                    /* a line in the kernel log; what the call returned */
	DOMT_SEGMENTS,               /* loads the registers of data segments, which hold the caller's; then as DOMT_PING */
	DOMT_READ_NULL,
	DOMT_READ,                   /* a byte at address arg */
	DOMT_WRITE,                  /* a byte at address arg */
	DOMT_WRITE_CODE,
	DOMT_WRITE_RO,               /* a grant it may only read */
	DOMT_RUN_DATA,
	DOMT_UNDEFINED,              /* an instruction the CPU does not have */
	DOMT_PRIVILEGED,             /* one only the kernel may use: interrupts off */
	DOMT_PORT_IO,
	DOMT_VECTOR,                 /* a vector register, which belongs to the caller */
	DOMT_DIVIDE,
	DOMT_LOOP,
	DOMT_RECURSE,                /* off the end of its stack */
	DOMT_BAD_CALL,               /* a system call number no domain has */
	DOMT_LAST = DOMT_BAD_CALL,
	/* not the image's: the test hook runs arg pings in a row and returns the ns they took */
	DOMT_BENCH = 1000,
	/* nor this one: the address of a kernel word, for DOMT_READ and DOMT_WRITE to fail on */
	DOMT_KERNEL_WORD,
	/* nor this: one of the below to a domain by its name, which with n is in the dom_test_t arg points at */
	DOMT_NAMED,
};
typedef struct {
	char     name[24];
	uint32_t what, n;
} dom_test_t;
enum {
	DOMT_N_BREAK,                /* a stray write inside; in the kernel, where that would be the kernel's end, it is ended for the asking */
	DOMT_N_INTERRUPT,            /* ended at whatever instruction the next interrupt finds it. -EAGAIN: nobody was inside for a second */
	DOMT_N_LIE,                  /* it says what cannot be, the n-th way it knows; -EINVAL past the last */
	DOMT_N_FAIL_STARTS,          /* its next n starts fail */
	DOMT_N_ENTRY,                /* the next call goes to where no CPU can go: the way in itself is refused */
};

#endif
