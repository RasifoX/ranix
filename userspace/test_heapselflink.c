/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A kernel heap chunk written after its free so that it links to itself (a
 * list head made empty) must stop the kernel with a report naming who freed
 * it, not send kfree or kmalloc round the free list for ever with interrupts
 * off: 12-20 on Casper that wedged every CPU, and the cross-CPU watchdog panic
 * named no culprit. Test kernels only (ranix.test_hooks): the prctl plants the
 * chunk, so this test ends the machine; the run checks the console for
 * "written after its free". Prints SKIP without the boot flag. */
#include <errno.h>
#include <stdio.h>
#include <sys/prctl.h>

#define PR_RANIX_TEST_HOOK 0x52580020

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	printf("planting\n");
	if (prctl(PR_RANIX_TEST_HOOK, 32, 0, 0, 0) != 0) {
		printf(errno == EINVAL ? "SKIP no ranix.test_hooks\n" : "FAIL prctl errno %d\n", errno);
		return errno == EINVAL ? 0 : 1;
	}
	printf("FAIL the kernel went on after a self-linked free chunk\n");
	return 1;
}
