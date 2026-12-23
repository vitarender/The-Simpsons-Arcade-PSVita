/*
 * UIKit NSString measurement and drawing HLE.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __vita__
#include <malloc.h>
#include <psp2/pvf.h>
#endif

#include "cg/cg.h"
#include "log.h"

#define EPS 1e-4
#define ELLIPSIS 0x2026u

enum { LB_WORD = 0, LB_CHAR = 1, LB_CLIP = 2, LB_HEAD = 3, LB_TAIL = 4, LB_MIDDLE = 5 };
enum { AL_LEFT = 0, AL_CENTER = 1, AL_RIGHT = 2, AL_JUSTIFIED = 3, AL_NATURAL = 4 };

/* ---- grapheme clusters: code points plus combining marks, and CR LF ---- */

typedef struct {
	uint32_t *cp;   /* code points */
	int *start;     /* cluster i is cp[start[i] .. start[i + 1]) */
	int n;          /* clusters */
} clus;

static void clusters_make(clus *c, const uint16_t *s, uint32_t len)
{
	c->cp = malloc((len + 1) * sizeof(uint32_t));
	c->start = malloc((len + 2) * sizeof(int));
	c->n = 0;
	if (!c->cp || !c->start)
		objc_fatal("uikit: out of memory (text)");
	int ncp = 0;
	for (uint32_t i = 0; i < len;) {
		uint32_t u = s[i++];
		if (u >= 0xd800 && u < 0xdc00 && i < len && s[i] >= 0xdc00 && s[i] < 0xe000)
			u = 0x10000 + ((u - 0xd800) << 10) + (s[i++] - 0xdc00);
		const int join = ncp > 0 && (uifont_is_mark(u) ||
		                             (u == '\n' && c->cp[ncp - 1] == '\r' && c->start[c->n - 1] == ncp - 1));
		if (!join)
			c->start[c->n++] = ncp;
		c->cp[ncp++] = u;
	}
	c->start[c->n] = ncp;
}

static void clusters_free(clus *c)
{
	free(c->cp);
	free(c->start);
}

static inline uint32_t cfirst(const clus *c, int i) { return c->cp[c->start[i]]; }
static inline uint32_t clast(const clus *c, int i) { return c->cp[c->start[i + 1] - 1]; }
static inline int clen(const clus *c, int i) { return c->start[i + 1] - c->start[i]; }

/* ---- line breaking classes (a small UAX #14) ---- */

static int is_open(uint32_t cp)
{
	static const uint16_t set[] = { 0x28, 0x5b, 0x7b, 0xab, 0x2018, 0x201c, 0x3008, 0x300a, 0x300c, 0x300e, 0x3010,
		0x3014, 0x3016, 0x3018, 0x301a, 0xff08, 0xff3b, 0xff5b, 0xff62, 0xbf, 0xa1 };
	for (size_t i = 0; i < sizeof(set) / sizeof(set[0]); i++)
		if (set[i] == cp)
			return 1;
	return 0;
}

static int is_close(uint32_t cp)
{
	static const uint16_t set[] = { 0x29, 0x5d, 0x7d, 0xbb, 0x2019, 0x201d, 0x2c, 0x2e, 0x3a, 0x3b, 0x21, 0x3f, 0x25,
		0x3001, 0x3002, 0x3009, 0x300b, 0x300d, 0x300f, 0x3011, 0x3015, 0x3017, 0x3019, 0x301b,
		0xff09, 0xff3d, 0xff5d, 0xff63, 0xff0c, 0xff0e, 0xff1a, 0xff1b, 0xff01, 0xff1f, 0x30fc, 0x309d, 0x309e,
		0x30fd, 0x30fe, 0x3005, 0x303b, 0x30fb,
		0x3041, 0x3043, 0x3045, 0x3047, 0x3049, 0x3063, 0x3083, 0x3085, 0x3087, 0x308e, 0x30a1, 0x30a3, 0x30a5,
		0x30a7, 0x30a9, 0x30c3, 0x30e3, 0x30e5, 0x30e7, 0x30ee, 0x30f5, 0x30f6,
		0x301c, 0xff5e, 0x203c, 0x2047, 0x2048, 0x2049, 0x2010, 0x2013, 0x2026, 0xb7 };
	for (size_t i = 0; i < sizeof(set) / sizeof(set[0]); i++)
		if (set[i] == cp)
			return 1;
	return 0;
}

/* ' ', tab, ideographic space, U+2002..U+200A */
static int is_space(const clus *c, int i)
{
	const uint32_t f = cfirst(c, i);
	if (clen(c, i) == 1)
		return f == ' ' || f == '\t' || f == 0x3000 || (f >= 0x2002 && f <= 0x200a);
	return f >= 0x2002 && f < 0x200a;
}

static int is_hard_break(const clus *c, int i)
{
	const uint32_t f = cfirst(c, i);
	if (clen(c, i) == 2)
		return f == '\r' && clast(c, i) == '\n';
	return clen(c, i) == 1 && (f == '\n' || f == '\r' || f == 0x2028 || f == 0x2029);
}

/* \p{L} or \p{N} of the first code point, for the common scripts */
static int is_alnum_cp(uint32_t cp)
{
	if (cp < 0x80)
		return (cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z');
	if (cp < 0xc0)
		return cp == 0xaa || cp == 0xb5 || cp == 0xba || cp == 0xb2 || cp == 0xb3 || cp == 0xb9 || (cp >= 0xbc && cp <= 0xbe);
	if (cp <= 0x24f)
		return cp != 0xd7 && cp != 0xf7;
	if (cp >= 0x2000 && cp <= 0x2bff)   /* punctuation, symbols, arrows, math, boxes */
		return 0;
	if (cp >= 0x3000 && cp <= 0x303f)   /* CJK symbols and punctuation */
		return cp == 0x3005 || cp == 0x3006 || cp == 0x3007;
	if (cp >= 0xfe30 && cp <= 0xfe6f)
		return 0;
	if (cp >= 0xff00 && cp <= 0xffef)   /* fullwidth / halfwidth forms: digits, letters, kana, jamo */
		return (cp >= 0xff10 && cp <= 0xff19) || (cp >= 0xff21 && cp <= 0xff3a) || (cp >= 0xff41 && cp <= 0xff5a) ||
		       (cp >= 0xff66 && cp <= 0xffdc);
	if (uifont_is_mark(cp) || uifont_is_control(cp))
		return 0;
	return 1;   /* other scripts: letters */
}

/* break opportunity between clusters i - 1 and i */
static int can_break(const clus *c, int i)
{
	if (i <= 0 || i >= c->n)
		return 0;
	if (is_space(c, i))
		return 0;   /* spaces hang at the end of the line */
	if (is_space(c, i - 1))
		return 1;
	if (is_close(cfirst(c, i)) || is_open(clast(c, i - 1)))
		return 0;
	if (uifont_is_wide(cfirst(c, i - 1)) || uifont_is_wide(cfirst(c, i)))
		return 1;
	const int hyphen = clen(c, i - 1) == 1 && (cfirst(c, i - 1) == '-' || cfirst(c, i - 1) == 0x2010);
	if (hyphen && is_alnum_cp(cfirst(c, i)) && i >= 2 && is_alnum_cp(cfirst(c, i - 2)))
		return 1;
	return 0;
}

static int has_korean(const clus *c)
{
	const int n = c->start[c->n];
	for (int i = 0; i < n; i++) {
		const uint32_t u = c->cp[i];
		if ((u >= 0xac00 && u <= 0xd7a3) || (u >= 0x1100 && u <= 0x11ff) || (u >= 0x3130 && u <= 0x318f))
			return 1;
	}
	return 0;
}

static double ceil_pt(double v)
{
	const double c = ceil(v - 1e-5);
	return c > 0 ? c : 0;   /* never -0 */
}

/* ---- the system fonts (ScePvf) ------------------------------------------------------- */

#ifdef __vita__

/* Sony's libraries use the hard-float AAPCS: the PVF functions taking floats
 * are called with the VFP calling convention (platform/font.c explains why). */
typedef ScePvfError (*pvf_em_fn)(ScePvfLibId, ScePvfFloat32) __attribute__((pcs("aapcs-vfp")));
typedef ScePvfError (*pvf_res_fn)(ScePvfLibId, ScePvfFloat32, ScePvfFloat32) __attribute__((pcs("aapcs-vfp")));
typedef ScePvfError (*pvf_size_fn)(ScePvfFontId, ScePvfFloat32, ScePvfFloat32) __attribute__((pcs("aapcs-vfp")));
#define pvf_set_em(l, v) ((pvf_em_fn)(void *)scePvfSetEM)(l, v)
#define pvf_set_resolution(l, h, v) ((pvf_res_fn)(void *)scePvfSetResolution)(l, h, v)
#define pvf_set_char_size(f, h, v) ((pvf_size_fn)(void *)scePvfSetCharSize)(f, h, v)

static void *pvf_alloc(void *u, unsigned int size) { (void)u; return memalign(4, (size + 3) & ~3u); }
static void *pvf_realloc(void *u, void *p, unsigned int size) { (void)u; return realloc(p, (size + 3) & ~3u); }
static void pvf_free(void *u, void *p) { (void)u; free(p); }

/* font slots: the Latin faces (sans / serif x bold x oblique), Japanese, Korean */
enum { PS_SANS, PS_SANS_B, PS_SANS_I, PS_SANS_BI, PS_SERIF, PS_SERIF_B, PS_SERIF_I, PS_SERIF_BI, PS_JP, PS_KR, PS_N };

typedef struct {
	ScePvfFontId id;
	ScePvfFontIndex index;
	double k;        /* em pixels per unit of char size */
	float h, v;      /* current char size */
} pvf_handle;

static ScePvfLibId pvf_lib;
static int pvf_state;              /* 0 not tried, 1 ready, -1 unavailable */
static pvf_handle pvf_handles[PS_N];
static int pvf_nhandles;
static pvf_handle *pvf_slot[PS_N];
static uint8_t pvf_slot_tried[PS_N];
static double pvf_k_default;       /* the first calibration, for a font without the probe glyphs */

#define CAP_EM (1469 / 2048.0)     /* Helvetica's cap height */

static void pvf_set_size(pvf_handle *h, float ch, float cv)
{
	if (h->h != ch || h->v != cv) {
		pvf_set_char_size(h->id, ch, cv);
		h->h = ch;
		h->v = cv;
	}
}

/* em pixels per char size unit: Latin fonts by the cap height of H (= Helvetica's),
 * CJK fonts by a full-width advance (= 1 em); measured twice, the second time
 * at an em of about 100 px. 0 when the font has no probe glyph. */
static double pvf_calibrate(pvf_handle *h, int kind)
{
	static const uint32_t probes[3][2] = { { 'H', 'I' }, { 0x3042, 0x6c34 }, { 0xac00, 0xd55c } };
	uint32_t probe = 0;
	for (int i = 0; i < 2 && !probe; i++)
		if (scePvfIsElement(h->id, (ScePvfCharCode)probes[kind][i]))
			probe = probes[kind][i];
	if (!probe)
		return 0;
	double size = 10.125, k = 0;
	for (int pass = 0; pass < 2; pass++) {
		pvf_set_size(h, (float)size, (float)size);
		ScePvfCharInfo ci;
		if (scePvfGetCharInfo(h->id, (ScePvfCharCode)probe, &ci) != 0)
			return 0;
		const double em = kind ? ci.glyphMetrics.horizontalAdvance64 / 64.0 : ci.glyphMetrics.horizontalBearingY64 / 64.0 / CAP_EM;
		if (!(em > 0.01))
			return 0;
		k = em / size;
		size = 100 / k;
	}
	return k;
}

static pvf_handle *pvf_slot_get(int slot)
{
	if (pvf_slot_tried[slot])
		return pvf_slot[slot];
	pvf_slot_tried[slot] = 1;
	ScePvfFontStyleInfo st;
	memset(&st, 0, sizeof(st));
	if (slot == PS_JP) {
		st.languageCode = SCE_PVF_LANGUAGE_J;
	} else if (slot == PS_KR) {
		st.languageCode = SCE_PVF_LANGUAGE_K;
	} else {
		static const uint16_t styles[4] = { SCE_PVF_STYLE_REGULAR, SCE_PVF_STYLE_BOLD, SCE_PVF_STYLE_OBLIQUE,
		                                    SCE_PVF_STYLE_BOLD_OBLIQUE };
		st.languageCode = SCE_PVF_LANGUAGE_LATIN;
		st.familyCode = slot >= PS_SERIF ? SCE_PVF_FAMILY_SERIF : SCE_PVF_FAMILY_SANSERIF;
		st.style = styles[slot - (slot >= PS_SERIF ? PS_SERIF : PS_SANS)];
	}
	ScePvfError err = 0;
	const ScePvfFontIndex index = scePvfFindOptimumFont(pvf_lib, &st, &err);
	if (err || index < 0)
		return NULL;
	for (int i = 0; i < pvf_nhandles; i++)   /* the same font file for another slot */
		if (pvf_handles[i].index == index)
			return pvf_slot[slot] = &pvf_handles[i];
	if (pvf_nhandles == PS_N)
		return NULL;
	const ScePvfFontId id = scePvfOpen(pvf_lib, index, 0, &err);
	if (err || !id)
		return NULL;
	pvf_handle *h = &pvf_handles[pvf_nhandles++];
	h->id = id;
	h->index = index;
	h->h = h->v = 0;
	h->k = pvf_calibrate(h, slot == PS_JP ? 1 : slot == PS_KR ? 2 : 0);
	if (h->k > 0 && !pvf_k_default)
		pvf_k_default = h->k;
	if (!(h->k > 0))
		h->k = pvf_k_default;
	tlog("text: font slot %d: PVF font %d, %.3f em px per char size unit", slot, (int)index, h->k);
	if (!(h->k > 0))
		return NULL;
	return pvf_slot[slot] = h;
}

static int pvf_ready(void)
{
	if (pvf_state)
		return pvf_state > 0;
	pvf_state = -1;
	ScePvfInitRec init = { NULL, PS_N, NULL, NULL, pvf_alloc, pvf_realloc, pvf_free };
	ScePvfError err = 0;
	pvf_lib = scePvfNewLib(&init, &err);
	if (err || !pvf_lib) {
		tlog("text: scePvfNewLib failed (0x%08X): text is measured with the Helvetica tables and not drawn", (unsigned)err);
		return 0;
	}
	/* the EM / resolution setup of libvita2d and platform/font.c */
	pvf_set_em(pvf_lib, 72.0f / (10.125f * 128.0f));
	pvf_set_resolution(pvf_lib, 128.0f, 128.0f);
	pvf_state = 1;
	if (!pvf_slot_get(PS_SANS) && !pvf_slot_get(PS_JP)) {
		tlog("text: no usable system font: text is measured with the Helvetica tables and not drawn");
		pvf_state = -1;
		return 0;
	}
	return 1;
}

static int latin_slot(const uifont_face *face)
{
	return (face->generic == UIFONT_SERIF ? PS_SERIF : PS_SANS) + (face->weight >= 600 ? 1 : 0) + (face->italic ? 2 : 0);
}

/* the slot that draws cp, or -1 */
static int pvf_pick(int ls, int korean, uint32_t cp)
{
	if (cp > 0xffff)
		return -1;
	int order[4], n = 0;
	if (uifont_is_hangul(cp)) {
		order[n++] = PS_KR;
		order[n++] = PS_JP;
		order[n++] = ls;
	} else if (!uifont_is_wide(cp)) {
		order[n++] = ls;
		order[n++] = korean ? PS_KR : PS_JP;
		order[n++] = korean ? PS_JP : PS_KR;
		order[n++] = PS_SANS;
	} else {
		order[n++] = korean ? PS_KR : PS_JP;
		order[n++] = korean ? PS_JP : PS_KR;
		order[n++] = ls;
	}
	for (int i = 0; i < n; i++) {
		pvf_handle *h = pvf_slot_get(order[i]);
		if (h && scePvfIsElement(h->id, (ScePvfCharCode)cp))
			return order[i];
	}
	return -1;
}

/* advances in em, by (Latin slot, korean, code point) */
typedef struct {
	uint32_t key;
	int8_t slot;
	float em;
} adv_entry;
static adv_entry *adv_tab;
static uint32_t adv_mask, adv_used;

static adv_entry *adv_find(uint32_t key)
{
	for (uint32_t i = (key * 2654435761u) & adv_mask;; i = (i + 1) & adv_mask)
		if (adv_tab[i].key == key || !adv_tab[i].key)
			return &adv_tab[i];
}

static void adv_grow(void)
{
	adv_entry *old = adv_tab;
	const uint32_t n = adv_mask + 1, m = old ? n * 2 : 1024;
	adv_tab = calloc(m, sizeof(*adv_tab));
	if (!adv_tab)
		objc_fatal("uikit: out of memory (glyph advances)");
	adv_mask = m - 1;
	adv_used = 0;
	if (old) {
		for (uint32_t i = 0; i < n; i++)
			if (old[i].key) {
				*adv_find(old[i].key) = old[i];
				adv_used++;
			}
		free(old);
	}
}

/* advance of cp in em with the system fonts; *slot: the font that draws it, -1 for none */
static double pvf_advance(const uifont_face *face, int korean, uint32_t cp, int *slot)
{
	const int ls = latin_slot(face);
	const uint32_t key = ((uint32_t)(ls * 2 + (korean ? 1 : 0) + 1) << 21) | (cp & 0x1fffff);
	if (!adv_tab || adv_used * 2 >= adv_mask)
		adv_grow();
	adv_entry *e = adv_find(key);
	if (!e->key) {
		int s = pvf_pick(ls, korean, cp);
		double em = 0;
		if (s >= 0) {
			pvf_handle *h = pvf_slot[s];
			const float c = (float)(100 / h->k);
			pvf_set_size(h, c, c);
			ScePvfCharInfo ci;
			if (scePvfGetCharInfo(h->id, (ScePvfCharCode)cp, &ci) == 0)
				em = ci.glyphMetrics.horizontalAdvance64 / 64.0 / (h->k * c);
			else
				s = -1;
		}
		e->key = key;
		e->slot = (int8_t)s;
		e->em = (float)em;
		adv_used++;
	}
	*slot = e->slot;
	return e->em;
}

/* One glyph, max-combined into an 8-bit buffer: (x, y) is the pen on the
 * baseline in buffer pixels, ex / ey the em size in pixels horizontally / vertically. */
static uint8_t *glyph_tmp;
static size_t glyph_tmp_size;

static void pvf_glyph(uint8_t *dst, int dw, int dh, int slot, uint32_t cp, double x, double y, double ex, double ey)
{
	pvf_handle *h = pvf_slot[slot];
	if (!h || !(ex > 0.5) || !(ey > 0.5) || !isfinite(x) || !isfinite(y) || fabs(x) > 1e6 || fabs(y) > 1e6)
		return;
	pvf_set_size(h, (float)(ex / h->k), (float)(ey / h->k));
	ScePvfCharInfo ci;
	if (scePvfGetCharInfo(h->id, (ScePvfCharCode)cp, &ci) != 0)
		return;
	const double gw = ci.glyphMetrics.width64 / 64.0, gh = ci.glyphMetrics.height64 / 64.0;
	if (!(gw > 0 && gh > 0))
		return;
	const double bx = ci.glyphMetrics.horizontalBearingX64 / 64.0, by = ci.glyphMetrics.horizontalBearingY64 / 64.0;
	const int M = 2;
	const double fix = floor(x), fiy = floor(y);
	const int ix = (int)fix, iy = (int)fiy;
	/* the glyph box starts 0..2 pixels inside the margin of the temporary buffer */
	const int oxi = M - (int)floor(bx), oyi = M + (int)ceil(by);
	const int tw = (int)ceil(gw) + 2 * M + 2, th = (int)ceil(gh) + 2 * M + 2;
	const int tx0 = ix - oxi, ty0 = iy - oyi;   /* buffer position of the temporary's (0, 0) */
	if (tw > 4096 || th > 4096 || tx0 >= dw || ty0 >= dh || tx0 + tw <= 0 || ty0 + th <= 0)
		return;
	const size_t need = (size_t)tw * th;
	if (need > glyph_tmp_size) {
		free(glyph_tmp);
		glyph_tmp = malloc(need);
		glyph_tmp_size = glyph_tmp ? need : 0;
		if (!glyph_tmp)
			return;
	}
	memset(glyph_tmp, 0, need);
	ScePvfUserImageBufferRec img;
	memset(&img, 0, sizeof(img));
	img.pixelFormat = SCE_PVF_USERIMAGE_DIRECT8;
	img.xPos64 = (int)floor((oxi + (x - fix)) * 64 + 0.5);
	img.yPos64 = (int)floor((oyi + (y - fiy)) * 64 + 0.5);
	img.rect.width = (ScePvfU16)tw;
	img.rect.height = (ScePvfU16)th;
	img.bytesPerLine = (ScePvfU16)tw;
	img.buffer = glyph_tmp;
	if (scePvfGetCharGlyphImage(h->id, (ScePvfCharCode)cp, &img) != 0)
		return;
	for (int j = 0; j < th; j++) {
		const int ty = ty0 + j;
		if (ty < 0 || ty >= dh)
			continue;
		const uint8_t *s = glyph_tmp + (size_t)j * tw;
		uint8_t *d = dst + (size_t)ty * dw;
		for (int i = 0; i < tw; i++) {
			const int tx = tx0 + i;
			if (tx >= 0 && tx < dw && s[i] > d[tx])
				d[tx] = s[i];
		}
	}
}

#endif /* __vita__ */

/* advance of one code point in em */
static double cp_width_em(const uifont_state *font, int korean, uint32_t cp)
{
	if (uifont_is_control(cp) || uifont_is_mark(cp))
		return 0;
#ifdef __vita__
	if (pvf_ready()) {
		int slot;
		const double em = pvf_advance(font->face, korean, cp, &slot);
		if (slot >= 0)
			return em;
	}
#else
	(void)korean;
#endif
	return uifont_table_width(font->face->table, cp);
}

/* width (points) of every cluster: the sum of its code points' advances times the size */
static void cluster_widths(const uifont_state *font, const clus *c, int korean, double *W)
{
	for (int i = 0; i < c->n; i++) {
		if (is_hard_break(c, i)) {
			W[i] = 0;
			continue;
		}
		double w = 0;
		for (int k = c->start[i]; k < c->start[i + 1]; k++)
			w += cp_width_em(font, korean, c->cp[k]);
		W[i] = w * font->size;
	}
}

/* ---- layout -------------------------------------------------------------------------- */

typedef struct {
	int a0, b0;      /* clusters [a0, b0) */
	int ell;         /* an ellipsis after them */
	int a1, b1;      /* then clusters [a1, b1) */
	double width;
	int cut, clip;
} fit_result;

typedef struct {
	fit_result t;
	double asc, desc, leading, height, y, x;
} text_line;

typedef struct {
	clus c;
	double *W, *pre;
	text_line *lines;
	int nlines, cap;
	double width, height, ell_w;
	int korean, truncated, clip;
	const uifont_state *font;
	double max_w;
	int mode;
} text_layout;

static double span(const text_layout *L, int a, int b) { return L->pre[b] - L->pre[a]; }

static int trim_end(const text_layout *L, int a, int b)
{
	while (b > a && (is_space(&L->c, b - 1) || is_hard_break(&L->c, b - 1)))
		b--;
	return b;
}

static int trim_start(const text_layout *L, int a, int b)
{
	while (a < b && is_space(&L->c, a))
		a++;
	return a;
}

/* asc, desc (positive), leading, height of a line holding clusters [a, b) */
static void metrics_of(const text_layout *L, int a, int b, double m[4])
{
	int wide = 0;
	for (int i = a; i < b && !wide; i++)
		wide = uifont_is_wide(cfirst(&L->c, i));
	double asc = L->font->asc, desc = -L->font->desc;
	if (wide) {
		asc = fmax(asc, UIFONT_CJK_METRICS.asc * L->font->size);
		desc = fmax(desc, -UIFONT_CJK_METRICS.desc * L->font->size);
	}
	m[0] = asc;
	m[1] = desc;
	m[2] = L->font->leading;
	m[3] = asc + desc + L->font->leading;
}

static fit_result plain(int a, int b, double width)
{
	fit_result r = { a, b, 0, b, b, width, 0, 0 };
	return r;
}

/* [a, b) on one line of at most max_w, per mode */
static fit_result fit(const text_layout *L, int a, int b)
{
	const double maxW = L->max_w, budget = maxW - L->ell_w;
	b = trim_end(L, a, b);
	const double full = span(L, a, b);
	if (full <= maxW + EPS || !isfinite(maxW) || b <= a)
		return plain(a, b, full);
	fit_result r = plain(a, b, full);
	r.cut = 1;
	switch (L->mode) {
	case LB_CLIP:
		r.width = fmin(full, maxW);
		r.clip = 1;
		return r;
	case LB_WORD:
	case LB_CHAR: {
		int e = a + 1;   /* at least one cluster */
		for (int i = a + 2; i <= b; i++) {
			if (span(L, a, trim_end(L, a, i)) > maxW + EPS)
				break;
			e = i;
		}
		if (L->mode == LB_WORD) {
			int k = e;
			while (k > a && !(k < b && can_break(&L->c, k)))
				k--;
			if (k > a)
				e = k;
		}
		const int t = trim_end(L, a, e);
		r.b0 = r.a1 = r.b1 = t;
		r.width = span(L, a, t);
		return r;
	}
	case LB_TAIL: {
		int e = a;
		while (e < b && span(L, a, trim_end(L, a, e + 1)) <= budget + EPS)
			e++;
		const int t = trim_end(L, a, e);
		r.b0 = r.a1 = r.b1 = t;
		r.ell = 1;
		r.width = span(L, a, t) + L->ell_w;
		return r;
	}
	case LB_HEAD: {
		int s = b;
		while (s > a && span(L, trim_start(L, s - 1, b), b) <= budget + EPS)
			s--;
		const int t = trim_start(L, s, b);
		r.b0 = a;   /* nothing before the ellipsis */
		r.ell = 1;
		r.a1 = t;
		r.b1 = b;
		r.width = L->ell_w + span(L, t, b);
		return r;
	}
	default: {   /* middle truncation: grow the head and the tail alternately */
		int h = a, t = b, turn = 0;
		for (;;) {
			const int nh = turn == 0 ? h + 1 : h, nt = turn == 1 ? t - 1 : t;
			if (nh > nt)
				break;
			if (span(L, a, nh) + span(L, nt, b) > budget + EPS) {
				if (turn == 1)
					break;
				turn = 1;
				continue;
			}
			h = nh;
			t = nt;
			turn ^= 1;
		}
		const int he = trim_end(L, a, h), ts = trim_start(L, t, b);
		r.b0 = he;
		r.ell = 1;
		r.a1 = ts;
		r.b1 = b;
		r.width = span(L, a, he) + L->ell_w + span(L, ts, b);
		return r;
	}
	}
}

static void push_line(text_layout *L, int a, int b, const fit_result *r, double *y)
{
	if (L->nlines == L->cap) {
		L->cap = L->cap ? L->cap * 2 : 8;
		text_line *v = realloc(L->lines, L->cap * sizeof(*v));
		if (!v)
			objc_fatal("uikit: out of memory (text lines)");
		L->lines = v;
	}
	double m[4];
	metrics_of(L, a, b, m);
	text_line *l = &L->lines[L->nlines++];
	l->t = *r;
	l->asc = m[0];
	l->desc = m[1];
	l->leading = m[2];
	l->height = m[3];
	l->y = *y;
	l->x = 0;
	*y += m[3];
	if (r->cut)
		L->truncated = 1;
	if (r->clip)
		L->clip = 1;
}

static void layout_free(text_layout *L)
{
	clusters_free(&L->c);
	free(L->W);
	free(L->pre);
	free(L->lines);
}

typedef struct { int a, b, pe; } cand;

static void cand_push(cand **cv, int *n, int *cap, int a, int b, int pe)
{
	if (*n == *cap) {
		*cap = *cap ? *cap * 2 : 8;
		cand *v = realloc(*cv, *cap * sizeof(**cv));
		if (!v)
			objc_fatal("uikit: out of memory (text)");
		*cv = v;
	}
	(*cv)[*n].a = a;
	(*cv)[*n].b = b;
	(*cv)[*n].pe = pe;
	(*n)++;
}

/* str: an NSString (anything else is ""); max_w / max_h: INFINITY when
 * unconstrained; single: one line without wrapping (sizeWithFont:, drawAtPoint:) */
static void layout(text_layout *L, id str, const uifont_state *font, double max_w, double max_h, int mode, int single)
{
	static const uint16_t empty[1] = { 0 };
	memset(L, 0, sizeof(*L));
	uint32_t len = 0;
	const uint16_t *s = nsstr_chars(str, &len);
	clusters_make(&L->c, s ? s : empty, s ? len : 0);
	const int n = L->c.n;
	L->font = font;
	L->max_w = max_w;
	L->mode = mode;
	L->korean = has_korean(&L->c);
	L->W = malloc((n + 1) * sizeof(double));
	L->pre = malloc((n + 1) * sizeof(double));
	if (!L->W || !L->pre)
		objc_fatal("uikit: out of memory (text)");
	cluster_widths(font, &L->c, L->korean, L->W);
	L->pre[0] = 0;
	for (int i = 0; i < n; i++)
		L->pre[i + 1] = L->pre[i] + L->W[i];
	L->ell_w = cp_width_em(font, L->korean, ELLIPSIS) * font->size;
	const int truncating = mode == LB_HEAD || mode == LB_TAIL || mode == LB_MIDDLE || mode == LB_CLIP;
	double y = 0;
	if (single) {
		fit_result r = fit(L, 0, n);
		push_line(L, 0, n, &r, &y);
	} else {
		/* wrap every paragraph into candidate lines [a, b) of paragraph end pe */
		cand *cv = NULL;
		int nc = 0, capc = 0;
		for (int p = 0;;) {
			int pe = p;
			while (pe < n && !is_hard_break(&L->c, pe))
				pe++;
			if (p == pe)
				cand_push(&cv, &nc, &capc, p, p, pe);
			for (int start = p; start < pe;) {
				int last_break = -1, end = pe;
				for (int i = start + 1; i < pe; i++) {
					if (can_break(&L->c, i))
						last_break = i;
					if (!is_space(&L->c, i) && span(L, start, i + 1) > max_w + EPS) {
						end = mode != LB_CHAR && last_break > start ? last_break : i;
						break;
					}
				}
				cand_push(&cv, &nc, &capc, start, end, pe);
				start = trim_start(L, end, pe);   /* spaces at a wrap stay on the previous line */
			}
			if (pe >= n)
				break;
			p = pe + 1;
		}
		/* keep the lines that fit the height; the first one always does */
		for (int i = 0; i < nc; i++) {
			const cand *c = &cv[i];
			double m[4];
			metrics_of(L, c->a, c->b, m);
			if (L->nlines && y + m[3] > max_h + EPS) {
				L->truncated = 1;
				break;
			}
			int last_visible = 0;
			if (i + 1 < nc) {
				double mn[4];
				metrics_of(L, cv[i + 1].a, cv[i + 1].b, mn);
				last_visible = y + m[3] + mn[3] > max_h + EPS;
			}
			if (last_visible && truncating) {
				fit_result r = fit(L, c->a, c->pe);
				push_line(L, c->a, c->pe, &r, &y);
				L->truncated = 1;
				break;
			}
			const int e = trim_end(L, c->a, c->b);
			fit_result r = plain(c->a, e, span(L, c->a, e));
			push_line(L, c->a, c->b, &r, &y);
		}
		free(cv);
	}
	for (int i = 0; i < L->nlines; i++)
		L->width = fmax(L->width, L->lines[i].t.width);
	L->height = y;
}

/* [width, height] as UIKit reports it (whole points) */
static CGSize size_of(const text_layout *L)
{
	CGSize s = { (float)ceil_pt(L->width), (float)ceil_pt(L->height) };
	return s;
}

/* a line draws something: a cluster that is not a hard break, or the ellipsis */
static int line_has_text(const text_layout *L, const text_line *l)
{
	if (l->t.ell)
		return 1;
	for (int i = l->t.a0; i < l->t.b0; i++)
		if (!is_hard_break(&L->c, i))
			return 1;
	for (int i = l->t.a1; i < l->t.b1; i++)
		if (!is_hard_break(&L->c, i))
			return 1;
	return 0;
}

/* ---- drawing ------------------------------------------------------------------------- */

#ifdef __vita__

/* user space -> glyph buffer: pen (pu, pv) at (x0 + xs * pu, y0 + ys * pv) */
typedef struct { double x0, xs, y0, ys; } glyph_map;

static int is_blank(uint32_t cp) { return cp == ' ' || cp == '\t' || cp == 0x3000 || (cp >= 0x2000 && cp <= 0x200a); }

/* the glyphs of one cluster at pen x (user units); returns the pen after it */
static double draw_cluster(const text_layout *L, const uint32_t *cp, int n, double pen, double base, const glyph_map *m,
                           uint8_t *buf, int bw, int bh)
{
	const uifont_state *font = L->font;
	for (int k = 0; k < n; k++) {
		const uint32_t u = cp[k];
		if (uifont_is_control(u))
			continue;
		int slot;
		double em = pvf_advance(font->face, L->korean, u, &slot);
		if (slot < 0)
			em = uifont_table_width(font->face->table, u);
		if (slot >= 0 && !is_blank(u))
			pvf_glyph(buf, bw, bh, slot, u, m->x0 + m->xs * pen, m->y0 + m->ys * base, font->size * m->xs,
			          font->size * m->ys);
		if (!uifont_is_mark(u))
			pen += em * font->size;
	}
	return pen;
}

static void draw_glyphs(const text_layout *L, double rx, double ry, const glyph_map *m, uint8_t *buf, int bw, int bh)
{
	const clus *c = &L->c;
	for (int li = 0; li < L->nlines; li++) {
		const text_line *l = &L->lines[li];
		if (!line_has_text(L, l))
			continue;
		double pen = rx + l->x;
		const double base = ry + l->y + l->asc;
		for (int i = l->t.a0; i < l->t.b0; i++)
			if (!is_hard_break(c, i))
				pen = draw_cluster(L, c->cp + c->start[i], clen(c, i), pen, base, m, buf, bw, bh);
		if (l->t.ell) {
			const uint32_t ell = ELLIPSIS;
			pen = draw_cluster(L, &ell, 1, pen, base, m, buf, bw, bh);
		}
		for (int i = l->t.a1; i < l->t.b1; i++)
			if (!is_hard_break(c, i))
				pen = draw_cluster(L, c->cp + c->start[i], clen(c, i), pen, base, m, buf, bw, bh);
	}
}

#endif /* __vita__ */

/* Draw a layout into the current UIGraphics context at the user-space rect
 * (rw = INFINITY: no alignment box). */
static void draw(text_layout *L, double rx, double ry, double rw, double rh, int align)
{
	const id ctx = uigraphics_current();
	cg_ctx *st = cg_context(ctx);
	if (!st) {
		char key[40];
		snprintf(key, sizeof(key), "text:noctx:%08x", (unsigned)ctx);
		if (ctx)
			objc_warn_once(key, "uikit: NSString drawing into %u which is not a bitmap context", (unsigned)ctx);
		else
			objc_warn_once(key, "uikit: NSString drawing with no current context (UIGraphicsGetCurrentContext is NULL)");
		return;
	}
	int any = 0;
	for (int i = 0; i < L->nlines; i++) {
		text_line *l = &L->lines[i];
		const double free_w = isfinite(rw) ? rw - l->t.width : 0;
		l->x = align == AL_CENTER ? free_w / 2 : align == AL_RIGHT ? free_w : 0;
		any |= line_has_text(L, l);
	}
	if (!any)
		return;
	/* user-space box of the glyphs, with room for overhangs */
	const double pad = L->font->size * 0.6;
	double ux0 = INFINITY, ux1 = -INFINITY;
	for (int i = 0; i < L->nlines; i++) {
		ux0 = fmin(ux0, rx + L->lines[i].x);
		ux1 = fmax(ux1, rx + L->lines[i].x + L->lines[i].t.width);
	}
	ux0 -= pad;
	ux1 += pad;
	const double uy0 = ry - pad, uy1 = ry + L->height + pad;
	const double pts[8] = { ux0, uy0, ux1, uy0, ux1, uy1, ux0, uy1 };
	int box[4];
	if (!cg_box_of(st, pts, 4, box))
		return;
#ifdef __vita__
	if (!pvf_ready())
		return;   /* metrics only */
	const int bx0 = box[0], by0 = box[1], bw = box[2] - box[0], bh = box[3] - box[1];
	uint8_t *mask = calloc((size_t)bw * bh, 1);
	if (!mask)
		return;
	const CGAffineTransform t = st->gs.ctm;
	const double H = st->h;
	if (fabs(t.b) < 1e-6 && fabs(t.c) < 1e-6 && t.a != 0 && t.d != 0) {
		/* axis-aligned: glyphs straight into the mask, drawn upright in a space
		 * mirrored like the CTM and mirrored back afterwards */
		const int flip_x = t.a < 0, flip_y = t.d > 0;
		const double X0 = t.tx - bx0, Y0 = H - t.ty - by0;   /* memory x = X0 + a pu, y = Y0 - d pv */
		const glyph_map m = { flip_x ? bw - X0 : X0, fabs(t.a), flip_y ? bh - Y0 : Y0, fabs(t.d) };
		draw_glyphs(L, rx, ry, &m, mask, bw, bh);
		if (flip_y)
			for (int y = 0; y < bh / 2; y++) {
				uint8_t *a = mask + (size_t)y * bw, *b = mask + (size_t)(bh - 1 - y) * bw;
				for (int x = 0; x < bw; x++) {
					const uint8_t v = a[x];
					a[x] = b[x];
					b[x] = v;
				}
			}
		if (flip_x)
			for (int y = 0; y < bh; y++) {
				uint8_t *r = mask + (size_t)y * bw;
				for (int x = 0; x < bw / 2; x++) {
					const uint8_t v = r[x];
					r[x] = r[bw - 1 - x];
					r[bw - 1 - x] = v;
				}
			}
	} else {
		/* rotated or skewed: upright glyphs in user space at the CTM's scale,
		 * then every mask pixel centre inverse-mapped and sampled bilinearly */
		double inv[6];
		const double s = sqrt(fabs((double)t.a * t.d - (double)t.b * t.c));
		const double uw_d = ceil((ux1 - ux0) * s) + 1, uh_d = ceil((uy1 - uy0) * s) + 1;
		if (cg_invert(t, inv) && s > 0 && uw_d * uh_d <= 16e6) {
			const int uw = (int)uw_d, uh = (int)uh_d;
			uint8_t *U = calloc((size_t)uw * uh, 1);
			if (U) {
				const glyph_map m = { -ux0 * s, s, -uy0 * s, s };
				draw_glyphs(L, rx, ry, &m, U, uw, uh);
				for (int y = 0; y < bh; y++)
					for (int x = 0; x < bw; x++) {
						const double dx = bx0 + x + 0.5, dy = H - (by0 + y + 0.5);
						const double u = ((inv[0] * dx + inv[2] * dy + inv[4]) - ux0) * s - 0.5;
						const double v = ((inv[1] * dx + inv[3] * dy + inv[5]) - uy0) * s - 0.5;
						const double fu = floor(u), fv = floor(v);
						if (fu < -1 || fv < -1 || fu >= uw || fv >= uh)
							continue;
						const int x0 = (int)fu, y0 = (int)fv;
						const double wx = u - fu, wy = v - fv;
#define UPX(X, Y) ((X) >= 0 && (X) < uw && (Y) >= 0 && (Y) < uh ? U[(size_t)(Y) * uw + (X)] : 0)
						const double c = UPX(x0, y0) * (1 - wx) * (1 - wy) + UPX(x0 + 1, y0) * wx * (1 - wy) +
						                 UPX(x0, y0 + 1) * (1 - wx) * wy + UPX(x0 + 1, y0 + 1) * wx * wy;
#undef UPX
						mask[(size_t)y * bw + x] = (uint8_t)floor(c + 0.5);
					}
				free(U);
			}
		}
	}
	if (L->clip && isfinite(rw)) {
		/* the clip mode: only the rectangle (pixel centres inside it) */
		double inv[6];
		if (cg_invert(t, inv))
			for (int y = 0; y < bh; y++)
				for (int x = 0; x < bw; x++) {
					const double dx = bx0 + x + 0.5, dy = H - (by0 + y + 0.5);
					const double u = inv[0] * dx + inv[2] * dy + inv[4], v = inv[1] * dx + inv[3] * dy + inv[5];
					if (!(u >= rx && u < rx + rw && v >= ry && v < ry + rh))
						mask[(size_t)y * bw + x] = 0;
				}
	}
	cg_fill_mask(st, mask, bx0, by0, bw, bh, &st->gs.fill, st->gs.blend);
	free(mask);
#else
	(void)rh;
#endif
}

/* ---- UIStringDrawing ----------------------------------------------------------------- */

static CGSize size_single(id s, const uifont_state *font, double width, int mode)
{
	text_layout L;
	layout(&L, s, font, width, INFINITY, mode, 1);
	const CGSize r = size_of(&L);
	layout_free(&L);
	return r;
}

static CGSize size_constrained(id s, const uifont_state *font, CGSize size, int mode)
{
	text_layout L;
	layout(&L, s, font, size.width, size.height, mode, 0);
	const CGSize r = size_of(&L);
	layout_free(&L);
	return r;
}

static CGSize draw_in_rect(id s, const uifont_state *font, CGRect rect, int mode, int align)
{
	const double rx = rect.origin.x, ry = rect.origin.y, rw = fabsf(rect.size.width), rh = fabsf(rect.size.height);
	text_layout L;
	layout(&L, s, font, rw, rh, mode, 0);
	draw(&L, rx, ry, rw, rh, align);
	const CGSize r = size_of(&L);
	layout_free(&L);
	return r;
}

static CGSize draw_at_point(id s, const uifont_state *font, CGPoint pt, double width, int mode)
{
	text_layout L;
	layout(&L, s, font, width, INFINITY, mode, 1);
	draw(&L, pt.x, pt.y, width, L.height, AL_LEFT);
	const CGSize r = size_of(&L);
	layout_free(&L);
	return r;
}

CGSize text_size_with_font(id str, id font) { return size_single(str, uifont_or_default(font), INFINITY, LB_WORD); }

CGSize text_m_size_with_font(id self, SEL _cmd, id font)
{
	(void)_cmd;
	return size_single(self, uifont_or_default(font), INFINITY, LB_WORD);
}

CGSize text_m_size_for_width(id self, SEL _cmd, id font, float width, int mode)
{
	(void)_cmd;
	return size_single(self, uifont_or_default(font), width, mode);
}

CGSize text_m_size_constrained(id self, SEL _cmd, id font, CGSize size)
{
	(void)_cmd;
	return size_constrained(self, uifont_or_default(font), size, LB_WORD);
}

CGSize text_m_size_constrained_mode(id self, SEL _cmd, id font, CGSize size, int mode)
{
	(void)_cmd;
	return size_constrained(self, uifont_or_default(font), size, mode);
}

/* shrinks the font (not below minFontSize) until the line fits the width */
CGSize text_m_size_min_font(id self, SEL _cmd, id font, float min_size, void *actual, float width, int mode)
{
	(void)_cmd;
	const uifont_state *f = uifont_or_default(font);
	for (;;) {
		if (!(f->size > min_size))
			break;
		text_layout L;
		layout(&L, self, f, INFINITY, INFINITY, LB_WORD, 1);
		const double w = L.width;
		layout_free(&L);
		if (!(w > width + EPS))
			break;
		f = uifont_state_of(uifont_get(f->face, (float)fmax(min_size, f->size - 1.0)));
	}
	if (actual)
		memcpy(actual, &f->size, sizeof(float));
	return size_single(self, f, width, mode);
}

CGSize text_m_draw_at_point(id self, SEL _cmd, CGPoint pt, id font)
{
	(void)_cmd;
	return draw_at_point(self, uifont_or_default(font), pt, INFINITY, LB_WORD);
}

CGSize text_m_draw_at_point_width(id self, SEL _cmd, CGPoint pt, float width, id font, int mode)
{
	(void)_cmd;
	return draw_at_point(self, uifont_or_default(font), pt, width, mode);
}

CGSize text_m_draw_at_point_width_size(id self, SEL _cmd, CGPoint pt, float width, id font, float size, int mode,
                                       int baseline_adjustment)
{
	(void)_cmd;
	(void)baseline_adjustment;
	const uifont_state *f = uifont_state_of(uifont_get(uifont_or_default(font)->face, size));
	return draw_at_point(self, f, pt, width, mode);
}

CGSize text_m_draw_in_rect(id self, SEL _cmd, CGRect rect, id font)
{
	(void)_cmd;
	return draw_in_rect(self, uifont_or_default(font), rect, LB_WORD, AL_LEFT);
}

CGSize text_m_draw_in_rect_mode(id self, SEL _cmd, CGRect rect, id font, int mode)
{
	(void)_cmd;
	return draw_in_rect(self, uifont_or_default(font), rect, mode, AL_LEFT);
}

CGSize text_m_draw_in_rect_mode_align(id self, SEL _cmd, CGRect rect, id font, int mode, int align)
{
	(void)_cmd;
	return draw_in_rect(self, uifont_or_default(font), rect, mode, align);
}
