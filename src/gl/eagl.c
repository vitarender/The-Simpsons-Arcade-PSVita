/*
 * EAGLContext, EAGLSharegroup and the kEAGL* constants.
 * The GL side is gl/gles.c, reached through gl/gles.h.
 *
 * -renderbufferStorage:fromDrawable: gives the bound renderbuffer the
 * drawable's size (layer bounds x contentsScale) and color format from its
 * drawableProperties (kEAGLColorFormatRGB565 or RGBA8). gles.c renders a
 * framebuffer holding that renderbuffer into its offscreen screen image;
 * -presentRenderbuffer: presents the frame upright on the 960x544 display,
 * composes UIKit views and overlays, and swaps via VitaRender.
 */
#include <stdlib.h>
#include <string.h>

#include "gl/gles.h"
#include "log.h"
#include "objc.h"
#include "uikit/geometry.h"

#define GL_RENDERBUFFER 0x8D41

typedef struct {
	unsigned api;
} eagl_state;

static id current;

/* the kEAGL* data symbols (X lines): their NSString values are the names iOS uses */
uint32_t hle_kEAGLColorFormatRGB565, hle_kEAGLColorFormatRGBA8, hle_kEAGLDrawablePropertyColorFormat, hle_kEAGLDrawablePropertyRetainedBacking;

/* 1 for RGBA8, 0 for RGB565: drawableProperties[kEAGLDrawablePropertyColorFormat] */
static int drawable_rgba8(id layer)
{
	id props = objc_responds(layer, S("drawableProperties")) ? MSG(layer, S("drawableProperties")) : 0;
	if (!props)
		return 1;
	id v = MSG(props, S("objectForKey:"), hle_kEAGLDrawablePropertyColorFormat);
	const char *name = v ? nsstr_utf8(v) : NULL;
	if (!name)
		return 1;
	if (!strcmp(name, "EAGLColorFormat565"))
		return 0;
	if (strcmp(name, "EAGLColorFormatRGBA8"))
		objc_warn_once("eaglfmt", "eagl: EAGL color format %s is drawn as RGBA8", name);
	return 1;
}

/* ---- EAGLContext ------------------------------------------------------------ */

id eagl_m_init_with_api(id self, SEL _cmd, unsigned api)
{
	(void)_cmd;
	if (api != 1) {
		objc_warn_once("eaglapi", "eagl: EAGLContext API %u is not available (OpenGL ES 1.1 only)", api);
		objc_release(self);
		return 0;
	}
	eagl_state *st = calloc(1, sizeof(*st));
	st->api = api;
	objc_set_state(self, st, free);
	gles_context_made();
	tlog("eagl: OpenGL ES 1.1 context %08x", (unsigned)self);
	return self;
}

id eagl_m_init_with_api_sharegroup(id self, SEL _cmd, unsigned api, id sharegroup)
{
	(void)_cmd;
	(void)sharegroup;
	return MSG(self, S("initWithAPI:"), api);
}

unsigned eagl_m_api(id self, SEL _cmd)
{
	(void)_cmd;
	eagl_state *st = objc_state(self);
	return st ? st->api : 0;
}

id eagl_m_sharegroup(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return 0;                        /* as eagl.js: no sharing, one GL state */
}

BOOL eagl_m_set_current(id self, SEL _cmd, id ctx)
{
	(void)self;
	(void)_cmd;
	if (ctx == current)
		return 1;
	objc_retain(ctx);
	id old = current;
	current = ctx;
	objc_release(old);
	return 1;
}

id eagl_m_current(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return current;
}

BOOL eagl_m_renderbuffer_storage(id self, SEL _cmd, unsigned target, id drawable)
{
	(void)self;
	(void)_cmd;
	if (target != GL_RENDERBUFFER) {
		objc_warn_once("eagltarget", "eagl: renderbufferStorage target 0x%x", target);
		return 0;
	}
	if (!drawable) {
		objc_warn_once("eaglnil", "eagl: renderbufferStorage:fromDrawable:nil detaches nothing");
		return 1;
	}
	int w, h;
	uikit_layer_drawable_size(drawable, &w, &h);
	if (w <= 0 || h <= 0) {
		objc_warn_once("eaglsize", "eagl: drawable of %dx%d pixels (%s)", w, h, object_class_name(drawable));
		return 0;
	}
	return gles_bind_drawable(0, w, h, drawable_rgba8(drawable)) ? 1 : 0;
}

BOOL eagl_m_present(id self, SEL _cmd, unsigned target)
{
	(void)self;
	(void)_cmd;
	(void)target;                    /* GL_RENDERBUFFER; eagl.js ignores it too */
	gles_present();
	return 1;
}

void eagl_m_dealloc(id self, SEL _cmd)
{
	if (current == self)
		current = 0;
	SUPER("EAGLContext", self, _cmd);
}

/* ---- setup (I line) --------------------------------------------------------- */

void eagl_init(void)
{
	hle_kEAGLColorFormatRGB565 = nsstr_const("EAGLColorFormat565");
	hle_kEAGLColorFormatRGBA8 = nsstr_const("EAGLColorFormatRGBA8");
	hle_kEAGLDrawablePropertyColorFormat = nsstr_const("EAGLDrawablePropertyColorFormat");
	hle_kEAGLDrawablePropertyRetainedBacking = nsstr_const("EAGLDrawablePropertyRetainedBacking");
}
