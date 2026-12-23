/* 2D UI & overlay drawing on VitaRender (see gfx.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#include "stb_image.h"

#include "gfx.h"
#include "log.h"

#define CACHE_SIZE 1024

typedef struct {
	char key[160];
	texture *tex; /* NULL = known missing */
	int used;
} cache_entry;

static cache_entry cache[CACHE_SIZE];
static GLuint gfx_prog;
static GLuint gfx_white_tex;

static uint32_t hash_str(const char *s)
{
	uint32_t h = 2166136261u;
	while (*s)
		h = (h ^ (unsigned char)*s++) * 16777619u;
	return h;
}

static cache_entry *cache_slot(const char *key, int *found)
{
	uint32_t h = hash_str(key) % CACHE_SIZE;
	for (int i = 0; i < CACHE_SIZE; i++) {
		cache_entry *e = &cache[(h + i) % CACHE_SIZE];
		if (!e->used) { *found = 0; return e; }
		if (!strcmp(e->key, key)) { *found = 1; return e; }
	}
	*found = 0;
	return NULL;
}

static int ensure_2d_pipeline(void)
{
	if (gfx_prog)
		return 1;
	if (!vrenIsShaderCompilerReady())
		return 0;

	static const char *vs_src =
		"void main(\n"
		"  float2 aPos,\n"
		"  half4  aCol,\n"
		"  float2 aUv,\n"
		"  float4 out vPos : POSITION,\n"
		"  half4  out vCol : COLOR0,\n"
		"  float2 out vUv  : TEXCOORD0)\n"
		"{\n"
		"  vPos = float4(aPos.x * (2.0f / 960.0f) - 1.0f, 1.0f - aPos.y * (2.0f / 544.0f), 0.0f, 1.0f);\n"
		"  vCol = aCol;\n"
		"  vUv  = aUv;\n"
		"}\n";
	static const char *fs_src =
		"half4 main(\n"
		"  half4  vCol : COLOR0,\n"
		"  float2 vUv  : TEXCOORD0,\n"
		"  uniform sampler2D uTex) : COLOR\n"
		"{\n"
		"  return (half4)tex2D(uTex, vUv) * vCol;\n"
		"}\n";

	GLuint vs = glCreateShader(GL_VERTEX_SHADER);
	GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
	if (!vs || !fs)
		return 0;
	GLint ok = 0;
	glShaderSource(vs, 1, &vs_src, NULL);
	glCompileShader(vs);
	glGetShaderiv(vs, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char logbuf[256];
		glGetShaderInfoLog(vs, sizeof(logbuf), NULL, logbuf);
		tlog("gfx: 2D VS compile failed: %s", logbuf);
		glDeleteShader(vs);
		glDeleteShader(fs);
		return 0;
	}
	glShaderSource(fs, 1, &fs_src, NULL);
	glCompileShader(fs);
	glGetShaderiv(fs, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char logbuf[256];
		glGetShaderInfoLog(fs, sizeof(logbuf), NULL, logbuf);
		tlog("gfx: 2D FS compile failed: %s", logbuf);
		glDeleteShader(vs);
		glDeleteShader(fs);
		return 0;
	}
	GLuint prog = glCreateProgram();
	glAttachShader(prog, vs);
	glAttachShader(prog, fs);
	glBindAttribLocation(prog, 0, "aPos");
	glBindAttribLocation(prog, 1, "aCol");
	glBindAttribLocation(prog, 2, "aUv");
	glLinkProgram(prog);
	glDeleteShader(vs);
	glDeleteShader(fs);
	glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		tlog("gfx: 2D program link failed");
		glDeleteProgram(prog);
		return 0;
	}
	GLint u_tex = glGetUniformLocation(prog, "uTex");
	glUseProgram(prog);
	if (u_tex >= 0)
		glUniform1i(u_tex, 0);
	glUseProgram(0);

	static const uint8_t white[4] = { 255, 255, 255, 255 };
	glGenTextures(1, &gfx_white_tex);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, gfx_white_tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);

	gfx_prog = prog;
	return 1;
}

void gfx_init(void)
{
	ensure_2d_pipeline();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
}

void gfx_begin_overlay(void)
{
	if (!ensure_2d_pipeline())
		return;
	glViewport(0, 0, SCREEN_W, SCREEN_H);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_STENCIL_TEST);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_CULL_FACE);
	glDisable(GL_POLYGON_OFFSET_FILL);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glEnable(GL_BLEND);
	glBlendEquation(GL_FUNC_ADD);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	glActiveTexture(GL_TEXTURE0);
	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
	glUseProgram(gfx_prog);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glEnableVertexAttribArray(2);
	for (GLuint i = 3; i < 8; i++)
		glDisableVertexAttribArray(i);
}

void gfx_begin(void)
{
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	gfx_begin_overlay();
	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
}

void gfx_present(void)
{
	vrenSwapBuffers(true);
}

static texture *upload_rgba(const uint8_t *rgba, int w, int h)
{
	texture *t = calloc(1, sizeof(texture));
	if (!t)
		return NULL;
	t->w = w;
	t->h = h;
	glGenTextures(1, &t->id);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, t->id);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
	return t;
}

texture *gfx_texture_from_rgba(const uint8_t *rgba, int w, int h)
{
	return upload_rgba(rgba, w, h);
}

texture *gfx_texture_from_alpha(const uint8_t *a8, int w, int h)
{
	size_t n = (size_t)w * (size_t)h;
	uint8_t *rgba = malloc(n * 4u);
	if (!rgba)
		return NULL;
	for (size_t i = 0; i < n; i++) {
		rgba[i * 4u + 0u] = 255u;
		rgba[i * 4u + 1u] = 255u;
		rgba[i * 4u + 2u] = 255u;
		rgba[i * 4u + 3u] = a8[i];
	}
	texture *t = upload_rgba(rgba, w, h);
	free(rgba);
	return t;
}

void gfx_free_texture(texture *t)
{
	if (!t)
		return;
	glDeleteTextures(1, &t->id);
	free(t);
}

static texture *load_file(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *buf = n > 0 ? malloc(n) : NULL;
	size_t got = buf ? fread(buf, 1, n, f) : 0;
	fclose(f);
	if (!buf || got != (size_t)n) {
		free(buf);
		return NULL;
	}
	int w, h, c;
	uint8_t *px = stbi_load_from_memory(buf, (int)n, &w, &h, &c, 4);
	free(buf);
	if (!px) {
		tlog("gfx: cannot decode %s", path);
		return NULL;
	}
	texture *t = upload_rgba(px, w, h);
	stbi_image_free(px);
	return t;
}

texture *gfx_image(const char *path)
{
	int found;
	cache_entry *e = cache_slot(path, &found);
	if (found)
		return e->tex;
	texture *t = load_file(path);
	if (e) {
		e->used = 1;
		snprintf(e->key, sizeof(e->key), "%s", path);
		e->tex = t;
	}
	return t;
}

texture *gfx_image_budget(const char *path, int *budget)
{
	int found;
	cache_entry *e = cache_slot(path, &found);
	if (found)
		return e->tex;
	if (*budget <= 0)
		return NULL;
	(*budget)--;
	return gfx_image(path);
}

void gfx_quad_px(const float xy[8], const float uv[8], GLuint tex, const uint8_t rgba[4])
{
	if (!ensure_2d_pipeline())
		return;
	static const float default_uv[8] = { 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f };
	uint8_t c[16];
	for (int i = 0; i < 4; i++) {
		c[i * 4 + 0] = rgba[0];
		c[i * 4 + 1] = rgba[1];
		c[i * 4 + 2] = rgba[2];
		c[i * 4 + 3] = rgba[3];
	}
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, tex ? tex : gfx_white_tex);
	glUseProgram(gfx_prog);
	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glEnableVertexAttribArray(2);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, xy);
	glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, 0, c);
	glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 0, uv ? uv : default_uv);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void gfx_rect_px(float x, float y, float w, float h, uint32_t color)
{
	const float xy[8] = { x, y, x + w, y, x, y + h, x + w, y + h };
	const uint8_t rgba[4] = {
		(uint8_t)(color >> 24),
		(uint8_t)(color >> 16),
		(uint8_t)(color >> 8),
		(uint8_t)color
	};
	gfx_quad_px(xy, NULL, 0, rgba);
}

/* CPU axis-aligned clipping for dp-space UI quads */
static int clip_on;
static float clip_x0, clip_y0, clip_x1, clip_y1; /* dp */

static void quad(float x, float y, float w, float h, GLuint tex, uint32_t color)
{
	float u0 = 0, v0 = 0, u1 = 1, v1 = 1;
	if (clip_on) {
		float x0 = x > clip_x0 ? x : clip_x0, y0 = y > clip_y0 ? y : clip_y0;
		float x1 = x + w < clip_x1 ? x + w : clip_x1, y1 = y + h < clip_y1 ? y + h : clip_y1;
		if (x1 <= x0 || y1 <= y0 || w <= 0 || h <= 0)
			return;
		u0 = (x0 - x) / w;
		u1 = (x1 - x) / w;
		v0 = (y0 - y) / h;
		v1 = (y1 - y) / h;
		x = x0;
		y = y0;
		w = x1 - x0;
		h = y1 - y0;
	}
	float X = UI_OX + x * UI_SCALE, Y = y * UI_SCALE, W = w * UI_SCALE, H = h * UI_SCALE;
	const float xy[8] = { X, Y, X + W, Y, X, Y + H, X + W, Y + H };
	const float uv[8] = { u0, v0, u1, v0, u0, v1, u1, v1 };
	const uint8_t rgba[4] = {
		(uint8_t)(color >> 24),
		(uint8_t)(color >> 16),
		(uint8_t)(color >> 8),
		(uint8_t)color
	};
	gfx_quad_px(xy, uv, tex, rgba);
}

void gfx_draw(texture *t, float x, float y, float w, float h, uint32_t color)
{
	if (!t)
		return;
	quad(x, y, w, h, t->id, color);
}

void gfx_rect(float x, float y, float w, float h, uint32_t color)
{
	quad(x, y, w, h, 0, color);
}

void gfx_frame(float x, float y, float w, float h, float t, uint32_t color)
{
	gfx_rect(x, y, w, t, color);
	gfx_rect(x, y + h - t, w, t, color);
	gfx_rect(x, y + t, t, h - 2 * t, color);
	gfx_rect(x + w - t, y + t, t, h - 2 * t, color);
}

void gfx_clip(float x, float y, float w, float h)
{
	clip_on = 1;
	clip_x0 = x;
	clip_y0 = y;
	clip_x1 = x + w;
	clip_y1 = y + h;
}

void gfx_unclip(void) { clip_on = 0; }

float gfx_px_to_dp_x(float px) { return (px - UI_OX) / UI_SCALE; }
float gfx_px_to_dp_y(float py) { return py / UI_SCALE; }
