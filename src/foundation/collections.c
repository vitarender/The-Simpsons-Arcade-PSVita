/*
 * Foundation collection classes (NSArray, NSDictionary, NSSet, NSEnumerator)
 * and fast enumeration.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "objc.h"

#define COLL_NOT_FOUND 0x7fffffffu
#define COLL_DEL 1u                    /* deleted bucket (never an object address) */
#define COLL_RANGE "NSRangeException"
#define COLL_INVALID "NSInvalidArgumentException"

enum { COLL_TAG_ARRAY = 0x41525259, COLL_TAG_DICT = 0x44494354, COLL_TAG_SET = 0x53455420, COLL_TAG_ENUM = 0x454e554d };
enum { COLL_NONE, COLL_ARR, COLL_DICT, COLL_SET, COLL_ENUM };
enum { COLL_ENUM_REVERSE = 2 };        /* NSEnumerationReverse */

/* CFBasicHash.c __CFBasicHashTableSizes / __CFBasicHashTableCapacities */
static const uint32_t COLL_SIZES[] = { 0, 3, 7, 13, 23, 41, 71, 127, 191, 251, 383, 631, 1087, 1723, 2803, 4523, 7351,
	11959, 19447, 31231, 50683, 81919, 132607, 214519, 346607, 561109, 907759, 1468927, 2376191, 3845119, 6221311,
	10066421, 16287743, 26354171, 42641881, 68996069, 111638519, 180634607, 292272623, 472907251 };
static const uint32_t COLL_CAPS[] = { 0, 3, 6, 11, 19, 32, 52, 85, 118, 155, 237, 390, 672, 1065, 1732, 2795, 4543,
	7391, 12019, 19302, 31324, 50629, 81956, 132580, 214215, 346784, 561026, 907847, 1468567, 2376414, 3844982,
	6221390, 10066379, 16287773, 26354132, 42641916, 68996399, 111638327, 180634415, 292272755 };
#define COLL_NSIZES ((int)(sizeof(COLL_SIZES) / sizeof(COLL_SIZES[0])))

/* ---- classes and errors ------------------------------------------------------ */

static Class coll_c_array(void) { return CLS("NSArray"); }
static Class coll_c_marray(void) { return CLS("NSMutableArray"); }
static Class coll_c_dict(void) { return CLS("NSDictionary"); }
static Class coll_c_mdict(void) { return CLS("NSMutableDictionary"); }
static Class coll_c_set(void) { return CLS("NSSet"); }
static Class coll_c_mset(void) { return CLS("NSMutableSet"); }
static Class coll_c_enum(void) { return CLS("NSEnumerator"); }

/* what kind of collection an object is, by class (web K.base) */
static int coll_kind(id o)
{
	if (!o)
		return COLL_NONE;
	Class c = object_class(o);
	if (class_is_subclass(c, coll_c_array()))
		return COLL_ARR;
	if (class_is_subclass(c, coll_c_dict()))
		return COLL_DICT;
	if (class_is_subclass(c, coll_c_set()))
		return COLL_SET;
	if (class_is_subclass(c, coll_c_enum()))
		return COLL_ENUM;
	return COLL_NONE;
}

/* NSException name: reason. This port has no Objective-C exceptions, so
 * raising stops the game with the message (web K.raise throws). */
static void coll_raise(const char *name, const char *fmt, ...) __attribute__((noreturn, format(printf, 2, 3)));
static void coll_raise(const char *name, const char *fmt, ...)
{
	char reason[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(reason, sizeof(reason), fmt, ap);
	va_end(ap);
	objc_fatal("%s: %s", name, reason);
}

/* ---- object lists -------------------------------------------------------------- */

typedef struct { id *a; uint32_t n, cap; } coll_vec;

static void coll_push(coll_vec *v, id o)
{
	if (v->n == v->cap) {
		v->cap = v->cap ? v->cap * 2 : 16;
		v->a = realloc(v->a, v->cap * sizeof(id));
	}
	v->a[v->n++] = o;
}

static void coll_vfree(coll_vec *v)
{
	free(v->a);
	v->a = NULL;
	v->n = v->cap = 0;
}

static void coll_retain_all(const id *a, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++)
		objc_retain(a[i]);
}

static void coll_release_all(const id *a, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++)
		objc_release(a[i]);
}

/* ---- equality and hashing (web K.isEqual / K.hash) ----------------------------------- */

/* strings by value here; anything else answers -isEqual: (numbers by value,
 * collections by contents, other objects by address unless they override it) */
static int coll_equal(id a, id b)
{
	if (a == b)
		return 1;
	if (!a || !b)
		return 0;
	if (nsstr_is(a)) {
		if (!nsstr_is(b))
			return 0;
		uint32_t n1, n2;
		const uint16_t *x = nsstr_chars(a, &n1), *y = nsstr_chars(b, &n2);
		return n1 == n2 && (!n1 || memcmp(x, y, n1 * sizeof(uint16_t)) == 0);
	}
	return (MSG(a, S("isEqual:"), b) & 0xff) != 0;
}

static uint32_t coll_hash(id o)
{
	if (!o)
		return 0;
	if (nsstr_is(o)) {
		uint32_t n;
		const uint16_t *c = nsstr_chars(o, &n);
		return nsstr_hash(c, n);
	}
	return MSG(o, S("hash"));
}

/* ---- arrays: state {a, n, mw} ------------------------------------------------------- */

typedef struct {
	uint32_t tag;            /* COLL_TAG_ARRAY */
	id *a;                   /* retained elements */
	uint32_t n, cap;
	uint32_t *mw;            /* mutation word (fast enumeration of a mutable array) */
} coll_arr;

static void coll_arr_free(void *p)
{
	coll_arr *st = p;
	id *a = st->a;
	uint32_t n = st->n;
	st->a = NULL;
	st->n = 0;
	coll_release_all(a, n);
	free(a);
	free(st->mw);
	free(st);
}

static void coll_arr_room(coll_arr *st, uint32_t n)
{
	if (n <= st->cap)
		return;
	uint32_t cap = st->cap ? st->cap : 4;
	while (cap < n)
		cap *= 2;
	st->a = realloc(st->a, cap * sizeof(id));
	st->cap = cap;
}

/* new state holding `items` (retained) */
static coll_arr *coll_arr_with(const id *items, uint32_t n)
{
	coll_arr *st = calloc(1, sizeof(*st));
	st->tag = COLL_TAG_ARRAY;
	coll_arr_room(st, n);
	for (uint32_t i = 0; i < n; i++)
		st->a[i] = objc_retain(items[i]);
	st->n = n;
	return st;
}

/* the state of an object of an array class, or NULL */
static coll_arr *coll_arr_state(id o)
{
	coll_arr *st = objc_state(o);
	return st && st->tag == COLL_TAG_ARRAY ? st : NULL;
}

/* web arr(): native subclasses and bare alloc'd instances get an empty state */
static coll_arr *coll_arr_of(id self)
{
	coll_arr *st = coll_arr_state(self);
	if (!st) {
		st = coll_arr_with(NULL, 0);
		objc_set_state(self, st, coll_arr_free);
	}
	return st;
}

static id coll_new_array(Class cls, const id *items, uint32_t n)   /* +1 */
{
	id o = objc_alloc(cls);
	objc_set_state(o, coll_arr_with(items, n), coll_arr_free);
	return o;
}

static id coll_init_array(id self, const id *items, uint32_t n)
{
	objc_set_state(self, coll_arr_with(items, n), coll_arr_free);
	return self;
}

static int coll_is_marray(id o) { return objc_is_kind(o, coll_c_marray()); }

/* ---- hash tables (CFBasicHash layout): dictionaries and sets ------------------------- */

typedef struct {
	uint32_t tag;            /* COLL_TAG_DICT or COLL_TAG_SET */
	int wv;                  /* values are kept (dictionary) */
	int idx;                 /* COLL_SIZES / COLL_CAPS index */
	uint32_t n;              /* live entries */
	id *keys;                /* 0 empty, COLL_DEL deleted, otherwise a retained key */
	uint32_t *hs;            /* hash code of each key */
	id *vals;                /* retained values (dictionaries) */
	uint32_t *mw;            /* mutation word (fast enumeration of a mutable table) */
	uint32_t ver;            /* bumped on every mutation */
	id *kl;                  /* key list in bucket order, valid while kl_ok && klv == ver */
	uint32_t kln, klv;
	int kl_ok;
} coll_ht;

static int coll_cap_index(uint32_t n)
{
	if (n == 0)
		return 0;
	int i = 1;
	while (i < COLL_NSIZES - 1 && COLL_CAPS[i] < n)
		i++;
	return i;
}

/* rehash into SIZES[idx] buckets, in bucket order */
static void coll_ht_resize(coll_ht *t, int idx)
{
	uint32_t osize = COLL_SIZES[t->idx], size = COLL_SIZES[idx];
	id *ok = t->keys, *ov = t->vals;
	uint32_t *oh = t->hs;
	t->idx = idx;
	t->keys = size ? calloc(size, sizeof(id)) : NULL;
	t->hs = size ? calloc(size, sizeof(uint32_t)) : NULL;
	t->vals = size && t->wv ? calloc(size, sizeof(id)) : NULL;
	for (uint32_t i = 0; i < osize; i++) {
		id k = ok[i];
		if (k <= COLL_DEL)
			continue;
		uint32_t j = oh[i] % size;
		while (t->keys[j])
			if (++j == size)
				j = 0;
		t->keys[j] = k;
		t->hs[j] = oh[i];
		if (t->wv)
			t->vals[j] = ov[i];
	}
	free(ok);
	free(oh);
	free(ov);
}

static coll_ht *coll_ht_new(int wv, uint32_t capacity)
{
	coll_ht *t = calloc(1, sizeof(*t));
	t->tag = wv ? COLL_TAG_DICT : COLL_TAG_SET;
	t->wv = wv;
	if (capacity > 0)
		coll_ht_resize(t, coll_cap_index(capacity));
	return t;
}

static void coll_ht_free(void *p)
{
	coll_ht *t = p;
	uint32_t size = COLL_SIZES[t->idx];
	id *keys = t->keys, *vals = t->vals;
	t->keys = t->vals = NULL;
	t->idx = 0;
	t->n = 0;
	for (uint32_t i = 0; i < size; i++) {
		if (keys[i] <= COLL_DEL)
			continue;
		objc_release(keys[i]);
		if (vals)
			objc_release(vals[i]);
	}
	free(keys);
	free(vals);
	free(t->hs);
	free(t->mw);
	free(t->kl);
	free(t);
}

/* bucket of a key, or -1; equality is [stored isEqual: key] */
static int coll_ht_find(const coll_ht *t, id key, uint32_t h)
{
	uint32_t size = COLL_SIZES[t->idx];
	if (!size)
		return -1;
	uint32_t i = h % size;
	for (uint32_t c = 0; c < size; c++) {
		id k = t->keys[i];
		if (!k)
			return -1;
		if (k != COLL_DEL && (k == key || (t->hs[i] == h && coll_equal(k, key))))
			return (int)i;
		if (++i == size)
			i = 0;
	}
	return -1;
}

/* the key must not be present */
static void coll_ht_insert(coll_ht *t, id key, uint32_t h, id val)
{
	if (COLL_CAPS[t->idx] < t->n + 1)
		coll_ht_resize(t, coll_cap_index(t->n + 1));
	uint32_t size = COLL_SIZES[t->idx], i = h % size;
	while (t->keys[i] != 0 && t->keys[i] != COLL_DEL)
		if (++i == size)
			i = 0;
	t->keys[i] = key;
	t->hs[i] = h;
	if (t->wv)
		t->vals[i] = val;
	t->n++;
}

static void coll_ht_remove_at(coll_ht *t, uint32_t i)
{
	uint32_t size = COLL_SIZES[t->idx];
	t->keys[i] = COLL_DEL;
	if (t->wv)
		t->vals[i] = 0;
	t->n--;
	if (t->idx > 2 && t->n < COLL_CAPS[t->idx - 2]) {
		coll_ht_resize(t, coll_cap_index(t->n));
		return;
	}
	/* a deleted run that ends at an empty bucket can become empty again */
	if (t->keys[(i + 1) % size] == 0) {
		uint32_t j = i;
		while (t->keys[j] == COLL_DEL) {
			t->keys[j] = 0;
			j = j == 0 ? size - 1 : j - 1;
		}
	}
}

static void coll_ht_clear(coll_ht *t)
{
	free(t->keys);
	free(t->hs);
	free(t->vals);
	t->keys = t->vals = NULL;
	t->hs = NULL;
	t->idx = 0;
	t->n = 0;
}

/* live keys (and values) in bucket order */
static void coll_ht_collect(const coll_ht *t, coll_vec *keys, coll_vec *vals)
{
	uint32_t size = COLL_SIZES[t->idx];
	for (uint32_t i = 0; i < size; i++) {
		if (t->keys[i] <= COLL_DEL)
			continue;
		if (keys)
			coll_push(keys, t->keys[i]);
		if (vals)
			coll_push(vals, t->wv ? t->vals[i] : 0);
	}
}

/* the key list, kept until the next mutation (fast enumeration asks for it
 * once per batch of 16) */
static const id *coll_ht_keylist(coll_ht *t, uint32_t *n)
{
	if (!t->kl_ok || t->klv != t->ver) {
		coll_vec v = { 0 };
		coll_ht_collect(t, &v, NULL);
		free(t->kl);
		t->kl = v.a;
		t->kln = v.n;
		t->klv = t->ver;
		t->kl_ok = 1;
	}
	*n = t->kln;
	return t->kl;
}

/* the table of an object of a dictionary or set class, or NULL */
static coll_ht *coll_ht_state(id o)
{
	coll_ht *t = objc_state(o);
	return t && (t->tag == COLL_TAG_DICT || t->tag == COLL_TAG_SET) ? t : NULL;
}

/* the table of any object that is a dictionary or a set */
static coll_ht *coll_ht_peek(id o)
{
	int k = coll_kind(o);
	return k == COLL_DICT || k == COLL_SET ? coll_ht_state(o) : NULL;
}

/* web dict() / set(): a state of the right kind, made when missing */
static coll_ht *coll_dict_of(id self)
{
	coll_ht *t = coll_ht_state(self);
	if (!t || !t->wv) {
		t = coll_ht_new(1, 0);
		objc_set_state(self, t, coll_ht_free);
	}
	return t;
}

static coll_ht *coll_set_of(id self)
{
	coll_ht *t = coll_ht_state(self);
	if (!t || t->wv) {
		t = coll_ht_new(0, 0);
		objc_set_state(self, t, coll_ht_free);
	}
	return t;
}

/* every mutation goes through a bump before it happens */
static void coll_ht_bump(coll_ht *t)
{
	t->ver++;
	if (t->mw)
		(*t->mw)++;
}

/* copy of a dictionary key (+1): NSCopying; immutable strings, numbers,
 * dates and NSNull are retained (constant strings are immortal) */
static id coll_copy_key(id k)
{
	if (nsstr_is(k)) {
		if (objc_is_kind(k, CLS("NSMutableString"))) {
			uint32_t n;
			const uint16_t *c = nsstr_chars(k, &n);
			return nsstr_new_u16(c, n, 0);
		}
		return objc_retain(k);
	}
	if (objc_is_kind(k, CLS("NSNumber")) || objc_is_kind(k, CLS("NSDate")) || objc_is_kind(k, CLS("NSNull")))
		return objc_retain(k);
	if (objc_responds(k, S("copyWithZone:")))
		return MSG(k, S("copyWithZone:"), 0);
	char key[96];
	snprintf(key, sizeof(key), "fcopykey:%s", object_class_name(k));
	objc_warn_once(key, "foundation: dictionary key of class %s does not implement NSCopying; retained instead",
	               object_class_name(k));
	return objc_retain(k);
}

/* set a key/value in a dictionary table (retaining both) */
static void coll_dict_put(coll_ht *t, id k, id v)
{
	uint32_t h = coll_hash(k);
	int i = coll_ht_find(t, k, h);
	if (i >= 0) {
		objc_retain(v);
		id old = t->vals[i];
		t->vals[i] = v;
		objc_release(old);
		return;
	}
	id key = coll_copy_key(k);
	coll_ht_insert(t, key, h, objc_retain(v));
}

static int coll_set_put(coll_ht *t, id o)
{
	uint32_t h = coll_hash(o);
	if (coll_ht_find(t, o, h) >= 0)
		return 0;
	coll_ht_insert(t, objc_retain(o), h, 0);
	return 1;
}

static int coll_dict_remove(coll_ht *t, id k)
{
	int i = coll_ht_find(t, k, coll_hash(k));
	if (i < 0)
		return 0;
	id key = t->keys[i], val = t->vals[i];
	coll_ht_remove_at(t, (uint32_t)i);
	objc_release(key);
	objc_release(val);
	return 1;
}

static void coll_set_remove(coll_ht *t, id x)
{
	int i = coll_ht_find(t, x, coll_hash(x));
	if (i < 0)
		return;
	id k = t->keys[i];
	coll_ht_remove_at(t, (uint32_t)i);
	objc_release(k);
}

static void coll_clear_table(coll_ht *t)
{
	coll_vec keys = { 0 }, vals = { 0 };
	coll_ht_collect(t, &keys, t->wv ? &vals : NULL);
	coll_ht_clear(t);
	coll_release_all(keys.a, keys.n);
	coll_release_all(vals.a, vals.n);
	coll_vfree(&keys);
	coll_vfree(&vals);
}

static int coll_in_set(const coll_ht *t, id x) { return t && coll_ht_find(t, x, coll_hash(x)) >= 0; }

static coll_ht *coll_dict_with(const id *keys, const id *vals, uint32_t n, uint32_t cap)
{
	coll_ht *t = coll_ht_new(1, cap);
	for (uint32_t i = 0; i < n; i++)
		coll_dict_put(t, keys[i], vals[i]);
	return t;
}

static coll_ht *coll_set_with(const id *items, uint32_t n, uint32_t cap)
{
	coll_ht *t = coll_ht_new(0, cap);
	for (uint32_t i = 0; i < n; i++)
		coll_set_put(t, items[i]);
	return t;
}

static id coll_new_dict(Class cls, const id *keys, const id *vals, uint32_t n, uint32_t cap)   /* +1 */
{
	id o = objc_alloc(cls);
	objc_set_state(o, coll_dict_with(keys, vals, n, cap), coll_ht_free);
	return o;
}

static id coll_init_dict(id self, const id *keys, const id *vals, uint32_t n, uint32_t cap)
{
	objc_set_state(self, coll_dict_with(keys, vals, n, cap), coll_ht_free);
	return self;
}

static id coll_new_set(Class cls, const id *items, uint32_t n, uint32_t cap)   /* +1 */
{
	id o = objc_alloc(cls);
	objc_set_state(o, coll_set_with(items, n, cap), coll_ht_free);
	return o;
}

static id coll_init_set(id self, const id *items, uint32_t n, uint32_t cap)
{
	objc_set_state(self, coll_set_with(items, n, cap), coll_ht_free);
	return self;
}

/* ---- enumerators: state {items, n, i, owner} (a snapshot; the collection is retained) ---- */

typedef struct {
	uint32_t tag;            /* COLL_TAG_ENUM */
	id *items;
	uint32_t n, i;
	id owner;
} coll_en;

static void coll_en_free(void *p)
{
	coll_en *e = p;
	id o = e->owner;
	e->owner = 0;
	objc_release(o);
	free(e->items);
	free(e);
}

static coll_en *coll_en_state(id o)
{
	coll_en *e = objc_state(o);
	return e && e->tag == COLL_TAG_ENUM ? e : NULL;
}

/* autoreleased enumerator over `items` (taken over) */
static id coll_new_enum(id owner, coll_vec *items)
{
	coll_en *e = calloc(1, sizeof(*e));
	e->tag = COLL_TAG_ENUM;
	e->items = items->a;
	e->n = items->n;
	e->owner = objc_retain(owner);
	items->a = NULL;
	items->n = items->cap = 0;
	id o = objc_alloc(coll_c_enum());
	objc_set_state(o, e, coll_en_free);
	return objc_autorelease(o);
}

/* ---- shared readers (web K.I.count / items / entries / dictGet) ------------------------- */

static uint32_t coll_count(id o)
{
	switch (coll_kind(o)) {
	case COLL_ARR: {
		coll_arr *st = coll_arr_state(o);
		return st ? st->n : 0;
	}
	case COLL_DICT:
	case COLL_SET: {
		coll_ht *t = coll_ht_state(o);
		return t ? t->n : 0;
	}
	case COLL_ENUM: {
		coll_en *e = coll_en_state(o);
		return e ? e->n - e->i : 0;
	}
	}
	return 0;
}

/* elements of an array, members of a set, keys of a dictionary, what an
 * enumerator has left; nothing for other objects */
static void coll_items(id o, coll_vec *out)
{
	switch (coll_kind(o)) {
	case COLL_ARR: {
		coll_arr *st = coll_arr_state(o);
		for (uint32_t i = 0; st && i < st->n; i++)
			coll_push(out, st->a[i]);
		break;
	}
	case COLL_DICT:
	case COLL_SET: {
		coll_ht *t = coll_ht_state(o);
		if (t)
			coll_ht_collect(t, out, NULL);
		break;
	}
	case COLL_ENUM: {
		coll_en *e = coll_en_state(o);
		for (uint32_t i = e ? e->i : 0; e && i < e->n; i++)
			coll_push(out, e->items[i]);
		break;
	}
	}
}

static void coll_entries(id o, coll_vec *keys, coll_vec *vals)
{
	coll_ht *t = coll_kind(o) == COLL_DICT ? coll_ht_state(o) : NULL;
	if (t && t->wv)
		coll_ht_collect(t, keys, vals);
}

static id coll_dict_get(id d, id key)
{
	coll_ht *t = coll_ht_peek(d);
	if (!t || !t->wv || !key)
		return 0;
	int i = coll_ht_find(t, key, coll_hash(key));
	return i < 0 ? 0 : t->vals[i];
}

static int coll_contains(const coll_vec *list, id o)
{
	for (uint32_t i = 0; i < list->n; i++)
		if (coll_equal(list->a[i], o))
			return 1;
	return 0;
}

/* ---- equality of collections ------------------------------------------------------ */

static int coll_array_equal(id a, id b)
{
	coll_vec x = { 0 }, y = { 0 };
	coll_items(a, &x);
	coll_items(b, &y);
	int eq = x.n == y.n;
	for (uint32_t i = 0; eq && i < x.n; i++)
		eq = coll_equal(x.a[i], y.a[i]);
	coll_vfree(&x);
	coll_vfree(&y);
	return eq;
}

static int coll_dict_equal(id a, id b)
{
	if (coll_count(a) != coll_count(b))
		return 0;
	coll_vec ks = { 0 }, vs = { 0 };
	coll_entries(a, &ks, &vs);
	int eq = 1;
	for (uint32_t i = 0; eq && i < ks.n; i++) {
		id w = coll_dict_get(b, ks.a[i]);
		eq = w && coll_equal(vs.a[i], w);
	}
	coll_vfree(&ks);
	coll_vfree(&vs);
	return eq;
}

static int coll_set_equal(id a, id b)
{
	if (coll_count(a) != coll_count(b))
		return 0;
	coll_ht *tb = coll_ht_peek(b);
	coll_vec x = { 0 };
	coll_items(a, &x);
	int eq = 1;
	for (uint32_t i = 0; eq && i < x.n; i++)
		eq = coll_in_set(tb, x.a[i]);
	coll_vfree(&x);
	return eq;
}

static int coll_equal_kind(int kind, id a, id b)
{
	switch (kind) {
	case COLL_ARR: return coll_array_equal(a, b);
	case COLL_DICT: return coll_dict_equal(a, b);
	case COLL_SET: return coll_set_equal(a, b);
	}
	return a == b;
}

/* ---- sorting: a stable merge sort (JavaScript's sort is stable) ------------------------ */

enum { COLL_BY_SEL, COLL_BY_FN, COLL_BY_BLOCK, COLL_BY_INDEX };

typedef struct {
	int how;
	SEL sel;                 /* BY_SEL, BY_INDEX: [a sel b] */
	uint32_t fn, ctx;        /* BY_FN: NSInteger (*)(id, id, void *) */
	id blk;                  /* BY_BLOCK: NSComparator */
	const id *list;          /* BY_INDEX: the elements are indices into list */
} coll_sorter;

static int coll_sort_cmp(uint32_t a, uint32_t b, const coll_sorter *s)
{
	switch (s->how) {
	case COLL_BY_SEL: return (int32_t)MSG(a, s->sel, b);
	case COLL_BY_FN: return (int32_t)(uint32_t)GUEST_CALL(s->fn, a, b, s->ctx);
	case COLL_BY_BLOCK: return (int32_t)(uint32_t)BLOCK_CALL(s->blk, a, b);
	default: return (int32_t)MSG(s->list[a], s->sel, s->list[b]);
	}
}

static void coll_msort_rec(uint32_t *a, uint32_t *tmp, uint32_t n, const coll_sorter *s)
{
	if (n < 2)
		return;
	uint32_t h = n / 2, i = 0, j = h, k = 0;
	coll_msort_rec(a, tmp, h, s);
	coll_msort_rec(a + h, tmp, n - h, s);
	while (i < h && j < n)
		tmp[k++] = coll_sort_cmp(a[i], a[j], s) > 0 ? a[j++] : a[i++];
	while (i < h)
		tmp[k++] = a[i++];
	while (j < n)
		tmp[k++] = a[j++];
	memcpy(a, tmp, n * sizeof(uint32_t));
}

static void coll_msort(uint32_t *a, uint32_t n, const coll_sorter *s)
{
	if (n < 2)
		return;
	uint32_t *tmp = malloc(n * sizeof(uint32_t));
	coll_msort_rec(a, tmp, n, s);
	free(tmp);
}

/* 0, 1 .. n-1 sorted by [list[i] sel list[j]] */
static uint32_t *coll_sorted_indices(const id *list, uint32_t n, SEL sel)
{
	uint32_t *ord = malloc((n + 1) * sizeof(uint32_t));
	for (uint32_t i = 0; i < n; i++)
		ord[i] = i;
	coll_sorter s = { .how = COLL_BY_INDEX, .sel = sel, .list = list };
	coll_msort(ord, n, &s);
	return ord;
}

/* ---- fast enumeration ------------------------------------------------------------- */

static uint32_t coll_static_mw;   /* mutationsPtr of immutable collections and enumerators */

/* NSFastEnumerationState {state, itemsPtr, mutationsPtr, extra[5]}: state is
 * the next index into the item list; items are copied to the caller's buffer */
static unsigned int coll_fast_enum(void *sp_, void *buf_, unsigned int len, const id *list, uint32_t count,
                                   uint32_t **mw)
{
	uint32_t *sp = sp_;
	id *buf = buf_;
	uint32_t start = sp[0];
	if (start == 0) {
		if (mw && !*mw)
			*mw = calloc(1, sizeof(uint32_t));
		sp[2] = (uint32_t)(uintptr_t)(mw ? *mw : &coll_static_mw);
	}
	uint32_t n = start < count ? count - start : 0;
	if (n > len)
		n = len;
	for (uint32_t i = 0; i < n; i++)
		buf[i] = list[start + i];
	sp[1] = (uint32_t)(uintptr_t)buf;
	sp[0] = start + n;
	return n;
}

/* ---- descriptions (iOS 7 formats, 4 spaces per level), built in UTF-16 ---------------- */

typedef struct { uint16_t *c; uint32_t n, cap; } coll_sb;

static void coll_sb_room(coll_sb *b, uint32_t more)
{
	if (b->n + more <= b->cap)
		return;
	uint32_t cap = b->cap ? b->cap : 64;
	while (cap < b->n + more)
		cap *= 2;
	b->c = realloc(b->c, cap * sizeof(uint16_t));
	b->cap = cap;
}

static void coll_sb_u16(coll_sb *b, const uint16_t *s, uint32_t n)
{
	if (!n)
		return;
	coll_sb_room(b, n);
	memcpy(b->c + b->n, s, n * sizeof(uint16_t));
	b->n += n;
}

static void coll_sb_ch(coll_sb *b, uint16_t ch)
{
	coll_sb_room(b, 1);
	b->c[b->n++] = ch;
}

static void coll_sb_ascii(coll_sb *b, const char *s)
{
	while (*s)
		coll_sb_ch(b, (uint8_t)*s++);
}

static void coll_sb_str(coll_sb *b, id s)
{
	uint32_t n;
	const uint16_t *c = nsstr_chars(s, &n);
	coll_sb_u16(b, c, n);
}

static void coll_sb_pad(coll_sb *b, uint32_t level)
{
	while (level--)
		coll_sb_ascii(b, "    ");
}

static id coll_sb_string(coll_sb *b)   /* autoreleased NSString; frees the buffer */
{
	id s = nsstr_new_u16(b->c, b->n, 0);
	free(b->c);
	b->c = NULL;
	b->n = b->cap = 0;
	return objc_autorelease(s);
}

/* quoteForDescription (web values.js): bare when non-empty ASCII
 * alphanumerics, otherwise quoted with C escapes and \Uxxxx for the rest */
static void coll_sb_quoted(coll_sb *b, const uint16_t *s, uint32_t n)
{
	int bare = n > 0;
	for (uint32_t i = 0; i < n && bare; i++) {
		uint16_t c = s[i];
		bare = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
	}
	if (bare) {
		coll_sb_u16(b, s, n);
		return;
	}
	coll_sb_ch(b, '"');
	for (uint32_t i = 0; i < n; i++) {
		uint16_t c = s[i];
		if (c == '"')
			coll_sb_ascii(b, "\\\"");
		else if (c == '\\')
			coll_sb_ascii(b, "\\\\");
		else if (c == '\n')
			coll_sb_ascii(b, "\\n");
		else if (c == '\t')
			coll_sb_ascii(b, "\\t");
		else if (c == '\r')
			coll_sb_ascii(b, "\\r");
		else if (c >= 0x20 && c < 0x7f)
			coll_sb_ch(b, c);
		else {
			char e[8];
			snprintf(e, sizeof(e), "\\U%04x", (unsigned)c);
			coll_sb_ascii(b, e);
		}
	}
	coll_sb_ch(b, '"');
}

static void coll_describe(coll_sb *b, id o, uint32_t level, int kind);

/* web K.desc: -description of anything ("(null)" for nil) */
static void coll_sb_desc(coll_sb *b, id o)
{
	if (!o) {
		coll_sb_ascii(b, "(null)");
		return;
	}
	if (nsstr_is(o)) {
		coll_sb_str(b, o);
		return;
	}
	int kind = coll_kind(o);
	if (kind == COLL_ARR || kind == COLL_DICT || kind == COLL_SET) {
		coll_describe(b, o, 0, kind);
		return;
	}
	id d = MSG(o, S("description"));
	if (nsstr_is(d)) {
		coll_sb_str(b, d);
	} else if (d) {
		char t[96];
		snprintf(t, sizeof(t), "<%s: 0x%x>", object_class_name(d), (unsigned)d);
		coll_sb_ascii(b, t);
	} else {
		coll_sb_ascii(b, "(null)");
	}
}

/* web K.descIn: an element of a collection description at nesting `level`.
 * Strings, numbers, dates, NSNull, NSValue and other objects are quoted when
 * needed; nested collections and data (<0102>) are not. */
static void coll_desc_in(coll_sb *b, id o, uint32_t level)
{
	if (nsstr_is(o)) {
		uint32_t n;
		const uint16_t *c = nsstr_chars(o, &n);
		coll_sb_quoted(b, c, n);
		return;
	}
	int kind = coll_kind(o);
	if (kind == COLL_ARR || kind == COLL_DICT || kind == COLL_SET) {
		coll_describe(b, o, level, kind);
		return;
	}
	if (objc_is_kind(o, CLS("NSData"))) {
		coll_sb_desc(b, o);
		return;
	}
	if (kind == COLL_NONE && !objc_is_kind(o, CLS("NSValue")) && !objc_is_kind(o, CLS("NSNull")) &&
	    !objc_is_kind(o, CLS("NSDate")) && objc_responds(o, S("descriptionWithLocale:indent:"))) {
		id s = MSG(o, S("descriptionWithLocale:indent:"), 0, level);
		if (nsstr_is(s)) {
			coll_sb_str(b, s);
			return;
		}
	}
	coll_sb t = { 0 };
	if (kind == COLL_ENUM)
		coll_describe(&t, o, level, kind);
	else
		coll_sb_desc(&t, o);
	coll_sb_quoted(b, t.c, t.n);
	free(t.c);
}

static void coll_list_desc(coll_sb *b, const coll_vec *items, uint32_t level, const char *open, const char *close)
{
	coll_sb_pad(b, level);
	coll_sb_ascii(b, open);
	coll_sb_ch(b, '\n');
	for (uint32_t i = 0; i < items->n; i++) {
		coll_sb_pad(b, level + 1);
		coll_desc_in(b, items->a[i], level + 1);
		coll_sb_ascii(b, i + 1 < items->n ? ",\n" : "\n");
	}
	coll_sb_pad(b, level);
	coll_sb_ascii(b, close);
}

/* "If each key in the dictionary is an NSString object, the entries are
 * listed in ascending order by key"; otherwise in table order. The keys are
 * compared with -compare:. */
static void coll_dict_desc(coll_sb *b, id o, uint32_t level)
{
	coll_vec ks = { 0 }, vs = { 0 };
	coll_entries(o, &ks, &vs);
	int all_str = ks.n > 0;
	for (uint32_t i = 0; i < ks.n && all_str; i++)
		all_str = nsstr_is(ks.a[i]);
	uint32_t *ord;
	if (all_str) {
		ord = coll_sorted_indices(ks.a, ks.n, S("compare:"));
	} else {
		ord = malloc((ks.n + 1) * sizeof(uint32_t));
		for (uint32_t i = 0; i < ks.n; i++)
			ord[i] = i;
	}
	coll_sb_pad(b, level);
	coll_sb_ascii(b, "{\n");
	for (uint32_t i = 0; i < ks.n; i++) {
		coll_sb_pad(b, level + 1);
		coll_desc_in(b, ks.a[ord[i]], level + 1);
		coll_sb_ascii(b, " = ");
		coll_desc_in(b, vs.a[ord[i]], level + 1);
		coll_sb_ascii(b, ";\n");
	}
	coll_sb_pad(b, level);
	coll_sb_ch(b, '}');
	free(ord);
	coll_vfree(&ks);
	coll_vfree(&vs);
}

/* web K.I.describe for the collection kinds */
static void coll_describe(coll_sb *b, id o, uint32_t level, int kind)
{
	coll_vec items = { 0 };
	switch (kind) {
	case COLL_ARR:
		coll_items(o, &items);
		coll_list_desc(b, &items, level, "(", ")");
		break;
	case COLL_SET:
		coll_items(o, &items);
		coll_list_desc(b, &items, level, "{(", ")}");
		break;
	case COLL_DICT:
		coll_dict_desc(b, o, level);
		break;
	default: {
		char t[96];
		snprintf(t, sizeof(t), "<%s: 0x%x>", object_class_name(o), (unsigned)o);
		coll_sb_ascii(b, t);
		break;
	}
	}
	coll_vfree(&items);
}

/* UTF-8 description for error messages (malloc'ed; the callers stop the game) */
static char *coll_desc_utf8(id o)
{
	coll_sb b = { 0 };
	coll_sb_desc(&b, o);
	char *s = u16_to_utf8(b.c, b.n);
	free(b.c);
	return s;
}

id coll_m_description(id self, SEL _cmd)
{
	(void)_cmd;
	coll_sb b = { 0 };
	coll_describe(&b, self, 0, coll_kind(self));
	return coll_sb_string(&b);
}

id coll_m_description_locale(id self, SEL _cmd, id locale)
{
	(void)locale;
	return coll_m_description(self, _cmd);
}

id coll_m_description_indent(id self, SEL _cmd, id locale, unsigned int level)
{
	(void)_cmd;
	(void)locale;
	coll_sb b = { 0 };
	coll_describe(&b, self, level, coll_kind(self));
	return coll_sb_string(&b);
}

/* ---- argument readers ------------------------------------------------------------- */

/* nil-terminated varargs (the first object is va[0]) */
static void coll_nil_list(const uint32_t *va, coll_vec *out)
{
	for (; *va; va++)
		coll_push(out, *va);
}

/* value, key, value, key, ..., nil */
static void coll_pair_list(const uint32_t *va, coll_vec *keys, coll_vec *vals, const char *what)
{
	for (uint32_t i = 0; va[i]; i += 2) {
		if (!va[i + 1])
			coll_raise(COLL_INVALID, "+[NSDictionary %s]: second object of each pair must be non-nil.  Or, did you "
			           "forget to nil-terminate your parameter list?", what);
		coll_push(vals, va[i]);
		coll_push(keys, va[i + 1]);
	}
}

static const id *coll_check_objs(const void *p, uint32_t n, const char *what)
{
	const id *list = p;
	for (uint32_t i = 0; i < n; i++)
		if (!list[i])
			coll_raise(COLL_INVALID, "*** -[__NSPlaceholderArray %s]: attempt to insert nil object from objects[%u]", what,
			           (unsigned)i);
	return list;
}

static void coll_zip_check(const id *vals, uint32_t nv, const id *keys, uint32_t nk, const char *what)
{
	if (nv != nk)
		coll_raise(COLL_INVALID, "*** -[NSDictionary %s]: count of objects (%u) differs from count of keys (%u)", what,
		           (unsigned)nv, (unsigned)nk);
	for (uint32_t i = 0; i < nk; i++) {
		if (!vals[i])
			coll_raise(COLL_INVALID, "*** -[__NSPlaceholderDictionary %s]: attempt to insert nil object from objects[%u]",
			           what, (unsigned)i);
		if (!keys[i])
			coll_raise(COLL_INVALID, "*** -[__NSPlaceholderDictionary %s]: attempt to insert nil key from keys[%u]", what,
			           (unsigned)i);
	}
}

static int coll_str_is(id s, const char *ascii)
{
	uint32_t n;
	const uint16_t *c = nsstr_chars(s, &n);
	if (!c || n != strlen(ascii))
		return 0;
	for (uint32_t i = 0; i < n; i++)
		if (c[i] != (uint8_t)ascii[i])
			return 0;
	return 1;
}

static id coll_number(uint32_t n) { return MSG(CLS("NSNumber"), S("numberWithInt:"), n); }
static id coll_null(void) { return MSG(CLS("NSNull"), S("null")); }

/* ---- property-list files (NSData + NSPropertyListSerialization) --------------------------- */

/* strict UTF-8 (TextDecoder with fatal): 1 when s[0..n) is well-formed */
static int coll_utf8_ok(const uint8_t *s, uint32_t n)
{
	for (uint32_t i = 0; i < n;) {
		uint8_t c = s[i];
		uint32_t need, cp;
		if (c < 0x80) {
			i++;
			continue;
		}
		if (c >= 0xc2 && c <= 0xdf) {
			need = 1;
			cp = c & 0x1f;
		} else if (c >= 0xe0 && c <= 0xef) {
			need = 2;
			cp = c & 0x0f;
		} else if (c >= 0xf0 && c <= 0xf4) {
			need = 3;
			cp = c & 0x07;
		} else {
			return 0;
		}
		for (uint32_t k = 1; k <= need; k++) {
			if (i + k >= n || (s[i + k] & 0xc0) != 0x80)
				return 0;
			cp = (cp << 6) | (s[i + k] & 0x3f);
		}
		if ((need == 2 && (cp < 0x800 || (cp >= 0xd800 && cp < 0xe000))) || (need == 3 && (cp < 0x10000 || cp > 0x10ffff)))
			return 0;
		i += need + 1;
	}
	return 1;
}

/* web replacePercentEscapes(s, '', UTF-8): each run of %XX is UTF-8; 0 when
 * an escape or a run is malformed. Returns an autoreleased NSString. */
static id coll_unescape(const uint16_t *s, uint32_t n)
{
	coll_sb out = { 0 };
	uint8_t *bytes = malloc(n + 1);
	for (uint32_t i = 0; i < n;) {
		if (s[i] != '%') {
			coll_sb_ch(&out, s[i++]);
			continue;
		}
		uint32_t nb = 0;
		while (i < n && s[i] == '%') {
			int v = 0;
			for (uint32_t k = 1; k <= 2; k++) {
				uint16_t h = i + k < n ? s[i + k] : 0;
				int d = h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h >= 'A' && h <= 'F' ? h - 'A' + 10 : -1;
				if (d < 0) {
					free(bytes);
					free(out.c);
					return 0;
				}
				v = v * 16 + d;
			}
			bytes[nb++] = (uint8_t)v;
			i += 3;
		}
		if (!coll_utf8_ok(bytes, nb)) {
			free(bytes);
			free(out.c);
			return 0;
		}
		uint32_t m;
		uint16_t *u = utf8_to_u16((const char *)bytes, nb, &m);
		coll_sb_u16(&out, u, m);
		free(u);
	}
	free(bytes);
	return coll_sb_string(&out);
}

static int coll_prefix(const uint16_t *s, uint32_t n, uint32_t at, const char *p, int ci)
{
	for (uint32_t k = 0; p[k]; k++) {
		if (at + k >= n)
			return 0;
		uint16_t c = s[at + k];
		if (ci && c >= 'A' && c <= 'Z')
			c += 32;
		if (c != (uint8_t)p[k])
			return 0;
	}
	return 1;
}

/* web K.I.fileURLPath: the path of a file URL (an NSURL, a file: URL string
 * or a plain path) as an NSString, or 0 */
static id coll_file_url_path(id url)
{
	if (!url)
		return 0;
	if (nsstr_is(url)) {
		uint32_t n;
		const uint16_t *c = nsstr_chars(url, &n);
		if (n && c[0] == '/')
			return url;
		/* /^file:(?:\/\/(?:localhost)?)?(\/[^?#]*)/i, in the regex's backtracking order */
		if (!coll_prefix(c, n, 0, "file:", 1))
			return 0;
		uint32_t at;
		if (coll_prefix(c, n, 5, "//localhost/", 1))
			at = 16;
		else if (coll_prefix(c, n, 5, "///", 0))
			at = 7;
		else if (coll_prefix(c, n, 5, "/", 0))
			at = 5;
		else
			return 0;
		uint32_t end = at;
		while (end < n && c[end] != '?' && c[end] != '#')
			end++;
		return coll_unescape(c + at, end - at);
	}
	if (objc_responds(url, S("isFileURL")) && (MSG(url, S("isFileURL")) & 0xff) && objc_responds(url, S("path"))) {
		id p = MSG(url, S("path"));
		return nsstr_is(p) ? p : 0;
	}
	return 0;
}

/* the property list in a file, or 0 (mutable containers for the mutable classes) */
static id coll_plist_from_file(id path, int mutable_)
{
	if (!nsstr_is(path))
		return 0;
	id data = MSG(CLS("NSData"), S("dataWithContentsOfFile:"), path);
	if (!data)
		return 0;
	return MSG(CLS("NSPropertyListSerialization"), S("propertyListWithData:options:format:error:"), data,
	           mutable_ ? 1 : 0, 0, 0);
}

/* +xWithContentsOfFile: (self 0: +0 result of the mutable or immutable
 * class) and -initWithContentsOfFile: (self adopts the contents). The web
 * port calls a class mutable when it is exactly NSMutableArray /
 * NSMutableDictionary; subclasses count here too. */
static id coll_contents_of_file(Class cls, id path, int kind, id self)
{
	int mutable_ = class_is_subclass(cls, kind == COLL_ARR ? coll_c_marray() : coll_c_mdict());
	id obj = coll_plist_from_file(path, mutable_);
	if (!obj || coll_kind(obj) != kind) {
		if (self)
			objc_release(self);
		return 0;
	}
	if (!self)
		return obj;
	coll_vec ks = { 0 }, vs = { 0 };
	if (kind == COLL_ARR) {
		coll_items(obj, &ks);
		coll_init_array(self, ks.a, ks.n);
	} else {
		coll_entries(obj, &ks, &vs);
		coll_init_dict(self, ks.a, vs.a, ks.n, ks.n);
	}
	coll_vfree(&ks);
	coll_vfree(&vs);
	return self;
}

/* XML property list through -[NSData writeToFile:atomically:] */
static signed char coll_write_plist(id self, id path, signed char atomically)
{
	if (!nsstr_is(path))
		return 0;
	id data = MSG(CLS("NSPropertyListSerialization"), S("dataWithPropertyList:format:options:error:"), self,
	              100 /* NSPropertyListXMLFormat_v1_0 */, 0, 0);
	if (!data)
		return 0;
	return (MSG(data, S("writeToFile:atomically:"), path, (uint32_t)(uint8_t)atomically) & 0xff) != 0;
}

signed char coll_m_write_to_file(id self, SEL _cmd, id path, signed char atomically)
{
	(void)_cmd;
	return coll_write_plist(self, path, atomically);
}

signed char coll_m_write_to_url(id self, SEL _cmd, id url, signed char atomically)
{
	(void)_cmd;
	id p = coll_file_url_path(url);
	return p ? coll_write_plist(self, p, atomically) : 0;
}

/* ---- methods shared by the three collections ----------------------------------------- */

signed char coll_m_is_equal(id self, SEL _cmd, id o)
{
	(void)_cmd;
	if (self == o)
		return 1;
	if (!o)
		return 0;
	int kind = coll_kind(self);
	return coll_kind(o) == kind && coll_equal_kind(kind, self, o);
}

/* -isEqualToArray: / -isEqualToDictionary: / -isEqualToSet: (no class check) */
signed char coll_m_is_equal_to(id self, SEL _cmd, id o)
{
	(void)_cmd;
	return self == o || (o && coll_equal_kind(coll_kind(self), self, o));
}

unsigned int coll_m_hash(id self, SEL _cmd)
{
	(void)_cmd;
	return coll_count(self);
}

void coll_m_make_perform(id self, SEL _cmd, SEL sel)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_items(self, &v);
	for (uint32_t i = 0; i < v.n; i++)
		MSG(v.a[i], sel);
	coll_vfree(&v);
}

void coll_m_make_perform_with(id self, SEL _cmd, SEL sel, id arg)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_items(self, &v);
	for (uint32_t i = 0; i < v.n; i++)
		MSG(v.a[i], sel, arg);
	coll_vfree(&v);
}

/* =========================================================================================
 * NSArray
 */

static const char *coll_aname(id self) { return coll_is_marray(self) ? "__NSArrayM" : "__NSArrayI"; }

static void coll_check_idx(id self, uint32_t i, uint32_t n, const char *what)
{
	if (i < n)
		return;
	if (n)
		coll_raise(COLL_RANGE, "*** -[%s %s]: index %u beyond bounds [0 .. %u]", coll_aname(self), what, (unsigned)i,
		           (unsigned)(n - 1));
	coll_raise(COLL_RANGE, "*** -[%s %s]: index %u beyond bounds for empty array", coll_aname(self), what, (unsigned)i);
}

static void coll_check_range(id self, NSRange r, uint32_t n, const char *what)
{
	if ((uint64_t)r.location + r.length <= n && r.location <= n)
		return;
	if (n)
		coll_raise(COLL_RANGE, "*** -[%s %s]: range {%u, %u} extends beyond bounds [0 .. %u]", coll_aname(self), what,
		           (unsigned)r.location, (unsigned)r.length, (unsigned)(n - 1));
	coll_raise(COLL_RANGE, "*** -[%s %s]: range {%u, %u} extends beyond bounds for empty array", coll_aname(self), what,
	           (unsigned)r.location, (unsigned)r.length);
}

/* ---- creation ---- */

id coll_m_array(id self, SEL _cmd)
{
	(void)_cmd;
	return objc_autorelease(coll_new_array(self, NULL, 0));
}

id coll_m_array_with_object(id self, SEL _cmd, id o)
{
	(void)_cmd;
	if (!o)
		coll_raise(COLL_INVALID, "*** -[__NSPlaceholderArray initWithObjects:count:]: attempt to insert nil object from "
		           "objects[0]");
	return objc_autorelease(coll_new_array(self, &o, 1));
}

id coll_m_array_with_objects(id self, SEL _cmd, const uint32_t *va)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_nil_list(va, &v);
	id o = coll_new_array(self, v.a, v.n);
	coll_vfree(&v);
	return objc_autorelease(o);
}

id coll_m_array_with_objects_count(id self, SEL _cmd, void *p, unsigned int n)
{
	(void)_cmd;
	return objc_autorelease(coll_new_array(self, coll_check_objs(p, n, "initWithObjects:count:"), n));
}

id coll_m_array_with_array(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_items(o, &v);
	id r = coll_new_array(self, v.a, v.n);
	coll_vfree(&v);
	return objc_autorelease(r);
}

id coll_m_array_with_file(id self, SEL _cmd, id path)
{
	(void)_cmd;
	return coll_contents_of_file(self, path, COLL_ARR, 0);
}

id coll_m_array_with_url(id self, SEL _cmd, id url)
{
	(void)_cmd;
	id p = coll_file_url_path(url);
	return p ? coll_contents_of_file(self, p, COLL_ARR, 0) : 0;
}

id coll_m_array_init(id self, SEL _cmd)
{
	(void)_cmd;
	return coll_init_array(self, NULL, 0);
}

id coll_m_array_init_objects(id self, SEL _cmd, const uint32_t *va)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_nil_list(va, &v);
	coll_init_array(self, v.a, v.n);
	coll_vfree(&v);
	return self;
}

id coll_m_array_init_objects_count(id self, SEL _cmd, void *p, unsigned int n)
{
	(void)_cmd;
	return coll_init_array(self, coll_check_objs(p, n, "initWithObjects:count:"), n);
}

id coll_m_array_init_array(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_items(o, &v);
	coll_init_array(self, v.a, v.n);
	coll_vfree(&v);
	return self;
}

id coll_m_array_init_array_copy(id self, SEL _cmd, id o, signed char copy)
{
	if (!copy)
		return coll_m_array_init_array(self, _cmd, o);
	coll_vec v = { 0 };
	coll_items(o, &v);
	coll_arr *st = coll_arr_with(NULL, 0);
	coll_arr_room(st, v.n);
	for (uint32_t i = 0; i < v.n; i++)
		st->a[i] = MSG(v.a[i], S("copyWithZone:"), 0);   /* the copies are +1 already */
	st->n = v.n;
	objc_set_state(self, st, coll_arr_free);
	coll_vfree(&v);
	return self;
}

id coll_m_array_init_file(id self, SEL _cmd, id path)
{
	(void)_cmd;
	return coll_contents_of_file(object_class(self), path, COLL_ARR, self);
}

id coll_m_array_init_url(id self, SEL _cmd, id url)
{
	(void)_cmd;
	id p = coll_file_url_path(url);
	if (!p) {
		objc_release(self);
		return 0;
	}
	return coll_contents_of_file(object_class(self), p, COLL_ARR, self);
}

void coll_m_array_dealloc(id self, SEL _cmd)
{
	coll_arr *st = coll_arr_state(self);
	if (st) {
		id *a = st->a;
		uint32_t n = st->n;
		st->a = NULL;
		st->n = st->cap = 0;
		coll_release_all(a, n);
		free(a);
		free(st->mw);
		st->mw = NULL;
	}
	SUPER("NSArray", self, _cmd);
}

/* ---- queries ---- */

unsigned int coll_m_array_count(id self, SEL _cmd)
{
	(void)_cmd;
	coll_arr *st = coll_arr_state(self);
	return st ? st->n : 0;
}

/* -objectAtIndex: and -objectAtIndexedSubscript: */
id coll_m_object_at(id self, SEL _cmd, unsigned int i)
{
	coll_arr *st = coll_arr_of(self);
	coll_check_idx(self, i, st->n, sel_name(_cmd));
	return st->a[i];
}

id coll_m_first_object(id self, SEL _cmd)
{
	(void)_cmd;
	coll_arr *st = coll_arr_of(self);
	return st->n ? st->a[0] : 0;
}

id coll_m_last_object(id self, SEL _cmd)
{
	(void)_cmd;
	coll_arr *st = coll_arr_of(self);
	return st->n ? st->a[st->n - 1] : 0;
}

signed char coll_m_array_contains(id self, SEL _cmd, id o)
{
	(void)_cmd;
	if (!o)
		return 0;
	coll_vec v = { 0 };
	coll_items(self, &v);
	int r = coll_contains(&v, o);
	coll_vfree(&v);
	return (signed char)r;
}

unsigned int coll_m_index_of(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_arr *st = coll_arr_of(self);
	for (uint32_t i = 0; i < st->n; i++)
		if (coll_equal(st->a[i], o))
			return i;
	return COLL_NOT_FOUND;
}

unsigned int coll_m_index_of_range(id self, SEL _cmd, id o, NSRange r)
{
	coll_arr *st = coll_arr_of(self);
	coll_check_range(self, r, st->n, sel_name(_cmd));
	for (uint32_t i = r.location; i < r.location + r.length && i < st->n; i++)
		if (coll_equal(st->a[i], o))
			return i;
	return COLL_NOT_FOUND;
}

unsigned int coll_m_index_identical(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_arr *st = coll_arr_of(self);
	for (uint32_t i = 0; i < st->n; i++)
		if (st->a[i] == o)
			return i;
	return COLL_NOT_FOUND;
}

unsigned int coll_m_index_identical_range(id self, SEL _cmd, id o, NSRange r)
{
	coll_arr *st = coll_arr_of(self);
	coll_check_range(self, r, st->n, sel_name(_cmd));
	for (uint32_t i = r.location; i < r.location + r.length; i++)
		if (st->a[i] == o)
			return i;
	return COLL_NOT_FOUND;
}

id coll_m_array_enumerator(id self, SEL _cmd)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_items(self, &v);
	return coll_new_enum(self, &v);
}

id coll_m_array_reverse_enumerator(id self, SEL _cmd)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_items(self, &v);
	for (uint32_t i = 0, j = v.n ? v.n - 1 : 0; i < j; i++, j--) {
		id t = v.a[i];
		v.a[i] = v.a[j];
		v.a[j] = t;
	}
	return coll_new_enum(self, &v);
}

id coll_m_components_joined(id self, SEL _cmd, id sep)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_items(self, &v);
	coll_sb b = { 0 };
	for (uint32_t i = 0; i < v.n; i++) {
		if (i && nsstr_is(sep))
			coll_sb_str(&b, sep);
		coll_sb_desc(&b, v.a[i]);
	}
	coll_vfree(&v);
	return coll_sb_string(&b);
}

id coll_m_array_adding(id self, SEL _cmd, id o)
{
	(void)_cmd;
	if (!o)
		coll_raise(COLL_INVALID, "*** -[__NSArrayI arrayByAddingObject:]: object cannot be nil");
	coll_vec v = { 0 };
	coll_items(self, &v);
	coll_push(&v, o);
	id r = coll_new_array(coll_c_array(), v.a, v.n);
	coll_vfree(&v);
	return objc_autorelease(r);
}

id coll_m_array_adding_array(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_items(self, &v);
	coll_items(o, &v);
	id r = coll_new_array(coll_c_array(), v.a, v.n);
	coll_vfree(&v);
	return objc_autorelease(r);
}

id coll_m_subarray(id self, SEL _cmd, NSRange r)
{
	coll_arr *st = coll_arr_of(self);
	coll_check_range(self, r, st->n, sel_name(_cmd));
	return objc_autorelease(coll_new_array(coll_c_array(), st->a + r.location, r.length));
}

void coll_m_get_objects_range(id self, SEL _cmd, void *p, NSRange r)
{
	coll_arr *st = coll_arr_of(self);
	coll_check_range(self, r, st->n, sel_name(_cmd));
	if (r.length)
		memcpy(p, st->a + r.location, r.length * sizeof(id));
}

void coll_m_get_objects(id self, SEL _cmd, void *p)
{
	(void)_cmd;
	coll_arr *st = coll_arr_of(self);
	if (st->n)
		memcpy(p, st->a, st->n * sizeof(id));
}

id coll_m_first_common(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_vec mine = { 0 }, other = { 0 };
	coll_items(self, &mine);
	coll_items(o, &other);
	id r = 0;
	for (uint32_t i = 0; i < mine.n && !r; i++)
		if (coll_contains(&other, mine.a[i]))
			r = mine.a[i];
	coll_vfree(&mine);
	coll_vfree(&other);
	return r;
}

id coll_m_array_copy(id self, SEL _cmd, void *zone)
{
	(void)_cmd;
	(void)zone;
	if (!coll_is_marray(self))
		return objc_retain(self);
	coll_arr *st = coll_arr_of(self);
	return coll_new_array(coll_c_array(), st->a, st->n);
}

id coll_m_array_mutable_copy(id self, SEL _cmd, void *zone)
{
	(void)_cmd;
	(void)zone;
	coll_arr *st = coll_arr_of(self);
	return coll_new_array(coll_c_marray(), st->a, st->n);
}

unsigned int coll_m_array_fast(id self, SEL _cmd, void *sp, void *buf, unsigned int len)
{
	(void)_cmd;
	coll_arr *st = coll_arr_of(self);
	return coll_fast_enum(sp, buf, len, st->a, st->n, coll_is_marray(self) ? &st->mw : NULL);
}

/* ---- sorting ---- */

static id coll_sorted(id self, const coll_sorter *s)
{
	coll_vec v = { 0 };
	coll_items(self, &v);
	coll_msort(v.a, v.n, s);
	id r = coll_new_array(coll_c_array(), v.a, v.n);
	coll_vfree(&v);
	return objc_autorelease(r);
}

id coll_m_sorted_sel(id self, SEL _cmd, SEL sel)
{
	(void)_cmd;
	coll_sorter s = { .how = COLL_BY_SEL, .sel = sel };
	return coll_sorted(self, &s);
}

id coll_m_sorted_fn(id self, SEL _cmd, void *fn, void *ctx)
{
	(void)_cmd;
	coll_sorter s = { .how = COLL_BY_FN, .fn = (uint32_t)(uintptr_t)fn, .ctx = (uint32_t)(uintptr_t)ctx };
	return coll_sorted(self, &s);
}

id coll_m_sorted_block(id self, SEL _cmd, id blk)
{
	(void)_cmd;
	coll_sorter s = { .how = COLL_BY_BLOCK, .blk = blk };
	return coll_sorted(self, &s);
}

/* the options (NSSortConcurrent, NSSortStable) change nothing: the sort is stable */
id coll_m_sorted_opts_block(id self, SEL _cmd, unsigned int opts, id blk)
{
	(void)opts;
	return coll_m_sorted_block(self, _cmd, blk);
}

/* ---- blocks (BOOL *stop is a word on the host stack: one address space) ---- */

static void coll_enum_block(id self, unsigned int opts, id blk)
{
	coll_vec v = { 0 };
	coll_items(self, &v);
	int rev = (opts & COLL_ENUM_REVERSE) != 0;
	uint32_t stop = 0;
	for (uint32_t k = 0; k < v.n; k++) {
		uint32_t i = rev ? v.n - 1 - k : k;
		BLOCK_CALL(blk, v.a[i], i, (uint32_t)(uintptr_t)&stop);
		if (stop & 0xff)
			break;
	}
	coll_vfree(&v);
}

void coll_m_array_enum_block(id self, SEL _cmd, id blk)
{
	(void)_cmd;
	coll_enum_block(self, 0, blk);
}

void coll_m_array_enum_opts_block(id self, SEL _cmd, unsigned int opts, id blk)
{
	(void)_cmd;
	coll_enum_block(self, opts, blk);
}

unsigned int coll_m_index_passing(id self, SEL _cmd, id blk)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_items(self, &v);
	uint32_t stop = 0, r = COLL_NOT_FOUND;
	for (uint32_t i = 0; i < v.n; i++) {
		if (BLOCK_CALL(blk, v.a[i], i, (uint32_t)(uintptr_t)&stop) & 0xff) {
			r = i;
			break;
		}
		if (stop & 0xff)
			break;
	}
	coll_vfree(&v);
	return r;
}

/* ---- key-value coding ---- */

id coll_m_array_value_for_key(id self, SEL _cmd, id key)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_items(self, &v);
	if (coll_str_is(key, "@count")) {
		uint32_t n = v.n;
		coll_vfree(&v);
		return coll_number(n);
	}
	for (uint32_t i = 0; i < v.n; i++) {
		id x = MSG(v.a[i], S("valueForKey:"), key);
		v.a[i] = x ? x : coll_null();
	}
	id r = coll_new_array(coll_c_array(), v.a, v.n);
	coll_vfree(&v);
	return objc_autorelease(r);
}

void coll_m_array_set_value(id self, SEL _cmd, id value, id key)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_items(self, &v);
	for (uint32_t i = 0; i < v.n; i++)
		MSG(v.a[i], S("setValue:forKey:"), value, key);
	coll_vfree(&v);
}

/* =========================================================================================
 * NSMutableArray
 */

static coll_arr *coll_mut_arr(id self)
{
	coll_arr *st = coll_arr_of(self);
	if (st->mw)
		(*st->mw)++;
	return st;
}

static void coll_insert_check(id o, const char *what)
{
	if (!o)
		coll_raise(COLL_INVALID, "*** -[__NSArrayM %s]: object cannot be nil", what);
}

id coll_m_array_with_capacity(id self, SEL _cmd, unsigned int n)
{
	(void)_cmd;
	(void)n;
	return objc_autorelease(coll_new_array(self, NULL, 0));
}

id coll_m_array_init_capacity(id self, SEL _cmd, unsigned int n)
{
	(void)_cmd;
	(void)n;
	return coll_init_array(self, NULL, 0);
}

void coll_m_add_object(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_insert_check(o, "insertObject:atIndex:");
	coll_arr *st = coll_mut_arr(self);
	coll_arr_room(st, st->n + 1);
	st->a[st->n++] = objc_retain(o);
}

void coll_m_insert_object(id self, SEL _cmd, id o, unsigned int i)
{
	(void)_cmd;
	coll_insert_check(o, "insertObject:atIndex:");
	coll_arr *st = coll_mut_arr(self);
	if (i > st->n) {
		if (st->n)
			coll_raise(COLL_RANGE, "*** -[__NSArrayM insertObject:atIndex:]: index %u beyond bounds [0 .. %u]",
			           (unsigned)i, (unsigned)(st->n - 1));
		coll_raise(COLL_RANGE, "*** -[__NSArrayM insertObject:atIndex:]: index %u beyond bounds for empty array",
		           (unsigned)i);
	}
	coll_arr_room(st, st->n + 1);
	memmove(st->a + i + 1, st->a + i, (st->n - i) * sizeof(id));
	st->a[i] = objc_retain(o);
	st->n++;
}

void coll_m_remove_last(id self, SEL _cmd)
{
	(void)_cmd;
	coll_arr *st = coll_mut_arr(self);
	if (!st->n)
		coll_raise(COLL_RANGE, "*** -[__NSArrayM removeLastObject]: index 0 beyond bounds for empty array");
	objc_release(st->a[--st->n]);
}

void coll_m_remove_at(id self, SEL _cmd, unsigned int i)
{
	coll_arr *st = coll_mut_arr(self);
	coll_check_idx(self, i, st->n, sel_name(_cmd));
	id o = st->a[i];
	memmove(st->a + i, st->a + i + 1, (st->n - i - 1) * sizeof(id));
	st->n--;
	objc_release(o);
}

void coll_m_replace_at(id self, SEL _cmd, unsigned int i, id o)
{
	coll_insert_check(o, sel_name(_cmd));
	coll_arr *st = coll_mut_arr(self);
	coll_check_idx(self, i, st->n, sel_name(_cmd));
	id old = st->a[i];
	st->a[i] = objc_retain(o);
	objc_release(old);
}

void coll_m_set_at_subscript(id self, SEL _cmd, id o, unsigned int i)
{
	coll_insert_check(o, sel_name(_cmd));
	coll_arr *st = coll_mut_arr(self);
	if (i == st->n) {
		coll_arr_room(st, st->n + 1);
		st->a[st->n++] = objc_retain(o);
		return;
	}
	coll_check_idx(self, i, st->n, sel_name(_cmd));
	id old = st->a[i];
	st->a[i] = objc_retain(o);
	objc_release(old);
}

void coll_m_add_objects(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_items(o, &v);
	coll_arr *st = coll_mut_arr(self);
	coll_arr_room(st, st->n + v.n);
	for (uint32_t i = 0; i < v.n; i++)
		st->a[st->n++] = objc_retain(v.a[i]);
	coll_vfree(&v);
}

void coll_m_exchange(id self, SEL _cmd, unsigned int i, unsigned int j)
{
	coll_arr *st = coll_mut_arr(self);
	coll_check_idx(self, i, st->n, sel_name(_cmd));
	coll_check_idx(self, j, st->n, sel_name(_cmd));
	id t = st->a[i];
	st->a[i] = st->a[j];
	st->a[j] = t;
}

void coll_m_array_remove_all(id self, SEL _cmd)
{
	(void)_cmd;
	coll_arr *st = coll_mut_arr(self);
	id *a = st->a;
	uint32_t n = st->n;
	st->a = NULL;
	st->n = st->cap = 0;
	coll_release_all(a, n);
	free(a);
}

enum { COLL_RW_EQUAL, COLL_RW_EQUAL_RANGE, COLL_RW_IDENTICAL, COLL_RW_IN_LIST };

/* keep the elements that do not match; release the others afterwards */
static void coll_remove_where(id self, int how, id o, NSRange r, const coll_vec *list)
{
	coll_arr *st = coll_mut_arr(self);
	coll_vec all = { 0 }, keep = { 0 }, gone = { 0 };
	for (uint32_t i = 0; i < st->n; i++)
		coll_push(&all, st->a[i]);
	for (uint32_t i = 0; i < all.n; i++) {
		id x = all.a[i];
		int match;
		switch (how) {
		case COLL_RW_EQUAL: match = coll_equal(x, o); break;
		case COLL_RW_EQUAL_RANGE: match = i >= r.location && i < r.location + r.length && coll_equal(x, o); break;
		case COLL_RW_IDENTICAL: match = x == o; break;
		default: match = coll_contains(list, x); break;
		}
		coll_push(match ? &gone : &keep, x);
	}
	st = coll_arr_of(self);
	free(st->a);
	st->a = keep.a;
	st->n = keep.n;
	st->cap = keep.cap;
	coll_release_all(gone.a, gone.n);
	coll_vfree(&all);
	coll_vfree(&gone);
}

static const NSRange coll_no_range = { 0, 0 };

void coll_m_remove_object(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_remove_where(self, COLL_RW_EQUAL, o, coll_no_range, NULL);
}

void coll_m_remove_object_range(id self, SEL _cmd, id o, NSRange r)
{
	coll_check_range(self, r, coll_arr_of(self)->n, sel_name(_cmd));
	coll_remove_where(self, COLL_RW_EQUAL_RANGE, o, r, NULL);
}

void coll_m_remove_identical(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_remove_where(self, COLL_RW_IDENTICAL, o, coll_no_range, NULL);
}

void coll_m_remove_in_array(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_vec other = { 0 };
	coll_items(o, &other);
	coll_remove_where(self, COLL_RW_IN_LIST, 0, coll_no_range, &other);
	coll_vfree(&other);
}

void coll_m_remove_range(id self, SEL _cmd, NSRange r)
{
	coll_arr *st = coll_mut_arr(self);
	coll_check_range(self, r, st->n, sel_name(_cmd));
	coll_vec gone = { 0 };
	for (uint32_t i = 0; i < r.length; i++)
		coll_push(&gone, st->a[r.location + i]);
	memmove(st->a + r.location, st->a + r.location + r.length, (st->n - r.location - r.length) * sizeof(id));
	st->n -= r.length;
	coll_release_all(gone.a, gone.n);
	coll_vfree(&gone);
}

void coll_m_set_array(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_items(o, &v);
	coll_retain_all(v.a, v.n);
	coll_arr *st = coll_mut_arr(self);
	id *old = st->a;
	uint32_t n = st->n;
	st->a = v.a;
	st->n = v.n;
	st->cap = v.cap;
	coll_release_all(old, n);
	free(old);
}

/* sorted on a copy (the comparator may run guest code), then written back */
static void coll_sort_in_place(id self, const coll_sorter *s)
{
	coll_arr *st = coll_mut_arr(self);
	uint32_t n = st->n;
	id *copy = malloc((n + 1) * sizeof(id));
	if (n)
		memcpy(copy, st->a, n * sizeof(id));
	coll_msort(copy, n, s);
	st = coll_arr_of(self);
	if (st->n == n && n)
		memcpy(st->a, copy, n * sizeof(id));
	free(copy);
}

void coll_m_sort_sel(id self, SEL _cmd, SEL sel)
{
	(void)_cmd;
	coll_sorter s = { .how = COLL_BY_SEL, .sel = sel };
	coll_sort_in_place(self, &s);
}

void coll_m_sort_fn(id self, SEL _cmd, void *fn, void *ctx)
{
	(void)_cmd;
	coll_sorter s = { .how = COLL_BY_FN, .fn = (uint32_t)(uintptr_t)fn, .ctx = (uint32_t)(uintptr_t)ctx };
	coll_sort_in_place(self, &s);
}

void coll_m_sort_block(id self, SEL _cmd, id blk)
{
	(void)_cmd;
	coll_sorter s = { .how = COLL_BY_BLOCK, .blk = blk };
	coll_sort_in_place(self, &s);
}

void coll_m_sort_opts_block(id self, SEL _cmd, unsigned int opts, id blk)
{
	(void)opts;
	coll_m_sort_block(self, _cmd, blk);
}

/* =========================================================================================
 * NSDictionary
 */

static int coll_is_mdict(id o) { return objc_is_kind(o, coll_c_mdict()); }
static const char *coll_dname(id self) { return coll_is_mdict(self) ? "__NSDictionaryM" : "__NSDictionaryI"; }

static id coll_dict_from(id self, int init, const id *keys, const id *vals, uint32_t n, uint32_t cap)
{
	return init ? coll_init_dict(self, keys, vals, n, cap) : objc_autorelease(coll_new_dict(self, keys, vals, n, cap));
}

static id coll_dict_pairs(id self, int init, const uint32_t *va, const char *what)
{
	coll_vec ks = { 0 }, vs = { 0 };
	coll_pair_list(va, &ks, &vs, what);
	id r = coll_dict_from(self, init, ks.a, vs.a, ks.n, ks.n);
	coll_vfree(&ks);
	coll_vfree(&vs);
	return r;
}

static id coll_dict_arrays(id self, int init, id vals, id keys, const char *what)
{
	coll_vec ks = { 0 }, vs = { 0 };
	coll_items(vals, &vs);
	coll_items(keys, &ks);
	coll_zip_check(vs.a, vs.n, ks.a, ks.n, what);
	id r = coll_dict_from(self, init, ks.a, vs.a, ks.n, ks.n);
	coll_vfree(&ks);
	coll_vfree(&vs);
	return r;
}

static id coll_dict_dict(id self, int init, id o)
{
	coll_vec ks = { 0 }, vs = { 0 };
	coll_entries(o, &ks, &vs);
	id r = coll_dict_from(self, init, ks.a, vs.a, ks.n, ks.n);
	coll_vfree(&ks);
	coll_vfree(&vs);
	return r;
}

/* ---- creation ---- */

id coll_m_dictionary(id self, SEL _cmd)
{
	(void)_cmd;
	return objc_autorelease(coll_new_dict(self, NULL, NULL, 0, 0));
}

id coll_m_dict_with_object(id self, SEL _cmd, id v, id k)
{
	(void)_cmd;
	coll_zip_check(&v, 1, &k, 1, "initWithObjects:forKeys:count:");
	return objc_autorelease(coll_new_dict(self, &k, &v, 1, 1));
}

id coll_m_dict_with_objects_keys(id self, SEL _cmd, id vals, id keys)
{
	(void)_cmd;
	return coll_dict_arrays(self, 0, vals, keys, "initWithObjects:forKeys:");
}

id coll_m_dict_with_objects_keys_count(id self, SEL _cmd, void *vp, void *kp, unsigned int n)
{
	(void)_cmd;
	coll_zip_check(vp, n, kp, n, "initWithObjects:forKeys:count:");
	return objc_autorelease(coll_new_dict(self, kp, vp, n, n));
}

id coll_m_dict_with_objects_and_keys(id self, SEL _cmd, const uint32_t *va)
{
	(void)_cmd;
	return coll_dict_pairs(self, 0, va, "dictionaryWithObjectsAndKeys:");
}

id coll_m_dict_with_dict(id self, SEL _cmd, id o)
{
	(void)_cmd;
	return coll_dict_dict(self, 0, o);
}

id coll_m_dict_with_file(id self, SEL _cmd, id path)
{
	(void)_cmd;
	return coll_contents_of_file(self, path, COLL_DICT, 0);
}

id coll_m_dict_with_url(id self, SEL _cmd, id url)
{
	(void)_cmd;
	id p = coll_file_url_path(url);
	return p ? coll_contents_of_file(self, p, COLL_DICT, 0) : 0;
}

id coll_m_dict_init(id self, SEL _cmd)
{
	(void)_cmd;
	return coll_init_dict(self, NULL, NULL, 0, 0);
}

id coll_m_dict_init_objects_and_keys(id self, SEL _cmd, const uint32_t *va)
{
	(void)_cmd;
	return coll_dict_pairs(self, 1, va, "initWithObjectsAndKeys:");
}

id coll_m_dict_init_objects_keys(id self, SEL _cmd, id vals, id keys)
{
	(void)_cmd;
	return coll_dict_arrays(self, 1, vals, keys, "initWithObjects:forKeys:");
}

id coll_m_dict_init_objects_keys_count(id self, SEL _cmd, void *vp, void *kp, unsigned int n)
{
	(void)_cmd;
	coll_zip_check(vp, n, kp, n, "initWithObjects:forKeys:count:");
	return coll_init_dict(self, kp, vp, n, n);
}

id coll_m_dict_init_dict(id self, SEL _cmd, id o)
{
	(void)_cmd;
	return coll_dict_dict(self, 1, o);
}

/* copied values are released once the dictionary holds them (
 * autoreleases them) */
id coll_m_dict_init_dict_copy(id self, SEL _cmd, id o, signed char copy)
{
	if (!copy)
		return coll_m_dict_init_dict(self, _cmd, o);
	coll_vec ks = { 0 }, vs = { 0 };
	coll_entries(o, &ks, &vs);
	for (uint32_t i = 0; i < vs.n; i++)
		vs.a[i] = MSG(vs.a[i], S("copyWithZone:"), 0);
	coll_init_dict(self, ks.a, vs.a, ks.n, ks.n);
	coll_release_all(vs.a, vs.n);
	coll_vfree(&ks);
	coll_vfree(&vs);
	return self;
}

id coll_m_dict_init_file(id self, SEL _cmd, id path)
{
	(void)_cmd;
	return coll_contents_of_file(object_class(self), path, COLL_DICT, self);
}

id coll_m_dict_init_url(id self, SEL _cmd, id url)
{
	(void)_cmd;
	id p = coll_file_url_path(url);
	if (!p) {
		objc_release(self);
		return 0;
	}
	return coll_contents_of_file(object_class(self), p, COLL_DICT, self);
}

/* NSDictionary and NSSet: release the entries before [super dealloc] */
static void coll_table_dealloc(id self)
{
	coll_ht *t = coll_ht_state(self);
	if (t) {
		coll_clear_table(t);
		free(t->mw);
		t->mw = NULL;
	}
}

void coll_m_dict_dealloc(id self, SEL _cmd)
{
	coll_table_dealloc(self);
	SUPER("NSDictionary", self, _cmd);
}

/* ---- queries ---- */

/* -[NSDictionary count] and -[NSSet count] */
unsigned int coll_m_table_count(id self, SEL _cmd)
{
	(void)_cmd;
	coll_ht *t = coll_ht_state(self);
	return t ? t->n : 0;
}

/* -objectForKey: and -objectForKeyedSubscript: (nil keys are just absent) */
id coll_m_object_for_key(id self, SEL _cmd, id k)
{
	(void)_cmd;
	return coll_dict_get(self, k);
}

/* "@count"; other "@" keys go to [super valueForKey:] without the "@" */
id coll_m_dict_value_for_key(id self, SEL _cmd, id k)
{
	uint32_t n;
	const uint16_t *c = nsstr_chars(k, &n);
	if (c && n && c[0] == '@') {
		if (coll_str_is(k, "@count"))
			return coll_number(coll_count(self));
		return SUPER("NSDictionary", self, _cmd, objc_autorelease(nsstr_new_u16(c + 1, n - 1, 0)));
	}
	return coll_dict_get(self, k);
}

id coll_m_key_enumerator(id self, SEL _cmd)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_ht_collect(coll_dict_of(self), &v, NULL);
	return coll_new_enum(self, &v);
}

id coll_m_dict_object_enumerator(id self, SEL _cmd)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_ht_collect(coll_dict_of(self), NULL, &v);
	return coll_new_enum(self, &v);
}

id coll_m_all_keys(id self, SEL _cmd)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_ht_collect(coll_dict_of(self), &v, NULL);
	id r = coll_new_array(coll_c_array(), v.a, v.n);
	coll_vfree(&v);
	return objc_autorelease(r);
}

id coll_m_all_values(id self, SEL _cmd)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_ht_collect(coll_dict_of(self), NULL, &v);
	id r = coll_new_array(coll_c_array(), v.a, v.n);
	coll_vfree(&v);
	return objc_autorelease(r);
}

id coll_m_all_keys_for(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_vec ks = { 0 }, vs = { 0 }, out = { 0 };
	coll_entries(self, &ks, &vs);
	for (uint32_t i = 0; i < ks.n; i++)
		if (coll_equal(vs.a[i], o))
			coll_push(&out, ks.a[i]);
	id r = coll_new_array(coll_c_array(), out.a, out.n);
	coll_vfree(&ks);
	coll_vfree(&vs);
	coll_vfree(&out);
	return objc_autorelease(r);
}

id coll_m_objects_for_keys(id self, SEL _cmd, id keys, id marker)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_items(keys, &v);
	for (uint32_t i = 0; i < v.n; i++) {
		id x = coll_dict_get(self, v.a[i]);
		v.a[i] = x ? x : marker;
	}
	id r = coll_new_array(coll_c_array(), v.a, v.n);
	coll_vfree(&v);
	return objc_autorelease(r);
}

id coll_m_keys_sorted_by_value(id self, SEL _cmd, SEL sel)
{
	(void)_cmd;
	coll_vec ks = { 0 }, vs = { 0 };
	coll_entries(self, &ks, &vs);
	uint32_t *ord = coll_sorted_indices(vs.a, vs.n, sel);
	for (uint32_t i = 0; i < vs.n; i++)
		vs.a[i] = ks.a[ord[i]];
	id r = coll_new_array(coll_c_array(), vs.a, vs.n);
	free(ord);
	coll_vfree(&ks);
	coll_vfree(&vs);
	return objc_autorelease(r);
}

void coll_m_get_objects_keys(id self, SEL _cmd, void *vp, void *kp)
{
	(void)_cmd;
	coll_vec ks = { 0 }, vs = { 0 };
	coll_entries(self, &ks, &vs);
	if (vp && vs.n)
		memcpy(vp, vs.a, vs.n * sizeof(id));
	if (kp && ks.n)
		memcpy(kp, ks.a, ks.n * sizeof(id));
	coll_vfree(&ks);
	coll_vfree(&vs);
}

void coll_m_dict_enum_block(id self, SEL _cmd, id blk)
{
	(void)_cmd;
	coll_vec ks = { 0 }, vs = { 0 };
	coll_entries(self, &ks, &vs);
	uint32_t stop = 0;
	for (uint32_t i = 0; i < ks.n; i++) {
		BLOCK_CALL(blk, ks.a[i], vs.a[i], (uint32_t)(uintptr_t)&stop);
		if (stop & 0xff)
			break;
	}
	coll_vfree(&ks);
	coll_vfree(&vs);
}

/* the options are ignored (no concurrent enumeration) */
void coll_m_dict_enum_opts_block(id self, SEL _cmd, unsigned int opts, id blk)
{
	(void)opts;
	coll_m_dict_enum_block(self, _cmd, blk);
}

id coll_m_keys_passing(id self, SEL _cmd, id blk)
{
	(void)_cmd;
	coll_vec ks = { 0 }, vs = { 0 }, out = { 0 };
	coll_entries(self, &ks, &vs);
	uint32_t stop = 0;
	for (uint32_t i = 0; i < ks.n; i++) {
		if (BLOCK_CALL(blk, ks.a[i], vs.a[i], (uint32_t)(uintptr_t)&stop) & 0xff)
			coll_push(&out, ks.a[i]);
		if (stop & 0xff)
			break;
	}
	id r = coll_new_set(coll_c_set(), out.a, out.n, out.n);
	coll_vfree(&ks);
	coll_vfree(&vs);
	coll_vfree(&out);
	return objc_autorelease(r);
}

id coll_m_dict_copy(id self, SEL _cmd, void *zone)
{
	(void)_cmd;
	(void)zone;
	if (!coll_is_mdict(self))
		return objc_retain(self);
	coll_vec ks = { 0 }, vs = { 0 };
	coll_entries(self, &ks, &vs);
	id r = coll_new_dict(coll_c_dict(), ks.a, vs.a, ks.n, ks.n);
	coll_vfree(&ks);
	coll_vfree(&vs);
	return r;
}

id coll_m_dict_mutable_copy(id self, SEL _cmd, void *zone)
{
	(void)_cmd;
	(void)zone;
	coll_vec ks = { 0 }, vs = { 0 };
	coll_entries(self, &ks, &vs);
	id r = coll_new_dict(coll_c_mdict(), ks.a, vs.a, ks.n, ks.n);
	coll_vfree(&ks);
	coll_vfree(&vs);
	return r;
}

/* dictionaries enumerate their keys */
unsigned int coll_m_dict_fast(id self, SEL _cmd, void *sp, void *buf, unsigned int len)
{
	(void)_cmd;
	coll_ht *t = coll_dict_of(self);
	uint32_t n;
	const id *keys = coll_ht_keylist(t, &n);
	return coll_fast_enum(sp, buf, len, keys, n, coll_is_mdict(self) ? &t->mw : NULL);
}

/* .strings syntax: every key and value quoted, sorted by the keys' descriptions */
id coll_m_strings_format(id self, SEL _cmd)
{
	(void)_cmd;
	coll_vec ks = { 0 }, vs = { 0 }, descs = { 0 };
	coll_entries(self, &ks, &vs);
	for (uint32_t i = 0; i < ks.n; i++) {
		coll_sb t = { 0 };
		coll_sb_desc(&t, ks.a[i]);
		coll_push(&descs, coll_sb_string(&t));
	}
	uint32_t *ord = coll_sorted_indices(descs.a, descs.n, S("compare:"));
	coll_sb b = { 0 };
	for (uint32_t i = 0; i < ks.n; i++) {
		for (int part = 0; part < 2; part++) {
			coll_sb t = { 0 };
			coll_desc_in(&t, part ? vs.a[ord[i]] : ks.a[ord[i]], 0);
			int quoted = t.n && t.c[0] == '"';
			if (!quoted)
				coll_sb_ch(&b, '"');
			coll_sb_u16(&b, t.c, t.n);
			if (!quoted)
				coll_sb_ch(&b, '"');
			free(t.c);
			coll_sb_ascii(&b, part ? ";\n" : " = ");
		}
	}
	free(ord);
	coll_vfree(&ks);
	coll_vfree(&vs);
	coll_vfree(&descs);
	return coll_sb_string(&b);
}

/* ---- NSDictionary (NSFileAttributes) ---- */

uint64_t coll_m_file_size(id self, SEL _cmd)
{
	(void)_cmd;
	id v = coll_dict_get(self, nsstr_const("NSFileSize"));
	return v ? MSG64(v, S("unsignedLongLongValue")) : 0;
}

unsigned int coll_m_file_permissions(id self, SEL _cmd)
{
	(void)_cmd;
	id v = coll_dict_get(self, nsstr_const("NSFilePosixPermissions"));
	return v ? MSG(v, S("unsignedIntValue")) : 0;
}

/* -fileModificationDate, -fileCreationDate, -fileType, -fileOwnerAccountName */
id coll_m_file_attribute(id self, SEL _cmd)
{
	const char *s = sel_name(_cmd), *key = NULL;
	if (!strcmp(s, "fileModificationDate"))
		key = "NSFileModificationDate";
	else if (!strcmp(s, "fileCreationDate"))
		key = "NSFileCreationDate";
	else if (!strcmp(s, "fileType"))
		key = "NSFileType";
	else if (!strcmp(s, "fileOwnerAccountName"))
		key = "NSFileOwnerAccountName";
	return key ? coll_dict_get(self, nsstr_const(key)) : 0;
}

/* =========================================================================================
 * NSMutableDictionary
 */

static coll_ht *coll_mut_dict(id self)
{
	coll_ht *t = coll_dict_of(self);
	coll_ht_bump(t);
	return t;
}

id coll_m_dict_with_capacity(id self, SEL _cmd, unsigned int n)
{
	(void)_cmd;
	return objc_autorelease(coll_new_dict(self, NULL, NULL, 0, n));
}

id coll_m_dict_init_capacity(id self, SEL _cmd, unsigned int n)
{
	(void)_cmd;
	return coll_init_dict(self, NULL, NULL, 0, n);
}

void coll_m_set_object_for_key(id self, SEL _cmd, id v, id k)
{
	(void)_cmd;
	if (!v)
		coll_raise(COLL_INVALID, "*** -[%s setObject:forKey:]: object cannot be nil (key: %s)", coll_dname(self),
		           coll_desc_utf8(k));
	if (!k)
		coll_raise(COLL_INVALID, "*** -[%s setObject:forKey:]: key cannot be nil", coll_dname(self));
	coll_dict_put(coll_mut_dict(self), k, v);
}

/* nil removes (iOS 7) */
void coll_m_set_object_subscript(id self, SEL _cmd, id v, id k)
{
	(void)_cmd;
	if (!k)
		coll_raise(COLL_INVALID, "*** -[%s setObject:forKeyedSubscript:]: key cannot be nil", coll_dname(self));
	if (!v)
		coll_dict_remove(coll_mut_dict(self), k);
	else
		coll_dict_put(coll_mut_dict(self), k, v);
}

void coll_m_dict_set_value(id self, SEL _cmd, id v, id k)
{
	(void)_cmd;
	if (!k)
		coll_raise(COLL_INVALID, "*** -[%s setObject:forKey:]: key cannot be nil", coll_dname(self));
	if (!v)
		coll_dict_remove(coll_mut_dict(self), k);
	else
		coll_dict_put(coll_mut_dict(self), k, v);
}

void coll_m_remove_for_key(id self, SEL _cmd, id k)
{
	(void)_cmd;
	if (!k)
		coll_raise(COLL_INVALID, "*** -[%s removeObjectForKey:]: key cannot be nil", coll_dname(self));
	coll_dict_remove(coll_mut_dict(self), k);
}

void coll_m_dict_remove_all(id self, SEL _cmd)
{
	(void)_cmd;
	coll_clear_table(coll_mut_dict(self));
}

void coll_m_remove_for_keys(id self, SEL _cmd, id keys)
{
	(void)_cmd;
	coll_ht *t = coll_mut_dict(self);
	coll_vec v = { 0 };
	coll_items(keys, &v);
	for (uint32_t i = 0; i < v.n; i++)
		coll_dict_remove(t, v.a[i]);
	coll_vfree(&v);
}

void coll_m_add_entries(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_vec ks = { 0 }, vs = { 0 };
	coll_entries(o, &ks, &vs);
	coll_ht *t = coll_mut_dict(self);
	for (uint32_t i = 0; i < ks.n; i++)
		coll_dict_put(t, ks.a[i], vs.a[i]);
	coll_vfree(&ks);
	coll_vfree(&vs);
}

void coll_m_set_dictionary(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_vec ks = { 0 }, vs = { 0 };
	coll_entries(o, &ks, &vs);
	coll_retain_all(ks.a, ks.n);
	coll_retain_all(vs.a, vs.n);
	coll_ht *t = coll_mut_dict(self);
	coll_clear_table(t);
	for (uint32_t i = 0; i < ks.n; i++)
		coll_dict_put(t, ks.a[i], vs.a[i]);
	coll_release_all(ks.a, ks.n);
	coll_release_all(vs.a, vs.n);
	coll_vfree(&ks);
	coll_vfree(&vs);
}

/* =========================================================================================
 * NSSet
 */

static int coll_is_mset(id o) { return objc_is_kind(o, coll_c_mset()); }

static id coll_set_from(id self, int init, const id *items, uint32_t n)
{
	return init ? coll_init_set(self, items, n, n) : objc_autorelease(coll_new_set(self, items, n, n));
}

static id coll_set_items_of(id self, int init, id o)
{
	coll_vec v = { 0 };
	coll_items(o, &v);
	id r = coll_set_from(self, init, v.a, v.n);
	coll_vfree(&v);
	return r;
}

id coll_m_set(id self, SEL _cmd)
{
	(void)_cmd;
	return objc_autorelease(coll_new_set(self, NULL, 0, 0));
}

id coll_m_set_with_object(id self, SEL _cmd, id o)
{
	(void)_cmd;
	if (!o)
		coll_raise(COLL_INVALID, "*** -[NSSet initWithObjects:count:]: attempt to insert nil object from objects[0]");
	return objc_autorelease(coll_new_set(self, &o, 1, 1));
}

id coll_m_set_with_objects(id self, SEL _cmd, const uint32_t *va)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_nil_list(va, &v);
	id r = coll_set_from(self, 0, v.a, v.n);
	coll_vfree(&v);
	return r;
}

id coll_m_set_with_objects_count(id self, SEL _cmd, void *p, unsigned int n)
{
	(void)_cmd;
	return coll_set_from(self, 0, coll_check_objs(p, n, "initWithObjects:count:"), n);
}

/* +setWithArray: and +setWithSet: */
id coll_m_set_with_items(id self, SEL _cmd, id o)
{
	(void)_cmd;
	return coll_set_items_of(self, 0, o);
}

id coll_m_set_init(id self, SEL _cmd)
{
	(void)_cmd;
	return coll_init_set(self, NULL, 0, 0);
}

id coll_m_set_init_objects(id self, SEL _cmd, const uint32_t *va)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_nil_list(va, &v);
	coll_init_set(self, v.a, v.n, v.n);
	coll_vfree(&v);
	return self;
}

id coll_m_set_init_objects_count(id self, SEL _cmd, void *p, unsigned int n)
{
	(void)_cmd;
	return coll_set_from(self, 1, coll_check_objs(p, n, "initWithObjects:count:"), n);
}

/* -initWithArray: and -initWithSet: */
id coll_m_set_init_items(id self, SEL _cmd, id o)
{
	(void)_cmd;
	return coll_set_items_of(self, 1, o);
}

/* copied members are released once the set holds them */
id coll_m_set_init_set_copy(id self, SEL _cmd, id o, signed char copy)
{
	if (!copy)
		return coll_m_set_init_items(self, _cmd, o);
	coll_vec v = { 0 };
	coll_items(o, &v);
	for (uint32_t i = 0; i < v.n; i++)
		v.a[i] = MSG(v.a[i], S("copyWithZone:"), 0);
	coll_init_set(self, v.a, v.n, v.n);
	coll_release_all(v.a, v.n);
	coll_vfree(&v);
	return self;
}

void coll_m_set_dealloc(id self, SEL _cmd)
{
	coll_table_dealloc(self);
	SUPER("NSSet", self, _cmd);
}

id coll_m_member(id self, SEL _cmd, id o)
{
	(void)_cmd;
	if (!o)
		return 0;
	coll_ht *t = coll_set_of(self);
	int i = coll_ht_find(t, o, coll_hash(o));
	return i < 0 ? 0 : t->keys[i];
}

signed char coll_m_set_contains(id self, SEL _cmd, id o)
{
	(void)_cmd;
	return o && coll_in_set(coll_set_of(self), o);
}

id coll_m_any_object(id self, SEL _cmd)
{
	(void)_cmd;
	coll_ht *t = coll_set_of(self);
	uint32_t size = COLL_SIZES[t->idx];
	for (uint32_t i = 0; i < size; i++)
		if (t->keys[i] > COLL_DEL)
			return t->keys[i];
	return 0;
}

id coll_m_all_objects(id self, SEL _cmd)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_ht_collect(coll_set_of(self), &v, NULL);
	id r = coll_new_array(coll_c_array(), v.a, v.n);
	coll_vfree(&v);
	return objc_autorelease(r);
}

id coll_m_set_enumerator(id self, SEL _cmd)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_ht_collect(coll_set_of(self), &v, NULL);
	return coll_new_enum(self, &v);
}

signed char coll_m_is_subset(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_ht *to = coll_ht_peek(o);
	coll_vec v = { 0 };
	coll_items(self, &v);
	int r = 1;
	for (uint32_t i = 0; r && i < v.n; i++)
		r = coll_in_set(to, v.a[i]);
	coll_vfree(&v);
	return (signed char)r;
}

signed char coll_m_intersects(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_ht *t = coll_set_of(self);
	coll_vec v = { 0 };
	coll_items(o, &v);
	int r = 0;
	for (uint32_t i = 0; !r && i < v.n; i++)
		r = coll_in_set(t, v.a[i]);
	coll_vfree(&v);
	return (signed char)r;
}

id coll_m_set_copy(id self, SEL _cmd, void *zone)
{
	(void)_cmd;
	(void)zone;
	if (!coll_is_mset(self))
		return objc_retain(self);
	coll_vec v = { 0 };
	coll_items(self, &v);
	id r = coll_new_set(coll_c_set(), v.a, v.n, v.n);
	coll_vfree(&v);
	return r;
}

id coll_m_set_mutable_copy(id self, SEL _cmd, void *zone)
{
	(void)_cmd;
	(void)zone;
	coll_vec v = { 0 };
	coll_items(self, &v);
	id r = coll_new_set(coll_c_mset(), v.a, v.n, v.n);
	coll_vfree(&v);
	return r;
}

unsigned int coll_m_set_fast(id self, SEL _cmd, void *sp, void *buf, unsigned int len)
{
	(void)_cmd;
	coll_ht *t = coll_set_of(self);
	uint32_t n;
	const id *keys = coll_ht_keylist(t, &n);
	return coll_fast_enum(sp, buf, len, keys, n, coll_is_mset(self) ? &t->mw : NULL);
}

id coll_m_set_adding(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_items(self, &v);
	if (!o)
		coll_raise(COLL_INVALID, "*** -[__NSPlaceholderSet initWithObjects:count:]: attempt to insert nil object from "
		           "objects[%u]", (unsigned)v.n);
	coll_push(&v, o);
	id r = coll_new_set(coll_c_set(), v.a, v.n, v.n);
	coll_vfree(&v);
	return objc_autorelease(r);
}

/* -setByAddingObjectsFromArray: and -setByAddingObjectsFromSet: */
id coll_m_set_adding_items(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_items(self, &v);
	coll_items(o, &v);
	id r = coll_new_set(coll_c_set(), v.a, v.n, v.n);
	coll_vfree(&v);
	return objc_autorelease(r);
}

void coll_m_set_enum_block(id self, SEL _cmd, id blk)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_items(self, &v);
	uint32_t stop = 0;
	for (uint32_t i = 0; i < v.n; i++) {
		BLOCK_CALL(blk, v.a[i], (uint32_t)(uintptr_t)&stop);
		if (stop & 0xff)
			break;
	}
	coll_vfree(&v);
}

id coll_m_set_value_for_key(id self, SEL _cmd, id key)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_items(self, &v);
	for (uint32_t i = 0; i < v.n; i++) {
		id x = MSG(v.a[i], S("valueForKey:"), key);
		v.a[i] = x ? x : coll_null();
	}
	id r = coll_new_set(coll_c_set(), v.a, v.n, v.n);
	coll_vfree(&v);
	return objc_autorelease(r);
}

/* =========================================================================================
 * NSMutableSet
 */

static coll_ht *coll_mut_set(id self)
{
	coll_ht *t = coll_set_of(self);
	coll_ht_bump(t);
	return t;
}

id coll_m_set_with_capacity(id self, SEL _cmd, unsigned int n)
{
	(void)_cmd;
	return objc_autorelease(coll_new_set(self, NULL, 0, n));
}

id coll_m_set_init_capacity(id self, SEL _cmd, unsigned int n)
{
	(void)_cmd;
	return coll_init_set(self, NULL, 0, n);
}

void coll_m_set_add(id self, SEL _cmd, id o)
{
	(void)_cmd;
	if (!o)
		coll_raise(COLL_INVALID, "*** -[__NSSetM addObject:]: object cannot be nil");
	coll_set_put(coll_mut_set(self), o);
}

void coll_m_set_remove(id self, SEL _cmd, id o)
{
	(void)_cmd;
	if (o)
		coll_set_remove(coll_mut_set(self), o);
}

void coll_m_set_remove_all(id self, SEL _cmd)
{
	(void)_cmd;
	coll_clear_table(coll_mut_set(self));
}

/* -addObjectsFromArray: and -unionSet: */
void coll_m_set_union(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_items(o, &v);
	coll_ht *t = coll_mut_set(self);
	for (uint32_t i = 0; i < v.n; i++)
		coll_set_put(t, v.a[i]);
	coll_vfree(&v);
}

void coll_m_set_minus(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_items(o, &v);
	coll_ht *t = coll_mut_set(self);
	for (uint32_t i = 0; i < v.n; i++)
		coll_set_remove(t, v.a[i]);
	coll_vfree(&v);
}

void coll_m_set_intersect(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_ht *to = coll_ht_peek(o);
	coll_ht *t = coll_mut_set(self);
	coll_vec v = { 0 };
	coll_ht_collect(t, &v, NULL);
	for (uint32_t i = 0; i < v.n; i++)
		if (!coll_in_set(to, v.a[i]))
			coll_set_remove(t, v.a[i]);
	coll_vfree(&v);
}

void coll_m_set_set(id self, SEL _cmd, id o)
{
	(void)_cmd;
	coll_vec v = { 0 };
	coll_items(o, &v);
	coll_retain_all(v.a, v.n);
	coll_ht *t = coll_mut_set(self);
	coll_clear_table(t);
	for (uint32_t i = 0; i < v.n; i++)
		coll_set_put(t, v.a[i]);
	coll_release_all(v.a, v.n);
	coll_vfree(&v);
}

/* =========================================================================================
 * NSEnumerator (a snapshot of the items; the collection is retained)
 */

id coll_m_next_object(id self, SEL _cmd)
{
	(void)_cmd;
	coll_en *e = coll_en_state(self);
	return e && e->i < e->n ? e->items[e->i++] : 0;
}

id coll_m_enum_all_objects(id self, SEL _cmd)
{
	(void)_cmd;
	coll_en *e = coll_en_state(self);
	if (!e)
		return objc_autorelease(coll_new_array(coll_c_array(), NULL, 0));
	id r = coll_new_array(coll_c_array(), e->items + e->i, e->n - e->i);
	e->i = e->n;
	return objc_autorelease(r);
}

/* the enumerator moves on as it hands out its items; state becomes 1 */
unsigned int coll_m_enum_fast(id self, SEL _cmd, void *sp_, void *buf_, unsigned int len)
{
	(void)_cmd;
	coll_en *e = coll_en_state(self);
	if (!e)
		return 0;
	uint32_t *sp = sp_;
	id *buf = buf_;
	if (sp[0] == 0)
		sp[2] = (uint32_t)(uintptr_t)&coll_static_mw;
	uint32_t n = e->n - e->i;
	if (n > len)
		n = len;
	for (uint32_t i = 0; i < n; i++)
		buf[i] = e->items[e->i + i];
	e->i += n;
	sp[1] = (uint32_t)(uintptr_t)buf;
	sp[0] = 1;
	return n;
}

void coll_m_enum_dealloc(id self, SEL _cmd)
{
	coll_en *e = coll_en_state(self);
	if (e && e->owner) {
		id o = e->owner;
		e->owner = 0;
		objc_release(o);
	}
	SUPER("NSEnumerator", self, _cmd);
}
