/* SPDX-License-Identifier: EUPL-1.2 */
/* normaliz.dll: international domain names (RFC 3490, Punycode of RFC 3492). Letters are made small and composed; other rules of Nameprep are not looked at. */
#include "small.h"

static int no(DWORD e) { SetLastError(e); return 0; }

static ULONG adapt(ULONG d, ULONG n, BOOL first)
{
	ULONG k = 0;
	d = first ? d / 700 : d / 2;
	d += d / n;
	for (; d > 455; k += 36) d /= 35;
	return k + 36 * d / (d + 38);
}
static ULONG limit(ULONG k, ULONG bias) { return k <= bias ? 1 : k >= bias + 26 ? 26 : k - bias; }

/* one label of code points to letters, with "xn--" when it needs it; the length, or -1 */
static int label_out(const ULONG *c, int n, WCHAR *o, int max)
{
	int k = 0, h, b = 0;
	BOOL plain = TRUE;
	for (int i = 0; i < n; i++) if (c[i] >= 128) plain = FALSE;
	if (n > 63 || max < 63) return -1;
	if (plain) { for (int i = 0; i < n; i++) o[k++] = (WCHAR)c[i]; return k; }
	memcpy(o, L"xn--", 8);
	k = 4;
	for (int i = 0; i < n; i++) if (c[i] < 128) { o[k++] = (WCHAR)c[i]; b++; }
	h = b;
	if (b) o[k++] = '-';
	for (ULONG v = 128, delta = 0, bias = 72; h < n; delta++, v++) {
		ULONG m = ~0u;
		for (int i = 0; i < n; i++) if (c[i] >= v && c[i] < m) m = c[i];
		delta += (m - v) * (h + 1);
		v = m;
		for (int i = 0; i < n; i++) {
			if (c[i] < v) delta++;
			if (c[i] != v) continue;
			ULONG q = delta;
			for (ULONG j = 36; ; j += 36) {
				ULONG t = limit(j, bias), d = q < t ? q : t + (q - t) % (36 - t);
				if (k >= 63) return -1;
				o[k++] = d < 26 ? 'a' + d : '0' + d - 26;
				if (q < t) break;
				q = (q - t) / (36 - t);
			}
			bias = adapt(delta, h + 1, h == b);
			delta = 0;
			h++;
		}
	}
	return k;
}
static int label_in(const WCHAR *s, int n, ULONG *c)
{
	int k = 0, at = 0;
	for (int i = 0; i < n; i++) if (s[i] == '-') at = i + 1;
	for (int i = 0; i < at - 1; i++) { if (s[i] >= 128) return -1; c[k++] = s[i]; }
	for (ULONG v = 128, i = 0, bias = 72; at < n; i++) {
		ULONG old = i, w = 1;
		for (ULONG j = 36; ; j += 36) {
			if (at == n) return -1;
			WCHAR x = s[at++];
			ULONG d = x >= '0' && x <= '9' ? x - '0' + 26 : (x | 32) >= 'a' && (x | 32) <= 'z' ? (x | 32) - 'a' : 99, t = limit(j, bias);
			if (d > 35 || d > (0x7fffffff - i) / w) return -1;
			i += d * w;
			if (d < t) break;
			if (w > 0x7fffffff / (36 - t)) return -1;
			w *= 36 - t;
		}
		if (k == 63) return -1;
		bias = adapt(i - old, k + 1, !old);
		v += i / (k + 1);
		i %= k + 1;
		if (v > 0x10ffff) return -1;
		memmove(c + i + 1, c + i, (k - i) * sizeof *c);
		c[i] = v;
		k++;
	}
	return k;
}

static int convert(LPCWSTR in, int n, LPWSTR out, int max, BOOL ascii)
{
	WCHAR s[600], r[600];
	ULONG c[256];
	int k = 0;
	if (!in || n < -1 || !n) return no(ERROR_INVALID_PARAMETER);
	if (n == -1) n = lstrlenW(in) + 1;
	BOOL zero = !in[n - 1];
	n -= zero;
	if (n > 255) return no(ERROR_INVALID_NAME);
	if (!n) return no(ERROR_INVALID_NAME);
	n = LCMapStringW(LOCALE_INVARIANT, LCMAP_LOWERCASE, in, n, s, 256);
	for (int at = 0; at <= n; ) {
		int e = at, m = 0;
		while (e < n && s[e] != '.' && s[e] != 0x3002) e++;
		if (e == at && e < n) return no(ERROR_INVALID_NAME);
		if (!ascii && e - at > 4 && !memcmp(s + at, L"xn--", 8)) m = label_in(s + at + 4, e - at - 4, c);
		else for (int i = at; i < e; i++) c[m++] = (s[i] & 0xfc00) == 0xd800 && i + 1 < e ? 0x10000 + ((s[i] & 0x3ff) << 10) + (s[i + 1] & 0x3ff) : s[i], i += c[m - 1] > 0xffff;
		if (m < 0) return no(ERROR_INVALID_NAME);
		if (ascii) { int w = label_out(c, m, r + k, 600 - k); if (w < 0) return no(ERROR_INVALID_NAME); k += w; }
		else for (int i = 0; i < m; i++) if (c[i] > 0xffff) { r[k++] = 0xd7c0 + (c[i] >> 10); r[k++] = 0xdc00 + (c[i] & 0x3ff); } else r[k++] = (WCHAR)c[i];
		if (e < n) r[k++] = '.';
		at = e + 1;
	}
	if (zero) r[k++] = 0;
	if (!max) return k;
	if (max < k) return no(ERROR_INSUFFICIENT_BUFFER);
	memcpy(out, r, k * 2);
	return k;
}
EXPORT int WINAPI IdnToAscii(DWORD f, LPCWSTR in, int n, LPWSTR out, int max) { (void)f; return convert(in, n, out, max, TRUE); }
EXPORT int WINAPI IdnToUnicode(DWORD f, LPCWSTR in, int n, LPWSTR out, int max) { (void)f; return convert(in, n, out, max, FALSE); }
DLL_MAIN
