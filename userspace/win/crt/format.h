/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * format.h: formatted output in one width, included by printf.c once for char
 * and once for WCHAR. T is the character type, WIDE 0 or 1, F() names things.
 */

struct F(out) {
	T *p, *end;                     /* place and end of the room */
	SIZE_T total;                   /* characters made, also those without room */
	FILE_ *f;                       /* where buf goes when it is full */
	BOOL bad;
	T buf[512];
};

static void F(flush)(struct F(out) *o)
{
	SIZE_T n = o->p - o->buf;
	if (n && !o->bad && !(WIDE ? put_wides((void *)o->buf, n, o->f) : put_bytes(o->buf, n, o->f) == n)) o->bad = TRUE;
	o->p = o->buf;
}
static void F(put)(struct F(out) *o, T c)
{
	o->total++;
	if (o->p == o->end) { if (!o->f) return; F(flush)(o); }
	*o->p++ = c;
}
static void F(put_n)(struct F(out) *o, const T *s, SIZE_T n)
{
	o->total += n;
	while (n) {
		SIZE_T k = o->end - o->p;
		if (!k) { if (!o->f) return; F(flush)(o); continue; }
		if (k > n) k = n;
		memcpy(o->p, s, k * sizeof(T));
		o->p += k;
		s += k;
		n -= k;
	}
}
static void F(put_ascii)(struct F(out) *o, const char *s, SIZE_T n)
{
	if (sizeof(T) == 1) { F(put_n)(o, (const T *)s, n); return; }
	for (; n; n--) F(put)(o, *s++);
}
static void F(pad)(struct F(out) *o, T c, LONG64 n) { for (; n > 0; n--) F(put)(o, c); }

/* flags, width, precision, size: everything between the % and the letter */
static const T *F(spec)(struct spec *s, const T *f, struct args *a)
{
	*s = (struct spec){ .prec = -1 };
	if (a->list) {                          /* %1$d */
		const T *d = f;
		int n = 0;
		while (*d >= '0' && *d <= '9' && n < 1000) n = n * 10 + (*d++ - '0');
		if (*d == '$' && n) { s->arg = n; f = d + 1; }
	}
	for (;; f++) {
		if (*f == '-') s->flags |= F_LEFT;
		else if (*f == '+') s->flags |= F_PLUS;
		else if (*f == ' ') s->flags |= F_SPACE;
		else if (*f == '#') s->flags |= F_ALT;
		else if (*f == '0') s->flags |= F_ZERO;
		else break;
	}
	for (int k = 0; k < 2; k++) {           /* width, then precision */
		int n = 0;
		if (k) { if (*f != '.') break; f++; }
		if (*f == '*') {
			int at = 0;
			f++;
			if (a->list) { while (*f >= '0' && *f <= '9' && at < 1000) at = at * 10 + (*f++ - '0'); if (*f == '$') f++; }
			n = (int)next_arg(a, K_INT, at).i;
			if (n < 0 && !k) { s->flags |= F_LEFT; n = -n; }
		} else for (; *f >= '0' && *f <= '9'; f++) if (n < 100000000) n = n * 10 + (*f - '0');
		if (k) s->prec = n < 0 ? -1 : n; else s->width = n;
	}
	for (;; f++) {
		if (*f == 'l') s->size = s->size == Z_LONG ? Z_64 : Z_LONG;
		else if (*f == 'h') s->size = s->size == Z_SHORT ? Z_CHAR : Z_SHORT;
		else if (*f == 'I') {
			if (f[1] == '6' && f[2] == '4') { s->size = Z_64; f += 2; }
			else if (f[1] == '3' && f[2] == '2') { s->size = Z_NONE; f += 2; }
			else s->size = Z_64;
		}
		else if (*f == 'j' || *f == 'z' || *f == 't') s->size = Z_64;
		else if (*f == 'w') s->size = Z_WIDE;
		else if (*f == 'L') s->size = Z_NONE;   /* long double is double here */
		else if (*f == 'F' && (f[1] == 's' || f[1] == 'p')) ;     /* far, near: from another time */
		else if (*f == 'N' && (f[1] == 's' || f[1] == 'p')) ;
		else break;
	}
	return f;
}

/* a string of the other width; FALSE when a character has no place in the code page */
static BOOL F(put_other)(struct F(out) *o, const struct spec *s, const void *text, SIZE_T n, struct lcdata *l)
{
	SIZE_T len = 0;
	if (WIDE) {
		const char *b = text;
		WCHAR w;
		for (int pass = 0; pass < 2; pass++) {
			for (SIZE_T i = 0, done = 0; i < n && (s->prec < 0 || done < (SIZE_T)s->prec); done++) {
				int k = mb_to_wide(l, &w, b + i, n - i);
				if (k < 0) { w = (BYTE)b[i]; k = 1; }
				i += k ? k : 1;
				if (pass) F(put)(o, (T)w); else len++;
			}
			if (!pass && !(s->flags & F_LEFT)) F(pad)(o, s->flags & F_ZERO ? '0' : ' ', s->width - (LONG64)len);
		}
	} else {
		const WCHAR *w = text;
		char b[8];
		for (int pass = 0; pass < 2; pass++) {
			SIZE_T done = 0;
			for (SIZE_T i = 0; i < n; i++) {
				int k;
				if (l->cp == CP_UTF8 && l->mb_max > 1 && (w[i] & 0xfc00) == 0xd800 && i + 1 < n && (w[i + 1] & 0xfc00) == 0xdc00) {
					k = WideCharToMultiByte(CP_UTF8, 0, w + i, 2, b, sizeof b, NULL, NULL);
					i++;
				} else k = wide_to_mb(l, b, w[i]);
				if (k < 0) { errno = EILSEQ; return FALSE; }
				if (s->prec >= 0 && done + k > (SIZE_T)s->prec) break;
				done += k;
				if (pass) F(put_ascii)(o, b, k);
			}
			len = done;
			if (!pass && !(s->flags & F_LEFT)) F(pad)(o, s->flags & F_ZERO ? '0' : ' ', s->width - (LONG64)len);
		}
	}
	if (s->flags & F_LEFT) F(pad)(o, ' ', s->width - (LONG64)len);
	return TRUE;
}

static BOOL F(put_text)(struct F(out) *o, const struct spec *s, const void *text, LONG64 n, BOOL wide, struct lcdata *l)
{
	static const T null[] = { '(', 'n', 'u', 'l', 'l', ')', 0 };
	if (!text) { text = null; n = 6; wide = WIDE; }
	if (n < 0 && s->prec < 0) n = wide ? wcslen(text) : strlen(text);
	else if (n < 0) {                       /* the string needs no end when the precision says how much of it counts */
		SIZE_T most = WIDE && !wide ? (SIZE_T)s->prec * l->mb_max : (SIZE_T)s->prec;
		n = wide ? wcsnlen(text, most) : strnlen(text, most);
	}
	if (wide != WIDE) return F(put_other)(o, s, text, n, l);
	if (s->prec >= 0 && n > s->prec) n = s->prec;
	if (!(s->flags & F_LEFT)) F(pad)(o, s->flags & F_ZERO ? '0' : ' ', s->width - n);
	F(put_n)(o, text, n);
	if (s->flags & F_LEFT) F(pad)(o, ' ', s->width - n);
	return TRUE;
}

/* prefix and digits with the padding around and between them */
static void F(put_number)(struct F(out) *o, const struct spec *s, const char *prefix, int np, const char *d, int n, LONG64 zeros)
{
	LONG64 gap = s->width - np - n - zeros;
	if (!(s->flags & (F_LEFT | F_ZERO))) F(pad)(o, ' ', gap);
	F(put_ascii)(o, prefix, np);
	if ((s->flags & (F_LEFT | F_ZERO)) == F_ZERO) F(pad)(o, '0', gap);
	F(pad)(o, '0', zeros);
	F(put_ascii)(o, d, n);
	if (s->flags & F_LEFT) F(pad)(o, ' ', gap);
}

static void F(put_int)(struct F(out) *o, struct spec *s, unsigned conv, struct args *a)
{
	char t[72], prefix[3], *p = t + sizeof t;
	int np = 0, base = conv == 'o' ? 8 : conv == 'x' || conv == 'X' || conv == 'p' ? 16 : 10;
	ULONG64 v;
	if (conv == 'p') { s->size = Z_64; s->prec = 16; }
	if (conv == 'd' || conv == 'i') {
		LONG64 i = next_arg(a, s->size == Z_64 ? K_I64 : K_INT, s->arg).i;
		if (s->size == Z_SHORT) i = (short)i;
		if (s->size == Z_CHAR) i = (signed char)i;
		v = i < 0 ? 0 - (ULONG64)i : (ULONG64)i;
		if (i < 0) prefix[np++] = '-';
		else if (s->flags & F_PLUS) prefix[np++] = '+';
		else if (s->flags & F_SPACE) prefix[np++] = ' ';
	} else {
		v = next_arg(a, s->size == Z_64 ? K_I64 : K_INT, s->arg).i;
		if (s->size != Z_64) v = (ULONG)v;
		if (s->size == Z_SHORT) v = (USHORT)v;
		if (s->size == Z_CHAR) v = (BYTE)v;
		if (base == 16 && (s->flags & F_ALT) && v) { prefix[np++] = '0'; prefix[np++] = conv == 'x' ? 'x' : 'X'; }
	}
	if (base == 10) for (; v; v /= 10) *--p = '0' + v % 10;
	else if (base == 16) for (; v; v >>= 4) *--p = (conv == 'x' ? "0123456789abcdef" : "0123456789ABCDEF")[v & 15];
	else { for (; v; v >>= 3) *--p = '0' + (v & 7); if ((s->flags & F_ALT)) *--p = '0'; }
	int n = t + sizeof t - p;
	if (!n && s->prec) { *--p = '0'; n = 1; }
	if (s->prec >= 0) s->flags &= ~F_ZERO;
	F(put_number)(o, s, prefix, np, p, n, s->prec > n ? s->prec - n : 0);
}

static void F(put_float)(struct F(out) *o, struct spec *s, unsigned conv, struct args *a, ULONG64 opt, struct lcdata *l)
{
	char t[DIGITS_MAX + 40], prefix[4];
	int np = 0, at = -1, dot = -1;
	LONG64 zeros = 0;
	double v = next_arg(a, K_DBL, s->arg).d;
	int n = float_text(v, conv, s, opt, t, &dot, &at, &zeros);
	if (signbit_of(v)) prefix[np++] = '-';
	else if (s->flags & F_PLUS) prefix[np++] = '+';
	else if (s->flags & F_SPACE) prefix[np++] = ' ';
	if ((conv | 32) == 'a' && v - v == 0) { prefix[np++] = '0'; prefix[np++] = conv == 'a' ? 'x' : 'X'; }
	LONG64 gap = s->width - np - n - zeros;
	if (!(s->flags & (F_LEFT | F_ZERO))) F(pad)(o, ' ', gap);
	F(put_ascii)(o, prefix, np);
	if ((s->flags & (F_LEFT | F_ZERO)) == F_ZERO) F(pad)(o, '0', gap);
	int from = 0;
	if (dot >= 0) {
		F(put_ascii)(o, t, dot);
		if (WIDE) F(put)(o, l->point);
		else F(put_ascii)(o, l->conv.decimal_point, strlen(l->conv.decimal_point));
		from = dot + 1;
	}
	if (zeros) { F(put_ascii)(o, t + from, at - from); F(pad)(o, '0', zeros); from = at; }
	F(put_ascii)(o, t + from, n - from);
	if (s->flags & F_LEFT) F(pad)(o, ' ', gap);
}

/* the kinds of all arguments of a format with %1$d, then their values */
static BOOL F(collect)(const T *f, struct args *a, union arg *v)
{
	BYTE kind[MAX_ARGS + 1] = { 0 };
	struct args none = { .list = kind };    /* next_arg notes the kind while v is not there */
	int top = 0;
	while (*f) {
		struct spec s;
		if (*f++ != '%') continue;
		if (*f == '%') { f++; continue; }
		f = F(spec)(&s, f, &none);
		if (!*f || s.arg > MAX_ARGS) return FALSE;
		unsigned c = *f++;
		int k = strchr("diouxXcC", c) ? (s.size == Z_64 ? K_I64 : K_INT) : strchr("eEfFgGaA", c) ? K_DBL : K_PTR;
		if (s.arg) kind[s.arg] = k; else none.plain = TRUE;
	}
	if (none.bad) return FALSE;
	for (int i = 1; i <= MAX_ARGS; i++) if (kind[i]) top = i;
	if (!top) { a->list = NULL; return TRUE; }      /* an ordinary format */
	if (none.plain) return FALSE;                   /* one or the other */
	for (int i = 1; i <= top; i++) v[i] = next_arg(a, kind[i] ? kind[i] : K_INT, 0);
	a->list = kind;
	a->v = v;
	return TRUE;
}

static int F(run)(struct F(out) *o, ULONG64 opt, const T *f, struct lcdata *l, va_list ap)
{
	struct args a = { .ap = ap };
	union arg v[MAX_ARGS + 1];
	if (opt & PF_POSITIONAL) {
		NEED(F(collect)(f, &a, v), -1);
		if (a.v) a.list = (BYTE *)v;            /* only "not NULL" matters from here on */
	}
	for (;;) {
		const T *from = f;
		struct spec s;
		while (*f && *f != '%') f++;
		if (f != from) F(put_n)(o, from, f - from);
		if (!*f) break;
		if (*++f == '%') { F(put)(o, *f++); continue; }
		f = F(spec)(&s, f, &a);
		unsigned c = *f;
		if (!c) { NEED(!UCRT_, -1); break; }
		f++;
		BOOL wide = s.size == Z_LONG || s.size == Z_WIDE || s.size == Z_64 ? TRUE : s.size == Z_SHORT || s.size == Z_CHAR ? FALSE
			: WIDE ? (opt & PF_LEGACY_WIDE) != 0 : FALSE;
		switch (c) {
		case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'p': F(put_int)(o, &s, c, &a); break;
		case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': F(put_float)(o, &s, c, &a, opt, l); break;
		case 'C': if (s.size == Z_NONE) wide = !WIDE;   /* fall through */
		case 'c': {
			int i = (int)next_arg(&a, K_INT, s.arg).i;
			WCHAR w = i;
			char b = i;
			s.prec = -1;
			if (!F(put_text)(o, &s, wide ? (void *)&w : (void *)&b, 1, wide, l)) return -1;
			break;
		}
		case 'S': if (s.size == Z_NONE) wide = !WIDE;   /* fall through */
		case 's': if (!F(put_text)(o, &s, next_arg(&a, K_PTR, s.arg).p, -1, wide, l)) return -1; break;
		case 'Z': {
			const UNICODE_STRING *u = next_arg(&a, K_PTR, s.arg).p;         /* ANSI_STRING has the same shape */
			if (!F(put_text)(o, &s, u ? u->Buffer : NULL, u ? u->Length >> wide : 0, wide, l)) return -1;
			break;
		}
		case 'n': {
			void *p = next_arg(&a, K_PTR, s.arg).p;
			NEED(g_count_output && p, -1);
			if (s.size == Z_64) *(LONG64 *)p = o->total;
			else if (s.size == Z_SHORT) *(short *)p = (short)o->total;
			else if (s.size == Z_CHAR) *(char *)p = (char)o->total;
			else *(int *)p = (int)o->total;
			break;
		}
		default:
			NEED(!UCRT_, -1);
			F(put)(o, c);
		}
	}
	if (o->bad) return -1;
	if (o->total > INT_MAX) return fail(EOVERFLOW);
	return (int)o->total;
}
