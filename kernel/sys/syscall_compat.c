/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Thin entry points libc and programs expect, each over an existing primitive:
 * positioned vectored I/O, the older time-setting calls, fd forms of xattr calls.
 */

typedef struct { int64_t tv_sec, tv_usec; } ktv_t;

/* At most limit bytes (~0: all) of the vector at pos. */
static long iov_at_upto(vfs_file_t *f, const iovec_t *iov, int cnt, off_t pos, int write, size_t limit)
{
	if (pos < 0) return -EINVAL;
	long want = iov_check(f, iov, cnt);   /* syscall_io.c */
	if (want <= 0) return want;
	long total = 0;
	VFS_TURN(turn);   /* the pieces are one write */
	if (write && vfs_write_turn(f, pos, (size_t)want, &turn)) return -EINTR;
	for (int i = 0; i < cnt && (size_t)total < limit; i++) {
		iovec_t v;
		if (copy_from_user(&v, &iov[i], sizeof(v)) != 0) return total ? total : -14;
		if (v.iov_len == 0) continue;
		if (v.iov_len > limit - (size_t)total) v.iov_len = limit - (size_t)total;
		long r = !access_ok(v.iov_base, v.iov_len) ? -EFAULT
		       : write ? vfs_file_pwrite(f, v.iov_base, v.iov_len, pos + total)
		               : vfs_file_pread(f, v.iov_base, v.iov_len, pos + total);
		if (r < 0) return task_io_called(total ? total : r, write);
		total += r;
		if ((size_t)r < v.iov_len) break;
	}
	return task_io_called(total, write);
}

/* The whole vector, at pos or (pos -1) at the file's position */
static long iov_file(vfs_file_t *f, const iovec_t *iov, int cnt, off_t pos, int write)
{
	if (pos != -1) return iov_at_upto(f, iov, cnt, pos, write, ~(size_t)0);
	return task_io_called(write ? writev_pieces(f, iov, cnt) : readv_pieces(f, iov, cnt), write);
}

static long iov_at(int fd, const iovec_t *iov, int cnt, off_t pos, int write)
{
	if (pos < 0) return -EINVAL;
	FDGET(f, fd);
	return iov_file(f.file, iov, cnt, pos, write);
}

static long sys_preadv(int fd, const iovec_t *iov, int cnt, off_t pos)  { return iov_at(fd, iov, cnt, pos, 0); }
static long sys_pwritev(int fd, const iovec_t *iov, int cnt, off_t pos) { return iov_at(fd, iov, cnt, pos, 1); }

/* offset -1 means the file position. Of the RWF_ flags Linux knows, HIPRI and ATOMIC
 * are hints here; any other bit is EOPNOTSUPP, as on Linux. */

/* RWF_NOWAIT on a read, as Linux's IOCB_NOWAIT: of want bytes at pos, how many
 * the file has in memory already (its pages cached, holes too), up to the first
 * page that would need the disk; past the end counts as there (the read stops
 * there by itself). A pipe or a socket: no limit. LTP preadv203: a cache-cold
 * read must come back short or EAGAIN, not wait. */

/* A regular file whose filesystem cannot say what is in memory (vfat, tmpfs
 * with its swap, /proc) does not take RWF_NOWAIT: EOPNOTSUPP, as Linux's files
 * without FMODE_NOWAIT, and the caller hands the read to a thread that may
 * wait. Taken as "all there", it waited for the disk. */
static int nowait_unknown(const vfs_file_t *f)
{
	return S_ISREG(f->inode->mode) && !(f->inode->fops && f->inode->fops->page_cached);
}

static size_t nowait_span(vfs_file_t *f, off_t pos, size_t want)
{
	if (!S_ISREG(f->inode->mode) || pos < 0)
		return want;
	uint64_t at = (uint64_t)pos, end = want > ~0ULL - at ? ~0ULL : at + want;
	while (at < end) {
		if (at >= (uint64_t)f->inode->size) return want;
		if (!f->inode->fops->page_cached(f, (off_t)(at & ~(uint64_t)(PAGE_SIZE - 1)))) break;
		at = (at | (PAGE_SIZE - 1)) + 1;
	}
	return at >= end ? want : (size_t)(at - (uint64_t)pos);
}

/* What preadv2 and pwritev2 check before anything moves, in Linux's order: the
 * position, the descriptor, the vector, and the flags last (a call of no bytes
 * is 0 whatever they are). The bytes asked for, or -errno. */
static long rwf_check(const vfs_file_t *f, const iovec_t *iov, int cnt, off_t pos, int flags)
{
	if (pos < -1) return -EINVAL;
	long want = iov_check(f, iov, cnt);
	if (want <= 0) return want;
	int no = vfs_rwf_refused(f, flags);
	if (no) return no;
	if ((flags & RWF_NOWAIT) && nowait_unknown(f)) return -EOPNOTSUPP;
	return want;
}

static long sys_preadv2(int fd, const iovec_t *iov, int cnt, off_t pos, int flags)
{
	fdref_t ref __attribute__((cleanup(fdput_pos))) = pos == -1 ? fdget_pos(fd) : fdget(fd);
	vfs_file_t *f = ref.file;
	long ask = rwf_check(f, iov, cnt, pos, flags);
	if (ask <= 0) return ask;
	if (!(flags & RWF_NOWAIT)) return iov_file(f, iov, cnt, pos, 0);
	off_t at = pos == -1 ? f->pos : pos;
	size_t want = (size_t)ask;
	size_t span = nowait_span(f, at, want);
	if (!span) return -EAGAIN;
	if (span == want) return iov_file(f, iov, cnt, pos, 0);   /* all there, or not a cached file (a pipe) */
	long r = iov_at_upto(f, iov, cnt, at, 0, span);
	if (pos == -1 && r > 0) f->pos = at + r;
	return r;
}

static long sys_pwritev2(int fd, const iovec_t *iov, int cnt, off_t pos, int flags)
{
	fdref_t ref __attribute__((cleanup(fdput_pos))) = pos == -1 ? fdget_pos(fd) : fdget(fd);
	vfs_file_t *f = ref.file;
	long ask = rwf_check(f, iov, cnt, pos, flags);
	if (ask <= 0) return ask;
	vfs_file_t c, *w = vfs_rwf_file(f, flags, &c);
	long r = iov_file(w, iov, cnt, pos, 1);
	if (w != f && pos == -1) f->pos = w->pos;
	return vfs_rwf_synced(f, r, flags);
}

static long utimes_common(int dirfd, const char *path, const ktv_t *utv)
{
	if (!utv) return do_utimensat(dirfd, path, NULL, 0, 0);
	ktv_t tv[2];
	if (copy_from_user(tv, utv, sizeof(tv)) != 0) return -EFAULT;
	if (tv[0].tv_usec < 0 || tv[0].tv_usec >= 1000000 || tv[1].tv_usec < 0 || tv[1].tv_usec >= 1000000)
		return -EINVAL;
	struct { int64_t sec, nsec; } ts[2] = {
		{ tv[0].tv_sec, tv[0].tv_usec * 1000 }, { tv[1].tv_sec, tv[1].tv_usec * 1000 } };
	return do_utimensat(dirfd, path, ts, 0, 1);
}

#ifdef SYS_ARCH_UTIME
static long sys_utimes(const char *path, const ktv_t *utv) { return utimes_common(AT_FDCWD, path, utv); }
static long sys_futimesat(int dirfd, const char *path, const ktv_t *utv) { return utimes_common(dirfd, path, utv); }
static long sys_utime(const char *path, const int64_t *ubuf)
{
	if (!ubuf) return do_utimensat(AT_FDCWD, path, NULL, 0, 0);
	int64_t b[2];
	if (copy_from_user(b, ubuf, sizeof(b)) != 0) return -EFAULT;
	struct { int64_t sec, nsec; } ts[2] = { { b[0], 0 }, { b[1], 0 } };
	return do_utimensat(AT_FDCWD, path, ts, 0, 1);
}
#endif

/* nice(2), for the ABIs that kept it: an increment, and EPERM where
 * setpriority says EACCES */
static __attribute__((unused)) long sys_nice(int inc)
{
	if (inc < -40) inc = -40;
	if (inc > 40) inc = 40;
	long r = sys_setpriority(0, 0, task_current()->nice + inc);
	return r == -EACCES ? -EPERM : r;
}

/* Is the page of the file at off in memory? A filesystem that cannot say: no. */
static int file_page_in(vfs_file_t *f, off_t off)
{
	vfs_inode_t *in = f->inode;
	uint64_t i = (uint64_t)off >> PAGE_SHIFT;
	if (in->fops && in->fops->page_cached) return in->fops->page_cached(f, off) != 0;
	return pagefile_is(in) && pagefile_present(in, i, i + 1);
}

/* mincore's answers for the n pages at va, as far as the tables and the regions
 * give them: how many. The next one is a file's page not mapped here, or nothing. */
static size_t mincore_run(vm_space_t *vm, uint64_t va, size_t n, uint8_t *vec)
{
	size_t i = 0;
	const uint64_t *pte = NULL;
	vma_t *v = NULL;
	uint64_t f = spin_lock_irq(&vm->fault_lock);
	for (; i < n; i++, va += PAGE_SIZE) {
		if (!i || !(va & (HUGE_PAGE_SIZE - 1))) pte = arch_pte_find(vm, va);   /* a leaf table's start */
		else if (pte) pte++;
		if (pte ? *pte && !swp_pte_is(*pte) : arch_vm_get_paddr(vm->root, va) != 0) { vec[i] = 1; continue; }   /* a PROT_NONE page too */
		if (!v || va < v->vaddr || va >= v->vaddr + v->size) v = vma_find_locked(vm, va);
		if (v ? v->file && !(v->flags & VMA_ANON) : !(pte && *pte)) break;
		vec[i] = 0;
	}
	spin_unlock_irq(&vm->fault_lock, f);
	return i;
}

static long sys_mincore(uint64_t addr, size_t len, uint8_t *uvec)
{
	if (addr & (PAGE_SIZE - 1)) return -EINVAL;
	if (!access_ok((void *)addr, len)) return -ENOMEM;
	size_t pages = (len + PAGE_SIZE - 1) / PAGE_SIZE;
	vm_space_t *vm = task_current()->vm;
	uint8_t vec[256];
	for (size_t i = 0; i < pages; ) {
		uint64_t va = addr + i * PAGE_SIZE;
		size_t n = mincore_run(vm, va, pages - i < sizeof(vec) ? pages - i : sizeof(vec), vec);
		if (!n) {
			/* a file's page this mapping has not touched may be in memory all
			 * the same: ask the file (mapped lazily since c1057) */
			vfs_file_t *file = NULL;
			off_t foff = 0;
			uint64_t f = spin_lock_irq(&vm->fault_lock);
			vma_t *v = vma_find_locked(vm, va);
			if (v && v->file && !(v->flags & VMA_ANON) && v->file->inode) {
				file = v->file;
				__atomic_add_fetch(&file->refcount, 1, __ATOMIC_SEQ_CST);
				foff = (off_t)(v->pgoff + (va - v->vaddr));
			}
			spin_unlock_irq(&vm->fault_lock, f);
			if (!v && !swap_pte_at(vm, va)) return -ENOMEM;   /* nothing mapped there */
			vec[0] = 0;
			n = 1;
			if (file) {
				vec[0] = (uint8_t)file_page_in(file, foff);
				fput(file);
			}
		}
		if (copy_to_user(uvec + i, vec, n) != 0) return -EFAULT;
		i += n;
		cond_resched();
	}
	return 0;
}

/* cachestat(2), as Linux 6.5: of the file's pages in [off, off + len) (len 0:
 * to the end), how many are in memory and how many of those are dirty. A file
 * with page_cached asks it (2: cached and dirty); one that lives in memory
 * (tmpfs, ramfs, memfd) counts the pages it holds; of a regular file that
 * cannot say, every page inside its size counts; anything else has no pages. Writes here are synchronous and evicted pages leave no
 * record, so nr_writeback, nr_evicted and nr_recently_evicted are 0. flags is
 * reserved (EINVAL), a hugetlbfs file EOPNOTSUPP, and as Linux 6.10 only a
 * caller who could write the file (opened for writing, its owner, or write
 * permission) may ask: EPERM, so a reader cannot watch another user's
 * access pattern through the cache. */
struct cachestat_range_u { uint64_t off, len; };
struct cachestat_u { uint64_t nr_cache, nr_dirty, nr_writeback, nr_evicted, nr_recently_evicted; };

static long cachestat_count(vfs_file_t *f, uint64_t first, uint64_t last, struct cachestat_u *cs)
{
	vfs_inode_t *in = f->inode;
	if (!S_ISREG(in->mode) || !in->size) return 0;
	uint64_t end = ((uint64_t)in->size - 1) / PAGE_SIZE;
	if (last > end) last = end;
	if (first > last) return 0;
	if (pagefile_is(in)) { cs->nr_cache = pagefile_present(in, first, last + 1); return 0; }
	if (!in->fops || !in->fops->page_cached) { cs->nr_cache = last - first + 1; return 0; }
	for (uint64_t i = first; i <= last; i++) {
		if (!((i - first + 1) & 1023) && task_has_actionable_signal()) return -EINTR;
		int c = in->fops->page_cached(f, (off_t)(i * PAGE_SIZE));
		if (c) cs->nr_cache++;
		if (c == 2) cs->nr_dirty++;
	}
	return 0;
}

/* The file of an fd of ours with an inode behind it, released with fput */
static vfs_file_t *fd_file_get(int fd)
{
	process_t *p = task_current();
	vfs_file_t *f = (p && p->fds) ? fget(p->fds, fd) : NULL;
	if (f && !f->inode) { fput(f); f = NULL; }
	return f;
}

static int cachestat_allowed(vfs_file_t *f)
{
	vfs_inode_t *in = f->inode;
	if ((f->flags & 3) != O_RDONLY || fs_owner_or_capable(in->uid, in->gid)) return 1;
	fs_cred_t c;
	fs_cred_task(task_current(), &c);
	return vfs_inode_permission(&c, in, FS_MAY_WRITE) == 0;
}

static long sys_cachestat(int fd, const struct cachestat_range_u *urange,
                          struct cachestat_u *ucs, unsigned flags)
{
	struct cachestat_range_u r;
	if (copy_from_user(&r, urange, sizeof r) != 0) return -EFAULT;
	if (flags) return -EINVAL;
	vfs_file_t *f = fd_file_get(fd);
	if (!f) return -EBADF;
	if (f->inode->fops && f->inode->fops->mmap_align > PAGE_SIZE) { fput(f); return -EOPNOTSUPP; }
	if (!cachestat_allowed(f)) { fput(f); return -EPERM; }
	uint64_t first = r.off / PAGE_SIZE;
	uint64_t last = !r.len ? ~0ULL : r.len - 1 > ~0ULL - r.off ? ~0ULL : (r.off + r.len - 1) / PAGE_SIZE;
	struct cachestat_u cs = { 0 };
	long e = cachestat_count(f, first, last, &cs);
	fput(f);
	if (e) return e;
	return copy_to_user(ucs, &cs, sizeof cs) != 0 ? -EFAULT : 0;
}

/* The range is in the file's cache when the call returns, as far as there is
 * room (the call only checked its arguments before, and mincore showed nothing
 * read: LTP readahead02). As Linux's ksys_readahead, EBADF for no file or one
 * not open for reading, EINVAL for anything but a regular file or a block
 * device (LTP readahead01). */
static long sys_readahead(int fd, off_t off, size_t count)
{
	vfs_file_t *f = fd_file_get(fd);   /* held: the read may wait */
	if (!f) return -EBADF;
	mode_t m = f->inode->mode;
	long r = (f->flags & 3) == O_WRONLY ? -EBADF : !S_ISREG(m) && !S_ISBLK(m) ? -EINVAL : 0;
	if (!r && off >= 0 && count) file_cache_advise(f, (uint64_t)off, (uint64_t)off + count, 0);
	fput(f);
	return r;
}

/* syncfs(2), unlike sync(2), reports a writeback error, as fsync does: a caller
 * that installs a file (ranix-boot) must learn that it did not reach the disk. */
static long sys_syncfs(int fd)
{
	FDGET(f, fd);
	if (!f.file || !f.file->inode) return -EBADF;
	int r = 0;
#if IS_ENABLED(CONFIG_FS_EXT2)
	r = ext2_sync_all();
#endif
	int b = block_flush_all();
	return r ? r : b;
}

static long fsetxattr_file(vfs_file_t *f, const char *n, const void *v, size_t s, int flags)
{
	if (flags & ~(1 | 2)) return -EINVAL;   /* only XATTR_CREATE, XATTR_REPLACE */
	char kname[XATTR_NAME_MAX_LEN + 1];
	{ long ne = xattr_name_in(kname, sizeof(kname), n); if (ne) return ne; }
	if (!xattr_ns(kname)) return -EOPNOTSUPP;
	if (s > XATTR_VALUE_MAX) return -E2BIG;
	if (f->mnt_flags & MS_RDONLY) return -EROFS;
	/* as the path form (xattr_set): the fd's open mode does not matter */
	{ int pr = xattr_permission(f->inode, kname, 1); if (pr) return pr; }
	void *kv = NULL;
	if (s) {
		kv = kmalloc(s);
		if (!kv) return -ENOMEM;
		if (copy_from_user(kv, v, s) != 0) { kfree(kv); return -EFAULT; }
	}
	int r = vfs_xattr_change(f->inode, kname, kv, s, flags);
	if (kv) kfree(kv);
	return r;
}

static long sys_fsetxattr(int fd, const char *n, const void *v, size_t s, int flags)
{
	vfs_file_t *f = fd_file_get(fd);
	if (!f) return -EBADF;
	long r = fsetxattr_file(f, n, v, s, flags);
	fput(f);
	return r;
}

static long sys_fremovexattr(int fd, const char *n)
{
	vfs_file_t *f = fd_file_get(fd);   /* held across the copy and the set */
	if (!f) return -EBADF;
	char kname[XATTR_NAME_MAX_LEN + 1];
	long r = xattr_name_in(kname, sizeof(kname), n);
	if (!r && !xattr_ns(kname)) r = -EOPNOTSUPP;
	if (!r && (f->mnt_flags & MS_RDONLY)) r = -EROFS;
	if (!r) r = xattr_permission(f->inode, kname, 1);
	if (!r) r = vfs_xattr_change(f->inode, kname, NULL, 0, -1);
	fput(f);
	return r;
}

static long sys_flistxattr(int fd, char *ulist, size_t size)
{
	vfs_file_t *f = fd_file_get(fd);
	if (!f) return -EBADF;
	ssize_t r;
	if (size == 0) r = vfs_inode_listxattr(f->inode, NULL, 0);
	else {
		if (size > XATTR_VALUE_MAX) size = XATTR_VALUE_MAX;
		char *kl = kmalloc(size);
		if (!kl) r = -ENOMEM;
		else {
			r = vfs_inode_listxattr(f->inode, kl, size);
			if (r >= 0 && copy_to_user(ulist, kl, (size_t)r) != 0) r = -14;
			kfree(kl);
		}
	}
	fput(f);
	return r;
}

/* setxattrat, getxattrat, listxattrat, removexattrat (Linux 6.13): the path calls
 * from a directory's descriptor. With AT_EMPTY_PATH and no path (NULL or "") they
 * are the calls by descriptor, or act on the cwd for AT_FDCWD. The value's place
 * comes in a struct that may grow. */
#define XATTR_ARGS_SIZE_VER0 16

struct xattr_args_k { uint64_t value; uint32_t size, flags; };

static long xattr_args_in(const void *uargs, size_t usize, struct xattr_args_k *a)
{
	return usize < XATTR_ARGS_SIZE_VER0 ? -EINVAL : struct_from_user(a, sizeof *a, uargs, usize);
}

/* Which form a call has: 1 dfd's own file, 0 a path, or an error. AT_EMPTY_PATH
 * stays in *at for the cwd alone, as xattr_resolve reads it. */
static long xattrat_form(int dfd, const char *upath, int *at)
{
	if (*at & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) return -EINVAL;
	int empty = (*at & AT_EMPTY_PATH) ? upath_empty(upath) : 0;
	if (empty < 0) return empty;
	if (!empty) *at &= ~AT_EMPTY_PATH;
	return empty && dfd != AT_FDCWD;
}

static long sys_setxattrat(int dfd, const char *p, int at, const char *n, const void *uargs, size_t usize)
{
	struct xattr_args_k a;
	long r = xattr_args_in(uargs, usize, &a);
	if (r) return r;
	const void *v = (const void *)(uintptr_t)a.value;
	r = xattrat_form(dfd, p, &at);
	if (r) return r < 0 ? r : sys_fsetxattr(dfd, n, v, a.size, (int)a.flags);
	return xattr_set(dfd, p, at, n, v, a.size, (int)a.flags);
}

static long sys_getxattrat(int dfd, const char *p, int at, const char *n, const void *uargs, size_t usize)
{
	struct xattr_args_k a;
	long r = xattr_args_in(uargs, usize, &a);
	if (r) return r;
	if (a.flags) return -EINVAL;
	void *v = (void *)(uintptr_t)a.value;
	r = xattrat_form(dfd, p, &at);
	if (r) return r < 0 ? r : sys_fgetxattr(dfd, n, v, a.size);
	return xattr_get(dfd, p, at, n, v, a.size);
}

static long sys_listxattrat(int dfd, const char *p, int at, char *ulist, size_t size)
{
	long r = xattrat_form(dfd, p, &at);
	if (r) return r < 0 ? r : sys_flistxattr(dfd, ulist, size);
	return xattr_list(dfd, p, at, ulist, size);
}

static long sys_removexattrat(int dfd, const char *p, int at, const char *n)
{
	long r = xattrat_form(dfd, p, &at);
	if (r) return r < 0 ? r : sys_fremovexattr(dfd, n);
	return xattr_remove(dfd, p, at, n);
}

/* As Linux: a negative pid is EINVAL, an unknown one ESRCH; SCHED_FIFO has no
 * slice (0), every other policy the default one */
static long sys_sched_rr_get_interval(pid_t pid, int64_t *uts)
{
	if (pid < 0) return -EINVAL;
	process_t *p = pid ? proc_get_user(pid) : task_current();
	if (!p) return -ESRCH;
	int fifo = p->sched_policy == SCHED_FIFO;
	if (pid) proc_put(p);
	int64_t ts[2] = { 0, fifo ? 0 : 100000000 };
	return copy_to_user(uts, ts, sizeof(ts)) == 0 ? 0 : -14;
}

static long sys_setdomainname(const char *name, size_t len)
{
	uts_namespace_t *ns = current_uts();
	if (!uts_ns_may_set()) return -EPERM;   /* CAP_SYS_ADMIN over the namespace's owner */
	if (len >= sizeof(ns->domainname)) return -EINVAL;
	if (copy_from_user(ns->domainname, name, len) != 0) return -EFAULT;
	ns->domainname[len] = '\0';
	uts_proc_notify();
	return 0;
}

/* No protection keys here: the honest answer to "give me one" */
static long sys_pkey_alloc(unsigned long flags, unsigned long rights)
{
	(void)rights;
	return flags ? -22 : -28;   /* ENOSPC */
}

static long sys_pkey_mprotect(uint64_t addr, size_t len, int prot, int pkey)
{
	return pkey == -1 ? sys_mprotect(addr, len, prot) : -22;
}

/* openat with limits on the way to the file (vfs_open_resolve) */
static long sys_openat2(int dirfd, const char *path, const void *uhow, size_t size)
{
	struct { uint64_t flags, mode, resolve; } how;
	if (size < sizeof(how)) return -EINVAL;
	if (copy_from_user(&how, uhow, sizeof(how)) != 0) return -EFAULT;
	if (!how.resolve) return sys_openat(dirfd, path, (int)how.flags, (mode_t)how.mode);
	if (how.resolve & ~0x3fULL) return -ENOSYS;
	if ((how.resolve & RESOLVE_BENEATH) && (how.resolve & RESOLVE_IN_ROOT)) return -EINVAL;
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	int r = copy_path_from_user(kp, path);
	return r ? r : vfs_open_resolve(kp, dirfd, (int)how.flags, (mode_t)how.mode, (unsigned)how.resolve);
}

/* fchmodat with flags. A symlink has no mode of its own: with
 * AT_SYMLINK_NOFOLLOW naming one it is EOPNOTSUPP, anything else changes. */
static long sys_fchmodat2(int d, const char *p, mode_t m, int flags)
{
	if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) return -EINVAL;
	long er;
	if (empty_path_attr(d, p, flags, 1, m, 0, 0, &er)) return er;
	if (!(flags & AT_SYMLINK_NOFOLLOW)) return sys_fchmodat(d, p, m);
	PATHBUF(kp);
	if (!kp) return -ENOMEM;
	int r = resolve_path(kp, d, p);
	if (r) return r;
	return vfs_lchmod(kp, m);
}
