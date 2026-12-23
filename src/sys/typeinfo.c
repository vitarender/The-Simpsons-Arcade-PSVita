/*
 * GCC 4.2 C++ RTTI (typeinfo vtables and dynamic_cast).
 */
#include <stdint.h>
#include <string.h>

#include "cxxabi.h"
#include "log.h"

uint32_t cxx_vt_class_type_info[16], cxx_vt_si_class_type_info[16], cxx_vt_vmi_class_type_info[16],
	cxx_vt_enum_type_info[16];

static void typeinfo_virtual(void)
{
	cxx_terminate("a virtual function of a __cxxabiv1 type_info was called");
}

void cxx_typeinfo_init(void)
{
	uint32_t *vts[] = { cxx_vt_class_type_info, cxx_vt_si_class_type_info, cxx_vt_vmi_class_type_info,
		            cxx_vt_enum_type_info };
	for (unsigned k = 0; k < sizeof(vts) / sizeof(vts[0]); k++)
		for (int i = 2; i < 16; i++)
			vts[k][i] = (uint32_t)(uintptr_t)typeinfo_virtual;
}

static uint32_t rd(uintptr_t a) { uint32_t v; memcpy(&v, (const void *)a, 4); return v; }

int cxx_typeinfo_kind(const void *ti)
{
	if (!ti)
		return TI_UNKNOWN;
	uint32_t vptr = rd((uintptr_t)ti);
	if (vptr == (uint32_t)(uintptr_t)&cxx_vt_class_type_info[2])
		return TI_CLASS;
	if (vptr == (uint32_t)(uintptr_t)&cxx_vt_si_class_type_info[2])
		return TI_SI_CLASS;
	if (vptr == (uint32_t)(uintptr_t)&cxx_vt_vmi_class_type_info[2])
		return TI_VMI_CLASS;
	if (vptr == (uint32_t)(uintptr_t)&cxx_vt_enum_type_info[2])
		return TI_ENUM;
	return TI_UNKNOWN;
}

const char *cxx_typeinfo_name(const void *ti)
{
	const char *n = ti ? (const char *)(uintptr_t)rd((uintptr_t)ti + 4) : NULL;
	if (!n)
		return "?";
	return *n == '*' ? n + 1 : n;
}

/* type_info::operator==: the same object, or the same name (a name that
 * starts with '*' is local to its object file and compares by address) */
int cxx_typeinfo_equal(const void *a, const void *b)
{
	if (a == b)
		return 1;
	if (!a || !b)
		return 0;
	const char *na = (const char *)(uintptr_t)rd((uintptr_t)a + 4), *nb = (const char *)(uintptr_t)rd((uintptr_t)b + 4);
	if (!na || !nb || na[0] == '*' || nb[0] == '*')
		return na == nb;
	return strcmp(na, nb) == 0;
}

static int is_class(int kind) { return kind == TI_CLASS || kind == TI_SI_CLASS || kind == TI_VMI_CLASS; }

/* ---- the subobjects of an object ------------------------------------------------- */

typedef void (*visit_fn)(const void *ti, uintptr_t addr, int pub, void *ctx);

/* Every subobject of the object at `addr` whose type is `ti`, the object
 * itself first; `pub`: reachable through public bases only. A virtual
 * base's offset is read from the vtable of the subobject that names it. */
static void visit(const void *ti, uintptr_t addr, int pub, int depth, visit_fn fn, void *ctx)
{
	fn(ti, addr, pub, ctx);
	if (depth > 32)
		return;
	uintptr_t t = (uintptr_t)ti;
	switch (cxx_typeinfo_kind(ti)) {
	case TI_SI_CLASS:
		visit((const void *)(uintptr_t)rd(t + 8), addr, pub, depth + 1, fn, ctx);
		break;
	case TI_VMI_CLASS: {
		uint32_t n = rd(t + 12);
		for (uint32_t i = 0; i < n && i < 64; i++) {
			const void *base = (const void *)(uintptr_t)rd(t + 16 + i * 8);
			int32_t of = (int32_t)rd(t + 20 + i * 8);
			uintptr_t sub;
			if (of & 1) {   /* virtual: the vtable holds the offset */
				if (!addr)
					continue;
				uint32_t vptr = rd(addr);
				sub = addr + (int32_t)rd(vptr + (of >> 8));
			} else {
				sub = addr + (of >> 8);
			}
			visit(base, sub, pub && (of & 2), depth + 1, fn, ctx);
		}
		break;
	}
	default:
		break;
	}
}

/* public subobjects of one type, counted by distinct address (a virtual base
 * reached twice is one subobject) */
typedef struct {
	const void *type;
	uintptr_t first;
	int count;
} find_ctx;

static void find_public(const void *ti, uintptr_t addr, int pub, void *p)
{
	find_ctx *c = p;
	if (!pub || !cxx_typeinfo_equal(ti, c->type))
		return;
	if (c->count == 0) {
		c->first = addr;
		c->count = 1;
	} else if (addr != c->first) {
		c->count = 2;   /* ambiguous */
	}
}

static int unique_public(const void *ti, uintptr_t addr, const void *type, uintptr_t *found)
{
	find_ctx c = { type, 0, 0 };
	visit(ti, addr, 1, 0, find_public, &c);
	if (c.count == 1 && found)
		*found = c.first;
	return c.count == 1;
}

/* is (type, at) a public base subobject of the object (ti, addr)? */
typedef struct {
	const void *type;
	uintptr_t at;
	int hit;
} has_ctx;

static void find_at(const void *ti, uintptr_t addr, int pub, void *p)
{
	has_ctx *c = p;
	if (pub && addr == c->at && cxx_typeinfo_equal(ti, c->type))
		c->hit = 1;
}

static int has_public_base_at(const void *ti, uintptr_t addr, const void *type, uintptr_t at)
{
	has_ctx c = { type, at, 0 };
	visit(ti, addr, 1, 0, find_at, &c);
	return c.hit;
}

/* ---- catch matching (sjlj.c) -------------------------------------------------------- */

int cxx_catch_matches(const void *catch_ti, const void *thrown_ti, void **obj)
{
	if (cxx_typeinfo_equal(catch_ti, thrown_ti))
		return 1;
	if (!is_class(cxx_typeinfo_kind(catch_ti)) || !is_class(cxx_typeinfo_kind(thrown_ti)))
		return 0;
	uintptr_t found;
	if (!unique_public(thrown_ti, (uintptr_t)*obj, catch_ti, &found))
		return 0;
	*obj = (void *)found;
	return 1;
}

/* ---- __dynamic_cast ------------------------------------------------------------------- */

/* downcast candidates: dst_type subobjects of the whole object that have the
 * source subobject as a public base */
typedef struct {
	const void *dst, *src;
	uintptr_t src_at, first;
	int count;
} down_ctx;

static void find_down(const void *ti, uintptr_t addr, int pub, void *p)
{
	(void)pub;
	down_ctx *c = p;
	if (!cxx_typeinfo_equal(ti, c->dst) || (c->count && addr == c->first))
		return;
	if (!has_public_base_at(ti, addr, c->src, c->src_at))
		return;
	if (c->count == 0)
		c->first = addr;
	c->count++;
}

/*
 * __dynamic_cast(src_ptr, src_type, dst_type, src2dst), Itanium C++ ABI
 * 2.9.7: a downcast to the one dst_type object the source is a public base
 * of, else a cross-cast to the unambiguous public dst_type base of the most
 * derived object when the source is a public base of it, else NULL.
 * `src2dst` is only a hint (the offset when src_type is a unique public
 * non-virtual base of dst_type); the full check below does not need it.
 */
void *ios_dynamic_cast(const void *src_ptr, const void *src_type, const void *dst_type, int src2dst)
{
	(void)src2dst;
	if (!src_ptr)
		return NULL;
	uint32_t vptr = rd((uintptr_t)src_ptr);
	uintptr_t whole = (uintptr_t)src_ptr + (int32_t)rd(vptr - 8);
	const void *whole_ti = (const void *)(uintptr_t)rd(vptr - 4);
	if (!is_class(cxx_typeinfo_kind(whole_ti))) {
		static int warned;
		if (!warned++)
			tlog("!! __dynamic_cast: object 0x%08x has a typeinfo of an unknown kind (%s)", (unsigned)(uintptr_t)src_ptr,
			     cxx_typeinfo_name(whole_ti));
		return NULL;
	}
	down_ctx d = { dst_type, src_type, (uintptr_t)src_ptr, 0, 0 };
	visit(whole_ti, whole, 1, 0, find_down, &d);
	if (d.count == 1)
		return (void *)d.first;
	if (d.count > 1)
		return NULL;   /* ambiguous downcast */
	uintptr_t found;
	if (has_public_base_at(whole_ti, whole, src_type, (uintptr_t)src_ptr) && unique_public(whole_ti, whole, dst_type, &found))
		return (void *)found;
	return NULL;
}
