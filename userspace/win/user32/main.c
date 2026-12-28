/* SPDX-License-Identifier: EUPL-1.2 */
/* main.c: start and end of user32, its lock, and the names every process shares (atoms) */
#include "user.h"

static CRITICAL_SECTION ul;
void user_lock(void) { EnterCriticalSection(&ul); }
void user_unlock(void) { LeaveCriticalSection(&ul); }

/* milliseconds since the system started, as GetTickCount: message times */
DWORD now(void) { return GetTickCount(); }

/* ---- atoms: numbers for names of window classes, registered messages, clipboard formats and properties -------------- */

static struct uatom { WCHAR *name; } atoms[0x4000];
static int natoms;
static WORD ahash[8192];                        /* number + 1, open addressing */

static unsigned name_hash(const WCHAR *s) { unsigned h = 5381; for (; *s; s++) h = h * 33 + (*s >= 'a' && *s <= 'z' ? *s - 32 : *s); return h; }

ATOM user_atom(const WCHAR *name, BOOL add)
{
	ATOM r = 0;
	user_lock();
	unsigned h = name_hash(name) & 8191;
	for (; ahash[h]; h = (h + 1) & 8191) if (!_wcsicmp(atoms[ahash[h] - 1].name, name)) { r = 0xc000 + ahash[h] - 1; break; }
	if (!r && add && natoms < 7000) {
		atoms[natoms].name = wcs_dup(name);
		if (atoms[natoms].name) { ahash[h] = ++natoms; r = 0xc000 + natoms - 1; }
	}
	user_unlock();
	if (!r) SetLastError(add ? ERROR_NOT_ENOUGH_MEMORY : ERROR_FILE_NOT_FOUND);
	return r;
}
const WCHAR *user_atom_name(ATOM a) { return a >= 0xc000 && a - 0xc000 < natoms ? atoms[a - 0xc000].name : NULL; }

EXPORT UINT WINAPI RegisterWindowMessageW(LPCWSTR s) { if (!s || !*s) return fail(ERROR_INVALID_PARAMETER); return user_atom(s, TRUE); }
EXPORT UINT WINAPI RegisterWindowMessageA(LPCSTR s)
{
	AUTOFREE WCHAR *w = s ? wide_of(CP_ACP, s, -1) : NULL;
	return RegisterWindowMessageW(w);
}
EXPORT UINT WINAPI RegisterClipboardFormatW(LPCWSTR s) { return RegisterWindowMessageW(s); }
EXPORT UINT WINAPI RegisterClipboardFormatA(LPCSTR s) { return RegisterWindowMessageA(s); }
EXPORT int WINAPI GetClipboardFormatNameW(UINT f, LPWSTR b, int n)
{
	const WCHAR *s = user_atom_name(f);
	if (!s || n <= 0) return 0;
	wcs_copy(b, s, n);
	return (int)wcslen(b);
}
EXPORT int WINAPI GetClipboardFormatNameA(UINT f, LPSTR b, int n)
{
	const WCHAR *s = user_atom_name(f);
	if (!s || n <= 0) return 0;
	AUTOFREE char *a = ansi_of(CP_ACP, s, -1);
	int k = min((int)strlen(a), n - 1);
	memcpy(b, a, k);
	b[k] = 0;
	return k;
}

/* ---- the start ------------------------------------------------------------------------------------------------------ */

HINSTANCE user_module;
void windows_init(void);

BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, void *reserved)
{
	switch (reason) {
	case DLL_PROCESS_ATTACH:
		user_module = self;
		InitializeCriticalSection(&ul);
		windows_init();
		paint_init();
		controls_register();
		break;
	case DLL_THREAD_DETACH: {
		struct queue *q = rx_teb()->RxTls[RXTLS_USER32];
		if (q) queue_end(q);
		break;
	}
	case DLL_PROCESS_DETACH:
		/* what the program changed on the desktop goes back; the rest ends with the process */
		if (drv && reserved) drv->close();
		break;
	}
	return TRUE;
}
