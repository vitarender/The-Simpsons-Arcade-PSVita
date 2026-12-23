/*
 * Darwin printf/scanf family formatting over iOS argument words.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "format.h"
#include "log.h"
#include "objc.h"

#define FMT_MAX (1 << 20)   /* largest width / precision honoured */
#define POS_MAX 1000        /* largest %n$ position */

/* ---- unit buffers --------------------------------------------------------------- */

typedef struct {
	uint16_t *u;
	uint32_t n, cap;
} ubuf;

static void ub_grow(ubuf *b, uint32_t more)
{
	if (b->n + more <= b->cap)
		return;
	uint32_t cap = b->cap ? b->cap : 64;
	while (cap < b->n + more)
		cap *= 2;
	b->u = realloc(b->u, (cap + 1) * sizeof(uint16_t));
	b->cap = cap;
}

static void ub_put(ubuf *b, uint16_t c)
{
	ub_grow(b, 1);
	b->u[b->n++] = c;
}

static void ub_fill(ubuf *b, uint16_t c, int k)
{
	if (k <= 0)
		return;
	ub_grow(b, (uint32_t)k);
	while (k--)
		b->u[b->n++] = c;
}

static void ub_ascii(ubuf *b, const char *s, uint32_t n)
{
	ub_grow(b, n);
	for (uint32_t i = 0; i < n; i++)
		b->u[b->n++] = (uint8_t)s[i];
}

static void ub_units(ubuf *b, const uint16_t *s, uint32_t n)
{
	if (!n)
		return;
	ub_grow(b, n);
	memcpy(b->u + b->n, s, n * sizeof(uint16_t));
	b->n += n;
}

/* ---- printf: specifications and arguments --------------------------------------- */

enum { F_MINUS = 1, F_PLUS = 2, F_SPACE = 4, F_ALT = 8, F_ZERO = 16 };
enum { A_NONE, A_INT, A_I64, A_DBL, A_PTR };   /* argument kinds */
enum { L_NONE, L_HH, L_H, L_L, L_LL, L_BIGL, L_J, L_Z, L_T };

typedef struct {
	int pos, flags, width, warg, prec, parg, len, kind;
	uint16_t conv;   /* 0: the format ended inside the specification */
	uint32_t end;    /* index after the specification */
} spec;

static int is_digit(uint32_t c) { return c >= '0' && c <= '9'; }

/* Parse one conversion specification; i is the index after '%'. */
static spec parse_spec(const uint16_t *f, uint32_t n, uint32_t i)
{
	spec sp = { 0, 0, -1, 0, -1, 0, L_NONE, A_NONE, 0, i };
	uint32_t j = i, k;
	int v;
	/* %n$ */
	for (k = j, v = 0; k < n && is_digit(f[k]); k++)
		v = v * 10 + (f[k] - '0');
	if (k > j && k < n && f[k] == '$') {
		sp.pos = v;
		j = k + 1;
	}
	for (; j < n; j++) {
		uint16_t c = f[j];
		if (c == '-')
			sp.flags |= F_MINUS;
		else if (c == '+')
			sp.flags |= F_PLUS;
		else if (c == ' ')
			sp.flags |= F_SPACE;
		else if (c == '#')
			sp.flags |= F_ALT;
		else if (c == '0')
			sp.flags |= F_ZERO;
		else if (c != '\'')   /* grouping: no separator in the C locale */
			break;
	}
	if (j < n && f[j] == '*') {
		j++;
		for (k = j, v = 0; k < n && is_digit(f[k]); k++)
			v = v * 10 + (f[k] - '0');
		if (k > j && k < n && f[k] == '$') {
			sp.warg = v;
			j = k + 1;
		} else {
			sp.warg = -1;
		}
	} else {
		for (v = 0, k = j; j < n && is_digit(f[j]); j++)
			v = v * 10 + (f[j] - '0');
		if (j > k)
			sp.width = v;
	}
	if (j < n && f[j] == '.') {
		j++;
		if (j < n && f[j] == '*') {
			j++;
			for (k = j, v = 0; k < n && is_digit(f[k]); k++)
				v = v * 10 + (f[k] - '0');
			if (k > j && k < n && f[k] == '$') {
				sp.parg = v;
				j = k + 1;
			} else {
				sp.parg = -1;
			}
		} else {
			for (v = 0; j < n && is_digit(f[j]); j++)
				v = v * 10 + (f[j] - '0');
			sp.prec = v;
		}
	}
	for (; j < n; j++) {
		uint16_t c = f[j];
		if (c == 'h')
			sp.len = sp.len == L_H ? L_HH : L_H;
		else if (c == 'l')
			sp.len = sp.len == L_L ? L_LL : L_L;
		else if (c == 'q')
			sp.len = L_LL;
		else if (c == 'L')
			sp.len = L_BIGL;
		else if (c == 'j')
			sp.len = L_J;
		else if (c == 'z')
			sp.len = L_Z;
		else if (c == 't')
			sp.len = L_T;
		else
			break;
	}
	uint16_t conv = j < n ? f[j] : 0;
	if (conv == 'D' || conv == 'O' || conv == 'U') {
		if (sp.len == L_NONE)
			sp.len = L_L;
		conv |= 0x20;
	}
	sp.conv = conv;
	sp.end = j < n ? j + 1 : j;
	switch (conv) {
	case 'd': case 'i': case 'o': case 'u': case 'x': case 'X':
		sp.kind = sp.len == L_LL || sp.len == L_J ? A_I64 : A_INT;
		break;
	case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case 'a': case 'A':
		sp.kind = A_DBL;
		break;
	case 'c': case 'C':
		sp.kind = A_INT;
		break;
	case 's': case 'S': case 'p': case 'n': case '@':
		sp.kind = A_PTR;
		break;
	}
	if (sp.width > FMT_MAX)
		sp.width = FMT_MAX;
	if (sp.prec > FMT_MAX)
		sp.prec = FMT_MAX;
	return sp;
}

typedef struct {
	const uint32_t *w;
	uint32_t i;
	uint64_t *pos;   /* values of %n$ positions 1..npos (prescan), or NULL */
	int npos;
} args;

static uint64_t read_arg(args *a, int kind)
{
	uint64_t lo = a->w[a->i++];
	if (kind == A_I64 || kind == A_DBL)
		return lo | (uint64_t)a->w[a->i++] << 32;
	return lo;
}

/* the value at position `pos` (> 0, after a prescan) or the next one */
static uint64_t get_arg(args *a, int pos, int kind)
{
	if (a->pos && pos > 0)
		return pos <= a->npos ? a->pos[pos] : 0;
	return read_arg(a, kind);
}

static uint32_t find_pct(const uint16_t *f, uint32_t n, uint32_t i)
{
	while (i < n && f[i] != '%')
		i++;
	return i;
}

/* /%\d+\$|\*\d+\$/ anywhere in the format */
static int has_positional(const uint16_t *f, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		if (f[i] != '%' && f[i] != '*')
			continue;
		uint32_t j = i + 1;
		while (j < n && is_digit(f[j]))
			j++;
		if (j > i + 1 && j < n && f[j] == '$')
			return 1;
	}
	return 0;
}

/* Positional arguments (%n$): the kinds are collected first, then the word
 * list is read in position order. */
static void prescan(const uint16_t *f, uint32_t n, args *a)
{
	int *kinds = calloc(POS_MAX + 1, sizeof(int)), maxp = 0;
	for (uint32_t i = find_pct(f, n, 0); i < n; i = find_pct(f, n, i)) {
		spec sp = parse_spec(f, n, i + 1);
		i = sp.end;
		if (sp.conv == '%' || sp.conv == 0)
			continue;
		if (sp.warg > 0 && sp.warg <= POS_MAX && !kinds[sp.warg])
			kinds[sp.warg] = A_INT;
		if (sp.parg > 0 && sp.parg <= POS_MAX && !kinds[sp.parg])
			kinds[sp.parg] = A_INT;
		if (sp.pos > 0 && sp.pos <= POS_MAX && sp.kind != A_NONE)
			kinds[sp.pos] = sp.kind;
		int top = sp.pos > sp.warg ? sp.pos : sp.warg;
		if (sp.parg > top)
			top = sp.parg;
		if (top > POS_MAX)
			top = POS_MAX;
		if (top > maxp)
			maxp = top;
	}
	a->pos = calloc(maxp + 1, sizeof(uint64_t));
	a->npos = maxp;
	for (int p = 1; p <= maxp; p++)
		a->pos[p] = read_arg(a, kinds[p] ? kinds[p] : A_INT);
	free(kinds);
}

/* head: sign and 0x prefix, which zero padding goes after. The body is ASCII
 * (a) or units (u). */
static void pad(ubuf *o, const char *a, const uint16_t *u, uint32_t n, int width, int flags, int zero_ok, const char *head)
{
	uint32_t hl = (uint32_t)strlen(head), len = hl + n;
	int fill = width > 0 && (uint32_t)width > len ? width - (int)len : 0;
	if (fill && !(flags & F_MINUS) && !((flags & F_ZERO) && zero_ok))
		ub_fill(o, ' ', fill);
	ub_ascii(o, head, hl);
	if (fill && !(flags & F_MINUS) && (flags & F_ZERO) && zero_ok)
		ub_fill(o, '0', fill);
	if (a)
		ub_ascii(o, a, n);
	else
		ub_units(o, u, n);
	if (fill && (flags & F_MINUS))
		ub_fill(o, ' ', fill);
}

static void pad_ascii(ubuf *o, const char *s, int width, int flags, int zero_ok, const char *head)
{
	pad(o, s, NULL, (uint32_t)strlen(s), width, flags, zero_ok, head);
}

/* ---- integers ------------------------------------------------------------------- */

static int to_base(char *out, uint64_t v, int base, int upper)
{
	const char *dig = upper ? "0123456789ABCDEF" : "0123456789abcdef";
	char tmp[72];
	int k = 0;
	do {
		tmp[k++] = dig[v % (unsigned)base];
		v /= (unsigned)base;
	} while (v);
	for (int i = 0; i < k; i++)
		out[i] = tmp[k - 1 - i];
	out[k] = 0;
	return k;
}

static void fmt_int(ubuf *o, uint64_t raw, const spec *sp, int flags, int width, int prec, int is_signed, int base,
                    int upper)
{
	int neg = 0;
	uint64_t v;
	if (sp->kind == A_I64) {
		v = raw;
		if (is_signed && (int64_t)v < 0) {
			neg = 1;
			v = 0 - v;
		}
	} else {
		int32_t x = (int32_t)(uint32_t)raw;
		if (sp->len == L_HH)
			x = is_signed ? (int8_t)x : (x & 0xff);
		else if (sp->len == L_H)
			x = is_signed ? (int16_t)x : (x & 0xffff);
		if (is_signed && x < 0) {
			neg = 1;
			v = (uint64_t)(-(int64_t)x);
		} else {
			v = is_signed ? (uint64_t)x : (uint64_t)(uint32_t)x;
		}
	}
	int zero = v == 0;
	char dbuf[80], *digits = dbuf + 1;
	int nd = zero && prec == 0 ? (digits[0] = 0, 0) : to_base(digits, v, base, upper);
	char head[4] = "";
	if (neg)
		strcpy(head, "-");
	else if (is_signed && (flags & F_PLUS))
		strcpy(head, "+");
	else if (is_signed && (flags & F_SPACE))
		strcpy(head, " ");
	if (flags & F_ALT) {
		if (base == 8 && digits[0] != '0') {
			*--digits = '0';
			nd++;
		} else if (base == 16 && !zero) {
			strcat(head, upper ? "0X" : "0x");
		}
	}
	int zero_ok = 1;
	if (prec >= 0) {
		zero_ok = 0;
		if (nd < prec) {   /* leading zeros up to the precision */
			char *z = malloc(prec + 1);
			memset(z, '0', prec - nd);
			memcpy(z + prec - nd, digits, nd + 1);
			pad(o, z, NULL, prec, width, flags, 0, head);
			free(z);
			return;
		}
	}
	pad(o, digits, NULL, nd, width, flags, zero_ok, head);
}

/* ---- a small bignum for exact conversions --------------------------------------- */

typedef struct {
	uint32_t *d;   /* little-endian limbs; room for the bound given to big_new */
	int n;         /* used limbs (no leading zero limb) */
} big;

static big big_new(int bits)
{
	big b = { calloc(bits / 32 + 4, sizeof(uint32_t)), 0 };
	return b;
}

static void big_trim(big *b)
{
	while (b->n && !b->d[b->n - 1])
		b->n--;
}

static void big_set64(big *b, uint64_t v)
{
	b->d[0] = (uint32_t)v;
	b->d[1] = (uint32_t)(v >> 32);
	b->n = 2;
	big_trim(b);
}

static void big_mul_add(big *b, uint32_t m, uint32_t add)
{
	uint64_t carry = add;
	for (int i = 0; i < b->n; i++) {
		uint64_t t = (uint64_t)b->d[i] * m + carry;
		b->d[i] = (uint32_t)t;
		carry = t >> 32;
	}
	if (carry)
		b->d[b->n++] = (uint32_t)carry;
}

static const uint32_t POW10[10] = { 1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000 };

static void big_mul_pow10(big *b, int k)
{
	for (; k >= 9; k -= 9)
		big_mul_add(b, POW10[9], 0);
	if (k)
		big_mul_add(b, POW10[k], 0);
}

/* b /= m; returns the remainder */
static uint32_t big_div(big *b, uint32_t m)
{
	uint64_t r = 0;
	for (int i = b->n - 1; i >= 0; i--) {
		uint64_t t = (r << 32) | b->d[i];
		b->d[i] = (uint32_t)(t / m);
		r = t % m;
	}
	big_trim(b);
	return (uint32_t)r;
}

static void big_shl(big *b, int s)
{
	if (!b->n || s <= 0)
		return;
	int w = s >> 5, r = s & 31, n = b->n;
	if (r) {
		b->d[n + w] = b->d[n - 1] >> (32 - r);
		for (int i = n - 1; i > 0; i--)
			b->d[i + w] = (b->d[i] << r) | (b->d[i - 1] >> (32 - r));
		b->d[w] = b->d[0] << r;
	} else {
		for (int i = n - 1; i >= 0; i--)
			b->d[i + w] = b->d[i];
	}
	for (int i = 0; i < w; i++)
		b->d[i] = 0;
	b->n = n + w + (r ? 1 : 0);
	big_trim(b);
}

/* b >>= s; returns 1 when nonzero bits were shifted out */
static int big_shr(big *b, int s)
{
	if (s <= 0 || !b->n)
		return 0;
	int w = s >> 5, r = s & 31, lost = 0;
	if (w >= b->n) {
		b->n = 0;
		return 1;
	}
	for (int i = 0; i < w; i++)
		lost |= b->d[i] != 0;
	if (r)
		lost |= (b->d[w] & ((1u << r) - 1)) != 0;
	int n = b->n - w;
	for (int i = 0; i < n; i++) {
		uint32_t lo = b->d[i + w] >> r;
		uint32_t hi = r && i + w + 1 < b->n ? b->d[i + w + 1] << (32 - r) : 0;
		b->d[i] = lo | hi;
	}
	b->n = n;
	big_trim(b);
	return lost;
}

static void big_inc(big *b)
{
	for (int i = 0; i < b->n; i++)
		if (++b->d[i])
			return;
	b->d[b->n++] = 1;
}

static int big_cmp(const big *a, const big *b)
{
	if (a->n != b->n)
		return a->n < b->n ? -1 : 1;
	for (int i = a->n - 1; i >= 0; i--)
		if (a->d[i] != b->d[i])
			return a->d[i] < b->d[i] ? -1 : 1;
	return 0;
}

/* decimal digits of b (consumed), malloc'ed; "0" for zero */
static char *big_to_dec(big *b, int *len)
{
	int cap = b->n * 10 + 2, k = 0;
	char *tmp = malloc(cap);
	while (b->n) {
		uint32_t r = big_div(b, POW10[9]);
		for (int i = 0; i < 9; i++) {
			tmp[k++] = (char)('0' + r % 10);
			r /= 10;
		}
	}
	while (k > 1 && tmp[k - 1] == '0')
		k--;
	if (!k)
		tmp[k++] = '0';
	char *out = malloc(k + 1);
	for (int i = 0; i < k; i++)
		out[i] = tmp[k - 1 - i];
	out[k] = 0;
	free(tmp);
	if (len)
		*len = k;
	return out;
}

/* x = mant * 2^e2 for finite x > 0 */
static uint64_t decompose(double x, int *e2)
{
	uint64_t bits;
	memcpy(&bits, &x, 8);
	int ex = (int)((bits >> 52) & 0x7ff);
	uint64_t mant = bits & ((1ull << 52) - 1);
	if (ex == 0) {
		*e2 = -1074;
	} else {
		mant |= 1ull << 52;
		*e2 = ex - 1075;
	}
	return mant;
}

/* round_half_even(x * 10^p) for finite x >= 0, as decimal digits (malloc'ed).
 * N2 = floor(2 x 10^p) is computed with a sticky bit for the remainder;
 * chained floor divisions give the same quotient and remainder test. */
static char *scaled(double x, int p, int *len)
{
	if (x == 0) {
		char *z = malloc(2);
		z[0] = '0';
		z[1] = 0;
		*len = 1;
		return z;
	}
	int e2;
	uint64_t mant = decompose(x, &e2);
	big b = big_new(64 + (e2 > 0 ? e2 : 0) + (p > 0 ? 4 * p : 0));
	big_set64(&b, mant);
	big_shl(&b, 1 + (e2 > 0 ? e2 : 0));
	if (p > 0)
		big_mul_pow10(&b, p);
	int sticky = 0;
	if (e2 < 0)
		sticky |= big_shr(&b, -e2);
	for (int q = p < 0 ? -p : 0; q > 0; q -= 9)
		sticky |= big_div(&b, POW10[q >= 9 ? 9 : q]) != 0;
	int half = b.n && (b.d[0] & 1);
	big_shr(&b, 1);
	if (half && (sticky || (b.n && (b.d[0] & 1))))
		big_inc(&b);
	char *s = big_to_dec(&b, len);
	free(b.d);
	return s;
}

/* x (> 0) rounded to p+1 significant digits; *e gets the decimal exponent */
static char *sci_digits(double x, int p, int *e)
{
	int ex = (int)floor(log10(x));
	for (int guard = 0; guard < 6; guard++) {
		int len;
		char *r = scaled(x, p - ex, &len);
		if (r[0] == '0')
			len = 0;
		if (len > p + 1) {
			ex++;
		} else if (len < p + 1) {
			ex--;
		} else {
			*e = ex;
			return r;
		}
		free(r);
	}
	objc_fatal("format: exponent search failed for %a", x);
}

static void exp_str(char *out, int e, int upper)
{
	int a = e < 0 ? -e : e;
	sprintf(out, "%c%c%s%d", upper ? 'E' : 'e', e < 0 ? '-' : '+', a < 10 ? "0" : "", a);
}

/* %f digits: malloc'ed */
static char *fixed_str(double x, int p, int alt)
{
	int len;
	char *s = scaled(x, p, &len);
	if (p == 0) {
		if (alt) {
			s = realloc(s, len + 2);
			strcat(s, ".");
		}
		return s;
	}
	int ilen = len > p ? len - p : 1;
	char *out = malloc(ilen + p + 2);
	if (len <= p) {   /* 0.000ddd */
		out[0] = '0';
		out[1] = '.';
		memset(out + 2, '0', p - len);
		memcpy(out + 2 + p - len, s, len + 1);
	} else {
		memcpy(out, s, ilen);
		out[ilen] = '.';
		memcpy(out + ilen + 1, s + ilen, p + 1);
	}
	free(s);
	return out;
}

/* %a without the 0x prefix: 1.hhhp+d, normalized as FreeBSD's __hdtoa does */
static char *hex_float(double x, int prec, int alt)
{
	char *out = malloc((prec > 13 ? prec : 13) + 32);
	if (x == 0) {
		char *q = out;
		*q++ = '0';
		if (prec > 0) {
			*q++ = '.';
			memset(q, '0', prec);
			q += prec;
		} else if (alt) {
			*q++ = '.';
		}
		strcpy(q, "p+0");
		return out;
	}
	int e2;
	uint64_t mant = decompose(x, &e2);
	int bl = 64 - __builtin_clzll(mant);
	mant <<= 53 - bl;
	int e = e2 - (53 - bl) + 52;   /* x = mant / 2^52 * 2^e, 1 <= mant / 2^52 < 2 */
	uint64_t lead, frac;
	int nd;
	if (prec >= 0 && prec < 13) {
		int drop = 52 - 4 * prec;
		uint64_t q = mant >> drop, r = mant & ((1ull << drop) - 1), half = 1ull << (drop - 1);
		if (r > half || (r == half && (q & 1)))
			q++;
		lead = q >> (4 * prec);
		frac = q & ((1ull << (4 * prec)) - 1);
		nd = prec;
	} else {
		lead = 1;
		frac = mant & ((1ull << 52) - 1);
		nd = 13;
	}
	char fs[16];
	int fl = 0;
	for (int i = nd - 1; i >= 0; i--)
		fs[fl++] = "0123456789abcdef"[(frac >> (4 * i)) & 15];
	if (prec < 0)
		while (fl && fs[fl - 1] == '0')
			fl--;
	char *q = out + sprintf(out, "%llx", (unsigned long long)lead);
	if (fl || alt || prec > 13)
		*q++ = '.';
	memcpy(q, fs, fl);
	q += fl;
	for (int i = fl; i < prec; i++)   /* prec > 13: zeros after the 13 digits */
		*q++ = '0';
	sprintf(q, "p%c%d", e < 0 ? '-' : '+', e < 0 ? -e : e);
	return out;
}

static void strip_zeros(char *s)
{
	size_t n = strlen(s);
	while (n && s[n - 1] == '0')
		s[--n] = 0;
}

static void fmt_float(ubuf *o, double x, uint16_t conv, int flags, int width, int prec)
{
	int upper = conv == 'E' || conv == 'F' || conv == 'G' || conv == 'A';
	int lower = conv | 0x20, alt = (flags & F_ALT) != 0;
	if (isnan(x)) {
		pad_ascii(o, upper ? "NAN" : "nan", width, flags, 0, "");
		return;
	}
	int neg = signbit(x) != 0;
	char head[8] = "";
	if (neg)
		strcpy(head, "-");
	else if (flags & F_PLUS)
		strcpy(head, "+");
	else if (flags & F_SPACE)
		strcpy(head, " ");
	if (neg)
		x = -x;
	if (isinf(x)) {
		pad_ascii(o, upper ? "INF" : "inf", width, flags, 0, head);
		return;
	}
	char *body;
	if (lower == 'f') {
		body = fixed_str(x, prec < 0 ? 6 : prec, alt);
	} else if (lower == 'e') {
		int p = prec < 0 ? 6 : prec, e = 0;
		char *d;
		if (x == 0) {
			d = malloc(p + 2);
			memset(d, '0', p + 1);
			d[p + 1] = 0;
		} else {
			d = sci_digits(x, p, &e);
		}
		body = malloc(p + 16);
		char *q = body;
		*q++ = d[0];
		if (p > 0 || alt)
			*q++ = '.';
		memcpy(q, d + 1, p);
		exp_str(q + p, e, upper);
		free(d);
	} else if (lower == 'g') {
		int P = prec < 0 ? 6 : prec == 0 ? 1 : prec, X = 0;
		char *d;
		if (x == 0) {
			d = malloc(P + 1);
			memset(d, '0', P);
			d[P] = 0;
		} else {
			d = sci_digits(x, P - 1, &X);
		}
		body = malloc(P + (X < 0 ? -X : 0) + 16);
		if (X < -4 || X >= P) {
			char *frac = d + 1;
			if (!alt)
				strip_zeros(frac);
			sprintf(body, "%c%s%s", d[0], *frac || alt ? "." : "", frac);
			exp_str(body + strlen(body), X, upper);
		} else {
			/* the same P significant digits, with the point after digit X+1 */
			char *q = body;
			const char *fp;
			if (X >= 0) {
				memcpy(q, d, X + 1);
				q += X + 1;
				fp = d + X + 1;
			} else {
				*q++ = '0';
				fp = d;
			}
			char *fpart = malloc(strlen(fp) + (X < 0 ? -X : 0) + 1), *w = fpart;
			for (int i = 0; X < 0 && i < -X - 1; i++)
				*w++ = '0';
			strcpy(w, fp);
			if (!alt)
				strip_zeros(fpart);
			if (*fpart || alt)
				*q++ = '.';
			strcpy(q, fpart);
			free(fpart);
		}
		free(d);
	} else {
		body = hex_float(x, prec, alt);
		strcat(head, upper ? "0X" : "0x");
	}
	if (upper)
		for (char *q = body; *q; q++)
			if (*q >= 'a' && *q <= 'z')
				*q -= 32;
	pad_ascii(o, body, width, flags, 1, head);
	free(body);
}

/* ---- the printf engine ------------------------------------------------------------ */

/* MacRoman (the iOS default C string encoding) for NSString's %s, bytes 0x80-0xff */
static const uint16_t macroman[128] = {
	0x00c4, 0x00c5, 0x00c7, 0x00c9, 0x00d1, 0x00d6, 0x00dc, 0x00e1, 0x00e0, 0x00e2, 0x00e4, 0x00e3, 0x00e5, 0x00e7, 0x00e9, 0x00e8,
	0x00ea, 0x00eb, 0x00ed, 0x00ec, 0x00ee, 0x00ef, 0x00f1, 0x00f3, 0x00f2, 0x00f4, 0x00f6, 0x00f5, 0x00fa, 0x00f9, 0x00fb, 0x00fc,
	0x2020, 0x00b0, 0x00a2, 0x00a3, 0x00a7, 0x2022, 0x00b6, 0x00df, 0x00ae, 0x00a9, 0x2122, 0x00b4, 0x00a8, 0x2260, 0x00c6, 0x00d8,
	0x221e, 0x00b1, 0x2264, 0x2265, 0x00a5, 0x00b5, 0x2202, 0x2211, 0x220f, 0x03c0, 0x222b, 0x00aa, 0x00ba, 0x03a9, 0x00e6, 0x00f8,
	0x00bf, 0x00a1, 0x00ac, 0x221a, 0x0192, 0x2248, 0x2206, 0x00ab, 0x00bb, 0x2026, 0x00a0, 0x00c0, 0x00c3, 0x00d5, 0x0152, 0x0153,
	0x2013, 0x2014, 0x201c, 0x201d, 0x2018, 0x2019, 0x00f7, 0x25ca, 0x00ff, 0x0178, 0x2044, 0x20ac, 0x2039, 0x203a, 0xfb01, 0xfb02,
	0x2021, 0x00b7, 0x201a, 0x201e, 0x2030, 0x00c2, 0x00ca, 0x00c1, 0x00cb, 0x00c8, 0x00cd, 0x00ce, 0x00cf, 0x00cc, 0x00d3, 0x00d4,
	0xf8ff, 0x00d2, 0x00da, 0x00db, 0x00d9, 0x0131, 0x02c6, 0x02dc, 0x00af, 0x02d8, 0x02d9, 0x02da, 0x00b8, 0x02dd, 0x02db, 0x02c7,
};

/* %@: -description of anything ("(null)" for nil), as values.js's K.desc */
static void put_description(ubuf *t, id obj)
{
	if (!obj) {
		ub_ascii(t, "(null)", 6);
		return;
	}
	uint32_t n;
	const uint16_t *c = nsstr_chars(obj, &n);
	if (!c) {
		id d = MSG(obj, S("description"));
		c = nsstr_chars(d, &n);
		if (!c) {
			char buf[160];
			int k = d ? snprintf(buf, sizeof(buf), "<%s: 0x%08x>", object_class_name(d), (unsigned)d)
			          : snprintf(buf, sizeof(buf), "(null)");
			ub_ascii(t, buf, (uint32_t)k);
			return;
		}
	}
	ub_units(t, c, n);
}

static void store_int(uint32_t p, uint64_t v, int len)
{
	void *a = (void *)(uintptr_t)p;
	if (!p)
		return;
	if (len == L_HH) {
		uint8_t b = (uint8_t)v;
		memcpy(a, &b, 1);
	} else if (len == L_H) {
		uint16_t h = (uint16_t)v;
		memcpy(a, &h, 2);
	} else if (len == L_LL || len == L_J) {
		memcpy(a, &v, 8);
	} else {
		uint32_t w = (uint32_t)v;
		memcpy(a, &w, 4);
	}
}

/* ns: NSString semantics (%@, %s in MacRoman, %C / %S as UTF-16 unichars);
 * otherwise C (%s bytes, %lc / %ls as 32-bit wchar_t in the C locale). */
static uint16_t *engine(const uint16_t *f, uint32_t n, const uint32_t *va, int ns, uint32_t *out_len, int *failed)
{
	ubuf o = { 0 }, t = { 0 };
	args a = { va, 0, NULL, 0 };
	*failed = 0;
	uint32_t i = find_pct(f, n, 0);
	ub_units(&o, f, i);
	if (i < n && has_positional(f, n))
		prescan(f, n, &a);
	while (i < n) {
		spec sp = parse_spec(f, n, i + 1);
		int flags = sp.flags, width = sp.width, prec = sp.prec;
		if (sp.warg) {
			int64_t w = (int32_t)get_arg(&a, sp.warg, A_INT);
			if (w < 0) {
				flags |= F_MINUS;
				w = -w;
			}
			width = w > FMT_MAX ? FMT_MAX : (int)w;
		}
		if (sp.parg) {
			int32_t p = (int32_t)get_arg(&a, sp.parg, A_INT);
			prec = p < 0 ? -1 : p > FMT_MAX ? FMT_MAX : p;
		}
		t.n = 0;
		switch (sp.conv) {
		case '%':
			pad_ascii(&o, "%", width, flags, 1, "");
			break;
		case 'd': case 'i':
			fmt_int(&o, get_arg(&a, sp.pos, sp.kind), &sp, flags, width, prec, 1, 10, 0);
			break;
		case 'u':
			fmt_int(&o, get_arg(&a, sp.pos, sp.kind), &sp, flags, width, prec, 0, 10, 0);
			break;
		case 'o':
			fmt_int(&o, get_arg(&a, sp.pos, sp.kind), &sp, flags, width, prec, 0, 8, 0);
			break;
		case 'x':
			fmt_int(&o, get_arg(&a, sp.pos, sp.kind), &sp, flags, width, prec, 0, 16, 0);
			break;
		case 'X':
			fmt_int(&o, get_arg(&a, sp.pos, sp.kind), &sp, flags, width, prec, 0, 16, 1);
			break;
		case 'p': {
			uint32_t v = (uint32_t)get_arg(&a, sp.pos, A_PTR);
			char d[16] = "";
			if (!(v == 0 && prec == 0))
				sprintf(d, "%x", (unsigned)v);
			if (prec >= 0 && (int)strlen(d) < prec) {
				char *z = malloc(prec + 1);
				int nd = (int)strlen(d);
				memset(z, '0', prec - nd);
				strcpy(z + prec - nd, d);
				pad_ascii(&o, z, width, flags, 0, "0x");
				free(z);
			} else {
				pad_ascii(&o, d, width, flags, prec < 0, "0x");
			}
			break;
		}
		case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case 'a': case 'A':
			fmt_float(&o, w2d(get_arg(&a, sp.pos, A_DBL)), sp.conv, flags, width, prec);
			break;
		case 'c':
		case 'C': {
			uint32_t c = (uint32_t)get_arg(&a, sp.pos, A_INT);
			if (sp.conv == 'c' && sp.len != L_L) {
				ub_put(&t, (uint16_t)(c & 0xff));
			} else if (ns) {
				ub_put(&t, (uint16_t)c);   /* unichar */
			} else {
				if (c > 255)   /* C locale: EILSEQ */
					goto fail;
				ub_put(&t, (uint16_t)c);
			}
			pad(&o, NULL, t.u, t.n, width, flags, 1, "");
			break;
		}
		case 's':
		case 'S': {
			uint32_t p = (uint32_t)get_arg(&a, sp.pos, A_PTR);
			int wide = sp.conv == 'S' || sp.len == L_L;
			if (!p) {
				ub_ascii(&t, "(null)", 6);
			} else if (wide && ns) {   /* 16-bit unichars */
				for (uint32_t q = p;; q += 2) {
					uint16_t c;
					memcpy(&c, (const void *)(uintptr_t)q, 2);
					if (!c || (prec >= 0 && t.n >= (uint32_t)prec))
						break;
					ub_put(&t, c);
				}
			} else if (wide) {         /* 32-bit wchar_t, C locale */
				for (uint32_t q = p;; q += 4) {
					uint32_t c;
					memcpy(&c, (const void *)(uintptr_t)q, 4);
					if (!c || (prec >= 0 && t.n >= (uint32_t)prec))
						break;
					if (c > 255)
						goto fail;
					ub_put(&t, (uint16_t)c);
				}
			} else {                   /* bytes: latin1 units for C, MacRoman for NSString */
				const uint8_t *b = (const uint8_t *)(uintptr_t)p;
				for (uint32_t k = 0; b[k] && (prec < 0 || k < (uint32_t)prec); k++)
					ub_put(&t, ns && b[k] >= 0x80 ? macroman[b[k] - 0x80] : b[k]);
			}
			if (prec >= 0 && t.n > (uint32_t)prec)
				t.n = (uint32_t)prec;
			pad(&o, NULL, t.u, t.n, width, flags, 1, "");
			break;
		}
		case '@':
			if (ns) {
				put_description(&t, (id)get_arg(&a, sp.pos, A_PTR));
				pad(&o, NULL, t.u, t.n, width, flags, 0, "");
			} else {   /* not a C conversion: prints '@' and takes no argument */
				pad_ascii(&o, "@", width, flags, 1, "");
			}
			break;
		case 'n':
			store_int((uint32_t)get_arg(&a, sp.pos, A_PTR), o.n, sp.len);
			break;
		case 0:   /* a trailing '%' prints nothing */
			break;
		default:  /* "%?" prints ? */
			ub_put(&t, sp.conv);
			pad(&o, NULL, t.u, 1, width, flags, 1, "");
		}
		uint32_t nx = find_pct(f, n, sp.end);
		ub_units(&o, f + sp.end, nx - sp.end);
		i = nx;
	}
	free(t.u);
	free(a.pos);
	ub_grow(&o, 1);
	o.u[o.n] = 0;
	*out_len = o.n;
	return o.u;
fail:
	free(t.u);
	free(a.pos);
	free(o.u);
	*failed = 1;
	*out_len = 0;
	return NULL;
}

/* ---- format.h ----------------------------------------------------------------------- */

char *fmt_c(const char *fmt, const uint32_t *va, int *len)
{
	if (!fmt)
		fmt = "";
	uint32_t n = (uint32_t)strlen(fmt), on;
	uint16_t *f = malloc((n + 1) * sizeof(uint16_t));
	for (uint32_t i = 0; i < n; i++)
		f[i] = (uint8_t)fmt[i];
	int failed;
	uint16_t *u = engine(f, n, va, 0, &on, &failed);
	free(f);
	if (failed) {
		if (len)
			*len = -1;
		return NULL;
	}
	char *out = malloc(on + 1);
	for (uint32_t i = 0; i < on; i++)
		out[i] = (char)u[i];
	out[on] = 0;
	free(u);
	if (len)
		*len = (int)on;
	return out;
}

uint16_t *fmt_ns_u16(const uint16_t *fmt, uint32_t n, const uint32_t *va, uint32_t *out_len)
{
	int failed;
	uint16_t *u = engine(fmt, n, va, 1, out_len, &failed);   /* NSString formats never fail */
	if (!u) {
		u = calloc(1, sizeof(uint16_t));
		*out_len = 0;
	}
	return u;
}

id fmt_ns(id format, const uint32_t *va)
{
	uint32_t n = 0, on;
	const uint16_t *c = nsstr_chars(format, &n);
	/* a copy: -description of an argument may change a mutable format string */
	uint16_t *f = malloc((n + 1) * sizeof(uint16_t));
	if (n)
		memcpy(f, c, n * sizeof(uint16_t));
	uint16_t *u = fmt_ns_u16(f, n, va, &on);
	free(f);
	id s = nsstr_new_u16(u, on, 0);
	free(u);
	return s;
}

/* ---- number parsing (scanf) ------------------------------------------------------------ */

static int is_space(uint8_t c) { return c == ' ' || (c >= 9 && c <= 13); }

static int hex_val(uint8_t c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	c |= 0x20;
	return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* mant * 2^e2 (sticky: nonzero bits below mant's lowest one) rounded to
 * nearest-even with `prec` significant bits, normal exponents emin..emax:
 * format.js's ldexpBig (double) and hexToFloat32 (prec 24) */
static double round_bits(uint64_t mant, int sticky, long e2, int prec, int emin, int emax)
{
	if (!mant)
		return 0.0;
	int bl = 64 - __builtin_clzll(mant);
	long lead = bl - 1 + e2;
	if (lead > emax)
		return INFINITY;
	int keep = prec;
	if (lead < emin) {
		long k = prec - (emin - lead);
		if (k < 0)
			return 0.0;
		keep = (int)k;
	}
	if (keep == 0)   /* [half the smallest subnormal, the smallest subnormal) */
		return mant == 1ull << (bl - 1) && !sticky ? 0.0 : ldexp(1.0, emin - prec + 1);
	int shift = bl - keep;
	if (shift > 0) {
		uint64_t q = mant >> shift, r = mant & ((1ull << shift) - 1), half = 1ull << (shift - 1);
		if (r > half || (r == half && (sticky || (q & 1))))
			q++;
		mant = q;
		e2 += shift;
	}
	return ldexp((double)mant, (int)e2);   /* exact, or an overflow to infinity */
}

/* sign of (decimal text) - x, both positive, x a finite double (format.js compareDecimal) */
static int compare_decimal(const char *t, double x)
{
	const char *p = t;
	int nd = 0, nfp = 0;
	long e10 = 0;
	for (; *p && *p != 'e' && *p != 'E'; p++)
		if (is_digit((uint8_t)*p))
			nd++;
	if (*p == 'e' || *p == 'E') {
		e10 = strtol(p + 1, NULL, 10);
		if (e10 > 1000000)
			e10 = 1000000;
		if (e10 < -1000000)
			e10 = -1000000;
	}
	const char *dot = strchr(t, '.');
	if (dot)
		for (const char *q = dot + 1; is_digit((uint8_t)*q); q++)
			nfp++;
	long scale = e10 - nfp;   /* value = digits * 10^scale */
	int e2;
	uint64_t mant = decompose(x, &e2);
	big l = big_new(4 * nd + 32 + (scale > 0 ? 4 * (int)scale : 0) + (e2 < 0 ? -e2 : 0));
	big r = big_new(64 + (scale < 0 ? 4 * (int)-scale : 0) + (e2 > 0 ? e2 : 0));
	for (const char *q = t; q < p; q++) {
		if (!is_digit((uint8_t)*q))
			continue;
		if (!l.n)
			l.d[l.n++] = (uint32_t)(*q - '0');
		else
			big_mul_add(&l, 10, (uint32_t)(*q - '0'));
		big_trim(&l);
	}
	big_set64(&r, mant);
	if (scale >= 0)
		big_mul_pow10(&l, (int)scale);
	else
		big_mul_pow10(&r, (int)-scale);
	if (e2 >= 0)
		big_shl(&r, e2);
	else
		big_shl(&l, -e2);
	int c = big_cmp(&l, &r);
	free(l.d);
	free(r.d);
	return c;
}

static float bits_f(uint32_t u)
{
	float f;
	memcpy(&f, &u, 4);
	return f;
}

static uint32_t f_bits(float f)
{
	uint32_t u;
	memcpy(&u, &f, 4);
	return u;
}

/* d is the correctly rounded double of the decimal text. (float)d is the
 * correctly rounded float unless d is exactly a midpoint between two floats
 * (doubles represent those exactly); then the exact decimal decides. */
static float decimal_to_float(const char *text, double d)
{
	double a = fabs(d);
	if (!isfinite(a) || a == 0)
		return (float)d;
	float f = (float)a;
	if (!isfinite(f)) {   /* above FLT_MAX: only FLT_MAX + ulp/2 itself is ambiguous */
		const double mid = 3.4028235677973366e38;
		if (a != mid)
			return (float)d;
		float r = compare_decimal(text, mid) < 0 ? 3.4028234663852886e38f : INFINITY;
		return d < 0 ? -r : r;
	}
	float lo = (double)f <= a ? f : bits_f(f_bits(f) - 1);
	float hi = (double)f <= a ? bits_f(f_bits(f) + 1) : f;
	double mid = (double)lo + ((double)hi - (double)lo) / 2;
	if (a != mid)
		return (float)d;
	int c = compare_decimal(text, mid);
	float r = c > 0 ? hi : c < 0 ? lo : (f_bits(lo) & 1) == 0 ? lo : hi;
	return d < 0 ? -r : r;
}

enum { FT_INF = 1, FT_NAN, FT_HEX, FT_DEC };

typedef struct {
	size_t end;
	int kind, neg;
	size_t t0, t1;   /* FT_DEC: the text (digits, '.', exponent) without the sign */
	uint64_t mant;   /* FT_HEX: first 16 significant digits, */
	int sticky;      /* nonzero digits dropped after them, */
	long e2;         /* and the binary exponent of mant's lowest bit */
} ftext;

/* Scan a C floating-point number at s[i] (no leading-space skipping) within
 * `limit` characters (scanf field width): the longest valid prefix, or kind 0. */
static ftext scan_float_text(const uint8_t *s, size_t n, size_t i, size_t limit)
{
	ftext t = { 0 };
	size_t end = limit < n - i ? i + limit : n, j = i;
	if (j < end && (s[j] == '+' || s[j] == '-')) {
		t.neg = s[j] == '-';
		j++;
	}
	char word[9] = "";
	for (size_t k = 0; k < 8 && j + k < end; k++)
		word[k] = (char)(s[j + k] >= 'A' && s[j + k] <= 'Z' ? s[j + k] | 0x20 : s[j + k]);
	if (!strncmp(word, "inf", 3)) {
		t.kind = FT_INF;
		t.end = j + (!strncmp(word, "infinity", 8) ? 8 : 3);
		return t;
	}
	if (!strncmp(word, "nan", 3)) {
		size_t k = j + 3;
		if (k < end && s[k] == '(') {
			size_t q = k + 1;
			while (q < end && (s[q] == '_' || is_digit(s[q]) || ((s[q] | 0x20) >= 'a' && (s[q] | 0x20) <= 'z')))
				q++;
			if (q < end && s[q] == ')')
				k = q + 1;
		}
		t.kind = FT_NAN;
		t.end = k;
		return t;
	}
	if (j + 1 < end && s[j] == '0' && (s[j + 1] == 'x' || s[j + 1] == 'X')) {
		size_t k = j + 2;
		int nip = 0, nfp = 0, ndig = 0, dropped = 0;
		uint64_t mant = 0;
		for (int part = 0; part < 2; part++) {
			if (part == 1) {   /* '.' and the fraction: "0x." alone does not take the dot */
				if (!(k < end && s[k] == '.') || (!nip && !(k + 1 < end && hex_val(s[k + 1]) >= 0)))
					break;
				k++;
			}
			for (; k < end && hex_val(s[k]) >= 0; k++) {
				int d = hex_val(s[k]);
				if (part == 0)
					nip++;
				else
					nfp++;
				if (!mant && !d)
					continue;   /* leading zeros */
				if (ndig < 16) {
					mant = mant << 4 | (uint64_t)d;
					ndig++;
				} else {
					dropped++;
					t.sticky |= d != 0;
				}
			}
		}
		if (nip || nfp) {
			long e = 0;
			size_t ok = k;
			if (k < end && (s[k] == 'p' || s[k] == 'P')) {
				size_t q = k + 1;
				int eneg = 0;
				if (q < end && (s[q] == '+' || s[q] == '-')) {
					eneg = s[q] == '-';
					q++;
				}
				size_t q0 = q;
				long ev = 0;
				while (q < end && is_digit(s[q])) {
					if (q - q0 < 9)   /* format.js: parseInt of the first 9 digits */
						ev = ev * 10 + (s[q] - '0');
					q++;
				}
				if (q > q0) {
					e = (ev > 1000000 ? 1000000 : ev) * (eneg ? -1 : 1);
					ok = q;
				}
			}
			t.kind = FT_HEX;
			t.end = ok;
			t.mant = mant;
			t.e2 = e - 4L * nfp + 4L * dropped;
			return t;
		}
		t.kind = FT_DEC;   /* "0x" without digits: the 0 only */
		t.t0 = j;
		t.t1 = t.end = j + 1;
		return t;
	}
	size_t k = j;
	int any = 0;
	while (k < end && is_digit(s[k])) {
		k++;
		any = 1;
	}
	if (k < end && s[k] == '.') {
		size_t q = k + 1;
		while (q < end && is_digit(s[q]))
			q++;
		if (any || q > k + 1) {
			any = 1;
			k = q;
		}
	}
	if (!any)
		return t;
	if (k < end && (s[k] == 'e' || s[k] == 'E')) {
		size_t q = k + 1;
		if (q < end && (s[q] == '+' || s[q] == '-'))
			q++;
		size_t q0 = q;
		while (q < end && is_digit(s[q]))
			q++;
		if (q > q0)
			k = q;
	}
	t.kind = FT_DEC;
	t.t0 = j;
	t.t1 = t.end = k;
	return t;
}

/* the value of a scanned number: a double, or (single) a correctly rounded float */
static double float_text_value(const uint8_t *s, const ftext *t, int single)
{
	double v;
	if (t->kind == FT_INF) {
		v = INFINITY;
	} else if (t->kind == FT_NAN) {
		v = NAN;
	} else if (t->kind == FT_HEX) {
		v = single ? (double)(float)round_bits(t->mant, t->sticky, t->e2, 24, -126, 127)
		           : round_bits(t->mant, t->sticky, t->e2, 53, -1022, 1023);
	} else {
		size_t n = t->t1 - t->t0;
		char *text = malloc(n + 1);
		memcpy(text, s + t->t0, n);
		text[n] = 0;
		v = strtod(text, NULL);
		if (single)
			v = decimal_to_float(text, v);
		free(text);
	}
	return t->neg ? -v : v;
}

typedef struct {
	int neg, ok, over;   /* over: the magnitude does not fit 64 bits */
	uint64_t mag;
	size_t end;
} iscan;

/* strtol-style scan at s[i] (no space skipping): optional sign, base prefix, digits */
static iscan scan_int(const uint8_t *s, size_t n, size_t i, int base, size_t limit)
{
	iscan r = { 0, 0, 0, 0, i };
	size_t end = limit < n - i ? i + limit : n, j = i;
	int neg = 0;
	if (j < end && (s[j] == '+' || s[j] == '-')) {
		neg = s[j] == '-';
		j++;
	}
	int hex = j + 1 < end && s[j] == '0' && (s[j + 1] == 'x' || s[j + 1] == 'X');
	if ((base == 0 || base == 16) && hex && j + 2 < end && hex_val(s[j + 2]) >= 0) {
		base = 16;
		j += 2;
	} else if (base == 0) {
		base = j < end && s[j] == '0' ? 8 : 10;
	}
	size_t k = j;
	for (; k < end; k++) {
		uint8_t c = s[k];
		int d = is_digit(c) ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'z' ? (c | 0x20) - 'a' + 10 : 99;
		if (d >= base)
			break;
		if (r.mag > (UINT64_MAX - (uint64_t)d) / (uint64_t)base)
			r.over = 1;
		else
			r.mag = r.mag * (uint64_t)base + (uint64_t)d;
	}
	if (k == j)
		return r;
	r.neg = neg;
	r.ok = 1;
	r.end = k;
	return r;
}

/* strtoimax / strtoumax clamping of a scan_int result */
static uint64_t clamp_signed(const iscan *r)
{
	if (r->neg)
		return r->over || r->mag > (1ull << 63) ? (uint64_t)INT64_MIN : 0 - r->mag;
	return r->over || r->mag > (uint64_t)INT64_MAX ? (uint64_t)INT64_MAX : r->mag;
}

static uint64_t clamp_unsigned(const iscan *r)
{
	if (r->over)
		return UINT64_MAX;
	return r->neg ? 0 - r->mag : r->mag;
}

static void store_bytes(uint32_t p, const uint8_t *b, size_t n, int wide, int nul)
{
	uint8_t *q = (uint8_t *)(uintptr_t)p;
	for (size_t k = 0; k < n; k++) {
		if (wide) {
			uint32_t w = b[k];
			memcpy(q + 4 * k, &w, 4);
		} else {
			q[k] = b[k];
		}
	}
	if (nul) {
		if (wide)
			memset(q + 4 * n, 0, 4);
		else
			q[n] = 0;
	}
}

/* sscanf: returns the number of assigned conversions, or -1 when the input
 * ends before the first conversion (as FreeBSD's vfscanf, %n counts as a
 * conversion for that test). */
int scan_c(const char *input, const char *fmt, const uint32_t *va)
{
	const uint8_t *in = (const uint8_t *)(input ? input : ""), *f = (const uint8_t *)(fmt ? fmt : "");
	size_t N = strlen((const char *)in), FN = strlen((const char *)f), ip = 0, i = 0;
	int nassigned = 0, nconv = 0;
	args a = { va, 0, NULL, 0 };
#define INPUT_FAILURE (nconv ? nassigned : -1)
	while (i < FN) {
		uint8_t c = f[i++];
		if (is_space(c)) {
			while (ip < N && is_space(in[ip]))
				ip++;
			continue;
		}
		if (c != '%') {
			if (ip >= N)
				return INPUT_FAILURE;
			if (in[ip] != c)
				return nassigned;
			ip++;
			continue;
		}
		int suppress = 0, len = L_NONE;
		size_t width = 0;
		if (f[i] == '*') {
			suppress = 1;
			i++;
		}
		while (i < FN && is_digit(f[i]))
			width = width * 10 + (f[i++] - '0');
		for (;; i++) {
			uint8_t l = f[i];
			if (l == 'h')
				len = len == L_H ? L_HH : L_H;
			else if (l == 'l')
				len = len == L_L ? L_LL : L_L;
			else if (l == 'q')
				len = L_LL;
			else if (l == 'L')
				len = L_BIGL;
			else if (l == 'j')
				len = L_J;
			else if (l == 'z')
				len = L_Z;
			else if (l == 't')
				len = L_T;
			else
				break;
		}
		if (i >= FN)
			return INPUT_FAILURE;
		uint8_t conv = f[i++];
		if (conv == 'D' || conv == 'O' || conv == 'U') {
			len = L_L;
			conv |= 0x20;
		}
		if (conv == 'n') {
			nconv++;
			if (!suppress)
				store_int((uint32_t)read_arg(&a, A_PTR), ip, len);
			continue;
		}
		if (conv != 'c' && conv != 'C' && conv != '[')
			while (ip < N && is_space(in[ip]))
				ip++;
		if (ip >= N)
			return INPUT_FAILURE;
		if (conv == '%') {
			if (in[ip] != '%')
				return nassigned;
			ip++;
			continue;
		}
		size_t lim = width ? width : SIZE_MAX;
		switch (conv) {
		case 'c':
		case 'C': {
			size_t k = width ? width : 1;
			if (k > N - ip)
				k = N - ip;
			if (!suppress) {
				store_bytes((uint32_t)read_arg(&a, A_PTR), in + ip, k, len == L_L || conv == 'C', 0);
				nassigned++;
			}
			ip += k;
			nconv++;
			break;
		}
		case 's':
		case 'S': {
			size_t k = ip;
			while (k < N && k - ip < lim && !is_space(in[k]))
				k++;
			if (!suppress) {
				store_bytes((uint32_t)read_arg(&a, A_PTR), in + ip, k - ip, len == L_L || conv == 'S', 1);
				nassigned++;
			}
			ip = k;
			nconv++;
			break;
		}
		case '[': {
			uint8_t set[32] = { 0 };
			int neg = 0, first = 1;
			if (f[i] == '^') {
				neg = 1;
				i++;
			}
			while (i < FN && (f[i] != ']' || first)) {
				uint8_t ch = f[i];
				if (f[i + 1] == '-' && i + 2 < FN && f[i + 2] != ']' && f[i + 2] >= ch) {
					for (unsigned q = ch; q <= f[i + 2]; q++)
						set[q >> 3] |= (uint8_t)(1 << (q & 7));
					i += 3;
				} else {
					set[ch >> 3] |= (uint8_t)(1 << (ch & 7));
					i++;
				}
				first = 0;
			}
			i++;   /* ']' */
			size_t k = ip;
			while (k < N && k - ip < lim && ((set[in[k] >> 3] >> (in[k] & 7)) & 1) != neg)
				k++;
			if (k == ip)
				return nassigned;
			if (!suppress) {
				store_bytes((uint32_t)read_arg(&a, A_PTR), in + ip, k - ip, len == L_L, 1);
				nassigned++;
			}
			ip = k;
			nconv++;
			break;
		}
		case 'd': case 'i': case 'o': case 'u': case 'x': case 'X': case 'p': {
			int base = conv == 'd' || conv == 'u' ? 10 : conv == 'i' ? 0 : conv == 'o' ? 8 : 16;
			iscan r = scan_int(in, N, ip, base, lim);
			if (!r.ok)
				return nassigned;
			ip = r.end;
			if (!suppress) {
				uint64_t v = conv == 'd' || conv == 'i' ? clamp_signed(&r) : clamp_unsigned(&r);
				store_int((uint32_t)read_arg(&a, A_PTR), v, conv == 'p' ? L_NONE : len);
				nassigned++;
			}
			nconv++;
			break;
		}
		case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case 'a': case 'A': {
			ftext t = scan_float_text(in, N, ip, lim);
			if (!t.kind)
				return nassigned;
			ip = t.end;
			if (!suppress) {
				uint32_t p = (uint32_t)read_arg(&a, A_PTR);
				if (len == L_L || len == L_BIGL) {
					double d = float_text_value(in, &t, 0);
					memcpy((void *)(uintptr_t)p, &d, 8);
				} else {
					float fv = (float)float_text_value(in, &t, 1);
					memcpy((void *)(uintptr_t)p, &fv, 4);
				}
				nassigned++;
			}
			nconv++;
			break;
		}
		default:
			return nassigned;
		}
	}
#undef INPUT_FAILURE
	return nassigned;
}

/* ---- libSystem: the printf family ---------------------------------------------------- */

/* stdout: complete lines go to the log, the rest waits for its newline */
static char *out_line;
static size_t out_len, out_cap;

static void stdout_write(const char *s, size_t n)
{
	if (out_len + n > out_cap) {
		out_cap = out_cap ? out_cap : 256;
		while (out_cap < out_len + n)
			out_cap *= 2;
		out_line = realloc(out_line, out_cap);
	}
	memcpy(out_line + out_len, s, n);
	out_len += n;
	size_t start = 0;
	for (size_t k = 0; k < out_len; k++) {
		if (out_line[k] != '\n')
			continue;
		tlog_raw(out_line + start, (int)(k + 1 - start));   /* the line with its newline */
		start = k + 1;
	}
	if (start) {
		memmove(out_line, out_line + start, out_len - start);
		out_len -= start;
	}
	if (out_len > 65536) {   /* a runaway line without newlines */
		tlog_raw(out_line, (int)out_len);
		tlog_raw("\n", 1);
		out_len = 0;
	}
}

int hle_printf(void *fmt, const uint32_t *va)
{
	int n;
	char *s = fmt_c(fmt, va, &n);
	if (!s)
		return -1;
	stdout_write(s, (size_t)n);
	free(s);
	return n;
}

int hle_puts(void *str)
{
	const char *s = str ? str : "";
	stdout_write(s, strlen(s));
	stdout_write("\n", 1);
	return 10;   /* write trailing newline last */
}

static int put_c(void *buf, const char *fmt, const uint32_t *va)
{
	int n;
	char *s = fmt_c(fmt, va, &n);
	if (!s)
		return -1;
	memcpy(buf, s, (size_t)n + 1);
	free(s);
	return n;
}

int hle_sprintf(void *buf, void *fmt, const uint32_t *va) { return put_c(buf, fmt, va); }

/* vsprintf(buf, fmt, va_list): on iOS a va_list is a pointer to the words */
int hle_vsprintf(void *buf, void *fmt, void *va) { return put_c(buf, fmt, va); }

int hle_snprintf(void *buf, size_t size, void *fmt, const uint32_t *va)
{
	int n;
	char *s = fmt_c(fmt, va, &n);
	if (!s)
		return -1;
	if (size > 0) {
		size_t k = (size_t)n < size ? (size_t)n : size - 1;
		memcpy(buf, s, k);
		((char *)buf)[k] = 0;
	}
	free(s);
	return n;
}

int hle_sscanf(void *str, void *fmt, const uint32_t *va) { return scan_c(str, fmt, va); }
