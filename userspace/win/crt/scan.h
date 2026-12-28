/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * scan.h: formatted input in one width, included by scanf.c once for char and
 * once for WCHAR.
 */

struct F(in) {
	const T *s, *end;               /* a string: up to its 0 or to end */
	FILE_ *f;
	int n;                          /* characters taken */
};

static int F(get)(struct F(in) *i)
{
	int c;
	if (i->f) { c = WIDE ? get_wide(i->f) : get_byte(i->f); if (WIDE && c == WEOF_) c = -1; }
	else c = i->s == i->end || !*i->s ? -1 : WIDE ? (int)(WCHAR)*i->s++ : (int)(BYTE)*i->s++;
	if (c >= 0) i->n++;
	return c;
}
static void F(back)(struct F(in) *i, int c)
{
	if (c < 0) return;
	i->n--;
	if (!i->f) i->s--;
	else if (WIDE) unget_wide(c, i->f);
	else unget_byte(c, i->f);
}
static BOOL F(gap)(int c) { return c == ' ' || (c >= 9 && c <= 13) || (WIDE && c > 127 && wide_type(c, T_SPACE)); }
static int F(skip)(struct F(in) *i) { int c; do c = F(get)(i); while (F(gap)(c)); return c; }

/* one character of a string into its place, in either width; FALSE when the room is used up */
struct F(place) { char *b; WCHAR *w; SIZE_T room, n; char mb[4]; int nmb; struct lcdata *l; };
static BOOL F(store)(struct F(place) *p, int c)
{
	if (!p->b && !p->w) return TRUE;
	if (p->n >= p->room) return FALSE;
	if (!WIDE && p->w) {                    /* bytes until they are a character */
		WCHAR w;
		p->mb[p->nmb++] = c;
		int r = mb_to_wide(p->l, &w, p->mb, p->nmb);
		if (r == -2 && p->nmb < 4) return TRUE;
		p->nmb = 0;
		p->w[p->n++] = r < 0 ? '?' : w;
	} else if (WIDE && p->b) {
		char b[5];
		int r = wide_to_mb(p->l, b, c);
		if (r < 0) { b[0] = '?'; r = 1; }
		if (p->n + r > p->room) return FALSE;
		memcpy(p->b + p->n, b, r);
		p->n += r;
	} else if (p->w) p->w[p->n++] = c;
	else p->b[p->n++] = c;
	return TRUE;
}

/* a number as text: only what can belong to one, at most width characters */
static BOOL F(number)(struct F(in) *i, int c, int width, BOOL real, char *t, int max, unsigned point)
{
	int n = 0;
	BOOL digits = FALSE, hex = FALSE, dot = FALSE, e = FALSE;
	#define NEXT do { if (n < max) t[n++] = (unsigned)c == point && !IS_DIGIT(c) ? '.' : (char)c; c = --width ? F(get)(i) : -2; } while (0)
	if (c == '-' || c == '+') NEXT;
	if (UCRT_ && real && c > 0 && c < 128 && ((c | 32) == 'i' || (c | 32) == 'n')) {
		const char *word = (c | 32) == 'i' ? "infinity" : "nan";
		int k = 0;
		while (c > 0 && word[k] && (c | 32) == word[k]) { NEXT; k++; }
		if (c != -2) F(back)(i, c);
		t[n] = 0;
		return k == 3 || k == 8;
	}
	if (UCRT_ && real && c == '0') {
		digits = TRUE;
		NEXT;
		if (c == 'x' || c == 'X') { hex = TRUE; digits = FALSE; NEXT; }
	}
	for (; c >= 0; ) {
		if (IS_DIGIT(c) || (hex && !e && c < 128 && IS_HEX(c))) digits = TRUE;
		else if ((unsigned)c == point && !dot && !e) dot = TRUE;
		else if (digits && !e && (c == (hex ? 'p' : 'e') || c == (hex ? 'P' : 'E'))) {
			e = TRUE;
			NEXT;
			if (c == '-' || c == '+') NEXT;
			digits = FALSE;
			continue;
		} else break;
		NEXT;
	}
	#undef NEXT
	if (c != -2) F(back)(i, c);
	t[n] = 0;
	return digits;
}

static BOOL F(whole)(struct F(in) *i, int c, int width, int base, ULONG64 *out)
{
	ULONG64 v = 0;
	BOOL neg = FALSE, digits = FALSE;
	#define NEXT (c = --width ? F(get)(i) : -2)
	if (c == '-' || c == '+') { neg = c == '-'; NEXT; }
	if ((base == 0 || base == 16) && c == '0') {
		digits = TRUE;
		NEXT;
		if (c == 'x' || c == 'X') { base = 16; digits = FALSE; NEXT; }
		else if (!base) base = 8;
	} else if (!base) base = 10;
	for (; c >= 0 && c < 128; NEXT) {
		int d = IS_DIGIT(c) ? c - '0' : IS_HEX(c) ? (c | 32) - 'a' + 10 : 99;
		if (d >= base) break;
		v = v * base + d;
		digits = TRUE;
	}
	#undef NEXT
	if (c != -2) F(back)(i, c);
	*out = neg ? 0 - v : v;
	return digits;
}

/* the set of %[...]; characters above 255 only in a list to look through */
static BOOL F(in_set)(const T *set, const T *end, int c)
{
	for (const T *p = set; p < end; p++) {
		int a = WIDE ? (WCHAR)*p : (BYTE)*p;
		if (p + 2 < end && p[1] == '-') {
			int b = WIDE ? (WCHAR)p[2] : (BYTE)p[2];
			if (a > b) { int t = a; a = b; b = t; }
			if (c >= a && c <= b) return TRUE;
			p += 2;
		} else if (a == c) return TRUE;
	}
	return FALSE;
}

static int F(scan)(struct F(in) *i, ULONG64 opt, const T *f, struct lcdata *l, va_list ap)
{
	int done = 0, c;
	while (*f) {
		if (F(gap)(WIDE ? (WCHAR)*f : (BYTE)*f)) {
			while (*f && F(gap)(WIDE ? (WCHAR)*f : (BYTE)*f)) f++;
			F(back)(i, F(skip)(i));
			continue;
		}
		if (*f != '%' || f[1] == '%') {
			if (*f == '%') { f++; c = F(skip)(i); } else c = F(get)(i);
			if (c != (WIDE ? (int)(WCHAR)*f : (int)(BYTE)*f)) { F(back)(i, c); return c < 0 && !done ? -1 : done; }
			f++;
			continue;
		}
		f++;
		BOOL skip = FALSE, set = FALSE, invert = FALSE;
		int width = 0, size = Z_NONE;
		const T *s0 = NULL, *s1 = NULL;
		if (*f == '*') { skip = TRUE; f++; }
		while (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0');
		for (;; f++) {
			if (*f == 'h') size = size == Z_SHORT ? Z_CHAR : Z_SHORT;
			else if (*f == 'l') size = size == Z_LONG ? Z_64 : Z_LONG;
			else if (*f == 'L') size = Z_LONG;
			else if (*f == 'j' || *f == 'z' || *f == 't') size = Z_64;
			else if (*f == 'w') size = Z_WIDE;
			else if (*f == 'I') {
				if (f[1] == '6' && f[2] == '4') { size = Z_64; f += 2; }
				else if (f[1] == '3' && f[2] == '2') f += 2;
				else size = Z_64;
			} else break;
		}
		unsigned conv = *f;
		if (!conv) break;
		f++;
		if (conv == '[') {
			set = TRUE;
			if (*f == '^') { invert = TRUE; f++; }
			s0 = f;
			if (*f == ']') f++;
			while (*f && *f != ']') f++;
			s1 = f;
			if (*f) f++;
		}
		if (conv == 'n') {
			void *p = skip ? NULL : va_arg(ap, void *);
			if (!p) continue;
			if (size == Z_64) *(LONG64 *)p = i->n; else if (size == Z_SHORT) *(short *)p = i->n; else if (size == Z_CHAR) *(char *)p = i->n; else *(int *)p = i->n;
			continue;
		}
		BOOL text = set || conv == 'c' || conv == 'C' || conv == 's' || conv == 'S';
		c = conv == 'c' || conv == 'C' || set ? F(get)(i) : F(skip)(i);
		if (c < 0) return done ? done : -1;

		if (text) {
			BOOL wide = size == Z_LONG || size == Z_WIDE || size == Z_64 ? TRUE : size == Z_SHORT || size == Z_CHAR ? FALSE
				: conv == 'C' || conv == 'S' ? !WIDE : WIDE ? (opt & SF_LEGACY_WIDE) != 0 : FALSE;
			BOOL chars = conv == 'c' || conv == 'C';
			struct F(place) p = { .l = l, .room = ~(SIZE_T)0 >> 2 };
			if (!skip) {
				void *b = va_arg(ap, void *);
				if (wide) p.w = b; else p.b = b;
				if (opt & SF_SECURE) p.room = va_arg(ap, unsigned);
				if (!chars) { if (!p.room) { errno = ENOMEM; return done; } p.room--; }         /* the final 0 */
			}
			int k = 0;
			if (chars && !width) width = 1;
			BOOL fits = TRUE;
			while (c >= 0) {
				if (set ? F(in_set)(s0, s1, c) == invert : !chars && F(gap)(c)) { F(back)(i, c); break; }
				if (!(fits = F(store)(&p, c))) break;
				if (++k == width) break;
				c = F(get)(i);
			}
			if (!fits) {                    /* the string that did not fit is empty */
				if (p.w) *p.w = 0; else if (p.b) *p.b = 0;
				errno = ENOMEM;
				return done;
			}
			if (!k || (chars && k < width)) return done || k ? done : c < 0 ? -1 : 0;
			if (!skip) {
				if (!chars) { if (p.w) p.w[p.n] = 0; else p.b[p.n] = 0; }
				done++;
			}
			continue;
		}

		int most = width ? width : INT_MAX;
		if (strchr("eEfFgGaA", conv < 128 ? conv : 1)) {
			char t[1200];
			int range;
			if (!F(number)(i, c, most, TRUE, t, sizeof t - 1, l->point)) return done;
			if (skip) continue;
			if (size == Z_LONG || size == Z_64) *va_arg(ap, double *) = float_scan(t, NULL, FALSE, '.', &range);
			else *va_arg(ap, float *) = double_scan_float(t, NULL, FALSE, '.', &range);
			done++;
			continue;
		}
		ULONG64 v;
		int base;
		switch (conv) {
		case 'd': case 'u': base = 10; break;
		case 'i': base = 0; break;
		case 'o': base = 8; break;
		case 'p': size = Z_64;                  /* fall through */
		case 'x': case 'X': base = 16; break;
		default: NEED(!UCRT_, done ? done : -1); return done;
		}
		if (!F(whole)(i, c, most, base, &v)) return done;
		if (skip) continue;
		void *p = va_arg(ap, void *);
		if (size == Z_64) *(ULONG64 *)p = v; else if (size == Z_SHORT) *(USHORT *)p = (USHORT)v; else if (size == Z_CHAR) *(BYTE *)p = (BYTE)v; else *(ULONG *)p = (ULONG)v;
		done++;
	}
	return done;
}
