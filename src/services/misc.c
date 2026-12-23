/*
 * Shared services helpers and offline stubs for CoreTelephony, MessageUI,
 * and MobileCoreServices.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "objc.h"
#include "services.h"

/* ---- one log line per key ---- */

static char **seen;              /* "prefix\x1fkey", open addressing, NULL = free */
static uint32_t seen_mask, seen_used;

static uint32_t hash_key(const char *s)
{
	uint32_t h = 2166136261u;   /* FNV-1a */
	for (; *s; s++)
		h = (h ^ (uint8_t)*s) * 16777619u;
	return h;
}

/* 1 when the key was already seen; records it otherwise */
static int seen_before(const char *prefix, const char *key)
{
	char buf[256];
	snprintf(buf, sizeof(buf), "%s\x1f%s", prefix, key);
	if ((seen_used + 1) * 4 > (seen ? seen_mask + 1 : 0) * 3) {
		uint32_t old = seen ? seen_mask + 1 : 0, cap = old ? old * 2 : 64;
		char **t = calloc(cap, sizeof(*t));
		for (uint32_t i = 0; i < old; i++) {
			if (!seen[i])
				continue;
			uint32_t j = hash_key(seen[i]) & (cap - 1);
			while (t[j])
				j = (j + 1) & (cap - 1);
			t[j] = seen[i];
		}
		free(seen);
		seen = t;
		seen_mask = cap - 1;
	}
	uint32_t j = hash_key(buf) & seen_mask;
	while (seen[j]) {
		if (strcmp(seen[j], buf) == 0)
			return 1;
		j = (j + 1) & seen_mask;
	}
	seen[j] = strdup(buf);
	seen_used++;
	return 0;
}

void svc_note(const char *prefix, const char *key, const char *fmt, ...)
{
	if (seen_before(prefix, key))
		return;
	char msg[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	tlog("%s: %s", prefix, msg);
}

void svc_fail(const char *prefix, const char *name, int value)
{
	svc_note(prefix, name, "%s -> %d (not available in the port)", name, value);
}

/* ---- Foundation values ------------------------------------------------------- */

/* [cls sel] is answered (the class exists and is not an empty stub) */
static int has(Class cls, SEL sel) { return cls && objc_responds(cls, sel); }

id svc_number_int(int v)
{
	Class c = CLS("NSNumber");
	return has(c, S("numberWithInt:")) ? MSG(c, S("numberWithInt:"), (uint32_t)v) : 0;
}

id svc_number_ll(int64_t v)
{
	Class c = CLS("NSNumber");
	if (has(c, S("numberWithLongLong:")))
		return MSG(c, S("numberWithLongLong:"), (uint32_t)(uint64_t)v, (uint32_t)((uint64_t)v >> 32));
	return svc_number_int((int)v);
}

id svc_array(const id *objs, int n)
{
	Class c = CLS("NSArray");
	if (has(c, S("arrayWithObjects:count:")))
		return MSG(c, S("arrayWithObjects:count:"), (uint32_t)(uintptr_t)objs, (uint32_t)n);
	c = CLS("NSMutableArray");
	if (!has(c, S("array")))
		return 0;
	id a = MSG(c, S("array"));
	for (int i = 0; i < n; i++)
		MSG(a, S("addObject:"), objs[i]);
	return a;
}

id *svc_items(id coll, int *count)
{
	*count = 0;
	if (!coll)
		return NULL;
	id arr = coll;
	if (!objc_responds(arr, S("objectAtIndex:")) && objc_responds(arr, S("allObjects")))
		arr = MSG(arr, S("allObjects"));
	if (!objc_responds(arr, S("count")) || !objc_responds(arr, S("objectAtIndex:")))
		return NULL;
	int n = (int)MSG(arr, S("count"));
	id *out = malloc((n + 1) * sizeof(*out));
	for (int i = 0; i < n; i++)
		out[i] = MSG(arr, S("objectAtIndex:"), (uint32_t)i);
	*count = n;
	return out;
}

id svc_error(const char *domain, int code, const char *desc)
{
	id info = 0;
	if (desc) {
		id key = nsstr("NSLocalizedDescription"), value = nsstr(desc);
		Class d = CLS("NSDictionary"), md = CLS("NSMutableDictionary");
		if (has(d, S("dictionaryWithObject:forKey:"))) {
			info = MSG(d, S("dictionaryWithObject:forKey:"), value, key);
		} else if (has(md, S("dictionary"))) {
			info = MSG(md, S("dictionary"));
			MSG(info, S("setObject:forKey:"), value, key);
		}
	}
	Class e = CLS("NSError");
	if (!has(e, S("errorWithDomain:code:userInfo:")))
		return 0;
	return MSG(e, S("errorWithDomain:code:userInfo:"), nsstr(domain), (uint32_t)code, info);
}

/* ---- generic methods (also used by the other services .def files) ------------- */

id svc_m_nil(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
signed char svc_m_no(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
void svc_m_nop_obj(id self, SEL _cmd, id obj) { (void)self; (void)_cmd; (void)obj; }

/* ---- MessageUI: no mail account, no SMS ---------------------------------------- */

signed char misc_m_can_send_mail(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	svc_note("services", "mail", "MFMailComposeViewController canSendMail -> NO");
	return 0;
}

signed char misc_m_can_send_text(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	svc_note("services", "text", "MFMessageComposeViewController canSendText -> NO");
	return 0;
}

/* ---- MobileCoreServices: the UTI constants; no UTI database --------------------- */

uint32_t hle_kUTTypeImage, hle_kUTTypeMovie, hle_kUTTagClassFilenameExtension, hle_kUTTagClassMIMEType;

/* CFStringRef UTTypeCopyPreferredTagWithClass(CFStringRef uti, CFStringRef tagClass) */
id hle_UTTypeCopyPreferredTagWithClass(id uti, id tag_class)
{
	(void)uti;
	(void)tag_class;
	svc_fail("MobileCoreServices", "UTTypeCopyPreferredTagWithClass", 0);
	return 0;
}

/* CFStringRef UTTypeCreatePreferredIdentifierForTag(CFStringRef tagClass, CFStringRef tag, CFStringRef conformingTo) */
id hle_UTTypeCreatePreferredIdentifierForTag(id tag_class, id tag, id conforming)
{
	(void)tag_class;
	(void)tag;
	(void)conforming;
	svc_fail("MobileCoreServices", "UTTypeCreatePreferredIdentifierForTag", 0);
	return 0;
}

/* ---- setup ----------------------------------------------------------------------- */

/* The superclass of an HLE class that subclasses a UIKit class on iOS: the
 * first superclass name that exists. Init lines run after
 * every C line's class exists, so UIKit's classes are known here. */
static const char *super_of(const char *const *names, int n)
{
	for (int i = 0; i < n; i++)
		if (objc_class(names[i]))
			return names[i];
	return "NSObject";
}

void misc_init(void)
{
	static const char *const vc[] = { "UINavigationController", "UIViewController" };
	const char *sup = super_of(vc, 2);
	objc_define_class("MFMailComposeViewController", sup);
	objc_define_class("MFMessageComposeViewController", sup);
	if (strcmp(sup, vc[0]) != 0)
		tlog("services: the MessageUI classes subclass %s (no UINavigationController)", sup);

	hle_kUTTypeImage = nsstr_const("public.image");
	hle_kUTTypeMovie = nsstr_const("public.movie");
	hle_kUTTagClassFilenameExtension = nsstr_const("public.filename-extension");
	hle_kUTTagClassMIMEType = nsstr_const("public.mime-type");
}
