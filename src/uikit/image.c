/*
 * UIImage HLE.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cg/cg.h"
#include "fs/vfs.h"

typedef struct {
	id cg;                /* CGImage, retained */
	float scale;
	int orientation;
	int cap_l, cap_t;     /* stretchableImageWithLeftCapWidth:topCapHeight: */
	int has_insets;
	UIEdgeInsets insets;  /* resizableImageWithCapInsets: (top, left, bottom, right) */
} uiimage_state;

static uiimage_state *IS(id obj)
{
	if (!obj || (obj & 3) || !objc_is_kind(obj, CLS("UIImage")))
		return NULL;
	return objc_state(obj);
}

/* a UIImage (+1, or `into` initialized) holding a reference to cgimg; 0 when cgimg is not an image */
static id from_cgimage(id cgimg, float scale, int orientation, id into)
{
	if (!cg_image_of(cgimg))
		return 0;
	uiimage_state *st = calloc(1, sizeof(*st));
	if (!st)
		return 0;
	const id o = into ? into : objc_alloc(CLS("UIImage"));
	uiimage_state *old = objc_state(o);
	if (old && old->cg) {   /* re-initialized: drop the old image */
		const id c = old->cg;
		old->cg = 0;
		objc_release(c);
	}
	st->cg = objc_retain(cgimg);
	st->scale = scale > 0 ? scale : 1;
	st->orientation = orientation;
	objc_set_state(o, st, free);
	return o;
}

id uiimage_from_cgimage(id cgimg, float scale, int orientation) { return from_cgimage(cgimg, scale, orientation, 0); }

/* encoded bytes -> CGImage (+1), or 0 when they do not decode */
static id decode(const uint8_t *bytes, uint32_t n, const char *what)
{
	if (!bytes || !n)
		return 0;
	img_image img;
	char err[160];
	if (img_decode_image(bytes, n, &img, err, sizeof(err)) < 0) {
		char key[200];
		snprintf(key, sizeof(key), "uiimage:decode:%s", what);
		objc_warn_once(key, "uikit: UIImage cannot decode %s: %s", what, err);
		return 0;
	}
	const id cgimg = cg_image_create_decoded(&img);
	img_free(&img);
	return cgimg;
}

/* UIImage (+1, or `into` initialized) from encoded bytes, or 0 */
static id from_bytes(const uint8_t *bytes, uint32_t n, float scale, const char *what, id into)
{
	const id cgimg = decode(bytes, n, what);
	if (!cgimg)
		return 0;
	const id o = from_cgimage(cgimg, scale, 0, into);
	objc_release(cgimg);
	return o;
}

id uiimage_from_bytes(const uint8_t *bytes, uint32_t n, float scale) { return from_bytes(bytes, n, scale, "bytes", 0); }

/* ---- files: the @2x / ~iphone candidates of a path, in UIKit's order for an iPhone at scale 2 ---- */

static int is_word(char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; }

/* scale of a base name ending in @2x / @3x, optionally followed by ~device; 0 otherwise */
static int scale_suffix(const char *base, size_t n)
{
	const char *at = NULL;
	for (size_t i = 0; i < n; i++)
		if (base[i] == '@')
			at = base + i;
	if (!at || (size_t)(at - base) + 3 > n || (at[1] != '2' && at[1] != '3') || at[2] != 'x')
		return 0;
	const char *p = at + 3, *end = base + n;
	if (p < end) {
		if (*p != '~' || p + 1 == end)
			return 0;
		for (p++; p < end; p++)
			if (!is_word(*p))
				return 0;
	}
	return at[1] - '0';
}

static int ends_with(const char *s, size_t n, const char *suffix)
{
	const size_t k = strlen(suffix);
	return n >= k && !memcmp(s + n - k, suffix, k);
}

/* the first existing candidate (stat only, no reads): its path (malloc'ed) and scale, or NULL */
static char *find(const char *path, int add_png, float *scale)
{
	char *norm = vfs_normalize(path);
	if (!norm)
		return NULL;
	const char *slash = strrchr(norm, '/');
	const size_t dlen = slash ? (size_t)(slash - norm) + 1 : 0;
	const char *file = norm + dlen;
	const char *dot = strrchr(file, '.');
	const size_t blen = dot && dot > file ? (size_t)(dot - file) : strlen(file);
	const char *ext = dot && dot > file ? dot : "";
	if (!*ext && add_png)
		ext = ".png";
	const char *suffix[4];
	float scales[4];
	int nc = 0;
	const int sfx = scale_suffix(file, blen);
	if (sfx) {
		suffix[nc] = "";
		scales[nc++] = (float)sfx;
	} else {
		const int dev = !(ends_with(file, blen, "~iphone") || ends_with(file, blen, "~ipad"));
		if (dev) {
			suffix[nc] = "@2x~iphone";
			scales[nc++] = 2;
		}
		suffix[nc] = "@2x";
		scales[nc++] = 2;
		if (dev) {
			suffix[nc] = "~iphone";
			scales[nc++] = 1;
		}
		suffix[nc] = "";
		scales[nc++] = 1;
	}
	const size_t cap = strlen(norm) + 32;
	char *cand = malloc(cap);
	for (int i = 0; cand && i < nc; i++) {
		snprintf(cand, cap, "%.*s%.*s%s%s", (int)dlen, norm, (int)blen, file, suffix[i], ext);
		vfs_stat_t vs;
		if (vfs_stat(cand, &vs) == 0 && vs.type == VFS_FILE) {
			*scale = scales[i];
			free(norm);
			return cand;
		}
	}
	free(cand);
	free(norm);
	return NULL;
}

/* file at path (with the @2x lookup) -> +1 UIImage (or `into` initialized), 0 when missing */
static id load_file(const char *path, int add_png, id into)
{
	float scale = 1;
	char *p = find(path, add_png, &scale);
	if (!p)
		return 0;
	uint32_t n = 0;
	uint8_t *bytes = vfs_read_all(p, &n);
	const id o = bytes ? from_bytes(bytes, n, scale, p, into) : 0;
	free(bytes);
	free(p);
	return o;
}

/* the bytes of an NSData (NULL for nil) */
static const uint8_t *data_bytes(id data, uint32_t *n)
{
	*n = 0;
	if (!data || !objc_responds(data, S("bytes")))
		return NULL;
	*n = MSG(data, S("length"));
	return (const uint8_t *)(uintptr_t)MSG(data, S("bytes"));
}

static id init_fail(id self)
{
	objc_release(self);
	return 0;
}

/* ---- the imageNamed: cache: name -> UIImage (the cache owns the +1) ---- */

typedef struct { char *name; id img; } named_entry;
static named_entry *named;
static int nnamed, cap_named;

id image_m_named(id cls, SEL _cmd, id name)
{
	(void)cls;
	(void)_cmd;
	const char *n = nsstr_utf8(name);
	if (!n || !*n)
		return 0;
	for (int i = 0; i < nnamed; i++)
		if (!strcmp(named[i].name, n))
			return named[i].img;
	id img;
	if (n[0] == '/') {
		img = load_file(n, 1, 0);
	} else {
		const size_t len = strlen(IOS_BUNDLE) + strlen(n) + 2;
		char *p = malloc(len);
		if (!p)
			return 0;
		snprintf(p, len, "%s/%s", IOS_BUNDLE, n);
		img = load_file(p, 1, 0);
		free(p);
	}
	if (!img)
		return 0;
	if (nnamed == cap_named) {
		const int cap = cap_named ? cap_named * 2 : 32;
		named_entry *v = realloc(named, cap * sizeof(*v));
		if (!v)
			return objc_autorelease(img);
		named = v;
		cap_named = cap;
	}
	named[nnamed].name = strdup(n);
	named[nnamed].img = img;
	nnamed++;
	return img;
}

/* ---- UIImage methods ---- */

id image_m_with_contents_of_file(id cls, SEL _cmd, id path)
{
	(void)cls;
	(void)_cmd;
	const char *p = nsstr_utf8(path);
	if (!p || !*p)
		return 0;
	const id o = load_file(p, 0, 0);
	return o ? objc_autorelease(o) : 0;
}

id image_m_init_with_contents_of_file(id self, SEL _cmd, id path)
{
	(void)_cmd;
	const char *p = nsstr_utf8(path);
	if (!p || !*p)
		return init_fail(self);
	return load_file(p, 0, self) ? self : init_fail(self);
}

id image_m_with_data(id cls, SEL _cmd, id data)
{
	(void)cls;
	(void)_cmd;
	uint32_t n;
	const uint8_t *b = data_bytes(data, &n);
	const id o = from_bytes(b, n, 1, "data", 0);
	return o ? objc_autorelease(o) : 0;
}

id image_m_with_data_scale(id cls, SEL _cmd, id data, float scale)
{
	(void)cls;
	(void)_cmd;
	uint32_t n;
	const uint8_t *b = data_bytes(data, &n);
	const id o = from_bytes(b, n, scale, "data", 0);
	return o ? objc_autorelease(o) : 0;
}

id image_m_init_with_data(id self, SEL _cmd, id data)
{
	(void)_cmd;
	uint32_t n;
	const uint8_t *b = data_bytes(data, &n);
	return from_bytes(b, n, 1, "data", self) ? self : init_fail(self);
}

id image_m_init_with_data_scale(id self, SEL _cmd, id data, float scale)
{
	(void)_cmd;
	uint32_t n;
	const uint8_t *b = data_bytes(data, &n);
	return from_bytes(b, n, scale, "data", self) ? self : init_fail(self);
}

id image_m_with_cgimage(id cls, SEL _cmd, id cgimg)
{
	(void)cls;
	(void)_cmd;
	const id o = from_cgimage(cgimg, 1, 0, 0);
	return o ? objc_autorelease(o) : 0;
}

id image_m_with_cgimage_scale(id cls, SEL _cmd, id cgimg, float scale, int orientation)
{
	(void)cls;
	(void)_cmd;
	const id o = from_cgimage(cgimg, scale, orientation, 0);
	return o ? objc_autorelease(o) : 0;
}

id image_m_init_with_cgimage(id self, SEL _cmd, id cgimg)
{
	(void)_cmd;
	return from_cgimage(cgimg, 1, 0, self) ? self : init_fail(self);
}

id image_m_init_with_cgimage_scale(id self, SEL _cmd, id cgimg, float scale, int orientation)
{
	(void)_cmd;
	return from_cgimage(cgimg, scale, orientation, self) ? self : init_fail(self);
}

id image_m_cgimage(id self, SEL _cmd)
{
	(void)_cmd;
	const uiimage_state *s = IS(self);
	return s ? s->cg : 0;
}

/* point size of a UIImage state */
static CGSize size_of(const uiimage_state *s)
{
	const cg_image *is = cg_image_of(s->cg);
	CGSize z = { 0, 0 };
	if (!is)
		return z;
	const float w = (float)(is->w / (double)s->scale), h = (float)(is->h / (double)s->scale);
	const int swap = s->orientation >= 4 && s->orientation <= 7;   /* Left / Right orientations */
	CGSize r = { swap ? h : w, swap ? w : h };
	return r;
}

CGSize image_m_size(id self, SEL _cmd)
{
	(void)_cmd;
	const uiimage_state *s = IS(self);
	CGSize z = { 0, 0 };
	return s ? size_of(s) : z;
}

float image_m_scale(id self, SEL _cmd)
{
	(void)_cmd;
	const uiimage_state *s = IS(self);
	return s ? s->scale : 1;
}

int image_m_orientation(id self, SEL _cmd)
{
	(void)_cmd;
	const uiimage_state *s = IS(self);
	return s ? s->orientation : 0;
}

int image_m_left_cap(id self, SEL _cmd)
{
	(void)_cmd;
	const uiimage_state *s = IS(self);
	return s ? s->cap_l : 0;
}

int image_m_top_cap(id self, SEL _cmd)
{
	(void)_cmd;
	const uiimage_state *s = IS(self);
	return s ? s->cap_t : 0;
}

UIEdgeInsets image_m_cap_insets(id self, SEL _cmd)
{
	(void)_cmd;
	const uiimage_state *s = IS(self);
	UIEdgeInsets z = { 0, 0, 0, 0 };
	return s && s->has_insets ? s->insets : z;
}

id image_m_images(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
double image_m_duration(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }

/* a copy sharing the CGImage, with caps (+1) */
static id with_caps(id self, int cap_l, int cap_t, const UIEdgeInsets *insets)
{
	const uiimage_state *s = IS(self);
	if (!s)
		return 0;
	const id o = from_cgimage(s->cg, s->scale, s->orientation, 0);
	uiimage_state *n = o ? objc_state(o) : NULL;
	if (!n)
		return o;
	n->cap_l = cap_l > 0 ? cap_l : 0;
	n->cap_t = cap_t > 0 ? cap_t : 0;
	if (insets) {
		n->has_insets = 1;
		n->insets = *insets;
	}
	return o;
}

id image_m_stretchable(id self, SEL _cmd, int cap_l, int cap_t)
{
	(void)_cmd;
	const id o = with_caps(self, cap_l, cap_t, NULL);
	return o ? objc_autorelease(o) : 0;
}

id image_m_resizable(id self, SEL _cmd, UIEdgeInsets insets)
{
	(void)_cmd;
	const id o = with_caps(self, 0, 0, &insets);
	return o ? objc_autorelease(o) : 0;
}

/* one piece: image pixels [sx, sy, sw, sh] (top-left origin) into the UIKit rect [x, y, w, h], upright */
static void piece(cg_ctx *st, cg_image *is, CGAffineTransform base, double sx, double sy, double sw, double sh, double x,
                  double y, double w, double h)
{
	if (!(sw > 0 && sh > 0 && w > 0 && h > 0))
		return;
	const CGAffineTransform flip = { 1, 0, 0, -1, 0, (float)(y + h) };
	st->gs.ctm = cg_concat(flip, base);
	const double rect[4] = { x, 0, w, h }, src[4] = { sx, sy, sw, sh };
	cg_draw_image(st, rect, is, src);
}

/* -drawInRect:blendMode:alpha: into the current UIGraphics context (UIKit space: y down) */
static void draw_in_rect(id self, CGRect rect, int blend, double alpha)
{
	const uiimage_state *s = IS(self);
	const id ctx = uigraphics_current();
	cg_ctx *st = cg_context(ctx);
	if (!s || !st) {
		if (s && !ctx)
			objc_warn_once("uiimage:noctx", "uikit: -[UIImage drawInRect:] with no current context");
		return;
	}
	cg_image *is = cg_image_of(s->cg);
	if (!is)
		return;
	if (s->orientation) {
		char key[40];
		snprintf(key, sizeof(key), "uiimage:orient:%d", s->orientation);
		objc_warn_once(key, "uikit: UIImage orientation %d is drawn as Up", s->orientation);
	}
	cg_gsave(st);
	st->gs.blend = blend;
	st->gs.alpha *= alpha > 1 ? 1 : alpha > 0 ? alpha : 0;
	const CGAffineTransform base = st->gs.ctm;
	const double rx = rect.origin.x, ry = rect.origin.y, rw = rect.size.width, rh = rect.size.height;
	const double sc = s->scale, iw = is->w / sc, ih = is->h / sc;
	double L = 0, R = 0, T = 0, B = 0;
	if (s->has_insets) {
		T = s->insets.top;
		L = s->insets.left;
		B = s->insets.bottom;
		R = s->insets.right;
	} else {
		if (s->cap_l) {   /* the stretched middle is 1 point */
			L = s->cap_l;
			R = iw - s->cap_l - 1 > 0 ? iw - s->cap_l - 1 : 0;
		}
		if (s->cap_t) {
			T = s->cap_t;
			B = ih - s->cap_t - 1 > 0 ? ih - s->cap_t - 1 : 0;
		}
	}
	if (!(L || R || T || B)) {
		piece(st, is, base, 0, 0, is->w, is->h, rx, ry, rw, rh);
	} else {
		/* nine parts: caps keep their size, the middle stretches */
		const double cols[3][4] = { { 0, L, rx, L }, { L, iw - L - R, rx + L, rw - L - R }, { iw - R, R, rx + rw - R, R } };
		const double rows[3][4] = { { 0, T, ry, T }, { T, ih - T - B, ry + T, rh - T - B }, { ih - B, B, ry + rh - B, B } };
		for (int r = 0; r < 3; r++)
			for (int c = 0; c < 3; c++)
				piece(st, is, base, cols[c][0] * sc, rows[r][0] * sc, cols[c][1] * sc, rows[r][1] * sc, cols[c][2],
				      rows[r][2], cols[c][3], rows[r][3]);
	}
	cg_grestore(st);
}

void image_m_draw_in_rect(id self, SEL _cmd, CGRect r) { (void)_cmd; draw_in_rect(self, r, CG_BLEND_NORMAL, 1); }

void image_m_draw_in_rect_blend(id self, SEL _cmd, CGRect r, int mode, float alpha)
{
	(void)_cmd;
	draw_in_rect(self, r, mode, alpha);
}

void image_m_draw_at_point(id self, SEL _cmd, CGPoint p)
{
	(void)_cmd;
	const uiimage_state *s = IS(self);
	if (s) {
		const CGRect r = { p, size_of(s) };
		draw_in_rect(self, r, CG_BLEND_NORMAL, 1);
	}
}

void image_m_draw_at_point_blend(id self, SEL _cmd, CGPoint p, int mode, float alpha)
{
	(void)_cmd;
	const uiimage_state *s = IS(self);
	if (s) {
		const CGRect r = { p, size_of(s) };
		draw_in_rect(self, r, mode, alpha);
	}
}

void image_m_dealloc(id self, SEL _cmd)
{
	uiimage_state *s = objc_state(self);
	if (s && s->cg) {
		const id c = s->cg;
		s->cg = 0;
		objc_release(c);
	}
	SUPER("UIImage", self, _cmd);
}

id image_m_description(id self, SEL _cmd)
{
	(void)_cmd;
	const uiimage_state *s = IS(self);
	CGSize z = { 0, 0 };
	if (s)
		z = size_of(s);
	char buf[160];
	snprintf(buf, sizeof(buf), "<UIImage: 0x%x> size {%g, %g} orientation %d scale %g", (unsigned)self,
	         (double)z.width, (double)z.height, s ? s->orientation : 0, s ? (double)s->scale : 1.0);
	return nsstr(buf);
}

/* view of a UIImage for other modules (image views) */
int uiimage_info_of(id img, uiimage_info *out)
{
	const uiimage_state *s = IS(img);
	const cg_image *is = s ? cg_image_of(s->cg) : NULL;
	if (!is)
		return -1;
	const CGSize z = size_of(s);
	memset(out, 0, sizeof(*out));
	out->width = z.width;
	out->height = z.height;
	out->scale = s->scale;
	out->pixel_width = is->w;
	out->pixel_height = is->h;
	out->cgimage = s->cg;
	out->orientation = s->orientation;
	out->cap_left = s->cap_l;
	out->cap_top = s->cap_t;
	out->has_insets = s->has_insets;
	out->insets = s->insets;
	return 0;
}

/* ---- functions ---- */

id hle_UIImagePNGRepresentation(id image)
{
	const uiimage_state *s = IS(image);
	cg_image *is = s ? cg_image_of(s->cg) : NULL;
	if (!is)
		return 0;
	const uint8_t *rgba = cg_image_straight(is);
	if (!rgba)
		return 0;
	uint32_t n = 0;
	uint8_t *png = img_encode_png(is->w, is->h, rgba, is->has_alpha, &n);
	if (!png)
		return 0;
	const id data = MSG(CLS("NSData"), S("dataWithBytes:length:"), (uint32_t)(uintptr_t)png, n);
	free(png);
	return data;
}

void hle_UIImageWriteToSavedPhotosAlbum(id image, id target, SEL sel, void *context)
{
	(void)image;
	(void)target;
	(void)sel;
	(void)context;
	objc_warn_once("uiimage:album", "uikit: UIImageWriteToSavedPhotosAlbum: there is no photo album (ignored)");
}

/* ---- the compositor's view of an image (view.c's uikit_compose) ---------------------------- */

cg_image *uikit_image_cg(id image, float *scale)
{
	uiimage_state *s = IS(image);
	if (!s)
		return NULL;
	if (scale)
		*scale = s->scale > 0 ? s->scale : 1;
	return cg_image_of(s->cg);
}
