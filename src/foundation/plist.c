/*
 * Property list reader and writer (XML, binary, and OpenStep text formats).
 */
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "objc.h"

/* the XML tokenizer and text decoder of xml.c (declared there too: keep the two in step) */
enum { XML_START = 1, XML_END, XML_TEXT, XML_CDATA, XML_COMMENT, XML_PI };
typedef int (*xml_event_fn)(void *ctx, int kind, const char *name, const char *text, uint32_t len,
                            const char *const *attrs, int nattrs);
int xml_tokenize(const char *text, uint32_t n, xml_event_fn fn, void *ctx, int *line, int *col, char *msg,
                 uint32_t msg_size);
char *xml_text_utf8(const uint8_t *bytes, uint32_t n, uint32_t *out_len);

#define REF_DATE 978307200.0   /* 2001-01-01 00:00:00 UTC in Unix seconds */
#define MAX_DEPTH 512

enum { FMT_OPENSTEP = 1, FMT_XML = 100, FMT_BINARY = 200 };
enum { MUT_NONE = 0, MUT_CONTAINERS = 1, MUT_LEAVES = 2 };

/* ---- the tree ------------------------------------------------------------------------ */

typedef struct pnode pnode;
struct pnode {
	char t;              /* s i r b d D a o, 'n' null (binary 0x00), 'P' a <plist> element */
	uint8_t f32;         /* real: a float */
	uint8_t u;           /* integer: unsigned (the bits are a uint64) */
	uint8_t key;         /* string: an XML <key> */
	uint32_t n;          /* string: UTF-16 units; data: bytes; array: items; dictionary: pairs */
	int32_t ref;         /* binary writer: object number */
	union {
		int64_t i;
		double r;
		int b;
		uint16_t *s;
		uint8_t *d;
		pnode **kids;    /* array, <plist>: n items; dictionary: n keys (strings), then n values */
	} v;
};

typedef struct {
	char msg[256];
} perr;

static void *fail(perr *e, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void *fail(perr *e, const char *fmt, ...)
{
	if (!e->msg[0]) {   /* the first error wins */
		va_list ap;
		va_start(ap, fmt);
		vsnprintf(e->msg, sizeof(e->msg), fmt, ap);
		va_end(ap);
	}
	return NULL;
}

static pnode *node(char t)
{
	pnode *n = calloc(1, sizeof(*n));
	n->t = t;
	return n;
}

static void node_free(pnode *n)
{
	if (!n)
		return;
	if (n->t == 's') {
		free(n->v.s);
	} else if (n->t == 'D') {
		free(n->v.d);
	} else if (n->t == 'a' || n->t == 'o' || n->t == 'P') {
		uint32_t count = n->t == 'o' ? 2 * n->n : n->n;
		for (uint32_t k = 0; k < count; k++)
			node_free(n->v.kids[k]);
		free(n->v.kids);
	}
	free(n);
}

/* a string node owning the units */
static pnode *str_take(uint16_t *u, uint32_t len)
{
	pnode *n = node('s');
	n->v.s = u;
	n->n = len;
	return n;
}

static pnode *str_copy(const uint16_t *u, uint32_t len)
{
	uint16_t *c = malloc((len + 1) * sizeof(uint16_t));
	if (len)
		memcpy(c, u, len * sizeof(uint16_t));
	c[len] = 0;
	return str_take(c, len);
}

static pnode *str_utf8(const char *s, uint32_t len)
{
	uint32_t n;
	uint16_t *u = utf8_to_u16(s, len, &n);
	return str_take(u, n);
}

static pnode *int_node(uint64_t bits, int u)
{
	pnode *n = node('i');
	n->v.i = (int64_t)bits;
	n->u = u != 0;
	return n;
}

static pnode *real_node(double v, int f32)
{
	pnode *n = node('r');
	n->v.r = v;
	n->f32 = f32 != 0;
	return n;
}

/* growable list of nodes */
typedef struct {
	pnode **v;
	uint32_t n, cap;
} nvec;

static void nvec_push(nvec *l, pnode *x)
{
	if (l->n == l->cap) {
		l->cap = l->cap ? l->cap * 2 : 8;
		l->v = realloc(l->v, l->cap * sizeof(pnode *));
	}
	l->v[l->n++] = x;
}

static void nvec_free(nvec *l)
{
	for (uint32_t k = 0; k < l->n; k++)
		node_free(l->v[k]);
	free(l->v);
	l->v = NULL;
	l->n = l->cap = 0;
}

/* a container node taking the list */
static pnode *container(char t, nvec *l, uint32_t n)
{
	pnode *c = node(t);
	c->v.kids = l->v;
	c->n = n;
	l->v = NULL;
	l->n = l->cap = 0;
	return c;
}

/* a dictionary from separate key and value lists (same length), taking both */
static pnode *dict_node(nvec *keys, nvec *vals)
{
	uint32_t n = keys->n;
	for (uint32_t k = 0; k < n; k++)
		nvec_push(keys, vals->v[k]);
	free(vals->v);
	vals->v = NULL;
	vals->n = vals->cap = 0;
	return container('o', keys, n);
}

/* ---- dates ------------------------------------------------------------------------------ */

static int64_t days_from_civil(int64_t y, unsigned m, unsigned d)
{
	y -= m <= 2;
	int64_t era = (y >= 0 ? y : y - 399) / 400;
	unsigned yoe = (unsigned)(y - era * 400);
	unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
	unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + (int64_t)doe - 719468;
}

static void civil_from_days(int64_t z, int64_t *y, unsigned *m, unsigned *d)
{
	z += 719468;
	int64_t era = (z >= 0 ? z : z - 146096) / 146097;
	unsigned doe = (unsigned)(z - era * 146097);
	unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	unsigned mp = (5 * doy + 2) / 153;
	*d = doy - (153 * mp + 2) / 5 + 1;
	*m = mp < 10 ? mp + 3 : mp - 9;
	*y = (int64_t)yoe + era * 400 + (*m <= 2);
}

/* ---- base64 ------------------------------------------------------------------------------ */

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int b64_value(uint8_t c)
{
	if (c >= 'A' && c <= 'Z')
		return c - 'A';
	if (c >= 'a' && c <= 'z')
		return c - 'a' + 26;
	if (c >= '0' && c <= '9')
		return c - '0' + 52;
	return c == '+' ? 62 : c == '/' ? 63 : -1;
}

/* lenient decoding (other characters are skipped); NULL for data after padding */
static uint8_t *b64_decode(const char *s, uint32_t n, uint32_t *out_len)
{
	uint8_t *out = malloc(n / 4 * 3 + 4);
	uint32_t acc = 0, bits = 0, pad = 0, k = 0;
	for (uint32_t i = 0; i < n; i++) {
		uint8_t c = (uint8_t)s[i];
		if (c == '=') {
			pad++;
			continue;
		}
		int v = b64_value(c);
		if (v < 0)
			continue;
		if (pad) {
			free(out);
			return NULL;
		}
		acc = ((acc << 6) | (uint32_t)v) & 0xffffff;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out[k++] = (uint8_t)(acc >> bits);
		}
	}
	*out_len = k;
	return out;
}

/* ---- text buffer ------------------------------------------------------------------------- */

typedef struct {
	char *p;
	uint32_t n, cap;
} sbuf;

static void sb_put(sbuf *b, const void *s, uint32_t n)
{
	if (b->n + n + 1 > b->cap) {
		uint32_t cap = b->cap ? b->cap : 1024;
		while (cap < b->n + n + 1)
			cap *= 2;
		b->p = realloc(b->p, cap);
		b->cap = cap;
	}
	memcpy(b->p + b->n, s, n);
	b->n += n;
	b->p[b->n] = 0;
}

static void sb_str(sbuf *b, const char *s) { sb_put(b, s, (uint32_t)strlen(s)); }

static void sb_fmt(sbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sb_fmt(sbuf *b, const char *fmt, ...)
{
	char tmp[128];
	va_list ap;
	va_start(ap, fmt);
	int k = vsnprintf(tmp, sizeof(tmp), fmt, ap);
	va_end(ap);
	if (k > 0)
		sb_put(b, tmp, (uint32_t)k < sizeof(tmp) ? (uint32_t)k : (uint32_t)sizeof(tmp) - 1);
}

static void sb_tabs(sbuf *b, int depth)
{
	for (int k = 0; k < depth; k++)
		sb_put(b, "\t", 1);
}

/* ==== binary (bplist00) ===================================================================== */

typedef struct {
	const uint8_t *b;
	uint32_t end;          /* the trailer's offset: objects and the offset table lie before it */
	uint32_t num, table;
	unsigned off_size, ref_size;
	uint8_t *busy;
	perr *e;
} bin_reader;

static uint64_t be(const uint8_t *p, unsigned size)
{
	uint64_t v = 0;
	for (unsigned k = 0; k < size; k++)
		v = v << 8 | p[k];
	return v;
}

static int bin_room(const bin_reader *r, uint32_t at, uint64_t bytes) { return (uint64_t)at + bytes <= r->end; }

/* the length of an object with marker low nibble `low` at p, and where its contents start */
static int bin_length(bin_reader *r, uint32_t p, unsigned low, uint32_t *len, uint32_t *start)
{
	if (low != 15) {
		*len = low;
		*start = p + 1;
		return 1;
	}
	if (!bin_room(r, p, 2))
		return !!fail(r->e, "plist: truncated object");
	uint8_t mk = r->b[p + 1];
	unsigned size = 1u << (mk & 15);
	if ((mk & 0xf0) != 0x10 || size > 8)
		return !!fail(r->e, "plist: bad length marker");
	if (!bin_room(r, p + 2, size))
		return !!fail(r->e, "plist: truncated object");
	uint64_t v = be(r->b + p + 2, size);
	if (v > 0x7fffffff)
		return !!fail(r->e, "plist: length out of range");
	*len = (uint32_t)v;
	*start = p + 2 + size;
	return 1;
}

static pnode *bin_obj(bin_reader *r, uint64_t i, int depth);

/* the objects of a list of len references at `at` */
static int bin_refs(bin_reader *r, uint32_t at, uint32_t len, nvec *out, int depth)
{
	if (!bin_room(r, at, (uint64_t)len * r->ref_size))
		return !!fail(r->e, "plist: truncated object");
	for (uint32_t k = 0; k < len; k++) {
		pnode *x = bin_obj(r, be(r->b + at + k * r->ref_size, r->ref_size), depth + 1);
		if (!x)
			return 0;
		nvec_push(out, x);
	}
	return 1;
}

static pnode *bin_obj(bin_reader *r, uint64_t i, int depth)
{
	if (i >= r->num)
		return fail(r->e, "plist: object reference out of range");
	if (r->busy[i])
		return fail(r->e, "plist: object cycle");
	if (depth > MAX_DEPTH)
		return fail(r->e, "plist: nested too deeply");
	uint64_t p64 = be(r->b + r->table + i * r->off_size, r->off_size);
	if (p64 >= r->end)
		return fail(r->e, "plist: object offset out of range");
	uint32_t p = (uint32_t)p64, len, start;
	uint8_t marker = r->b[p];
	unsigned hi = marker >> 4, low = marker & 15;
	pnode *out = NULL;
	nvec a = { 0 }, b = { 0 };
	r->busy[i] = 1;
	switch (hi) {
	case 0x0:
		if (marker == 0x08 || marker == 0x09) {
			out = node('b');
			out->v.b = marker == 0x09;
		} else if (marker == 0x00) {
			out = node('n');
		} else {
			fail(r->e, "plist: marker 0x%02x", marker);
		}
		break;
	case 0x1: {
		unsigned size = 1u << low;
		if (size != 1 && size != 2 && size != 4 && size != 8 && size != 16) {
			fail(r->e, "plist: integer size %u", size);
		} else if (!bin_room(r, p + 1, size)) {
			fail(r->e, "plist: truncated object");
		} else if (size == 16) {   /* 128-bit: clipped to the uint64 range, unsigned */
			uint64_t h = be(r->b + p + 1, 8), l = be(r->b + p + 9, 8);
			out = int_node(h ? UINT64_MAX : l, 1);
		} else {                   /* 1, 2 and 4 bytes are unsigned, 8 signed */
			out = int_node(be(r->b + p + 1, size), 0);
		}
		break;
	}
	case 0x2:
		if ((low != 2 && low != 3) || !bin_room(r, p + 1, low == 2 ? 4 : 8))
			fail(r->e, "plist: real size");
		else if (low == 2)
			out = real_node(w2f((uint32_t)be(r->b + p + 1, 4)), 1);
		else
			out = real_node(w2d(be(r->b + p + 1, 8)), 0);
		break;
	case 0x3:
		if (marker != 0x33 || !bin_room(r, p + 1, 8)) {
			fail(r->e, "plist: date marker");
		} else {
			out = node('d');
			out->v.r = w2d(be(r->b + p + 1, 8));
		}
		break;
	case 0x4:
		if (!bin_length(r, p, low, &len, &start))
			break;
		if (!bin_room(r, start, len)) {
			fail(r->e, "plist: truncated object");
			break;
		}
		out = node('D');
		out->v.d = malloc(len ? len : 1);
		memcpy(out->v.d, r->b + start, len);
		out->n = len;
		break;
	case 0x5:   /* 8-bit characters (Latin-1) */
	case 0x6: { /* UTF-16BE */
		if (!bin_length(r, p, low, &len, &start))
			break;
		if (!bin_room(r, start, (uint64_t)len * (hi == 6 ? 2 : 1))) {
			fail(r->e, "plist: truncated object");
			break;
		}
		uint16_t *u = malloc(((size_t)len + 1) * sizeof(uint16_t));
		for (uint32_t k = 0; k < len; k++)
			u[k] = hi == 5 ? r->b[start + k] : (uint16_t)(r->b[start + 2 * k] << 8 | r->b[start + 2 * k + 1]);
		u[len] = 0;
		out = str_take(u, len);
		break;
	}
	case 0x7:   /* UTF-8 (bplist15 strings) */
		if (!bin_length(r, p, low, &len, &start))
			break;
		if (!bin_room(r, start, len))
			fail(r->e, "plist: truncated object");
		else
			out = str_utf8((const char *)r->b + start, len);
		break;
	case 0x8:   /* a UID: an integer */
		if (low + 1 > 8 || !bin_room(r, p + 1, low + 1))
			fail(r->e, "plist: UID size");
		else
			out = int_node(be(r->b + p + 1, low + 1), 0);
		break;
	case 0xa:   /* array, ordered set, set: all arrays */
	case 0xb:
	case 0xc:
		if (bin_length(r, p, low, &len, &start) && bin_refs(r, start, len, &a, depth))
			out = container('a', &a, a.n);
		break;
	case 0xd:
		if (!bin_length(r, p, low, &len, &start))
			break;
		if (!bin_room(r, start, (uint64_t)len * 2 * r->ref_size)) {
			fail(r->e, "plist: truncated object");
			break;
		}
		if (!bin_refs(r, start, len, &a, depth) || !bin_refs(r, start + len * r->ref_size, len, &b, depth))
			break;
		for (uint32_t k = 0; k < len; k++) {
			if (a.v[k]->t != 's') {
				fail(r->e, "plist: non-string dictionary key");
				goto out;
			}
		}
		out = dict_node(&a, &b);
		break;
	default:
		fail(r->e, "plist: marker 0x%02x", marker);
	}
out:
	nvec_free(&a);
	nvec_free(&b);
	r->busy[i] = 0;
	return out;
}

static pnode *bin_parse(const uint8_t *b, uint32_t n, perr *e)
{
	if (n < 40)
		return fail(e, "plist: binary plist too short");
	uint32_t t = n - 32;
	unsigned off_size = b[t + 6], ref_size = b[t + 7];
	uint64_t num = be(b + t + 8, 8), top = be(b + t + 16, 8), table = be(b + t + 24, 8);
	if (!off_size || !ref_size || off_size > 8 || ref_size > 8 || top >= num || num > t || table > t ||
	    table + num * off_size > t)
		return fail(e, "plist: bad binary plist trailer");
	bin_reader r = { .b = b, .end = t, .num = (uint32_t)num, .table = (uint32_t)table, .off_size = off_size,
	                 .ref_size = ref_size, .busy = calloc((size_t)num, 1), .e = e };
	pnode *root = bin_obj(&r, top, 0);
	free(r.busy);
	return root;
}

/* ---- writing ---- */

/* what CFEqual compares when CF uniques objects in a binary plist */
typedef struct {
	char k;                /* 's', 'D', 'n' integral number, 'r' other real, 'b', 'd' */
	uint8_t neg;
	uint64_t bits;
	const void *p;
	uint32_t len;
} ukey;

static uint64_t dbits(double v)
{
	if (isnan(v))
		v = NAN;
	if (v == 0)
		v = 0;   /* -0 equals 0 */
	uint64_t u;
	memcpy(&u, &v, 8);
	return u;
}

static int unique_key(const pnode *n, ukey *k)
{
	memset(k, 0, sizeof(*k));
	switch (n->t) {
	case 's': k->k = 's'; k->p = n->v.s; k->len = n->n * 2; return 1;
	case 'D': k->k = 'D'; k->p = n->v.d; k->len = n->n; return 1;
	case 'b': k->k = 'b'; k->bits = (uint64_t)n->v.b; return 1;
	case 'd': k->k = 'd'; k->bits = dbits(n->v.r); return 1;
	case 'i':
		k->k = 'n';
		k->neg = !n->u && n->v.i < 0;
		k->bits = (uint64_t)n->v.i;
		return 1;
	case 'r': {
		double r = n->v.r;
		if (isfinite(r) && r == trunc(r) && fabs(r) < 9223372036854775808.0) {
			int64_t i = (int64_t)r;
			k->k = 'n';
			k->neg = i < 0;
			k->bits = (uint64_t)i;
		} else {
			k->k = 'r';
			k->bits = dbits(r);
		}
		return 1;
	}
	default:
		return 0;
	}
}

static uint32_t ukey_hash(const ukey *k)
{
	uint32_t h = 0x811c9dc5u;
	h = (h ^ (uint8_t)k->k) * 0x01000193u;
	h = (h ^ k->neg) * 0x01000193u;
	for (int s = 0; s < 64; s += 8)
		h = (h ^ (uint8_t)(k->bits >> s)) * 0x01000193u;
	for (uint32_t i = 0; i < k->len; i++)
		h = (h ^ ((const uint8_t *)k->p)[i]) * 0x01000193u;
	return h;
}

static int ukey_eq(const ukey *a, const ukey *b)
{
	return a->k == b->k && a->neg == b->neg && a->bits == b->bits && a->len == b->len &&
	       (!a->len || memcmp(a->p, b->p, a->len) == 0);
}

typedef struct {
	pnode **objs;          /* in object-number order */
	uint32_t n, cap;
	int32_t *slots;        /* uniquing: object numbers, open addressing (-1 free) */
	uint32_t mask, used;
} bin_writer;

static void bw_grow(bin_writer *w)
{
	uint32_t size = w->slots ? (w->mask + 1) * 2 : 256;
	int32_t *slots = malloc(size * sizeof(int32_t));
	memset(slots, 0xff, size * sizeof(int32_t));
	for (uint32_t s = 0; w->slots && s <= w->mask; s++) {
		if (w->slots[s] < 0)
			continue;
		ukey k;
		unique_key(w->objs[w->slots[s]], &k);
		uint32_t j = ukey_hash(&k) & (size - 1);
		while (slots[j] >= 0)
			j = (j + 1) & (size - 1);
		slots[j] = w->slots[s];
	}
	free(w->slots);
	w->slots = slots;
	w->mask = size - 1;
}

/* object order of CF: an object, then a dictionary's keys, then its values */
static void bw_flatten(bin_writer *w, pnode *n)
{
	ukey k;
	int keyable = unique_key(n, &k);
	uint32_t slot = 0;
	if (keyable) {
		if (!w->slots || (w->used + 1) * 4 > (w->mask + 1) * 3)
			bw_grow(w);
		slot = ukey_hash(&k) & w->mask;
		for (; w->slots[slot] >= 0; slot = (slot + 1) & w->mask) {
			ukey o;
			unique_key(w->objs[w->slots[slot]], &o);
			if (ukey_eq(&k, &o)) {
				n->ref = w->slots[slot];
				return;
			}
		}
	}
	if (w->n == w->cap) {
		w->cap = w->cap ? w->cap * 2 : 64;
		w->objs = realloc(w->objs, w->cap * sizeof(pnode *));
	}
	n->ref = (int32_t)w->n;
	w->objs[w->n++] = n;
	if (keyable) {
		w->slots[slot] = n->ref;
		w->used++;
	}
	if (n->t == 'o') {
		for (uint32_t i = 0; i < 2 * n->n; i++)
			bw_flatten(w, n->v.kids[i]);
	} else if (n->t == 'a') {
		for (uint32_t i = 0; i < n->n; i++)
			bw_flatten(w, n->v.kids[i]);
	}
}

static void put_be(sbuf *b, uint64_t v, unsigned size)
{
	uint8_t tmp[8];
	for (unsigned k = 0; k < size; k++)
		tmp[k] = (uint8_t)(v >> (8 * (size - 1 - k)));
	sb_put(b, tmp, size);
}

static void put_marker(sbuf *b, unsigned m)
{
	uint8_t c = (uint8_t)m;
	sb_put(b, &c, 1);
}

static void bin_int(sbuf *b, int64_t bits, int u)
{
	if (!u && bits < 0) {   /* negative: 8 bytes, two's complement */
		put_marker(b, 0x13);
		put_be(b, (uint64_t)bits, 8);
		return;
	}
	uint64_t v = (uint64_t)bits;
	if (v > INT64_MAX) {    /* above INT64_MAX: 16 bytes */
		put_marker(b, 0x14);
		put_be(b, 0, 8);
		put_be(b, v, 8);
		return;
	}
	unsigned size = v <= 0xff ? 1 : v <= 0xffff ? 2 : v <= 0xffffffffu ? 4 : 8;
	put_marker(b, 0x10 | (size == 1 ? 0 : size == 2 ? 1 : size == 4 ? 2 : 3));
	put_be(b, v, size);
}

static void bin_header(sbuf *b, unsigned hi, uint32_t len)
{
	put_marker(b, hi << 4 | (len < 15 ? len : 15));
	if (len >= 15)
		bin_int(b, len, 0);
}

static uint8_t *write_binary(pnode *root, uint32_t *out_len)
{
	bin_writer w = { 0 };
	bw_flatten(&w, root);
	uint32_t count = w.n;
	unsigned ref_size = count < 256 ? 1 : count < 65536 ? 2 : 4;
	uint32_t *offsets = malloc((count + 1) * sizeof(uint32_t));
	sbuf b = { 0 };
	sb_put(&b, "bplist00", 8);
	for (uint32_t o = 0; o < count; o++) {
		pnode *n = w.objs[o];
		uint64_t bits;
		offsets[o] = b.n;
		switch (n->t) {
		case 'b':
			put_marker(&b, n->v.b ? 0x09 : 0x08);
			break;
		case 'i':
			bin_int(&b, n->v.i, n->u);
			break;
		case 'r':
			if (n->f32) {
				put_marker(&b, 0x22);
				put_be(&b, f2w((float)n->v.r), 4);
			} else {
				memcpy(&bits, &n->v.r, 8);
				put_marker(&b, 0x23);
				put_be(&b, bits, 8);
			}
			break;
		case 'd':
			memcpy(&bits, &n->v.r, 8);
			put_marker(&b, 0x33);
			put_be(&b, bits, 8);
			break;
		case 'D':
			bin_header(&b, 4, n->n);
			sb_put(&b, n->v.d, n->n);
			break;
		case 's': {
			int ascii = 1;
			for (uint32_t k = 0; k < n->n && ascii; k++)
				ascii = n->v.s[k] < 0x80;
			bin_header(&b, ascii ? 5 : 6, n->n);
			for (uint32_t k = 0; k < n->n; k++) {
				if (ascii)
					put_marker(&b, n->v.s[k]);
				else
					put_be(&b, n->v.s[k], 2);
			}
			break;
		}
		case 'a':
			bin_header(&b, 0xa, n->n);
			for (uint32_t k = 0; k < n->n; k++)
				put_be(&b, (uint32_t)n->v.kids[k]->ref, ref_size);
			break;
		case 'o':
			bin_header(&b, 0xd, n->n);
			for (uint32_t k = 0; k < 2 * n->n; k++)
				put_be(&b, (uint32_t)n->v.kids[k]->ref, ref_size);
			break;
		default:   /* null (never made from objects) */
			put_marker(&b, 0x00);
		}
	}
	uint32_t table = b.n, max_off = count ? offsets[count - 1] : 0;
	unsigned off_size = max_off < 256 ? 1 : max_off < 65536 ? 2 : 4;
	for (uint32_t o = 0; o < count; o++)
		put_be(&b, offsets[o], off_size);
	uint8_t trailer[32] = { 0 };
	trailer[6] = (uint8_t)off_size;
	trailer[7] = (uint8_t)ref_size;
	for (int k = 0; k < 8; k++) {
		trailer[8 + k] = (uint8_t)((uint64_t)count >> (56 - 8 * k));
		trailer[16 + k] = (uint8_t)((uint64_t)(uint32_t)root->ref >> (56 - 8 * k));
		trailer[24 + k] = (uint8_t)((uint64_t)table >> (56 - 8 * k));
	}
	sb_put(&b, trailer, 32);
	free(offsets);
	free(w.objs);
	free(w.slots);
	*out_len = b.n;
	return (uint8_t *)b.p;
}

/* ==== XML ================================================================================== */

typedef struct {
	char *name;
	nvec kids;
} xframe;

typedef struct {
	xframe *f;             /* f[0] is the document */
	uint32_t depth, cap;
	char *text;            /* text since the last start or end tag */
	uint32_t tlen, tcap;
	perr *e;
} xreader;

static int is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

static void trim(const char **s, uint32_t *n)
{
	while (*n && is_space(**s)) {
		(*s)++;
		(*n)--;
	}
	while (*n && is_space((*s)[*n - 1]))
		(*n)--;
}

/* <integer>: [+-] then decimal digits or 0x hex digits; magnitudes beyond 64 bits saturate */
static int parse_integer(const char *s, uint32_t n, pnode **out)
{
	uint32_t i = 0;
	int neg = 0;
	if (i < n && (s[i] == '+' || s[i] == '-'))
		neg = s[i++] == '-';
	unsigned base = 10;
	if (i + 1 < n && s[i] == '0' && (s[i + 1] == 'x' || s[i + 1] == 'X')) {
		base = 16;
		i += 2;
	}
	if (i >= n)
		return 0;
	uint64_t mag = 0;
	for (; i < n; i++) {
		char c = s[i];
		int d = c >= '0' && c <= '9' ? c - '0' : base == 16 && c >= 'a' && c <= 'f' ? c - 'a' + 10
		      : base == 16 && c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
		if (d < 0)
			return 0;
		mag = mag > (UINT64_MAX - (unsigned)d) / base ? UINT64_MAX : mag * base + (unsigned)d;
	}
	if (neg)
		*out = int_node(mag >= 0x8000000000000000ull ? (uint64_t)INT64_MIN : (uint64_t)-(int64_t)mag, 0);
	else
		*out = int_node(mag, mag > INT64_MAX);
	return 1;
}

static int parse_real(const char *s, uint32_t n, double *v)
{
	char tmp[128];
	if (!n || n >= sizeof(tmp))
		return 0;
	for (uint32_t k = 0; k < n; k++)
		tmp[k] = (char)(s[k] >= 'A' && s[k] <= 'Z' ? s[k] + 32 : s[k]);
	tmp[n] = 0;
	if (strcmp(tmp, "nan") == 0) {
		*v = NAN;
		return 1;
	}
	if (!strcmp(tmp, "inf") || !strcmp(tmp, "+inf") || !strcmp(tmp, "infinity") || !strcmp(tmp, "+infinity")) {
		*v = INFINITY;
		return 1;
	}
	if (!strcmp(tmp, "-inf") || !strcmp(tmp, "-infinity")) {
		*v = -INFINITY;
		return 1;
	}
	char *end;
	*v = strtod(tmp, &end);
	return end == tmp + n && !isnan(*v);
}

static int digits(const char *s, int n, int *v)
{
	*v = 0;
	for (int k = 0; k < n; k++) {
		if (s[k] < '0' || s[k] > '9')
			return 0;
		*v = *v * 10 + (s[k] - '0');
	}
	return 1;
}

/* YYYY-MM-DDTHH:MM:SS(.fraction)Z, UTC; fields out of range roll over as Date.UTC does */
static int parse_date(const char *s, uint32_t n, double *out)
{
	int y, mo, d, h, mi, se;
	if (n < 20 || s[4] != '-' || s[7] != '-' || s[10] != 'T' || s[13] != ':' || s[16] != ':' || s[n - 1] != 'Z')
		return 0;
	if (!digits(s, 4, &y) || !digits(s + 5, 2, &mo) || !digits(s + 8, 2, &d) || !digits(s + 11, 2, &h) ||
	    !digits(s + 14, 2, &mi) || !digits(s + 17, 2, &se))
		return 0;
	if (n > 20) {   /* .digits before the Z */
		int ignored;
		if (s[19] != '.' || n < 22 || n > 30 || !digits(s + 20, (int)n - 21, &ignored))
			return 0;
	}
	int64_t m0 = mo - 1, yy = y + (m0 >= 0 ? m0 / 12 : (m0 - 11) / 12);
	m0 = ((m0 % 12) + 12) % 12;
	int64_t days = days_from_civil(yy, (unsigned)m0 + 1, 1) + d - 1;
	*out = (double)(days * 86400 + h * 3600 + mi * 60 + se) - REF_DATE;
	return 1;
}

/* the node of an element that has just ended (its children and text are given) */
static pnode *xml_element(xreader *x, const char *name, nvec *kids, int top)
{
	const char *text = x->text ? x->text : "";
	uint32_t tn = x->tlen;
	pnode *out = NULL;
	double v;
	if (!strcmp(name, "string") || !strcmp(name, "key")) {
		out = str_utf8(text, tn);
		out->key = name[0] == 'k';
	} else if (!strcmp(name, "integer")) {
		trim(&text, &tn);
		if (!parse_integer(text, tn, &out))
			fail(x->e, "plist: bad <integer> '%.*s'", (int)(tn < 64 ? tn : 64), text);
	} else if (!strcmp(name, "real")) {
		trim(&text, &tn);
		if (parse_real(text, tn, &v))
			out = real_node(v, 0);
		else
			fail(x->e, "plist: bad <real> '%.*s'", (int)(tn < 64 ? tn : 64), text);
	} else if (!strcmp(name, "true") || !strcmp(name, "false")) {
		out = node('b');
		out->v.b = name[0] == 't';
	} else if (!strcmp(name, "date")) {
		trim(&text, &tn);
		if (parse_date(text, tn, &v)) {
			out = node('d');
			out->v.r = v;
		} else {
			fail(x->e, "plist: bad <date> '%.*s'", (int)(tn < 64 ? tn : 64), text);
		}
	} else if (!strcmp(name, "data")) {
		uint32_t len;
		uint8_t *bytes = b64_decode(text, tn, &len);
		if (bytes) {
			out = node('D');
			out->v.d = bytes;
			out->n = len;
		} else {
			fail(x->e, "plist: bad <data>");
		}
	} else if (!strcmp(name, "array")) {
		out = container('a', kids, kids->n);
	} else if (!strcmp(name, "dict")) {
		for (uint32_t k = 0; k < kids->n; k += 2) {
			if (kids->v[k]->t != 's' || !kids->v[k]->key)
				return fail(x->e, "plist: expected <key> in <dict>");   /* the caller frees the children */
			if (k + 1 >= kids->n)
				return fail(x->e, "plist: <key> without a value");
		}
		nvec keys = { 0 }, vals = { 0 };
		for (uint32_t k = 0; k < kids->n; k += 2) {
			nvec_push(&keys, kids->v[k]);
			nvec_push(&vals, kids->v[k + 1]);
		}
		free(kids->v);
		kids->v = NULL;
		kids->n = kids->cap = 0;
		out = dict_node(&keys, &vals);
	} else if (!strcmp(name, "plist") && top) {
		if (kids->n != 1)
			return fail(x->e, "plist: <plist> must hold one object");
		out = container('P', kids, 1);
	} else {
		fail(x->e, "plist: unknown tag <%s>", name);
	}
	return out;
}

static int xr_event(void *ctx, int kind, const char *name, const char *text, uint32_t len, const char *const *attrs, int nattrs)
{
	xreader *x = ctx;
	(void)attrs;
	(void)nattrs;
	if (kind == XML_START) {
		if (x->depth == x->cap) {
			x->cap *= 2;
			x->f = realloc(x->f, x->cap * sizeof(xframe));
		}
		x->f[x->depth].name = strdup(name);
		memset(&x->f[x->depth].kids, 0, sizeof(nvec));
		x->depth++;
		x->tlen = 0;
	} else if (kind == XML_END) {
		xframe fr = x->f[--x->depth];
		pnode *nd = xml_element(x, fr.name, &fr.kids, x->depth == 1);
		nvec_free(&fr.kids);   /* whatever the node did not take */
		free(fr.name);
		x->tlen = 0;
		if (!nd)
			return 0;
		nvec_push(&x->f[x->depth - 1].kids, nd);
	} else if (kind == XML_TEXT || kind == XML_CDATA) {
		if (x->tlen + len + 1 > x->tcap) {
			while (x->tlen + len + 1 > x->tcap)
				x->tcap = x->tcap ? x->tcap * 2 : 256;
			x->text = realloc(x->text, x->tcap);
		}
		memcpy(x->text + x->tlen, text, len);
		x->tlen += len;
		x->text[x->tlen] = 0;
	}
	return 1;
}

static pnode *xml_parse(const char *text, uint32_t n, perr *e)
{
	xreader x = { .cap = 16, .e = e };
	x.f = calloc(x.cap, sizeof(xframe));
	x.depth = 1;
	int line = 0, col = 0;
	char msg[200];
	int code = xml_tokenize(text, n, xr_event, &x, &line, &col, msg, sizeof(msg));
	pnode *root = NULL;
	if (code) {
		fail(e, "plist: XML error %d at line %d: %s", code, line, msg);
	} else if (!e->msg[0]) {
		if (!x.f[0].kids.n) {
			fail(e, "plist: empty document");
		} else {
			root = x.f[0].kids.v[0];
			x.f[0].kids.v[0] = NULL;
			if (root->t == 'P') {   /* <plist> holds the object */
				pnode *in = root->v.kids[0];
				root->v.kids[0] = NULL;
				node_free(root);
				root = in;
			}
		}
	}
	for (uint32_t d = 0; d < x.depth; d++) {
		nvec_free(&x.f[d].kids);
		if (d)
			free(x.f[d].name);
	}
	free(x.f);
	free(x.text);
	return root;
}

/* ---- writing ---- */

static void xml_escaped(sbuf *b, const uint16_t *u, uint32_t n)
{
	char *s = u16_to_utf8(u, n);
	for (const char *p = s; *p; p++) {
		if (*p == '&')
			sb_str(b, "&amp;");
		else if (*p == '<')
			sb_str(b, "&lt;");
		else if (*p == '>')
			sb_str(b, "&gt;");
		else
			sb_put(b, p, 1);
	}
	free(s);
}

static void xml_real(sbuf *b, double v)
{
	if (isnan(v))
		sb_str(b, "nan");
	else if (isinf(v))
		sb_str(b, v > 0 ? "+infinity" : "-infinity");
	else if (v == 0)
		sb_str(b, "0.0");
	else
		sb_fmt(b, "%.17g", v);
}

static int u16_cmp(const pnode *a, const pnode *b)
{
	uint32_t n = a->n < b->n ? a->n : b->n;
	for (uint32_t k = 0; k < n; k++)
		if (a->v.s[k] != b->v.s[k])
			return a->v.s[k] < b->v.s[k] ? -1 : 1;
	return a->n < b->n ? -1 : a->n > b->n;
}

static const pnode *sort_dict;   /* the dictionary being sorted (one thread; qsort ends before recursing) */

static int key_order(const void *x, const void *y)
{
	uint32_t i = *(const uint32_t *)x, j = *(const uint32_t *)y;
	return u16_cmp(sort_dict->v.kids[i], sort_dict->v.kids[j]);
}

static int xml_emit(sbuf *b, const pnode *n, int depth)
{
	sb_tabs(b, depth);
	switch (n->t) {
	case 's':
		sb_str(b, "<string>");
		xml_escaped(b, n->v.s, n->n);
		sb_str(b, "</string>\n");
		return 1;
	case 'i':
		if (n->u)
			sb_fmt(b, "<integer>%llu</integer>\n", (unsigned long long)n->v.i);
		else
			sb_fmt(b, "<integer>%lld</integer>\n", (long long)n->v.i);
		return 1;
	case 'r':
		sb_str(b, "<real>");
		xml_real(b, n->f32 ? (double)(float)n->v.r : n->v.r);
		sb_str(b, "</real>\n");
		return 1;
	case 'b':
		sb_str(b, n->v.b ? "<true/>\n" : "<false/>\n");
		return 1;
	case 'd': {
		double t = floor(n->v.r + REF_DATE);
		int64_t secs = isfinite(t) ? (int64_t)t : 0;
		int64_t days = secs >= 0 ? secs / 86400 : -((-secs + 86399) / 86400), rem = secs - days * 86400, y;
		unsigned m, d;
		civil_from_days(days, &y, &m, &d);
		sb_fmt(b, "<date>%04lld-%02u-%02uT%02d:%02d:%02dZ</date>\n", (long long)y, m, d, (int)(rem / 3600),
		       (int)(rem / 60 % 60), (int)(rem % 60));
		return 1;
	}
	case 'D': {
		sb_str(b, "<data>\n");
		uint32_t width = (uint32_t)((76 - 8 * depth > 4 ? 76 - 8 * depth : 4) & ~3);
		sbuf all = { 0 };
		for (uint32_t i = 0; i < n->n; i += 3) {   /* the whole base64 text, then its lines */
			uint32_t v = (uint32_t)n->v.d[i] << 16 | (i + 1 < n->n ? (uint32_t)n->v.d[i + 1] << 8 : 0) |
			             (i + 2 < n->n ? n->v.d[i + 2] : 0);
			char q[4] = { B64[v >> 18 & 63], B64[v >> 12 & 63], i + 1 < n->n ? B64[v >> 6 & 63] : '=',
			              i + 2 < n->n ? B64[v & 63] : '=' };
			sb_put(&all, q, 4);
		}
		for (uint32_t k = 0; k < all.n; k += width) {
			sb_tabs(b, depth);
			sb_put(b, all.p + k, all.n - k < width ? all.n - k : width);
			sb_str(b, "\n");
		}
		free(all.p);
		sb_tabs(b, depth);
		sb_str(b, "</data>\n");
		return 1;
	}
	case 'a':
		if (!n->n) {
			sb_str(b, "<array/>\n");
			return 1;
		}
		sb_str(b, "<array>\n");
		for (uint32_t k = 0; k < n->n; k++)
			if (!xml_emit(b, n->v.kids[k], depth + 1))
				return 0;
		sb_tabs(b, depth);
		sb_str(b, "</array>\n");
		return 1;
	case 'o': {
		if (!n->n) {
			sb_str(b, "<dict/>\n");
			return 1;
		}
		sb_str(b, "<dict>\n");
		uint32_t *order = malloc(n->n * sizeof(uint32_t));
		for (uint32_t k = 0; k < n->n; k++)
			order[k] = k;
		sort_dict = n;
		qsort(order, n->n, sizeof(uint32_t), key_order);
		int ok = 1;
		for (uint32_t k = 0; k < n->n && ok; k++) {
			const pnode *key = n->v.kids[order[k]];
			sb_tabs(b, depth + 1);
			sb_str(b, "<key>");
			xml_escaped(b, key->v.s, key->n);
			sb_str(b, "</key>\n");
			ok = xml_emit(b, n->v.kids[n->n + order[k]], depth + 1);
		}
		free(order);
		if (!ok)
			return 0;
		sb_tabs(b, depth);
		sb_str(b, "</dict>\n");
		return 1;
	}
	default:
		return 0;
	}
}

static uint8_t *write_xml(const pnode *root, uint32_t *out_len)
{
	sbuf b = { 0 };
	sb_str(&b, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
	           "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\">\n");
	if (!xml_emit(&b, root, 0)) {
		free(b.p);
		return NULL;
	}
	sb_str(&b, "</plist>\n");
	*out_len = b.n;
	return (uint8_t *)b.p;
}

/* ==== OpenStep text plists (and .strings files: a top level of "key = value;") ============== */

typedef struct {
	const uint16_t *s;
	uint32_t n, i;
	perr *e;
} ostext;

/* JavaScript's \s */
static int os_space(uint16_t c)
{
	return (c >= 9 && c <= 13) || c == 32 || c == 0xa0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200a) || c == 0x2028 ||
	       c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000 || c == 0xfeff;
}

static int os_bare(uint16_t c)
{
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '$' ||
	       c == '+' || c == '/' || c == ':' || c == '.' || c == '-';
}

static void *os_fail(ostext *o, const char *what) { return fail(o->e, "plist: %s at offset %u", what, (unsigned)o->i); }

static int os_at(const ostext *o, const char *lit)
{
	for (uint32_t k = 0; lit[k]; k++)
		if (o->i + k >= o->n || o->s[o->i + k] != (uint8_t)lit[k])
			return 0;
	return 1;
}

/* whitespace and comments; 0 for an unterminated comment */
static int os_skip(ostext *o)
{
	for (;;) {
		while (o->i < o->n && os_space(o->s[o->i]))
			o->i++;
		if (os_at(o, "//")) {
			while (o->i < o->n && o->s[o->i] != '\n')
				o->i++;
			if (o->i < o->n)
				o->i++;
			continue;
		}
		if (os_at(o, "/*")) {
			uint32_t k = o->i + 2;
			while (k + 1 < o->n && !(o->s[k] == '*' && o->s[k + 1] == '/'))
				k++;
			if (k + 1 >= o->n)
				return !!os_fail(o, "unterminated comment");
			o->i = k + 2;
			continue;
		}
		return 1;
	}
}

static int hex_digit(uint16_t c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static pnode *os_quoted(ostext *o)
{
	uint16_t q = o->s[o->i++];
	uint16_t *out = malloc(((size_t)(o->n - o->i) + 1) * sizeof(uint16_t));
	uint32_t k = 0;
	while (o->i < o->n && o->s[o->i] != q) {
		uint16_t c = o->s[o->i++];
		if (c != '\\') {
			out[k++] = c;
			continue;
		}
		if (o->i >= o->n)
			break;
		c = o->s[o->i++];
		if (c == 'n') {
			out[k++] = '\n';
		} else if (c == 't') {
			out[k++] = '\t';
		} else if (c == 'r') {
			out[k++] = '\r';
		} else if (c == 'U' || c == 'u') {   /* four hex digits (parseInt: those that are there) */
			uint32_t v = 0, j = 0;
			while (j < 4 && o->i + j < o->n && hex_digit(o->s[o->i + j]) >= 0) {
				v = v * 16 + (uint32_t)hex_digit(o->s[o->i + j]);
				j++;
			}
			out[k++] = (uint16_t)v;
			o->i = o->i + 4 < o->n ? o->i + 4 : o->n;
		} else if (c >= '0' && c <= '7') {   /* up to three octal digits */
			uint32_t v = c - '0', j = 1;
			while (j < 3 && o->i < o->n && o->s[o->i] >= '0' && o->s[o->i] <= '7') {
				v = v * 8 + (uint32_t)(o->s[o->i++] - '0');
				j++;
			}
			out[k++] = (uint16_t)v;
		} else if (c == 'a') {
			out[k++] = 7;
		} else if (c == 'b') {
			out[k++] = 8;
		} else if (c == 'f') {
			out[k++] = 12;
		} else if (c == 'v') {
			out[k++] = 11;
		} else {
			out[k++] = c;
		}
	}
	if (o->i >= o->n) {
		free(out);
		return os_fail(o, "unterminated string");
	}
	o->i++;
	out[k] = 0;
	return str_take(out, k);
}

static pnode *os_value(ostext *o, int depth);

/* "key = value;" or "key;" (the value is the key) pairs until `close` (0: the end of the text) */
static pnode *os_pairs(ostext *o, uint16_t close, int depth)
{
	nvec keys = { 0 }, vals = { 0 };
	for (;;) {
		if (!os_skip(o))
			goto bad;
		if (close && o->i < o->n && o->s[o->i] == close) {
			o->i++;
			break;
		}
		if (o->i >= o->n) {
			if (!close)
				break;
			os_fail(o, "expected '}'");
			goto bad;
		}
		pnode *k = os_value(o, depth + 1);
		if (!k)
			goto bad;
		if (k->t != 's') {
			node_free(k);
			os_fail(o, "dictionary key is not a string");
			goto bad;
		}
		nvec_push(&keys, k);
		if (!os_skip(o))
			goto bad;
		if (o->i < o->n && o->s[o->i] == ';') {
			o->i++;
			nvec_push(&vals, str_copy(k->v.s, k->n));
			continue;
		}
		if (o->i >= o->n || o->s[o->i] != '=') {
			os_fail(o, "expected '='");
			goto bad;
		}
		o->i++;
		pnode *v = os_value(o, depth + 1);
		if (!v)
			goto bad;
		nvec_push(&vals, v);
		if (!os_skip(o))
			goto bad;
		if (o->i >= o->n || o->s[o->i] != ';') {
			os_fail(o, "expected ';'");
			goto bad;
		}
		o->i++;
	}
	return dict_node(&keys, &vals);
bad:
	nvec_free(&keys);
	nvec_free(&vals);
	return NULL;
}

static pnode *os_array(ostext *o, int depth)
{
	nvec items = { 0 };
	for (;;) {
		if (!os_skip(o))
			break;
		if (o->i < o->n && o->s[o->i] == ')') {
			o->i++;
			return container('a', &items, items.n);
		}
		if (o->i >= o->n) {
			os_fail(o, "expected ')'");
			break;
		}
		pnode *x = os_value(o, depth + 1);
		if (!x)
			break;
		nvec_push(&items, x);
		if (!os_skip(o))
			break;
		if (o->i < o->n && o->s[o->i] == ',') {
			o->i++;
			continue;
		}
		if (o->i >= o->n || o->s[o->i] != ')') {
			os_fail(o, "expected ',' or ')'");
			break;
		}
	}
	nvec_free(&items);
	return NULL;
}

/* <hex bytes>, whitespace allowed */
static pnode *os_data(ostext *o)
{
	uint32_t e = o->i;
	while (e < o->n && o->s[e] != '>')
		e++;
	if (e >= o->n)
		return os_fail(o, "unterminated data");
	uint8_t *d = malloc((e - o->i) / 2 + 1);
	uint32_t k = 0, nib = 0;
	int hi = -1;
	for (uint32_t j = o->i + 1; j < e; j++) {
		uint16_t ch = o->s[j];
		if (os_space(ch))
			continue;
		int v = hex_digit(ch);
		if (v < 0) {
			free(d);
			return os_fail(o, "bad data");
		}
		nib++;
		if (hi < 0) {
			hi = v;
		} else {
			d[k++] = (uint8_t)(hi << 4 | v);
			hi = -1;
		}
	}
	if (nib & 1) {
		free(d);
		return os_fail(o, "bad data");
	}
	o->i = e + 1;
	pnode *n = node('D');
	n->v.d = d;
	n->n = k;
	return n;
}

static pnode *os_value(ostext *o, int depth)
{
	if (depth > MAX_DEPTH)
		return os_fail(o, "nested too deeply");
	if (!os_skip(o))
		return NULL;
	uint16_t c = o->i < o->n ? o->s[o->i] : 0;
	if (c == '{') {
		o->i++;
		return os_pairs(o, '}', depth);
	}
	if (c == '(') {
		o->i++;
		return os_array(o, depth);
	}
	if (c == '<')
		return os_data(o);
	if (c == '"' || c == '\'')
		return os_quoted(o);
	uint32_t s = o->i;
	while (o->i < o->n && os_bare(o->s[o->i]))
		o->i++;
	if (o->i == s)
		return os_fail(o, "unexpected character");
	return str_copy(o->s + s, o->i - s);
}

static pnode *os_parse(const uint16_t *s, uint32_t n, perr *e)
{
	ostext o = { .s = s, .n = n, .e = e };
	if (!os_skip(&o))
		return NULL;
	uint32_t save = o.i;
	if (o.i < n && s[o.i] != '{' && s[o.i] != '(' && s[o.i] != '<') {
		pnode *first = os_value(&o, 0);
		if (!first)
			return NULL;
		if (!os_skip(&o)) {
			node_free(first);
			return NULL;
		}
		if (o.i < n && (s[o.i] == '=' || s[o.i] == ';')) {   /* a .strings file */
			node_free(first);
			o.i = save;
			return os_pairs(&o, 0, 0);
		}
		if (o.i < n) {
			node_free(first);
			return os_fail(&o, "garbage after the value");
		}
		return first;
	}
	pnode *r = os_value(&o, 0);
	if (r && (!os_skip(&o) || o.i < n)) {
		node_free(r);
		return os_fail(&o, "garbage after the value");
	}
	return r;
}

/* ==== any format ================================================================================ */

static int u16_starts(const uint16_t *u, uint32_t n, const char *lit)
{
	for (uint32_t k = 0; lit[k]; k++)
		if (k >= n || u[k] != (uint8_t)lit[k])
			return 0;
	return 1;
}

static pnode *plist_parse(const uint8_t *b, uint32_t n, perr *e)
{
	if (n >= 8 && memcmp(b, "bplist", 6) == 0) {
		if (b[6] != '0' || b[7] != '0')
			return fail(e, "plist: unsupported binary plist version %c%c", b[6], b[7]);
		return bin_parse(b, n, e);
	}
	int utf16 = n >= 2 && ((b[0] == 0xff && b[1] == 0xfe) || (b[0] == 0xfe && b[1] == 0xff));
	uint32_t k = n >= 3 && b[0] == 0xef && b[1] == 0xbb && b[2] == 0xbf ? 3 : 0;
	while (k < n && (b[k] == ' ' || b[k] == '\t' || b[k] == '\n' || b[k] == '\r'))
		k++;
	uint32_t tn;
	char *text;
	if (!utf16 && k + 1 < n && b[k] == '<' && (b[k + 1] == '?' || b[k + 1] == '!' || b[k + 1] == 'p')) {
		if (!(text = xml_text_utf8(b, n, &tn)))
			return fail(e, "plist: undecodable XML text");
		pnode *r = xml_parse(text, tn, e);
		free(text);
		return r;
	}
	/* text: UTF-16 with a BOM, UTF-8, else Latin-1 */
	if (!(text = xml_text_utf8(b, n, &tn))) {
		char *q = text = malloc((size_t)n * 2 + 1);
		for (uint32_t j = 0; j < n; j++) {
			if (b[j] < 0x80) {
				*q++ = (char)b[j];
			} else {
				*q++ = (char)(0xc0 | b[j] >> 6);
				*q++ = (char)(0x80 | (b[j] & 0x3f));
			}
		}
		*q = 0;
		tn = (uint32_t)(q - text);
	}
	uint32_t un, j = 0;
	uint16_t *u = utf8_to_u16(text, tn, &un);
	while (j < un && os_space(u[j]))
		j++;
	pnode *r;
	if (u16_starts(u + j, un - j, "<?xml") || u16_starts(u + j, un - j, "<plist") || u16_starts(u + j, un - j, "<!DOCTYPE"))
		r = xml_parse(text, tn, e);
	else
		r = os_parse(u, un, e);
	free(u);
	free(text);
	return r;
}

static unsigned format_of(const uint8_t *b, uint32_t n)
{
	if (n >= 6 && b[0] == 'b' && b[1] == 'p')
		return FMT_BINARY;
	uint32_t k = 0, lim = n < 64 ? n : 64;
	while (k < lim && (b[k] == ' ' || (b[k] >= 9 && b[k] <= 13)))
		k++;
	static const char *const heads[] = { "<?xml", "<!DOCTYPE", "<plist" };
	for (int h = 0; h < 3; h++) {
		size_t hl = strlen(heads[h]);
		if (k + hl <= lim && memcmp(b + k, heads[h], hl) == 0)
			return FMT_XML;
	}
	return FMT_OPENSTEP;
}

/* ==== objects ================================================================================== */

static int is_kind(id o, Class c) { return c && objc_is_kind(o, c); }

/* object -> tree, or NULL when it holds something that is not a property-list object */
static pnode *obj_to_node(id o, int depth)
{
	if (!o || depth > MAX_DEPTH)
		return NULL;
	if (nsstr_is(o)) {
		uint32_t len;
		const uint16_t *u = nsstr_chars(o, &len);
		return str_copy(u, len);
	}
	if (is_kind(o, CLS("__NSCFBoolean")) || (is_kind(o, CLS("NSNumber")) && strstr(object_class_name(o), "Boolean"))) {
		pnode *n = node('b');
		n->v.b = (MSG(o, S("boolValue")) & 0xff) != 0;
		return n;
	}
	if (is_kind(o, CLS("NSNumber"))) {
		const char *type = (const char *)(uintptr_t)MSG(o, S("objCType"));
		char t = type ? type[0] : 'i';
		if (t == 'f')
			return real_node(MSGF(o, S("floatValue")), 1);
		if (t == 'd')
			return real_node(MSGD(o, S("doubleValue")), 0);
		if (t == 'Q')
			return int_node(MSG64(o, S("unsignedLongLongValue")), 1);
		return int_node(MSG64(o, S("longLongValue")), 0);
	}
	if (is_kind(o, CLS("NSDate"))) {
		pnode *n = node('d');
		n->v.r = MSGD(o, S("timeIntervalSinceReferenceDate"));
		return n;
	}
	if (is_kind(o, CLS("NSData"))) {
		uint32_t len = MSG(o, S("length"));
		const void *bytes = (const void *)(uintptr_t)MSG(o, S("bytes"));
		pnode *n = node('D');
		n->v.d = malloc(len ? len : 1);
		if (len && bytes)
			memcpy(n->v.d, bytes, len);
		n->n = len;
		return n;
	}
	if (is_kind(o, CLS("NSArray"))) {
		uint32_t count = MSG(o, S("count"));
		nvec items = { 0 };
		for (uint32_t k = 0; k < count; k++) {
			pnode *x = obj_to_node(MSG(o, S("objectAtIndex:"), k), depth + 1);
			if (!x) {
				nvec_free(&items);
				return NULL;
			}
			nvec_push(&items, x);
		}
		return container('a', &items, items.n);
	}
	if (is_kind(o, CLS("NSDictionary"))) {
		id keys = MSG(o, S("allKeys"));
		uint32_t count = MSG(keys, S("count"));
		nvec ks = { 0 }, vs = { 0 };
		for (uint32_t k = 0; k < count; k++) {
			id key = MSG(keys, S("objectAtIndex:"), k);
			pnode *v = nsstr_is(key) ? obj_to_node(MSG(o, S("objectForKey:"), key), depth + 1) : NULL;
			if (!v) {
				nvec_free(&ks);
				nvec_free(&vs);
				return NULL;
			}
			nvec_push(&ks, obj_to_node(key, depth + 1));
			nvec_push(&vs, v);
		}
		return dict_node(&ks, &vs);
	}
	return NULL;
}

static id ns_null(void) { return MSG(CLS("NSNull"), S("null")); }

/* tree -> object (+0, autoreleased) with the mutability option */
static id node_to_obj(const pnode *n, int mut)
{
	switch (n->t) {
	case 's':
		return objc_autorelease(nsstr_new_u16(n->v.s, n->n, mut == MUT_LEAVES));
	case 'i': {
		uint64_t v = (uint64_t)n->v.i;
		if (n->u)
			return MSG(CLS("NSNumber"), S("numberWithUnsignedLongLong:"), (uint32_t)v, (uint32_t)(v >> 32));
		return MSG(CLS("NSNumber"), S("numberWithLongLong:"), (uint32_t)v, (uint32_t)(v >> 32));
	}
	case 'r':
		if (n->f32)
			return MSG(CLS("NSNumber"), S("numberWithFloat:"), f2w((float)n->v.r));
		return MSG(CLS("NSNumber"), S("numberWithDouble:"), W_DOUBLE(n->v.r));
	case 'b':
		return MSG(CLS("NSNumber"), S("numberWithBool:"), (uint32_t)(n->v.b != 0));
	case 'd':
		return MSG(CLS("NSDate"), S("dateWithTimeIntervalSinceReferenceDate:"), W_DOUBLE(n->v.r));
	case 'D':
		return MSG(mut == MUT_LEAVES ? CLS("NSMutableData") : CLS("NSData"), S("dataWithBytes:length:"),
		           (uint32_t)(uintptr_t)n->v.d, n->n);
	case 'a':
	case 'o': {
		uint32_t count = n->t == 'o' ? 2 * n->n : n->n;
		id *objs = malloc((count + 1) * sizeof(id));
		for (uint32_t k = 0; k < count; k++) {
			objs[k] = node_to_obj(n->v.kids[k], mut);
			if (!objs[k])
				objs[k] = ns_null();
		}
		id r;
		if (n->t == 'a')
			r = MSG(mut != MUT_NONE ? CLS("NSMutableArray") : CLS("NSArray"), S("arrayWithObjects:count:"),
			        (uint32_t)(uintptr_t)objs, n->n);
		else
			r = MSG(mut != MUT_NONE ? CLS("NSMutableDictionary") : CLS("NSDictionary"), S("dictionaryWithObjects:forKeys:count:"),
			        (uint32_t)(uintptr_t)(objs + n->n), (uint32_t)(uintptr_t)objs, n->n);
		free(objs);
		return r;
	}
	case 'n':
		return ns_null();
	default:
		return 0;
	}
}

/* ==== NSPropertyListSerialization ============================================================ */

static void put_word(void *p, uint32_t v)
{
	if (p)
		memcpy(p, &v, 4);
}

static id cocoa_error(int code, const char *message)
{
	id key = nsstr_const("NSDebugDescription"), msg = nsstr(message);
	id info = MSG(CLS("NSDictionary"), S("dictionaryWithObjects:forKeys:count:"), (uint32_t)(uintptr_t)&msg,
	              (uint32_t)(uintptr_t)&key, 1u);
	return MSG(CLS("NSError"), S("errorWithDomain:code:userInfo:"), nsstr_const("NSCocoaErrorDomain"), (uint32_t)code, info);
}

static id read_plist(id data, unsigned opt, void *fmt_out, void *err_out, int as_string)
{
	uint32_t n = data ? MSG(data, S("length")) : 0;
	const uint8_t *b = n ? (const uint8_t *)(uintptr_t)MSG(data, S("bytes")) : NULL;
	perr e = { { 0 } };
	pnode *root = b ? plist_parse(b, n, &e) : fail(&e, "plist: empty data");
	if (!root) {
		put_word(err_out, as_string ? nsstr(e.msg) : cocoa_error(3840, e.msg));
		return 0;
	}
	put_word(fmt_out, format_of(b, n));
	id obj = node_to_obj(root, opt <= MUT_LEAVES ? (int)opt : MUT_NONE);
	node_free(root);
	return obj;
}

static id write_plist(id obj, unsigned format, void *err_out, int as_string)
{
	const char *problem = NULL;
	pnode *root = obj_to_node(obj, 0);
	uint8_t *bytes = NULL;
	uint32_t len = 0;
	if (!root)
		problem = "Property list invalid for format";
	else if (format != FMT_XML && format != FMT_BINARY)
		problem = "Property list format not supported for writing";
	else if (!(bytes = format == FMT_BINARY ? write_binary(root, &len) : write_xml(root, &len)))
		problem = "Property list invalid for format";
	node_free(root);
	if (problem) {
		put_word(err_out, as_string ? nsstr(problem) : cocoa_error(3851, problem));
		return 0;
	}
	id d = MSG(CLS("NSData"), S("dataWithBytes:length:"), (uint32_t)(uintptr_t)bytes, len);
	free(bytes);
	return d;
}

id plist_m_read(id self, SEL _cmd, id data, unsigned int opt, void *fmt, void *err)
{
	(void)self;
	(void)_cmd;
	return read_plist(data, opt, fmt, err, 0);
}

/* the old API reports a string */
id plist_m_read_old(id self, SEL _cmd, id data, unsigned int opt, void *fmt, void *err)
{
	(void)self;
	(void)_cmd;
	return read_plist(data, opt, fmt, err, 1);
}

id plist_m_write(id self, SEL _cmd, id obj, unsigned int format, unsigned int opts, void *err)
{
	(void)self;
	(void)_cmd;
	(void)opts;
	return write_plist(obj, format, err, 0);
}

id plist_m_write_old(id self, SEL _cmd, id obj, unsigned int format, void *err)
{
	(void)self;
	(void)_cmd;
	return write_plist(obj, format, err, 1);
}

signed char plist_m_valid(id self, SEL _cmd, id obj, unsigned int format)
{
	(void)self;
	(void)_cmd;
	if (format != FMT_XML && format != FMT_BINARY && format != FMT_OPENSTEP)
		return 0;
	pnode *n = obj_to_node(obj, 0);
	signed char ok = n != NULL;
	node_free(n);
	return ok;
}
