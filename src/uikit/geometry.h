/*
 * UIKit geometry types, helpers, and shared overlay declarations.
 */
#ifndef UIKIT_GEOMETRY_H
#define UIKIT_GEOMETRY_H

#include "uikit.h"

/* ---- views (view.c) ------------------------------------------------------------ */

/* The view whose coordinate space the touch panel uses (web touch.js
 * gameView): the view set with uikit_set_touch_view, else the root view
 * controller's view of the key window (MainApp: landscape 0..568 x 0..320,
 * rotated by -90 degrees inside the portrait window), else the key window;
 * 0 when there is no key window. */
id uikit_game_view(void);
/* Override (web UI.touchView); 0 restores the default. Cleared when that view
 * is deallocated. */
void uikit_set_touch_view(id view);

int uikit_is_view(id obj);                /* a UIView (or a subclass) */
int uikit_is_window(id obj);              /* a view registered as a window */
id uikit_view_window(id view);            /* the window the view is in, or 0 */
int uikit_view_visible(id view);          /* not hidden, alpha >= 0.01, up to a visible window */

/* Points. "Screen" coordinates: a window's own geometry places it on the
 * portrait 320x568 screen. */
CGPoint uikit_view_to_screen(id view, CGPoint p);
CGPoint uikit_view_from_screen(id view, CGPoint p);
/* [from convertPoint:p toView:to]; 0 for either side means the window of the other view */
CGPoint uikit_convert_point(CGPoint p, id from, id to);
/* a point of the view's window in the view's own space: [view convertPoint:p fromView:nil] */
CGPoint uikit_convert_point_to_view(id view, CGPoint point_in_window);
/* Visible windows front to back (higher windowLevel first, then the most
 * recently ordered front), at most `max` of them in `out`; returns the count. */
int uikit_touch_windows(id *out, int max);

/* layout: mark a view (and post the layout pass when it is in a window) */
void uikit_view_set_needs_layout(id view);
int uikit_view_needs_layout(id view);
void uikit_view_layout_if_needed(id view);

/* The activity indicator overlay: on while a UIActivityIndicatorView animates
 * and is visible. Whoever draws the overlay
 * defines uikit_spinner_changed or polls uikit_spinner_on. */
int uikit_spinner_on(void);
void uikit_spinner_changed(int on) __attribute__((weak));

/* ---- layers (quartz.c) --------------------------------------------------------- */

/* EAGL: the drawable of a CAEAGLLayer is its bounds size times contentsScale
 * (568x320 x 2 = 1136x640 for MainApp's layer); 0 for nil. */
CGSize uikit_layer_bounds_size(id layer);
float uikit_layer_contents_scale(id layer);
/* round(bounds size x contentsScale), in pixels */
void uikit_layer_drawable_size(id layer, int *w, int *h);

/* ---- colors (color.c) ---------------------------------------------------------- */

/* RGBA components of a UIColor / of a CGColorRef made by -[UIColor CGColor];
 * 0 when it is not one */
int uikit_color_rgba(id color, float out[4]);
int uikit_cgcolor_rgba(id cgcolor, float out[4]);

/* ---- extension state and stored properties ---------------------------------------- */

/* State of another module on an object of this module's classes (views,
 * view controllers, layers, the NSObject-based SDK classes such as
 * UIBarItem): freed with `fr` (may be NULL) when the object is freed, after
 * its -dealloc. Replacing an extension frees the old one. */
void *uikit_ext(id obj);
void uikit_set_ext(id obj, void *ext, void (*fr)(void *));

/*
 * Stored properties (web kit.propDefs): a getter and a setter whose values
 * live in the object's HLE state, by property name. Declare them in a .def
 * with the uiprop_m_* host functions of the value's type, e.g.
 *   M UILabel -text       @ -   uiprop_m_get_obj
 *   M UILabel -setText:   v @   uiprop_m_set_obj
 * and register the specs once (an I function). A getter of a property never
 * set returns the default; objects default to nil. Retained and copied
 * objects are released when the object is deallocated (or re-initialized,
 * for views).
 */
typedef struct uikit_prop_spec {
	const char *cls;      /* class whose instances (and subclasses') have it */
	const char *name;     /* property name; the setter is set<Name>: */
	const char *getter;   /* getter selector when not the name (isEnabled), else NULL */
	char type;            /* value type letter: @ p : c i I f d Z R E */
	char kind;            /* objects (@, p): 'r' retain, 'y' copy, 'a' assign */
	float def[4];         /* default: numbers def[0], structs their floats */
} uikit_prop_spec;

void uikit_props_register(const uikit_prop_spec *specs, int n);
/* the stored words of a property, or NULL when it was never set */
const uint32_t *uikit_prop_get(id obj, const char *name);

/* ---- internal: view.c <-> quartz.c ------------------------------------------------ */

typedef struct { double x, y; } uikit_dpoint;

typedef struct {
	const uikit_prop_spec *spec;
	uint32_t w[4];
} uikit_prop_val;

typedef struct { uikit_prop_val *v; int n, cap; } uikit_prop_bag;

/* Every HLE state of view.c and quartz.c starts with this header. */
typedef struct {
	uint32_t magic;           /* UIKIT_MAGIC_* */
	uikit_prop_bag props;
	void *ext;
	void (*ext_free)(void *);
} uikit_obj_base;

#define UIKIT_MAGIC_VIEW  0x77656976u
#define UIKIT_MAGIC_VC    0x63767576u
#define UIKIT_MAGIC_LAYER 0x7279616cu
#define UIKIT_MAGIC_OBJ   0x6a626f75u

/* The state header of an object of this module (made when missing), or NULL
 * for nil and for objects of other classes (view.c). */
uikit_obj_base *uikit_base_of(id obj);
/* release the retained / copied property values and empty the bag */
void uikit_props_release(uikit_prop_bag *bag);
/* free a header's memory (property storage, extension); no releases */
void uikit_base_free(uikit_obj_base *b);

typedef struct {
	uikit_obj_base base;
	CGRect bounds;
	CGPoint position, anchor;
	float t3d[16];                 /* CATransform3D m11..m44 */
	CGAffineTransform affine;      /* the affine part of t3d */
	float sublayer_t[16];
	int has_sublayer_t;
	float contents_scale, opacity;
	uint8_t opaque, hidden, masks_to_bounds, needs_display, needs_layout, presents_with_transaction;
	id delegate;                   /* the UIView of a view's layer (not retained) */
	id superlayer;                 /* not retained */
	id *sublayers;                 /* retained */
	int nsub, capsub;
	id drawable_properties;        /* CAEAGLLayer: a copy, nil for the defaults */
} layer_state;

/* the layer state (made when missing); NULL for nil */
layer_state *layer_state_of(id layer);
int affine_is_identity(CGAffineTransform t);
CGRect layer_frame(const layer_state *L);
/* -setFrame: / -setBounds: of a layer; 1 when the bounds size changed */
int layer_set_frame(layer_state *L, CGRect r);
int layer_set_bounds(layer_state *L, CGRect r);
void layer_set_affine(layer_state *L, CGAffineTransform t);
/* a point of the layer's space to its superlayer's space, and back:
 *   superlayer point = position + T(p - (bounds.origin + anchor * bounds.size)) */
uikit_dpoint layer_to_super(const layer_state *L, uikit_dpoint p);
uikit_dpoint layer_from_super(const layer_state *L, uikit_dpoint p);
int uikit_rect_contains(CGRect r, double x, double y);
/* the layer tree: the superlayer retains its sublayers */
int layer_index_of(const layer_state *S, id layer);   /* -1 when not a sublayer */
void layer_insert_sublayer(id self, id layer, int index);
void layer_remove_from_superlayer(id layer);

#endif
