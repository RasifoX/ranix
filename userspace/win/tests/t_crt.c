/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * t_crt.c: the C runtime: streams in text mode, buffers, printf and scanf,
 * locales, times, sorting, threads, setjmp, processes. The expected values are
 * those of the documentation. Built as an ordinary mingw program (msvcrt.dll,
 * with the start-up code of mingw) and with _UCRT for ucrtbase.dll.
 */
#define __USE_MINGW_ANSI_STDIO 0
#define _CRT_RAND_S
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <ctype.h>
#include <wchar.h>
#include <time.h>
#include <math.h>
#include <fcntl.h>
#include <io.h>
#include <locale.h>
#include <setjmp.h>
#include <signal.h>
#include <process.h>
#include <direct.h>
#include <sys/stat.h>

_CRTIMP unsigned __cdecl _controlfp(unsigned, unsigned);         /* gcc's float.h hides that of mingw */
#ifndef _MCW_RC
#define _MCW_RC 0x300
#define _RC_DOWN 0x100
#define _RC_UP 0x200
#endif

#ifdef _UCRT
#define EXP2 "e+10"
#else
#define EXP2 "e+010"
#endif

static int bad, done;
#define IS(ok) do { done++; if (!(ok)) { bad++; printf("%s:%d: %s\n", __FILE__, __LINE__, #ok); } } while (0)
#define TEXT_IS(a, b) do { const char *a_ = (a); done++; if (strcmp(a_, b)) { bad++; printf("%s:%d: \"%s\", not \"%s\"\n", __FILE__, __LINE__, a_, b); } } while (0)
static char b[600];
#define PRINTS(want, ...) do { memset(b, 'x', sizeof b); _snprintf(b, sizeof b, __VA_ARGS__); TEXT_IS(b, want); } while (0)

static void formats(void)
{
	WCHAR w[100];
	PRINTS("  42|42   |00042|+42", "%4d|%-5d|%05d|%+d", 42, 42, 42, 42);
	PRINTS("ff FF 0xff 377 0377", "%x %X %#x %o %#o", 255, 255, 255, 255, 255);
	PRINTS("-1 4294967295 18446744073709551615 -9223372036854775808", "%d %u %I64u %I64d", -1, -1, -1ll, 1ll << 63);
	PRINTS("65535 255 1099511627776", "%hu %d %lld", (unsigned short)-1, (unsigned char)-1, 1ll << 40);
	PRINTS("1.500000 1.50 2 1.5 1" EXP2, "%f %.2f %.0f %g %g", 1.5, 1.5, 1.6, 1.5, 1e10);
	PRINTS("ab|   ab|ab   |a", "%s|%5s|%-5s|%.1s", "ab", "ab", "ab", "ab");
	PRINTS("(null) c %", "%s %c %%", (char *)NULL, 'c');
	PRINTS("wide", "%S", L"wide");
	PRINTS("wide", "%ls", L"wide");
	PRINTS("0000000000001234", "%p", (void *)0x1234);
	PRINTS("  -7|-7  |  007", "%*d|%-*d|%5.3d", 4, -7, 4, -7, 7);
	IS(_snprintf(b, 3, "%s", "abc") == 3 && !memcmp(b, "abc", 3));                   /* fits, but not the 0 */
	IS(_snprintf(b, 2, "%s", "abc") == -1);
	IS(_snwprintf(w, 100, L"%s-%hs-%d", L"a", "b", 3) == 5 && !wcscmp(w, L"a-b-3"));
	IS(_scprintf("%d %s", 12345, "xyz") == 9);
	int i = 0, k = 0, n = 0;
	unsigned u;
	double d;
	float f;
	char s[20], t[20], c;
	long long ll;
	IS(sscanf("12 abc 3.5 -7", "%d %19s %lf %d%n", &i, s, &d, &k, &n) == 4 && i == 12 && !strcmp(s, "abc") && d == 3.5 && k == -7 && n == 13);
	IS(sscanf("0x1f 017 99", "%x %o %i", &u, &i, &k) == 3 && u == 31 && i == 15 && k == 99);
	IS(sscanf("key=value;rest", "%[^=]=%[^;]%c", s, t, &c) == 3 && !strcmp(s, "key") && !strcmp(t, "value") && c == ';');
	IS(sscanf("1.25e2x", "%f%c", &f, &c) == 2 && f == 125 && c == 'x');
	IS(sscanf("9000000000", "%I64d", &ll) == 1 && ll == 9000000000ll);
	IS(sscanf("", "%d", &i) == EOF && sscanf("x", "%d", &i) == 0);
	IS(sscanf("12345", "%2d%*1d%d", &i, &k) == 2 && i == 12 && k == 45);
}

static void files(void)
{
	static const char name[] = "t_crt.tmp";
	FILE *f = fopen(name, "w");
	IS(f != NULL);
	if (!f) return;
	IS(fprintf(f, "one\ntwo %d\n", 2) == 10);
	IS(ftell(f) == 12);                                     /* CR LF on the disk */
	fclose(f);
	f = fopen(name, "rb");
	memset(b, 0, sizeof b);
	IS(fread(b, 1, 100, f) == 12 && !strcmp(b, "one\r\ntwo 2\r\n") && feof(f));
	fclose(f);
	f = fopen(name, "r");
	IS(fgets(b, 100, f) && !strcmp(b, "one\n"));
	long at = ftell(f);
	IS(at == 5);
	IS(fgetc(f) == 't' && ungetc('T', f) == 'T' && fgetc(f) == 'T' && fgetc(f) == 'w');
	IS(!fseek(f, at, SEEK_SET) && fgets(b, 100, f) && !strcmp(b, "two 2\n") && !fgets(b, 100, f) && feof(f));
	IS(!fseek(f, -3, SEEK_END) && fgetc(f) == '2');
	rewind(f);
	IS(fgetc(f) == 'o');
	fclose(f);
	f = fopen(name, "a+");
	IS(fputs("three\n", f) >= 0 && !fseek(f, 0, SEEK_SET) && fgets(b, 100, f) && !strcmp(b, "one\n"));
	IS(!fseek(f, 0, SEEK_CUR) && fputs("four\n", f) >= 0);
	fclose(f);
	f = fopen(name, "rb");
	memset(b, 0, sizeof b);
	fread(b, 1, 100, f);
	TEXT_IS(b, "one\r\ntwo 2\r\nthree\r\nfour\r\n");
	fclose(f);
	f = fopen(name, "wb");                                  /* a control-Z ends a text file */
	fwrite("ab\x1a" "cd", 1, 5, f);
	fclose(f);
	f = fopen(name, "r");
	IS(fgetc(f) == 'a' && fgetc(f) == 'b' && fgetc(f) == EOF && feof(f));
	fclose(f);
	f = fopen(name, "w+b");                                 /* larger than the buffer, with seeks in it */
	for (int i = 0; i < 20000; i++) fwrite(&i, 4, 1, f);
	int ok = 1, v = -1;
	for (int i = 0; i < 20000; i += 777) { fseek(f, i * 4L, SEEK_SET); ok &= fread(&v, 4, 1, f) == 1 && v == i; }
	IS(ok);
	IS(!fseek(f, 40, SEEK_SET) && fwrite("WXYZ", 1, 4, f) == 4 && !fseek(f, 0, SEEK_CUR) && fread(&v, 4, 1, f) == 1 && v == 11);
	fclose(f);
	struct _stat64 st;
	IS(!_stat64(name, &st) && st.st_size == 80000 && (st.st_mode & S_IFMT) == S_IFREG && llabs(st.st_mtime - _time64(NULL)) < 100);
	int fd = _open(name, _O_RDONLY | _O_BINARY);
	IS(fd > 2 && _lseeki64(fd, 40, SEEK_SET) == 40 && _read(fd, b, 4) == 4 && !memcmp(b, "WXYZ", 4) && _filelengthi64(fd) == 80000 && !_close(fd));
	fd = _open(name, _O_RDWR | _O_CREAT | _O_TRUNC | _O_TEXT, _S_IREAD | _S_IWRITE);
	IS(_write(fd, "a\nb\n", 4) == 4 && _lseek(fd, 0, SEEK_SET) == 0 && _read(fd, b, 100) == 4 && !memcmp(b, "a\nb\n", 4) && _tell(fd) == 6);
	_close(fd);
	f = _wfopen(L"t_crt.tmp", L"w, ccs=UTF-8");
	IS(f && fputws(L"\x011f\x0131\x015f\n", f) >= 0);
	fclose(f);
	f = fopen(name, "rb");
	memset(b, 0, sizeof b);
	fread(b, 1, 100, f);
	IS(!memcmp(b, "\xef\xbb\xbf\xc4\x9f\xc4\xb1\xc5\x9f\r\n", 12));
	fclose(f);
	IS(!remove(name) && fopen(name, "r") == NULL && errno == ENOENT);
	IS(_mkdir("t_crt.dir") == 0 && _mkdir("t_crt.dir") == -1 && errno == EEXIST);
	IS(!_stat64("t_crt.dir", &st) && (st.st_mode & S_IFMT) == S_IFDIR);
	IS(!_rmdir("t_crt.dir") && _access("t_crt.dir", 0) == -1);
	char dr[4], di[260], fn[260], ex[260];
	_splitpath("C:\\one\\two.three.txt", dr, di, fn, ex);
	IS(!strcmp(dr, "C:") && !strcmp(di, "\\one\\") && !strcmp(fn, "two.three") && !strcmp(ex, ".txt"));
	_makepath(b, "d", "x/y", "name", "ext");
	TEXT_IS(b, "d:x/y\\name.ext");
	TEXT_IS(_fullpath(b, "C:\\a\\..\\b\\.\\c", sizeof b), "C:\\b\\c");
}

static int by_int(const void *a, const void *c) { return (*(int *)a > *(int *)c) - (*(int *)a < *(int *)c); }
static void sorting(void)
{
	static int v[5000];
	for (int kind = 0; kind < 5; kind++) {
		srand(1);
		for (int i = 0; i < 5000; i++) v[i] = kind == 0 ? rand() : kind == 1 ? i : kind == 2 ? 5000 - i : kind == 3 ? i % 3 : (i * 7919) % 5000;
		qsort(v, 5000, sizeof *v, by_int);
		int ok = 1;
		for (int i = 1; i < 5000; i++) ok &= v[i - 1] <= v[i];
		IS(ok);
	}
	int key = 1234;
	int *p = bsearch(&key, v, 5000, sizeof *v, by_int);
	IS(p && *p == 1234);
	key = 6000;
	IS(!bsearch(&key, v, 5000, sizeof *v, by_int));
	srand(1);
	IS(rand() == 41 && rand() == 18467 && rand() == 6334 && rand() == 26500);        /* every Visual C++ program */
}

static void strings(void)
{
	char s[40] = "a,b;;c", *e;
	IS(!strcmp(strtok(s, ",;"), "a") && !strcmp(strtok(NULL, ",;"), "b") && !strcmp(strtok(NULL, ",;"), "c") && !strtok(NULL, ",;"));
	IS(!_stricmp("HeLLo", "hEllO") && _stricmp("a", "B") < 0 && !_strnicmp("abcX", "ABCy", 3) && !_wcsicmp(L"ABC", L"abc"));
	strcpy(s, "Mixed Case");
	TEXT_IS(_strupr(s), "MIXED CASE");
	TEXT_IS(_strlwr(s), "mixed case");
	TEXT_IS(_strrev(s), "esac dexim");
	TEXT_IS(_itoa(-255, s, 16), "ffffff01");
	TEXT_IS(_itoa(-255, s, 10), "-255");
	IS(strtol("  -0x1Fz", &e, 0) == -31 && *e == 'z' && strtoul("4294967296", NULL, 10) == 0xffffffff && errno == ERANGE);
	IS(strspn("aabbc", "ab") == 4 && strcspn("aabbc", "c") == 4 && !strcmp(strpbrk("hello", "lo"), "llo") && !strcmp(strstr("hello", "ll"), "llo") && *strrchr("hello", 'l') == 'l');
	IS(isalpha('a') && !isalpha('1') && isxdigit('F') && ispunct('!') && isspace('\t') && iscntrl('\n') && toupper('q') == 'Q' && isprint(' ') && !isgraph(' '));
	IS(!strcmp(setlocale(LC_ALL, NULL), "C") && *localeconv()->decimal_point == '.' && !*localeconv()->thousands_sep);
	IS(iswalpha(0x0131) && towupper(L'\x00e4') == 0x00e4);        /* the C locale changes only a to z */
	if (setlocale(LC_ALL, "German_Germany.1252")) {
		IS(*localeconv()->decimal_point == ',' && isalpha((unsigned char)'\xe4') && toupper((unsigned char)'\xe4') == 0xc4);
		PRINTS("1,50", "%.2f", 1.5);
		IS(atof("2,5") == 2.5 && strcoll("\xe4", "b") < 0);
		WCHAR w[4];
		IS(mbstowcs(w, "\xe4x", 4) == 2 && w[0] == 0xe4 && wcstombs(s, L"\x20ac", 4) == 1 && s[0] == '\x80');
		setlocale(LC_ALL, "C");
	} else IS(!"German_Germany.1252");
	IS(!_putenv("T_CRT=one") && !strcmp(getenv("T_CRT"), "one") && !_putenv("T_CRT=") && !getenv("T_CRT"));
	IS(getenv("Path") && !strcmp(getenv("PATH"), getenv("Path")));
	TEXT_IS(strerror(ENOENT), "No such file or directory");
	int *ap = realloc(malloc(10), 100000);
	IS(ap && _msize(ap) == 100000 && !((size_t)ap & 15));
	free(ap);
	ap = _aligned_malloc(100, 256);
	IS(!((size_t)ap & 255));
	_aligned_free(ap);
}

static void times(void)
{
	__time64_t t = 1798000000;                              /* 23 December 2026, 08:26:40 UTC, a Wednesday */
	struct tm m = *_gmtime64(&t), l = *_localtime64(&t);
	IS(m.tm_year == 126 && m.tm_mon == 11 && m.tm_mday == 23 && m.tm_hour == 4 && m.tm_min == 26 && m.tm_sec == 40 && m.tm_wday == 3 && m.tm_yday == 356);
	IS(_mkgmtime64(&m) == t && _mktime64(&l) == t);
	strftime(b, sizeof b, "%Y-%m-%d %H:%M:%S %a %A %b %B %j %U %W %w %p %I %y %%", &m);
	TEXT_IS(b, "2026-12-23 04:26:40 Wed Wednesday Dec December 357 51 51 3 AM 04 26 %");
	TEXT_IS(asctime(&m), "Wed Dec 23 04:26:40 2026\n");
	struct tm n = { .tm_year = 126, .tm_mon = 13, .tm_mday = 32 };          /* 32 February 2027 = 4 March */
	_mkgmtime64(&n);
	IS(n.tm_year == 127 && n.tm_mon == 2 && n.tm_mday == 4);
	clock_t c = clock();
	Sleep(30);
	IS(clock() - c >= 25 && clock() - c < 2000);
}

static jmp_buf jb;
static __declspec(noinline) void leap(int n) { volatile char pad[200]; pad[0] = n; if (n) leap(n - 1); else longjmp(jb, 7); pad[1] = pad[0]; }
static volatile int caught;
static void on_abrt(int s) { caught = s; longjmp(jb, 1); }
static void on_segv(int s) { caught = s; signal(SIGSEGV, SIG_DFL); longjmp(jb, 2); }
static unsigned __stdcall work(void *p) { errno = 5; for (int i = 0; i < 1000; i++) InterlockedIncrement(p); srand(1); if (rand() == 41) _endthreadex(3); return 0; }
static void control(void)
{
	volatile int n = 0;
	int r = setjmp(jb);
	n++;
	if (!r) leap(20);
	IS(r == 7 && n == 2);
	signal(SIGABRT, on_abrt);
	if (!(r = setjmp(jb))) raise(SIGABRT);
	IS(r == 1 && caught == SIGABRT);
	signal(SIGSEGV, on_segv);
	if (!(r = setjmp(jb))) *(volatile int *)16 = 1;
	IS(r == 2 && caught == SIGSEGV);
	LONG sum = 0;
	HANDLE h[8];
	DWORD code;
	errno = 77;
	for (int i = 0; i < 8; i++) h[i] = (HANDLE)_beginthreadex(NULL, 0, work, &sum, 0, NULL);
	IS(WaitForMultipleObjects(8, h, TRUE, 20000) == WAIT_OBJECT_0 && sum == 8000 && errno == 77);
	IS(GetExitCodeThread(h[3], &code) && code == 3);
	for (int i = 0; i < 8; i++) CloseHandle(h[i]);
}

static void numbers(void)
{
	int e;
	double w;
	IS(sqrt(2) == 1.4142135623730951 && pow(2, 0.5) == 1.4142135623730951 && exp(1) == 2.718281828459045 && log(10) == 2.302585092994046);
	IS(fabs(sin(1e22) + 0.8522008497671888) < 1e-15 && atan2(-1, -1) == -2.356194490192345);
	IS(fmod(5.5, -2) == 1.5 && fmod(1e300, 3) == fmod(fmod(1e300, 3), 3) && floor(-1.5) == -2 && ceil(-1.5) == -1 && modf(-3.25, &w) == -0.25 && w == -3);
	IS(frexp(48, &e) == 0.75 && e == 6 && ldexp(0.75, 6) == 48);
	errno = 0;
	w = sqrt(-1);
	IS(w != w && errno == EDOM);
#ifdef _UCRT                                            /* mingw links its own pow into programs for msvcrt */
	errno = 0;
	w = pow(10, 400);
	IS(w > 1e308 && errno == ERANGE);
#endif
	unsigned old = _controlfp(0, 0);
	_controlfp(_RC_DOWN, _MCW_RC);
	volatile double one = 1, three = 3;
	double down = one / three;
	_controlfp(_RC_UP, _MCW_RC);
	double up = one / three;
	_controlfp(old, _MCW_RC);
	IS(up > down && one / three == 1.0 / 3);
}

static void at_end(void) { printf("%s: %d checks, %d wrong\n", sizeof(b) ? "t_crt" : "", done, bad); fflush(stdout); }

#ifdef _UCRT                                            /* no start-up code of the toolchain here */
#define main real_main
#define atexit _crt_atexit
_CRTIMP int __cdecl _crt_atexit(void (__cdecl *)(void));
#endif
int main(int argc, char **argv)
{
	if (argc > 1) {                                         /* as a child */
		if (!strcmp(argv[1], "args")) { for (int i = 2; i < argc; i++) printf("[%s]", argv[i]); return 5; }
		int c;
		while ((c = getchar()) != EOF) putchar(toupper(c));
		return 9;
	}
	atexit(at_end);
	formats();
	files();
	sorting();
	strings();
	times();
	control();
	numbers();
	exit(bad != 0);
}

#ifdef _UCRT
_CRTIMP int __cdecl _configure_narrow_argv(int);
_CRTIMP int *__cdecl __p___argc(void);
_CRTIMP char ***__cdecl __p___argv(void);
_CRTIMP int __cdecl _seh_filter_exe(unsigned long, struct _EXCEPTION_POINTERS *);

/* the start-up code of Visual C++ turns exceptions into signals with this filter around main */
static LONG WINAPI filter(EXCEPTION_POINTERS *e) { return _seh_filter_exe(e->ExceptionRecord->ExceptionCode, e); }

void start(void)
{
	SetUnhandledExceptionFilter(filter);
	_configure_narrow_argv(2);
	exit(main(*__p___argc(), *__p___argv()));
}
#endif
