/*
 * The Vita's buttons on the round touch buttons of the menus and cutscenes
 * (services/simpsons.c installs it). The game draws them from its HUD atlas,
 * res/pack_tex_ui_hud.png: green check (confirm), yellow arrow (back), red
 * cross (cancel) and blue fast-forward (skip), each twice (up and down). A
 * copy of the atlas gets a small Vita button on each, the one that presses it
 * (services/simpsons_input.c): the enter button on the check, the back button
 * on the arrow and the cross, START on the fast-forward. It is drawn once per
 * enter button setting into DATA_DIR/art, and the VFS serves it in place of
 * the bundle's file (vfs_override); the bundle itself is never changed.
 *
 * The buttons look like the texts' button icons (cg/cgfont.c draw_button):
 * a light rim, a dark face and the symbol in its color; START is a pill with
 * the word in the game's own font (res/comic.ttf).
 */
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs/vfs.h"
#include "img/img.h"
#include "log.h"
#include "simpsons.h"

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"

#define ATLAS     IOS_BUNDLE "/res/pack_tex_ui_hud.png"
#define ATLAS_REL "res/pack_tex_ui_hud.png"
#define FONT      IOS_BUNDLE "/res/comic.ttf"
#define ART_DIR   DATA_DIR "/art"
#define ART_VER   1          /* bump when the drawing changes: the cached copies are redrawn */
#define ATLAS_W   1024
#define ATLAS_H   1024

enum { BADGE_ENTER, BADGE_BACK, BADGE_START };

/* the buttons' boxes in the atlas (1.1.43) */
static const struct {
	int x0, y0, x1, y1, badge;
} sprites[] = {
	{ 883, 558, 943, 611, BADGE_ENTER },   /* check */
	{ 876, 613, 936, 671, BADGE_ENTER },
	{ 945, 558, 1005, 611, BADGE_BACK },   /* arrow */
	{ 876, 673, 936, 731, BADGE_BACK },
	{ 938, 613, 998, 671, BADGE_BACK },    /* cross */
	{ 938, 673, 998, 726, BADGE_BACK },
	{ 672, 754, 732, 812, BADGE_START },   /* fast-forward */
	{ 672, 814, 732, 867, BADGE_START },
};

/* ---- a small coverage rasterizer over straight-alpha RGBA ------------------------------ */

typedef struct {
	uint8_t *px;
	int w, h;
} canvas;

typedef struct {
	int kind;                 /* SH_* */
	float cx, cy, a, b, ang;  /* center; radius / half sizes; angle */
	float r2;                 /* inner radius (rings) */
} shape;

enum { SH_CIRCLE, SH_RING, SH_RECT, SH_PILL };

static int inside(const shape *s, float x, float y)
{
	float dx = x - s->cx, dy = y - s->cy;
	switch (s->kind) {
	case SH_CIRCLE:
		return dx * dx + dy * dy <= s->a * s->a;
	case SH_RING: {
		float d = dx * dx + dy * dy;
		return d <= s->a * s->a && d >= s->r2 * s->r2;
	}
	case SH_RECT: {
		float c = cosf(s->ang), n = sinf(s->ang);
		float u = dx * c + dy * n, v = -dx * n + dy * c;
		return fabsf(u) <= s->a && fabsf(v) <= s->b;
	}
	case SH_PILL: {   /* half width a, half height b, round ends */
		float u = fabsf(dx) - (s->a - s->b);
		if (u < 0)
			u = 0;
		return u * u + dy * dy <= s->b * s->b;
	}
	}
	return 0;
}

/* straight-alpha "over" of one pixel */
static void over(canvas *c, int x, int y, const uint8_t rgb[3], float a)
{
	if (x < 0 || y < 0 || x >= c->w || y >= c->h || a <= 0)
		return;
	uint8_t *p = c->px + 4 * ((size_t)y * c->w + x);
	const float da = p[3] / 255.0f, oa = a + da * (1 - a);
	if (oa <= 0)
		return;
	for (int i = 0; i < 3; i++)
		p[i] = (uint8_t)lrintf((rgb[i] * a + p[i] * da * (1 - a)) / oa);
	p[3] = (uint8_t)lrintf(oa * 255.0f);
}

/* a shape in a color, 4x4 samples a pixel */
static void fill(canvas *c, const shape *s, const uint8_t rgb[3], float alpha)
{
	const float ext = (s->kind == SH_RECT ? sqrtf(s->a * s->a + s->b * s->b) : fmaxf(s->a, s->b)) + 1;
	const int x0 = (int)floorf(s->cx - ext), x1 = (int)ceilf(s->cx + ext);
	const int y0 = (int)floorf(s->cy - ext), y1 = (int)ceilf(s->cy + ext);
	for (int y = y0; y <= y1; y++)
		for (int x = x0; x <= x1; x++) {
			int n = 0;
			for (int j = 0; j < 4; j++)
				for (int i = 0; i < 4; i++)
					n += inside(s, x + (i + 0.5f) / 4, y + (j + 0.5f) / 4);
			if (n)
				over(c, x, y, rgb, alpha * n / 16.0f);
		}
}

static void circle(canvas *c, float cx, float cy, float r, const uint8_t rgb[3], float alpha)
{
	const shape s = { SH_CIRCLE, cx, cy, r, 0, 0, 0 };
	fill(c, &s, rgb, alpha);
}

/* ---- the badges ----------------------------------------------------------------------------- */

static const uint8_t RIM[3] = { 199, 199, 199 }, FACE[3] = { 43, 43, 43 }, SHADOW[3] = { 0, 0, 0 };
static const uint8_t WHITE[3] = { 245, 245, 245 };
static const uint8_t CROSS_C[3] = { 128, 168, 235 }, CIRCLE_C[3] = { 245, 107, 107 };

/* a round Vita button: cross (1) or circle (0) */
static void badge_round(canvas *c, float cx, float cy, float R, int cross)
{
	circle(c, cx, cy + 0.6f, R + 1.2f, SHADOW, 0.55f);
	circle(c, cx, cy, R, RIM, 1);
	circle(c, cx, cy, R * 0.84f, FACE, 1);
	if (cross) {
		const shape a = { SH_RECT, cx, cy, 0.50f * R, 0.11f * R, 0.785398f, 0 };
		const shape b = { SH_RECT, cx, cy, 0.50f * R, 0.11f * R, -0.785398f, 0 };
		fill(c, &a, CROSS_C, 1);
		fill(c, &b, CROSS_C, 1);
	} else {
		const shape r = { SH_RING, cx, cy, 0.47f * R, 0, 0, 0.29f * R };
		fill(c, &r, CIRCLE_C, 1);
	}
}

static stbtt_fontinfo font;
static uint8_t *font_data;

/* a word in the font, centered on (cx, cy), `px` pixels from ascent to descent */
static void text(canvas *c, const char *w, float cx, float cy, float px, const uint8_t rgb[3])
{
	if (!font_data)
		return;
	const float s = stbtt_ScaleForPixelHeight(&font, px);
	int asc, desc, gap;
	stbtt_GetFontVMetrics(&font, &asc, &desc, &gap);
	float width = 0;
	for (const char *p = w; *p; p++) {
		int adv, lsb;
		stbtt_GetCodepointHMetrics(&font, *p, &adv, &lsb);
		width += adv * s;
		if (p[1])
			width += stbtt_GetCodepointKernAdvance(&font, p[0], p[1]) * s;
	}
	float pen = cx - width / 2;
	const float base = cy + (asc + desc) * s / 2;   /* the middle of ascent..descent on cy */
	for (const char *p = w; *p; p++) {
		int adv, lsb, bw, bh, ox, oy;
		stbtt_GetCodepointHMetrics(&font, *p, &adv, &lsb);
		const float fx = pen - floorf(pen);
		uint8_t *bm = stbtt_GetCodepointBitmapSubpixel(&font, s, s, fx, 0, *p, &bw, &bh, &ox, &oy);
		const int gx = (int)floorf(pen) + ox, gy = (int)lrintf(base) + oy;
		for (int y = 0; bm && y < bh; y++)
			for (int x = 0; x < bw; x++)
				if (bm[y * bw + x])
					over(c, gx + x, gy + y, rgb, bm[y * bw + x] / 255.0f);
		stbtt_FreeBitmap(bm, NULL);
		pen += adv * s;
		if (p[1])
			pen += stbtt_GetCodepointKernAdvance(&font, p[0], p[1]) * s;
	}
}

static void badge_start(canvas *c, float cx, float cy, float hw, float hh)
{
	const shape sh = { SH_PILL, cx, cy + 0.6f, hw + 1.2f, hh + 1.2f, 0, 0 };
	const shape rim = { SH_PILL, cx, cy, hw, hh, 0, 0 };
	const shape face = { SH_PILL, cx, cy, hw - 1.6f, hh - 1.6f, 0, 0 };
	fill(c, &sh, SHADOW, 0.55f);
	fill(c, &rim, RIM, 1);
	fill(c, &face, FACE, 1);
	text(c, "START", cx, cy, 2 * hh - 2.5f, WHITE);
}

/* ---- the copy ------------------------------------------------------------------------------- */

static uint8_t *read_host(const char *ios_path, uint32_t *size)
{
	char host[300];
	if (!vfs_host_path(ios_path, host, sizeof(host)))
		return NULL;
	SceUID fd = sceIoOpen(host, SCE_O_RDONLY, 0);
	if (fd < 0)
		return NULL;
	SceOff n = sceIoLseek(fd, 0, SCE_SEEK_END);
	sceIoLseek(fd, 0, SCE_SEEK_SET);
	uint8_t *b = n > 0 && n < (64 << 20) ? malloc((size_t)n) : NULL;
	if (b && sceIoRead(fd, b, (SceSize)n) != (int)n) {
		free(b);
		b = NULL;
	}
	sceIoClose(fd);
	if (b && size)
		*size = (uint32_t)n;
	return b;
}

static int draw_copy(const char *out, int enter_circle)
{
	uint32_t n = 0;
	uint8_t *png = read_host(ATLAS, &n);
	img_image im;
	char err[96];
	if (!png || img_decode_png(png, n, &im, err, sizeof(err)) != 0) {
		tlog("art: %s not read: %s", ATLAS_REL, png ? err : "no file");
		free(png);
		return -1;
	}
	free(png);
	if (im.width != ATLAS_W || im.height != ATLAS_H || im.premultiplied) {
		tlog("art: %s is %dx%d%s, not the 1.1.43 atlas: left as it is", ATLAS_REL, im.width, im.height,
		     im.premultiplied ? " (CgBI)" : "");
		img_free(&im);
		return -1;
	}
	uint32_t fn = 0;
	font_data = read_host(FONT, &fn);
	if (font_data && !stbtt_InitFont(&font, font_data, stbtt_GetFontOffsetForIndex(font_data, 0))) {
		free(font_data);
		font_data = NULL;
	}
	canvas c = { im.data, im.width, im.height };
	for (unsigned i = 0; i < sizeof(sprites) / sizeof(sprites[0]); i++) {
		const float x0 = (float)sprites[i].x0, y0 = (float)sprites[i].y0, x1 = (float)sprites[i].x1 + 1;
		if (sprites[i].badge == BADGE_START) {
			badge_start(&c, (x0 + x1) / 2, y0 + 8.5f, 21, 8);
		} else {
			const float R = 11;
			const int cross = (sprites[i].badge == BADGE_ENTER) != (enter_circle != 0);
			badge_round(&c, x1 - R - 0.5f, y0 + R + 0.5f, R, cross);
		}
	}
	free(font_data);
	font_data = NULL;
	uint32_t size = 0;
	uint8_t *enc = img_encode_png(im.width, im.height, im.data, 1, &size);
	img_free(&im);
	if (!enc)
		return -1;
	sceIoMkdir(ART_DIR, 0777);
	char tmp[176];
	snprintf(tmp, sizeof(tmp), "%s.tmp", out);
	SceUID fd = sceIoOpen(tmp, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
	int ok = fd >= 0 && sceIoWrite(fd, enc, size) == (int)size;
	if (fd >= 0)
		sceIoClose(fd);
	free(enc);
	if (ok) {
		sceIoRemove(out);
		ok = sceIoRename(tmp, out) >= 0;
	}
	if (!ok)
		sceIoRemove(tmp);
	return ok ? 0 : -1;
}

void simpsons_art_install(void)
{
	const int circle = simpsons_enter_is_circle();
	char out[160];
	snprintf(out, sizeof(out), ART_DIR "/hud_v%d_%s.png", ART_VER, circle ? "o" : "x");
	SceIoStat st;
	int made = 0;
	if (sceIoGetstat(out, &st) < 0 || st.st_size <= 0) {
		if (draw_copy(out, circle) != 0) {
			tlog("art: the touch buttons keep the iPhone's look");
			return;
		}
		made = 1;
	}
	vfs_override(ATLAS_REL, out);
	tlog("art: Vita buttons on the touch buttons (%s, enter %s)", made ? "drawn" : "kept", circle ? "circle" : "cross");
}
