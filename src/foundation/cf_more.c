/*
 * CoreFoundation functions simpsons3_iphone_en imports that the earlier ports
 * did not need (foundation/cf_more.def): EA's J2ME runtime keeps every
 * midp::String in a CFString and every midp::StringBuffer in a
 * CFMutableString, asks CFLocale and CFBundle for the language
 * (midp::System::getProperty("microedition.locale"), LocaleManager), builds
 * its Documents path with CFURL, and TextManager tests characters against
 * the predefined character sets.
 *
 * CF objects are our Objective-C objects (toll-free bridging, cfstring.c), so
 * each function forwards to the NSString / NSLocale / NSBundle / NSURL /
 * NSCharacterSet HLE classes. The Create and Copy functions return +1 objects.
 */
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "objc.h"
#include "sys/format.h"

uint32_t nsstring_cf_to_ns(uint32_t cf);   /* nsstring.c */

/* kCFCompareCaseInsensitive etc. are NSString's compare options with the same bits */
enum { CF_COMPARE_MASK = 1 | 2 | 4 | 8 | 64 | 128 | 256 | 512 };

/* ---- CFBundle ------------------------------------------------------------------------- */

/* The bundle's Info.plist CFBundleLocalizations (en, fr_FR, it, de, es_ES, ja), as iOS
 * lists the bundle's localizations; -localizations (the .lproj folders) otherwise. */
id hle_CFBundleCopyBundleLocalizations(id bundle)
{
	if (!bundle)
		return 0;
	id list = MSG(bundle, S("objectForInfoDictionaryKey:"), nsstr_const("CFBundleLocalizations"));
	if (!list || !MSG(list, S("count")))
		list = MSG(bundle, S("localizations"));
	return list ? MSG(list, S("copy")) : 0;
}

id hle_CFBundleCopyBundleURL(id bundle)
{
	id url = bundle ? MSG(bundle, S("bundleURL")) : 0;
	return url ? objc_retain(url) : 0;
}

/* ---- CFLocale (date.c's NSLocale: the Vita's system language) --------------------------- */

uint32_t cfm_kCFLocaleLanguageCode;

void cfm_init(void)
{
	cfm_kCFLocaleLanguageCode = nsstr_const("kCFLocaleLanguageCodeKey");
}

id hle_CFLocaleCopyCurrent(void)
{
	id loc = MSG(CLS("NSLocale"), S("currentLocale"));
	return loc ? objc_retain(loc) : 0;
}

id hle_CFLocaleCopyPreferredLanguages(void)
{
	id langs = MSG(CLS("NSLocale"), S("preferredLanguages"));
	return langs ? objc_retain(langs) : 0;
}

id hle_CFLocaleCreate(void *alloc, id ident)
{
	(void)alloc;
	if (!ident)
		return 0;
	return MSG(objc_alloc(CLS("NSLocale")), S("initWithLocaleIdentifier:"), ident);
}

id hle_CFLocaleGetValue(id locale, id key)
{
	return locale && key ? MSG(locale, S("objectForKey:"), key) : 0;
}

/* ---- CFCharacterSet -------------------------------------------------------------------- */

id hle_CFCharacterSetGetPredefined(int which)
{
	static const char *const sets[] = {
		NULL, "controlCharacterSet", "whitespaceCharacterSet", "whitespaceAndNewlineCharacterSet",
		"decimalDigitCharacterSet", "letterCharacterSet", "lowercaseLetterCharacterSet",
		"uppercaseLetterCharacterSet", "nonBaseCharacterSet", "decomposableCharacterSet",
		"alphanumericCharacterSet", "punctuationCharacterSet", "illegalCharacterSet",
		"capitalizedLetterCharacterSet", "symbolCharacterSet", "newlineCharacterSet",
	};
	if (which <= 0 || which >= (int)(sizeof(sets) / sizeof(sets[0]))) {
		objc_warn_once("cfm.cset", "cf: CFCharacterSetGetPredefined %d", which);
		return 0;
	}
	static id cache[16];
	if (!cache[which]) {
		id set = MSG(CLS("NSCharacterSet"), sel_get(sets[which]));
		cache[which] = set ? objc_retain(set) : 0;
	}
	return cache[which];
}

signed char hle_CFCharacterSetIsCharacterMember(id set, unsigned short c)
{
	return set ? (signed char)MSG(set, S("characterIsMember:"), c) : 0;
}

/* ---- CFString -------------------------------------------------------------------------- */

void hle_CFShow(id obj)
{
	id d = obj ? MSG(obj, S("description")) : 0;
	const char *s = d ? nsstr_utf8(d) : NULL;
	tlog("CFShow: %s", s ? s : "(null)");
}

static void need_mutable(id s, const char *fn)
{
	if (!objc_is_kind(s, CLS("NSMutableString")))
		objc_fatal("%s: %s 0x%08x is not a mutable string", fn, object_class_name(s), (unsigned)s);
}

void hle_CFStringAppend(id s, id append)
{
	need_mutable(s, "CFStringAppend");
	if (append)
		MSG(s, S("appendString:"), append);
}

void hle_CFStringAppendCString(id s, const char *cstr, unsigned int enc)
{
	need_mutable(s, "CFStringAppendCString");
	if (!cstr)
		return;
	id t = MSG(objc_alloc(CLS("NSString")), S("initWithCString:encoding:"), (uint32_t)(uintptr_t)cstr,
	           nsstring_cf_to_ns(enc));
	if (t) {
		MSG(s, S("appendString:"), t);
		objc_release(t);
	}
}

/* (theString, formatOptions, format, ...) */
void hle_CFStringAppendFormat(id s, id options, id format, const uint32_t *va)
{
	(void)options;
	need_mutable(s, "CFStringAppendFormat");
	if (!format)
		return;
	id t = fmt_ns(format, va);
	if (t) {
		MSG(s, S("appendString:"), t);
		objc_release(t);
	}
}

static int compare_range(id a, id b, NSRange r, unsigned int opts)
{
	if (!a || !b)
		return a ? 1 : b ? -1 : 0;
	return (int)MSG(a, S("compare:options:range:"), b, opts & CF_COMPARE_MASK, r.location, r.length);
}

int hle_CFStringCompare(id a, id b, unsigned int opts)
{
	if (!a || !b)
		return a ? 1 : b ? -1 : 0;
	NSRange r = { 0, (uint32_t)MSG(a, S("length")) };
	return compare_range(a, b, r, opts);
}

int hle_CFStringCompareWithOptions(id a, id b, NSRange r, unsigned int opts)
{
	return compare_range(a, b, r, opts);
}

id hle_CFStringCreateCopy(void *alloc, id s)
{
	(void)alloc;
	return s ? MSG(s, S("copy")) : 0;
}

id hle_CFStringCreateMutable(void *alloc, int max)
{
	(void)alloc;
	(void)max;
	return MSG(objc_alloc(CLS("NSMutableString")), S("init"));
}

id hle_CFStringCreateMutableCopy(void *alloc, int max, id s)
{
	(void)alloc;
	(void)max;
	return MSG(objc_alloc(CLS("NSMutableString")), S("initWithString:"), s ? s : nsstr_const(""));
}

/* isExternalRepresentation: a BOM may lead the bytes (NSString's decoder takes it) */
id hle_CFStringCreateWithBytes(void *alloc, const void *bytes, int n, unsigned int enc, signed char external)
{
	(void)alloc;
	(void)external;
	if (n < 0 || (!bytes && n))
		return 0;
	return MSG(objc_alloc(CLS("NSString")), S("initWithBytes:length:encoding:"), (uint32_t)(uintptr_t)bytes,
	           (uint32_t)n, nsstring_cf_to_ns(enc));
}

/* The game passes kCFAllocatorNull (the string must not free the bytes) and
 * keeps the bytes while the string lives; a copy is just as good. */
id hle_CFStringCreateWithCStringNoCopy(void *alloc, const char *cstr, unsigned int enc, void *dealloc)
{
	(void)alloc;
	(void)dealloc;
	if (!cstr)
		return 0;
	return MSG(objc_alloc(CLS("NSString")), S("initWithCString:encoding:"), (uint32_t)(uintptr_t)cstr,
	           nsstring_cf_to_ns(enc));
}

id hle_CFStringCreateWithFormat(void *alloc, id options, id format, const uint32_t *va)
{
	(void)alloc;
	(void)options;
	return format ? fmt_ns(format, va) : 0;
}

/* a va_list is a pointer into the caller's argument words (sys/format.h) */
id hle_CFStringCreateWithFormatAndArguments(void *alloc, id options, id format, void *va)
{
	(void)alloc;
	(void)options;
	return format ? fmt_ns(format, (const uint32_t *)va) : 0;
}

void hle_CFStringDelete(id s, NSRange r)
{
	need_mutable(s, "CFStringDelete");
	MSG(s, S("deleteCharactersInRange:"), r.location, r.length);
}

/* Converts the range's characters into `buf` (when not NULL) up to max bytes;
 * returns the characters converted and the bytes in *used. The game asks for
 * kCFStringEncodingUnicode (UTF-16, no BOM). Other encodings go through
 * -dataUsingEncoding: (lossByte 0: an unconvertible range converts nothing). */
int hle_CFStringGetBytes(id s, NSRange r, unsigned int enc, unsigned char loss, signed char external,
                         uint8_t *buf, int max, int *used)
{
	(void)loss;
	(void)external;
	uint32_t len = 0;
	const uint16_t *u = s ? nsstr_chars(s, &len) : NULL;
	if (used)
		*used = 0;
	if (!u || r.location > len || r.length > len - r.location)
		return 0;
	if (enc == 0x100 || enc == 0x10000100) {   /* kCFStringEncodingUnicode / UTF16 */
		uint32_t n = r.length;
		if (buf && (uint32_t)max / 2 < n)
			n = (uint32_t)max / 2;
		if (buf)
			memcpy(buf, u + r.location, n * 2);
		if (used)
			*used = (int)(n * 2);
		return (int)n;
	}
	id sub = MSG(s, S("substringWithRange:"), r.location, r.length);
	id data = sub ? MSG(sub, S("dataUsingEncoding:"), nsstring_cf_to_ns(enc)) : 0;
	if (!data)
		return 0;
	uint32_t n = (uint32_t)MSG(data, S("length"));
	if (buf && n > (uint32_t)max) {
		objc_warn_once("cfm.getbytes", "cf: CFStringGetBytes encoding 0x%x cut to %d bytes", enc, max);
		n = (uint32_t)max;
	}
	if (buf)
		memcpy(buf, (const void *)(uintptr_t)MSG(data, S("bytes")), n);
	if (used)
		*used = (int)n;
	return (int)r.length;
}

unsigned short hle_CFStringGetCharacterAtIndex(id s, int i)
{
	uint32_t len = 0;
	const uint16_t *u = s ? nsstr_chars(s, &len) : NULL;
	if (!u || i < 0 || (uint32_t)i >= len)
		objc_fatal("CFStringGetCharacterAtIndex: index %d of a string of %u", i, (unsigned)len);
	return u[i];
}

void hle_CFStringGetCharacters(id s, NSRange r, uint16_t *out)
{
	uint32_t len = 0;
	const uint16_t *u = s ? nsstr_chars(s, &len) : NULL;
	if (!u || r.location > len || r.length > len - r.location)
		objc_fatal("CFStringGetCharacters: range %u+%u of a string of %u", (unsigned)r.location,
		           (unsigned)r.length, (unsigned)len);
	memcpy(out, u + r.location, r.length * 2);
}

void hle_CFStringUppercase(id s, id locale)
{
	need_mutable(s, "CFStringUppercase");
	id up = locale ? MSG(s, S("uppercaseStringWithLocale:"), locale) : MSG(s, S("uppercaseString"));
	if (up)
		MSG(s, S("setString:"), up);
}

/* ---- CFURL ------------------------------------------------------------------------------ */

id hle_CFURLCreateCopyAppendingPathComponent(void *alloc, id url, id comp, signed char dir)
{
	(void)alloc;
	if (!url || !comp)
		return 0;
	id r = MSG(url, S("URLByAppendingPathComponent:isDirectory:"), comp, (uint32_t)(dir != 0));
	return r ? objc_retain(r) : 0;
}

id hle_CFURLCreateCopyDeletingLastPathComponent(void *alloc, id url)
{
	(void)alloc;
	id r = url ? MSG(url, S("URLByDeletingLastPathComponent")) : 0;
	return r ? objc_retain(r) : 0;
}

signed char hle_CFURLGetFileSystemRepresentation(id url, signed char resolve, char *buf, int max)
{
	(void)resolve;
	if (!url || !buf || max <= 0)
		return 0;
	return (signed char)MSG(url, S("getFileSystemRepresentation:maxLength:"), (uint32_t)(uintptr_t)buf, (uint32_t)max);
}
