/*
 * Mach-O loader for simpsons3_iphone_en: the segments go into
 * kubridge memory blocks at link address + SLIDE, because the Vita cannot map
 * memory at the link address (0x1000). The image is not PIE: an offline
 * relocation table applies the slide. Every bind record is resolved eagerly
 * against the import table (imports.h) or, for weak and self binds, the
 * image's own exports.
 */
#ifndef MACHO_H
#define MACHO_H

#include <stddef.h>
#include <stdint.h>

/* runtime address = link address + SLIDE: __TEXT at 0x98001000, __DATA ends
 * at 0x980e3000. Its low 16 bits must be 0 (tools/reloc_scan.py patches only
 * the movt half of the movw/movt pairs) and it must match the table's. It is
 * high enough that the newlib heap (from 0x81000000, main.c) never reaches it. */
#define SLIDE 0x98000000u

typedef struct {
	uintptr_t slide;                     /* runtime address = link address + slide */
	uintptr_t text_start, text_end;      /* runtime range of __TEXT */
	uintptr_t data_start, data_end;      /* runtime range of __DATA */
	uintptr_t main_addr;                 /* runtime, Thumb bit set when Thumb */
	const uint32_t *init_funcs;          /* __mod_init_func: runtime pointers */
	int ninit;
	int relocs, rebases, binds, lazy_binds, weak_binds, self_binds;
	int unresolved;                      /* bind names not in the import table */
} macho_image;

extern macho_image g_image;

/* Load `path` (simpsons3_iphone_en). Returns 0, or -1 with `err` set. */
int macho_load(const char *path, macho_image *img, char *err, size_t errlen);

/* "sub_c1e4+0x10" / "_main+0x8" (link addresses) for an address inside the
 * image, "host 0x..." otherwise. */
const char *macho_describe(uintptr_t addr, char *buf, size_t len);

/* Runtime address of a symbol the image exports or defines in its symbol
 * table (Thumb bit set for Thumb functions), or 0. */
uintptr_t macho_symbol(const char *name);

/* Section of the image by name ("__DATA,__mod_init_func"): runtime address and size, or 0. */
uintptr_t macho_section(const char *segsect, uint32_t *size);

#endif
