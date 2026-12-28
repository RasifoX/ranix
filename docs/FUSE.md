# File systems that are programs (FUSE)

`/dev/fuse` and the filesystem types `fuse` and `fuseblk`, as Linux has them: a program
mounts with a descriptor of the device and answers what is asked of its mount. libfuse 2
and 3, and the programs built on them, need nothing else; `fusermount` mounts for a user.
Code: `kernel/fs/fuse.c`; messages: `include/uapi/fuse.h`; test: `userspace/test_fuse.c`.

Spoken is protocol 7.14; a program has to know 7.9. Messages can go through a pipe
(`splice`), and `O_TRUNC` in the open itself.

- Who may: only the user whose mount it is, unless it says `allow_other`; root is no
  exception, since the program could hold root up or mislead it. With
  `default_permissions` the modes decide, else the program does.
- Names and attributes are kept as long as the program says; a file that is open keeps
  its name's inode, so that locks between its openers work. Data is not kept: each read
  and write is a message (up to 128 KB). A private mapping holds copies. A shared
  one can only read: with PROT_WRITE it is ENODEV, since its pages would have to go
  back to the program at times when nobody may wait for it.
- A program that does not answer holds up those who use its mount, and nobody else:
  renames there take turns by a lock of their own, a listing ends at 64 MB, and a
  call that names a path waits 30 seconds for its answers, all together, then it is
  ETIMEDOUT (as long as it waits, nothing removed on the machine can be freed).
- An overlay with such a mount as a layer: a rename that has to ask there is EBUSY.
- A program that exits with a file of its own mount open waits for itself; SIGKILL ends
  it. `access(2)` is answered from what the kernel knows.
- A signal ends a wait whose message was not read yet. Later it is passed on
  (`INTERRUPT`), and only one that kills ends the wait without an answer.
- When the program is gone, everything on the mount says ENOTCONN until it is unmounted.

Not there: a cache of data (`keep_cache`, writeback), locks passed to the program
(`GETLK`, `SETLK`; they work between the programs of this machine), `ioctl`, `poll`,
`fallocate`, `copy_file_range`, READDIRPLUS, ACLs, notifications that name what changed
(any of them makes all names be asked again), passthrough, `cuse`, virtiofs, and
mounting inside a user namespace.
