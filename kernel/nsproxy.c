/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/nsproxy.h>
#include <kernel/proc.h>
#include <kernel/mm/heap.h>
#include <kernel/sync.h>
#include <kernel/poll.h>
#include <kernel/lib/string.h>
#include <kernel/user_namespace.h>
#include <kernel/capabilities.h>

/* The initial namespaces carry Linux's fixed inode numbers (proc_ns.h:
 * PROC_IPC_INIT_INO 0xEFFFFFFF down to MNT_NS_INIT_INO 0xEFFFFFF8): systemd
 * and others tell "not in a container" by /proc/self/ns/pid being
 * 0xEFFFFFFC. With Ranix's own numbers systemd took every boot for a container
 * ("Running in a pid namespace") and started console-getty beside getty@tty1. */
volatile uint32_t uts_proc_event;
struct poll_src uts_proc_src = WAIT_QUEUE_INIT;
void uts_proc_notify(void)
{
	__atomic_add_fetch(&uts_proc_event, 1, __ATOMIC_SEQ_CST);
	poll_src_wake(&uts_proc_src, POLLPRI | POLLERR);
}

uts_namespace_t init_uts_ns = {
	.refcount   = 1,
	.inum       = 0xEFFFFFFEUL,   /* PROC_UTS_INIT_INO */
	.nodename   = "(none)",   /* Linux's default; the system's own init names the machine */
	.domainname = "(none)",
};

static spinlock_t ns_lock = SPINLOCK_INIT;
static unsigned long ns_inum_next = 0xF0000100UL;

unsigned long ns_inum_alloc(void)
{
	uint64_t f = spin_lock_irq(&ns_lock);
	unsigned long v = ns_inum_next++;
	spin_unlock_irq(&ns_lock, f);
	return v;
}

uts_namespace_t *current_uts(void)
{
	process_t *p = task_current();
	return (p && p->uts_ns) ? p->uts_ns : &init_uts_ns;
}

uts_namespace_t *uts_ns_get(uts_namespace_t *ns)
{
	if (!ns) ns = &init_uts_ns;
	if (ns != &init_uts_ns) {
		uint64_t f = spin_lock_irq(&ns_lock);
		ns->refcount++;
		spin_unlock_irq(&ns_lock, f);
	}
	return ns;
}

void uts_ns_put(uts_namespace_t *ns)
{
	if (!ns || ns == &init_uts_ns) return;
	uint64_t f = spin_lock_irq(&ns_lock);
	int last = (--ns->refcount == 0);
	spin_unlock_irq(&ns_lock, f);
	if (last) {
		user_ns_put(ns->user_ns);
		kfree(ns);
	}
}

uts_namespace_t *uts_ns_clone(uts_namespace_t *old, struct user_namespace *owner)
{
	if (!old) old = &init_uts_ns;
	uts_namespace_t *ns = kmalloc(sizeof(*ns));
	if (!ns) return NULL;
	memcpy(ns, old, sizeof(*ns));
	ns->refcount = 1;
	ns->inum = ns_inum_alloc();
	ns->user_ns = user_ns_get(owner);
	return ns;
}

int uts_ns_may_set(void)
{
	uts_namespace_t *ns = current_uts();
	return ns_capable_task(task_current(), ns->user_ns, CAP_SYS_ADMIN);
}

/* ── time namespace ───────────────────────────────────────── */

time_namespace_t init_time_ns = { .refcount = 1, .inum = 0xEFFFFFFAUL };   /* PROC_TIME_INIT_INO */

time_namespace_t *current_time_ns(void)
{
	process_t *p = task_current();
	return (p && p->time_ns) ? p->time_ns : &init_time_ns;
}

time_namespace_t *time_ns_get(time_namespace_t *ns)
{
	if (!ns) ns = &init_time_ns;
	if (ns != &init_time_ns) {
		uint64_t f = spin_lock_irq(&ns_lock);
		ns->refcount++;
		spin_unlock_irq(&ns_lock, f);
	}
	return ns;
}

void time_ns_put(time_namespace_t *ns)
{
	if (!ns || ns == &init_time_ns) return;
	uint64_t f = spin_lock_irq(&ns_lock);
	int last = (--ns->refcount == 0);
	spin_unlock_irq(&ns_lock, f);
	if (last) kfree(ns);
}

time_namespace_t *time_ns_clone(time_namespace_t *old)
{
	if (!old) old = &init_time_ns;
	time_namespace_t *ns = kmalloc(sizeof(*ns));
	if (!ns) return NULL;
	memcpy(ns, old, sizeof(*ns));
	ns->refcount = 1;
	ns->inum = ns_inum_alloc();
	return ns;
}
