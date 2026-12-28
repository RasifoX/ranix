/* SPDX-License-Identifier: EUPL-1.2 */
/* time.c: clocks, calendar forms, time zones */
#include "k32.h"

#define SEC 10000000ll
#define FT(p) (*(LONG64 *)(p))

/* ---- clocks: none of these enters the kernel --------------------------------------------- */

EXPORT DWORD WINAPI GetTickCount(void) { return (DWORD)RtxTickCount64(); }
EXPORT ULONGLONG WINAPI GetTickCount64(void) { return RtxTickCount64(); }
EXPORT WINBOOL WINAPI QueryPerformanceCounter(PLARGE_INTEGER t) { return RtlQueryPerformanceCounter(t); }
EXPORT WINBOOL WINAPI QueryPerformanceFrequency(PLARGE_INTEGER f) { f->QuadPart = SEC; return TRUE; }
EXPORT VOID WINAPI GetSystemTimePreciseAsFileTime(LPFILETIME t) { FT(t) = RtlGetSystemTimePrecise().QuadPart; }
EXPORT VOID WINAPI GetSystemTimeAsFileTime(LPFILETIME t) { FT(t) = RtlGetSystemTimePrecise().QuadPart; }
EXPORT VOID WINAPI QueryInterruptTime(PULONGLONG t) { RtlQueryPerformanceCounter((LARGE_INTEGER *)t); }
EXPORT VOID WINAPI QueryInterruptTimePrecise(PULONGLONG t) { RtlQueryPerformanceCounter((LARGE_INTEGER *)t); }
EXPORT WINBOOL WINAPI QueryUnbiasedInterruptTime(PULONGLONG t) { return RtlQueryPerformanceCounter((LARGE_INTEGER *)t); }
EXPORT VOID WINAPI QueryUnbiasedInterruptTimePrecise(PULONGLONG t) { RtlQueryPerformanceCounter((LARGE_INTEGER *)t); }
EXPORT WINBOOL WINAPI GetSystemTimeAdjustment(PDWORD adj, PDWORD inc, PBOOL off) { *adj = *inc = 156250; *off = TRUE; return TRUE; }
EXPORT WINBOOL WINAPI SetSystemTimeAdjustment(DWORD adj, WINBOOL off) { (void)adj; (void)off; return fail(ERROR_PRIVILEGE_NOT_HELD); }

EXPORT WINBOOL WINAPI GetSystemTimes(LPFILETIME idle, LPFILETIME kernel, LPFILETIME user)
{
	struct { LARGE_INTEGER idle, kernel, user, dpc, irq; ULONG n; } *p;
	ULONG n = rx_peb()->NumberOfProcessors, got;
	p = mem_get(n * sizeof *p);
	NTSTATUS st = NtQuerySystemInformation(8, p, n * sizeof *p, &got);
	LONG64 i = 0, k = 0, u = 0;
	for (ULONG c = 0; NT_SUCCESS(st) && c < n; c++) { i += p[c].idle.QuadPart; k += p[c].kernel.QuadPart; u += p[c].user.QuadPart; }
	mem_put(p);
	if (idle) FT(idle) = i;
	if (kernel) FT(kernel) = k;
	if (user) FT(user) = u;
	return good(st);
}

/* ---- calendar --------------------------------------------------------------------------------- */

static void to_sys(LONG64 t, SYSTEMTIME *s)
{
	TIME_FIELDS f;
	LARGE_INTEGER l = { .QuadPart = t };
	RtlTimeToTimeFields(&l, &f);
	*s = (SYSTEMTIME){ f.Year, f.Month, f.Weekday, f.Day, f.Hour, f.Minute, f.Second, f.Milliseconds };
}
static BOOL from_sys(const SYSTEMTIME *s, LONG64 *t)
{
	TIME_FIELDS f = { s->wYear, s->wMonth, s->wDay, s->wHour, s->wMinute, s->wSecond, s->wMilliseconds, 0 };
	LARGE_INTEGER l;
	if (!RtlTimeFieldsToTime(&f, &l)) return FALSE;
	*t = l.QuadPart;
	return TRUE;
}

EXPORT VOID WINAPI GetSystemTime(LPSYSTEMTIME s) { to_sys(RtlGetSystemTimePrecise().QuadPart, s); }
EXPORT VOID WINAPI GetLocalTime(LPSYSTEMTIME s) { LARGE_INTEGER u = RtlGetSystemTimePrecise(), l; RtlSystemTimeToLocalTime(&u, &l); to_sys(l.QuadPart, s); }
EXPORT WINBOOL WINAPI SetSystemTime(const SYSTEMTIME *s) { (void)s; return fail(ERROR_PRIVILEGE_NOT_HELD); }
EXPORT WINBOOL WINAPI SetLocalTime(const SYSTEMTIME *s) { (void)s; return fail(ERROR_PRIVILEGE_NOT_HELD); }
EXPORT WINBOOL WINAPI SystemTimeToFileTime(const SYSTEMTIME *s, LPFILETIME t) { LONG64 v; if (!from_sys(s, &v)) return fail(ERROR_INVALID_PARAMETER); FT(t) = v; return TRUE; }
EXPORT WINBOOL WINAPI FileTimeToSystemTime(const FILETIME *t, LPSYSTEMTIME s) { if (FT(t) < 0) return fail(ERROR_INVALID_PARAMETER); to_sys(FT(t), s); return TRUE; }
EXPORT LONG WINAPI CompareFileTime(const FILETIME *a, const FILETIME *b) { ULONG64 x = FT(a), y = FT(b); return x < y ? -1 : x > y; }

/* the offset of today, also for a file from the other half of the year: documented behaviour */
EXPORT WINBOOL WINAPI FileTimeToLocalFileTime(const FILETIME *u, LPFILETIME l) { FT(l) = FT(u) + RtxZoneOffset(RtlGetSystemTimePrecise().QuadPart, NULL, NULL, NULL) * SEC; return TRUE; }
EXPORT WINBOOL WINAPI LocalFileTimeToFileTime(const FILETIME *l, LPFILETIME u) { FT(u) = FT(l) - RtxZoneOffset(RtlGetSystemTimePrecise().QuadPart, NULL, NULL, NULL) * SEC; return TRUE; }

EXPORT WINBOOL WINAPI FileTimeToDosDateTime(const FILETIME *t, LPWORD date, LPWORD time)
{
	SYSTEMTIME s;
	to_sys(FT(t) + 19999999, &s);           /* two-second steps, rounded up */
	if (FT(t) < 0 || s.wYear < 1980 || s.wYear > 2107) return fail(ERROR_INVALID_PARAMETER);
	*date = (s.wYear - 1980) << 9 | s.wMonth << 5 | s.wDay;
	*time = s.wHour << 11 | s.wMinute << 5 | s.wSecond / 2;
	return TRUE;
}
EXPORT WINBOOL WINAPI DosDateTimeToFileTime(WORD date, WORD time, LPFILETIME t)
{
	SYSTEMTIME s = { .wYear = 1980 + (date >> 9), .wMonth = date >> 5 & 15, .wDay = date & 31, .wHour = time >> 11, .wMinute = time >> 5 & 63, .wSecond = (time & 31) * 2 };
	return SystemTimeToFileTime(&s, t);
}

/* ---- time zones ------------------------------------------------------------------------------------ */

/* IANA to Windows names, for the zones people live in; from the public table of Microsoft's documentation */
static const struct { const char *iana; const WCHAR *std, *dst; } names[] = {
	{ "Europe/Istanbul", L"Turkey Standard Time", L"Turkey Daylight Time" }, { "Asia/Istanbul", L"Turkey Standard Time", L"Turkey Daylight Time" },
	{ "Turkey", L"Turkey Standard Time", L"Turkey Daylight Time" }, { "UTC", L"UTC", L"UTC" }, { "Etc/UTC", L"UTC", L"UTC" }, { "Etc/GMT", L"UTC", L"UTC" },
	{ "Europe/London", L"GMT Standard Time", L"GMT Daylight Time" }, { "Europe/Dublin", L"GMT Standard Time", L"GMT Daylight Time" },
	{ "Europe/Lisbon", L"GMT Standard Time", L"GMT Daylight Time" }, { "Atlantic/Reykjavik", L"Greenwich Standard Time", L"Greenwich Daylight Time" },
	{ "Europe/Berlin", L"W. Europe Standard Time", L"W. Europe Daylight Time" }, { "Europe/Amsterdam", L"W. Europe Standard Time", L"W. Europe Daylight Time" },
	{ "Europe/Vienna", L"W. Europe Standard Time", L"W. Europe Daylight Time" }, { "Europe/Zurich", L"W. Europe Standard Time", L"W. Europe Daylight Time" },
	{ "Europe/Rome", L"W. Europe Standard Time", L"W. Europe Daylight Time" }, { "Europe/Stockholm", L"W. Europe Standard Time", L"W. Europe Daylight Time" },
	{ "Europe/Oslo", L"W. Europe Standard Time", L"W. Europe Daylight Time" }, { "Europe/Paris", L"Romance Standard Time", L"Romance Daylight Time" },
	{ "Europe/Madrid", L"Romance Standard Time", L"Romance Daylight Time" }, { "Europe/Brussels", L"Romance Standard Time", L"Romance Daylight Time" },
	{ "Europe/Copenhagen", L"Romance Standard Time", L"Romance Daylight Time" }, { "Europe/Warsaw", L"Central European Standard Time", L"Central European Daylight Time" },
	{ "Europe/Budapest", L"Central Europe Standard Time", L"Central Europe Daylight Time" }, { "Europe/Prague", L"Central Europe Standard Time", L"Central Europe Daylight Time" },
	{ "Europe/Belgrade", L"Central Europe Standard Time", L"Central Europe Daylight Time" }, { "Europe/Athens", L"GTB Standard Time", L"GTB Daylight Time" },
	{ "Europe/Bucharest", L"GTB Standard Time", L"GTB Daylight Time" }, { "Europe/Helsinki", L"FLE Standard Time", L"FLE Daylight Time" },
	{ "Europe/Kiev", L"FLE Standard Time", L"FLE Daylight Time" }, { "Europe/Kyiv", L"FLE Standard Time", L"FLE Daylight Time" },
	{ "Europe/Sofia", L"FLE Standard Time", L"FLE Daylight Time" }, { "Europe/Moscow", L"Russian Standard Time", L"Russian Daylight Time" },
	{ "Asia/Baku", L"Azerbaijan Standard Time", L"Azerbaijan Daylight Time" }, { "Asia/Dubai", L"Arabian Standard Time", L"Arabian Daylight Time" },
	{ "Asia/Riyadh", L"Arab Standard Time", L"Arab Daylight Time" }, { "Asia/Tehran", L"Iran Standard Time", L"Iran Daylight Time" },
	{ "Asia/Jerusalem", L"Israel Standard Time", L"Israel Daylight Time" }, { "Africa/Cairo", L"Egypt Standard Time", L"Egypt Daylight Time" },
	{ "Asia/Karachi", L"Pakistan Standard Time", L"Pakistan Daylight Time" }, { "Asia/Kolkata", L"India Standard Time", L"India Daylight Time" },
	{ "Asia/Tashkent", L"West Asia Standard Time", L"West Asia Daylight Time" }, { "Asia/Almaty", L"Central Asia Standard Time", L"Central Asia Daylight Time" },
	{ "Asia/Bangkok", L"SE Asia Standard Time", L"SE Asia Daylight Time" }, { "Asia/Shanghai", L"China Standard Time", L"China Daylight Time" },
	{ "Asia/Singapore", L"Singapore Standard Time", L"Singapore Daylight Time" }, { "Asia/Taipei", L"Taipei Standard Time", L"Taipei Daylight Time" },
	{ "Asia/Tokyo", L"Tokyo Standard Time", L"Tokyo Daylight Time" }, { "Asia/Seoul", L"Korea Standard Time", L"Korea Daylight Time" },
	{ "Australia/Sydney", L"AUS Eastern Standard Time", L"AUS Eastern Daylight Time" }, { "Pacific/Auckland", L"New Zealand Standard Time", L"New Zealand Daylight Time" },
	{ "America/New_York", L"Eastern Standard Time", L"Eastern Daylight Time" }, { "America/Toronto", L"Eastern Standard Time", L"Eastern Daylight Time" },
	{ "America/Chicago", L"Central Standard Time", L"Central Daylight Time" }, { "America/Denver", L"Mountain Standard Time", L"Mountain Daylight Time" },
	{ "America/Phoenix", L"US Mountain Standard Time", L"US Mountain Daylight Time" }, { "America/Los_Angeles", L"Pacific Standard Time", L"Pacific Daylight Time" },
	{ "America/Anchorage", L"Alaskan Standard Time", L"Alaskan Daylight Time" }, { "Pacific/Honolulu", L"Hawaiian Standard Time", L"Hawaiian Daylight Time" },
	{ "America/Sao_Paulo", L"E. South America Standard Time", L"E. South America Daylight Time" }, { "America/Argentina/Buenos_Aires", L"Argentina Standard Time", L"Argentina Daylight Time" },
};

/* the IANA name: $TZ, /etc/timezone or where /etc/localtime points */
static void zone_name(char *out, SIZE_T max)
{
	const char *tz = RtxUnixEnv("TZ");
	LONG_PTR n = 0;
	out[0] = 0;
	if (tz && *tz) { if (*tz == ':') tz++; n = strlen(tz); if (n >= (LONG_PTR)max) n = max - 1; memcpy(out, tz, n); }
	else {
		char b[300];
		n = lx(89 /* readlink */, (LONG_PTR)"/etc/localtime", (LONG_PTR)b, sizeof b - 1, 0, 0, 0);
		if (n > 0) {
			b[n] = 0;
			const char *z = strstr(b, "zoneinfo/");
			n = 0;
			if (z) { n = strlen(z + 9); if (n < (LONG_PTR)max) memcpy(out, z + 9, n); else n = 0; }
		}
		if (n <= 0) {
			LONG_PTR fd = lx(2 /* open */, (LONG_PTR)"/etc/timezone", 0, 0, 0, 0, 0);
			n = 0;
			if (fd >= 0) { n = lx(0, fd, (LONG_PTR)out, max - 1, 0, 0, 0); lx(3, fd, 0, 0, 0, 0, 0); }
			if (n < 0) n = 0;
			while (n && (out[n - 1] == '\n' || out[n - 1] == ' ')) n--;
		}
	}
	out[n] = 0;
}

/* a moment as "the k-th weekday of the month" (5 = the last one), in the local time before the change */
static void day_rule(LONG64 at, LONG before, SYSTEMTIME *s)
{
	static const BYTE days[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
	to_sys(at + before * SEC, s);
	ULONG k = (s->wDay - 1) / 7 + 1, last = days[s->wMonth - 1];
	s->wDay = s->wDay + 7 > (WORD)last ? 5 : k;
	s->wYear = 0;
}

static void copy_name(WCHAR *d, const WCHAR *s, SIZE_T n) { SIZE_T i = 0; for (; i < n - 1 && s[i]; i++) d[i] = s[i]; d[i] = 0; }

/* the rules in force during one year (UTC) */
static DWORD zone_info(LONG64 now, WORD year, DYNAMIC_TIME_ZONE_INFORMATION *z)
{
	SYSTEMTIME s = { .wYear = year, .wMonth = 1, .wDay = 1 };
	LONG64 begin = 0, end = 0, t, next;
	BOOL dst;
	const char *abbr;
	char iana[64];
	memset(z, 0, sizeof *z);
	from_sys(&s, &begin);
	s.wYear++;
	from_sys(&s, &end);
	LONG std = 0, day = 0, off = RtxZoneOffset(begin, &dst, &abbr, &next);
	BOOL have_std = !dst, have_day = dst;
	if (dst) day = off; else std = off;
	LONG64 to_std = 0, to_day = 0;
	LONG before_std = 0, before_day = 0;
	for (t = begin; next && next < end && next > t; ) {
		LONG prev = off;
		t = next;
		off = RtxZoneOffset(t, &dst, &abbr, &next);
		if (dst) { day = off; have_day = TRUE; to_day = t; before_day = prev; }
		else { std = off; have_std = TRUE; to_std = t; before_std = prev; }
	}
	if (!have_std) std = day - 3600;
	z->Bias = -std / 60;
	if (have_day && to_std && to_day) {
		z->DaylightBias = -(day - std) / 60;
		day_rule(to_std, before_std, &z->StandardDate);
		day_rule(to_day, before_day, &z->DaylightDate);
	}
	zone_name(iana, sizeof iana);
	for (SIZE_T i = 0; i < COUNT(names); i++) if (!strcmp(names[i].iana, iana)) {
		copy_name(z->StandardName, names[i].std, 32);
		copy_name(z->DaylightName, names[i].dst, 32);
		copy_name(z->TimeZoneKeyName, names[i].std, 128);
	}
	if (!z->StandardName[0]) {              /* no Windows name: the one of the tz data */
		RtxToWide(65001, iana[0] ? iana : abbr, strlen(iana[0] ? iana : abbr) + 1, z->StandardName, 31, NULL);
		copy_name(z->DaylightName, z->StandardName, 32);
	}
	if (!z->DaylightDate.wMonth) return TIME_ZONE_ID_UNKNOWN;
	RtxZoneOffset(now, &dst, NULL, NULL);
	return dst ? TIME_ZONE_ID_DAYLIGHT : TIME_ZONE_ID_STANDARD;
}

EXPORT DWORD WINAPI GetDynamicTimeZoneInformation(PDYNAMIC_TIME_ZONE_INFORMATION z)
{
	SYSTEMTIME s;
	LONG64 now = RtlGetSystemTimePrecise().QuadPart;
	to_sys(now, &s);
	return zone_info(now, s.wYear, z);
}
EXPORT DWORD WINAPI GetTimeZoneInformation(LPTIME_ZONE_INFORMATION z)
{
	DYNAMIC_TIME_ZONE_INFORMATION d;
	DWORD r = GetDynamicTimeZoneInformation(&d);
	memcpy(z, &d, sizeof *z);
	return r;
}
EXPORT WINBOOL WINAPI GetTimeZoneInformationForYear(USHORT year, PDYNAMIC_TIME_ZONE_INFORMATION in, LPTIME_ZONE_INFORMATION z)
{
	DYNAMIC_TIME_ZONE_INFORMATION d;
	if (in) { memcpy(z, in, sizeof *z); return TRUE; }
	zone_info(RtlGetSystemTimePrecise().QuadPart, year, &d);
	memcpy(z, &d, sizeof *z);
	return TRUE;
}
EXPORT WINBOOL WINAPI SetTimeZoneInformation(const TIME_ZONE_INFORMATION *z) { (void)z; return fail(ERROR_PRIVILEGE_NOT_HELD); }
EXPORT WINBOOL WINAPI SetDynamicTimeZoneInformation(const DYNAMIC_TIME_ZONE_INFORMATION *z) { (void)z; return fail(ERROR_PRIVILEGE_NOT_HELD); }
EXPORT DWORD WINAPI EnumDynamicTimeZoneInformation(DWORD i, PDYNAMIC_TIME_ZONE_INFORMATION z) { if (i) return ERROR_NO_MORE_ITEMS; GetDynamicTimeZoneInformation(z); return 0; }
EXPORT DWORD WINAPI GetDynamicTimeZoneInformationEffectiveYears(const PDYNAMIC_TIME_ZONE_INFORMATION z, LPDWORD a, LPDWORD b) { (void)z; (void)a; (void)b; return ERROR_FILE_NOT_FOUND; }

/* the moment of a rule in a year, as local time */
static LONG64 rule_at(const SYSTEMTIME *r, WORD year)
{
	SYSTEMTIME s = *r, first;
	LONG64 t;
	s.wYear = year;
	if (r->wYear) { from_sys(&s, &t); return t; }
	s.wDay = 1;
	from_sys(&s, &t);
	to_sys(t, &first);
	t += ((r->wDayOfWeek + 7 - first.wDayOfWeek) % 7 + (r->wDay - 1) * 7) * 86400 * SEC;
	for (;;) { to_sys(t, &first); if (first.wMonth == r->wMonth) return t; t -= 7 * 86400 * SEC; }
}

/* minutes to add to local time for UTC; `utc` says which of the two t is */
static LONG bias_at(const TIME_ZONE_INFORMATION *z, LONG64 t, BOOL utc)
{
	if (!z->DaylightDate.wMonth) return z->Bias + z->StandardBias;
	SYSTEMTIME s;
	LONG std = z->Bias + z->StandardBias, day = z->Bias + z->DaylightBias;
	to_sys(utc ? t - std * 60 * SEC : t, &s);
	LONG64 on = rule_at(&z->DaylightDate, s.wYear), off = rule_at(&z->StandardDate, s.wYear);
	if (utc) { on += std * 60 * SEC; off += day * 60 * SEC; }
	BOOL in = on < off ? t >= on && t < off : t >= on || t < off;
	return in ? day : std;
}

static const TIME_ZONE_INFORMATION *zone_or_own(const TIME_ZONE_INFORMATION *z, TIME_ZONE_INFORMATION *own) { if (z) return z; GetTimeZoneInformation(own); return own; }
EXPORT WINBOOL WINAPI SystemTimeToTzSpecificLocalTime(const TIME_ZONE_INFORMATION *z, const SYSTEMTIME *u, LPSYSTEMTIME l)
{
	TIME_ZONE_INFORMATION own;
	LONG64 t;
	if (!from_sys(u, &t)) return fail(ERROR_INVALID_PARAMETER);
	z = zone_or_own(z, &own);
	to_sys(t - bias_at(z, t, TRUE) * 60 * SEC, l);
	return TRUE;
}
EXPORT WINBOOL WINAPI TzSpecificLocalTimeToSystemTime(const TIME_ZONE_INFORMATION *z, const SYSTEMTIME *l, LPSYSTEMTIME u)
{
	TIME_ZONE_INFORMATION own;
	LONG64 t;
	if (!from_sys(l, &t)) return fail(ERROR_INVALID_PARAMETER);
	z = zone_or_own(z, &own);
	to_sys(t + bias_at(z, t, FALSE) * 60 * SEC, u);
	return TRUE;
}
EXPORT WINBOOL WINAPI SystemTimeToTzSpecificLocalTimeEx(const DYNAMIC_TIME_ZONE_INFORMATION *z, const SYSTEMTIME *u, LPSYSTEMTIME l) { return SystemTimeToTzSpecificLocalTime((const TIME_ZONE_INFORMATION *)z, u, l); }
EXPORT WINBOOL WINAPI TzSpecificLocalTimeToSystemTimeEx(const DYNAMIC_TIME_ZONE_INFORMATION *z, const SYSTEMTIME *l, LPSYSTEMTIME u) { return TzSpecificLocalTimeToSystemTime((const TIME_ZONE_INFORMATION *)z, l, u); }
