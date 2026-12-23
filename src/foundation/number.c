/*
 * NSNumber and NSNumberFormatter HLE.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "objc.h"

enum { NUM_TAG = 0x4e554d42, NUM_FMT_TAG = 0x4e464d54 };

/* ---- state ------------------------------------------------------------------------- */

typedef struct {
	uint32_t tag;            /* NUM_TAG */
	char t;                  /* CFNumber storage type: c s i q Q f d */
	int64_t i;               /* c s i q: the value; Q: its 64 bits */
	double d;                /* f (the float's value) and d */
	char *dec;               /* NSDecimalNumber: canonical decimal text (malloc'ed), or NULL */
} num_st;

static const num_st num_zero = { NUM_TAG, 'i', 0, 0, NULL };

static void num_free(void *p)
{
	num_st *s = p;
	free(s->dec);
	free(s);
}

static int num_is_number(id o) { return objc_is_kind(o, CLS("NSNumber")); }

/* the number state of an object; a zero int for anything else (web st()) */
static const num_st *num_get(id o)
{
	if (num_is_number(o)) {
		const num_st *s = objc_state(o);
		if (s && s->tag == NUM_TAG)
			return s;
	}
	return &num_zero;
}

/* a value of an ObjC integer type, canonicalized like CFNumber (web canonical) */
static num_st num_int(char type, int64_t v)
{
	num_st s = num_zero;
	switch (type) {
	case 'c': s.t = 'c'; s.i = (int8_t)(uint8_t)v; break;
	case 'C': s.t = 's'; s.i = (uint8_t)v; break;
	case 's': s.t = 's'; s.i = (int16_t)(uint16_t)v; break;
	case 'S': s.t = 'i'; s.i = (uint16_t)v; break;
	case 'i': s.t = 'i'; s.i = (int32_t)(uint32_t)v; break;
	case 'I': s.t = 'q'; s.i = (uint32_t)v; break;
	default: s.t = 'q'; s.i = v; break;
	}
	return s;
}

static num_st num_u64(uint64_t v)
{
	num_st s = num_zero;
	s.t = v > (uint64_t)INT64_MAX ? 'Q' : 'q';
	s.i = (int64_t)v;
	return s;
}

static num_st num_float(float f)
{
	num_st s = num_zero;
	s.t = 'f';
	s.d = f;
	return s;
}

static num_st num_double(double d)
{
	num_st s = num_zero;
	s.t = 'd';
	s.d = d;
	return s;
}

static id num_new(Class cls, num_st v)   /* +1; takes over v.dec */
{
	id o = objc_alloc(cls);
	num_st *s = malloc(sizeof(*s));
	*s = v;
	objc_set_state(o, s, num_free);
	return o;
}

static id num_init(id self, num_st v)
{
	num_st *s = malloc(sizeof(*s));
	*s = v;
	objc_set_state(self, s, num_free);
	return self;
}

/* the two CFBoolean singletons, made on first use (immortal) */
static id num_bool(int v)
{
	static id bools[2];
	if (!bools[0]) {
		for (int k = 0; k < 2; k++) {
			bools[k] = num_new(CLS("__NSCFBoolean"), num_int('c', k));
			objc_make_immortal(bools[k]);
		}
	}
	return bools[v ? 1 : 0];
}

/* ---- conversions with the C rules of the device (web conv) --------------------------- */

static int num_is_int(const num_st *s) { return s->t != 'f' && s->t != 'd'; }

static double num_as_double(const num_st *s)
{
	if (s->t == 'Q')
		return (double)(uint64_t)s->i;
	return num_is_int(s) ? (double)s->i : s->d;
}

/* vcvt saturates; NaN converts to 0 */
static int32_t num_sat32(double d)
{
	if (isnan(d))
		return 0;
	if (d >= 2147483647.0)
		return INT32_MAX;
	if (d <= -2147483648.0)
		return INT32_MIN;
	return (int32_t)d;
}

static uint32_t num_satu32(double d)
{
	if (isnan(d) || d <= 0)
		return 0;
	if (d >= 4294967295.0)
		return UINT32_MAX;
	return (uint32_t)d;
}

static int64_t num_sat64(double d)
{
	if (isnan(d))
		return 0;
	if (d >= 9223372036854775807.0)
		return INT64_MAX;
	if (d <= -9223372036854775808.0)
		return INT64_MIN;
	return (int64_t)d;
}

static uint64_t num_satu64(double d)
{
	if (isnan(d) || d <= 0)
		return 0;
	if (d >= 18446744073709551615.0)
		return UINT64_MAX;
	return (uint64_t)d;
}

/* the low bits for the 8/16/32-bit accessors: the integer, or the saturated int32 of a float */
static uint64_t num_low(const num_st *s) { return num_is_int(s) ? (uint64_t)s->i : (uint64_t)(uint32_t)num_sat32(s->d); }

/* ---- CF hashing, comparison and text --------------------------------------------------- */

/* _CFHashInt: |i| * HASHFACTOR */
static uint32_t num_hash_int(int32_t i)
{
	uint32_t a = i < 0 ? 0u - (uint32_t)i : (uint32_t)i;
	return a * 2654435761u;
}

/* _CFHashDouble: the rounded integral part times HASHFACTOR plus the scaled
 * fraction; (CFHashCode) of a negative or NaN double is 0 (vcvt.u32 saturates) */
static uint32_t num_hash_double(double d)
{
	if (d < 0)
		d = -d;
	double di = floor(d + 0.5);
	double im = fmod(di, 4294967295.0);
	uint32_t ih = isfinite(im) ? (uint32_t)im * 2654435761u : 0;
	double f = (d - di) * 4294967295.0;
	uint32_t fh = f > 0 ? (uint32_t)floor(f) : 0;
	return ih + fh;
}

static uint32_t num_hash(const num_st *s)
{
	if (s->t == 'c' || s->t == 's' || s->t == 'i')
		return num_hash_int((int32_t)s->i);
	return num_hash_double(num_as_double(s));
}

/* CFNumberCompare: integers exactly; NaN is below everything, two NaNs are equal */
static int num_compare(const num_st *x, const num_st *y)
{
	if (num_is_int(x) && num_is_int(y)) {
		if (x->t == 'Q' || y->t == 'Q') {
			if (x->t != y->t)
				return x->t == 'Q' ? 1 : -1;   /* a Q value is above every signed 64-bit value */
			uint64_t a = (uint64_t)x->i, b = (uint64_t)y->i;
			return a < b ? -1 : a > b;
		}
		return x->i < y->i ? -1 : x->i > y->i;
	}
	double p = num_as_double(x), q = num_as_double(y);
	if (isnan(p) || isnan(q))
		return isnan(p) ? (isnan(q) ? 0 : -1) : 1;
	return p < q ? -1 : p > q;
}

/* -description: the decimal text, or %d / %lld / %0.7g / %0.16g (malloc'ed) */
static char *num_text(const num_st *s)
{
	char buf[64];
	if (s->dec)
		return strdup(s->dec);
	if ((s->t == 'f' || s->t == 'd') && isnan(s->d))
		snprintf(buf, sizeof(buf), "nan");
	else if (s->t == 'f')
		snprintf(buf, sizeof(buf), "%0.7g", s->d);
	else if (s->t == 'd')
		snprintf(buf, sizeof(buf), "%0.16g", s->d);
	else if (s->t == 'Q')
		snprintf(buf, sizeof(buf), "%llu", (unsigned long long)(uint64_t)s->i);
	else
		snprintf(buf, sizeof(buf), "%lld", (long long)s->i);
	return strdup(buf);
}

static id num_string(const num_st *s)   /* autoreleased NSString */
{
	char *t = num_text(s);
	id r = nsstr(t);
	free(t);
	return r;
}

/* JavaScript's String(v): the shortest %.<p>e that reads back as v (the
 * exponent form; NSDecimalNumber's parser makes it canonical) */
static void num_js_text(double v, char *out, size_t size)
{
	if (isnan(v)) {
		snprintf(out, size, "%s", "NaN");
		return;
	}
	if (isinf(v)) {
		snprintf(out, size, "%s", v < 0 ? "-Infinity" : "Infinity");
		return;
	}
	for (int p = 1; p <= 17; p++) {
		snprintf(out, size, "%.*e", p - 1, v);
		if (strtod(out, NULL) == v)
			return;
	}
}

/* ---- NSNumber ------------------------------------------------------------------------- */

/* +numberWithX: (autoreleased, of the receiving class) and -initWithX: for each C type */
#define NUM_FACTORY(name, ctype, value)                                    \
	id nsnum_m_with_##name(id self, SEL _cmd, ctype v)                      \
	{                                                                      \
		(void)_cmd;                                                        \
		return objc_autorelease(num_new(self, value));                     \
	}                                                                      \
	id nsnum_m_init_##name(id self, SEL _cmd, ctype v)                      \
	{                                                                      \
		(void)_cmd;                                                        \
		return num_init(self, value);                                      \
	}

NUM_FACTORY(char, signed char, num_int('c', v))
NUM_FACTORY(uchar, unsigned char, num_int('C', v))
NUM_FACTORY(short, short, num_int('s', v))
NUM_FACTORY(ushort, unsigned short, num_int('S', v))
NUM_FACTORY(int, int, num_int('i', v))            /* also Long and Integer */
NUM_FACTORY(uint, unsigned int, num_int('I', v))  /* also UnsignedLong and UnsignedInteger */
NUM_FACTORY(llong, int64_t, num_int('q', v))
NUM_FACTORY(ullong, uint64_t, num_u64(v))
NUM_FACTORY(float, float, num_float(v))
NUM_FACTORY(double, double, num_double(v))

id nsnum_m_with_bool(id self, SEL _cmd, signed char v)
{
	(void)self;
	(void)_cmd;
	return num_bool(v);
}

/* the placeholder from alloc is released: booleans are the two singletons */
id nsnum_m_init_bool(id self, SEL _cmd, signed char v)
{
	(void)_cmd;
	objc_release(self);
	return num_bool(v);
}

signed char nsnum_m_char_value(id self, SEL _cmd) { (void)_cmd; return (int8_t)(uint8_t)num_low(num_get(self)); }
unsigned char nsnum_m_uchar_value(id self, SEL _cmd) { (void)_cmd; return (uint8_t)num_low(num_get(self)); }
short nsnum_m_short_value(id self, SEL _cmd) { (void)_cmd; return (int16_t)(uint16_t)num_low(num_get(self)); }
unsigned short nsnum_m_ushort_value(id self, SEL _cmd) { (void)_cmd; return (uint16_t)num_low(num_get(self)); }

/* -intValue, -longValue, -integerValue */
int nsnum_m_int_value(id self, SEL _cmd)
{
	(void)_cmd;
	return (int32_t)(uint32_t)num_low(num_get(self));
}

/* -unsignedIntValue, -unsignedLongValue, -unsignedIntegerValue */
unsigned int nsnum_m_uint_value(id self, SEL _cmd)
{
	(void)_cmd;
	const num_st *s = num_get(self);
	return num_is_int(s) ? (uint32_t)s->i : num_satu32(s->d);
}

int64_t nsnum_m_llong_value(id self, SEL _cmd)
{
	(void)_cmd;
	const num_st *s = num_get(self);
	return num_is_int(s) ? s->i : num_sat64(s->d);
}

uint64_t nsnum_m_ullong_value(id self, SEL _cmd)
{
	(void)_cmd;
	const num_st *s = num_get(self);
	return num_is_int(s) ? (uint64_t)s->i : num_satu64(s->d);
}

float nsnum_m_float_value(id self, SEL _cmd) { (void)_cmd; return (float)num_as_double(num_get(self)); }
double nsnum_m_double_value(id self, SEL _cmd) { (void)_cmd; return num_as_double(num_get(self)); }

/* not just the low byte: 256 is YES */
signed char nsnum_m_bool_value(id self, SEL _cmd)
{
	(void)_cmd;
	const num_st *s = num_get(self);
	return num_is_int(s) ? s->i != 0 : s->d != 0;
}

/* -stringValue, -description */
id nsnum_m_description(id self, SEL _cmd)
{
	(void)_cmd;
	return num_string(num_get(self));
}

id nsnum_m_description_locale(id self, SEL _cmd, id locale)
{
	(void)_cmd;
	(void)locale;
	return num_string(num_get(self));
}

int nsnum_m_compare(id self, SEL _cmd, id o)
{
	(void)_cmd;
	if (!num_is_number(o))
		objc_fatal("NSInvalidArgumentException: *** -[__NSCFNumber compare:]: nil argument");
	return num_compare(num_get(self), num_get(o));
}

signed char nsnum_m_is_equal_to_number(id self, SEL _cmd, id o)
{
	(void)_cmd;
	return self == o || (num_is_number(o) && num_compare(num_get(self), num_get(o)) == 0);
}

/* numbers are equal by value: @1, @1.0 and @YES are the same dictionary key */
signed char nsnum_m_is_equal(id self, SEL _cmd, id o)
{
	return nsnum_m_is_equal_to_number(self, _cmd, o);
}

unsigned int nsnum_m_hash(id self, SEL _cmd)
{
	(void)_cmd;
	return num_hash(num_get(self));
}

void *nsnum_m_objc_type(id self, SEL _cmd)
{
	(void)_cmd;
	switch (num_get(self)->t) {
	case 'c': return "c";
	case 's': return "s";
	case 'q': return "q";
	case 'Q': return "Q";
	case 'f': return "f";
	case 'd': return "d";
	default: return "i";
	}
}

void nsnum_m_get_value(id self, SEL _cmd, void *p)
{
	(void)_cmd;
	const num_st *s = num_get(self);
	if (!p)
		return;
	switch (s->t) {
	case 'c': { uint8_t v = (uint8_t)s->i; memcpy(p, &v, 1); break; }
	case 's': { uint16_t v = (uint16_t)s->i; memcpy(p, &v, 2); break; }
	case 'i': { uint32_t v = (uint32_t)s->i; memcpy(p, &v, 4); break; }
	case 'q': case 'Q': memcpy(p, &s->i, 8); break;
	case 'f': { float v = (float)s->d; memcpy(p, &v, 4); break; }
	case 'd': memcpy(p, &s->d, 8); break;
	}
}

id nsnum_m_copy(id self, SEL _cmd, void *zone)
{
	(void)_cmd;
	(void)zone;
	return objc_retain(self);
}

/* ---- NSDecimalNumber: a double plus its canonical decimal text ------------------------------ */

/* JavaScript's \s */
static const char *num_skip_space(const char *p)
{
	for (;;) {
		const uint8_t *u = (const uint8_t *)p;
		if (*u == ' ' || (*u >= 9 && *u <= 13)) {
			p++;
			continue;
		}
		uint32_t c = 0, n = 0;
		if (u[0] >= 0xc2 && u[0] <= 0xdf && (u[1] & 0xc0) == 0x80) {
			c = ((u[0] & 0x1fu) << 6) | (u[1] & 0x3fu);
			n = 2;
		} else if ((u[0] & 0xf0) == 0xe0 && (u[1] & 0xc0) == 0x80 && (u[2] & 0xc0) == 0x80) {
			c = ((u[0] & 0x0fu) << 12) | ((u[1] & 0x3fu) << 6) | (u[2] & 0x3fu);
			n = 3;
		}
		if (n && (c == 0xa0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200a) || c == 0x2028 || c == 0x2029 ||
		          c == 0x202f || c == 0x205f || c == 0x3000 || c == 0xfeff)) {
			p += n;
			continue;
		}
		return p;
	}
}

static int num_digit(char c) { return c >= '0' && c <= '9'; }

/* web parseDecimal: /^\s*([+-]?)(\d*)(?:\.(\d*))?(?:[eE]([+-]?\d+))?/ to the
 * canonical text (no leading or trailing zeros, no exponent); NULL when
 * there are no digits */
static char *num_parse_decimal(const char *s)
{
	const char *p = num_skip_space(s);
	int neg = 0;
	if (*p == '+' || *p == '-')
		neg = *p++ == '-';
	const char *ip = p;
	while (num_digit(*p))
		p++;
	size_t ni = (size_t)(p - ip), nf = 0;
	const char *fp = p;
	if (*p == '.') {
		fp = ++p;
		while (num_digit(*p))
			p++;
		nf = (size_t)(p - fp);
	}
	if (!ni && !nf)
		return NULL;
	long exp = 0;
	if (*p == 'e' || *p == 'E') {
		const char *q = p + 1;
		int eneg = 0;
		if (*q == '+' || *q == '-')
			eneg = *q++ == '-';
		if (num_digit(*q)) {
			long e = 0;
			for (; num_digit(*q); q++)
				if (e < 1000000)
					e = e * 10 + (*q - '0');
			exp = eneg ? -e : e;
		}
	}
	exp -= (long)nf;
	char *digits = malloc(ni + nf + 1);
	memcpy(digits, ip, ni);
	memcpy(digits + ni, fp, nf);
	digits[ni + nf] = 0;
	const char *d = digits;
	while (*d == '0')
		d++;
	size_t nd = strlen(d);
	if (!nd) {
		free(digits);
		return strdup("0");
	}
	while (d[nd - 1] == '0') {
		nd--;
		exp++;
	}
	if (exp > 4000)
		exp = 4000;
	if (exp < -4000)
		exp = -4000;
	char *out = malloc(nd + (size_t)labs(exp) + 4), *o = out;
	if (neg)
		*o++ = '-';
	if (exp >= 0) {
		memcpy(o, d, nd);
		o += nd;
		memset(o, '0', (size_t)exp);
		o += exp;
	} else if ((size_t)-exp >= nd) {
		*o++ = '0';
		*o++ = '.';
		memset(o, '0', (size_t)-exp - nd);
		o += (size_t)-exp - nd;
		memcpy(o, d, nd);
		o += nd;
	} else {
		size_t k = nd - (size_t)-exp;
		memcpy(o, d, k);
		o += k;
		*o++ = '.';
		memcpy(o, d + k, nd - k);
		o += nd - k;
	}
	*o = 0;
	free(digits);
	return out;
}

/* decimal state of a text; NaN when it has no digits (web decState) */
static num_st num_decimal(const char *text)
{
	num_st s = num_double(0);
	char *dec = text ? num_parse_decimal(text) : NULL;
	if (dec) {
		s.d = strtod(dec, NULL);
		s.dec = dec;
	} else {
		s.d = NAN;
		s.dec = strdup("NaN");
	}
	return s;
}

static num_st num_decimal_of_double(double v)
{
	char t[48];
	num_js_text(v, t, sizeof(t));
	return num_decimal(t);
}

/* +notANumber, +zero, +one: immortal */
static id num_dec_const(int which)
{
	static id c[3];
	static const char *const text[3] = { "NaN", "0", "1" };
	if (!c[which]) {
		c[which] = num_new(CLS("NSDecimalNumber"), num_decimal(text[which]));
		objc_make_immortal(c[which]);
	}
	return c[which];
}

static const char *num_utf8_or_empty(id s)
{
	const char *t = nsstr_utf8(s);
	return t ? t : "";
}

/* the unsigned long long mantissa exactly, then the decimal text */
static num_st num_decimal_mantissa(uint64_t m, short e, signed char neg)
{
	char t[48];
	snprintf(t, sizeof(t), "%s%llue%d", neg ? "-" : "", (unsigned long long)m, (int)e);
	return num_decimal(t);
}

id nsdec_m_with_string(id self, SEL _cmd, id s)
{
	(void)_cmd;
	return objc_autorelease(num_new(self, num_decimal(num_utf8_or_empty(s))));
}

id nsdec_m_with_string_locale(id self, SEL _cmd, id s, id locale)
{
	(void)locale;
	return nsdec_m_with_string(self, _cmd, s);
}

id nsdec_m_with_mantissa(id self, SEL _cmd, uint64_t m, short e, signed char neg)
{
	(void)_cmd;
	return objc_autorelease(num_new(self, num_decimal_mantissa(m, e, neg)));
}

id nsdec_m_init_string(id self, SEL _cmd, id s)
{
	(void)_cmd;
	return num_init(self, num_decimal(num_utf8_or_empty(s)));
}

id nsdec_m_init_mantissa(id self, SEL _cmd, uint64_t m, short e, signed char neg)
{
	(void)_cmd;
	return num_init(self, num_decimal_mantissa(m, e, neg));
}

id nsdec_m_nan(id self, SEL _cmd) { (void)self; (void)_cmd; return num_dec_const(0); }
id nsdec_m_zero(id self, SEL _cmd) { (void)self; (void)_cmd; return num_dec_const(1); }
id nsdec_m_one(id self, SEL _cmd) { (void)self; (void)_cmd; return num_dec_const(2); }

/* -decimalNumberByAdding: / Subtracting: / MultiplyingBy: / DividingBy:, in doubles */
id nsdec_m_arith(id self, SEL _cmd, id o)
{
	double a = num_as_double(num_get(self)), b = num_as_double(num_get(o)), r;
	const char *s = sel_name(_cmd);
	if (!strcmp(s, "decimalNumberByAdding:"))
		r = a + b;
	else if (!strcmp(s, "decimalNumberBySubtracting:"))
		r = a - b;
	else if (!strcmp(s, "decimalNumberByMultiplyingBy:"))
		r = a * b;
	else
		r = a / b;
	return objc_autorelease(num_new(CLS("NSDecimalNumber"), num_decimal_of_double(r)));
}

void *nsdec_m_objc_type(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return "d";
}

/* ---- NSNumberFormatter -------------------------------------------------------------------
 * styles: 0 none, 1 decimal, 2 currency, 3 percent, 4 scientific, 5 spell-out */

typedef struct {
	uint32_t tag;            /* NUM_FMT_TAG */
	unsigned style;
	id locale;               /* retained, or 0 (the current locale) */
	int behavior;            /* the int fields are -1 while unset */
	int max_frac, min_frac, max_int, min_int, group_size, grouping;
	char *group_sep, *dec_sep, *cur_symbol, *cur_code;   /* UTF-8, NULL while unset */
	char *pos_format, *neg_format;
	int rounding, allows_floats, decimals, lenient;
} num_fmt;

static void num_fmt_init(num_fmt *f)
{
	memset(f, 0, sizeof(*f));
	f->tag = NUM_FMT_TAG;
	f->behavior = f->max_frac = f->min_frac = f->max_int = f->min_int = f->group_size = f->grouping = -1;
	f->rounding = f->allows_floats = f->decimals = f->lenient = -1;
}

static void num_fmt_free(void *p)
{
	num_fmt *f = p;
	id l = f->locale;
	f->locale = 0;
	objc_release(l);
	free(f->group_sep);
	free(f->dec_sep);
	free(f->cur_symbol);
	free(f->cur_code);
	free(f->pos_format);
	free(f->neg_format);
	free(f);
}

static num_fmt *num_fmt_new(void)
{
	num_fmt *f = malloc(sizeof(*f));
	num_fmt_init(f);
	return f;
}

static num_fmt *num_fmt_of(id self)
{
	num_fmt *f = objc_state(self);
	if (!f || f->tag != NUM_FMT_TAG) {
		f = num_fmt_new();
		objc_set_state(self, f, num_fmt_free);
	}
	return f;
}

static id num_fmt_locale(const num_fmt *f) { return f->locale ? f->locale : MSG(CLS("NSLocale"), S("currentLocale")); }

/* a string of the locale (NSLocale's -objectForKey: with a kCFLocale*Key), malloc'ed */
static char *num_locale_str(id locale, const char *key, const char *dflt)
{
	id v = locale ? MSG(locale, S("objectForKey:"), nsstr_const(key)) : 0;
	const char *s = nsstr_utf8(v);
	return s ? strdup(s) : dflt ? strdup(dflt) : NULL;
}

/* growable UTF-8 text */
typedef struct { char *s; size_t n, cap; } num_cb;

static void num_cb_add(num_cb *b, const char *s, size_t n)
{
	if (b->n + n + 1 > b->cap) {
		size_t cap = b->cap ? b->cap : 64;
		while (cap < b->n + n + 1)
			cap *= 2;
		b->s = realloc(b->s, cap);
		b->cap = cap;
	}
	memcpy(b->s + b->n, s, n);
	b->n += n;
	b->s[b->n] = 0;
}

static void num_cb_str(num_cb *b, const char *s) { num_cb_add(b, s, strlen(s)); }

/* |v| as roundText starts from: JavaScript's shortest text, with its
 * exponent forms written out (the integer of values from 1e21 on, the
 * toFixed(20) fraction of values below 1e-6); malloc'ed */
static char *num_plain(double v)
{
	char buf[64];
	if (v == 0)
		return strdup("0");
	if (v >= 1e21) {
		char *s = malloc(400);
		snprintf(s, 400, "%.0f", v);
		return s;
	}
	if (v < 1e-6) {
		snprintf(buf, sizeof(buf), "%.20f", v);
		const char *dot = strchr(buf, '.');
		char *s = malloc(strlen(dot) + 2);
		s[0] = '0';
		strcpy(s + 1, dot);
		return s;
	}
	num_js_text(v, buf, sizeof(buf));
	char digits[24];
	int nd = 0;
	const char *q = buf;
	for (; *q && *q != 'e'; q++)
		if (num_digit(*q) && nd < (int)sizeof(digits))
			digits[nd++] = *q;
	int e = *q ? atoi(q + 1) : 0;
	while (nd > 1 && digits[nd - 1] == '0')
		nd--;
	int point = e + 1;   /* digits before the decimal point */
	char *s = malloc((size_t)nd + 32), *o = s;
	if (nd <= point) {
		memcpy(o, digits, (size_t)nd);
		o += nd;
		memset(o, '0', (size_t)(point - nd));
		o += point - nd;
	} else if (point > 0) {
		memcpy(o, digits, (size_t)point);
		o += point;
		*o++ = '.';
		memcpy(o, digits + point, (size_t)(nd - point));
		o += nd - point;
	} else {
		*o++ = '0';
		*o++ = '.';
		memset(o, '0', (size_t)-point);
		o += -point;
		memcpy(o, digits, (size_t)nd);
		o += nd;
	}
	*o = 0;
	return s;
}

/* round the shortest decimal text of |v| half-even to n fraction digits, as
 * ICU does: integer part (no leading zeros) and fraction (no trailing zeros) */
static void num_round_text(double v, int n, char **ip_out, char **fp_out)
{
	char *s = num_plain(fabs(v));
	char *dot = strchr(s, '.');
	const char *fp = dot ? dot + 1 : "";
	if (dot)
		*dot = 0;
	size_t nip = strlen(s), nfp = strlen(fp);
	char *ip, *fr;
	if (n >= 0 && nfp > (size_t)n) {
		size_t nd = nip + (size_t)n;
		char *t = malloc(nd + 2);   /* a leading '0' takes the carry */
		t[0] = '0';
		memcpy(t + 1, s, nip);
		memcpy(t + 1 + nip, fp, (size_t)n);
		t[nd + 1] = 0;
		const char *rest = fp + n;
		int up = rest[0] > '5' || (rest[0] == '5' && (strpbrk(rest + 1, "123456789") || ((t[nd] - '0') & 1)));
		for (size_t i = nd + 1; up && i-- > 0;) {
			if (t[i] == '9') {
				t[i] = '0';
			} else {
				t[i]++;
				up = 0;
			}
		}
		size_t len = nd + 1;
		ip = strndup(t, len - (size_t)n);
		fr = strdup(t + len - (size_t)n);
		free(t);
	} else {
		ip = strdup(s);
		fr = strdup(fp);
	}
	free(s);
	size_t k = 0;
	while (ip[k] == '0' && num_digit(ip[k + 1]))
		k++;
	memmove(ip, ip + k, strlen(ip + k) + 1);
	size_t m = strlen(fr);
	while (m && fr[m - 1] == '0')
		fr[--m] = 0;
	*ip_out = ip;
	*fp_out = fr;
}

static void num_group_digits(num_cb *out, const char *ip, const char *sep, int size)
{
	size_t n = strlen(ip);
	for (size_t i = 0; i < n; i++) {
		if (sep && *sep && size > 0 && i && (n - i) % (size_t)size == 0)
			num_cb_str(out, sep);
		num_cb_add(out, ip + i, 1);
	}
}

static int num_has_nonzero(const char *s) { return strpbrk(s, "123456789") != NULL; }

/* currencies without minor units (Intl's default digits are 0 for them) */
static int num_currency_digits(const char *code)
{
	static const char *const zero[] = { "JPY", "KRW", "VND", "CLP", "ISK", "PYG", "UGX", "XAF", "XOF", "KMF", "RWF" };
	for (size_t i = 0; i < sizeof(zero) / sizeof(zero[0]); i++)
		if (!strcmp(code, zero[i]))
			return 0;
	return 2;
}

static const char *num_currency_symbol(const char *code)
{
	static const char *const table[][2] = { { "USD", "$" }, { "EUR", "\xe2\x82\xac" }, { "JPY", "\xc2\xa5" },
		{ "KRW", "\xe2\x82\xa9" }, { "GBP", "\xc2\xa3" }, { "CNY", "CN\xc2\xa5" }, { "INR", "\xe2\x82\xb9" } };
	for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++)
		if (!strcmp(code, table[i][0]))
			return table[i][1];
	return code;
}

/* fraction digits padded with '0' to at least n (fp is malloc'ed and may move) */
static char *num_pad_fraction(char *fp, int n)
{
	size_t m = strlen(fp);
	if ((int)m >= n)
		return fp;
	fp = realloc(fp, (size_t)n + 1);
	while ((int)m < n)
		fp[m++] = '0';
	fp[m] = 0;
	return fp;
}

/* web formatNumber: the text of v (malloc'ed UTF-8) */
static char *num_format(const num_fmt *f, double v)
{
	id loc = num_fmt_locale(f);
	char *lgroup = num_locale_str(loc, "kCFLocaleGroupingSeparatorKey", ",");
	char *ldec = num_locale_str(loc, "kCFLocaleDecimalSeparatorKey", ".");
	const char *group = f->group_sep ? f->group_sep : lgroup, *dec = f->dec_sep ? f->dec_sep : ldec;
	num_cb out = { 0 };
	char *ip = NULL, *fp = NULL;
	if (isnan(v)) {
		num_cb_str(&out, "NaN");
	} else if (isinf(v)) {
		num_cb_str(&out, v < 0 ? "-\xe2\x88\x9e" : "\xe2\x88\x9e");
	} else if (f->style == 2) {
		/* currency: [-]<symbol><grouped number> with the currency's digits (no ICU patterns) */
		char *code = f->cur_code ? strdup(f->cur_code) : num_locale_str(loc, "kCFLocaleCurrencyCodeKey", "USD");
		char *sym;
		if (f->cur_symbol) {
			sym = strdup(f->cur_symbol);
		} else {
			char *lcode = num_locale_str(loc, "kCFLocaleCurrencyCodeKey", "USD");
			sym = !strcmp(lcode, code) ? num_locale_str(loc, "kCFLocaleCurrencySymbolKey", NULL) : NULL;
			if (!sym)
				sym = strdup(num_currency_symbol(code));
			free(lcode);
		}
		int digits = num_currency_digits(code);
		num_round_text(v, digits, &ip, &fp);
		fp = num_pad_fraction(fp, digits);
		if (v < 0 && (num_has_nonzero(ip) || num_has_nonzero(fp)))
			num_cb_str(&out, "-");
		num_cb_str(&out, sym);
		num_group_digits(&out, ip, group, 3);
		if (*fp) {
			num_cb_str(&out, dec);
			num_cb_str(&out, fp);
		}
		free(code);
		free(sym);
	} else if (f->style == 4) {
		int max = f->max_frac >= 0 ? f->max_frac : 6;
		int e = v == 0 ? 0 : (int)floor(log10(fabs(v)));
		num_round_text(v / pow(10, e), max, &ip, &fp);
		if (strlen(ip) > 1) {   /* rounded up to 10 */
			free(ip);
			free(fp);
			e++;
			num_round_text(v / pow(10, e), max, &ip, &fp);
		}
		char es[16];
		snprintf(es, sizeof(es), "E%d", e);
		if (v < 0)
			num_cb_str(&out, "-");
		num_cb_str(&out, ip);
		if (*fp) {
			num_cb_str(&out, dec);
			num_cb_str(&out, fp);
		}
		num_cb_str(&out, es);
	} else {
		int pct = f->style == 3;
		double x = pct ? v * 100 : v;
		int max = f->max_frac >= 0 ? f->max_frac : (f->style == 1 ? 3 : 0);
		int min = f->min_frac >= 0 ? f->min_frac : 0;
		num_round_text(x, max, &ip, &fp);
		fp = num_pad_fraction(fp, min);
		if (f->min_int >= 0 && (int)strlen(ip) < f->min_int) {
			size_t l = strlen(ip), pad = (size_t)f->min_int - l;
			char *t = malloc((size_t)f->min_int + 1);
			memset(t, '0', pad);
			memcpy(t + pad, ip, l + 1);
			free(ip);
			ip = t;
		}
		int grouping = f->grouping >= 0 ? f->grouping : (f->style == 1 || f->style == 3);
		if (x < 0 && (num_has_nonzero(ip) || num_has_nonzero(fp)))
			num_cb_str(&out, "-");
		num_group_digits(&out, ip, grouping ? group : "", f->group_size >= 0 ? f->group_size : 3);
		if (*fp) {
			num_cb_str(&out, dec);
			num_cb_str(&out, fp);
		}
		if (pct)
			num_cb_str(&out, "%");
	}
	free(ip);
	free(fp);
	free(lgroup);
	free(ldec);
	if (!out.s)
		num_cb_str(&out, "");
	return out.s;
}

/* JavaScript's String.prototype.trim whitespace */
static int num_is_space(uint16_t c)
{
	return (c >= 9 && c <= 13) || c == ' ' || c == 0xa0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200a) || c == 0x2028 ||
	       c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000 || c == 0xfeff;
}

/* /^[+-]?(\d+\.?\d*|\.\d+)([eE][+-]?\d+)?$/ */
static int num_is_number_text(const char *s)
{
	size_t i = 0;
	if (s[i] == '+' || s[i] == '-')
		i++;
	size_t d1 = 0;
	for (; num_digit(s[i]); i++)
		d1++;
	if (d1) {
		if (s[i] == '.')
			for (i++; num_digit(s[i]); i++)
				;
	} else {
		if (s[i] != '.')
			return 0;
		size_t d2 = 0;
		for (i++; num_digit(s[i]); i++)
			d2++;
		if (!d2)
			return 0;
	}
	if (s[i] == 'e' || s[i] == 'E') {
		i++;
		if (s[i] == '+' || s[i] == '-')
			i++;
		size_t d3 = 0;
		for (; num_digit(s[i]); i++)
			d3++;
		if (!d3)
			return 0;
	}
	return s[i] == 0;
}

/* web parseNumber: 1 and *out when the text is a number for the formatter */
static int num_parse(const num_fmt *f, id str, double *out)
{
	static const uint16_t empty[1];
	uint32_t n;
	const uint16_t *c = nsstr_chars(str, &n);
	if (!c) {
		c = empty;
		n = 0;
	}
	uint32_t a = 0, b = n;
	while (a < b && num_is_space(c[a]))
		a++;
	while (b > a && num_is_space(c[b - 1]))
		b--;
	if (f->style == 3 && b > a && c[b - 1] == '%')
		b--;
	id loc = num_fmt_locale(f);
	char *gsep = f->group_sep ? strdup(f->group_sep) : num_locale_str(loc, "kCFLocaleGroupingSeparatorKey", ",");
	char *dsep = f->dec_sep ? strdup(f->dec_sep) : num_locale_str(loc, "kCFLocaleDecimalSeparatorKey", ".");
	uint32_t ng, nd;
	uint16_t *gs = utf8_to_u16(gsep, strlen(gsep), &ng), *ds = utf8_to_u16(dsep, strlen(dsep), &nd);
	free(gsep);
	free(dsep);
	/* every grouping separator goes */
	uint16_t *t = malloc((b - a + 1) * sizeof(uint16_t));
	uint32_t tn = 0;
	for (uint32_t i = a; i < b;) {
		if (ng && i + ng <= b && !memcmp(c + i, gs, ng * sizeof(uint16_t))) {
			i += ng;
			continue;
		}
		t[tn++] = c[i++];
	}
	/* the first decimal separator becomes '.' */
	if (nd && !(nd == 1 && ds[0] == '.')) {
		for (uint32_t i = 0; i + nd <= tn; i++) {
			if (!memcmp(t + i, ds, nd * sizeof(uint16_t))) {
				t[i] = '.';
				memmove(t + i + 1, t + i + nd, (tn - i - nd) * sizeof(uint16_t));
				tn -= nd - 1;
				break;
			}
		}
	}
	free(gs);
	free(ds);
	/* ASCII only; the currency style keeps just digits, '.', 'e', 'E', '+', '-' */
	char *s = malloc(tn + 1);
	uint32_t sn = 0;
	int ok = 1;
	for (uint32_t i = 0; i < tn; i++) {
		uint16_t ch = t[i];
		int numeric = (ch >= '0' && ch <= '9') || ch == '.' || ch == 'e' || ch == 'E' || ch == '+' || ch == '-';
		if (numeric || (f->style != 2 && ch > 0 && ch < 0x80))
			s[sn++] = (char)ch;
		else if (f->style != 2)
			ok = 0;
	}
	s[sn] = 0;
	free(t);
	ok = ok && num_is_number_text(s);
	if (ok) {
		*out = strtod(s, NULL);
		if (f->style == 3)
			*out /= 100;
	}
	free(s);
	return ok;
}

id nsfmt_m_init(id self, SEL _cmd)
{
	(void)_cmd;
	objc_set_state(self, num_fmt_new(), num_fmt_free);
	return self;
}

void nsfmt_m_dealloc(id self, SEL _cmd)
{
	num_fmt *f = objc_state(self);
	if (f && f->tag == NUM_FMT_TAG && f->locale) {
		id l = f->locale;
		f->locale = 0;
		objc_release(l);
	}
	SUPER("NSNumberFormatter", self, _cmd);
}

/* the NSUInteger setters, by selector */
void nsfmt_m_set_uint(id self, SEL _cmd, unsigned int v)
{
	num_fmt *f = num_fmt_of(self);
	const char *s = sel_name(_cmd);
	if (!strcmp(s, "setNumberStyle:"))
		f->style = v;
	else if (!strcmp(s, "setFormatterBehavior:"))
		f->behavior = (int)v;
	else if (!strcmp(s, "setMaximumFractionDigits:"))
		f->max_frac = (int)v;
	else if (!strcmp(s, "setMinimumFractionDigits:"))
		f->min_frac = (int)v;
	else if (!strcmp(s, "setMaximumIntegerDigits:"))
		f->max_int = (int)v;
	else if (!strcmp(s, "setMinimumIntegerDigits:"))
		f->min_int = (int)v;
	else if (!strcmp(s, "setGroupingSize:"))
		f->group_size = (int)v;
	else if (!strcmp(s, "setRoundingMode:"))
		f->rounding = (int)v;
}

/* the BOOL setters, by selector */
void nsfmt_m_set_bool(id self, SEL _cmd, signed char v)
{
	num_fmt *f = num_fmt_of(self);
	const char *s = sel_name(_cmd);
	int b = v != 0;
	if (!strcmp(s, "setUsesGroupingSeparator:"))
		f->grouping = b;
	else if (!strcmp(s, "setAllowsFloats:"))
		f->allows_floats = b;
	else if (!strcmp(s, "setGeneratesDecimalNumbers:"))
		f->decimals = b;
	else if (!strcmp(s, "setLenient:"))
		f->lenient = b;
}

static void num_set_text(char **field, id s, const char *nil_value)
{
	const char *t = nsstr_utf8(s);
	char *v = t ? strdup(t) : nil_value ? strdup(nil_value) : NULL;
	free(*field);
	*field = v;
}

/* the NSString setters, by selector (nil gives ",", ".", "" or unset, as on the web) */
void nsfmt_m_set_string(id self, SEL _cmd, id v)
{
	num_fmt *f = num_fmt_of(self);
	const char *s = sel_name(_cmd);
	if (!strcmp(s, "setGroupingSeparator:"))
		num_set_text(&f->group_sep, v, ",");
	else if (!strcmp(s, "setDecimalSeparator:"))
		num_set_text(&f->dec_sep, v, ".");
	else if (!strcmp(s, "setCurrencySymbol:"))
		num_set_text(&f->cur_symbol, v, "");
	else if (!strcmp(s, "setCurrencyCode:"))
		num_set_text(&f->cur_code, v, NULL);
	else if (!strcmp(s, "setPositiveFormat:"))
		num_set_text(&f->pos_format, v, NULL);
	else if (!strcmp(s, "setNegativeFormat:"))
		num_set_text(&f->neg_format, v, NULL);
}

unsigned int nsfmt_m_number_style(id self, SEL _cmd)
{
	(void)_cmd;
	return num_fmt_of(self)->style;
}

void nsfmt_m_set_locale(id self, SEL _cmd, id l)
{
	(void)_cmd;
	num_fmt *f = num_fmt_of(self);
	objc_retain(l);
	objc_release(f->locale);
	f->locale = l;
}

id nsfmt_m_locale(id self, SEL _cmd)
{
	(void)_cmd;
	return num_fmt_locale(num_fmt_of(self));
}

unsigned int nsfmt_m_formatter_behavior(id self, SEL _cmd)
{
	(void)_cmd;
	num_fmt *f = num_fmt_of(self);
	return f->behavior >= 0 ? (unsigned)f->behavior : 1040;
}

unsigned int nsfmt_m_max_frac(id self, SEL _cmd)
{
	(void)_cmd;
	num_fmt *f = num_fmt_of(self);
	return f->max_frac >= 0 ? (unsigned)f->max_frac : f->style == 1 ? 3 : f->style == 2 ? 2 : 0;
}

unsigned int nsfmt_m_min_frac(id self, SEL _cmd)
{
	(void)_cmd;
	num_fmt *f = num_fmt_of(self);
	return f->min_frac >= 0 ? (unsigned)f->min_frac : f->style == 2 ? 2 : 0;
}

signed char nsfmt_m_uses_grouping(id self, SEL _cmd)
{
	(void)_cmd;
	num_fmt *f = num_fmt_of(self);
	return f->grouping >= 0 ? f->grouping : (f->style == 1 || f->style == 3);
}

id nsfmt_m_grouping_separator(id self, SEL _cmd)
{
	(void)_cmd;
	num_fmt *f = num_fmt_of(self);
	return nsstr(f->group_sep ? f->group_sep : ",");
}

id nsfmt_m_decimal_separator(id self, SEL _cmd)
{
	(void)_cmd;
	num_fmt *f = num_fmt_of(self);
	return nsstr(f->dec_sep ? f->dec_sep : ".");
}

/* -stringFromNumber:, -stringForObjectValue: (nil for anything but a number) */
id nsfmt_m_string_from_number(id self, SEL _cmd, id n)
{
	(void)_cmd;
	if (!num_is_number(n))
		return 0;
	char *t = num_format(num_fmt_of(self), num_as_double(num_get(n)));
	id r = nsstr(t);
	free(t);
	return r;
}

id nsfmt_m_number_from_string(id self, SEL _cmd, id s)
{
	(void)_cmd;
	num_fmt *f = num_fmt_of(self);
	double v;
	if (!num_parse(f, s, &v))
		return 0;
	if (f->decimals > 0)
		return objc_autorelease(num_new(CLS("NSDecimalNumber"), num_decimal_of_double(v)));
	if (v == trunc(v) && fabs(v) < 9007199254740992.0)
		return objc_autorelease(num_new(CLS("NSNumber"), num_int('q', (int64_t)v)));
	return objc_autorelease(num_new(CLS("NSNumber"), num_double(v)));
}

id nsfmt_m_localized_string(id self, SEL _cmd, id n, unsigned int style)
{
	(void)self;
	(void)_cmd;
	if (!num_is_number(n))
		return 0;
	num_fmt f;
	num_fmt_init(&f);
	f.style = style;
	char *t = num_format(&f, num_as_double(num_get(n)));
	id r = nsstr(t);
	free(t);
	return r;
}

void nsfmt_m_set_default_behavior(id self, SEL _cmd, unsigned int v)
{
	(void)self;
	(void)_cmd;
	(void)v;
}
