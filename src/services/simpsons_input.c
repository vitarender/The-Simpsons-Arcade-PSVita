/*
 * The PS Vita's buttons for simpsons3_iphone_en 1.1.43 (services/simpsons.c
 * installs it). The iPhone game only knows touches: a virtual joystick and
 * two buttons (PlayerInput), a two-finger swipe down to pause, tilting
 * (Homer's rage, the donut minigame) and shaking (breaking Mr. Big's grip),
 * and touch buttons in its menus (FlowManager, LayoutManager2 helper rects).
 * Here every one of them gets a button, read once a frame on the game thread:
 *
 *   AppEngine::processPointerEvents (0x5520) runs the queued touches of a
 *   frame on the game thread; it is replaced by sp_process_pointer_events,
 *   which first applies the frame's buttons, then dispatches the touches
 *   exactly as the original does (the front touch screen keeps working).
 *
 * In play (SceneGame, FlowManager state 0x38) the buttons go to the player
 * object's PlayerInputDelegate methods, as PlayerInput's own touch handlers
 * call them: the left stick or the d-pad -> setMovementInput(direction bits,
 * unit vector) / onMovementRelease; Square = attack and Cross = jump
 * (onKeyPress / onKeyRelease 0x400 / 0x200); Start = the pause gesture
 * (transitionPush(0x3d)). PlayerInput::render (0x9eb94), which draws the
 * touch joystick and buttons, draws nothing (conf.ini showtouch=1 keeps
 * them).
 *
 * Tilt: midp::AccelerometerIPhone::getXYZ (0xf934) answers with the phone
 * tilted by the d-pad or the left stick in rage mode and Donut Dreams (at
 * rest otherwise); shaking the stick (or tapping Circle / Triangle) is the
 * shake that breaks Mr. Big's grip. Reviving Homer takes swipes across the
 * screen: every slap button makes one. The scenery goes a little back in
 * depth: behind the doors and the characters at its own depth, and wall
 * pieces copied from the levels' buildings (on the walkable street's top
 * edge) behind a player standing on that edge.
 *
 * The main menus lose GET MORE EA GAMES (EA's store): menu_trim moves it
 * off the screen in their layouts and closes the list up.
 *
 * Menus: the touch buttons of the current FlowManager state get a cursor,
 * on the first button that does not go back. Their places come from
 * LayoutManager2::getHelperRectAtHitPoint, sampled over the screen once the
 * state's layout has stopped moving; the d-pad or the stick moves to the
 * nearest button that way (repeating while held), the game's own pressed
 * highlight shows the cursor (a pulsing frame for buttons without one,
 * gles_overlay_hook), and the enter button releases on it as a finger would
 * (FlowManager::buttonPointerReleased). With no button, it is a tap in the
 * middle of the screen (continue, skip, dismiss). The back button presses
 * the state's back button (events 0x0d / 0x19, the ones with the back
 * sound) or fires its back trigger; Start fires the cutscenes' skip (event
 * 0x20) and closes the pause. The level select pages with left / right or
 * L / R, the help texts scroll with up / down, the options' volume sliders
 * take left / right.
 */
#include <psp2/apputil.h>
#include <psp2/ctrl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/system_param.h>

#include <kubridge.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <stdio.h>

#include "gfx.h"
#include "gl/gles.h"
#include "imports.h"
#include "input.h"
#include "log.h"
#include "macho.h"
#include "services.h"
#include "simpsons.h"

/* ---- the game (link addresses of simpsons3_iphone_en 1.1.43) ------------------------- */

#define A_PROCESS_POINTER_EVENTS 0x5520   /* AppEngine::processPointerEvents() */
#define A_GET_CURRENT_SCENE      0x50d8   /* AppEngine::getCurrentScene() */
#define A_DISMISS_POPUP          0x550c   /* AppEngine::dismissPopUp() */
#define A_ADD_POINTER_EVENT      0x4e54   /* AppEngine::addPointerEvent(type, x, y, id, taps) */
#define A_GET_WIDTH              0xe520   /* midp::Displayable::getWidth() */
#define A_GET_HEIGHT             0xe558   /* midp::Displayable::getHeight() */
#define A_FLOW_STATE             0x8e1fc  /* FlowManager::getCurrentState() */
#define A_FLOW_LAYOUT            0x8e5ec  /* FlowManager::getStateLayout(state) */
#define A_FLOW_LAYOUT_TIME       0x8e514  /* FlowManager::getStateLayoutTime(state) */
#define A_FLOW_IN_TRANSITION     0x8ec2c  /* FlowManager::isInTransition() */
#define A_FLOW_PUSH              0x8e128  /* FlowManager::transitionPush(state) */
#define A_FLOW_RELEASED          0x8f190  /* FlowManager::buttonPointerReleased(x, y, id) */
#define A_FLOW_HIGHLIGHT         0x8e220  /* FlowManager::buttonUpdateLayoutHighlight() */
#define A_HELPER_RECT_AT         0x954dc  /* LayoutManager2::getHelperRectAtHitPoint(layout, x, y, ox, oy, w, h, time) */
#define A_INPUT_RENDER           0x9eb94  /* PlayerInput::render(Graphics*) */
#define A_INPUT_CLEAR_DPAD       0x9e6c0  /* PlayerInput::clearDpadInput() */
#define A_ACCEL_GET_XYZ          0xf934   /* midp::AccelerometerIPhone::getXYZ(float*, float*, float*) */

#define VT_SCENE_GAME  0xd60bc            /* vtable for SceneGame */
#define VT_SCENE_MENU  0xd6320            /* vtable for SceneMenu */
#define VT_SLAP        0xd8f64            /* vtable for SceneMiniGameSlap */
#define VT_BALLOONS    0xd90d4            /* vtable for SceneMiniGameBalloons */
#define VT_DONUTS      0xd934c            /* vtable for SceneMiniGameDonuts */

/* AppEngine: the pointer event queue (20-byte records {type, x, y, id, taps}) */
#define ENG_EVENTS      0xa8
#define ENG_NEVENTS     0x50a8
#define ENG_POPUP       0x513c            /* 1: a pop-up a touch dismisses */
/* Scene */
#define SCENE_FLOW      0x5c
/* SceneGame */
#define GAME_PLAYER     0xdc              /* PlayerObject* */
/* SceneMiniGameBalloons */
#define BALLOONS_INPUT  0x70              /* PlayerInput* (its two pump buttons) */
/* PlayerObject */
#define PLAYER_INPUT    0x104             /* PlayerInput* (PlayerObject::getInput) */
/* PlayerInput */
#define IN_DPAD         0x00              /* byte: a finger on the joystick */
#define IN_DIR_X        0x1c              /* float unit vector of the joystick */
#define IN_DIR_Y        0x20
#define IN_DIR_BITS     0x40
#define IN_DELEGATE     0x4c              /* PlayerInputDelegate* */
/* PlayerInputDelegate vtable slots */
#define DG_KEY_PRESS    0x08
#define DG_KEY_RELEASE  0x0c
#define DG_SHAKE        0x10
#define DG_MOVE_RELEASE 0x14
#define DG_MOVE         0x18
#define DG_INPUT_ON     0x20
/* FlowManager */
#define FLOW_BUTTONS    0x38              /* std::vector<Button> begin, end at +0x3c */
#define FLOW_LAYOUTS    0x48              /* LayoutManager2* */
#define FLOW_BSTATE     0x84              /* 0 idle, 1 pressed, 3 released (blinking) */
#define FLOW_BUTTON     0x88              /* the pressed Button (10 bytes) */

#define STATE_PLAY      0x38
#define STATE_PAUSE     0x3d
#define KEY_JUMP        0x200
#define KEY_ATTACK      0x400

static uint32_t rt(uint32_t link) { return link + SLIDE; }
static uint32_t rd(uint32_t addr) { return *(volatile uint32_t *)(uintptr_t)addr; }
static uint32_t call(uint32_t link, const uint32_t *a, int n) { return (uint32_t)guest_call_n(rt(link), a, n); }
#define CALL(link, ...) call((link), (const uint32_t[]){ __VA_ARGS__ }, \
	(int)(sizeof((const uint32_t[]){ __VA_ARGS__ }) / 4))

static int is_scene(uint32_t scene, uint32_t vtable)
{
	uint32_t vp = scene ? rd(scene) : 0;
	return vp >= rt(vtable) && vp < rt(vtable) + 0x40;
}

/* a virtual method of an object (its vtable slot at byte offset `slot`) */
static uint32_t vcall(uint32_t obj, uint32_t slot, const uint32_t *a, int n)
{
	uint32_t w[8] = { obj };
	for (int i = 0; i < n && i < 7; i++)
		w[i + 1] = a[i];
	return (uint32_t)guest_call_n(rd(rd(obj) + slot), w, n + 1);
}
#define VCALL(obj, slot, ...) vcall((obj), (slot), (const uint32_t[]){ 0, ##__VA_ARGS__ } + 1, \
	(int)(sizeof((const uint32_t[]){ 0, ##__VA_ARGS__ }) / 4) - 1)

static uint32_t f2u(float f) { union { float f; uint32_t u; } c = { .f = f }; return c.u; }

static int canvas_w = 480, canvas_h = 320;   /* the game canvas (landscape) */

/* ---- the frame's buttons ------------------------------------------------------------- */

static uint32_t held, pressed, released;
static uint32_t btn_enter = SCE_CTRL_CROSS, btn_back = SCE_CTRL_CIRCLE;   /* menus: the system's choice */
static int enter_circle;

int simpsons_enter_is_circle(void) { return enter_circle; }
static float stick_x, stick_y;      /* left stick, -1..1, dead zone removed */
static float shake_level;           /* recent stick movement, for the grab shake */

/* The main thread polls the pad once a frame (uikit/touch.c) and hands it over
 * here; the game thread reads it in read_pad. A press that is over before the
 * game thread looks is kept. */
static volatile uint32_t ui_held, ui_latch;
static volatile uint8_t ui_lx = 128, ui_ly = 128;

void uikit_game_input(input_state *in, double now_ms, int alert)
{
	(void)now_ms;
	(void)alert;
	uint32_t now = in->raw;
	__atomic_or_fetch(&ui_latch, now & ~ui_held, __ATOMIC_SEQ_CST);
	ui_held = now;
	ui_lx = in->lx;
	ui_ly = in->ly;
}

static void read_pad(void)
{
	uint32_t latch = __atomic_exchange_n(&ui_latch, 0, __ATOMIC_SEQ_CST);
	uint32_t now = ui_held | latch;   /* a short press counts as held for one frame */
	pressed = now & ~held;
	released = held & ~now;
	held = now;
	float x = (ui_lx - 128) / 127.0f, y = (ui_ly - 128) / 127.0f;
	float m = sqrtf(x * x + y * y);
	const float dead = 0.25f;
	if (m < dead) {
		x = y = 0;
	} else {
		float k = fminf(1.0f, (m - dead) / (1.0f - dead)) / m;
		x *= k;
		y *= k;
	}
	shake_level = shake_level * 0.8f + fabsf(x - stick_x) + fabsf(y - stick_y);
	stick_x = x;
	stick_y = y;
}

/* the direction the stick or the d-pad gives (d-pad first): unit vector, or 0 */
static int direction(float *dx, float *dy)
{
	float x = 0, y = 0;
	if (held & SCE_CTRL_LEFT)
		x -= 1;
	if (held & SCE_CTRL_RIGHT)
		x += 1;
	if (held & SCE_CTRL_UP)
		y -= 1;
	if (held & SCE_CTRL_DOWN)
		y += 1;
	if (x == 0 && y == 0) {
		x = stick_x;
		y = stick_y;
	}
	float m = sqrtf(x * x + y * y);
	if (m < 0.001f)
		return 0;
	*dx = x / m;
	*dy = y / m;
	return 1;
}

/* ---- in play: the player object's PlayerInputDelegate -------------------------------- */

static int moving;          /* setMovementInput was sent and not released yet */
static uint32_t move_bits;
static int shake_taps;
static SceUInt64 shake_t0;

/* PlayerInput::pointerDragged's directions: angle = acos(x); right <= 60 deg,
 * left >= 120 deg, up / down between 30 and 150 deg (RIGHT_THRESHOLD ...) */
static uint32_t dir_bits(float dx, float dy)
{
	float a = acosf(fmaxf(-1.0f, fminf(1.0f, dx))) * (180.0f / 3.14159265f);
	uint32_t bits = a <= 60.0f ? 2 : a >= 120.0f ? 1 : 0;
	if (a >= 30.0f && a <= 150.0f)
		bits |= dy >= 0 ? 8 : 4;
	return bits;
}

static void play_frame(uint32_t scene, uint32_t flow)
{
	uint32_t player = rd(scene + GAME_PLAYER);
	uint32_t input = player ? rd(player + PLAYER_INPUT) : 0;
	uint32_t dg = input ? rd(input + IN_DELEGATE) : 0;
	if (!dg)
		return;
	if (pressed & SCE_CTRL_START) {
		CALL(A_FLOW_PUSH, flow, STATE_PAUSE);
		CALL(A_INPUT_CLEAR_DPAD, input);
		moving = 0;
		return;
	}
	int on = (int)VCALL(dg, DG_INPUT_ON);
	float dx, dy;
	if (on && direction(&dx, &dy)) {
		uint32_t bits = dir_bits(dx, dy);
		*(volatile uint8_t *)(uintptr_t)(input + IN_DPAD) = 1;
		*(volatile float *)(uintptr_t)(input + IN_DIR_X) = dx;
		*(volatile float *)(uintptr_t)(input + IN_DIR_Y) = dy;
		*(volatile uint32_t *)(uintptr_t)(input + IN_DIR_BITS) = bits;
		VCALL(dg, DG_MOVE, bits, f2u(dx), f2u(dy));
		moving = 1;
		move_bits = bits;
	} else if (moving) {
		*(volatile uint8_t *)(uintptr_t)(input + IN_DPAD) = 0;
		*(volatile float *)(uintptr_t)(input + IN_DIR_X) = 0;
		*(volatile float *)(uintptr_t)(input + IN_DIR_Y) = 0;
		*(volatile uint32_t *)(uintptr_t)(input + IN_DIR_BITS) = 0;
		VCALL(dg, DG_MOVE_RELEASE);
		moving = 0;
		move_bits = 0;
	}
	if (on) {
		if (pressed & SCE_CTRL_SQUARE)
			VCALL(dg, DG_KEY_PRESS, KEY_ATTACK);
		if (pressed & SCE_CTRL_CROSS)
			VCALL(dg, DG_KEY_PRESS, KEY_JUMP);
	}
	/* releases go out even while input is off, so no key stays down */
	if (released & SCE_CTRL_SQUARE)
		VCALL(dg, DG_KEY_RELEASE, KEY_ATTACK);
	if (released & SCE_CTRL_CROSS)
		VCALL(dg, DG_KEY_RELEASE, KEY_JUMP);
	/* the shake: three taps of Circle / Triangle within a second, or shaking the stick */
	if (pressed & (SCE_CTRL_CIRCLE | SCE_CTRL_TRIANGLE)) {
		SceUInt64 now = sceKernelGetProcessTimeWide();
		if (now - shake_t0 > 1000000) {
			shake_t0 = now;
			shake_taps = 0;
		}
		if (++shake_taps >= 3) {
			shake_taps = 0;
			VCALL(dg, DG_SHAKE);
		}
	}
	if (shake_level > 6.0f) {
		shake_level = 0;
		VCALL(dg, DG_SHAKE);
	}
}

/* ---- the scenery in front of the players and the doors ------------------------------- */

/* The game draws its objects back to front by depth (+0x2c), SceneGame::
 * objectsSortZ every frame: a bubble sort that keeps equal depths in the order
 * the objects were inserted, which is the order they came on screen. The
 * scenery (map detail objects, plain GameObjects) stands on whole points, and
 * so do the doors enemies come out of (SpawnObject, which draws the enemy
 * walking out): the comic book store's door in Downtown (x 1694 y 384) and
 * its awning (anim 763, x 1696 y 384) are at the same depth, and whichever
 * came on screen last is drawn on top. So every piece of scenery goes 1/32 of
 * a point back, behind anything at its own depth.
 *
 * Some pieces are a stretch of building wall copied from the background,
 * standing on the top edge of the walkable street or up to 3 points under it
 * (a blocking cell right above: in Downtown anim 763 at y 384, anims 857 / 861
 * at 385), so that a corner hides whoever walks behind it. Nobody can be
 * behind that edge, but someone standing on it is at the piece's depth or in
 * front of it by a point or two, and is drawn behind it: the wall then cuts
 * Homer in two (the iPhone game does it too). These go to half a point above
 * the edge instead, in their order (one a point under the edge stays 1/16 of
 * a point in front of one on it): nothing else is between there and the edge.
 *
 * A piece that was moved is no longer on a whole point, so it moves once; the
 * game puts a piece back on a whole point when it reuses it. */
#define GAME_OBJECTS    0x150     /* holder of the GameObject* list; its count at +0x158 */
#define GAME_NOBJECTS   0x158
#define GAME_TILEMAP    0xd0
#define GO_X            0x24      /* 16.16 map points */
#define GO_Z            0x2c      /* 16.16 depth: map y x 1.66666 */
#define VT_GAME_OBJECT  0xd7ae4   /* vtable for GameObject: plain scenery */
#define TM_W            0x18      /* TileMap: width and height in 32-point cells */
#define TM_H            0x1c
#define TM_ATTR_N       0x3c      /* cell attributes (bit 0 blocks): their count, holder at +0x40 */
#define TM_ATTR         0x40
#define Z_PER_Y         0x1aaaa   /* MapUtil::yFtoZF: exact for whole points */

static void scenery_behind(uint32_t scene)
{
	uint32_t tm = rd(scene + GAME_TILEMAP), lh = rd(scene + GAME_OBJECTS);
	uint32_t list = lh ? rd(lh + 8) : 0, ah = tm ? rd(tm + TM_ATTR) : 0;
	const int16_t *attr = ah ? (const int16_t *)(uintptr_t)rd(ah + 8) : NULL;
	if (!list)
		return;
	const int w = tm ? (int)rd(tm + TM_W) : 0, h = tm ? (int)rd(tm + TM_H) : 0, n = (int)rd(scene + GAME_NOBJECTS);
	if (attr && (w <= 0 || h <= 0 || (int)rd(tm + TM_ATTR_N) != w * h))
		attr = NULL;
	for (int i = 0; i < n && i < 512; i++) {
		uint32_t o = rd(list + 4 * (uint32_t)i);
		if (!is_scene(o, VT_GAME_OBJECT))
			continue;
		volatile int32_t *z = (volatile int32_t *)(uintptr_t)(o + GO_Z);
		const int64_t yf = ((int64_t)*z << 16) / Z_PER_Y;   /* its base, 16.16 map points */
		if (yf & 0xffff)
			continue;   /* moved already */
		const int x = (int)(rd(o + GO_X) >> 16) >> 5, y = (int)(yf >> 16);
		const int row = y >> 5, below = y & 31;
		if (attr && x >= 0 && x < w && row >= 1 && row < h && below <= 3 &&
		    (attr[row * w + x] & 1) == 0 && (attr[(row - 1) * w + x] & 1) != 0)
			*z = row * 32 * Z_PER_Y - Z_PER_Y / 2 + below * (Z_PER_Y / 16);
		else
			*z -= Z_PER_Y / 32;
	}
}

/* ---- the minigames ------------------------------------------------------------------ */

/* Inflato Head: each press and release of a pump button (PlayerInput's
 * 0x400 / 0x200, onKeyPress / onKeyRelease of the scene) pumps once */
static void balloons_frame(uint32_t scene)
{
	uint32_t input = rd(scene + BALLOONS_INPUT);
	uint32_t dg = input ? rd(input + IN_DELEGATE) : 0;
	if (!dg)
		return;
	const uint32_t pump = SCE_CTRL_CROSS | SCE_CTRL_SQUARE | SCE_CTRL_CIRCLE | SCE_CTRL_TRIANGLE;
	if (pressed & pump)
		VCALL(dg, DG_KEY_PRESS, KEY_ATTACK);
	if ((released & pump) && !(held & pump))
		VCALL(dg, DG_KEY_RELEASE, KEY_ATTACK);
}

/* Revive Homer (SceneMiniGameSlap): a slap is a swipe across the screen with
 * finger 0 held, from at or left of x0 (+0xb4) to at or right of x1 (+0xb8)
 * or back, each one the other way from the last (+0xc8: 0 for left to
 * right); SceneMiniGameSlap::update checks it (validSlap) while it plays
 * (+0x70 = 1), and five revive Homer. Each press of a slap button (L, R,
 * the d-pad's left / right, the face buttons) makes the next swipe over
 * four frames: down, halfway, across, up. */
#define SLAP_X0         0xb4
#define SLAP_X1         0xb8
#define SLAP_NEXT_RTL   0xc8      /* byte: the next slap goes right to left */
#define SLAP_STATE      0x70      /* 1 while slapping */
#define SLAP_BUTTONS    (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER | SCE_CTRL_LEFT | SCE_CTRL_RIGHT | \
                         SCE_CTRL_SQUARE | SCE_CTRL_CIRCLE | SCE_CTRL_CROSS | SCE_CTRL_TRIANGLE)

static int slap_pending, slap_step, slap_from, slap_to;

/* 1 while a swipe goes on or starts (the frame's touches then include it) */
static int slap_frame(uint32_t engine, uint32_t scene)
{
	if (rd(scene + SLAP_STATE) != 1) {
		slap_pending = 0;
		if (slap_step) {   /* lift the finger left down */
			CALL(A_ADD_POINTER_EVENT, engine, 2, (uint32_t)slap_to, (uint32_t)(canvas_h / 2), 0, 1);
			slap_step = 0;
			return 1;
		}
		return 0;
	}
	if (pressed & SLAP_BUTTONS)
		slap_pending = slap_pending < 3 ? slap_pending + 1 : 3;
	const uint32_t y = (uint32_t)(canvas_h / 2);
	switch (slap_step) {
	case 0: {
		if (!slap_pending)
			return 0;
		slap_pending--;
		const int x0 = (int)rd(scene + SLAP_X0), x1 = (int)rd(scene + SLAP_X1);
		const int left = x0 > 1 ? x0 - 1 : 1, right = x1 + 1 < canvas_w ? x1 + 1 : canvas_w - 1;
		const int rtl = *(volatile uint8_t *)(uintptr_t)(scene + SLAP_NEXT_RTL) != 0;
		slap_from = rtl ? right : left;
		slap_to = rtl ? left : right;
		CALL(A_ADD_POINTER_EVENT, engine, 0, (uint32_t)slap_from, y, 0, 1);
		break;
	}
	case 1:
		CALL(A_ADD_POINTER_EVENT, engine, 1, (uint32_t)((slap_from + slap_to) / 2), y, 0, 0);
		break;
	case 2:
		CALL(A_ADD_POINTER_EVENT, engine, 1, (uint32_t)slap_to, y, 0, 0);
		break;
	case 3:
		break;   /* held across while the scene checks it */
	default:
		CALL(A_ADD_POINTER_EVENT, engine, 2, (uint32_t)slap_to, y, 0, 1);
		slap_step = 0;
		return 1;
	}
	slap_step++;
	return 1;
}

/* The minigames are made while their SceneGame still draws at 564 points, and
 * two of them keep a size from the canvas they were made in: the slaps' sides
 * (a third of the width) and Donut Dreams' track (the width less 100). They
 * play at 480 points: once, their numbers are made for it. */
#define DONUTS_TRACK    0x17c     /* float: the width the player's donut moves over */

static void minigame_fit(uint32_t scene)
{
	static uint32_t fitted;
	extern int uikit_screen_h_pt;   /* uikit/device.c: the widescreen width */
	const int wide = uikit_screen_h_pt;
	if (scene == fitted || wide <= canvas_w)
		return;
	fitted = scene;
	if (is_scene(scene, VT_SLAP)) {
		volatile int32_t *x0 = (volatile int32_t *)(uintptr_t)(scene + SLAP_X0);
		volatile int32_t *x1 = (volatile int32_t *)(uintptr_t)(scene + SLAP_X1);
		if (*x0 + *x1 == wide) {
			*x0 = canvas_w / 3;
			*x1 = canvas_w - *x0;
		}
	} else if (is_scene(scene, VT_DONUTS)) {
		volatile float *track = (volatile float *)(uintptr_t)(scene + DONUTS_TRACK);
		if (*track > (float)canvas_w - 100.0f)
			*track = (float)canvas_w - 100.0f;
	}
}

/* ---- the accelerometer ------------------------------------------------------------- */

#define PLAYER_STATE_RAGE 0x6d    /* PlayerObject::isRaging */
#define GO_GET_STATE      0x64    /* GameObject vtable: the state */

static uint32_t frame_scene;      /* the current scene, from the frame's sp_process_pointer_events */

/* The phone in landscape, its axes the portrait ones. The game takes the
 * resting pose as tilted 30 degrees towards the player (PlayerInput's
 * ACCELEROMETER_X/Y_THRESHOLD: x -0.5, y 0) and steers from the difference:
 * rage mode (PlayerObject::setDeviceAcceleration: right -y, down -0.5 - x)
 * and Donut Dreams (left / right from y). The d-pad or the left stick tilts
 * the phone as a hand would: right lowers its right side (y below 0), down
 * its near side (x below -0.5). Only there: the rest of the time it rests,
 * as moving with the d-pad would otherwise count as shaking it
 * (PlayerInput::updateAccelerometer); breaking a grip has its own buttons. */
void sp_accel_get_xyz(uint32_t self, float *x, float *y, float *z)
{
	(void)self;
	float dx = 0, dy = 0;
	uint32_t scene = frame_scene, player = 0;
	int tilt = scene && is_scene(scene, VT_DONUTS);
	if (!tilt && scene && is_scene(scene, VT_SCENE_GAME) && (player = rd(scene + GAME_PLAYER)) != 0)
		tilt = (int)VCALL(player, GO_GET_STATE) == PLAYER_STATE_RAGE;
	if (tilt) {
		if (held & (SCE_CTRL_LEFT | SCE_CTRL_RIGHT | SCE_CTRL_UP | SCE_CTRL_DOWN)) {
			direction(&dx, &dy);   /* the d-pad, a unit vector */
		} else {
			dx = stick_x;
			dy = stick_y;
		}
	}
	*x = -0.5f - 0.25f * dy;   /* full speed at 0.25 down (setRageMovement: x 400, y 200, at most 100) */
	*y = -0.5f * dx;
	*z = -sqrtf(fmaxf(0.0f, 1.0f - (*x) * (*x) - (*y) * (*y)));
}

/* ---- menus: a cursor over the touch buttons ------------------------------------------- */

#define A_FLOW_TRIGGER  0x8ef64  /* FlowManager::trigger(event) */
/* FlowManager: the holder of the states' table (its words at +8, 0x16 a
 * state; words 6..21 are its triggers: event | action << 8 | argument << 16) */
#define FLOW_STATES     0x1c
#define STATE_WORDS     0x16
#define STATE_TRIGGERS  6
/* the events FlowManager::trigger plays the back sound for: the back buttons */
#define EV_BACK         0x0d
#define EV_BACK_2       0x19
/* the cutscenes' skip button (SceneGame::processAction 0xf: skip, next page) */
#define EV_SKIP         0x20
/* SceneMenu */
#define MENU_TEXT       0x64     /* TextManager* (the scrolling texts) */
#define MENU_SLIDERS    0xc0     /* Slider*: sound effects, music at +0xc4 (the options) */
#define MENU_LS_DRAG    0x98     /* level select: 0 idle, 1 finger down, 2 dragging, 3 sliding, 4 starting */
#define MENU_LS_LEVEL   0x9c     /* the level shown, 0..5 */
#define MENU_LS_OFFSET  0xa0     /* its offset while it slides (pixels) */
#define LS_LAST_LEVEL   5
#define LS_PAGE         320      /* SceneMenu::levelSelectPointerReleased's page */
#define STATE_LEVEL_SELECT 0x21
#define STATE_TEXT      0x23     /* scrolling texts (SceneMenu::pointerPressed) */
#define STATE_TEXT_2    0x2a
/* TextManager's scrolling text */
#define TM_FINGER       0x178    /* the finger scrolling it, -1: none */
#define TM_OFFSET       0x180    /* 0 at the top, down to +0x154 - +0x158 */
#define TM_SPAN_A       0x154
#define TM_SPAN_B       0x158
/* Slider: +0 its Delegate*, +8 1 while a finger holds it, +0x10 its box
 * (x0, y0, x1, y1), set each time it is drawn */
#define SL_STATE        0x08
#define SL_BOX          0x10
/* Slider::Delegate (VolumeSliderDelegate) vtable slots */
#define SD_GET          0x08
#define SD_SET          0x0c
#define SD_RELEASE      0x10
#define SD_DISABLED     0x14

typedef struct {
	int16_t rect, event, hl1, hl2, extra;
} flow_button;
_Static_assert(sizeof(flow_button) == 10, "FlowManager::Button is 10 bytes");

#define MAX_BUTTONS 24     /* on the screen at once */
#define MAX_RECTS   128    /* the layouts' helper rects */
typedef struct {
	flow_button b;
	uint32_t slider;      /* a Slider instead of a button (b unused), or 0 */
	int x0, y0, x1, y1;   /* where the touch finds it (canvas pixels) */
} menu_button;

static struct {
	uint32_t flow, scene;
	int state, layout, ready;
	int n;
	menu_button btn[MAX_BUTTONS];
	int sel;              /* index into btn, -1: none (touch mode) */
	int last_rect;        /* the rect of the button pressed last, for the next scan */
	int press_state;      /* the state it was pressed in, and when */
	SceUInt64 press_us;
	int cw, ch;           /* the canvas the boxes are in */
} menu = { .sel = -1, .last_rect = -1 };

static void canvas_size(uint32_t engine)
{
	canvas_w = (int)CALL(A_GET_WIDTH, engine);
	canvas_h = (int)CALL(A_GET_HEIGHT, engine);
	if (canvas_w <= 0 || canvas_h <= 0) {
		canvas_w = 480;
		canvas_h = 320;
	}
}

static int is_back(int event) { return event == EV_BACK || event == EV_BACK_2; }

/* the state's trigger for an event, or 0 */
static uint32_t state_trigger(uint32_t flow, int state, int event)
{
	uint32_t h = rd(flow + FLOW_STATES), t = h ? rd(h + 8) : 0;
	if (!t || state < 0)
		return 0;
	for (int k = 0; k < 16; k++) {
		uint32_t w = rd(t + (uint32_t)(state * STATE_WORDS + STATE_TRIGGERS + k) * 4);
		if (w && (int)(w & 0xff) == event)
			return w;
	}
	return 0;
}

static void log_triggers(uint32_t flow, int state)
{
	uint32_t h = rd(flow + FLOW_STATES), t = h ? rd(h + 8) : 0;
	if (!t || state < 0)
		return;
	char line[256];
	int o = 0;
	for (int k = 0; k < 16 && o < (int)sizeof(line) - 16; k++) {
		uint32_t w = rd(t + (uint32_t)(state * STATE_WORDS + STATE_TRIGGERS + k) * 4);
		if (w)
			o += snprintf(line + o, sizeof(line) - o, " %x:%x:%x", (unsigned)(w & 0xff), (unsigned)((w >> 8) & 0xff),
			              (unsigned)(w >> 16));
	}
	line[o] = 0;
	tlog("input: state 0x%x triggers%s", state, o ? line : " none");
}

/* Sliders show their box once drawn: forget it when the state changes */
static void sliders_forget(uint32_t scene)
{
	for (int i = 0; i < 2; i++) {
		uint32_t sl = rd(scene + MENU_SLIDERS + 4 * i);
		if (sl)
			memset((void *)(uintptr_t)(sl + SL_BOX), 0, 16);
	}
}

/* ---- the main menu without GET MORE EA GAMES ------------------------------------------- */

/* LayoutManager2: per layout, its first element (+0x10c) and first vertex
 * (+0xe4) and its animation tracks (+0xf8: a range of +0xa8); elements are
 * a type and its parameters (+0xbc; the parameter count per type at 0xc5630,
 * points or rectangles at 0xc55f4: 5 or 10 vertices), vertices are shorts
 * (+0x80: x, y, x anchor, y anchor, alpha; twice for a rectangle) and tracks
 * are triples (vertex | interpolation << 14, time, value). The main menus
 * (states 0x24 with CONTINUE GAME, 0x25 without: layouts 81 and 82) have a
 * string (type 4) and a touch rectangle (type 1) per item, both sliding in
 * on tracks. GET MORE EA GAMES opens EA's store; the Vita has none. Its
 * string and rectangle move off the screen, and each item below it takes
 * the place of the one above, so the list closes up. */
#define LM_ELEMENTS     0x10c
#define LM_VERTEX_START 0xe4
#define LM_TYPES        0xbc
#define LM_VERTICES     0x80
#define LM_TRACKS       0xa8
#define LM_TRACK_START  0xf8
#define A_LM_KINDS      0xc55f4   /* int per type: 1 a point (5 vertices), 2 a rectangle (10) */
#define A_LM_PARAMS     0xc5630   /* int per type: its parameter count */
#define LE_STRING       4
#define LE_RECT         1
#define STR_GET_MORE    2077      /* "GET MORE EA GAMES" */
#define STATE_MAIN      0x24
#define STATE_MAIN_NEW  0x25
#define MAX_ITEMS       16

#define LM_ARRAY(lm, off) ((int16_t *)(uintptr_t)rd(rd((lm) + (off)) + 8))

typedef struct {
	int v;        /* its first vertex, from the layout's */
	int y, y1;    /* where its top (and a rectangle's bottom) ends up, in points from the top */
	int rect;     /* a string's touch rectangle (an index), or -1 */
} lm_item;

/* the value a vertex ends up with: its last track, or its base */
static int lm_final(const int16_t *base, const uint16_t *tr, int t0, int t1, int vbase, int v)
{
	int value = base[vbase + v], time = -1;
	for (int i = t0; i < t1; i += 3)
		if ((tr[i] & 0x3fff) == v && (int)tr[i + 1] >= time) {
			time = tr[i + 1];
			value = (int16_t)tr[i + 2];
		}
	return value;
}

/* a vertex and its tracks move by d */
static void lm_shift(int16_t *base, uint16_t *tr, int t0, int t1, int vbase, int v, int d)
{
	base[vbase + v] = (int16_t)(base[vbase + v] + d);
	for (int i = t0; i < t1; i += 3)
		if ((tr[i] & 0x3fff) == v)
			tr[i + 2] = (uint16_t)((int16_t)tr[i + 2] + d);
}

static int menu_drop_item(uint32_t lm, int L, int string_id)
{
	const int16_t *E = LM_ARRAY(lm, LM_ELEMENTS), *V = LM_ARRAY(lm, LM_VERTEX_START), *C = LM_ARRAY(lm, LM_TYPES);
	int16_t *B = LM_ARRAY(lm, LM_VERTICES);
	uint16_t *T = (uint16_t *)LM_ARRAY(lm, LM_TRACKS);
	const int16_t *R = LM_ARRAY(lm, LM_TRACK_START);
	const int32_t *kind = (const int32_t *)(uintptr_t)rt(A_LM_KINDS), *npar = (const int32_t *)(uintptr_t)rt(A_LM_PARAMS);
	if (!E || !V || !C || !B || !T || !R || L < 0)
		return 0;
	const int vb = V[L], t0 = R[L], t1 = R[L + 1];
	lm_item str[MAX_ITEMS], rect[MAX_ITEMS];
	int ids[MAX_ITEMS], ns = 0, nr = 0, v = 0;
	for (int i = E[L]; i < E[L + 1];) {
		const int t = C[i];
		if (t < 0 || t > 14)
			return 0;   /* not the layout data this was written for */
		/* a vertex's place on a 320-point canvas: value + anchor * 320 / 256 */
#define LM_ABS(vy) (lm_final(B, T, t0, t1, vb, (vy)) + lm_final(B, T, t0, t1, vb, (vy) + 2) * 320 / 256)
		if (t == LE_STRING && ns < MAX_ITEMS) {
			ids[ns] = C[i + 1];
			str[ns++] = (lm_item){ v, LM_ABS(v + 1), 0, -1 };
		} else if (t == LE_RECT && nr < MAX_ITEMS) {
			rect[nr++] = (lm_item){ v, LM_ABS(v + 1), LM_ABS(v + 6), -1 };
		}
#undef LM_ABS
		v += kind[t] == 1 ? 5 : 10;
		i += 1 + npar[t];
	}
	/* the items top to bottom, each with the rectangle around its text */
	for (int i = 1; i < ns; i++)
		for (int j = i; j > 0 && str[j].y < str[j - 1].y; j--) {
			lm_item s = str[j];
			int id = ids[j];
			str[j] = str[j - 1];
			ids[j] = ids[j - 1];
			str[j - 1] = s;
			ids[j - 1] = id;
		}
	int target = -1;
	for (int i = 0; i < ns; i++) {
		for (int r = 0; r < nr; r++)
			if (rect[r].y <= str[i].y + 6 && rect[r].y1 >= str[i].y)
				str[i].rect = r;
		if (ids[i] == string_id)
			target = i;
	}
	if (target < 0)
		return 0;
	/* down the list: each item into the place of the one above it */
	for (int i = ns - 1; i > target; i--) {
		const int d = str[i - 1].y - str[i].y;
		lm_shift(B, T, t0, t1, vb, str[i].v + 1, d);
		if (str[i].rect >= 0) {
			lm_shift(B, T, t0, t1, vb, rect[str[i].rect].v + 1, d);
			lm_shift(B, T, t0, t1, vb, rect[str[i].rect].v + 6, d);
		}
	}
	/* and the dropped one off the screen, touch rectangle included */
	lm_shift(B, T, t0, t1, vb, str[target].v, -4000);
	if (str[target].rect >= 0) {
		lm_shift(B, T, t0, t1, vb, rect[str[target].rect].v, -4000);
		lm_shift(B, T, t0, t1, vb, rect[str[target].rect].v + 5, -4000);
	}
	return 1;
}

static void menu_trim(uint32_t flow)
{
	static int done;
	uint32_t lm = rd(flow + FLOW_LAYOUTS);
	if (done || !lm)
		return;
	done = 1;
	int n = 0;
	const int states[2] = { STATE_MAIN, STATE_MAIN_NEW };
	for (int k = 0; k < 2; k++)
		n += menu_drop_item(lm, (int)CALL(A_FLOW_LAYOUT, flow, (uint32_t)states[k]), STR_GET_MORE);
	tlog("input: GET MORE EA GAMES taken out of %d main menu layout(s)", n);
}

/* the state's buttons and their boxes, by sampling the layout's helper rects */
static void menu_scan(uint32_t scene, uint32_t flow, int state)
{
	menu.flow = flow;
	menu.scene = scene;
	menu.state = state;
	menu.layout = (int)CALL(A_FLOW_LAYOUT, flow, (uint32_t)state);
	menu.n = 0;
	menu.sel = -1;
	menu.ready = 0;
	menu.cw = canvas_w;
	menu.ch = canvas_h;
	/* where each helper rect is (canvas pixels), sampled every 8 */
	static struct { int x0, y0, x1, y1; } box[MAX_RECTS];
	for (int r = 0; r < MAX_RECTS; r++) {
		box[r].x0 = box[r].y0 = 1 << 20;
		box[r].x1 = box[r].y1 = -(1 << 20);
	}
	uint32_t lm = rd(flow + FLOW_LAYOUTS);
	uint32_t time = CALL(A_FLOW_LAYOUT_TIME, flow, (uint32_t)state);
	const int step = 8;
	for (int y = step / 2; y < canvas_h; y += step)
		for (int x = step / 2; x < canvas_w; x += step) {
			int r = (int)CALL(A_HELPER_RECT_AT, lm, (uint32_t)menu.layout, (uint32_t)x, (uint32_t)y, 0, 0,
			                  (uint32_t)canvas_w, (uint32_t)canvas_h, time);
			if (r < 0 || r >= MAX_RECTS)
				continue;
			if (x - step / 2 < box[r].x0) box[r].x0 = x - step / 2;
			if (y - step / 2 < box[r].y0) box[r].y0 = y - step / 2;
			if (x + step / 2 > box[r].x1) box[r].x1 = x + step / 2;
			if (y + step / 2 > box[r].y1) box[r].y1 = y + step / 2;
		}
	/* the buttons (all the FlowManager's, every state's) whose rect is on the
	 * screen: no touch can reach the others (off screen, or hidden) */
	uint32_t b0 = rd(flow + FLOW_BUTTONS), b1 = rd(flow + FLOW_BUTTONS + 4);
	int nb = b0 && b1 > b0 ? (int)((b1 - b0) / sizeof(flow_button)) : 0;
	for (int i = 0; i < nb && menu.n < MAX_BUTTONS; i++) {
		flow_button fb;
		memcpy(&fb, (const void *)(uintptr_t)(b0 + i * sizeof(flow_button)), sizeof(flow_button));
		if (fb.rect < 0 || fb.rect >= MAX_RECTS || box[fb.rect].x1 < box[fb.rect].x0)
			continue;
		menu_button *m = &menu.btn[menu.n++];
		m->b = fb;
		m->slider = 0;
		m->x0 = box[fb.rect].x0;
		m->y0 = box[fb.rect].y0;
		m->x1 = box[fb.rect].x1;
		m->y1 = box[fb.rect].y1;
	}
	/* the options' volume sliders, when drawn and usable */
	if (is_scene(scene, VT_SCENE_MENU))
		for (int i = 0; i < 2 && menu.n < MAX_BUTTONS; i++) {
			uint32_t sl = rd(scene + MENU_SLIDERS + 4 * i);
			if (!sl)
				continue;
			const int32_t *sb = (const int32_t *)(uintptr_t)(sl + SL_BOX);
			if (sb[2] <= sb[0] || (VCALL(rd(sl), SD_DISABLED) & 0xff))
				continue;
			menu_button *m = &menu.btn[menu.n++];
			memset(&m->b, 0xff, sizeof(m->b));
			m->slider = sl;
			m->x0 = sb[0];
			m->y0 = sb[1];
			m->x1 = sb[2];
			m->y1 = sb[3];
		}
	/* reading order */
	for (int i = 1; i < menu.n; i++)
		for (int j = i; j > 0; j--) {
			menu_button *a = &menu.btn[j - 1], *b = &menu.btn[j];
			int ay = (a->y0 + a->y1) / 2, by = (b->y0 + b->y1) / 2;
			if (by < ay - 4 || (abs(by - ay) <= 4 && b->x0 < a->x0)) {
				menu_button t = *a;
				*a = *b;
				*b = t;
			}
		}
	menu.ready = 1;
	for (int i = 0; i < menu.n; i++)
		tlog("input: state 0x%x layout %d button %d: %s %d event %d highlight %d/%d at %d,%d-%d,%d", state,
		     menu.layout, i, menu.btn[i].slider ? "slider" : "rect", menu.btn[i].slider ? i : menu.btn[i].b.rect,
		     menu.btn[i].b.event, menu.btn[i].b.hl1, menu.btn[i].b.hl2, menu.btn[i].x0, menu.btn[i].y0,
		     menu.btn[i].x1, menu.btn[i].y1);
}

/* where the cursor starts: the first button that does not go back */
static int menu_default(void)
{
	for (int i = 0; i < menu.n; i++)
		if (menu.btn[i].slider || !is_back(menu.btn[i].b.event))
			return i;
	return menu.n ? 0 : -1;
}

/* show the cursor with the game's pressed highlight (a slider: none) */
static void menu_show(void)
{
	uint32_t flow = menu.flow;
	if (menu.sel < 0 || menu.btn[menu.sel].slider) {
		*(volatile uint32_t *)(uintptr_t)(flow + FLOW_BSTATE) = 0;
	} else {
		*(volatile uint32_t *)(uintptr_t)(flow + FLOW_BSTATE) = 1;
		memcpy((void *)(uintptr_t)(flow + FLOW_BUTTON), &menu.btn[menu.sel].b, sizeof(flow_button));
	}
	CALL(A_FLOW_HIGHLIGHT, flow);
}

/* the nearest button from the cursor in direction (dx, dy) */
static int menu_step(int dx, int dy)
{
	if (menu.n == 0)
		return -1;
	if (menu.sel < 0)
		return menu_default();
	const menu_button *c = &menu.btn[menu.sel];
	int cx = (c->x0 + c->x1) / 2, cy = (c->y0 + c->y1) / 2;
	int best = -1, best_score = 1 << 30;
	for (int i = 0; i < menu.n; i++) {
		if (i == menu.sel)
			continue;
		const menu_button *m = &menu.btn[i];
		int mx = (m->x0 + m->x1) / 2, my = (m->y0 + m->y1) / 2;
		int along = (mx - cx) * dx + (my - cy) * dy;
		int across = abs((mx - cx) * dy) + abs((my - cy) * dx);
		if (along <= 0)
			continue;
		int score = along + 2 * across;
		if (score < best_score) {
			best_score = score;
			best = i;
		}
	}
	return best < 0 ? menu.sel : best;
}

/* press the button under the cursor, as a finger lifted from it would */
static void menu_press(void)
{
	menu_show();
	menu.last_rect = menu.btn[menu.sel].b.rect;
	menu.press_state = menu.state;
	menu.press_us = sceKernelGetProcessTimeWide();
	CALL(A_FLOW_RELEASED, menu.flow, 0, 0, 0);
	menu.sel = -1;
	menu.ready = 0;
}

/* back: the state's back button, else its back trigger (no button for it) */
static int menu_back(void)
{
	for (int i = 0; i < menu.n; i++)
		if (!menu.btn[i].slider && is_back(menu.btn[i].b.event)) {
			menu.sel = i;
			menu_press();
			return 1;
		}
	for (int ev = EV_BACK; ev; ev = ev == EV_BACK ? EV_BACK_2 : 0)
		if (state_trigger(menu.flow, menu.state, ev)) {
			CALL(A_FLOW_TRIGGER, menu.flow, (uint32_t)ev);
			menu.sel = -1;
			menu.ready = 0;
			return 1;
		}
	return 0;
}

static int pending_tap;     /* frames until the injected tap's release */

static void tap_center(uint32_t engine)
{
	uint32_t x = (uint32_t)(canvas_w / 2), y = (uint32_t)(canvas_h / 2);
	CALL(A_ADD_POINTER_EVENT, engine, 0, x, y, 0, 1);
	pending_tap = 2;
}

/* directions for the cursor: d-pad and left stick presses, repeated while held */
static uint32_t nav_dirs(void)
{
	static uint32_t last;
	static SceUInt64 next;
	const uint32_t dirs = SCE_CTRL_UP | SCE_CTRL_DOWN | SCE_CTRL_LEFT | SCE_CTRL_RIGHT;
	uint32_t now = held & dirs;
	if (stick_x < -0.6f) now |= SCE_CTRL_LEFT;
	if (stick_x > 0.6f) now |= SCE_CTRL_RIGHT;
	if (stick_y < -0.6f) now |= SCE_CTRL_UP;
	if (stick_y > 0.6f) now |= SCE_CTRL_DOWN;
	now |= pressed & dirs;   /* a press shorter than a frame */
	SceUInt64 t = sceKernelGetProcessTimeWide();
	uint32_t out = now & ~last;
	if (out) {
		next = t + 400000;
	} else if (now && now == last && t >= next) {
		out = now;
		next = t + 110000;
	}
	last = now;
	return out;
}

/* level select: the next or previous level slides in, as after a swipe */
static void level_step(uint32_t scene, int d)
{
	volatile int32_t *drag = (volatile int32_t *)(uintptr_t)(scene + MENU_LS_DRAG);
	volatile int32_t *level = (volatile int32_t *)(uintptr_t)(scene + MENU_LS_LEVEL);
	volatile int32_t *offset = (volatile int32_t *)(uintptr_t)(scene + MENU_LS_OFFSET);
	if (*drag == 1 || *drag == 2 || *drag == 4)
		return;   /* a finger has it, or the level is starting */
	int to = *level + d;
	if (to < 0 || to > LS_LAST_LEVEL)
		return;
	*level = to;
	*offset += d * LS_PAGE;
	*drag = 3;
}

/* the scrolling texts: up and down (d-pad, left stick) */
static void text_scroll(uint32_t scene)
{
	uint32_t tm = rd(scene + MENU_TEXT);
	if (!tm || (int32_t)rd(tm + TM_FINGER) != -1)
		return;
	float v = 0;
	if (held & SCE_CTRL_UP) v += 7;
	if (held & SCE_CTRL_DOWN) v -= 7;
	if (v == 0)
		v = -stick_y * 9;
	if (v == 0)
		return;
	int lo = (int)rd(tm + TM_SPAN_A) - (int)rd(tm + TM_SPAN_B);
	if (lo > 0)
		lo = 0;
	int o = (int)rd(tm + TM_OFFSET) + (int)v;
	*(volatile int32_t *)(uintptr_t)(tm + TM_OFFSET) = o < lo ? lo : o > 0 ? 0 : o;
}

/* a volume slider: a tenth a press */
static void slider_step(uint32_t sl, int d)
{
	uint32_t dg = rd(sl);
	if (!dg || rd(sl + SL_STATE) == 1)
		return;
	union { uint32_t u; float f; } v = { .u = VCALL(dg, SD_GET) };
	float to = roundf(v.f * 10.0f + (float)d) / 10.0f;
	to = to < 0 ? 0 : to > 1 ? 1 : to;
	VCALL(dg, SD_SET, f2u(to));
	VCALL(dg, SD_RELEASE);
}

/* 1 when the state's buttons are all round touch buttons: no highlight of
 * their own (FlowManager draws them pressed only), no slider */
static int round_buttons_only(void)
{
	for (int i = 0; i < menu.n; i++)
		if (menu.btn[i].slider || menu.btn[i].b.hl1 >= 0 || menu.btn[i].b.hl2 >= 0)
			return 0;
	return 1;
}

static void menu_frame(uint32_t engine, uint32_t scene, uint32_t flow, int touched)
{
	int state = (int)CALL(A_FLOW_STATE, flow);
	const int scene_menu = is_scene(scene, VT_SCENE_MENU);
	int keep = -1;   /* the cursor's button (rect) through a scan of the same state */
	if (flow != menu.flow || state != menu.state) {
		menu.flow = flow;
		menu.state = state;
		menu.ready = 0;
		menu.sel = -1;
		menu.n = 0;
		if (scene_menu)
			sliders_forget(scene);
		log_triggers(flow, state);
	} else if (!menu.ready) {
		keep = menu.last_rect;
	}
	if (rd(flow + FLOW_BSTATE) == 3) {
		/* a pressed button blinks, then its event fires: hands off. Only
		 * FlowManager::update counts the blink down, and some states (the
		 * loading screens) never call it: a blink left from the state
		 * before, or older than a second, is over. */
		if (state == menu.press_state && sceKernelGetProcessTimeWide() - menu.press_us < 1000000)
			return;
		*(volatile uint32_t *)(uintptr_t)(flow + FLOW_BSTATE) = 0;
	}
	if (!menu.ready) {
		if (CALL(A_FLOW_IN_TRANSITION, flow) & 0xff)
			return;   /* the layout still moves: look again next frame */
		menu_scan(scene, flow, state);
		menu.sel = menu_default();
		for (int i = 0; keep >= 0 && i < menu.n; i++)
			if (!menu.btn[i].slider && menu.btn[i].b.rect == keep)
				menu.sel = i;
		if (menu.sel >= 0)
			menu_show();
	}
	if (touched && menu.sel >= 0) {   /* a finger: the cursor steps aside */
		menu.sel = -1;
		menu_show();
	}
	uint32_t nav = nav_dirs();
	if (scene_menu && state == STATE_LEVEL_SELECT) {
		int d = (nav & SCE_CTRL_LEFT) || (pressed & SCE_CTRL_LTRIGGER) ? -1
		      : (nav & SCE_CTRL_RIGHT) || (pressed & SCE_CTRL_RTRIGGER) ? 1 : 0;
		if (d)
			level_step(scene, d);
		nav &= ~(SCE_CTRL_LEFT | SCE_CTRL_RIGHT);
	}
	if (scene_menu && (state == STATE_TEXT || state == STATE_TEXT_2)) {
		text_scroll(scene);
		nav &= ~(SCE_CTRL_UP | SCE_CTRL_DOWN);
	}
	if (menu.sel >= 0 && menu.btn[menu.sel].slider && (nav & (SCE_CTRL_LEFT | SCE_CTRL_RIGHT))) {
		slider_step(menu.btn[menu.sel].slider, nav & SCE_CTRL_LEFT ? -1 : 1);
		nav &= ~(SCE_CTRL_LEFT | SCE_CTRL_RIGHT);
	}
	int dx = 0, dy = 0;
	if (nav & SCE_CTRL_LEFT) dx = -1;
	else if (nav & SCE_CTRL_RIGHT) dx = 1;
	else if (nav & SCE_CTRL_UP) dy = -1;
	else if (nav & SCE_CTRL_DOWN) dy = 1;
	if ((dx || dy) && menu.n && !round_buttons_only()) {
		menu.sel = menu_step(dx, dy);
		menu_show();
	}
	if (pressed & btn_enter) {
		if (menu.n && menu.sel < 0) {
			menu.sel = menu_default();   /* after a touch, the first press shows the cursor */
			menu_show();
		} else if (menu.sel >= 0) {
			if (!menu.btn[menu.sel].slider)
				menu_press();
		} else {
			tap_center(engine);
		}
	} else if (pressed & btn_back) {
		menu_back();
	} else if ((pressed & SCE_CTRL_START) && is_scene(scene, VT_SCENE_GAME) && state == STATE_PAUSE) {
		menu_back();   /* Start again: back to the game */
	} else if ((pressed & SCE_CTRL_START) && state_trigger(flow, state, EV_SKIP)) {
		CALL(A_FLOW_TRIGGER, flow, EV_SKIP);   /* the cutscenes' skip button */
	}
}

/* gl/gles.c, over each frame: a frame around the cursor's button when the
 * game has no highlight of its own for it (a slider, a round button among
 * the items of a menu). None where the state has only round buttons (the
 * level select, NEW GAME's question, level complete, the story): each shows
 * its Vita button, Cross presses the one that goes on and Circle the one
 * that goes back, and the cursor does not move there (menu_frame). */
void gles_overlay_hook(void)
{
	int sel = menu.sel;
	if (!menu.ready || sel < 0 || sel >= menu.n || menu.cw <= 0 || menu.ch <= 0)
		return;
	if (round_buttons_only())
		return;
	const menu_button *m = &menu.btn[sel];
	if (!m->slider && (m->b.hl1 >= 0 || m->b.hl2 >= 0))
		return;
	float r[4];
	gles_picture_rect(r);
	const float kx = r[2] / (float)menu.cw, ky = r[3] / (float)menu.ch;
	float x0 = r[0] + (float)m->x0 * kx, y0 = r[1] + (float)m->y0 * ky;
	float x1 = r[0] + (float)m->x1 * kx, y1 = r[1] + (float)m->y1 * ky;
	const float t = 4.0f;
	float bars[4][8] = {
		{ x0 - t, y0 - t, x1 + t, y0 - t, x0 - t, y0, x1 + t, y0 },   /* top */
		{ x0 - t, y1, x1 + t, y1, x0 - t, y1 + t, x1 + t, y1 + t },   /* bottom */
		{ x0 - t, y0, x0, y0, x0 - t, y1, x0, y1 },                   /* left */
		{ x1, y0, x1 + t, y0, x1, y1, x1 + t, y1 },                   /* right */
	};
	const float pulse = 0.75f + 0.25f * sinf((float)(sceKernelGetProcessTimeWide() % 1000000) * 6.2831853e-6f);
	const uint8_t col[4] = { 255, 217, 26, (uint8_t)(pulse * 255.0f + 0.5f) };
	gfx_begin_overlay();
	for (int i = 0; i < 4; i++)
		gfx_quad_px(bars[i], NULL, 0, col);
}

/* ---- the bosses' scenes in the middle of a fight ------------------------------------------ */

/* A boss starts a scene of its own (SceneGame::miniCutsceneStart: flow state
 * 0x37, Homer frozen), walks somewhere, then shows a text and waits for it to
 * be read before it lets Homer go (BossObjectChiefWiggum::update...). The
 * skip button's event (0x20, SceneGame::processAction 0xf) turns the text's
 * pages while one shows (+0x265), but before that it ends the scene for the
 * flow only (SceneGame::miniCutsceneEnd pops the state): the boss then shows
 * its text where nobody can turn it, and stays waiting with Homer frozen.
 * So here the buttons only turn the pages; the scene plays out by itself. */
#define STATE_MINI_CUTSCENE 0x37
#define GAME_TEXT_SHOWN     0x265     /* byte: a text box of a scene shows */

static void mini_cutscene_frame(uint32_t flow, uint32_t scene)
{
	menu.flow = 0;   /* no cursor here (the skip button would be under it) */
	if ((pressed & (btn_enter | SCE_CTRL_START)) && *(volatile uint8_t *)(uintptr_t)(scene + GAME_TEXT_SHOWN))
		CALL(A_FLOW_TRIGGER, flow, EV_SKIP);
}

/* ---- the story at a new game ---------------------------------------------------------- */

/* SceneMenu's states 0x14 on: pictures that go on by themselves when their
 * animation ends (event 0xa), and texts that wait for a touch anywhere
 * (FlowManager::buttonPointerReleased off the buttons: event 1). The skip
 * button (event 0x20, SceneMenu::processAction 0x11) starts the first level.
 * The cursor's menu waits for the animations, so here Cross goes on at once,
 * as a touch would (a picture too), and Start skips the story. */
#define EV_TOUCH        0x01
#define EV_ANIM_DONE    0x0a
#define ACT_SKIP_STORY  0x11

static int story_state(uint32_t flow, int state)
{
	const uint32_t w = state_trigger(flow, state, EV_SKIP);
	return w && ((w >> 8) & 0xff) == ACT_SKIP_STORY;
}

static void story_frame(uint32_t flow, int state)
{
	menu.flow = 0;   /* no cursor (the skip button shows its Start) */
	if (pressed & SCE_CTRL_START) {
		CALL(A_FLOW_TRIGGER, flow, EV_SKIP);
	} else if (pressed & btn_enter) {
		const int ev = state_trigger(flow, state, EV_TOUCH) ? EV_TOUCH
		             : state_trigger(flow, state, EV_ANIM_DONE) ? EV_ANIM_DONE : 0;
		if (ev)
			CALL(A_FLOW_TRIGGER, flow, (uint32_t)ev);
	}
}

/* ---- AppEngine::processPointerEvents --------------------------------------------- */

static int show_touch;

void sp_process_pointer_events(uint32_t engine)
{
	read_pad();
	canvas_size(engine);
	uint32_t scene = CALL(A_GET_CURRENT_SCENE, engine);
	frame_scene = scene;
	if (scene)
		minigame_fit(scene);
	uint32_t n = rd(engine + ENG_NEVENTS);
	int touched = 0;
	for (uint32_t i = 0; i < n; i++)
		if (rd(engine + ENG_EVENTS + i * 20) == 0)
			touched = 1;
	if (pending_tap && --pending_tap == 0) {
		CALL(A_ADD_POINTER_EVENT, engine, 2, (uint32_t)(canvas_w / 2), (uint32_t)(canvas_h / 2), 0, 1);
		n = rd(engine + ENG_NEVENTS);
	}
	if (scene && rd(engine + ENG_POPUP) == 1 && (pressed & (btn_enter | btn_back))) {
		CALL(A_DISMISS_POPUP, engine);
	} else if (scene && is_scene(scene, VT_SCENE_GAME)) {
		scenery_behind(scene);
		uint32_t flow = rd(scene + SCENE_FLOW);
		int state = flow ? (int)CALL(A_FLOW_STATE, flow) : -1;
		if (state == STATE_PLAY) {
			menu.flow = 0;
			play_frame(scene, flow);
		} else if (flow) {
			if (moving) {
				moving = 0;
				move_bits = 0;
			}
			if (state == STATE_MINI_CUTSCENE)
				mini_cutscene_frame(flow, scene);
			else
				menu_frame(engine, scene, flow, touched);
		}
	} else if (scene && is_scene(scene, VT_BALLOONS)) {
		uint32_t flow = rd(scene + SCENE_FLOW);
		if (flow && (int)CALL(A_FLOW_STATE, flow) == STATE_PLAY)
			balloons_frame(scene);
		else if (flow)
			menu_frame(engine, scene, flow, touched);
	} else if (scene && is_scene(scene, VT_SLAP)) {
		uint32_t flow = rd(scene + SCENE_FLOW);
		if (!slap_frame(engine, scene) && flow && rd(scene + SLAP_STATE) != 1)
			menu_frame(engine, scene, flow, touched);
	} else if (scene) {
		uint32_t flow = rd(scene + SCENE_FLOW);
		const int state = flow ? (int)CALL(A_FLOW_STATE, flow) : -1;
		if (flow && is_scene(scene, VT_SCENE_MENU))
			menu_trim(flow);
		if (flow && is_scene(scene, VT_SCENE_MENU) && story_state(flow, state))
			story_frame(flow, state);
		else if (flow)
			menu_frame(engine, scene, flow, touched);
	}

	/* the original: hand the queued touches to the current scene, the ones
	 * the buttons added above (tap_center, the slaps) included */
	n = rd(engine + ENG_NEVENTS);
	if (scene) {
		for (uint32_t i = 0; i < n; i++) {
			const uint32_t *e = (const uint32_t *)(uintptr_t)(engine + ENG_EVENTS + i * 20);
			if (rd(engine + ENG_POPUP) == 0) {
				if (e[0] == 1)
					VCALL(scene, 0xa0, e[1], e[2], e[3]);
				else if (e[0] == 2)
					VCALL(scene, 0xa8, e[1], e[2], e[3]);
				else if (e[0] == 0)
					VCALL(scene, 0xa4, e[1], e[2], e[3], e[4]);
			} else if (e[0] == 0 && rd(engine + ENG_POPUP) == 1) {
				CALL(A_DISMISS_POPUP, engine);
			}
		}
	}
	*(volatile uint32_t *)(uintptr_t)(engine + ENG_NEVENTS) = 0;
}

/* PlayerInput::render: the touch joystick and buttons are not drawn */
void sp_player_input_render(uint32_t self, uint32_t g)
{
	(void)self;
	(void)g;
}

/* ---- install ------------------------------------------------------------------------ */

/* An ARM function of the image jumps to a host function with the same
 * arguments: its first two words become `ldr pc, [pc, #-4]` and the address.
 * `first`: its first instruction in the 1.1.43 build. */
int simpsons_redirect(uint32_t link, uint32_t first, void *fn, const char *name)
{
	uint32_t *p = (uint32_t *)(uintptr_t)rt(link);
	if (p[0] != first) {
		tlog("simpsons: %s is not the expected code (0x%08x): not changed", name, (unsigned)p[0]);
		return -1;
	}
	const uint32_t patch[2] = { 0xe51ff004u, (uint32_t)(uintptr_t)fn };
	kuKernelCpuUnrestrictedMemcpy(p, patch, sizeof(patch));
	kuKernelFlushCaches(p, sizeof(patch));
	return 0;
}

void simpsons_input_install(void)
{
	SceCtrlData c;
	sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
	sceCtrlPeekBufferPositive(0, &c, 1);
	int eb = SCE_SYSTEM_PARAM_ENTER_BUTTON_CROSS;
	if (sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_ENTER_BUTTON, &eb) >= 0 && eb == SCE_SYSTEM_PARAM_ENTER_BUTTON_CIRCLE) {
		enter_circle = 1;
		btn_enter = SCE_CTRL_CIRCLE;
		btn_back = SCE_CTRL_CROSS;
	}
	show_touch = simpsons_conf("showtouch", 0);
	int ok = simpsons_redirect(A_PROCESS_POINTER_EVENTS, 0xe92d40f0u, sp_process_pointer_events, "processPointerEvents") == 0;
	if (!show_touch)
		ok &= simpsons_redirect(A_INPUT_RENDER, 0xe92d40f0u, sp_player_input_render, "PlayerInput::render") == 0;
	ok &= simpsons_redirect(A_ACCEL_GET_XYZ, 0xe590c018u, sp_accel_get_xyz, "AccelerometerIPhone::getXYZ") == 0;
	tlog("input: Vita buttons %s%s; enter button %s", ok ? "on" : "partly on",
	     show_touch ? " (touch controls shown)" : "", enter_circle ? "circle" : "cross");
}
