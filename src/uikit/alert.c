/*
 * UIAlertView and UIActionSheet HLE with on-screen Vita overlay.
 */
#include <psp2/ctrl.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sys/hle_lock.h"
#include "alert.h"
#include "font.h"
#include "foundation/runloop.h"
#include "gfx.h"
#include "log.h"
#include "uikit.h"

/* ---- alert state (side table) --------------------------------------------------- */

typedef struct alert_st {
	id obj;
	struct alert_st *next;
	id title, message;            /* copies (owned) */
	id delegate;                  /* not retained (assign) */
	id *buttons;                  /* copied titles (owned); nil for a nil title */
	int nbuttons, cap;
	int cancel, first_other, destructive, style;
	int visible, queued;
	uint32_t token;
} alert_st;

static alert_st *alerts;

/* the state of an alert, made on first use (also for alerts never -init'ed) */
static alert_st *AS(id a)
{
	for (alert_st *s = alerts; s; s = s->next)
		if (s->obj == a)
			return s;
	alert_st *s = calloc(1, sizeof(*s));
	s->obj = a;
	s->cancel = s->first_other = s->destructive = -1;
	s->next = alerts;
	alerts = s;
	return s;
}

static void free_state(id a)
{
	for (alert_st **pp = &alerts; *pp; pp = &(*pp)->next)
		if ((*pp)->obj == a) {
			alert_st *s = *pp;
			*pp = s->next;
			objc_release(s->title);
			objc_release(s->message);
			for (int i = 0; i < s->nbuttons; i++)
				objc_release(s->buttons[i]);
			free(s->buttons);
			free(s);
			return;
		}
}

static id copy_str(id o) { return o ? MSG(o, S("copy")) : 0; }

static void set_copy(id *slot, id v)
{
	id old = *slot;
	*slot = copy_str(v);
	objc_release(old);
}

static int add_button(alert_st *s, id title)
{
	if (s->nbuttons == s->cap) {
		s->cap = s->cap ? s->cap * 2 : 4;
		s->buttons = realloc(s->buttons, s->cap * sizeof(id));
	}
	s->buttons[s->nbuttons++] = copy_str(title);
	return s->nbuttons - 1;
}

/* otherButtonTitles: `first`, then the nil-terminated words at va */
static void add_others(alert_st *s, id first, const uint32_t *va)
{
	if (!first)
		return;
	int i = add_button(s, first);
	if (s->first_other < 0)
		s->first_other = i;
	for (int k = 0; k < 256 && va[k]; k++)
		add_button(s, va[k]);
}

/* ---- presentation queue --------------------------------------------------------- */

typedef struct {
	const char *kind, *clicked, *will, *did, *will_present, *did_present;
} alert_names;

static const alert_names ALERT_NAMES = {
	"UIAlertView", "alertView:clickedButtonAtIndex:", "alertView:willDismissWithButtonIndex:",
	"alertView:didDismissWithButtonIndex:", "willPresentAlertView:", "didPresentAlertView:",
};
static const alert_names SHEET_NAMES = {
	"UIActionSheet", "actionSheet:clickedButtonAtIndex:", "actionSheet:willDismissWithButtonIndex:",
	"actionSheet:didDismissWithButtonIndex:", "willPresentActionSheet:", "didPresentActionSheet:",
};

static const alert_names *names_of(id a) { return objc_is_kind(a, CLS("UIActionSheet")) ? &SHEET_NAMES : &ALERT_NAMES; }

/* [d name a] or [d name a index] when the delegate responds (a freed delegate
 * has isa 0 and responds to nothing) */
static void send_if(id d, const char *name, id a, int index, int with_index)
{
	SEL sel = sel_get(name);
	if (!d || !objc_responds(d, sel))
		return;
	if (with_index)
		MSG(d, sel, a, (uint32_t)index);
	else
		MSG(d, sel, a);
}

static id *queue;          /* retained alerts waiting to be shown */
static int nqueue, cap_queue;
static id showing;         /* the alert on screen until its dismissal callout ran */

static void present(id a, alert_st *s, uint32_t token);
static void overlay_close(id a, uint32_t token);

static void presented(void *arg)
{
	id a = (id)(uintptr_t)arg;
	const alert_names *N = names_of(a);
	send_if(AS(a)->delegate, N->will_present, a, 0, 0);
	send_if(AS(a)->delegate, N->did_present, a, 0, 0);
}

static void next(void)
{
	if (showing || !nqueue)
		return;
	id a = queue[0];
	memmove(queue, queue + 1, (nqueue - 1) * sizeof(id));
	nqueue--;
	alert_st *s = AS(a);
	showing = a;
	s->queued = 0;
	s->visible = 1;
	uint32_t token = ++s->token;
	rl_post(presented, (void *)(uintptr_t)a);
	present(a, s, token);
}

static void show(id a)
{
	alert_st *s = AS(a);
	if (s->visible || s->queued)
		return;
	objc_retain(a);
	s->queued = 1;
	if (nqueue == cap_queue) {
		cap_queue = cap_queue ? cap_queue * 2 : 4;
		queue = realloc(queue, cap_queue * sizeof(id));
	}
	queue[nqueue++] = a;
	next();
}

typedef struct {
	id a;
	int index, clicked;
} dismissal;

static void dismissed(void *arg)
{
	dismissal d = *(dismissal *)arg;
	free(arg);
	const alert_names *N = names_of(d.a);
	id del = AS(d.a)->delegate;
	if (d.clicked)
		send_if(del, N->clicked, d.a, d.index, 1);
	send_if(del, N->will, d.a, d.index, 1);
	send_if(del, N->did, d.a, d.index, 1);
	if (showing == d.a)
		showing = 0;
	objc_release(d.a);
	next();
}

static void finish(id a, uint32_t token, int index, int clicked)
{
	alert_st *s = AS(a);
	if (!s->visible || s->token != token)
		return;
	s->visible = 0;
	overlay_close(a, token);
	dismissal *d = malloc(sizeof(*d));
	d->a = a;
	d->index = index;
	d->clicked = clicked;
	rl_post(dismissed, d);
}

static void dismiss(id a, int index)
{
	alert_st *s = AS(a);
	if (s->queued) {
		for (int i = 0; i < nqueue; i++)
			if (queue[i] == a) {
				memmove(queue + i, queue + i + 1, (nqueue - i - 1) * sizeof(id));
				nqueue--;
				break;
			}
		s->queued = 0;
		objc_release(a);
		return;
	}
	if (s->visible)
		finish(a, s->token, index, 0);
}

/* ---- UIAlertView and UIActionSheet: common methods --------------------------------- */

id alert_m_title(id self, SEL _cmd) { (void)_cmd; return AS(self)->title; }
void alert_m_set_title(id self, SEL _cmd, id t) { (void)_cmd; set_copy(&AS(self)->title, t); }
id alert_m_delegate(id self, SEL _cmd) { (void)_cmd; return AS(self)->delegate; }
void alert_m_set_delegate(id self, SEL _cmd, id d) { (void)_cmd; AS(self)->delegate = d; }
int alert_m_add_button(id self, SEL _cmd, id t) { (void)_cmd; return add_button(AS(self), t); }

id alert_m_button_title(id self, SEL _cmd, int i)
{
	(void)_cmd;
	alert_st *s = AS(self);
	return i >= 0 && i < s->nbuttons ? s->buttons[i] : 0;
}

int alert_m_number_of_buttons(id self, SEL _cmd) { (void)_cmd; return AS(self)->nbuttons; }
int alert_m_cancel_index(id self, SEL _cmd) { (void)_cmd; return AS(self)->cancel; }
void alert_m_set_cancel_index(id self, SEL _cmd, int i) { (void)_cmd; AS(self)->cancel = i; }
int alert_m_first_other(id self, SEL _cmd) { (void)_cmd; return AS(self)->first_other; }
signed char alert_m_is_visible(id self, SEL _cmd) { (void)_cmd; return (signed char)AS(self)->visible; }
void alert_m_show(id self, SEL _cmd) { (void)_cmd; show(self); }
void alert_m_dismiss(id self, SEL _cmd, int index, signed char animated) { (void)_cmd; (void)animated; dismiss(self, index); }
int alert_m_style(id self, SEL _cmd) { (void)_cmd; return AS(self)->style; }   /* alertViewStyle, actionSheetStyle */
void alert_m_set_style(id self, SEL _cmd, int v) { (void)_cmd; AS(self)->style = v; }

void alert_m_dealloc(id self, SEL _cmd)
{
	free_state(self);
	SUPER("UIAlertView", self, _cmd);
}

void sheet_m_dealloc(id self, SEL _cmd)
{
	free_state(self);
	SUPER("UIActionSheet", self, _cmd);
}

/* ---- UIAlertView ------------------------------------------------------------------ */

id alert_m_init(id self, SEL _cmd, id title, id message, id delegate, id cancel, id other, const uint32_t *va)
{
	(void)_cmd;
	static const CGRect zero = { { 0, 0 }, { 0, 0 } };
	id res = MSG(self, S("initWithFrame:"), W_RECT(zero));
	if (!res)
		return 0;
	alert_st *s = AS(res);
	set_copy(&s->title, title);
	set_copy(&s->message, message);
	s->delegate = delegate;
	if (cancel)
		s->cancel = add_button(s, cancel);
	add_others(s, other, va);
	return res;
}

id alert_m_message(id self, SEL _cmd) { (void)_cmd; return AS(self)->message; }
void alert_m_set_message(id self, SEL _cmd, id t) { (void)_cmd; set_copy(&AS(self)->message, t); }

id alert_m_text_field(id self, SEL _cmd, int i)
{
	(void)_cmd;
	(void)i;
	char key[96];
	snprintf(key, sizeof(key), "alerttext:%s", object_class_name(self));
	objc_warn_once(key, "uikit: UIAlertView text fields are not supported (%s)", object_class_name(self));
	return 0;
}

/* ---- UIActionSheet ---------------------------------------------------------------- */

id sheet_m_init(id self, SEL _cmd, id title, id delegate, id cancel, id destructive, id other, const uint32_t *va)
{
	(void)_cmd;
	static const CGRect zero = { { 0, 0 }, { 0, 0 } };
	id res = MSG(self, S("initWithFrame:"), W_RECT(zero));
	if (!res)
		return 0;
	alert_st *s = AS(res);
	set_copy(&s->title, title);
	s->delegate = delegate;
	if (destructive)
		s->destructive = add_button(s, destructive);
	add_others(s, other, va);
	if (cancel)
		s->cancel = add_button(s, cancel);
	return res;
}

int sheet_m_destructive_index(id self, SEL _cmd) { (void)_cmd; return AS(self)->destructive; }
void sheet_m_set_destructive_index(id self, SEL _cmd, int i) { (void)_cmd; AS(self)->destructive = i; }
void sheet_m_show_in(id self, SEL _cmd, id view) { (void)_cmd; (void)view; show(self); }
void sheet_m_show_from_item(id self, SEL _cmd, id item, signed char animated) { (void)_cmd; (void)item; (void)animated; show(self); }

void sheet_m_show_from_rect(id self, SEL _cmd, CGRect r, id view, signed char animated)
{
	(void)_cmd;
	(void)r;
	(void)view;
	(void)animated;
	show(self);
}

/* ---- the presenter: layout ------------------------------------------------------------ */

/* dp units of gfx.h: a 533x320 stage scaled by 1.7 (1 dp is about 1 game point) */
#define STAGE_W 533.0f
#define STAGE_H 320.0f
#define ALERT_W 270.0f
#define SHEET_W 300.0f
#define PAD 16.0f
#define TITLE_SIZE 15.0f
#define TITLE_LINE 19.0f
#define TEXT_SIZE 12.5f
#define TEXT_LINE 16.0f
#define BUTTON_SIZE 14.5f
#define BUTTON_H 36.0f
#define MAX_BOX_H 296.0f
#define HAIRLINE 0.6f              /* about one pixel */
#define MAX_SHOWN 12               /* buttons shown */
#define MAX_MESSAGE_LINES 12
#define INPUT_DELAY_MS 250.0
#define IDLE_FRAMES 30             /* frames without an EAGL present before we present ourselves */

#define COL_DIM 0x00000073u
#define COL_BOX 0xf4f4f6f8u
#define COL_TEXT 0x000000ffu
#define COL_SHEET_TITLE 0x8f8e94ffu
#define COL_SEPARATOR 0xc8c7ccffu
#define COL_BUTTON 0x007affffu
#define COL_DESTRUCTIVE 0xff3b30ffu
#define COL_FOCUS 0xe3e3e8ffu
#define COL_PRESSED 0xd1d1d6ffu
#define COL_FOCUS_RING 0x007affffu

typedef struct { float x, y, w, h; } box;

static struct {
	id alert;                  /* nil when nothing is presented */
	uint32_t token;
	int sheet;
	char *title, *message;
	char *buttons[MAX_SHOWN];
	int nbuttons;
	int cancel, destructive;
	int focus;                 /* D-pad focus */
	int press, hover, finger;  /* button pressed by the finger, button under it, a finger is down */
	double shown_at;
	int idle;                  /* frames since alert_overlay_draw last ran */
	int laid_out, side;        /* side: two alert buttons side by side */
	char **lines;              /* title lines, then message lines */
	int ntitle, nlines;
	float text_y;
	box frame, button[MAX_SHOWN];
} OV;

static char *dup_str(id s)
{
	const char *u = s ? nsstr_utf8(s) : NULL;
	return strdup(u ? u : "");
}

static void overlay_reset(void)
{
	free(OV.title);
	free(OV.message);
	for (int i = 0; i < OV.nbuttons; i++)
		free(OV.buttons[i]);
	for (int i = 0; i < OV.nlines; i++)
		free(OV.lines[i]);
	free(OV.lines);
	memset(&OV, 0, sizeof(OV));
}

static void overlay_close(id a, uint32_t token)
{
	if (OV.alert == a && OV.token == token)
		overlay_reset();
}

/* show alert box and wait for Vita button/touch input */
static void present(id a, alert_st *s, uint32_t token)
{
	overlay_reset();
	OV.alert = a;
	OV.token = token;
	OV.sheet = names_of(a) == &SHEET_NAMES;
	OV.title = dup_str(s->title);
	OV.message = OV.sheet ? strdup("") : dup_str(s->message);
	int n = s->nbuttons < MAX_SHOWN ? s->nbuttons : MAX_SHOWN;
	if (s->nbuttons > MAX_SHOWN)
		objc_warn_once("alertbuttons", "uikit: an alert has %d buttons; the first %d are shown", s->nbuttons, MAX_SHOWN);
	for (int i = 0; i < n; i++)
		OV.buttons[i] = dup_str(s->buttons[i]);
	if (!n)
		OV.buttons[n++] = strdup("OK");
	OV.nbuttons = n;
	OV.cancel = s->cancel < n ? s->cancel : -1;
	OV.destructive = s->destructive;
	OV.focus = OV.cancel >= 0 ? OV.cancel : 0;
	OV.press = OV.hover = -1;
	OV.shown_at = rl_now();

	char list[384];
	int len = 0;
	list[0] = 0;
	for (int i = 0; i < n && len < (int)sizeof(list) - 1; i++)
		len += snprintf(list + len, sizeof(list) - len, "%s%s", i ? " | " : "", OV.buttons[i]);
	tlog("uikit: [%s] %s%s%s [%s]", names_of(a)->kind, OV.title, *OV.message ? ": " : "", OV.message, list);
}

static void choose(int i)
{
	tlog("uikit: [%s] -> button %d (%s)", OV.sheet ? "UIActionSheet" : "UIAlertView", i, OV.buttons[i]);
	finish(OV.alert, OV.token, i, 1);
}

static int char_len(const char *p)
{
	unsigned char c = (unsigned char)*p;
	int n = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc0 ? 2 : 1;
	for (int i = 1; i < n; i++)
		if (!p[i])
			return i;
	return n;
}

/* width of one character: font.c renders and caches each distinct string, so
 * widths are measured per character (its advance) and summed */
static float char_width(const char *p, int n, float size)
{
	char c[8];
	memcpy(c, p, n);
	c[n] = 0;
	return font_width(c, size);
}

static float span_width(const char *a, const char *b, float size)
{
	float w = 0;
	while (a < b) {
		int n = char_len(a);
		w += char_width(a, n, size);
		a += n;
	}
	return w;
}

static void push_line(const char *p, size_t n)
{
	OV.lines = realloc(OV.lines, (OV.nlines + 1) * sizeof(char *));
	OV.lines[OV.nlines++] = strndup(p, n);
}

/* Word wrap of `text` (\n breaks lines) into at most `max` lines of OV.lines:
 * at the last space that fits, or between characters (Korean, Japanese) when
 * a word is wider than a line. Text that does not fit ends with "...". */
static void wrap(const char *text, float size, float maxw, int max)
{
	int first = OV.nlines;
	const char *p = text;
	while (*p && OV.nlines - first < max) {
		const char *ls = p, *sp = NULL;
		float w = 0;
		for (;;) {
			unsigned char c = (unsigned char)*p;
			if (!c || c == '\n' || c == '\r') {
				push_line(ls, p - ls);
				if (c == '\r' && p[1] == '\n')
					p++;
				if (c)
					p++;
				break;
			}
			int n = char_len(p);
			float cw = char_width(p, n, size);
			if (w + cw > maxw && p > ls) {
				if (sp && sp > ls) {
					push_line(ls, sp - ls);
					ls = sp + 1;
					w = span_width(ls, p, size);
				} else {
					push_line(ls, p - ls);
					ls = p;
					w = 0;
				}
				sp = NULL;
				if (OV.nlines - first >= max)
					break;
			}
			if (c == ' ')
				sp = p;
			w += cw;
			p += n;
		}
	}
	if (*p && OV.nlines > first) {
		char **last = &OV.lines[OV.nlines - 1];
		size_t n = strlen(*last);
		*last = realloc(*last, n + 4);
		memcpy(*last + n, "...", 4);
	}
}

static void layout(void)
{
	OV.laid_out = 1;
	float w = OV.sheet ? SHEET_W : ALERT_W, tw = w - 2 * PAD;
	if (*OV.title)
		wrap(OV.title, OV.sheet ? TEXT_SIZE : TITLE_SIZE, tw, 3);
	OV.ntitle = OV.nlines;
	float title_h = OV.ntitle * (OV.sheet ? TEXT_LINE : TITLE_LINE);
	OV.side = !OV.sheet && OV.nbuttons == 2;
	int rows = OV.side ? 1 : OV.nbuttons;
	float bh = BUTTON_H;
	if (2 * PAD + title_h + rows * bh > MAX_BOX_H) {
		bh = (MAX_BOX_H - 2 * PAD - title_h) / rows;
		if (bh < 24)
			bh = 24;
	}
	int max_lines = (int)((MAX_BOX_H - 2 * PAD - title_h - 4 - rows * bh) / TEXT_LINE);
	if (max_lines > MAX_MESSAGE_LINES)
		max_lines = MAX_MESSAGE_LINES;
	if (*OV.message && max_lines > 0)
		wrap(OV.message, TEXT_SIZE, tw, max_lines);
	int nmsg = OV.nlines - OV.ntitle;
	float text_h = 0;
	if (OV.nlines)
		text_h = 2 * PAD + title_h + (OV.ntitle && nmsg ? 4 : 0) + nmsg * TEXT_LINE;
	float h = text_h + rows * bh;
	float x = (STAGE_W - w) / 2, y = OV.sheet ? STAGE_H - h - 8 : (STAGE_H - h) / 2;
	OV.frame = (box){ x, y, w, h };
	OV.text_y = y + PAD;
	for (int i = 0; i < OV.nbuttons; i++)
		OV.button[i] = OV.side ? (box){ x + i * w / 2, y + text_h, w / 2, bh } : (box){ x, y + text_h + i * bh, w, bh };
}

static int button_at(float x, float y)
{
	if (!OV.laid_out)
		return -1;
	for (int i = 0; i < OV.nbuttons; i++) {
		box b = OV.button[i];
		if (x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h)
			return i;
	}
	return -1;
}

/* ---- the presenter: drawing ----------------------------------------------------------- */

static void draw_box(void)
{
	if (!OV.laid_out)
		layout();
	float edge = UI_OX / UI_SCALE + 1;   /* the dim covers the whole screen, beyond the stage */
	gfx_rect(-edge, -1, STAGE_W + 2 * edge, STAGE_H + 2, COL_DIM);
	box f = OV.frame;
	gfx_rect(f.x, f.y, f.w, f.h, COL_BOX);
	float cx = f.x + f.w / 2, tw = f.w - 2 * PAD, y = OV.text_y;
	for (int i = 0; i < OV.ntitle; i++) {
		if (OV.sheet) {
			font_draw(OV.lines[i], cx, y, TEXT_SIZE, COL_SHEET_TITLE, ALIGN_CENTER, tw);
			y += TEXT_LINE;
		} else {
			font_draw(OV.lines[i], cx, y, TITLE_SIZE, COL_TEXT, ALIGN_CENTER, tw);
			y += TITLE_LINE;
		}
	}
	if (OV.ntitle && OV.nlines > OV.ntitle)
		y += 4;
	for (int i = OV.ntitle; i < OV.nlines; i++, y += TEXT_LINE)
		font_draw(OV.lines[i], cx, y, TEXT_SIZE, COL_TEXT, ALIGN_CENTER, tw);
	for (int i = 0; i < OV.nbuttons; i++) {
		box b = OV.button[i];
		if (i == OV.press && i == OV.hover)
			gfx_rect(b.x, b.y, b.w, b.h, COL_PRESSED);
		else if (i == OV.focus)
			gfx_rect(b.x, b.y, b.w, b.h, COL_FOCUS);
		gfx_rect(b.x, b.y, b.w, HAIRLINE, COL_SEPARATOR);
		if (OV.side && i > 0)
			gfx_rect(b.x, b.y, HAIRLINE, b.h, COL_SEPARATOR);
		uint32_t col = i == OV.destructive ? COL_DESTRUCTIVE : COL_BUTTON;
		float size = b.h < BUTTON_H ? BUTTON_SIZE * b.h / BUTTON_H : BUTTON_SIZE;
		font_draw(OV.buttons[i], b.x + b.w / 2, b.y + (b.h - size) / 2, size, col, ALIGN_CENTER, b.w - 12);
	}
	if (OV.focus >= 0 && OV.focus < OV.nbuttons) {
		box b = OV.button[OV.focus];
		gfx_frame(b.x + 1, b.y + 1, b.w - 2, b.h - 2, 1.2f, COL_FOCUS_RING);
	}
}

/* Without the system fonts the box would be blank: answer button 0 and log it,
 * when no UI presenter is active. */
static int fonts_missing(void)
{
	if (font_width("A", 10) > 0)
		return 0;
	objc_warn_once("alertfont", "uikit: no system font for the alert box: alerts are answered with button 0");
	choose(0);
	return 1;
}

void alert_overlay_draw(void)
{
	if (!OV.alert)
		return;
	OV.idle = 0;
	gfx_begin_overlay();
	if (!fonts_missing())
		draw_box();
}

/* the game presents nothing (no EAGL frame yet, or it waits): present the box
 * ourselves over a black screen */
static void present_alone(void)
{
	gfx_begin();
	int missing = fonts_missing();
	if (!missing) {
		draw_box();
		HLE_BLOCKING(vrenSwapBuffers(true));
		uikit_frame_presented = 1;
	}
}

/* ---- the presenter: input ---------------------------------------------------------------- */

int alert_overlay_active(void) { return OV.alert != 0; }

void alert_overlay_input(const input_state *in)
{
	if (!OV.alert)
		return;
	if (++OV.idle >= IDLE_FRAMES) {
		present_alone();
		if (!OV.alert)
			return;
	}
	int armed = rl_now() - OV.shown_at >= INPUT_DELAY_MS, n = OV.nbuttons;
	/* buttons: D-pad / left stick move the focus, cross chooses it, circle cancels */
	if (armed) {
		if (input_repeat(in, SCE_CTRL_LEFT) || input_repeat(in, SCE_CTRL_UP))
			OV.focus = (OV.focus + n - 1) % n;
		if (input_repeat(in, SCE_CTRL_RIGHT) || input_repeat(in, SCE_CTRL_DOWN))
			OV.focus = (OV.focus + 1) % n;
		if (in->pressed & SCE_CTRL_CROSS) {
			choose(OV.focus);
			return;
		}
		if ((in->pressed & SCE_CTRL_CIRCLE) && OV.cancel >= 0) {
			choose(OV.cancel);
			return;
		}
	}
	/* touch: the first finger; a button is chosen when released on the button it pressed */
	if (in->ntouch > 0) {
		int b = button_at(gfx_px_to_dp_x(in->touch[0].x), gfx_px_to_dp_y(in->touch[0].y));
		if (!OV.finger) {
			OV.finger = 1;
			OV.press = armed ? b : -1;
		}
		OV.hover = b;
		if (b >= 0 && b == OV.press)
			OV.focus = b;
	} else if (OV.finger) {
		int b = OV.press;
		OV.finger = 0;
		OV.press = -1;
		if (b >= 0 && OV.hover == b)
			choose(b);
	}
}
