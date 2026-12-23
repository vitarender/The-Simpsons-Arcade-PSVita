/*
 * UIColor and CGColor HLE.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "geometry.h"

/*
 * The graphics module (cg/cg.h): the current UIGraphics context
 * (uigraphics_current, else UIGraphicsGetCurrentContext's host function), and
 * setters of a context's fill / stroke color in DeviceRGB. Weak: skipped when the graphics module does not
 * define them.
 */
id uigraphics_current(void) __attribute__((weak));
id hle_UIGraphicsGetCurrentContext(void) __attribute__((weak));
void uikit_cg_set_fill_rgba(uint32_t ctx, float r, float g, float b, float a) __attribute__((weak));
void uikit_cg_set_stroke_rgba(uint32_t ctx, float r, float g, float b, float a) __attribute__((weak));

#define COLOR_MAGIC 0x726f6c63u
#define CGCOLOR_MAGIC 0x6c6f6367u

typedef struct {
	uint32_t magic;
	float r, g, b, a;
	float white;            /* valid when has_white */
	int has_white;
	id pattern;             /* UIImage (retained) */
	id cg;                  /* the _UICGColor of -CGColor (owned) */
} color_state;

typedef struct {
	uint32_t magic;
	float r, g, b, a;
	id color;               /* the UIColor that owns it, 0 once that is gone */
} cgcolor_state;

static color_state *CS(id c)
{
	color_state *s = objc_state(c);
	if (s && s->magic == COLOR_MAGIC)
		return s;
	s = calloc(1, sizeof(*s));
	s->magic = COLOR_MAGIC;
	objc_set_state(c, s, free);
	return s;
}

static cgcolor_state *cg_state(id cg)
{
	if (!cg || !objc_is_kind(cg, CLS("_UICGColor")))
		return NULL;
	cgcolor_state *s = objc_state(cg);
	return s && s->magic == CGCOLOR_MAGIC ? s : NULL;
}

static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

static id set_rgba(id c, float r, float g, float b, float a)
{
	color_state *s = CS(c);
	s->r = clamp01(r);
	s->g = clamp01(g);
	s->b = clamp01(b);
	s->a = clamp01(a);
	s->has_white = 0;
	return c;
}

static id set_white(id c, float w, float a)
{
	set_rgba(c, w, w, w, a);
	color_state *s = CS(c);
	s->white = clamp01(w);
	s->has_white = 1;
	return c;
}

static Class color_class(id cls) { return cls ? cls : CLS("UIColor"); }

static void hsv_to_rgb(double h, double s, double v, float *r, float *g, float *b)
{
	h = fmod(fmod(h, 1) + 1, 1);
	int i = (int)floor(h * 6);
	double f = h * 6 - i;
	double p = v * (1 - s), q = v * (1 - f * s), t = v * (1 - (1 - f) * s);
	double rr, gg, bb;
	switch (i % 6) {
	case 0: rr = v, gg = t, bb = p; break;
	case 1: rr = q, gg = v, bb = p; break;
	case 2: rr = p, gg = v, bb = t; break;
	case 3: rr = p, gg = q, bb = v; break;
	case 4: rr = t, gg = p, bb = v; break;
	default: rr = v, gg = p, bb = q; break;
	}
	*r = (float)rr;
	*g = (float)gg;
	*b = (float)bb;
}

/* ---- system colors (UIKit's values, iOS 7): immortal singletons ------------------------- */

typedef struct {
	const char *name;
	float v[4];
	int white;              /* v = { white, alpha } */
	id obj;
} system_color;

static system_color SYSTEM[] = {
	{ "blackColor", { 0, 1 }, 1, 0 },
	{ "darkGrayColor", { 1.0f / 3, 1 }, 1, 0 },
	{ "lightGrayColor", { 2.0f / 3, 1 }, 1, 0 },
	{ "whiteColor", { 1, 1 }, 1, 0 },
	{ "grayColor", { 0.5f, 1 }, 1, 0 },
	{ "redColor", { 1, 0, 0, 1 }, 0, 0 },
	{ "greenColor", { 0, 1, 0, 1 }, 0, 0 },
	{ "blueColor", { 0, 0, 1, 1 }, 0, 0 },
	{ "cyanColor", { 0, 1, 1, 1 }, 0, 0 },
	{ "yellowColor", { 1, 1, 0, 1 }, 0, 0 },
	{ "magentaColor", { 1, 0, 1, 1 }, 0, 0 },
	{ "orangeColor", { 1, 0.5f, 0, 1 }, 0, 0 },
	{ "purpleColor", { 0.5f, 0, 0.5f, 1 }, 0, 0 },
	{ "brownColor", { 0.6f, 0.4f, 0.2f, 1 }, 0, 0 },
	{ "clearColor", { 0, 0 }, 1, 0 },
	{ "darkTextColor", { 0, 1 }, 1, 0 },
	{ "lightTextColor", { 1, 0.6f }, 1, 0 },
	{ "groupTableViewBackgroundColor", { 0.937f, 0.937f, 0.957f, 1 }, 0, 0 },
	{ "viewFlipsideBackgroundColor", { 0.122f, 0.129f, 0.141f, 1 }, 0, 0 },
	{ "scrollViewTexturedBackgroundColor", { 0.435f, 0.443f, 0.475f, 1 }, 0, 0 },
	{ "underPageBackgroundColor", { 0.71f, 0.718f, 0.761f, 1 }, 0, 0 },
};

/* +blackColor, +whiteColor, ...: the singleton of the selector's name */
id color_m_system(id self, SEL _cmd)
{
	(void)self;
	const char *name = sel_name(_cmd);
	for (unsigned i = 0; i < sizeof(SYSTEM) / sizeof(SYSTEM[0]); i++) {
		system_color *sc = &SYSTEM[i];
		if (strcmp(sc->name, name) != 0)
			continue;
		if (!sc->obj) {
			id c = objc_alloc(CLS("UIColor"));
			objc_make_immortal(c);
			if (sc->white)
				set_white(c, sc->v[0], sc->v[1]);
			else
				set_rgba(c, sc->v[0], sc->v[1], sc->v[2], sc->v[3]);
			sc->obj = c;
		}
		return sc->obj;
	}
	return 0;
}

/* ---- factories and initializers ------------------------------------------------------------- */

id color_m_with_rgba(id self, SEL _cmd, float r, float g, float b, float a)
{
	(void)_cmd;
	return objc_autorelease(set_rgba(objc_alloc(color_class(self)), r, g, b, a));
}

id color_m_with_white(id self, SEL _cmd, float w, float a)
{
	(void)_cmd;
	return objc_autorelease(set_white(objc_alloc(color_class(self)), w, a));
}

id color_m_with_hsba(id self, SEL _cmd, float h, float sat, float v, float a)
{
	(void)_cmd;
	float r, g, b;
	hsv_to_rgb(h, sat, v, &r, &g, &b);
	return objc_autorelease(set_rgba(objc_alloc(color_class(self)), r, g, b, a));
}

id color_m_with_cgcolor(id self, SEL _cmd, void *cg)
{
	(void)_cmd;
	cgcolor_state *s = cg_state((id)(uintptr_t)cg);
	id c = objc_alloc(color_class(self));
	return objc_autorelease(s ? set_rgba(c, s->r, s->g, s->b, s->a) : set_rgba(c, 0, 0, 0, 1));
}

id color_m_with_pattern(id self, SEL _cmd, id img)
{
	(void)_cmd;
	id c = set_rgba(objc_alloc(color_class(self)), 0, 0, 0, 1);
	CS(c)->pattern = objc_retain(img);
	return objc_autorelease(c);
}

id color_m_init_rgba(id self, SEL _cmd, float r, float g, float b, float a) { (void)_cmd; return set_rgba(self, r, g, b, a); }
id color_m_init_white(id self, SEL _cmd, float w, float a) { (void)_cmd; return set_white(self, w, a); }

id color_m_init_hsba(id self, SEL _cmd, float h, float sat, float v, float a)
{
	(void)_cmd;
	float r, g, b;
	hsv_to_rgb(h, sat, v, &r, &g, &b);
	return set_rgba(self, r, g, b, a);
}

id color_m_init_cgcolor(id self, SEL _cmd, void *cg)
{
	(void)_cmd;
	cgcolor_state *s = cg_state((id)(uintptr_t)cg);
	return s ? set_rgba(self, s->r, s->g, s->b, s->a) : set_rgba(self, 0, 0, 0, 1);
}

id color_m_init_pattern(id self, SEL _cmd, id img)
{
	(void)_cmd;
	set_rgba(self, 0, 0, 0, 1);
	color_state *s = CS(self);
	id old = s->pattern;
	s->pattern = objc_retain(img);
	objc_release(old);
	return self;
}

id color_m_with_alpha(id self, SEL _cmd, float a)
{
	(void)_cmd;
	color_state *s = CS(self);
	id c = objc_alloc(object_class(self));
	if (s->has_white)
		set_white(c, s->white, a);
	else
		set_rgba(c, s->r, s->g, s->b, a);
	if (s->pattern)
		CS(c)->pattern = objc_retain(s->pattern);
	return objc_autorelease(c);
}

/* ---- components ------------------------------------------------------------------------------ */

void *color_m_cgcolor(id self, SEL _cmd)
{
	(void)_cmd;
	color_state *s = CS(self);
	if (!s->cg) {
		id cg = objc_alloc(CLS("_UICGColor"));
		cgcolor_state *c = calloc(1, sizeof(*c));
		*c = (cgcolor_state){ CGCOLOR_MAGIC, s->r, s->g, s->b, s->a, self };
		objc_set_state(cg, c, free);
		s->cg = cg;
	}
	return (void *)(uintptr_t)s->cg;
}

signed char color_m_get_rgba(id self, SEL _cmd, void *pr, void *pg, void *pb, void *pa)
{
	(void)_cmd;
	color_state *s = CS(self);
	if (s->pattern)
		return 0;
	if (pr)
		*(float *)pr = s->r;
	if (pg)
		*(float *)pg = s->g;
	if (pb)
		*(float *)pb = s->b;
	if (pa)
		*(float *)pa = s->a;
	return 1;
}

signed char color_m_get_white(id self, SEL _cmd, void *pw, void *pa)
{
	(void)_cmd;
	color_state *s = CS(self);
	if (!s->has_white)
		return 0;
	if (pw)
		*(float *)pw = s->white;
	if (pa)
		*(float *)pa = s->a;
	return 1;
}

/* the fill and/or stroke color of the current UIGraphics context, which text drawing uses */
static void set_in_context(id self, int fill, int stroke)
{
	if ((!uigraphics_current && !hle_UIGraphicsGetCurrentContext) || !uikit_cg_set_fill_rgba || !uikit_cg_set_stroke_rgba) {
		objc_warn_once("colornog", "uikit: -[UIColor set] needs the graphics module (uikit_cg_set_fill_rgba)");
		return;
	}
	id ctx = uigraphics_current ? uigraphics_current() : hle_UIGraphicsGetCurrentContext();
	if (!ctx) {
		/* CG only logs "invalid context 0x0" */
		objc_warn_once("colornoctx", "uikit: -[UIColor set]: no current UIGraphics context "
		               "(CGContextSetFillColorWithColor: invalid context 0x0)");
		return;
	}
	color_state *s = CS(self);
	if (s->pattern)
		objc_warn_once("colorpattern", "uikit: pattern colors are drawn as their base color");
	if (fill)
		uikit_cg_set_fill_rgba(ctx, s->r, s->g, s->b, s->a);
	if (stroke)
		uikit_cg_set_stroke_rgba(ctx, s->r, s->g, s->b, s->a);
}

void color_m_set(id self, SEL _cmd) { (void)_cmd; set_in_context(self, 1, 1); }
void color_m_set_fill(id self, SEL _cmd) { (void)_cmd; set_in_context(self, 1, 0); }
void color_m_set_stroke(id self, SEL _cmd) { (void)_cmd; set_in_context(self, 0, 1); }

/* ---- NSObject ------------------------------------------------------------------------------- */

id color_m_copy(id self, SEL _cmd, void *zone) { (void)_cmd; (void)zone; return objc_retain(self); }

signed char color_m_is_equal(id self, SEL _cmd, id o)
{
	(void)_cmd;
	if (o == self)
		return 1;
	if (!o || !objc_is_kind(o, CLS("UIColor")))
		return 0;
	color_state *a = CS(self), *b = CS(o);
	return a->r == b->r && a->g == b->g && a->b == b->b && a->a == b->a && a->pattern == b->pattern;
}

static uint32_t byte255(float v) { return (uint32_t)floor(v * 255.0 + 0.5); }

unsigned int color_m_hash(id self, SEL _cmd)
{
	(void)_cmd;
	color_state *s = CS(self);
	return (byte255(s->r) << 24) ^ (byte255(s->g) << 16) ^ (byte255(s->b) << 8) ^ byte255(s->a);
}

/* components as %g, which is how -[UIColor description] prints them */
id color_m_description(id self, SEL _cmd)
{
	(void)_cmd;
	color_state *s = CS(self);
	char buf[128];
	if (s->pattern)
		snprintf(buf, sizeof(buf), "UIDeviceRGBColorSpace pattern image 0x%x", (unsigned)s->pattern);
	else if (s->has_white)
		snprintf(buf, sizeof(buf), "UIDeviceWhiteColorSpace %g %g", (double)s->white, (double)s->a);
	else
		snprintf(buf, sizeof(buf), "UIDeviceRGBColorSpace %g %g %g %g", (double)s->r, (double)s->g, (double)s->b,
		         (double)s->a);
	return nsstr(buf);
}

void color_m_dealloc(id self, SEL _cmd)
{
	color_state *s = CS(self);
	id cg = s->cg, pattern = s->pattern;
	s->cg = s->pattern = 0;
	if (cg) {
		cgcolor_state *c = cg_state(cg);
		if (c)
			c->color = 0;
		objc_release(cg);
	}
	objc_release(pattern);
	SUPER("UIColor", self, _cmd);
}

/* ---- the C API (geometry.h) ------------------------------------------------------------------ */

int uikit_color_rgba(id color, float out[4])
{
	if (!color || !objc_is_kind(color, CLS("UIColor")))
		return 0;
	color_state *s = CS(color);
	out[0] = s->r;
	out[1] = s->g;
	out[2] = s->b;
	out[3] = s->a;
	return 1;
}

int uikit_cgcolor_rgba(id cgcolor, float out[4])
{
	cgcolor_state *s = cg_state(cgcolor);
	if (!s)
		return 0;
	out[0] = s->r;
	out[1] = s->g;
	out[2] = s->b;
	out[3] = s->a;
	return 1;
}
