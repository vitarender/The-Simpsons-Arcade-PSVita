/*
 * Blocks runtime:
 * _Block_copy/_Block_release semantics for _Block_object_assign/dispose, the
 * __NSConcrete*Block classes and their retain/release/copy methods.
 *
 * Block literal: isa, flags, reserved, invoke, descriptor (reserved, size,
 * [copy, dispose]). __block byref: isa, forwarding, flags, size, [keep, destroy].
 */
#include <stdlib.h>
#include <string.h>

#include "objc_internal.h"

enum {
	REFCOUNT_MASK = 0xfffe, DEALLOCATING = 1,
	NEEDS_FREE = 1 << 24, HAS_COPY_DISPOSE = 1 << 25, IS_GC = 1 << 27, IS_GLOBAL = 1 << 28,
	BYREF_LAYOUT_EXTENDED = 1 << 28,
	FIELD_IS_OBJECT = 3, FIELD_IS_BLOCK = 7, FIELD_IS_BYREF = 8, FIELD_IS_WEAK = 16, BYREF_CALLER = 128,
	ALL_COPY_DISPOSE_FLAGS = FIELD_IS_OBJECT | FIELD_IS_BLOCK | FIELD_IS_BYREF | FIELD_IS_WEAK | BYREF_CALLER,
};

static Class malloc_block_class;

static uint32_t *W(uint32_t a) { return (uint32_t *)(uintptr_t)a; }

static void latching_incr(uint32_t *flags)
{
	if ((*flags & REFCOUNT_MASK) != REFCOUNT_MASK)
		*flags += 2;
}

static int latching_decr_should_free(uint32_t *flags)
{
	uint32_t f = *flags;
	if ((f & REFCOUNT_MASK) == REFCOUNT_MASK)
		return 0;   /* latched high */
	if ((f & REFCOUNT_MASK) == 0)
		return 0;   /* underflow: latch low */
	if ((f & (REFCOUNT_MASK | DEALLOCATING)) == 2) {
		*flags = f - 1;
		return 1;
	}
	*flags = f - 2;
	return 0;
}

id objc_block_copy(id b)
{
	if (!b)
		return 0;
	uint32_t *blk = W(b), flags = blk[1];
	if (flags & NEEDS_FREE) {
		latching_incr(&blk[1]);
		return b;
	}
	if (flags & (IS_GLOBAL | IS_GC))
		return b;
	uint32_t *desc = W(blk[4]), size = desc[1];
	uint32_t *res = malloc(size);
	memcpy(res, blk, size);
	res[1] = (flags & ~(uint32_t)(REFCOUNT_MASK | DEALLOCATING)) | NEEDS_FREE | 2;
	res[0] = malloc_block_class;
	if (flags & HAS_COPY_DISPOSE)
		GUEST_CALL(desc[2], (uint32_t)(uintptr_t)res, b);
	return (id)(uintptr_t)res;
}

void objc_block_release(id b)
{
	if (!b)
		return;
	uint32_t *blk = W(b), flags = blk[1];
	if ((flags & IS_GLOBAL) || !(flags & NEEDS_FREE))
		return;
	if (latching_decr_should_free(&blk[1])) {
		if (flags & HAS_COPY_DISPOSE)
			GUEST_CALL(W(blk[4])[3], b);
		free(blk);
	}
}

uint64_t objc_block_call(id block, const uint32_t *args, int n)
{
	uint32_t w[32];
	if (n > 31)
		objc_fatal("objc_block_call: %d arguments", n);
	w[0] = block;
	if (n)
		memcpy(w + 1, args, n * 4);
	for (int i = n + 1; i < 4; i++)
		w[i] = 0;
	return guest_call(W(block)[3], w, n + 1 < 4 ? 4 : n + 1);
}

static void byref_assign(uint32_t *dest, uint32_t src)
{
	uint32_t *s = W(src), *fwd = W(s[1]);
	uint32_t fflags = fwd[2];
	if (fflags & IS_GC) {
		/* nothing */
	} else if ((fflags & REFCOUNT_MASK) == 0) {
		uint32_t sflags = s[2], size = s[3];
		uint32_t *cp = calloc(1, size);
		cp[2] = sflags | NEEDS_FREE | 4;
		cp[1] = (uint32_t)(uintptr_t)cp;
		s[1] = (uint32_t)(uintptr_t)cp;
		cp[3] = size;
		if (sflags & HAS_COPY_DISPOSE) {
			cp[4] = s[4];
			cp[5] = s[5];
			if (sflags & BYREF_LAYOUT_EXTENDED)
				cp[6] = s[6];
			GUEST_CALL(s[4], (uint32_t)(uintptr_t)cp, src);
		} else if (size > 16) {
			memcpy(cp + 4, s + 4, size - 16);
		}
	} else if ((fflags & NEEDS_FREE) == NEEDS_FREE) {
		latching_incr(&fwd[2]);
	}
	*dest = s[1];
}

static void byref_release(uint32_t b)
{
	uint32_t *f = W(W(b)[1]);   /* forwarding */
	uint32_t flags = f[2];
	if (!(flags & NEEDS_FREE))
		return;   /* stack or global */
	if (latching_decr_should_free(&f[2])) {
		if (flags & HAS_COPY_DISPOSE)
			GUEST_CALL(f[5], (uint32_t)(uintptr_t)f);
		free(f);
	}
}

void hle_Block_object_assign(void *destp, void *objp, int flags)
{
	uint32_t *dest = destp, obj = (uint32_t)(uintptr_t)objp;
	switch (flags & ALL_COPY_DISPOSE_FLAGS) {
	case FIELD_IS_OBJECT:
		objc_retain(obj);
		*dest = obj;
		return;
	case FIELD_IS_BLOCK:
		*dest = objc_block_copy(obj);
		return;
	case FIELD_IS_BYREF | FIELD_IS_WEAK:
	case FIELD_IS_BYREF:
		byref_assign(dest, obj);
		return;
	case BYREF_CALLER | FIELD_IS_OBJECT:
	case BYREF_CALLER | FIELD_IS_BLOCK:
	case BYREF_CALLER | FIELD_IS_OBJECT | FIELD_IS_WEAK:
	case BYREF_CALLER | FIELD_IS_BLOCK | FIELD_IS_WEAK:
		*dest = obj;   /* __block object variables are not retained under MRC */
		return;
	default:
		return;
	}
}

void hle_Block_object_dispose(void *objp, int flags)
{
	uint32_t obj = (uint32_t)(uintptr_t)objp;
	switch (flags & ALL_COPY_DISPOSE_FLAGS) {
	case FIELD_IS_BYREF | FIELD_IS_WEAK:
	case FIELD_IS_BYREF:
		byref_release(obj);
		return;
	case FIELD_IS_BLOCK:
		objc_block_release(obj);
		return;
	case FIELD_IS_OBJECT:
		objc_release(obj);
		return;
	default:
		return;
	}
}

/* ---- methods of the block classes (objc.def) ---- */

id block_m_copy(id self, SEL _cmd) { (void)_cmd; return objc_block_copy(self); }
id block_m_copy_zone(id self, SEL _cmd, void *zone) { (void)_cmd; (void)zone; return objc_block_copy(self); }
void block_m_invoke(id self, SEL _cmd) { (void)_cmd; BLOCK_CALL(self); }
unsigned int block_m_one(id self, SEL _cmd) { (void)self; (void)_cmd; return 1; }
id mblock_m_retain(id self, SEL _cmd) { (void)_cmd; latching_incr(&W(self)[1]); return self; }
void mblock_m_release(id self, SEL _cmd) { (void)_cmd; objc_block_release(self); }
unsigned int mblock_m_retain_count(id self, SEL _cmd) { (void)_cmd; return (W(self)[1] & REFCOUNT_MASK) >> 1; }

void objc_blocks_init(void)
{
	import_register("__NSConcreteStackBlock", objc_class("__NSStackBlock__"));
	import_register("__NSConcreteGlobalBlock", objc_class("__NSGlobalBlock__"));
	malloc_block_class = objc_class("__NSMallocBlock__");
}
