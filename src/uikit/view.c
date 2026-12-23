/*
 * UIView, UIWindow, UIViewController, UIControl, and UIButton HLE.
 */
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "foundation/runloop.h"
#include "geometry.h"
#include "log.h"

/* UIViewAutoresizing */
enum { AR_LEFT = 1, AR_WIDTH = 2, AR_RIGHT = 4, AR_TOP = 8, AR_HEIGHT = 16, AR_BOTTOM = 32 };

/* the root-view rotation of each UIInterfaceOrientation */
static const CGAffineTransform ROTATION[5] = {
	{ 1, 0, 0, 1, 0, 0 },
	{ 1, 0, 0, 1, 0, 0 },     /* 1 portrait */
	{ -1, 0, 0, -1, 0, 0 },   /* 2 upside down */
	{ 0, 1, -1, 0, 0, 0 },    /* 3 landscape right: +90 deg, home button on the right */
	{ 0, -1, 1, 0, 0, 0 },    /* 4 landscape left: -90 deg, home button on the left */
};

static int is_landscape(int o) { return o == 3 || o == 4; }

/* send when the receiver implements it */
#define SEND0(o, sel, ...)                         \
	do {                                           \
		id o_ = (o);                               \
		SEL s_ = (sel);                            \
		if (objc_responds(o_, s_))                 \
			MSG(o_, s_, ##__VA_ARGS__);            \
	} while (0)

static void foreign_state(id obj, const char *what)
{
	char key[96];
	snprintf(key, sizeof(key), "foreign:%s", object_class_name(obj));
	objc_warn_once(key, "uikit: %s 0x%08x had HLE state of another module; replaced by its %s state (use uikit_set_ext)",
	               object_class_name(obj), (unsigned)obj, what);
}

/* ---- id lists ------------------------------------------------------------------------ */

static int ids_index(const id *v, int n, id x)
{
	for (int i = 0; i < n; i++)
		if (v[i] == x)
			return i;
	return -1;
}

static void ids_insert(id **v, int *n, int *cap, int i, id x)
{
	if (*n == *cap) {
		*cap = *cap ? *cap * 2 : 4;
		*v = realloc(*v, *cap * sizeof(id));
	}
	if (i < 0)
		i = 0;
	if (i > *n)
		i = *n;
	memmove(*v + i + 1, *v + i, (*n - i) * sizeof(id));
	(*v)[i] = x;
	(*n)++;
}

static void ids_remove_at(id *v, int *n, int i)
{
	memmove(v + i, v + i + 1, (*n - i - 1) * sizeof(id));
	(*n)--;
}

/* ---- state ----------------------------------------------------------------------------- */

typedef struct {
	id target;
	SEL action;
	unsigned int events;
} control_target;

typedef struct {
	int key;                 /* button_key index */
	unsigned int state;
	id value;                /* retained */
} button_value;

typedef struct {
	uikit_obj_base base;
	id layer;                /* owned */
	id superview;            /* not retained (the superview retains its subviews) */
	id vc;                   /* the view controller whose view this is (not retained) */
	id *subviews;            /* retained */
	int nsub, capsub;
	id *gestures;            /* retained */
	int ngest, capgest;
	id background_color;     /* a copy */
	int tag, content_mode;
	unsigned int autoresizing_mask;
	uint8_t user_interaction, multiple_touch, exclusive_touch, autoresizes_subviews, clears_context, needs_layout;
	/* windows */
	uint8_t is_window;
	float level;
	id root_vc;              /* retained */
	/* extra per-view properties for UIKit subclasses */
	uint8_t img_animating;                /* UIImageView */
	int ind_style;                        /* UIActivityIndicatorView */
	uint8_t ind_hides_when_stopped;
	control_target *targets;              /* UIControl (not retained, as UIKit) */
	int ntargets, captargets;
	int button_type;                      /* UIButton */
	button_value *bvals;                  /* UIButton per-state values */
	int nbvals, capbvals;
} view_state;

typedef struct {
	uikit_obj_base base;
	id view;                 /* retained */
	id nib_name, bundle, title;
	id parent;               /* not retained */
	id *children;            /* retained */
	int nchildren, capchildren;
} vc_state;

/* NSObject-based SDK classes: a property bag (plus a gesture recognizer's view and target) */
typedef struct {
	uikit_obj_base base;
	id view;                 /* UIGestureRecognizer: the view it was added to (not retained) */
	id target;
	SEL action;
} obj_state;

static id touch_view;

static void release_button_values(view_state *s)
{
	int n = s->nbvals;
	if (!n)
		return;
	id *dead = malloc(n * sizeof(id));
	for (int i = 0; i < n; i++)
		dead[i] = s->bvals[i].value;
	s->nbvals = 0;
	for (int i = 0; i < n; i++)
		objc_release(dead[i]);
	free(dead);
}

static void reset_view_props(id self, view_state *s)
{
	id bg = s->background_color;
	s->background_color = 0;
	objc_release(bg);
	uikit_props_release(&s->base.props);
	release_button_values(s);
	s->ntargets = 0;
	s->tag = 0;
	s->user_interaction = !(objc_is_kind(self, CLS("UIImageView")) || objc_is_kind(self, CLS("UILabel")));
	s->multiple_touch = 0;
	s->exclusive_touch = 0;
	s->autoresizing_mask = 0;
	s->autoresizes_subviews = 1;
	s->content_mode = 0;
	s->clears_context = 1;
	s->needs_layout = 0;
	s->img_animating = 0;
	s->ind_style = 1;
	s->ind_hides_when_stopped = 1;
	s->button_type = 0;
}

static void view_free(void *p)
{
	view_state *s = p;
	uikit_base_free(&s->base);
	free(s->subviews);
	free(s->gestures);
	free(s->targets);
	free(s->bvals);
	free(s);
}

static view_state *VS(id self)
{
	view_state *s = objc_state(self);
	if (s && s->base.magic == UIKIT_MAGIC_VIEW)
		return s;
	if (s)
		foreign_state(self, "view");
	s = calloc(1, sizeof(*s));
	s->base.magic = UIKIT_MAGIC_VIEW;
	objc_set_state(self, s, view_free);
	reset_view_props(self, s);
	return s;
}

static void vc_free(void *p)
{
	vc_state *s = p;
	uikit_base_free(&s->base);
	free(s->children);
	free(s);
}

static vc_state *VCS(id self)
{
	vc_state *s = objc_state(self);
	if (s && s->base.magic == UIKIT_MAGIC_VC)
		return s;
	if (s)
		foreign_state(self, "view controller");
	s = calloc(1, sizeof(*s));
	s->base.magic = UIKIT_MAGIC_VC;
	objc_set_state(self, s, vc_free);
	return s;
}

static void obj_free(void *p)
{
	obj_state *s = p;
	uikit_base_free(&s->base);
	free(s);
}

static obj_state *OS(id self)
{
	obj_state *s = objc_state(self);
	if (s && s->base.magic == UIKIT_MAGIC_OBJ)
		return s;
	if (s)
		foreign_state(self, "property");
	s = calloc(1, sizeof(*s));
	s->base.magic = UIKIT_MAGIC_OBJ;
	objc_set_state(self, s, obj_free);
	return s;
}

static int is_sdk_object(id obj)
{
	return objc_is_kind(obj, CLS("UINavigationItem")) || objc_is_kind(obj, CLS("UIBarItem")) ||
	       objc_is_kind(obj, CLS("UIGestureRecognizer")) || objc_is_kind(obj, CLS("UIPopoverController"));
}

uikit_obj_base *uikit_base_of(id obj)
{
	if (!obj)
		return NULL;
	uikit_obj_base *b = objc_state(obj);
	if (b && (b->magic == UIKIT_MAGIC_VIEW || b->magic == UIKIT_MAGIC_VC || b->magic == UIKIT_MAGIC_LAYER ||
	          b->magic == UIKIT_MAGIC_OBJ))
		return b;
	if (objc_is_kind(obj, CLS("UIView")))
		return &VS(obj)->base;
	if (objc_is_kind(obj, CLS("UIViewController")))
		return &VCS(obj)->base;
	if (objc_is_kind(obj, CLS("CALayer")))
		return &layer_state_of(obj)->base;
	if (is_sdk_object(obj))
		return &OS(obj)->base;
	return NULL;
}

/* (re)create the layer: [[[[self class] layerClass] alloc] init] */
static id create_layer(id self, view_state *s)
{
	Class lc = MSG(object_class(self), S("layerClass"));
	if (!lc || !class_is_subclass(lc, CLS("CALayer")))
		lc = CLS("CALayer");
	id layer = MSG(MSG(lc, S("alloc")), S("init"));
	if (!layer)
		layer = MSG(MSG(CLS("CALayer"), S("alloc")), S("init"));
	layer_state *L = layer_state_of(layer);
	L->delegate = self;
	/* UIKit: OpenGL ES (CAEAGLLayer) views default to contentScaleFactor 1, others to the screen scale */
	L->contents_scale = objc_is_kind(layer, CLS("CAEAGLLayer")) ? 1 : SCREEN_SCALE;
	L->opaque = 1;   /* UIView's opaque defaults to YES */
	id old = s->layer;
	s->layer = layer;
	if (old) {
		/* a second -init...: keep the hierarchy on the new layer; the old layer is leaked, as on iOS */
		layer_state *O = layer_state_of(old);
		if (O->superlayer) {
			id sup = O->superlayer;
			int i = layer_index_of(layer_state_of(sup), old);
			layer_remove_from_superlayer(old);
			layer_insert_sublayer(sup, layer, i < 0 ? INT_MAX : i);
		}
		for (int k = 0; k < s->nsub; k++) {
			id sl = VS(s->subviews[k])->layer;
			if (sl) {
				layer_remove_from_superlayer(sl);
				layer_insert_sublayer(layer, sl, INT_MAX);
			}
		}
	}
	return layer;
}

static id layer_of(id self)
{
	view_state *s = VS(self);
	return s->layer ? s->layer : create_layer(self, s);
}

static layer_state *VL(id self) { return layer_state_of(layer_of(self)); }

/* ---- hierarchy queries ------------------------------------------------------------------ */

static id window_of(id v)
{
	for (id x = v; x; x = VS(x)->superview)
		if (VS(x)->is_window)
			return x;
	return 0;
}

static int is_ancestor(id a, id v)
{
	for (id x = v; x; x = VS(x)->superview)
		if (x == a)
			return 1;
	return 0;
}

/* visible on screen: not hidden, alpha >= 0.01, up to a visible window */
static int visible(id v)
{
	for (id x = v; x; x = VS(x)->superview) {
		layer_state *l = VL(x);
		if (l->hidden || l->opacity < 0.01f)
			return 0;
		if (VS(x)->is_window)
			return 1;
	}
	return 0;
}

/* ---- coordinates --------------------------------------------------------------------------- */

static uikit_dpoint to_window_coords(id v, uikit_dpoint p)
{
	for (id x = v; x && !VS(x)->is_window; x = VS(x)->superview)
		p = layer_to_super(VL(x), p);
	return p;
}

static uikit_dpoint from_window_coords(id v, uikit_dpoint p)
{
	if (!v || VS(v)->is_window)
		return p;
	return layer_from_super(VL(v), from_window_coords(VS(v)->superview, p));
}

/* screen coordinates: a window's own geometry places it on the screen */
static uikit_dpoint to_screen(id v, uikit_dpoint p)
{
	for (id x = v; x; x = VS(x)->superview)
		p = layer_to_super(VL(x), p);
	return p;
}

static uikit_dpoint from_screen(id v, uikit_dpoint p)
{
	if (!v)
		return p;
	return layer_from_super(VL(v), from_screen(VS(v)->superview, p));
}

/* [from convertPoint:p toView:to]; nil means the window of the other view */
static uikit_dpoint convert_point(uikit_dpoint p, id from, id to)
{
	if (from == to)
		return p;
	if (!to)
		return to_window_coords(from, p);
	if (!from)
		return from_window_coords(to, p);
	id w = window_of(from);
	if (w && w == window_of(to))
		return from_window_coords(to, to_window_coords(from, p));
	return from_screen(to, to_screen(from, p));
}

static CGRect convert_rect(CGRect r, id from, id to)
{
	double x = r.origin.x, y = r.origin.y, xw = x + r.size.width, yh = y + r.size.height;
	const uikit_dpoint pts[4] = { { x, y }, { xw, y }, { x, yh }, { xw, yh } };
	double x0 = INFINITY, y0 = INFINITY, x1 = -INFINITY, y1 = -INFINITY;
	for (int i = 0; i < 4; i++) {
		uikit_dpoint q = convert_point(pts[i], from, to);
		x0 = q.x < x0 ? q.x : x0;
		y0 = q.y < y0 ? q.y : y0;
		x1 = q.x > x1 ? q.x : x1;
		y1 = q.y > y1 ? q.y : y1;
	}
	return (CGRect){ { (float)x0, (float)y0 }, { (float)(x1 - x0), (float)(y1 - y0) } };
}

static uikit_dpoint dp(CGPoint p) { return (uikit_dpoint){ p.x, p.y }; }
static CGPoint cgp(uikit_dpoint p) { return (CGPoint){ (float)p.x, (float)p.y }; }

/* ---- layout ------------------------------------------------------------------------------ */

static int layout_scheduled;

static id find_marked(id v)
{
	view_state *s = VS(v);
	if (s->needs_layout)
		return v;
	for (int i = 0; i < s->nsub; i++) {
		id x = find_marked(s->subviews[i]);
		if (x)
			return x;
	}
	return 0;
}

static id next_marked(void)
{
	for (int i = 0; i < UIAPP.nwindows; i++) {
		id x = find_marked(UIAPP.windows[i]);
		if (x)
			return x;
	}
	return 0;
}

/* one pass per run-loop turn: -layoutSubviews top-down until no marked view is left */
static void layout_pass(void *arg)
{
	(void)arg;
	for (int n = 0; n < 10000; n++) {
		id v = next_marked();
		if (!v) {
			layout_scheduled = 0;
			return;
		}
		VS(v)->needs_layout = 0;
		MSG(v, S("layoutSubviews"));
	}
	objc_warn_once("layoutloop", "uikit: a layout pass stopped after 10000 -layoutSubviews");
	layout_scheduled = 0;
}

static void schedule_layout(void)
{
	if (layout_scheduled)
		return;
	layout_scheduled = 1;
	rl_post(layout_pass, NULL);
}

static void set_needs_layout(id v)
{
	VS(v)->needs_layout = 1;
	if (window_of(v))
		schedule_layout();
}

static void layout_if_needed(id v)
{
	for (int n = 0; n < 10000; n++) {
		id x = find_marked(v);
		if (!x)
			return;
		VS(x)->needs_layout = 0;
		MSG(x, S("layoutSubviews"));
	}
}

/* the flexible parts of one axis share the change in proportion to their sizes */
static void resize_axis(int flex_a, int flex_s, int flex_b, double pos, double size, double total, double delta,
                        double *npos, double *nsize)
{
	*npos = pos;
	*nsize = size;
	if (!delta || !(flex_a || flex_s || flex_b))
		return;
	double a = pos, b = total - pos - size, sum = 0;
	int count = 0;
	if (flex_a) {
		sum += a;
		count++;
	}
	if (flex_s) {
		sum += size;
		count++;
	}
	if (flex_b) {
		sum += b;
		count++;
	}
	if (sum <= 0) {
		double d = delta / count;
		*npos = pos + (flex_a ? d : 0);
		*nsize = size + (flex_s ? d : 0);
		return;
	}
	*npos = pos + (flex_a ? delta * a / sum : 0);
	*nsize = size + (flex_s ? delta * size / sum : 0);
}

static void set_frame(id v, CGRect r);

static void autoresize_subviews(id v, CGSize old, CGSize now)
{
	view_state *s = VS(v);
	if (!s->autoresizes_subviews || !s->nsub)
		return;
	double dw = (double)now.width - old.width, dh = (double)now.height - old.height;
	if (!dw && !dh)
		return;
	for (int i = 0; i < VS(v)->nsub; i++) {
		id sub = VS(v)->subviews[i];
		unsigned int mask = VS(sub)->autoresizing_mask;
		if (!mask)
			continue;
		CGRect fr = layer_frame(VL(sub));
		double nx, nw, ny, nh;
		resize_axis(mask & AR_LEFT, mask & AR_WIDTH, mask & AR_RIGHT, fr.origin.x, fr.size.width, old.width, dw, &nx, &nw);
		resize_axis(mask & AR_TOP, mask & AR_HEIGHT, mask & AR_BOTTOM, fr.origin.y, fr.size.height, old.height, dh, &ny, &nh);
		set_frame(sub, (CGRect){ { (float)nx, (float)ny }, { (float)nw, (float)nh } });
	}
}

static void size_changed(id v, CGSize old)
{
	CGSize now = VL(v)->bounds.size;
	set_needs_layout(v);
	id sup = VS(v)->superview;
	if (sup)
		set_needs_layout(sup);
	autoresize_subviews(v, old, now);
}

static void set_frame(id v, CGRect r)
{
	layer_state *l = VL(v);
	CGSize old = l->bounds.size;
	if (layer_set_frame(l, r))
		size_changed(v, old);
}

static void set_bounds(id v, CGRect r)
{
	layer_state *l = VL(v);
	CGSize old = l->bounds.size;
	if (layer_set_bounds(l, r))
		size_changed(v, old);
}

static void set_center(id v, CGPoint p) { VL(v)->position = p; }
static void set_transform(id v, CGAffineTransform t) { layer_set_affine(VL(v), t); }

/* ---- the activity spinner (web kit.spinnerUpdate) ----------------------------------------- */

static id *spin_views;   /* animating UIActivityIndicatorViews (not retained) */
static int nspin, capspin, spin_on;

static int spin_has(id v) { return ids_index(spin_views, nspin, v) >= 0; }

static int spin_remove(id v)
{
	int i = ids_index(spin_views, nspin, v);
	if (i < 0)
		return 0;
	ids_remove_at(spin_views, &nspin, i);
	return 1;
}

static void spinner_update(void)
{
	int on = 0;
	for (int i = 0; i < nspin && !on; i++)
		on = visible(spin_views[i]);
	if (on == spin_on)
		return;
	spin_on = on;
	tlog("uikit: activity spinner %s", on ? "on" : "off");
	if (uikit_spinner_changed)
		uikit_spinner_changed(on);
}

int uikit_spinner_on(void) { return spin_on; }

/* ---- subviews ---------------------------------------------------------------------------- */

static void detach(id sub)
{
	id sup = VS(sub)->superview;
	if (!sup)
		return;
	SEND0(sup, S("willRemoveSubview:"), sub);
	view_state *C = VS(sub), *P = VS(sup);
	int i = ids_index(P->subviews, P->nsub, sub);
	if (i >= 0)
		ids_remove_at(P->subviews, &P->nsub, i);
	C->superview = 0;
	if (C->layer)
		layer_remove_from_superlayer(C->layer);
	set_needs_layout(sup);   /* its sublayers changed */
	objc_release(sub);       /* the old superview's reference */
}

static void insert_subview(id self, id sub, int index)
{
	if (!sub || sub == self)
		return;
	if (is_ancestor(sub, self)) {
		char key[64];
		snprintf(key, sizeof(key), "viewcycle:%08x", (unsigned)sub);
		objc_warn_once(key, "uikit: cannot add %s 0x%x to its own subview", object_class_name(sub), (unsigned)sub);
		return;
	}
	view_state *P = VS(self), *C = VS(sub);
	if (C->superview == self) {   /* reorder */
		ids_remove_at(P->subviews, &P->nsub, ids_index(P->subviews, P->nsub, sub));
		int j = index < 0 ? 0 : index > P->nsub ? P->nsub : index;
		ids_insert(&P->subviews, &P->nsub, &P->capsub, j, sub);
		layer_insert_sublayer(layer_of(self), layer_of(sub), j);
		set_needs_layout(self);
		return;
	}
	id old_win = window_of(sub), new_win = window_of(self);
	objc_retain(sub);   /* the new superview's reference */
	SEND0(sub, S("willMoveToSuperview:"), self);
	if (old_win != new_win)
		SEND0(sub, S("willMoveToWindow:"), new_win);
	detach(sub);
	P = VS(self);
	int j = index < 0 ? 0 : index > P->nsub ? P->nsub : index;
	ids_insert(&P->subviews, &P->nsub, &P->capsub, j, sub);
	VS(sub)->superview = self;
	layer_insert_sublayer(layer_of(self), layer_of(sub), j);
	if (old_win != new_win)
		SEND0(sub, S("didMoveToWindow"));
	SEND0(sub, S("didMoveToSuperview"));
	SEND0(self, S("didAddSubview:"), sub);
	set_needs_layout(self);
	set_needs_layout(sub);
	spinner_update();
}

static void remove_from_superview(id sub)
{
	if (!VS(sub)->superview)
		return;
	id old_win = window_of(sub);
	SEND0(sub, S("willMoveToSuperview:"), 0);
	if (old_win)
		SEND0(sub, S("willMoveToWindow:"), 0);
	objc_retain(sub);
	detach(sub);
	if (old_win)
		SEND0(sub, S("didMoveToWindow"));
	SEND0(sub, S("didMoveToSuperview"));
	objc_release(sub);
	spinner_update();
}

/* ---- windows and the key window --------------------------------------------------------------- */

static void register_window(id w)
{
	VS(w)->is_window = 1;
	uikit_window_add(w);
}

static view_state *WS(id self)
{
	view_state *s = VS(self);
	if (!s->is_window)
		register_window(self);
	return s;
}

static void make_key(id w)
{
	id old = UIAPP.key_window;
	if (old == w)
		return;
	UIAPP.key_window = w;
	if (old)
		SEND0(old, S("resignKeyWindow"));
	SEND0(w, S("becomeKeyWindow"));
}

/* Interface orientation for a root view controller: the status bar
 * orientation when the controller supports it, else the first supported one
 * in Info.plist order (LandscapeLeft, LandscapeRight). */
static int choose_orientation(id vc)
{
	unsigned int mask = UIAPP.supported_orientations;
	if (vc && objc_responds(vc, S("supportedInterfaceOrientations"))) {
		unsigned int vm = MSG(vc, S("supportedInterfaceOrientations"));
		if (mask & vm) {
			mask &= vm;
		} else {
			char key[96];
			snprintf(key, sizeof(key), "orient:%s", object_class_name(vc));
			objc_warn_once(key, "uikit: %s supports no orientation of the application (UIKit raises "
			               "UIApplicationInvalidInterfaceOrientation); using the application's", object_class_name(vc));
		}
	}
	int cur = UIAPP.status_bar_orientation;
	if (cur >= 0 && cur < 32 && (mask & (1u << cur)))
		return cur;
	static const int order[4] = { 4, 3, 1, 2 };
	for (int i = 0; i < 4; i++)
		if (mask & (1u << order[i]))
			return order[i];
	return cur;
}

static void apply_root_geometry(id win, id view, int o)
{
	CGRect wb = VL(win)->bounds;
	double w = wb.size.width, h = wb.size.height;
	set_transform(view, ROTATION[o >= 1 && o <= 4 ? o : 1]);
	CGRect b = VL(view)->bounds;
	b.size = is_landscape(o) ? (CGSize){ (float)h, (float)w } : (CGSize){ (float)w, (float)h };
	set_bounds(view, b);
	set_center(view, (CGPoint){ (float)(wb.origin.x + w / 2), (float)(wb.origin.y + h / 2) });
}

/* ---- view controllers -------------------------------------------------------------------------- */

static void set_view(id vc, id view)
{
	vc_state *s = VCS(vc);
	id old = s->view;
	if (old == view)
		return;
	if (view) {
		objc_retain(view);
		id prev = VS(view)->vc;
		if (prev && prev != vc && VCS(prev)->view == view) {
			VCS(prev)->view = 0;
			objc_release(view);
		}
		VS(view)->vc = vc;
	}
	s->view = view;
	if (old) {
		if (VS(old)->vc == vc)
			VS(old)->vc = 0;
		objc_release(old);
	}
}

static id loaded_view(id vc)
{
	if (!VCS(vc)->view) {
		MSG(vc, S("loadView"));
		if (VCS(vc)->view)
			MSG(vc, S("viewDidLoad"));
	}
	return VCS(vc)->view;
}

static void release_children(vc_state *s)
{
	int n = s->nchildren;
	id *dead = s->children;
	s->children = NULL;
	s->nchildren = s->capchildren = 0;
	for (int i = 0; i < n; i++) {
		VCS(dead[i])->parent = 0;
		objc_release(dead[i]);
	}
	free(dead);
}

/* [[UIScreen mainScreen] applicationFrame]; without the device module, its
 * rule: the whole screen while the status bar is hidden */
static CGRect application_frame(void)
{
	CGRect r = { { 0, 0 }, { 0, 0 } };
	id screen = MSG(CLS("UIScreen"), S("mainScreen"));
	if (screen)
		MSG_STRET(&r, screen, S("applicationFrame"));
	if (r.size.width <= 0 || r.size.height <= 0)
		r = UIAPP.status_bar_hidden ? (CGRect){ { 0, 0 }, { SCREEN_W_PT, SCREEN_H_PT } }
		                            : (CGRect){ { 0, 20 }, { SCREEN_W_PT, SCREEN_H_PT - 20 } };
	return r;
}

/* ---- nib decoding (web kit.coder over decode...ForKey: messages) ------------------------------- */

static int coder_has(id c, const char *k)
{
	return c && (MSG(c, S("containsValueForKey:"), nsstr_const(k)) & 0xff) != 0;
}

static float coder_float(id c, const char *k) { return coder_has(c, k) ? MSGF(c, S("decodeFloatForKey:"), nsstr_const(k)) : 0; }
static int coder_int(id c, const char *k) { return coder_has(c, k) ? (int)MSG(c, S("decodeIntegerForKey:"), nsstr_const(k)) : 0; }

static int coder_bool(id c, const char *k)
{
	return coder_has(c, k) && (MSG(c, S("decodeBoolForKey:"), nsstr_const(k)) & 0xff) != 0;
}

static id coder_object(id c, const char *k) { return coder_has(c, k) ? MSG(c, S("decodeObjectForKey:"), nsstr_const(k)) : 0; }

/* ---- animations --------------------------------------------------------------------------------- */

typedef struct {
	id ident;                /* the animation ID (retained) */
	uint32_t context;
	id delegate;             /* retained from the commit until the callbacks ran */
	SEL will_start, did_stop;
	double duration, delay;
	int left;                /* callbacks still to deliver */
} anim_rec;

static anim_rec **anim_stack;
static int anim_n, anim_cap, anims_enabled = 1;

static anim_rec *anim_top(void) { return anim_n ? anim_stack[anim_n - 1] : NULL; }

static void anim_done(anim_rec *a)
{
	if (--a->left > 0)
		return;
	objc_release(a->delegate);
	objc_release(a->ident);
	free(a);
}

static void anim_will_start(void *arg)
{
	anim_rec *a = arg;
	if (objc_responds(a->delegate, a->will_start))
		MSG(a->delegate, a->will_start, a->ident, a->context);
	anim_done(a);
}

static void anim_did_stop(void *arg)
{
	anim_rec *a = arg;
	id finished = MSG(CLS("NSNumber"), S("numberWithBool:"), 1);
	if (objc_responds(a->delegate, a->did_stop))
		MSG(a->delegate, a->did_stop, a->ident, finished, a->context);
	anim_done(a);
}

static void commit_animation(anim_rec *a)
{
	if (!a->delegate || (!a->will_start && !a->did_stop)) {
		objc_release(a->ident);
		free(a);
		return;
	}
	objc_retain(a->delegate);
	a->left = (a->will_start ? 1 : 0) + (a->did_stop ? 1 : 0);
	if (a->will_start)
		rl_post(anim_will_start, a);
	if (a->did_stop) {
		double ms = anims_enabled ? (a->delay + a->duration) * 1000 : 0;
		if (ms > 0)
			rl_after(ms, anim_did_stop, a);
		else
			rl_post(anim_did_stop, a);
	}
}

/* ---- block animations (+animateWithDuration:...): the animations block at once,
 * the completion block (BOOL finished = YES) when the animation would end ------------------------- */

static void anim_completion(void *arg)
{
	id block = arg;
	GUEST_CALL(((const uint32_t *)block)[3], (uint32_t)(uintptr_t)block, 1);
	objc_block_release(block);
}

static void animate(double duration, double delay, id animations, id completion)
{
	if (animations)
		GUEST_CALL(((const uint32_t *)animations)[3], (uint32_t)(uintptr_t)animations);
	if (!completion)
		return;
	id c = objc_block_copy(completion);
	double ms = anims_enabled ? (delay + duration) * 1000 : 0;
	if (ms > 0)
		rl_after(ms, anim_completion, c);
	else
		rl_post(anim_completion, c);
}

void view_m_animate_dur_delay_opts(id self, SEL _cmd, double d, double delay, unsigned opts, id anims, id done)
{
	(void)self;
	(void)_cmd;
	(void)opts;
	animate(d, delay, anims, done);
}

void view_m_animate_dur_done(id self, SEL _cmd, double d, id anims, id done)
{
	(void)self;
	(void)_cmd;
	animate(d, 0, anims, done);
}

void view_m_animate_dur(id self, SEL _cmd, double d, id anims)
{
	(void)self;
	(void)_cmd;
	animate(d, 0, anims, 0);
}

void view_m_transition(id self, SEL _cmd, id view, double d, unsigned opts, id anims, id done)
{
	(void)self;
	(void)_cmd;
	(void)view;
	(void)opts;
	animate(d, 0, anims, done);
}

/* ---- small shared methods ------------------------------------------------------------------------ */

void view_m_nop(id self, SEL _cmd) { (void)self; (void)_cmd; }
void view_m_nop_obj(id self, SEL _cmd, id o) { (void)self; (void)_cmd; (void)o; }
void view_m_nop_bool(id self, SEL _cmd, signed char v) { (void)self; (void)_cmd; (void)v; }
void view_m_nop_bool2(id self, SEL _cmd, signed char a, signed char b) { (void)self; (void)_cmd; (void)a; (void)b; }
void view_m_nop_int(id self, SEL _cmd, int v) { (void)self; (void)_cmd; (void)v; }
void view_m_nop_float(id self, SEL _cmd, float v) { (void)self; (void)_cmd; (void)v; }
void view_m_nop_rect(id self, SEL _cmd, CGRect r) { (void)self; (void)_cmd; (void)r; }
id view_m_nil(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
id view_m_nil_obj(id self, SEL _cmd, id o) { (void)self; (void)_cmd; (void)o; return 0; }
id view_m_self(id self, SEL _cmd) { (void)_cmd; return self; }
signed char view_m_no(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
signed char view_m_yes(id self, SEL _cmd) { (void)self; (void)_cmd; return 1; }
int view_m_zero(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }

/* ---- UIView ------------------------------------------------------------------------------------- */

Class view_m_layer_class(id self, SEL _cmd) { (void)self; (void)_cmd; return CLS("CALayer"); }

id view_m_init(id self, SEL _cmd)
{
	(void)_cmd;
	CGRect zero = { { 0, 0 }, { 0, 0 } };
	return MSG(self, S("initWithFrame:"), W_RECT(zero));
}

id view_m_init_with_frame(id self, SEL _cmd, CGRect r)
{
	(void)_cmd;
	view_state *s = VS(self);
	reset_view_props(self, s);
	layer_set_frame(layer_state_of(create_layer(self, s)), r);
	return self;
}

id view_m_init_with_coder(id self, SEL _cmd, id coder)
{
	(void)_cmd;
	view_state *s = VS(self);
	reset_view_props(self, s);
	layer_state *l = layer_state_of(create_layer(self, s));
	if (coder_has(coder, "UIBounds"))
		MSG_STRET(&l->bounds, coder, S("decodeCGRectForKey:"), nsstr_const("UIBounds"));
	if (coder_has(coder, "UICenter"))
		MSG_STRET(&l->position, coder, S("decodeCGPointForKey:"), nsstr_const("UICenter"));
	if (coder_has(coder, "UITransform")) {
		CGAffineTransform t;
		MSG_STRET(&t, coder, S("decodeCGAffineTransformForKey:"), nsstr_const("UITransform"));
		layer_set_affine(l, t);
	}
	if (coder_has(coder, "UIAlpha"))
		l->opacity = coder_float(coder, "UIAlpha");
	l->hidden = (uint8_t)coder_bool(coder, "UIHidden");
	if (coder_has(coder, "UIOpaque"))
		l->opaque = (uint8_t)coder_bool(coder, "UIOpaque");
	l->masks_to_bounds = (uint8_t)coder_bool(coder, "UIClipsToBounds");
	s->background_color = objc_retain(coder_object(coder, "UIBackgroundColor"));
	s->autoresizing_mask = (unsigned int)coder_int(coder, "UIAutoresizingMask");
	if (coder_has(coder, "UIAutoresizeSubviews"))
		s->autoresizes_subviews = (uint8_t)coder_bool(coder, "UIAutoresizeSubviews");
	s->tag = coder_int(coder, "UITag");
	s->content_mode = coder_int(coder, "UIContentMode");
	if (coder_has(coder, "UIClearsContextBeforeDrawing"))
		s->clears_context = (uint8_t)coder_bool(coder, "UIClearsContextBeforeDrawing");
	if (coder_has(coder, "UIUserInteractionDisabled"))
		s->user_interaction = !coder_bool(coder, "UIUserInteractionDisabled");
	s->multiple_touch = (uint8_t)coder_bool(coder, "UIMultipleTouchEnabled");
	id subs = coder_object(coder, "UISubviews");
	unsigned int n = subs ? MSG(subs, S("count")) : 0;
	for (unsigned int i = 0; i < n; i++)
		insert_subview(self, MSG(subs, S("objectAtIndex:"), i), INT_MAX);
	return self;
}

void view_m_dealloc(id self, SEL _cmd)
{
	view_state *s = VS(self);
	id *subs = s->subviews, *gest = s->gestures;
	int nsub = s->nsub, ngest = s->ngest;
	s->subviews = s->gestures = NULL;
	s->nsub = s->capsub = s->ngest = s->capgest = 0;
	for (int i = 0; i < nsub; i++) {
		view_state *C = VS(subs[i]);
		C->superview = 0;
		if (C->layer)
			layer_remove_from_superlayer(C->layer);
		objc_release(subs[i]);
	}
	free(subs);
	for (int i = 0; i < ngest; i++)
		objc_release(gest[i]);
	free(gest);
	id bg = s->background_color;
	s->background_color = 0;
	objc_release(bg);
	uikit_props_release(&s->base.props);
	if (s->is_window) {
		uikit_window_remove(self);
		id rvc = s->root_vc;
		s->root_vc = 0;
		objc_release(rvc);
	}
	if (s->vc && VCS(s->vc)->view == self)
		VCS(s->vc)->view = 0;
	if (s->layer) {
		layer_state *l = layer_state_of(s->layer);
		if (l->delegate == self)
			l->delegate = 0;
		id layer = s->layer;
		s->layer = 0;
		objc_release(layer);
	}
	if (touch_view == self)
		touch_view = 0;
	SUPER("UIView", self, _cmd);
}

id view_m_layer(id self, SEL _cmd) { (void)_cmd; return layer_of(self); }

/* geometry */
CGRect view_m_frame(id self, SEL _cmd) { (void)_cmd; return layer_frame(VL(self)); }
void view_m_set_frame(id self, SEL _cmd, CGRect r) { (void)_cmd; set_frame(self, r); }
CGRect view_m_bounds(id self, SEL _cmd) { (void)_cmd; return VL(self)->bounds; }
void view_m_set_bounds(id self, SEL _cmd, CGRect r) { (void)_cmd; set_bounds(self, r); }
CGPoint view_m_center(id self, SEL _cmd) { (void)_cmd; return VL(self)->position; }
void view_m_set_center(id self, SEL _cmd, CGPoint p) { (void)_cmd; set_center(self, p); }
CGAffineTransform view_m_transform(id self, SEL _cmd) { (void)_cmd; return VL(self)->affine; }
void view_m_set_transform(id self, SEL _cmd, CGAffineTransform t) { (void)_cmd; set_transform(self, t); }
float view_m_scale(id self, SEL _cmd) { (void)_cmd; return VL(self)->contents_scale; }
void view_m_set_scale(id self, SEL _cmd, float v)
{
	(void)_cmd;
	if (objc_is_kind(layer_of(self), CLS("CAEAGLLayer")) && VL(self)->contents_scale != v)
		tlog("uikit: %s contentScaleFactor %.3f", object_class_name(self), v);
	VL(self)->contents_scale = v;
}
CGSize view_m_size_that_fits(id self, SEL _cmd, CGSize size) { (void)_cmd; (void)size; return VL(self)->bounds.size; }

void view_m_size_to_fit(id self, SEL _cmd)
{
	(void)_cmd;
	CGSize b = VL(self)->bounds.size, sz;
	MSG_STRET(&sz, self, S("sizeThatFits:"), W_SIZE(b));
	CGRect fr = layer_frame(VL(self));
	fr.size = sz;
	set_frame(self, fr);
}

CGPoint view_m_convert_point_to(id self, SEL _cmd, CGPoint p, id v) { (void)_cmd; return cgp(convert_point(dp(p), self, v)); }
CGPoint view_m_convert_point_from(id self, SEL _cmd, CGPoint p, id v) { (void)_cmd; return cgp(convert_point(dp(p), v, self)); }
CGRect view_m_convert_rect_to(id self, SEL _cmd, CGRect r, id v) { (void)_cmd; return convert_rect(r, self, v); }
CGRect view_m_convert_rect_from(id self, SEL _cmd, CGRect r, id v) { (void)_cmd; return convert_rect(r, v, self); }

/* rendering-related state */
float view_m_alpha(id self, SEL _cmd) { (void)_cmd; return VL(self)->opacity; }

void view_m_set_alpha(id self, SEL _cmd, float a)
{
	(void)_cmd;
	VL(self)->opacity = a;
	spinner_update();
}

signed char view_m_hidden(id self, SEL _cmd) { (void)_cmd; return (signed char)VL(self)->hidden; }

void view_m_set_hidden(id self, SEL _cmd, signed char h)
{
	(void)_cmd;
	VL(self)->hidden = h != 0;
	spinner_update();
}

signed char view_m_opaque(id self, SEL _cmd) { (void)_cmd; return (signed char)VL(self)->opaque; }
void view_m_set_opaque(id self, SEL _cmd, signed char v) { (void)_cmd; VL(self)->opaque = v != 0; }
signed char view_m_clips(id self, SEL _cmd) { (void)_cmd; return (signed char)VL(self)->masks_to_bounds; }
void view_m_set_clips(id self, SEL _cmd, signed char v) { (void)_cmd; VL(self)->masks_to_bounds = v != 0; }
id view_m_background(id self, SEL _cmd) { (void)_cmd; return VS(self)->background_color; }

void view_m_set_background(id self, SEL _cmd, id c)
{
	(void)_cmd;
	id copy = c ? MSG(c, S("copy")) : 0;
	view_state *s = VS(self);
	id old = s->background_color;
	s->background_color = copy;
	objc_release(old);
}

signed char view_m_clears(id self, SEL _cmd) { (void)_cmd; return (signed char)VS(self)->clears_context; }
void view_m_set_clears(id self, SEL _cmd, signed char v) { (void)_cmd; VS(self)->clears_context = v != 0; }
int view_m_content_mode(id self, SEL _cmd) { (void)_cmd; return VS(self)->content_mode; }
void view_m_set_content_mode(id self, SEL _cmd, int v) { (void)_cmd; VS(self)->content_mode = v; }
int view_m_tag(id self, SEL _cmd) { (void)_cmd; return VS(self)->tag; }
void view_m_set_tag(id self, SEL _cmd, int t) { (void)_cmd; VS(self)->tag = t; }
unsigned int view_m_autoresizing(id self, SEL _cmd) { (void)_cmd; return VS(self)->autoresizing_mask; }
void view_m_set_autoresizing(id self, SEL _cmd, unsigned int v) { (void)_cmd; VS(self)->autoresizing_mask = v; }
signed char view_m_autoresizes(id self, SEL _cmd) { (void)_cmd; return (signed char)VS(self)->autoresizes_subviews; }
void view_m_set_autoresizes(id self, SEL _cmd, signed char v) { (void)_cmd; VS(self)->autoresizes_subviews = v != 0; }

/* events */
signed char view_m_interaction(id self, SEL _cmd) { (void)_cmd; return (signed char)VS(self)->user_interaction; }
void view_m_set_interaction(id self, SEL _cmd, signed char v) { (void)_cmd; VS(self)->user_interaction = v != 0; }
signed char view_m_multitouch(id self, SEL _cmd) { (void)_cmd; return (signed char)VS(self)->multiple_touch; }
void view_m_set_multitouch(id self, SEL _cmd, signed char v) { (void)_cmd; VS(self)->multiple_touch = v != 0; }
signed char view_m_exclusive(id self, SEL _cmd) { (void)_cmd; return (signed char)VS(self)->exclusive_touch; }
void view_m_set_exclusive(id self, SEL _cmd, signed char v) { (void)_cmd; VS(self)->exclusive_touch = v != 0; }

/* p in the receiver's space */
signed char view_m_point_inside(id self, SEL _cmd, CGPoint p, id event)
{
	(void)_cmd;
	(void)event;
	return (signed char)uikit_rect_contains(VL(self)->bounds, p.x, p.y);
}

id view_m_hit_test(id self, SEL _cmd, CGPoint p, id event)
{
	(void)_cmd;
	layer_state *l = VL(self);
	if (l->hidden || !VS(self)->user_interaction || l->opacity < 0.01f)
		return 0;
	if ((MSG(self, S("pointInside:withEvent:"), W_POINT(p), event) & 0xff) == 0)
		return 0;
	for (int i = VS(self)->nsub - 1; i >= 0; i--) {
		view_state *s = VS(self);
		if (i >= s->nsub)
			continue;
		id sub = s->subviews[i];
		CGPoint q = cgp(layer_from_super(VL(sub), dp(p)));
		id hit = MSG(sub, S("hitTest:withEvent:"), W_POINT(q), event);
		if (hit)
			return hit;
	}
	return self;
}

id view_m_next_responder(id self, SEL _cmd)
{
	(void)_cmd;
	view_state *s = VS(self);
	return s->vc ? s->vc : s->superview;
}

id view_m_gestures(id self, SEL _cmd)
{
	(void)_cmd;
	view_state *s = VS(self);
	return s->ngest ? uikit_array(s->gestures, s->ngest) : 0;
}

void view_m_add_gesture(id self, SEL _cmd, id g)
{
	(void)_cmd;
	view_state *s = VS(self);
	if (!g || ids_index(s->gestures, s->ngest, g) >= 0)
		return;
	ids_insert(&s->gestures, &s->ngest, &s->capgest, s->ngest, objc_retain(g));
	if (objc_is_kind(g, CLS("UIGestureRecognizer")))
		OS(g)->view = self;
}

void view_m_remove_gesture(id self, SEL _cmd, id g)
{
	(void)_cmd;
	view_state *s = VS(self);
	int i = ids_index(s->gestures, s->ngest, g);
	if (i >= 0) {
		ids_remove_at(s->gestures, &s->ngest, i);
		objc_release(g);
	}
}

signed char view_m_end_editing(id self, SEL _cmd, signed char force) { (void)self; (void)_cmd; (void)force; return 1; }

/* hierarchy */
id view_m_superview(id self, SEL _cmd) { (void)_cmd; return VS(self)->superview; }

id view_m_subviews(id self, SEL _cmd)
{
	(void)_cmd;
	view_state *s = VS(self);
	return uikit_array(s->subviews, s->nsub);
}

id view_m_window(id self, SEL _cmd) { (void)_cmd; return window_of(self); }
void view_m_add_subview(id self, SEL _cmd, id sub) { (void)_cmd; insert_subview(self, sub, INT_MAX); }
void view_m_insert_at(id self, SEL _cmd, id sub, int i) { (void)_cmd; insert_subview(self, sub, i); }

void view_m_insert_above(id self, SEL _cmd, id sub, id sib)
{
	(void)_cmd;
	if (!sub)
		return;
	view_state *s = VS(self);
	int i = ids_index(s->subviews, s->nsub, sib);
	int own = VS(sub)->superview == self && ids_index(s->subviews, s->nsub, sub) < i;
	insert_subview(self, sub, i < 0 ? INT_MAX : own ? i : i + 1);
}

void view_m_insert_below(id self, SEL _cmd, id sub, id sib)
{
	(void)_cmd;
	if (!sub)
		return;
	view_state *s = VS(self);
	int i = ids_index(s->subviews, s->nsub, sib);
	int own = VS(sub)->superview == self && ids_index(s->subviews, s->nsub, sub) < i;
	insert_subview(self, sub, i < 0 ? 0 : own ? i - 1 : i);
}

void view_m_bring_front(id self, SEL _cmd, id sub)
{
	(void)_cmd;
	if (sub && VS(sub)->superview == self)
		insert_subview(self, sub, INT_MAX);
}

void view_m_send_back(id self, SEL _cmd, id sub)
{
	(void)_cmd;
	if (sub && VS(sub)->superview == self)
		insert_subview(self, sub, 0);
}

void view_m_exchange(id self, SEL _cmd, int i, int j)
{
	(void)_cmd;
	view_state *s = VS(self);
	int n = s->nsub;
	if (i < 0 || j < 0 || i >= n || j >= n || i == j)
		return;
	id t = s->subviews[i];
	s->subviews[i] = s->subviews[j];
	s->subviews[j] = t;
	/* the subviews' layers move to the end of the sublayers, in subview order */
	layer_state *L = VL(self);
	for (int k = 0; k < n; k++) {
		int x = layer_index_of(L, VS(s->subviews[k])->layer);
		if (x >= 0)
			ids_remove_at(L->sublayers, &L->nsub, x);
	}
	for (int k = 0; k < n; k++) {
		id sl = VS(s->subviews[k])->layer;
		if (sl)
			ids_insert(&L->sublayers, &L->nsub, &L->capsub, L->nsub, sl);
	}
}

void view_m_remove_from_superview(id self, SEL _cmd) { (void)_cmd; remove_from_superview(self); }
signed char view_m_is_descendant(id self, SEL _cmd, id v) { (void)_cmd; return (signed char)(v && is_ancestor(v, self)); }

static id find_tag(id v, int tag)
{
	view_state *s = VS(v);
	if (s->tag == tag)
		return v;
	for (int i = 0; i < s->nsub; i++) {
		id x = find_tag(s->subviews[i], tag);
		if (x)
			return x;
	}
	return 0;
}

id view_m_with_tag(id self, SEL _cmd, int tag) { (void)_cmd; return find_tag(self, tag); }

/* layout and display */
void view_m_set_needs_layout(id self, SEL _cmd) { (void)_cmd; set_needs_layout(self); }
void view_m_layout_if_needed(id self, SEL _cmd) { (void)_cmd; layout_if_needed(self); }
void view_m_set_needs_display(id self, SEL _cmd) { (void)_cmd; VL(self)->needs_display = 1; }
void view_m_set_needs_display_in(id self, SEL _cmd, CGRect r) { (void)_cmd; (void)r; VL(self)->needs_display = 1; }

static double nz(double v) { return v == 0 ? 0 : v; }   /* %g of -0 is "-0"; the web prints 0 */

id view_m_description(id self, SEL _cmd)
{
	(void)_cmd;
	char buf[384];
	size_t n = 0;
	layer_state *l = VL(self);
	CGRect fr = layer_frame(l);
	n += snprintf(buf + n, sizeof(buf) - n, "<%s: 0x%x; frame = (%g %g; %g %g)", object_class_name(self), (unsigned)self,
	              nz(fr.origin.x), nz(fr.origin.y), nz(fr.size.width), nz(fr.size.height));
	CGAffineTransform t = l->affine;
	if (n < sizeof(buf) && !affine_is_identity(t))
		n += snprintf(buf + n, sizeof(buf) - n, "; transform = [%g, %g, %g, %g, %g, %g]", nz(t.a), nz(t.b), nz(t.c),
		              nz(t.d), nz(t.tx), nz(t.ty));
	if (n < sizeof(buf) && l->hidden)
		n += snprintf(buf + n, sizeof(buf) - n, "; hidden = YES");
	id layer = layer_of(self);
	if (n < sizeof(buf))
		snprintf(buf + n, sizeof(buf) - n, "; layer = <%s: 0x%x>>", object_class_name(layer), (unsigned)layer);
	return nsstr(buf);
}

/* +beginAnimations:context: ... +commitAnimations */
void view_m_begin_animations(id self, SEL _cmd, id ident, void *context)
{
	(void)self;
	(void)_cmd;
	anim_rec *a = calloc(1, sizeof(*a));
	a->ident = objc_retain(ident);
	a->context = (uint32_t)(uintptr_t)context;
	a->duration = 0.2;
	if (anim_n == anim_cap) {
		anim_cap = anim_cap ? anim_cap * 2 : 4;
		anim_stack = realloc(anim_stack, anim_cap * sizeof(*anim_stack));
	}
	anim_stack[anim_n++] = a;
}

void view_m_commit_animations(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	if (anim_n)
		commit_animation(anim_stack[--anim_n]);
}

void view_m_anim_delegate(id self, SEL _cmd, id d)
{
	(void)self;
	(void)_cmd;
	anim_rec *a = anim_top();
	if (a)
		a->delegate = d;
}

void view_m_anim_will_start(id self, SEL _cmd, SEL sel)
{
	(void)self;
	(void)_cmd;
	anim_rec *a = anim_top();
	if (a)
		a->will_start = sel;
}

void view_m_anim_did_stop(id self, SEL _cmd, SEL sel)
{
	(void)self;
	(void)_cmd;
	anim_rec *a = anim_top();
	if (a)
		a->did_stop = sel;
}

void view_m_anim_duration(id self, SEL _cmd, double d)
{
	(void)self;
	(void)_cmd;
	anim_rec *a = anim_top();
	if (a)
		a->duration = d > 0 ? d : 0;
}

void view_m_anim_delay(id self, SEL _cmd, double d)
{
	(void)self;
	(void)_cmd;
	anim_rec *a = anim_top();
	if (a)
		a->delay = d > 0 ? d : 0;
}

void view_m_anim_transition(id self, SEL _cmd, int transition, id view, signed char cache)
{
	(void)self;
	(void)_cmd;
	(void)transition;
	(void)view;
	(void)cache;
}

void view_m_set_anims_enabled(id self, SEL _cmd, signed char v) { (void)self; (void)_cmd; anims_enabled = v != 0; }
signed char view_m_anims_enabled(id self, SEL _cmd) { (void)self; (void)_cmd; return (signed char)anims_enabled; }

/* ---- UIWindow ------------------------------------------------------------------------------------- */

id view_m_win_init_with_frame(id self, SEL _cmd, CGRect r)
{
	id res = SUPER("UIWindow", self, _cmd, W_RECT(r));
	if (!res)
		return 0;
	WS(res);
	VL(res)->hidden = 1;   /* windows are hidden until made visible */
	return res;
}

id view_m_win_init_with_coder(id self, SEL _cmd, id coder)
{
	id res = SUPER("UIWindow", self, _cmd, coder);
	if (res)
		WS(res);
	return res;
}

void view_m_win_make_key(id self, SEL _cmd)
{
	(void)_cmd;
	WS(self);
	make_key(self);
}

void view_m_win_make_key_visible(id self, SEL _cmd)
{
	(void)_cmd;
	WS(self);
	VL(self)->hidden = 0;
	uikit_window_front(self);
	make_key(self);
	spinner_update();
}

void view_m_win_set_hidden(id self, SEL _cmd, signed char h)
{
	(void)_cmd;
	WS(self);
	VL(self)->hidden = h != 0;
	if (!h)
		uikit_window_front(self);
	spinner_update();
}

signed char view_m_win_is_key(id self, SEL _cmd) { (void)_cmd; return UIAPP.key_window == self; }
float view_m_win_level(id self, SEL _cmd) { (void)_cmd; return WS(self)->level; }
void view_m_win_set_level(id self, SEL _cmd, float v) { (void)_cmd; WS(self)->level = v; }
id view_m_win_screen(id self, SEL _cmd) { (void)self; (void)_cmd; return MSG(CLS("UIScreen"), S("mainScreen")); }
id view_m_win_next_responder(id self, SEL _cmd) { (void)self; (void)_cmd; return UIAPP.app; }
id view_m_win_root_vc(id self, SEL _cmd) { (void)_cmd; return WS(self)->root_vc; }

void view_m_win_set_root_vc(id self, SEL _cmd, id vc)
{
	(void)_cmd;
	view_state *s = WS(self);
	if (s->root_vc == vc)
		return;
	id old = s->root_vc;
	if (old) {
		id ov = VCS(old)->view;
		if (ov && VS(ov)->superview == self)
			remove_from_superview(ov);
	}
	s->root_vc = objc_retain(vc);
	objc_release(old);
	if (!vc)
		return;
	id view = MSG(vc, S("view"));
	if (!view)
		return;
	int o = choose_orientation(vc);
	UIAPP.status_bar_orientation = o;
	apply_root_geometry(self, view, o);
	MSG(vc, S("viewWillAppear:"), 0);
	MSG(self, S("addSubview:"), view);
	MSG(vc, S("viewDidAppear:"), 0);
}

CGPoint view_m_win_convert_to_window(id self, SEL _cmd, CGPoint p, id w)
{
	(void)_cmd;
	uikit_dpoint s = to_screen(self, dp(p));
	return cgp(w ? from_screen(w, s) : s);
}

CGPoint view_m_win_convert_from_window(id self, SEL _cmd, CGPoint p, id w)
{
	(void)_cmd;
	return cgp(from_screen(self, w ? to_screen(w, dp(p)) : dp(p)));
}

/* guest code redelivers the live touches: the touch module's HLE-private
 * -[UIEvent hleSendTouchesToWindow:] (web kit.touches.sendEvent(event, window)) */
void view_m_win_send_event(id self, SEL _cmd, id event)
{
	(void)_cmd;
	if (event && objc_responds(event, S("hleSendTouchesToWindow:")))
		MSG(event, S("hleSendTouchesToWindow:"), self);
}

/* ---- UIViewController --------------------------------------------------------------------------- */

id view_m_vc_init(id self, SEL _cmd)
{
	(void)_cmd;
	return MSG(self, S("initWithNibName:bundle:"), 0, 0);
}

id view_m_vc_init_with_nib(id self, SEL _cmd, id name, id bundle)
{
	(void)_cmd;
	id n = name ? MSG(name, S("copy")) : 0;
	vc_state *s = VCS(self);
	id old_name = s->nib_name, old_bundle = s->bundle;
	s->nib_name = n;
	s->bundle = objc_retain(bundle);
	objc_release(old_name);
	objc_release(old_bundle);
	return self;
}

id view_m_vc_init_with_coder(id self, SEL _cmd, id coder)
{
	(void)_cmd;
	id n = objc_retain(coder_object(coder, "UINibName"));
	vc_state *s = VCS(self);
	id old = s->nib_name;
	s->nib_name = n;
	objc_release(old);
	/* a view archived with the controller (UIKit's "UIView" key): no -loadView then */
	id v = coder_object(coder, "UIView");
	if (v)
		set_view(self, v);
	return self;
}

void view_m_vc_dealloc(id self, SEL _cmd)
{
	vc_state *s = VCS(self);
	if (s->view) {
		id v = s->view;
		if (VS(v)->vc == self)
			VS(v)->vc = 0;
		s->view = 0;
		objc_release(v);
	}
	release_children(s);
	id name = s->nib_name, bundle = s->bundle, title = s->title;
	s->nib_name = s->bundle = s->title = 0;
	objc_release(name);
	objc_release(bundle);
	objc_release(title);
	uikit_props_release(&VCS(self)->base.props);
	SUPER("UIViewController", self, _cmd);
}

id view_m_vc_view(id self, SEL _cmd) { (void)_cmd; return loaded_view(self); }
void view_m_vc_set_view(id self, SEL _cmd, id v) { (void)_cmd; set_view(self, v); }
signed char view_m_vc_is_loaded(id self, SEL _cmd) { (void)_cmd; return VCS(self)->view != 0; }

/* UIKit would load nibName from the bundle; only MainWindow.nib is emulated, so other nibs give an empty view */
void view_m_vc_load_view(id self, SEL _cmd)
{
	(void)_cmd;
	id nib = VCS(self)->nib_name;
	if (nib) {
		const char *n = nsstr_utf8(nib);
		char key[96];
		snprintf(key, sizeof(key), "nib:%s", n ? n : "?");
		objc_warn_once(key, "uikit: nib %s is not loaded; %s gets an empty view", n ? n : "?", object_class_name(self));
	}
	id v = MSG(CLS("UIView"), S("alloc"));
	CGRect fr = application_frame();
	MSG(v, S("initWithFrame:"), W_RECT(fr));
	VS(v)->autoresizing_mask = AR_WIDTH | AR_HEIGHT;
	set_view(self, v);
	objc_release(v);
}

id view_m_vc_nib_name(id self, SEL _cmd) { (void)_cmd; return VCS(self)->nib_name; }
id view_m_vc_nib_bundle(id self, SEL _cmd) { (void)_cmd; return VCS(self)->bundle; }
id view_m_vc_title(id self, SEL _cmd) { (void)_cmd; return VCS(self)->title; }

void view_m_vc_set_title(id self, SEL _cmd, id t)
{
	(void)_cmd;
	id copy = t ? MSG(t, S("copy")) : 0;
	vc_state *s = VCS(self);
	id old = s->title;
	s->title = copy;
	objc_release(old);
}

/* the next responder of a controller is its view's superview */
id view_m_vc_next_responder(id self, SEL _cmd)
{
	(void)_cmd;
	id v = VCS(self)->view;
	return v ? VS(v)->superview : 0;
}

/* rotation (iOS 6+ API; UIKit does not call -shouldAutorotateToInterfaceOrientation: for this SDK) */
int view_m_vc_orientation(id self, SEL _cmd) { (void)self; (void)_cmd; return UIAPP.status_bar_orientation; }
/* UIInterfaceOrientationMaskAllButUpsideDown (iPhone) */
unsigned int view_m_vc_supported(id self, SEL _cmd) { (void)self; (void)_cmd; return 0x1a; }
signed char view_m_vc_should_rotate_to(id self, SEL _cmd, int o) { (void)self; (void)_cmd; return o == 1; }
void view_m_vc_rotate(id self, SEL _cmd, int o, double duration) { (void)self; (void)_cmd; (void)o; (void)duration; }

/* presentation is not emulated */
static void not_presented(id self, id vc, const char *how)
{
	char key[96];
	snprintf(key, sizeof(key), "present:%s", object_class_name(vc));
	objc_warn_once(key, "uikit: %s %s from %s is not shown", how, object_class_name(vc), object_class_name(self));
}

static void not_dismissed(id self, const char *how)
{
	char key[96];
	snprintf(key, sizeof(key), "dismiss:%s", object_class_name(self));
	objc_warn_once(key, "uikit: %s on %s (nothing is presented)", how, object_class_name(self));
}

void view_m_vc_present_modal(id self, SEL _cmd, id vc, signed char animated)
{
	(void)_cmd;
	(void)animated;
	not_presented(self, vc, "presentModalViewController");
}

void view_m_vc_present(id self, SEL _cmd, id vc, signed char animated, id completion)
{
	(void)_cmd;
	(void)animated;
	(void)completion;
	not_presented(self, vc, "presentViewController");
}

void view_m_vc_dismiss_modal(id self, SEL _cmd, signed char animated)
{
	(void)_cmd;
	(void)animated;
	not_dismissed(self, "dismissModalViewControllerAnimated:");
}

void view_m_vc_dismiss(id self, SEL _cmd, signed char animated, id completion)
{
	(void)_cmd;
	(void)animated;
	(void)completion;
	not_dismissed(self, "dismissViewControllerAnimated:");
}

id view_m_vc_parent(id self, SEL _cmd) { (void)_cmd; return VCS(self)->parent; }

id view_m_vc_children(id self, SEL _cmd)
{
	(void)_cmd;
	vc_state *s = VCS(self);
	return uikit_array(s->children, s->nchildren);
}

void view_m_vc_add_child(id self, SEL _cmd, id c)
{
	(void)_cmd;
	vc_state *s = VCS(self);
	if (!c || ids_index(s->children, s->nchildren, c) >= 0)
		return;
	ids_insert(&s->children, &s->nchildren, &s->capchildren, s->nchildren, objc_retain(c));
	VCS(c)->parent = self;
}

void view_m_vc_remove_from_parent(id self, SEL _cmd)
{
	(void)_cmd;
	id p = VCS(self)->parent;
	if (!p)
		return;
	vc_state *ps = VCS(p);
	int i = ids_index(ps->children, ps->nchildren, self);
	VCS(self)->parent = 0;
	if (i >= 0) {
		ids_remove_at(ps->children, &ps->nchildren, i);
		objc_release(self);
	}
}

/* ---- UINavigationController: a view-controller stack; nothing is shown ------------------------- */

id view_m_nav_init_with_root(id self, SEL _cmd, id vc)
{
	(void)_cmd;
	id res = MSG(self, S("initWithNibName:bundle:"), 0, 0);
	if (res && vc)
		MSG(res, S("pushViewController:animated:"), vc, 0);
	return res;
}

void view_m_nav_set_controllers(id self, SEL _cmd, id arr)
{
	(void)_cmd;
	release_children(VCS(self));
	unsigned int n = arr ? MSG(arr, S("count")) : 0;
	for (unsigned int i = 0; i < n; i++) {
		id c = MSG(arr, S("objectAtIndex:"), i);
		vc_state *s = VCS(self);
		ids_insert(&s->children, &s->nchildren, &s->capchildren, s->nchildren, objc_retain(c));
		VCS(c)->parent = self;
	}
}

void view_m_nav_push(id self, SEL _cmd, id vc, signed char animated)
{
	(void)_cmd;
	(void)animated;
	MSG(self, S("addChildViewController:"), vc);
}

id view_m_nav_pop(id self, SEL _cmd, signed char animated)
{
	(void)_cmd;
	(void)animated;
	vc_state *s = VCS(self);
	if (s->nchildren <= 1)
		return 0;
	id vc = s->children[--s->nchildren];
	VCS(vc)->parent = 0;
	return objc_autorelease(vc);
}

id view_m_nav_pop_to_root(id self, SEL _cmd, signed char animated)
{
	(void)_cmd;
	(void)animated;
	vc_state *s = VCS(self);
	if (s->nchildren <= 1)
		return 0;
	int n = s->nchildren - 1;
	id *popped = malloc(n * sizeof(id));
	memcpy(popped, s->children + 1, n * sizeof(id));
	s->nchildren = 1;
	for (int i = 0; i < n; i++)
		VCS(popped[i])->parent = 0;
	id res = uikit_array(popped, n);
	for (int i = 0; i < n; i++)
		objc_release(popped[i]);
	free(popped);
	return res;
}

id view_m_nav_top(id self, SEL _cmd)
{
	(void)_cmd;
	vc_state *s = VCS(self);
	return s->nchildren ? s->children[s->nchildren - 1] : 0;
}

/* ---- UIImageView (no rendering; image and animation state only) ------------------------------- */

id view_m_img_init_with_image(id self, SEL _cmd, id img)
{
	(void)_cmd;
	CGRect fr = { { 0, 0 }, { 0, 0 } };
	if (img)
		MSG_STRET(&fr.size, img, S("size"));
	id res = MSG(self, S("initWithFrame:"), W_RECT(fr));
	if (res)
		MSG(res, S("setImage:"), img);
	return res;
}

id view_m_img_init_with_images(id self, SEL _cmd, id img, id hi)
{
	(void)_cmd;
	id res = MSG(self, S("initWithImage:"), img);
	if (res)
		MSG(res, S("setHighlightedImage:"), hi);
	return res;
}

void view_m_img_start(id self, SEL _cmd) { (void)_cmd; VS(self)->img_animating = 1; }
void view_m_img_stop(id self, SEL _cmd) { (void)_cmd; VS(self)->img_animating = 0; }
signed char view_m_img_animating(id self, SEL _cmd) { (void)_cmd; return (signed char)VS(self)->img_animating; }

/* ---- UIScrollView: properties; contentOffset is bounds.origin ------------------------------------ */

CGPoint view_m_scroll_offset(id self, SEL _cmd) { (void)_cmd; return VL(self)->bounds.origin; }

void view_m_scroll_set_offset(id self, SEL _cmd, CGPoint p)
{
	(void)_cmd;
	CGRect b = VL(self)->bounds;
	b.origin = p;
	set_bounds(self, b);
}

void view_m_scroll_set_offset_anim(id self, SEL _cmd, CGPoint p, signed char animated)
{
	(void)animated;
	view_m_scroll_set_offset(self, _cmd, p);
}

void view_m_scroll_to_visible(id self, SEL _cmd, CGRect r, signed char animated) { (void)self; (void)_cmd; (void)r; (void)animated; }

/* ---- UIActivityIndicatorView: the spinner overlay shows while one is animating and visible ------- */

static float indicator_size(int style) { return style == 0 ? 37 : 20; }   /* WhiteLarge 37 pt, White and Gray 20 pt */

static void init_indicator(id v, int style)
{
	view_state *s = VS(v);
	s->ind_style = style;
	s->ind_hides_when_stopped = 1;
	if (!spin_has(v))
		VL(v)->hidden = 1;   /* stopped and hidesWhenStopped */
}

id view_m_ind_init_with_style(id self, SEL _cmd, int style)
{
	(void)_cmd;
	float n = indicator_size(style);
	CGRect fr = { { 0, 0 }, { n, n } };
	id res = MSG(self, S("initWithFrame:"), W_RECT(fr));
	if (res)
		init_indicator(res, style);
	return res;
}

id view_m_ind_init_with_frame(id self, SEL _cmd, CGRect r)
{
	id res = SUPER("UIActivityIndicatorView", self, _cmd, W_RECT(r));
	if (res)
		init_indicator(res, 1);
	return res;
}

id view_m_ind_init_with_coder(id self, SEL _cmd, id coder)
{
	id res = SUPER("UIActivityIndicatorView", self, _cmd, coder);
	if (res) {
		init_indicator(res, coder_has(coder, "UIActivityIndicatorViewStyle") ? coder_int(coder, "UIActivityIndicatorViewStyle") : 1);
		if (coder_has(coder, "UIHidesWhenStopped"))
			VS(res)->ind_hides_when_stopped = (uint8_t)coder_bool(coder, "UIHidesWhenStopped");
		if (coder_bool(coder, "UIAnimating"))
			MSG(res, S("startAnimating"));
	}
	return res;
}

void view_m_ind_start(id self, SEL _cmd)
{
	(void)_cmd;
	if (spin_has(self))
		return;
	ids_insert(&spin_views, &nspin, &capspin, nspin, self);
	VL(self)->hidden = 0;
	spinner_update();
}

void view_m_ind_stop(id self, SEL _cmd)
{
	(void)_cmd;
	if (!spin_remove(self))
		return;
	if (VS(self)->ind_hides_when_stopped)
		VL(self)->hidden = 1;
	spinner_update();
}

signed char view_m_ind_animating(id self, SEL _cmd) { (void)_cmd; return (signed char)spin_has(self); }
int view_m_ind_style(id self, SEL _cmd) { (void)_cmd; return VS(self)->ind_style; }
void view_m_ind_set_style(id self, SEL _cmd, int st) { (void)_cmd; VS(self)->ind_style = st; }
signed char view_m_ind_hides(id self, SEL _cmd) { (void)_cmd; return (signed char)VS(self)->ind_hides_when_stopped; }

void view_m_ind_set_hides(id self, SEL _cmd, signed char v)
{
	(void)_cmd;
	VS(self)->ind_hides_when_stopped = v != 0;
	if (v && !spin_has(self)) {
		VL(self)->hidden = 1;
		spinner_update();
	}
}

void view_m_ind_dealloc(id self, SEL _cmd)
{
	if (spin_remove(self))
		spinner_update();
	SUPER("UIActivityIndicatorView", self, _cmd);
}

/* ---- UIControl and UIButton (SDK-only: stored state, no drawing) --------------------------------- */

void view_m_ctl_add_target(id self, SEL _cmd, id target, SEL action, unsigned int events)
{
	(void)_cmd;
	view_state *s = VS(self);
	if (s->ntargets == s->captargets) {
		s->captargets = s->captargets ? s->captargets * 2 : 4;
		s->targets = realloc(s->targets, s->captargets * sizeof(*s->targets));
	}
	s->targets[s->ntargets++] = (control_target){ target, action, events };
}

void view_m_ctl_remove_target(id self, SEL _cmd, id target, SEL action, unsigned int events)
{
	(void)_cmd;
	(void)events;
	view_state *s = VS(self);
	int k = 0;
	for (int i = 0; i < s->ntargets; i++)
		if (!(s->targets[i].target == target && (!action || s->targets[i].action == action)))
			s->targets[k++] = s->targets[i];
	s->ntargets = k;
}

void view_m_ctl_send_actions(id self, SEL _cmd, unsigned int events)
{
	(void)_cmd;
	view_state *s = VS(self);
	int n = s->ntargets;
	if (!n)
		return;
	control_target *list = malloc(n * sizeof(*list));   /* an action may change the targets */
	memcpy(list, s->targets, n * sizeof(*list));
	for (int i = 0; i < n; i++)
		if (list[i].events & events)
			MSG(list[i].target, list[i].action, self, 0);
	free(list);
}

static int prop_flag(id self, const char *name, int def)
{
	const uint32_t *w = uikit_prop_get(self, name);
	return w ? (signed char)w[0] != 0 : def;
}

unsigned int view_m_ctl_state(id self, SEL _cmd)
{
	(void)_cmd;
	return (prop_flag(self, "highlighted", 0) ? 1 : 0) | (prop_flag(self, "enabled", 1) ? 0 : 2) |
	       (prop_flag(self, "selected", 0) ? 4 : 0);
}

id view_m_btn_with_type(id self, SEL _cmd, int type)
{
	(void)_cmd;
	id b = MSG(self, S("alloc"));
	CGRect zero = { { 0, 0 }, { 0, 0 } };
	MSG(b, S("initWithFrame:"), W_RECT(zero));
	VS(b)->button_type = type;
	return objc_autorelease(b);
}

int view_m_btn_type(id self, SEL _cmd) { (void)_cmd; return VS(self)->button_type; }

/* per-state values of UIButton */
static int button_key(SEL cmd, int setter)
{
	static const char *const setters[5] = { "setTitle:forState:", "setImage:forState:", "setBackgroundImage:forState:",
	                                        "setTitleColor:forState:", "setTitleShadowColor:forState:" };
	static const char *const getters[5] = { "titleForState:", "imageForState:", "backgroundImageForState:",
	                                        "titleColorForState:", "titleShadowColorForState:" };
	const char *n = sel_name(cmd);
	for (int k = 0; k < 5; k++)
		if (strcmp(n, setter ? setters[k] : getters[k]) == 0)
			return k;
	return -1;
}

static button_value *button_find(view_state *s, int key, unsigned int state)
{
	for (int i = 0; i < s->nbvals; i++)
		if (s->bvals[i].key == key && s->bvals[i].state == state)
			return &s->bvals[i];
	return NULL;
}

void view_m_btn_set(id self, SEL _cmd, id v, unsigned int state)
{
	int key = button_key(_cmd, 1);
	if (key < 0)
		return;
	view_state *s = VS(self);
	button_value *b = button_find(s, key, state);
	if (!b) {
		if (s->nbvals == s->capbvals) {
			s->capbvals = s->capbvals ? s->capbvals * 2 : 4;
			s->bvals = realloc(s->bvals, s->capbvals * sizeof(*s->bvals));
		}
		b = &s->bvals[s->nbvals++];
		*b = (button_value){ key, state, 0 };
	}
	id old = b->value;
	b->value = objc_retain(v);
	objc_release(old);
}

id view_m_btn_get(id self, SEL _cmd, unsigned int state)
{
	int key = button_key(_cmd, 0);
	if (key < 0)
		return 0;
	view_state *s = VS(self);
	button_value *b = button_find(s, key, state);
	if (b && b->value)
		return b->value;
	b = button_find(s, key, 0);
	return b ? b->value : 0;
}

void view_m_btn_dealloc(id self, SEL _cmd)
{
	release_button_values(VS(self));
	SUPER("UIButton", self, _cmd);
}

/* ---- UIWebView ------------------------------------------------------------------------------------- */

static void no_web(void) { objc_warn_once("webview", "uikit: UIWebView loads nothing (no web content in the port)"); }

/* a load fails on the next run loop pass, as on an iPhone without a network:
 * the delegate hears webView:didFailLoadWithError: (NSURLErrorNotConnectedToInternet).
 * modal web dialogs may close themselves then. */
static void web_failed(void *arg)
{
	id self = (id)(uintptr_t)arg;
	const uint32_t *d = uikit_prop_get(self, "delegate");
	id delegate = d ? (id)d[0] : 0;
	SEL sel = S("webView:didFailLoadWithError:");
	if (delegate && objc_responds(delegate, sel)) {
		id info = MSG(CLS("NSDictionary"), S("dictionaryWithObject:forKey:"),
		              nsstr("The Internet connection appears to be offline."), nsstr("NSLocalizedDescription"));
		id err = MSG(CLS("NSError"), S("errorWithDomain:code:userInfo:"), nsstr("NSURLErrorDomain"), -1009, info);
		MSG(delegate, sel, self, err);
	}
	objc_release(self);
}

static void web_load(id self)
{
	no_web();
	rl_post(web_failed, (void *)(uintptr_t)objc_retain(self));
}

void view_m_web_load_request(id self, SEL _cmd, id request) { (void)_cmd; (void)request; web_load(self); }
void view_m_web_load_html(id self, SEL _cmd, id html, id base) { (void)_cmd; (void)html; (void)base; web_load(self); }

/* ---- NSObject-based SDK classes: a property bag -------------------------------------------------- */

static void sdk_release(id self)
{
	obj_state *s = objc_state(self);
	if (s && s->base.magic == UIKIT_MAGIC_OBJ)
		uikit_props_release(&s->base.props);
}

void view_m_navitem_dealloc(id self, SEL _cmd) { sdk_release(self); SUPER("UINavigationItem", self, _cmd); }
void view_m_baritem_dealloc(id self, SEL _cmd) { sdk_release(self); SUPER("UIBarItem", self, _cmd); }
void view_m_gesture_dealloc(id self, SEL _cmd) { sdk_release(self); SUPER("UIGestureRecognizer", self, _cmd); }
void view_m_popover_dealloc(id self, SEL _cmd) { sdk_release(self); SUPER("UIPopoverController", self, _cmd); }

id view_m_gesture_init(id self, SEL _cmd, id target, SEL action)
{
	(void)_cmd;
	obj_state *s = OS(self);
	s->target = target;
	s->action = action;
	return self;
}

id view_m_gesture_view(id self, SEL _cmd) { (void)_cmd; return OS(self)->view; }

id view_m_popover_init(id self, SEL _cmd, id vc)
{
	(void)_cmd;
	OS(self);
	MSG(self, S("setContentViewController:"), vc);
	return self;
}

void view_m_popover_present(id self, SEL _cmd, CGRect r, id view, unsigned int arrows, signed char animated)
{
	(void)self;
	(void)_cmd;
	(void)r;
	(void)view;
	(void)arrows;
	(void)animated;
	objc_warn_once("popover", "uikit: UIPopoverController is not shown (iPhone)");
}

/* ---- the C API (geometry.h) ---------------------------------------------------------------------- */

id uikit_game_view(void)
{
	if (touch_view)
		return touch_view;
	id w = UIAPP.key_window;
	if (!w)
		return 0;
	id vc = VS(w)->root_vc;
	id v = vc ? VCS(vc)->view : 0;
	return v ? v : w;
}

void uikit_set_touch_view(id view) { touch_view = view; }
int uikit_is_view(id obj) { return objc_is_kind(obj, CLS("UIView")); }
int uikit_is_window(id obj) { return uikit_is_view(obj) && VS(obj)->is_window; }
id uikit_view_window(id view) { return view ? window_of(view) : 0; }
int uikit_view_visible(id view) { return view && visible(view); }
CGPoint uikit_view_to_screen(id view, CGPoint p) { return cgp(to_screen(view, dp(p))); }
CGPoint uikit_view_from_screen(id view, CGPoint p) { return cgp(from_screen(view, dp(p))); }
CGPoint uikit_convert_point(CGPoint p, id from, id to) { return cgp(convert_point(dp(p), from, to)); }
CGPoint uikit_convert_point_to_view(id view, CGPoint p) { return cgp(convert_point(dp(p), 0, view)); }

int uikit_touch_windows(id *out, int max)
{
	int n = 0;
	id *list = malloc((UIAPP.nwindows + 1) * sizeof(id));
	int *order = malloc((UIAPP.nwindows + 1) * sizeof(int));
	for (int i = 0; i < UIAPP.nwindows; i++)
		if (!VL(UIAPP.windows[i])->hidden) {
			list[n] = UIAPP.windows[i];
			order[n++] = i;
		}
	/* higher level first, then the most recently ordered front (later in the list) */
	for (int i = 1; i < n; i++)
		for (int j = i; j > 0; j--) {
			float la = VS(list[j - 1])->level, lb = VS(list[j])->level;
			if (!(lb > la || (lb == la && order[j] > order[j - 1])))
				break;
			id tw = list[j];
			list[j] = list[j - 1];
			list[j - 1] = tw;
			int to = order[j];
			order[j] = order[j - 1];
			order[j - 1] = to;
		}
	if (n > max)
		n = max;
	if (n > 0)
		memcpy(out, list, n * sizeof(id));
	free(list);
	free(order);
	return n < 0 ? 0 : n;
}

void uikit_view_set_needs_layout(id view)
{
	if (view)
		set_needs_layout(view);
}

int uikit_view_needs_layout(id view) { return view && VS(view)->needs_layout; }

void uikit_view_layout_if_needed(id view)
{
	if (view)
		layout_if_needed(view);
}

/* ---- setup: the stored properties ------------------------------------------------------------- */

static const uikit_prop_spec view_props[] = {
	/* UIView */
	{ "UIView", "tintColor", NULL, '@', 'r', { 0 } },
	{ "UIView", "tintAdjustmentMode", NULL, 'i', 0, { 0 } },
	{ "UIView", "contentStretch", NULL, 'R', 0, { 0, 0, 1, 1 } },
	/* UIViewController */
	{ "UIViewController", "wantsFullScreenLayout", NULL, 'c', 0, { 0 } },
	{ "UIViewController", "modalPresentationStyle", NULL, 'i', 0, { 0 } },
	{ "UIViewController", "modalTransitionStyle", NULL, 'i', 0, { 0 } },
	{ "UIViewController", "edgesForExtendedLayout", NULL, 'I', 0, { 15 } },
	{ "UIViewController", "extendedLayoutIncludesOpaqueBars", NULL, 'c', 0, { 0 } },
	{ "UIViewController", "automaticallyAdjustsScrollViewInsets", NULL, 'c', 0, { 1 } },
	{ "UIViewController", "hidesBottomBarWhenPushed", NULL, 'c', 0, { 0 } },
	{ "UIViewController", "contentSizeForViewInPopover", NULL, 'Z', 0, { 320, 1100 } },
	{ "UIViewController", "tabBarItem", NULL, '@', 'r', { 0 } },
	/* UIImageView */
	{ "UIImageView", "image", NULL, '@', 'r', { 0 } },
	{ "UIImageView", "highlightedImage", NULL, '@', 'r', { 0 } },
	{ "UIImageView", "animationImages", NULL, '@', 'y', { 0 } },
	{ "UIImageView", "highlightedAnimationImages", NULL, '@', 'y', { 0 } },
	{ "UIImageView", "animationDuration", NULL, 'd', 0, { 0 } },
	{ "UIImageView", "animationRepeatCount", NULL, 'i', 0, { 0 } },
	{ "UIImageView", "highlighted", "isHighlighted", 'c', 0, { 0 } },
	/* UIScrollView */
	{ "UIScrollView", "contentSize", NULL, 'Z', 0, { 0, 0 } },
	{ "UIScrollView", "contentInset", NULL, 'E', 0, { 0, 0, 0, 0 } },
	{ "UIScrollView", "scrollIndicatorInsets", NULL, 'E', 0, { 0, 0, 0, 0 } },
	{ "UIScrollView", "scrollEnabled", "isScrollEnabled", 'c', 0, { 1 } },
	{ "UIScrollView", "pagingEnabled", "isPagingEnabled", 'c', 0, { 0 } },
	{ "UIScrollView", "bounces", NULL, 'c', 0, { 1 } },
	{ "UIScrollView", "alwaysBounceVertical", NULL, 'c', 0, { 0 } },
	{ "UIScrollView", "alwaysBounceHorizontal", NULL, 'c', 0, { 0 } },
	{ "UIScrollView", "showsHorizontalScrollIndicator", NULL, 'c', 0, { 1 } },
	{ "UIScrollView", "showsVerticalScrollIndicator", NULL, 'c', 0, { 1 } },
	{ "UIScrollView", "directionalLockEnabled", "isDirectionalLockEnabled", 'c', 0, { 0 } },
	{ "UIScrollView", "delaysContentTouches", NULL, 'c', 0, { 1 } },
	{ "UIScrollView", "canCancelContentTouches", NULL, 'c', 0, { 1 } },
	{ "UIScrollView", "scrollsToTop", NULL, 'c', 0, { 1 } },
	{ "UIScrollView", "decelerationRate", NULL, 'f', 0, { 0.998f } },
	{ "UIScrollView", "zoomScale", NULL, 'f', 0, { 1 } },
	{ "UIScrollView", "minimumZoomScale", NULL, 'f', 0, { 1 } },
	{ "UIScrollView", "maximumZoomScale", NULL, 'f', 0, { 1 } },
	{ "UIScrollView", "bouncesZoom", NULL, 'c', 0, { 1 } },
	{ "UIScrollView", "indicatorStyle", NULL, 'i', 0, { 0 } },
	{ "UIScrollView", "delegate", NULL, '@', 'a', { 0 } },
	/* UIActivityIndicatorView */
	{ "UIActivityIndicatorView", "color", NULL, '@', 'r', { 0 } },
	/* UIControl */
	{ "UIControl", "enabled", "isEnabled", 'c', 0, { 1 } },
	{ "UIControl", "selected", "isSelected", 'c', 0, { 0 } },
	{ "UIControl", "highlighted", "isHighlighted", 'c', 0, { 0 } },
	{ "UIControl", "contentHorizontalAlignment", NULL, 'i', 0, { 0 } },
	{ "UIControl", "contentVerticalAlignment", NULL, 'i', 0, { 0 } },
	/* UIButton */
	{ "UIButton", "contentEdgeInsets", NULL, 'E', 0, { 0, 0, 0, 0 } },
	{ "UIButton", "showsTouchWhenHighlighted", NULL, 'c', 0, { 0 } },
	{ "UIButton", "adjustsImageWhenHighlighted", NULL, 'c', 0, { 1 } },
	/* UILabel */
	{ "UILabel", "text", NULL, '@', 'y', { 0 } },
	{ "UILabel", "font", NULL, '@', 'r', { 0 } },
	{ "UILabel", "textColor", NULL, '@', 'r', { 0 } },
	{ "UILabel", "shadowColor", NULL, '@', 'r', { 0 } },
	{ "UILabel", "shadowOffset", NULL, 'Z', 0, { 0, -1 } },
	{ "UILabel", "textAlignment", NULL, 'i', 0, { 0 } },
	{ "UILabel", "lineBreakMode", NULL, 'i', 0, { 4 } },
	{ "UILabel", "numberOfLines", NULL, 'i', 0, { 1 } },
	{ "UILabel", "adjustsFontSizeToFitWidth", NULL, 'c', 0, { 0 } },
	{ "UILabel", "minimumFontSize", NULL, 'f', 0, { 0 } },
	{ "UILabel", "minimumScaleFactor", NULL, 'f', 0, { 0 } },
	{ "UILabel", "highlightedTextColor", NULL, '@', 'r', { 0 } },
	{ "UILabel", "highlighted", "isHighlighted", 'c', 0, { 0 } },
	{ "UILabel", "enabled", "isEnabled", 'c', 0, { 1 } },
	{ "UILabel", "attributedText", NULL, '@', 'y', { 0 } },
	{ "UILabel", "baselineAdjustment", NULL, 'i', 0, { 0 } },
	{ "UILabel", "preferredMaxLayoutWidth", NULL, 'f', 0, { 0 } },
	/* UITextField */
	{ "UITextField", "text", NULL, '@', 'y', { 0 } },
	{ "UITextField", "font", NULL, '@', 'r', { 0 } },
	{ "UITextField", "textColor", NULL, '@', 'r', { 0 } },
	{ "UITextField", "textAlignment", NULL, 'i', 0, { 0 } },
	{ "UITextField", "delegate", NULL, '@', 'a', { 0 } },
	{ "UITextField", "placeholder", NULL, '@', 'y', { 0 } },
	{ "UITextField", "keyboardType", NULL, 'i', 0, { 0 } },
	{ "UITextField", "returnKeyType", NULL, 'i', 0, { 0 } },
	{ "UITextField", "autocorrectionType", NULL, 'i', 0, { 0 } },
	{ "UITextField", "autocapitalizationType", NULL, 'i', 0, { 2 } },
	{ "UITextField", "secureTextEntry", "isSecureTextEntry", 'c', 0, { 0 } },
	{ "UITextField", "keyboardAppearance", NULL, 'i', 0, { 0 } },
	{ "UITextField", "clearButtonMode", NULL, 'i', 0, { 0 } },
	{ "UITextField", "borderStyle", NULL, 'i', 0, { 0 } },
	{ "UITextField", "editable", "isEditable", 'c', 0, { 1 } },
	{ "UITextField", "inputAccessoryView", NULL, '@', 'r', { 0 } },
	{ "UITextField", "inputView", NULL, '@', 'r', { 0 } },
	/* UITextView */
	{ "UITextView", "text", NULL, '@', 'y', { 0 } },
	{ "UITextView", "font", NULL, '@', 'r', { 0 } },
	{ "UITextView", "textColor", NULL, '@', 'r', { 0 } },
	{ "UITextView", "textAlignment", NULL, 'i', 0, { 0 } },
	{ "UITextView", "delegate", NULL, '@', 'a', { 0 } },
	{ "UITextView", "placeholder", NULL, '@', 'y', { 0 } },
	{ "UITextView", "keyboardType", NULL, 'i', 0, { 0 } },
	{ "UITextView", "returnKeyType", NULL, 'i', 0, { 0 } },
	{ "UITextView", "autocorrectionType", NULL, 'i', 0, { 0 } },
	{ "UITextView", "autocapitalizationType", NULL, 'i', 0, { 2 } },
	{ "UITextView", "secureTextEntry", "isSecureTextEntry", 'c', 0, { 0 } },
	{ "UITextView", "keyboardAppearance", NULL, 'i', 0, { 0 } },
	{ "UITextView", "clearButtonMode", NULL, 'i', 0, { 0 } },
	{ "UITextView", "borderStyle", NULL, 'i', 0, { 0 } },
	{ "UITextView", "editable", "isEditable", 'c', 0, { 1 } },
	{ "UITextView", "inputAccessoryView", NULL, '@', 'r', { 0 } },
	{ "UITextView", "inputView", NULL, '@', 'r', { 0 } },
	/* UIWebView */
	{ "UIWebView", "delegate", NULL, '@', 'a', { 0 } },
	{ "UIWebView", "scalesPageToFit", NULL, 'c', 0, { 0 } },
	{ "UIWebView", "dataDetectorTypes", NULL, 'I', 0, { 0 } },
	/* UIPageControl */
	{ "UIPageControl", "numberOfPages", NULL, 'i', 0, { 0 } },
	{ "UIPageControl", "currentPage", NULL, 'i', 0, { 0 } },
	{ "UIPageControl", "hidesForSinglePage", NULL, 'c', 0, { 0 } },
	/* UISegmentedControl */
	{ "UISegmentedControl", "selectedSegmentIndex", NULL, 'i', 0, { -1 } },
	{ "UISegmentedControl", "momentary", "isMomentary", 'c', 0, { 0 } },
	{ "UISegmentedControl", "segmentedControlStyle", NULL, 'i', 0, { 0 } },
	/* UINavigationBar */
	{ "UINavigationBar", "barStyle", NULL, 'i', 0, { 0 } },
	{ "UINavigationBar", "delegate", NULL, '@', 'a', { 0 } },
	{ "UINavigationBar", "translucent", "isTranslucent", 'c', 0, { 1 } },
	/* UITableViewCell */
	{ "UITableViewCell", "selectionStyle", NULL, 'i', 0, { 1 } },
	{ "UITableViewCell", "accessoryType", NULL, 'i', 0, { 0 } },
	{ "UITableViewCell", "selected", "isSelected", 'c', 0, { 0 } },
	/* UITableView */
	{ "UITableView", "dataSource", NULL, '@', 'a', { 0 } },
	{ "UITableView", "rowHeight", NULL, 'f', 0, { 44 } },
	{ "UITableView", "separatorStyle", NULL, 'i', 0, { 1 } },
	{ "UITableView", "tableHeaderView", NULL, '@', 'r', { 0 } },
	{ "UITableView", "tableFooterView", NULL, '@', 'r', { 0 } },
	/* UINavigationController */
	{ "UINavigationController", "navigationBarHidden", "isNavigationBarHidden", 'c', 0, { 0 } },
	{ "UINavigationController", "delegate", NULL, '@', 'a', { 0 } },
	/* UINavigationItem */
	{ "UINavigationItem", "title", NULL, '@', 'y', { 0 } },
	{ "UINavigationItem", "titleView", NULL, '@', 'r', { 0 } },
	{ "UINavigationItem", "leftBarButtonItem", NULL, '@', 'r', { 0 } },
	{ "UINavigationItem", "rightBarButtonItem", NULL, '@', 'r', { 0 } },
	{ "UINavigationItem", "backBarButtonItem", NULL, '@', 'r', { 0 } },
	{ "UINavigationItem", "prompt", NULL, '@', 'y', { 0 } },
	{ "UINavigationItem", "hidesBackButton", NULL, 'c', 0, { 0 } },
	/* UIBarItem, UIBarButtonItem */
	{ "UIBarItem", "title", NULL, '@', 'y', { 0 } },
	{ "UIBarItem", "image", NULL, '@', 'r', { 0 } },
	{ "UIBarItem", "enabled", "isEnabled", 'c', 0, { 1 } },
	{ "UIBarItem", "tag", NULL, 'i', 0, { 0 } },
	{ "UIBarButtonItem", "style", NULL, 'i', 0, { 0 } },
	{ "UIBarButtonItem", "target", NULL, '@', 'a', { 0 } },
	{ "UIBarButtonItem", "action", NULL, ':', 0, { 0 } },
	{ "UIBarButtonItem", "customView", NULL, '@', 'r', { 0 } },
	{ "UIBarButtonItem", "width", NULL, 'f', 0, { 0 } },
	/* UIGestureRecognizer, UITapGestureRecognizer */
	{ "UIGestureRecognizer", "enabled", "isEnabled", 'c', 0, { 1 } },
	{ "UIGestureRecognizer", "cancelsTouchesInView", NULL, 'c', 0, { 1 } },
	{ "UIGestureRecognizer", "delaysTouchesBegan", NULL, 'c', 0, { 0 } },
	{ "UIGestureRecognizer", "delaysTouchesEnded", NULL, 'c', 0, { 1 } },
	{ "UIGestureRecognizer", "delegate", NULL, '@', 'a', { 0 } },
	{ "UITapGestureRecognizer", "numberOfTapsRequired", NULL, 'I', 0, { 1 } },
	{ "UITapGestureRecognizer", "numberOfTouchesRequired", NULL, 'I', 0, { 1 } },
	/* UIPopoverController */
	{ "UIPopoverController", "contentViewController", NULL, '@', 'r', { 0 } },
	{ "UIPopoverController", "delegate", NULL, '@', 'a', { 0 } },
	{ "UIPopoverController", "popoverContentSize", NULL, 'Z', 0, { 320, 1100 } },
};

void view_init(void)
{
	uikit_props_register(view_props, (int)(sizeof(view_props) / sizeof(view_props[0])));
}

/* ---- the compositor: the UIKit views drawn over the game's frame ----------------------------------
 *
 * Composites visible UIKit views (labels, images, buttons) over the
 * difficulty screens are UIKit views (-[IPhoneAppDelegate showMainMenu:] and
 * friends): UIImageViews, UIButtons with images and titles, UILabels. Right
 * before each present (gl/gles2.c, under the HLE lock, so the main thread does
 * not change the views meanwhile) the visible windows are drawn back to
 * front: every view's background color, then its content (an image view's
 * image, a button's background image, image and title, a label's text), then
 * its subviews, with the alpha of the chain. A view's corners go through the
 * game view's space (the landscape root view, 480x272 points) to the 960x544
 * display, so rotated windows come out right. The game's own CAEAGLLayer
 * view is left alone: the frame below it is its content. Images become VitaRender
 * textures once, cached per CGImage (kept while drawn in the last 10 s).
 * Not drawn: clipping, content stretch, shadows, attributed text, animations
 * (their end state is drawn at once).
 */
#include "cg/cg.h"
#include "font.h"
#include "gfx.h"

cg_image *uikit_image_cg(id image, float *scale);   /* image.c */
float font_m_point_size(id self, SEL _cmd);          /* font.c */

typedef struct {
	const cg_image *img;
	const uint8_t *px;
	int w, h;
	GLuint tex;
	uint32_t used;
} comp_tex;

#define COMP_TEXS 128
static comp_tex comp_texs[COMP_TEXS];
static uint32_t comp_frame;
static id comp_ref;
static float comp_sx, comp_sy;

static GLuint comp_texture(cg_image *img)
{
	const uint8_t *px = cg_image_straight(img);
	if (!px || img->w <= 0 || img->h <= 0)
		return 0;
	int free_slot = -1, oldest = 0;
	for (int i = 0; i < COMP_TEXS; i++) {
		comp_tex *t = &comp_texs[i];
		if (t->tex && t->img == img && t->px == px && t->w == img->w && t->h == img->h) {
			t->used = comp_frame;
			return t->tex;
		}
		if (!t->tex && free_slot < 0)
			free_slot = i;
		if (comp_texs[i].used < comp_texs[oldest].used)
			oldest = i;
	}
	comp_tex *t = &comp_texs[free_slot >= 0 ? free_slot : oldest];
	if (t->tex)
		glDeleteTextures(1, &t->tex);
	glGenTextures(1, &t->tex);
	glBindTexture(GL_TEXTURE_2D, t->tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, img->w, img->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
	t->img = img;
	t->px = px;
	t->w = img->w;
	t->h = img->h;
	t->used = comp_frame;
	return t->tex;
}

/* the textures not drawn for 10 s (600 frames) are released */
static void comp_trim(void)
{
	for (int i = 0; i < COMP_TEXS; i++)
		if (comp_texs[i].tex && comp_frame - comp_texs[i].used > 600) {
			glDeleteTextures(1, &comp_texs[i].tex);
			memset(&comp_texs[i], 0, sizeof(comp_texs[i]));
		}
}

/* drawable point (0..1) mapped to display pixels, when
 * the picture is turned or framed on the display */
void gles_drawable_to_screen(float u, float v, float *x, float *y) __attribute__((weak));

/* a point of view v in display pixels */
static void comp_point(id v, double x, double y, float *px, float *py)
{
	CGPoint p = cgp(convert_point((uikit_dpoint){ x, y }, v, comp_ref));
	if (gles_drawable_to_screen) {
		layer_state *R = VL(comp_ref);
		gles_drawable_to_screen(p.x / R->bounds.size.width, p.y / R->bounds.size.height, px, py);
		return;
	}
	*px = p.x * comp_sx;
	*py = p.y * comp_sy;
}

/* the rectangle r of view v (its own coordinates), textured with tex (0: flat),
 * the texture's part u0..u1 x v0..v1 */
static void comp_quad(id v, CGRect r, GLuint tex, float u0, float v0, float u1, float v1, const float rgba[4])
{
	if (r.size.width <= 0 || r.size.height <= 0 || rgba[3] < 0.004f)
		return;
	float xy[8];
	comp_point(v, r.origin.x, r.origin.y, &xy[0], &xy[1]);
	comp_point(v, r.origin.x + r.size.width, r.origin.y, &xy[2], &xy[3]);
	comp_point(v, r.origin.x, r.origin.y + r.size.height, &xy[4], &xy[5]);
	comp_point(v, r.origin.x + r.size.width, r.origin.y + r.size.height, &xy[6], &xy[7]);
	const float tc[8] = { u0, v0, u1, v0, u0, v1, u1, v1 };
	uint8_t c[4];
	for (int k = 0; k < 4; k++) {
		float f = rgba[k] < 0 ? 0 : rgba[k] > 1 ? 1 : rgba[k];
		c[k] = (uint8_t)(f * 255.0f + 0.5f);
	}
	gfx_quad_px(xy, tc, tex, c);
}

/* a picture of iw x ih points into rect r of view v, placed by UIViewContentMode
 * mode: 0 scale to fill, 1 aspect fit, 2 aspect fill, others its own size, centered */
static void comp_fit(id v, GLuint tex, double iw, double ih, CGRect r, int mode, float alpha)
{
	CGRect d = r;
	if (mode == 1 || mode == 2) {
		double k = mode == 1 ? fmin(r.size.width / iw, r.size.height / ih) : fmax(r.size.width / iw, r.size.height / ih);
		d.size.width = iw * k;
		d.size.height = ih * k;
	} else if (mode >= 3) {
		d.size.width = iw;
		d.size.height = ih;
	}
	d.origin.x = r.origin.x + (r.size.width - d.size.width) / 2;
	d.origin.y = r.origin.y + (r.size.height - d.size.height) / 2;
	const float white[4] = { 1, 1, 1, alpha };
	comp_quad(v, d, tex, 0, 0, 1, 1, white);
}

static void comp_image(id v, id image, CGRect r, int mode, float alpha)
{
	float scale = 1;
	cg_image *img = image ? uikit_image_cg(image, &scale) : NULL;
	if (!img)
		return;
	GLuint tex = comp_texture(img);
	if (tex)
		comp_fit(v, tex, img->w / scale, img->h / scale, r, mode, alpha);
}

/* services/mediaplayer.c: the picture of the movie that plays in a player's view
 * (mode: MPMovieScalingMode) */
GLuint uikit_movie_texture(id view, int *w, int *h, int *mode) __attribute__((weak));

/* text centered vertically in rect r of view v; align 0 left, 1 center, 2 right;
 * without a color: white (a custom button's title) or black (a label's) */
static void comp_text(id v, id text, id font, id color, CGRect r, int align, float alpha, int white)
{
	const char *s = text ? nsstr_utf8(text) : NULL;
	if (!s || !*s)
		return;
	float rgba[4] = { white, white, white, 1 };
	if (color)
		uikit_color_rgba(color, rgba);
	rgba[3] *= alpha;
	if (rgba[3] < 0.004f)
		return;
	float pt = font ? font_m_point_size(font, 0) : 17;
	if (!(pt > 0))
		pt = 17;
	float x0, y0, x1, y1;
	comp_point(v, r.origin.x, r.origin.y + r.size.height / 2, &x0, &y0);
	comp_point(v, r.origin.x + r.size.width, r.origin.y + r.size.height / 2, &x1, &y1);
	float size_px = pt * comp_sy * 1.15f, width_px = fabsf(x1 - x0);
	float x = align == 1 ? (x0 + x1) / 2 : align == 2 ? x1 : x0;
	uint32_t c = (uint32_t)(rgba[0] * 255) << 24 | (uint32_t)(rgba[1] * 255) << 16 | (uint32_t)(rgba[2] * 255) << 8 |
	             (uint32_t)(rgba[3] * 255);
	/* font_draw works in the dp units of platform/gfx.c */
	font_draw(s, (x - UI_OX) / UI_SCALE, (y0 - size_px / 2) / UI_SCALE, size_px / UI_SCALE, c,
	          align == 1 ? ALIGN_CENTER : align == 2 ? ALIGN_RIGHT : ALIGN_LEFT, width_px / UI_SCALE);
}

/* a button's title, image, background image or title color (key 0..3) for its
 * state, else its normal one, as UIKit picks them; *own: the state has its own */
static id button_value_of(id b, int key, int *own)
{
	unsigned int state = view_m_ctl_state(b, 0);
	button_value *bv = state ? button_find(VS(b), key, state) : NULL;
	if (own)
		*own = bv != NULL;
	if (!bv)
		bv = button_find(VS(b), key, 0);
	return bv ? bv->value : 0;
}

static id comp_highlight_color(void)
{
	static id c;
	if (!c) {
		c = MSG(CLS("UIColor"), S("colorWithRed:green:blue:alpha:"), f2w(226 / 255.0f), f2w(155 / 255.0f),
		        f2w(75 / 255.0f), f2w(1));
		objc_retain(c);
	}
	return c;
}

static void comp_view(id v, float alpha, int depth)
{
	layer_state *L = VL(v);
	view_state *s = VS(v);
	if (L->hidden || depth > 32)
		return;
	alpha *= L->opacity;
	if (alpha < 0.01f)
		return;
	CGRect b = { { L->bounds.origin.x, L->bounds.origin.y }, { L->bounds.size.width, L->bounds.size.height } };
	if (!objc_is_kind(layer_of(v), CLS("CAEAGLLayer"))) {   /* the game's own picture is below */
		float bg[4];
		/* a window's background is behind the game's GL view, which covers it */
		if (s->background_color && !s->is_window && uikit_color_rgba(s->background_color, bg)) {
			bg[3] *= alpha;
			comp_quad(v, b, 0, 0, 0, 1, 1, bg);
		}
		int mw = 0, mh = 0, mode = 1;
		GLuint movie = uikit_movie_texture ? uikit_movie_texture(v, &mw, &mh, &mode) : 0;
		if (movie && mw > 0 && mh > 0)   /* scaling none, fit, fill, stretch as content modes 4, 1, 2, 0 */
			comp_fit(v, movie, mw, mh, b, mode == 0 ? 4 : mode == 3 ? 0 : mode, alpha);
		if (objc_is_kind(v, CLS("UIImageView"))) {
			const uint32_t *w = uikit_prop_get(v, "image");
			comp_image(v, w ? (id)w[0] : 0, b, s->content_mode, alpha);
		} else if (objc_is_kind(v, CLS("UIButton"))) {
			int own_bg = 0, own_img = 0, own = 0;
			comp_image(v, button_value_of(v, 2, &own_bg), b, 0, alpha);   /* background image: stretched */
			comp_image(v, button_value_of(v, 1, &own_img), b, 4, alpha);  /* image: centered */
			id title = button_value_of(v, 0, NULL), color = button_value_of(v, 3, &own);
			own |= own_bg | own_img;
			if (title) {
				const uint32_t *f = uikit_prop_get(v, "font");
				/* the port's mark for the button the pad selects (the game highlights
				 * its menu buttons with -setHighlighted:, without a color of their own) */
				if ((view_m_ctl_state(v, 0) & 1) && !own)
					color = comp_highlight_color();
				comp_text(v, title, f ? (id)f[0] : 0, color, b, 1, alpha, 1);
			}
		} else if (objc_is_kind(v, CLS("UILabel"))) {
			const uint32_t *t = uikit_prop_get(v, "text"), *f = uikit_prop_get(v, "font"),
				       *c = uikit_prop_get(v, "textColor"), *a = uikit_prop_get(v, "textAlignment");
			comp_text(v, t ? (id)t[0] : 0, f ? (id)f[0] : 0, c ? (id)c[0] : 0, b, a ? (int)a[0] : 0, alpha, 0);
		}
	}
	for (int i = 0; i < s->nsub; i++)
		comp_view(s->subviews[i], alpha, depth + 1);
}

void uikit_compose(void)
{
	comp_ref = uikit_game_view();
	if (!comp_ref)
		return;
	layer_state *R = VL(comp_ref);
	if (!(R->bounds.size.width > 0) || !(R->bounds.size.height > 0))
		return;
	comp_sx = SCREEN_W / R->bounds.size.width;
	comp_sy = SCREEN_H / R->bounds.size.height;
	comp_frame++;
	id wins[16];
	int n = uikit_touch_windows(wins, 16);   /* front to back */
	gfx_begin_overlay();
	for (int i = n - 1; i >= 0; i--)
		comp_view(wins[i], 1.0f, 0);
	if ((comp_frame & 63) == 0)
		comp_trim();
}

CGSize view_m_btn_size_that_fits(id self, SEL _cmd, CGSize fit)
{
	(void)_cmd;
	(void)fit;
	CGSize r = { 0, 0 };
	float scale = 1;
	cg_image *bg = uikit_image_cg(button_value_of(self, 2, NULL), &scale);
	if (bg) {
		r.width = bg->w / scale;
		r.height = bg->h / scale;
	}
	float cw = 0, ch = 0;
	scale = 1;
	cg_image *img = uikit_image_cg(button_value_of(self, 1, NULL), &scale);
	if (img) {
		cw += img->w / scale;
		ch = img->h / scale;
	}
	id title = button_value_of(self, 0, NULL);
	const char *t = title ? nsstr_utf8(title) : NULL;
	if (t && *t) {
		const uint32_t *f = uikit_prop_get(self, "font");
		float pt = f && f[0] ? font_m_point_size((id)f[0], 0) : 15;
		if (!(pt > 0))
			pt = 15;
		/* font_width is in gfx.c's dp; at a size of pt dp it is pt points wide per dp */
		cw += font_width(t, pt);
		if (pt * 1.2f > ch)
			ch = pt * 1.2f;
	}
	const uint32_t *in = uikit_prop_get(self, "contentEdgeInsets");
	if (in) {
		float e[4];
		memcpy(e, in, sizeof(e));   /* top, left, bottom, right */
		cw += e[1] + e[3];
		ch += e[0] + e[2];
	}
	if (cw > r.width)
		r.width = cw;
	if (ch > r.height)
		r.height = ch;
	return r;
}

/* ---- UIControl touch tracking (UIButton target-actions) ----
 * As UIKit: a touch that begins on an enabled control highlights it and sends
 * UIControlEventTouchDown (1); its end sends TouchUpInside (0x40) when the
 * finger lifted inside the bounds (UIKit allows 70 points around them),
 * else TouchUpOutside (0x80); a cancel sends TouchCancel (0x100). */
static int ctl_enabled(id self)
{
	const uint32_t *w = uikit_prop_get(self, "enabled");
	return w ? (signed char)w[0] != 0 : 1;
}

static void ctl_set_highlighted(id self, int on) { MSG(self, S("setHighlighted:"), (uint32_t)on); }

void view_m_ctl_touches_began(id self, SEL _cmd, id touches, id event)
{
	(void)_cmd;
	(void)touches;
	(void)event;
	if (!ctl_enabled(self))
		return;
	ctl_set_highlighted(self, 1);
	view_m_ctl_send_actions(self, 0, 1);
}

void view_m_ctl_touches_moved(id self, SEL _cmd, id touches, id event)
{
	(void)self;
	(void)_cmd;
	(void)touches;
	(void)event;
}

void view_m_ctl_touches_ended(id self, SEL _cmd, id touches, id event)
{
	(void)_cmd;
	(void)event;
	if (!ctl_enabled(self))
		return;
	ctl_set_highlighted(self, 0);
	id t = touches ? MSG(touches, S("anyObject")) : 0;
	CGPoint p = { 0, 0 };
	if (t)
		MSG_STRET(&p, t, S("locationInView:"), self);
	layer_state *L = VL(self);
	const float slop = 70;
	int inside = p.x >= L->bounds.origin.x - slop && p.y >= L->bounds.origin.y - slop &&
	             p.x < L->bounds.origin.x + L->bounds.size.width + slop &&
	             p.y < L->bounds.origin.y + L->bounds.size.height + slop;
	view_m_ctl_send_actions(self, 0, inside ? 0x40 : 0x80);
}

void view_m_ctl_touches_cancelled(id self, SEL _cmd, id touches, id event)
{
	(void)_cmd;
	(void)touches;
	(void)event;
	ctl_set_highlighted(self, 0);
	view_m_ctl_send_actions(self, 0, 0x100);
}

void view_m_btn_size_to_fit(id self, SEL _cmd)
{
	(void)_cmd;
	CGSize s = view_m_btn_size_that_fits(self, 0, (CGSize){ 0, 0 });
	layer_state *L = VL(self);
	CGRect f = layer_frame(L);
	f.size = s;
	MSG(self, S("setFrame:"), W_RECT(f));
}
