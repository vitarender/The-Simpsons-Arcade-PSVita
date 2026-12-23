/*
 * Objective-C 2.0 (32-bit MRC) runtime interface.
 */
#ifndef OBJC_H
#define OBJC_H

#include <stddef.h>
#include <stdint.h>

#include "hle_types.h"
#include "imports.h"

/* ---- selectors ---------------------------------------------------------- */

/* Canonical selector of a name (interned; selectors of the image are uniqued
 * against the same table when it is loaded). */
SEL sel_get(const char *name);
/* A selector is the address of its name. */
static inline const char *sel_name(SEL sel) { return sel ? (const char *)(uintptr_t)sel : "(null)"; }
/* Cached canonical selector of a literal name: S("initWithFrame:") */
#define S(name) ({ static SEL s_sel_; s_sel_ ? s_sel_ : (s_sel_ = sel_get(name)); })

/* ---- classes ------------------------------------------------------------ */

Class objc_class(const char *name);          /* 0 when unknown */
/* Cached class of a literal name: CLS("UIView") */
#define CLS(name) ({ static Class s_cls_; s_cls_ ? s_cls_ : (s_cls_ = objc_class(name)); })
const char *class_name(Class c);             /* also for metaclasses; "?" when not a class */
static inline Class object_class(id obj) { return obj ? *(const uint32_t *)(uintptr_t)obj : 0; }
const char *object_class_name(id obj);       /* "nil" for nil */
Class class_super(Class c);
Class class_meta(Class c);                   /* metaclass of a class */
int class_is_meta(Class c);
int class_is_subclass(Class c, Class of);    /* c == of, or inherits from it */
int objc_is_kind(id obj, Class c);           /* [obj isKindOfClass:c] */
int objc_responds(id obj, SEL sel);
/* IMP that instances of `c` run for `sel` (+initialize sent first), or 0 when none. */
uintptr_t class_lookup(Class c, SEL sel);
/* Type encoding of the method instances of `c` run for `sel`, or NULL. */
const char *class_method_types(Class c, SEL sel);
/* Byte offset of an ivar of a class or its superclasses (game classes only), or -1. */
int class_ivar_offset(Class c, const char *name);
int class_conforms(Class c, const char *protocol);
uintptr_t objc_protocol(const char *name);   /* protocol_t of a name (made when needed) */
const char *objc_protocol_name(uintptr_t proto);
/* New empty HLE class at run time (a stub for an unknown imported class). */
Class objc_define_class(const char *name, const char *super);

/* ---- objects ------------------------------------------------------------ */

/* New instance of `c`, retain count 1, zeroed, .cxx_construct run. */
id objc_alloc(Class c);
/* object_dispose: .cxx_destruct, the HLE state, the memory. -[NSObject dealloc]. */
void objc_dispose(id obj);
id objc_retain(id obj);                      /* real messages when a class overrides them */
void objc_release(id obj);
id objc_autorelease(id obj);
uint32_t objc_retain_count(id obj);          /* 0xffffffff when immortal */
void objc_make_immortal(id obj);
/* HLE state of an object: one pointer, freed with `fr` (may be NULL) by objc_dispose. */
void *objc_state(id obj);
void objc_set_state(id obj, void *state, void (*fr)(void *));

/* ---- autorelease pools -------------------------------------------------- */

uint32_t objc_pool_push(void);
/* Releases, newest first, what was autoreleased since the matching push. */
void objc_pool_pop(uint32_t token);
/* The calling thread ends: its pools are drained (sys/threads.c). */
void objc_thread_end(void);

/* ---- messages from C ---------------------------------------------------- */

/* [self sel args...] with the iOS argument words: r0:r1 of the result (a
 * float result is the low word's bits, a double both words). nil gives 0. */
uint64_t objc_msgv(id self, SEL sel, const uint32_t *args, int n);
/* Struct result through `out` (objc_msgSend_stret); nil zero-fills `size` bytes. */
void objc_msgv_stret(void *out, int size, id self, SEL sel, const uint32_t *args, int n);
/* [super sel args...] from a method of class `cur` (its metaclass for a + method). */
uint64_t objc_msgv_super(Class cur, id self, SEL sel, const uint32_t *args, int n);

static inline uint32_t f2w(float f) { union { float f; uint32_t u; } c = { .f = f }; return c.u; }
static inline float w2f(uint32_t w) { union { uint32_t u; float f; } c = { .u = w }; return c.f; }
static inline uint32_t d_lo(double d) { union { double d; uint64_t u; } c = { .d = d }; return (uint32_t)c.u; }
static inline uint32_t d_hi(double d) { union { double d; uint64_t u; } c = { .d = d }; return (uint32_t)(c.u >> 32); }
static inline double w2d(uint64_t u) { union { uint64_t u; double d; } c = { .u = u }; return c.d; }

#define OBJC_ARGS_(...) ((const uint32_t[]){ 0, ##__VA_ARGS__ } + 1)
#define OBJC_NARGS_(...) ((int)(sizeof((const uint32_t[]){ 0, ##__VA_ARGS__ }) / 4) - 1)
/* MSG(obj, S("setTag:"), 3): r0 of [obj sel ...] as uint32_t */
#define MSG(self, sel, ...) ({ (uint32_t)objc_msgv((self), (sel), OBJC_ARGS_(__VA_ARGS__), OBJC_NARGS_(__VA_ARGS__)); })
#define MSG64(self, sel, ...) objc_msgv((self), (sel), OBJC_ARGS_(__VA_ARGS__), OBJC_NARGS_(__VA_ARGS__))
#define MSGF(self, sel, ...) w2f(MSG(self, sel, ##__VA_ARGS__))
#define MSGD(self, sel, ...) w2d(MSG64(self, sel, ##__VA_ARGS__))
/* MSG_STRET(&rect, obj, S("frame")) */
#define MSG_STRET(out, self, sel, ...) objc_msgv_stret((out), (int)sizeof(*(out)), (self), (sel), OBJC_ARGS_(__VA_ARGS__), OBJC_NARGS_(__VA_ARGS__))
/* SUPER("UIView", self, _cmd, ...) from an instance method of the HLE class UIView */
#define SUPER(clsname, self, sel, ...) ({ (uint32_t)objc_msgv_super(CLS(clsname), (self), (sel), OBJC_ARGS_(__VA_ARGS__), OBJC_NARGS_(__VA_ARGS__)); })
/* words of struct and double arguments */
#define W_POINT(p) f2w((p).x), f2w((p).y)
#define W_SIZE(s) f2w((s).width), f2w((s).height)
#define W_RECT(r) f2w((r).origin.x), f2w((r).origin.y), f2w((r).size.width), f2w((r).size.height)
#define W_DOUBLE(d) d_lo(d), d_hi(d)

/* ---- strings (root classes; Foundation adds the rest of NSString) ------- */

/* State of every NSString: UTF-16 like NSString, so lengths and indices map
 * directly. CFString literals get one on first use (immortal, cached). */
typedef struct {
	uint16_t *chars;
	uint32_t len, cap;
	char *utf8;          /* UTF-8 cache made by nsstr_utf8, dropped on changes */
} nsstr_state;

int nsstr_is(id obj);                                   /* NSString or a subclass */
nsstr_state *nsstr_state_of(id s);                      /* NULL when not a string */
const uint16_t *nsstr_chars(id s, uint32_t *len);       /* UTF-16; NULL when not a string */
const char *nsstr_utf8(id s);                           /* NULL when not a string; valid while s lives */
id nsstr_new_u16(const uint16_t *chars, uint32_t n, int mutable_);   /* +1 */
id nsstr_new(const char *utf8);                         /* +1 NSString */
id nsstr(const char *utf8);                             /* autoreleased NSString; NULL gives nil */
id nsstr_const(const char *utf8);                       /* immortal, uniqued (HLE constants) */
/* Replace the contents of a (mutable) string. */
void nsstr_set(id s, const uint16_t *chars, uint32_t n);
uint32_t nsstr_hash(const uint16_t *chars, uint32_t n); /* CFStringHashCharacters */
/* UTF-8 <-> UTF-16 (malloc'ed, NUL-terminated results; bad UTF-8 bytes give U+FFFD) */
uint16_t *utf8_to_u16(const char *s, size_t n, uint32_t *out_len);
char *u16_to_utf8(const uint16_t *s, uint32_t n);

/* ---- blocks ------------------------------------------------------------- */

/* block(args...): its invoke (at +12) gets (block, args...) */
uint64_t objc_block_call(id block, const uint32_t *args, int n);
#define BLOCK_CALL(block, ...) objc_block_call((block), OBJC_ARGS_(__VA_ARGS__), OBJC_NARGS_(__VA_ARGS__))
id objc_block_copy(id block);
void objc_block_release(id block);

/* ---- diagnostics -------------------------------------------------------- */

void objc_warn_once(const char *key, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void objc_fatal(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));

/* ---- setup (main.c) ----------------------------------------------------- */

void objc_init(void);        /* root classes, the HLE classes and methods; before macho_load */
void objc_load_image(void);  /* realize the image's metadata; after macho_load */

#endif
