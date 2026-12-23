/*
 * CGFont and text drawing (The Simpsons Arcade): CGFontCreateWithDataProvider
 * over TrueType / OpenType data (stb_truetype), the font's metrics in glyph
 * space, and CGContextShowGlyphsAtPoint, which fills (or strokes) the glyph
 * outlines with the context's path rasterizer (cg.c): exact-area
 * anti-aliasing, clip, blend mode, alpha and shadow as any filled path.
 *
 * The game draws its text with comic.ttf (styles in res/fonts.bin) through
 * midp::Font:
 *  - getFont (0x99760) maps characters to glyphs with its own cmap parser
 *    (FontIPhoneCGTTF), then reads the file through a sequential provider over
 *    its InputStream (CGDataProviderCreateSequential, cg.c) into
 *    CGFontCreateWithDataProvider, once per text style (18 CGFonts of the
 *    same bytes, which share one font_file here);
 *  - FontIPhoneCGFont measures with CGFontGetUnitsPerEm / GetAscent /
 *    GetDescent (negative) / GetLeading and GetGlyphAdvances in glyph units,
 *    rounding each up to whole pixels;
 *  - drawStringAtPoint (0x99044) is CGContextSetFont, SetTextMatrix(1, 0, 0,
 *    -1, 0, 0), SetFontSize, ShowGlyphsAtPoint(x, y + ascent, glyphs, n) into
 *    an unflipped RGBA context (GlyphStringRenderer's glyph atlas, a character
 *    per slot), after GraphicsIPhoneCG::drawString (0x133d8) set the drawing
 *    mode (fill, or stroke for outlined styles) and the drop shadow (cg.c).
 *
 * Text space: a glyph point (u, v) in font units is at (pen + u s, v s), s =
 * size / unitsPerEm, pen the advances of the glyphs before it (times s); the
 * text matrix (its tx, ty: the text position) and then the CTM map it to
 * device space, where curves are flattened to 0.1 px. As in CG, the text
 * matrix is not part of the graphics state; font, size and drawing mode are.
 * Metrics are the 'hhea' ones (comic.ttf: 2048 units per em, ascent 2257,
 * descent -597, leading 0); no hinting, as iOS.
 *
 * Differences from iOS: the glyphs of a run are filled as one shape (where
 * glyphs overlap, a translucent color is painted once, and the shadow is the
 * run's); the clip drawing modes (4-7) draw but do not clip.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cg.h"
#include "log.h"

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
/* for the whole file: GCC reports unused static functions at the end of the translation unit */
#pragma GCC diagnostic ignored "-Wunused-function"
#include "stb_truetype.h"

#define FLATNESS 0.1   /* device pixels between a curve and its chords */

/* ---- font files ------------------------------------------------------------------------- */

/* The bytes of a font and what stb_truetype found in them, shared by the
 * CGFonts made of the same bytes (refs: one per CGFont; under the HLE lock). */
typedef struct font_file {
	struct font_file *next;
	int refs;
	uint8_t *data;             /* read in place by stb_truetype */
	uint32_t size;
	stbtt_fontinfo info;
	int upem, ascent, descent, leading, nglyphs;   /* glyph space */
} font_file;

static font_file *files;

static inline uint32_t be16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }
static inline uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* stb_truetype trusts the file: every table of the directory at `start` must be inside it */
static int tables_inside(const uint8_t *d, uint32_t n, uint32_t start)
{
	if (start > n || n - start < 12)
		return 0;
	const uint32_t count = be16(d + start + 4);
	if ((n - start - 12) / 16 < count)
		return 0;
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *r = d + start + 12 + i * 16;
		const uint32_t off = be32(r + 8), len = be32(r + 12);
		if (off > n || len > n - off)
			return 0;
	}
	return 1;
}

/* the font file of these bytes (+1): a loaded one with the same bytes, or a
 * new one; NULL when they are no TrueType / OpenType font */
static font_file *file_for(const uint8_t *bytes, uint32_t n)
{
	for (font_file *f = files; f; f = f->next)
		if (f->size == n && !memcmp(f->data, bytes, n)) {
			f->refs++;
			return f;
		}
	font_file *f = calloc(1, sizeof(*f));
	uint8_t *data = malloc(n);
	if (!f || !data) {
		free(f);
		free(data);
		return NULL;
	}
	memcpy(data, bytes, n);
	const int start = stbtt_GetFontOffsetForIndex(data, 0);
	if (start < 0 || !tables_inside(data, n, (uint32_t)start) || !stbtt_InitFont(&f->info, data, start) ||
	    !(f->upem = (int)be16(data + f->info.head + 18))) {
		free(f);
		free(data);
		return NULL;
	}
	f->data = data;
	f->size = n;
	f->nglyphs = f->info.numGlyphs;
	stbtt_GetFontVMetrics(&f->info, &f->ascent, &f->descent, &f->leading);
	f->refs = 1;
	f->next = files;
	files = f;
	tlog("cg: CGFont: %u bytes, %d glyphs, %d units per em, ascent %d, descent %d, leading %d", (unsigned)n,
	     f->nglyphs, f->upem, f->ascent, f->descent, f->leading);
	return f;
}

/* the state free function of a CGFont */
static void file_release(void *p)
{
	font_file *f = p;
	if (--f->refs > 0)
		return;
	for (font_file **pp = &files; *pp; pp = &(*pp)->next)
		if (*pp == f) {
			*pp = f->next;
			break;
		}
	free(f->data);
	free(f);
}

static font_file *file_of(id font)
{
	return font && !(font & 3) && object_class(font) == CLS("CGFont") ? objc_state(font) : NULL;
}

/* ---- the PS Vita's button icons ---------------------------------------------------------------
 * services/simpsons_glyphs.c gives the private-use characters U+E000.. of the
 * game's texts the glyph ids BTN_GLYPH + n (beyond any font's glyphs); they are
 * drawn here as the Vita's buttons, in their colors, at the size of the text. */

#define BTN_GLYPH 0xff00
enum { B_CROSS, B_CIRCLE, B_SQUARE, B_TRIANGLE, B_L, B_R, B_START, B_SELECT, B_LSTICK, B_DPAD, B_ENTER, B_BACK, B_COUNT };

int simpsons_enter_is_circle(void) __attribute__((weak));   /* services/simpsons_input.c */

/* the icon of a glyph id, or -1; ENTER and BACK follow the system's enter button */
static int btn_of(uint32_t g)
{
	if (g < BTN_GLYPH || g >= BTN_GLYPH + B_COUNT)
		return -1;
	int b = (int)(g - BTN_GLYPH), circle = simpsons_enter_is_circle && simpsons_enter_is_circle();
	if (b == B_ENTER)
		return circle ? B_CIRCLE : B_CROSS;
	if (b == B_BACK)
		return circle ? B_CROSS : B_CIRCLE;
	return b;
}

/* an icon's advance in em */
static double btn_em(int b)
{
	switch (b) {
	case B_L: case B_R: return 1.35;
	case B_START: return 2.6;
	case B_SELECT: return 2.8;
	default: return 1.12;
	}
}

/* advance width in font units; 0 for glyphs the font does not have */
static int glyph_advance(const font_file *f, uint32_t g)
{
	int adv = 0;
	const int b = btn_of(g);
	if (b >= 0)
		return (int)(btn_em(b) * f->upem);
	if (g < (uint32_t)f->nglyphs)
		stbtt_GetGlyphHMetrics(&f->info, (int)g, &adv, NULL);
	return adv;
}

/* ---- glyph outlines in device space -------------------------------------------------------- */

typedef struct {
	cg_poly *v;                /* closed contours */
	int n, cap;
	int pcap;                  /* doubles allocated for the open contour v[n - 1] */
	double x, y;               /* the last point */
} outline;

static void ol_point(outline *o, double x, double y)
{
	cg_poly *c = &o->v[o->n - 1];
	if (c->n + 2 > o->pcap) {
		const int cap = o->pcap ? o->pcap * 2 : 64;
		double *p = realloc(c->p, cap * sizeof(double));
		if (!p)
			objc_fatal("cg: out of memory (glyph outline)");
		c->p = p;
		o->pcap = cap;
	}
	c->p[c->n++] = x;
	c->p[c->n++] = y;
	o->x = x;
	o->y = y;
}

/* the open contour is done: dropped when it encloses nothing (fewer than 3 points) */
static void ol_end(outline *o)
{
	if (o->n && o->v[o->n - 1].n < 6) {
		free(o->v[o->n - 1].p);
		o->n--;
	}
	o->pcap = 0;
}

static void ol_move(outline *o, double x, double y)
{
	ol_end(o);
	if (o->n == o->cap) {
		const int cap = o->cap ? o->cap * 2 : 16;
		cg_poly *v = realloc(o->v, cap * sizeof(*v));
		if (!v)
			objc_fatal("cg: out of memory (glyph outline)");
		o->v = v;
		o->cap = cap;
	}
	o->v[o->n++] = (cg_poly){ NULL, 0, 1 };
	ol_point(o, x, y);
}

static void ol_free(outline *o)
{
	for (int i = 0; i < o->n; i++)
		free(o->v[i].p);
	free(o->v);
}

static inline void map(const double m[6], double u, double v, double *x, double *y)
{
	*x = m[0] * u + m[2] * v + m[4];
	*y = m[1] * u + m[3] * v + m[5];
}

/* chords of a curve so that k dd / n^2 <= FLATNESS (dd: its largest second difference) */
static int chords(double dd, double k)
{
	const double n = ceil(sqrt(k * dd / FLATNESS));
	return n >= 1 ? (n < 128 ? (int)n : 128) : 1;   /* NaN: 1 */
}

/* the contours of glyph g with its origin at text-space x = pen; s: size / unitsPerEm,
 * m: text space -> device space. Quadratic chords are within dd / 4 n^2 of the
 * curve (|B''| = 2 |P0 - 2 P1 + P2|), cubic ones within 3 dd / 4 n^2. */
static void add_glyph_at(outline *o, const font_file *f, int g, double pen, double base, double s, const double m[6])
{
	stbtt_vertex *v = NULL;
	const int nv = stbtt_GetGlyphShape(&f->info, g, &v);
	for (int i = 0; i < nv; i++) {
		double x, y;
		map(m, pen + v[i].x * s, base + v[i].y * s, &x, &y);
		if (v[i].type == STBTT_vmove || !o->n) {
			ol_move(o, x, y);
			continue;
		}
		const double x0 = o->x, y0 = o->y;
		if (v[i].type == STBTT_vcurve) {
			double cx, cy;
			map(m, pen + v[i].cx * s, base + v[i].cy * s, &cx, &cy);
			const int n = chords(hypot(x0 - 2 * cx + x, y0 - 2 * cy + y), 0.25);
			for (int k = 1; k < n; k++) {
				const double t = (double)k / n, u = 1 - t;
				ol_point(o, u * u * x0 + 2 * u * t * cx + t * t * x, u * u * y0 + 2 * u * t * cy + t * t * y);
			}
		} else if (v[i].type == STBTT_vcubic) {
			double ax, ay, bx, by;
			map(m, pen + v[i].cx * s, base + v[i].cy * s, &ax, &ay);
			map(m, pen + v[i].cx1 * s, base + v[i].cy1 * s, &bx, &by);
			const int n = chords(fmax(hypot(x0 - 2 * ax + bx, y0 - 2 * ay + by), hypot(ax - 2 * bx + x, ay - 2 * by + y)), 0.75);
			for (int k = 1; k < n; k++) {
				const double t = (double)k / n, u = 1 - t;
				const double a = u * u * u, b = 3 * u * u * t, c = 3 * u * t * t, d = t * t * t;
				ol_point(o, a * x0 + b * ax + c * bx + d * x, a * y0 + b * ay + c * by + d * y);
			}
		}
		ol_point(o, x, y);   /* lines, and the curves' end points exactly */
	}
	stbtt_FreeShape(&f->info, v);
}

static void add_glyph(outline *o, const font_file *f, int g, double pen, double s, const double m[6])
{
	add_glyph_at(o, f, g, pen, 0, s, m);
}

/* ---- the button icons' shapes (text space: y up, the baseline at 0) ---------------------- */

static void ic_poly(outline *o, const double m[6], const double *xy, int n, int hole)
{
	for (int k = 0; k < n; k++) {
		const int i = hole ? n - 1 - k : k;
		double x, y;
		map(m, xy[2 * i], xy[2 * i + 1], &x, &y);
		if (k == 0)
			ol_move(o, x, y);
		else
			ol_point(o, x, y);
	}
}

static void ic_circle(outline *o, const double m[6], double cx, double cy, double r, int hole)
{
	double xy[2 * 48];
	for (int k = 0; k < 48; k++) {
		const double a = 2 * M_PI * k / 48;
		xy[2 * k] = cx + r * cos(a);
		xy[2 * k + 1] = cy + r * sin(a);
	}
	ic_poly(o, m, xy, 48, hole);
}

static void ic_rect(outline *o, const double m[6], double cx, double cy, double hw, double hh, double ang, int hole)
{
	static const double px[4] = { -1, 1, 1, -1 }, py[4] = { -1, -1, 1, 1 };
	const double c = cos(ang), sn = sin(ang);
	double xy[8];
	for (int i = 0; i < 4; i++) {
		xy[2 * i] = cx + px[i] * hw * c - py[i] * hh * sn;
		xy[2 * i + 1] = cy + px[i] * hw * sn + py[i] * hh * c;
	}
	ic_poly(o, m, xy, 4, hole);
}

/* a rounded bar: half-circles of radius hh at both ends */
static void ic_pill(outline *o, const double m[6], double cx, double cy, double hw, double hh, int hole)
{
	double xy[2 * 40];
	for (int k = 0; k < 20; k++) {
		const double a = -M_PI / 2 + M_PI * k / 19;
		xy[2 * k] = cx + hw - hh + hh * cos(a);
		xy[2 * k + 1] = cy + hh * sin(a);
		xy[2 * (20 + k)] = cx - hw + hh - hh * cos(a);
		xy[2 * (20 + k) + 1] = cy - hh * sin(a);
	}
	ic_poly(o, m, xy, 40, hole);
}

static void ic_triangle(outline *o, const double m[6], double cx, double cy, double r, int hole)
{
	double xy[6];
	for (int k = 0; k < 3; k++) {
		const double a = M_PI / 2 + 2 * M_PI * k / 3;
		xy[2 * k] = cx + r * cos(a);
		xy[2 * k + 1] = cy + r * sin(a);
	}
	ic_poly(o, m, xy, 3, hole);
}

/* fill what the outline holds in a color (the text's alpha), then empty it */
static void ic_fill(cg_ctx *st, outline *o, float r, float g, float b)
{
	ol_end(o);
	if (o->n) {
		cg_color c = st->gs.fill;
		c.r = r;
		c.g = g;
		c.b = b;
		c.gray = 0;
		c.has_gray = 0;
		c.model = CG_MODEL_RGB;
		cg_fill_polygons(st, o->v, o->n, &c, st->gs.blend);
	}
	ol_free(o);
	memset(o, 0, sizeof(*o));
}

/* a word of the font's capitals, centered on (cx, cy), `k` ems high */
static void ic_word(outline *o, const font_file *f, const char *w, double cx, double cy, double em, double k,
                    const double m[6])
{
	const double s2 = em * k / f->upem;
	double width = 0;
	for (const char *c = w; *c; c++)
		width += glyph_advance(f, (uint32_t)stbtt_FindGlyphIndex(&f->info, *c)) * s2;
	double pen = cx - width / 2;
	const double base = cy - 0.36 * em * k;
	for (const char *c = w; *c; c++) {
		const int g = stbtt_FindGlyphIndex(&f->info, *c);
		add_glyph_at(o, f, g, pen, base, s2, m);
		pen += glyph_advance(f, (uint32_t)g) * s2;
	}
}

/* button icon b at the pen (text space), `em` text-space units to the em */
static void draw_button(cg_ctx *st, const font_file *f, int b, double pen, double em, const double m[6])
{
	outline o = { 0 };
	const double cx = pen + btn_em(b) * em / 2, cy = 0.36 * em, R = 0.47 * em;
	const float rim = 0.78f, face = 0.17f, white = 0.96f;
	if (b == B_L || b == B_R || b == B_START || b == B_SELECT) {
		const double hw = btn_em(b) * em * 0.46, hh = 0.38 * em;
		ic_pill(&o, m, cx, cy, hw, hh, 0);
		ic_fill(st, &o, rim, rim, rim);
		ic_pill(&o, m, cx, cy, hw - 0.06 * em, hh - 0.06 * em, 0);
		ic_fill(st, &o, face, face, face);
		const char *w = b == B_L ? "L" : b == B_R ? "R" : b == B_START ? "START" : "SELECT";
		ic_word(&o, f, w, cx, cy, em, b == B_L || b == B_R ? 0.62 : 0.42, m);
		ic_fill(st, &o, white, white, white);
		return;
	}
	ic_circle(&o, m, cx, cy, R, 0);
	ic_fill(st, &o, rim, rim, rim);
	ic_circle(&o, m, cx, cy, R * 0.86, 0);
	ic_fill(st, &o, face, face, face);
	switch (b) {
	case B_CROSS:
		ic_rect(&o, m, cx, cy, 0.46 * R, 0.09 * R, M_PI / 4, 0);
		ic_rect(&o, m, cx, cy, 0.46 * R, 0.09 * R, -M_PI / 4, 0);
		ic_fill(st, &o, 0.50f, 0.66f, 0.92f);
		break;
	case B_CIRCLE:
		ic_circle(&o, m, cx, cy, 0.42 * R, 0);
		ic_circle(&o, m, cx, cy, 0.28 * R, 1);
		ic_fill(st, &o, 0.96f, 0.42f, 0.42f);
		break;
	case B_SQUARE:
		ic_rect(&o, m, cx, cy, 0.35 * R, 0.35 * R, 0, 0);
		ic_rect(&o, m, cx, cy, 0.22 * R, 0.22 * R, 0, 1);
		ic_fill(st, &o, 0.91f, 0.56f, 0.82f);
		break;
	case B_TRIANGLE:
		ic_triangle(&o, m, cx, cy - 0.05 * R, 0.50 * R, 0);
		ic_triangle(&o, m, cx, cy - 0.05 * R, 0.25 * R, 1);
		ic_fill(st, &o, 0.25f, 0.84f, 0.65f);
		break;
	case B_LSTICK:
		ic_circle(&o, m, cx, cy, 0.56 * R, 0);
		ic_fill(st, &o, 0.62f, 0.62f, 0.62f);
		ic_circle(&o, m, cx, cy, 0.30 * R, 0);
		ic_fill(st, &o, 0.40f, 0.40f, 0.40f);
		break;
	case B_DPAD:
		ic_rect(&o, m, cx, cy, 0.52 * R, 0.17 * R, 0, 0);
		ic_rect(&o, m, cx, cy, 0.17 * R, 0.52 * R, 0, 0);
		ic_fill(st, &o, white, white, white);
		break;
	}
	ol_free(&o);
}

/* ---- guest entry points ------------------------------------------------------------------ */

static cg_ctx *ctx_of(const char *name, id c)
{
	cg_ctx *st = cg_context(c);
	if (!st && c) {
		char key[80];
		snprintf(key, sizeof(key), "cg:%s:%08x", name, (unsigned)c);
		objc_warn_once(key, "cg: %s: invalid context 0x%08x", name, (unsigned)c);
	}
	return st;
}

/* +1 CGFont of the provider's bytes, or NULL when they are no font */
id hle_CGFontCreateWithDataProvider(id provider)
{
	uint32_t n = 0;
	const uint8_t *bytes = cg_provider_bytes(provider, &n);
	font_file *f = bytes && n >= 64 ? file_for(bytes, n) : NULL;
	if (!f) {
		char key[48];
		snprintf(key, sizeof(key), "cgfont:%08x", (unsigned)provider);
		objc_warn_once(key, "cg: CGFontCreateWithDataProvider: the %u bytes of provider 0x%08x are no TrueType / OpenType font",
		               (unsigned)n, (unsigned)provider);
		return 0;
	}
	id o = objc_alloc(CLS("CGFont"));
	objc_set_state(o, f, file_release);
	return o;
}

id hle_CGFontRetain(id font) { return objc_retain(font); }
void hle_CGFontRelease(id font) { objc_release(font); }

int hle_CGFontGetUnitsPerEm(id font)
{
	const font_file *f = file_of(font);
	return f ? f->upem : 0;
}

int hle_CGFontGetAscent(id font)
{
	const font_file *f = file_of(font);
	return f ? f->ascent : 0;
}

/* negative (below the baseline) */
int hle_CGFontGetDescent(id font)
{
	const font_file *f = file_of(font);
	return f ? f->descent : 0;
}

int hle_CGFontGetLeading(id font)
{
	const font_file *f = file_of(font);
	return f ? f->leading : 0;
}

/* advances[i] (int, glyph units) of the CGGlyphs (uint16) */
signed char hle_CGFontGetGlyphAdvances(id font, void *glyphs, size_t count, void *advances)
{
	const font_file *f = file_of(font);
	if (!f || (count && (!glyphs || !advances)))
		return 0;
	const uint8_t *g = glyphs;
	uint8_t *out = advances;
	for (size_t i = 0; i < count; i++) {
		uint16_t gid;
		memcpy(&gid, g + i * 2, 2);
		const int32_t adv = glyph_advance(f, gid);
		memcpy(out + i * 4, &adv, 4);
	}
	return 1;
}

/* the gstate keeps a reference (cg.c: saved states too) */
void hle_CGContextSetFont(id c, id font)
{
	cg_ctx *s = ctx_of("CGContextSetFont", c);
	if (!s)
		return;
	if (font && !file_of(font)) {
		char key[48];
		snprintf(key, sizeof(key), "cgfont:set:%08x", (unsigned)font);
		objc_warn_once(key, "cg: CGContextSetFont: 0x%08x is not a CGFont", (unsigned)font);
		return;
	}
	const id old = s->gs.font;
	s->gs.font = objc_retain(font);
	objc_release(old);
}

void hle_CGContextSetFontSize(id c, float size)
{
	cg_ctx *s = ctx_of("CGContextSetFontSize", c);
	if (s)
		s->gs.font_size = size;
}

void hle_CGContextSetTextMatrix(id c, CGAffineTransform t)
{
	cg_ctx *s = ctx_of("CGContextSetTextMatrix", c);
	if (s)
		s->text_matrix = t;
}

void hle_CGContextSetTextDrawingMode(id c, int mode)
{
	cg_ctx *s = ctx_of("CGContextSetTextDrawingMode", c);
	if (!s)
		return;
	if (mode < 0 || mode > 7) {
		objc_warn_once("cgfont:mode", "cg: CGContextSetTextDrawingMode: invalid mode %d", mode);
		return;
	}
	s->gs.text_mode = mode;
}

/* The glyphs at the text position with the current font, size, text matrix
 * and drawing mode; the text position moves on by their advances. */
static void show_glyphs(cg_ctx *st, const uint8_t *glyphs, size_t count)
{
	const font_file *f = file_of(st->gs.font);
	if (!f) {
		objc_warn_once("cgfont:nofont", "cg: CGContextShowGlyphsAtPoint: no font (CGContextSetFont)");
		return;
	}
	const int mode = st->gs.text_mode;
	const int fill = mode == 0 || mode == 2 || mode == 4 || mode == 6, stroke = mode == 1 || mode == 2 || mode == 5 || mode == 6;
	if (mode >= 4)
		objc_warn_once("cgfont:clip", "cg: text drawing mode %d: the text is drawn but does not clip", mode);
	const double s = (double)st->gs.font_size / f->upem;
	const CGAffineTransform tm = st->text_matrix, t = st->gs.ctm;
	const double m[6] = {   /* text space -> user space (text matrix) -> device space (CTM) */
		(double)tm.a * t.a + (double)tm.b * t.c, (double)tm.a * t.b + (double)tm.b * t.d,
		(double)tm.c * t.a + (double)tm.d * t.c, (double)tm.c * t.b + (double)tm.d * t.d,
		(double)tm.tx * t.a + (double)tm.ty * t.c + t.tx, (double)tm.tx * t.b + (double)tm.ty * t.d + t.ty,
	};
	outline o = { 0 };
	double pen = 0;
	for (size_t i = 0; i < count; i++) {
		uint16_t g;
		memcpy(&g, glyphs + i * 2, 2);
		const int b = btn_of(g);
		if (b >= 0 && fill && s != 0)
			draw_button(st, f, b, pen, f->upem * s, m);
		else if ((fill || stroke) && s != 0 && b < 0)
			add_glyph(&o, f, g, pen, s, m);
		pen += glyph_advance(f, g) * s;
	}
	ol_end(&o);
	if (o.n && fill)
		cg_fill_polygons(st, o.v, o.n, &st->gs.fill, st->gs.blend);
	if (o.n && stroke)
		cg_stroke_polygons(st, o.v, o.n);
	ol_free(&o);
	st->text_matrix.tx = (float)(tm.tx + tm.a * pen);
	st->text_matrix.ty = (float)(tm.ty + tm.b * pen);
}

void hle_CGContextShowGlyphsAtPoint(id c, float x, float y, void *glyphs, size_t count)
{
	cg_ctx *s = ctx_of("CGContextShowGlyphsAtPoint", c);
	if (!s)
		return;
	s->text_matrix.tx = x;   /* CGContextSetTextPosition */
	s->text_matrix.ty = y;
	if (glyphs && count && count < (1u << 20))
		show_glyphs(s, glyphs, count);
}
