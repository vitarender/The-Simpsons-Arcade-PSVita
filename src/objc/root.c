/*
 * Root classes owned by the runtime: NSObject with the
 * NSObject protocol on both sides, Protocol, NSString / NSMutableString /
 * __NSCFConstantString (the core of NSString: its state, literals, equality
 * and hash; Foundation adds the rest), NSAutoreleasePool, and the runtime's
 * class/selector <-> string functions. The methods are listed in objc.def.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "macho.h"
#include "objc_internal.h"

static Class cls_nsstring, cls_nsmutablestring;

/* ---- UTF-8 / UTF-16 ------------------------------------------------------------ */

uint16_t *utf8_to_u16(const char *s, size_t n, uint32_t *out_len)
{
	uint16_t *out = malloc((n + 1) * sizeof(uint16_t));
	uint32_t k = 0;
	const uint8_t *p = (const uint8_t *)s, *end = p + n;
	while (p < end) {
		uint32_t c = *p, need;
		if (c < 0x80) {
			out[k++] = (uint16_t)c;
			p++;
			continue;
		}
		if ((c & 0xe0) == 0xc0) { c &= 0x1f; need = 1; }
		else if ((c & 0xf0) == 0xe0) { c &= 0x0f; need = 2; }
		else if ((c & 0xf8) == 0xf0) { c &= 0x07; need = 3; }
		else { out[k++] = 0xfffd; p++; continue; }
		uint32_t i;
		for (i = 1; i <= need && p + i < end; i++)
			if ((p[i] & 0xc0) != 0x80)
				break;
		if (i <= need) {   /* truncated or not a continuation byte */
			out[k++] = 0xfffd;
			p++;
			continue;
		}
		for (i = 1; i <= need; i++)
			c = (c << 6) | (p[i] & 0x3f);
		p += need + 1;
		if (c >= 0x10000) {
			c -= 0x10000;
			out[k++] = (uint16_t)(0xd800 | (c >> 10));
			out[k++] = (uint16_t)(0xdc00 | (c & 0x3ff));
		} else {
			out[k++] = (uint16_t)c;
		}
	}
	out[k] = 0;
	if (out_len)
		*out_len = k;
	return out;
}

char *u16_to_utf8(const uint16_t *s, uint32_t n)
{
	char *out = malloc(n * 3 + 1), *q = out;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t c = s[i];
		if (c >= 0xd800 && c < 0xdc00 && i + 1 < n && s[i + 1] >= 0xdc00 && s[i + 1] < 0xe000) {
			c = 0x10000 + ((c - 0xd800) << 10) + (s[i + 1] - 0xdc00);
			i++;
		}
		if (c < 0x80) {
			*q++ = (char)c;
		} else if (c < 0x800) {
			*q++ = (char)(0xc0 | (c >> 6));
			*q++ = (char)(0x80 | (c & 0x3f));
		} else if (c < 0x10000) {
			*q++ = (char)(0xe0 | (c >> 12));
			*q++ = (char)(0x80 | ((c >> 6) & 0x3f));
			*q++ = (char)(0x80 | (c & 0x3f));
		} else {
			*q++ = (char)(0xf0 | (c >> 18));
			*q++ = (char)(0x80 | ((c >> 12) & 0x3f));
			*q++ = (char)(0x80 | ((c >> 6) & 0x3f));
			*q++ = (char)(0x80 | (c & 0x3f));
		}
	}
	*q = 0;
	return out;
}

/* ---- NSString state ------------------------------------------------------------- */

static void str_free(void *p)
{
	nsstr_state *st = p;
	free(st->chars);
	free(st->utf8);
	free(st);
}

int nsstr_is(id obj)
{
	if (!obj)
		return 0;
	cls_info *ci = objc_info(object_class(obj));
	if (!ci)
		return 0;
	if (ci->str_kind < 0)
		ci->str_kind = class_is_subclass(ci->addr, cls_nsstring);
	return ci->str_kind;
}

/* CFString literal / nsstr_const object: isa, flags, chars, length */
static nsstr_state *literal_state(id s)
{
	const uint32_t *w = (const uint32_t *)(uintptr_t)s;
	uint32_t flags = w[1], n = w[3];
	nsstr_state *st = calloc(1, sizeof(*st));
	st->chars = malloc((n + 1) * sizeof(uint16_t));
	if (flags & 0x10) {   /* __kCFIsUnicode: UTF-16 units as they are */
		memcpy(st->chars, (const void *)(uintptr_t)w[2], n * 2);
	} else {              /* 8-bit ASCII string literal (UTF-16 used for non-ASCII) */
		const uint8_t *p = (const uint8_t *)(uintptr_t)w[2];
		for (uint32_t i = 0; i < n; i++)
			st->chars[i] = p[i];
	}
	st->chars[n] = 0;
	st->len = st->cap = n;
	return st;
}

nsstr_state *nsstr_state_of(id s)
{
	if (!nsstr_is(s))
		return NULL;
	nsstr_state *st = objc_state(s);
	if (st)
		return st;
	if (object_class(s) == objc_const_string_class && !objc_header(s)) {
		st = literal_state(s);
		objc_set_state(s, st, NULL);   /* literals are immortal */
	} else {
		st = calloc(1, sizeof(*st));   /* an NSString nobody initialized: empty */
		st->chars = calloc(1, sizeof(uint16_t));
		objc_set_state(s, st, str_free);
	}
	return st;
}

const uint16_t *nsstr_chars(id s, uint32_t *len)
{
	nsstr_state *st = nsstr_state_of(s);
	if (!st) {
		if (len)
			*len = 0;
		return NULL;
	}
	if (len)
		*len = st->len;
	return st->chars;
}

const char *nsstr_utf8(id s)
{
	nsstr_state *st = nsstr_state_of(s);
	if (!st)
		return NULL;
	if (!st->utf8)
		st->utf8 = u16_to_utf8(st->chars, st->len);
	return st->utf8;
}

void nsstr_set(id s, const uint16_t *chars, uint32_t n)
{
	nsstr_state *st = nsstr_state_of(s);
	if (!st)
		return;
	if (n > st->cap || !st->chars) {
		uint16_t *c = malloc((n + 1) * sizeof(uint16_t));
		if (n)
			memcpy(c, chars, n * 2);
		free(st->chars);
		st->chars = c;
		st->cap = n;
	} else if (n) {
		memmove(st->chars, chars, n * 2);
	}
	st->chars[n] = 0;
	st->len = n;
	free(st->utf8);
	st->utf8 = NULL;
}

static id new_string(Class c, uint16_t *chars, uint32_t n)
{
	id s = objc_alloc(c);
	nsstr_state *st = calloc(1, sizeof(*st));
	st->chars = chars;
	st->len = st->cap = n;
	objc_set_state(s, st, str_free);
	return s;
}

id nsstr_new_u16(const uint16_t *chars, uint32_t n, int mutable_)
{
	uint16_t *c = malloc((n + 1) * sizeof(uint16_t));
	if (n)
		memcpy(c, chars, n * 2);
	c[n] = 0;
	return new_string(mutable_ ? cls_nsmutablestring : cls_nsstring, c, n);
}

id nsstr_new(const char *utf8)
{
	uint32_t n;
	uint16_t *c = utf8_to_u16(utf8, strlen(utf8), &n);
	return new_string(cls_nsstring, c, n);
}

id nsstr(const char *utf8) { return utf8 ? objc_autorelease(nsstr_new(utf8)) : 0; }

static strmap consts;

/* laid out like a CFString literal so CF-style readers work too */
id nsstr_const(const char *utf8)
{
	id s = (id)strmap_get(&consts, utf8);
	if (s)
		return s;
	uint32_t n;
	uint16_t *c = utf8_to_u16(utf8, strlen(utf8), &n);
	s = objc_alloc_bytes(objc_const_string_class, 16);
	uint32_t *w = (uint32_t *)(uintptr_t)s;
	w[1] = 0x7d0;   /* UTF-16 */
	w[2] = (uint32_t)(uintptr_t)c;
	w[3] = n;
	nsstr_state *st = calloc(1, sizeof(*st));
	st->chars = c;
	st->len = st->cap = n;
	objc_set_state(s, st, NULL);
	objc_make_immortal(s);
	strmap_put(&consts, strdup(utf8), s);
	return s;
}

/* CFStringHashCharacters (CF-855), so hash-ordered collections enumerate as on a device */
uint32_t nsstr_hash(const uint16_t *c, uint32_t len)
{
	uint32_t r = len;
#define FOUR(i) (r = r * 67503105u + c[i] * 16974593u + c[(i) + 1] * 66049u + c[(i) + 2] * 257u + c[(i) + 3])
	if (len <= 96) {
		uint32_t end4 = len & ~3u, i = 0;
		for (; i < end4; i += 4)
			FOUR(i);
		for (; i < len; i++)
			r = r * 257u + c[i];
	} else {
		for (uint32_t i = 0; i < 32; i += 4)
			FOUR(i);
		for (uint32_t i = (len >> 1) - 16, e = i + 32; i < e; i += 4)
			FOUR(i);
		for (uint32_t i = len - 32; i < len; i += 4)
			FOUR(i);
	}
#undef FOUR
	return r + (r << (len & 31));
}

/* ---- NSString core methods ---------------------------------------------------------- */

unsigned int nsstr_m_length(id self, SEL _cmd)
{
	(void)_cmd;
	uint32_t n;
	nsstr_chars(self, &n);
	return n;
}

unsigned short nsstr_m_char_at(id self, SEL _cmd, unsigned int i)
{
	(void)_cmd;
	uint32_t n;
	const uint16_t *c = nsstr_chars(self, &n);
	if (i >= n)
		objc_fatal("-[NSString characterAtIndex:]: index %u beyond bounds %u", i, (unsigned)n);
	return c[i];
}

id nsstr_m_copy(id self, SEL _cmd, void *zone)
{
	(void)_cmd;
	(void)zone;
	if (objc_is_kind(self, cls_nsmutablestring)) {
		uint32_t n;
		const uint16_t *c = nsstr_chars(self, &n);
		return nsstr_new_u16(c, n, 0);
	}
	return objc_retain(self);
}

id nsstr_m_mutable_copy(id self, SEL _cmd, void *zone)
{
	(void)_cmd;
	(void)zone;
	uint32_t n;
	const uint16_t *c = nsstr_chars(self, &n);
	return nsstr_new_u16(c, n, 1);
}

signed char nsstr_m_is_equal(id self, SEL _cmd, id o)
{
	(void)_cmd;
	if (o == self)
		return 1;
	if (!o || !nsstr_is(o))
		return 0;
	uint32_t n1, n2;
	const uint16_t *a = nsstr_chars(self, &n1), *b = nsstr_chars(o, &n2);
	return n1 == n2 && (!n1 || memcmp(a, b, n1 * 2) == 0);
}

unsigned int nsstr_m_hash(id self, SEL _cmd)
{
	(void)_cmd;
	uint32_t n;
	const uint16_t *c = nsstr_chars(self, &n);
	return nsstr_hash(c, n);
}

/* ---- NSObject ------------------------------------------------------------------------ */

static uint32_t default_zone[4];

id objc_m_self(id self, SEL _cmd) { (void)_cmd; return self; }
id objc_m_self_p(id self, SEL _cmd, void *p) { (void)_cmd; (void)p; return self; }
void objc_m_nop(id self, SEL _cmd) { (void)self; (void)_cmd; }
signed char objc_m_no(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
unsigned int objc_m_uint_max(id self, SEL _cmd) { (void)self; (void)_cmd; return 0xffffffffu; }
void *objc_m_zone(id self, SEL _cmd) { (void)self; (void)_cmd; return default_zone; }
unsigned int objc_m_hash(id self, SEL _cmd) { (void)_cmd; return self; }
signed char objc_m_is_equal(id self, SEL _cmd, id o) { (void)_cmd; return self == o; }
id objc_m_nil_sel(id self, SEL _cmd, SEL s) { (void)self; (void)_cmd; (void)s; return 0; }

/* +alloc is [self allocWithZone:nil], so classes that override allocWithZone: work */
id objc_m_alloc(id self, SEL _cmd) { (void)_cmd; return MSG(self, S("allocWithZone:"), 0); }
id objc_m_alloc_with_zone(id self, SEL _cmd, void *zone) { (void)_cmd; (void)zone; return objc_alloc(self); }
id objc_m_new(id self, SEL _cmd) { (void)_cmd; return MSG(MSG(self, S("alloc")), S("init")); }

id objc_m_class(id self, SEL _cmd) { (void)_cmd; return object_class(self); }
id objc_m_superclass_i(id self, SEL _cmd) { (void)_cmd; return class_super(object_class(self)); }
id objc_m_superclass_c(id self, SEL _cmd) { (void)_cmd; return class_super(self); }
signed char objc_m_is_kind(id self, SEL _cmd, id c) { (void)_cmd; return (signed char)objc_is_kind(self, c); }
signed char objc_m_is_member(id self, SEL _cmd, id c) { (void)_cmd; return object_class(self) == c; }
signed char objc_m_is_subclass(id self, SEL _cmd, id c) { (void)_cmd; return (signed char)class_is_subclass(self, c); }
signed char objc_m_responds(id self, SEL _cmd, SEL s) { (void)_cmd; return s && objc_responds(self, s); }

signed char objc_m_instances_respond(id self, SEL _cmd, SEL s)
{
	(void)_cmd;
	cls_info *ci = objc_info(self);
	return ci && s && objc_find_method(ci, objc_canon_sel(s)) != NULL;
}

/* [self class] is the instance's class, or the class object itself for a + method */
signed char objc_m_conforms(id self, SEL _cmd, id proto)
{
	(void)_cmd;
	const char *n = objc_protocol_name(proto);
	return n && class_conforms(object_class(self), n);
}

signed char objc_m_conforms_c(id self, SEL _cmd, id proto)
{
	(void)_cmd;
	const char *n = objc_protocol_name(proto);
	return n && class_conforms(self, n);
}

static uintptr_t imp_or_unknown(Class c, SEL s)
{
	uintptr_t imp = class_lookup(c, s);
	return imp ? imp : (uintptr_t)objc_unknown_imp;
}

void *objc_m_method_for(id self, SEL _cmd, SEL s) { (void)_cmd; return (void *)imp_or_unknown(object_class(self), s); }
void *objc_m_instance_method_for(id self, SEL _cmd, SEL s) { (void)_cmd; return (void *)imp_or_unknown(self, s); }

id objc_m_description(id self, SEL _cmd)
{
	(void)_cmd;
	char buf[160];
	snprintf(buf, sizeof(buf), "<%s: 0x%08x>", object_class_name(self), (unsigned)self);
	return nsstr(buf);
}

id objc_m_class_description(id self, SEL _cmd) { (void)_cmd; return nsstr(class_name(self)); }
id objc_m_debug_description(id self, SEL _cmd) { (void)_cmd; return MSG(self, S("description")); }
id objc_m_copy(id self, SEL _cmd) { (void)_cmd; return MSG(self, S("copyWithZone:"), 0); }
id objc_m_mutable_copy(id self, SEL _cmd) { (void)_cmd; return MSG(self, S("mutableCopyWithZone:"), 0); }

/* performSelector: shifts the arguments down and sends */
id objc_m_perform0(id self, SEL _cmd, SEL s) { (void)_cmd; return MSG(self, s); }
id objc_m_perform1(id self, SEL _cmd, SEL s, id a) { (void)_cmd; return MSG(self, s, a); }
id objc_m_perform2(id self, SEL _cmd, SEL s, id a, id b) { (void)_cmd; return MSG(self, s, a, b); }

void objc_m_not_recognized(id self, SEL _cmd, SEL s)
{
	(void)_cmd;
	cls_info *ci = objc_info(object_class(self));
	objc_fatal("%c[%s %s]: unrecognized selector sent to %s 0x%08x", ci && ci->is_meta ? '+' : '-',
	           ci ? ci->name : "?", sel_name(s), ci && ci->is_meta ? "class" : "instance", (unsigned)self);
}

/* ---- NSAutoreleasePool: each pool object owns one objc_pool_push level ----------------- */

id pool_m_init(id self, SEL _cmd)
{
	(void)_cmd;
	objc_set_state(self, (void *)(uintptr_t)objc_pool_push(), NULL);
	return self;
}

void pool_m_drain(id self, SEL _cmd)
{
	(void)_cmd;
	uint32_t token = (uint32_t)(uintptr_t)objc_state(self);
	if (token)
		objc_pool_pop(token);
	objc_set_state(self, NULL, NULL);
	objc_dispose(self);
}

id pool_m_cannot(id self, SEL _cmd)
{
	char key[64];
	snprintf(key, sizeof(key), "pool-%s", sel_name(_cmd));
	objc_warn_once(key, "cannot %s an autorelease pool", sel_name(_cmd));
	return self;
}

/* ---- class / selector <-> string (Foundation functions that belong here) --------------- */

id hle_NSStringFromClass(id cls) { return cls ? nsstr(class_name(cls)) : 0; }
id hle_NSStringFromSelector(SEL sel) { return sel ? nsstr(sel_name(sel)) : 0; }

/* A framework class the port does not implement (an empty stub made so the
 * image's binds resolve) is not available: nil, as for a framework missing
 * on an older iOS when checking optional weak-linked classes (
 * IsAvailable, -[GCLiteManager isGameCenterAvailable]) test GKLocalPlayer
 * this way, so Game Center stays off. */
id hle_NSClassFromString(id name)
{
	const char *n = nsstr_utf8(name);
	cls_info *ci = n ? objc_info_by_name(n) : NULL;
	if (ci && ci->stub) {
		objc_warn_once(n, "objc: NSClassFromString(@\"%s\") = nil (not implemented in the port)", n);
		return 0;
	}
	return n ? objc_class(n) : 0;
}

SEL hle_NSSelectorFromString(id name)
{
	const char *n = nsstr_utf8(name);
	return n ? sel_get(n) : 0;
}

void objc_root_init(void)
{
	cls_nsstring = objc_class("NSString");
	cls_nsmutablestring = objc_class("NSMutableString");
	objc_const_string_class = objc_class("__NSCFConstantString");
	import_register("___CFConstantStringClassReference", objc_const_string_class);
}
