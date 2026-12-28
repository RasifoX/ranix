/* SPDX-License-Identifier: EUPL-1.2 */
/* g_draw.c: everything gdi32 draws, on one picture; writes g_draw.bmp for a look at it */
#include "gtest.h"

void start(void)
{
	enum { W = 900, H = 700 };
	BITMAPINFO bi = { { sizeof bi.bmiHeader, W, -H, 1, 32, BI_RGB, 0, 0, 0, 0, 0 }, { { 0 } } };
	void *bits;
	HDC dc = CreateCompatibleDC(NULL);
	HBITMAP bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
	CHECK(dc && bm && bits);
	HGDIOBJ old = SelectObject(dc, bm);
	CHECK(old != NULL);
	PatBlt(dc, 0, 0, W, H, WHITENESS);

	/* pens and shapes */
	static const int style[] = { PS_SOLID, PS_DASH, PS_DOT, PS_DASHDOT, PS_DASHDOTDOT };
	for (int i = 0; i < 5; i++) {
		HGDIOBJ p = SelectObject(dc, CreatePen(style[i], 1, RGB(0, 0, 160)));
		MoveToEx(dc, 10, 10 + i * 8, NULL);
		LineTo(dc, 200, 10 + i * 8);
		DeleteObject(SelectObject(dc, p));
	}
	for (int i = 0; i < 6; i++) {
		HGDIOBJ p = SelectObject(dc, CreatePen(PS_SOLID, 1 + i * 2, RGB(200, 40 * i, 0))), b = SelectObject(dc, CreateSolidBrush(RGB(255, 240, 200 - i * 30)));
		Rectangle(dc, 10 + i * 60, 60, 60 + i * 60, 100);
		Ellipse(dc, 10 + i * 60, 110, 60 + i * 60, 150);
		RoundRect(dc, 10 + i * 60, 160, 60 + i * 60, 200, 20, 20);
		Pie(dc, 10 + i * 60, 210, 60 + i * 60, 260, 100 + i * 60, 210, 10 + i * 60, 210);
		Chord(dc, 10 + i * 60, 270, 60 + i * 60, 320, 100 + i * 60, 270, 10 + i * 60, 270);
		DeleteObject(SelectObject(dc, p));
		DeleteObject(SelectObject(dc, b));
	}
	for (int i = 0; i < 6; i++) {
		HGDIOBJ b = SelectObject(dc, CreateHatchBrush(i, RGB(0, 120, 0)));
		SetBkColor(dc, RGB(220, 255, 220));
		Rectangle(dc, 400 + i * 50, 10, 440 + i * 50, 50);
		DeleteObject(SelectObject(dc, b));
	}
	POINT star[5] = { { 450, 60 }, { 480, 150 }, { 402, 94 }, { 498, 94 }, { 420, 150 } };
	HGDIOBJ b0 = SelectObject(dc, GetStockObject(LTGRAY_BRUSH));
	Polygon(dc, star, 5);
	for (int i = 0; i < 5; i++) star[i].x += 110;
	SetPolyFillMode(dc, WINDING);
	Polygon(dc, star, 5);
	SelectObject(dc, b0);
	POINT bz[4] = { { 620, 150 }, { 650, 40 }, { 700, 160 }, { 730, 60 } };
	LOGBRUSH lb = { BS_SOLID, RGB(120, 0, 120), 0 };
	HGDIOBJ gp = SelectObject(dc, ExtCreatePen(PS_GEOMETRIC | PS_DASH | PS_ENDCAP_ROUND | PS_JOIN_ROUND, 5, &lb, 0, NULL));
	PolyBezier(dc, bz, 4);
	DeleteObject(SelectObject(dc, gp));

	/* gradient, alpha, stretching */
	TRIVERTEX v[2] = { { 400, 170, 0xff00, 0, 0, 0 }, { 600, 210, 0, 0, 0xff00, 0 } };
	GRADIENT_RECT gr = { 0, 1 };
	CHECK(GdiGradientFill(dc, v, 2, &gr, 1, GRADIENT_FILL_RECT_H));
	HDC m2 = CreateCompatibleDC(dc);
	HBITMAP small = CreateCompatibleBitmap(dc, 40, 40);
	HGDIOBJ so = SelectObject(m2, small);
	PatBlt(m2, 0, 0, 40, 40, BLACKNESS);
	RECT sr = { 5, 5, 35, 35 };
	PatBlt(m2, sr.left, sr.top, sr.right - sr.left, sr.bottom - sr.top, WHITENESS);
	SetTextColor(m2, RGB(255, 0, 0));
	TextOutW(m2, 8, 10, L"Abc", 3);
	StretchBlt(dc, 620, 170, 80, 80, m2, 0, 0, 40, 40, SRCCOPY);
	SetStretchBltMode(dc, HALFTONE);
	StretchBlt(dc, 710, 170, 20, 20, m2, 0, 0, 40, 40, SRCCOPY);
	BLENDFUNCTION bf = { AC_SRC_OVER, 0, 128, 0 };
	CHECK(GdiAlphaBlend(dc, 420, 175, 60, 60, m2, 0, 0, 40, 40, bf));
	BitBlt(dc, 740, 170, 40, 40, m2, 0, 0, NOTSRCCOPY);
	SelectObject(m2, so);

	/* text */
	static const wchar_t *const face[] = { L"Arial", L"Times New Roman", L"Courier New", L"Segoe UI", L"Tahoma", L"MS Shell Dlg", L"Consolas", L"Verdana", L"Nobody Has This" };
	int y = 330;
	SetBkMode(dc, TRANSPARENT);
	for (int i = 0; i < COUNT(face); i++) {
		HFONT f = CreateFontW(-16, 0, 0, 0, i & 1 ? FW_BOLD : FW_NORMAL, i == 2, i == 3, i == 4, DEFAULT_CHARSET, 0, 0, DEFAULT_QUALITY, 0, face[i]);
		HGDIOBJ o = SelectObject(dc, f);
		wchar_t got[LF_FACESIZE];
		TEXTMETRICW tm;
		SIZE z;
		static const wchar_t t[] = L"The quick brown fox 0123 \x011f\x00fc\x015f\x0131 \x0416\x03a9 \x4e2d\x6587";
		GetTextFaceW(dc, LF_FACESIZE, got);
		GetTextMetricsW(dc, &tm);
		CHECK(GetTextExtentPoint32W(dc, t, COUNT(t) - 1, &z));
		TextOutW(dc, 10, y, t, COUNT(t) - 1);
		say("%S -> %S h %d asc %d int %d ext %d ave %d max %d cs %d width %d\n", face[i], got, (int)tm.tmHeight, (int)tm.tmAscent, (int)tm.tmInternalLeading, (int)tm.tmExternalLeading, (int)tm.tmAveCharWidth, (int)tm.tmMaxCharWidth, tm.tmCharSet, (int)z.cx);
		CHECK(z.cy == tm.tmHeight);
		y += tm.tmHeight + 2;
		DeleteObject(SelectObject(dc, o));
	}
	for (int a = 0; a < 3600; a += 450) {
		HFONT f = CreateFontW(18, 0, a, a, FW_NORMAL, 0, a == 900, 0, DEFAULT_CHARSET, 0, 0, DEFAULT_QUALITY, 0, L"Arial");
		HGDIOBJ o = SelectObject(dc, f);
		TextOutW(dc, 650, 420, L"  turned text", 13);
		DeleteObject(SelectObject(dc, o));
	}
	/* a path of text, filled and outlined */
	HGDIOBJ big = SelectObject(dc, CreateFontW(-60, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, DEFAULT_QUALITY, 0, L"Times New Roman"));
	HGDIOBJ bb = SelectObject(dc, CreateSolidBrush(RGB(255, 220, 0)));
	CHECK(BeginPath(dc));
	TextOutW(dc, 480, 540, L"Path &", 6);
	CHECK(EndPath(dc));
	CHECK(StrokeAndFillPath(dc));
	DeleteObject(SelectObject(dc, bb));
	SelectClipRgn(dc, CreateEllipticRgn(700, 540, 860, 640));
	SetTextColor(dc, RGB(0, 90, 200));
	TextOutW(dc, 690, 555, L"clipped", 7);
	SelectClipRgn(dc, NULL);
	DeleteObject(SelectObject(dc, big));
	GdiFlush();
	save_bmp(L"g_draw.bmp", bits, W, H);
	SelectObject(dc, old);
	CHECK(DeleteObject(bm));
	CHECK(DeleteDC(dc));
	done("g_draw");
}
