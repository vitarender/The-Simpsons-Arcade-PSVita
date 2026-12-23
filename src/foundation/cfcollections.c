/*
 * CoreFoundation collection, data, number, and boolean HLE (toll-free bridged
 * with Foundation ObjC classes).
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "objc.h"

/* CFBooleanRef variables; `char` arrays because the generated table declares them so */
char cfc_kCFBooleanTrue[4] __attribute__((aligned(4)));
char cfc_kCFBooleanFalse[4] __attribute__((aligned(4)));

void cfc_init(void)
{
	id yes = MSG(CLS("NSNumber"), S("numberWithBool:"), 1);
	id no = MSG(CLS("NSNumber"), S("numberWithBool:"), 0);
	memcpy(cfc_kCFBooleanTrue, &yes, sizeof(yes));
	memcpy(cfc_kCFBooleanFalse, &no, sizeof(no));
}

/* ---- memory management ---------------------------------------------------------- */

id hle_CFRetain(id o)
{
	if (!o)
		objc_fatal("CFRetain(NULL)");
	return objc_retain(o);
}

void hle_CFRelease(id o)
{
	if (!o)
		objc_fatal("CFRelease(NULL)");
	objc_release(o);
}

/* no garbage collector: returns its argument */
id hle_CFMakeCollectable(id o) { return o; }

/* ---- arrays and numbers (toll-free bridged) ----------------------------------------- */

id hle_CFArrayGetValueAtIndex(id a, int i)
{
	uint32_t n = MSG(a, S("count"));
	if (i < 0 || (uint32_t)i >= n) {
		char key[48];
		snprintf(key, sizeof(key), "cfarray%d", i);
		objc_warn_once(key, "CFArrayGetValueAtIndex: index %d out of bounds (count %u)", i, (unsigned)n);
		return 0;
	}
	return MSG(a, S("objectAtIndex:"), (uint32_t)i);
}

/* CFNumberType of the storage type; CFBooleans answer kCFNumberCharType (7) */
int hle_CFNumberGetType(id n)
{
	if (objc_is_kind(n, CLS("__NSCFBoolean")))
		return 7;
	if (!objc_is_kind(n, CLS("NSNumber")))
		return 3;
	const char *t = (const char *)(uintptr_t)MSG(n, S("objCType"));
	switch (t ? t[0] : 'i') {
	case 'c': return 1;   /* kCFNumberSInt8Type */
	case 's': return 2;   /* kCFNumberSInt16Type */
	case 'q': case 'Q': return 4;   /* kCFNumberSInt64Type */
	case 'f': return 5;   /* kCFNumberFloat32Type */
	case 'd': return 6;   /* kCFNumberFloat64Type */
	default: return 3;    /* kCFNumberSInt32Type */
	}
}

/* ---- CoreFoundation collection, data, and string functions (toll-free) ---- */

id hle_CFDictionaryCreateMutable(void *alloc, int cap, void *kcb, void *vcb)
{
	(void)alloc;
	(void)cap;
	(void)kcb;
	(void)vcb;
	return MSG(MSG(CLS("NSMutableDictionary"), S("alloc")), S("init"));
}

void hle_CFDictionaryAddValue(id d, id k, id v)
{
	if (d && k && !MSG(d, S("objectForKey:"), k))
		MSG(d, S("setObject:forKey:"), v, k);
}

id hle_CFDictionaryGetValue(id d, id k) { return d && k ? MSG(d, S("objectForKey:"), k) : 0; }
void hle_CFDictionaryRemoveValue(id d, id k)
{
	if (d && k)
		MSG(d, S("removeObjectForKey:"), k);
}

id hle_CFArrayCreateMutable(void *alloc, int cap, void *cb)
{
	(void)alloc;
	(void)cap;
	(void)cb;
	return MSG(MSG(CLS("NSMutableArray"), S("alloc")), S("init"));
}

void hle_CFArrayAppendValue(id a, id v)
{
	if (a && v)
		MSG(a, S("addObject:"), v);
}

int hle_CFArrayGetCount(id a) { return a ? (int)MSG(a, S("count")) : 0; }

/* CFRange is passed by value: location, length (two words) */
signed char hle_CFArrayContainsValue(id a, int loc, int len, id v)
{
	(void)loc;
	(void)len;
	return a && v && MSG(a, S("containsObject:"), v) != 0;
}

int hle_CFArrayGetFirstIndexOfValue(id a, int loc, int len, id v)
{
	(void)loc;
	(void)len;
	if (!a || !v)
		return -1;
	uint32_t i = MSG(a, S("indexOfObject:"), v);
	return i == 0x7fffffffu ? -1 : (int)i;
}

void hle_CFArrayRemoveValueAtIndex(id a, int i)
{
	if (a)
		MSG(a, S("removeObjectAtIndex:"), (uint32_t)i);
}

id hle_CFDataCreate(void *alloc, const void *bytes, int len)
{
	(void)alloc;
	return MSG(MSG(CLS("NSData"), S("alloc")), S("initWithBytes:length:"), (uint32_t)(uintptr_t)bytes, (uint32_t)len);
}

const void *hle_CFDataGetBytePtr(id d) { return d ? (const void *)(uintptr_t)MSG(d, S("bytes")) : NULL; }

/* CFNumberGetValue(number, type, out): the types CFNumberGetType answers */
signed char hle_CFNumberGetValue(id n, int type, void *out)
{
	if (!n || !out)
		return 0;
	switch (type) {
	case 1: case 7: { int8_t v = (int8_t)MSG(n, S("charValue")); memcpy(out, &v, 1); return 1; }
	case 2: case 8: { int16_t v = (int16_t)MSG(n, S("shortValue")); memcpy(out, &v, 2); return 1; }
	case 4: case 11: { int64_t v = MSG64(n, S("longLongValue")); memcpy(out, &v, 8); return 1; }
	case 5: case 12: { float v = MSGF(n, S("floatValue")); memcpy(out, &v, 4); return 1; }
	case 6: case 13: { double v = MSGD(n, S("doubleValue")); memcpy(out, &v, 8); return 1; }
	default: { int32_t v = (int32_t)MSG(n, S("intValue")); memcpy(out, &v, 4); return 1; }
	}
}

id hle_CFStringCreateWithCharacters(void *alloc, const uint16_t *chars, int len)
{
	(void)alloc;
	return MSG(MSG(CLS("NSString"), S("alloc")), S("initWithCharacters:length:"), (uint32_t)(uintptr_t)chars, (uint32_t)len);
}

signed char hle_CFStringGetCString(id s, char *buf, int size, unsigned enc)
{
	(void)enc;
	const char *u = s ? nsstr_utf8(s) : NULL;
	if (!u || !buf || size <= 0 || (int)strlen(u) >= size)
		return 0;
	strcpy(buf, u);
	return 1;
}

const void *hle_CFStringGetCharactersPtr(id s) { (void)s; return NULL; }   /* allowed: callers fall back */

/* kCFNumberNaN (an NSNumber) */
char cfc_kCFNumberNaN[4] __attribute__((aligned(4)));

void cfc_init_extra(void)
{
	id nan_ = MSG(CLS("NSNumber"), S("numberWithDouble:"), W_DOUBLE(__builtin_nan("")));
	objc_make_immortal(nan_);
	memcpy(cfc_kCFNumberNaN, &nan_, sizeof(nan_));
}
