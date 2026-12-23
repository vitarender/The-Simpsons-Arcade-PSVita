/* Lookup and dispatch of the generated import table (imports.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle_types.h"
#include "imports.h"
#include "log.h"
#include "macho.h"
#include "sys/hle_lock.h"

static int *order;         /* table indices sorted by name */
static uint32_t *calls;    /* calls of each missing import */

static int cmp_order(const void *a, const void *b)
{
	return strcmp(import_table[*(const int *)a].name, import_table[*(const int *)b].name);
}

static int cmp_key(const void *key, const void *elem)
{
	return strcmp((const char *)key, import_table[*(const int *)elem].name);
}

void imports_init(void)
{
	order = malloc(import_count * sizeof(*order));
	calls = calloc(import_count, sizeof(*calls));
	for (int i = 0; i < import_count; i++)
		order[i] = i;
	qsort(order, import_count, sizeof(*order), cmp_order);
}

#define MAX_REGISTERED 64
static struct { const char *name; uintptr_t addr; } registered[MAX_REGISTERED];
static int nregistered;
static import_resolver resolvers[8];
static int nresolvers;

void import_register(const char *name, uintptr_t addr)
{
	for (int i = 0; i < nregistered; i++)
		if (strcmp(registered[i].name, name) == 0) {
			registered[i].addr = addr;
			return;
		}
	if (nregistered == MAX_REGISTERED)
		return;
	registered[nregistered].name = name;
	registered[nregistered].addr = addr;
	nregistered++;
}

void import_add_resolver(import_resolver fn)
{
	if (nresolvers < (int)(sizeof(resolvers) / sizeof(resolvers[0])))
		resolvers[nresolvers++] = fn;
}

uintptr_t import_lookup(const char *name)
{
	for (int i = 0; i < nregistered; i++)
		if (strcmp(registered[i].name, name) == 0)
			return registered[i].addr;
	for (int i = 0; i < nresolvers; i++) {
		uintptr_t a = resolvers[i](name);
		if (a)
			return a;
	}
	const int *p = bsearch(name, order, import_count, sizeof(*order), cmp_key);
	return p ? import_table[*p].addr : 0;
}

uint64_t import_missing(int index, const uint32_t *w, uint32_t lr)
{
	(void)w;
	(void)lr;
	++calls[index];
	return 0;
}

int import_missing_called(void)
{
	int called = 0;
	for (int i = 0; i < import_count; i++)
		called += calls[i] != 0;
	return called;
}

void import_report(void)
{
}

/* ---- import hook for GL sprite batching ---- */

volatile int import_trace_on;
void (*import_call_hook)(int index, const uint32_t *w);

void import_trace(int kind, int index, const uint32_t *w, uint32_t lr)
{
	(void)lr;
	if ((import_trace_on & IMPORT_HOOK) && kind == 0 && import_call_hook)
		import_call_hook(index, w);
}

/* ---- HLE lock at the guest/host boundary (sys/hle_lock.h) ---- */

typedef uint64_t (*adapter_fn)(const uint32_t *w, uint32_t lr);
uint64_t guest_call_raw(uintptr_t fn, const uint32_t *words, int nwords);

uint64_t import_dispatch(const uint32_t *w, uint32_t lr, adapter_fn adapter)
{
	hle_enter();
	uint64_t r = adapter(w, lr);
	hle_leave();
	return r;
}

uint64_t import_dispatch_nolock(const uint32_t *w, uint32_t lr, adapter_fn adapter)
{
	return adapter(w, lr);
}

uint64_t guest_call(uintptr_t fn, const uint32_t *words, int nwords)
{
	int d = hle_release_all();
	uint64_t r = guest_call_raw(fn, words, nwords);
	hle_reacquire(d);
	return r;
}

uint64_t guest_call_n(uintptr_t fn, const uint32_t *args, int n)
{
	uint32_t w[16] = { 0 };
	if (n > 16)
		n = 16;
	memcpy(w, args, n * sizeof(*w));
	return guest_call(fn, w, n < 4 ? 4 : n);
}
