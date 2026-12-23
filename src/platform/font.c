/*
 * Text rendering with the system PVF fonts. Each distinct string is drawn
 * once into an 8-bit alpha texture at a fixed pixel size and then scaled.
 * Hangul goes to the Korean font; other characters to the Latin font
 * (accented letters), then the default (Japanese) font, then the Korean
 * one, whichever has the glyph. The pixel size is calibrated from the
 * fonts' own metrics at start-up instead of assuming what a given char
 * size produces.
 */
#include <psp2/pvf.h>

#include <malloc.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "font.h"
#include "gfx.h"
#include "log.h"

#define BASE_LINE_PX 40.0f
#define CAP_PX 24.0f /* rendered height of capital letters */
#define TEXT_CACHE 64

typedef struct {
	char *str;
	texture *tex;
	float width_px; /* advance width at the base size */
	uint32_t last_use;
} text_entry;

static ScePvfLibId lib;
static ScePvfFontId font_latin, font_default, font_korean;
static float ascender_px = 32, line_px = BASE_LINE_PX;
static text_entry cache[TEXT_CACHE];
static uint32_t cache_tick;
static int ready;

/* Sony's libraries use the hard-float AAPCS: float arguments travel in VFP
 * registers. This program is built soft-float for the Android libraries, so
 * a plain call would pass the floats in core registers and PVF would read
 * whatever the VFP registers held (glyphs came out about 1 px tall). The
 * three PVF functions that take floats are called through pointers with
 * the VFP calling convention instead. */
typedef ScePvfError (*pvf_em_fn)(ScePvfLibId, ScePvfFloat32) __attribute__((pcs("aapcs-vfp")));
typedef ScePvfError (*pvf_res_fn)(ScePvfLibId, ScePvfFloat32, ScePvfFloat32) __attribute__((pcs("aapcs-vfp")));
typedef ScePvfError (*pvf_size_fn)(ScePvfFontId, ScePvfFloat32, ScePvfFloat32) __attribute__((pcs("aapcs-vfp")));
#define pvf_set_em(l, v) ((pvf_em_fn)(void *)scePvfSetEM)(l, v)
#define pvf_set_resolution(l, h, v) ((pvf_res_fn)(void *)scePvfSetResolution)(l, h, v)
#define pvf_set_char_size(f, h, v) ((pvf_size_fn)(void *)scePvfSetCharSize)(f, h, v)

static void *pvf_alloc(void *u, unsigned int size) { (void)u; return memalign(4, (size + 3) & ~3u); }
static void *pvf_realloc(void *u, void *p, unsigned int size) { (void)u; return realloc(p, (size + 3) & ~3u); }
static void pvf_free(void *u, void *p) { (void)u; free(p); }

static ScePvfFontId open_font(int language)
{
	ScePvfFontStyleInfo style;
	memset(&style, 0, sizeof(style));
	style.languageCode = language;
	style.familyCode = SCE_PVF_DEFAULT_FAMILY_CODE;
	style.style = SCE_PVF_DEFAULT_STYLE_CODE;
	ScePvfError err = 0;
	ScePvfFontIndex index = scePvfFindOptimumFont(lib, &style, &err);
	if (err)
		return NULL;
	ScePvfFontId f = scePvfOpen(lib, index, 0, &err);
	return err ? NULL : f;
}

static int utf8_next(const char **s);

/* Extent above and below the baseline of the characters of `probe` that the
 * font has, in pixels at its current char size. */
static void glyph_extents(ScePvfFontId f, const char *probe, float *above, float *below)
{
	for (const char *p = probe; *p;) {
		int c = utf8_next(&p);
		ScePvfCharInfo ci;
		if (!scePvfIsElement(f, (ScePvfCharCode)c) || scePvfGetCharInfo(f, (ScePvfCharCode)c, &ci) != 0)
			continue;
		float up = ci.glyphMetrics.horizontalBearingY64 / 64.0f;
		float down = ci.glyphMetrics.height64 / 64.0f - up;
		if (up > *above)
			*above = up;
		if (down > *below)
			*below = down;
	}
}

int font_init(void)
{
	ScePvfInitRec init = { NULL, 4, NULL, NULL, pvf_alloc, pvf_realloc, pvf_free };
	ScePvfError err = 0;
	lib = scePvfNewLib(&init, &err);
	if (err) {
		tlog("pvf: scePvfNewLib failed 0x%08X", (unsigned)err);
		return -1;
	}
	/* same EM/resolution setup as libvita2d */
	pvf_set_em(lib, 72.0f / (10.125f * 128.0f));
	pvf_set_resolution(lib, 128.0f, 128.0f);
	font_latin = open_font(SCE_PVF_LANGUAGE_LATIN);
	font_default = open_font(SCE_PVF_DEFAULT_LANGUAGE_CODE);
	font_korean = open_font(SCE_PVF_LANGUAGE_K);
	ScePvfFontId primary = font_latin ? font_latin : font_default ? font_default : font_korean;
	if (!primary) {
		tlog("pvf: no system font");
		return -1;
	}
	/* Calibrate from real glyphs: measure the cap height of 'A' at one size
	 * and scale it to CAP_PX (twice, as hinting makes it slightly non-linear). */
	static const char latin[] = "ÁÉÍÓÚÑÄÖÜÅAbdfhklgjpqyÇ";
	static const char *const probes[3] = { latin, "漢字あア", "한글가" };
	ScePvfFontId fonts[3] = { font_latin, font_default, font_korean };
	float size = 10.125f, cap = 0, unused = 0, descender_px = 0;
	for (int pass = 0; pass < 2; pass++) {
		pvf_set_char_size(primary, size, size);
		cap = unused = 0;
		glyph_extents(primary, "A", &cap, &unused);
		if (cap <= 0.01f)
			break;
		size *= CAP_PX / cap;
	}
	/* one baseline for all fonts: the tallest glyph above it, the deepest below */
	ascender_px = 0;
	for (int i = 0; i < 3; i++) {
		if (!fonts[i])
			continue;
		pvf_set_char_size(fonts[i], size, size);
		glyph_extents(fonts[i], probes[i], &ascender_px, &descender_px);
		glyph_extents(fonts[i], latin, &ascender_px, &descender_px);
	}
	line_px = ascender_px + descender_px + 2;
	if (cap <= 0.01f || line_px < 8) {
		tlog("pvf: glyph metrics unusable (cap %.3f px), using defaults", cap);
		line_px = BASE_LINE_PX;
		ascender_px = BASE_LINE_PX * 0.8f;
	}
	tlog("pvf: char size %.2f, cap %.1f px, line %.1f px, ascender %.1f px", size, CAP_PX, line_px, ascender_px);
	ready = 1;
	return 0;
}

static int utf8_next(const char **s)
{
	const unsigned char *p = (const unsigned char *)*s;
	int c = *p++;
	if (c >= 0xf0 && p[0] && p[1] && p[2]) { c = ((c & 7) << 18) | ((p[0] & 63) << 12) | ((p[1] & 63) << 6) | (p[2] & 63); p += 3; }
	else if (c >= 0xe0 && p[0] && p[1]) { c = ((c & 15) << 12) | ((p[0] & 63) << 6) | (p[1] & 63); p += 2; }
	else if (c >= 0xc0 && p[0]) { c = ((c & 31) << 6) | (p[0] & 63); p += 1; }
	*s = (const char *)p;
	return c;
}

static int is_hangul(int c)
{
	return (c >= 0x1100 && c <= 0x11ff) || (c >= 0x3130 && c <= 0x318f) || (c >= 0xac00 && c <= 0xd7af);
}

static ScePvfFontId font_for(int c)
{
	ScePvfFontId order[4];
	int n = 0;
	if (is_hangul(c) && font_korean)
		order[n++] = font_korean;
	if (font_latin)
		order[n++] = font_latin;
	if (font_default)
		order[n++] = font_default;
	if (font_korean && !is_hangul(c))
		order[n++] = font_korean;
	for (int i = 0; i < n; i++)
		if (scePvfIsElement(order[i], (ScePvfCharCode)c))
			return order[i];
	return order[0];
}

static text_entry *render(const char *str)
{
	cache_tick++;
	text_entry *victim = &cache[0];
	for (int i = 0; i < TEXT_CACHE; i++) {
		if (cache[i].str && !strcmp(cache[i].str, str)) {
			cache[i].last_use = cache_tick;
			return &cache[i];
		}
		if (!cache[i].str) {
			victim = &cache[i];
			break;
		}
		if (cache[i].last_use < victim->last_use)
			victim = &cache[i];
	}
	text_entry *e = victim;
	if (e->str) {
		free(e->str);
		gfx_free_texture(e->tex);
		memset(e, 0, sizeof(*e));
	}
	/* measure */
	float pen = 0;
	for (const char *p = str; *p;) {
		int c = utf8_next(&p);
		if (c > 0xffff)
			c = '?';
		ScePvfCharInfo ci;
		if (scePvfGetCharInfo(font_for(c), (ScePvfCharCode)c, &ci) == 0)
			pen += ci.glyphMetrics.horizontalAdvance64 / 64.0f;
	}
	int w = (int)ceilf(pen) + 4, hgt = (int)ceilf(line_px) + 4;
	if (w < 4)
		w = 4;
	if (w > 2048)
		w = 2048;
	uint8_t *buf = calloc(1, (size_t)w * hgt);
	float x = 2;
	for (const char *p = str; *p;) {
		int c = utf8_next(&p);
		if (c > 0xffff)
			c = '?';
		ScePvfFontId f = font_for(c);
		ScePvfCharInfo ci;
		if (scePvfGetCharInfo(f, (ScePvfCharCode)c, &ci) != 0)
			continue;
		if (x >= (float)(w - 2))
			break;
		ScePvfUserImageBufferRec img;
		memset(&img, 0, sizeof(img));
		img.pixelFormat = SCE_PVF_USERIMAGE_DIRECT8;
		img.xPos64 = (int)(x * 64.0f);
		img.yPos64 = (int)((2 + ascender_px) * 64.0f); /* glyph origin on the baseline */
		img.rect.width = w;
		img.rect.height = hgt;
		img.bytesPerLine = w;
		img.buffer = buf;
		scePvfGetCharGlyphImage(f, (ScePvfCharCode)c, &img);
		x += ci.glyphMetrics.horizontalAdvance64 / 64.0f;
	}
	e->str = strdup(str);
	e->tex = gfx_texture_from_alpha(buf, w, hgt);
	e->width_px = pen;
	e->last_use = cache_tick;
	free(buf);
	return e;
}

float font_width(const char *utf8, float size)
{
	if (!ready || !utf8 || !*utf8)
		return 0;
	return render(utf8)->width_px * (size / line_px);
}

float font_draw(const char *utf8, float x, float y, float size, uint32_t color, int align, float max_w)
{
	if (!ready || !utf8 || !*utf8)
		return 0;
	text_entry *e = render(utf8);
	float scale = size / line_px; /* dp per texture pixel */
	float w = e->width_px * scale;
	if (max_w > 0 && w > max_w) {
		scale *= max_w / w;
		w = max_w;
	}
	if (align == ALIGN_CENTER)
		x -= w / 2;
	else if (align == ALIGN_RIGHT)
		x -= w;
	float dy = (size - line_px * scale) / 2; /* keep the vertical centre when shrunk */
	gfx_draw(e->tex, x - 2 * scale, y - 2 * scale + dy, e->tex->w * scale, e->tex->h * scale, color);
	return w;
}
