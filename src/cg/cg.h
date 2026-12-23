/*
 * Internal C API shared across CoreGraphics, UIKit, and image codecs.
 */
#ifndef CG_H
#define CG_H

#include <stdint.h>

#include "objc.h"
#include "img/img.h"

/* ---- constants (CGImageAlphaInfo, CGBitmapInfo, CGBlendMode) -------------- */

enum {
	CG_ALPHA_NONE = 0, CG_ALPHA_PREMULTIPLIED_LAST = 1, CG_ALPHA_PREMULTIPLIED_FIRST = 2, CG_ALPHA_LAST = 3,
	CG_ALPHA_FIRST = 4, CG_ALPHA_NONE_SKIP_LAST = 5, CG_ALPHA_NONE_SKIP_FIRST = 6, CG_ALPHA_ONLY = 7,
};
#define CG_ALPHA_MASK 0x1fu
#define CG_FLOAT_COMPONENTS 0x100u
#define CG_ORDER_MASK 0x7000u
#define CG_ORDER_16LITTLE 0x1000u
#define CG_ORDER_32LITTLE 0x2000u
#define CG_ORDER_16BIG 0x3000u
#define CG_ORDER_32BIG 0x4000u

enum {
	CG_BLEND_NORMAL = 0, CG_BLEND_MULTIPLY, CG_BLEND_SCREEN, CG_BLEND_OVERLAY, CG_BLEND_DARKEN, CG_BLEND_LIGHTEN,
	CG_BLEND_COLOR_DODGE, CG_BLEND_COLOR_BURN, CG_BLEND_SOFT_LIGHT, CG_BLEND_HARD_LIGHT, CG_BLEND_DIFFERENCE,
	CG_BLEND_EXCLUSION, CG_BLEND_HUE, CG_BLEND_SATURATION, CG_BLEND_COLOR, CG_BLEND_LUMINOSITY,
	CG_BLEND_CLEAR, CG_BLEND_COPY, CG_BLEND_SOURCE_IN, CG_BLEND_SOURCE_OUT, CG_BLEND_SOURCE_ATOP,
	CG_BLEND_DESTINATION_OVER, CG_BLEND_DESTINATION_IN, CG_BLEND_DESTINATION_OUT, CG_BLEND_DESTINATION_ATOP,
	CG_BLEND_XOR, CG_BLEND_PLUS_DARKER, CG_BLEND_PLUS_LIGHTER,
};

/* color models: a color space's, or NONE for an alpha-only context */
enum { CG_MODEL_NONE = 0, CG_MODEL_GRAY = 1, CG_MODEL_RGB = 3 };

/* ---- state ----------------------------------------------------------------- */

/* Pixel layout of a bitmap context (cg.js pixelLayout):
 *   CG_KIND_RGB    r g b a byte offsets; premultiplied, or skip (opaque, X byte at `a`)
 *   CG_KIND_GRAY   one gray byte, opaque
 *   CG_KIND_ALPHA  one alpha byte */
enum { CG_KIND_RGB, CG_KIND_GRAY, CG_KIND_ALPHA };
typedef struct {
	int kind, bpp;
	int r, g, b, a;
	int premul, skip;
	int rgba;            /* byte order R G B A (canonical) */
} cg_layout;

/* A fill or stroke color: components clamped to 0..1 (float, as CGFloat).
 * has_gray: set for gray colors and the initial black (the web's `gray`
 * is null for RGB colors). */
typedef struct {
	float r, g, b, a, gray;
	int has_gray, model;
} cg_color;

typedef struct {
	CGAffineTransform ctm;
	cg_color fill, stroke;
	float line_width, miter_limit;
	int line_cap, line_join;   /* cap: 0 butt, 1 round, 2 square; join: 0 miter, 1 round, 2 bevel */
	double alpha;              /* double: -[UIImage drawInRect:blendMode:alpha:] multiplies it unrounded */
	int blend;
	int antialias, interpolation;
	int has_clip, clip[4];     /* memory pixels [x0, y0, x1, y1] */
	/* text (cg/cgfont.c): the CGFont is retained by every state that holds it */
	id font;
	float font_size;
	int text_mode;             /* CGTextDrawingMode: 0 fill, 1 stroke, 2 both, 3 invisible, 4-7 the same + clip */
	/* CGContextSetShadowWithColor: no shadow while the color is transparent;
	 * offset and blur in base space (device pixels, y up), whatever the CTM */
	cg_color shadow;
	float shadow_dx, shadow_dy, shadow_blur;
} cg_gstate;

typedef struct {
	double *pts;               /* device coordinates x, y, ... */
	int n, cap;                /* doubles used / allocated */
	int closed;
} cg_subpath;

typedef struct {
	id obj;
	uint8_t *data;
	int w, h, bpc, bpr;
	uint32_t info;
	cg_layout L;
	int model;                 /* of the color space (CG_MODEL_NONE: alpha only) */
	id space;                  /* retained */
	int owns;                  /* data was allocated by CGBitmapContextCreate */
	cg_gstate gs;
	cg_gstate *stack;
	int nstack, cap_stack;
	cg_subpath *path;
	int npath, cap_path;
	int has_cur;
	double cur[2];             /* current point, device coordinates */
	CGAffineTransform text_matrix;   /* not part of the graphics state (as in CG); tx, ty: the text position */
} cg_ctx;

/* CGImage pixels, RGBA8 row 0 at the top; produced lazily in the missing form.
 * For an opaque image pm == rgba (one buffer). */
typedef struct {
	int w, h;
	uint8_t *rgba;             /* straight alpha, or NULL */
	uint8_t *pm;               /* premultiplied, or NULL */
	int has_alpha, gray;
	uint32_t alpha_info;
} cg_image;

/* ---- CoreGraphics (cg/cg.c) ------------------------------------------------- */

cg_ctx *cg_context(id obj);          /* NULL when obj is not a CGContext */
cg_image *cg_image_of(id obj);       /* NULL when obj is not a CGImage */
int cg_space_model(id obj);          /* CG_MODEL_GRAY / CG_MODEL_RGB, or -1 when obj is not a CGColorSpace */

id cg_color_space_create(int model); /* +1 */
/* CGBitmapContextCreate: +1, or 0 (with a log line) for what iOS refuses */
id cg_bitmap_context_create(void *data, uint32_t w, uint32_t h, uint32_t bpc, uint32_t bpr, id space, uint32_t info);
/* +1 CGImage taking ownership of the buffers (malloc'ed); pm may be NULL, and
 * for an opaque image may be omitted (it is rgba). alpha_info < 0: the default. */
id cg_image_create(int w, int h, uint8_t *rgba, uint8_t *pm, int has_alpha, int gray, int alpha_info);
/* +1 CGImage from a decoded image; takes img->data (CgBI keeps its stored premultiplied bytes) */
id cg_image_create_decoded(img_image *img);
/* CGBitmapContextCreateImage: a copy of the bitmap, +1 (0 when ctx is not a context) */
id cg_image_create_from_context(id ctx);
const uint8_t *cg_image_straight(cg_image *img);        /* RGBA straight alpha */
const uint8_t *cg_image_premultiplied(cg_image *img);   /* RGBA premultiplied */

/* affine transforms (float, as CoreGraphics on armv7) */
extern const CGAffineTransform CG_IDENTITY;
CGAffineTransform cg_concat(CGAffineTransform t1, CGAffineTransform t2);   /* t1 first, then t2 */
CGAffineTransform cg_translate(CGAffineTransform t, float x, float y);
CGAffineTransform cg_scale(CGAffineTransform t, float sx, float sy);
CGAffineTransform cg_rotation(float angle);
CGAffineTransform cg_rotate(CGAffineTransform t, float angle);
int cg_invert(CGAffineTransform t, double inv[6]);   /* double precision; 0 when singular */

/* graphics state and drawing on a context's state */
void cg_gsave(cg_ctx *st);
void cg_grestore(cg_ctx *st);
/* memory-pixel bounding box [x0, y0, x1, y1] of user-space points (x, y pairs)
 * through the CTM, intersected with the clip; 0 when empty */
int cg_box_of(cg_ctx *st, const double *pts, int npts, int box[4]);
/* coverage mask over memory pixels [x0, x0 + mw) x [y0, y0 + mh), painted
 * with a straight color and a blend mode */
void cg_fill_mask(cg_ctx *st, const uint8_t *mask, int x0, int y0, int mw, int mh, const cg_color *color, int mode);
/* CGContextDrawImage with the gstate's blend and alpha; src: [sx, sy, sw, sh]
 * in image pixels (top-left origin) or NULL for the whole image */
void cg_draw_image(cg_ctx *st, const double rect[4], cg_image *img, const double *src);
/* polygons (closed) or polylines in device coordinates: n doubles, x y pairs */
typedef struct { double *p; int n; int closed; } cg_poly;
/* fill with a color and blend mode (overlaps add up to full coverage, as nonzero
 * winding), or stroke with the gstate's stroke color and line parameters */
void cg_fill_polygons(cg_ctx *st, const cg_poly *polys, int count, const cg_color *color, int mode);
void cg_stroke_polygons(cg_ctx *st, const cg_poly *polys, int count);
/* bytes of a CGDataProvider (a sequential one is read through its callbacks
 * on first use), or NULL with *n = 0; valid while the provider lives */
const uint8_t *cg_provider_bytes(id provider, uint32_t *n);

/* for other modules (UIColor -set / -setFill / -setStroke, view drawing) */
void cg_set_fill_rgba(id ctx, float r, float g, float b, float a);
void cg_set_stroke_rgba(id ctx, float r, float g, float b, float a);
/* the same two under the names uikit/color.c declares weak */
void uikit_cg_set_fill_rgba(uint32_t ctx, float r, float g, float b, float a);
void uikit_cg_set_stroke_rgba(uint32_t ctx, float r, float g, float b, float a);
void cg_set_alpha(id ctx, float a);
void cg_concat_ctm(id ctx, CGAffineTransform t);
CGAffineTransform cg_get_ctm(id ctx);
void cg_clip_to_rect(id ctx, CGRect r);

/* the imported CoreGraphics functions (cg.def), callable from C as well */
CGAffineTransform hle_CGAffineTransformMakeRotation(float angle);
CGAffineTransform hle_CGAffineTransformRotate(CGAffineTransform t, float angle);
CGAffineTransform hle_CGAffineTransformScale(CGAffineTransform t, float sx, float sy);
id hle_CGBitmapContextCreate(void *data, size_t w, size_t h, size_t bpc, size_t bpr, id space, unsigned int info);
id hle_CGColorSpaceCreateDeviceGray(void);
id hle_CGColorSpaceCreateDeviceRGB(void);
void hle_CGColorSpaceRelease(id cs);
void hle_CGContextAddArcToPoint(id c, float x1, float y1, float x2, float y2, float radius);
void hle_CGContextAddLineToPoint(id c, float x, float y);
void hle_CGContextAddRect(id c, CGRect r);
void hle_CGContextBeginPath(id c);
void hle_CGContextClearRect(id c, CGRect r);
void hle_CGContextClosePath(id c);
void hle_CGContextDrawImage(id c, CGRect r, id image);
void hle_CGContextFillPath(id c);
void hle_CGContextFillRect(id c, CGRect r);
void hle_CGContextMoveToPoint(id c, float x, float y);
void hle_CGContextRelease(id c);
void hle_CGContextRestoreGState(id c);
void hle_CGContextSaveGState(id c);
void hle_CGContextScaleCTM(id c, float sx, float sy);
void hle_CGContextSetBlendMode(id c, int mode);
void hle_CGContextSetFillColor(id c, void *components);
void hle_CGContextSetGrayFillColor(id c, float gray, float alpha);
void hle_CGContextSetLineWidth(id c, float w);
void hle_CGContextSetRGBStrokeColor(id c, float r, float g, float b, float a);
void hle_CGContextSetStrokeColor(id c, void *components);
void hle_CGContextSetStrokeColorSpace(id c, id cs);
void hle_CGContextStrokeLineSegments(id c, void *points, size_t count);
void hle_CGContextStrokePath(id c);
void hle_CGContextTranslateCTM(id c, float x, float y);
size_t hle_CGImageGetHeight(id image);
size_t hle_CGImageGetWidth(id image);

/* ---- UIGraphics (uikit/graphics.c) ------------------------------------------ */

id uigraphics_current(void);         /* UIGraphicsGetCurrentContext */
void uigraphics_push(id ctx);        /* the stack holds a reference */
void uigraphics_pop(void);
/* UIGraphicsBeginImageContextWithOptions (scale <= 0: the screen's); the new
 * context (owned by the stack), or 0 */
id uigraphics_begin_image_context(float w, float h, int opaque, float scale);
id uigraphics_image_from_current(void);   /* autoreleased UIImage, or nil */
void uigraphics_end_image_context(void);

/* ---- UIImage (uikit/image.c) ------------------------------------------------- */

/* +1 UIImage holding a reference to cgimg; 0 when cgimg is not a CGImage */
id uiimage_from_cgimage(id cgimg, float scale, int orientation);
/* +1 UIImage decoded from PNG or JPEG bytes, or 0 (with a warning) */
id uiimage_from_bytes(const uint8_t *bytes, uint32_t n, float scale);
typedef struct {
	float width, height, scale;      /* points */
	int pixel_width, pixel_height;
	id cgimage;
	int orientation, cap_left, cap_top, has_insets;
	UIEdgeInsets insets;
} uiimage_info;
int uiimage_info_of(id img, uiimage_info *out);   /* 0, or -1 when img is not a UIImage with pixels */

/* ---- UIFont (uikit/font.c) ------------------------------------------------- */

enum { UIFONT_TABLE_REGULAR, UIFONT_TABLE_BOLD, UIFONT_TABLE_MONO };   /* fallback width tables */
enum { UIFONT_SANS, UIFONT_SERIF, UIFONT_MONO };                       /* generic families */

typedef struct {
	double asc, desc, leading, cap, xh;   /* per em (double, as font.js); desc negative */
} uifont_metrics;

typedef struct {
	const char *name;          /* PostScript name */
	const char *family;
	int weight, italic;
	const uifont_metrics *metrics;
	int table, generic;
} uifont_face;

/* font state in points (CGFloat) */
typedef struct {
	const uifont_face *face;
	float size, asc, desc, leading, line_height, cap, xh;
} uifont_state;

extern const uifont_metrics UIFONT_CJK_METRICS;   /* the CJK fallback fonts, for lines with wide characters */

const uifont_face *uifont_face_named(const char *name);   /* case-insensitive; family names give the regular face */
id uifont_get(const uifont_face *face, float size);       /* immortal cached object */
id uifont_named(const char *name, float size);            /* nil (and a warning) for names iOS 7 does not have */
id uifont_system(float size, int bold, int italic);
const uifont_state *uifont_state_of(id font);             /* NULL when not a UIFont made here */
const uifont_state *uifont_or_default(id font);           /* nil: Helvetica 12, as legacy UIKit string drawing */

/* character classes (font.js) */
int uifont_is_wide(uint32_t cp);      /* East Asian wide / fullwidth (UAX #11) */
int uifont_is_hangul(uint32_t cp);
int uifont_is_mark(uint32_t cp);      /* combining marks, ZWJ, variation selectors */
int uifont_is_control(uint32_t cp);   /* zero-width controls */
double uifont_table_width(int table, uint32_t cp);   /* advance in em without a font (Helvetica tables) */

/* ---- NSString UIKit drawing (uikit/text.c) --------------------------------- */

CGSize text_size_with_font(id str, id font);   /* -sizeWithFont: */

#endif
