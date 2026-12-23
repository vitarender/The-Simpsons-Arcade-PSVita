/*
 * UITouch and UIEvent dispatch fed by the PS Vita front touchscreen.
 */
#include <psp2/ctrl.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "alert.h"
#include "foundation/runloop.h"
#include "gl/gles.h"         /* gles_screen_to_drawable, gles_picture_rect */
#include "input.h"
#include "log.h"
#include "uikit.h"

enum { PH_BEGAN, PH_MOVED, PH_STATIONARY, PH_ENDED, PH_CANCELLED };

static const char *const HANDLER[5] = {
	"touchesBegan:withEvent:", "touchesMoved:withEvent:", NULL, "touchesEnded:withEvent:", "touchesCancelled:withEvent:",
};

#define TAP_INTERVAL 0.35        /* seconds: UIKit's multi-tap limits */
#define TAP_DISTANCE 45.0f       /* points */
#define VIEW_W_PT 480.0f         /* the game view (landscape root view), until it has bounds */
#define VIEW_H_PT 320.0f
#define PICTURE_W_PT 480.0f      /* landscape picture size in points */
#define PICTURE_H_PT 320.0f
#define MAX_WINDOWS 16
#define MAX_ACTIVE 32

/* ---- touches ---------------------------------------------------------------------- */

typedef struct {
	uint32_t hid;              /* host id */
	id view;                   /* the hit view (retained) */
	id window;
	id lview;                  /* the game view the host point is in (retained) */
	int phase;
	double timestamp;
	unsigned taps;
	CGPoint wpt, pwpt;         /* in the window's coordinates (now, previous) */
	CGPoint local, plocal;     /* in lview's coordinates, exactly as given */
} touch_st;

typedef struct {
	uint32_t hid;
	id touch;                  /* +1, owned here until the end of its last delivery */
} active_rec;

static active_rec active[MAX_ACTIVE];
static int nactive;
static uint32_t ignored[MAX_ACTIVE];   /* host ids dropped at 'began' */
static int nignored;
static id the_event;                   /* the UITouchesEvent, reused for every touch event as UIKit does */
static double event_ts, last_ts;
static struct { int valid; double ts; float x, y; unsigned count; } last_tap;

static touch_st *TS(id t) { return objc_state(t); }

static id event_obj(void)
{
	if (!the_event) {
		the_event = objc_alloc(CLS("UITouchesEvent"));
		objc_make_immortal(the_event);
	}
	return the_event;
}

static int active_find(uint32_t hid)
{
	for (int i = 0; i < nactive; i++)
		if (active[i].hid == hid)
			return i;
	return -1;
}

static void active_del(uint32_t hid)
{
	int i = active_find(hid);
	if (i < 0)
		return;
	memmove(active + i, active + i + 1, (nactive - i - 1) * sizeof(active[0]));
	nactive--;
}

static int ignored_has(uint32_t hid)
{
	for (int i = 0; i < nignored; i++)
		if (ignored[i] == hid)
			return 1;
	return 0;
}

static void ignored_del(uint32_t hid)
{
	for (int i = 0; i < nignored; i++)
		if (ignored[i] == hid) {
			ignored[i] = ignored[--nignored];
			return;
		}
}

static void ignored_add(uint32_t hid)
{
	if (ignored_has(hid))
		return;
	if (nignored == MAX_ACTIVE)
		ignored_del(ignored[0]);
	ignored[nignored++] = hid;
}

/* NSSet of touches (+0) */
static id touch_set(const id *v, int n)
{
	id set = MSG(CLS("NSMutableSet"), S("setWithCapacity:"), (uint32_t)n);
	for (int i = 0; i < n; i++)
		MSG(set, S("addObject:"), v[i]);
	return set;
}

/* the view whose coordinate space the host uses: the key window's root view
 * controller's view (not loaded here), else the window */
static id game_view(void)
{
	id w = UIAPP.key_window;
	if (!w)
		return 0;
	id vc = MSG(w, S("rootViewController")), v = 0;
	if (vc && (!objc_responds(vc, S("isViewLoaded")) || (MSG(vc, S("isViewLoaded")) & 0xff)))
		v = MSG(vc, S("view"));
	if (!v) {
		/* when no view controller is set, use the window's first subview, the
		 * EAGLView turned to landscape by its transform, is the game view */
		id subs = MSG(w, S("subviews"));
		if (subs && MSG(subs, S("count")))
			v = MSG(subs, S("objectAtIndex:"), 0);
	}
	return v ? v : w;
}

/* visible windows, front to back (higher level first, then the most recently ordered front) */
static int touch_windows(id *out)
{
	float level[MAX_WINDOWS];
	int n = 0;
	for (int i = UIAPP.nwindows - 1; i >= 0 && n < MAX_WINDOWS; i--) {
		id w = UIAPP.windows[i];
		if (MSG(w, S("isHidden")) & 0xff)
			continue;
		float l = MSGF(w, S("windowLevel"));
		int k = n++;
		for (; k > 0 && level[k - 1] < l; k--) {   /* stable: front-most first within a level */
			out[k] = out[k - 1];
			level[k] = level[k - 1];
		}
		out[k] = w;
		level[k] = l;
	}
	return n;
}

static int is_yes(id obj, SEL sel) { return (MSG(obj, sel) & 0xff) != 0; }

static int blocked(id hit, id win)
{
	for (int i = 0; i < nactive; i++) {
		touch_st *s = TS(active[i].touch);
		if (!s || s->window != win)
			continue;
		if (s->view == hit && !is_yes(hit, S("isMultipleTouchEnabled")))
			return 1;
		if (s->view != hit && (is_yes(s->view, S("isExclusiveTouch")) || is_yes(hit, S("isExclusiveTouch"))))
			return 1;
	}
	return 0;
}

static CGPoint location(id t, id v, int prev)
{
	touch_st *s = TS(t);
	CGPoint r = { 0, 0 };
	if (!s)
		return r;
	if (v && v == s->lview)
		return prev ? s->plocal : s->local;
	CGPoint wp = prev ? s->pwpt : s->wpt;
	if (!v)
		return wp;
	MSG_STRET(&r, v, S("convertPoint:fromView:"), W_POINT(wp), s->window);
	return r;
}

/* ---- delivery ------------------------------------------------------------------------ */

typedef struct {
	int ph;
	uint32_t hid;
	float x, y;                /* game-view points */
	double ts;
	int started;
} change;

static change *last_change;    /* the newest queued change, for coalescing moves */

static void deliver(change *c)
{
	id ev = event_obj();
	int idx = active_find(c->hid);
	id t = idx >= 0 ? active[idx].touch : 0;
	if (c->ph == PH_BEGAN && t) {
		objc_warn_once("touchtwice", "uikit: a touch began twice; treated as a move");
		c->ph = PH_MOVED;
	}
	CGPoint p = { c->x, c->y };
	touch_st *s;
	if (c->ph == PH_BEGAN) {
		ignored_del(c->hid);
		id gv = game_view();
		if (!gv || UIAPP.ignoring > 0 || nactive == MAX_ACTIVE) {
			ignored_add(c->hid);
			return;
		}
		id wins[MAX_WINDOWS], hit = 0, win = 0;
		CGPoint wp = { 0, 0 };
		int nw = touch_windows(wins);
		for (int i = 0; i < nw; i++) {
			MSG_STRET(&wp, gv, S("convertPoint:toView:"), W_POINT(p), wins[i]);
			hit = MSG(wins[i], S("hitTest:withEvent:"), W_POINT(wp), ev);
			if (hit) {
				win = wins[i];
				break;
			}
		}
		if (!hit || blocked(hit, win)) {
			ignored_add(c->hid);
			return;
		}
		unsigned taps = 1;
		if (last_tap.valid && c->ts - last_tap.ts < TAP_INTERVAL && hypotf(wp.x - last_tap.x, wp.y - last_tap.y) < TAP_DISTANCE)
			taps = last_tap.count + 1;
		t = objc_alloc(CLS("UITouch"));
		s = calloc(1, sizeof(*s));
		s->hid = c->hid;
		s->view = objc_retain(hit);
		s->window = win;
		s->lview = objc_retain(gv);
		s->phase = PH_BEGAN;
		s->timestamp = c->ts;
		s->taps = taps;
		s->wpt = s->pwpt = wp;
		s->local = s->plocal = p;
		objc_set_state(t, s, free);
		active[nactive].hid = c->hid;
		active[nactive++].touch = t;
	} else {
		if (ignored_has(c->hid)) {
			if (c->ph >= PH_ENDED)
				ignored_del(c->hid);
			return;
		}
		if (!t)
			return;
		s = TS(t);
		s->pwpt = s->wpt;
		s->plocal = s->local;
		CGPoint wp;
		MSG_STRET(&wp, s->lview, S("convertPoint:toView:"), W_POINT(p), s->window);
		s->wpt = wp;
		s->local = p;
		s->phase = c->ph;
		s->timestamp = c->ts;
	}
	for (int i = 0; i < nactive; i++)
		if (active[i].hid != c->hid && TS(active[i].touch))
			TS(active[i].touch)->phase = PH_STATIONARY;
	event_ts = c->ts;
	MSG(s->view, sel_get(HANDLER[c->ph]), touch_set(&t, 1), ev);
	if (c->ph >= PH_ENDED) {
		active_del(c->hid);
		if (c->ph == PH_ENDED) {
			last_tap.valid = 1;
			last_tap.ts = c->ts;
			last_tap.x = s->wpt.x;
			last_tap.y = s->wpt.y;
			last_tap.count = s->taps;
		}
		objc_release(t);
	}
}

static void touch_event(void *arg)
{
	change *c = arg;
	c->started = 1;
	if (last_change == c)
		last_change = NULL;
	deliver(c);
	free(c);
}

/* dispatch one touch event (phase, id, x, y) */
static void touch(int ph, uint32_t hid, float x, float y, double now_ms)
{
	double ts = now_ms / 1000.0;
	if (ts < last_ts + 1e-6)
		ts = last_ts + 1e-6;
	last_ts = ts;
	if (ph == PH_MOVED && last_change && !last_change->started && last_change->ph == PH_MOVED && last_change->hid == hid) {
		last_change->x = x;
		last_change->y = y;
		last_change->ts = ts;
		return;
	}
	change *c = calloc(1, sizeof(*c));
	c->ph = ph;
	c->hid = hid;
	c->x = x;
	c->y = y;
	c->ts = ts;
	last_change = c;
	rl_post(touch_event, c);
}

/* ---- the front panel ------------------------------------------------------------------ */

typedef struct {
	int used, vid;             /* the panel's report id */
	int game;                  /* delivered to the game (else swallowed by an alert until it lifts) */
	uint32_t hid;
	float x, y;                /* game-view points */
} finger;

static finger fingers[MAX_TOUCH];
static uint32_t next_hid;
static int input_ready;

static float clampf(float v, float hi) { return v < 0 ? 0 : v > hi ? hi : v; }

/* The game view's size in points (its bounds), for this frame's fingers. */
static void view_size(float *w, float *h)
{
	*w = VIEW_W_PT;
	*h = VIEW_H_PT;
	id gv = game_view();
	if (!gv)
		return;
	CGRect b;
	MSG_STRET(&b, gv, S("bounds"));
	if (b.size.width > 0 && b.size.height > 0) {
		*w = b.size.width;
		*h = b.size.height;
	}
}

/* A screen pixel as a game-view point, through the picture gl/gles.c shows. */
static void view_point(const touch_point *r, float vw, float vh, float *x, float *y)
{
	float u, v;
	if (r->id >= TOUCH_ID_FREE && gles_screen_to_drawable_free) {
		gles_screen_to_drawable_free(r->x, r->y, &u, &v);   /* may be off the picture */
		*x = u * vw;
		*y = v * vh;
		return;
	}
	gles_screen_to_drawable(r->x, r->y, &u, &v);   /* outside the picture: its edge */
	*x = clampf(u * vw, vw - 0.01f);
	*y = clampf(v * vh, vh - 0.01f);
}

void uikit_input_frame(double now_ms)
{
	if (!input_ready) {
		input_init();
		input_ready = 1;
	}
	input_state in;
	input_poll(&in);
	int alert = alert_overlay_active();
	if (uikit_game_input)      /* the game's buttons (services/mvc2_input.c); may add virtual fingers */
		uikit_game_input(&in, now_ms, alert);
	input_state mine = in;     /* what the alert gets: the buttons and the fingers that are not the game's */
	mine.ntouch = 0;

	/* lifted fingers end */
	for (int i = 0; i < MAX_TOUCH; i++) {
		finger *f = &fingers[i];
		if (!f->used)
			continue;
		int present = 0;
		for (int k = 0; k < in.ntouch; k++)
			if (in.touch[k].id == f->vid)
				present = 1;
		if (present)
			continue;
		if (f->game)
			touch(PH_ENDED, f->hid, f->x, f->y, now_ms);
		f->used = 0;
	}
	/* new fingers begin, moving ones move */
	float vw = VIEW_W_PT, vh = VIEW_H_PT;
	if (in.ntouch)
		view_size(&vw, &vh);
	for (int k = 0; k < in.ntouch; k++) {
		const touch_point *r = &in.touch[k];
		float x, y;
		view_point(r, vw, vh, &x, &y);
		finger *f = NULL;
		for (int i = 0; i < MAX_TOUCH; i++)
			if (fingers[i].used && fingers[i].vid == r->id)
				f = &fingers[i];
		if (f) {
			if (f->game && (x != f->x || y != f->y))
				touch(PH_MOVED, f->hid, x, y, now_ms);
		} else {
			for (int i = 0; i < MAX_TOUCH && !f; i++)
				if (!fingers[i].used)
					f = &fingers[i];
			if (!f)
				continue;
			f->used = 1;
			f->vid = r->id;
			f->hid = ++next_hid;
			f->game = !alert;
			if (f->game)
				touch(PH_BEGAN, f->hid, x, y, now_ms);
		}
		f->x = x;
		f->y = y;
		if (!f->game)
			mine.touch[mine.ntouch++] = *r;
	}
	if (alert)
		alert_overlay_input(&mine);
}

/* ---- UIEvent ------------------------------------------------------------------------- */

static id touches_where(id view, id window, int all)
{
	id v[MAX_ACTIVE];
	int n = 0;
	for (int i = 0; i < nactive; i++) {
		touch_st *s = TS(active[i].touch);
		if (all || (s && ((view && s->view == view) || (window && s->window == window))))
			v[n++] = active[i].touch;
	}
	return touch_set(v, n);
}

id ev_m_all_touches(id self, SEL _cmd) { (void)self; (void)_cmd; return touches_where(0, 0, 1); }
id ev_m_touches_for_view(id self, SEL _cmd, id v) { (void)self; (void)_cmd; return touches_where(v, 0, 0); }
id ev_m_touches_for_window(id self, SEL _cmd, id w) { (void)self; (void)_cmd; return touches_where(0, w, 0); }
id ev_m_touches_for_gesture(id self, SEL _cmd, id g) { (void)self; (void)_cmd; (void)g; return touch_set(NULL, 0); }
double ev_m_timestamp(id self, SEL _cmd) { (void)_cmd; return self && self == the_event ? event_ts : 0; }
int ev_m_zero(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }   /* type UIEventTypeTouches, subtype */

/* -[UIWindow sendEvent:] / -[UIApplication sendEvent:] sent by guest code:
 * redeliver the live touches (of `window`, or all for nil) */
void ev_m_send_to_window(id self, SEL _cmd, id window)
{
	(void)_cmd;
	if (!the_event || self != the_event)
		return;
	id list[MAX_ACTIVE];
	int n = nactive;
	for (int i = 0; i < n; i++)
		list[i] = objc_retain(active[i].touch);
	for (int i = 0; i < n; i++) {
		touch_st *s = TS(list[i]);
		if (!s || (window && s->window != window) || !HANDLER[s->phase])
			continue;
		MSG(s->view, sel_get(HANDLER[s->phase]), touch_set(&list[i], 1), self);
	}
	for (int i = 0; i < n; i++)
		objc_release(list[i]);
}

/* ---- UITouch ------------------------------------------------------------------------- */

CGPoint touch_m_location(id self, SEL _cmd, id v) { (void)_cmd; return location(self, v, 0); }
CGPoint touch_m_prev_location(id self, SEL _cmd, id v) { (void)_cmd; return location(self, v, 1); }
int touch_m_phase(id self, SEL _cmd) { (void)_cmd; return TS(self) ? TS(self)->phase : 0; }
double touch_m_timestamp(id self, SEL _cmd) { (void)_cmd; return TS(self) ? TS(self)->timestamp : 0; }
unsigned int touch_m_tap_count(id self, SEL _cmd) { (void)_cmd; return TS(self) ? TS(self)->taps : 0; }
id touch_m_view(id self, SEL _cmd) { (void)_cmd; return TS(self) ? TS(self)->view : 0; }
id touch_m_window(id self, SEL _cmd) { (void)_cmd; return TS(self) ? TS(self)->window : 0; }
id touch_m_nil(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }   /* gestureRecognizers */

void touch_m_dealloc(id self, SEL _cmd)
{
	touch_st *s = TS(self);
	if (s) {
		id view = s->view, lview = s->lview;
		s->view = s->lview = 0;
		objc_release(view);
		objc_release(lview);
	}
	SUPER("UITouch", self, _cmd);
}
