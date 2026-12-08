# Landlock on Ranix: design

Goal: Linux's Landlock ABI (landlock_create_ruleset 444, landlock_add_rule 445,
landlock_restrict_self 446; ABI version 3), so sandboxing programs (Chromium,
systemd's RestrictFileSystems users, `landlock-lsm` tests, LTP landlock01-10)
work unchanged, and an unprivileged process can confine itself and its
children. asess lanes stay the agent mechanism; Landlock is the
self-restriction a program asks for.

## Rule of landing

Nothing lands until every access right of the ABI version it reports is
enforced at every place that right covers. A ruleset that "handles" a right the
kernel does not check would tell a program it is confined when it is not.
ABI v1 (13 FS rights) first; v2 adds REFER, v3 TRUNCATE. The reported version
is the highest one fully enforced.

## Objects

- **Ruleset** (fd from create_ruleset, anon inode "landlock-ruleset"):
  handled_access_fs mask + rules. A rule = (object, allowed mask).
- **Object identity**: (sdev, ino) of the file or directory the O_PATH fd in
  landlock_add_rule refers to, plus a hold on its inode's dentry so it stays
  the same object (Linux tags the inode). Ranix dentries for disk files can be
  evicted; the rule keeps a reference that pins the dentry while the ruleset
  or a domain lives.
- **Domain** (per task, inherited on fork, kept across exec): a refcounted,
  immutable stack of layers, each layer a frozen copy of a ruleset. restrict_self
  pushes one layer (needs no_new_privs or CAP_SYS_ADMIN, as Linux); at most 16.

## Check

access(task, dentry, right): allowed iff for every layer that handles right,
walking from the dentry up through parents (crossing mounts from a mount's root
to its mountpoint) meets an object of that layer whose rule grants right. A
directory rule covers everything beneath it; a file rule covers the file.

## Where rights are checked

| Right | Hook |
|---|---|
| EXECUTE | exec (vfs_open_exec) |
| WRITE_FILE, READ_FILE | open of a regular file (final dentry) |
| READ_DIR | open of a directory |
| TRUNCATE (v3) | truncate/ftruncate/open O_TRUNC |
| REMOVE_DIR, REMOVE_FILE | rmdir/unlink, rename's source and a replaced target (parent dentry) |
| MAKE_* (REG, DIR, SYM, FIFO, SOCK, CHAR, BLOCK) | create in open O_CREAT, mkdir, symlink, mknod, unix bind, rename/link targets (parent dentry, by the new file's type) |
| REFER (v2) | link and rename across directories: the destination may not grant more than the source |

Every may_change() caller (mkdir, mknod, remove, symlink, rename, link) and
the open/exec paths call landlock_check with the dentry the operation acts on.

## Tests

- userspace/test_landlock.c: per right, an allowed and a denied case, rules on
  a directory and on a file, two layers (intersection), inheritance by fork and
  exec, EPERM without no_new_privs, ABI version and errno matrix as Linux.
- LTP landlock01-10 (not reserved for Metal Mile).
- Escapes: rename/link out of the allowed tree (REFER), a bind mount over a
  path, /proc/self/fd reopen, chdir + relative paths, symlinks out.
