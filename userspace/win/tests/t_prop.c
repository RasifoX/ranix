/* SPDX-License-Identifier: EUPL-1.2 */
/* t_prop: property sheets without a display: what pages are told, in which order, and what their answers do */
#include <windows.h>
#include <commctrl.h>
#include <prsht.h>
#include "check.h"

static struct { DLGTEMPLATE t; WORD menu, cls; WCHAR title[6]; } form = { { WS_POPUP | WS_CAPTION, 0, 0, 0, 0, 200, 90 }, 0, 0, L"First" };
static HWND sheet;
static int narrow, told[4][8], gone[4], calls[8], button = -1;
static DWORD style;
enum { INIT, ACTIVE, KILL, APPLY, RESET, NEXT };

static INT_PTR CALLBACK page(HWND h, UINT m, WPARAM w, LPARAM l)
{
	int i = (int)GetWindowLongPtrW(h, DWLP_USER);
	(void)w;
	if (m == WM_INITDIALOG) {
		i = (int)((PROPSHEETPAGEW *)l)->lParam;
		SetWindowLongPtrW(h, DWLP_USER, i);
		sheet = GetParent(h);
		told[i][INIT]++;
		return TRUE;
	}
	/* the others can still be asked about */
	if (m == WM_DESTROY && i) { gone[i] = 1 + (int)SendMessageW(sheet, PSM_HWNDTOINDEX, (WPARAM)h, 0); SendMessageW(sheet, PSM_QUERYSIBLINGS, 0, 0); }
	if (m != WM_NOTIFY) return FALSE;
	UINT c = ((NMHDR *)l)->code;
	told[i][c == PSN_SETACTIVE ? ACTIVE : c == PSN_KILLACTIVE ? KILL : c == PSN_APPLY ? APPLY : c == PSN_RESET ? RESET : NEXT]++;
	if (i != 2 || (c != PSN_SETACTIVE && c != PSN_WIZNEXT)) return FALSE;
	/* no, in both ways programs say it */
	if (narrow) SetWindowLongW(h, DWLP_MSGRESULT, -1);
	else SetWindowLongPtrW(h, DWLP_MSGRESULT, -1);
	return TRUE;
}

static int CALLBACK callback(HWND h, UINT m, LPARAM l)
{
	(void)h;
	calls[m & 7]++;
	if (m == PSCB_BUTTONPRESSED) button = (int)l;
	if (m == PSCB_PRECREATE) { style = ((DLGTEMPLATE *)l)->style; ((DLGTEMPLATE *)l)->style |= WS_MAXIMIZEBOX; }
	return 0;
}

static HWND open_sheet(DWORD more)
{
	PROPSHEETPAGEW p[3];
	PROPSHEETHEADERW c = { sizeof c };
	memset(p, 0, sizeof p);
	memset(told, 0, sizeof told); memset(gone, 0, sizeof gone); memset(calls, 0, sizeof calls);
	for (int i = 0; i < 3; i++) {
		p[i].dwSize = sizeof p[i];
		p[i].dwFlags = PSP_DLGINDIRECT | PSP_USETITLE | (i == 2 ? PSP_PREMATURE : 0);
		p[i].pResource = (void *)&form; p[i].pszTitle = L"T"; p[i].pfnDlgProc = page; p[i].lParam = i + 1;
	}
	c.dwFlags = PSH_PROPSHEETPAGE | PSH_MODELESS | PSH_USECALLBACK | more;
	c.nPages = 3; c.ppsp = p; c.pszCaption = L"S"; c.pfnCallback = callback;
	HWND h = (HWND)PropertySheetW(&c);
	IS(h && h != (HWND)-1);
	return h;
}

int main(void)
{
	for (narrow = 0; narrow < 2; narrow++) {
		HWND h = open_sheet(0);
		IS(calls[PSCB_PRECREATE] == 1 && style & WS_CAPTION && calls[PSCB_INITIALIZED] == 1);
		IS(GetWindowLongPtrW(h, GWL_STYLE) & WS_MAXIMIZEBOX);
		/* page 3 is made with the sheet, page 2 when it is shown */
		IS(told[1][INIT] == 1 && told[2][INIT] == 0 && told[3][INIT] == 1 && told[3][ACTIVE] == 0);
		/* page 2 does not want to be shown: the next one is */
		IS(SendMessageW(h, PSM_SETCURSEL, 1, 0));
		IS(SendMessageW((HWND)SendMessageW(h, PSM_GETTABCONTROL, 0, 0), TCM_GETCURSEL, 0, 0) == 2);
		IS(told[2][ACTIVE] == 1 && told[3][ACTIVE] == 1 && told[1][ACTIVE] == 1);
		IS(SendMessageW(h, PSM_APPLY, 0, 0) && told[1][APPLY] == 1 && told[3][APPLY] == 1);
		SendMessageW(h, PSM_PRESSBUTTON, PSBTN_CANCEL, 0);
		IS(calls[PSCB_BUTTONPRESSED] == 1 && button == PSBTN_CANCEL && told[3][RESET] == 1);
		DestroyWindow(h);
		IS(gone[1] == 1 && gone[2] == 2 && gone[3] == 3);
	}
	return END("prop");
}
