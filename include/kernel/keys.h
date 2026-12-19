/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The kernel key retention service (kernel/keys.c): add_key, request_key,
 * keyctl, /proc/keys and /proc/key-users, as Linux's security/keys. */
#ifndef KERNEL_KEYS_H
#define KERNEL_KEYS_H

#include <uapi/types.h>

struct key;
struct process;

long sys_add_key(const char *type, const char *desc, const void *payload, size_t plen, int32_t ring);
long sys_request_key(const char *type, const char *desc, const char *callout, int32_t dest);
long sys_keyctl(int op, unsigned long a2, unsigned long a3, unsigned long a4, unsigned long a5);

/* The task's keyrings across its life: fork and clone share the session
 * keyring, a thread also the process keyring; exec drops the thread and
 * process keyrings; release (exit, or a half-made child) drops them all. */
void keys_fork(struct process *child, struct process *parent, int thread);
void keys_exec(struct process *p);
void keys_release(struct process *p);

/* /proc/keys and /proc/key-users: the length written, sz when it did not fit */
int keys_proc_keys(char *buf, size_t sz);
int keys_proc_users(char *buf, size_t sz);

/* /proc/sys/kernel/keys: maxkeys, maxbytes, root_maxkeys, root_maxbytes,
 * gc_delay, persistent_keyring_expiry */
#define KEYS_SYSCTL_N 6
extern int keys_sysctl[KEYS_SYSCTL_N];

#endif
