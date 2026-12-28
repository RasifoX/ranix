/* SPDX-License-Identifier: EUPL-1.2 */
/* path.c: NT names to Unix paths, with a case-insensitive lookup per component */
#include "standin.h"
#include <dirent.h>
#include <sys/stat.h>
#include <wchar.h>
#include <wctype.h>

static char *drives[26];

/* casefold compare of UTF-8 names; the locale is C.UTF-8 */
static bool same_name(const char *a, const char *b)
{
	mbstate_t ma, mb;
	memset(&ma, 0, sizeof ma);
	memset(&mb, 0, sizeof mb);
	for (;;) {
		wchar_t x = 0, y = 0;
		size_t n = mbrtowc(&x, a, 8, &ma), m = mbrtowc(&y, b, 8, &mb);
		if (n > 4 || m > 4) return !strcasecmp(a, b);
		if (x != y && towupper(x) != towupper(y)) return false;
		if (!x) return true;
		a += n;
		b += m;
	}
}

static bool scan_dir(const char *dir, char *name)
{
	DIR *d = opendir(dir);
	struct dirent *e;
	bool hit = false;
	while (d && !hit && (e = readdir(d)))
		if (same_name(e->d_name, name) && strlen(e->d_name) == strlen(name)) { strcpy(name, e->d_name); hit = true; }
	if (d) closedir(d);
	return hit;
}

/* fix the case of every component of path that does not exist as written */
static NTSTATUS lookup(char *path)
{
	struct stat st;
	if (!lstat(path, &st)) return STATUS_SUCCESS;
	char done[4096] = "";
	for (char *p = path; *p; ) {
		while (*p == '/') p++;
		if (!*p) break;
		char *end = strchrnul(p, '/'), comp[256], save = *end;
		if (end - p > 255) return STATUS_OBJECT_NAME_INVALID;
		memcpy(comp, p, end - p);
		comp[end - p] = 0;
		size_t n = strlen(done);
		snprintf(done + n, sizeof done - n, "/%s", comp);
		if (lstat(done, &st)) {
			done[n] = 0;
			bool last = !save || !end[strspn(end, "/")];
			if (!scan_dir(n ? done : "/", comp)) {
				if (!last) return STATUS_OBJECT_PATH_NOT_FOUND;
				if (n && (stat(done, &st) || !S_ISDIR(st.st_mode))) return STATUS_OBJECT_PATH_NOT_FOUND;
				return STATUS_OBJECT_NAME_NOT_FOUND;
			}
			memcpy(p, comp, end - p);
			snprintf(done + n, sizeof done - n, "/%s", comp);
		}
		p = end;
	}
	return STATUS_SUCCESS;
}

static bool starts(const char *s, const char *prefix) { return !strncasecmp(s, prefix, strlen(prefix)); }

/* What a 32-bit program calls system32 is syswow64, and the real one is sysnative for it, as Windows has it. rest: what follows "C:" */
static const char *redirected(const char *rest, char *buf, size_t max)
{
	static const char *const names[][2] = { { "/windows/system32", "/windows/syswow64" }, { "/windows/sysnative", "/windows/system32" } };
	for (int i = 0; g_wow && i < 2; i++) {
		size_t n = strlen(names[i][0]);
		if (!starts(rest, names[i][0]) || (rest[n] && rest[n] != '/')) continue;
		snprintf(buf, max, "%s%s", names[i][1], rest + n);
		return buf;
	}
	return rest;
}

/*
 * out gets the Unix path. The status says whether it exists: SUCCESS,
 * OBJECT_NAME_NOT_FOUND (only the last part is missing) or OBJECT_PATH_NOT_FOUND.
 * A pipe name comes out as "pipe:name".
 */
NTSTATUS nt_to_unix(const OBJECT_ATTRIBUTES *oa, char *out, size_t max, bool create)
{
	char name[4096], *n = name;
	(void)create;
	if (!oa || !oa->ObjectName) return STATUS_OBJECT_NAME_INVALID;
	utf16_utf8(oa->ObjectName->Buffer, oa->ObjectName->Length / 2, name, sizeof name);
	for (char *p = name; *p; p++) if (*p == '\\') *p = '/';
	if (oa->RootDirectory) {
		struct object *ob;
		NTSTATUS st = ob_ref(oa->RootDirectory, OB_FILE, &ob);
		if (st) return st;
		snprintf(out, max, "%s/%s", ob->file.path, name);
		ob_put(ob);
		if (!*name) out[strlen(out) - 1] = 0;
		return lookup(out);
	}
	if (starts(n, "/??/") || starts(n, "/Global??/") || starts(n, "/DosDevices/")) n = strchr(n + 1, '/') + 1;
	else if (starts(n, "/Device/NamedPipe/")) { snprintf(out, max, "pipe:%s", n + 18); return STATUS_SUCCESS; }
	else if (starts(n, "/Device/Null")) { snprintf(out, max, "/dev/null"); return STATUS_SUCCESS; }
	else return STATUS_OBJECT_PATH_NOT_FOUND;
	if (starts(n, "unix/")) snprintf(out, max, "%s", n + 4);
	else if (starts(n, "pipe/")) { snprintf(out, max, "pipe:%s", n + 5); return STATUS_SUCCESS; }
	else if (!strcasecmp(n, "NUL")) { snprintf(out, max, "/dev/null"); return STATUS_SUCCESS; }
	else if (!strcasecmp(n, "CON") || !strcasecmp(n, "CONIN$") || !strcasecmp(n, "CONOUT$")) { snprintf(out, max, "/dev/tty"); return STATUS_SUCCESS; }
	else if (n[0] && n[1] == ':') {
		int d = (n[0] | 32) - 'a';
		if (d < 0 || d > 25 || !drives[d]) return STATUS_OBJECT_PATH_NOT_FOUND;
		char other[4096];
		const char *rest = d == 2 ? redirected(n + 2, other, sizeof other) : n + 2;
		snprintf(out, max, "%s/%s", strcmp(drives[d], "/") ? drives[d] : "", rest + (*rest == '/'));
	} else return STATUS_OBJECT_NAME_NOT_FOUND;
	size_t l = strlen(out);
	while (l > 1 && out[l - 1] == '/') out[--l] = 0;
	return lookup(out);
}

/* The other way: the letter of the drive a Unix path lies on, the one with the longest directory, and in rest what follows "X:". 0: on none */
char unix_to_dos(const char *path, char *rest, size_t max)
{
	int best = -1;
	size_t len = 0;
	for (int d = 0; d < 26 && *path == '/'; d++) {
		size_t n = drives[d] ? strlen(drives[d]) : 0;
		if (n && drives[d][n - 1] == '/') n--;
		if (!drives[d] || strncmp(path, drives[d], n) || (path[n] && path[n] != '/') || (best >= 0 && n <= len)) continue;
		best = d;
		len = n;
	}
	if (best < 0) return 0;
	snprintf(rest, max, "%s", path[len] ? path + len : "/");
	for (char *p = rest; *p; p++) if (*p == '/') *p = '\\';
	return 'A' + best;
}

static MSABI NTSTATUS NtRtxSetDrive(uint32_t letter, const char *dir)
{
	int d = (letter | 32) - 'a';
	if (d < 0 || d > 25) return STATUS_INVALID_PARAMETER;
	char *old = drives[d];
	drives[d] = dir ? strdup(dir) : NULL;
	free(old);
	return STATUS_SUCCESS;
}

static MSABI NTSTATUS NtRtxUnixPath(OBJECT_ATTRIBUTES *oa, char *buf, uint32_t *len)
{
	char p[4096];
	NTSTATUS st = nt_to_unix(oa, p, sizeof p, false);
	if (st == STATUS_OBJECT_PATH_NOT_FOUND || st == STATUS_OBJECT_NAME_INVALID) return st;
	uint32_t n = strlen(p) + 1;
	if (*len < n) { *len = n; return STATUS_BUFFER_TOO_SMALL; }
	memcpy(buf, p, n);
	*len = n;
	return st;
}

const struct call path_calls[] = {
	{ 0x0f2, "NtRtxSetDrive", NtRtxSetDrive }, { 0x0f3, "NtRtxUnixPath", NtRtxUnixPath },
	{ 0, NULL, NULL }
};
