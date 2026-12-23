/*
 * CoreFoundation CFString and CFUUID HLE (toll-free bridged with NSString).
 */
#include <psp2/kernel/rng.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "objc.h"

/* nsstring.c */
uint32_t nsstring_ns_to_cf(uint32_t ns);
uint32_t nsstring_cf_to_ns(uint32_t cf);
const char *nsstring_iana_name(uint32_t cf);
uint32_t nsstring_iana_to_cf(const char *name);
id nsstring_add_percent_escapes(id s, id leave, id escape, uint32_t ns_enc);
id nsstring_replace_percent_escapes(id s, id leave, uint32_t ns_enc);

/* ---- strings ---------------------------------------------------------------------------- */

/* CF dispatches to -appendString: for an NSMutableString, as here */
void hle_CFStringAppendCharacters(id s, void *chars, int n)
{
	if (!objc_is_kind(s, CLS("NSMutableString")))
		objc_fatal("CFStringAppendCharacters: %s 0x%08x is not a mutable string", object_class_name(s), (unsigned)s);
	if (n <= 0 || !chars)
		return;
	uint16_t *u = malloc((size_t)n * sizeof(uint16_t));
	memcpy(u, chars, (size_t)n * sizeof(uint16_t));   /* any alignment */
	id t = nsstr_new_u16(u, (uint32_t)n, 0);
	free(u);
	MSG(s, S("appendString:"), t);
	objc_release(t);
}

id hle_CFStringConvertEncodingToIANACharSetName(unsigned int enc)
{
	const char *n = nsstring_iana_name(enc);
	return n ? nsstr_const(n) : 0;
}

unsigned int hle_CFStringConvertIANACharSetNameToEncoding(id name)
{
	const char *n = nsstr_utf8(name);
	return nsstring_iana_to_cf(n ? n : "");
}

unsigned int hle_CFStringConvertEncodingToNSStringEncoding(unsigned int enc) { return nsstring_cf_to_ns(enc); }

unsigned int hle_CFStringConvertNSStringEncodingToEncoding(unsigned int enc) { return nsstring_ns_to_cf(enc); }

/* INT_MAX / INT_MIN on overflow, matching -[NSString intValue] */
int hle_CFStringGetIntValue(id s) { return s ? (int)MSG(s, S("intValue")) : 0; }

/* ---- URL percent escapes (+1 results, CFStringEncoding arguments) ---------------------- */

id hle_CFURLCreateStringByAddingPercentEscapes(void *alloc, id s, id leave, id escape, unsigned int enc)
{
	(void)alloc;
	return s ? nsstring_add_percent_escapes(s, leave, escape, nsstring_cf_to_ns(enc)) : 0;
}

/* leave: NULL leaves every escape, @"" replaces them all */
id hle_CFURLCreateStringByReplacingPercentEscapesUsingEncoding(void *alloc, id s, id leave, unsigned int enc)
{
	(void)alloc;
	return s ? nsstring_replace_percent_escapes(s, leave, nsstring_cf_to_ns(enc)) : 0;
}

/* ---- UUIDs ---------------------------------------------------------------------------------- */

typedef struct {
	uint8_t b[16];
} uuid_state;

static const uint8_t *uuid_of(id o)
{
	if (!o || !objc_is_kind(o, CLS("__NSCFUUID")))
		return NULL;
	uuid_state *u = objc_state(o);
	return u ? u->b : NULL;
}

static void uuid_string(char *out, size_t size, const uint8_t *b)
{
	snprintf(out, size, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X", b[0], b[1], b[2], b[3],
	         b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

/* version 4 (random), as CFUUIDCreate makes them on iOS */
id hle_CFUUIDCreate(void *alloc)
{
	(void)alloc;
	uuid_state *u = malloc(sizeof(*u));
	if (sceKernelGetRandomNumber(u->b, sizeof(u->b)) < 0)
		for (int i = 0; i < 16; i++)
			u->b[i] = (uint8_t)rand();
	u->b[6] = (uint8_t)((u->b[6] & 0x0f) | 0x40);
	u->b[8] = (uint8_t)((u->b[8] & 0x3f) | 0x80);
	id o = objc_alloc(CLS("__NSCFUUID"));
	objc_set_state(o, u, free);
	return o;
}

id hle_CFUUIDCreateString(void *alloc, id uuid)
{
	(void)alloc;
	const uint8_t *b = uuid_of(uuid);
	if (!b)
		return 0;
	char s[40];
	uuid_string(s, sizeof(s), b);
	return nsstr_new(s);
}

id cfuuid_m_description(id self, SEL _cmd)
{
	(void)_cmd;
	const uint8_t *b = uuid_of(self);
	char s[40] = "", d[80];
	if (b)
		uuid_string(s, sizeof(s), b);
	snprintf(d, sizeof(d), "<CFUUID 0x%08x> %s", (unsigned)self, s);
	return nsstr(d);
}

signed char cfuuid_m_is_equal(id self, SEL _cmd, id o)
{
	(void)_cmd;
	if (self == o)
		return 1;
	const uint8_t *a = uuid_of(self), *b = uuid_of(o);
	return a && b && !memcmp(a, b, 16);
}

unsigned int cfuuid_m_hash(id self, SEL _cmd)
{
	(void)_cmd;
	const uint8_t *b = uuid_of(self);
	uint32_t h;
	if (!b)
		return self;
	memcpy(&h, b, 4);   /* the first word, little-endian */
	return h;
}

id cfuuid_m_copy_with_zone(id self, SEL _cmd, void *zone)
{
	(void)_cmd;
	(void)zone;
	return objc_retain(self);
}

/* ---- Additional CFString functions ---- */

/* kCFStringEncodingUTF8 0x08000100, MacRoman 0, ASCII 0x0600: all read as UTF-8 here */
id hle_CFStringCreateWithCString(id alloc, const char *s, unsigned int enc)
{
	(void)alloc;
	(void)enc;
	return s ? nsstr_new(s) : 0;
}

id hle_CFStringCreateWithSubstring(id alloc, id str, NSRange r)
{
	(void)alloc;
	return str ? objc_retain(MSG(str, S("substringWithRange:"), r.location, r.length)) : 0;
}

/* CFStringCompareFlags are NSStringCompareOptions for the bits the game passes */
NSRange hle_CFStringFind(id str, id find, unsigned int opts)
{
	NSRange r = { 0xffffffffu, 0 };   /* kCFNotFound */
	if (str && find)
		MSG_STRET(&r, str, S("rangeOfString:options:"), find, opts);
	if (r.location == 0x7fffffffu)    /* NSNotFound */
		r.location = 0xffffffffu;
	return r;
}

int hle_CFStringGetLength(id str) { return str ? (int)MSG(str, S("length")) : 0; }
