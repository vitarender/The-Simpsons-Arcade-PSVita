/*
 * NSUserDefaults HLE backed by a binary property list in
 * IOS_HOME/Library/Preferences/.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "fs/vfs.h"
#include "log.h"
#include "objc.h"

#define DEFAULTS_DOMAIN "com.ea.simpsons3"            /* CFBundleIdentifier */
#define PREFERENCES IOS_HOME "/Library/Preferences"
#define DEFAULTS_PATH PREFERENCES "/" DEFAULTS_DOMAIN ".plist"

#define C(s) nsstr_const(s)

static id standard;        /* the shared instance (immortal) */
static id app;             /* NSMutableDictionary: the application domain (retained), 0 until loaded */
static id reg;             /* NSMutableDictionary: the registration domain (retained) */
static int queued;         /* a save is scheduled */
static uint8_t *last;      /* the bytes of the file as last read or written */
static uint32_t last_len;

/* ---- the store -------------------------------------------------------------------------------- */

static id standard_defaults(void)
{
	if (!standard) {
		standard = objc_alloc(CLS("NSUserDefaults"));
		objc_make_immortal(standard);
	}
	return standard;
}

static id read_plist(const uint8_t *b, uint32_t n)
{
	id data = MSG(CLS("NSData"), S("dataWithBytes:length:"), (uint32_t)(uintptr_t)b, n);
	return MSG(CLS("NSPropertyListSerialization"), S("propertyListWithData:options:format:error:"), data, 0, 0, 0);
}

static int is_kind(id o, Class c) { return o && c && objc_is_kind(o, c); }

static id load(void)
{
	if (app)
		return app;
	app = objc_retain(MSG(CLS("NSMutableDictionary"), S("dictionary")));
	uint32_t n = 0;
	uint8_t *b = vfs_read_all(DEFAULTS_PATH, &n);
	if (!b || !n) {
		free(b);
		return app;
	}
	uint32_t pool = objc_pool_push();
	id v = read_plist(b, n);
	if (!v)
		tlog("NSUserDefaults: %s unreadable; starting empty", DEFAULTS_PATH);
	else if (!is_kind(v, CLS("NSDictionary")))
		tlog("NSUserDefaults: %s is not a dictionary; starting empty", DEFAULTS_PATH);
	else
		MSG(app, S("addEntriesFromDictionary:"), v);
	objc_pool_pop(pool);
	free(last);
	last = b;   /* an unchanged domain is not written again */
	last_len = n;
	return app;
}

static int save(void)
{
	queued = 0;
	if (!app)
		return 1;
	uint32_t pool = objc_pool_push();
	int ok = 0;
	id data = MSG(CLS("NSPropertyListSerialization"), S("dataWithPropertyList:format:options:error:"), app,
	              200 /* NSPropertyListBinaryFormat_v1_0 */, 0, 0);
	uint32_t n = data ? MSG(data, S("length")) : 0;
	const uint8_t *b = data ? (const uint8_t *)(uintptr_t)MSG(data, S("bytes")) : NULL;
	if (!b) {
		tlog("NSUserDefaults: cannot encode %s", DEFAULTS_PATH);
	} else if (last && n == last_len && memcmp(last, b, n) == 0) {
		ok = 1;
	} else {
		ok = vfs_write_all(DEFAULTS_PATH, b, n, 1) == 0;
		if (!ok && vfs_mkdir(PREFERENCES, 1) == 0)   /* the folder went missing */
			ok = vfs_write_all(DEFAULTS_PATH, b, n, 1) == 0;
		if (ok) {
			free(last);
			last = malloc(n ? n : 1);
			memcpy(last, b, n);
			last_len = n;
		} else {
			tlog("NSUserDefaults: cannot write %s", DEFAULTS_PATH);
		}
	}
	objc_pool_pop(pool);
	return ok;
}

/* after a change: save on the next run-loop turn (once per turn) */
static void changed(void)
{
	if (queued)
		return;
	queued = 1;
	id ud = standard_defaults();
	if (objc_responds(ud, S("performSelector:withObject:afterDelay:")))
		MSG(ud, S("performSelector:withObject:afterDelay:"), S("synchronize"), 0, W_DOUBLE(0.0));
	else
		save();
}

static id lookup(id key)
{
	id v = MSG(load(), S("objectForKey:"), key);
	return v || !reg ? v : MSG(reg, S("objectForKey:"), key);
}

static id out(id v) { return v ? objc_autorelease(objc_retain(v)) : 0; }

/* an immutable property-list copy of obj (+0), or 0 when obj is not a property list */
static id plist_copy(id obj)
{
	if (!obj)
		return 0;
	if (nsstr_is(obj))
		return objc_autorelease(MSG(obj, S("copy")));
	if (is_kind(obj, CLS("NSNumber"))) {   /* immutable; reals must be finite */
		const char *t = (const char *)(uintptr_t)MSG(obj, S("objCType"));
		if (t && (t[0] == 'f' || t[0] == 'd') && !isfinite(MSGD(obj, S("doubleValue"))))
			return 0;
		return obj;
	}
	id data = MSG(CLS("NSPropertyListSerialization"), S("dataWithPropertyList:format:options:error:"), obj, 200, 0, 0);
	return data ? MSG(CLS("NSPropertyListSerialization"), S("propertyListWithData:options:format:error:"), data, 0, 0, 0) : 0;
}

static void set_value(id key, id v)
{
	MSG(load(), S("setObject:forKey:"), v, key);
	changed();
}

static void remove_key(id key)
{
	if (!MSG(load(), S("objectForKey:"), key))
		return;
	MSG(app, S("removeObjectForKey:"), key);
	changed();
}

static int key_ok(id key)
{
	if (nsstr_is(key))
		return 1;
	objc_warn_once("defaults-nilkey", "NSUserDefaults: a nil (or non-string) key is ignored");
	return 0;
}

/* ---- conversions (NSString values parse as -integerValue / -boolValue / -doubleValue) ---- */

static int is_space(char c) { return c == ' ' || (c >= 9 && c <= 13); }

static int clamp_int(double x)
{
	return x > 2147483647.0 ? 2147483647 : x < -2147483648.0 ? (-2147483647 - 1) : (int)x;
}

/* leading whitespace, a sign, digits; saturates */
static int string_int(const char *s)
{
	while (is_space(*s))
		s++;
	int neg = *s == '-';
	if (*s == '+' || *s == '-')
		s++;
	while (*s == '0')
		s++;
	double v = 0;
	for (int n = 0; *s >= '0' && *s <= '9'; s++, n++)
		v = n < 12 ? v * 10 + (*s - '0') : 999999999999.0;
	return clamp_int(neg ? -v : v);
}

/* YES on Y, y, T, t or a digit 1-9 after whitespace, a sign and zeros */
static int string_bool(const char *s)
{
	while (is_space(*s))
		s++;
	if (*s == 'Y' || *s == 'y' || *s == 'T' || *s == 't')
		return 1;
	if (*s == '+' || *s == '-')
		s++;
	while (*s == '0')
		s++;
	return *s >= '1' && *s <= '9';
}

/* [+-](digits[.digits][e[+-]digits] | .digits[e[+-]digits]) after whitespace, else 0 */
static double string_double(const char *s)
{
	while (is_space(*s))
		s++;
	const char *p = s;
	if (*p == '+' || *p == '-')
		p++;
	int digits = 0;
	while (*p >= '0' && *p <= '9') {
		p++;
		digits++;
	}
	if (*p == '.') {
		const char *q = p + 1;
		int frac = 0;
		while (*q >= '0' && *q <= '9') {
			q++;
			frac++;
		}
		if (digits || frac) {
			p = q;
			digits += frac;
		}
	}
	if (!digits)
		return 0;
	if (*p == 'e' || *p == 'E') {
		const char *q = p + 1;
		if (*q == '+' || *q == '-')
			q++;
		if (*q >= '0' && *q <= '9') {
			while (*q >= '0' && *q <= '9')
				q++;
			p = q;
		}
	}
	char buf[64];
	size_t len = (size_t)(p - s) < sizeof(buf) - 1 ? (size_t)(p - s) : sizeof(buf) - 1;
	memcpy(buf, s, len);
	buf[len] = 0;
	return strtod(buf, NULL);
}

static char num_type(id v)
{
	const char *t = (const char *)(uintptr_t)MSG(v, S("objCType"));
	return t ? t[0] : 'i';
}

static int int_of(id v)
{
	if (is_kind(v, CLS("NSNumber"))) {
		char t = num_type(v);
		if (t == 'f' || t == 'd') {
			double d = MSGD(v, S("doubleValue"));
			return isnan(d) ? 0 : clamp_int(trunc(d));
		}
		if (t == 'Q') {
			uint64_t u = MSG64(v, S("unsignedLongLongValue"));
			return u > 2147483647u ? 2147483647 : (int)u;
		}
		int64_t i = (int64_t)MSG64(v, S("longLongValue"));
		return i > 2147483647 ? 2147483647 : i < -2147483647 - 1 ? -2147483647 - 1 : (int)i;
	}
	const char *s = nsstr_utf8(v);
	return s ? string_int(s) : 0;
}

static double double_of(id v)
{
	if (is_kind(v, CLS("NSNumber")))
		return MSGD(v, S("doubleValue"));
	const char *s = nsstr_utf8(v);
	return s ? string_double(s) : 0;
}

static int bool_of(id v)
{
	if (is_kind(v, CLS("NSNumber"))) {
		char t = num_type(v);
		if (t == 'f' || t == 'd')
			return MSGD(v, S("doubleValue")) != 0;   /* NaN is YES */
		return MSG64(v, S("longLongValue")) != 0;
	}
	const char *s = nsstr_utf8(v);
	return s ? string_bool(s) : 0;
}

/* ---- methods ------------------------------------------------------------------------------- */

id ud_m_standard(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	load();
	return standard_defaults();
}

void ud_m_reset(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	if (queued)
		save();
}

/* every instance shares the standard search list and store */
id ud_m_init(id self, SEL _cmd)
{
	(void)_cmd;
	load();
	return self;
}

id ud_m_init_arg(id self, SEL _cmd, id arg)
{
	(void)_cmd;
	(void)arg;
	load();
	return self;
}

id ud_m_object(id self, SEL _cmd, id key)
{
	(void)self;
	(void)_cmd;
	return nsstr_is(key) ? out(lookup(key)) : 0;
}

void ud_m_set_object(id self, SEL _cmd, id obj, id key)
{
	(void)self;
	(void)_cmd;
	if (!key_ok(key))
		return;
	if (!obj) {
		remove_key(key);
		return;
	}
	id copy = plist_copy(obj);
	if (!copy) {
		tlog("NSUserDefaults: attempt to set a non-property-list object %s for key %s; ignored", object_class_name(obj),
		     nsstr_utf8(key));
		return;
	}
	set_value(key, copy);
}

void ud_m_remove(id self, SEL _cmd, id key)
{
	(void)self;
	(void)_cmd;
	if (nsstr_is(key))
		remove_key(key);
}

id ud_m_string(id self, SEL _cmd, id key)
{
	(void)self;
	(void)_cmd;
	id v = nsstr_is(key) ? lookup(key) : 0;
	if (nsstr_is(v))
		return out(v);
	return is_kind(v, CLS("NSNumber")) ? MSG(v, S("stringValue")) : 0;
}

id ud_m_array(id self, SEL _cmd, id key)
{
	(void)self;
	(void)_cmd;
	id v = nsstr_is(key) ? lookup(key) : 0;
	return is_kind(v, CLS("NSArray")) ? out(v) : 0;
}

id ud_m_dictionary(id self, SEL _cmd, id key)
{
	(void)self;
	(void)_cmd;
	id v = nsstr_is(key) ? lookup(key) : 0;
	return is_kind(v, CLS("NSDictionary")) ? out(v) : 0;
}

id ud_m_data(id self, SEL _cmd, id key)
{
	(void)self;
	(void)_cmd;
	id v = nsstr_is(key) ? lookup(key) : 0;
	return is_kind(v, CLS("NSData")) ? out(v) : 0;
}

id ud_m_string_array(id self, SEL _cmd, id key)
{
	(void)self;
	(void)_cmd;
	id v = nsstr_is(key) ? lookup(key) : 0;
	if (!is_kind(v, CLS("NSArray")))
		return 0;
	uint32_t n = MSG(v, S("count"));
	for (uint32_t k = 0; k < n; k++)
		if (!nsstr_is(MSG(v, S("objectAtIndex:"), k)))
			return 0;
	return out(v);
}

int ud_m_integer(id self, SEL _cmd, id key)
{
	(void)self;
	(void)_cmd;
	return nsstr_is(key) ? int_of(lookup(key)) : 0;
}

float ud_m_float(id self, SEL _cmd, id key)
{
	(void)self;
	(void)_cmd;
	return nsstr_is(key) ? (float)double_of(lookup(key)) : 0;
}

double ud_m_double(id self, SEL _cmd, id key)
{
	(void)self;
	(void)_cmd;
	return nsstr_is(key) ? double_of(lookup(key)) : 0;
}

signed char ud_m_bool(id self, SEL _cmd, id key)
{
	(void)self;
	(void)_cmd;
	return nsstr_is(key) && bool_of(lookup(key));
}

void ud_m_set_integer(id self, SEL _cmd, int v, id key)
{
	(void)self;
	(void)_cmd;
	if (key_ok(key))
		set_value(key, MSG(CLS("NSNumber"), S("numberWithInteger:"), (uint32_t)v));
}

void ud_m_set_float(id self, SEL _cmd, float v, id key)
{
	(void)self;
	(void)_cmd;
	if (key_ok(key) && isfinite(v))
		set_value(key, MSG(CLS("NSNumber"), S("numberWithFloat:"), f2w(v)));
}

void ud_m_set_double(id self, SEL _cmd, double v, id key)
{
	(void)self;
	(void)_cmd;
	if (key_ok(key) && isfinite(v))
		set_value(key, MSG(CLS("NSNumber"), S("numberWithDouble:"), W_DOUBLE(v)));
}

void ud_m_set_bool(id self, SEL _cmd, signed char v, id key)
{
	(void)self;
	(void)_cmd;
	if (key_ok(key))
		set_value(key, MSG(CLS("NSNumber"), S("numberWithBool:"), (uint32_t)(v != 0)));
}

void ud_m_register(id self, SEL _cmd, id dict)
{
	(void)self;
	(void)_cmd;
	if (!is_kind(dict, CLS("NSDictionary")))
		return;
	if (!reg)
		reg = objc_retain(MSG(CLS("NSMutableDictionary"), S("dictionary")));
	id keys = MSG(dict, S("allKeys"));
	uint32_t n = MSG(keys, S("count"));
	for (uint32_t k = 0; k < n; k++) {
		id key = MSG(keys, S("objectAtIndex:"), k);
		id copy = nsstr_is(key) ? plist_copy(MSG(dict, S("objectForKey:"), key)) : 0;
		if (copy)
			MSG(reg, S("setObject:forKey:"), copy, key);
	}
}

id ud_m_dictionary_representation(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	id merged = MSG(CLS("NSMutableDictionary"), S("dictionary"));
	if (reg)
		MSG(merged, S("addEntriesFromDictionary:"), reg);
	MSG(merged, S("addEntriesFromDictionary:"), load());
	return MSG(CLS("NSDictionary"), S("dictionaryWithDictionary:"), merged);
}

signed char ud_m_synchronize(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	load();
	return (signed char)save();
}

static int is_domain(id name)
{
	const char *s = nsstr_utf8(name);
	return s && strcmp(s, DEFAULTS_DOMAIN) == 0;
}

id ud_m_persistent_domain(id self, SEL _cmd, id name)
{
	(void)self;
	(void)_cmd;
	return is_domain(name) ? MSG(CLS("NSDictionary"), S("dictionaryWithDictionary:"), load()) : 0;
}

void ud_m_set_persistent_domain(id self, SEL _cmd, id dict, id name)
{
	(void)self;
	(void)_cmd;
	if (!is_domain(name) || !dict)
		return;
	id copy = plist_copy(dict);
	if (!is_kind(copy, CLS("NSDictionary")))
		return;
	MSG(load(), S("removeAllObjects"));
	MSG(app, S("addEntriesFromDictionary:"), copy);
	changed();
}

void ud_m_remove_persistent_domain(id self, SEL _cmd, id name)
{
	(void)self;
	(void)_cmd;
	if (!is_domain(name))
		return;
	MSG(load(), S("removeAllObjects"));
	changed();
}

signed char ud_m_forced(id self, SEL _cmd, id key)
{
	(void)self;
	(void)_cmd;
	(void)key;
	return 0;
}

id ud_m_volatile_domains(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	id names[2] = { C("NSRegistrationDomain"), C("NSArgumentDomain") };
	return MSG(CLS("NSArray"), S("arrayWithObjects:count:"), (uint32_t)(uintptr_t)names, 2u);
}
