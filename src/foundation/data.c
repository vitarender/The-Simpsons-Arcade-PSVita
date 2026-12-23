/*
 * NSData and NSMutableData HLE.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "fs/vfs.h"
#include "objc.h"

#define NS_NOT_FOUND 0x7fffffffu

typedef struct {
	uint8_t *p;
	uint32_t n, cap;
	int own;
} data_state;

static void data_free(void *p)
{
	data_state *s = p;
	if (s->own)
		free(s->p);
	free(s);
}

static int is_mut(id o) { return o && objc_is_kind(o, CLS("NSMutableData")); }
static int is_mut_cls(Class c) { return class_is_subclass(c, CLS("NSMutableData")); }

/* the state of any NSData; an empty one for objects without (never written) */
static data_state *ST(id o)
{
	static data_state empty;
	data_state *s = o && objc_is_kind(o, CLS("NSData")) ? objc_state(o) : NULL;
	return s ? s : &empty;
}

static uint32_t max3(uint32_t a, uint32_t b, uint32_t c)
{
	uint32_t m = a > b ? a : b;
	return m > c ? m : c;
}

/* ---- buffers ----------------------------------------------------------------------- */

/* a copy of n bytes at src (NULL when n is 0); mutable data gets a growable buffer */
static data_state *state_from(const void *src, uint32_t n, int mutable_, uint32_t cap)
{
	data_state *s = calloc(1, sizeof(*s));
	if (!mutable_ && !n)
		return s;
	s->cap = mutable_ ? max3(cap, n, 16) : n;
	s->p = malloc(s->cap);
	if (n)
		memcpy(s->p, src, n);
	s->n = n;
	s->own = 1;
	return s;
}

static id data_new(Class cls, const void *src, uint32_t n, int mutable_)
{
	id d = objc_alloc(cls);
	objc_set_state(d, state_from(src, n, mutable_, n), data_free);
	return d;
}

static id init_with(id self, const void *src, uint32_t n)
{
	objc_set_state(self, state_from(src, n, is_mut(self), n), data_free);
	return self;
}

/* takes a malloc'ed buffer of n bytes (vfs_read_all's) */
static id adopt(id self, uint8_t *buf, uint32_t n, int mutable_)
{
	data_state *s = calloc(1, sizeof(*s));
	if (!mutable_ && !n) {
		free(buf);
	} else {
		s->cap = n;
		if (mutable_ && n < 16) {
			buf = realloc(buf, 16);
			s->cap = 16;
		}
		s->p = buf;
		s->n = n;
		s->own = 1;
	}
	objc_set_state(self, s, data_free);
	return self;
}

static id no_copy(id self, void *p, uint32_t n, int free_when_done)
{
	if (is_mut(self)) {
		/* mutable data needs its own (growable) buffer */
		objc_set_state(self, state_from(p, n, 1, n), data_free);
		if (free_when_done && p)
			free(p);
		return self;
	}
	data_state *s = calloc(1, sizeof(*s));
	if (!n) {
		if (free_when_done && p)
			free(p);
	} else {
		s->p = p;
		s->n = s->cap = n;
		s->own = free_when_done != 0;
	}
	objc_set_state(self, s, data_free);
	return self;
}

/* grow a mutable buffer to hold n bytes */
static void ensure(data_state *s, uint32_t n)
{
	if (n <= s->cap && s->p)
		return;
	uint32_t cap = max3(n, s->cap * 2, 16);
	if (s->own && s->p) {
		s->p = realloc(s->p, cap);
	} else {
		uint8_t *p = malloc(cap);
		if (s->n)
			memcpy(p, s->p, s->n);
		s->p = p;
	}
	s->cap = cap;
	s->own = 1;
}

/* set the length, zero-filling a new tail */
static void set_len(data_state *s, uint32_t n)
{
	if (n > s->n) {
		ensure(s, n);
		memset(s->p + s->n, 0, n - s->n);
	}
	s->n = n;
}

/* the state of a mutable data, made when it has none */
static data_state *MST(id o)
{
	data_state *s = objc_state(o);
	if (!s) {
		s = state_from(NULL, 0, 1, 0);
		objc_set_state(o, s, data_free);
	}
	return s;
}

/* a malloc'ed copy of n bytes (the source may be inside the buffer that
 * changes); zeros when p is NULL */
static uint8_t *dup_bytes(const void *p, uint32_t n)
{
	uint8_t *c = malloc(n ? n : 1);
	if (n && p)
		memcpy(c, p, n);
	else if (n)
		memset(c, 0, n);
	return c;
}

/* ---- errors ------------------------------------------------------------------------ */

static void range_error(id self, const char *what, NSRange r, uint32_t n)
{
	char buf[200];
	snprintf(buf, sizeof(buf), "*** -[%s %s]: range {%u, %u} exceeds data length %u",
	         is_mut(self) ? "NSConcreteMutableData" : "NSConcreteData", what, (unsigned)r.location,
	         (unsigned)r.length, (unsigned)n);
	MSG(CLS("NSException"), S("raise:format:"), nsstr_const("NSRangeException"), nsstr_const("%@"), nsstr(buf));
}

static int check_range(id self, NSRange r, uint32_t n, const char *what)
{
	if (r.location > n || r.length > n - r.location) {
		range_error(self, what, r, n);
		return 0;
	}
	return 1;
}

/* *err = an NSCocoaErrorDomain error (260 no such file, 4 write failed) */
static void set_cocoa_error(void *err, int code, const char *path)
{
	if (!err)
		return;
	id info = path ? MSG(CLS("NSDictionary"), S("dictionaryWithObject:forKey:"), nsstr(path), nsstr_const("NSFilePath")) : 0;
	id e = MSG(CLS("NSError"), S("errorWithDomain:code:userInfo:"), nsstr_const("NSCocoaErrorDomain"), (uint32_t)code, info);
	memcpy(err, &e, 4);
}

/* ---- files ------------------------------------------------------------------------- */

static int hexval(int c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static int utf8_valid(const uint8_t *s, size_t n)
{
	for (size_t i = 0; i < n;) {
		uint8_t c = s[i];
		size_t need = c < 0x80 ? 0 : (c & 0xe0) == 0xc0 ? 1 : (c & 0xf0) == 0xe0 ? 2 : (c & 0xf8) == 0xf0 ? 3 : 9;
		if (need == 9 || i + need >= n)
			return 0;
		for (size_t k = 1; k <= need; k++)
			if ((s[i + k] & 0xc0) != 0x80)
				return 0;
		i += need + 1;
	}
	return 1;
}

/* %XX -> bytes; NULL when the result is not UTF-8 (CFURLCreateStringByReplacingPercentEscapes) */
static char *percent_decode(const char *s, size_t n)
{
	char *out = malloc(n + 1);
	size_t k = 0;
	for (size_t i = 0; i < n; i++) {
		if (s[i] == '%' && i + 2 < n && hexval((unsigned char)s[i + 1]) >= 0 && hexval((unsigned char)s[i + 2]) >= 0) {
			out[k++] = (char)(hexval((unsigned char)s[i + 1]) * 16 + hexval((unsigned char)s[i + 2]));
			i += 2;
		} else {
			out[k++] = s[i];
		}
	}
	out[k] = 0;
	if (!utf8_valid((const uint8_t *)out, k)) {
		free(out);
		return NULL;
	}
	return out;
}

/* the path of a file URL: an NSURL that is a file URL, a "file:" URL string
 * or a plain path (malloc'ed), else NULL */
static char *file_url_path(id url)
{
	if (!url)
		return NULL;
	if (nsstr_is(url)) {
		const char *s = nsstr_utf8(url);
		if (s[0] == '/')
			return strdup(s);
		/* ^file:(//(localhost)?)?(/[^?#]*) */
		if (strncasecmp(s, "file:", 5))
			return NULL;
		const char *p = s + 5;
		if (p[0] == '/' && p[1] == '/') {
			const char *q = p + 2;
			if (!strncasecmp(q, "localhost", 9) && q[9] == '/')
				q += 9;
			if (*q == '/')
				p = q;
		}
		if (*p != '/')
			return NULL;
		return percent_decode(p, strcspn(p, "?#"));
	}
	if (objc_responds(url, S("isFileURL")) && (MSG(url, S("isFileURL")) & 0xff) && objc_responds(url, S("path"))) {
		const char *p = nsstr_utf8(MSG(url, S("path")));
		return p ? strdup(p) : NULL;
	}
	return NULL;
}

/* class factory (self = 0) or initializer (self = the instance, released on failure) */
static id from_file(Class cls, id path, void *err, id self)
{
	const char *ps = path ? nsstr_utf8(path) : NULL;
	if (!ps) {
		objc_release(self);
		return 0;
	}
	uint32_t n = 0;
	uint8_t *bytes = vfs_read_all(ps, &n);
	if (!bytes) {
		set_cocoa_error(err, 260, ps);
		objc_release(self);
		return 0;
	}
	if (self)
		return adopt(self, bytes, n, is_mut(self));
	return objc_autorelease(adopt(objc_alloc(cls), bytes, n, is_mut_cls(cls)));
}

static id from_url(Class cls, id url, void *err, id self)
{
	char *ps = file_url_path(url);
	if (!ps) {
		const char *d = url ? nsstr_utf8(MSG(url, S("description"))) : "nil";
		char key[300];
		snprintf(key, sizeof(key), "fdataurl:%s", d ? d : "?");
		objc_warn_once(key, "foundation: dataWithContentsOfURL: reads file:// URLs only (%s)", d ? d : "?");
		set_cocoa_error(err, 260, NULL);
		objc_release(self);
		return 0;
	}
	id r = from_file(cls, nsstr(ps), err, self);
	free(ps);
	return r;
}

static signed char write_file(id self, const char *ps, void *err, int atomic)
{
	data_state *s = ST(self);
	int ok = ps && vfs_write_all(ps, s->p ? (const void *)s->p : "", s->n, atomic) == 0;
	if (!ok)
		set_cocoa_error(err, 4, ps);
	return (signed char)ok;
}

/* ---- base64 (NSDataBase64EncodingOptions: 1 = 64-char lines, 2 = 76-char lines, 16 = CR, 32 = LF) ---- */

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* malloc'ed, NUL-terminated */
static char *b64_encode(const uint8_t *u, uint32_t n, unsigned opts, uint32_t *out_len)
{
	uint32_t plain = (n + 2) / 3 * 4;
	char *s = malloc(plain + 1);
	uint32_t k = 0;
	for (uint32_t i = 0; i < n; i += 3) {
		uint32_t a = u[i], b = i + 1 < n ? u[i + 1] : 0, c = i + 2 < n ? u[i + 2] : 0;
		uint32_t v = a << 16 | b << 8 | c;
		s[k++] = B64[(v >> 18) & 63];
		s[k++] = B64[(v >> 12) & 63];
		s[k++] = i + 1 < n ? B64[(v >> 6) & 63] : '=';
		s[k++] = i + 2 < n ? B64[v & 63] : '=';
	}
	s[k] = 0;
	uint32_t width = opts & 1 ? 64 : opts & 2 ? 76 : 0;
	if (!width || k <= width) {
		*out_len = k;
		return s;
	}
	char eol[3];
	int ne = 0;
	if (opts & 16)
		eol[ne++] = '\r';
	if (opts & 32)
		eol[ne++] = '\n';
	if (!ne) {
		eol[ne++] = '\r';
		eol[ne++] = '\n';
	}
	char *out = malloc(k + (k / width + 1) * (uint32_t)ne + 1);
	uint32_t o = 0;
	for (uint32_t i = 0; i < k; i += width) {
		if (i) {
			memcpy(out + o, eol, (size_t)ne);
			o += (uint32_t)ne;
		}
		uint32_t len = k - i < width ? k - i : width;
		memcpy(out + o, s + i, len);
		o += len;
	}
	out[o] = 0;
	free(s);
	*out_len = o;
	return out;
}

/* malloc'ed bytes, or NULL when the text is not valid base64 (ignore: skip other characters) */
static uint8_t *b64_decode(const char *s, size_t n, int ignore, uint32_t *out_n)
{
	uint8_t *out = malloc(n / 4 * 3 + 3);
	uint32_t acc = 0, k = 0;
	int bits = 0, pad = 0;
	for (size_t i = 0; i < n; i++) {
		int c = (unsigned char)s[i];
		if (c == '=') {
			pad++;
			continue;
		}
		const char *at = c ? strchr(B64, c) : NULL;
		int v = at ? (int)(at - B64) : -1;
		if (v < 0) {
			if (ignore || c == '\n' || c == '\r' || c == ' ' || c == '\t')
				continue;
			free(out);
			return NULL;
		}
		if (pad) {   /* data after padding */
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
	*out_n = k;
	return out;
}

static id init_base64(id self, const char *text, size_t n, int ignore)
{
	uint32_t len = 0;
	uint8_t *b = b64_decode(text ? text : "", text ? n : 0, ignore, &len);
	if (!b) {
		objc_release(self);
		return 0;
	}
	init_with(self, b, len);
	free(b);
	return self;
}

/* ---- NSData: constructors ------------------------------------------------------------ */

id data_m_data(id cls, SEL _cmd) { (void)_cmd; return objc_autorelease(data_new(cls, NULL, 0, is_mut_cls(cls))); }

id data_m_with_bytes(id cls, SEL _cmd, void *p, unsigned int n)
{
	(void)_cmd;
	return objc_autorelease(data_new(cls, p, n, is_mut_cls(cls)));
}

id data_m_with_bytes_nocopy(id cls, SEL _cmd, void *p, unsigned int n)
{
	(void)_cmd;
	return objc_autorelease(no_copy(objc_alloc(cls), p, n, 1));
}

id data_m_with_bytes_nocopy_free(id cls, SEL _cmd, void *p, unsigned int n, signed char free_when_done)
{
	(void)_cmd;
	return objc_autorelease(no_copy(objc_alloc(cls), p, n, free_when_done));
}

id data_m_with_data(id cls, SEL _cmd, id o)
{
	(void)_cmd;
	data_state *s = ST(o);
	return objc_autorelease(data_new(cls, s->p, s->n, is_mut_cls(cls)));
}

id data_m_with_file(id cls, SEL _cmd, id path) { (void)_cmd; return from_file(cls, path, NULL, 0); }

id data_m_with_file_opts(id cls, SEL _cmd, id path, unsigned int opts, void *err)
{
	(void)_cmd;
	(void)opts;
	return from_file(cls, path, err, 0);
}

id data_m_with_url(id cls, SEL _cmd, id url) { (void)_cmd; return from_url(cls, url, NULL, 0); }

id data_m_with_url_opts(id cls, SEL _cmd, id url, unsigned int opts, void *err)
{
	(void)_cmd;
	(void)opts;
	return from_url(cls, url, err, 0);
}

id data_m_init(id self, SEL _cmd) { (void)_cmd; return init_with(self, NULL, 0); }
id data_m_init_bytes(id self, SEL _cmd, void *p, unsigned int n) { (void)_cmd; return init_with(self, p, n); }
id data_m_init_nocopy(id self, SEL _cmd, void *p, unsigned int n) { (void)_cmd; return no_copy(self, p, n, 1); }

id data_m_init_nocopy_free(id self, SEL _cmd, void *p, unsigned int n, signed char free_when_done)
{
	(void)_cmd;
	return no_copy(self, p, n, free_when_done);
}

id data_m_init_data(id self, SEL _cmd, id o)
{
	(void)_cmd;
	data_state *s = ST(o);
	return init_with(self, s->p, s->n);
}

id data_m_init_file(id self, SEL _cmd, id path) { (void)_cmd; return from_file(0, path, NULL, self); }

id data_m_init_file_opts(id self, SEL _cmd, id path, unsigned int opts, void *err)
{
	(void)_cmd;
	(void)opts;
	return from_file(0, path, err, self);
}

id data_m_init_url(id self, SEL _cmd, id url) { (void)_cmd; return from_url(0, url, NULL, self); }

id data_m_init_url_opts(id self, SEL _cmd, id url, unsigned int opts, void *err)
{
	(void)_cmd;
	(void)opts;
	return from_url(0, url, err, self);
}

/* NSDataBase64DecodingIgnoreUnknownCharacters = 1 */
id data_m_init_base64_string(id self, SEL _cmd, id s, unsigned int opts)
{
	(void)_cmd;
	const char *t = s ? nsstr_utf8(s) : NULL;
	return init_base64(self, t, t ? strlen(t) : 0, (opts & 1) != 0);
}

id data_m_init_base64_data(id self, SEL _cmd, id d, unsigned int opts)
{
	(void)_cmd;
	data_state *s = ST(d);
	return init_base64(self, (const char *)s->p, s->n, (opts & 1) != 0);
}

/* -initWithBase64Encoding: (iOS 4) skips every other character */
id data_m_init_base64_encoding(id self, SEL _cmd, id s)
{
	(void)_cmd;
	const char *t = s ? nsstr_utf8(s) : NULL;
	uint32_t len = 0;
	uint8_t *b = b64_decode(t ? t : "", t ? strlen(t) : 0, 1, &len);
	init_with(self, b, b ? len : 0);
	free(b);
	return self;
}

/* ---- NSData: access ------------------------------------------------------------------ */

unsigned int data_m_length(id self, SEL _cmd) { (void)_cmd; return ST(self)->n; }
void *data_m_bytes(id self, SEL _cmd) { (void)_cmd; return ST(self)->p; }

void data_m_get_bytes(id self, SEL _cmd, void *p)
{
	(void)_cmd;
	data_state *s = ST(self);
	if (s->n)
		memmove(p, s->p, s->n);
}

void data_m_get_bytes_length(id self, SEL _cmd, void *p, unsigned int n)
{
	(void)_cmd;
	data_state *s = ST(self);
	uint32_t k = n < s->n ? n : s->n;
	if (k)
		memmove(p, s->p, k);
}

void data_m_get_bytes_range(id self, SEL _cmd, void *p, NSRange r)
{
	(void)_cmd;
	data_state *s = ST(self);
	if (!check_range(self, r, s->n, "getBytes:range:"))
		return;
	if (r.length)
		memmove(p, s->p + r.location, r.length);
}

id data_m_subdata(id self, SEL _cmd, NSRange r)
{
	(void)_cmd;
	data_state *s = ST(self);
	if (!check_range(self, r, s->n, "subdataWithRange:"))
		return 0;
	return objc_autorelease(data_new(CLS("NSData"), s->p + r.location, r.length, 0));
}

/* NSDataSearchBackwards 1, NSDataSearchAnchored 2 */
NSRange data_m_range_of_data(id self, SEL _cmd, id d, unsigned int opts, NSRange r)
{
	(void)_cmd;
	NSRange none = { NS_NOT_FOUND, 0 };
	data_state *s = ST(self), *t = ST(d);
	if (!check_range(self, r, s->n, "rangeOfData:options:range:"))
		return none;
	if (!t->n || t->n > r.length)
		return none;
	const uint8_t *hay = s->p + r.location;
	int64_t last = (int64_t)r.length - t->n;
	if (opts & 2) {
		int64_t i = opts & 1 ? last : 0;
		if (!memcmp(hay + i, t->p, t->n))
			return (NSRange){ r.location + (uint32_t)i, t->n };
		return none;
	}
	if (opts & 1) {
		for (int64_t i = last; i >= 0; i--)
			if (!memcmp(hay + i, t->p, t->n))
				return (NSRange){ r.location + (uint32_t)i, t->n };
	} else {
		for (int64_t i = 0; i <= last; i++)
			if (!memcmp(hay + i, t->p, t->n))
				return (NSRange){ r.location + (uint32_t)i, t->n };
	}
	return none;
}

static int data_equal(id a, id b)
{
	data_state *x = ST(a), *y = ST(b);
	return x->n == y->n && (!x->n || !memcmp(x->p, y->p, x->n));
}

signed char data_m_is_equal(id self, SEL _cmd, id o)
{
	(void)_cmd;
	if (o == self)
		return 1;
	return o && objc_is_kind(o, CLS("NSData")) && data_equal(self, o);
}

/* CFHashBytes (the ELF hash) of the first 80 bytes, as CFData */
unsigned int data_m_hash(id self, SEL _cmd)
{
	(void)_cmd;
	data_state *s = ST(self);
	uint32_t n = s->n < 80 ? s->n : 80, H = 0;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t T1 = (H << 4) + s->p[i];
		uint32_t T2 = T1 & 0xf0000000u;
		if (T2)
			T1 ^= T2 >> 24;
		H = T1 & ~T2;
	}
	return H;
}

/* <01020304 05> */
id data_m_description(id self, SEL _cmd)
{
	(void)_cmd;
	static const char HEX[] = "0123456789abcdef";
	data_state *s = ST(self);
	char *out = malloc(s->n * 2 + s->n / 4 + 3), *q = out;
	*q++ = '<';
	for (uint32_t i = 0; i < s->n; i++) {
		if (i && !(i & 3))
			*q++ = ' ';
		*q++ = HEX[s->p[i] >> 4];
		*q++ = HEX[s->p[i] & 15];
	}
	*q++ = '>';
	*q = 0;
	id r = nsstr(out);
	free(out);
	return r;
}

id data_m_copy(id self, SEL _cmd, void *zone)
{
	(void)_cmd;
	(void)zone;
	if (!is_mut(self) && objc_state(self))
		return objc_retain(self);
	data_state *s = ST(self);
	return data_new(CLS("NSData"), s->p, s->n, 0);
}

id data_m_mutable_copy(id self, SEL _cmd, void *zone)
{
	(void)_cmd;
	(void)zone;
	data_state *s = ST(self);
	return data_new(CLS("NSMutableData"), s->p, s->n, 1);
}

/* ---- NSData: writing and base64 ------------------------------------------------------ */

signed char data_m_write_file(id self, SEL _cmd, id path, signed char atomically)
{
	(void)_cmd;
	return write_file(self, path ? nsstr_utf8(path) : NULL, NULL, atomically != 0);
}

/* NSDataWritingAtomic = 1 */
signed char data_m_write_file_opts(id self, SEL _cmd, id path, unsigned int opts, void *err)
{
	(void)_cmd;
	return write_file(self, path ? nsstr_utf8(path) : NULL, err, (opts & 1) != 0);
}

signed char data_m_write_url(id self, SEL _cmd, id url, signed char atomically)
{
	(void)_cmd;
	char *ps = file_url_path(url);
	if (!ps)
		return 0;
	signed char ok = write_file(self, ps, NULL, atomically != 0);
	free(ps);
	return ok;
}

signed char data_m_write_url_opts(id self, SEL _cmd, id url, unsigned int opts, void *err)
{
	(void)_cmd;
	char *ps = file_url_path(url);
	if (!ps) {
		set_cocoa_error(err, 4, NULL);
		return 0;
	}
	signed char ok = write_file(self, ps, err, (opts & 1) != 0);
	free(ps);
	return ok;
}

id data_m_base64_string(id self, SEL _cmd, unsigned int opts)
{
	(void)_cmd;
	data_state *s = ST(self);
	uint32_t n;
	char *t = b64_encode(s->p, s->n, opts, &n);
	id r = nsstr(t);
	free(t);
	return r;
}

id data_m_base64_data(id self, SEL _cmd, unsigned int opts)
{
	(void)_cmd;
	data_state *s = ST(self);
	uint32_t n;
	char *t = b64_encode(s->p, s->n, opts, &n);
	id r = objc_autorelease(data_new(CLS("NSData"), t, n, 0));
	free(t);
	return r;
}

id data_m_base64_encoding(id self, SEL _cmd) { return data_m_base64_string(self, _cmd, 0); }

/* ---- NSMutableData ------------------------------------------------------------------- */

static id init_capacity(id self, uint32_t cap, uint32_t len)
{
	data_state *s = state_from(NULL, 0, 1, cap);
	set_len(s, len);
	objc_set_state(self, s, data_free);
	return self;
}

id mdata_m_with_capacity(id cls, SEL _cmd, unsigned int cap) { (void)_cmd; return objc_autorelease(init_capacity(objc_alloc(cls), cap, 0)); }
id mdata_m_with_length(id cls, SEL _cmd, unsigned int n) { (void)_cmd; return objc_autorelease(init_capacity(objc_alloc(cls), n, n)); }
id mdata_m_init_capacity(id self, SEL _cmd, unsigned int cap) { (void)_cmd; return init_capacity(self, cap, 0); }
id mdata_m_init_length(id self, SEL _cmd, unsigned int n) { (void)_cmd; return init_capacity(self, n, n); }

void *mdata_m_mutable_bytes(id self, SEL _cmd)
{
	(void)_cmd;
	data_state *s = MST(self);
	ensure(s, s->n);
	return s->p;
}

void mdata_m_set_length(id self, SEL _cmd, unsigned int n) { (void)_cmd; set_len(MST(self), n); }

void mdata_m_increase_length(id self, SEL _cmd, unsigned int n)
{
	(void)_cmd;
	data_state *s = MST(self);
	set_len(s, s->n + n);
}

/* the source may be inside our own buffer (appending a data to itself) */
void mdata_m_append_bytes(id self, SEL _cmd, void *p, unsigned int n)
{
	(void)_cmd;
	if (!n)
		return;
	data_state *s = MST(self);
	uint8_t *src = dup_bytes(p, n);
	ensure(s, s->n + n);
	memcpy(s->p + s->n, src, n);
	s->n += n;
	free(src);
}

void mdata_m_append_data(id self, SEL _cmd, id d)
{
	data_state *o = ST(d);
	if (o->n)
		mdata_m_append_bytes(self, _cmd, o->p, o->n);
}

void mdata_m_replace(id self, SEL _cmd, NSRange r, void *p)
{
	(void)_cmd;
	data_state *s = MST(self);
	if (r.location > s->n) {
		range_error(self, "replaceBytesInRange:withBytes:", r, s->n);
		return;
	}
	uint8_t *src = dup_bytes(p, r.length);
	if (r.location + r.length > s->n)
		set_len(s, r.location + r.length);
	if (r.length)
		memcpy(s->p + r.location, src, r.length);
	free(src);
}

void mdata_m_replace_length(id self, SEL _cmd, NSRange r, void *p, unsigned int n)
{
	(void)_cmd;
	data_state *s = MST(self);
	if (!check_range(self, r, s->n, "replaceBytesInRange:withBytes:length:"))
		return;
	uint8_t *src = dup_bytes(p, n);   /* NULL bytes: zeros */
	uint32_t tail_n = s->n - r.location - r.length;
	uint8_t *tail = dup_bytes(s->p + r.location + r.length, tail_n);
	uint32_t len = r.location + n + tail_n;
	ensure(s, len);
	if (n)
		memcpy(s->p + r.location, src, n);
	if (tail_n)
		memcpy(s->p + r.location + n, tail, tail_n);
	s->n = len;
	free(src);
	free(tail);
}

void mdata_m_reset(id self, SEL _cmd, NSRange r)
{
	(void)_cmd;
	data_state *s = MST(self);
	if (r.location > s->n) {
		range_error(self, "resetBytesInRange:", r, s->n);
		return;
	}
	if (r.location + r.length > s->n)
		set_len(s, r.location + r.length);
	if (r.length)
		memset(s->p + r.location, 0, r.length);
}

void mdata_m_set_data(id self, SEL _cmd, id d)
{
	(void)_cmd;
	data_state *o = ST(d);
	uint8_t *src = dup_bytes(o->p, o->n);
	uint32_t n = o->n;
	data_state *s = MST(self);
	ensure(s, n);
	if (n)
		memcpy(s->p, src, n);
	s->n = n;
	free(src);
}
