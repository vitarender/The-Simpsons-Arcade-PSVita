/*
 * Objective-C runtime core:
 * selectors, classes and their method tables, lookup and caches, objects,
 * reference counts, autorelease pools, messages from C, and setup.
 */
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sys/hle_lock.h"
#include "log.h"
#include "macho.h"
#include "objc_internal.h"

/* ---- maps ----------------------------------------------------------------- */

static uint32_t str_hash(const char *s)
{
	uint32_t h = 2166136261u;
	while (*s)
		h = (h ^ (uint8_t)*s++) * 16777619u;
	return h;
}

static uint32_t u32_hash(uint32_t k)
{
	k ^= k >> 16;
	k *= 0x45d9f3bu;
	k ^= k >> 16;
	return k;
}

uintptr_t strmap_get(const strmap *m, const char *key)
{
	if (!m->e)
		return 0;
	for (uint32_t i = str_hash(key) & m->mask;; i = (i + 1) & m->mask) {
		if (!m->e[i].key)
			return 0;
		if (strcmp(m->e[i].key, key) == 0)
			return m->e[i].val;
	}
}

static void strmap_grow(strmap *m)
{
	uint32_t n = m->e ? (m->mask + 1) * 2 : 64;
	strmap_entry *old = m->e;
	uint32_t old_n = old ? m->mask + 1 : 0;
	m->e = calloc(n, sizeof(*m->e));
	m->mask = n - 1;
	m->used = 0;
	for (uint32_t i = 0; i < old_n; i++)
		if (old[i].key)
			strmap_put(m, old[i].key, old[i].val);
	free(old);
}

void strmap_put(strmap *m, const char *key, uintptr_t val)
{
	if (!m->e || (m->used + 1) * 4 > (m->mask + 1) * 3)
		strmap_grow(m);
	for (uint32_t i = str_hash(key) & m->mask;; i = (i + 1) & m->mask) {
		if (!m->e[i].key) {
			m->e[i].key = key;
			m->e[i].val = val;
			m->used++;
			return;
		}
		if (strcmp(m->e[i].key, key) == 0) {
			m->e[i].val = val;
			return;
		}
	}
}

uintptr_t u32map_get(const u32map *m, uint32_t key)
{
	if (!m->e)
		return 0;
	for (uint32_t i = u32_hash(key) & m->mask;; i = (i + 1) & m->mask) {
		if (!m->e[i].key)
			return 0;
		if (m->e[i].key == key)
			return m->e[i].val;
	}
}

static void u32map_grow(u32map *m)
{
	uint32_t n = m->e ? (m->mask + 1) * 2 : 64;
	u32map_entry *old = m->e;
	uint32_t old_n = old ? m->mask + 1 : 0;
	m->e = calloc(n, sizeof(*m->e));
	m->mask = n - 1;
	m->used = 0;
	for (uint32_t i = 0; i < old_n; i++)
		if (old[i].key)
			u32map_put(m, old[i].key, old[i].val);
	free(old);
}

void u32map_put(u32map *m, uint32_t key, uintptr_t val)
{
	if (!m->e || (m->used + 1) * 4 > (m->mask + 1) * 3)
		u32map_grow(m);
	for (uint32_t i = u32_hash(key) & m->mask;; i = (i + 1) & m->mask) {
		if (!m->e[i].key) {
			m->e[i].key = key;
			m->e[i].val = val;
			m->used++;
			return;
		}
		if (m->e[i].key == key) {
			m->e[i].val = val;
			return;
		}
	}
}

/* backward-shift deletion keeps the probe chains intact */
void u32map_del(u32map *m, uint32_t key)
{
	if (!m->e)
		return;
	uint32_t i = u32_hash(key) & m->mask;
	for (;; i = (i + 1) & m->mask) {
		if (!m->e[i].key)
			return;
		if (m->e[i].key == key)
			break;
	}
	m->used--;
	m->e[i].key = 0;
	for (uint32_t j = i;;) {
		j = (j + 1) & m->mask;
		if (!m->e[j].key)
			return;
		uint32_t home = u32_hash(m->e[j].key) & m->mask;
		/* e[j] stays when its home lies cyclically in (i, j] */
		if (i <= j ? (i < home && home <= j) : (i < home || home <= j))
			continue;
		m->e[i] = m->e[j];
		m->e[j].key = 0;
		i = j;
	}
}

/* ---- diagnostics ------------------------------------------------------------ */

static strmap warned;

void objc_warn_once(const char *key, const char *fmt, ...)
{
	if (strmap_get(&warned, key))
		return;
	strmap_put(&warned, strdup(key), 1);
	char msg[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	tlog("objc: %s", msg);
}

void objc_fatal(const char *fmt, ...)
{
	char msg[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	tlog("!! %s", msg);
	import_report();
	sceKernelExitProcess(1);
	for (;;)
		;
}

/* ---- selectors -------------------------------------------------------------- */

static strmap sels;   /* name -> canonical SEL */

SEL sel_get(const char *name)
{
	SEL s = (SEL)strmap_get(&sels, name);
	if (!s) {
		char *copy = strdup(name);
		s = (SEL)(uintptr_t)copy;
		strmap_put(&sels, copy, s);
	}
	return s;
}

SEL objc_canon_sel(SEL sel)
{
	if (!sel)
		return 0;
	const char *name = (const char *)(uintptr_t)sel;
	SEL c = (SEL)strmap_get(&sels, name);
	if (!c) {
		strmap_put(&sels, name, sel);   /* the image's string becomes the canonical one */
		c = sel;
	}
	return c;
}

static u32map stret_sizes;   /* canonical SEL -> smallest struct result size known */

void objc_record_stret(SEL sel, int size)
{
	if (size <= 0)
		return;
	uint32_t old = (uint32_t)u32map_get(&stret_sizes, sel);
	if (!old || (uint32_t)size < old)
		u32map_put(&stret_sizes, sel, (uintptr_t)size);
}

void objc_stret_nil(void *out, SEL sel)
{
	uint32_t n = (uint32_t)u32map_get(&stret_sizes, objc_canon_sel(sel));
	if (n)
		memset(out, 0, n);
	else
		objc_warn_once(sel_name(sel), "cannot zero the result of nil/unknown stret message %s (size unknown)", sel_name(sel));
}

/* ---- classes ----------------------------------------------------------------- */

static strmap classes;          /* name -> cls_info (classes only) */
static cls_info **all_infos;    /* every class and metaclass, for cache flushes */
static int ninfos, cap_infos;
cls_info objc_empty_info;
static uint32_t empty_vtable[16];
Class objc_const_string_class;

/* the shared empty cache: mask 0, e[0] free, e[1] the sentinel back to e[0] */
static uint32_t empty_cache_words[6] = { 0, 0, 0, 0, 1, 0 };
#define EMPTY_CACHE ((method_cache *)empty_cache_words)

cls_info *objc_info(Class c)
{
	if (!c || (c & 3))
		return NULL;
	cls_info *ci = (cls_info *)(uintptr_t)((const uint32_t *)(uintptr_t)c)[2];
	if (!ci || ((uintptr_t)ci & 3) || ci->magic != CLS_MAGIC)
		return NULL;
	return ci;
}

cls_info *objc_info_by_name(const char *name) { return (cls_info *)strmap_get(&classes, name); }

Class objc_class(const char *name)
{
	cls_info *ci = objc_info_by_name(name);
	return ci ? ci->addr : 0;
}

const char *class_name(Class c)
{
	cls_info *ci = objc_info(c);
	return ci ? ci->name : "?";
}

const char *object_class_name(id obj)
{
	if (!obj)
		return "nil";
	cls_info *ci = objc_info(object_class(obj));
	return ci ? ci->name : "?";
}

Class class_super(Class c)
{
	cls_info *ci = objc_info(c);
	return ci && ci->super ? ci->super->addr : 0;
}

Class class_meta(Class c)
{
	cls_info *ci = objc_info(c);
	return ci && ci->meta ? ci->meta->addr : 0;
}

int class_is_meta(Class c)
{
	cls_info *ci = objc_info(c);
	return ci && ci->is_meta;
}

int class_is_subclass(Class c, Class of)
{
	for (cls_info *ci = objc_info(c); ci; ci = ci->super)
		if (ci->addr == of)
			return 1;
	return 0;
}

int objc_is_kind(id obj, Class c) { return obj && c && class_is_subclass(object_class(obj), c); }

static cls_info *new_info(Class addr, const char *name, int is_meta)
{
	cls_info *ci = calloc(1, sizeof(*ci));
	ci->cache = EMPTY_CACHE;
	ci->magic = CLS_MAGIC;
	ci->addr = addr;
	ci->name = name;
	ci->is_meta = (uint8_t)is_meta;
	ci->size = 4;
	ci->instance_start = 4;
	ci->str_kind = -1;
	ci->cls = ci;
	if (ninfos == cap_infos) {
		cap_infos = cap_infos ? cap_infos * 2 : 512;
		all_infos = realloc(all_infos, cap_infos * sizeof(*all_infos));
	}
	all_infos[ninfos++] = ci;
	((uint32_t *)(uintptr_t)addr)[2] = (uint32_t)(uintptr_t)ci;   /* class_t.cache -> cls_info */
	return ci;
}

cls_info *objc_register_class(Class cls, Class meta, const char *name, cls_info *super, int native)
{
	cls_info *ci = new_info(cls, name, 0), *mi = new_info(meta, name, 1);
	ci->meta = mi;
	mi->cls = ci;
	ci->super = super;
	mi->super = super ? super->meta : ci;
	ci->native = mi->native = (uint8_t)native;
	mi->size = mi->instance_start = 20;
	strmap_put(&classes, name, (uintptr_t)ci);
	return ci;
}

/* HLE class: class_t, metaclass and both class_ro_t in host memory, laid
 * out like the compiler's (web rt.defineClass). Instances are isa-only. */
static cls_info *define_hle_class(const char *name, cls_info *sup)
{
	uint32_t *cls = calloc(1, 20), *meta = calloc(1, 20), *ro = calloc(1, 40), *mro = calloc(1, 40);
	uint32_t size = sup ? sup->size : 4;
	cls_info *root = sup;
	while (root && root->super)
		root = root->super;
	cls[0] = (uint32_t)(uintptr_t)meta;
	cls[1] = sup ? sup->addr : 0;
	cls[3] = (uint32_t)(uintptr_t)empty_vtable;
	cls[4] = (uint32_t)(uintptr_t)ro;
	meta[0] = root ? root->meta->addr : (uint32_t)(uintptr_t)meta;
	meta[1] = sup ? sup->meta->addr : (uint32_t)(uintptr_t)cls;
	meta[3] = (uint32_t)(uintptr_t)empty_vtable;
	meta[4] = (uint32_t)(uintptr_t)mro;
	ro[0] = sup ? 0 : 2;   /* RO_ROOT */
	ro[1] = size;
	ro[2] = size;
	ro[4] = (uint32_t)(uintptr_t)name;
	mro[0] = sup ? 1 : 3;  /* RO_META (| RO_ROOT) */
	mro[1] = 20;
	mro[2] = 20;
	mro[4] = (uint32_t)(uintptr_t)name;
	cls_info *ci = objc_register_class((Class)(uintptr_t)cls, (Class)(uintptr_t)meta, name, sup, 0);
	ci->size = ci->instance_start = size;
	ci->ro = (uintptr_t)ro;
	ci->meta->ro = (uintptr_t)mro;
	return ci;
}

Class objc_define_class(const char *name, const char *super)
{
	cls_info *sup = super ? objc_info_by_name(super) : NULL;
	if (super && !sup)
		objc_fatal("objc_define_class %s: unknown superclass %s", name, super);
	if (objc_info_by_name(name))
		objc_fatal("objc_define_class: class %s is already defined", name);
	return define_hle_class(strdup(name), sup)->addr;
}

/* ---- protocols --------------------------------------------------------------- */

static strmap protos_by_name;   /* name -> protocol_t */
static u32map proto_names;      /* protocol_t -> name */

void objc_register_protocol(uintptr_t proto, const char *name)
{
	if (!strmap_get(&protos_by_name, name))
		strmap_put(&protos_by_name, name, proto);
	u32map_put(&proto_names, (uint32_t)proto, (uintptr_t)name);
}

uintptr_t objc_protocol(const char *name)
{
	uintptr_t p = strmap_get(&protos_by_name, name);
	if (p)
		return p;
	uint32_t *pt = calloc(1, 44);
	pt[0] = objc_class("Protocol");
	pt[1] = (uint32_t)(uintptr_t)strdup(name);
	pt[8] = 44;
	objc_register_protocol((uintptr_t)pt, (const char *)(uintptr_t)pt[1]);
	return (uintptr_t)pt;
}

const char *objc_protocol_name(uintptr_t proto)
{
	const char *n = (const char *)u32map_get(&proto_names, (uint32_t)proto);
	if (n)
		return n;
	return proto ? (const char *)(uintptr_t)((const uint32_t *)proto)[1] : NULL;
}

void objc_add_protocol_name(cls_info *ci, const char *name)
{
	ci->protocols = realloc(ci->protocols, (ci->nprotocols + 1) * sizeof(*ci->protocols));
	ci->protocols[ci->nprotocols++] = name;
}

/* protocol_t: isa, name, protocols (protocol_list_t: count, protocol_t *[]) ... */
static int protocol_inherits(const char *name, const char *target, int depth)
{
	if (strcmp(name, target) == 0)
		return 1;
	if (depth > 32)
		return 0;
	const uint32_t *pt = (const uint32_t *)strmap_get(&protos_by_name, name);
	if (!pt || !pt[2])
		return 0;
	const uint32_t *list = (const uint32_t *)(uintptr_t)pt[2];
	for (uint32_t i = 0; i < list[0]; i++) {
		const char *n = objc_protocol_name(list[1 + i]);
		if (n && protocol_inherits(n, target, depth + 1))
			return 1;
	}
	return 0;
}

int class_conforms(Class c, const char *protocol)
{
	cls_info *ci = objc_info(c);
	if (ci && ci->is_meta)
		ci = ci->cls;
	for (; ci; ci = ci->super)
		for (int i = 0; i < ci->nprotocols; i++)
			if (protocol_inherits(ci->protocols[i], protocol, 0))
				return 1;
	return 0;
}

/* ---- method tables ------------------------------------------------------------- */

static method_rec *mt_slot(cls_info *ci, SEL sel)
{
	if (!ci->methods)
		return NULL;
	for (uint32_t i = u32_hash(sel) & ci->mmask;; i = (i + 1) & ci->mmask) {
		if (!ci->methods[i].sel || ci->methods[i].sel == sel)
			return &ci->methods[i];
	}
}

static void mt_grow(cls_info *ci)
{
	uint32_t n = ci->methods ? (ci->mmask + 1) * 2 : 16;
	method_rec *old = ci->methods;
	uint32_t old_n = old ? ci->mmask + 1 : 0;
	ci->methods = calloc(n, sizeof(*ci->methods));
	ci->mmask = n - 1;
	for (uint32_t i = 0; i < old_n; i++)
		if (old[i].sel)
			*mt_slot(ci, old[i].sel) = old[i];
	free(old);
}

static int caches_used;

void objc_add_method(cls_info *ci, SEL sel, uintptr_t imp, const char *types, int prio, int hle, uintptr_t list,
                     int stret_size)
{
	method_rec *cur = mt_slot(ci, sel);
	if (cur && cur->sel) {
		if (cur->prio == PRIO_HLE && prio != PRIO_HLE)
			return;                                      /* HLE definitions beat native IMPs */
		if (prio == PRIO_BASE && cur->list == list)
			return;                                      /* within one list the first entry wins */
	} else {
		if (!ci->methods || (ci->mused + 1) * 4 > (ci->mmask + 1) * 3)
			mt_grow(ci);
		cur = mt_slot(ci, sel);
		ci->mused++;
	}
	cur->sel = sel;
	cur->imp = imp;
	cur->types = types;
	cur->prio = (uint8_t)prio;
	cur->hle = (uint8_t)hle;
	cur->list = list;
	cur->stret_size = (uint16_t)stret_size;
	if (stret_size)
		objc_record_stret(sel, stret_size);
	if (caches_used)
		objc_flush_caches();
}

method_rec *objc_find_method(cls_info *ci, SEL sel)
{
	for (; ci; ci = ci->super) {
		method_rec *m = mt_slot(ci, sel);
		if (m && m->sel)
			return m;
	}
	return NULL;
}

void objc_flush_caches(void)
{
	for (int i = 0; i < ninfos; i++) {
		cls_info *ci = all_infos[i];
		if (ci->cache != EMPTY_CACHE)
			ci->cache = EMPTY_CACHE;   /* not freed: another thread may be probing it */
		ci->cxx_known = 0;
		ci->str_kind = -1;
	}
	caches_used = 0;
}

/* ---- caches --------------------------------------------------------------------- */

static method_cache *cache_new(uint32_t n)
{
	method_cache *c = calloc(1, sizeof(*c) + (n + 1) * sizeof(cache_entry));
	c->mask = n - 1;
	c->e[n].sel = 1;
	c->e[n].imp = (uintptr_t)&c->e[0];
	return c;
}

static uintptr_t cache_get(const cls_info *ci, SEL sel)
{
	const method_cache *c = ci->cache;
	for (uint32_t i = (sel >> 2) & c->mask;; i = (i + 1) & c->mask) {
		if (c->e[i].sel == sel)
			return c->e[i].imp;
		if (!c->e[i].sel)
			return 0;
	}
}

static void cache_insert(method_cache *c, SEL sel, uintptr_t imp)
{
	for (uint32_t i = (sel >> 2) & c->mask;; i = (i + 1) & c->mask) {
		if (c->e[i].sel == sel) {
			c->e[i].imp = imp;
			return;
		}
		if (!c->e[i].sel) {
			/* objc_msgSend on another thread may probe this entry right now:
			 * the IMP must be there before the selector shows */
			c->e[i].imp = imp;
			__sync_synchronize();
			c->e[i].sel = sel;
			c->used++;
			return;
		}
	}
}

static void cache_put(cls_info *ci, SEL sel, uintptr_t imp)
{
	method_cache *c = ci->cache;
	if (c == EMPTY_CACHE || (c->used + 1) * 4 > (c->mask + 1) * 3) {
		method_cache *n = cache_new(c == EMPTY_CACHE ? 8 : (c->mask + 1) * 2);
		if (c != EMPTY_CACHE) {
			for (uint32_t i = 0; i <= c->mask; i++)
				if (c->e[i].sel)
					cache_insert(n, c->e[i].sel, c->e[i].imp);
			/* not freed: objc_msgSend on another thread may still be probing it */
		}
		__sync_synchronize();
		ci->cache = c = n;
	}
	cache_insert(c, sel, imp);
	caches_used = 1;
}

/* ---- lookup ---------------------------------------------------------------------- */

static SEL sel_initialize, sel_dealloc, sel_retain, sel_release, sel_autorelease, sel_cxx_construct, sel_cxx_destruct;
static uintptr_t root_retain_imp, root_release_imp, root_autorelease_imp, root_initialize_imp;

/* +initialize, superclass first, sent like any message: a class without its
 * own runs the inherited one again (Apple semantics); the root's is a no-op. */
static void initialize(cls_info *ci)
{
	if (ci->init_state)
		return;
	if (ci->super)
		initialize(ci->super);
	if (ci->init_state)
		return;
	ci->init_state = 1;
	method_rec *m = objc_find_method(ci->meta, sel_initialize);
	if (m && m->imp != root_initialize_imp)
		GUEST_CALL(m->imp, ci->addr, sel_initialize);
	ci->init_state = 2;
}

static uintptr_t lookup_imp(cls_info *ci, SEL sel, int stret)
{
	uintptr_t imp = cache_get(ci, sel);
	if (imp)
		return imp;
	cls_info *base = ci->is_meta ? ci->cls : ci;
	if (!base->init_state)
		initialize(base);
	method_rec *m = objc_find_method(ci, objc_canon_sel(sel));
	imp = m ? m->imp : stret ? (uintptr_t)objc_unknown_stret_imp : (uintptr_t)objc_unknown_imp;
	cache_put(ci, sel, imp);
	return imp;
}

static cls_info *info_of_object(id obj, SEL sel, uint32_t lr)
{
	cls_info *ci = objc_info(object_class(obj));
	if (!ci) {
		char where[96];
		objc_fatal("message %s sent to an invalid object 0x%08x (isa 0x%08x) from %s", sel_name(sel), (unsigned)obj,
		           (unsigned)object_class(obj), macho_describe(lr, where, sizeof(where)));
	}
	return ci;
}

static uintptr_t msg_lookup(uint32_t *saved, int kind, Class cls)
{
	char where[96];
	if (kind == 2) {
		const uint32_t *sup = (const uint32_t *)(uintptr_t)saved[0];
		SEL sel = saved[1];
		saved[0] = sup[0];   /* the IMP gets the receiver */
		cls_info *cur = objc_info(sup[1]);
		if (!cur)
			objc_fatal("objc_msgSendSuper2: bad class 0x%08x (selector %s) from %s", (unsigned)sup[1], sel_name(sel),
			           macho_describe(saved[5], where, sizeof(where)));
		if (!cur->super)
			objc_fatal("objc_msgSendSuper2: %s sent to the superclass of root class %s", sel_name(sel), cur->name);
		return lookup_imp(cur->super, sel, 0);
	}
	id self = kind == 1 ? saved[1] : saved[0];
	SEL sel = kind == 1 ? saved[2] : saved[1];
	cls_info *ci = objc_info(cls);
	if (!ci)
		objc_fatal("%s: %s sent to an invalid object 0x%08x (isa 0x%08x) from %s", kind ? "objc_msgSend_stret" : "objc_msgSend",
		           sel_name(sel), (unsigned)self, (unsigned)cls, macho_describe(saved[5], where, sizeof(where)));
	return lookup_imp(ci, sel, kind == 1);
}

/* a cache miss from objc_msgSend (msgsend.S): host code, under the HLE lock */
uintptr_t objc_msg_lookup(uint32_t *saved, int kind, Class cls)
{
	hle_enter();
	uintptr_t imp = msg_lookup(saved, kind, cls);
	hle_leave();
	return imp;
}

static void unrecognized(id self, SEL sel, uint32_t lr)
{
	cls_info *ci = objc_info(object_class(self));
	char key[160], where[96];
	int meta = ci && ci->is_meta;
	snprintf(key, sizeof(key), "%c[%s %s]", meta ? '+' : '-', ci ? ci->name : "?", sel_name(sel));
	objc_warn_once(key, "%s unrecognized (HLE), first from %s", key, macho_describe(lr, where, sizeof(where)));
}

uint64_t objc_unknown_adapter(const uint32_t *w, uint32_t lr)
{
	unrecognized(w[0], w[1], lr);
	return 0;
}

uint64_t objc_unknown_stret_adapter(const uint32_t *w, uint32_t lr)
{
	unrecognized(w[1], w[2], lr);
	objc_stret_nil((void *)(uintptr_t)w[0], w[2]);
	return 0;
}

uintptr_t class_lookup(Class c, SEL sel)
{
	cls_info *ci = objc_info(c);
	if (!ci)
		return 0;
	uintptr_t imp = lookup_imp(ci, sel, 0);
	return imp == (uintptr_t)objc_unknown_imp ? 0 : imp;
}

int objc_responds(id obj, SEL sel)
{
	cls_info *ci = obj ? objc_info(object_class(obj)) : NULL;
	return ci && sel && objc_find_method(ci, objc_canon_sel(sel)) != NULL;
}

const char *class_method_types(Class c, SEL sel)
{
	cls_info *ci = objc_info(c);
	method_rec *m = ci ? objc_find_method(ci, objc_canon_sel(sel)) : NULL;
	return m ? m->types : NULL;
}

/* ivar_list_t: entsize, count, {offset *, name, type, alignment, size} */
int class_ivar_offset(Class c, const char *name)
{
	for (cls_info *ci = objc_info(c); ci; ci = ci->super) {
		if (!ci->ivars)
			continue;
		const uint32_t *l = (const uint32_t *)ci->ivars;
		uint32_t ent = l[0], n = l[1];
		for (uint32_t i = 0; i < n; i++) {
			const uint32_t *e = (const uint32_t *)(ci->ivars + 8 + i * ent);
			if (e[1] && strcmp((const char *)(uintptr_t)e[1], name) == 0)
				return e[0] ? *(const int32_t *)(uintptr_t)e[0] : 0;
		}
	}
	return -1;
}

/* ---- messages from C ---------------------------------------------------------------- */

#define MAX_ARGS 30

static uint64_t call_imp(uintptr_t imp, uint32_t *w, int n)
{
	for (int i = n; i < 4; i++)
		w[i] = 0;
	return guest_call(imp, w, n < 4 ? 4 : n);
}

uint64_t objc_msgv(id self, SEL sel, const uint32_t *args, int n)
{
	if (!self)
		return 0;
	if (n > MAX_ARGS)
		objc_fatal("objc_msgv %s: %d arguments", sel_name(sel), n);
	cls_info *ci = info_of_object(self, sel, (uint32_t)(uintptr_t)__builtin_return_address(0));
	uintptr_t imp = lookup_imp(ci, sel, 0);
	uint32_t w[MAX_ARGS + 4];
	w[0] = self;
	w[1] = sel;
	if (n)
		memcpy(w + 2, args, n * 4);
	return call_imp(imp, w, n + 2);
}

void objc_msgv_stret(void *out, int size, id self, SEL sel, const uint32_t *args, int n)
{
	if (!self) {
		memset(out, 0, size);
		return;
	}
	if (n > MAX_ARGS)
		objc_fatal("objc_msgv_stret %s: %d arguments", sel_name(sel), n);
	cls_info *ci = info_of_object(self, sel, (uint32_t)(uintptr_t)__builtin_return_address(0));
	uintptr_t imp = lookup_imp(ci, sel, 1);
	uint32_t w[MAX_ARGS + 4];
	w[0] = (uint32_t)(uintptr_t)out;
	w[1] = self;
	w[2] = sel;
	if (n)
		memcpy(w + 3, args, n * 4);
	call_imp(imp, w, n + 3);
}

uint64_t objc_msgv_super(Class cur, id self, SEL sel, const uint32_t *args, int n)
{
	if (!self)
		return 0;
	if (n > MAX_ARGS)
		objc_fatal("objc_msgv_super %s: %d arguments", sel_name(sel), n);
	cls_info *ci = objc_info(cur);
	if (!ci || !ci->super) {
		objc_warn_once(sel_name(sel), "[super %s] from %s: no superclass", sel_name(sel), ci ? ci->name : "?");
		return 0;
	}
	uintptr_t imp = lookup_imp(ci->super, sel, 0);
	uint32_t w[MAX_ARGS + 4];
	w[0] = self;
	w[1] = sel;
	if (n)
		memcpy(w + 2, args, n * 4);
	return call_imp(imp, w, n + 2);
}

/* ---- objects ------------------------------------------------------------------------- */

static u32map side_states;   /* objects without a header (literals, statics) -> state */

obj_header *objc_header(id obj)
{
	if (!obj || (obj & 7) || obj < 0x10000)
		return NULL;
	if (obj >= g_image.text_start && obj < g_image.data_end)
		return NULL;
	obj_header *h = OBJ_HEADER(obj);
	return h->magic == (OBJ_MAGIC ^ obj) ? h : NULL;
}

static void compute_cxx(cls_info *ci)
{
	int depth = 0;
	for (cls_info *c = ci; c; c = c->super)
		depth++;
	free(ci->cxx_ctors);
	free(ci->cxx_dtors);
	ci->cxx_ctors = malloc(depth * sizeof(uintptr_t));
	ci->cxx_dtors = malloc(depth * sizeof(uintptr_t));
	ci->nctors = ci->ndtors = 0;
	for (cls_info *c = ci; c; c = c->super) {
		method_rec *k = mt_slot(c, sel_cxx_construct), *d = mt_slot(c, sel_cxx_destruct);
		if (k && k->sel && !k->hle) {
			memmove(ci->cxx_ctors + 1, ci->cxx_ctors, ci->nctors * sizeof(uintptr_t));
			ci->cxx_ctors[0] = k->imp;   /* base class first */
			ci->nctors++;
		}
		if (d && d->sel && !d->hle)
			ci->cxx_dtors[ci->ndtors++] = d->imp;
	}
	ci->cxx_known = 1;
}

id objc_alloc_bytes(Class c, uint32_t size)
{
	cls_info *ci = objc_info(c);
	if (!ci || ci->is_meta)
		objc_fatal("objc_alloc: 0x%08x is not a class", (unsigned)c);
	if (size < 4)
		size = 4;
	obj_header *h = calloc(1, sizeof(obj_header) + size);
	if (!h)
		objc_fatal("objc_alloc: out of memory (%s, %u bytes)", ci->name, (unsigned)size);
	id obj = (id)(uintptr_t)(h + 1);
	h->magic = OBJ_MAGIC ^ obj;
	h->rc = 1;
	*(uint32_t *)(uintptr_t)obj = ci->addr;
	if (!ci->cxx_known)
		compute_cxx(ci);
	for (int i = 0; i < ci->nctors; i++)
		GUEST_CALL(ci->cxx_ctors[i], obj, sel_cxx_construct);
	return obj;
}

id objc_alloc(Class c)
{
	cls_info *ci = objc_info(c);
	return objc_alloc_bytes(c, ci ? ci->size : 4);
}

void objc_dispose(id obj)
{
	if (!obj)
		return;
	cls_info *ci = objc_info(object_class(obj));
	if (ci) {
		if (!ci->cxx_known)
			compute_cxx(ci);
		for (int i = 0; i < ci->ndtors; i++)
			GUEST_CALL(ci->cxx_dtors[i], obj, sel_cxx_destruct);
	}
	obj_header *h = objc_header(obj);
	if (!h) {
		char key[48];
		snprintf(key, sizeof(key), "dispose:%08x", (unsigned)obj);
		objc_warn_once(key, "dealloc of 0x%08x (%s), which is not a heap object", (unsigned)obj, ci ? ci->name : "?");
		return;
	}
	if (h->state && h->state_free)
		h->state_free(h->state);
	*(uint32_t *)(uintptr_t)obj = 0;   /* a message to a freed object fails loudly */
	h->magic = 0;
	free(h);
}

void *objc_state(id obj)
{
	obj_header *h = objc_header(obj);
	if (h)
		return h->state;
	return obj ? (void *)u32map_get(&side_states, obj) : NULL;
}

void objc_set_state(id obj, void *state, void (*fr)(void *))
{
	obj_header *h = objc_header(obj);
	if (h) {
		if (h->state && h->state_free && h->state != state)
			h->state_free(h->state);
		h->state = state;
		h->state_free = fr;
	} else if (obj) {
		u32map_put(&side_states, obj, (uintptr_t)state);   /* immortal: never freed */
	}
}

static void rc_inc(id obj)
{
	obj_header *h = objc_header(obj);
	if (h && h->rc > 0)
		h->rc++;
}

/* 1 when the count reached 0: the caller sends -dealloc */
static int rc_dec(id obj)
{
	obj_header *h = objc_header(obj);
	if (!h || h->rc <= 0)
		return 0;
	if (h->rc > 1) {
		h->rc--;
		return 0;
	}
	h->rc = 0;   /* deallocating: later retain/release are no-ops */
	return 1;
}

uint32_t objc_retain_count(id obj)
{
	obj_header *h = objc_header(obj);
	return h && h->rc >= 0 ? (uint32_t)h->rc : 0xffffffffu;
}

void objc_make_immortal(id obj)
{
	obj_header *h = objc_header(obj);
	if (h)
		h->rc = -1;
}

id objc_retain(id obj)
{
	if (!obj)
		return 0;
	uintptr_t imp = lookup_imp(info_of_object(obj, sel_retain, 0), sel_retain, 0);
	if (imp == root_retain_imp) {
		rc_inc(obj);
		return obj;
	}
	return (id)GUEST_CALL(imp, obj, sel_retain);
}

void objc_release(id obj)
{
	if (!obj)
		return;
	uintptr_t imp = lookup_imp(info_of_object(obj, sel_release, 0), sel_release, 0);
	if (imp == root_release_imp) {
		if (rc_dec(obj))
			MSG(obj, sel_dealloc);
		return;
	}
	GUEST_CALL(imp, obj, sel_release);
}

/* ---- autorelease pools ------------------------------------------------------------------- */

/* One autorelease pool stack per thread. All pool operations run under the HLE lock. */
typedef struct {
	SceUID tid;
	id *objs;
	uint32_t n, cap;
	struct { uint32_t token, start; } *marks;
	uint32_t nmarks, cap_marks;
	int popping;
} pool_state;

#define MAX_POOL_THREADS 16
static pool_state pools[MAX_POOL_THREADS];
static uint32_t pool_serial;

static pool_state *my_pools(void)
{
	SceUID me = sceKernelGetThreadId();
	pool_state *free_slot = NULL;
	for (int i = 0; i < MAX_POOL_THREADS; i++) {
		if (pools[i].tid == me)
			return &pools[i];
		if (!pools[i].tid && !free_slot)
			free_slot = &pools[i];
	}
	if (!free_slot)
		objc_fatal("autorelease pools: more than %d threads", MAX_POOL_THREADS);
	free_slot->tid = me;
	return free_slot;
}

/* The thread ends (sys/threads.c): what is left in its pools is released. */
void objc_thread_end(void)
{
	pool_state *P = my_pools();
	if (P->nmarks)
		objc_pool_pop(P->marks[0].token);
	free(P->objs);
	free(P->marks);
	memset(P, 0, sizeof(*P));
}

static void pool_add(id obj)
{
	pool_state *P = my_pools();
	if (!P->nmarks && !P->popping) {
		char key[64];
		snprintf(key, sizeof(key), "nopool:%s", object_class_name(obj));
		objc_warn_once(key, "0x%08x (%s) autoreleased with no pool in place - just leaking", (unsigned)obj,
		               object_class_name(obj));
		return;
	}
	if (P->n == P->cap) {
		P->cap = P->cap ? P->cap * 2 : 1024;
		P->objs = realloc(P->objs, P->cap * sizeof(*P->objs));
	}
	P->objs[P->n++] = obj;
}

id objc_autorelease(id obj)
{
	if (!obj)
		return 0;
	uintptr_t imp = lookup_imp(info_of_object(obj, sel_autorelease, 0), sel_autorelease, 0);
	if (imp == root_autorelease_imp) {
		pool_add(obj);
		return obj;
	}
	return (id)GUEST_CALL(imp, obj, sel_autorelease);
}

uint32_t objc_pool_push(void)
{
	pool_state *P = my_pools();
	if (P->nmarks == P->cap_marks) {
		P->cap_marks = P->cap_marks ? P->cap_marks * 2 : 32;
		P->marks = realloc(P->marks, P->cap_marks * sizeof(*P->marks));
	}
	P->marks[P->nmarks].token = ++pool_serial;
	P->marks[P->nmarks].start = P->n;
	P->nmarks++;
	return pool_serial;
}

void objc_pool_pop(uint32_t token)
{
	pool_state *P = my_pools();
	int i = (int)P->nmarks - 1;
	while (i >= 0 && P->marks[i].token != token)
		i--;
	if (i < 0) {
		objc_warn_once("pool-pop", "autorelease pool %u popped twice or out of order", (unsigned)token);
		return;
	}
	uint32_t start = P->marks[i].start;
	P->nmarks = (uint32_t)i;
	P->popping++;
	while (P->n > start)
		objc_release(P->objs[--P->n]);
	P->popping--;
}

/* ---- HLE methods of the root classes that need the internals above ----------------------- */

id objc_m_retain(id self, SEL _cmd) { (void)_cmd; rc_inc(self); return self; }
void objc_m_release(id self, SEL _cmd) { (void)_cmd; if (rc_dec(self)) MSG(self, sel_dealloc); }
id objc_m_autorelease(id self, SEL _cmd) { (void)_cmd; pool_add(self); return self; }
unsigned int objc_m_retain_count(id self, SEL _cmd) { (void)_cmd; return objc_retain_count(self); }
void objc_m_dealloc(id self, SEL _cmd) { (void)_cmd; objc_dispose(self); }
void objc_m_pool_add(id self, SEL _cmd, id obj) { (void)self; (void)_cmd; pool_add(obj); }

/* ---- setup ------------------------------------------------------------------------------- */

static uint8_t *method_applied;

static void install_methods(int final)
{
	for (int j = 0; j < hle_method_count; j++) {
		if (method_applied[j])
			continue;
		const hle_method_def *d = &hle_methods[j];
		cls_info *ci = objc_info_by_name(d->cls);
		if (!ci) {
			if (final)
				tlog("objc: HLE method %c[%s %s] waits for a class that no image defines", d->meta ? '+' : '-', d->cls,
				     d->sel);
			continue;
		}
		objc_add_method(d->meta ? ci->meta : ci, sel_get(d->sel), d->imp, d->types, PRIO_HLE, 1, 0, d->stret_size);
		method_applied[j] = 1;
	}
}

void objc_install_pending_methods(void) { install_methods(1); }

/* _OBJC_CLASS_$_X, _OBJC_METACLASS_$_X, _OBJC_EHTYPE_$_X: HLE classes, or an
 * empty NSObject subclass for a class nobody implements (logged once) */
static uintptr_t resolve_class_symbol(const char *name)
{
	static const char *const prefixes[] = { "_OBJC_CLASS_$_", "_OBJC_METACLASS_$_", "_OBJC_EHTYPE_$_" };
	for (int k = 0; k < 3; k++) {
		size_t n = strlen(prefixes[k]);
		if (strncmp(name, prefixes[k], n) != 0)
			continue;
		const char *cname = name + n;
		cls_info *ci = objc_info_by_name(cname);
		if (!ci) {
			ci = objc_info(objc_define_class(cname, "NSObject"));
			ci->stub = ci->meta->stub = 1;
			tlog("objc: stub class %s (empty HLE subclass of NSObject)", cname);
		}
		if (k == 0)
			return ci->addr;
		if (k == 1)
			return ci->meta->addr;
		uint32_t *eh = calloc(1, 12);   /* objc_typeinfo: vtable, name, cls */
		eh[1] = (uint32_t)(uintptr_t)ci->name;
		eh[2] = ci->addr;
		return (uintptr_t)eh;
	}
	return 0;
}

void objc_init(void)
{
	empty_cache_words[5] = (uint32_t)(uintptr_t)&empty_cache_words[2];   /* sentinel -> e[0] */
	objc_empty_info.cache = EMPTY_CACHE;
	objc_empty_info.magic = 0;   /* not a class: the slow path reports it */
	import_register("__objc_empty_cache", (uintptr_t)&objc_empty_info);
	import_register("__objc_empty_vtable", (uintptr_t)empty_vtable);

	sel_initialize = sel_get("initialize");
	sel_dealloc = sel_get("dealloc");
	sel_retain = sel_get("retain");
	sel_release = sel_get("release");
	sel_autorelease = sel_get("autorelease");
	sel_cxx_construct = sel_get(".cxx_construct");
	sel_cxx_destruct = sel_get(".cxx_destruct");

	/* the HLE classes, superclasses first whatever the order of the .def files */
	uint8_t *done = calloc(hle_class_count + 1, 1);
	int left = hle_class_count;
	while (left) {
		int progress = 0;
		for (int i = 0; i < hle_class_count; i++) {
			if (done[i])
				continue;
			const hle_class_def *d = &hle_classes[i];
			cls_info *sup = d->super ? objc_info_by_name(d->super) : NULL;
			if (d->super && !sup)
				continue;
			cls_info *ci = define_hle_class(d->name, sup);
			for (const char *p = d->protocols; p && *p;) {
				const char *e = strchr(p, ',');
				size_t n = e ? (size_t)(e - p) : strlen(p);
				objc_add_protocol_name(ci, strndup(p, n));
				p = e ? e + 1 : p + n;
			}
			done[i] = 1;
			left--;
			progress = 1;
		}
		if (!progress) {
			for (int i = 0; i < hle_class_count; i++)
				if (!done[i])
					tlog("!! objc: HLE class %s: unknown superclass %s", hle_classes[i].name, hle_classes[i].super);
			objc_fatal("objc_init: HLE classes with unknown superclasses");
		}
	}
	free(done);

	method_applied = calloc(hle_method_count + 1, 1);
	install_methods(0);
	objc_root_init();
	objc_blocks_init();

	cls_info *root = objc_info_by_name("NSObject");
	method_rec *m;
	root_retain_imp = (m = objc_find_method(root, sel_retain)) ? m->imp : 0;
	root_release_imp = (m = objc_find_method(root, sel_release)) ? m->imp : 0;
	root_autorelease_imp = (m = objc_find_method(root, sel_autorelease)) ? m->imp : 0;
	root_initialize_imp = (m = objc_find_method(root->meta, sel_initialize)) ? m->imp : 0;
	import_add_resolver(resolve_class_symbol);
	tlog("objc: %d HLE classes, %d HLE methods", hle_class_count, hle_method_count);

	/* the modules' own setup (I lines): constants, shared objects */
	uint32_t pool = objc_pool_push();
	for (int i = 0; i < hle_init_count; i++)
		hle_inits[i]();
	objc_pool_pop(pool);
}
