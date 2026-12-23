/* Buttons and front touch (see input.h). */
#include <psp2/ctrl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/touch.h>

#include <math.h>
#include <string.h>

#include "input.h"

#define TAP_SLOP 24.0f /* pixels a tap may move */

static uint32_t prev_buttons;
static int prev_touching;
static float last_y, start_x, start_y;
static int moved;
static uint64_t repeat_at[32];

void input_init(void)
{
	sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
	sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
}

void input_poll(input_state *in)
{
	SceCtrlData pad;
	memset(&pad, 0, sizeof(pad));
	sceCtrlPeekBufferPositive(0, &pad, 1);
	uint32_t b = pad.buttons;
	in->raw = b;
	in->lx = pad.lx;
	in->ly = pad.ly;
	in->rx = pad.rx;
	in->ry = pad.ry;
	/* left stick as a d-pad for menus */
	if (pad.ly < 40) b |= SCE_CTRL_UP;
	if (pad.ly > 215) b |= SCE_CTRL_DOWN;
	if (pad.lx < 40) b |= SCE_CTRL_LEFT;
	if (pad.lx > 215) b |= SCE_CTRL_RIGHT;
	in->held = b;
	in->pressed = b & ~prev_buttons;
	in->released = prev_buttons & ~b;
	prev_buttons = b;

	SceTouchData t;
	memset(&t, 0, sizeof(t));
	sceTouchPeek(SCE_TOUCH_PORT_FRONT, &t, 1);
	in->ntouch = 0;
	for (unsigned i = 0; i < t.reportNum && in->ntouch < MAX_TOUCH; i++) {
		touch_point *p = &in->touch[in->ntouch++];
		p->id = t.report[i].id;
		p->x = t.report[i].x * 0.5f;  /* panel is 1920x1088 */
		p->y = t.report[i].y * 0.5f;
	}
	in->tap = 0;
	in->down = 0;
	in->drag_dy = 0;
	int touching = in->ntouch > 0;
	if (touching) {
		float x = in->touch[0].x, y = in->touch[0].y;
		if (!prev_touching) {
			start_x = x;
			start_y = y;
			last_y = y;
			moved = 0;
			in->down = 1;
		}
		if (fabsf(x - start_x) > TAP_SLOP || fabsf(y - start_y) > TAP_SLOP)
			moved = 1;
		in->drag_dy = y - last_y;
		last_y = y;
		in->tap_x = x;
		in->tap_y = y;
	} else if (prev_touching && !moved) {
		in->tap = 1;
	}
	in->dragging = touching && moved;
	in->down_x = start_x;
	in->down_y = start_y;
	prev_touching = touching;
}

int input_repeat(const input_state *in, uint32_t button)
{
	int bit = __builtin_ctz(button);
	uint64_t now = sceKernelGetProcessTimeWide();
	if (in->pressed & button) {
		repeat_at[bit] = now + 350000;
		return 1;
	}
	if ((in->held & button) && now >= repeat_at[bit]) {
		repeat_at[bit] = now + 90000;
		return 1;
	}
	return 0;
}
