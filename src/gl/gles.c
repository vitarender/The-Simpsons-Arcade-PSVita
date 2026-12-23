/*
 * OpenGL ES 1.1 implementation over VitaRender (OpenGL ES 2.0 / Cg shaders).
 *
 * Owns the complete ES 1.1 state machine (matrix stacks, client arrays, VBOs,
 * IBOs, textures, OES_framebuffer_object, OES_matrix_palette, alpha test, fog,
 * lighting, texture environments) and compiles cached half4 Cg shader variants
 * on demand via VitaRender's runtime shader compiler + persistent .gxp cache.
 *
 * Presentation: the screen framebuffer renders into an offscreen RGBA texture
 * (1:1 drawable pixels by default to avoid atlas tile seams, or display-scaled
 * when hires is enabled) with an attached depth renderbuffer. gles_present()
 * blits it upright and aspect-correct onto the 960x544 display, composes UIKit
 * views and overlays, and swaps via VitaRender.
 */
#include <psp2/display.h>
#include <psp2/kernel/processmgr.h>

#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vitarender.h>
#include <vren_gl.h>

#include "gfx.h"
#include "gl/gles.h"
#include "gl/skin.h"
#include "imports.h"
#include "log.h"
#include "sys/hle_lock.h"
#include "uikit/uikit.h"
#include "video.h"

/* OpenGL ES 1.1 enums not part of GLES 2.0 core (vren_gl.h) */
#define GL_STACK_OVERFLOW                0x0503
#define GL_STACK_UNDERFLOW               0x0504
#define GL_FIXED                         0x140C
#define GL_MODELVIEW                     0x1700
#define GL_PROJECTION                    0x1701
#define GL_TEXTURE                       0x1702
#define GL_VERTEX_ARRAY                  0x8074
#define GL_NORMAL_ARRAY                  0x8075
#define GL_COLOR_ARRAY                   0x8076
#define GL_TEXTURE_COORD_ARRAY           0x8078
#define GL_ALPHA_TEST                    0x0BC0
#define GL_LIGHTING                      0x0B50
#define GL_LIGHT_MODEL_TWO_SIDE          0x0B52
#define GL_LIGHT_MODEL_AMBIENT           0x0B53
#define GL_SHADE_MODEL                   0x0B54
#define GL_COLOR_MATERIAL                0x0B57
#define GL_FOG                           0x0B60
#define GL_FOG_DENSITY                   0x0B62
#define GL_FOG_START                     0x0B63
#define GL_FOG_END                       0x0B64
#define GL_FOG_MODE                      0x0B65
#define GL_FOG_COLOR                     0x0B66
#define GL_NORMALIZE                     0x0BA1
#define GL_RESCALE_NORMAL                0x803A
#define GL_DITHER                        0x0BD0
#define GL_MULTISAMPLE                   0x809D
#define GL_PERSPECTIVE_CORRECTION_HINT   0x0C50
#define GL_DONT_CARE                     0x1100
#define GL_FASTEST                       0x1101
#define GL_NICEST                        0x1102
#define GL_EXP                           0x0800
#define GL_EXP2                          0x0801
#define GL_FLAT                          0x1D00
#define GL_SMOOTH                        0x1D01
#define GL_AMBIENT                       0x1200
#define GL_DIFFUSE                       0x1201
#define GL_SPECULAR                      0x1202
#define GL_POSITION                      0x1203
#define GL_SPOT_DIRECTION                0x1204
#define GL_SPOT_EXPONENT                 0x1205
#define GL_SPOT_CUTOFF                   0x1206
#define GL_CONSTANT_ATTENUATION          0x1207
#define GL_LINEAR_ATTENUATION            0x1208
#define GL_QUADRATIC_ATTENUATION         0x1209
#define GL_EMISSION                      0x1600
#define GL_SHININESS                     0x1601
#define GL_AMBIENT_AND_DIFFUSE           0x1602
#define GL_LIGHT0                        0x4000
#define GL_TEXTURE_ENV                   0x2300
#define GL_TEXTURE_ENV_MODE              0x2200
#define GL_TEXTURE_ENV_COLOR             0x2201
#define GL_MODULATE                      0x2100
#define GL_DECAL                         0x2101
#define GL_ADD                           0x0104
#define GL_COMBINE                       0x8570
#define GL_COMBINE_RGB                   0x8571
#define GL_COMBINE_ALPHA                 0x8572
#define GL_RGB_SCALE                     0x8573
#define GL_ALPHA_SCALE                   0x0D1C
#define GL_ADD_SIGNED                    0x8574
#define GL_INTERPOLATE                   0x8575
#define GL_SUBTRACT                      0x84E7
#define GL_CONSTANT                      0x8576
#define GL_PRIMARY_COLOR                 0x8577
#define GL_PREVIOUS                      0x8578
#define GL_SRC0_RGB                      0x8580
#define GL_SRC1_RGB                      0x8581
#define GL_SRC2_RGB                      0x8582
#define GL_SRC0_ALPHA                    0x8588
#define GL_SRC1_ALPHA                    0x8589
#define GL_SRC2_ALPHA                    0x858A
#define GL_OPERAND0_RGB                  0x8590
#define GL_OPERAND1_RGB                  0x8591
#define GL_OPERAND2_RGB                  0x8592
#define GL_OPERAND0_ALPHA                0x8598
#define GL_OPERAND1_ALPHA                0x8599
#define GL_OPERAND2_ALPHA                0x859A
#define GL_DOT3_RGB                      0x86AE
#define GL_DOT3_RGBA                     0x86AF
#define GL_TEXTURE_FILTER_CONTROL        0x8500
#define GL_TEXTURE_LOD_BIAS              0x8501
#define GL_GENERATE_MIPMAP               0x8191
#define GL_COORD_REPLACE_OES             0x8862
#define GL_FRAMEBUFFER_INCOMPLETE_DIMENSIONS 0x8CD9
#define GL_RENDERBUFFER_WIDTH            0x8D42
#define GL_RENDERBUFFER_HEIGHT           0x8D43
#define GL_RENDERBUFFER_INTERNAL_FORMAT  0x8D44

#define POINT_SPRITE_OES                 0x8861
#define MATRIX_PALETTE_OES               0x8840
#define MAX_PALETTE_MATRICES_OES         0x8842
#define CURRENT_PALETTE_MATRIX_OES       0x8843
#define MATRIX_INDEX_ARRAY_OES           0x8844
#define MAX_VERTEX_UNITS_OES             0x86A4
#define WEIGHT_ARRAY_OES                 0x86AD
#define POINT_SIZE_ARRAY_OES             0x8B9C
#define HINT_POINT_SMOOTH                0x0C51
#define HINT_LINE_SMOOTH                 0x0C52
#define HINT_FOG                         0x0C54
#define HINT_GENERATE_MIPMAP             0x8192

#define MAX_UNITS         2
#define MAX_LIGHTS        8
#define MAX_PALETTE       11
#define MAX_VERTEX_UNITS  4
#define MAX_TEX           2048
#define MAX_VP            4096
#define MV_DEPTH          16
#define PROJ_DEPTH        4
#define TEX_DEPTH         4
#define TEX_NAMES         4096      /* matches VitaRender VREN_MAX_TEXTURES */
#define OBJ_NAMES         65536
#define DRAWABLE_W        320
#define DRAWABLE_H        480
#define MAX_DRAW_INDICES  64000
#define UNKNOWN           0xffffffffu

/* ---- state ------------------------------------------------------------------ */

enum { A_VERTEX, A_NORMAL, A_COLOR, A_TEX0, A_TEX1, A_WEIGHT, A_MATRIX, A_PSIZE, N_ARRAYS };
#define HOST_ARRAYS (A_TEX0 + MAX_UNITS)

/* Shader attribute locations (fixed across all GLES 1.1 shader variants) */
enum { LOC_POS = 0, LOC_COL = 1, LOC_UV0 = 2, LOC_UV1 = 3, LOC_NRM = 4 };

typedef struct {
	int on;
	int size, stride;
	uint32_t type;
	uintptr_t ptr;
	uint32_t buf;
} client_array;

typedef struct {
	float m[MV_DEPTH][16];
	int d, max;
	uint32_t mode;
	int unit;
} mstack;

typedef struct {
	uint8_t made;
	uint8_t levels;
	uint8_t rgb_rgba;            /* GL_RGB render target stored as RGBA, alpha held at 1 */
	uint8_t gen_mip;
	uint8_t compressed;
	uint8_t la_rgba;             /* GL_LUMINANCE_ALPHA expanded to RGBA8888 */
	uint32_t base, type;
	int w, h;
	uint32_t gen;
	uint32_t min_f, mag_f, wrap_s, wrap_t;
	uint32_t h_min, h_mag, h_ws, h_wt;
} tex_info;

enum { ATT_NONE, ATT_RB, ATT_TEX };
typedef struct {
	int kind;
	uint32_t name;
} attachment;

typedef struct {
	uint8_t made;
	attachment color, depth, stencil;
	uint32_t host;               /* VitaRender FBO */
	uint32_t host_rbo;           /* VitaRender depth RBO */
	int host_rw, host_rh;
	uint32_t host_tex, host_gen;
} fbo_info;

typedef struct {
	uint8_t made, storage;
	int w, h;
	uint32_t fmt;
} rbo_info;

typedef struct {
	uint8_t made;
	uint32_t host;               /* VitaRender buffer */
	uint8_t *data;               /* CPU copy for skinning and GL_FIXED conversion */
	uint32_t size, usage;
} buf_info;

typedef struct {
	float ambient[4];
	float diffuse[4];
	float specular[4];
	float position[4];           /* already in eye space */
	float spot_dir[3];
	float spot_exp;
	float spot_cutoff;
	float atten[3];              /* constant, linear, quadratic */
} light_state;

static struct {
	uint32_t err;
	int blend, cull, depth_test, alpha_test, lighting, fog, color_material, normalize, rescale, poly_fill;
	int scissor, palette;
	uint8_t light_on[MAX_LIGHTS];
	uint8_t caps[32];
	uint32_t blend_src, blend_dst, blend_eq;
	uint32_t alpha_func;
	float alpha_ref;
	uint32_t depth_func;
	int depth_mask;
	uint32_t cull_mode, front_face, shade_model;
	float poly_factor, poly_units;
	uint8_t cmask[4];
	int scissor_box[4], scissor_set;
	float color[4];
	int two_side;
	light_state lights[MAX_LIGHTS];
	float light_model_ambient[4];
	float mat_ambient[4], mat_diffuse[4], mat_specular[4], mat_emission[4];
	float mat_shininess;
	uint32_t fog_mode;
	float fog_density, fog_start, fog_end;
	float fog_color[4];
	uint32_t hint[5];
	int unpack_align, pack_align;
	int active, client_active;
	struct {
		uint32_t tex;
		int on;
		uint32_t env_mode;
		float env_color[4];
		float rgb_scale, alpha_scale;
		float lod_bias;
	} unit[MAX_UNITS];
	client_array arr[N_ARRAYS];
	uint32_t array_buffer, element_buffer;
	uint32_t mode;
	mstack mv, proj, tex[MAX_UNITS];
	float pal[MAX_PALETTE][16];
	int cur_pal;
	uint32_t pal_gen;
	float clear[4];
	float clear_depth;
	int vp[4], vp_set;
	uint32_t fb, rb;
	struct {
		uint32_t rb;
		int w, h;
		uint32_t fmt;
	} drawable;
	struct {
		uint32_t tex, fb, rbo;   /* VitaRender screen FBO, color texture, and depth RBO */
		int w, h;
		float scale;
	} screen;
	uint32_t frames;
} G;

/* Mirrored host state to avoid redundant VitaRender GL calls */
static struct {
	uint32_t fb;
	int vp[4], vp_ok;
	int sc[4], sc_on;
	int mask;
	int depth_on;
	int unit;
	uint32_t bound[MAX_UNITS];
	uint32_t abuf, ebuf;
	GLuint prog;
	uint8_t attr_mask;
} H;

static tex_info *texs;
static uint32_t ntexs;
static fbo_info *fbos;
static uint32_t nfbos;
static rbo_info *rbos;
static uint32_t nrbos;
static buf_info *bufs;
static uint32_t nbufs;
static uint32_t tex_gen;

static const float IDENTITY[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };

static const uint16_t TRACKED_CAPS[] = {
	GL_DITHER, GL_MULTISAMPLE, 0x0b20 /* LINE_SMOOTH */, 0x0b10 /* POINT_SMOOTH */, 0x0bf2 /* COLOR_LOGIC_OP */,
	0x3000, 0x3001, 0x3002, 0x3003, 0x3004, 0x3005 /* CLIP_PLANEi */, 0x809e, 0x809f, 0x80a0 /* SAMPLE_* */,
	POINT_SPRITE_OES, 0x0b90 /* STENCIL_TEST */,
};
#define N_TRACKED ((int)(sizeof(TRACKED_CAPS) / sizeof(TRACKED_CAPS[0])))

static const char *unemulated(uint32_t cap)
{
	switch (cap) {
	case 0x0bf2: return "GL_COLOR_LOGIC_OP";
	case 0x8861: return "GL_POINT_SPRITE_OES";
	case 0x0b90: return "GL_STENCIL_TEST";
	case 0x3000: case 0x3001: case 0x3002: case 0x3003: case 0x3004: case 0x3005: return "GL_CLIP_PLANEi";
	default: return NULL;
	}
}

/* ---- helpers ---------------------------------------------------------------- */

static void set_error(uint32_t e)
{
	if (!G.err)
		G.err = e;
}

enum { W_CAP = 1, W_GETINT, W_TEXFMT, W_DRAWABLE, W_FBO, W_ARRAY, W_UNIT, W_MIPMAP, W_DRAW, W_NAME, W_FEATURE,
	W_RGB_TARGET, W_UPLOAD, W_BUFFER, W_SKIN, W_SCREEN, W_SHADER };
static void warn_once(uint32_t key, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void warn_once(uint32_t key, const char *fmt, ...)
{
	static uint32_t seen[128];
	static int nseen;
	for (int i = 0; i < nseen; i++)
		if (seen[i] == key)
			return;
	if (nseen < 128)
		seen[nseen++] = key;
	char msg[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	tlog("gles: %s", msg);
}
#define WKEY(kind, v) (((uint32_t)(kind) << 24) | ((uint32_t)(v) & 0xffffff))

static inline uint32_t rd32(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline void wr32(void *p, uint32_t v) { memcpy(p, &v, 4); }
static inline float rdf(const void *p, int i) { float v; memcpy(&v, (const char *)p + 4 * i, 4); return v; }

static int grow(void **tab, uint32_t *n, size_t elem, uint32_t name, uint32_t limit)
{
	if (name < *n)
		return 1;
	if (name >= limit)
		return 0;
	uint32_t m = *n ? *n : 64;
	while (m <= name)
		m *= 2;
	if (m > limit)
		m = limit;
	void *t = realloc(*tab, (size_t)m * elem);
	if (!t)
		return 0;
	memset((char *)t + (size_t)*n * elem, 0, (size_t)(m - *n) * elem);
	*tab = t;
	*n = m;
	return 1;
}

static float clamp01(float x) { return x > 0.0f ? (x < 1.0f ? x : 1.0f) : 0.0f; }
static uint32_t f2enum(float f) { return f >= 0.0f && f < 1048576.0f ? (uint32_t)f : 0; }

static tex_info *tex_get(uint32_t name) { return name < ntexs && texs[name].made ? &texs[name] : NULL; }

unsigned char gles_is_texture(uint32_t tex)
{
	return tex != 0 && tex_get(tex) != NULL;
}

static tex_info *tex_make(uint32_t name, int host_defaults)
{
	if (!grow((void **)&texs, &ntexs, sizeof(tex_info), name, TEX_NAMES)) {
		warn_once(WKEY(W_NAME, 1), "texture name %u exceeds %d", (unsigned)name, TEX_NAMES);
		return NULL;
	}
	tex_info *t = &texs[name];
	if (!t->made) {
		memset(t, 0, sizeof(*t));
		t->made = 1;
		t->min_f = GL_NEAREST_MIPMAP_LINEAR;
		t->mag_f = GL_LINEAR;
		t->wrap_s = t->wrap_t = GL_REPEAT;
		if (host_defaults) {
			t->h_min = t->h_mag = GL_LINEAR;
			t->h_ws = t->h_wt = GL_REPEAT;
		}
	}
	return t;
}

static int tex_complete(const tex_info *t) { return t && (t->levels & 1) && t->w > 0 && t->h > 0; }

static fbo_info *fbo_get(uint32_t name) { return name && name < nfbos && fbos[name].made ? &fbos[name] : NULL; }
static rbo_info *rbo_get(uint32_t name) { return name && name < nrbos && rbos[name].made ? &rbos[name] : NULL; }
static buf_info *buf_get(uint32_t name) { return name && name < nbufs && bufs[name].made ? &bufs[name] : NULL; }

static fbo_info *fbo_make(uint32_t name)
{
	if (!grow((void **)&fbos, &nfbos, sizeof(fbo_info), name, OBJ_NAMES))
		return NULL;
	fbos[name].made = 1;
	return &fbos[name];
}

static rbo_info *rbo_make(uint32_t name)
{
	if (!grow((void **)&rbos, &nrbos, sizeof(rbo_info), name, OBJ_NAMES))
		return NULL;
	rbo_info *r = &rbos[name];
	if (!r->made) {
		memset(r, 0, sizeof(*r));
		r->made = 1;
		r->fmt = GL_RGBA4;
	}
	return r;
}

static buf_info *buf_make(uint32_t name)
{
	if (!grow((void **)&bufs, &nbufs, sizeof(buf_info), name, OBJ_NAMES))
		return NULL;
	buf_info *b = &bufs[name];
	if (!b->made) {
		memset(b, 0, sizeof(*b));
		GLuint h = 0;
		glGenBuffers(1, &h);
		if (!h)
			return NULL;
		b->made = 1;
		b->host = h;
		b->usage = GL_STATIC_DRAW;
	}
	return b;
}

static int texel_bytes(uint32_t fmt, uint32_t type)
{
	switch (type) {
	case GL_UNSIGNED_BYTE:
		return fmt == GL_RGBA ? 4 : fmt == GL_RGB ? 3 : fmt == GL_LUMINANCE_ALPHA ? 2
		     : (fmt == GL_ALPHA || fmt == GL_LUMINANCE) ? 1 : 0;
	case GL_UNSIGNED_SHORT_5_6_5: return fmt == GL_RGB ? 2 : 0;
	case GL_UNSIGNED_SHORT_4_4_4_4: case GL_UNSIGNED_SHORT_5_5_5_1: return fmt == GL_RGBA ? 2 : 0;
	default: return 0;
	}
}

static int format_ok(uint32_t fmt)
{
	return fmt == GL_ALPHA || fmt == GL_RGB || fmt == GL_RGBA || fmt == GL_LUMINANCE || fmt == GL_LUMINANCE_ALPHA;
}

static int type_ok(uint32_t type)
{
	return type == GL_UNSIGNED_BYTE || type == GL_UNSIGNED_SHORT_5_6_5 || type == GL_UNSIGNED_SHORT_4_4_4_4
	    || type == GL_UNSIGNED_SHORT_5_5_5_1;
}

static uint32_t target_format(const tex_info *t)
{
	if (t->compressed)
		return 0;
	if (t->type == GL_UNSIGNED_SHORT_5_6_5) return GL_RGB565;
	if (t->type == GL_UNSIGNED_SHORT_4_4_4_4) return GL_RGBA4;
	if (t->type == GL_UNSIGNED_SHORT_5_5_5_1) return GL_RGB5_A1;
	return t->base == GL_RGB ? GL_RGB8 : t->base == GL_RGBA ? GL_RGBA8 : 0;
}

static int depth_format(uint32_t fmt) { return fmt == GL_DEPTH_COMPONENT16 || fmt == 0x81A6 || fmt == GL_DEPTH24_STENCIL8; }
static int stencil_format(uint32_t fmt) { return fmt == 0x8D48 || fmt == GL_DEPTH24_STENCIL8; }

static void format_bits(uint32_t fmt, int b[4])
{
	static const int bits[][4] = { { 5, 6, 5, 0 }, { 4, 4, 4, 4 }, { 5, 5, 5, 1 }, { 8, 8, 8, 0 }, { 8, 8, 8, 8 }, { 0, 0, 0, 0 } };
	int i = fmt == GL_RGB565 ? 0 : fmt == GL_RGBA4 ? 1 : fmt == GL_RGB5_A1 ? 2 : fmt == GL_RGB8 ? 3 : fmt == GL_RGBA8 ? 4 : 5;
	memcpy(b, bits[i], sizeof(bits[i]));
}

static int type_bytes(uint32_t type)
{
	switch (type) {
	case GL_BYTE: case GL_UNSIGNED_BYTE: return 1;
	case GL_SHORT: case GL_UNSIGNED_SHORT: return 2;
	default: return 4;
	}
}

static int array_stride(const client_array *a) { return a->stride ? a->stride : a->size * type_bytes(a->type); }

/* ---- matrices ----------------------------------------------------------------- */

static void mat_identity(float *m) { memcpy(m, IDENTITY, sizeof(IDENTITY)); }

static int mat_is_identity(const float *m)
{
	return memcmp(m, IDENTITY, sizeof(IDENTITY)) == 0;
}

/* out = a * b (column-major); out may alias a or b */
static void mat_mul(float *out, const float *a, const float *b)
{
	float r[16];
	for (int c = 0; c < 4; c++)
		for (int row = 0; row < 4; row++)
			r[c * 4 + row] = a[row] * b[c * 4] + a[4 + row] * b[c * 4 + 1] + a[8 + row] * b[c * 4 + 2] + a[12 + row] * b[c * 4 + 3];
	memcpy(out, r, sizeof(r));
}

static void stack_init(mstack *s, int max, uint32_t mode, int unit)
{
	s->d = 0;
	s->max = max;
	s->mode = mode;
	s->unit = unit;
	mat_identity(s->m[0]);
}

static mstack *cur_stack(void)
{
	return G.mode == GL_PROJECTION ? &G.proj : G.mode == GL_TEXTURE ? &G.tex[G.active] : &G.mv;
}

/* ---- VitaRender ES 1.1 Cg shader cache ---------------------------------------- */

#define SK_VCOL         (1u << 0)
#define SK_TEX0         (1u << 1)
#define SK_TEX1         (1u << 2)
#define SK_TEX0_MAT     (1u << 3)
#define SK_TEX1_MAT     (1u << 4)
#define SK_TEX0_ALPHA   (1u << 5)
#define SK_TEX1_ALPHA   (1u << 6)
#define SK_TEX0_NOALPHA (1u << 7)
#define SK_TEX1_NOALPHA (1u << 8)
#define SK_ALPHA_TEST   (1u << 9)
#define SK_FOG          (1u << 10)
#define SK_LIGHT        (1u << 11)
#define SK_NORMAL       (1u << 12)
#define SK_ENV0_SHIFT   13
#define SK_ENV1_SHIFT   16
#define SK_ENV_MASK     7u
#define SK_SCISSOR      (1u << 19)

enum { ENV_MODULATE = 0, ENV_REPLACE = 1, ENV_DECAL = 2, ENV_ADD = 3, ENV_BLEND = 4 };

static uint32_t env_code(uint32_t mode)
{
	switch (mode) {
	case GL_REPLACE: return ENV_REPLACE;
	case GL_DECAL:   return ENV_DECAL;
	case GL_ADD:     return ENV_ADD;
	case GL_BLEND:   return ENV_BLEND;
	default:         return ENV_MODULATE;
	}
}

typedef struct {
	uint32_t key;
	GLuint prog;
	GLint u_mvp, u_mv, u_const_col;
	GLint u_texmat0, u_texmat1;
	GLint u_alpha_test;
	GLint u_scissor;
	GLint u_fog_col, u_fog_params;
	GLint u_env_col0, u_env_col1;
	GLint u_mat_amb, u_mat_dif, u_mat_emi, u_light_amb, u_light_dif, u_light_pos, u_light_meta;
} gles_prog;

#define PROG_CACHE_MAX 64
static gles_prog prog_cache[PROG_CACHE_MAX];
static int prog_cache_n;

static void append_env_cg(char *buf, size_t cap, int *pos, int unit, uint32_t mode, int is_alpha, int no_alpha)
{
	const char *uv = unit == 0 ? "vUv0" : "vUv1";
	const char *smp = unit == 0 ? "uTex0" : "uTex1";
	const char *ec = unit == 0 ? "uEnvCol0" : "uEnvCol1";
	*pos += snprintf(buf + *pos, cap - (size_t)*pos, "  { half4 t = (half4)tex2D(%s, %s);\n", smp, uv);
	if (is_alpha) {
		if (mode == ENV_REPLACE)
			*pos += snprintf(buf + *pos, cap - (size_t)*pos, "    c = half4(c.rgb, t.a);\n");
		else
			*pos += snprintf(buf + *pos, cap - (size_t)*pos, "    c = half4(c.rgb, c.a * t.a);\n");
	} else {
		switch (mode) {
		case ENV_REPLACE:
			if (no_alpha)
				*pos += snprintf(buf + *pos, cap - (size_t)*pos, "    c = half4(t.rgb, c.a);\n");
			else
				*pos += snprintf(buf + *pos, cap - (size_t)*pos, "    c = t;\n");
			break;
		case ENV_DECAL:
			*pos += snprintf(buf + *pos, cap - (size_t)*pos, "    c = half4(lerp(c.rgb, t.rgb, t.a), c.a);\n");
			break;
		case ENV_ADD:
			*pos += snprintf(buf + *pos, cap - (size_t)*pos, "    c = half4(saturate(c.rgb + t.rgb), c.a * t.a);\n");
			break;
		case ENV_BLEND:
			*pos += snprintf(buf + *pos, cap - (size_t)*pos, "    c = half4(lerp(c.rgb, (half3)%s.rgb, t.rgb), c.a * t.a);\n", ec);
			break;
		default:
			*pos += snprintf(buf + *pos, cap - (size_t)*pos, "    c = c * t;\n");
			break;
		}
	}
	*pos += snprintf(buf + *pos, cap - (size_t)*pos, "  }\n");
}

static gles_prog *compile_variant(uint32_t key)
{
	if (prog_cache_n >= PROG_CACHE_MAX)
		return &prog_cache[0];

	char vs_src[3072];
	char fs_src[2048];
	int vp = 0, fp = 0;

	/* ---- Vertex shader ---- */
	vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp,
		"uniform float4 uMvp[4];\n");
	if (!(key & SK_VCOL))
		vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "uniform float4 uConstCol;\n");
	if (key & SK_TEX0_MAT)
		vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "uniform float4 uTexMat0[4];\n");
	if (key & SK_TEX1_MAT)
		vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "uniform float4 uTexMat1[4];\n");
	if (key & (SK_FOG | SK_LIGHT))
		vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "uniform float4 uMv[4];\n");
	if (key & SK_LIGHT) {
		vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp,
			"uniform float4 uMatAmb;\n"
			"uniform float4 uMatDif;\n"
			"uniform float4 uMatEmi;\n"
			"uniform float4 uLightAmb[4];\n"
			"uniform float4 uLightDif[4];\n"
			"uniform float4 uLightPos[4];\n"
			"uniform float4 uLightMeta;\n"); /* x=count, y=color_mat, z=scene_amb_r... */
	}

	vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "void main(\n  float4 aPos");
	if (key & SK_VCOL)
		vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, ",\n  half4 aCol");
	if (key & SK_TEX0)
		vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, ",\n  float4 aUv0");
	if (key & SK_TEX1)
		vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, ",\n  float4 aUv1");
	if (key & SK_NORMAL)
		vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, ",\n  float3 aNrm");
	vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp,
		",\n  float4 out vPos : POSITION,\n  half4 out vCol : COLOR0");
	if (key & SK_TEX0)
		vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, ",\n  float2 out vUv0 : TEXCOORD0");
	if (key & SK_TEX1)
		vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, ",\n  float2 out vUv1 : TEXCOORD1");
	if (key & SK_FOG)
		vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, ",\n  float out vEyeZ : TEXCOORD2");
	if (key & SK_SCISSOR)
		vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, ",\n  float4 out vClip : TEXCOORD3");
	vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp,
		")\n{\n"
		"  vPos = uMvp[0] * aPos.x + uMvp[1] * aPos.y + uMvp[2] * aPos.z + uMvp[3] * aPos.w;\n");
	if (key & SK_SCISSOR)
		vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "  vClip = vPos;\n");
	if (key & (SK_FOG | SK_LIGHT))
		vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp,
			"  float4 eyePos = uMv[0] * aPos.x + uMv[1] * aPos.y + uMv[2] * aPos.z + uMv[3] * aPos.w;\n");
	if (key & SK_VCOL)
		vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "  float4 baseCol = (float4)aCol;\n");
	else
		vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "  float4 baseCol = uConstCol;\n");

	if (key & SK_LIGHT) {
		if (key & SK_NORMAL) {
			vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp,
				"  float3 n = normalize(uMv[0].xyz * aNrm.x + uMv[1].xyz * aNrm.y + uMv[2].xyz * aNrm.z);\n");
		} else {
			vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp,
				"  float3 n = float3(0.0f, 0.0f, 1.0f);\n");
		}
		vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp,
			"  float4 ambMat = (uLightMeta.y > 0.5f) ? baseCol : uMatAmb;\n"
			"  float4 difMat = (uLightMeta.y > 0.5f) ? baseCol : uMatDif;\n"
			"  float3 lit = uMatEmi.rgb;\n"
			"  int nlights = (int)uLightMeta.x;\n"
			"  for (int i = 0; i < 4; i++) {\n"
			"    if (i >= nlights) break;\n"
			"    float3 L = (uLightPos[i].w == 0.0f) ? normalize(uLightPos[i].xyz) : normalize(uLightPos[i].xyz - eyePos.xyz);\n"
			"    float ndl = max(dot(n, L), 0.0f);\n"
			"    lit += ambMat.rgb * uLightAmb[i].rgb + difMat.rgb * uLightDif[i].rgb * ndl;\n"
			"  }\n"
			"  vCol = (half4)saturate(float4(lit, difMat.a));\n");
	} else {
		vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "  vCol = (half4)baseCol;\n");
	}

	if (key & SK_TEX0) {
		if (key & SK_TEX0_MAT)
			vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp,
				"  float4 t0 = uTexMat0[0] * aUv0.x + uTexMat0[1] * aUv0.y + uTexMat0[2] * aUv0.z + uTexMat0[3] * aUv0.w;\n"
				"  vUv0 = t0.xy;\n");
		else
			vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "  vUv0 = aUv0.xy;\n");
	}
	if (key & SK_TEX1) {
		if (key & SK_TEX1_MAT)
			vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp,
				"  float4 t1 = uTexMat1[0] * aUv1.x + uTexMat1[1] * aUv1.y + uTexMat1[2] * aUv1.z + uTexMat1[3] * aUv1.w;\n"
				"  vUv1 = t1.xy;\n");
		else
			vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "  vUv1 = aUv1.xy;\n");
	}
	if (key & SK_FOG)
		vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "  vEyeZ = abs(eyePos.z);\n");
	vp += snprintf(vs_src + vp, sizeof(vs_src) - (size_t)vp, "}\n");

	/* ---- Fragment shader (half4) ---- */
	uint32_t env0 = (key >> SK_ENV0_SHIFT) & SK_ENV_MASK;
	uint32_t env1 = (key >> SK_ENV1_SHIFT) & SK_ENV_MASK;
	if (key & SK_TEX0) {
		fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "uniform sampler2D uTex0;\n");
		if (env0 == ENV_BLEND)
			fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "uniform float4 uEnvCol0;\n");
	}
	if (key & SK_TEX1) {
		fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "uniform sampler2D uTex1;\n");
		if (env1 == ENV_BLEND)
			fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "uniform float4 uEnvCol1;\n");
	}
	if (key & SK_ALPHA_TEST)
		fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "uniform float4 uAlphaTest;\n");
	if (key & SK_SCISSOR)
		fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "uniform float4 uScissor;\n");
	if (key & SK_FOG)
		fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp,
			"uniform float4 uFogCol;\nuniform float4 uFogParams;\n");

	fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "half4 main(\n  half4 vCol : COLOR0");
	if (key & SK_TEX0)
		fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, ",\n  float2 vUv0 : TEXCOORD0");
	if (key & SK_TEX1)
		fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, ",\n  float2 vUv1 : TEXCOORD1");
	if (key & SK_FOG)
		fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, ",\n  float vEyeZ : TEXCOORD2");
	if (key & SK_SCISSOR)
		fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, ",\n  float4 vClip : TEXCOORD3");
	fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, ") : COLOR\n{\n");
	if (key & SK_SCISSOR) {
		fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp,
			"  { float2 ndc = vClip.xy / vClip.w;\n"
			"    if (ndc.x < uScissor.x || ndc.x >= uScissor.z || ndc.y < uScissor.y || ndc.y >= uScissor.w) discard; }\n");
	}
	fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "  half4 c = vCol;\n");

	if (key & SK_TEX0)
		append_env_cg(fs_src, sizeof(fs_src), &fp, 0, env0, (key & SK_TEX0_ALPHA) != 0, (key & SK_TEX0_NOALPHA) != 0);
	if (key & SK_TEX1)
		append_env_cg(fs_src, sizeof(fs_src), &fp, 1, env1, (key & SK_TEX1_ALPHA) != 0, (key & SK_TEX1_NOALPHA) != 0);

	if (key & SK_ALPHA_TEST) {
		fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp,
			"  { float a = (float)c.a; float ref = uAlphaTest.y; int fn = (int)uAlphaTest.x;\n"
			"    bool ok = (fn == 1) ? (a < ref) : (fn == 2) ? (a == ref) : (fn == 3) ? (a <= ref) :\n"
			"              (fn == 4) ? (a > ref) : (fn == 5) ? (a != ref) : (fn == 6) ? (a >= ref) : false;\n"
			"    if (!ok) discard; }\n");
	}
	if (key & SK_FOG) {
		fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp,
			"  { float m = uFogParams.x;\n"
			"    float f = (m < 0.5f) ? ((uFogParams.w != 0.0f) ? (uFogParams.z - vEyeZ) * uFogParams.w : 1.0f) :\n"
			"              (m < 1.5f) ? exp(-uFogParams.y * vEyeZ) : exp(-(uFogParams.y * vEyeZ) * (uFogParams.y * vEyeZ));\n"
			"    c.rgb = lerp((half3)uFogCol.rgb, c.rgb, (half)saturate(f)); }\n");
	}
	fp += snprintf(fs_src + fp, sizeof(fs_src) - (size_t)fp, "  return c;\n}\n");

	GLuint vs = glCreateShader(GL_VERTEX_SHADER);
	GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
	if (!vs || !fs)
		return NULL;
	const char *vptr = vs_src;
	const char *fptr = fs_src;
	GLint ok = 0;
	glShaderSource(vs, 1, &vptr, NULL);
	glCompileShader(vs);
	glGetShaderiv(vs, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char logbuf[256];
		glGetShaderInfoLog(vs, sizeof(logbuf), NULL, logbuf);
		warn_once(WKEY(W_SHADER, key & 0xfff), "VS compile failed (key=0x%x): %s", (unsigned)key, logbuf);
		glDeleteShader(vs);
		glDeleteShader(fs);
		return NULL;
	}
	glShaderSource(fs, 1, &fptr, NULL);
	glCompileShader(fs);
	glGetShaderiv(fs, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char logbuf[256];
		glGetShaderInfoLog(fs, sizeof(logbuf), NULL, logbuf);
		warn_once(WKEY(W_SHADER, 0x1000 | (key & 0xfff)), "FS compile failed (key=0x%x): %s", (unsigned)key, logbuf);
		glDeleteShader(vs);
		glDeleteShader(fs);
		return NULL;
	}

	GLuint prog = glCreateProgram();
	glAttachShader(prog, vs);
	glAttachShader(prog, fs);
	glBindAttribLocation(prog, LOC_POS, "aPos");
	if (key & SK_VCOL)   glBindAttribLocation(prog, LOC_COL, "aCol");
	if (key & SK_TEX0)   glBindAttribLocation(prog, LOC_UV0, "aUv0");
	if (key & SK_TEX1)   glBindAttribLocation(prog, LOC_UV1, "aUv1");
	if (key & SK_NORMAL) glBindAttribLocation(prog, LOC_NRM, "aNrm");
	glLinkProgram(prog);
	glDeleteShader(vs);
	glDeleteShader(fs);
	glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		warn_once(WKEY(W_SHADER, 0x2000 | (key & 0xfff)), "program link failed (key=0x%x)", (unsigned)key);
		glDeleteProgram(prog);
		return NULL;
	}

	gles_prog *e = &prog_cache[prog_cache_n++];
	memset(e, 0, sizeof(*e));
	e->key = key;
	e->prog = prog;
	e->u_mvp = glGetUniformLocation(prog, "uMvp");
	e->u_mv = glGetUniformLocation(prog, "uMv");
	e->u_const_col = glGetUniformLocation(prog, "uConstCol");
	e->u_texmat0 = glGetUniformLocation(prog, "uTexMat0");
	e->u_texmat1 = glGetUniformLocation(prog, "uTexMat1");
	e->u_alpha_test = glGetUniformLocation(prog, "uAlphaTest");
	e->u_scissor = glGetUniformLocation(prog, "uScissor");
	e->u_fog_col = glGetUniformLocation(prog, "uFogCol");
	e->u_fog_params = glGetUniformLocation(prog, "uFogParams");
	e->u_env_col0 = glGetUniformLocation(prog, "uEnvCol0");
	e->u_env_col1 = glGetUniformLocation(prog, "uEnvCol1");
	e->u_mat_amb = glGetUniformLocation(prog, "uMatAmb");
	e->u_mat_dif = glGetUniformLocation(prog, "uMatDif");
	e->u_mat_emi = glGetUniformLocation(prog, "uMatEmi");
	e->u_light_amb = glGetUniformLocation(prog, "uLightAmb");
	e->u_light_dif = glGetUniformLocation(prog, "uLightDif");
	e->u_light_pos = glGetUniformLocation(prog, "uLightPos");
	e->u_light_meta = glGetUniformLocation(prog, "uLightMeta");

	glUseProgram(prog);
	H.prog = prog;
	GLint s0 = glGetUniformLocation(prog, "uTex0");
	if (s0 >= 0) glUniform1i(s0, 0);
	GLint s1 = glGetUniformLocation(prog, "uTex1");
	if (s1 >= 0) glUniform1i(s1, 1);
	return e;
}

static gles_prog *get_variant(uint32_t key)
{
	for (int i = 0; i < prog_cache_n; i++)
		if (prog_cache[i].key == key)
			return &prog_cache[i];
	return compile_variant(key);
}

/* ---- host state ----------------------------------------------------------------- */

static void host_unit(int u)
{
	if (H.unit != u) {
		glActiveTexture(GL_TEXTURE0 + u);
		H.unit = u;
	}
}

static void host_bind(int u, uint32_t name)
{
	host_unit(u);
	if (H.bound[u] != name) {
		glBindTexture(GL_TEXTURE_2D, name);
		H.bound[u] = name;
	}
}

static void host_select(uint32_t name) { host_bind(G.active, name); }

static void host_fb(uint32_t fb)
{
	if (H.fb != fb) {
		glBindFramebuffer(GL_FRAMEBUFFER, fb);
		H.fb = fb;
	}
}

static void host_abuf(uint32_t host)
{
	if (H.abuf != host) {
		glBindBuffer(GL_ARRAY_BUFFER, host);
		H.abuf = host;
	}
}

static void host_ebuf(uint32_t host)
{
	if (H.ebuf != host) {
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, host);
		H.ebuf = host;
	}
}

static void host_cap(uint32_t cap, int on)
{
	if (on)
		glEnable(cap);
	else
		glDisable(cap);
}

static void host_set_attr_mask(uint8_t mask)
{
	if (H.attr_mask == mask)
		return;
	for (GLuint i = 0; i < 5; i++) {
		int want = (mask >> i) & 1;
		int had = (H.attr_mask >> i) & 1;
		if (want != had) {
			if (want)
				glEnableVertexAttribArray(i);
			else
				glDisableVertexAttribArray(i);
		}
	}
	H.attr_mask = mask;
}

static uint32_t base_filter(uint32_t f)
{
	if (f >= GL_NEAREST_MIPMAP_NEAREST && f <= GL_LINEAR_MIPMAP_LINEAR)
		return (f & 1) ? GL_LINEAR : GL_NEAREST;
	return f;
}

static void apply_params(tex_info *t)
{
	uint32_t min = base_filter(t->min_f);
	if (t->h_min != min) {
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, min);
		t->h_min = min;
	}
	if (t->h_mag != t->mag_f) {
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, t->mag_f);
		t->h_mag = t->mag_f;
	}
	if (t->h_ws != t->wrap_s) {
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, t->wrap_s);
		t->h_ws = t->wrap_s;
	}
	if (t->h_wt != t->wrap_t) {
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, t->wrap_t);
		t->h_wt = t->wrap_t;
	}
}

static int host_type_ok(int kind, uint32_t type)
{
	switch (kind) {
	case A_VERTEX: return type == GL_FLOAT || type == GL_SHORT || type == GL_BYTE || type == GL_FIXED;
	case A_NORMAL: return type == GL_FLOAT || type == GL_SHORT || type == GL_BYTE || type == GL_FIXED;
	case A_COLOR:  return type == GL_UNSIGNED_BYTE || type == GL_FLOAT || type == GL_FIXED;
	default:       return type == GL_FLOAT || type == GL_SHORT || type == GL_BYTE || type == GL_FIXED;
	}
}

static const char *array_name(int kind)
{
	static const char *const names[N_ARRAYS] = { "vertex", "normal", "color", "texcoord 0", "texcoord 1", "weight",
		"matrix index", "point size" };
	return names[kind];
}

static void host_send_state(void)
{
	host_cap(GL_BLEND, G.blend);
	host_cap(GL_CULL_FACE, G.cull);
	host_cap(GL_POLYGON_OFFSET_FILL, G.poly_fill);
	glBlendFunc(G.blend_src, G.blend_dst);
	glBlendEquation(G.blend_eq);
	glDepthFunc(G.depth_func);
	glDepthMask(G.depth_mask ? GL_TRUE : GL_FALSE);
	glCullFace(G.cull_mode);
	glFrontFace(G.front_face);
	glPolygonOffset(G.poly_factor, G.poly_units);
}

static void host_resync(void)
{
	H.fb = UNKNOWN;
	H.vp_ok = 0;
	H.sc_on = -1;
	H.mask = -1;
	H.depth_on = -1;
	H.unit = -1;
	H.abuf = H.ebuf = UNKNOWN;
	H.prog = 0;
	H.attr_mask = 0;
	for (int u = 0; u < MAX_UNITS; u++)
		H.bound[u] = UNKNOWN;
	glDisable(GL_STENCIL_TEST);
	glDisable(GL_SCISSOR_TEST);
	for (GLuint i = 0; i < 8; i++)
		glDisableVertexAttribArray(i);
	host_send_state();
}

/* ---- targets ---------------------------------------------------------------- */

enum { T_SCREEN = 1, T_TEXTURE };

typedef struct {
	int kind;
	uint32_t host;
	int w, h;
	float scale;
	int hold;
	int depth;
} target;

static int fbo_has_depth(const fbo_info *f)
{
	if (!f || f->depth.kind != ATT_RB)
		return 0;
	rbo_info *r = rbo_get(f->depth.name);
	return r && r->storage && depth_format(r->fmt);
}

static uint32_t host_target(fbo_info *f, tex_info *t)
{
	if (!f->host) {
		GLuint n = 0;
		glGenFramebuffers(1, &n);
		if (!n) {
			warn_once(WKEY(W_FBO, 1), "no framebuffer left for render target");
			return 0;
		}
		f->host = n;
		f->host_tex = f->host_gen = 0;
	}
	int need_depth = fbo_has_depth(f);
	if (f->host_tex != f->color.name || f->host_gen != t->gen ||
	    (need_depth && (!f->host_rbo || f->host_rw != t->w || f->host_rh != t->h))) {
		host_fb(f->host);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, f->color.name, 0);
		if (need_depth) {
			if (!f->host_rbo)
				glGenRenderbuffers(1, &f->host_rbo);
			if (f->host_rbo && (f->host_rw != t->w || f->host_rh != t->h)) {
				glBindRenderbuffer(GL_RENDERBUFFER, f->host_rbo);
				glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, t->w, t->h);
				glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, f->host_rbo);
				f->host_rw = t->w;
				f->host_rh = t->h;
			}
		}
		f->host_tex = f->color.name;
		f->host_gen = t->gen;
		if (t->base == GL_RGB && t->type == GL_UNSIGNED_BYTE && !t->rgb_rgba)
			warn_once(WKEY(W_RGB_TARGET, 0), "RGB texture drawn into as render target");
	}
	return f->host;
}

static int target_get(target *t)
{
	fbo_info *f = fbo_get(G.fb);
	if (G.fb == 0 || (f && f->color.kind == ATT_RB && G.drawable.rb && f->color.name == G.drawable.rb)) {
		if (!G.screen.fb)
			return 0;
		if (G.fb == 0)
			warn_once(WKEY(W_FBO, 2), "drawing with framebuffer 0 bound: drawn to screen");
		t->kind = T_SCREEN;
		t->host = G.screen.fb;
		t->w = G.drawable.w;
		t->h = G.drawable.h;
		t->scale = G.screen.scale;
		t->hold = G.drawable.fmt != GL_RGBA8;
		t->depth = G.fb == 0 || fbo_has_depth(f);
		return 1;
	}
	if (!f || f->color.kind != ATT_TEX)
		return 0;
	tex_info *x = tex_get(f->color.name);
	if (!tex_complete(x) || !target_format(x))
		return 0;
	uint32_t host = host_target(f, x);
	if (!host)
		return 0;
	t->kind = T_TEXTURE;
	t->host = host;
	t->w = x->w;
	t->h = x->h;
	t->scale = 1.0f;
	t->hold = x->rgb_rgba;
	t->depth = fbo_has_depth(f);
	return 1;
}

static int scale_coord(int v, float s) { return (int)floorf((float)v * s + 0.5f); }

static void scale_rect(const int r[4], float s, int out[4])
{
	int x0 = scale_coord(r[0], s), x1 = scale_coord(r[0] + r[2], s);
	int y0 = scale_coord(r[1], s), y1 = scale_coord(r[1] + r[3], s);
	out[0] = x0;
	out[1] = y0;
	out[2] = x1 - x0;
	out[3] = y1 - y0;
}

static int clip_rect(int r[4], const int c[4])
{
	int x0 = r[0] > c[0] ? r[0] : c[0], y0 = r[1] > c[1] ? r[1] : c[1];
	int x1 = r[0] + r[2] < c[0] + c[2] ? r[0] + r[2] : c[0] + c[2];
	int y1 = r[1] + r[3] < c[1] + c[3] ? r[1] + r[3] : c[1] + c[3];
	if (x1 <= x0 || y1 <= y0)
		return 0;
	r[0] = x0;
	r[1] = y0;
	r[2] = x1 - x0;
	r[3] = y1 - y0;
	return 1;
}

static int draw_viewport_and_scissor(const target *t, int hv[4], int sc[4], int *sc_on)
{
	scale_rect(G.vp, t->scale, hv);
	if (hv[2] <= 0 || hv[3] <= 0)
		return 0;
	const int tw = scale_coord(t->w, t->scale), th = scale_coord(t->h, t->scale);
	sc[0] = 0;
	sc[1] = 0;
	sc[2] = tw;
	sc[3] = th;
	/* GXM viewport does not clip fragments on its own; use hardware scissor for
	 * both GL_SCISSOR_TEST and viewport bounds clipping. */
	if (!clip_rect(sc, hv))
		return 0;
	if (G.scissor) {
		int b[4];
		scale_rect(G.scissor_box, t->scale, b);
		if (!clip_rect(sc, b))
			return 0;
	}
	*sc_on = (sc[0] != 0 || sc[1] != 0 || sc[2] != tw || sc[3] != th);
	return 1;
}

static void sync_units(void)
{
	for (int u = 0; u < MAX_UNITS; u++) {
		uint32_t name = G.unit[u].tex;
		if (H.bound[u] != name)
			host_bind(u, name);
	}
}

static int prepare(target *t)
{
	if (!target_get(t)) {
		set_error(GL_INVALID_FRAMEBUFFER_OPERATION);
		return 0;
	}
	int hv[4], sc[4], sc_on;
	if (!draw_viewport_and_scissor(t, hv, sc, &sc_on))
		return 0;
	host_fb(t->host);
	if (!H.vp_ok || memcmp(hv, H.vp, sizeof(hv))) {
		glViewport(hv[0], hv[1], hv[2], hv[3]);
		memcpy(H.vp, hv, sizeof(hv));
		H.vp_ok = 1;
	}
	if (sc_on != H.sc_on || (sc_on && memcmp(sc, H.sc, sizeof(sc)))) {
		if (sc_on) {
			glEnable(GL_SCISSOR_TEST);
			glScissor(sc[0], sc[1], sc[2], sc[3]);
			memcpy(H.sc, sc, sizeof(sc));
		} else {
			glDisable(GL_SCISSOR_TEST);
		}
		H.sc_on = sc_on;
	}
	int mask = G.cmask[0] | G.cmask[1] << 1 | G.cmask[2] << 2 | (G.cmask[3] && !t->hold) << 3;
	if (H.mask != mask) {
		glColorMask(mask & 1, (mask >> 1) & 1, (mask >> 2) & 1, (mask >> 3) & 1);
		H.mask = mask;
	}
	int depth = G.depth_test && t->depth;
	if (H.depth_on != depth) {
		host_cap(GL_DEPTH_TEST, depth);
		H.depth_on = depth;
	}
	sync_units();
	return 1;
}

/* Bind GLES 1.1 shader program & uniforms for a draw.
 * `has_vcol/has_uv0/has_uv1/has_nrm` reflect the vertex layout actually bound. */
static int bind_shader_and_uniforms(int has_vcol, int has_uv0, int has_uv1, int has_nrm, int identity_mv)
{
	tex_info *t0 = G.unit[0].on ? tex_get(G.unit[0].tex) : NULL;
	tex_info *t1 = G.unit[1].on ? tex_get(G.unit[1].tex) : NULL;
	int use_t0 = has_uv0 && tex_complete(t0);
	int use_t1 = has_uv1 && tex_complete(t1);
	uint32_t e0 = env_code(G.unit[0].env_mode);
	uint32_t e1 = env_code(G.unit[1].env_mode);

	uint32_t key = 0;
	if (has_vcol) key |= SK_VCOL;
	if (use_t0) {
		key |= SK_TEX0 | (e0 << SK_ENV0_SHIFT);
		if (!mat_is_identity(G.tex[0].m[G.tex[0].d]))
			key |= SK_TEX0_MAT;
		if (t0->base == GL_ALPHA)
			key |= SK_TEX0_ALPHA;
		else if (e0 == ENV_REPLACE && (t0->base == GL_RGB || t0->base == GL_LUMINANCE))
			key |= SK_TEX0_NOALPHA;
	}
	if (use_t1) {
		key |= SK_TEX1 | (e1 << SK_ENV1_SHIFT);
		if (!mat_is_identity(G.tex[1].m[G.tex[1].d]))
			key |= SK_TEX1_MAT;
		if (t1->base == GL_ALPHA)
			key |= SK_TEX1_ALPHA;
		else if (e1 == ENV_REPLACE && (t1->base == GL_RGB || t1->base == GL_LUMINANCE))
			key |= SK_TEX1_NOALPHA;
	}
	if (G.alpha_test && G.alpha_func != GL_ALWAYS)
		key |= SK_ALPHA_TEST;
	if (H.sc_on == 1)
		key |= SK_SCISSOR;
	if (G.fog)
		key |= SK_FOG;
	if (G.lighting) {
		key |= SK_LIGHT;
		if (has_nrm)
			key |= SK_NORMAL;
	}

	gles_prog *p = get_variant(key);
	if (!p || !p->prog)
		return 0;
	if (H.prog != p->prog) {
		glUseProgram(p->prog);
		H.prog = p->prog;
	}

	const float *proj = G.proj.m[G.proj.d];
	const float *mv = identity_mv ? IDENTITY : G.mv.m[G.mv.d];
	float mvp[16];
	if (identity_mv)
		memcpy(mvp, proj, sizeof(mvp));
	else
		mat_mul(mvp, proj, mv);

	if (p->u_mvp >= 0)
		glUniform4fv(p->u_mvp, 4, mvp);
	if (p->u_mv >= 0)
		glUniform4fv(p->u_mv, 4, mv);
	if (p->u_const_col >= 0)
		glUniform4fv(p->u_const_col, 1, G.color);
	if (p->u_texmat0 >= 0)
		glUniform4fv(p->u_texmat0, 4, G.tex[0].m[G.tex[0].d]);
	if (p->u_texmat1 >= 0)
		glUniform4fv(p->u_texmat1, 4, G.tex[1].m[G.tex[1].d]);
	if (p->u_env_col0 >= 0)
		glUniform4fv(p->u_env_col0, 1, G.unit[0].env_color);
	if (p->u_env_col1 >= 0)
		glUniform4fv(p->u_env_col1, 1, G.unit[1].env_color);
	if (p->u_alpha_test >= 0) {
		float fn = (float)(G.alpha_func - GL_NEVER);
		glUniform4f(p->u_alpha_test, fn, G.alpha_ref, 0.0f, 0.0f);
	}
	if (p->u_scissor >= 0) {
		float iw = 2.0f / (float)H.vp[2], ih = 2.0f / (float)H.vp[3];
		float x0 = (float)(H.sc[0] - H.vp[0]) * iw - 1.0f;
		float y0 = (float)(H.sc[1] - H.vp[1]) * ih - 1.0f;
		float x1 = (float)(H.sc[0] + H.sc[2] - H.vp[0]) * iw - 1.0f;
		float y1 = (float)(H.sc[1] + H.sc[3] - H.vp[1]) * ih - 1.0f;
		glUniform4f(p->u_scissor, x0, y0, x1, y1);
	}
	if (p->u_fog_col >= 0)
		glUniform4fv(p->u_fog_col, 1, G.fog_color);
	if (p->u_fog_params >= 0) {
		float mode = G.fog_mode == GL_EXP ? 1.0f : G.fog_mode == GL_EXP2 ? 2.0f : 0.0f;
		float range = G.fog_end - G.fog_start;
		float inv_r = fabsf(range) > 1e-6f ? (1.0f / range) : 0.0f;
		glUniform4f(p->u_fog_params, mode, G.fog_density, G.fog_end, inv_r);
	}
	if (key & SK_LIGHT) {
		float emi[4];
		for (int c = 0; c < 3; c++)
			emi[c] = G.mat_emission[c] + G.mat_ambient[c] * G.light_model_ambient[c];
		emi[3] = G.mat_diffuse[3];
		if (p->u_mat_amb >= 0) glUniform4fv(p->u_mat_amb, 1, G.mat_ambient);
		if (p->u_mat_dif >= 0) glUniform4fv(p->u_mat_dif, 1, G.mat_diffuse);
		if (p->u_mat_emi >= 0) glUniform4fv(p->u_mat_emi, 1, emi);
		float lamb[16] = { 0 }, ldif[16] = { 0 }, lpos[16] = { 0 };
		int cnt = 0;
		for (int i = 0; i < MAX_LIGHTS && cnt < 4; i++) {
			if (!G.light_on[i]) continue;
			memcpy(lamb + cnt * 4, G.lights[i].ambient, 16);
			memcpy(ldif + cnt * 4, G.lights[i].diffuse, 16);
			memcpy(lpos + cnt * 4, G.lights[i].position, 16);
			cnt++;
		}
		if (p->u_light_amb >= 0) glUniform4fv(p->u_light_amb, 4, lamb);
		if (p->u_light_dif >= 0) glUniform4fv(p->u_light_dif, 4, ldif);
		if (p->u_light_pos >= 0) glUniform4fv(p->u_light_pos, 4, lpos);
		if (p->u_light_meta >= 0) glUniform4f(p->u_light_meta, (float)cnt, G.color_material ? 1.0f : 0.0f, 0.0f, 0.0f);
	}

	uint8_t mask = (1u << LOC_POS);
	if (key & SK_VCOL)   mask |= (1u << LOC_COL);
	if (key & SK_TEX0)   mask |= (1u << LOC_UV0);
	if (key & SK_TEX1)   mask |= (1u << LOC_UV1);
	if (key & SK_NORMAL) mask |= (1u << LOC_NRM);
	host_set_attr_mask(mask);
	return 1;
}

/* Convert a GL_FIXED attribute array to GL_FLOAT in a reusable CPU buffer. */
static float *fixed_buf[5];
static int fixed_cap[5];

static const void *convert_fixed_attr(int loc, const client_array *a, int skip, int count)
{
	int needed = (skip + count) * a->size;
	if (needed > fixed_cap[loc]) {
		float *nb = realloc(fixed_buf[loc], (size_t)needed * sizeof(float));
		if (!nb)
			return NULL;
		fixed_buf[loc] = nb;
		fixed_cap[loc] = needed;
	}
	const uint8_t *base = NULL;
	if (a->buf) {
		buf_info *b = buf_get(a->buf);
		if (!b || !b->data)
			return NULL;
		base = b->data + a->ptr;
	} else {
		base = (const uint8_t *)a->ptr;
	}
	int stride = array_stride(a);
	float *dst = fixed_buf[loc] + (size_t)skip * a->size;
	for (int i = 0; i < count; i++) {
		const uint8_t *src = base + (size_t)(skip + i) * stride;
		for (int c = 0; c < a->size; c++) {
			int32_t v = (int32_t)rd32(src + 4 * c);
			dst[i * a->size + c] = (float)v * (1.0f / 65536.0f);
		}
	}
	return fixed_buf[loc];
}

static void bind_client_attrib(int kind, GLuint loc, int skip, int fixed_count)
{
	const client_array *a = &G.arr[kind];
	if (a->type == GL_FIXED) {
		const void *fp = convert_fixed_attr((int)loc, a, skip, fixed_count);
		host_abuf(0);
		glVertexAttribPointer(loc, a->size, GL_FLOAT, GL_FALSE, 0,
		                      fp ? ((const float *)fp + (size_t)skip * a->size) : NULL);
		return;
	}
	buf_info *b = a->buf ? buf_get(a->buf) : NULL;
	host_abuf(b ? b->host : 0);
	const void *p = (const void *)(a->ptr + (uintptr_t)skip * array_stride(a));
	GLboolean norm = GL_FALSE;
	if (kind == A_COLOR && a->type == GL_UNSIGNED_BYTE)
		norm = GL_TRUE;
	else if (kind == A_NORMAL && (a->type == GL_BYTE || a->type == GL_SHORT))
		norm = GL_TRUE;
	glVertexAttribPointer(loc, a->size, a->type, norm, a->stride, p);
}

/* ---- capabilities and client state ------------------------------------------ */

static void set_cap(uint32_t cap, int on)
{
	switch (cap) {
	case GL_BLEND: G.blend = on; host_cap(cap, on); return;
	case GL_CULL_FACE: G.cull = on; host_cap(cap, on); return;
	case GL_ALPHA_TEST: G.alpha_test = on; return;
	case GL_LIGHTING: G.lighting = on; return;
	case GL_FOG: G.fog = on; return;
	case GL_COLOR_MATERIAL: G.color_material = on; return;
	case GL_POLYGON_OFFSET_FILL: G.poly_fill = on; host_cap(cap, on); return;
	case GL_NORMALIZE: G.normalize = on; return;
	case GL_RESCALE_NORMAL: G.rescale = on; return;
	case GL_DEPTH_TEST: G.depth_test = on; return;
	case GL_SCISSOR_TEST: G.scissor = on; return;
	case MATRIX_PALETTE_OES: G.palette = on; return;
	case GL_TEXTURE_2D: G.unit[G.active].on = on; return;
	default:
		break;
	}
	if (cap >= GL_LIGHT0 && cap < GL_LIGHT0 + MAX_LIGHTS) {
		G.light_on[cap - GL_LIGHT0] = (uint8_t)on;
		return;
	}
	for (int i = 0; i < N_TRACKED; i++)
		if (TRACKED_CAPS[i] == cap) {
			G.caps[i] = (uint8_t)on;
			const char *name = unemulated(cap);
			if (on && name)
				warn_once(WKEY(W_CAP, cap), "%s is not emulated", name);
			return;
		}
	set_error(GL_INVALID_ENUM);
	warn_once(WKEY(W_CAP, cap), "glEnable/glDisable(0x%x): not a capability", (unsigned)cap);
}

void hle_glEnable(unsigned cap) { set_cap(cap, 1); }
void hle_glDisable(unsigned cap) { set_cap(cap, 0); }

static int array_kind(uint32_t array)
{
	switch (array) {
	case GL_VERTEX_ARRAY: return A_VERTEX;
	case GL_NORMAL_ARRAY: return A_NORMAL;
	case GL_COLOR_ARRAY: return A_COLOR;
	case GL_TEXTURE_COORD_ARRAY: return A_TEX0 + G.client_active;
	case WEIGHT_ARRAY_OES: return A_WEIGHT;
	case MATRIX_INDEX_ARRAY_OES: return A_MATRIX;
	case POINT_SIZE_ARRAY_OES: return A_PSIZE;
	default: return -1;
	}
}

static void client_state(uint32_t array, int on)
{
	int kind = array_kind(array);
	if (kind < 0) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	G.arr[kind].on = on;
}

void hle_glEnableClientState(unsigned array) { client_state(array, 1); }
void hle_glDisableClientState(unsigned array) { client_state(array, 0); }

void hle_glClientActiveTexture(unsigned unit)
{
	int i = (int)(unit - GL_TEXTURE0);
	if (i < 0 || i >= MAX_UNITS) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	G.client_active = i;
}

static void pointer(int kind, int size, uint32_t type, int stride, const void *ptr)
{
	int size_ok, t_ok;
	switch (kind) {
	case A_VERTEX:
		size_ok = size >= 2 && size <= 4;
		t_ok = type == GL_BYTE || type == GL_SHORT || type == GL_FIXED || type == GL_FLOAT;
		break;
	case A_NORMAL:
		size_ok = 1;
		t_ok = type == GL_BYTE || type == GL_SHORT || type == GL_FIXED || type == GL_FLOAT;
		break;
	case A_COLOR:
		size_ok = size == 4;
		t_ok = type == GL_UNSIGNED_BYTE || type == GL_FIXED || type == GL_FLOAT;
		break;
	case A_WEIGHT:
		size_ok = size >= 1 && size <= MAX_VERTEX_UNITS;
		t_ok = type == GL_FIXED || type == GL_FLOAT;
		break;
	case A_MATRIX:
		size_ok = size >= 1 && size <= MAX_VERTEX_UNITS;
		t_ok = type == GL_UNSIGNED_BYTE;
		break;
	default:
		size_ok = size >= 2 && size <= 4;
		t_ok = type == GL_BYTE || type == GL_SHORT || type == GL_FIXED || type == GL_FLOAT;
		break;
	}
	if (stride < 0 || !size_ok) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	if (!t_ok) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	client_array *a = &G.arr[kind];
	a->size = size;
	a->type = type;
	a->stride = stride;
	a->ptr = (uintptr_t)ptr;
	a->buf = G.array_buffer;
}

void hle_glVertexPointer(int size, unsigned type, int stride, void *ptr) { pointer(A_VERTEX, size, type, stride, ptr); }
void hle_glNormalPointer(unsigned type, int stride, void *ptr) { pointer(A_NORMAL, 3, type, stride, ptr); }
void hle_glColorPointer(int size, unsigned type, int stride, void *ptr) { pointer(A_COLOR, size, type, stride, ptr); }
void hle_glTexCoordPointer(int size, unsigned type, int stride, void *ptr)
{
	pointer(A_TEX0 + G.client_active, size, type, stride, ptr);
}
void hle_glWeightPointerOES(int size, unsigned type, int stride, void *ptr) { pointer(A_WEIGHT, size, type, stride, ptr); }
void hle_glMatrixIndexPointerOES(int size, unsigned type, int stride, void *ptr)
{
	pointer(A_MATRIX, size, type, stride, ptr);
}

/* ---- buffer objects ------------------------------------------------------------- */

static uint32_t free_name(int which)
{
	uint32_t n = which == 0 ? nfbos : which == 1 ? nrbos : nbufs, name = 1;
	while (name < n && (which == 0 ? fbos[name].made : which == 1 ? rbos[name].made : bufs[name].made))
		name++;
	return name;
}

void hle_glGenBuffers(int n, void *ptr)
{
	if (n < 0) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	for (int i = 0; i < n; i++) {
		uint32_t name = free_name(2);
		if (!buf_make(name)) {
			warn_once(WKEY(W_NAME, 4), "out of buffer names");
			name = 0;
		}
		wr32((char *)ptr + 4 * i, name);
	}
}

static uint32_t *buffer_binding(uint32_t target)
{
	return target == GL_ARRAY_BUFFER ? &G.array_buffer : target == GL_ELEMENT_ARRAY_BUFFER ? &G.element_buffer : NULL;
}

void hle_glBindBuffer(unsigned target, unsigned name)
{
	uint32_t *binding = buffer_binding(target);
	if (!binding) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	if (name && !buf_get(name) && !buf_make(name)) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	*binding = name;
}

static void host_buffer(uint32_t target, const buf_info *b)
{
	if (target == GL_ARRAY_BUFFER)
		host_abuf(b->host);
	else
		host_ebuf(b->host);
}

void hle_glBufferData(unsigned target, int size, void *data, unsigned usage)
{
	uint32_t *binding = buffer_binding(target);
	if (!binding || (usage != GL_STATIC_DRAW && usage != GL_DYNAMIC_DRAW)) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	if (size < 0) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	buf_info *b = buf_get(*binding);
	if (!b) {
		set_error(GL_INVALID_OPERATION);
		return;
	}
	uint8_t *copy = size ? realloc(b->data, (size_t)size) : NULL;
	if (size && !copy) {
		set_error(GL_OUT_OF_MEMORY);
		return;
	}
	if (!size)
		free(b->data);
	b->data = copy;
	b->size = (uint32_t)size;
	b->usage = usage;
	if (!size)
		return;
	if (data)
		memcpy(copy, data, (size_t)size);
	else
		memset(copy, 0, (size_t)size);
	host_buffer(target, b);
	glBufferData(target, size, copy, usage);
}

void hle_glBufferSubData(unsigned target, int offset, int size, void *data)
{
	uint32_t *binding = buffer_binding(target);
	if (!binding) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	buf_info *b = buf_get(*binding);
	if (!b) {
		set_error(GL_INVALID_OPERATION);
		return;
	}
	if (offset < 0 || size < 0 || (uint32_t)offset + (uint32_t)size > b->size) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	if (!size || !data)
		return;
	memcpy(b->data + offset, data, (size_t)size);
	host_buffer(target, b);
	glBufferSubData(target, offset, size, data);
}

void hle_glDeleteBuffers(int n, void *ptr)
{
	if (n < 0) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	for (int i = 0; i < n; i++) {
		uint32_t name = rd32((char *)ptr + 4 * i);
		buf_info *b = buf_get(name);
		if (!b)
			continue;
		if (G.array_buffer == name)
			G.array_buffer = 0;
		if (G.element_buffer == name)
			G.element_buffer = 0;
		for (int k = 0; k < N_ARRAYS; k++)
			if (G.arr[k].buf == name) {
				G.arr[k].buf = 0;
				G.arr[k].ptr = 0;
			}
		if (H.abuf == b->host)
			host_abuf(0);
		if (H.ebuf == b->host)
			host_ebuf(0);
		GLuint host = b->host;
		glDeleteBuffers(1, &host);
		free(b->data);
		memset(b, 0, sizeof(*b));
	}
}

/* ---- matrices (entry points) --------------------------------------------------- */

void hle_glMatrixMode(unsigned mode)
{
	if (mode != GL_MODELVIEW && mode != GL_PROJECTION && mode != GL_TEXTURE && mode != MATRIX_PALETTE_OES) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	G.mode = mode;
}

static float *cur_matrix(void)
{
	if (G.mode == MATRIX_PALETTE_OES)
		return G.pal[G.cur_pal];
	mstack *s = cur_stack();
	return s->m[s->d];
}

static void matrix_changed(void)
{
	if (G.mode == MATRIX_PALETTE_OES)
		G.pal_gen++;
}

void hle_glLoadIdentity(void)
{
	mat_identity(cur_matrix());
	matrix_changed();
}

void hle_glLoadMatrixf(void *m)
{
	memcpy(cur_matrix(), m, 16 * sizeof(float));
	matrix_changed();
}

void hle_glMultMatrixf(void *m)
{
	float b[16];
	memcpy(b, m, sizeof(b));
	float *a = cur_matrix();
	mat_mul(a, a, b);
	matrix_changed();
}

void hle_glTranslatef(float x, float y, float z)
{
	float t[16];
	mat_identity(t);
	t[12] = x;
	t[13] = y;
	t[14] = z;
	float *a = cur_matrix();
	mat_mul(a, a, t);
	matrix_changed();
}

void hle_glScalef(float x, float y, float z)
{
	float s[16];
	mat_identity(s);
	s[0] = x;
	s[5] = y;
	s[10] = z;
	float *a = cur_matrix();
	mat_mul(a, a, s);
	matrix_changed();
}

void hle_glRotatef(float angle, float x, float y, float z)
{
	float len = sqrtf(x * x + y * y + z * z), r[16];
	mat_identity(r);
	if (len > 0.0f) {
		x /= len;
		y /= len;
		z /= len;
		float rad = angle * (float)(M_PI / 180.0), c = cosf(rad), s = sinf(rad), k = 1.0f - c;
		r[0] = x * x * k + c;
		r[1] = y * x * k + z * s;
		r[2] = x * z * k - y * s;
		r[4] = x * y * k - z * s;
		r[5] = y * y * k + c;
		r[6] = y * z * k + x * s;
		r[8] = x * z * k + y * s;
		r[9] = y * z * k - x * s;
		r[10] = z * z * k + c;
	}
	float *a = cur_matrix();
	mat_mul(a, a, r);
	matrix_changed();
}

void hle_glPushMatrix(void)
{
	if (G.mode == MATRIX_PALETTE_OES) {
		set_error(GL_INVALID_OPERATION);
		return;
	}
	mstack *s = cur_stack();
	if (s->d + 1 >= s->max) {
		set_error(GL_STACK_OVERFLOW);
		return;
	}
	memcpy(s->m[s->d + 1], s->m[s->d], 16 * sizeof(float));
	s->d++;
}

void hle_glPopMatrix(void)
{
	if (G.mode == MATRIX_PALETTE_OES) {
		set_error(GL_INVALID_OPERATION);
		return;
	}
	mstack *s = cur_stack();
	if (s->d == 0) {
		set_error(GL_STACK_UNDERFLOW);
		return;
	}
	s->d--;
}

void hle_glCurrentPaletteMatrixOES(unsigned index)
{
	if (index >= MAX_PALETTE) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	G.cur_pal = (int)index;
}

void hle_glLoadPaletteFromModelViewMatrixOES(void)
{
	memcpy(G.pal[G.cur_pal], G.mv.m[G.mv.d], 16 * sizeof(float));
	G.pal_gen++;
}

/* ---- fixed-function state --------------------------------------------------------- */

static int blend_factor_ok(uint32_t f) { return f == GL_ZERO || f == GL_ONE || (f >= 0x300 && f <= 0x308); }

void hle_glBlendFunc(unsigned s, unsigned d)
{
	if (!blend_factor_ok(s) || !blend_factor_ok(d) || d == GL_SRC_ALPHA_SATURATE) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	if (s == G.blend_src && d == G.blend_dst)
		return;
	G.blend_src = s;
	G.blend_dst = d;
	glBlendFunc(s, d);
}

static int compare_func_ok(uint32_t f) { return f >= GL_NEVER && f <= GL_ALWAYS; }

void hle_glAlphaFunc(unsigned func, float ref)
{
	if (!compare_func_ok(func)) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	G.alpha_func = func;
	G.alpha_ref = clamp01(ref);
}

void hle_glDepthFunc(unsigned func)
{
	if (!compare_func_ok(func)) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	G.depth_func = func;
	glDepthFunc(func);
}

void hle_glDepthMask(unsigned char flag)
{
	G.depth_mask = flag != 0;
	glDepthMask(flag ? GL_TRUE : GL_FALSE);
}

void hle_glColorMask(unsigned char r, unsigned char g, unsigned char b, unsigned char a)
{
	G.cmask[0] = r != 0;
	G.cmask[1] = g != 0;
	G.cmask[2] = b != 0;
	G.cmask[3] = a != 0;
}

void hle_glCullFace(unsigned mode)
{
	if (mode != GL_FRONT && mode != GL_BACK && mode != GL_FRONT_AND_BACK) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	G.cull_mode = mode;
	glCullFace(mode);
}

void hle_glFrontFace(unsigned mode)
{
	if (mode != GL_CW && mode != GL_CCW) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	G.front_face = mode;
	glFrontFace(mode);
}

void hle_glShadeModel(unsigned mode)
{
	if (mode != GL_FLAT && mode != GL_SMOOTH) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	G.shade_model = mode;
}

void hle_glPolygonOffset(float factor, float units)
{
	G.poly_factor = factor;
	G.poly_units = units;
	glPolygonOffset(factor, units);
}

void hle_glScissor(int x, int y, int w, int h)
{
	if (w < 0 || h < 0) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	G.scissor_box[0] = x;
	G.scissor_box[1] = y;
	G.scissor_box[2] = w < MAX_VP ? w : MAX_VP;
	G.scissor_box[3] = h < MAX_VP ? h : MAX_VP;
	G.scissor_set = 1;
}

void hle_glColor4f(float r, float g, float b, float a)
{
	G.color[0] = r;
	G.color[1] = g;
	G.color[2] = b;
	G.color[3] = a;
}

void hle_glColor4ub(unsigned char r, unsigned char g, unsigned char b, unsigned char a)
{
	hle_glColor4f(r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f);
}

void hle_glBlendEquationOES(unsigned mode)
{
	G.blend_eq = mode;
	glBlendEquation(mode);
}

void hle_glHint(unsigned target, unsigned mode)
{
	static const uint32_t targets[5] = { GL_PERSPECTIVE_CORRECTION_HINT, HINT_POINT_SMOOTH, HINT_LINE_SMOOTH, HINT_FOG,
		HINT_GENERATE_MIPMAP };
	if (mode != GL_FASTEST && mode != GL_NICEST && mode != GL_DONT_CARE) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	for (int i = 0; i < 5; i++)
		if (targets[i] == target) {
			G.hint[i] = mode;
			return;
		}
	set_error(GL_INVALID_ENUM);
}

void hle_glPixelStorei(unsigned pname, int param)
{
	if (pname != GL_UNPACK_ALIGNMENT && pname != GL_PACK_ALIGNMENT) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	if (param != 1 && param != 2 && param != 4 && param != 8) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	if (pname == GL_UNPACK_ALIGNMENT)
		G.unpack_align = param;
	else
		G.pack_align = param;
}

void hle_glFlush(void)
{
	/* Deferred to scene end / swap */
}

/* ---- lighting, materials, fog ----------------------------------------------------- */

static void light_param(uint32_t light, uint32_t pname, const float *p, int vector)
{
	int i = (int)(light - GL_LIGHT0);
	if (i < 0 || i >= MAX_LIGHTS) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	switch (pname) {
	case GL_AMBIENT:
		if (!vector) break;
		memcpy(G.lights[i].ambient, p, 16);
		return;
	case GL_DIFFUSE:
		if (!vector) break;
		memcpy(G.lights[i].diffuse, p, 16);
		return;
	case GL_SPECULAR:
		if (!vector) break;
		memcpy(G.lights[i].specular, p, 16);
		return;
	case GL_POSITION:
		if (!vector) break;
		{
			const float *m = G.mv.m[G.mv.d];
			for (int r = 0; r < 4; r++)
				G.lights[i].position[r] = m[r] * p[0] + m[4 + r] * p[1] + m[8 + r] * p[2] + m[12 + r] * p[3];
		}
		return;
	case GL_SPOT_DIRECTION:
		if (!vector) break;
		{
			const float *m = G.mv.m[G.mv.d];
			for (int r = 0; r < 3; r++)
				G.lights[i].spot_dir[r] = m[r] * p[0] + m[4 + r] * p[1] + m[8 + r] * p[2];
		}
		return;
	case GL_SPOT_EXPONENT:
		if (p[0] < 0.0f || p[0] > 128.0f) { set_error(GL_INVALID_VALUE); return; }
		G.lights[i].spot_exp = p[0];
		return;
	case GL_SPOT_CUTOFF:
		if ((p[0] < 0.0f || p[0] > 90.0f) && p[0] != 180.0f) { set_error(GL_INVALID_VALUE); return; }
		G.lights[i].spot_cutoff = p[0];
		return;
	case GL_CONSTANT_ATTENUATION:
	case GL_LINEAR_ATTENUATION:
	case GL_QUADRATIC_ATTENUATION:
		if (p[0] < 0.0f) { set_error(GL_INVALID_VALUE); return; }
		G.lights[i].atten[pname - GL_CONSTANT_ATTENUATION] = p[0];
		return;
	default:
		break;
	}
	set_error(GL_INVALID_ENUM);
}

void hle_glLightf(unsigned light, unsigned pname, float param) { light_param(light, pname, &param, 0); }

void hle_glLightfv(unsigned light, unsigned pname, void *params)
{
	float v[4] = { 0 };
	int n = pname == GL_SPOT_DIRECTION ? 3 : (pname >= GL_AMBIENT && pname <= GL_POSITION) ? 4 : 1;
	for (int i = 0; i < n; i++)
		v[i] = rdf(params, i);
	light_param(light, pname, v, 1);
}

void hle_glLightModelf(unsigned pname, float param)
{
	if (pname != GL_LIGHT_MODEL_TWO_SIDE) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	G.two_side = param != 0.0f;
}

void hle_glLightModelfv(unsigned pname, void *params)
{
	if (pname == GL_LIGHT_MODEL_TWO_SIDE) {
		G.two_side = rdf(params, 0) != 0.0f;
		return;
	}
	if (pname != GL_LIGHT_MODEL_AMBIENT) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	for (int i = 0; i < 4; i++)
		G.light_model_ambient[i] = rdf(params, i);
}

void hle_glMaterialf(unsigned face, unsigned pname, float param)
{
	if (face != GL_FRONT_AND_BACK || pname != GL_SHININESS) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	if (param < 0.0f || param > 128.0f) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	G.mat_shininess = param;
}

void hle_glMaterialfv(unsigned face, unsigned pname, void *params)
{
	if (face != GL_FRONT_AND_BACK) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	if (pname == GL_SHININESS) {
		hle_glMaterialf(face, pname, rdf(params, 0));
		return;
	}
	float v[4] = { rdf(params, 0), rdf(params, 1), rdf(params, 2), rdf(params, 3) };
	switch (pname) {
	case GL_AMBIENT:             memcpy(G.mat_ambient, v, 16); return;
	case GL_DIFFUSE:             memcpy(G.mat_diffuse, v, 16); return;
	case GL_AMBIENT_AND_DIFFUSE: memcpy(G.mat_ambient, v, 16); memcpy(G.mat_diffuse, v, 16); return;
	case GL_SPECULAR:            memcpy(G.mat_specular, v, 16); return;
	case GL_EMISSION:            memcpy(G.mat_emission, v, 16); return;
	default:                     set_error(GL_INVALID_ENUM); return;
	}
}

static void fog_param(uint32_t pname, const float *p, int vector)
{
	switch (pname) {
	case GL_FOG_MODE: {
		uint32_t m = f2enum(p[0]);
		if (m != GL_LINEAR && m != GL_EXP && m != GL_EXP2) {
			set_error(GL_INVALID_ENUM);
			return;
		}
		G.fog_mode = m;
		return;
	}
	case GL_FOG_DENSITY:
		if (p[0] < 0.0f) { set_error(GL_INVALID_VALUE); return; }
		G.fog_density = p[0];
		return;
	case GL_FOG_START: G.fog_start = p[0]; return;
	case GL_FOG_END:   G.fog_end = p[0]; return;
	case GL_FOG_COLOR:
		if (vector) {
			for (int i = 0; i < 4; i++)
				G.fog_color[i] = clamp01(p[i]);
			return;
		}
		break;
	default:
		break;
	}
	set_error(GL_INVALID_ENUM);
}

void hle_glFogf(unsigned pname, float param) { fog_param(pname, &param, 0); }

void hle_glFogfv(unsigned pname, void *params)
{
	float v[4] = { rdf(params, 0), 0, 0, 0 };
	if (pname == GL_FOG_COLOR)
		for (int i = 1; i < 4; i++)
			v[i] = rdf(params, i);
	fog_param(pname, v, 1);
}

/* ---- texture environment ---------------------------------------------------------- */

static int env_param_ok(uint32_t pname, uint32_t v)
{
	switch (pname) {
	case GL_TEXTURE_ENV_MODE:
		return v == GL_MODULATE || v == GL_DECAL || v == GL_BLEND || v == GL_ADD || v == GL_REPLACE || v == GL_COMBINE;
	case GL_COMBINE_RGB:
		if (v == GL_DOT3_RGB || v == GL_DOT3_RGBA)
			return 1;
		/* fall through */
	case GL_COMBINE_ALPHA:
		return v == GL_REPLACE || v == GL_MODULATE || v == GL_ADD || v == GL_ADD_SIGNED || v == GL_INTERPOLATE
		    || v == GL_SUBTRACT;
	case GL_SRC0_RGB: case GL_SRC1_RGB: case GL_SRC2_RGB: case GL_SRC0_ALPHA: case GL_SRC1_ALPHA: case GL_SRC2_ALPHA:
		return v == GL_TEXTURE || v == GL_CONSTANT || v == GL_PRIMARY_COLOR || v == GL_PREVIOUS;
	case GL_OPERAND0_RGB: case GL_OPERAND1_RGB: case GL_OPERAND2_RGB:
		if (v == GL_SRC_COLOR || v == GL_ONE_MINUS_SRC_COLOR)
			return 1;
		/* fall through */
	case GL_OPERAND0_ALPHA: case GL_OPERAND1_ALPHA: case GL_OPERAND2_ALPHA:
		return v == GL_SRC_ALPHA || v == GL_ONE_MINUS_SRC_ALPHA;
	default:
		return -1;
	}
}

static void tex_env(uint32_t target, uint32_t pname, const float *p, int vector)
{
	int u = G.active;
	if (target == GL_TEXTURE_FILTER_CONTROL) {
		if (pname != GL_TEXTURE_LOD_BIAS) { set_error(GL_INVALID_ENUM); return; }
		G.unit[u].lod_bias = p[0];
		return;
	}
	if (target == POINT_SPRITE_OES) {
		if (pname != GL_COORD_REPLACE_OES) set_error(GL_INVALID_ENUM);
		return;
	}
	if (target != GL_TEXTURE_ENV) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	if (pname == GL_TEXTURE_ENV_COLOR) {
		if (!vector) { set_error(GL_INVALID_ENUM); return; }
		for (int i = 0; i < 4; i++)
			G.unit[u].env_color[i] = clamp01(p[i]);
		return;
	}
	if (pname == GL_RGB_SCALE || pname == GL_ALPHA_SCALE) {
		if (p[0] != 1.0f && p[0] != 2.0f && p[0] != 4.0f) { set_error(GL_INVALID_VALUE); return; }
		if (pname == GL_RGB_SCALE) G.unit[u].rgb_scale = p[0];
		else                       G.unit[u].alpha_scale = p[0];
		return;
	}
	uint32_t v = f2enum(p[0]);
	if (env_param_ok(pname, v) <= 0) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	if (pname == GL_TEXTURE_ENV_MODE)
		G.unit[u].env_mode = v;
}

void hle_glTexEnvf(unsigned target, unsigned pname, float param) { tex_env(target, pname, &param, 0); }

void hle_glTexEnvfv(unsigned target, unsigned pname, void *params)
{
	float v[4] = { rdf(params, 0), 0, 0, 0 };
	if (pname == GL_TEXTURE_ENV_COLOR)
		for (int i = 1; i < 4; i++)
			v[i] = rdf(params, i);
	tex_env(target, pname, v, 1);
}

void hle_glTexEnvi(unsigned target, unsigned pname, int param)
{
	float v = (float)param;
	tex_env(target, pname, &v, 0);
}

/* ---- clear and viewport -------------------------------------------------------- */

static void clear_target(const target *t, int color, int depth)
{
	int r[4] = { 0, 0, scale_coord(t->w, t->scale), scale_coord(t->h, t->scale) };
	int scissored = 0;
	if (G.scissor) {
		int b[4];
		scale_rect(G.scissor_box, t->scale, b);
		if (!clip_rect(r, b))
			return;
		if (r[0] != 0 || r[1] != 0 || r[2] != scale_coord(t->w, t->scale) || r[3] != scale_coord(t->h, t->scale))
			scissored = 1;
	}
	host_fb(t->host);
	if (scissored) {
		glEnable(GL_SCISSOR_TEST);
		glScissor(r[0], r[1], r[2], r[3]);
	} else {
		glDisable(GL_SCISSOR_TEST);
	}
	if (color)
		glColorMask(G.cmask[0], G.cmask[1], G.cmask[2], t->hold ? GL_TRUE : G.cmask[3]);
	else
		glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
	H.mask = -1;
	glClearColor(G.clear[0], G.clear[1], G.clear[2], t->hold ? 1.0f : G.clear[3]);
	glClearDepthf(G.clear_depth);
	GLbitfield mask = 0;
	if (color) mask |= GL_COLOR_BUFFER_BIT;
	if (depth) mask |= GL_DEPTH_BUFFER_BIT;
	glClear(mask);
	if (scissored)
		glDisable(GL_SCISSOR_TEST);
	H.sc_on = -1;
}

void hle_glClearColor(float r, float g, float b, float a)
{
	G.clear[0] = clamp01(r);
	G.clear[1] = clamp01(g);
	G.clear[2] = clamp01(b);
	G.clear[3] = clamp01(a);
}

void hle_glClearDepthf(float d) { G.clear_depth = clamp01(d); }

void hle_glClear(unsigned mask)
{
	if (mask & ~(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	target t;
	if (!target_get(&t)) {
		set_error(GL_INVALID_FRAMEBUFFER_OPERATION);
		return;
	}
	int color = (mask & GL_COLOR_BUFFER_BIT) && (G.cmask[0] || G.cmask[1] || G.cmask[2] || G.cmask[3] || t.hold);
	int depth = (mask & GL_DEPTH_BUFFER_BIT) && G.depth_mask && t.depth;
	if (color || depth)
		clear_target(&t, color, depth);
}

void hle_glViewport(int x, int y, int w, int h)
{
	if (w < 0 || h < 0) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	G.vp[0] = x;
	G.vp[1] = y;
	G.vp[2] = w < MAX_VP ? w : MAX_VP;
	G.vp[3] = h < MAX_VP ? h : MAX_VP;
	G.vp_set = 1;
}

/* ---- queries ------------------------------------------------------------------ */

unsigned hle_glGetError(void)
{
	uint32_t e = G.err;
	G.err = 0;
	return e;
}

static const uint32_t COMPRESSED[] = {
	0x8B90, 0x8B91, 0x8B92, 0x8B93, 0x8B94, 0x8B95, 0x8B96, 0x8B97, 0x8B98, 0x8B99,
};
#define N_COMPRESSED ((int)(sizeof(COMPRESSED) / sizeof(COMPRESSED[0])))

static void target_bits(int b[4], int *depth)
{
	*depth = 0;
	if (G.fb == 0) {
		format_bits(G.drawable.rb ? G.drawable.fmt : GL_RGB565, b);
		return;
	}
	fbo_info *f = fbo_get(G.fb);
	const attachment *c = f ? &f->color : NULL;
	if (!c || c->kind == ATT_NONE) {
		format_bits(0, b);
	} else if (c->kind == ATT_RB) {
		rbo_info *r = rbo_get(c->name);
		format_bits(r && r->storage ? r->fmt : 0, b);
	} else {
		tex_info *t = tex_get(c->name);
		format_bits(t ? target_format(t) : 0, b);
	}
	if (fbo_has_depth(f)) {
		rbo_info *r = rbo_get(f->depth.name);
		*depth = r->fmt == GL_DEPTH_COMPONENT16 ? 16 : 24;
	}
}

static int array_query(int kind, int what, int32_t *v)
{
	client_array *a = &G.arr[kind];
	v[0] = what == 0 ? a->size : what == 1 ? (int32_t)a->type : what == 2 ? a->stride : (int32_t)a->buf;
	return 1;
}

static int query_int(uint32_t p, int32_t *v)
{
	switch (p) {
	case 0x0be0: v[0] = (int32_t)G.blend_dst; return 1;
	case 0x0be1: v[0] = (int32_t)G.blend_src; return 1;
	case 0x0d33: case 0x84e8: v[0] = MAX_TEX; return 1;
	case 0x0ba2: memcpy(v, G.vp, 4 * sizeof(int32_t)); return 4;
	case 0x0c10: memcpy(v, G.scissor_box, 4 * sizeof(int32_t)); return 4;
	case 0x0d3a: v[0] = v[1] = MAX_VP; return 2;
	case 0x8ca6: v[0] = (int32_t)G.fb; return 1;
	case 0x8ca7: v[0] = (int32_t)G.rb; return 1;
	case 0x8894: v[0] = (int32_t)G.array_buffer; return 1;
	case 0x8895: v[0] = (int32_t)G.element_buffer; return 1;
	case 0x8069: v[0] = (int32_t)G.unit[G.active].tex; return 1;
	case 0x0ba0: v[0] = (int32_t)G.mode; return 1;
	case 0x0ba3: v[0] = G.mv.d + 1; return 1;
	case 0x0ba4: v[0] = G.proj.d + 1; return 1;
	case 0x0ba5: v[0] = G.tex[G.active].d + 1; return 1;
	case 0x0d36: v[0] = MV_DEPTH; return 1;
	case 0x0d38: v[0] = PROJ_DEPTH; return 1;
	case 0x0d39: v[0] = TEX_DEPTH; return 1;
	case 0x84e2: v[0] = MAX_UNITS; return 1;
	case 0x84e0: v[0] = GL_TEXTURE0 + G.active; return 1;
	case 0x84e1: v[0] = GL_TEXTURE0 + G.client_active; return 1;
	case MAX_PALETTE_MATRICES_OES: v[0] = MAX_PALETTE; return 1;
	case MAX_VERTEX_UNITS_OES: v[0] = MAX_VERTEX_UNITS; return 1;
	case CURRENT_PALETTE_MATRIX_OES: v[0] = G.cur_pal; return 1;
	case 0x0d52: case 0x0d53: case 0x0d54: case 0x0d55: case 0x0d56: {
		int b[4], d;
		target_bits(b, &d);
		v[0] = p == 0x0d56 ? d : b[p - 0x0d52];
		return 1;
	}
	case 0x0d57: v[0] = 0; return 1;
	case 0x0d50: v[0] = 4; return 1;
	case 0x0d31: v[0] = MAX_LIGHTS; return 1;
	case 0x0d32: v[0] = 6; return 1;
	case 0x0cf5: v[0] = G.unpack_align; return 1;
	case 0x0d05: v[0] = G.pack_align; return 1;
	case 0x0c22:
		for (int i = 0; i < 4; i++)
			v[i] = (int32_t)floor((4294967295.0 * G.clear[i] - 1.0) / 2.0 + 0.5);
		return 4;
	case 0x0c23: for (int i = 0; i < 4; i++) v[i] = G.cmask[i]; return 4;
	case 0x0b72: v[0] = G.depth_mask; return 1;
	case 0x0b74: v[0] = (int32_t)G.depth_func; return 1;
	case 0x0bc1: v[0] = (int32_t)G.alpha_func; return 1;
	case 0x0b45: v[0] = (int32_t)G.cull_mode; return 1;
	case 0x0b46: v[0] = (int32_t)G.front_face; return 1;
	case 0x0b54: v[0] = (int32_t)G.shade_model; return 1;
	case 0x0c50: v[0] = (int32_t)G.hint[0]; return 1;
	case 0x0c51: v[0] = (int32_t)G.hint[1]; return 1;
	case 0x0c52: v[0] = (int32_t)G.hint[2]; return 1;
	case 0x0c54: v[0] = (int32_t)G.hint[3]; return 1;
	case 0x8192: v[0] = (int32_t)G.hint[4]; return 1;
	case 0x8b9a: v[0] = GL_UNSIGNED_BYTE; return 1;
	case 0x8b9b: v[0] = GL_RGBA; return 1;
	case 0x86a2: v[0] = N_COMPRESSED; return 1;
	case 0x86a3:
		for (int i = 0; i < N_COMPRESSED; i++)
			v[i] = (int32_t)COMPRESSED[i];
		return N_COMPRESSED;
	case 0x807a: return array_query(A_VERTEX, 0, v);
	case 0x807b: return array_query(A_VERTEX, 1, v);
	case 0x807c: return array_query(A_VERTEX, 2, v);
	case 0x8896: return array_query(A_VERTEX, 3, v);
	case 0x807e: return array_query(A_NORMAL, 1, v);
	case 0x807f: return array_query(A_NORMAL, 2, v);
	case 0x8897: return array_query(A_NORMAL, 3, v);
	case 0x8081: return array_query(A_COLOR, 0, v);
	case 0x8082: return array_query(A_COLOR, 1, v);
	case 0x8083: return array_query(A_COLOR, 2, v);
	case 0x8898: return array_query(A_COLOR, 3, v);
	case 0x8088: return array_query(A_TEX0 + G.client_active, 0, v);
	case 0x8089: return array_query(A_TEX0 + G.client_active, 1, v);
	case 0x808a: return array_query(A_TEX0 + G.client_active, 2, v);
	case 0x889a: return array_query(A_TEX0 + G.client_active, 3, v);
	case 0x86ab: return array_query(A_WEIGHT, 0, v);
	case 0x86a9: return array_query(A_WEIGHT, 1, v);
	case 0x86aa: return array_query(A_WEIGHT, 2, v);
	case 0x889e: return array_query(A_WEIGHT, 3, v);
	case 0x8846: return array_query(A_MATRIX, 0, v);
	case 0x8847: return array_query(A_MATRIX, 1, v);
	case 0x8848: return array_query(A_MATRIX, 2, v);
	case 0x8b9e: return array_query(A_MATRIX, 3, v);
	case GL_BLEND: v[0] = G.blend; return 1;
	case GL_CULL_FACE: v[0] = G.cull; return 1;
	case GL_DEPTH_TEST: v[0] = G.depth_test; return 1;
	case GL_ALPHA_TEST: v[0] = G.alpha_test; return 1;
	case GL_LIGHTING: v[0] = G.lighting; return 1;
	case GL_FOG: v[0] = G.fog; return 1;
	case GL_COLOR_MATERIAL: v[0] = G.color_material; return 1;
	case GL_NORMALIZE: v[0] = G.normalize; return 1;
	case GL_RESCALE_NORMAL: v[0] = G.rescale; return 1;
	case GL_POLYGON_OFFSET_FILL: v[0] = G.poly_fill; return 1;
	case GL_SCISSOR_TEST: v[0] = G.scissor; return 1;
	case MATRIX_PALETTE_OES: v[0] = G.palette; return 1;
	case GL_TEXTURE_2D: v[0] = G.unit[G.active].on; return 1;
	default:
		if (p >= GL_LIGHT0 && p < GL_LIGHT0 + MAX_LIGHTS) {
			v[0] = G.light_on[p - GL_LIGHT0];
			return 1;
		}
		if (array_kind(p) >= 0) {
			v[0] = G.arr[array_kind(p)].on;
			return 1;
		}
		for (int i = 0; i < N_TRACKED; i++)
			if (TRACKED_CAPS[i] == p) {
				v[0] = G.caps[i];
				return 1;
			}
		return -1;
	}
}

void hle_glGetIntegerv(unsigned pname, void *ptr)
{
	int32_t v[16];
	int n = query_int(pname, v);
	if (n < 0) {
		set_error(GL_INVALID_ENUM);
		warn_once(WKEY(W_GETINT, pname), "glGetIntegerv(0x%x) not supported", pname);
		return;
	}
	for (int i = 0; i < n; i++)
		wr32((char *)ptr + 4 * i, (uint32_t)v[i]);
}

void hle_glGetBooleanv(unsigned pname, void *ptr)
{
	int32_t v[16];
	int n = query_int(pname, v);
	if (n < 0) {
		set_error(GL_INVALID_ENUM);
		warn_once(WKEY(W_GETINT, pname), "glGetBooleanv(0x%x) not supported", pname);
		return;
	}
	for (int i = 0; i < n; i++)
		((uint8_t *)ptr)[i] = v[i] != 0;
}

void hle_glGetFloatv(unsigned pname, void *ptr)
{
	const float *m = NULL;
	switch (pname) {
	case 0x0ba6: m = G.mv.m[G.mv.d]; break;
	case 0x0ba7: m = G.proj.m[G.proj.d]; break;
	case 0x0ba8: m = G.tex[G.active].m[G.tex[G.active].d]; break;
	case 0x0b00: memcpy(ptr, G.color, 4 * sizeof(float)); return;
	default: break;
	}
	if (m) {
		memcpy(ptr, m, 16 * sizeof(float));
		return;
	}
	int32_t v[16];
	int n = query_int(pname, v);
	if (n < 0) {
		set_error(GL_INVALID_ENUM);
		warn_once(WKEY(W_GETINT, pname), "glGetFloatv(0x%x) not supported", pname);
		return;
	}
	for (int i = 0; i < n; i++)
		((float *)ptr)[i] = (float)v[i];
}

unsigned char hle_glIsEnabled(unsigned cap)
{
	int32_t v[16];
	return query_int(cap, v) > 0 && v[0] != 0;
}

const char *hle_glGetString(unsigned name)
{
	switch (name) {
	case 0x1f00: return "Imagination Technologies";
	case 0x1f01: return "PowerVR SGX 535";
	case 0x1f02: return "OpenGL ES-CM 1.1 IMGSGX535-63.24";
	case 0x1f03:
		return "GL_OES_blend_equation_separate GL_OES_blend_func_separate GL_OES_blend_subtract "
		       "GL_OES_compressed_paletted_texture GL_OES_depth24 GL_OES_draw_texture GL_OES_framebuffer_object "
		       "GL_OES_mapbuffer GL_OES_matrix_palette GL_OES_point_size_array GL_OES_point_sprite "
		       "GL_OES_read_format GL_OES_rgb8_rgba8 GL_OES_texture_mirrored_repeat GL_EXT_texture_filter_anisotropic "
		       "GL_EXT_texture_lod_bias GL_IMG_read_format "
		       "GL_IMG_texture_format_BGRA8888 GL_APPLE_framebuffer_multisample GL_APPLE_texture_2D_limited_npot";
	default:
		set_error(GL_INVALID_ENUM);
		return NULL;
	}
}

/* ---- textures ----------------------------------------------------------------- */

void hle_glGenTextures(int n, void *ptr)
{
	if (n < 0) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	for (int i = 0; i < n; i++) {
		GLuint name = 0;
		glGenTextures(1, &name);
		if (!name || !tex_make(name, 1))
			warn_once(WKEY(W_NAME, 2), "out of texture names");
		wr32((char *)ptr + 4 * i, name);
	}
}

void hle_glActiveTexture(unsigned unit)
{
	int i = (int)(unit - GL_TEXTURE0);
	if (i < 0 || i >= MAX_UNITS) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	G.active = i;
}

void hle_glBindTexture(unsigned target, unsigned name)
{
	if (target != GL_TEXTURE_2D) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	if (!tex_get(name) && !tex_make(name, 0)) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	G.unit[G.active].tex = name;
}

void hle_glDeleteTextures(int n, void *ptr)
{
	if (n < 0) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	for (int i = 0; i < n; i++) {
		uint32_t name = rd32((char *)ptr + 4 * i);
		tex_info *t = tex_get(name);
		if (!name || !t)
			continue;
		for (int u = 0; u < MAX_UNITS; u++)
			if (G.unit[u].tex == name)
				G.unit[u].tex = 0;
		fbo_info *f = fbo_get(G.fb);
		if (f && f->color.kind == ATT_TEX && f->color.name == name)
			f->color.kind = ATT_NONE;
		GLuint host = name;
		glDeleteTextures(1, &host);
		for (int u = 0; u < MAX_UNITS; u++)
			if (H.bound[u] == name)
				H.bound[u] = UNKNOWN;
		t->made = 0;
	}
}

static tex_info *unit_tex(void)
{
	uint32_t name = G.unit[G.active].tex;
	tex_info *t = tex_get(name);
	return t ? t : tex_make(name, 0);
}

static void tex_param(uint32_t target, uint32_t pname, int param)
{
	if (target != GL_TEXTURE_2D) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	tex_info *t = unit_tex();
	if (!t)
		return;
	uint32_t p = (uint32_t)param, *field;
	switch (pname) {
	case GL_TEXTURE_MIN_FILTER:
		if (p != GL_NEAREST && p != GL_LINEAR && (p < GL_NEAREST_MIPMAP_NEAREST || p > GL_LINEAR_MIPMAP_LINEAR))
			goto bad;
		field = &t->min_f;
		break;
	case GL_TEXTURE_MAG_FILTER:
		if (p != GL_NEAREST && p != GL_LINEAR)
			goto bad;
		field = &t->mag_f;
		break;
	case GL_TEXTURE_WRAP_S: case GL_TEXTURE_WRAP_T:
		if (p != GL_REPEAT && p != GL_CLAMP_TO_EDGE && p != GL_MIRRORED_REPEAT)
			goto bad;
		field = pname == GL_TEXTURE_WRAP_S ? &t->wrap_s : &t->wrap_t;
		break;
	case GL_GENERATE_MIPMAP:
		t->gen_mip = param != 0;
		return;
	default:
		goto bad;
	}
	if (*field == p)
		return;
	*field = p;
	host_select(G.unit[G.active].tex);
	apply_params(t);
	return;
bad:
	set_error(GL_INVALID_ENUM);
}

void hle_glTexParameteri(unsigned target, unsigned pname, int param) { tex_param(target, pname, param); }
void hle_glTexParameterx(unsigned target, unsigned pname, int param) { tex_param(target, pname, param); }
void hle_glTexParameterf(unsigned target, unsigned pname, float param)
{
	tex_param(target, pname, pname == GL_GENERATE_MIPMAP ? param != 0.0f : (int)f2enum(param));
}

static const void *unpack_rows(const void *pixels, int w, int h, int bpp, void **tmp)
{
	*tmp = NULL;
	int row = w * bpp, stride = (row + G.unpack_align - 1) & ~(G.unpack_align - 1);
	if (!pixels || stride == row || h <= 1)
		return pixels;
	uint8_t *p = malloc((size_t)row * h);
	if (!p) {
		warn_once(WKEY(W_UPLOAD, 2), "no memory to repack %dx%d texture", w, h);
		return pixels;
	}
	for (int y = 0; y < h; y++)
		memcpy(p + (size_t)y * row, (const uint8_t *)pixels + (size_t)y * stride, row);
	*tmp = p;
	return p;
}

static uint8_t *expand_la_to_rgba(const uint8_t *src, int w, int h)
{
	uint8_t *out = malloc((size_t)w * h * 4u);
	if (!out)
		return NULL;
	int row = w * 2, stride = (row + G.unpack_align - 1) & ~(G.unpack_align - 1);
	for (int y = 0; y < h; y++) {
		const uint8_t *s = src + (size_t)y * stride;
		uint8_t *d = out + (size_t)y * w * 4u;
		for (int x = 0; x < w; x++) {
			uint8_t l = s[x * 2 + 0], a = s[x * 2 + 1];
			d[x * 4 + 0] = l;
			d[x * 4 + 1] = l;
			d[x * 4 + 2] = l;
			d[x * 4 + 3] = a;
		}
	}
	return out;
}

void hle_glTexImage2D(unsigned target, int level, int ifmt, int w, int h, int border, unsigned fmt, unsigned type,
                      void *pixels)
{
	int bpp = texel_bytes(fmt, type);
	if (target != GL_TEXTURE_2D || !format_ok(fmt) || !type_ok(type)) {
		set_error(GL_INVALID_ENUM);
		warn_once(WKEY(W_TEXFMT, (fmt & 0xfff) << 12 | (type & 0xfff)),
		          "glTexImage2D format 0x%x type 0x%x not supported", fmt, type);
		return;
	}
	if ((unsigned)ifmt != fmt || !bpp) {
		set_error(GL_INVALID_OPERATION);
		return;
	}
	if (level < 0 || level > 12 || w < 0 || h < 0 || w > MAX_TEX || h > MAX_TEX || border != 0) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	tex_info *t = unit_tex();
	if (!t)
		return;
	if (level > 0) {
		t->levels |= (uint8_t)(1u << (level < 8 ? level : 7));
		return;
	}
	t->w = w;
	t->h = h;
	t->base = fmt;
	t->type = type;
	t->levels = 1;
	t->gen = ++tex_gen;
	t->rgb_rgba = 0;
	t->la_rgba = 0;
	t->compressed = 0;
	if (!w || !h)
		return;
	void *tmp = NULL;
	const void *src;
	uint32_t hfmt = fmt, htype = type;
	if (fmt == GL_RGB && type == GL_UNSIGNED_BYTE && !pixels) {
		uint32_t *p = malloc((size_t)w * h * 4u);
		if (p)
			for (size_t i = 0, n = (size_t)w * h; i < n; i++)
				p[i] = 0xff000000u;
		src = tmp = p;
		hfmt = GL_RGBA;
		t->rgb_rgba = 1;
	} else if (fmt == GL_LUMINANCE_ALPHA && type == GL_UNSIGNED_BYTE) {
		if (pixels) {
			tmp = expand_la_to_rgba((const uint8_t *)pixels, w, h);
			src = tmp;
		} else {
			src = NULL;
		}
		hfmt = GL_RGBA;
		htype = GL_UNSIGNED_BYTE;
		t->la_rgba = 1;
	} else {
		src = unpack_rows(pixels, w, h, bpp, &tmp);
	}
	host_select(G.unit[G.active].tex);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glTexImage2D(GL_TEXTURE_2D, 0, (GLint)hfmt, w, h, 0, hfmt, htype, src);
	free(tmp);
	apply_params(t);
}

void hle_glTexSubImage2D(unsigned target, int level, int x, int y, int w, int h, unsigned fmt, unsigned type,
                         void *pixels)
{
	int bpp = texel_bytes(fmt, type);
	if (target != GL_TEXTURE_2D || !format_ok(fmt) || !type_ok(type)) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	if (!bpp) {
		set_error(GL_INVALID_OPERATION);
		return;
	}
	if (level < 0 || level > 12 || x < 0 || y < 0 || w < 0 || h < 0) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	tex_info *t = unit_tex();
	if (!t || !(t->levels & (1u << (level < 8 ? level : 7)))) {
		set_error(GL_INVALID_OPERATION);
		return;
	}
	if (level > 0)
		return;
	if (t->compressed || fmt != t->base) {
		set_error(GL_INVALID_OPERATION);
		return;
	}
	if (x + w > t->w || y + h > t->h) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	if (!w || !h || !pixels)
		return;
	void *tmp = NULL;
	const void *src;
	uint32_t hfmt = fmt, htype = type;
	if (t->la_rgba) {
		tmp = expand_la_to_rgba((const uint8_t *)pixels, w, h);
		src = tmp;
		hfmt = GL_RGBA;
		htype = GL_UNSIGNED_BYTE;
	} else {
		src = unpack_rows(pixels, w, h, bpp, &tmp);
	}
	host_select(G.unit[G.active].tex);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, hfmt, htype, src);
	free(tmp);
}

static int palette_info(uint32_t fmt, int *bits, int *entry)
{
	static const uint8_t ENTRY[10] = { 3, 4, 2, 2, 2, 3, 4, 2, 2, 2 };
	if (fmt < 0x8B90 || fmt > 0x8B99)
		return 0;
	*bits = fmt < 0x8B95 ? 4 : 8;
	*entry = ENTRY[fmt - 0x8B90];
	return 1;
}

static void decode_palette_entry(uint32_t fmt, const uint8_t *p, uint8_t out[4])
{
	int sub = (int)((fmt - 0x8B90) % 5);
	switch (sub) {
	case 0: /* RGB8 */
		out[0] = p[0]; out[1] = p[1]; out[2] = p[2]; out[3] = 255;
		break;
	case 1: /* RGBA8 */
		out[0] = p[0]; out[1] = p[1]; out[2] = p[2]; out[3] = p[3];
		break;
	case 2: { /* R5G6B5 */
		uint16_t v = (uint16_t)(p[0] | (p[1] << 8));
		out[0] = (uint8_t)(((v >> 11) & 31) * 255 / 31);
		out[1] = (uint8_t)(((v >> 5) & 63) * 255 / 63);
		out[2] = (uint8_t)((v & 31) * 255 / 31);
		out[3] = 255;
		break;
	}
	case 3: { /* RGBA4 */
		uint16_t v = (uint16_t)(p[0] | (p[1] << 8));
		out[0] = (uint8_t)(((v >> 12) & 15) * 17);
		out[1] = (uint8_t)(((v >> 8) & 15) * 17);
		out[2] = (uint8_t)(((v >> 4) & 15) * 17);
		out[3] = (uint8_t)((v & 15) * 17);
		break;
	}
	default: { /* RGB5A1 */
		uint16_t v = (uint16_t)(p[0] | (p[1] << 8));
		out[0] = (uint8_t)(((v >> 11) & 31) * 255 / 31);
		out[1] = (uint8_t)(((v >> 6) & 31) * 255 / 31);
		out[2] = (uint8_t)(((v >> 1) & 31) * 255 / 31);
		out[3] = (v & 1) ? 255 : 0;
		break;
	}
	}
}

void hle_glCompressedTexImage2D(unsigned target, int level, unsigned ifmt, int w, int h, int border, int size, void *data)
{
	int bits = 0, entry = 0;
	if (target != GL_TEXTURE_2D || !palette_info(ifmt, &bits, &entry)) {
		set_error(GL_INVALID_ENUM);
		warn_once(WKEY(W_TEXFMT, ifmt & 0xffffff), "glCompressedTexImage2D format 0x%x not supported", ifmt);
		return;
	}
	if (w < 0 || h < 0 || w > MAX_TEX || h > MAX_TEX || border != 0 || size < 0 || level > 0 || level < -12) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	int nentries = 1 << bits;
	long pal_bytes = (long)nentries * entry;
	long need = pal_bytes;
	for (int l = 0; l <= -level; l++) {
		int lw = w >> l > 0 ? w >> l : 1, lh = h >> l > 0 ? h >> l : 1;
		need += ((long)lw * lh * bits + 7) / 8;
	}
	if (size < need) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	tex_info *t = unit_tex();
	if (!t)
		return;
	t->w = w;
	t->h = h;
	t->base = GL_RGBA;
	t->type = GL_UNSIGNED_BYTE;
	t->levels = 1;
	t->gen = ++tex_gen;
	t->rgb_rgba = 0;
	t->la_rgba = 0;
	t->compressed = 1;
	if (!w || !h || !data)
		return;

	uint8_t pal[256][4];
	const uint8_t *src = (const uint8_t *)data;
	for (int i = 0; i < nentries; i++)
		decode_palette_entry(ifmt, src + i * entry, pal[i]);

	const uint8_t *idx = src + pal_bytes;
	uint8_t *rgba = malloc((size_t)w * h * 4u);
	if (!rgba) {
		set_error(GL_OUT_OF_MEMORY);
		return;
	}
	size_t npx = (size_t)w * h;
	if (bits == 8) {
		for (size_t i = 0; i < npx; i++)
			memcpy(rgba + i * 4u, pal[idx[i]], 4);
	} else {
		for (size_t i = 0; i < npx; i++) {
			uint8_t b = idx[i >> 1];
			uint8_t ci = (i & 1) ? (b & 15u) : (b >> 4);
			memcpy(rgba + i * 4u, pal[ci], 4);
		}
	}
	host_select(G.unit[G.active].tex);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
	free(rgba);
	apply_params(t);
}

/* ---- framebuffers and renderbuffers ------------------------------------------- */

static void gen_names(int n, void *ptr, int fb)
{
	if (n < 0) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	for (int i = 0; i < n; i++) {
		uint32_t name = free_name(fb ? 0 : 1);
		if (!(fb ? (void *)fbo_make(name) : (void *)rbo_make(name))) {
			warn_once(WKEY(W_NAME, 3), "out of %s names", fb ? "framebuffer" : "renderbuffer");
			name = 0;
		}
		wr32((char *)ptr + 4 * i, name);
	}
}

void hle_glGenFramebuffers(int n, void *ptr) { gen_names(n, ptr, 1); }
void hle_glGenRenderbuffers(int n, void *ptr) { gen_names(n, ptr, 0); }

void hle_glBindFramebuffer(unsigned target, unsigned name)
{
	if (target != GL_FRAMEBUFFER) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	if (name && !fbo_get(name) && !fbo_make(name)) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	G.fb = name;
}

void hle_glBindRenderbuffer(unsigned target, unsigned name)
{
	if (target != GL_RENDERBUFFER) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	if (name && !rbo_get(name) && !rbo_make(name)) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	G.rb = name;
}

void hle_glDeleteFramebuffers(int n, void *ptr)
{
	if (n < 0) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	for (int i = 0; i < n; i++) {
		uint32_t name = rd32((char *)ptr + 4 * i);
		fbo_info *f = fbo_get(name);
		if (!f)
			continue;
		if (G.fb == name)
			G.fb = 0;
		if (f->host) {
			GLuint host = f->host;
			glDeleteFramebuffers(1, &host);
			if (H.fb == f->host)
				H.fb = UNKNOWN;
		}
		if (f->host_rbo) {
			GLuint rbo = f->host_rbo;
			glDeleteRenderbuffers(1, &rbo);
		}
		memset(f, 0, sizeof(*f));
	}
}

void hle_glDeleteRenderbuffers(int n, void *ptr)
{
	if (n < 0) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	for (int i = 0; i < n; i++) {
		uint32_t name = rd32((char *)ptr + 4 * i);
		rbo_info *r = rbo_get(name);
		if (!r)
			continue;
		if (G.rb == name)
			G.rb = 0;
		fbo_info *f = fbo_get(G.fb);
		if (f) {
			attachment *att[3] = { &f->color, &f->depth, &f->stencil };
			for (int k = 0; k < 3; k++)
				if (att[k]->kind == ATT_RB && att[k]->name == name)
					att[k]->kind = ATT_NONE;
		}
		if (G.drawable.rb == name)
			G.drawable.rb = 0;
		r->made = 0;
	}
}

void hle_glRenderbufferStorage(unsigned target, unsigned ifmt, int w, int h)
{
	if (target != GL_RENDERBUFFER) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	switch (ifmt) {
	case GL_RGBA4: case GL_RGB5_A1: case GL_RGB565: case GL_RGBA8: case GL_RGB8:
	case GL_DEPTH_COMPONENT16: case 0x81A6: case 0x8D48: case GL_DEPTH24_STENCIL8:
		break;
	default:
		set_error(GL_INVALID_ENUM);
		return;
	}
	if (w < 0 || h < 0 || w > MAX_TEX || h > MAX_TEX) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	rbo_info *r = rbo_get(G.rb);
	if (!r) {
		set_error(GL_INVALID_OPERATION);
		return;
	}
	r->w = w;
	r->h = h;
	r->fmt = ifmt;
	r->storage = 1;
	if (G.drawable.rb == G.rb)
		G.drawable.rb = 0;
}

static fbo_info *attach_target(uint32_t target, uint32_t attachment_)
{
	if (target != GL_FRAMEBUFFER || (attachment_ != GL_COLOR_ATTACHMENT0 && attachment_ != GL_DEPTH_ATTACHMENT
	    && attachment_ != GL_STENCIL_ATTACHMENT)) {
		set_error(GL_INVALID_ENUM);
		return NULL;
	}
	fbo_info *f = fbo_get(G.fb);
	if (!f)
		set_error(GL_INVALID_OPERATION);
	return f;
}

static void set_attachment(fbo_info *f, uint32_t which, int kind, uint32_t name)
{
	attachment *a = which == GL_COLOR_ATTACHMENT0 ? &f->color : which == GL_DEPTH_ATTACHMENT ? &f->depth : &f->stencil;
	a->kind = name ? kind : ATT_NONE;
	a->name = name;
}

void hle_glFramebufferRenderbuffer(unsigned target, unsigned attachment_, unsigned rbtarget, unsigned rb)
{
	fbo_info *f = attach_target(target, attachment_);
	if (!f)
		return;
	if (rbtarget != GL_RENDERBUFFER) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	if (rb && !rbo_get(rb)) {
		set_error(GL_INVALID_OPERATION);
		return;
	}
	set_attachment(f, attachment_, ATT_RB, rb);
}

void hle_glFramebufferTexture2D(unsigned target, unsigned attachment_, unsigned textarget, unsigned tex, int level)
{
	fbo_info *f = attach_target(target, attachment_);
	if (!f)
		return;
	if (tex && textarget != GL_TEXTURE_2D) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	if (tex && !tex_get(tex)) {
		set_error(GL_INVALID_OPERATION);
		return;
	}
	if (level != 0) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	set_attachment(f, attachment_, ATT_TEX, tex);
}

static int attachment_size(const attachment *a, int color, int *w, int *h)
{
	if (a->kind == ATT_TEX) {
		tex_info *t = tex_get(a->name);
		if (!color || !tex_complete(t) || !target_format(t))
			return 0;
		*w = t->w;
		*h = t->h;
		return 1;
	}
	if (color && G.drawable.rb && a->name == G.drawable.rb) {
		*w = G.drawable.w;
		*h = G.drawable.h;
		return 1;
	}
	rbo_info *r = rbo_get(a->name);
	if (!r || !r->storage)
		return 0;
	int is_depth = depth_format(r->fmt) || stencil_format(r->fmt);
	if (color == is_depth)
		return 0;
	*w = r->w;
	*h = r->h;
	return 1;
}

unsigned hle_glCheckFramebufferStatus(unsigned target)
{
	if (target != GL_FRAMEBUFFER) {
		set_error(GL_INVALID_ENUM);
		return 0;
	}
	if (G.fb == 0)
		return GL_FRAMEBUFFER_COMPLETE;
	fbo_info *f = fbo_get(G.fb);
	if (!f || f->color.kind == ATT_NONE)
		return GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT;
	int w, h, dw, dh;
	if (!attachment_size(&f->color, 1, &w, &h))
		return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT;
	const attachment *other[2] = { &f->depth, &f->stencil };
	for (int k = 0; k < 2; k++) {
		if (other[k]->kind == ATT_NONE)
			continue;
		if (!attachment_size(other[k], 0, &dw, &dh))
			return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT;
		if (dw != w || dh != h)
			return GL_FRAMEBUFFER_INCOMPLETE_DIMENSIONS;
	}
	return GL_FRAMEBUFFER_COMPLETE;
}

void hle_glGetRenderbufferParameteriv(unsigned target, unsigned pname, void *ptr)
{
	if (target != GL_RENDERBUFFER) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	rbo_info *r = rbo_get(G.rb);
	if (!r) {
		set_error(GL_INVALID_OPERATION);
		return;
	}
	int32_t v;
	if (pname == GL_RENDERBUFFER_WIDTH)
		v = r->w;
	else if (pname == GL_RENDERBUFFER_HEIGHT)
		v = r->h;
	else if (pname == GL_RENDERBUFFER_INTERNAL_FORMAT)
		v = (int32_t)r->fmt;
	else if (pname >= 0x8d50 && pname <= 0x8d53) {
		int b[4];
		format_bits(r->storage ? r->fmt : 0, b);
		v = b[pname - 0x8d50];
	} else if (pname == 0x8d54)
		v = !r->storage || !depth_format(r->fmt) ? 0 : r->fmt == GL_DEPTH_COMPONENT16 ? 16 : 24;
	else if (pname == 0x8d55)
		v = r->storage && stencil_format(r->fmt) ? 8 : 0;
	else {
		set_error(GL_INVALID_ENUM);
		return;
	}
	wr32(ptr, (uint32_t)v);
}

/* ---- drawing ------------------------------------------------------------------- */

static int whole_count(uint32_t mode, int n)
{
	switch (mode) {
	case GL_POINTS: return n;
	case GL_LINES: return n & ~1;
	case GL_LINE_LOOP: case GL_LINE_STRIP: return n >= 2 ? n : 0;
	case GL_TRIANGLES: return n - n % 3;
	default: return n >= 3 ? n : 0;
	}
}

static int bad_client_pointer(const client_array *a) { return !a->buf && a->ptr < 0x10000; }

static int arrays_sane(void)
{
	for (int k = 0; k < HOST_ARRAYS; k++) {
		client_array *a = &G.arr[k];
		int used = k == A_VERTEX || (k == A_NORMAL && G.lighting) || k == A_COLOR
		        || (k >= A_TEX0 && G.unit[k - A_TEX0].on);
		if (a->on && used && bad_client_pointer(a)) {
			warn_once(WKEY(W_ARRAY, 0xffff00 | k), "the %s array points at 0x%x without a buffer: draw skipped",
			          array_name(k), (unsigned)a->ptr);
			return 0;
		}
	}
	return 1;
}

static int resolve_array(int kind, int vmax, skin_array *out)
{
	client_array *a = &G.arr[kind];
	int stride = array_stride(a), elem = a->size * type_bytes(a->type);
	const uint8_t *p;
	if (a->buf) {
		buf_info *b = buf_get(a->buf);
		if (!b || !b->data || a->ptr + (uint64_t)vmax * stride + elem > b->size) {
			warn_once(WKEY(W_SKIN, kind), "skinning: the %s array reaches past its buffer", array_name(kind));
			return 0;
		}
		p = b->data + a->ptr;
	} else {
		if (bad_client_pointer(a)) {
			warn_once(WKEY(W_SKIN, 8 + kind), "skinning: the %s array points at 0x%x without a buffer",
			          array_name(kind), (unsigned)a->ptr);
			return 0;
		}
		p = (const uint8_t *)a->ptr;
	}
	out->p = p;
	out->size = a->size;
	out->stride = stride;
	out->type = a->type;
	return 1;
}

static float *skin_pos, *skin_nrm;
static uint16_t *skin_idx;
static int skin_cap_v, skin_cap_i;
static float pal_n[MAX_PALETTE][9];
static uint32_t pal_n_gen = UNKNOWN;

static int skin_reserve(int nv, int ni)
{
	if (nv > skin_cap_v) {
		float *p = realloc(skin_pos, (size_t)nv * 4 * sizeof(float));
		if (!p) return 0;
		skin_pos = p;
		float *n = realloc(skin_nrm, (size_t)nv * 3 * sizeof(float));
		if (!n) return 0;
		skin_nrm = n;
		skin_cap_v = nv;
	}
	if (ni > skin_cap_i) {
		uint16_t *i = realloc(skin_idx, (size_t)ni * sizeof(uint16_t));
		if (!i) return 0;
		skin_idx = i;
		skin_cap_i = ni;
	}
	return 1;
}

static uint32_t index_at(const uint8_t *idx, uint32_t type, int i)
{
	if (type == GL_UNSIGNED_BYTE)
		return idx[i];
	if (type == GL_UNSIGNED_SHORT) {
		uint16_t v;
		memcpy(&v, idx + 2 * i, 2);
		return v;
	}
	return rd32(idx + 4 * i);
}

static void draw_skinned(uint32_t mode, int n, uint32_t itype, const uint8_t *idx, int first)
{
	int vmin = first, vmax = first + n - 1;
	if (idx) {
		vmin = 0x7fffffff;
		vmax = 0;
		for (int i = 0; i < n; i++) {
			int v = (int)index_at(idx, itype, i);
			if (v < vmin) vmin = v;
			if (v > vmax) vmax = v;
		}
	}
	int nv = vmax - vmin + 1;
	if (nv <= 0 || nv > 65536) {
		warn_once(WKEY(W_SKIN, 16), "skinning: draw over %d vertices skipped", nv);
		return;
	}
	skin_array pos, nrm, wgt, mi;
	if (!resolve_array(A_VERTEX, vmax, &pos))
		return;
	int has_n = G.lighting && G.arr[A_NORMAL].on && resolve_array(A_NORMAL, vmax, &nrm);
	int has_w = G.arr[A_WEIGHT].on && resolve_array(A_WEIGHT, vmax, &wgt);
	int has_i = G.arr[A_MATRIX].on && resolve_array(A_MATRIX, vmax, &mi);
	if (!skin_reserve(nv, idx ? n : 0)) {
		warn_once(WKEY(W_SKIN, 17), "skinning: no memory for %d vertices", nv);
		return;
	}
	if (has_n && pal_n_gen != G.pal_gen) {
		for (int j = 0; j < MAX_PALETTE; j++)
			skin_normal_matrix(G.pal[j], pal_n[j]);
		pal_n_gen = G.pal_gen;
	}
	skin_vertices(&pos, has_n ? &nrm : NULL, has_w ? &wgt : NULL, has_i ? &mi : NULL, has_w ? wgt.size : 1,
	              (const float (*)[16])G.pal, (const float (*)[9])pal_n, MAX_PALETTE, vmin, nv, skin_pos,
	              has_n ? skin_nrm : NULL);

	if (!bind_shader_and_uniforms(G.arr[A_COLOR].on, G.arr[A_TEX0].on, G.arr[A_TEX1].on, has_n, 1))
		return;
	host_abuf(0);
	glVertexAttribPointer(LOC_POS, 4, GL_FLOAT, GL_FALSE, 16, skin_pos);
	if (has_n && (H.attr_mask & (1u << LOC_NRM)))
		glVertexAttribPointer(LOC_NRM, 3, GL_FLOAT, GL_FALSE, 12, skin_nrm);
	if (G.arr[A_COLOR].on && (H.attr_mask & (1u << LOC_COL)))
		bind_client_attrib(A_COLOR, LOC_COL, vmin, nv);
	if (G.arr[A_TEX0].on && (H.attr_mask & (1u << LOC_UV0)))
		bind_client_attrib(A_TEX0, LOC_UV0, vmin, nv);
	if (G.arr[A_TEX1].on && (H.attr_mask & (1u << LOC_UV1)))
		bind_client_attrib(A_TEX1, LOC_UV1, vmin, nv);

	if (idx) {
		for (int i = 0; i < n; i++)
			skin_idx[i] = (uint16_t)(index_at(idx, itype, i) - (uint32_t)vmin);
		host_ebuf(0);
		glDrawElements(mode, n, GL_UNSIGNED_SHORT, skin_idx);
	} else {
		glDrawArrays(mode, 0, n);
	}
}

/* ---- sprite strip batching ---------------------------------------------------- */

#define BATCH_VERTS   16384
#define BATCH_STRIDE  64
#define BATCH_INDICES MAX_DRAW_INDICES

typedef struct {
	int stride;
	struct { int8_t on, size; int16_t off; uint32_t type; } a[HOST_ARRAYS];
} batch_layout;

static struct {
	int on;
	batch_layout lay;
	int nverts, nidx;
	uint8_t *verts;
	uint16_t *idx;
	uint8_t *flush_on;
	uint32_t draws, flushes;
} B;

enum { FLUSH_ALWAYS = 1, FLUSH_ENABLE, FLUSH_DISABLE, FLUSH_COLOR4UB, FLUSH_COLOR4F, FLUSH_BIND, FLUSH_BLEND,
       FLUSH_TEXENV_I, FLUSH_TEXENV_F };

static void batch_flush(void)
{
	if (!B.nidx)
		return;
	int nidx = B.nidx;
	B.nidx = 0;
	B.nverts = 0;
	target t;
	if (!prepare(&t))
		return;
	if (!bind_shader_and_uniforms(B.lay.a[A_COLOR].on, B.lay.a[A_TEX0].on, B.lay.a[A_TEX1].on, B.lay.a[A_NORMAL].on, 0))
		return;
	host_abuf(0);
	static const GLuint LOC_OF[HOST_ARRAYS] = { LOC_POS, LOC_NRM, LOC_COL, LOC_UV0, LOC_UV1 };
	for (int k = 0; k < HOST_ARRAYS; k++) {
		if (!B.lay.a[k].on)
			continue;
		GLuint loc = LOC_OF[k];
		if (!(H.attr_mask & (1u << loc)))
			continue;
		const void *p = B.verts + B.lay.a[k].off;
		uint32_t type = B.lay.a[k].type;
		GLboolean norm = (k == A_COLOR && type == GL_UNSIGNED_BYTE) ||
		                 (k == A_NORMAL && (type == GL_BYTE || type == GL_SHORT));
		glVertexAttribPointer(loc, B.lay.a[k].size, type, norm, B.lay.stride, p);
	}
	host_ebuf(0);
	glDrawElements(GL_TRIANGLES, nidx, GL_UNSIGNED_SHORT, B.idx);
	B.flushes++;
}

static int batch_add(uint32_t mode, int first, int n)
{
	if (!B.on || (mode != GL_TRIANGLE_STRIP && mode != GL_TRIANGLES) || G.palette)
		return 0;
	batch_layout lay;
	memset(&lay, 0, sizeof(lay));
	uintptr_t base = UINTPTR_MAX;
	for (int k = 0; k < HOST_ARRAYS; k++) {
		const client_array *a = &G.arr[k];
		if (!a->on)
			continue;
		int stride = array_stride(a);
		if (a->buf || a->type == GL_FIXED || !host_type_ok(k, a->type) || (lay.stride && stride != lay.stride))
			return 0;
		lay.stride = stride;
		if (a->ptr < base)
			base = a->ptr;
	}
	if (!lay.stride || lay.stride > BATCH_STRIDE || (lay.stride & 3))
		return 0;
	for (int k = 0; k < HOST_ARRAYS; k++) {
		const client_array *a = &G.arr[k];
		if (!a->on)
			continue;
		uintptr_t off = a->ptr - base;
		if (off + (uintptr_t)(a->size * type_bytes(a->type)) > (uintptr_t)lay.stride)
			return 0;
		lay.a[k].on = 1;
		lay.a[k].size = (int8_t)a->size;
		lay.a[k].off = (int16_t)off;
		lay.a[k].type = a->type;
	}
	int nidx = mode == GL_TRIANGLES ? n : 3 * (n - 2);
	if (n > BATCH_VERTS || nidx > BATCH_INDICES)
		return 0;
	if (B.nidx && (memcmp(&lay, &B.lay, sizeof(lay)) || B.nverts + n > BATCH_VERTS || B.nidx + nidx > BATCH_INDICES))
		batch_flush();
	if (!B.nidx)
		B.lay = lay;
	memcpy(B.verts + (size_t)B.nverts * lay.stride, (const void *)(base + (uintptr_t)first * lay.stride),
	       (size_t)n * lay.stride);
	uint16_t *o = B.idx + B.nidx, v = (uint16_t)B.nverts;
	if (mode == GL_TRIANGLES) {
		for (int i = 0; i < n; i++)
			o[i] = (uint16_t)(v + i);
	} else {
		for (int i = 0; i < n - 2; i++, o += 3) {
			o[0] = (uint16_t)(v + i + (i & 1));
			o[1] = (uint16_t)(v + i + 1 - (i & 1));
			o[2] = (uint16_t)(v + i + 2);
		}
	}
	B.nverts += n;
	B.nidx += nidx;
	B.draws++;
	return 1;
}

static int cap_on(uint32_t cap)
{
	switch (cap) {
	case GL_BLEND: return G.blend;
	case GL_CULL_FACE: return G.cull;
	case GL_ALPHA_TEST: return G.alpha_test;
	case GL_LIGHTING: return G.lighting;
	case GL_FOG: return G.fog;
	case GL_COLOR_MATERIAL: return G.color_material;
	case GL_DEPTH_TEST: return G.depth_test;
	case GL_SCISSOR_TEST: return G.scissor;
	case GL_TEXTURE_2D: return G.unit[G.active].on;
	}
	return -1;
}

static int color_same(const float *c)
{
	return c[0] == G.color[0] && c[1] == G.color[1] && c[2] == G.color[2] && c[3] == G.color[3];
}

static int batch_unchanged(int kind, const uint32_t *w)
{
	switch (kind) {
	case FLUSH_ENABLE:
	case FLUSH_DISABLE:
		return cap_on(w[0]) == (kind == FLUSH_ENABLE);
	case FLUSH_COLOR4UB:
	case FLUSH_COLOR4F: {
		if (B.lay.a[A_COLOR].on)
			return 1;
		float c[4];
		for (int i = 0; i < 4; i++) {
			union { uint32_t u; float f; } v = { .u = w[i] };
			c[i] = kind == FLUSH_COLOR4UB ? (float)(w[i] & 0xff) / 255.0f : v.f;
		}
		return color_same(c);
	}
	case FLUSH_BIND:
		return w[0] == GL_TEXTURE_2D && w[1] == G.unit[G.active].tex;
	case FLUSH_BLEND:
		return w[0] == G.blend_src && w[1] == G.blend_dst;
	case FLUSH_TEXENV_I:
	case FLUSH_TEXENV_F: {
		union { uint32_t u; float f; } v = { .u = w[2] };
		const uint32_t mode = kind == FLUSH_TEXENV_I ? w[2] : (uint32_t)v.f;
		return w[0] == GL_TEXTURE_ENV && w[1] == GL_TEXTURE_ENV_MODE && mode == G.unit[G.active].env_mode;
	}
	}
	return 0;
}

static void batch_hook(int index, const uint32_t *w)
{
	const int kind = B.flush_on[index];
	if (!B.nidx || !kind)
		return;
	if (kind == FLUSH_ALWAYS || !batch_unchanged(kind, w))
		batch_flush();
}

static void batch_setup(void)
{
	static int checked;
	if (checked)
		return;
	checked = 1;
	if (import_call_hook)
		return;
	B.verts = malloc((size_t)BATCH_VERTS * BATCH_STRIDE);
	B.idx = malloc(BATCH_INDICES * sizeof(*B.idx));
	B.flush_on = calloc(import_count, 1);
	if (!B.verts || !B.idx || !B.flush_on)
		return;
	static const char *const KEEP[] = { "_glVertexPointer", "_glColorPointer", "_glTexCoordPointer", "_glDrawArrays",
		"_glEnableClientState", "_glDisableClientState", "_glClientActiveTexture", "_glGetError", "_glGetIntegerv",
		"_glGetFloatv", "_glGetBooleanv", "_glIsEnabled", "_glIsTexture", "_glGetString" };
	for (int i = 0; i < import_count; i++) {
		const char *name = import_table[i].name;
		int keep = strncmp(name, "_gl", 3) != 0;
		for (unsigned k = 0; !keep && k < sizeof(KEEP) / sizeof(KEEP[0]); k++)
			keep = !strcmp(name, KEEP[k]);
		B.flush_on[i] = keep ? 0 : FLUSH_ALWAYS;
		static const struct { const char *name; uint8_t kind; } CHECK[] = {
			{ "_glEnable", FLUSH_ENABLE }, { "_glDisable", FLUSH_DISABLE }, { "_glColor4ub", FLUSH_COLOR4UB },
			{ "_glColor4f", FLUSH_COLOR4F }, { "_glBindTexture", FLUSH_BIND }, { "_glBlendFunc", FLUSH_BLEND },
			{ "_glTexEnvi", FLUSH_TEXENV_I }, { "_glTexEnvf", FLUSH_TEXENV_F } };
		for (unsigned k = 0; !keep && k < sizeof(CHECK) / sizeof(CHECK[0]); k++)
			if (!strcmp(name, CHECK[k].name))
				B.flush_on[i] = CHECK[k].kind;
	}
	import_call_hook = batch_hook;
	import_trace_on |= IMPORT_HOOK;
	B.on = 1;
	tlog("gles: draw batching on (consecutive strips drawn as one)");
}

static void bind_all_client_attribs(int fixed_count)
{
	bind_client_attrib(A_VERTEX, LOC_POS, 0, fixed_count);
	if (H.attr_mask & (1u << LOC_COL)) bind_client_attrib(A_COLOR, LOC_COL, 0, fixed_count);
	if (H.attr_mask & (1u << LOC_UV0)) bind_client_attrib(A_TEX0, LOC_UV0, 0, fixed_count);
	if (H.attr_mask & (1u << LOC_UV1)) bind_client_attrib(A_TEX1, LOC_UV1, 0, fixed_count);
	if (H.attr_mask & (1u << LOC_NRM)) bind_client_attrib(A_NORMAL, LOC_NRM, 0, fixed_count);
}

void hle_glDrawArrays(unsigned mode, int first, int count)
{
	if (mode > GL_TRIANGLE_FAN) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	if (count < 0 || first < 0) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	int n = whole_count(mode, count);
	if (!G.arr[A_VERTEX].on || n == 0)
		return;
	int indices = mode == GL_LINE_STRIP ? 2 * (n - 1) : mode == GL_LINE_LOOP ? 2 * n : n;
	if (indices > MAX_DRAW_INDICES) {
		warn_once(WKEY(W_DRAW, mode), "draw of %d vertices (mode %u) skipped", n, mode);
		return;
	}
	if (!arrays_sane())
		return;
	if (batch_add(mode, first, n))
		return;
	batch_flush();
	target t;
	if (!prepare(&t))
		return;
	if (G.palette) {
		draw_skinned(mode, n, 0, NULL, first);
		return;
	}
	if (!bind_shader_and_uniforms(G.arr[A_COLOR].on, G.arr[A_TEX0].on, G.arr[A_TEX1].on, G.arr[A_NORMAL].on, 0))
		return;
	bind_all_client_attribs(first + n);
	glDrawArrays(mode, first, n);
}

void hle_glDrawElements(unsigned mode, int count, unsigned type, void *indices)
{
	batch_flush();
	if (mode > GL_TRIANGLE_FAN || (type != GL_UNSIGNED_BYTE && type != GL_UNSIGNED_SHORT && type != GL_UNSIGNED_INT)) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	if (count < 0) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	int n = whole_count(mode, count);
	if (!G.arr[A_VERTEX].on || n == 0)
		return;
	buf_info *eb = buf_get(G.element_buffer);
	const uint8_t *src;
	if (eb) {
		uintptr_t offset = (uintptr_t)indices;
		if (!eb->data || offset + (uint64_t)n * type_bytes(type) > eb->size) {
			warn_once(WKEY(W_DRAW, 0x100 | type), "glDrawElements reaches past its element buffer: skipped");
			return;
		}
		src = eb->data + offset;
	} else {
		if ((uintptr_t)indices < 0x10000) {
			warn_once(WKEY(W_DRAW, 0x200 | type), "glDrawElements with indices at 0x%x and no element buffer: skipped",
			          (unsigned)(uintptr_t)indices);
			return;
		}
		src = indices;
	}
	if (!arrays_sane())
		return;
	target t;
	if (!prepare(&t))
		return;
	if (G.palette) {
		draw_skinned(mode, n, type, src, 0);
		return;
	}
	if (!bind_shader_and_uniforms(G.arr[A_COLOR].on, G.arr[A_TEX0].on, G.arr[A_TEX1].on, G.arr[A_NORMAL].on, 0))
		return;
	int fixed_max = 0;
	for (int k = 0; k < HOST_ARRAYS; k++) {
		if (G.arr[k].on && G.arr[k].type == GL_FIXED) {
			for (int i = 0; i < n; i++) {
				int v = (int)index_at(src, type, i);
				if (v + 1 > fixed_max) fixed_max = v + 1;
			}
			break;
		}
	}
	bind_all_client_attribs(fixed_max);
	host_ebuf(eb ? eb->host : 0);
	glDrawElements(mode, n, type, indices);
}

/* ---- the screen and the present (gl/gles.h) ------------------------------------- */

enum { ROT_NONE, ROT_CCW, ROT_CW };

static int crop_lo, crop_len, crop_next_lo, crop_next_len;
static volatile int crop_pending;

void gles_set_crop(int lo, int len)
{
	crop_next_lo = lo;
	crop_next_len = len;
	crop_pending = 1;
}

static int present_rotation(int dw, int dh)
{
	if (dw >= dh)
		return ROT_NONE;
	return UIAPP.device_orientation == 4 ? ROT_CW : ROT_CCW;
}

static int present_geometry(float r[4], int *dw, int *dh)
{
	int w = G.drawable.rb && G.drawable.w > 0 ? G.drawable.w : DRAWABLE_W;
	int h = G.drawable.rb && G.drawable.h > 0 ? G.drawable.h : DRAWABLE_H;
	int rot = present_rotation(w, h);
	float pw = (float)(rot ? h : w), ph = (float)(rot ? w : h);
	if (crop_len > 0)
		pw = (float)crop_len;
	float s = fminf((float)SCREEN_W / pw, (float)SCREEN_H / ph);
	r[2] = pw * s;
	r[3] = ph * s;
	r[0] = ((float)SCREEN_W - r[2]) / 2.0f;
	r[1] = ((float)SCREEN_H - r[3]) / 2.0f;
	if (dw) *dw = w;
	if (dh) *dh = h;
	return rot;
}

void gles_picture_rect(float r[4]) { present_geometry(r, NULL, NULL); }

static void picture_to_drawable(int rot, float a, float b, float *u, float *v)
{
	switch (rot) {
	case ROT_CCW: *u = 1.0f - b; *v = a; break;
	case ROT_CW:  *u = b; *v = 1.0f - a; break;
	default:      *u = a; *v = b; break;
	}
}

static void crop_to_drawable(int rot, int dw, int dh, float *u, float *v, int from)
{
	if (crop_len <= 0)
		return;
	float *l = rot ? v : u;
	const float n = (float)(rot ? dh : dw);
	*l = ((from ? (float)crop_lo : 0.0f) + *l * (float)crop_len) / n;
}

void gles_screen_to_drawable_free(float px, float py, float *u, float *v)
{
	float r[4];
	int dw, dh, rot = present_geometry(r, &dw, &dh);
	picture_to_drawable(rot, (px - r[0]) / r[2], (py - r[1]) / r[3], u, v);
	crop_to_drawable(rot, dw, dh, u, v, 0);
}

int gles_screen_to_drawable(float px, float py, float *u, float *v)
{
	float r[4];
	int dw, dh, rot = present_geometry(r, &dw, &dh);
	float a = (px - r[0]) / r[2], b = (py - r[1]) / r[3];
	int inside = a >= 0.0f && a < 1.0f && b >= 0.0f && b < 1.0f;
	picture_to_drawable(rot, clamp01(a), clamp01(b), u, v);
	crop_to_drawable(rot, dw, dh, u, v, 0);
	return inside;
}

void gles_drawable_to_screen(float u, float v, float *x, float *y)
{
	float r[4], a, b;
	int dw, dh, rot = present_geometry(r, &dw, &dh);
	if (crop_len > 0) {
		float *l = rot ? &v : &u;
		*l = *l * (float)(rot ? dh : dw) / (float)crop_len;
	}
	switch (rot) {
	case ROT_CCW: a = v; b = 1.0f - u; break;
	case ROT_CW:  a = 1.0f - v; b = u; break;
	default:      a = u; b = v; break;
	}
	*x = r[0] + a * r[2];
	*y = r[1] + b * r[3];
}

static int screen_hires;

void gles_set_screen_hires(int on) { screen_hires = on; }

static void screen_setup(int w, int h)
{
	float pw = (float)(w < h ? h : w), ph = (float)(w < h ? w : h);
	float s = fminf((float)SCREEN_W / pw, (float)SCREEN_H / ph);
	if (!screen_hires)
		s = 1.0f;
	int tw = scale_coord(w, s), th = scale_coord(h, s);
	if (G.screen.fb && G.screen.w == tw && G.screen.h == th) {
		G.screen.scale = s;
		return;
	}
	if (G.screen.fb) {
		GLuint fb = G.screen.fb, tex = G.screen.tex, rbo = G.screen.rbo;
		glDeleteFramebuffers(1, &fb);
		if (rbo)
			glDeleteRenderbuffers(1, &rbo);
		glDeleteTextures(1, &tex);
		if (H.fb == G.screen.fb)
			H.fb = UNKNOWN;
		for (int u = 0; u < MAX_UNITS; u++)
			if (H.bound[u] == G.screen.tex)
				H.bound[u] = UNKNOWN;
		memset(&G.screen, 0, sizeof(G.screen));
	}
	GLuint tex = 0, fb = 0, rbo = 0;
	glGenTextures(1, &tex);
	if (!tex) {
		warn_once(WKEY(W_SCREEN, 1), "no texture available for screen image");
		return;
	}
	host_bind(0, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	uint32_t *black = malloc((size_t)tw * th * 4u);
	if (black)
		for (size_t i = 0, n = (size_t)tw * th; i < n; i++)
			black[i] = 0xff000000u;
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tw, th, 0, GL_RGBA, GL_UNSIGNED_BYTE, black);
	free(black);
	glGenFramebuffers(1, &fb);
	if (!fb) {
		glDeleteTextures(1, &tex);
		H.bound[0] = UNKNOWN;
		warn_once(WKEY(W_SCREEN, 2), "no framebuffer available for screen image");
		return;
	}
	glGenRenderbuffers(1, &rbo);
	if (rbo) {
		glBindRenderbuffer(GL_RENDERBUFFER, rbo);
		glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, tw, th);
	}
	host_fb(fb);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
	if (rbo)
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rbo);
	G.screen.tex = tex;
	G.screen.fb = fb;
	G.screen.rbo = rbo;
	G.screen.w = tw;
	G.screen.h = th;
	G.screen.scale = s;
	vrenSetRenderResolution((uint32_t)(tw < th ? th : tw), (uint32_t)(tw < th ? tw : th));
	tlog("gles: screen image %dx%d (drawable x %.3f)", tw, th, (double)s);
}

void uikit_compose(void) __attribute__((weak));
void alert_overlay_draw(void) __attribute__((weak));
int alert_overlay_active(void) __attribute__((weak));

static void present_movie(void)
{
	int w = 0, h = 0;
	GLuint tex = video_state() ? video_texture(&w, &h) : 0;
	if (!tex || w <= 0 || h <= 0)
		return;
	gfx_begin_overlay();
	glDisable(GL_BLEND);
	gfx_rect_px(0.0f, 0.0f, SCREEN_W, SCREEN_H, 0x000000ffu);
	float k = fminf((float)SCREEN_W / w, (float)SCREEN_H / h);
	float rx = (SCREEN_W - w * k) * 0.5f, ry = (SCREEN_H - h * k) * 0.5f;
	float rw = w * k, rh = h * k;
	const float xy[8] = { rx, ry, rx + rw, ry, rx, ry + rh, rx + rw, ry + rh };
	static const float tc[8] = { 0, 0, 1, 0, 0, 1, 1, 1 };
	static const uint8_t white[4] = { 255, 255, 255, 255 };
	gfx_quad_px(xy, tc, tex, white);
}

int gles_idle_present(double now_ms) { (void)now_ms; return 0; }

static void present_display(void)
{
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	H.fb = 0;
	gfx_begin_overlay();
	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	if (G.screen.fb) {
		float r[4], tc[8];
		int dw, dh, rot = present_geometry(r, &dw, &dh);
		static const float corner[8] = { 0, 0, 1, 0, 0, 1, 1, 1 };
		for (int i = 0; i < 4; i++) {
			float u, v;
			picture_to_drawable(rot, corner[2 * i], corner[2 * i + 1], &u, &v);
			crop_to_drawable(rot, dw, dh, &u, &v, 1);
			tc[2 * i] = u;
			tc[2 * i + 1] = 1.0f - v;
		}
		const float xy[8] = { r[0], r[1], r[0] + r[2], r[1], r[0], r[1] + r[3], r[0] + r[2], r[1] + r[3] };
		static const uint8_t white[4] = { 255, 255, 255, 255 };
		glDisable(GL_BLEND);
		gfx_quad_px(xy, tc, G.screen.tex, white);
		glEnable(GL_BLEND);
	}
	if (uikit_compose)
		uikit_compose();
	if (gles_overlay_hook)
		gles_overlay_hook();
	present_movie();
	if (alert_overlay_draw && (!alert_overlay_active || alert_overlay_active()))
		alert_overlay_draw();
	HLE_BLOCKING(vrenSwapBuffers(true));
	host_resync();
	uikit_frame_presented = 1;
	if (G.frames++ == 0)
		tlog("gles: first frame presented");
}

void gles_present(void)
{
	batch_flush();
	if (crop_pending) {
		crop_lo = crop_next_lo;
		crop_len = crop_next_len;
		crop_pending = 0;
	}
	present_display();
	if (gles_frame_hook)
		gles_frame_hook();
}

/* ---- EAGL (gl/gles.h) ----------------------------------------------------------- */

int gles_bind_drawable(uint32_t rb, int w, int h, int rgba8)
{
	batch_flush();
	if (!rb)
		rb = G.rb;
	rbo_info *r = rb ? rbo_make(rb) : NULL;
	if (!r) {
		warn_once(WKEY(W_DRAWABLE, 0), "renderbufferStorage:fromDrawable: without a renderbuffer");
		return 0;
	}
	r->w = w;
	r->h = h;
	r->storage = 1;
	r->fmt = rgba8 ? GL_RGBA8 : GL_RGB565;
	int same = G.drawable.w == w && G.drawable.h == h && G.drawable.fmt == r->fmt;
	G.drawable.rb = rb;
	G.drawable.w = w;
	G.drawable.h = h;
	G.drawable.fmt = r->fmt;
	if (!G.vp_set) {
		G.vp[0] = G.vp[1] = 0;
		G.vp[2] = w;
		G.vp[3] = h;
	}
	if (!G.scissor_set) {
		G.scissor_box[0] = G.scissor_box[1] = 0;
		G.scissor_box[2] = w;
		G.scissor_box[3] = h;
	}
	screen_setup(w, h);
	if (!same)
		tlog("gles: drawable %dx%d %s (renderbuffer %u), shown %s on %dx%d", w, h,
		     rgba8 ? "RGBA8" : "RGB565", (unsigned)rb, w < h ? "turned to landscape" : "as-is", SCREEN_W, SCREEN_H);
	return 1;
}

uint32_t gles_bound_renderbuffer(void) { return G.rb; }

void gles_context_made(void)
{
	batch_flush();
	host_resync();
	batch_setup();
}

/* ---- setup (I line): GL's initial state ---------------------------------------- */

void gles_init(void)
{
	G.blend_src = GL_ONE;
	G.blend_dst = GL_ZERO;
	G.blend_eq = GL_FUNC_ADD;
	G.alpha_func = GL_ALWAYS;
	G.depth_func = GL_LESS;
	G.depth_mask = 1;
	G.clear_depth = 1.0f;
	G.cull_mode = GL_BACK;
	G.front_face = GL_CCW;
	G.shade_model = GL_SMOOTH;
	G.fog_mode = GL_EXP;
	G.fog_density = 1.0f;
	G.fog_start = 0.0f;
	G.fog_end = 1.0f;
	G.light_model_ambient[0] = G.light_model_ambient[1] = G.light_model_ambient[2] = 0.2f;
	G.light_model_ambient[3] = 1.0f;
	G.mat_ambient[0] = G.mat_ambient[1] = G.mat_ambient[2] = 0.2f; G.mat_ambient[3] = 1.0f;
	G.mat_diffuse[0] = G.mat_diffuse[1] = G.mat_diffuse[2] = 0.8f; G.mat_diffuse[3] = 1.0f;
	G.mat_specular[3] = 1.0f;
	G.mat_emission[3] = 1.0f;
	for (int i = 0; i < 4; i++) {
		G.cmask[i] = 1;
		G.color[i] = 1.0f;
	}
	for (int i = 0; i < 5; i++)
		G.hint[i] = GL_DONT_CARE;
	G.unpack_align = G.pack_align = 4;
	for (int i = 0; i < N_TRACKED; i++)
		G.caps[i] = TRACKED_CAPS[i] == GL_DITHER || TRACKED_CAPS[i] == GL_MULTISAMPLE;
	for (int i = 0; i < MAX_LIGHTS; i++) {
		G.lights[i].ambient[3] = 1.0f;
		G.lights[i].diffuse[0] = G.lights[i].diffuse[1] = G.lights[i].diffuse[2] = (i == 0 ? 1.0f : 0.0f);
		G.lights[i].diffuse[3] = 1.0f;
		G.lights[i].specular[0] = G.lights[i].specular[1] = G.lights[i].specular[2] = (i == 0 ? 1.0f : 0.0f);
		G.lights[i].specular[3] = 1.0f;
		G.lights[i].position[2] = 1.0f;
		G.lights[i].spot_dir[2] = -1.0f;
		G.lights[i].spot_cutoff = 180.0f;
		G.lights[i].atten[0] = 1.0f;
	}
	for (int u = 0; u < MAX_UNITS; u++) {
		G.unit[u].env_mode = GL_MODULATE;
		G.unit[u].rgb_scale = 1.0f;
		G.unit[u].alpha_scale = 1.0f;
	}
	for (int k = 0; k < N_ARRAYS; k++) {
		G.arr[k].size = 4;
		G.arr[k].type = GL_FLOAT;
	}
	G.arr[A_NORMAL].size = 3;
	G.arr[A_WEIGHT].size = G.arr[A_MATRIX].size = 0;
	G.arr[A_MATRIX].type = GL_UNSIGNED_BYTE;
	G.mode = GL_MODELVIEW;
	stack_init(&G.mv, MV_DEPTH, GL_MODELVIEW, 0);
	stack_init(&G.proj, PROJ_DEPTH, GL_PROJECTION, 0);
	for (int u = 0; u < MAX_UNITS; u++)
		stack_init(&G.tex[u], TEX_DEPTH, GL_TEXTURE, u);
	for (int j = 0; j < MAX_PALETTE; j++)
		mat_identity(G.pal[j]);
	H.fb = UNKNOWN;
	H.sc_on = H.mask = H.depth_on = -1;
	H.abuf = H.ebuf = UNKNOWN;
	for (int u = 0; u < MAX_UNITS; u++)
		H.bound[u] = UNKNOWN;
}

void hle_glOrthof(float l, float r, float b, float t, float n, float f)
{
	if (l == r || b == t || n == f) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	float o[16];
	mat_identity(o);
	o[0] = 2.0f / (r - l);
	o[5] = 2.0f / (t - b);
	o[10] = -2.0f / (f - n);
	o[12] = -(r + l) / (r - l);
	o[13] = -(t + b) / (t - b);
	o[14] = -(f + n) / (f - n);
	float *a = cur_matrix();
	mat_mul(a, a, o);
	matrix_changed();
}
