/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * wincompat.h: enough of the Windows base types for the native compiler to read
 * mingw-w64's Direct3D headers. Linux is LP64 and Windows LLP64, so LONG and
 * ULONG are int here; compile with -fshort-wchar for 16-bit WCHAR. The other
 * headers of this directory only include this one, in place of the SDK's.
 */
#ifndef RANIX_WIN_WINCOMPAT_H
#define RANIX_WIN_WINCOMPAT_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define COM_NO_WINDOWS_H
#define CONST const
#define VOID void
#define TRUE 1
#define FALSE 0
#define WINAPI __attribute__((ms_abi))
#define CALLBACK WINAPI
/* APIENTRY is NOT defined here: the system's GL headers would then declare OpenGL with the Windows calling convention */
#define STDMETHODCALLTYPE WINAPI
#define STDMETHODVCALLTYPE WINAPI
#define __stdcall WINAPI

typedef int32_t LONG, INT, INT32, BOOL, WINBOOL, HRESULT;
typedef uint32_t ULONG, UINT, UINT32, DWORD, COLORREF;
typedef int16_t SHORT, INT16;
typedef uint16_t WORD, USHORT, UINT16, ATOM;
typedef int8_t INT8;
typedef uint8_t BYTE, UCHAR, UINT8, BOOLEAN, boolean;
typedef char CHAR;
typedef float FLOAT;
typedef double DOUBLE;
typedef int64_t INT64, LONGLONG, LONG64, LONG_PTR, INT_PTR, LPARAM, LRESULT;
typedef uint64_t UINT64, ULONGLONG, ULONG64, DWORD64, ULONG_PTR, UINT_PTR, DWORD_PTR, SIZE_T, WPARAM;
typedef wchar_t WCHAR;
typedef void *PVOID, *LPVOID, *HANDLE;
typedef const void *LPCVOID;
typedef char *LPSTR;
typedef const char *LPCSTR;
typedef WCHAR *LPWSTR, *PWSTR, *BSTR;
typedef const WCHAR *LPCWSTR, *PCWSTR;
typedef HANDLE HWND, HDC, HGLRC, HMODULE, HINSTANCE, HMONITOR, HGDIOBJ, HBITMAP, HPALETTE, HCURSOR, HFONT, HRGN, HKEY;

typedef struct { DWORD LowPart; LONG HighPart; } LUID;
typedef union { struct { DWORD LowPart; LONG HighPart; }; LONGLONG QuadPart; } LARGE_INTEGER;
typedef struct tagRECT { LONG left, top, right, bottom; } RECT, *PRECT, *LPRECT;
typedef const RECT *LPCRECT;
typedef struct tagPOINT { LONG x, y; } POINT;
typedef struct tagSIZE { LONG cx, cy; } SIZE;
typedef struct _RGNDATA RGNDATA;
typedef struct _SECURITY_ATTRIBUTES SECURITY_ATTRIBUTES;
typedef struct tagPALETTEENTRY { BYTE peRed, peGreen, peBlue, peFlags; } PALETTEENTRY;

typedef struct tagPIXELFORMATDESCRIPTOR {
	WORD nSize, nVersion;
	DWORD dwFlags;
	BYTE iPixelType, cColorBits, cRedBits, cRedShift, cGreenBits, cGreenShift, cBlueBits, cBlueShift, cAlphaBits, cAlphaShift;
	BYTE cAccumBits, cAccumRedBits, cAccumGreenBits, cAccumBlueBits, cAccumAlphaBits, cDepthBits, cStencilBits, cAuxBuffers, iLayerType, bReserved;
	DWORD dwLayerMask, dwVisibleMask, dwDamageMask;
} PIXELFORMATDESCRIPTOR;
static_assert(sizeof(PIXELFORMATDESCRIPTOR) == 40, "PIXELFORMATDESCRIPTOR");

typedef struct _GUID {
	uint32_t Data1;
	uint16_t Data2, Data3;
	uint8_t Data4[8];
} GUID, IID, CLSID;
typedef const GUID &REFGUID;
typedef const IID &REFIID;
typedef const CLSID &REFCLSID;
inline bool operator==(const GUID &a, const GUID &b) { return !memcmp(&a, &b, sizeof a); }
inline bool operator!=(const GUID &a, const GUID &b) { return !(a == b); }
#define IsEqualGUID(a, b) ((a) == (b))

/* gfx/guids.cpp defines INITGUID and so holds every id once */
#ifdef INITGUID
#define DEFINE_GUID(n, a, b, c, d, e, f, g, h, i, j, k) extern const GUID n; const GUID n = { a, b, c, { d, e, f, g, h, i, j, k } }
#else
#define DEFINE_GUID(n, a, b, c, d, e, f, g, h, i, j, k) extern const GUID n
#endif

#define interface struct
#define MIDL_INTERFACE(x) struct
#define DECLARE_INTERFACE(i) struct i
#define DECLARE_INTERFACE_(i, b) struct i : public b
#define STDMETHOD(m) virtual HRESULT STDMETHODCALLTYPE m
#define STDMETHOD_(t, m) virtual t STDMETHODCALLTYPE m
#define PURE = 0
#define THIS void
#define THIS_
#define BEGIN_INTERFACE
#define END_INTERFACE
#define EXTERN_C extern "C"
#define FORCEINLINE inline
#define DECLSPEC_NOVTABLE
#define DECLSPEC_SELECTANY __attribute__((weak))
#define DECLSPEC_UUID(x)
#define DEFINE_ENUM_FLAG_OPERATORS(T)
#define __MSABI_LONG(x) x
#define __C89_NAMELESS
#define __C89_NAMELESSUNIONNAME
#define __C89_NAMELESSUNIONNAME1
#define __C89_NAMELESSUNIONNAME2
#define __C89_NAMELESSSTRUCTNAME
#define __RPC_FAR
#define __unaligned
#define WIDL_EXPLICIT_AGGREGATE_RETURNS

struct IUnknown {
	virtual HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **out) = 0;
	virtual ULONG STDMETHODCALLTYPE AddRef() = 0;
	virtual ULONG STDMETHODCALLTYPE Release() = 0;
};
extern const GUID IID_IUnknown;

#define S_OK ((HRESULT)0)
#define S_FALSE ((HRESULT)1)
#define E_NOTIMPL ((HRESULT)0x80004001)
#define E_NOINTERFACE ((HRESULT)0x80004002)
#define E_POINTER ((HRESULT)0x80004003)
#define E_FAIL ((HRESULT)0x80004005)
#define E_OUTOFMEMORY ((HRESULT)0x8007000E)
#define E_INVALIDARG ((HRESULT)0x80070057)
#define E_ABORT ((HRESULT)0x80004004)
#define E_ACCESSDENIED ((HRESULT)0x80070005)
#define SEVERITY_SUCCESS 0
#define SEVERITY_ERROR 1
#define MAKE_HRESULT(s, f, c) ((HRESULT)((uint32_t)(s) << 31 | (uint32_t)(f) << 16 | (uint32_t)(c)))
#define _HRESULT_TYPEDEF_(x) ((HRESULT)(x))
#define SUCCEEDED(hr) ((HRESULT)(hr) >= 0)
#define FAILED(hr) ((HRESULT)(hr) < 0)

/* winerror.h, facility 0x87A */
#define DXGI_STATUS_OCCLUDED ((HRESULT)0x087A0001)
#define DXGI_STATUS_MODE_CHANGED ((HRESULT)0x087A0007)
#define DXGI_ERROR_INVALID_CALL ((HRESULT)0x887A0001)
#define DXGI_ERROR_NOT_FOUND ((HRESULT)0x887A0002)
#define DXGI_ERROR_MORE_DATA ((HRESULT)0x887A0003)
#define DXGI_ERROR_UNSUPPORTED ((HRESULT)0x887A0004)
#define DXGI_ERROR_DEVICE_REMOVED ((HRESULT)0x887A0005)
#define DXGI_ERROR_DEVICE_HUNG ((HRESULT)0x887A0006)
#define DXGI_ERROR_DEVICE_RESET ((HRESULT)0x887A0007)
#define DXGI_ERROR_WAS_STILL_DRAWING ((HRESULT)0x887A000A)
#define DXGI_ERROR_FRAME_STATISTICS_DISJOINT ((HRESULT)0x887A000B)
#define DXGI_ERROR_DRIVER_INTERNAL_ERROR ((HRESULT)0x887A0020)
#define DXGI_ERROR_NOT_CURRENTLY_AVAILABLE ((HRESULT)0x887A0022)
#define DXGI_ERROR_WAIT_TIMEOUT ((HRESULT)0x887A0027)
#define DXGI_ERROR_SDK_COMPONENT_MISSING ((HRESULT)0x887A002D)

#define ERROR_INVALID_HANDLE 6u
#define ERROR_INVALID_DATA 13u
#define ERROR_INVALID_PARAMETER 87u
#define ERROR_BUSY 170u
#define ERROR_NO_SYSTEM_RESOURCES 1450u
#define ERROR_INVALID_PIXEL_FORMAT 2000u
#define ERROR_INVALID_OPERATION 4317u

#endif
