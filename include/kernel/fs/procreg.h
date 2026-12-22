/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef PROCREG_H
#define PROCREG_H

#include <kernel/vfs.h>
#include <kernel/kout.h>

/* Files of /proc that a subsystem brings itself, while it runs: a protocol's
 * tables in /proc/net, a device's settings below /proc/sys/net. procfs.c keeps
 * the fixed files; it asks here for every name it does not know, and the
 * directories in between exist for as long as something is in them. */
struct net_namespace;
typedef struct proc_entry {
	const char *path;       /* from /proc on: "net/ax25", "sys/net/ax25/ax0/t1_timeout" */
	uint16_t    mode;       /* 0444, 0644 */
	struct net_namespace *ns;   /* there for readers in this network namespace only; NULL: for all */
	/* The whole text. Text past o's room is lost: the reader comes again with more. */
	void (*show)(void *arg, kout_t *o);
	/* One write, copied in, with a NUL after its n bytes: 0 or -errno. */
	int  (*store)(void *arg, char *text, size_t n);
	void       *arg;
	struct proc_entry *next;
} proc_entry_t;

/* The entry and its path stay the caller's, and stay in place until
 * proc_entry_del, which returns when nobody is inside show or store. Both may
 * sleep, and neither may be called from show or store. An entry of a namespace
 * goes before the namespace does; two of them may have the same path. */
void proc_entry_add(proc_entry_t *e);
void proc_entry_del(proc_entry_t *e);

/* A number for store: decimal, with the blanks and newline echo leaves.
 * -EINVAL when it is none, or outside min..max. */
int proc_parse_int(const char *text, long min, long max, long *out);

/* ---- for procfs.c ---- */
/* name in the directory dir ("" for /proc itself, "sys/net"): its inode or NULL */
vfs_inode_t *procreg_lookup(const char *dir, const char *name);
/* The idx-th name that entries bring to dir, next_off set to cookie; -1: no more.
 * has: the names dir lists already, NULL at the end (or NULL: none). */
int procreg_readdir(const char *dir, const char *const *has, uint32_t idx, uint32_t cookie, vfs_dirent_t *out);

#endif
