/*
 * Internals of the Objective-C runtime (objc.h), shared by runtime.c,
 * image.c, root.c, blocks.c, cfuncs.c and msgsend.S.
 *
 * Every class and metaclass has a cls_info. Its address is stored in the
 * class_t's cache field (+8), which iOS's runtime owns and the game never
 * reads, so objc_msgSend gets from an object to its method cache with three
 * loads: isa, isa->cache (cls_info), cls_info->cache.
 */
#ifndef OBJC_INTERNAL_H
#define OBJC_INTERNAL_H

#include <stdint.h>

#include "objc.h"

/* ---- simple open-addressing maps ------------------------------------------ */

typedef struct { const char *key; uintptr_t val; } strmap_entry;
typedef struct { strmap_entry *e; uint32_t mask, used; } strmap;
uintptr_t strmap_get(const strmap *m, const char *key);           /* 0 when absent */
void strmap_put(strmap *m, const char *key, uintptr_t val);        /* key is not copied */

typedef struct { uint32_t key; uintptr_t val; } u32map_entry;
typedef struct { u32map_entry *e; uint32_t mask, used; } u32map;  /* key 0 is not allowed */
uintptr_t u32map_get(const u32map *m, uint32_t key);
void u32map_put(u32map *m, uint32_t key, uintptr_t val);
void u32map_del(u32map *m, uint32_t key);

/* ---- method caches (msgsend.S reads them) ------------------------------- */

typedef struct { SEL sel; uintptr_t imp; } cache_entry;
/* e[mask + 1] is a sentinel {1, &e[0]} that sends the probe back to the start;
 * a free slot has sel 0, and at most 3/4 of the slots are used. */
typedef struct { uint32_t mask, used; cache_entry e[]; } method_cache;

/* ---- methods and classes ------------------------------------------------ */

enum { PRIO_BASE = 0, PRIO_CATEGORY = 1, PRIO_HLE = 2 };

typedef struct {
	SEL sel;               /* canonical */
	uintptr_t imp;
	const char *types;
	uint8_t prio;
	uint8_t hle;
	uint16_t stret_size;   /* struct result size (HLE methods), 0 when unknown */
	uintptr_t list;        /* native: the method_list_t it came from */
} method_rec;

#define CLS_MAGIC 0xc1a55e5u

typedef struct cls_info {
	method_cache *cache;   /* +0: read by msgsend.S */
	uint32_t magic;        /* CLS_MAGIC */
	Class addr;            /* class_t */
	const char *name;
	struct cls_info *super;
	struct cls_info *meta; /* classes: the metaclass */
	struct cls_info *cls;  /* metaclasses: the class; classes: itself */
	uint8_t is_meta, native, stub, init_state;   /* init_state: 0 none, 1 running, 2 done */
	uint32_t size, instance_start;
	uintptr_t ro;          /* class_ro_t */
	method_rec *methods;   /* own methods, open addressing by SEL */
	uint32_t mmask, mused;
	const char **protocols;
	int nprotocols;
	uintptr_t ivars;       /* ivar_list_t (native classes), 0 otherwise */
	uintptr_t *cxx_ctors, *cxx_dtors;   /* native IMPs: base class first / derived first */
	int nctors, ndtors, cxx_known;
	int str_kind;          /* -1 unknown, 1 NSString or a subclass, 0 not */
} cls_info;

extern cls_info objc_empty_info;     /* what __objc_empty_cache points at */
extern Class objc_const_string_class;

/* cls_info of a class_t; NULL when the address is not a realized class */
cls_info *objc_info(Class c);
cls_info *objc_info_by_name(const char *name);
/* New cls_info pair for a class_t / metaclass that exist in memory. */
cls_info *objc_register_class(Class cls, Class meta, const char *name, cls_info *super, int native);
void objc_add_method(cls_info *ci, SEL sel, uintptr_t imp, const char *types, int prio, int hle, uintptr_t list,
                     int stret_size);
method_rec *objc_find_method(cls_info *ci, SEL sel);   /* walks the superclasses */
void objc_flush_caches(void);
void objc_record_stret(SEL sel, int size);
void objc_add_protocol_name(cls_info *ci, const char *name);
void objc_register_protocol(uintptr_t proto, const char *name);
/* canonical SEL for a selector pointer from the image (registers its name) */
SEL objc_canon_sel(SEL sel);
void objc_install_pending_methods(void);

/* ---- objects ------------------------------------------------------------ */

typedef struct {
	uint32_t magic;          /* OBJ_MAGIC ^ object address */
	int32_t rc;              /* < 0: immortal; 0: deallocating */
	void *state;
	void (*state_free)(void *);
} obj_header;
#define OBJ_MAGIC 0x0b1ec700u
#define OBJ_HEADER(o) ((obj_header *)((uintptr_t)(o) - sizeof(obj_header)))
/* the header of an object we allocated, or NULL */
obj_header *objc_header(id obj);
id objc_alloc_bytes(Class c, uint32_t size);   /* objc_alloc with an explicit size */

/* ---- dispatch (msgsend.S) ------------------------------------------------ */

void objc_msgSend_asm(void);
void objc_msgSend_stret_asm(void);
void objc_msgSendSuper2_asm(void);
void objc_unknown_imp(void);
void objc_unknown_stret_imp(void);
/* C side of a cache miss: `saved` = r0-r3, r7, lr of the send; kind 0 msgSend,
 * 1 msgSend_stret, 2 msgSendSuper2 (r0 already the receiver); `cls` is where the lookup starts. */
uintptr_t objc_msg_lookup(uint32_t *saved, int kind, Class cls);
void objc_stret_nil(void *out, SEL sel);

/* setup of the other files */
void objc_root_init(void);
void objc_blocks_init(void);

#endif
