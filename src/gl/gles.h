/*
 * C API of gl/gles.c (OpenGL ES 1.1 on VitaRender) for gl/eagl.c
 * (EAGLContext), uikit/touch.c (screen-to-drawable mapping), and
 * services/simpsons*.c (crop, hires, overlay & frame hooks).
 */
#ifndef GLES_H
#define GLES_H

#include <stdint.h>

/* The renderbuffer -[EAGLContext renderbufferStorage:fromDrawable:] gives
 * storage: `rb` (0: the bound one) becomes the w x h drawable, RGBA8 or
 * RGB565, and a framebuffer whose color attachment is rb draws to the
 * offscreen screen image that gles_present shows. Returns 0 when no
 * renderbuffer is bound. */
int gles_bind_drawable(uint32_t rb, int w, int h, int rgba8);

/* GL_RENDERBUFFER_BINDING */
uint32_t gles_bound_renderbuffer(void);

/* True when `tex` is a live GL texture object created by the guest. */
unsigned char gles_is_texture(uint32_t tex);

/* -[EAGLContext initWithAPI:] made the ES 1.1 context: sync host GL state. */
void gles_context_made(void);

/* -[EAGLContext presentRenderbuffer:]: present the screen image upright and
 * aspect-correct on the 960x544 display, compose UIKit/overlays, swap via
 * VitaRender, and set uikit_frame_presented = 1. */
void gles_present(void);

/* Idle present hook (returns 0; game draws every frame itself). */
int gles_idle_present(double now_ms);

/* The rectangle of the game's picture on the 960x544 screen, in pixels:
 * r = { x, y, w, h } (816x544 at x 72 for the 320x480 drawable). */
void gles_picture_rect(float r[4]);

/* A screen pixel (960x544) in the drawable, normalized: (u, v) in 0..1 with
 * the top-left origin of the drawable as the iPhone shows it. Returns 0 when
 * the pixel is outside the picture (u and v are then clamped to its edge). */
int gles_screen_to_drawable(float px, float py, float *u, float *v);
void gles_screen_to_drawable_free(float px, float py, float *u, float *v) __attribute__((weak));

/* Drawn over each presented frame, after UIKit views, with gfx 2D overlay
 * state active (960x544 screen pixels, top-left origin). */
void gles_overlay_hook(void) __attribute__((weak));
/* Called at the end of each -presentRenderbuffer:, on the game's thread,
 * between its frames (weak). */
void gles_frame_hook(void) __attribute__((weak));

/* Show only part of the drawable's long side, from the next present on: `len`
 * drawable pixels from `lo` (top-left origin), scaled to fit the screen
 * between black bars; len 0 shows all of it. */
void gles_set_crop(int lo, int len);

/* Draw the screen image at the display's resolution (on) instead of the
 * game's own 1:1 resolution (off, the default to prevent atlas tile seams). */
void gles_set_screen_hires(int on);

#endif
