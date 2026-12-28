// SPDX-License-Identifier: EUPL-1.2
// t_eh.cpp: C++ exceptions, type information and structured exceptions as
// programs of Visual C++ have them. clang makes the tables; built for both
// runtimes, with and without optimization, and compared with t_eh.txt. The
// first part is plain C++: compiled for Linux the same file prints the same,
// but for three places. A catch by value copies the exception object before the
// stack is unwound, as Microsoft documents it (c5 before -4, c6 before -5), and
// an exception that ends in terminate() unwinds nothing (no -2).
#ifdef _WIN32
typedef decltype(sizeof 0) size_t;
typedef unsigned long DWORD;
typedef __builtin_va_list va_list;
extern "C" {
__declspec(dllimport) void *__acrt_iob_func(unsigned);
__declspec(dllimport) void *__iob_func(void);
__declspec(dllimport) int __stdio_common_vsprintf(unsigned long long, char *, size_t, const char *, void *, va_list);
__declspec(dllimport) int _vsnprintf(char *, size_t, const char *, va_list);
__declspec(dllimport) int puts(const char *);
__declspec(dllimport) int fflush(void *);
__declspec(dllimport) int strcmp(const char *, const char *);
__declspec(dllimport) char *strchr(const char *, int);
[[noreturn]] __declspec(dllimport) void exit(int);
__declspec(dllimport) void *malloc(size_t);
__declspec(dllimport) void free(void *);
__declspec(dllimport) void qsort(void *, size_t, size_t, int (*)(const void *, const void *));
__declspec(dllimport) void *__stdcall CreateThread(void *, size_t, DWORD (__stdcall *)(void *), void *, DWORD, DWORD *);
__declspec(dllimport) DWORD __stdcall WaitForSingleObject(void *, DWORD);
__declspec(dllimport) int __stdcall CloseHandle(void *);
__declspec(dllimport) void __stdcall RaiseException(DWORD, DWORD, DWORD, const size_t *);
__declspec(dllimport) bool __uncaught_exception(void);
#ifndef MSVCRT
__declspec(dllimport) void (*set_terminate(void (*)()))();
#endif
int _fltused = 1;
[[noreturn]] void __std_terminate();
}
#ifndef MSVCRT
extern "C"
#endif
[[noreturn]] __declspec(dllimport) void terminate();
extern "C" void __std_terminate() { terminate(); }
#ifdef MSVCRT
__declspec(dllimport) void (*set_terminate(void (*)()))();
extern "C" int atexit(void (*)()) { return 0; }
#endif
// what the static part of the runtime gives a program
class type_info {
public:
	const void *table;
	bool operator==(const type_info &o) const { return !strcmp(text, o.text); }
	const char *raw() const { return text; }
	void *spare; char text[1];
};
#ifdef _WIN64
#define C_NAME ""
#define SETJMP _setjmpex
#else                                                           // C names have an underscore in front of them
#define C_NAME "_"
#define SETJMP _setjmp
__asm__(".globl __tls_array\n__tls_array = 0x2C");              // offset in the TEB, from the static part of the runtime
#endif
extern "C" const void *const type_info_table[2] = { nullptr, nullptr };
#pragma comment(linker, "/alternatename:??_7type_info@@6B@=" C_NAME "type_info_table")
#pragma comment(linker, "/include:" C_NAME "type_info_table")
namespace std {
	class exception { public: virtual ~exception() {} virtual const char *what() const { return s ? s : "?"; } const char *s = nullptr; bool own = false; };
	class bad_cast : public exception {};
	class bad_typeid : public exception {};
	typedef decltype(nullptr) nullptr_t;
}
#ifdef MSVCRT                                                   // the old runtime has them outside of std
class exception { public: virtual ~exception() {} virtual const char *what() const { return s ? s : "?"; } const char *s = nullptr; bool own = false; };
class bad_cast : public exception {};
class bad_typeid : public exception {};
#define RT
#else
#define RT std
#endif
void *operator new(size_t n) { return malloc(n); }
void *operator new[](size_t n) { return malloc(n); }
void operator delete(void *p) noexcept { free(p); }
void operator delete[](void *p) noexcept { free(p); }
void operator delete(void *p, size_t) noexcept { free(p); }
void operator delete[](void *p, size_t) noexcept { free(p); }
static int uncaught() { return __uncaught_exception(); }
#define CDECL __cdecl
#else
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <typeinfo>
#include <pthread.h>
#define RT std
#define CDECL
using std::set_terminate;
using std::type_info;
static int uncaught() { return std::uncaught_exceptions() != 0; }
#endif

static char trace[8000];
static int at;
static void put(const char *f, ...)
{
	va_list ap;
	__builtin_va_start(ap, f);
#if defined _WIN32 && !defined MSVCRT
	int n = __stdio_common_vsprintf(0, trace + at, sizeof trace - at, f, nullptr, ap);
#elif defined _WIN32
	int n = _vsnprintf(trace + at, sizeof trace - at, f, ap);
#else
	int n = vsnprintf(trace + at, sizeof trace - at, f, ap);
#endif
	__builtin_va_end(ap);
	if (n > 0) at += n;
}
static void line(const char *name)
{
	static char all[sizeof trace + 100];
	int n = 0;
	for (const char *s = name; *s; s++) all[n++] = *s;
	all[n++] = ':'; all[n++] = ' ';
	for (int i = 0; i < at; i++) all[n++] = trace[i];
	all[n] = 0;
	puts(all);
	fflush(nullptr);
	at = 0; trace[0] = 0;
}
#define APART __attribute__((noinline))

struct T {
	int v;
	T(int v) : v(v) { put("+%d ", v); }
	T(const T &o) : v(o.v) { put("c%d ", v); }
	~T() { put("-%d ", v); }
};
struct Base { int b = 1; virtual ~Base() {} virtual int id() const { return 100 + b; } };
struct Other { int o = 2; virtual ~Other() {} virtual int od() const { return 200 + o; } };
struct Derived : Base, Other { int d = 3; int id() const override { return 300 + d; } };
struct Left : virtual Base { int l = 4; };
struct Right : virtual Base { int r = 5; };
struct Diamond : Left, Right { int m = 6; int id() const override { return 600 + m; } };
struct Hidden : private Base { int h = 7; virtual int hid() { return h; } };
struct Twice1 : Base { }; struct Twice2 : Base { };
struct Twice : Twice1, Twice2 { int t = 8; };
struct Empty {};

static volatile int zero;

// ---- values, order of destruction

APART static void throw_int(int n) { T t(n); if (!zero) throw n; }
static void values()
{
	try { throw_int(1); } catch (int e) { put("int %d ", e); }
	try { throw_int(2); } catch (const int &e) { put("ref %d ", e); }
	try { throw_int(3); } catch (...) { put("any "); }
	try { throw_int(4); } catch (long e) { put("wrong "); } catch (unsigned) { put("wrong "); } catch (int &e) { e++; put("third %d ", e); }
	try { throw 2.5; } catch (float) { put("wrong "); } catch (double d) { put("%.2f ", d); }
	try { throw 'x'; } catch (int) { put("wrong "); } catch (char c) { put("%c ", c); }
	try { throw Empty(); } catch (Empty) { put("empty "); }
	try { throw 123456789012345ll; } catch (long long l) { put("%lld ", l); }
	line("values");
}
static void objects()
{
	try { T a(1); { T b(2); throw T(3); } } catch (T &e) { put("ref %d ", e.v); }
	put("| ");
	try { T a(4); throw T(5); } catch (T e) { put("value %d ", e.v); }
	put("| ");
	try { T a(6); throw a; } catch (const T &e) { put("copy %d ", e.v); }
	put("| ");
	try { throw T(7); } catch (...) { put("any "); }
	put("| ");
	{ T outside(8); try { T inside(9); throw 1; } catch (int) { T here(10); put("here "); } put("after "); }
	line("objects");
}
APART static int deep(int n) { T t(n); if (n == 0) throw T(100); int r = deep(n - 1); put("never "); return r + 1; }
static void frames()
{
	try { deep(12); } catch (T &e) { put("top %d ", e.v); }
	line("frames");
}
APART static void throw_text() { throw "text"; }
static void loops()
{
	int sum = 0;
	for (int i = 0; i < 12; i++) {
		try {
			T t(i);
			if (i % 4 == 1) throw i;
			if (i % 4 == 2) throw_text();
			if (i % 4 == 3) continue;
			sum += 1;
		} catch (int e) { sum += 10 * e; if (e > 8) break; continue; }
		catch (const char *s) { sum += 1000; put("%s ", s); }
		sum += 100000;
	}
	put("sum %d", sum);
	line("loops");
}

// ---- which catch takes which type

template <class X, class C> APART static void convert(const char *name)
{
	try { throw X(); }
	catch (C &e) { put("%s:yes ", name); }
	catch (...) { put("%s:no ", name); }
}
static void conversions()
{
	try { throw Derived(); } catch (Other &e) { put("%d %d ", e.od(), e.o); }
	try { throw Derived(); } catch (Base e) { put("%d ", e.id()); }
	try { throw Derived(); } catch (const Base &e) { put("%d ", e.id()); }
	try { throw Diamond(); } catch (Base &e) { put("%d %d ", e.id(), e.b); }
	try { throw Diamond(); } catch (Right e) { put("%d %d %d ", e.id(), e.b, e.r); }
	Derived d; Diamond m; const Derived cd;
	try { throw &d; } catch (Diamond *) { put("wrong "); } catch (Other *e) { put("%d %d ", e->od(), e == static_cast<Other *>(&d)); }
	try { throw &m; } catch (Base *e) { put("%d %d ", e->id(), e == static_cast<Base *>(&m)); }
	try { throw &cd; } catch (Derived *) { put("wrong "); } catch (const Derived *e) { put("const %d ", e->d); }
	try { throw &d; } catch (const void *p) { put("void %d ", p == &d); }
	try { throw static_cast<Derived *>(nullptr); } catch (Other *e) { put("null %d ", e == nullptr); }
	try { throw nullptr; } catch (std::nullptr_t) { put("nullptr "); } catch (...) { put("other "); }
	convert<Twice, Base>("ambiguous"); convert<Twice, Twice2>("one");
	convert<Hidden, Base>("private"); convert<int, const int>("const"); convert<Derived, Diamond>("sibling");
	int (*fn)(const char *) = puts;
	try { throw fn; } catch (int (*f)(const char *)) { put("function %d ", f == fn); }
	line("conversions");
}

// ---- throwing inside catch blocks

static void again()
{
	try {
		try { throw T(1); } catch (T &e) { e.v = 2; put("inner "); throw; }
	} catch (T &e) { put("outer %d ", e.v); }
	put("| ");
	try {
		try { throw T(3); } catch (T &e) { T t(4); throw T(e.v + 2); }
	} catch (T &e) { put("new %d ", e.v); }
	put("| ");
	try {
		try { throw T(6); } catch (T e) { e.v = 7; throw; }
	} catch (T &e) { put("unchanged %d ", e.v); }
	line("again");
}
APART static void current() { throw; }
APART static int classify()
{
	try { current(); } catch (int e) { return e; } catch (T &e) { return e.v * 10; } catch (...) { return -1; }
	return 0;
}
static void inside()
{
	try { throw T(1); } catch (T &a) {
		try { throw T(2); } catch (T &b) {
			try { throw T(3); } catch (int) { put("wrong "); } catch (T &c) { put("%d%d%d ", a.v, b.v, c.v); }
			put("%d%d ", a.v, b.v);
		}
		put("%d ", a.v);
	}
	put("| ");
	try { throw 5; } catch (...) { put("%d ", classify()); }
	try { throw T(6); } catch (...) { put("%d ", classify()); put("%d ", classify()); }
	try { throw 1.0; } catch (...) { put("%d ", classify()); }
	put("| ");
	try {
		try { throw T(7); } catch (T &a) {
			try { throw T(8); } catch (T &b) { try { throw 9; } catch (int) { current(); } }
			put("never ");
		}
	} catch (int e) { put("int %d ", e); } catch (T &e) { put("T %d ", e.v); }
	put("| ");
	int n = 0;
	for (int i = 0; i < 5; i++) try {
		try { throw i; } catch (int e) { if (e & 1) throw e * 2; n += e; }
	} catch (int e) { n += 100 * e; }
	put("%d ", n);
	line("inside");
}
APART static void chain(int n)
{
	T t(n);
	try { if (n == 0) throw T(50); chain(n - 1); } catch (T &e) { e.v++; put("[%d] ", e.v); throw; }
}
static void rethrown() { try { chain(5); } catch (T &e) { put("end %d ", e.v); } line("rethrown"); }

// ---- destructors that use exceptions themselves

struct Careful { int n; Careful(int n) : n(n) {} ~Careful() { put("u%d ", uncaught()); try { T t(n); throw n; } catch (int e) { put("own %d ", e); } } };
static void destructors()
{
	{ Careful c(1); }
	put("| ");
	try { Careful a(2); Careful b(3); throw T(4); } catch (T &e) { put("got %d u%d ", e.v, uncaught()); }
	put("| ");
	try { try { Careful a(5); throw T(6); } catch (int) { put("wrong "); } } catch (T e) { put("got %d ", e.v); }
	line("destructors");
}

// ---- constructors that fail

struct Member { T a, b; Member(int n) try : a(n), b(n + 1) { if (n > 10) throw T(n + 2); put("built "); } catch (T &e) { put("failed %d ", e.v); } };
static int left;
struct Item { int n; Item() : n(left) { if (left-- == 0) throw 77; put("i%d ", n); } ~Item() { put("d%d ", n); } };
struct Holder { T first{31}; Item items[3]; T last{32}; };
static void constructors()
{
	{ Member m(1); }
	put("| ");
	try { Member m(11); put("wrong "); } catch (T &e) { put("came %d ", e.v); }
	put("| ");
	left = 3; try { Item a[5]; put("wrong "); } catch (int e) { put("%d ", e); }
	put("| ");
	left = 2; try { Item *a = new Item[4]; put("wrong %p", a); } catch (int e) { put("%d ", e); }
	put("| ");
	left = 1; try { Holder h; } catch (int e) { put("%d ", e); }
	put("| ");
	left = 5; { Holder h; put("whole "); }
	line("constructors");
}

// ---- leaving catch blocks and try blocks in every way; values across them

APART static int leave(int how)
{
	T t(how);
	volatile int seen = 0;
	int r = 1000;
	for (int i = 0; i < 4; i++) {
		r += 1;
		try {
			T u(60 + i);
			seen = seen + 1;
			if (i == how % 4) throw how;
			if (how == 9 && i == 2) return r;
		} catch (int e) {
			T w(70 + i);
			r += 100 * e;
			if (how == 1) return r + seen;
			if (how == 2) break;
			if (how == 3) goto out;
			if (how == 4) throw T(r);
			if (how == 5) { try { throw 'c'; } catch (char) { return r + 50000; } }
		}
		r += 10;
	}
	r += 1000000;
out:
	return r + seen;
}
static void leaving()
{
	for (int how = 0; how < 10; how++) {
		try { put("= %d ", leave(how)); } catch (T &e) { put("T%d ", e.v); }
		put("| ");
	}
	line("leaving");
}
template <int N> struct alignas(N) Wide { char c[N]; Wide(int v) { for (int i = 0; i < N; i++) c[i] = char(v + i); put("w%d ", int(reinterpret_cast<size_t>(this) % N)); } ~Wide() { put("W%d ", c[N - 1]); } };
APART static void use(void *p, int n) { char *c = static_cast<char *>(p); for (int i = 0; i < n; i++) c[i] = char(i); if (n > 2000) throw n; }
APART static int stack(int n)
{
	Wide<64> w(3);
	double x = n * 1.5, y = n * 2.5, z = n * 3.5;           // in callee-saved xmm registers across the calls
	int r = 0;
	try {
		void *p = __builtin_alloca(n);
		Wide<32> v(5);
		use(p, n);
		r = static_cast<char *>(p)[n - 1];
	} catch (int e) { r = e; put("%.1f ", x + y); }
	put("%.1f ", x + y + z);
	return r + w.c[1];
}
static void stacks()
{
	put("%d ", stack(100)); put("| "); put("%d ", stack(5000)); put("| "); put("%d ", stack(70000));
	line("stacks");
}

// ---- through functions of C

static int CDECL compare(const void *a, const void *b)
{
	T t(0);
	int x = *static_cast<const int *>(a), y = *static_cast<const int *>(b);
	if (x == 13 || y == 13) throw T(x + y);
	return x - y;
}
static void through_c()
{
	int v[2] = { 13, 4 };
	try { qsort(v, 2, sizeof *v, compare); } catch (T &e) { put("%d ", e.v); }
	line("through C");
}

// ---- type information

APART static Base *hide(Base *p) { return zero ? nullptr : p; }
APART static Other *hide(Other *p) { return zero ? nullptr : p; }
static void types()
{
	Derived d; Diamond m; Twice t; Base b;
	Base *pd = hide(static_cast<Base *>(&d)), *pm = hide(static_cast<Base *>(&m)), *pb = hide(&b);
	Other *po = hide(static_cast<Other *>(&d));
	put("%d %d %d ", typeid(*pd) == typeid(Derived), typeid(*pm) == typeid(Diamond), typeid(*pb) == typeid(Derived));
	put("%d %d ", typeid(int) == typeid(const int), typeid(int) == typeid(unsigned));
	put("| %d %d %d ", dynamic_cast<Derived *>(pd) == &d, dynamic_cast<Derived *>(pb) == nullptr, dynamic_cast<Derived *>(po) == &d);
	put("%d %d ", dynamic_cast<Base *>(po) == static_cast<Base *>(&d), dynamic_cast<Diamond *>(po) == nullptr);
	put("%d %d %d ", dynamic_cast<Diamond *>(pm) == &m, dynamic_cast<Left *>(pm) == static_cast<Left *>(&m), dynamic_cast<Right *>(static_cast<Left *>(&m)) == static_cast<Right *>(&m));
	put("%d %d ", dynamic_cast<void *>(po) == &d, dynamic_cast<void *>(pm) == &m);
	Twice1 *t1 = &t;
	put("%d %d ", dynamic_cast<Twice2 *>(t1) == static_cast<Twice2 *>(&t), dynamic_cast<Twice *>(hide(static_cast<Base *>(t1))) == nullptr);
	put("| ");
	try { put("%d ", dynamic_cast<Derived &>(*pb).d); } catch (RT::bad_cast &) { put("bad_cast "); }
	try { put("%d ", dynamic_cast<Derived &>(*pb).d); } catch (RT::exception &) { put("exception "); }
	zero = 1;
	try { put("%d ", typeid(*hide(&b)) == typeid(Base)); } catch (RT::bad_typeid &) { put("bad_typeid "); }
	put("%d ", dynamic_cast<Derived *>(hide(&b)) == nullptr);
	zero = 0;
	line("types");
}

// ---- many threads at once

static APART int storm(int seed, int depth) { if (depth) { try { return storm(seed, depth - 1) + 1; } catch (long) { return -1; } } if (seed % 3 == 0) throw seed; if (seed % 3 == 1) throw Derived(); throw static_cast<short>(seed); }
#ifdef _WIN32
static DWORD __stdcall worker(void *arg)
#else
static void *worker(void *arg)
#endif
{
	int *out = static_cast<int *>(arg), n = 0;
	for (int i = 0; i < 3000; i++) {
		try { storm(i, i % 7); } catch (int e) { n += e == i; } catch (Other &e) { n += e.o == 2; } catch (short e) { n += e == i; }
	}
	*out = n;
	return 0;
}
static void threads()
{
	enum { N = 8 };
	int good[N] = { 0 }, sum = 0;
#ifdef _WIN32
	void *t[N];
	for (int i = 0; i < N; i++) t[i] = CreateThread(nullptr, 0, worker, &good[i], 0, nullptr);
	for (int i = 0; i < N; i++) { WaitForSingleObject(t[i], 0xFFFFFFFF); CloseHandle(t[i]); }
#else
	pthread_t t[N];
	for (int i = 0; i < N; i++) pthread_create(&t[i], nullptr, worker, &good[i]);
	for (int i = 0; i < N; i++) pthread_join(t[i], nullptr);
#endif
	for (int i = 0; i < N; i++) sum += good[i];
	put("%d", sum);
	line("threads");
}

// ---- an exception that must not get out ends the program

APART static void promised() noexcept { T t(1); throw_int(2); }
[[noreturn]] static void CDECL ended() { put("terminate"); line("noexcept"); exit(0); }

// ---- structured exceptions: only here, expected values written down

#ifdef _WIN32
static int wrong;
static void want(const char *name, const char *text)
{
	trace[at] = 0;
	if (strcmp(trace, text)) { wrong++; put(" -- not \"%s\"", text); line(name); }
	at = 0; trace[0] = 0;
}
struct record { DWORD code, flags; record *next; void *address; DWORD n; size_t info[15]; };
struct pointers { record *r; void *context; };
// through pointers, or the optimizer sees that they throw nothing
APART static int touch_it(int *p) { return *const_cast<volatile int *>(p); }
APART static int divide_it(int a, int b) { return a / b; }
static int (*volatile touch)(int *) = touch_it;
static int (*volatile divide)(int, int) = divide_it;
static int filter(DWORD code, pointers *p, int answer) { put("filter %x %d ", code, int(p->r->n)); return answer; }
APART static int guarded(int kind)
{
	int r = 0;
	__try {
		put("try ");
		if (kind == 0) r = touch(nullptr);
		if (kind == 1) r = divide(zero + 7, zero);
		if (kind == 2) RaiseException(0xE0001234, 0, 0, nullptr);
		if (kind == 3) { size_t a[2] = { 7, 8 }; RaiseException(0x1234, 0, 2, a); put("on "); }
		r += 1;
	} __except (filter(__exception_code(), static_cast<pointers *>(__exception_info()), kind == 3 ? -1 : 1)) { put("handler %x ", __exception_code()); r = 100 + kind; }
	return r;
}
APART static void ordered(int kind)
{
	__try {
		__try {
			__try { put("a "); if (kind) touch(nullptr); put("b "); } __finally { put("f1:%d ", __abnormal_termination()); }
			put("c ");
		} __finally { put("f2:%d ", __abnormal_termination()); }
	} __except (put("x "), 1) { put("h "); }
}
APART static int cxx_in_seh() { __try { throw_int(3); } __except (__exception_code() == 0xE06D7363) { put("seen "); return 1; } return 0; }
APART static void seh_in_cxx() { try { T t(4); guarded(0); touch(nullptr); } catch (...) { put("wrong "); } }
APART static int around() { __try { seh_in_cxx(); } __except (1) { put("around "); return 1; } return 0; }
APART static int leaves() { __try { __try { return 5; } __finally { put("f "); } } __except (1) { put("wrong "); } return 6; }
extern "C" {
struct alignas(16) jump_part { size_t v[2]; };
typedef jump_part jump_buffer[16];
int SETJMP(jump_buffer) __attribute__((returns_twice));
[[noreturn]] __declspec(dllimport) void longjmp(jump_buffer, int);
}
#if defined _WIN64 && !defined MSVCRT
#pragma comment(linker, "/alternatename:_setjmpex=__intrinsic_setjmpex")
#endif
static jump_buffer jump;
APART static void jumps(int n) { T t(n); if (n == 0) longjmp(jump, 5); jumps(n - 1); }
APART static int jumped() { int r = SETJMP(jump); if (r == 0) jumps(2); return r; }
static __declspec(thread) int own = 41;
static __declspec(thread) char own_text[8] = "tls";
static DWORD __stdcall tls_worker(void *p) { int ok = own == 41 && !strcmp(own_text, "tls"); own += static_cast<int *>(p)[1]; own_text[0] = 'x'; *static_cast<int *>(p) = ok ? own : -1; return 0; }
extern "C" {                                                    // the TLS directory comes from the static part of the runtime
unsigned long _tls_index;
#pragma section(".tls", long, read, write)
#pragma section(".tls$ZZZ", long, read, write)
#pragma section(".CRT$XLA", long, read)
#pragma section(".CRT$XLZ", long, read)
#pragma section(".rdata$T", long, read)
__declspec(allocate(".tls")) char _tls_start = 0;
__declspec(allocate(".tls$ZZZ")) char _tls_end = 0;
typedef void (__stdcall *tls_callback)(void *, DWORD, void *);
__declspec(allocate(".CRT$XLA")) tls_callback __xl_a = nullptr;
__declspec(allocate(".CRT$XLZ")) tls_callback __xl_z = nullptr;
extern __declspec(allocate(".rdata$T")) const struct { void *start, *end, *index, *callbacks; DWORD zero, flags; } _tls_used = { &_tls_start, &_tls_end, &_tls_index, &__xl_a + 1, 0, 0 };
}
#pragma comment(linker, "/include:" C_NAME "_tls_used")

static void structured()
{
	put("%d", guarded(0)); want("access violation", "try filter c0000005 2 handler c0000005 100");
	put("%d", guarded(1)); want("division", "try filter c0000094 0 handler c0000094 101");
	put("%d", guarded(2)); want("own code", "try filter e0001234 0 handler e0001234 102");
	put("%d", guarded(3)); want("continue", "try filter 1234 2 on 1");
	ordered(0); want("finally", "a b f1:0 c f2:0 ");
	ordered(1); want("finally, fault", "a x f1:1 f2:1 h ");
	put("%d", cxx_in_seh()); want("C++ in __try", "+3 -3 seen 1");
	put("%d", leaves()); want("return in __try", "f 5");
	put("%d", around()); want("fault in try", "+4 try filter c0000005 2 handler c0000005 -4 around 1");
	put("%d", jumped()); want("longjmp", "+2 +1 +0 -0 -1 -2 5");
	int arg[4][2], sum = 0;
	void *t[4];
	for (int i = 0; i < 4; i++) { arg[i][1] = i; t[i] = CreateThread(nullptr, 0, tls_worker, arg[i], 0, nullptr); }
	for (int i = 0; i < 4; i++) { WaitForSingleObject(t[i], 0xFFFFFFFF); CloseHandle(t[i]); sum += arg[i][0]; }
	put("%d %d %s", sum, own, own_text); want("__declspec(thread)", "170 41 tls");
	put("%d wrong", wrong); line("structured exceptions");
}
#endif

static int run()
{
	values(); objects(); frames(); loops(); conversions(); again(); inside(); rethrown(); destructors(); constructors();
	leaving(); stacks(); through_c(); types(); threads();
#ifdef _WIN32
	structured();
	if (wrong) exit(1);
#endif
	set_terminate(ended);
	promised();
	return 2;
}
#ifdef _WIN32
// the start-up code of Visual C++ sets a filter like this one: an exception nobody takes ends in terminate()
static long __stdcall unhandled(pointers *p) { if (p->r->code == 0xE06D7363) terminate(); return 0; }
extern "C" __declspec(dllimport) void *__stdcall SetUnhandledExceptionFilter(long (__stdcall *)(pointers *));
extern "C" void start() { SetUnhandledExceptionFilter(unhandled); exit(run()); }
#else
int main() { return run(); }
#endif
