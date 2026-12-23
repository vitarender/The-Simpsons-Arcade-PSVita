/*
 * Objective-C metadata loader (classes, categories, protocols, selectors).
 */
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "macho.h"
#include "objc_internal.h"

static uint32_t rd(uintptr_t a) { return *(const uint32_t *)a; }

/* ---- type encodings: the size of a struct result ------------------------------ */

static int skip_type(const char **p, int *align);

static int type_size(const char **p, int *align)
{
	const char *s = *p;
	while (*s && strchr("rnNoORV", *s))
		s++;
	*p = s;
	return skip_type(p, align);
}

static int skip_type(const char **p, int *align)
{
	const char *s = *p;
	int size = 4, a;
	*align = 4;
	switch (*s) {
	case 'c': case 'C': case 'B': size = 1; *align = 1; s++; break;
	case 's': case 'S': size = 2; *align = 2; s++; break;
	case 'q': case 'Q': case 'd': size = 8; s++; break;   /* 4-byte aligned on iOS armv7 */
	case '^':
		s++;
		skip_type(&s, &a);
		break;
	case '{': {
		int total = 0, maxa = 1;
		s++;
		while (*s && *s != '=' && *s != '}')
			s++;
		if (*s == '=')
			s++;
		while (*s && *s != '}') {
			int n = type_size(&s, &a);
			total = (total + a - 1) & ~(a - 1);
			total += n;
			if (a > maxa)
				maxa = a;
		}
		if (*s == '}')
			s++;
		size = (total + maxa - 1) & ~(maxa - 1);
		*align = maxa;
		break;
	}
	case '[': {
		char *end;
		s++;
		int count = (int)strtol(s, &end, 10);
		s = end;
		int n = type_size(&s, &a);
		if (*s == ']')
			s++;
		size = count * n;
		*align = a;
		break;
	}
	case '\0':
		size = 0;
		break;
	default:
		s++;   /* i I l L f @ # : * ? v and friends: one word */
		if (s[-1] == '@' && *s == '?')
			s++;   /* block */
		else if (s[-1] == '@' && *s == '"') {   /* @"ClassName" */
			s++;
			while (*s && *s != '"')
				s++;
			if (*s)
				s++;
		}
		break;
	}
	while (*s >= '0' && *s <= '9')
		s++;   /* frame offsets */
	*p = s;
	return size;
}

static int stret_size_of(const char *types)
{
	if (!types)
		return 0;
	const char *s = types;
	while (*s && strchr("rnNoORV", *s))
		s++;
	if (*s != '{')
		return 0;
	int a, n = skip_type(&s, &a);
	return n > 4 ? n : 0;   /* iOS armv7 returns structs of up to 4 bytes in r0 */
}

/* ---- methods and protocols -------------------------------------------------------- */

/* method_list_t: entsizeAndFlags, count, {name, types, imp} */
static void add_methods(cls_info *ci, uintptr_t list, int prio)
{
	if (!list)
		return;
	uint32_t ent = rd(list) & ~3u, n = rd(list + 4);
	if (ent < 12)
		objc_fatal("objc: method list 0x%08x has entsize %u", (unsigned)list, (unsigned)ent);
	for (uint32_t i = 0; i < n; i++) {
		uint32_t *e = (uint32_t *)(list + 8 + i * ent);
		SEL sel = objc_canon_sel(e[0]);
		e[0] = sel;
		const char *types = (const char *)(uintptr_t)e[1];
		objc_add_method(ci, sel, e[2], types, prio, 0, list, stret_size_of(types));
	}
}

static void canon_list(uintptr_t list)
{
	if (!list)
		return;
	uint32_t ent = rd(list) & ~3u, n = rd(list + 4);
	for (uint32_t i = 0; i < n; i++) {
		uint32_t *e = (uint32_t *)(list + 8 + i * ent);
		e[0] = objc_canon_sel(e[0]);
	}
}

static u32map protos_seen;
static int nprotos;

/* protocol_t: isa, name, protocols, 4 method lists, properties, size, flags */
static const char *realize_protocol(uintptr_t pa)
{
	uint32_t *pt = (uint32_t *)pa;
	if (u32map_get(&protos_seen, (uint32_t)pa))
		return (const char *)(uintptr_t)pt[1];
	u32map_put(&protos_seen, (uint32_t)pa, 1);
	if (!pt[0])
		pt[0] = objc_class("Protocol");
	objc_register_protocol(pa, (const char *)(uintptr_t)pt[1]);
	for (int off = 3; off <= 6; off++)
		canon_list(pt[off]);
	if (pt[2]) {
		const uint32_t *list = (const uint32_t *)(uintptr_t)pt[2];
		for (uint32_t i = 0; i < list[0]; i++)
			realize_protocol(list[1 + i]);
	}
	nprotos++;
	return (const char *)(uintptr_t)pt[1];
}

static void add_protocols(cls_info *ci, uintptr_t list)
{
	if (!list)
		return;
	const uint32_t *l = (const uint32_t *)list;
	for (uint32_t i = 0; i < l[0]; i++)
		objc_add_protocol_name(ci, realize_protocol(l[1 + i]));
}

/* ---- classes ------------------------------------------------------------------------ */

static const uint32_t *classlist;
static uint32_t nclasslist;
static int nrealized;
static struct { cls_info *ci; uintptr_t imp; } *loads;
static int nloads;

static int in_classlist(uint32_t addr)
{
	for (uint32_t i = 0; i < nclasslist; i++)
		if (classlist[i] == addr)
			return 1;
	return 0;
}

/*
 * Non-fragile ivars: a class whose superclass grew after the class was
 * compiled (superclass size > its instanceStart) has its ivars slid up,
 * updating _OBJC_IVAR_$ offsets and class_ro_t sizes in place.
 * ivar_list_t: entsize, count, then ivar_t {offset *, name, type, alignment
 * (log2, or ~0 for a word), size}.
 */
static void slide_ivars(cls_info *ci, uint32_t diff)
{
	uint32_t list = ci->ivars, ent = list ? rd(list) & ~3u : 0, n = list ? rd(list + 4) : 0, align = 4;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t a = rd(list + 8 + i * ent + 12);
		if (a < 8 && (1u << a) > align)
			align = 1u << a;
	}
	diff = (diff + align - 1) & ~(align - 1);
	for (uint32_t i = 0; i < n; i++) {
		uint32_t *off = (uint32_t *)(uintptr_t)rd(list + 8 + i * ent);
		if (off)
			*off += diff;
	}
	ci->instance_start += diff;
	ci->size += diff;
	*(uint32_t *)(ci->ro + 4) = ci->instance_start;
	*(uint32_t *)(ci->ro + 8) = ci->size;
	tlog("objc: %s: %u ivars moved up %u bytes (%s has size %u)", ci->name, (unsigned)n, (unsigned)diff,
	     ci->super->name, (unsigned)ci->super->size);
}

/* class_t: isa, superclass, cache, vtable, data -> class_ro_t
 * class_ro_t: flags, instanceStart, instanceSize, ivarLayout, name,
 *             baseMethods, baseProtocols, ivars, weakIvarLayout, baseProperties */
static cls_info *realize(uint32_t addr)
{
	cls_info *known = objc_info(addr);
	if (known)
		return known;
	uint32_t meta = rd(addr), sup_addr = rd(addr + 4);
	uintptr_t ro = rd(addr + 16) & ~3u, mro = rd(meta + 16) & ~3u;
	const char *name = (const char *)(uintptr_t)rd(ro + 16);
	cls_info *old = objc_info_by_name(name);
	if (old)
		objc_fatal("objc: class %s at 0x%08x is already defined%s", name, (unsigned)addr,
		           old->stub ? " (as a stub: _OBJC_CLASS_$_ was resolved before the image)" : "");
	cls_info *sup = NULL;
	if (sup_addr) {
		sup = objc_info(sup_addr);
		if (!sup && in_classlist(sup_addr))
			sup = realize(sup_addr);
		if (!sup || sup->is_meta)
			objc_fatal("objc: superclass 0x%08x of %s is not a known class", (unsigned)sup_addr, name);
	}
	if (sup && rd(meta + 4) != sup->meta->addr)
		objc_fatal("objc: metaclass of %s has superclass 0x%08x, expected 0x%08x (%s)", name, (unsigned)rd(meta + 4),
		           (unsigned)sup->meta->addr, sup->name);
	cls_info *ci = objc_register_class(addr, meta, name, sup, 1);
	ci->ro = ro;
	ci->instance_start = rd(ro + 4);
	ci->size = rd(ro + 8);
	ci->meta->ro = mro;
	ci->meta->instance_start = rd(mro + 4);
	ci->meta->size = rd(mro + 8);
	ci->ivars = rd(ro + 28);
	if (sup && sup->size > ci->instance_start)   /* the superclass is realized (and moved) first */
		slide_ivars(ci, sup->size - ci->instance_start);
	add_methods(ci, rd(ro + 20), PRIO_BASE);
	add_methods(ci->meta, rd(mro + 20), PRIO_BASE);
	add_protocols(ci, rd(ro + 24));
	method_rec *ld = NULL;
	uintptr_t list = rd(mro + 20);
	if (list) {
		/* +load of the class's own base methods */
		uint32_t ent = rd(list) & ~3u, n = rd(list + 4);
		SEL sel_load = sel_get("load");
		for (uint32_t i = 0; i < n; i++) {
			const uint32_t *e = (const uint32_t *)(list + 8 + i * ent);
			if (e[0] == sel_load) {
				loads = realloc(loads, (nloads + 1) * sizeof(*loads));
				loads[nloads].ci = ci;
				loads[nloads].imp = e[2];
				nloads++;
			}
		}
	}
	(void)ld;
	nrealized++;
	return ci;
}

void objc_load_image(void)
{
	uint32_t size;
	int nsel = 0, ncat = 0, nlit = 0, badlit = 0;

	/* selectors */
	uint32_t *selrefs = (uint32_t *)macho_section("__DATA,__objc_selrefs", &size);
	for (uint32_t i = 0; selrefs && i < size / 4; i++) {
		selrefs[i] = objc_canon_sel(selrefs[i]);
		nsel++;
	}

	/* protocols */
	const uint32_t *protolist = (const uint32_t *)macho_section("__DATA,__objc_protolist", &size);
	for (uint32_t i = 0; protolist && i < size / 4; i++)
		realize_protocol(protolist[i]);

	/* classes */
	classlist = (const uint32_t *)macho_section("__DATA,__objc_classlist", &size);
	nclasslist = classlist ? size / 4 : 0;
	for (uint32_t i = 0; i < nclasslist; i++)
		realize(classlist[i]);

	/* categories: name, cls, instanceMethods, classMethods, protocols, instanceProperties */
	const uint32_t *catlist = (const uint32_t *)macho_section("__DATA,__objc_catlist", &size);
	for (uint32_t i = 0; catlist && i < size / 4; i++) {
		uintptr_t ca = catlist[i];
		const char *name = (const char *)(uintptr_t)rd(ca);
		cls_info *ci = objc_info(rd(ca + 4));
		if (!ci || ci->is_meta)
			objc_fatal("objc: category %s at 0x%08x targets an unknown class 0x%08x", name, (unsigned)ca,
			           (unsigned)rd(ca + 4));
		add_methods(ci, rd(ca + 8), PRIO_CATEGORY);
		add_methods(ci->meta, rd(ca + 12), PRIO_CATEGORY);
		add_protocols(ci, rd(ca + 16));
		ncat++;
	}

	/* CFString literals: isa bound to ___CFConstantStringClassReference */
	const uint32_t *cfstr = (const uint32_t *)macho_section("__DATA,__cfstring", &size);
	for (uint32_t i = 0; cfstr && i < size / 16; i++) {
		if (cfstr[i * 4] == objc_const_string_class)
			nlit++;
		else
			badlit++;
	}
	if (badlit)
		tlog("objc: %d __cfstring entries do not point at __NSCFConstantString", badlit);

	/* HLE overrides of the image's classes, then a check that no class overlaps
	 * its superclass (an HLE superclass may not be bigger than the image expects) */
	objc_install_pending_methods();
	for (uint32_t i = 0; i < nclasslist; i++) {
		cls_info *ci = objc_info(classlist[i]);
		if (ci && ci->super && ci->super->size > ci->instance_start)
			objc_fatal("objc: %s (instanceStart %u) would need ivar sliding: %s has size %u", ci->name,
			           (unsigned)ci->instance_start, ci->super->name, (unsigned)ci->super->size);
	}
	objc_flush_caches();
	tlog("objc: image: %d classes, %d categories, %d protocols, %d selrefs, %d CFString literals", nrealized, ncat,
	     nprotos, nsel, nlit);

	/* +load */
	for (int i = 0; i < nloads; i++) {
		tlog("objc: +[%s load]", loads[i].ci->name);
		GUEST_CALL(loads[i].imp, loads[i].ci->addr, sel_get("load"));
	}
}
