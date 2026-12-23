/*
 * NSValue and NSNull HLE.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "objc.h"

enum { VAL_TAG = 0x56414c55 };

#define VAL_T_POINT "{CGPoint=ff}"
#define VAL_T_SIZE "{CGSize=ff}"
#define VAL_T_RECT "{CGRect={CGPoint=ff}{CGSize=ff}}"
#define VAL_T_RANGE "{_NSRange=II}"
#define VAL_T_XFORM "{CGAffineTransform=ffffff}"
#define VAL_T_INSETS "{UIEdgeInsets=ffff}"

/* ---- type encodings: size and alignment of a value (typeLayout) --------------- */

typedef struct { uint32_t size, align; size_t next; } val_layout;

static int val_digit(char c) { return c >= '0' && c <= '9'; }

/* armv7 iOS: 8-byte scalars are 4-byte aligned inside structs */
static val_layout val_type_layout(const char *enc, size_t pos)
{
	size_t len = strlen(enc);
	while (pos < len && strchr("rnNoORVA", enc[pos]))
		pos++;
	char ch = pos < len ? enc[pos++] : 0;
	uint32_t size = 0, align = 1;
	switch (ch) {
	case 'c': case 'C': case 'B':
		size = 1;
		align = 1;
		break;
	case 's': case 'S':
		size = 2;
		align = 2;
		break;
	case 'i': case 'I': case 'l': case 'L': case 'f':
		size = 4;
		align = 4;
		break;
	case 'q': case 'Q': case 'd':
		size = 8;
		align = 4;
		break;
	case '*': case ':': case '#': case '?':
		size = 4;
		align = 4;
		break;
	case '@':
		size = 4;
		align = 4;
		if (pos < len && enc[pos] == '"') {
			const char *q = strchr(enc + pos + 1, '"');
			pos = q ? (size_t)(q - enc) + 1 : len;
		} else if (pos < len && enc[pos] == '?') {
			pos++;
		}
		break;
	case '^': {
		val_layout r = val_type_layout(enc, pos);
		pos = r.next;
		size = 4;
		align = 4;
		break;
	}
	case 'v':
		size = 0;
		align = 1;
		break;
	case '[': {
		uint32_t n = 0;
		while (pos < len && val_digit(enc[pos]))
			n = n * 10 + (uint32_t)(enc[pos++] - '0');
		val_layout el = val_type_layout(enc, pos);
		pos = el.next + 1;   /* ']' */
		size = n * el.size;
		align = el.align;
		break;
	}
	case '{': case '(': {
		char close = ch == '{' ? '}' : ')';
		size_t p = pos;
		while (p < len && enc[p] != '=' && enc[p] != close)
			p++;
		if (p < len && enc[p] == '=') {
			p++;
			while (p < len && enc[p] != close) {
				if (enc[p] == '"') {   /* field name */
					const char *q = strchr(enc + p + 1, '"');
					p = q ? (size_t)(q - enc) + 1 : len;
					continue;
				}
				val_layout f = val_type_layout(enc, p);
				p = f.next;
				if (ch == '{')
					size = (size + f.align - 1) / f.align * f.align + f.size;
				else if (f.size > size)
					size = f.size;
				if (f.align > align)
					align = f.align;
			}
		}
		pos = p + 1;
		size = (size + align - 1) / align * align;
		break;
	}
	case 'b':
		while (pos < len && val_digit(enc[pos]))
			pos++;
		size = 4;
		align = 4;
		break;
	default:
		objc_fatal("foundation: unsupported type encoding '%s'", enc);
	}
	while (pos < len && val_digit(enc[pos]))   /* frame offsets */
		pos++;
	return (val_layout){ size, align, pos };
}

/* objCType strings are interned (they outlive the values that return them) */
typedef struct val_type { struct val_type *next; char s[]; } val_type;
static val_type *val_types;

static const char *val_intern(const char *t)
{
	for (val_type *v = val_types; v; v = v->next)
		if (!strcmp(v->s, t))
			return v->s;
	size_t n = strlen(t);
	val_type *v = malloc(sizeof(*v) + n + 1);
	memcpy(v->s, t, n + 1);
	v->next = val_types;
	val_types = v;
	return v->s;
}

/* ---- NSValue state ---------------------------------------------------------------- */

typedef struct {
	uint32_t tag;            /* VAL_TAG */
	const char *t;           /* interned type encoding */
	uint8_t *b;              /* copy of the bytes */
	uint32_t n;
} val_st;

static void val_free(void *p)
{
	val_st *st = p;
	free(st->b);
	free(st);
}

static val_st *val_state(id o)
{
	val_st *st = objc_state(o);
	return st && st->tag == VAL_TAG ? st : NULL;
}

static val_st *val_make(const char *t, const void *bytes, uint32_t n)
{
	val_st *st = calloc(1, sizeof(*st));
	st->tag = VAL_TAG;
	st->t = val_intern(t);
	st->b = calloc(1, n ? n : 1);
	if (bytes && n)
		memcpy(st->b, bytes, n);
	st->n = n;
	return st;
}

static id val_new(Class cls, const char *t, const void *bytes, uint32_t n)   /* autoreleased */
{
	id o = objc_alloc(cls);
	objc_set_state(o, val_make(t, bytes, n), val_free);
	return objc_autorelease(o);
}

/* the i-th float / word of the bytes (0 beyond them) */
static float val_float(const val_st *st, uint32_t i)
{
	float f = 0;
	if (st && 4 * i + 4 <= st->n)
		memcpy(&f, st->b + 4 * i, 4);
	return f;
}

static uint32_t val_word(const val_st *st, uint32_t i)
{
	uint32_t w = 0;
	if (st && 4 * i + 4 <= st->n)
		memcpy(&w, st->b + 4 * i, 4);
	return w;
}

/* an NSValue that is not an NSNumber (web KIND.VALUE) */
static int val_is_value(id o) { return objc_is_kind(o, CLS("NSValue")) && !objc_is_kind(o, CLS("NSNumber")); }

static int val_equal(id a, id b)
{
	const val_st *x = val_state(a), *y = val_state(b);
	return x && y && !strcmp(x->t, y->t) && x->n == y->n && (!x->n || !memcmp(x->b, y->b, x->n));
}

/* CFHashBytes: the ELF hash */
static uint32_t val_hash_bytes(const uint8_t *p, uint32_t n)
{
	uint32_t h = 0;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t t1 = (h << 4) + p[i], t2 = t1 & 0xf0000000u;
		if (t2)
			t1 ^= t2 >> 24;
		h = t1 & ~t2;
	}
	return h;
}

/* %g of a float (NaN prints without a sign, as on Darwin) */
static void val_g(char *out, size_t size, float f)
{
	if (isnan(f))
		snprintf(out, size, "nan");
	else
		snprintf(out, size, "%g", (double)f);
}

/* -description of an NSValue (iOS 7 formats for the geometry types) */
static void val_describe(const val_st *st, char *out, size_t size)
{
	if (!st) {
		snprintf(out, size, "<>");
		return;
	}
	char v[6][32];
	uint32_t nf = !strcmp(st->t, VAL_T_POINT) || !strcmp(st->t, VAL_T_SIZE) ? 2
	            : !strcmp(st->t, VAL_T_RECT) || !strcmp(st->t, VAL_T_INSETS) ? 4
	            : !strcmp(st->t, VAL_T_XFORM) ? 6 : 0;
	for (uint32_t i = 0; i < nf; i++)
		val_g(v[i], sizeof(v[i]), val_float(st, i));
	if (!strcmp(st->t, VAL_T_POINT))
		snprintf(out, size, "NSPoint: {%s, %s}", v[0], v[1]);
	else if (!strcmp(st->t, VAL_T_SIZE))
		snprintf(out, size, "NSSize: {%s, %s}", v[0], v[1]);
	else if (!strcmp(st->t, VAL_T_RECT))
		snprintf(out, size, "NSRect: {{%s, %s}, {%s, %s}}", v[0], v[1], v[2], v[3]);
	else if (!strcmp(st->t, VAL_T_RANGE))
		snprintf(out, size, "NSRange: {%u, %u}", (unsigned)val_word(st, 0), (unsigned)val_word(st, 1));
	else if (!strcmp(st->t, VAL_T_XFORM))
		snprintf(out, size, "CGAffineTransform: {{%s, %s, %s, %s}, {%s, %s}}", v[0], v[1], v[2], v[3], v[4], v[5]);
	else if (!strcmp(st->t, VAL_T_INSETS))
		snprintf(out, size, "UIEdgeInsets: {%s, %s, %s, %s}", v[0], v[1], v[2], v[3]);
	else {
		size_t k = 0;
		out[k++] = '<';
		for (uint32_t i = 0; i < st->n && k + 4 < size; i++) {
			if (i && i % 4 == 0)
				out[k++] = ' ';
			k += (size_t)snprintf(out + k, size - k, "%02x", (unsigned)st->b[i]);
		}
		out[k++] = '>';
		out[k] = 0;
	}
}

/* ---- NSValue ------------------------------------------------------------------- */

/* +valueWithBytes:objCType: and +value:withObjCType: */
id nsval_m_with_bytes(id self, SEL _cmd, void *p, void *type)
{
	(void)_cmd;
	const char *t = type ? (const char *)type : "v";
	return val_new(self, t, p, val_type_layout(t, 0).size);
}

id nsval_m_init_bytes(id self, SEL _cmd, void *p, void *type)
{
	(void)_cmd;
	const char *t = type ? (const char *)type : "v";
	objc_set_state(self, val_make(t, p, val_type_layout(t, 0).size), val_free);
	return self;
}

id nsval_m_with_pointer(id self, SEL _cmd, void *p)
{
	(void)_cmd;
	uint32_t w = (uint32_t)(uintptr_t)p;
	return val_new(self, "^v", &w, 4);
}

id nsval_m_with_object(id self, SEL _cmd, id o)
{
	(void)_cmd;
	return val_new(self, "@", &o, 4);
}

id nsval_m_with_range(id self, SEL _cmd, NSRange r)
{
	(void)_cmd;
	uint32_t w[2] = { r.location, r.length };
	return val_new(self, VAL_T_RANGE, w, 8);
}

id nsval_m_with_point(id self, SEL _cmd, CGPoint p)
{
	(void)_cmd;
	return val_new(self, VAL_T_POINT, &p, sizeof(p));
}

id nsval_m_with_size(id self, SEL _cmd, CGSize s)
{
	(void)_cmd;
	return val_new(self, VAL_T_SIZE, &s, sizeof(s));
}

id nsval_m_with_rect(id self, SEL _cmd, CGRect r)
{
	(void)_cmd;
	return val_new(self, VAL_T_RECT, &r, sizeof(r));
}

id nsval_m_with_transform(id self, SEL _cmd, CGAffineTransform t)
{
	(void)_cmd;
	return val_new(self, VAL_T_XFORM, &t, sizeof(t));
}

id nsval_m_with_insets(id self, SEL _cmd, UIEdgeInsets e)
{
	(void)_cmd;
	return val_new(self, VAL_T_INSETS, &e, sizeof(e));
}

void nsval_m_get_value(id self, SEL _cmd, void *p)
{
	(void)_cmd;
	const val_st *st = val_state(self);
	if (st && p && st->n)
		memcpy(p, st->b, st->n);
}

void *nsval_m_objc_type(id self, SEL _cmd)
{
	(void)_cmd;
	const val_st *st = val_state(self);
	return (void *)(st ? st->t : val_intern("v"));
}

void *nsval_m_pointer_value(id self, SEL _cmd)
{
	(void)_cmd;
	return (void *)(uintptr_t)val_word(val_state(self), 0);
}

id nsval_m_object_value(id self, SEL _cmd)
{
	(void)_cmd;
	return val_word(val_state(self), 0);
}

NSRange nsval_m_range_value(id self, SEL _cmd)
{
	(void)_cmd;
	const val_st *st = val_state(self);
	return (NSRange){ val_word(st, 0), val_word(st, 1) };
}

CGPoint nsval_m_point_value(id self, SEL _cmd)
{
	(void)_cmd;
	const val_st *st = val_state(self);
	return (CGPoint){ val_float(st, 0), val_float(st, 1) };
}

CGSize nsval_m_size_value(id self, SEL _cmd)
{
	(void)_cmd;
	const val_st *st = val_state(self);
	return (CGSize){ val_float(st, 0), val_float(st, 1) };
}

CGRect nsval_m_rect_value(id self, SEL _cmd)
{
	(void)_cmd;
	const val_st *st = val_state(self);
	return (CGRect){ { val_float(st, 0), val_float(st, 1) }, { val_float(st, 2), val_float(st, 3) } };
}

CGAffineTransform nsval_m_transform_value(id self, SEL _cmd)
{
	(void)_cmd;
	const val_st *st = val_state(self);
	return (CGAffineTransform){ val_float(st, 0), val_float(st, 1), val_float(st, 2),
	                            val_float(st, 3), val_float(st, 4), val_float(st, 5) };
}

UIEdgeInsets nsval_m_insets_value(id self, SEL _cmd)
{
	(void)_cmd;
	const val_st *st = val_state(self);
	return (UIEdgeInsets){ val_float(st, 0), val_float(st, 1), val_float(st, 2), val_float(st, 3) };
}

signed char nsval_m_is_equal_to_value(id self, SEL _cmd, id o)
{
	(void)_cmd;
	return self == o || (val_is_value(o) && val_equal(self, o));
}

signed char nsval_m_is_equal(id self, SEL _cmd, id o)
{
	(void)_cmd;
	if (self == o)
		return 1;
	return o && val_is_value(o) && val_equal(self, o);
}

unsigned int nsval_m_hash(id self, SEL _cmd)
{
	(void)_cmd;
	const val_st *st = val_state(self);
	return st ? val_hash_bytes(st->b, st->n) : 0;
}

id nsval_m_copy(id self, SEL _cmd, void *zone)
{
	(void)_cmd;
	(void)zone;
	return objc_retain(self);
}

id nsval_m_description(id self, SEL _cmd)
{
	(void)_cmd;
	char buf[256];
	val_describe(val_state(self), buf, sizeof(buf));
	return nsstr(buf);
}

/* ---- NSNull: one immortal instance ---------------------------------------------------- */

static id val_null(void)
{
	static id obj;
	if (!obj) {
		obj = objc_alloc(CLS("NSNull"));
		objc_make_immortal(obj);   /* retain / release / dealloc never touch it */
	}
	return obj;
}

/* +null, +alloc */
id nsnull_m_null(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return val_null();
}

/* +allocWithZone: */
id nsnull_m_null_zone(id self, SEL _cmd, void *zone)
{
	(void)self;
	(void)_cmd;
	(void)zone;
	return val_null();
}

/* -init */
id nsnull_m_self(id self, SEL _cmd)
{
	(void)_cmd;
	return self;
}

/* -copyWithZone: */
id nsnull_m_copy(id self, SEL _cmd, void *zone)
{
	(void)_cmd;
	(void)zone;
	return self;
}

/* -description, -debugDescription */
id nsnull_m_description(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return nsstr_const("<null>");
}

/* ---- __NSAutoBuffer ------------------------------------------------------------------ */

/* -release and -dealloc free the block; an instance made with +alloc (it
 * has a retain count) is disposed of like any object instead */
void nsautobuf_m_free(id self, SEL _cmd)
{
	(void)_cmd;
	if (objc_retain_count(self) != 0xffffffffu)
		objc_dispose(self);
	else
		free((void *)(uintptr_t)self);
}

/* -retain, -autorelease */
id nsautobuf_m_self(id self, SEL _cmd)
{
	(void)_cmd;
	return self;
}
