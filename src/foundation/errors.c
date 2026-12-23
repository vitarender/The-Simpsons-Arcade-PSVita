/*
 * NSError and NSException HLE.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "imports.h"
#include "objc.h"
#include "sys/format.h"

/* "’" (U+2019) of iOS 7's "couldn’t" */
#define RIGHT_QUOTE "\xe2\x80\x99"

/* ---- a growing UTF-8 buffer ---------------------------------------------------------- */

typedef struct { char *p; size_t n, cap; } sbuf;

static void sb_add(sbuf *b, const char *s, size_t n)
{
	if (b->n + n + 1 > b->cap) {
		b->cap = (b->n + n + 1) * 2;
		b->p = realloc(b->p, b->cap);
	}
	memcpy(b->p + b->n, s, n);
	b->n += n;
	b->p[b->n] = 0;
}

static void sb_puts(sbuf *b, const char *s) { sb_add(b, s ? s : "(null)", strlen(s ? s : "(null)")); }

static void __attribute__((format(printf, 2, 3))) sb_printf(sbuf *b, const char *fmt, ...)
{
	char tmp[256];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
	va_end(ap);
	if (n >= (int)sizeof(tmp)) {
		char *big = malloc((size_t)n + 1);
		va_start(ap, fmt);
		vsnprintf(big, (size_t)n + 1, fmt, ap);
		va_end(ap);
		sb_add(b, big, (size_t)n);
		free(big);
	} else if (n > 0) {
		sb_add(b, tmp, (size_t)n);
	}
}

/* autoreleased NSString of the buffer; frees it */
static id sb_string(sbuf *b)
{
	id s = nsstr(b->p ? b->p : "");
	free(b->p);
	b->p = NULL;
	b->n = b->cap = 0;
	return s;
}

/* -description of any object as UTF-8 (valid while the pool lives) */
static const char *desc_of(id o)
{
	if (!o)
		return "(null)";
	const char *s = nsstr_utf8(MSG(o, S("description")));
	return s ? s : "?";
}

static int objects_equal(id a, id b)
{
	if (a == b)
		return 1;
	if (!a || !b)
		return 0;
	return (MSG(a, S("isEqual:"), b) & 0xff) != 0;
}

/* ---- NSException: name, reason (copied), userInfo (retained) ------------------------- */

typedef struct { id name, reason, info; } exc_state;

static exc_state *EXC(id e)
{
	static exc_state none;
	exc_state *st = e && objc_is_kind(e, CLS("NSException")) ? objc_state(e) : NULL;
	return st ? st : &none;
}

static id exc_init(id e, id name, id reason, id info)
{
	exc_state *old = objc_state(e);
	exc_state *st = calloc(1, sizeof(*st));
	st->name = name ? MSG(name, S("copyWithZone:"), 0) : 0;
	st->reason = reason ? MSG(reason, S("copyWithZone:"), 0) : 0;
	st->info = objc_retain(info);
	if (old) {   /* initialized twice: let go of the first values */
		objc_release(old->name);
		objc_release(old->reason);
		objc_release(old->info);
	}
	objc_set_state(e, st, free);
	return e;
}

/* throw through objc_exception_throw (never returns) */
static void exc_throw(id exc)
{
	uintptr_t fn = import_lookup("_objc_exception_throw");
	if (fn)
		GUEST_CALL(fn, exc);
	exc_state *st = EXC(exc);
	const char *name = nsstr_utf8(st->name), *reason = nsstr_utf8(st->reason);
	objc_fatal("uncaught exception %s: %s", name ? name : "?", reason ? reason : "(no reason)");
}

/* raise a new NSException named `name` with a printf-formatted reason */
static void __attribute__((format(printf, 2, 3))) exc_raise(const char *name, const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	id e = objc_autorelease(exc_init(objc_alloc(CLS("NSException")), nsstr_const(name), nsstr(buf), 0));
	exc_throw(e);
}

id exc_m_with_name(id cls, SEL _cmd, id name, id reason, id info)
{
	(void)_cmd;
	return objc_autorelease(exc_init(objc_alloc(cls), name, reason, info));
}

id exc_m_init(id self, SEL _cmd, id name, id reason, id info)
{
	(void)_cmd;
	return exc_init(self, name, reason, info);
}

/* +raise:format:, ...: the format's arguments are the guest's words */
void exc_m_raise_format(id cls, SEL _cmd, id name, id fmt, const uint32_t *va)
{
	(void)_cmd;
	id reason = fmt ? objc_autorelease(fmt_ns(fmt, va)) : 0;
	exc_throw(objc_autorelease(exc_init(objc_alloc(cls), name, reason, 0)));
}

/* +raise:format:arguments: with a va_list (a pointer to argument words on iOS) */
void exc_m_raise_format_args(id cls, SEL _cmd, id name, id fmt, void *va)
{
	(void)_cmd;
	id reason = fmt ? objc_autorelease(fmt_ns(fmt, (const uint32_t *)va)) : 0;
	exc_throw(objc_autorelease(exc_init(objc_alloc(cls), name, reason, 0)));
}

void exc_m_raise(id self, SEL _cmd) { (void)_cmd; exc_throw(self); }

void exc_m_dealloc(id self, SEL _cmd)
{
	exc_state *st = objc_state(self);
	if (st) {
		objc_release(st->name);
		objc_release(st->reason);
		objc_release(st->info);
	}
	SUPER("NSException", self, _cmd);
}

id exc_m_name(id self, SEL _cmd) { (void)_cmd; return EXC(self)->name; }
id exc_m_reason(id self, SEL _cmd) { (void)_cmd; return EXC(self)->reason; }
id exc_m_user_info(id self, SEL _cmd) { (void)_cmd; return EXC(self)->info; }
id exc_m_empty_array(id self, SEL _cmd) { (void)self; (void)_cmd; return MSG(CLS("NSArray"), S("array")); }
id exc_m_copy(id self, SEL _cmd, void *zone) { (void)_cmd; (void)zone; return objc_retain(self); }

id exc_m_description(id self, SEL _cmd)
{
	(void)_cmd;
	id r = EXC(self)->reason;
	return r ? r : nsstr(object_class_name(self));
}

/* ---- NSError: domain (copied), code, userInfo (retained) ------------------------------ */

typedef struct { id domain; int code; id info; } err_state;

static err_state *ERR(id e)
{
	static err_state none;
	err_state *st = e && objc_is_kind(e, CLS("NSError")) ? objc_state(e) : NULL;
	return st ? st : &none;
}

static id err_init(id e, id domain, int code, id info)
{
	err_state *old = objc_state(e);
	err_state *st = calloc(1, sizeof(*st));
	st->domain = domain ? MSG(domain, S("copyWithZone:"), 0) : 0;
	st->code = code;
	st->info = objc_retain(info);
	if (old) {
		objc_release(old->domain);
		objc_release(old->info);
	}
	objc_set_state(e, st, free);
	return e;
}

/* a string of the userInfo, or NULL */
static const char *info_str(id info, const char *key)
{
	if (!info)
		return NULL;
	id v = MSG(info, S("objectForKey:"), nsstr_const(key));
	return v ? nsstr_utf8(v) : NULL;
}

static id info_obj(id info, const char *key) { return info ? MSG(info, S("objectForKey:"), nsstr_const(key)) : 0; }

static const char *posix_text(int code)
{
	switch (code) {
	case 1: return "Operation not permitted";
	case 2: return "No such file or directory";
	case 4: return "Interrupted system call";
	case 5: return "Input/output error";
	case 9: return "Bad file descriptor";
	case 12: return "Cannot allocate memory";
	case 13: return "Permission denied";
	case 17: return "File exists";
	case 20: return "Not a directory";
	case 21: return "Is a directory";
	case 22: return "Invalid argument";
	case 28: return "No space left on device";
	case 30: return "Read-only file system";
	case 35: return "Resource temporarily unavailable";
	case 54: return "Connection reset by peer";
	case 60: return "Operation timed out";
	case 61: return "Connection refused";
	default: return NULL;
	}
}

/* iOS 7: the userInfo description, else a generic text naming the domain and code */
static void localized_description(sbuf *b, const err_state *e)
{
	const char *d = info_str(e->info, "NSLocalizedDescription");
	if (d) {
		sb_puts(b, d);
		return;
	}
	sb_puts(b, "The operation couldn" RIGHT_QUOTE "t be completed.");
	const char *reason = info_str(e->info, "NSLocalizedFailureReason");
	const char *domain = e->domain ? nsstr_utf8(e->domain) : NULL;
	if (!domain)
		domain = "(null)";
	if (reason)
		sb_printf(b, " %s", reason);
	else if (!strcmp(domain, "NSPOSIXErrorDomain") && posix_text(e->code))
		sb_printf(b, " %s", posix_text(e->code));
	else if (!strcmp(domain, "NSCocoaErrorDomain"))
		sb_printf(b, " (Cocoa error %d.)", e->code);
	else
		sb_printf(b, " (%s error %d.)", domain, e->code);
}

id err_m_with_domain(id cls, SEL _cmd, id domain, int code, id info)
{
	(void)_cmd;
	if (!domain) {
		exc_raise("NSInvalidArgumentException", "*** -[NSError initWithDomain:code:userInfo:]: nil domain");
		return 0;
	}
	return objc_autorelease(err_init(objc_alloc(cls), domain, code, info));
}

id err_m_init(id self, SEL _cmd, id domain, int code, id info)
{
	(void)_cmd;
	if (!domain) {
		objc_release(self);
		exc_raise("NSInvalidArgumentException", "*** -[NSError initWithDomain:code:userInfo:]: nil domain");
		return 0;
	}
	return err_init(self, domain, code, info);
}

void err_m_dealloc(id self, SEL _cmd)
{
	err_state *st = objc_state(self);
	if (st) {
		objc_release(st->domain);
		objc_release(st->info);
	}
	SUPER("NSError", self, _cmd);
}

id err_m_domain(id self, SEL _cmd) { (void)_cmd; return ERR(self)->domain; }
int err_m_code(id self, SEL _cmd) { (void)_cmd; return ERR(self)->code; }
id err_m_user_info(id self, SEL _cmd) { (void)_cmd; return ERR(self)->info; }

id err_m_localized_description(id self, SEL _cmd)
{
	(void)_cmd;
	sbuf b = { 0 };
	localized_description(&b, ERR(self));
	return sb_string(&b);
}

static id info_string_or_nil(id self, const char *key)
{
	const char *r = info_str(ERR(self)->info, key);
	return r ? nsstr(r) : 0;
}

id err_m_failure_reason(id self, SEL _cmd) { (void)_cmd; return info_string_or_nil(self, "NSLocalizedFailureReason"); }
id err_m_recovery_suggestion(id self, SEL _cmd) { (void)_cmd; return info_string_or_nil(self, "NSLocalizedRecoverySuggestion"); }
id err_m_help_anchor(id self, SEL _cmd) { (void)_cmd; return info_string_or_nil(self, "NSHelpAnchor"); }
id err_m_recovery_options(id self, SEL _cmd) { (void)_cmd; return info_obj(ERR(self)->info, "NSLocalizedRecoveryOptions"); }
id err_m_recovery_attempter(id self, SEL _cmd) { (void)_cmd; return info_obj(ERR(self)->info, "NSRecoveryAttempter"); }

/* Error Domain=<domain> Code=<code> "<description>" UserInfo=0x... {key=value, ...} */
id err_m_description(id self, SEL _cmd)
{
	(void)_cmd;
	err_state *e = ERR(self);
	const char *domain = e->domain ? nsstr_utf8(e->domain) : NULL;
	sbuf b = { 0 };
	sb_printf(&b, "Error Domain=%s Code=%d \"", domain ? domain : "(null)", e->code);
	localized_description(&b, e);
	sb_puts(&b, "\"");
	if (e->info) {
		sb_printf(&b, " UserInfo=0x%x {", (unsigned)e->info);
		id keys = MSG(e->info, S("allKeys"));
		uint32_t n = MSG(keys, S("count"));
		for (uint32_t i = 0; i < n; i++) {
			id k = MSG(keys, S("objectAtIndex:"), i);
			id v = MSG(e->info, S("objectForKey:"), k);
			sb_printf(&b, "%s%s=", i ? ", " : "", desc_of(k));
			if (v && objc_is_kind(v, CLS("NSError"))) {
				sb_printf(&b, "0x%x \"", (unsigned)v);
				localized_description(&b, ERR(v));
				sb_puts(&b, "\"");
			} else {
				sb_puts(&b, desc_of(v));
			}
		}
		sb_puts(&b, "}");
	}
	return sb_string(&b);
}

signed char err_m_is_equal(id self, SEL _cmd, id o)
{
	(void)_cmd;
	if (self == o)
		return 1;
	if (!o || !objc_is_kind(o, CLS("NSError")))
		return 0;
	err_state *a = ERR(self), *b = ERR(o);
	return a->code == b->code && objects_equal(a->domain, b->domain) && (a->info == b->info || objects_equal(a->info, b->info));
}

id err_m_copy(id self, SEL _cmd, void *zone) { (void)_cmd; (void)zone; return objc_retain(self); }

/* ---- constants (X lines in errors.def) ----------------------------------------------- */

uint32_t hle_NSLocalizedDescriptionKey, hle_NSLocalizedFailureReasonErrorKey, hle_NSUnderlyingErrorKey;
uint32_t hle_NSOSStatusErrorDomain, hle_NSPOSIXErrorDomain;
uint32_t hle_NSGenericException, hle_NSInvalidArgumentException;

void errors_init(void)
{
	hle_NSLocalizedDescriptionKey = nsstr_const("NSLocalizedDescription");
	hle_NSLocalizedFailureReasonErrorKey = nsstr_const("NSLocalizedFailureReason");
	hle_NSUnderlyingErrorKey = nsstr_const("NSUnderlyingError");
	hle_NSOSStatusErrorDomain = nsstr_const("NSOSStatusErrorDomain");
	hle_NSPOSIXErrorDomain = nsstr_const("NSPOSIXErrorDomain");
	hle_NSGenericException = nsstr_const("NSGenericException");
	hle_NSInvalidArgumentException = nsstr_const("NSInvalidArgumentException");
}
