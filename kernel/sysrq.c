/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Ctrl+Alt+Del and the magic SysRq keys (include/kernel/sysrq.h). The
 * console keyboard reaches here through its keymap (K_BOOT) and the Alt+SysRq
 * prefix (kernel/tty/kbd_model.c); /proc/sysrq-trigger through sysrq_handle.
 * Both run in interrupt context or with locks a sync must not wait under, so
 * whatever writes to disks goes to the rescue worker (kernel/rescue.c). */
#include <kernel/sysrq.h>
#include <kernel/proc.h>
#include <kernel/board.h>
#include <kernel/kprintf.h>
#include <kernel/kprintf.h>
#include <asm/signal.h>

int   sysctl_ctrl_alt_del = 1;   /* Linux C_A_D */
pid_t cad_pid = 1;
int   sysctl_sysrq = 438;        /* Debian's CONFIG_MAGIC_SYSRQ_DEFAULT_ENABLE: sync, remount, reboot, nice, log */

void ctrl_alt_del(void)
{
	if (__atomic_load_n(&sysctl_ctrl_alt_del, __ATOMIC_RELAXED)) {
		kprintf(KERN_WARN "reboot: Ctrl-Alt-Del, restarting\n");
		emergency_act(EMERG_REBOOT, 10);
		return;
	}
	process_t *p = proc_get(__atomic_load_n(&cad_pid, __ATOMIC_RELAXED));
	if (p) task_signal_group(p, SIGINT);   /* Linux kill_cad_pid(SIGINT, 1) */
	proc_put(p);
}

/* Linux's SYSRQ_ENABLE_* bits each key needs */
#define SR_LOG    0x0002
#define SR_SYNC   0x0010
#define SR_SIGNAL 0x0040
#define SR_BOOT   0x0080
#define SR_DUMP   0x0008

static void sr_reboot(int k)   { (void)k; kprintf(KERN_WARN "sysrq: Resetting\n"); board_reset(); }
static void sr_off(int k)      { (void)k; kprintf(KERN_WARN "sysrq: Power Off\n"); emergency_act(EMERG_POWEROFF, 5); }
static void sr_sync(int k)     { (void)k; kprintf(KERN_WARN "sysrq: Emergency Sync\n"); emergency_act(EMERG_SYNC, 0); }
static void sr_term(int k)     { (void)k; kprintf(KERN_WARN "sysrq: Terminate All Tasks\n"); task_signal_all_users(SIGTERM); }
static void sr_kill(int k)     { (void)k; kprintf(KERN_WARN "sysrq: Kill All Tasks\n"); task_signal_all_users(SIGKILL); }
static void sr_crash(int k)    { (void)k; kprintf(KERN_ERR "sysrq: Trigger a crash\n"); kpanic("sysrq triggered crash"); }
static void sr_level(int k)
{
	int n = k - '0';
	klog_set_console_level(klog_level_from_linux(n ? n : 1));
	kprintf(KERN_WARN "sysrq: Changing Loglevel\n");
}
static void sr_help(int k);

static const struct { char key; uint16_t mask; void (*fn)(int); const char *name; } ops[] = {
	{'b', SR_BOOT, sr_reboot, "reboot(b)"},       {'c', SR_DUMP, sr_crash, "crash(c)"},
	{'e', SR_SIGNAL, sr_term, "terminate-all-tasks(e)"}, {'h', 0, sr_help, "help(h)"},
	{'i', SR_SIGNAL, sr_kill, "kill-all-tasks(i)"}, {'o', SR_BOOT, sr_off, "poweroff(o)"},
	{'s', SR_SYNC, sr_sync, "sync(s)"},
	{'0', SR_LOG, sr_level, "loglevel(0-9)"}, {'1', SR_LOG, sr_level, 0}, {'2', SR_LOG, sr_level, 0},
	{'3', SR_LOG, sr_level, 0}, {'4', SR_LOG, sr_level, 0}, {'5', SR_LOG, sr_level, 0},
	{'6', SR_LOG, sr_level, 0}, {'7', SR_LOG, sr_level, 0}, {'8', SR_LOG, sr_level, 0},
	{'9', SR_LOG, sr_level, 0},
};
#define NOPS (int)(sizeof ops / sizeof ops[0])

static void sr_help(int k)
{
	(void)k;
	kprintf(KERN_INFO "sysrq: HELP :");
	for (int i = 0; i < NOPS; i++) if (ops[i].name) kprintf(KERN_CONT " %s", ops[i].name);
	kprintf(KERN_CONT "\n");
}

void sysrq_handle(int key, int from_keyboard)
{
	int en = __atomic_load_n(&sysctl_sysrq, __ATOMIC_RELAXED);
	if (from_keyboard && !en) return;   /* kernel.sysrq 0: the keyboard has none */
	if (key >= 'A' && key <= 'Z') key += 'a' - 'A';
	for (int i = 0; i < NOPS; i++) {
		if (ops[i].key != key) continue;
		if (from_keyboard && en != 1 && ops[i].mask && !(en & ops[i].mask)) {
			kprintf(KERN_INFO "sysrq: This sysrq operation is disabled.\n");
			return;
		}
		ops[i].fn(key);
		return;
	}
	sr_help(key);   /* Linux: an unknown key prints the help */
}
