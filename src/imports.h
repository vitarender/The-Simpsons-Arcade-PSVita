/*
 * Import table declarations. tools/gen_imports.py generates the table from
 * re/imports.txt and .def files: every function import is an ARM stub that
 * jumps to import_entry (abi.S) with its adapter in r12.
 */
#ifndef IMPORTS_H
#define IMPORTS_H

#include <stdint.h>

enum { IMPORT_FUNC = 1, IMPORT_DATA = 2, IMPORT_IMPLEMENTED = 4 };

typedef struct {
	const char *name;    /* Mach-O symbol name, with the leading '_' */
	uintptr_t addr;      /* stub (function) or host object (data) */
	uint32_t flags;
} import_def;

extern const import_def import_table[];
extern const int import_count;
extern const char *const import_libs[];

void imports_init(void);
uintptr_t import_lookup(const char *name);
void import_register(const char *name, uintptr_t addr);
typedef uintptr_t (*import_resolver)(const char *name);
void import_add_resolver(import_resolver fn);
uint64_t import_missing(int index, const uint32_t *w, uint32_t lr);
void import_report(void);

/* Import dispatch hook (used by gl/gles.c to flush batched sprite strips). */
extern volatile int import_trace_on;
enum { IMPORT_HOOK = 2 };
extern void (*import_call_hook)(int index, const uint32_t *w);
void import_trace(int kind, int index, const uint32_t *w, uint32_t lr);
int import_missing_called(void);

/* Call guest code (abi.S): `words` are the iOS argument words (r0-r3, then
 * stack), at least 4 entries; returns r0:r1. Saves r9. */
uint64_t guest_call(uintptr_t fn, const uint32_t *words, int nwords);

/* Convenience for up to 8 word arguments. */
uint64_t guest_call_n(uintptr_t fn, const uint32_t *args, int n);
#define GUEST_CALL(fn, ...) guest_call_n((uintptr_t)(fn), (const uint32_t[]){ __VA_ARGS__ }, \
	(int)(sizeof((const uint32_t[]){ __VA_ARGS__ }) / 4))

#endif
