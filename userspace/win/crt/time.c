/* SPDX-License-Identifier: EUPL-1.2 */
/* time.c: calendar time */
#include "crt.h"

#define DAY 86400
#define EPOCH 116444736000000000ll      /* 1970 in units of 100 ns since 1601 */
#define LAST 32536850399ll              /* 23:59:59, 31 December 3000, on every clock of the world */

time64 time_of(const FILETIME *f)
{
	LONG64 v = (LONG64)f->dwHighDateTime << 32 | f->dwLowDateTime;
	if (!v) return 0;
	v -= EPOCH;
	return v >= 0 ? v / 10000000 : -((-v + 9999999) / 10000000);
}
static FILETIME file_of(time64 t) { LONG64 v = t * 10000000 + EPOCH; FILETIME f = { (DWORD)v, (DWORD)(v >> 32) }; return f; }

EXPORT time64 __cdecl _time64(time64 *out)
{
	FILETIME f;
	GetSystemTimeAsFileTime(&f);
	time64 t = time_of(&f);
	if (out) *out = t;
	return t;
}
EXPORT time32 __cdecl _time32(time32 *out) { time64 t = _time64(NULL); time32 r = t > LONG_MAX ? -1 : (time32)t; if (out) *out = r; return r; }
EXPORT double __cdecl _difftime64(time64 a, time64 b) { return (double)(a - b); }
EXPORT double __cdecl _difftime32(time32 a, time32 b) { return (double)((time64)a - b); }

/* milliseconds of the clock on the wall since the program began, as documented */
static LONG64 g_start;
EXPORT LONG __cdecl clock(void)
{
	LARGE_INTEGER now, hz;
	QueryPerformanceCounter(&now);
	QueryPerformanceFrequency(&hz);
	LONG64 ms = (now.QuadPart - g_start) * 1000 / hz.QuadPart;
	return ms > LONG_MAX ? -1 : (LONG)ms;
}

struct ts64 { time64 sec; LONG nsec; };
struct ts32 { time32 sec; LONG nsec; };
EXPORT int __cdecl _timespec64_get(struct ts64 *t, int base)
{
	FILETIME f;
	if (!t || base != 1) return 0;
	GetSystemTimePreciseAsFileTime(&f);
	LONG64 v = ((LONG64)f.dwHighDateTime << 32 | f.dwLowDateTime) - EPOCH;
	t->sec = v / 10000000;
	t->nsec = v % 10000000 * 100;
	return base;
}
EXPORT int __cdecl _timespec32_get(struct ts32 *t, int base) { struct ts64 x; if (!t || !_timespec64_get(&x, base)) return 0; t->sec = (time32)x.sec; t->nsec = x.nsec; return base; }

/* ---- the zone: the one of the system with its whole history, or TZ in the form of Windows ("EST5EDT") ------- */

#ifdef MSVCRT
EXPORT LONG _timezone = 28800;
EXPORT int _daylight = 1;
EXPORT LONG _dstbias = -3600;
static char g_std[64] = "PST", g_dst[64] = "PDT";
EXPORT char *_tzname[2] = { g_std, g_dst };
#else
static LONG _timezone = 28800, _dstbias = -3600;
static int _daylight = 1;
static char g_std[64] = "PST", g_dst[64] = "PDT";
static char *_tzname[2] = { g_std, g_dst };
#endif
static BOOL g_zone_known, g_zone_env;

EXPORT LONG *__cdecl __timezone(void) { return &_timezone; }
EXPORT int *__cdecl __daylight(void) { return &_daylight; }
EXPORT LONG *__cdecl __dstbias(void) { return &_dstbias; }
EXPORT char **__cdecl __tzname(void) { return _tzname; }
EXPORT int __cdecl _get_timezone(LONG *v) { NEED(v, EINVAL); *v = _timezone; return 0; }
EXPORT int __cdecl _get_daylight(int *v) { NEED(v, EINVAL); *v = _daylight; return 0; }
EXPORT int __cdecl _get_dstbias(LONG *v) { NEED(v, EINVAL); *v = _dstbias; return 0; }
EXPORT int __cdecl _get_tzname(SIZE_T *n, char *b, SIZE_T max, int i)
{
	NEED(n && (b || !max) && (i == 0 || i == 1), EINVAL);
	if (b) *b = 0;
	*n = strlen(_tzname[i]) + 1;
	if (!b) return 0;
	if (*n > max) return ERANGE;
	strcpy(b, _tzname[i]);
	return 0;
}

static BOOL is_letter(char c) { return (c | 32) >= 'a' && (c | 32) <= 'z'; }

/* EST5EDT, GMT-1:30 */
static BOOL zone_env(const char *s)
{
	int n = 0, v[3] = { 0 };
	if (!s) return FALSE;
	while (n < 3 && is_letter(s[n])) n++;
	if (n < 3) return FALSE;
	const char *p = s + 3;
	BOOL west = *p != '-';
	if (*p == '-' || *p == '+') p++;
	if (*p < '0' || *p > '9') return FALSE;
	for (int i = 0; i < 3; i++) { while (*p >= '0' && *p <= '9') v[i] = v[i] * 10 + (*p++ - '0'); if (*p != ':') break; p++; }
	memcpy(g_std, s, 3);
	g_std[3] = 0;
	_timezone = (v[0] * 3600 + v[1] * 60 + v[2]) * (west ? 1 : -1);
	_daylight = is_letter(*p);
	for (n = 0; n < 3 && is_letter(p[n]); n++) g_dst[n] = p[n];
	g_dst[n] = 0;
	return TRUE;
}

EXPORT void __cdecl _tzset(void)
{
	TIME_ZONE_INFORMATION z;
	lock(LOCK_TIME);
	g_zone_env = zone_env(getenv("TZ"));
	if (!g_zone_env && GetTimeZoneInformation(&z) != TIME_ZONE_ID_INVALID) {
		_timezone = (z.Bias + z.StandardBias) * 60;
		_daylight = z.DaylightDate.wMonth != 0;
		_dstbias = _daylight ? (z.DaylightBias - z.StandardBias) * 60 : 0;
		narrow_to(g_std, sizeof g_std, z.StandardName);
		narrow_to(g_dst, sizeof g_dst, z.DaylightName);
	} else if (g_zone_env) _dstbias = -3600;
	g_zone_known = TRUE;
	unlock(LOCK_TIME);
}

static LONG64 days_of(LONG64 y, int m)          /* days from 1970 to the first of month m (0..11) of year y */
{
	y += m / 12;
	m %= 12;
	if (m < 0) { m += 12; y--; }
	y -= m < 2;                             /* years that begin in March */
	LONG64 era = (y >= 0 ? y : y - 399) / 400;
	unsigned yoe = (unsigned)(y - era * 400), doy = (153 * ((m + 10) % 12) + 2) / 5, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + doe - 719468;
}

static void split(LONG64 t, struct tm_ *o)
{
	LONG64 day = t >= 0 ? t / DAY : -((-t + DAY - 1) / DAY);
	int s = (int)(t - day * DAY);
	o->sec = s % 60;
	o->min = s / 60 % 60;
	o->hour = s / 3600;
	o->wday = (int)(((day + 4) % 7 + 7) % 7);
	LONG64 z = day + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
	unsigned doe = (unsigned)(z - era * 146097), yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
	o->mday = doy - (153 * mp + 2) / 5 + 1;
	o->mon = mp < 10 ? mp + 2 : mp - 10;
	LONG64 y = (LONG64)yoe + era * 400 + (o->mon < 2);
	o->year = (int)(y - 1900);
	o->yday = (int)(day - days_of(y, 0));
	o->isdst = 0;
}

/* summer time by the rules of the USA since 2007, which is what TZ means here */
static BOOL us_dst(LONG64 local)
{
	struct tm_ m;
	split(local, &m);
	LONG64 y = m.year + 1900LL, a = days_of(y, 2), b = days_of(y, 10);
	a += 7 + (7 - ((a + 4) % 7 + 7) % 7) % 7;       /* second Sunday of March, first of November; 2 o'clock */
	b += (7 - ((b + 4) % 7 + 7) % 7) % 7;
	return local >= a * DAY + 7200 && local < b * DAY + 3600;
}

/* seconds to add to UTC */
static LONG offset(time64 t, BOOL *dst)
{
	*dst = FALSE;
	if (!g_zone_known) _tzset();
	if (!g_zone_env) return RtxZoneOffset(t * 10000000 + EPOCH, dst, NULL, NULL);
	*dst = _daylight && us_dst(t - _timezone);
	return -_timezone - (*dst ? _dstbias : 0);
}

static int to_gm(struct tm_ *o, time64 t)
{
	if (t < -DAY / 2 || t > LAST) { memset(o, 0xff, sizeof *o); return errno = EINVAL; }
	split(t, o);
	return 0;
}
static int to_local(struct tm_ *o, time64 t)
{
	BOOL dst;
	if (t < 0 || t > LAST) { memset(o, 0xff, sizeof *o); return errno = EINVAL; }
	LONG off = offset(t, &dst);
	split(t + off, o);
	o->isdst = dst;
	return 0;
}
#define SPLITTER(name, name_s, name32, name32_s, fn) \
	EXPORT int __cdecl name_s(struct tm_ *o, const time64 *t) { NEED(o && t, EINVAL); return fn(o, *t); } \
	EXPORT int __cdecl name32_s(struct tm_ *o, const time32 *t) { NEED(o && t, EINVAL); return fn(o, *t); } \
	EXPORT struct tm_ *__cdecl name(const time64 *t) { NEED(t, NULL); struct ptd *p = ptd(); return fn(&p->tm, *t) ? NULL : &p->tm; } \
	EXPORT struct tm_ *__cdecl name32(const time32 *t) { NEED(t, NULL); struct ptd *p = ptd(); return fn(&p->tm, *t) ? NULL : &p->tm; }
SPLITTER(_gmtime64, _gmtime64_s, _gmtime32, _gmtime32_s, to_gm)
SPLITTER(_localtime64, _localtime64_s, _localtime32, _localtime32_s, to_local)

static time64 join(const struct tm_ *m)
{
	return (days_of(m->year + 1900LL, m->mon) + m->mday - 1) * DAY + m->hour * 3600LL + m->min * 60LL + m->sec;
}
static time64 make(struct tm_ *m, BOOL local, time64 last)
{
	NEED(m, -1);
	time64 t = join(m);
	BOOL dst;
	if (m->year < 69 || m->year > 1101) return fail(EINVAL);
	if (local) {
		/* the time without summer time first, then the hour it takes away */
		LONG off = offset(t, &dst), plain = off - (dst ? 3600 : 0);
		time64 u = t - plain;
		LONG real = offset(u, &dst);
		if (real - plain != 0 && real - plain != 3600) { plain = real - (dst ? 3600 : 0); u = t - plain; offset(u, &dst); }
		if (m->isdst > 0 || (m->isdst < 0 && dst)) {
			u -= 3600;
			if (m->isdst < 0) { BOOL still; offset(u, &still); if (!still) u += 3600; }
		}
		t = u;
	}
	if (t < 0 || t > last) return fail(EINVAL);
	if (local) to_local(m, t); else split(t, m);
	return t;
}
EXPORT time64 __cdecl _mktime64(struct tm_ *m) { return make(m, TRUE, LAST); }
EXPORT time64 __cdecl _mkgmtime64(struct tm_ *m) { return make(m, FALSE, LAST); }
EXPORT time32 __cdecl _mktime32(struct tm_ *m) { return (time32)make(m, TRUE, LONG_MAX); }
EXPORT time32 __cdecl _mkgmtime32(struct tm_ *m) { return (time32)make(m, FALSE, LONG_MAX); }

/* ---- "Sat Dec 22 18:45:00 2026\n" ------------------------------------------------------------------------------ */

static const char day_names[7][10] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
static const char month_names[12][10] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };

INLINE int asc(void *b, SIZE_T max, const struct tm_ *m, BOOL w)
{
	NEED(b && max, EINVAL);
	chr_set(b, 0, 0, w);
	NEED(max >= 26 && m, EINVAL);
	NEED(m->year >= 0 && m->year <= 8099 && m->mon >= 0 && m->mon < 12 && m->mday >= 1 && m->mday <= 31 && m->hour >= 0 && m->hour < 24
		&& m->min >= 0 && m->min < 60 && m->sec >= 0 && m->sec < 60 && m->wday >= 0 && m->wday < 7, EINVAL);
	char t[27] = "Sun Jan 00 00:00:00 0000\n";
	memcpy(t, day_names[m->wday], 3);
	memcpy(t + 4, month_names[m->mon], 3);
	int v[4] = { m->mday, m->hour, m->min, m->sec }, y = m->year + 1900;
	for (int i = 0; i < 4; i++) { t[8 + 3 * i] = '0' + v[i] / 10; t[9 + 3 * i] = '0' + v[i] % 10; }
	for (int i = 23; i >= 20; i--, y /= 10) t[i] = '0' + y % 10;
	for (int i = 0; i < 26; i++) chr_set(b, i, (BYTE)t[i], w);
	return 0;
}
EXPORT int __cdecl asctime_s(char *b, SIZE_T n, const struct tm_ *m) { return asc(b, n, m, FALSE); }
EXPORT int __cdecl _wasctime_s(WCHAR *b, SIZE_T n, const struct tm_ *m) { return asc(b, n, m, TRUE); }
EXPORT char *__cdecl asctime(const struct tm_ *m) { struct ptd *p = ptd(); return asc(p->text, sizeof p->text, m, FALSE) ? NULL : p->text; }
EXPORT WCHAR *__cdecl _wasctime(const struct tm_ *m) { struct ptd *p = ptd(); return asc(p->wtext, COUNT(p->wtext), m, TRUE) ? NULL : p->wtext; }
#define CTIME(name, name_s, C, type, ascii, ascii_s) \
	EXPORT C *__cdecl name(const type *t) { struct tm_ m; NEED(t, NULL); return to_local(&m, *t) ? NULL : ascii(&m); } \
	EXPORT int __cdecl name_s(C *b, SIZE_T n, const type *t) { struct tm_ m; NEED(b && n && t, EINVAL); *b = 0; int e = to_local(&m, *t); return e ? e : ascii_s(b, n, &m); }
CTIME(_ctime64, _ctime64_s, char, time64, asctime, asctime_s)
CTIME(_ctime32, _ctime32_s, char, time32, asctime, asctime_s)
CTIME(_wctime64, _wctime64_s, WCHAR, time64, _wasctime, _wasctime_s)
CTIME(_wctime32, _wctime32_s, WCHAR, time32, _wasctime, _wasctime_s)

/* ---- strftime ------------------------------------------------------------------------------------------------------ */

struct text { WCHAR *b; SIZE_T n, max; BOOL full; };
static void add(struct text *t, WCHAR c) { if (t->n + 1 < t->max) t->b[t->n++] = c; else t->full = TRUE; }
static void add_text(struct text *t, const char *s, int n) { for (; n && *s; n--) add(t, (BYTE)*s++); }
static void add_wide(struct text *t, const WCHAR *s) { while (*s) add(t, *s++); }
static void add_num(struct text *t, int v, int digits, BOOL bare, char lead)
{
	char d[12];
	int n = 0;
	BOOL neg = v < 0;
	if (neg) v = -v;
	do d[n++] = '0' + v % 10; while (v /= 10);
	while (!bare && n < digits) d[n++] = lead;
	if (neg) add(t, '-');
	while (n) add(t, (BYTE)d[--n]);
}

static const WCHAR *zone_name(BOOL dst, WCHAR *b, int max)
{
	if (!g_zone_known) _tzset();
	b[MultiByteToWideChar(file_cp(), 0, _tzname[dst], -1, b, max) ? max - 1 : 0] = 0;
	return b;
}

/* week of the year by ISO 8601, and the year it belongs to */
static int iso_week(const struct tm_ *m, int *year)
{
	int wd = (m->wday + 6) % 7, y = m->year + 1900, w = (m->yday - wd + 10) / 7;
	#define LEAP(y) (!((y) % 4) && ((y) % 100 || !((y) % 400)))
	if (w < 1) {
		int days = 365 + LEAP(y - 1);
		*year = y - 1;
		return (m->yday + days - wd + 10) / 7;
	}
	if (w == 53 && m->yday - wd + 3 >= 365 + LEAP(y)) { *year = y + 1; return 1; }
	*year = y;
	return w;
}

static void by_locale(struct text *t, const WCHAR *name, const struct tm_ *m, BOOL date, BOOL longer)
{
	SYSTEMTIME s = { m->year + 1900, m->mon + 1, m->wday, m->mday, m->hour, m->min, m->sec, 0 };
	WCHAR b[200];
	if (date ? GetDateFormatEx(name, longer ? DATE_LONGDATE : DATE_SHORTDATE, &s, NULL, b, COUNT(b), NULL) : GetTimeFormatEx(name, 0, &s, NULL, b, COUNT(b))) add_wide(t, b);
}

static BOOL format(struct text *t, const WCHAR *f, const struct tm_ *m, const WCHAR *loc)
{
	WCHAR b[100];
	int y = m->year + 1900, hour12 = m->hour % 12 ? m->hour % 12 : 12, wy;
	for (; *f; f++) {
		if (*f != '%') { add(t, *f); continue; }
		BOOL alt = FALSE;
		if (*++f == '#') { alt = TRUE; f++; }
		if (UCRT_ && (*f == 'E' || *f == 'O')) f++;
		switch (*f) {
		case 'a': case 'A':
			NEED((unsigned)m->wday < 7, FALSE);
			if (!loc) add_text(t, day_names[m->wday], *f == 'a' ? 3 : 20);
			else if (GetLocaleInfoEx(loc, (*f == 'a' ? LOCALE_SABBREVDAYNAME1 : LOCALE_SDAYNAME1) + (m->wday + 6) % 7, b, COUNT(b))) add_wide(t, b);
			break;
		case 'b': case 'B': case 'h':
			NEED((unsigned)m->mon < 12, FALSE);
			if (!loc) add_text(t, month_names[m->mon], *f == 'B' ? 20 : 3);
			else if (GetLocaleInfoEx(loc, (*f == 'B' ? LOCALE_SMONTHNAME1 : LOCALE_SABBREVMONTHNAME1) + m->mon, b, COUNT(b))) add_wide(t, b);
			break;
		case 'c':
			if (loc) { by_locale(t, loc, m, TRUE, alt); add(t, ' '); by_locale(t, loc, m, FALSE, FALSE); }
			else if (!format(t, alt ? L"%A, %B %d, %Y %H:%M:%S" : UCRT_ ? L"%a %b %e %H:%M:%S %Y" : L"%m/%d/%y %H:%M:%S", m, loc)) return FALSE;
			break;
		case 'x':
			if (loc) by_locale(t, loc, m, TRUE, alt);
			else if (!format(t, alt ? L"%A, %B %d, %Y" : L"%m/%d/%y", m, loc)) return FALSE;
			break;
		case 'X': if (loc) by_locale(t, loc, m, FALSE, FALSE); else if (!format(t, L"%H:%M:%S", m, loc)) return FALSE; break;
		case 'p':
			if (!loc) add_text(t, m->hour < 12 ? "AM" : "PM", 2);
			else if (GetLocaleInfoEx(loc, m->hour < 12 ? LOCALE_S1159 : LOCALE_S2359, b, COUNT(b))) add_wide(t, b);
			break;
		case 'd': add_num(t, m->mday, 2, alt, '0'); break;
		case 'e': add_num(t, m->mday, 2, alt, ' '); break;
		case 'H': add_num(t, m->hour, 2, alt, '0'); break;
		case 'I': add_num(t, hour12, 2, alt, '0'); break;
		case 'j': add_num(t, m->yday + 1, 3, alt, '0'); break;
		case 'm': add_num(t, m->mon + 1, 2, alt, '0'); break;
		case 'M': add_num(t, m->min, 2, alt, '0'); break;
		case 'S': add_num(t, m->sec, 2, alt, '0'); break;
		case 'U': add_num(t, (m->yday + 7 - m->wday) / 7, 2, alt, '0'); break;
		case 'W': add_num(t, (m->yday + 7 - (m->wday + 6) % 7) / 7, 2, alt, '0'); break;
		case 'w': add_num(t, m->wday, 1, alt, '0'); break;
		case 'u': add_num(t, m->wday ? m->wday : 7, 1, alt, '0'); break;
		case 'y': add_num(t, y % 100, 2, alt, '0'); break;
		case 'Y': add_num(t, y, 4, alt, '0'); break;
		case 'C': add_num(t, y / 100, 2, alt, '0'); break;
		case 'V': add_num(t, iso_week(m, &wy), 2, alt, '0'); break;
		case 'G': iso_week(m, &wy); add_num(t, wy, 4, alt, '0'); break;
		case 'g': iso_week(m, &wy); add_num(t, wy % 100, 2, alt, '0'); break;
		case 'D': if (!format(t, L"%m/%d/%y", m, loc)) return FALSE; break;
		case 'F': if (!format(t, L"%Y-%m-%d", m, loc)) return FALSE; break;
		case 'r': if (!format(t, L"%I:%M:%S %p", m, loc)) return FALSE; break;
		case 'R': if (!format(t, L"%H:%M", m, loc)) return FALSE; break;
		case 'T': if (!format(t, L"%H:%M:%S", m, loc)) return FALSE; break;
		case 'n': add(t, '\n'); break;
		case 't': add(t, '\t'); break;
		case 'z':
			if (!UCRT_) { if (m->isdst >= 0) add_wide(t, zone_name(m->isdst > 0, b, COUNT(b))); break; }
			if (m->isdst >= 0) {
				struct tm_ c = *m;
				BOOL dst;
				time64 u = join(&c);
				LONG off = offset(u - offset(u, &dst), &dst);
				add(t, off < 0 ? '-' : '+');
				if (off < 0) off = -off;
				add_num(t, off / 3600, 2, FALSE, '0');
				add_num(t, off / 60 % 60, 2, FALSE, '0');
			}
			break;
		case 'Z': if (m->isdst >= 0) add_wide(t, zone_name(m->isdst > 0, b, COUNT(b))); break;
		case '%': add(t, '%'); break;
		default: errno = EINVAL; bad_param(); return FALSE;
		}
	}
	return TRUE;
}

static SIZE_T ftime_wide(WCHAR *b, SIZE_T max, const WCHAR *f, const struct tm_ *m, struct lcdata *l)
{
	struct text t = { b, 0, max, FALSE };
	NEED(b && max, 0);
	*b = 0;
	NEED(f && m, 0);
	BOOL ok = format(&t, f, m, l->name[CAT_TIME]);
	if (ok && !t.full) { b[t.n] = 0; return t.n; }
	*b = 0;
	if (ok) errno = ERANGE;
	return 0;
}
static SIZE_T ftime_narrow(char *b, SIZE_T max, const char *f, const struct tm_ *m, struct lcdata *l)
{
	NEED(b && max, 0);
	*b = 0;
	NEED(f && m, 0);
	/* through UTF-16: in the C locale every byte stays what it is */
	SIZE_T n = strlen(f), room = max < 65536 ? max : 65536, r = 0;
	UINT cp = l->cp ? l->cp : 28591;
	WCHAR *w = malloc((n + 1) * 2), *o = malloc(room * 2);
	if (w && o) {
		w[MultiByteToWideChar(cp, 0, f, (int)n, w, (int)n)] = 0;
		if (ftime_wide(o, room, w, m, l)) {
			int k = WideCharToMultiByte(cp, 0, o, -1, b, (int)room, NULL, NULL);
			if (k) r = k - 1; else { *b = 0; errno = ERANGE; }
		}
	}
	free(w);
	free(o);
	return r;
}
EXPORT SIZE_T __cdecl strftime(char *b, SIZE_T n, const char *f, const struct tm_ *m) { return ftime_narrow(b, n, f, m, lc_now()); }
EXPORT SIZE_T __cdecl _strftime_l(char *b, SIZE_T n, const char *f, const struct tm_ *m, locale_t_ l) { return ftime_narrow(b, n, f, m, lc_of(l)); }
EXPORT SIZE_T __cdecl wcsftime(WCHAR *b, SIZE_T n, const WCHAR *f, const struct tm_ *m) { return ftime_wide(b, n, f, m, lc_now()); }
EXPORT SIZE_T __cdecl _wcsftime_l(WCHAR *b, SIZE_T n, const WCHAR *f, const struct tm_ *m, locale_t_ l) { return ftime_wide(b, n, f, m, lc_of(l)); }
EXPORT SIZE_T __cdecl _Strftime(char *b, SIZE_T n, const char *f, const struct tm_ *m, void *names) { (void)names; return ftime_narrow(b, n, f, m, lc_now()); }
EXPORT SIZE_T __cdecl _Wcsftime(WCHAR *b, SIZE_T n, const WCHAR *f, const struct tm_ *m, void *names) { (void)names; return ftime_wide(b, n, f, m, lc_now()); }

/* ":Sun:Sunday:Mon:Monday..." for the C++ library */
static WCHAR *names(BOOL days)
{
	const WCHAR *loc = lc_now()->name[CAT_TIME];
	WCHAR *b = malloc(4000);
	struct text t = { b, 0, 2000, FALSE };
	if (!b) return NULL;
	for (int i = 0; i < (days ? 7 : 12); i++) for (int k = 0; k < 2; k++) {
		WCHAR s[80];
		add(&t, ':');
		if (!loc) add_text(&t, days ? day_names[i] : month_names[i], k ? 20 : 3);
		else if (GetLocaleInfoEx(loc, days ? (k ? LOCALE_SDAYNAME1 : LOCALE_SABBREVDAYNAME1) + (i + 6) % 7 : (k ? LOCALE_SMONTHNAME1 : LOCALE_SABBREVMONTHNAME1) + i, s, COUNT(s))) add_wide(&t, s);
	}
	b[t.n] = 0;
	return b;
}
static char *names_narrow(BOOL days) { WCHAR *w = names(days); char *s = w ? narrow(w) : NULL; free(w); return s; }
EXPORT char *__cdecl _Getdays(void) { return names_narrow(TRUE); }
EXPORT char *__cdecl _Getmonths(void) { return names_narrow(FALSE); }
EXPORT WCHAR *__cdecl _W_Getdays(void) { return names(TRUE); }
EXPORT WCHAR *__cdecl _W_Getmonths(void) { return names(FALSE); }
EXPORT void *__cdecl _Gettnames(void) { return calloc(1, 512); }        /* our _Strftime does not read it */
EXPORT void *__cdecl _W_Gettnames(void) { return calloc(1, 512); }

/* ---- small ones --------------------------------------------------------------------------------------------------------- */

struct timeb64 { time64 time; USHORT ms; short zone, dst; };
struct timeb32 { time32 time; USHORT ms; short zone, dst; };
EXPORT int __cdecl _ftime64_s(struct timeb64 *b)
{
	struct ts64 t;
	BOOL dst;
	NEED(b, EINVAL);
	if (!g_zone_known) _tzset();
	_timespec64_get(&t, 1);
	b->time = t.sec;
	b->ms = (USHORT)(t.nsec / 1000000);
	b->zone = (short)(_timezone / 60);
	offset(t.sec, &dst);
	b->dst = (short)dst;
	return 0;
}
EXPORT void __cdecl _ftime64(struct timeb64 *b) { _ftime64_s(b); }
EXPORT int __cdecl _ftime32_s(struct timeb32 *b) { struct timeb64 t; NEED(b, EINVAL); _ftime64_s(&t); b->time = (time32)t.time; b->ms = t.ms; b->zone = t.zone; b->dst = t.dst; return 0; }
EXPORT void __cdecl _ftime32(struct timeb32 *b) { _ftime32_s(b); }

INLINE int now_text(void *b, SIZE_T max, BOOL date, BOOL w)
{
	struct tm_ m;
	NEED(b && max, EINVAL);
	chr_set(b, 0, 0, w);
	if (max < 9) return errno = ERANGE;
	to_local(&m, _time64(NULL));
	int v[3] = { date ? m.mon + 1 : m.hour, date ? m.mday : m.min, date ? m.year % 100 : m.sec };
	for (int i = 0; i < 3; i++) {
		chr_set(b, i * 3, '0' + v[i] / 10, w);
		chr_set(b, i * 3 + 1, '0' + v[i] % 10, w);
		chr_set(b, i * 3 + 2, i == 2 ? 0 : date ? '/' : ':', w);
	}
	return 0;
}
EXPORT int __cdecl _strdate_s(char *b, SIZE_T n) { return now_text(b, n, TRUE, FALSE); }
EXPORT int __cdecl _strtime_s(char *b, SIZE_T n) { return now_text(b, n, FALSE, FALSE); }
EXPORT int __cdecl _wstrdate_s(WCHAR *b, SIZE_T n) { return now_text(b, n, TRUE, TRUE); }
EXPORT int __cdecl _wstrtime_s(WCHAR *b, SIZE_T n) { return now_text(b, n, FALSE, TRUE); }
EXPORT char *__cdecl _strdate(char *b) { now_text(b, 9, TRUE, FALSE); return b; }
EXPORT char *__cdecl _strtime(char *b) { now_text(b, 9, FALSE, FALSE); return b; }
EXPORT WCHAR *__cdecl _wstrdate(WCHAR *b) { now_text(b, 9, TRUE, TRUE); return b; }
EXPORT WCHAR *__cdecl _wstrtime(WCHAR *b) { now_text(b, 9, FALSE, TRUE); return b; }

EXPORT unsigned __cdecl _getsystime(struct tm_ *m)
{
	SYSTEMTIME s;
	GetLocalTime(&s);
	*m = (struct tm_){ s.wSecond, s.wMinute, s.wHour, s.wDay, s.wMonth - 1, s.wYear - 1900, s.wDayOfWeek, 0, -1 };
	make(m, TRUE, LAST);
	return s.wMilliseconds;
}
EXPORT unsigned __cdecl _setsystime(struct tm_ *m, unsigned ms)
{
	SYSTEMTIME s = { m->year + 1900, m->mon + 1, m->wday, m->mday, m->hour, m->min, m->sec, ms };
	return SetLocalTime(&s) ? 0 : GetLastError();
}

/* ---- times of files ------------------------------------------------------------------------------------------------------- */

struct ut64 { time64 a, m; };
struct ut32 { time32 a, m; };
static int touch(HANDLE h, const struct ut64 *t)
{
	time64 now = _time64(NULL);
	FILETIME a = file_of(t ? t->a : now), m = file_of(t ? t->m : now);
	if (SetFileTime(h, NULL, &a, &m)) return 0;
	dos_error(GetLastError());
	return -1;
}
static int touch_name(const WCHAR *name, const struct ut64 *t)
{
	NEED(name, -1);
	HANDLE h = CreateFileW(name, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE) { dos_error(GetLastError()); return -1; }
	int r = touch(h, t);
	CloseHandle(h);
	return r;
}
static int touch_fd(int i, const struct ut64 *t)
{
	struct fd *f = fd_get(i);
	if (!f) return -1;
	int r = touch(f->h, t);
	fd_put(f);
	return r;
}
#define WIDER(t) struct ut64 x = { t ? t->a : 0, t ? t->m : 0 }
EXPORT int __cdecl _wutime64(const WCHAR *n, struct ut64 *t) { return touch_name(n, t); }
EXPORT int __cdecl _wutime32(const WCHAR *n, struct ut32 *t) { WIDER(t); return touch_name(n, t ? &x : NULL); }
EXPORT int __cdecl _utime64(const char *n, struct ut64 *t) { NEED(n, -1); WTMP(w, n); return touch_name(w.s, t); }
EXPORT int __cdecl _utime32(const char *n, struct ut32 *t) { NEED(n, -1); WTMP(w, n); WIDER(t); return touch_name(w.s, t ? &x : NULL); }
EXPORT int __cdecl _futime64(int fd, struct ut64 *t) { return touch_fd(fd, t); }
EXPORT int __cdecl _futime32(int fd, struct ut32 *t) { WIDER(t); return touch_fd(fd, t ? &x : NULL); }

void time_init(void) { LARGE_INTEGER now; QueryPerformanceCounter(&now); g_start = now.QuadPart; }
