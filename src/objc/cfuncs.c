/*
 * Objective-C runtime C helper functions (enumeration, sync, exceptions).
 */
#include <string.h>

#include "macho.h"
#include "objc_internal.h"

id hle_objc_getProperty(id self, SEL _cmd, int offset, signed char atomic)
{
	(void)_cmd;
	if (!offset)
		return object_class(self);
	id v = *(uint32_t *)(uintptr_t)(self + offset);
	if (!atomic || !v)
		return v;
	return objc_autorelease(objc_retain(v));   /* atomic: retained and autoreleased */
}

static void set_property(id self, id value, int offset, int copy, int mutable_copy)
{
	if (!offset) {   /* object_setClass */
		*(uint32_t *)(uintptr_t)self = value;
		return;
	}
	uint32_t *slot = (uint32_t *)(uintptr_t)(self + offset);
	if (copy)
		value = value ? MSG(value, S("copyWithZone:"), 0) : 0;
	else if (mutable_copy)
		value = value ? MSG(value, S("mutableCopyWithZone:"), 0) : 0;
	else {
		if (*slot == value)
			return;
		value = objc_retain(value);
	}
	id old = *slot;
	*slot = value;
	objc_release(old);
}

/* objc_setProperty(self, _cmd, offset, newValue, atomic, shouldCopy): 1 copy, 2 mutableCopy */
void hle_objc_setProperty(id self, SEL _cmd, int offset, id value, signed char atomic, signed char should_copy)
{
	(void)_cmd;
	(void)atomic;
	set_property(self, value, offset, should_copy != 0 && should_copy != 2, should_copy == 2);
}

/* objc_setProperty_(non)atomic(_copy)(self, _cmd, newValue, offset) */
void hle_objc_setProperty_retain(id self, SEL _cmd, id value, int offset)
{
	(void)_cmd;
	set_property(self, value, offset, 0, 0);
}

void hle_objc_setProperty_copy(id self, SEL _cmd, id value, int offset)
{
	(void)_cmd;
	set_property(self, value, offset, 1, 0);
}

void hle_objc_copyStruct(void *dest, void *src, int size, signed char atomic, signed char strong)
{
	(void)atomic;
	(void)strong;
	if (size > 0)
		memmove(dest, src, size);
}

void hle_objc_enumerationMutation(id obj)
{
	objc_fatal("objc_enumerationMutation: %s was mutated while being enumerated", object_class_name(obj));
}

int hle_objc_sync(id obj) { (void)obj; return 0; }

void hle_objc_exception_throw(id exc)
{
	const char *name = NULL, *reason = NULL;
	if (objc_responds(exc, S("name")))
		name = nsstr_utf8(MSG(exc, S("name")));
	if (objc_responds(exc, S("reason")))
		reason = nsstr_utf8(MSG(exc, S("reason")));
	objc_fatal("Objective-C exception %s: %s (objc_exception_throw 0x%08x)", name ? name : object_class_name(exc),
	           reason ? reason : "(no reason)", (unsigned)exc);
}

void hle_objc_exception_rethrow(void) { objc_fatal("objc_exception_rethrow: Objective-C exceptions are not supported"); }
void *hle_objc_begin_catch(void *exc) { (void)exc; objc_fatal("objc_begin_catch: Objective-C exceptions are not supported"); }
void hle_objc_end_catch(void) { objc_fatal("objc_end_catch: Objective-C exceptions are not supported"); }
void hle_objc_personality(void) { objc_fatal("__objc_personality_v0: Objective-C exceptions are not supported"); }
