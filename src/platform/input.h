/* Buttons and front touch, sampled once per frame. */
#ifndef INPUT_H
#define INPUT_H

#include <stdint.h>

#define MAX_TOUCH 10   /* front touch panel fingers plus virtual touches */
/* Virtual fingers with an id from here on may lie outside the picture */
#define TOUCH_ID_FREE 2000

typedef struct {
	int id;
	float x, y; /* screen pixels, 960x544 */
} touch_point;

typedef struct {
	uint32_t held, pressed, released; /* SCE_CTRL_* masks; the left stick also counts as the d-pad */
	uint32_t raw;            /* the buttons as pressed (no d-pad bits from the stick) */
	uint8_t lx, ly, rx, ry;  /* analog sticks, 0..255 (128 centre, 0 left/up) */
	int ntouch;
	touch_point touch[MAX_TOUCH];
	/* single-finger gesture helpers for the menus (screen pixels) */
	int tap;                 /* a touch ended this frame without moving much */
	float tap_x, tap_y;
	int dragging;
	float drag_dy;           /* vertical movement since last frame */
	float down_x, down_y;    /* where the current touch started */
	int down;                /* a touch began this frame */
} input_state;

void input_init(void);
void input_poll(input_state *in);

/* Game-specific button handler (services/simpsons_input.c), called by
 * uikit/touch.c once per frame before touches are delivered. */
void uikit_game_input(input_state *in, double now_ms, int alert) __attribute__((weak));
/* key repeat for menu navigation: true on press and then every ~90 ms */
int input_repeat(const input_state *in, uint32_t button);

#endif
