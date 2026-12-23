/*
 * UIGraphics context stack HLE.
 */
#include <math.h>
#include <stdlib.h>

#include "cg/cg.h"
#include "log.h"
#include "uikit.h"

typedef struct {
	id ctx;
	float scale;     /* image contexts: their scale; 0 for pushed contexts */
} gfx_entry;

static gfx_entry *stack;
static int nstack, cap_stack;

id uigraphics_current(void) { return nstack ? stack[nstack - 1].ctx : 0; }

static void push(id ctx, float image_scale)
{
	if (nstack == cap_stack) {
		cap_stack = cap_stack ? cap_stack * 2 : 8;
		gfx_entry *s = realloc(stack, cap_stack * sizeof(*s));
		if (!s)
			objc_fatal("uikit: out of memory (UIGraphics stack)");
		stack = s;
	}
	stack[nstack].ctx = objc_retain(ctx);
	stack[nstack].scale = image_scale;
	nstack++;
}

void uigraphics_push(id ctx) { push(ctx, 0); }

void uigraphics_pop(void)
{
	if (!nstack) {
		objc_warn_once("uigraphics:pop", "uikit: UIGraphicsPopContext with an empty context stack");
		return;
	}
	const id ctx = stack[--nstack].ctx;
	objc_release(ctx);
}

/* UIGraphicsBeginImageContextWithOptions(size, opaque, scale); scale <= 0 = the screen's */
id uigraphics_begin_image_context(float w, float h, int opaque, float scale)
{
	if (!(scale > 0))
		scale = SCREEN_SCALE;   /* device profile: iPhone 5, scale 2 */
	const double pw = ceil((double)w * scale - 1e-4), ph = ceil((double)h * scale - 1e-4);
	if (!(pw > 0 && ph > 0)) {
		tlog("uikit: UIGraphicsBeginImageContext() failed to allocate CGBitampContext: size={%g, %g}, scale=%g",
		     (double)w, (double)h, (double)scale);
		return 0;
	}
	const id cs = cg_color_space_create(CG_MODEL_RGB);
	const uint32_t info = (opaque ? CG_ALPHA_NONE_SKIP_FIRST : CG_ALPHA_PREMULTIPLIED_FIRST) | CG_ORDER_32LITTLE;
	/* sizes past CGBitmapContextCreate's limit (0x7fff) are refused there */
	const id ctx = cg_bitmap_context_create(NULL, (uint32_t)fmin(pw, 0x8000), (uint32_t)fmin(ph, 0x8000), 8, 0, cs, info);
	objc_release(cs);
	if (!ctx)
		return 0;
	cg_ctx *st = cg_context(ctx);
	const CGAffineTransform t = { scale, 0, 0, -scale, 0, (float)ph };
	st->gs.ctm = t;
	push(ctx, scale);
	objc_release(ctx);   /* the stack owns it */
	return ctx;
}

static gfx_entry *top_image_context(void)
{
	gfx_entry *e = nstack ? &stack[nstack - 1] : NULL;
	return e && e->scale > 0 ? e : NULL;
}

/* UIGraphicsGetImageFromCurrentImageContext: autoreleased UIImage, or nil */
id uigraphics_image_from_current(void)
{
	gfx_entry *e = top_image_context();
	if (!e)
		return 0;
	const id cgimg = cg_image_create_from_context(e->ctx);
	if (!cgimg)
		return 0;
	const id img = uiimage_from_cgimage(cgimg, e->scale, 0);
	objc_release(cgimg);
	return objc_autorelease(img);
}

void uigraphics_end_image_context(void)
{
	if (!top_image_context()) {
		objc_warn_once("uigraphics:end", "uikit: UIGraphicsEndImageContext without a current image context");
		return;
	}
	uigraphics_pop();
}

/* ---- imports ---- */

void hle_UIGraphicsPushContext(id ctx) { uigraphics_push(ctx); }
void hle_UIGraphicsPopContext(void) { uigraphics_pop(); }
id hle_UIGraphicsGetCurrentContext(void) { return uigraphics_current(); }
void hle_UIGraphicsBeginImageContext(CGSize size) { uigraphics_begin_image_context(size.width, size.height, 0, 1); }
id hle_UIGraphicsGetImageFromCurrentImageContext(void) { return uigraphics_image_from_current(); }
void hle_UIGraphicsEndImageContext(void) { uigraphics_end_image_context(); }
