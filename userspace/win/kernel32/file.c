/* SPDX-License-Identifier: EUPL-1.2 */
/* file.c: opening, reading, writing, attributes, copy, move, delete, find */
#include "k32.h"
#include <winioctl.h>

/* what SetFileAttributes may change */
#define SETTABLE (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_TEMPORARY | \
	FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED)

BOOL file_nt_name(const WCHAR *s, UNICODE_STRING *nt)
{
	return good(RtlDosPathNameToNtPathName_U_WithStatus(s, nt, NULL, NULL));
}

/* the NT name of a file as object attributes; the caller frees the name */
static BOOL nt_object(const WCHAR *name, UNICODE_STRING *u, OBJECT_ATTRIBUTES *oa)
{
	if (!file_nt_name(name, u)) return FALSE;
	InitializeObjectAttributes(oa, u, OBJ_CASE_INSENSITIVE, NULL, NULL);
	return TRUE;
}

/* ---- open, close ------------------------------------------------------------------------- */

EXPORT HANDLE WINAPI CreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE template)
{
	static const BYTE map[] = { 0, FILE_CREATE, FILE_OVERWRITE_IF, FILE_OPEN, FILE_OPEN_IF, FILE_OVERWRITE };
	UNICODE_STRING u;
	OBJECT_ATTRIBUTES oa;
	IO_STATUS_BLOCK io;
	HANDLE h;
	(void)template;
	if (!name || !*name) { set_error(ERROR_PATH_NOT_FOUND); return INVALID_HANDLE_VALUE; }
	if (disp < CREATE_NEW || disp > TRUNCATE_EXISTING) { set_error(ERROR_INVALID_PARAMETER); return INVALID_HANDLE_VALUE; }
	ULONG dev = RtlIsDosDeviceName_U(name);
	if (dev || (name[0] == '\\' && name[1] == '\\' && name[2] == '.')) {
		const WCHAR *d = dev ? (const WCHAR *)((const BYTE *)name + (dev & 0xffff)) : name + 4;
		if (!_wcsnicmp(d, L"CON", 3) && (!d[3] || !_wcsicmp(d, L"CONIN$") || !_wcsicmp(d, L"CONOUT$"))) return console_open(d, access, sa);
	}
	if (!file_nt_name(name, &u)) return INVALID_HANDLE_VALUE;
	InitializeObjectAttributes(&oa, &u, OBJ_CASE_INSENSITIVE | (sa && sa->bInheritHandle ? OBJ_INHERIT : 0), NULL, sa ? sa->lpSecurityDescriptor : NULL);
	ULONG opt = 0;
	if (!(flags & FILE_FLAG_OVERLAPPED)) opt |= FILE_SYNCHRONOUS_IO_NONALERT;
	if (flags & FILE_FLAG_BACKUP_SEMANTICS) opt |= FILE_OPEN_FOR_BACKUP_INTENT; else opt |= FILE_NON_DIRECTORY_FILE;
	if (flags & FILE_FLAG_WRITE_THROUGH) opt |= FILE_WRITE_THROUGH;
	if (flags & FILE_FLAG_NO_BUFFERING) opt |= FILE_NO_INTERMEDIATE_BUFFERING;
	if (flags & FILE_FLAG_SEQUENTIAL_SCAN) opt |= FILE_SEQUENTIAL_ONLY;
	if (flags & FILE_FLAG_RANDOM_ACCESS) opt |= FILE_RANDOM_ACCESS;
	if (flags & FILE_FLAG_OPEN_REPARSE_POINT) opt |= FILE_OPEN_REPARSE_POINT;
	if (flags & FILE_FLAG_DELETE_ON_CLOSE) { opt |= FILE_DELETE_ON_CLOSE; access |= DELETE; }
	ULONG attr = flags & 0xffff & ~FILE_ATTRIBUTE_NORMAL;
	NTSTATUS st = NtCreateFile(&h, access | SYNCHRONIZE | FILE_READ_ATTRIBUTES, &oa, &io, NULL, attr ? attr : FILE_ATTRIBUTE_NORMAL, share, map[disp], opt, NULL, 0);
	WCHAR last = u.Buffer[u.Length / 2 - 1];
	RtlFreeUnicodeString(&u);
	if (!NT_SUCCESS(st)) {
		if (st == STATUS_OBJECT_NAME_COLLISION) set_error(ERROR_FILE_EXISTS);
		else if (st == STATUS_FILE_IS_A_DIRECTORY && last == '\\') set_error(ERROR_PATH_NOT_FOUND);
		else good(st);
		return INVALID_HANDLE_VALUE;
	}
	set_error((disp == CREATE_ALWAYS && io.Information == FILE_OVERWRITTEN_) || (disp == OPEN_ALWAYS && io.Information == FILE_OPENED_) ? ERROR_ALREADY_EXISTS : 0);
	return h;
}
EXPORT HANDLE WINAPI CreateFileA(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE t) { WTMP(w, name); return CreateFileW(w.s, access, share, sa, disp, flags, t); }
EXPORT HANDLE WINAPI CreateFile2(LPCWSTR name, DWORD access, DWORD share, DWORD disp, LPCREATEFILE2_EXTENDED_PARAMETERS p)
{
	return CreateFileW(name, access, share, p ? p->lpSecurityAttributes : NULL, disp, p ? p->dwFileAttributes | p->dwFileFlags | p->dwSecurityQosFlags : 0, NULL);
}

EXPORT HANDLE WINAPI ReOpenFile(HANDLE h, DWORD access, DWORD share, DWORD flags)
{
	WCHAR name[2048];
	DWORD n = GetFinalPathNameByHandleW(h, name, COUNT(name), 0);
	(void)share;
	return n && n < COUNT(name) ? CreateFileW(name, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, flags, NULL) : INVALID_HANDLE_VALUE;
}

EXPORT HFILE WINAPI OpenFile(LPCSTR name, LPOFSTRUCT of, UINT mode)
{
	DWORD access = (mode & 3) == OF_WRITE ? GENERIC_WRITE : (mode & 3) == OF_READWRITE ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ;
	HANDLE h = CreateFileA(name, access, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, mode & OF_CREATE ? CREATE_ALWAYS : OPEN_EXISTING, 0, NULL);
	of->cBytes = sizeof *of;
	GetFullPathNameA(name, sizeof of->szPathName, of->szPathName, NULL);
	of->nErrCode = h == INVALID_HANDLE_VALUE ? last_error() : 0;
	if (mode & OF_EXIST && h != INVALID_HANDLE_VALUE) { CloseHandle(h); return 1; }
	return (HFILE)(LONG_PTR)h;
}
/* the files of 16-bit Windows, by numbers: they are handles here, too */
static DWORD old_access(int mode) { return (mode & 3) == OF_WRITE ? GENERIC_WRITE : (mode & 3) == OF_READWRITE ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ; }
static DWORD old_share(int mode)
{
	switch (mode & 0x70) {
	case OF_SHARE_EXCLUSIVE: return 0;
	case OF_SHARE_DENY_WRITE: return FILE_SHARE_READ;
	case OF_SHARE_DENY_READ: return FILE_SHARE_WRITE;
	}
	return FILE_SHARE_READ | FILE_SHARE_WRITE;
}
EXPORT HFILE WINAPI _lopen(LPCSTR name, int mode) { return (HFILE)(LONG_PTR)CreateFileA(name, old_access(mode), old_share(mode), NULL, OPEN_EXISTING, 0, NULL); }
EXPORT HFILE WINAPI _lcreat(LPCSTR name, int attr) { return (HFILE)(LONG_PTR)CreateFileA(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, (DWORD)attr & 7, NULL); }
EXPORT LONG WINAPI _hread(HFILE h, LPVOID p, LONG n) { DWORD got; return ReadFile((HANDLE)(LONG_PTR)h, p, (DWORD)n, &got, NULL) ? (LONG)got : HFILE_ERROR; }
EXPORT UINT WINAPI _lread(HFILE h, LPVOID p, UINT n) { return (UINT)_hread(h, p, (LONG)n); }
EXPORT LONG WINAPI _hwrite(HFILE h, LPCSTR p, LONG n)
{
	DWORD put = 0;
	/* writing nothing cuts the file off here */
	if (!n) return SetEndOfFile((HANDLE)(LONG_PTR)h) ? 0 : HFILE_ERROR;
	return WriteFile((HANDLE)(LONG_PTR)h, p, (DWORD)n, &put, NULL) ? (LONG)put : HFILE_ERROR;
}
EXPORT UINT WINAPI _lwrite(HFILE h, LPCSTR p, UINT n) { return (UINT)_hwrite(h, p, (LONG)n); }
EXPORT LONG WINAPI _llseek(HFILE h, LONG at, int from) { return (LONG)SetFilePointer((HANDLE)(LONG_PTR)h, at, NULL, (DWORD)from); }
EXPORT HFILE WINAPI _lclose(HFILE h) { return CloseHandle((HANDLE)(LONG_PTR)h) ? 0 : HFILE_ERROR; }

/* ---- read, write ------------------------------------------------------------------------------ */

EXPORT WINBOOL WINAPI ReadFile(HANDLE h, LPVOID buf, DWORD n, LPDWORD got, LPOVERLAPPED ov)
{
	IO_STATUS_BLOCK io;
	NTSTATUS st;
	if (got) *got = 0;
	if (ov) {
		LARGE_INTEGER off = { .LowPart = ov->Offset, .HighPart = ov->OffsetHigh };
		void *ctx = (ULONG_PTR)ov->hEvent & 1 ? NULL : ov;
		ov->Internal = STATUS_PENDING;
		ov->InternalHigh = 0;
		st = NtReadFile(h, (HANDLE)((ULONG_PTR)ov->hEvent & ~1ull), NULL, ctx, (void *)ov, buf, n, &off, NULL);
		if (st == STATUS_PENDING) return fail(ERROR_IO_PENDING);
		if (got) *got = ov->InternalHigh;
		return good(st);
	}
	if (is_console(h)) return console_read(h, buf, n, got);
	st = NtReadFile(h, NULL, NULL, NULL, &io, buf, n, NULL, NULL);
	if (st == STATUS_PENDING) { NtWaitForSingleObject(h, FALSE, NULL); st = io.Status; }
	if (st == STATUS_END_OF_FILE) return TRUE;
	if (NT_SUCCESS(st)) { if (got) *got = io.Information; return TRUE; }
	if (st == STATUS_BUFFER_OVERFLOW && got) *got = io.Information;         /* rest of a pipe message */
	return good(st) ? TRUE : fail(st == STATUS_BUFFER_OVERFLOW ? ERROR_MORE_DATA : last_error());
}

EXPORT WINBOOL WINAPI WriteFile(HANDLE h, LPCVOID buf, DWORD n, LPDWORD got, LPOVERLAPPED ov)
{
	IO_STATUS_BLOCK io;
	NTSTATUS st;
	if (got) *got = 0;
	if (ov) {
		LARGE_INTEGER off = { .LowPart = ov->Offset, .HighPart = ov->OffsetHigh };
		void *ctx = (ULONG_PTR)ov->hEvent & 1 ? NULL : ov;
		ov->Internal = STATUS_PENDING;
		ov->InternalHigh = 0;
		st = NtWriteFile(h, (HANDLE)((ULONG_PTR)ov->hEvent & ~1ull), NULL, ctx, (void *)ov, buf, n, &off, NULL);
		if (st == STATUS_PENDING) return fail(ERROR_IO_PENDING);
		if (got) *got = ov->InternalHigh;
		return good(st);
	}
	if (is_console(h)) return console_write(h, buf, n, got);
	st = NtWriteFile(h, NULL, NULL, NULL, &io, buf, n, NULL, NULL);
	if (st == STATUS_PENDING) { NtWaitForSingleObject(h, FALSE, NULL); st = io.Status; }
	if (NT_SUCCESS(st) && got) *got = io.Information;
	return good(st);
}

static void NTAPI io_done(void *fn, IO_STATUS_BLOCK *io, ULONG r)
{
	(void)r;
	((LPOVERLAPPED_COMPLETION_ROUTINE)fn)(NT_SUCCESS(io->Status) ? 0 : RtlNtStatusToDosError(io->Status), io->Information, (LPOVERLAPPED)io);
}
EXPORT WINBOOL WINAPI ReadFileEx(HANDLE h, LPVOID buf, DWORD n, LPOVERLAPPED ov, LPOVERLAPPED_COMPLETION_ROUTINE fn)
{
	LARGE_INTEGER off = { .LowPart = ov->Offset, .HighPart = ov->OffsetHigh };
	ov->Internal = STATUS_PENDING;
	return good(NtReadFile(h, NULL, io_done, (void *)fn, (void *)ov, buf, n, &off, NULL));
}
EXPORT WINBOOL WINAPI WriteFileEx(HANDLE h, LPCVOID buf, DWORD n, LPOVERLAPPED ov, LPOVERLAPPED_COMPLETION_ROUTINE fn)
{
	LARGE_INTEGER off = { .LowPart = ov->Offset, .HighPart = ov->OffsetHigh };
	ov->Internal = STATUS_PENDING;
	return good(NtWriteFile(h, NULL, io_done, (void *)fn, (void *)ov, buf, n, &off, NULL));
}
EXPORT WINBOOL WINAPI ReadFileScatter(HANDLE h, FILE_SEGMENT_ELEMENT *s, DWORD n, LPDWORD r, LPOVERLAPPED ov) { (void)h; (void)s; (void)n; (void)r; (void)ov; return fail(ERROR_NOT_SUPPORTED); }
EXPORT WINBOOL WINAPI WriteFileGather(HANDLE h, FILE_SEGMENT_ELEMENT *s, DWORD n, LPDWORD r, LPOVERLAPPED ov) { (void)h; (void)s; (void)n; (void)r; (void)ov; return fail(ERROR_NOT_SUPPORTED); }

EXPORT WINBOOL WINAPI CancelIoEx(HANDLE h, LPOVERLAPPED ov) { IO_STATUS_BLOCK io; return good(NtCancelIoFileEx(h, (void *)ov, &io)); }
EXPORT WINBOOL WINAPI CancelIo(HANDLE h) { IO_STATUS_BLOCK io; NTSTATUS st = NtCancelIoFileEx(h, NULL, &io); return st == STATUS_NOT_FOUND || good(st); }
EXPORT WINBOOL WINAPI CancelSynchronousIo(HANDLE t) { (void)t; return fail(ERROR_NOT_FOUND); }
EXPORT WINBOOL WINAPI FlushFileBuffers(HANDLE h) { IO_STATUS_BLOCK io; if (is_console(h)) return TRUE; return good(NtFlushBuffersFile(h, &io)); }

/* ---- position, size -------------------------------------------------------------------------------- */

EXPORT WINBOOL WINAPI SetFilePointerEx(HANDLE h, LARGE_INTEGER d, PLARGE_INTEGER out, DWORD how)
{
	IO_STATUS_BLOCK io;
	FILE_POSITION_INFORMATION p;
	FILE_STANDARD_INFORMATION s;
	if (how == FILE_CURRENT) { if (!good(NtQueryInformationFile(h, &io, &p, sizeof p, FilePositionInformation))) return FALSE; d.QuadPart += p.CurrentByteOffset.QuadPart; }
	else if (how == FILE_END) { if (!good(NtQueryInformationFile(h, &io, &s, sizeof s, FileStandardInformation))) return FALSE; d.QuadPart += s.EndOfFile.QuadPart; }
	else if (how != FILE_BEGIN) return fail(ERROR_INVALID_PARAMETER);
	if (d.QuadPart < 0) return fail(ERROR_NEGATIVE_SEEK);
	p.CurrentByteOffset = d;
	if (!good(NtSetInformationFile(h, &io, &p, sizeof p, FilePositionInformation))) return FALSE;
	if (out) *out = d;
	return TRUE;
}
EXPORT DWORD WINAPI SetFilePointer(HANDLE h, LONG lo, PLONG hi, DWORD how)
{
	LARGE_INTEGER d, r;
	if (hi) { d.LowPart = lo; d.HighPart = *hi; } else d.QuadPart = lo;
	if (!SetFilePointerEx(h, d, &r, how)) return INVALID_SET_FILE_POINTER;
	if (hi) *hi = r.HighPart;
	else if (r.HighPart) { set_error(ERROR_INVALID_PARAMETER); return INVALID_SET_FILE_POINTER; }
	set_error(0);
	return r.LowPart;
}
EXPORT WINBOOL WINAPI SetEndOfFile(HANDLE h)
{
	IO_STATUS_BLOCK io;
	FILE_POSITION_INFORMATION p;
	if (!good(NtQueryInformationFile(h, &io, &p, sizeof p, FilePositionInformation))) return FALSE;
	return good(NtSetInformationFile(h, &io, &p, sizeof p, FileEndOfFileInformation));
}
EXPORT WINBOOL WINAPI SetFileValidData(HANDLE h, LONGLONG n) { (void)h; (void)n; return fail(ERROR_PRIVILEGE_NOT_HELD); }
EXPORT WINBOOL WINAPI GetFileSizeEx(HANDLE h, PLARGE_INTEGER n)
{
	IO_STATUS_BLOCK io;
	FILE_STANDARD_INFORMATION s;
	if (!good(NtQueryInformationFile(h, &io, &s, sizeof s, FileStandardInformation))) return FALSE;
	*n = s.EndOfFile;
	return TRUE;
}
EXPORT DWORD WINAPI GetFileSize(HANDLE h, LPDWORD hi)
{
	LARGE_INTEGER n;
	if (!GetFileSizeEx(h, &n)) return INVALID_FILE_SIZE;
	if (hi) *hi = n.HighPart;
	if (n.LowPart == INVALID_FILE_SIZE) set_error(0);
	return n.LowPart;
}

/* ---- information --------------------------------------------------------------------------------------- */

EXPORT DWORD WINAPI GetFileType(HANDLE h)
{
	FILE_FS_DEVICE_INFORMATION d;
	IO_STATUS_BLOCK io;
	switch ((DWORD)(ULONG_PTR)h) { case STD_INPUT_HANDLE: case STD_OUTPUT_HANDLE: case STD_ERROR_HANDLE: h = GetStdHandle((DWORD)(ULONG_PTR)h); }
	if (!good(NtQueryVolumeInformationFile(h, &io, &d, sizeof d, FileFsDeviceInformation))) return FILE_TYPE_UNKNOWN;
	set_error(0);
	switch (d.DeviceType) {
	case FILE_DEVICE_CONSOLE_: case FILE_DEVICE_NULL_: return FILE_TYPE_CHAR;
	case FILE_DEVICE_NAMED_PIPE_: return FILE_TYPE_PIPE;
	case FILE_DEVICE_DISK_: return FILE_TYPE_DISK;
	}
	return FILE_TYPE_UNKNOWN;
}

EXPORT WINBOOL WINAPI GetFileInformationByHandle(HANDLE h, LPBY_HANDLE_FILE_INFORMATION o)
{
	BYTE b[sizeof(FILE_ALL_INFORMATION) + 8192];
	FILE_ALL_INFORMATION *a = (void *)b;
	FILE_FS_VOLUME_INFORMATION *v = (void *)b;
	IO_STATUS_BLOCK io;
	memset(o, 0, sizeof *o);
	NTSTATUS st = NtQueryVolumeInformationFile(h, &io, v, 600, FileFsVolumeInformation);
	if (NT_SUCCESS(st) || st == STATUS_BUFFER_OVERFLOW) o->dwVolumeSerialNumber = v->VolumeSerialNumber;
	st = NtQueryInformationFile(h, &io, a, sizeof b, FileAllInformation);
	if (st != STATUS_BUFFER_OVERFLOW && !good(st)) return FALSE;
	o->dwFileAttributes = a->BasicInformation.FileAttributes;
	memcpy(&o->ftCreationTime, &a->BasicInformation.CreationTime, 8);
	memcpy(&o->ftLastAccessTime, &a->BasicInformation.LastAccessTime, 8);
	memcpy(&o->ftLastWriteTime, &a->BasicInformation.LastWriteTime, 8);
	o->nFileSizeHigh = a->StandardInformation.EndOfFile.HighPart; o->nFileSizeLow = a->StandardInformation.EndOfFile.LowPart;
	o->nNumberOfLinks = a->StandardInformation.NumberOfLinks;
	o->nFileIndexHigh = a->InternalInformation.IndexNumber.HighPart; o->nFileIndexLow = a->InternalInformation.IndexNumber.LowPart;
	return TRUE;
}

EXPORT WINBOOL WINAPI GetFileInformationByHandleEx(HANDLE h, FILE_INFO_BY_HANDLE_CLASS c, LPVOID b, DWORD n)
{
	IO_STATUS_BLOCK io;
	NTSTATUS st;
	int cls;
	BOOL restart = FALSE;
	switch (c) {
	case FileBasicInfo: cls = FileBasicInformation; break;
	case FileStandardInfo: cls = FileStandardInformation; break;
	case FileNameInfo: cls = FileNameInformation; break;
	case FileStreamInfo: cls = FileStreamInformation; break;
	case FileAttributeTagInfo: cls = FileAttributeTagInformation; break;
	case FileAlignmentInfo: cls = FileAlignmentInformation; break;
	case FileIdInfo: cls = FileIdInformation; break;
	case FileIdBothDirectoryRestartInfo: restart = TRUE; /* fall through */
	case FileIdBothDirectoryInfo: cls = FileIdBothDirectoryInformation; goto dir;
	case FileFullDirectoryRestartInfo: restart = TRUE; /* fall through */
	case FileFullDirectoryInfo: cls = FileFullDirectoryInformation; goto dir;
	default: return fail(c == FileRemoteProtocolInfo || c == FileStorageInfo ? ERROR_NOT_SUPPORTED : ERROR_INVALID_PARAMETER);
	}
	return good(NtQueryInformationFile(h, &io, b, n, cls));
dir:
	st = NtQueryDirectoryFile(h, NULL, NULL, NULL, &io, b, n, cls, FALSE, NULL, restart);
	return st == STATUS_NO_SUCH_FILE ? fail(ERROR_NO_MORE_FILES) : good(st);
}

EXPORT WINBOOL WINAPI SetFileInformationByHandle(HANDLE h, FILE_INFO_BY_HANDLE_CLASS c, LPVOID b, DWORD n)
{
	IO_STATUS_BLOCK io;
	int cls;
	switch ((int)c) {
	case FileBasicInfo: cls = FileBasicInformation; break;
	case FileRenameInfo: case 22: {         /* the name is a DOS path here and an NT path below; 22 = FileRenameInfoEx */
		const FILE_RENAME_INFORMATION *in = b;
		WCHAR *w = mem_get(in->FileNameLength + 2);
		UNICODE_STRING u;
		memcpy(w, in->FileName, in->FileNameLength);
		BOOL ok = file_nt_name(w, &u);
		mem_put(w);
		if (!ok) return FALSE;
		SIZE_T k = sizeof(FILE_RENAME_INFORMATION) + u.Length;
		FILE_RENAME_INFORMATION *r = mem_get(k);
		r->Flags = in->Flags;
		r->FileNameLength = u.Length;
		memcpy(r->FileName, u.Buffer, u.Length);
		NTSTATUS st = NtSetInformationFile(h, &io, r, k, c == FileRenameInfo ? FileRenameInformation : FileRenameInformationEx);
		mem_put(r);
		RtlFreeUnicodeString(&u);
		return good(st);
	}
	case FileDispositionInfo: cls = FileDispositionInformation; break;
	case 21: cls = FileDispositionInformationEx; break;
	case FileAllocationInfo: cls = FileAllocationInformation; break;
	case FileEndOfFileInfo: cls = FileEndOfFileInformation; break;
	case FileIoPriorityHintInfo: return TRUE;
	default: return fail(ERROR_INVALID_PARAMETER);
	}
	return good(NtSetInformationFile(h, &io, b, n, cls));
}

EXPORT WINBOOL WINAPI GetFileTime(HANDLE h, LPFILETIME c, LPFILETIME a, LPFILETIME w)
{
	FILE_BASIC_INFORMATION b;
	IO_STATUS_BLOCK io;
	if (!good(NtQueryInformationFile(h, &io, &b, sizeof b, FileBasicInformation))) return FALSE;
	if (c) memcpy(c, &b.CreationTime, 8);
	if (a) memcpy(a, &b.LastAccessTime, 8);
	if (w) memcpy(w, &b.LastWriteTime, 8);
	return TRUE;
}
EXPORT WINBOOL WINAPI SetFileTime(HANDLE h, const FILETIME *c, const FILETIME *a, const FILETIME *w)
{
	FILE_BASIC_INFORMATION b = { 0 };
	IO_STATUS_BLOCK io;
	if (c) memcpy(&b.CreationTime, c, 8);
	if (a) memcpy(&b.LastAccessTime, a, 8);
	if (w) memcpy(&b.LastWriteTime, w, 8);
	return good(NtSetInformationFile(h, &io, &b, sizeof b, FileBasicInformation));
}

EXPORT DWORD WINAPI GetFinalPathNameByHandleW(HANDLE h, LPWSTR out, DWORD max, DWORD flags)
{
	BYTE b[8200];
	OBJECT_NAME_INFORMATION *n = (void *)b;
	ULONG got;
	if (!good(NtQueryObject(h, ObjectNameInformation, b, sizeof b, &got))) return 0;
	const WCHAR *s = n->Name.Buffer;
	SIZE_T l = n->Name.Length / 2;
	WCHAR full[4096] = L"\\\\?\\";
	SIZE_T k = 4;
	/* the kernel gives \??\X:\..., the DOS form of the file */
	if (l > 4 && !wcsncmp(s, L"\\??\\", 4)) { s += 4; l -= 4; }
	if (flags & VOLUME_NAME_NONE) { k = 0; if (l > 2 && s[1] == ':') { s += 2; l -= 2; } }
	if (k + l >= COUNT(full)) { set_error(ERROR_NOT_ENOUGH_MEMORY); return 0; }
	memcpy(full + k, s, l * 2);
	k += l;
	full[k] = 0;
	if (k >= max) { set_error(ERROR_NOT_ENOUGH_MEMORY); return k + 1; }
	memcpy(out, full, k * 2 + 2);
	return k;
}
EXPORT DWORD WINAPI GetFinalPathNameByHandleA(HANDLE h, LPSTR out, DWORD max, DWORD flags) { WCHAR w[4096]; DWORD n = GetFinalPathNameByHandleW(h, w, COUNT(w), flags); return n && n < COUNT(w) ? to_ansi(w, n, out, max) : 0; }

/* ---- attributes ------------------------------------------------------------------------------------------- */

EXPORT WINBOOL WINAPI GetFileAttributesExW(LPCWSTR name, GET_FILEEX_INFO_LEVELS l, LPVOID out)
{
	FILE_NETWORK_OPEN_INFORMATION i;
	WIN32_FILE_ATTRIBUTE_DATA *o = out;
	(void)l;
	if (!name || !*name) return fail(ERROR_PATH_NOT_FOUND);
	UNICODE_STRING u;
	OBJECT_ATTRIBUTES oa;
	if (!nt_object(name, &u, &oa)) return FALSE;
	NTSTATUS st = NtQueryFullAttributesFile(&oa, &i);
	RtlFreeUnicodeString(&u);
	if (!good(st)) return FALSE;
	o->dwFileAttributes = i.FileAttributes;
	memcpy(&o->ftCreationTime, &i.CreationTime, 8);
	memcpy(&o->ftLastAccessTime, &i.LastAccessTime, 8);
	memcpy(&o->ftLastWriteTime, &i.LastWriteTime, 8);
	o->nFileSizeHigh = i.EndOfFile.HighPart;
	o->nFileSizeLow = i.EndOfFile.LowPart;
	return TRUE;
}
EXPORT WINBOOL WINAPI GetFileAttributesExA(LPCSTR name, GET_FILEEX_INFO_LEVELS l, LPVOID out) { WTMP(w, name); return GetFileAttributesExW(w.s, l, out); }
static BOOL attributes(const WCHAR *name, DWORD *a)
{
	FILE_BASIC_INFORMATION b;
	UNICODE_STRING u;
	OBJECT_ATTRIBUTES oa;
	if (!nt_object(name, &u, &oa)) return FALSE;
	NTSTATUS st = NtQueryAttributesFile(&oa, &b);
	RtlFreeUnicodeString(&u);
	*a = b.FileAttributes;
	return good(st);
}
EXPORT DWORD WINAPI GetFileAttributesW(LPCWSTR name) { DWORD a; if (!name || !*name) { set_error(ERROR_PATH_NOT_FOUND); return INVALID_FILE_ATTRIBUTES; } return attributes(name, &a) ? a : INVALID_FILE_ATTRIBUTES; }
EXPORT DWORD WINAPI GetFileAttributesA(LPCSTR name) { WTMP(w, name); return GetFileAttributesW(w.s); }

/* opens an existing file for one operation on its metadata */
static BOOL open_for(const WCHAR *name, ACCESS_MASK access, ULONG opt, HANDLE *h)
{
	IO_STATUS_BLOCK io;
	UNICODE_STRING u;
	OBJECT_ATTRIBUTES oa;
	if (!nt_object(name, &u, &oa)) return FALSE;
	NTSTATUS st = NtOpenFile(h, access | SYNCHRONIZE, &oa, &io, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, opt | FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT);
	RtlFreeUnicodeString(&u);
	return good(st);
}

EXPORT WINBOOL WINAPI SetFileAttributesW(LPCWSTR name, DWORD a)
{
	FILE_BASIC_INFORMATION b = { .FileAttributes = a & SETTABLE ? a & SETTABLE : FILE_ATTRIBUTE_NORMAL };
	IO_STATUS_BLOCK io;
	HANDLE h;
	if (!open_for(name, FILE_WRITE_ATTRIBUTES, FILE_OPEN_FOR_BACKUP_INTENT, &h)) return FALSE;
	NTSTATUS st = NtSetInformationFile(h, &io, &b, sizeof b, FileBasicInformation);
	NtClose(h);
	return good(st);
}
EXPORT WINBOOL WINAPI SetFileAttributesA(LPCSTR name, DWORD a) { WTMP(w, name); return SetFileAttributesW(w.s, a); }
EXPORT DWORD WINAPI GetCompressedFileSizeW(LPCWSTR name, LPDWORD hi) { WIN32_FILE_ATTRIBUTE_DATA d; if (!GetFileAttributesExW(name, GetFileExInfoStandard, &d)) return INVALID_FILE_SIZE; if (hi) *hi = d.nFileSizeHigh; set_error(0); return d.nFileSizeLow; }
EXPORT DWORD WINAPI GetCompressedFileSizeA(LPCSTR name, LPDWORD hi) { WTMP(w, name); return GetCompressedFileSizeW(w.s, hi); }
EXPORT WINBOOL WINAPI GetBinaryTypeW(LPCWSTR name, LPDWORD t)
{
	BYTE d[64], p[24];
	DWORD n;
	WINBOOL ok = FALSE;
	HANDLE h = CreateFileW(name, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE) return FALSE;
	if (ReadFile(h, d, sizeof d, &n, NULL) && n == sizeof d && d[0] == 'M' && d[1] == 'Z') {
		OVERLAPPED o = { .Offset = *(DWORD *)(d + 60) };
		if (ReadFile(h, p, sizeof p, &n, &o) && n == sizeof p && !memcmp(p, "PE\0", 4)) {
			WORD m = *(WORD *)(p + 4);
			ok = !(*(WORD *)(p + 22) & IMAGE_FILE_DLL) && (m == IMAGE_FILE_MACHINE_AMD64 || m == IMAGE_FILE_MACHINE_I386);
			if (ok) *t = m == IMAGE_FILE_MACHINE_AMD64 ? SCS_64BIT_BINARY : SCS_32BIT_BINARY;
		}
	}
	CloseHandle(h);
	return ok ? TRUE : fail(ERROR_BAD_EXE_FORMAT);
}
EXPORT WINBOOL WINAPI GetBinaryTypeA(LPCSTR name, LPDWORD t) { WTMP(w, name); return GetBinaryTypeW(w.s, t); }

/* ---- delete, move, copy --------------------------------------------------------------------------------------- */

static BOOL remove_it(const WCHAR *name, ULONG opt)
{
	FILE_DISPOSITION_INFORMATION d = { TRUE };
	IO_STATUS_BLOCK io;
	HANDLE h;
	if (!name || !*name) return fail(ERROR_PATH_NOT_FOUND);
	if (!open_for(name, DELETE, opt | FILE_OPEN_FOR_BACKUP_INTENT, &h)) return FALSE;
	NTSTATUS st = NtSetInformationFile(h, &io, &d, sizeof d, FileDispositionInformation);
	NTSTATUS c = NtClose(h);
	return good(NT_SUCCESS(st) ? c : st);
}
EXPORT WINBOOL WINAPI DeleteFileW(LPCWSTR name) { return remove_it(name, FILE_NON_DIRECTORY_FILE); }
EXPORT WINBOOL WINAPI DeleteFileA(LPCSTR name) { WTMP(w, name); return DeleteFileW(w.s); }
EXPORT WINBOOL WINAPI RemoveDirectoryW(LPCWSTR name) { return remove_it(name, FILE_DIRECTORY_FILE); }
EXPORT WINBOOL WINAPI RemoveDirectoryA(LPCSTR name) { WTMP(w, name); return RemoveDirectoryW(w.s); }

EXPORT WINBOOL WINAPI CreateDirectoryW(LPCWSTR name, LPSECURITY_ATTRIBUTES sa)
{
	IO_STATUS_BLOCK io;
	HANDLE h;
	(void)sa;
	if (!name || !*name) return fail(ERROR_PATH_NOT_FOUND);
	UNICODE_STRING u;
	OBJECT_ATTRIBUTES oa;
	if (!nt_object(name, &u, &oa)) return FALSE;
	NTSTATUS st = NtCreateFile(&h, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &oa, &io, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_CREATE, FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_FOR_BACKUP_INTENT, NULL, 0);
	RtlFreeUnicodeString(&u);
	if (NT_SUCCESS(st)) { NtClose(h); return TRUE; }
	if (st == STATUS_OBJECT_NAME_NOT_FOUND) return fail(ERROR_PATH_NOT_FOUND);
	return good(st);
}
EXPORT WINBOOL WINAPI CreateDirectoryA(LPCSTR name, LPSECURITY_ATTRIBUTES sa) { WTMP(w, name); return CreateDirectoryW(w.s, sa); }
EXPORT WINBOOL WINAPI CreateDirectoryExW(LPCWSTR t, LPCWSTR name, LPSECURITY_ATTRIBUTES sa) { (void)t; return CreateDirectoryW(name, sa); }

#define COPY_CHUNK 0x100000
static BOOL copy_file(const WCHAR *from, const WCHAR *to, LPPROGRESS_ROUTINE fn, LPVOID arg, LPBOOL cancel, DWORD flags)
{
	HANDLE a = CreateFileW(from, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL), b;
	BY_HANDLE_FILE_INFORMATION i;
	DWORD n, w, e = 0;
	LARGE_INTEGER size, done = { .QuadPart = 0 }, zero = { .QuadPart = 0 };
	if (a == INVALID_HANDLE_VALUE) return FALSE;
	if (!GetFileInformationByHandle(a, &i)) { e = last_error(); CloseHandle(a); return fail(e); }
	b = CreateFileW(to, GENERIC_WRITE, 0, NULL, flags & COPY_FILE_FAIL_IF_EXISTS ? CREATE_NEW : CREATE_ALWAYS, i.dwFileAttributes & 0xffff, NULL);
	if (b == INVALID_HANDLE_VALUE) { e = last_error(); CloseHandle(a); return fail(e == ERROR_ALREADY_EXISTS ? ERROR_FILE_EXISTS : e); }
	size.LowPart = i.nFileSizeLow; size.HighPart = i.nFileSizeHigh;
	BYTE *buf = VirtualAlloc(NULL, COPY_CHUNK, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	BOOL ok = buf != NULL;
	if (ok && fn) fn(size, zero, size, zero, 1, CALLBACK_STREAM_SWITCH, a, b, arg);
	while (ok) {
		if (cancel && *cancel) { e = ERROR_REQUEST_ABORTED; ok = FALSE; break; }
		if (!ReadFile(a, buf, COPY_CHUNK, &n, NULL)) { e = last_error(); ok = FALSE; break; }
		if (!n) break;
		if (!WriteFile(b, buf, n, &w, NULL) || w != n) { e = last_error(); ok = FALSE; break; }
		done.QuadPart += n;
		if (fn) {
			DWORD r = fn(size, done, size, done, 1, CALLBACK_CHUNK_FINISHED, a, b, arg);
			if (r == PROGRESS_CANCEL || r == PROGRESS_STOP) { e = ERROR_REQUEST_ABORTED; ok = FALSE; }
			if (r == PROGRESS_QUIET) fn = NULL;
		}
	}
	if (ok) SetFileTime(b, NULL, NULL, &i.ftLastWriteTime);
	if (buf) VirtualFree(buf, 0, MEM_RELEASE);
	CloseHandle(a);
	CloseHandle(b);
	if (!ok) { DeleteFileW(to); return fail(e); }
	return TRUE;
}
EXPORT WINBOOL WINAPI CopyFileExW(LPCWSTR a, LPCWSTR b, LPPROGRESS_ROUTINE fn, LPVOID arg, LPBOOL cancel, DWORD flags) { return copy_file(a, b, fn, arg, cancel, flags); }
EXPORT WINBOOL WINAPI CopyFileExA(LPCSTR a, LPCSTR b, LPPROGRESS_ROUTINE fn, LPVOID arg, LPBOOL cancel, DWORD flags) { WTMP(x, a); WTMP(y, b); return copy_file(x.s, y.s, fn, arg, cancel, flags); }
EXPORT WINBOOL WINAPI CopyFileW(LPCWSTR a, LPCWSTR b, WINBOOL keep) { return copy_file(a, b, NULL, NULL, NULL, keep ? COPY_FILE_FAIL_IF_EXISTS : 0); }
EXPORT WINBOOL WINAPI CopyFileA(LPCSTR a, LPCSTR b, WINBOOL keep) { WTMP(x, a); WTMP(y, b); return CopyFileW(x.s, y.s, keep); }
EXPORT HRESULT WINAPI CopyFile2(PCWSTR a, PCWSTR b, COPYFILE2_EXTENDED_PARAMETERS *p) { return copy_file(a, b, NULL, NULL, p ? p->pfCancel : NULL, p ? p->dwCopyFlags : 0) ? S_OK : HRESULT_FROM_WIN32(last_error()); }

EXPORT WINBOOL WINAPI MoveFileWithProgressW(LPCWSTR a, LPCWSTR b, LPPROGRESS_ROUTINE fn, LPVOID arg, DWORD flags)
{
	IO_STATUS_BLOCK io;
	UNICODE_STRING u;
	HANDLE h;
	if (!b) return flags & MOVEFILE_DELAY_UNTIL_REBOOT ? TRUE : fail(ERROR_INVALID_PARAMETER);
	if (!open_for(a, DELETE | FILE_READ_ATTRIBUTES, FILE_OPEN_FOR_BACKUP_INTENT, &h)) return FALSE;
	if (!file_nt_name(b, &u)) { NtClose(h); return FALSE; }
	SIZE_T n = sizeof(FILE_RENAME_INFORMATION) + u.Length;
	FILE_RENAME_INFORMATION *r = mem_get(n);
	r->ReplaceIfExists = !!(flags & MOVEFILE_REPLACE_EXISTING);
	r->FileNameLength = u.Length;
	memcpy(r->FileName, u.Buffer, u.Length);
	NTSTATUS st = NtSetInformationFile(h, &io, r, n, FileRenameInformation);
	mem_put(r);
	RtlFreeUnicodeString(&u);
	NtClose(h);
	if (st != STATUS_NOT_SAME_DEVICE || !(flags & MOVEFILE_COPY_ALLOWED)) return good(st);
	return copy_file(a, b, fn, arg, NULL, flags & MOVEFILE_REPLACE_EXISTING ? 0 : COPY_FILE_FAIL_IF_EXISTS) && DeleteFileW(a);
}
EXPORT WINBOOL WINAPI MoveFileExW(LPCWSTR a, LPCWSTR b, DWORD f) { return MoveFileWithProgressW(a, b, NULL, NULL, f); }
EXPORT WINBOOL WINAPI MoveFileExA(LPCSTR a, LPCSTR b, DWORD f) { WTMP(x, a); WTMP(y, b); return MoveFileExW(x.s, y.s, f); }
EXPORT WINBOOL WINAPI MoveFileW(LPCWSTR a, LPCWSTR b) { return MoveFileExW(a, b, MOVEFILE_COPY_ALLOWED); }
EXPORT WINBOOL WINAPI MoveFileA(LPCSTR a, LPCSTR b) { return MoveFileExA(a, b, MOVEFILE_COPY_ALLOWED); }
EXPORT WINBOOL WINAPI ReplaceFileW(LPCWSTR to, LPCWSTR from, LPCWSTR backup, DWORD flags, LPVOID a, LPVOID b)
{
	(void)flags; (void)a; (void)b;
	if (backup && !CopyFileW(to, backup, FALSE)) return FALSE;
	return MoveFileExW(from, to, MOVEFILE_REPLACE_EXISTING);
}
EXPORT WINBOOL WINAPI ReplaceFileA(LPCSTR to, LPCSTR from, LPCSTR backup, DWORD flags, LPVOID a, LPVOID b) { WTMP(x, to); WTMP(y, from); WTMP(z, backup); return ReplaceFileW(x.s, y.s, z.s, flags, a, b); }
EXPORT WINBOOL WINAPI CreateHardLinkW(LPCWSTR name, LPCWSTR old, LPSECURITY_ATTRIBUTES sa)
{
	IO_STATUS_BLOCK io;
	UNICODE_STRING u;
	HANDLE h;
	(void)sa;
	if (!open_for(old, FILE_WRITE_ATTRIBUTES, FILE_NON_DIRECTORY_FILE, &h)) return FALSE;
	if (!file_nt_name(name, &u)) { NtClose(h); return FALSE; }
	SIZE_T n = sizeof(FILE_LINK_INFORMATION) + u.Length;
	FILE_LINK_INFORMATION *r = mem_get(n);
	r->FileNameLength = u.Length;
	memcpy(r->FileName, u.Buffer, u.Length);
	NTSTATUS st = NtSetInformationFile(h, &io, r, n, FileLinkInformation);
	mem_put(r);
	RtlFreeUnicodeString(&u);
	NtClose(h);
	return good(st);
}
/* a Unix link: relative targets stay relative */
EXPORT BOOLEAN APIENTRY CreateSymbolicLinkW(LPCWSTR name, LPCWSTR target, DWORD flags)
{
	char at[4096], to[4096];
	(void)flags;
	NTSTATUS st = RtxDosToUnix(name, at, sizeof at);
	if (st != STATUS_OBJECT_NAME_NOT_FOUND) return NT_SUCCESS(st) ? fail(ERROR_ALREADY_EXISTS) : good(st);
	if (target[0] == '\\' || (target[0] && target[1] == ':')) { st = RtxDosToUnix(target, to, sizeof to); if (st == STATUS_OBJECT_PATH_NOT_FOUND) return good(st); }
	else { SIZE_T n = RtxFromWide(65001, target, wcslen(target), to, sizeof to - 1, NULL, FALSE, NULL); to[n] = 0; for (char *p = to; *p; p++) if (*p == '\\') *p = '/'; }
	LONG_PTR r = lx(88, (LONG_PTR)to, (LONG_PTR)at, 0, 0, 0, 0);
	return r < 0 ? fail(r == -17 ? ERROR_ALREADY_EXISTS : r == -2 ? ERROR_PATH_NOT_FOUND : ERROR_ACCESS_DENIED) : TRUE;
}

/* ---- locks ------------------------------------------------------------------------------------------------------ */

EXPORT WINBOOL WINAPI LockFileEx(HANDLE h, DWORD flags, DWORD r, DWORD lo, DWORD hi, LPOVERLAPPED ov)
{
	LARGE_INTEGER off = { .LowPart = ov->Offset, .HighPart = ov->OffsetHigh }, n = { .LowPart = lo, .HighPart = hi };
	(void)r;
	ov->Internal = STATUS_PENDING;
	NTSTATUS st = NtLockFile(h, ov->hEvent, NULL, NULL, (void *)ov, &off, &n, 0, !!(flags & LOCKFILE_FAIL_IMMEDIATELY), !!(flags & LOCKFILE_EXCLUSIVE_LOCK));
	if (st == STATUS_PENDING) return fail(ERROR_IO_PENDING);
	return good(st);
}
EXPORT WINBOOL WINAPI LockFile(HANDLE h, DWORD lo, DWORD hi, DWORD nlo, DWORD nhi) { OVERLAPPED ov = { .Offset = lo, .OffsetHigh = hi }; return LockFileEx(h, LOCKFILE_FAIL_IMMEDIATELY | LOCKFILE_EXCLUSIVE_LOCK, 0, nlo, nhi, &ov); }
EXPORT WINBOOL WINAPI UnlockFile(HANDLE h, DWORD lo, DWORD hi, DWORD nlo, DWORD nhi)
{
	LARGE_INTEGER off = { .LowPart = lo, .HighPart = hi }, n = { .LowPart = nlo, .HighPart = nhi };
	IO_STATUS_BLOCK io;
	return good(NtUnlockFile(h, &io, &off, &n, 0));
}
EXPORT WINBOOL WINAPI UnlockFileEx(HANDLE h, DWORD r, DWORD lo, DWORD hi, LPOVERLAPPED ov) { (void)r; return UnlockFile(h, ov->Offset, ov->OffsetHigh, lo, hi); }

/* ---- find --------------------------------------------------------------------------------------------------------- */

#define FIND_MAGIC 0x444e4946u
struct find { ULONG magic; HANDLE dir; BOOLEAN all; UNICODE_STRING pat; RTL_CRITICAL_SECTION lock; ULONG at, size; BYTE buf[16384]; };

static BOOL dot(const WCHAR *s, ULONG n) { return (n == 1 && s[0] == '.') || (n == 2 && s[0] == '.' && s[1] == '.'); }

static BOOL find_next(struct find *f, WIN32_FIND_DATAW *d, BOOL first)
{
	for (;;) {
		if (f->at >= f->size) {
			IO_STATUS_BLOCK io;
			NTSTATUS st = NtQueryDirectoryFile(f->dir, NULL, NULL, NULL, &io, f->buf, sizeof f->buf, FileBothDirectoryInformation, FALSE, first ? &f->pat : NULL, first);
			if (st == STATUS_NO_MORE_FILES) return fail(first ? ERROR_FILE_NOT_FOUND : ERROR_NO_MORE_FILES);
			if (!good(st)) return FALSE;
			f->at = 0;
			f->size = io.Information;
			first = FALSE;
		}
		const FILE_BOTH_DIR_INFORMATION *i = (void *)(f->buf + f->at);
		f->at = i->NextEntryOffset ? f->at + i->NextEntryOffset : ~0u;
		if (!f->all && dot(i->FileName, i->FileNameLength / 2)) continue;       /* the root of a drive has no "." */
		memset(d, 0, offsetof(WIN32_FIND_DATAW, cFileName));
		d->dwFileAttributes = i->FileAttributes;
		memcpy(&d->ftCreationTime, &i->CreationTime, 8);
		memcpy(&d->ftLastAccessTime, &i->LastAccessTime, 8);
		memcpy(&d->ftLastWriteTime, &i->LastWriteTime, 8);
		d->nFileSizeHigh = i->EndOfFile.HighPart; d->nFileSizeLow = i->EndOfFile.LowPart;
		if (i->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) d->dwReserved0 = IO_REPARSE_TAG_SYMLINK;
		ULONG n = i->FileNameLength / 2 < MAX_PATH ? i->FileNameLength / 2 : MAX_PATH - 1;
		memcpy(d->cFileName, i->FileName, n * 2);
		d->cFileName[n] = 0;
		memcpy(d->cAlternateFileName, i->ShortName, i->ShortNameLength);
		d->cAlternateFileName[i->ShortNameLength / 2] = 0;
		return TRUE;
	}
}

EXPORT HANDLE WINAPI FindFirstFileExW(LPCWSTR name, FINDEX_INFO_LEVELS l, LPVOID out, FINDEX_SEARCH_OPS op, LPVOID x, DWORD flags)
{
	UNICODE_STRING u, dir;
	OBJECT_ATTRIBUTES oa;
	IO_STATUS_BLOCK io;
	(void)l; (void)x; (void)flags;
	(void)op;                               /* FindExSearchLimitToDirectories is advice, which NTFS does not take: Qt finds its plug-ins with it */
	if (!name || !*name) { set_error(ERROR_PATH_NOT_FOUND); return INVALID_HANDLE_VALUE; }
	if (!file_nt_name(name, &u)) return INVALID_HANDLE_VALUE;
	struct find *f = mem_get(sizeof *f);
	SIZE_T n = u.Length / 2, b = n;
	while (b && u.Buffer[b - 1] != '\\') b--;
	/* RtlGetFullPathName drops the final dot of "*." */
	SIZE_T given = wcslen(name);
	const WCHAR *pat = u.Buffer + b;
	WCHAR keep[4];
	if (given > 1 && name[given - 1] == '.' && name[given - 2] == '*') { wcscpy(keep, L"*."); pat = keep; }
	if (b == n) { mem_put(f); RtlFreeUnicodeString(&u); set_error(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE_VALUE; }
	dir = (UNICODE_STRING){ b * 2, b * 2, u.Buffer };
	InitializeObjectAttributes(&oa, &dir, OBJ_CASE_INSENSITIVE, NULL, NULL);
	NTSTATUS st = NtOpenFile(&f->dir, FILE_LIST_DIRECTORY | SYNCHRONIZE, &oa, &io, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_FOR_BACKUP_INTENT);
	if (!NT_SUCCESS(st)) { mem_put(f); RtlFreeUnicodeString(&u); set_error(st == STATUS_OBJECT_NAME_NOT_FOUND ? ERROR_PATH_NOT_FOUND : RtlNtStatusToDosError(st)); return INVALID_HANDLE_VALUE; }
	f->magic = FIND_MAGIC;
	f->all = b != 7;                        /* "\??\C:\" */
	RtlInitUnicodeString(&f->pat, wcscmp(pat, L"*.*") ? pat : L"*");
	InitializeCriticalSection(&f->lock);
	BOOL ok = find_next(f, out, TRUE);
	f->pat.Buffer = NULL;
	RtlFreeUnicodeString(&u);
	if (!ok) { DWORD e = last_error(); FindClose(f); set_error(e); return INVALID_HANDLE_VALUE; }
	set_error(0);
	return f;
}
EXPORT HANDLE WINAPI FindFirstFileW(LPCWSTR name, LPWIN32_FIND_DATAW d) { return FindFirstFileExW(name, FindExInfoStandard, d, FindExSearchNameMatch, NULL, 0); }

static struct find *finder(HANDLE h) { struct find *f = h; if (h && h != INVALID_HANDLE_VALUE && f->magic == FIND_MAGIC) return f; set_error(ERROR_INVALID_HANDLE); return NULL; }
EXPORT WINBOOL WINAPI FindNextFileW(HANDLE h, LPWIN32_FIND_DATAW d)
{
	struct find *f = finder(h);
	if (!f) return FALSE;
	EnterCriticalSection(&f->lock);
	BOOL r = find_next(f, d, FALSE);
	LeaveCriticalSection(&f->lock);
	return r;
}
EXPORT WINBOOL WINAPI FindClose(HANDLE h)
{
	struct find *f = finder(h);
	if (!f) return FALSE;
	f->magic = 0;
	if (f->dir) NtClose(f->dir);
	mem_put(f);
	return TRUE;
}

static void find_ansi(const WIN32_FIND_DATAW *w, WIN32_FIND_DATAA *a)
{
	memcpy(a, w, offsetof(WIN32_FIND_DATAA, cFileName));
	to_ansi(w->cFileName, wcslen(w->cFileName), a->cFileName, sizeof a->cFileName);
	to_ansi(w->cAlternateFileName, wcslen(w->cAlternateFileName), a->cAlternateFileName, sizeof a->cAlternateFileName);
}
EXPORT HANDLE WINAPI FindFirstFileExA(LPCSTR name, FINDEX_INFO_LEVELS l, LPVOID out, FINDEX_SEARCH_OPS op, LPVOID x, DWORD flags)
{
	WIN32_FIND_DATAW d;
	WTMP(w, name);
	HANDLE h = FindFirstFileExW(w.s, l, &d, op, x, flags);
	if (h != INVALID_HANDLE_VALUE) find_ansi(&d, out);
	return h;
}
EXPORT HANDLE WINAPI FindFirstFileA(LPCSTR name, LPWIN32_FIND_DATAA d) { return FindFirstFileExA(name, FindExInfoStandard, d, FindExSearchNameMatch, NULL, 0); }
EXPORT WINBOOL WINAPI FindNextFileA(HANDLE h, LPWIN32_FIND_DATAA d) { WIN32_FIND_DATAW w; if (!FindNextFileW(h, &w)) return FALSE; find_ansi(&w, d); return TRUE; }

/* a file has one stream, its data */
EXPORT HANDLE WINAPI FindFirstStreamW(LPCWSTR name, STREAM_INFO_LEVELS l, LPVOID out, DWORD flags)
{
	WIN32_FIND_STREAM_DATA *d = out;
	WIN32_FILE_ATTRIBUTE_DATA a;
	(void)l; (void)flags;
	if (!GetFileAttributesExW(name, GetFileExInfoStandard, &a)) return INVALID_HANDLE_VALUE;
	if (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { set_error(ERROR_HANDLE_EOF); return INVALID_HANDLE_VALUE; }
	d->StreamSize.LowPart = a.nFileSizeLow; d->StreamSize.HighPart = a.nFileSizeHigh;
	wcscpy(d->cStreamName, L"::$DATA");
	struct find *f = mem_get(sizeof *f);
	f->magic = FIND_MAGIC;
	return f;
}
EXPORT WINBOOL WINAPI FindNextStreamW(HANDLE h, LPVOID out) { (void)h; (void)out; return fail(ERROR_HANDLE_EOF); }

/* ---- change notices ------------------------------------------------------------------------------------------------------ */

EXPORT WINBOOL WINAPI ReadDirectoryChangesW(HANDLE h, LPVOID b, DWORD n, WINBOOL tree, DWORD filter, LPDWORD got, LPOVERLAPPED ov, LPOVERLAPPED_COMPLETION_ROUTINE fn)
{
	(void)h; (void)b; (void)n; (void)tree; (void)filter; (void)got; (void)fn;
	/* no call for it yet: with an OVERLAPPED the program waits for news that never come, which is what a quiet directory looks like */
	if (!ov) return fail(ERROR_NOT_SUPPORTED);
	ov->Internal = STATUS_PENDING;
	return TRUE;
}
EXPORT HANDLE WINAPI FindFirstChangeNotificationW(LPCWSTR p, WINBOOL tree, DWORD filter) { (void)tree; (void)filter; if (GetFileAttributesW(p) == INVALID_FILE_ATTRIBUTES) return INVALID_HANDLE_VALUE; return CreateEventW(NULL, TRUE, FALSE, NULL); }
EXPORT HANDLE WINAPI FindFirstChangeNotificationA(LPCSTR p, WINBOOL tree, DWORD filter) { WTMP(w, p); return FindFirstChangeNotificationW(w.s, tree, filter); }
EXPORT WINBOOL WINAPI FindNextChangeNotification(HANDLE h) { (void)h; return TRUE; }
EXPORT WINBOOL WINAPI FindCloseChangeNotification(HANDLE h) { return CloseHandle(h); }

EXPORT WINBOOL WINAPI AreFileApisANSI(void) { return TRUE; }
EXPORT VOID WINAPI SetFileApisToOEM(void) { }
EXPORT VOID WINAPI SetFileApisToANSI(void) { }

/* ---- device control ------------------------------------------------------------------------------------------------------------ */

EXPORT WINBOOL WINAPI DeviceIoControl(HANDLE h, DWORD code, LPVOID in, DWORD inlen, LPVOID out, DWORD outlen, LPDWORD got, LPOVERLAPPED ov)
{
	IO_STATUS_BLOCK io, *p = ov ? (void *)ov : &io;
	BOOL fs = code >> 16 == FILE_DEVICE_FILE_SYSTEM;
	HANDLE ev = ov ? (HANDLE)((ULONG_PTR)ov->hEvent & ~1ull) : NULL;
	void *ctx = !ov || (ULONG_PTR)ov->hEvent & 1 ? NULL : ov;
	if (ov) ov->Internal = STATUS_PENDING;
	NTSTATUS st = (fs ? NtFsControlFile : NtDeviceIoControlFile)(h, ev, NULL, ctx, p, code, in, inlen, out, outlen);
	if (st == STATUS_PENDING && !ov) { NtWaitForSingleObject(h, FALSE, NULL); st = io.Status; }
	if (st == STATUS_PENDING) return fail(ERROR_IO_PENDING);
	if (got) *got = NT_SUCCESS(st) || st == STATUS_BUFFER_OVERFLOW ? p->Information : 0;
	return good(st);
}
