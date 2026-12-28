/* SPDX-License-Identifier: EUPL-1.2 */
/* file.c: file objects: open, read, write, share modes, information classes, directories */
#include "standin.h"
#include <dirent.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <termios.h>
#include <wctype.h>
#include "rxsock.h"

void apc_queue(struct thread *t, void *routine, void *a1, void *a2, void *a3);

#define RD 0x01
#define WR 0x06                 /* write or append data */
#define DEL 0x10000

static struct file *shares;             /* open files that take part in share checks */
static pthread_mutex_t sharelock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t map_access(uint32_t a)
{
	if (a & 0x80000000) a |= 0x120089;
	if (a & 0x40000000) a |= 0x120116;
	if (a & 0x20000000) a |= 0x1200a0;
	if (a & 0x12000000) a |= 0x1f01ff;
	return a & 0x1fffff;
}

static int64_t ticks(struct timespec t) { return t.tv_sec * 10000000ll + t.tv_nsec / 100 + TICKS_1970; }

static uint32_t attrs_of(const struct stat *s)
{
	uint32_t a = S_ISDIR(s->st_mode) ? 0x10 : 0x20;
	if (!(s->st_mode & 0222)) a |= 1;
	return a;
}

static bool share_ok(struct file *n)
{
	for (struct file *e = shares; e; e = e->sharenext) {
		if (e->dev != n->dev || e->ino != n->ino) continue;
		if (((n->access & RD) && !(e->share & 1)) || ((n->access & WR) && !(e->share & 2)) || ((n->access & DEL) && !(e->share & 4))) return false;
		if (((e->access & RD) && !(n->share & 1)) || ((e->access & WR) && !(n->share & 2)) || ((e->access & DEL) && !(n->share & 4))) return false;
	}
	return true;
}

static void set_kind(struct file *f)
{
	struct stat s;
	if (fstat(f->fd, &s)) return;
	f->dev = s.st_dev;
	f->ino = s.st_ino;
	f->isdir = S_ISDIR(s.st_mode);
	f->seekable = S_ISREG(s.st_mode) || S_ISBLK(s.st_mode);
	f->issock = S_ISSOCK(s.st_mode);
	if (S_ISFIFO(s.st_mode) || S_ISSOCK(s.st_mode)) f->kind = 0x11;
	else if (S_ISCHR(s.st_mode)) f->kind = isatty(f->fd) ? 0x50 : 0x15;
	else f->kind = 7;
}

struct object *file_object(int d, uint32_t access)
{
	struct object *ob = ob_new(OB_FILE);
	ob->file.fd = d;
	ob->file.access = access;
	ob->file.share = 7;
	ob->file.sync = true;
	set_kind(&ob->file);
	if (ob->file.seekable) ob->file.append = fcntl(d, F_GETFL) & O_APPEND;
	char p[64], t[4096];
	snprintf(p, sizeof p, "/proc/self/fd/%d", d);
	ssize_t n = readlink(p, t, sizeof t - 1);
	if (n > 0) { t[n] = 0; ob->file.path = strdup(t); }
	return ob;
}

NTSTATUS file_from_fd(int fd, uint32_t access, uint32_t attrs, HANDLE *out)
{
	int d = fcntl(fd, F_DUPFD_CLOEXEC, 0);
	if (d < 0) return errno_status(errno);
	*out = handle_new(file_object(d, access), access, attrs);
	return STATUS_SUCCESS;
}

void file_close(struct object *ob)
{
	struct file *f = &ob->file;
	if (f->shared_entry) {
		mutex_lock(&sharelock);
		for (struct file **p = &shares; *p; p = &(*p)->sharenext) if (*p == f) { *p = f->sharenext; break; }
		mutex_unlock(&sharelock);
	}
	if (f->pipe) pipe_close(f);
	if (f->sock) sock_close(f);
	if (f->deleted && f->path && (f->isdir ? rmdir(f->path) : unlink(f->path))) trace("delete %s: %s", f->path, strerror(errno));
	if (f->fd >= 0) close(f->fd);
	if (f->port) ob_put(f->port);
	free(f->dirbuf);
	free(f->path);
}

static NTSTATUS open_dir(const char *path, NTSTATUS exists, uint32_t disp, uint32_t options, int *fd, uint64_t *info)
{
	*info = 1;
	if (exists) {
		if (exists != STATUS_OBJECT_NAME_NOT_FOUND || (disp != 2 && disp != 3)) return exists;
		if (mkdir(path, 0777)) return errno_status(errno);
		*info = 2;
	} else if (disp == 2) return STATUS_OBJECT_NAME_COLLISION;
	*fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (*fd < 0 && errno == EACCES) *fd = open(path, O_PATH | O_DIRECTORY | O_CLOEXEC);
	(void)options;
	return *fd < 0 ? (errno == ENOTDIR ? STATUS_NOT_A_DIRECTORY : errno_status(errno)) : STATUS_SUCCESS;
}

static NTSTATUS open_file(const char *path, NTSTATUS exists, uint32_t access, uint32_t attrs, uint32_t disp, int *fd, uint64_t *info)
{
	int fl = O_CLOEXEC | O_NOCTTY;
	bool make = false;
	*info = 1;
	if (exists) {
		if (exists != STATUS_OBJECT_NAME_NOT_FOUND || disp == 1 || disp == 4) return exists;
		make = true;
		*info = 2;
	} else {
		if (disp == 2) return STATUS_OBJECT_NAME_COLLISION;
		if (disp == 0 || disp >= 4) *info = disp ? 3 : 0;
	}
	bool rd = access & (RD | 0x20), wr = access & (WR | 0x10 | 0x100);
	fl |= rd && wr ? O_RDWR : wr ? O_WRONLY : O_RDONLY;
	if (make) *fd = open(path, fl | O_CREAT | O_EXCL, attrs & 1 ? 0444 : 0666);
	else {
		*fd = open(path, fl);
		if (*fd < 0 && errno == EACCES && !(access & (RD | WR))) *fd = open(path, O_PATH | O_CLOEXEC);
	}
	if (*fd < 0) return errno == EEXIST ? STATUS_SHARING_VIOLATION : errno == ENXIO || errno == EISDIR ? STATUS_ACCESS_DENIED : errno_status(errno);
	/* a mapping of a write-only fd is not possible, and Windows allows reading back sizes: fine as it is */
	if (!make && (disp == 0 || disp >= 4)) {
		if (ftruncate(*fd, 0) && errno == EINVAL) {
			char p[64];
			snprintf(p, sizeof p, "/proc/self/fd/%d", *fd);
			int t = open(p, O_WRONLY | O_TRUNC | O_CLOEXEC);
			if (t < 0) { close(*fd); return errno_status(errno); }
			close(t);
		}
	}
	return STATUS_SUCCESS;
}

static MSABI NTSTATUS NtCreateFile(HANDLE *out, uint32_t access, OBJECT_ATTRIBUTES *oa, IO_STATUS_BLOCK *io, LARGE_INTEGER *alloc, uint32_t attrs,
	uint32_t share, uint32_t disp, uint32_t options, void *ea, uint32_t ealen)
{
	char path[4096];
	struct stat s;
	int fd = -1;
	uint64_t info = 0;
	(void)alloc; (void)ea; (void)ealen;
	NTSTATUS st = nt_to_unix(oa, path, sizeof path, disp != 1);
	access = map_access(access);
	if (!strncmp(path, "pipe:", 5) && !st) {
		struct object *ob;
		st = pipe_open(path + 5, access, options, &ob);
		if (!st) *out = handle_new(ob, access, oa->Attributes);
		io->Status = st;
		io_info(io, 1);
		return st;
	}
	bool isdir = !st && !stat(path, &s) && S_ISDIR(s.st_mode);
	if (!st && !isdir && stat(path, &s) && errno == ENOENT) st = STATUS_OBJECT_NAME_NOT_FOUND;       /* dangling link */
	if (isdir && (options & 0x40)) st = STATUS_FILE_IS_A_DIRECTORY;
	else if (!st && !isdir && (options & 1)) st = STATUS_NOT_A_DIRECTORY;
	else if (isdir || (options & 1)) st = open_dir(path, st, disp, options, &fd, &info);
	else st = open_file(path, st, access, attrs, disp, &fd, &info);
	if (g_trace > 1) trace("open %s access %x disp %u options %x -> %08x", path, access, disp, options, st);
	if (st) { io->Status = st; return st; }
	struct object *ob = ob_new(OB_FILE);
	struct file *f = &ob->file;
	f->fd = fd;
	f->path = strdup(path);
	f->access = access;
	f->share = share;
	f->options = options;
	f->sync = options & 0x30;
	f->append = (access & WR) == 4;
	f->deleted = options & 0x1000;
	set_kind(f);
	if (f->append && f->seekable) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_APPEND);
	if (f->kind == 7 && (access & (RD | WR | DEL))) {
		mutex_lock(&sharelock);
		if (!share_ok(f)) st = STATUS_SHARING_VIOLATION;
		else { f->sharenext = shares; shares = f; f->shared_entry = true; }
		mutex_unlock(&sharelock);
		if (st) { f->deleted = false; ob_put(ob); io->Status = st; return st; }
	}
	*out = handle_new(ob, access, oa->Attributes);
	io->Status = STATUS_SUCCESS;
	io_info(io, info);
	return STATUS_SUCCESS;
}

static MSABI NTSTATUS NtOpenFile(HANDLE *out, uint32_t access, OBJECT_ATTRIBUTES *oa, IO_STATUS_BLOCK *io, uint32_t share, uint32_t options)
{
	return NtCreateFile(out, access, oa, io, NULL, 0, share, 1, options, NULL, 0);
}

/* an I/O request is done: status block, event, port, APC */
static NTSTATUS finish(struct object *ob, HANDLE event, void *apc, void *apcctx, IO_STATUS_BLOCK *io, NTSTATUS st, uint64_t info)
{
	struct file *f = &ob->file;
	io->Status = st;
	io_info(io, info);
	if (st < 0 && st != STATUS_BUFFER_OVERFLOW && st != STATUS_END_OF_FILE && !event) return st;
	lock();
	f->isdir ? 0 : (ob->signalled = 1);
	ob_signal(ob);
	if (event) {
		struct object *e;
		unlock();
		if (!ob_ref((HANDLE)((uintptr_t)event & ~1ul), OB_EVENT, &e)) { lock(); event_set(e); unlock(); ob_put(e); }
		lock();
	}
	if (f->port && apcctx && !apc && st >= 0 && !(f->portflags & 1)) iocp_post(f->port, f->portkey, apcctx, st, info);
	unlock();
	if (apc && st >= 0) apc_queue(self, apc, apcctx, io, NULL);
	return st;
}

/*
 * The position of a file is that of its descriptor and nowhere else: whoever got
 * the descriptor before or after us, a shell or another program, goes on there.
 */
static int64_t place(const struct file *f)
{
	off_t at = f->seekable ? lseek(f->fd, 0, SEEK_CUR) : 0;
	return at < 0 ? 0 : at;
}

static MSABI NTSTATUS NtReadFile(HANDLE h, HANDLE event, void *apc, void *apcctx, IO_STATUS_BLOCK *io, void *buf, uint32_t len, LARGE_INTEGER *off, uint32_t *key)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_FILE, &ob);
	(void)key;
	if (st) return st;
	struct file *f = &ob->file;
	if (f->pipe) { st = pipe_rw(ob, false, event, apcctx, apc, io, buf, len); ob_put(ob); return st; }
	if (f->issock && !f->sync) { st = sock_rw(ob, false, event, apcctx, apc, io, buf, len); ob_put(ob); return st; }
	if (f->isdir) { ob_put(ob); return STATUS_INVALID_DEVICE_REQUEST; }
	ssize_t n;
	if (f->seekable) {
		bool cur = !off || off->QuadPart == -2 || (off->HighPart == -1 && off->LowPart == 0xfffffffe);
		int64_t at = cur ? place(f) : off->QuadPart;
		do n = cur && f->sync ? read(f->fd, buf, len) : pread(f->fd, buf, len, at); while (n < 0 && errno == EINTR);
		if (n >= 0 && f->sync && !cur) lseek(f->fd, at + n, SEEK_SET);
		st = n < 0 ? errno_status(errno) : !n && len ? STATUS_END_OF_FILE : STATUS_SUCCESS;
	} else {
		self->in_wait = self->idle = 1;
		do n = read(f->fd, buf, len); while (n < 0 && errno == EINTR);
		self->in_wait = self->idle = 0;
		st = n < 0 ? errno_status(errno) : !n && len && f->kind == 0x11 ? STATUS_PIPE_BROKEN : !n && len && f->kind == 0x15 ? STATUS_END_OF_FILE : STATUS_SUCCESS;
	}
	st = finish(ob, event, apc, apcctx, io, st, n < 0 ? 0 : n);
	ob_put(ob);
	return st;
}

static MSABI NTSTATUS NtWriteFile(HANDLE h, HANDLE event, void *apc, void *apcctx, IO_STATUS_BLOCK *io, const void *buf, uint32_t len, LARGE_INTEGER *off, uint32_t *key)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_FILE, &ob);
	(void)key;
	if (st) return st;
	struct file *f = &ob->file;
	if (f->pipe) { st = pipe_rw(ob, true, event, apcctx, apc, io, (void *)buf, len); ob_put(ob); return st; }
	if (f->issock && !f->sync) { st = sock_rw(ob, true, event, apcctx, apc, io, (void *)buf, len); ob_put(ob); return st; }
	ssize_t n;
	uint32_t done = 0;
	if (f->seekable) {
		bool cur = !off || off->QuadPart == -2 || (off->HighPart == -1 && off->LowPart == 0xfffffffe);
		bool end = (off && off->HighPart == -1 && off->LowPart == 0xffffffff), here = f->append || (cur && f->sync);
		struct stat s;
		int64_t at = here ? 0 : cur ? place(f) : off->QuadPart;
		if (end && !here) { fstat(f->fd, &s); at = s.st_size; }
		do {
			n = here ? write(f->fd, (const char *)buf + done, len - done) : pwrite(f->fd, (const char *)buf + done, len - done, at + done);
			if (n > 0) done += n;
		} while ((n > 0 && done < len) || (n < 0 && errno == EINTR));
		if (n >= 0 && f->sync && !here) lseek(f->fd, at + done, SEEK_SET);
	} else {
		self->in_wait = self->idle = 1;
		do {
			n = write(f->fd, (const char *)buf + done, len - done);
			if (n > 0) done += n;
		} while ((n > 0 && done < len) || (n < 0 && errno == EINTR));
		self->in_wait = self->idle = 0;
	}
	st = n < 0 ? errno_status(errno) : STATUS_SUCCESS;
	st = finish(ob, event, apc, apcctx, io, st, done);
	ob_put(ob);
	return st;
}

/* ---- information ------------------------------------------------------------ */

static void fill_basic(const struct stat *s, int64_t *b)
{
	b[0] = ticks(s->st_ctim.tv_sec < s->st_mtim.tv_sec ? s->st_ctim : s->st_mtim);
	b[1] = ticks(s->st_atim); b[2] = ticks(s->st_mtim); b[3] = ticks(s->st_ctim);
}

static uint32_t put_name(const struct file *f, uint8_t *b, uint32_t len, NTSTATUS *st)
{
	WCHAR w[4096];
	char rest[4096];
	const char *p = f->path ? unix_to_dos(f->path, rest, sizeof rest) ? rest : f->path : "";
	uint32_t n = utf8_utf16(p, strlen(p), w, 4096) * 2, room = len > 4 ? len - 4 : 0;
	for (uint32_t i = 0; i < n / 2; i++) if (w[i] == '/') w[i] = '\\';
	memcpy(b, &n, 4);
	if (n > room) *st = STATUS_BUFFER_OVERFLOW;
	memcpy(b + 4, w, n < room ? n : room);
	return 4 + (n < room ? n : room);
}

static MSABI NTSTATUS NtQueryInformationFile(HANDLE h, IO_STATUS_BLOCK *io, void *buf, uint32_t len, int cls)
{
	struct object *ob;
	struct stat s;
	NTSTATUS st = ob_ref(h, OB_FILE, &ob);
	if (st) return st;
	struct file *f = &ob->file;
	int64_t *q = buf;
	uint32_t *d = buf, need = 0;
	if (cls == 23 || cls == 24) { st = pipe_query(f, cls, buf, len, io); ob_put(ob); return io->Status = st; }
	if (f->fd < 0) memset(&s, 0, sizeof s);
	else fstat(f->fd, &s);
	int64_t alloc = s.st_blocks * 512ll, size = S_ISREG(s.st_mode) ? s.st_size : 0;
#define NEED(n) need = (n); if (len < need) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
	switch (cls) {
	case 4: NEED(40) fill_basic(&s, q); d[8] = attrs_of(&s); d[9] = 0; break;
	case 5: NEED(24) q[0] = alloc; q[1] = size; d[4] = s.st_nlink; ((uint8_t *)buf)[20] = f->deleted; ((uint8_t *)buf)[21] = f->isdir; break;
	case 6: NEED(8) q[0] = s.st_ino; break;
	case 7: NEED(4) d[0] = 0; break;
	case 8: NEED(4) d[0] = f->access; break;
	case 9: case 48: if (len < 8) { st = STATUS_INFO_LENGTH_MISMATCH; break; } need = put_name(f, buf, len, &st); break;
	case 14: NEED(8) q[0] = place(f); break;
	case 16: NEED(4) d[0] = f->options & 0x103e; break;
	case 17: NEED(4) d[0] = 0; break;
	case 18:
		if (len < 104) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
		fill_basic(&s, q); d[8] = attrs_of(&s); d[9] = 0;
		q[5] = alloc; q[6] = size; d[14] = s.st_nlink; d[15] = 0; ((uint8_t *)buf)[60] = f->deleted; ((uint8_t *)buf)[61] = f->isdir;
		q[8] = s.st_ino; d[18] = 0; d[19] = f->access; q[10] = place(f); d[22] = f->options & 0x103e; d[23] = 0;
		need = 96 + put_name(f, (uint8_t *)buf + 96, len - 96, &st);
		break;
	case 22:
		if (f->isdir) break;
		NEED(24 + 14)
		d[0] = 0; d[1] = 14; q[1] = size; q[2] = alloc;
		{ static const WCHAR data[] = { ':', ':', '$', 'D', 'A', 'T', 'A' }; memcpy((uint8_t *)buf + 24, data, 14); }
		break;
	case 34: NEED(56) fill_basic(&s, q); q[4] = alloc; q[5] = size; d[12] = attrs_of(&s); d[13] = 0; break;
	case 35: NEED(8) d[0] = attrs_of(&s); d[1] = 0; break;
	case 59: NEED(24) q[0] = s.st_dev; q[1] = s.st_ino; q[2] = 0; break;
	default: st = STATUS_INVALID_INFO_CLASS; trace("NtQueryInformationFile class %d", cls);
	}
	io->Status = st;
	io_info(io, need);
	ob_put(ob);
	return st;
}

static NTSTATUS set_times(struct file *f, const int64_t *t, uint32_t attrs)
{
	struct timespec ts[2] = { { 0, UTIME_OMIT }, { 0, UTIME_OMIT } };
	char p[64];
	struct stat s;
	for (int i = 0; i < 2; i++) if (t[1 + i] > 0) {
		int64_t v = t[1 + i] - TICKS_1970;
		ts[i].tv_sec = v / 10000000 - (v % 10000000 < 0);
		ts[i].tv_nsec = (v % 10000000 + (v % 10000000 < 0 ? 10000000 : 0)) * 100;
	}
	snprintf(p, sizeof p, "/proc/self/fd/%d", f->fd);
	if (utimensat(AT_FDCWD, p, ts, 0)) return errno_status(errno);
	if (attrs && !fstat(f->fd, &s)) {
		mode_t m = attrs & 1 ? s.st_mode & ~0222 : s.st_mode | (s.st_mode & 0222 ? 0 : 0200);
		if (m != s.st_mode && chmod(p, m & 07777)) return errno_status(errno);
	}
	return STATUS_SUCCESS;
}

static NTSTATUS rename_or_link(struct file *f, const void *buf, bool link_, bool ex)
{
	const uint8_t *b = buf;
	uint32_t flags = *(const uint32_t *)b, n = *(const uint32_t *)(b + 16);
	bool replace = ex ? flags & 1 : b[0];
	UNICODE_STRING u = { n, n, (WCHAR *)(b + 20) };
	OBJECT_ATTRIBUTES oa = { sizeof oa, *(HANDLE *)(b + 8), &u, OBJ_CASE_INSENSITIVE, NULL, NULL };
	char to[4096], fixed[4096];
	/* a new name in another case keeps the case that was asked for */
	NTSTATUS st = nt_to_unix(&oa, to, sizeof to, true);
	if (st && st != STATUS_OBJECT_NAME_NOT_FOUND) return st;
	struct stat a, c;
	bool same = !st && !stat(to, &a) && !fstat(f->fd, &c) && a.st_dev == c.st_dev && a.st_ino == c.st_ino;
	if (same) {
		char want[1024];
		utf16_utf8(u.Buffer, n / 2, want, sizeof want);
		for (char *p = want; *p; p++) if (*p == '\\') *p = '/';
		char *w = strrchr(want, '/'), *o = strrchr(to, '/');
		snprintf(fixed, sizeof fixed, "%.*s%s", (int)(o - to), to, w ? w : want);
		strcpy(to, fixed);
	} else if (!st && !replace) return STATUS_OBJECT_NAME_COLLISION;
	else if (!st && S_ISDIR(a.st_mode) && !link_) return STATUS_ACCESS_DENIED;
	if (link_) {
		if (!st) unlink(to);
		return link(f->path, to) ? errno_status(errno) : STATUS_SUCCESS;
	}
	if (rename(f->path, to)) return errno_status(errno);
	free(f->path);
	f->path = strdup(to);
	return STATUS_SUCCESS;
}

static NTSTATUS set_disposition(struct file *f, bool del, bool now)
{
	struct stat s;
	if (del && !fstat(f->fd, &s)) {
		if (!(s.st_mode & 0222) && !S_ISLNK(s.st_mode)) return STATUS_CANNOT_DELETE;
		if (f->isdir) {
			DIR *d = opendir(f->path);
			struct dirent *e;
			int n = 0;
			while (d && (e = readdir(d))) n++;
			if (d) closedir(d);
			if (n > 2) return STATUS_DIRECTORY_NOT_EMPTY;
		}
	}
	f->deleted = del;
	if (del && now) {
		if (f->isdir ? rmdir(f->path) : unlink(f->path)) return errno_status(errno);
		f->deleted = false;
	}
	return STATUS_SUCCESS;
}

static MSABI NTSTATUS NtSetInformationFile(HANDLE h, IO_STATUS_BLOCK *io, void *buf, uint32_t len, int cls)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_FILE, &ob);
	(void)len;
	if (st) return st;
	struct file *f = &ob->file;
	int64_t *q = buf;
	uint32_t *d = buf;
	switch (cls) {
	case 4: st = set_times(f, q, d[8]); break;
	case 10: st = rename_or_link(f, buf, false, false); break;
	case 11: st = rename_or_link(f, buf, true, false); break;
	case 13: st = set_disposition(f, *(uint8_t *)buf, false); break;
	case 14: if (f->seekable && lseek(f->fd, q[0], SEEK_SET) < 0) st = errno_status(errno); break;
	case 19: case 20: {
		struct stat s;
		if (cls == 19 && (fstat(f->fd, &s) || q[0] >= s.st_size)) break;
		if (ftruncate(f->fd, q[0])) st = errno_status(errno);
		break;
	}
	case 23: break;
	case 30: {
		struct object *p;
		HANDLE port = ((HANDLE *)buf)[0];
		if (f->port) { ob_put(f->port); f->port = NULL; }
		if (port && !(st = ob_ref(port, OB_IOCP, &p))) { f->port = p; f->portkey = ((void **)buf)[1]; }
		break;
	}
	case 41: f->portflags |= d[0]; break;
	case 64: st = set_disposition(f, d[0] & 1, d[0] & 2); break;
	case 65: st = rename_or_link(f, buf, false, true); break;
	default: st = STATUS_INVALID_INFO_CLASS; trace("NtSetInformationFile class %d", cls);
	}
	io->Status = st;
	io_info(io, 0);
	ob_put(ob);
	return st;
}

static NTSTATUS attributes(OBJECT_ATTRIBUTES *oa, struct stat *s)
{
	char p[4096];
	NTSTATUS st = nt_to_unix(oa, p, sizeof p, false);
	if (!st && !strncmp(p, "pipe:", 5)) return STATUS_OBJECT_NAME_NOT_FOUND;
	if (!st && stat(p, s)) st = errno_status(errno);
	return st;
}

static MSABI NTSTATUS NtQueryAttributesFile(OBJECT_ATTRIBUTES *oa, int64_t *b)
{
	struct stat s;
	NTSTATUS st = attributes(oa, &s);
	if (!st) { fill_basic(&s, b); ((uint32_t *)b)[8] = attrs_of(&s); }
	return st;
}

static MSABI NTSTATUS NtQueryFullAttributesFile(OBJECT_ATTRIBUTES *oa, int64_t *b)
{
	struct stat s;
	NTSTATUS st = attributes(oa, &s);
	if (st) return st;
	fill_basic(&s, b);
	b[4] = s.st_blocks * 512ll;
	b[5] = S_ISREG(s.st_mode) ? s.st_size : 0;
	((uint32_t *)b)[12] = attrs_of(&s);
	return STATUS_SUCCESS;
}

static MSABI NTSTATUS NtQueryVolumeInformationFile(HANDLE h, IO_STATUS_BLOCK *io, void *buf, uint32_t len, int cls)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_FILE, &ob);
	if (st) return st;
	struct file *f = &ob->file;
	struct statvfs v;
	int64_t *q = buf;
	uint32_t *d = buf, need = 0;
	memset(&v, 0, sizeof v);
	if (f->fd >= 0) fstatvfs(f->fd, &v);
	uint32_t bs = v.f_frsize ? v.f_frsize : 4096;
	switch (cls) {
	case 1: NEED(18) memset(buf, 0, 18); d[2] = f->dev ^ f->dev >> 32; break;
	case 3: NEED(24) q[0] = v.f_blocks; q[1] = v.f_bavail; d[4] = bs / 512; d[5] = 512; break;
	case 4: NEED(8) d[0] = f->kind; d[1] = 0x20; break;
	case 5: {
		static const WCHAR ntfs[] = { 'N', 'T', 'F', 'S' };
		NEED(20) d[0] = 0x4f | 0x3e00000; d[1] = 255; d[2] = 8; memcpy(d + 3, ntfs, 8); break;
	}
	case 7: NEED(32) q[0] = v.f_blocks; q[1] = v.f_bavail; q[2] = v.f_bfree; d[6] = bs / 512; d[7] = 512; break;
	default: st = STATUS_INVALID_INFO_CLASS;
	}
	io->Status = st;
	io_info(io, need);
	ob_put(ob);
	return st;
}

/* ---- directories ---------------------------------------------------------------- */

struct direntry { char *name; };

static int by_name(const void *a, const void *b) { return strcasecmp(((const struct direntry *)a)->name, ((const struct direntry *)b)->name); }

static WCHAR up(WCHAR c)
{
	if (c >= 128) return towupper(c);
	return c >= 'a' && c <= 'z' ? c - 32 : c;
}

/* Windows wildcards: * ? and the DOS forms < (star before the last dot), > (? that also matches a missing char), " (a dot or the end) */
static bool match(const WCHAR *p, const WCHAR *pe, const WCHAR *s, const WCHAR *se)
{
	for (; p < pe; p++) {
		if (*p == '*' || *p == '<') {
			for (const WCHAR *t = s; t <= se; t++) if (match(p + 1, pe, t, se)) return true;
			return false;
		}
		if (*p == '"' && s == se) continue;
		if (*p == '>' && (s == se || *s == '.')) { if (s < se && p + 1 < pe) continue; if (s == se) continue; }
		if (s == se) return false;
		if (*p != '?' && *p != '>' && !(*p == '"' && *s == '.') && up(*p) != up(*s)) return false;
		s++;
	}
	return s == se;
}

static NTSTATUS read_dir(struct file *f, const UNICODE_STRING *mask)
{
	DIR *d = opendir(f->path);
	struct dirent *e;
	struct direntry *v = NULL;
	int n = 0, cap = 0;
	if (!d) return errno_status(errno);
	while ((e = readdir(d))) {
		WCHAR w[256];
		size_t l = utf8_utf16(e->d_name, strlen(e->d_name), w, 256);
		if (mask && mask->Length && !match(mask->Buffer, mask->Buffer + mask->Length / 2, w, w + l)) continue;
		if (n == cap) v = realloc(v, (cap = cap ? cap * 2 : 64) * sizeof *v);
		v[n++].name = strdup(e->d_name);
	}
	closedir(d);
	qsort(v, n, sizeof *v, by_name);
	/* one block: pointers, then nothing to free one by one later */
	size_t total = n * sizeof *v;
	for (int i = 0; i < n; i++) total += strlen(v[i].name) + 1;
	struct direntry *b = malloc(total + 1);
	char *s = (char *)(b + n);
	for (int i = 0; i < n; i++) { b[i].name = s; s = stpcpy(s, v[i].name) + 1; free(v[i].name); }
	free(v);
	free(f->dirbuf);
	f->dirbuf = b;
	f->dirn = n;
	f->diri = 0;
	return STATUS_SUCCESS;
}

static MSABI NTSTATUS NtQueryDirectoryFile(HANDLE h, HANDLE event, void *apc, void *apcctx, IO_STATUS_BLOCK *io, void *buf, uint32_t len, int cls,
	BOOLEAN single, UNICODE_STRING *mask, BOOLEAN restart)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_FILE, &ob);
	if (st) return st;
	struct file *f = &ob->file;
	static const uint8_t head[] = { [1] = 64, [2] = 68, [3] = 94, [12] = 12, [37] = 104, [38] = 80 };
	bool first = !f->dirbuf || restart;
	if (cls >= (int)sizeof head || !head[cls]) { ob_put(ob); return STATUS_INVALID_INFO_CLASS; }
	if (!f->isdir) { ob_put(ob); return STATUS_INVALID_PARAMETER; }
	if (first && (st = read_dir(f, mask))) { ob_put(ob); return st; }
	uint32_t used = 0, last = 0;
	struct direntry *v = f->dirbuf;
	while (f->diri < f->dirn) {
		char p[4096];
		struct stat s;
		WCHAR w[256];
		const char *name = v[f->diri].name;
		uint32_t nl = utf8_utf16(name, strlen(name), w, 256) * 2, at = UP(used, 8);
		if (at + head[cls] + nl > len) {
			if (!used) st = STATUS_BUFFER_OVERFLOW;
			break;
		}
		f->diri++;
		snprintf(p, sizeof p, "%s/%s", f->path, name);
		if (stat(p, &s) && lstat(p, &s)) continue;
		uint8_t *b = (uint8_t *)buf + at;
		uint32_t *d = (uint32_t *)b;
		int64_t *q = (int64_t *)b;
		memset(b, 0, head[cls]);
		if (used) *(uint32_t *)((uint8_t *)buf + last) = at - last;
		if (cls == 12) d[2] = nl;
		else {
			fill_basic(&s, q + 1);
			q[5] = S_ISREG(s.st_mode) ? s.st_size : 0;
			q[6] = s.st_blocks * 512ll;
			d[14] = attrs_of(&s);
			d[15] = nl;
			if (cls == 37) memcpy(b + 96, &s.st_ino, 8);
			if (cls == 38) memcpy(b + 72, &s.st_ino, 8);
		}
		memcpy(b + head[cls], w, nl);
		last = at;
		used = at + head[cls] + nl;
		if (single) break;
	}
	if (!used && !st) st = first && !f->dirn ? STATUS_NO_SUCH_FILE : STATUS_NO_MORE_FILES;
	st = finish(ob, event, apc, apcctx, io, st, used);
	ob_put(ob);
	return st;
}

static MSABI NTSTATUS NtFlushBuffersFile(HANDLE h, IO_STATUS_BLOCK *io)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_FILE, &ob);
	if (st) return st;
	if (ob->file.fd >= 0 && fsync(ob->file.fd) && errno != EINVAL && errno != EROFS) st = errno_status(errno);
	io->Status = st;
	io_info(io, 0);
	ob_put(ob);
	return st;
}

static NTSTATUS range_lock(HANDLE h, IO_STATUS_BLOCK *io, const LARGE_INTEGER *off, const LARGE_INTEGER *len, int type, bool wait)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_FILE, &ob);
	if (st) return st;
	uint64_t a = off->QuadPart, n = len->QuadPart;
	if (a > INT64_MAX) a = INT64_MAX - 1;
	if (n > INT64_MAX - a) n = INT64_MAX - a;
	struct flock l = { .l_type = type, .l_whence = SEEK_SET, .l_start = a, .l_len = n };
	if (type == F_WRLCK && (fcntl(ob->file.fd, F_GETFL) & O_ACCMODE) == O_RDONLY) l.l_type = F_RDLCK;
	if (n && fcntl(ob->file.fd, wait ? F_OFD_SETLKW : F_OFD_SETLK, &l)) st = errno == EAGAIN || errno == EACCES ? STATUS_LOCK_NOT_GRANTED : errno_status(errno);
	io->Status = st;
	io_info(io, 0);
	ob_put(ob);
	return st;
}

static MSABI NTSTATUS NtLockFile(HANDLE h, HANDLE event, void *apc, void *apcctx, IO_STATUS_BLOCK *io, LARGE_INTEGER *off, LARGE_INTEGER *len, uint32_t key, BOOLEAN fail, BOOLEAN excl)
{
	struct object *ob;
	(void)key;
	NTSTATUS st = range_lock(h, io, off, len, excl ? F_WRLCK : F_RDLCK, !fail);
	if (!st && (event || apc) && !ob_ref(h, OB_FILE, &ob)) { finish(ob, event, apc, apcctx, io, 0, 0); ob_put(ob); }
	return st;
}

static MSABI NTSTATUS NtUnlockFile(HANDLE h, IO_STATUS_BLOCK *io, LARGE_INTEGER *off, LARGE_INTEGER *len, uint32_t key)
{
	(void)key;
	return range_lock(h, io, off, len, F_UNLCK, false);
}

static MSABI NTSTATUS NtCancelIoFileEx(HANDLE h, IO_STATUS_BLOCK *io, IO_STATUS_BLOCK *out)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_FILE, &ob);
	if (st) return st;
	st = (ob->file.pipe && pipe_cancel(ob, io)) || (ob->file.issock && sock_cancel(ob, io)) ? STATUS_SUCCESS : STATUS_NOT_FOUND;
	out->Status = st;
	out->Information = 0;
	ob_put(ob);
	return st;
}

static MSABI NTSTATUS NtDeleteFile(OBJECT_ATTRIBUTES *oa)
{
	char p[4096];
	NTSTATUS st = nt_to_unix(oa, p, sizeof p, false);
	if (!st && remove(p)) st = errno_status(errno);
	return st;
}

static MSABI NTSTATUS NtFsControlFile(HANDLE h, HANDLE event, void *apc, void *apcctx, IO_STATUS_BLOCK *io, uint32_t code, void *in, uint32_t inlen, void *out, uint32_t outlen)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_FILE, &ob);
	(void)apc;
	if (st) return st;
	if (code >> 16 == 0x11) st = pipe_control(ob, code, event, apcctx, io, in, inlen, out, outlen);
	else {
		if (code == 0x900c4 || code == 0x980c8) st = STATUS_SUCCESS;            /* set sparse, zero data */
		else if (code == 0x900a8) st = (NTSTATUS)0xC0000275;                    /* not a reparse point */
		else { st = STATUS_INVALID_DEVICE_REQUEST; trace("NtFsControlFile %x", code); }
		if (code == 0x980c8) {
			int64_t *r = in;
			if (fallocate(ob->file.fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, r[0], r[1] - r[0])) st = errno_status(errno);
		}
		finish(ob, event, NULL, apcctx, io, st, 0);
	}
	ob_put(ob);
	return st;
}

static MSABI NTSTATUS NtDeviceIoControlFile(HANDLE h, HANDLE event, void *apc, void *apcctx, IO_STATUS_BLOCK *io, uint32_t code, void *in, uint32_t inlen, void *out, uint32_t outlen)
{
	struct object *ob;
	NTSTATUS st = ob_ref(h, OB_FILE, &ob);
	(void)out; (void)outlen;
	if (st) return st;
	if (code == RTX_IOCTL_SOCKET && ob->file.issock) { st = sock_control(ob, event, apc, apcctx, io, in, inlen); ob_put(ob); return st; }
	trace("NtDeviceIoControlFile %x", code);
	io->Status = STATUS_INVALID_DEVICE_REQUEST;
	io_info(io, 0);
	ob_put(ob);
	return STATUS_INVALID_DEVICE_REQUEST;
}

const struct call file_calls[] = {
#define C(n, f) { n, #f, f }
	C(0x080, NtCreateFile), C(0x081, NtOpenFile), C(0x082, NtReadFile), C(0x083, NtWriteFile), C(0x084, NtQueryInformationFile),
	C(0x085, NtSetInformationFile), C(0x086, NtQueryDirectoryFile), C(0x087, NtQueryAttributesFile), C(0x088, NtQueryFullAttributesFile),
	C(0x089, NtQueryVolumeInformationFile), C(0x08a, NtFlushBuffersFile), C(0x08b, NtLockFile), C(0x08c, NtUnlockFile),
	C(0x08d, NtCancelIoFileEx), C(0x08e, NtDeleteFile), C(0x090, NtFsControlFile), C(0x091, NtDeviceIoControlFile),
	{ 0, NULL, NULL }
};
