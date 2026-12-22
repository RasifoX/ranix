/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── who logged in ───────────────────────────────────────────────────────────
 * pam_loginuid writes /proc/self/loginuid once for each login; getlogin(3)
 * reads it back, systemd-logind names its sessions after sessionid, ps and
 * loginctl show both.
 * ───────────────────────────────────────────────────────────────────────── */
#include <kernel/audit.h>
#include <kernel/capabilities.h>
#include <kernel/errno.h>

static uint32_t last_session;

/* A session number nobody has had: from 1 on, never AUDIT_NONE */
static uint32_t new_session(void)
{
	uint32_t n;
	do n = atomic_fetch_add32(&last_session, 1) + 1; while (n == 0 || n == AUDIT_NONE);
	return n;
}

int audit_set_loginuid(uint32_t kuid)
{
	process_t *me = task_current();
	/* the first login of a task is anybody's to say; changing it is not */
	if (task_loginuid(me) != AUDIT_NONE && !capable_task(me, CAP_AUDIT_CONTROL)) return -EPERM;
	me->sessionid_inv = ~(kuid == AUDIT_NONE ? AUDIT_NONE : new_session());
	me->loginuid_inv  = ~kuid;
	return 0;
}
