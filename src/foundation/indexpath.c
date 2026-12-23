/*
 * NSIndexPath HLE.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "objc.h"

#define IXP_NOT_FOUND 0x7fffffffu

enum { IXP_TAG = 0x49585054 };

typedef struct {
	uint32_t tag;            /* IXP_TAG */
	uint32_t *ix;
	uint32_t n;
} ixp_st;

static void ixp_free(void *p)
{
	ixp_st *st = p;
	free(st->ix);
	free(st);
}

static Class ixp_class(void) { return CLS("NSIndexPath"); }

/* the indexes of an index path; none for anything else */
static const ixp_st *ixp_get(id o)
{
	static const ixp_st none = { IXP_TAG, NULL, 0 };
	if (objc_is_kind(o, ixp_class())) {
		const ixp_st *st = objc_state(o);
		if (st && st->tag == IXP_TAG)
			return st;
	}
	return &none;
}

static ixp_st *ixp_make(const uint32_t *ix, uint32_t n)
{
	ixp_st *st = malloc(sizeof(*st));
	st->tag = IXP_TAG;
	st->ix = malloc((n + 1) * sizeof(uint32_t));
	if (n)
		memcpy(st->ix, ix, n * sizeof(uint32_t));
	st->n = n;
	return st;
}

static id ixp_new(Class cls, const uint32_t *ix, uint32_t n)   /* autoreleased */
{
	id o = objc_alloc(cls);
	objc_set_state(o, ixp_make(ix, n), ixp_free);
	return objc_autorelease(o);
}

static id ixp_init(id self, const uint32_t *ix, uint32_t n)
{
	objc_set_state(self, ixp_make(ix, n), ixp_free);
	return self;
}

/* element by element, then the shorter path first */
static int ixp_compare(id a, id b)
{
	const ixp_st *x = ixp_get(a), *y = ixp_get(b);
	for (uint32_t i = 0; i < x->n && i < y->n; i++)
		if (x->ix[i] != y->ix[i])
			return x->ix[i] < y->ix[i] ? -1 : 1;
	return x->n < y->n ? -1 : x->n > y->n;
}

id ixp_m_with_index(id self, SEL _cmd, unsigned int i)
{
	(void)_cmd;
	uint32_t ix = i;
	return ixp_new(self, &ix, 1);
}

id ixp_m_with_indexes(id self, SEL _cmd, void *p, unsigned int n)
{
	(void)_cmd;
	return ixp_new(self, p, n);
}

/* +indexPathForRow:inSection: and +indexPathForItem:inSection: */
id ixp_m_for_row(id self, SEL _cmd, int row, int section)
{
	(void)_cmd;
	uint32_t ix[2] = { (uint32_t)section, (uint32_t)row };
	return ixp_new(self, ix, 2);
}

id ixp_m_init(id self, SEL _cmd)
{
	(void)_cmd;
	return ixp_init(self, NULL, 0);
}

id ixp_m_init_index(id self, SEL _cmd, unsigned int i)
{
	(void)_cmd;
	uint32_t ix = i;
	return ixp_init(self, &ix, 1);
}

id ixp_m_init_indexes(id self, SEL _cmd, void *p, unsigned int n)
{
	(void)_cmd;
	return ixp_init(self, p, n);
}

unsigned int ixp_m_length(id self, SEL _cmd)
{
	(void)_cmd;
	return ixp_get(self)->n;
}

unsigned int ixp_m_index_at(id self, SEL _cmd, unsigned int i)
{
	(void)_cmd;
	const ixp_st *st = ixp_get(self);
	return i < st->n ? st->ix[i] : IXP_NOT_FOUND;
}

id ixp_m_adding_index(id self, SEL _cmd, unsigned int i)
{
	(void)_cmd;
	const ixp_st *st = ixp_get(self);
	uint32_t *ix = malloc((st->n + 1) * sizeof(uint32_t));
	if (st->n)
		memcpy(ix, st->ix, st->n * sizeof(uint32_t));
	ix[st->n] = i;
	id r = ixp_new(ixp_class(), ix, st->n + 1);
	free(ix);
	return r;
}

id ixp_m_removing_last(id self, SEL _cmd)
{
	(void)_cmd;
	const ixp_st *st = ixp_get(self);
	return ixp_new(ixp_class(), st->ix, st->n ? st->n - 1 : 0);
}

void ixp_m_get_indexes(id self, SEL _cmd, void *p)
{
	(void)_cmd;
	const ixp_st *st = ixp_get(self);
	if (p && st->n)
		memcpy(p, st->ix, st->n * sizeof(uint32_t));
}

int ixp_m_section(id self, SEL _cmd)
{
	(void)_cmd;
	const ixp_st *st = ixp_get(self);
	return st->n > 0 ? (int)st->ix[0] : (int)IXP_NOT_FOUND;
}

/* -row and -item */
int ixp_m_row(id self, SEL _cmd)
{
	(void)_cmd;
	const ixp_st *st = ixp_get(self);
	return st->n > 1 ? (int)st->ix[1] : (int)IXP_NOT_FOUND;
}

int ixp_m_compare(id self, SEL _cmd, id o)
{
	(void)_cmd;
	return ixp_compare(self, o);
}

signed char ixp_m_is_equal(id self, SEL _cmd, id o)
{
	(void)_cmd;
	return self == o || (o && objc_is_kind(o, ixp_class()) && ixp_compare(self, o) == 0);
}

unsigned int ixp_m_hash(id self, SEL _cmd)
{
	(void)_cmd;
	const ixp_st *st = ixp_get(self);
	uint32_t h = st->n;
	for (uint32_t i = 0; i < st->n; i++)
		h = h * 31u + st->ix[i];
	return h;
}

id ixp_m_description(id self, SEL _cmd)
{
	(void)_cmd;
	const ixp_st *st = ixp_get(self);
	size_t size = 64 + (size_t)st->n * 14;
	char *buf = malloc(size);
	int k = snprintf(buf, size, "<NSIndexPath: 0x%x> {length = %u, path = ", (unsigned)self, (unsigned)st->n);
	for (uint32_t i = 0; i < st->n; i++)
		k += snprintf(buf + k, size - (size_t)k, i ? " - %u" : "%u", (unsigned)st->ix[i]);
	snprintf(buf + k, size - (size_t)k, "}");
	id r = nsstr(buf);
	free(buf);
	return r;
}

id ixp_m_copy(id self, SEL _cmd, void *zone)
{
	(void)_cmd;
	(void)zone;
	return objc_retain(self);
}
