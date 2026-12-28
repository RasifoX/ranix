/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * path.c: DOS paths ("C:\dir\file", "..\x", "\\?\C:\x", "/unix/file") to full
 * paths and to NT names, the current directory, drives, and Unix paths both ways.
 *
 * C: is a directory of the user (RXWIN_HOME or ~/.local/share/ranix-win/c), Z: is
 * the whole Unix tree.
 */
#include "ntdll.h"

enum { P_UNKNOWN, P_UNC, P_DRIVE_ABS, P_DRIVE_REL, P_ROOTED, P_RELATIVE, P_DEVICE, P_DEVICE_ROOT };

static char *cdir;                      /* Unix directory of C:, without a final slash */
static SIZE_T cdirlen;

static BOOL sep(WCHAR c) { return c == '\\' || c == '/'; }
static BOOL letter(WCHAR c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

EXPORT ULONG NTAPI RtlDetermineDosPathNameType_U(PCWSTR s)
{
	if (sep(s[0])) {
		if (!sep(s[1])) return P_ROOTED;
		if (s[2] != '.' && s[2] != '?') return P_UNC;
		return sep(s[3]) ? P_DEVICE : s[3] ? P_UNC : P_DEVICE_ROOT;
	}
	if (s[0] && s[1] == ':') return sep(s[2]) ? P_DRIVE_ABS : P_DRIVE_REL;
	return P_RELATIVE;
}

/* NUL, CON, COM1... in the last component, with any extension: length << 16 | offset, in bytes */
EXPORT ULONG NTAPI RtlIsDosDeviceName_U(PCWSTR s)
{
	static const char *const dev[] = { "nul", "con", "prn", "aux", "conin$", "conout$" };
	SIZE_T n = wlen(s), b = n;
	ULONG type = RtlDetermineDosPathNameType_U(s);
	if (type == P_UNC || type == P_DEVICE || !n) return 0;
	while (b && !sep(s[b - 1]) && !(b == 2 && s[1] == ':')) b--;
	SIZE_T e = b;
	while (s[e] && s[e] != '.' && s[e] != ':') e++;
	while (e > b && s[e - 1] == ' ') e--;
	for (ULONG i = 0; i < COUNT(dev); i++) {
		SIZE_T k = strlen(dev[i]), j = 0;
		if (k != e - b) continue;
		while (j < k && (s[b + j] | (letter(s[b + j]) ? 32 : 0)) == dev[i][j]) j++;
		if (j == k) return (ULONG)(k * 2) << 16 | (ULONG)(b * 2);
	}
	if (e - b == 4 && s[b + 3] >= '1' && s[b + 3] <= '9' && (!wnicmp(s + b, L"COM", 3) || !wnicmp(s + b, L"LPT", 3))) return 8 << 16 | (ULONG)(b * 2);
	return 0;
}

/* ---- current directory -------------------------------------------------------------- */

EXPORT ULONG NTAPI RtlGetCurrentDirectory_U(ULONG bytes, PWSTR out)
{
	RtlAcquirePebLock();
	const UNICODE_STRING *d = &rx_peb()->ProcessParameters->CurrentDirectory.DosPath;
	ULONG n = d->Length / 2;
	/* "C:\dir" without the last backslash, "C:\" with it */
	if (n > 3 && d->Buffer[n - 1] == '\\') n--;
	if ((n + 1) * 2 <= bytes) { memcpy(out, d->Buffer, n * 2); out[n] = 0; n *= 2; }
	else n = (n + 1) * 2;
	RtlReleasePebLock();
	return n;
}

/* canonical form of s behind a prefix that stays: removes ".", "..", double separators, trailing dots and spaces */
static SIZE_T squeeze(WCHAR *out, SIZE_T at, SIZE_T max, const WCHAR *s)
{
	SIZE_T root = at;
	while (*s) {
		while (sep(*s)) s++;
		const WCHAR *e = s;
		while (*e && !sep(*e)) e++;
		SIZE_T n = e - s;
		BOOL last = !*e;
		if (n == 1 && s[0] == '.') n = 0;
		else if (n == 2 && s[0] == '.' && s[1] == '.') {
			if (at > root && out[at - 1] == '\\') at--;
			while (at > root && out[at - 1] != '\\') at--;
			n = 0;
		} else {
			if (!last) { if (n && s[n - 1] == '.' && !(n > 1 && s[n - 2] == '.')) n--; }
			else while (n && (s[n - 1] == '.' || s[n - 1] == ' ')) n--;
		}
		if (at + n + 2 > max) return 0;
		memcpy(out + at, s, n * 2);
		at += n;
		if (!last && n) out[at++] = '\\';
		s = e;
	}
	out[at] = 0;
	return at;
}

/* full path of s; returns the length without the 0, or 0 when it is no path */
static SIZE_T full_path(const WCHAR *s, WCHAR *out, SIZE_T max)
{
	WCHAR cwd[1024];
	ULONG dev = RtlIsDosDeviceName_U(s);
	if (dev) {
		wcscpy(out, L"\\\\.\\");
		memcpy(out + 4, (const BYTE *)s + (dev & 0xffff), dev >> 16);
		out[4 + (dev >> 17)] = 0;
		return 4 + (dev >> 17);
	}
	SIZE_T n = 0;
	ULONG type = RtlDetermineDosPathNameType_U(s);
	if (type >= P_DRIVE_REL && type <= P_RELATIVE) {
		n = RtlGetCurrentDirectory_U(sizeof cwd, cwd) / 2;
		if (n >= COUNT(cwd) - 2) return 0;
		if (cwd[n - 1] != '\\') cwd[n++] = '\\';
		cwd[n] = 0;
	}
	switch (type) {
	case P_UNC: {
		/* \\server\share stays */
		const WCHAR *p = s + 2;
		int parts = 0;
		out[0] = out[1] = '\\';
		n = 2;
		while (*p && parts < 2 && n + 2 < max) { if (sep(*p)) { parts++; out[n++] = '\\'; while (sep(*p)) p++; if (parts == 2) break; } else out[n++] = *p++; }
		return squeeze(out, n, max, p);
	}
	case P_DEVICE:
		out[0] = out[1] = '\\'; out[2] = s[2]; out[3] = '\\';
		if (s[2] == '?') { SIZE_T k = wlen(s); if (k >= max) return 0; memcpy(out, s, k * 2 + 2); return k; }
		return squeeze(out, 4, max, s + 4);
	case P_DEVICE_ROOT: wcscpy(out, L"\\\\.\\"); return 4;
	case P_DRIVE_ABS:
		out[0] = upc(s[0]); out[1] = ':'; out[2] = '\\';
		return squeeze(out, 3, max, s + 3);
	case P_DRIVE_REL:
		if (upc(s[0]) != upc(cwd[0]) || cwd[1] != ':') {
			/* the directory of another drive is kept in the environment as "=D:" */
			WCHAR key[4] = { '=', upc(s[0]), ':', 0 };
			UNICODE_STRING k = { 6, 8, key }, v = { 0, sizeof cwd - 4, cwd };
			if (NT_SUCCESS(RtlQueryEnvironmentVariable_U(NULL, &k, &v)) && v.Length > 4) { n = v.Length / 2; if (cwd[n - 1] != '\\') cwd[n++] = '\\'; }
			else { cwd[0] = upc(s[0]); cwd[1] = ':'; cwd[2] = '\\'; n = 3; }
			cwd[n] = 0;
		}
		s += 2;
		break;
	case P_ROOTED:
		if (cwd[1] == ':') cwd[n = 3] = 0;
		break;
	default:
		if (!*s) return 0;
	}
	WCHAR *tmp = rx_alloc((n + wlen(s) + 2) * 2);
	memcpy(tmp, cwd, n * 2);
	wcscpy(tmp + n, s);
	n = full_path(tmp, out, max);
	rx_free(tmp);
	return n;
}

EXPORT ULONG NTAPI RtlGetFullPathName_U(PCWSTR s, ULONG bytes, PWSTR out, PWSTR *file)
{
	if (file) *file = NULL;
	if (!s || !*s) return 0;
	SIZE_T max = wlen(s) + 1100;
	WCHAR *t = rx_alloc(max * 2);
	SIZE_T n = full_path(s, t, max);
	if (n && (n + 1) * 2 <= bytes) {
		memcpy(out, t, n * 2 + 2);
		if (file) { WCHAR *b = wcsrchr(out, '\\'); if (b && b[1] && n > 3) *file = b + 1; }
		n *= 2;
	} else if (n) n = (n + 1) * 2;
	rx_free(t);
	return n;
}

EXPORT NTSTATUS NTAPI RtlGetFullPathName_UEx(PCWSTR s, ULONG bytes, PWSTR out, PWSTR *file, ULONG *need)
{
	ULONG n = RtlGetFullPathName_U(s, bytes, out, file);
	if (need) *need = n;
	return n ? STATUS_SUCCESS : STATUS_OBJECT_NAME_INVALID;
}

/* ---- NT names --------------------------------------------------------------------------- */

EXPORT NTSTATUS NTAPI RtlDosPathNameToNtPathName_U_WithStatus(PCWSTR s, PUNICODE_STRING nt, PWSTR *file, PVOID relative)
{
	SIZE_T l = s ? wlen(s) : 0, max = l + 1100, n;
	WCHAR *b;
	if (relative) memset(relative, 0, 40);
	if (file) *file = NULL;
	if (!l) return STATUS_OBJECT_NAME_INVALID;
	if (!(b = rx_alloc((max + 16) * 2))) return STATUS_NO_MEMORY;
	wcscpy(b, L"\\??\\");
	if (sep(s[0]) && sep(s[1]) && s[2] == '?' && sep(s[3])) { memcpy(b + 4, s + 4, (l - 4) * 2 + 2); n = l; }
	else if (!wnicmp(s, L"\\??\\", 4)) { memcpy(b, s, l * 2 + 2); n = l; }
	else {
		n = full_path(s, b + 4, max);
		if (!n) { rx_free(b); return STATUS_OBJECT_NAME_INVALID; }
		n += 4;
		if (b[4] == '\\' && b[5] == '\\' && b[6] == '.' && b[7] == '\\') {
			memmove(b + 4, b + 8, (n - 7) * 2);     /* \\.\NUL, \\.\pipe\x */
			n -= 4;
			if (!wicmp(b + 4, L"NUL")) { wcscpy(b + 4, L"unix\\dev\\null"); n = 17; }
		} else if (b[4] == '\\' && b[5] == '\\') {
			memmove(b + 7, b + 5, (n - 4) * 2);
			b[4] = 'U'; b[5] = 'N'; b[6] = 'C';
			n += 2;
		}
	}
	if (n * 2 > 0xfffc) { rx_free(b); return STATUS_NAME_TOO_LONG; }
	*nt = (UNICODE_STRING){ n * 2, n * 2 + 2, b };
	if (file) { WCHAR *e = wcsrchr(b, '\\'); *file = e && e[1] ? e + 1 : NULL; }
	return STATUS_SUCCESS;
}

EXPORT BOOLEAN NTAPI RtlDosPathNameToNtPathName_U(PCWSTR s, PUNICODE_STRING nt, PWSTR *file, PVOID relative) { return NT_SUCCESS(RtlDosPathNameToNtPathName_U_WithStatus(s, nt, file, relative)); }
EXPORT NTSTATUS NTAPI RtlDosPathNameToRelativeNtPathName_U_WithStatus(PCWSTR s, PUNICODE_STRING nt, PWSTR *file, PVOID relative) { return RtlDosPathNameToNtPathName_U_WithStatus(s, nt, file, relative); }
EXPORT BOOLEAN NTAPI RtlDosPathNameToRelativeNtPathName_U(PCWSTR s, PUNICODE_STRING nt, PWSTR *file, PVOID relative) { return RtlDosPathNameToNtPathName_U(s, nt, file, relative); }
EXPORT VOID NTAPI RtlReleaseRelativeName(PVOID relative) { (void)relative; }

EXPORT NTSTATUS NTAPI RtlSetCurrentDirectory_U(PCUNICODE_STRING d)
{
	WCHAR *in = wdup(d->Buffer, d->Length / 2), *full = rx_alloc(1100 * 2);
	FILE_BASIC_INFORMATION fi;
	OBJECT_ATTRIBUTES oa;
	UNICODE_STRING nt;
	ULONG n = RtlGetFullPathName_U(in, 1080 * 2, full, NULL) / 2;
	rx_free(in);
	NTSTATUS st = !n || n >= 1080 ? STATUS_OBJECT_NAME_INVALID : RtlDosPathNameToNtPathName_U_WithStatus(full, &nt, NULL, NULL);
	if (!NT_SUCCESS(st)) { rx_free(full); return st; }
	InitializeObjectAttributes(&oa, &nt, OBJ_CASE_INSENSITIVE, NULL, NULL);
	st = NtQueryAttributesFile(&oa, &fi);
	RtlFreeUnicodeString(&nt);
	if (NT_SUCCESS(st) && !(fi.FileAttributes & FILE_ATTRIBUTE_DIRECTORY)) st = STATUS_NOT_A_DIRECTORY;
	if (!NT_SUCCESS(st)) { rx_free(full); return st; }
	if (full[n - 1] != '\\') { full[n++] = '\\'; full[n] = 0; }
	RtlAcquirePebLock();
	UNICODE_STRING *p = &rx_peb()->ProcessParameters->CurrentDirectory.DosPath;
	if ((n + 1) * 2 > p->MaximumLength) { p->Buffer = rx_alloc(2200); p->MaximumLength = 2200; }
	memcpy(p->Buffer, full, n * 2 + 2);
	p->Length = n * 2;
	RtlReleasePebLock();
	if (full[1] == ':') {
		WCHAR key[4] = { '=', full[0], ':', 0 };
		UNICODE_STRING k = { 6, 8, key }, v = { n * 2 - (n > 3 ? 2 : 0), n * 2, full };
		RtlSetEnvironmentVariable(NULL, &k, &v);
	}
	rx_free(full);
	return STATUS_SUCCESS;
}

/* ---- Unix paths ------------------------------------------------------------------------------ */

/* a new string: "C:\..." when the file is on that drive, otherwise "Z:\..." */
WCHAR *unix_to_dos(const char *p)
{
	SIZE_T n = strlen(p), k = 0;
	WCHAR *w = rx_alloc((n + 8) * 2);
	if (cdir && !strncmp(p, cdir, cdirlen) && (p[cdirlen] == '/' || !p[cdirlen])) { w[k++] = 'C'; p += cdirlen; }
	else w[k++] = 'Z';
	w[k++] = ':';
	if (*p != '/') w[k++] = '\\';
	k += utf8_to_16(p, strlen(p), w + k, n + 4);
	w[k] = 0;
	for (WCHAR *q = w; *q; q++) if (*q == '/') *q = '\\';
	return w;
}

EXPORT NTSTATUS NTAPI RtxUnixToDos(const char *p, WCHAR *out, ULONG max)
{
	WCHAR *w = unix_to_dos(p);
	SIZE_T n = wlen(w);
	NTSTATUS st = n < max ? STATUS_SUCCESS : STATUS_BUFFER_TOO_SMALL;
	if (n < max) memcpy(out, w, n * 2 + 2);
	rx_free(w);
	return st;
}

/* OBJECT_NAME_NOT_FOUND still gives the path: a file that can be made */
EXPORT NTSTATUS NTAPI RtxDosToUnix(const WCHAR *s, char *out, ULONG max)
{
	UNICODE_STRING nt;
	OBJECT_ATTRIBUTES oa;
	NTSTATUS st = RtlDosPathNameToNtPathName_U_WithStatus(s, &nt, NULL, NULL);
	if (!NT_SUCCESS(st)) return st;
	InitializeObjectAttributes(&oa, &nt, OBJ_CASE_INSENSITIVE, NULL, NULL);
	st = NtRtxUnixPath(&oa, out, &max);
	RtlFreeUnicodeString(&nt);
	return st;
}

/* ---- the C: drive ------------------------------------------------------------------------------- */

static void make_dirs(char *p)
{
	for (char *s = p + 1; ; s++) {
		if (*s && *s != '/') continue;
		char c = *s;
		*s = 0;
		lx(LX_mkdir, p, 0755);
		*s = c;
		if (!c) return;
	}
}

EXPORT const char *NTAPI RtxSystemDir(void)
{
	static char dir[512];
	if (*dir) return dir;
	/* the stand-in has the DLLs somewhere else than the installed system */
	const char *s = g_start->dlldir ? g_start->dlldir : "/usr/lib/ranix/win64";
	rx_snprintf(dir, sizeof dir, "%s", s);
	return dir;
}

/* is this link of the drive right? make: put it right. A drive serves programs of both widths, so the links do not depend on who asks */
static BOOL dll_link(const char *base, const char *name, const char *sub, BOOL make)
{
	char at[1200], want[600], now[600];
	int k = rx_snprintf(want, sizeof want, "%s", RtxSystemDir());
	if (sizeof(void *) == 4 && k > 4 && !strcmp(want + k - 4, "/x86")) k -= 4;
	rx_snprintf(want + k, sizeof want - k, "%s", sub);
	rx_snprintf(at, sizeof at, "%s/windows/%s", base, name);
	LONG_PTR n = lx(LX_readlink, at, now, sizeof now - 1);
	if (n > 0) { now[n] = 0; if (!strcmp(now, want)) return TRUE; }
	if (!make) return FALSE;
	if (n > 0) lx(LX_unlink, at); else lx(LX_rmdir, at);    /* older drives have an empty directory */
	return lx(LX_symlink, want, at) == 0;
}

void drives_init(void)
{
	static char base[1024], t[1200];
	const char *s = unix_env("RXWIN_HOME"), *h = unix_env("HOME"), *u = unix_env("USER");
	if (s && *s == '/') rx_snprintf(base, sizeof base, "%s", s);
	else if (h && *h == '/' && h[1]) rx_snprintf(base, sizeof base, "%s/.local/share/ranix-win/c", h);
	else rx_snprintf(base, sizeof base, "/tmp/ranix-win-%u/c", (ULONG)lx(LX_getuid));
	cdir = base;
	cdirlen = strlen(base);
	NtRtxSetDrive('C', base);
	if (!u || !*u) u = "user";
	/* the DLL directories are seen as system32 and syswow64 through links; they are also the sign that the drive is complete */
	if (dll_link(base, "system32", "", FALSE) && dll_link(base, "syswow64", "/x86", FALSE)) return;
	static const char *const dirs[] = { "windows/fonts", "windows/temp", "windows/registry", "program files/common files", "program files (x86)/common files",
		"programdata/microsoft/windows/start menu/programs", "users/public/documents", "users/%s/appdata/local/temp", "users/%s/appdata/locallow",
		"users/%s/appdata/roaming/microsoft/windows/start menu/programs", "users/%s/desktop", "users/%s/documents", "users/%s/downloads",
		"users/%s/music", "users/%s/pictures", "users/%s/videos", "users/%s/saved games" };
	for (ULONG i = 0; i < COUNT(dirs); i++) {
		int n = rx_snprintf(t, sizeof t, "%s/", base);
		rx_snprintf(t + n, sizeof t - n, dirs[i], u);
		make_dirs(t);
	}
	dll_link(base, "system32", "", TRUE);
	dll_link(base, "syswow64", "/x86", TRUE);
}
