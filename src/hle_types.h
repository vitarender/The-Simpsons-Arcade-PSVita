/*
 * Guest types shared by the HLE modules and the generated adapters
 * (tools/gen_imports.py). Guest and host share one 32-bit address space, so
 * objects, selectors and classes are plain 32-bit addresses; the structs have
 * the iOS armv7 layout (float CGFloat, 32-bit NSUInteger).
 */
#ifndef HLE_TYPES_H
#define HLE_TYPES_H

#include <stdint.h>

typedef uint32_t id;      /* any object, nil = 0 */
typedef uint32_t SEL;     /* canonical selector: address of its name */
typedef uint32_t Class;   /* class_t address */
typedef signed char BOOL;

typedef struct { float x, y; } CGPoint;
typedef struct { float width, height; } CGSize;
typedef struct { CGPoint origin; CGSize size; } CGRect;
typedef struct { uint32_t location, length; } NSRange;
typedef struct { float a, b, c, d, tx, ty; } CGAffineTransform;
typedef struct { float top, left, bottom, right; } UIEdgeInsets;

/* rows of the generated hle_classes[] / hle_methods[] (C and M lines of the .def files) */
typedef struct {
	const char *name;
	const char *super;       /* NULL for a root class */
	const char *protocols;   /* comma-separated, may be empty */
} hle_class_def;

typedef struct {
	const char *cls;
	const char *sel;
	int meta;                /* class method */
	uintptr_t imp;           /* stub into import_entry */
	const char *types;       /* Objective-C type encoding */
	int stret_size;          /* bytes of a struct result, 0 otherwise */
} hle_method_def;

extern const hle_class_def hle_classes[];
extern const int hle_class_count;
extern const hle_method_def hle_methods[];
extern const int hle_method_count;

/* I lines: run once by objc_init, after the HLE classes exist */
typedef void (*hle_init_fn)(void);
extern const hle_init_fn hle_inits[];
extern const int hle_init_count;

#endif
