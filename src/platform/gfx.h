/*
 * 2D drawing on VitaRender: used by the loader's message/unpacking screens,
 * the UIKit compositor, alert overlays, and the menu cursor overlay.
 * dp coordinates map a 533x320 stage scaled by 1.7 to fill the 544-pixel
 * height of the Vita screen; screen-pixel helpers (*_px) draw directly in
 * 960x544 display coordinates.
 */
#ifndef GFX_H
#define GFX_H

#include <stdint.h>
#include <vitarender.h>
#include <vren_gl.h>

#define SCREEN_W 960
#define SCREEN_H 544
#define UI_SCALE 1.7f
#define UI_OX ((SCREEN_W - 533 * UI_SCALE) / 2.0f)
/* game area (480x320 logical) inside the stage, at dp x = 26 */
#define GAME_X 72
#define GAME_W 816

typedef struct {
	GLuint id;
	int w, h;
} texture;

void gfx_init(void);
void gfx_begin(void);         /* state for UI drawing, clears the screen */
void gfx_begin_overlay(void); /* state for 2D overlay drawing without clearing */
void gfx_present(void);
/* any PNG/JPG file (cached by path; NULL if absent) */
texture *gfx_image(const char *path);
/* gfx_image that decodes a file not yet cached only while *budget > 0 */
texture *gfx_image_budget(const char *path, int *budget);
texture *gfx_texture_from_rgba(const uint8_t *rgba, int w, int h);
texture *gfx_texture_from_alpha(const uint8_t *a8, int w, int h);
void gfx_free_texture(texture *t);

/* dp-space drawing; color is 0xRRGGBBAA */
void gfx_draw(texture *t, float x, float y, float w, float h, uint32_t color);
void gfx_rect(float x, float y, float w, float h, uint32_t color);
/* outline of thickness t inside the rectangle */
void gfx_frame(float x, float y, float w, float h, float t, uint32_t color);
void gfx_clip(float x, float y, float w, float h);
void gfx_unclip(void);

/* screen-pixel (960x544, top-left origin) helpers for overlays & UIKit */
void gfx_quad_px(const float xy[8], const float uv[8], GLuint tex, const uint8_t rgba[4]);
void gfx_rect_px(float x, float y, float w, float h, uint32_t color);

/* convert screen pixels (touch) to dp */
float gfx_px_to_dp_x(float px);
float gfx_px_to_dp_y(float py);

#endif
