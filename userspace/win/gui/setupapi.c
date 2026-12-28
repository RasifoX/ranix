/* SPDX-License-Identifier: EUPL-1.2 */
/* setupapi.dll: lists of devices. Programs use them to look for controllers; the list is empty, those come by way of XInput and DirectInput. */
#define _SETUPAPI_
#define _CFGMGR32_
#include "nt.h"
#include <setupapi.h>
#include <cfgmgr32.h>
#include "guidll.h"

struct set { DWORD magic; GUID cls; HWND parent; };
#define MAGIC 0x54455344
static struct set *get(HDEVINFO h) { struct set *s = (struct set *)h; if (!s || h == INVALID_HANDLE_VALUE || s->magic != MAGIC) { SetLastError(ERROR_INVALID_HANDLE); return NULL; } return s; }
#define NONE(h) (get(h) ? fail(ERROR_NO_MORE_ITEMS) : FALSE)
#define BAD(h) (get(h) ? fail(ERROR_INVALID_PARAMETER) : FALSE)

EXPORT HDEVINFO WINAPI SetupDiCreateDeviceInfoList(const GUID *g, HWND w) { struct set *s = mem_get(sizeof *s); if (!s) return INVALID_HANDLE_VALUE; s->magic = MAGIC; if (g) s->cls = *g; s->parent = w; return (HDEVINFO)s; }
EXPORT HDEVINFO WINAPI SetupDiCreateDeviceInfoListExW(const GUID *g, HWND w, PCWSTR m, PVOID r) { UNUSED(m); UNUSED(r); return SetupDiCreateDeviceInfoList(g, w); }
EXPORT HDEVINFO WINAPI SetupDiCreateDeviceInfoListExA(const GUID *g, HWND w, PCSTR m, PVOID r) { UNUSED(m); UNUSED(r); return SetupDiCreateDeviceInfoList(g, w); }
EXPORT WINBOOL WINAPI SetupDiDestroyDeviceInfoList(HDEVINFO h) { struct set *s = get(h); if (!s) return FALSE; s->magic = 0; mem_put(s); return TRUE; }
EXPORT HDEVINFO WINAPI SetupDiGetClassDevsW(const GUID *g, PCWSTR e, HWND w, DWORD f) { UNUSED(e); if (!g && !(f & DIGCF_ALLCLASSES)) { SetLastError(ERROR_INVALID_PARAMETER); return INVALID_HANDLE_VALUE; } return SetupDiCreateDeviceInfoList(f & DIGCF_DEVICEINTERFACE ? NULL : g, w); }
EXPORT HDEVINFO WINAPI SetupDiGetClassDevsA(const GUID *g, PCSTR e, HWND w, DWORD f) { UNUSED(e); return SetupDiGetClassDevsW(g, NULL, w, f); }
EXPORT HDEVINFO WINAPI SetupDiGetClassDevsExW(const GUID *g, PCWSTR e, HWND w, DWORD f, HDEVINFO s, PCWSTR m, PVOID r) { UNUSED(m); UNUSED(r); return s ? s : SetupDiGetClassDevsW(g, e, w, f); }
EXPORT HDEVINFO WINAPI SetupDiGetClassDevsExA(const GUID *g, PCSTR e, HWND w, DWORD f, HDEVINFO s, PCSTR m, PVOID r) { UNUSED(m); UNUSED(r); return s ? s : SetupDiGetClassDevsA(g, e, w, f); }
EXPORT WINBOOL WINAPI SetupDiEnumDeviceInfo(HDEVINFO h, DWORD i, PSP_DEVINFO_DATA d) { UNUSED(i); UNUSED(d); return NONE(h); }
EXPORT WINBOOL WINAPI SetupDiEnumDeviceInterfaces(HDEVINFO h, PSP_DEVINFO_DATA d, const GUID *g, DWORD i, PSP_DEVICE_INTERFACE_DATA o) { UNUSED(d); UNUSED(g); UNUSED(i); UNUSED(o); return NONE(h); }
EXPORT WINBOOL WINAPI SetupDiGetDeviceInterfaceDetailW(HDEVINFO h, PSP_DEVICE_INTERFACE_DATA i, PSP_DEVICE_INTERFACE_DETAIL_DATA_W o, DWORD n, PDWORD need, PSP_DEVINFO_DATA d) { UNUSED(i); UNUSED(o); UNUSED(n); UNUSED(need); UNUSED(d); return BAD(h); }
EXPORT WINBOOL WINAPI SetupDiGetDeviceInterfaceDetailA(HDEVINFO h, PSP_DEVICE_INTERFACE_DATA i, PSP_DEVICE_INTERFACE_DETAIL_DATA_A o, DWORD n, PDWORD need, PSP_DEVINFO_DATA d) { UNUSED(i); UNUSED(o); UNUSED(n); UNUSED(need); UNUSED(d); return BAD(h); }
EXPORT WINBOOL WINAPI SetupDiGetDeviceInterfaceAlias(HDEVINFO h, PSP_DEVICE_INTERFACE_DATA i, const GUID *g, PSP_DEVICE_INTERFACE_DATA o) { UNUSED(i); UNUSED(g); UNUSED(o); return BAD(h); }
EXPORT WINBOOL WINAPI SetupDiGetDeviceRegistryPropertyW(HDEVINFO h, PSP_DEVINFO_DATA d, DWORD p, PDWORD t, PBYTE b, DWORD n, PDWORD need) { UNUSED(d); UNUSED(p); UNUSED(t); UNUSED(b); UNUSED(n); UNUSED(need); return BAD(h); }
EXPORT WINBOOL WINAPI SetupDiGetDeviceRegistryPropertyA(HDEVINFO h, PSP_DEVINFO_DATA d, DWORD p, PDWORD t, PBYTE b, DWORD n, PDWORD need) { return SetupDiGetDeviceRegistryPropertyW(h, d, p, t, b, n, need); }
EXPORT WINBOOL WINAPI SetupDiSetDeviceRegistryPropertyW(HDEVINFO h, PSP_DEVINFO_DATA d, DWORD p, const BYTE *b, DWORD n) { UNUSED(d); UNUSED(p); UNUSED(b); UNUSED(n); return BAD(h); }
EXPORT WINBOOL WINAPI SetupDiGetDeviceInstanceIdW(HDEVINFO h, PSP_DEVINFO_DATA d, PWSTR b, DWORD n, PDWORD need) { UNUSED(d); UNUSED(b); UNUSED(n); UNUSED(need); return BAD(h); }
EXPORT WINBOOL WINAPI SetupDiGetDeviceInstanceIdA(HDEVINFO h, PSP_DEVINFO_DATA d, PSTR b, DWORD n, PDWORD need) { UNUSED(d); UNUSED(b); UNUSED(n); UNUSED(need); return BAD(h); }
EXPORT WINBOOL WINAPI SetupDiOpenDeviceInfoW(HDEVINFO h, PCWSTR n, HWND w, DWORD f, PSP_DEVINFO_DATA d) { UNUSED(n); UNUSED(w); UNUSED(f); UNUSED(d); return get(h) ? fail(ERROR_NO_SUCH_DEVINST) : FALSE; }
EXPORT WINBOOL WINAPI SetupDiOpenDeviceInterfaceW(HDEVINFO h, PCWSTR n, DWORD f, PSP_DEVICE_INTERFACE_DATA d) { UNUSED(n); UNUSED(f); UNUSED(d); return get(h) ? fail(ERROR_NO_SUCH_DEVICE_INTERFACE) : FALSE; }
EXPORT HKEY WINAPI SetupDiOpenDevRegKey(HDEVINFO h, PSP_DEVINFO_DATA d, DWORD s, DWORD p, DWORD t, REGSAM a) { UNUSED(d); UNUSED(s); UNUSED(p); UNUSED(t); UNUSED(a); BAD(h); return INVALID_HANDLE_VALUE; }
EXPORT HKEY WINAPI SetupDiOpenDeviceInterfaceRegKey(HDEVINFO h, PSP_DEVICE_INTERFACE_DATA d, DWORD r, REGSAM a) { UNUSED(d); UNUSED(r); UNUSED(a); BAD(h); return INVALID_HANDLE_VALUE; }
EXPORT HKEY WINAPI SetupDiOpenClassRegKey(const GUID *g, REGSAM a) { UNUSED(g); UNUSED(a); SetLastError(ERROR_INVALID_CLASS); return INVALID_HANDLE_VALUE; }
EXPORT WINBOOL WINAPI SetupDiGetDevicePropertyW(HDEVINFO h, PSP_DEVINFO_DATA d, const DEVPROPKEY *k, DEVPROPTYPE *t, PBYTE b, DWORD n, PDWORD need, DWORD f) { UNUSED(d); UNUSED(k); UNUSED(t); UNUSED(b); UNUSED(n); UNUSED(need); UNUSED(f); return BAD(h); }
EXPORT WINBOOL WINAPI SetupDiGetDeviceInterfacePropertyW(HDEVINFO h, PSP_DEVICE_INTERFACE_DATA d, const DEVPROPKEY *k, DEVPROPTYPE *t, PBYTE b, DWORD n, PDWORD need, DWORD f) { UNUSED(d); UNUSED(k); UNUSED(t); UNUSED(b); UNUSED(n); UNUSED(need); UNUSED(f); return BAD(h); }
EXPORT WINBOOL WINAPI SetupDiCallClassInstaller(DI_FUNCTION f, HDEVINFO h, PSP_DEVINFO_DATA d) { UNUSED(f); UNUSED(d); return BAD(h); }
EXPORT WINBOOL WINAPI SetupDiSetClassInstallParamsW(HDEVINFO h, PSP_DEVINFO_DATA d, PSP_CLASSINSTALL_HEADER p, DWORD n) { UNUSED(d); UNUSED(p); UNUSED(n); return BAD(h); }
EXPORT WINBOOL WINAPI SetupDiClassGuidsFromNameW(PCWSTR n, LPGUID g, DWORD k, PDWORD need) { UNUSED(n); UNUSED(g); UNUSED(k); if (need) *need = 0; return TRUE; }
EXPORT WINBOOL WINAPI SetupDiClassGuidsFromNameA(PCSTR n, LPGUID g, DWORD k, PDWORD need) { UNUSED(n); UNUSED(g); UNUSED(k); if (need) *need = 0; return TRUE; }
EXPORT WINBOOL WINAPI SetupDiClassNameFromGuidW(const GUID *g, PWSTR b, DWORD n, PDWORD need) { UNUSED(g); UNUSED(b); UNUSED(n); if (need) *need = 0; return fail(ERROR_INVALID_CLASS); }
EXPORT WINBOOL WINAPI SetupDiGetDeviceInfoListDetailW(HDEVINFO h, PSP_DEVINFO_LIST_DETAIL_DATA_W d) { const struct set *s = get(h); if (!s || !d) return FALSE; d->ClassGuid = s->cls; d->RemoteMachineHandle = NULL; d->RemoteMachineName[0] = 0; return TRUE; }

EXPORT HINF WINAPI SetupOpenInfFileW(PCWSTR n, PCWSTR c, DWORD s, PUINT l) { UNUSED(n); UNUSED(c); UNUSED(s); if (l) *l = 0; SetLastError(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE_VALUE; }
EXPORT void WINAPI SetupCloseInfFile(HINF h) { UNUSED(h); }
EXPORT WINBOOL WINAPI SetupCopyOEMInfW(PCWSTR s, PCWSTR m, DWORD t, DWORD c, PWSTR d, DWORD n, PDWORD r, PWSTR *o) { UNUSED(s); UNUSED(m); UNUSED(t); UNUSED(c); UNUSED(d); UNUSED(n); UNUSED(r); UNUSED(o); return fail(ERROR_CALL_NOT_IMPLEMENTED); }
EXPORT WINBOOL WINAPI IsUserAdmin(void) { return FALSE; }

/* ---- the tree of devices ------------------------------------------------------------------------------------------------------ */

EXPORT CONFIGRET WINAPI CM_Locate_DevNodeW(PDEVINST d, DEVINSTID_W n, ULONG f) { UNUSED(n); UNUSED(f); if (d) *d = 0; return CR_NO_SUCH_DEVNODE; }
EXPORT CONFIGRET WINAPI CM_Locate_DevNodeA(PDEVINST d, DEVINSTID_A n, ULONG f) { UNUSED(n); UNUSED(f); if (d) *d = 0; return CR_NO_SUCH_DEVNODE; }
EXPORT CONFIGRET WINAPI CM_Get_Parent(PDEVINST d, DEVINST c, ULONG f) { UNUSED(d); UNUSED(c); UNUSED(f); return CR_NO_SUCH_DEVNODE; }
EXPORT CONFIGRET WINAPI CM_Get_Child(PDEVINST d, DEVINST c, ULONG f) { UNUSED(d); UNUSED(c); UNUSED(f); return CR_NO_SUCH_DEVNODE; }
EXPORT CONFIGRET WINAPI CM_Get_Sibling(PDEVINST d, DEVINST c, ULONG f) { UNUSED(d); UNUSED(c); UNUSED(f); return CR_NO_SUCH_DEVNODE; }
EXPORT CONFIGRET WINAPI CM_Get_Device_IDW(DEVINST d, PWSTR b, ULONG n, ULONG f) { UNUSED(d); UNUSED(b); UNUSED(n); UNUSED(f); return CR_INVALID_DEVINST; }
EXPORT CONFIGRET WINAPI CM_Get_Device_IDA(DEVINST d, PSTR b, ULONG n, ULONG f) { UNUSED(d); UNUSED(b); UNUSED(n); UNUSED(f); return CR_INVALID_DEVINST; }
EXPORT CONFIGRET WINAPI CM_Get_Device_ID_Size(PULONG n, DEVINST d, ULONG f) { UNUSED(d); UNUSED(f); if (n) *n = 0; return CR_INVALID_DEVINST; }
EXPORT CONFIGRET WINAPI CM_Get_DevNode_Status(PULONG s, PULONG p, DEVINST d, ULONG f) { UNUSED(s); UNUSED(p); UNUSED(d); UNUSED(f); return CR_INVALID_DEVINST; }
EXPORT CONFIGRET WINAPI CM_Get_DevNode_PropertyW(DEVINST d, const DEVPROPKEY *k, DEVPROPTYPE *t, PBYTE b, PULONG n, ULONG f) { UNUSED(d); UNUSED(k); UNUSED(t); UNUSED(b); UNUSED(n); UNUSED(f); return CR_INVALID_DEVINST; }
EXPORT CONFIGRET WINAPI CM_Get_DevNode_Registry_PropertyW(DEVINST d, ULONG p, PULONG t, PVOID b, PULONG n, ULONG f) { UNUSED(d); UNUSED(p); UNUSED(t); UNUSED(b); UNUSED(n); UNUSED(f); return CR_INVALID_DEVINST; }
EXPORT CONFIGRET WINAPI CM_Get_Device_Interface_List_SizeW(PULONG n, LPGUID g, DEVINSTID_W d, ULONG f) { UNUSED(g); UNUSED(d); UNUSED(f); if (!n) return CR_INVALID_POINTER; *n = 1; return CR_SUCCESS; }
EXPORT CONFIGRET WINAPI CM_Get_Device_Interface_ListW(LPGUID g, DEVINSTID_W d, PZZWSTR b, ULONG n, ULONG f) { UNUSED(g); UNUSED(d); UNUSED(f); if (!b || !n) return CR_INVALID_POINTER; *b = 0; return CR_SUCCESS; }
EXPORT CONFIGRET WINAPI CM_Get_Device_Interface_PropertyW(LPCWSTR i, const DEVPROPKEY *k, DEVPROPTYPE *t, PBYTE b, PULONG n, ULONG f) { UNUSED(i); UNUSED(k); UNUSED(t); UNUSED(b); UNUSED(n); UNUSED(f); return CR_NO_SUCH_DEVICE_INTERFACE; }
EXPORT CONFIGRET WINAPI CM_Get_Device_ID_List_SizeW(PULONG n, PCWSTR p, ULONG f) { UNUSED(p); UNUSED(f); if (!n) return CR_INVALID_POINTER; *n = 1; return CR_SUCCESS; }
EXPORT CONFIGRET WINAPI CM_Get_Device_ID_ListW(PCWSTR p, PZZWSTR b, ULONG n, ULONG f) { UNUSED(p); UNUSED(f); if (!b || !n) return CR_INVALID_POINTER; *b = 0; return CR_SUCCESS; }
EXPORT CONFIGRET WINAPI CM_Request_Device_EjectW(DEVINST d, PPNP_VETO_TYPE t, LPWSTR b, ULONG n, ULONG f) { UNUSED(d); UNUSED(t); UNUSED(b); UNUSED(n); UNUSED(f); return CR_INVALID_DEVINST; }
/* told when a device comes or goes: accepted, and nothing comes */
EXPORT CONFIGRET WINAPI CM_Register_Notification(PVOID f, PVOID c, PVOID cb, PVOID *h) { UNUSED(f); UNUSED(c); UNUSED(cb); if (!h) return CR_INVALID_POINTER; *h = (PVOID)(ULONG_PTR)0x434e; return CR_SUCCESS; }
EXPORT CONFIGRET WINAPI CM_Unregister_Notification(PVOID h) { UNUSED(h); return CR_SUCCESS; }
EXPORT DWORD WINAPI CM_MapCrToWin32Err(CONFIGRET r, DWORD d) { return r == CR_SUCCESS ? ERROR_SUCCESS : r == CR_NO_SUCH_DEVNODE ? ERROR_NOT_FOUND : r == CR_BUFFER_SMALL ? ERROR_INSUFFICIENT_BUFFER : d; }

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r) { UNUSED(r); if (why == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(h); return TRUE; }
