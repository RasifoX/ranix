/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef UAPI_RANIX_PRCTL_H
#define UAPI_RANIX_PRCTL_H
/* Ranix-only prctl options. 0x5258xxxx is the "RX" range; asess.h holds 0x52580001. */
#define PR_RANIX_UNAME_LINUX     0x52580010   /* arg2 1: uname/ostype say "Linux" for this process tree, 0: "Ranix" */
#define PR_RANIX_GET_UNAME_LINUX 0x52580011
/* Test kernels only (booted with ranix.test_hooks, else EINVAL): arg2 is a bit set. 1 = swap out
 * the page mprotect or a THP collapse is about to rewrite, just before it does; 2 = pause 200 ms
 * between the hangup and the reader wakeup of a pty master close (tests/ranix_test.sh); 4 = the
 * same between a rename's answer and its dentry update; 8 = the same between a create's (open
 * O_CREAT, mkdir, mknod, symlink) answer and caching the new name; 16 = the same in an unlink or
 * rmdir between detaching the name's dentries and asking the filesystem; 128 = no memory at the first
 * try for a copy of a page table fork shared, where munmap and mprotect may not fail */
#define PR_RANIX_TEST_HOOK       0x52580020
/* Test kernels only, as above; ENOSYS where the arch has no domains: run operation arg2 (DOMT_*,
 * uapi/domain.h) with argument arg3 in the self-test's domain. Its result, or a negative errno. */
#define PR_RANIX_DOMAIN_TEST     0x52580021
#endif
