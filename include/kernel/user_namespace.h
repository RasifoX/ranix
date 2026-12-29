/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef USER_NAMESPACE_H
#define USER_NAMESPACE_H

#include <uapi/types.h>

/*
 * User namespaces (Linux kuid model). Credentials are stored as kuids — the
 * uid as seen in the initial namespace (= what the rest of the kernel and the
 * filesystem use). A user namespace defines a mapping between its own uid/gid
 * numbers and kuids; getuid/stat translate kuid->ns via from_kuid, while
 * setuid and ownership translate ns->kuid via make_kuid. Permission checks
 * compare kuids directly, so they are namespace-independent.
 *
 * A new user namespace starts with an empty map (everything reads as the
 * overflow id 65534) until /proc/<pid>/uid_map and gid_map are written. The
 * creator becomes all-powerful inside its own namespace — the basis of
 * rootless containers (uid 0 inside, an unprivileged kuid outside).
 */
#define IDMAP_MAX 340         /* lines of a uid_map or gid_map */
#define IDMAP_FEW 5
#define USERNS_MAX_LEVEL 32   /* a parent deeper than this makes no child (Linux) */
#define OVERFLOW_UID 65534u

typedef struct { uint32_t first; uint32_t lower_first; uint32_t count; } uid_extent_t;

/* The ids of one namespace: count ids from first on are the kernel's from
 * lower_first on. Up to IDMAP_FEW extents stay as they were written; more are
 * kept twice, by first and behind that by lower_first, to be searched by halves. */
typedef struct {
	int           n;           /* 0: not written yet. Stored last, it publishes the rest */
	uid_extent_t  few[IDMAP_FEW];
	uid_extent_t *many;
} id_map_t;

struct process;

/* how many namespaces one user has made in a namespace, those made below them included */
struct userns_count {
	struct userns_count *next;
	uint32_t uid;                      /* kuid */
	int      n;
};

typedef struct user_namespace {
	int                    refcount;
	unsigned long          inum;
	struct user_namespace *parent;
	int                    level;
	uint32_t               owner_uid;   /* kuid of the creator */
	id_map_t               uid_map, gid_map;
	int                    setgroups_denied;   /* /proc/<pid>/setgroups "deny": setgroups(2) is EPERM; children inherit it */
	int                    maker_setfcap;      /* its maker held CAP_SETFCAP in the parent */
	int                    max_made;           /* user.max_user_namespaces: what each count of made may reach */
	struct userns_count   *made;               /* one for every user with namespaces below */
	struct userns_count   *counted;            /* of the parent's, where this one counts */
} user_namespace_t;

extern user_namespace_t init_user_ns;

user_namespace_t *current_user_ns(void);
user_namespace_t *user_ns_get(user_namespace_t *ns);
void              user_ns_put(user_namespace_t *ns);
/* a namespace below p's own, made by p; NULL: out of memory */
user_namespace_t *user_ns_create_child(struct process *p);
/* /proc/sys/user/max_user_namespaces of the caller's namespace */
int user_ns_max(void);
int user_ns_set_max(int max);
/* may p make one? 0, -ENOSPC: too deep or too many, -EPERM: p's own ids have no name in its namespace */
int user_ns_may_create(struct process *p);

/* kuid <-> namespace-local id translation */
uint32_t from_kuid(user_namespace_t *ns, uint32_t kuid);   /* kuid -> ns-local (OVERFLOW_UID if unmapped) */
uint32_t make_kuid(user_namespace_t *ns, uint32_t uid);    /* ns-local -> kuid ((uint32_t)-1 if unmapped) */
uint32_t from_kgid(user_namespace_t *ns, uint32_t kgid);
uint32_t make_kgid(user_namespace_t *ns, uint32_t gid);
int kuid_has_mapping(user_namespace_t *ns, uint32_t kuid);
int kgid_has_mapping(user_namespace_t *ns, uint32_t kgid);
/* An id a caller hands in (set*id, chown, IPC_SET), as Linux's make_kuid on
 * the way in: -1 stays -1 (unchanged), any other becomes the kuid it names
 * in the caller's user namespace. 0, or -EINVAL when it names none there. */
int uid_from_user(uint32_t *id);
int gid_from_user(uint32_t *id);

/* Who opened a map file, as of the open: what may be written goes by that, also
 * when the descriptor has moved on to another process. */
typedef struct {
	user_namespace_t *ns;      /* held by whoever fills this in */
	uint32_t euid, egid;
	uint64_t caps;
} user_ns_opener_t;
int user_ns_opener_capable(const user_ns_opener_t *o, user_namespace_t *ns, int cap);

/* /proc/<pid>/uid_map and gid_map (user_namespaces(7)). One write makes the map:
 * text of up to IDMAP_MAX lines "inside outside count"; 0 or -errno. */
long user_ns_write_map(user_namespace_t *ns, const user_ns_opener_t *o, const char *text, int is_gid);
/* line i of it as a reader in that namespace sees it; 0: there is no such line */
int user_ns_map_line(user_namespace_t *ns, user_namespace_t *reader, int is_gid, int i, uint32_t v[3]);
/* /proc/<pid>/setgroups takes "allow" or "deny" from one with CAP_SYS_ADMIN over
 * ns, which the open asks for; 0 or -errno */
int user_ns_set_setgroups(user_namespace_t *ns, const char *text);

/* setgroups(2) allowed: CAP_SETGID in its ns, gid_map written, not denied */
int user_ns_may_setgroups(struct process *p);
/* does p hold cap over ns (Linux ns_capable)? */
int ns_capable_task(struct process *p, user_namespace_t *ns, int cap);

struct vfs_file;
user_namespace_t *nsfile_to_user(struct vfs_file *f);

#endif
