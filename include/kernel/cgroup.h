/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef CGROUP_H
#define CGROUP_H

#include <kernel/mm/vm.h>

struct process;
struct vfs_mount;

/* process lifecycle hooks (see kernel/cgroup.c) */
int  cgroup_can_fork(void *cg);       /* the new task's cgroup; charges on success, -1 if at limit */
void cgroup_fork_attach(struct process *child, void *cg);
void cgroup_cancel_fork(void *cg);
/* clone3 CLONE_INTO_CGROUP: the cgroup an open cgroupfs directory names, held
 * (cgroup_put), after the checks a move into it takes; NULL with -errno in
 * *err otherwise (EBADF: not a cgroup directory) */
struct vfs_file;
void *cgroup_fork_target(struct vfs_file *f, int *err);
void cgroup_exit(struct process *p);

void cgroup_register(void);
void cgroup_events_init(void);
int  cgroup_mount(struct vfs_mount *mnt, void *data);

/* memory controller (cg = a process's ->cgroup, void to keep cgroup_t opaque).
 * cg only places a space's first charge; after that the space's cgroup holds. */
int  cgroup_charge_mem(vm_space_t *vm, void *cg, long n);   /* 0 ok, -1 over memory.max */
int  cgroup_charge_fork(vm_space_t *vm, void *cg, long n, long pt);   /* as charge_mem; pt of n: page tables */
void cgroup_uncharge_mem(vm_space_t *vm, long n);   /* freed: the charge and vm's resident size */
void cgroup_unmap_mem(vm_space_t *vm, long n);      /* unmapped, still held elsewhere: resident size only */
void cgroup_uncharge_unmapped(vm_space_t *vm, long n); /* freed after vm unmapped it: the charge only */
void cgroup_note_mapped(vm_space_t *vm, long n);    /* mapped, paid by another (fork): resident size only */
void cgroup_charge_table(vm_space_t *vm);   /* one page-table page; cannot fail */
void cgroup_uncharge_tables(vm_space_t *vm, long n);   /* n page-table pages freed while the space lives */
int  cgroup_charge_file(void **owner, long have, long n);   /* see kernel/cgroup.c */
void *cgroup_current(void);
int  cgroup_charge_to(void *owner, long n, int force);
void cgroup_file_uncharge(void *owner, long n);   /* pages gone, file stays */
void cgroup_file_release(void *owner, long n);   /* the pages freed with the file; owner may be NULL */
void cgroup_vm_release(vm_space_t *vm);     /* last reference gone */
/* memory.swap.current: a page of vm's that goes out moves its charge to swap
 * and back when it comes in, so a cgroup at memory.max makes room by swapping */
void cgroup_swap_out(vm_space_t *vm, long n);
int  cgroup_swap_in_over(vm_space_t *vm, long n);   /* n back from swap would pass memory.max */
void cgroup_swap_in(vm_space_t *vm, long n);
int  cgroup_uncharge_swap(vm_space_t *vm, long n);  /* 1: it was charged as swap */
void *cgroup_mem_over(vm_space_t *vm, void *cg, long n, long *pages);   /* the cgroup a charge of n would exceed, or NULL; by how many pages */
int  cgroup_vm_within(vm_space_t *vm, void *cg);          /* vm is charged inside cg's subtree */
void cgroup_handle_high(void);   /* the current task over memory.high: reclaim, then throttle (may sleep) */
/* the page cache: a page charged to the current task's cgroup, which is held
 * (NULL: the root's, not counted); cgroup_file_release gives it back */
void *cgroup_cache_charge(long n);
void cgroup_cache_uncharge(void *cg, long n);
void *cgroup_cache_over(void *cg, long *pages);
int  cgroup_cache_room(void *cg);   /* a fault over cg's memory.max: its cache makes room, or a wait (may sleep) */   /* the cgroup whose limit the cache must give pages back to */
/* memory.events: what happened in a cgroup's subtree, as Linux's memcg_memory_event */
enum { CG_MEV_LOW, CG_MEV_HIGH, CG_MEV_MAX, CG_MEV_OOM, CG_MEV_OOM_KILL, CG_MEV_OOM_GROUP_KILL, CG_MEV_N };
void cgroup_mem_event(void *cg, int ev);
void cgroup_vm_low_event(vm_space_t *vm);   /* reclaim took from vm in spite of memory.low */
int  cgroup_swap_room(vm_space_t *vm, long n);            /* 0: memory.swap.max keeps n more bytes in */
int  cgroup_vm_protected(vm_space_t *vm, int low);        /* memory.min (low: or memory.low) keeps vm's pages */
int  cgroup_within(const void *task_cg, const void *cg);   /* task_cg is cg or below it */
int  cgroup_oom_group_kill(void *task_cg, void *over_cg); /* memory.oom.group: 1 if a whole cgroup was killed */
void *cgroup_session_create(const char *name, long mem_max, long pids_max, long avail, long reserve);
void cgroup_put(void *cg);
void cgroup_mem_usage(void *cg, long *cur, long *max);
int  cgroup_migrate(void *from, void *to, long n, long stopped, vm_space_t *vm);  /* 0, -1 over pids.max */
int  cgroup_is_in_subtree(void *cg, void *ancestor);  /* 1 if cg == ancestor or below */
void cgroup_oom_kill(void *over_cg);        /* SIGKILL biggest task in subtree (sched.c) */
int  cgroup_freezing(const void *cg);       /* cgroup.freeze is 1 in cg or an ancestor */
/* The task stands still from begin to end, so a freezing cgroup need not wait
 * for it. runs = 0: it goes straight on to user mode, where a freeze stops it. */
void cgroup_stop_begin(struct process *p);
void cgroup_stop_end(struct process *p, int runs);
int  cgroup_cpu_weight(void *cg);           /* cpu.weight (1..10000, 100 = baseline) */

/* cgroup namespace */
struct cgroup_namespace;
extern struct cgroup_namespace init_cgroup_ns;
struct cgroup_namespace *current_cgroup_ns(void);
struct cgroup_namespace *cgroup_ns_get(struct cgroup_namespace *ns);
void                     cgroup_ns_put(struct cgroup_namespace *ns);
struct cgroup_namespace *cgroup_ns_create(void);
unsigned long            cgroup_ns_inum(struct cgroup_namespace *ns);
int  cgroup_proc_path(struct process *p, char *buf, int sz);

struct vfs_file;
struct cgroup_namespace *nsfile_to_cgroup(struct vfs_file *f);

int cgroup_proc_cgroups(char *buf, size_t sz);   /* /proc/cgroups */

#endif
