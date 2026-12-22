/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_AUDIT_H
#define KERNEL_AUDIT_H

#include <kernel/proc.h>

/* Who logged in: a task's loginuid (/proc/PID/loginuid) and the number of that
 * login (sessionid). Children inherit both, and su, sudo and exec keep them, so
 * they say who sits behind a process whatever its uid is now. */
#define AUDIT_NONE 0xffffffffu   /* no login, no session */

static inline uint32_t task_loginuid(const process_t *p)  { return ~p->loginuid_inv; }   /* a kuid */
static inline uint32_t task_sessionid(const process_t *p) { return ~p->sessionid_inv; }

/* The caller's login from now on, with a new session number; AUDIT_NONE takes
 * both away. 0, or -EPERM: it has one already and no CAP_AUDIT_CONTROL. */
int audit_set_loginuid(uint32_t kuid);

#endif
