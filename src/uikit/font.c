/*
 * UIFont HLE.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cg/cg.h"

/* ---- Helvetica (= Arial) advance widths, 2048 units: U+0020..U+007E then U+00A0..U+00FF ---- */

static const uint16_t W_REGULAR[191] = {
	569, 569, 727, 1139, 1139, 1821, 1366, 391, 682, 682, 797, 1196, 569, 682, 569, 569, 1139, 1139, 1139,
	1139, 1139, 1139, 1139, 1139, 1139, 1139, 569, 569, 1196, 1196, 1196, 1139, 2079, 1366, 1366, 1479, 1479, 1366,
	1251, 1593, 1479, 569, 1024, 1366, 1139, 1706, 1479, 1593, 1366, 1593, 1479, 1366, 1251, 1479, 1366, 1933, 1366,
	1366, 1251, 569, 569, 569, 961, 1139, 682, 1139, 1139, 1024, 1139, 1139, 569, 1139, 1139, 455, 455, 1024,
	455, 1706, 1139, 1139, 1139, 1139, 682, 1024, 569, 1139, 1024, 1479, 1024, 1024, 1024, 684, 532, 684, 1196,
	569, 682, 1139, 1139, 1139, 1139, 532, 1139, 682, 1509, 758, 1139, 1196, 682, 1509, 1131, 819, 1124, 682,
	682, 682, 1180, 1100, 682, 682, 682, 748, 1139, 1708, 1708, 1708, 1251, 1366, 1366, 1366, 1366, 1366, 1366,
	2048, 1479, 1366, 1366, 1366, 1366, 569, 569, 569, 569, 1479, 1479, 1593, 1593, 1593, 1593, 1593, 1196, 1593,
	1479, 1479, 1479, 1479, 1366, 1366, 1251, 1139, 1139, 1139, 1139, 1139, 1139, 1821, 1024, 1139, 1139, 1139, 1139,
	569, 569, 569, 569, 1139, 1139, 1139, 1139, 1139, 1139, 1139, 1124, 1251, 1139, 1139, 1139, 1139, 1024, 1139,
	1024,
};
static const uint16_t W_BOLD[191] = {
	569, 682, 971, 1139, 1139, 1821, 1479, 487, 682, 682, 797, 1196, 569, 682, 569, 569, 1139, 1139, 1139,
	1139, 1139, 1139, 1139, 1139, 1139, 1139, 682, 682, 1196, 1196, 1196, 1251, 1997, 1479, 1479, 1479, 1479, 1366,
	1251, 1593, 1479, 569, 1139, 1479, 1251, 1706, 1479, 1593, 1366, 1593, 1479, 1366, 1251, 1479, 1366, 1933, 1366,
	1366, 1251, 682, 569, 682, 1196, 1139, 682, 1139, 1251, 1139, 1251, 1139, 682, 1251, 1251, 569, 569, 1139,
	569, 1821, 1251, 1251, 1251, 1251, 797, 1139, 682, 1251, 1139, 1593, 1139, 1139, 1024, 797, 573, 797, 1196,
	569, 682, 1139, 1139, 1139, 1139, 573, 1139, 682, 1509, 758, 1139, 1196, 682, 1509, 1131, 819, 1124, 682,
	682, 682, 1180, 1139, 682, 682, 682, 748, 1139, 1708, 1708, 1708, 1251, 1479, 1479, 1479, 1479, 1479, 1479,
	2048, 1479, 1366, 1366, 1366, 1366, 569, 569, 569, 569, 1479, 1479, 1593, 1593, 1593, 1593, 1593, 1196, 1593,
	1479, 1479, 1479, 1479, 1366, 1366, 1251, 1139, 1139, 1139, 1139, 1139, 1139, 1821, 1139, 1139, 1139, 1139, 1139,
	569, 569, 569, 569, 1251, 1251, 1251, 1251, 1251, 1251, 1251, 1124, 1251, 1251, 1251, 1251, 1251, 1139, 1251,
	1139,
};

/* a few punctuation marks outside Latin-1: both weights, then regular / bold */
static int extra_width(uint32_t cp, int bold)
{
	switch (cp) {
	case 0x2026: return 2048;
	case 0x2013: return 1139;
	case 0x2014: return 2048;
	case 0x2022: return 717;
	case 0x20ac: return 1139;
	case 0x2122: return 2048;
	case 0x2018: case 0x2019: return bold ? 569 : 455;
	case 0x201c: case 0x201d: return bold ? 1024 : 682;
	default: return 0;
	}
}

/* ---- character classes ---- */

/* East Asian wide and fullwidth characters (UAX #11): the CJK fallback range */
int uifont_is_wide(uint32_t cp)
{
	return (cp >= 0x1100 && cp <= 0x115f) || (cp >= 0x2e80 && cp <= 0x303e) || (cp >= 0x3041 && cp <= 0x33ff) ||
	       (cp >= 0x3400 && cp <= 0x4dbf) || (cp >= 0x4e00 && cp <= 0x9fff) || (cp >= 0xa000 && cp <= 0xa4cf) ||
	       (cp >= 0xa960 && cp <= 0xa97f) || (cp >= 0xac00 && cp <= 0xd7a3) || (cp >= 0xf900 && cp <= 0xfaff) ||
	       (cp >= 0xfe30 && cp <= 0xfe4f) || (cp >= 0xff00 && cp <= 0xff60) || (cp >= 0xffe0 && cp <= 0xffe6) ||
	       (cp >= 0x20000 && cp <= 0x3fffd);
}

int uifont_is_hangul(uint32_t cp)
{
	return (cp >= 0xac00 && cp <= 0xd7a3) || (cp >= 0x1100 && cp <= 0x11ff) || (cp >= 0x3130 && cp <= 0x318f);
}

int uifont_is_mark(uint32_t cp)
{
	return (cp >= 0x300 && cp <= 0x36f) || (cp >= 0x1ab0 && cp <= 0x1aff) || (cp >= 0x20d0 && cp <= 0x20ff) ||
	       (cp >= 0xfe00 && cp <= 0xfe0f) || (cp >= 0xfe20 && cp <= 0xfe2f) || cp == 0x200d || cp == 0x3099 ||
	       cp == 0x309a;
}

/* zero-width controls (line separators, tabs and newlines in single-line text) */
int uifont_is_control(uint32_t cp)
{
	return cp < 0x20 || cp == 0x7f || (cp >= 0x80 && cp < 0xa0) || cp == 0x200b || cp == 0xfeff || cp == 0x2028 ||
	       cp == 0x2029;
}

/* fallback advance width in em of one code point without a font */
double uifont_table_width(int table, uint32_t cp)
{
	if (uifont_is_control(cp) || uifont_is_mark(cp))
		return 0;
	if (table == UIFONT_TABLE_MONO)
		return uifont_is_wide(cp) ? 1 : 0.6;
	const uint16_t *W = table == UIFONT_TABLE_BOLD ? W_BOLD : W_REGULAR;
	if (cp >= 0x20 && cp < 0x7f)
		return W[cp - 0x20] / 2048.0;
	if (cp >= 0xa0 && cp <= 0xff)
		return W[cp - 0xa0 + 95] / 2048.0;
	const int e = extra_width(cp, table == UIFONT_TABLE_BOLD);
	if (e)
		return e / 2048.0;
	if (uifont_is_wide(cp))
		return 1;
	return table == UIFONT_TABLE_BOLD ? 0.611 : 0.556;
}

/* ---- faces ---- */

/* metrics per em: asc, desc (negative), leading, cap, xh */
static const uifont_metrics M_HELVETICA = { 1577 / 2048.0, -471 / 2048.0, 307 / 2048.0, 1469 / 2048.0, 1071 / 2048.0 };
static const uifont_metrics M_NEUE = { 0.952, -0.2134, 0.028, 0.714, 0.517 };
static const uifont_metrics M_ARIAL = { 1854 / 2048.0, -434 / 2048.0, 67 / 2048.0, 1467 / 2048.0, 1062 / 2048.0 };
const uifont_metrics UIFONT_CJK_METRICS = { 0.88, -0.12, 0, 0.73, 0.53 };
static const uifont_metrics M_SERIF = { 0.891, -0.216, 0.042, 0.662, 0.448 };
static const uifont_metrics M_MONO = { 0.754, -0.246, 0, 0.571, 0.423 };
static const uifont_metrics M_GENERIC = { 0.9, -0.22, 0.03, 0.7, 0.5 };

#define R UIFONT_TABLE_REGULAR
#define B UIFONT_TABLE_BOLD
#define MO UIFONT_TABLE_MONO
/* name (PostScript), family, weight, italic, metrics, width table, generic family */
static const uifont_face FACES[] = {
	{ "Helvetica", "Helvetica", 400, 0, &M_HELVETICA, R, UIFONT_SANS },
	{ "Helvetica-Bold", "Helvetica", 700, 0, &M_HELVETICA, B, UIFONT_SANS },
	{ "Helvetica-Oblique", "Helvetica", 400, 1, &M_HELVETICA, R, UIFONT_SANS },
	{ "Helvetica-BoldOblique", "Helvetica", 700, 1, &M_HELVETICA, B, UIFONT_SANS },
	{ "Helvetica-Light", "Helvetica", 300, 0, &M_HELVETICA, R, UIFONT_SANS },
	{ "Helvetica-LightOblique", "Helvetica", 300, 1, &M_HELVETICA, R, UIFONT_SANS },
	{ "HelveticaNeue", "Helvetica Neue", 400, 0, &M_NEUE, R, UIFONT_SANS },
	{ "HelveticaNeue-Bold", "Helvetica Neue", 700, 0, &M_NEUE, B, UIFONT_SANS },
	{ "HelveticaNeue-Italic", "Helvetica Neue", 400, 1, &M_NEUE, R, UIFONT_SANS },
	{ "HelveticaNeue-BoldItalic", "Helvetica Neue", 700, 1, &M_NEUE, B, UIFONT_SANS },
	{ "HelveticaNeue-Light", "Helvetica Neue", 300, 0, &M_NEUE, R, UIFONT_SANS },
	{ "HelveticaNeue-LightItalic", "Helvetica Neue", 300, 1, &M_NEUE, R, UIFONT_SANS },
	{ "HelveticaNeue-Medium", "Helvetica Neue", 500, 0, &M_NEUE, R, UIFONT_SANS },
	{ "HelveticaNeue-MediumItalic", "Helvetica Neue", 500, 1, &M_NEUE, R, UIFONT_SANS },
	{ "HelveticaNeue-UltraLight", "Helvetica Neue", 200, 0, &M_NEUE, R, UIFONT_SANS },
	{ "HelveticaNeue-UltraLightItalic", "Helvetica Neue", 200, 1, &M_NEUE, R, UIFONT_SANS },
	{ "HelveticaNeue-Thin", "Helvetica Neue", 100, 0, &M_NEUE, R, UIFONT_SANS },
	{ "HelveticaNeue-ThinItalic", "Helvetica Neue", 100, 1, &M_NEUE, R, UIFONT_SANS },
	{ "HelveticaNeue-CondensedBold", "Helvetica Neue", 700, 0, &M_NEUE, B, UIFONT_SANS },
	{ "HelveticaNeue-CondensedBlack", "Helvetica Neue", 900, 0, &M_NEUE, B, UIFONT_SANS },
	/* iOS 7 system fonts */
	{ ".HelveticaNeueInterface-M3", ".Helvetica Neue Interface", 400, 0, &M_NEUE, R, UIFONT_SANS },
	{ ".HelveticaNeueInterface-MediumP4", ".Helvetica Neue Interface", 700, 0, &M_NEUE, B, UIFONT_SANS },
	{ ".HelveticaNeueInterface-Italic", ".Helvetica Neue Interface", 400, 1, &M_NEUE, R, UIFONT_SANS },
	{ "ArialMT", "Arial", 400, 0, &M_ARIAL, R, UIFONT_SANS },
	{ "Arial-BoldMT", "Arial", 700, 0, &M_ARIAL, B, UIFONT_SANS },
	{ "Arial-ItalicMT", "Arial", 400, 1, &M_ARIAL, R, UIFONT_SANS },
	{ "Arial-BoldItalicMT", "Arial", 700, 1, &M_ARIAL, B, UIFONT_SANS },
	{ "AppleSDGothicNeo-Regular", "Apple SD Gothic Neo", 400, 0, &UIFONT_CJK_METRICS, R, UIFONT_SANS },
	{ "AppleSDGothicNeo-Bold", "Apple SD Gothic Neo", 700, 0, &UIFONT_CJK_METRICS, B, UIFONT_SANS },
	{ "AppleSDGothicNeo-Light", "Apple SD Gothic Neo", 300, 0, &UIFONT_CJK_METRICS, R, UIFONT_SANS },
	{ "AppleSDGothicNeo-Medium", "Apple SD Gothic Neo", 500, 0, &UIFONT_CJK_METRICS, R, UIFONT_SANS },
	{ "AppleSDGothicNeo-SemiBold", "Apple SD Gothic Neo", 600, 0, &UIFONT_CJK_METRICS, B, UIFONT_SANS },
	{ "AppleSDGothicNeo-Thin", "Apple SD Gothic Neo", 100, 0, &UIFONT_CJK_METRICS, R, UIFONT_SANS },
	{ "AppleSDGothicNeo-UltraLight", "Apple SD Gothic Neo", 200, 0, &UIFONT_CJK_METRICS, R, UIFONT_SANS },
	{ "HiraKakuProN-W3", "Hiragino Kaku Gothic ProN", 300, 0, &UIFONT_CJK_METRICS, R, UIFONT_SANS },
	{ "HiraKakuProN-W6", "Hiragino Kaku Gothic ProN", 600, 0, &UIFONT_CJK_METRICS, B, UIFONT_SANS },
	{ "HiraMinProN-W3", "Hiragino Mincho ProN", 300, 0, &UIFONT_CJK_METRICS, R, UIFONT_SERIF },
	{ "HiraMinProN-W6", "Hiragino Mincho ProN", 600, 0, &UIFONT_CJK_METRICS, B, UIFONT_SERIF },
	{ "Georgia", "Georgia", 400, 0, &M_SERIF, R, UIFONT_SERIF },
	{ "Georgia-Bold", "Georgia", 700, 0, &M_SERIF, B, UIFONT_SERIF },
	{ "Georgia-Italic", "Georgia", 400, 1, &M_SERIF, R, UIFONT_SERIF },
	{ "Georgia-BoldItalic", "Georgia", 700, 1, &M_SERIF, B, UIFONT_SERIF },
	{ "TimesNewRomanPSMT", "Times New Roman", 400, 0, &M_SERIF, R, UIFONT_SERIF },
	{ "TimesNewRomanPS-BoldMT", "Times New Roman", 700, 0, &M_SERIF, B, UIFONT_SERIF },
	{ "TimesNewRomanPS-ItalicMT", "Times New Roman", 400, 1, &M_SERIF, R, UIFONT_SERIF },
	{ "TimesNewRomanPS-BoldItalicMT", "Times New Roman", 700, 1, &M_SERIF, B, UIFONT_SERIF },
	{ "Baskerville", "Baskerville", 400, 0, &M_SERIF, R, UIFONT_SERIF },
	{ "Baskerville-Bold", "Baskerville", 700, 0, &M_SERIF, B, UIFONT_SERIF },
	{ "Palatino-Roman", "Palatino", 400, 0, &M_SERIF, R, UIFONT_SERIF },
	{ "Palatino-Bold", "Palatino", 700, 0, &M_SERIF, B, UIFONT_SERIF },
	{ "Didot", "Didot", 400, 0, &M_SERIF, R, UIFONT_SERIF },
	{ "Didot-Bold", "Didot", 700, 0, &M_SERIF, B, UIFONT_SERIF },
	{ "Courier", "Courier", 400, 0, &M_MONO, MO, UIFONT_MONO },
	{ "Courier-Bold", "Courier", 700, 0, &M_MONO, MO, UIFONT_MONO },
	{ "Courier-Oblique", "Courier", 400, 1, &M_MONO, MO, UIFONT_MONO },
	{ "Courier-BoldOblique", "Courier", 700, 1, &M_MONO, MO, UIFONT_MONO },
	{ "CourierNewPSMT", "Courier New", 400, 0, &M_MONO, MO, UIFONT_MONO },
	{ "CourierNewPS-BoldMT", "Courier New", 700, 0, &M_MONO, MO, UIFONT_MONO },
	{ "Menlo-Regular", "Menlo", 400, 0, &M_MONO, MO, UIFONT_MONO },
	{ "Menlo-Bold", "Menlo", 700, 0, &M_MONO, MO, UIFONT_MONO },
	{ "Verdana", "Verdana", 400, 0, &M_GENERIC, R, UIFONT_SANS },
	{ "Verdana-Bold", "Verdana", 700, 0, &M_GENERIC, B, UIFONT_SANS },
	{ "TrebuchetMS", "Trebuchet MS", 400, 0, &M_GENERIC, R, UIFONT_SANS },
	{ "TrebuchetMS-Bold", "Trebuchet MS", 700, 0, &M_GENERIC, B, UIFONT_SANS },
	{ "GillSans", "Gill Sans", 400, 0, &M_GENERIC, R, UIFONT_SANS },
	{ "GillSans-Bold", "Gill Sans", 700, 0, &M_GENERIC, B, UIFONT_SANS },
	{ "Futura-Medium", "Futura", 500, 0, &M_GENERIC, R, UIFONT_SANS },
	{ "Futura-CondensedExtraBold", "Futura", 800, 0, &M_GENERIC, B, UIFONT_SANS },
	{ "Optima-Regular", "Optima", 400, 0, &M_GENERIC, R, UIFONT_SANS },
	{ "Optima-Bold", "Optima", 700, 0, &M_GENERIC, B, UIFONT_SANS },
	{ "AvenirNext-Regular", "Avenir Next", 400, 0, &M_GENERIC, R, UIFONT_SANS },
	{ "AvenirNext-Medium", "Avenir Next", 500, 0, &M_GENERIC, R, UIFONT_SANS },
	{ "AvenirNext-DemiBold", "Avenir Next", 600, 0, &M_GENERIC, B, UIFONT_SANS },
	{ "AvenirNext-Bold", "Avenir Next", 700, 0, &M_GENERIC, B, UIFONT_SANS },
	{ "Avenir-Book", "Avenir", 400, 0, &M_GENERIC, R, UIFONT_SANS },
	{ "Avenir-Roman", "Avenir", 400, 0, &M_GENERIC, R, UIFONT_SANS },
	{ "Avenir-Medium", "Avenir", 500, 0, &M_GENERIC, R, UIFONT_SANS },
	{ "Avenir-Heavy", "Avenir", 800, 0, &M_GENERIC, B, UIFONT_SANS },
	{ "Avenir-Black", "Avenir", 900, 0, &M_GENERIC, B, UIFONT_SANS },
	{ "MarkerFelt-Thin", "Marker Felt", 300, 0, &M_GENERIC, R, UIFONT_SANS },
	{ "MarkerFelt-Wide", "Marker Felt", 700, 0, &M_GENERIC, B, UIFONT_SANS },
	{ "AmericanTypewriter", "American Typewriter", 400, 0, &M_GENERIC, R, UIFONT_SANS },
	{ "AmericanTypewriter-Bold", "American Typewriter", 700, 0, &M_GENERIC, B, UIFONT_SANS },
	{ "Noteworthy-Light", "Noteworthy", 300, 0, &M_GENERIC, R, UIFONT_SANS },
	{ "Noteworthy-Bold", "Noteworthy", 700, 0, &M_GENERIC, B, UIFONT_SANS },
	{ "Chalkduster", "Chalkduster", 400, 0, &M_GENERIC, R, UIFONT_SANS },
	{ "Papyrus", "Papyrus", 400, 0, &M_GENERIC, R, UIFONT_SANS },
	{ "Zapfino", "Zapfino", 400, 0, &M_GENERIC, R, UIFONT_SANS },
	{ "Thonburi", "Thonburi", 400, 0, &M_GENERIC, R, UIFONT_SANS },
	{ "Thonburi-Bold", "Thonburi", 700, 0, &M_GENERIC, B, UIFONT_SANS },
};
#undef R
#undef B
#undef MO
#define NFACES ((int)(sizeof(FACES) / sizeof(FACES[0])))

/* PostScript names first; a family name gives the family's first regular
 * upright face (CTFontCreateWithName accepts them); case-insensitive */
const uifont_face *uifont_face_named(const char *name)
{
	if (!name)
		return NULL;
	for (int i = 0; i < NFACES; i++)
		if (!strcasecmp(FACES[i].name, name))
			return &FACES[i];
	for (int i = 0; i < NFACES; i++)
		if (FACES[i].weight <= 400 && !FACES[i].italic && !strcasecmp(FACES[i].family, name))
			return &FACES[i];
	return NULL;
}

static const uifont_face *system_face(int bold, int italic)
{
	static const uifont_face *f[3];
	const int k = bold ? 1 : italic ? 2 : 0;
	if (!f[k])
		f[k] = uifont_face_named(bold ? ".HelveticaNeueInterface-MediumP4"
		                         : italic ? ".HelveticaNeueInterface-Italic" : ".HelveticaNeueInterface-M3");
	return f[k];
}

/* ---- the font cache: (face, size) -> immortal object ---- */

typedef struct {
	const uifont_face *face;
	float size;
	id obj;
} font_entry;

static font_entry *cache;
static int ncache, cap_cache;

id uifont_get(const uifont_face *face, float size)
{
	if (!(size > 0) || !isfinite(size))
		size = 12;
	for (int i = 0; i < ncache; i++)
		if (cache[i].face == face && cache[i].size == size)
			return cache[i].obj;
	if (ncache == cap_cache) {
		cap_cache = cap_cache ? cap_cache * 2 : 32;
		font_entry *c = realloc(cache, cap_cache * sizeof(*c));
		if (!c)
			objc_fatal("uikit: out of memory (font cache)");
		cache = c;
	}
	uifont_state *st = calloc(1, sizeof(*st));
	if (!st)
		objc_fatal("uikit: out of memory (font)");
	/* fontMetrics: double products rounded to CGFloat */
	const uifont_metrics *m = face->metrics;
	st->face = face;
	st->size = size;
	st->asc = (float)(m->asc * size);
	st->desc = (float)(m->desc * size);
	st->leading = (float)(m->leading * size);
	st->line_height = (float)((m->asc - m->desc + m->leading) * size);
	st->cap = (float)(m->cap * size);
	st->xh = (float)(m->xh * size);
	id o = objc_alloc(CLS("UIFont"));
	objc_make_immortal(o);
	objc_set_state(o, st, NULL);   /* immortal: never freed */
	cache[ncache].face = face;
	cache[ncache].size = size;
	cache[ncache].obj = o;
	ncache++;
	return o;
}

/* +fontWithName:size:, nil for names iOS 7 does not have */
id uifont_named(const char *name, float size)
{
	const uifont_face *f = uifont_face_named(name);
	if (!f) {
		char key[96];
		snprintf(key, sizeof(key), "uifont:%s", name ? name : "(null)");
		objc_warn_once(key, "uikit: UIFont fontWithName:'%s' is not an iOS 7 font (nil)", name ? name : "(null)");
		return 0;
	}
	return uifont_get(f, size);
}

id uifont_system(float size, int bold, int italic) { return uifont_get(system_face(bold, italic), size); }

const uifont_state *uifont_state_of(id font)
{
	if (!font || (font & 3) || !objc_is_kind(font, CLS("UIFont")))
		return NULL;
	return objc_state(font);
}

/* a font for drawing: nil gives Helvetica 12, as legacy UIKit string drawing does */
const uifont_state *uifont_or_default(id font)
{
	const uifont_state *s = uifont_state_of(font);
	if (s)
		return s;
	static id helvetica12;
	if (!helvetica12)
		helvetica12 = uifont_get(uifont_face_named("Helvetica"), 12);
	return objc_state(helvetica12);
}

/* ---- UIFont methods ---- */

id font_m_with_name_size(id self, SEL _cmd, id name, float size)
{
	(void)self;
	(void)_cmd;
	const char *n = nsstr_utf8(name);
	return n ? uifont_named(n, size) : 0;
}

id font_m_system(id self, SEL _cmd, float size) { (void)self; (void)_cmd; return uifont_system(size, 0, 0); }
id font_m_bold_system(id self, SEL _cmd, float size) { (void)self; (void)_cmd; return uifont_system(size, 1, 0); }
id font_m_italic_system(id self, SEL _cmd, float size) { (void)self; (void)_cmd; return uifont_system(size, 0, 1); }
float font_m_system_size(id self, SEL _cmd) { (void)self; (void)_cmd; return 14; }
float font_m_small_system_size(id self, SEL _cmd) { (void)self; (void)_cmd; return 12; }
float font_m_label_size(id self, SEL _cmd) { (void)self; (void)_cmd; return 17; }
float font_m_button_size(id self, SEL _cmd) { (void)self; (void)_cmd; return 18; }

id font_m_with_size(id self, SEL _cmd, float size)
{
	(void)_cmd;
	const uifont_state *s = uifont_state_of(self);
	return s ? uifont_get(s->face, size) : 0;
}

#define FONT_NUM(fn, field) \
	float fn(id self, SEL _cmd) \
	{ \
		(void)_cmd; \
		const uifont_state *s = uifont_state_of(self); \
		return s ? s->field : 0; \
	}
FONT_NUM(font_m_point_size, size)
FONT_NUM(font_m_ascender, asc)
FONT_NUM(font_m_descender, desc)
FONT_NUM(font_m_leading, leading)
FONT_NUM(font_m_line_height, line_height)
FONT_NUM(font_m_cap_height, cap)
FONT_NUM(font_m_x_height, xh)
#undef FONT_NUM

id font_m_font_name(id self, SEL _cmd)
{
	(void)_cmd;
	const uifont_state *s = uifont_state_of(self);
	return s ? nsstr_const(s->face->name) : 0;
}

id font_m_family_name(id self, SEL _cmd)
{
	(void)_cmd;
	const uifont_state *s = uifont_state_of(self);
	return s ? nsstr_const(s->face->family) : 0;
}

id font_m_copy_with_zone(id self, SEL _cmd, void *zone) { (void)_cmd; (void)zone; return self; }

id font_m_description(id self, SEL _cmd)
{
	(void)_cmd;
	const uifont_state *s = uifont_state_of(self);
	if (!s)
		return nsstr("<UIFont>");
	char buf[256];
	snprintf(buf, sizeof(buf),
	         "<UICTFont: 0x%x> font-family: \"%s\"; font-weight: %s; font-style: %s; font-size: %.2fpt",
	         (unsigned)self, s->face->family, s->face->weight >= 600 ? "bold" : "normal",
	         s->face->italic ? "italic" : "normal", (double)s->size);
	return nsstr(buf);
}
