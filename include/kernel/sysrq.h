/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Ctrl+Alt+Del and the magic SysRq keys, as Linux's kernel/reboot.c
 * (ctrl_alt_del, C_A_D, cad_pid) and drivers/tty/sysrq.c have them. */
#ifndef KERNEL_SYSRQ_H
#define KERNEL_SYSRQ_H

#include <uapi/types.h>

/* kernel.ctrl-alt-del: 1 (the boot default) Ctrl+Alt+Del restarts the
 * machine; 0 it sends SIGINT to cad_pid, which reboot(LINUX_REBOOT_CMD_CAD_OFF)
 * selects (systemd and sysvinit do, and handle the signal). */
extern int sysctl_ctrl_alt_del;
extern pid_t cad_pid;        /* kernel.cad_pid: global pid, 1 by default */
extern int sysctl_sysrq;     /* kernel.sysrq: 0 off, 1 all, else a mask of SYSRQ_ENABLE_* */

void ctrl_alt_del(void);     /* the keymap's Boot key; any context */

/* One SysRq key: from the keyboard (Alt+SysRq+key) kernel.sysrq is
 * checked, from /proc/sysrq-trigger it is not (as Linux). */
void sysrq_handle(int key, int from_keyboard);

/* kernel/rescue.c's worker: sync, then restart or power off, with a reset
 * at the deadline should the sync hang. Any context. */
enum { EMERG_SYNC = 1, EMERG_REBOOT = 2, EMERG_POWEROFF = 3 };
void emergency_act(int act, unsigned grace_s);

/* SIGTERM or SIGKILL to every user process but init (SysRq e, i) */
void task_signal_all_users(int sig);

#endif
