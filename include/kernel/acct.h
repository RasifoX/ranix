/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* BSD process accounting (acct(2)): a record for every process that ends,
 * appended to the file acct named, one file per pid namespace. */
#ifndef KERNEL_ACCT_H
#define KERNEL_ACCT_H

struct process;
struct pid_namespace;
struct vfs_file;

/* Account into f from now on (NULL: stop) for p's pid namespace; the
 * namespace takes over the caller's reference to f. */
void acct_set(struct process *p, struct vfs_file *f);
/* The last task of p's thread group is ending: write its record, in p's pid
 * namespace and every one above it. p's memory is still mapped. */
void acct_group_exit(struct process *p);
/* A pid namespace is freed: close its accounting file. */
void acct_ns_release(struct pid_namespace *ns);

#endif
