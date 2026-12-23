/*
 * QuartzCore (CALayer, CAEAGLLayer, CADisplayLink) HLE.
 */
#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "foundation/runloop.h"
#include "geometry.h"

int rl_mode_is_active(id mode);   /* foundation/runloop.c */

static const float T3D_IDENTITY[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };

static void foreign_state(id obj, const char *what)
{
	char key[96];
	snprintf(key, sizeof(key), "foreign:%s", object_class_name(obj));
	objc_warn_once(key, "uikit: %s 0x%08x had HLE state of another module; replaced by its %s state (use uikit_set_ext)",
	               object_class_name(obj), (unsigned)obj, what);
}

/* ---- stored properties (web kit.propDefs) ---------------------------------------- */

typedef struct {
	const uikit_prop_spec *spec;
	SEL get, set;
	Class cls;
} prop_rec;

static prop_rec *recs;
static int nrecs, caprecs;

void uikit_props_register(const uikit_prop_spec *specs, int n)
{
	for (int i = 0; i < n; i++) {
		const uikit_prop_spec *sp = &specs[i];
		char setter[96];
		snprintf(setter, sizeof(setter), "set%c%s:", toupper((unsigned char)sp->name[0]), sp->name + 1);
		if (nrecs == caprecs) {
			caprecs = caprecs ? caprecs * 2 : 128;
			recs = realloc(recs, caprecs * sizeof(*recs));
		}
		prop_rec *r = &recs[nrecs++];
		r->spec = sp;
		r->get = sel_get(sp->getter ? sp->getter : sp->name);
		r->set = sel_get(setter);
		r->cls = objc_class(sp->cls);
		if (!r->cls)
			objc_warn_once(sp->cls, "uikit: stored properties of an unknown class %s", sp->cls);
	}
}

/* The property a getter or setter selector stands for on this object: the
 * first registered one of the object's class or a superclass. */
static const prop_rec *prop_find(id self, SEL cmd)
{
	Class c = object_class(self);
	for (int i = 0; i < nrecs; i++)
		if ((recs[i].get == cmd || recs[i].set == cmd) && class_is_subclass(c, recs[i].cls))
			return &recs[i];
	const char *n = sel_name(cmd);   /* a selector that is not the canonical one: by name */
	for (int i = 0; i < nrecs; i++)
		if ((strcmp(sel_name(recs[i].get), n) == 0 || strcmp(sel_name(recs[i].set), n) == 0) &&
		    class_is_subclass(c, recs[i].cls))
			return &recs[i];
	char key[128];
	snprintf(key, sizeof(key), "prop:%s:%s", class_name(c), n);
	objc_warn_once(key, "uikit: -[%s %s] has no stored property", class_name(c), n);
	return NULL;
}

static int prop_owned(const uikit_prop_spec *sp)
{
	return (sp->type == '@' || sp->type == 'p') && (sp->kind == 'r' || sp->kind == 'y');
}

static uikit_prop_val *bag_find(uikit_prop_bag *b, const char *name)
{
	for (int i = 0; i < b->n; i++)
		if (b->v[i].spec->name == name || strcmp(b->v[i].spec->name, name) == 0)
			return &b->v[i];
	return NULL;
}

/* the slot of a property, added (zeroed) when missing */
static uikit_prop_val *bag_slot(uikit_prop_bag *b, const uikit_prop_spec *sp)
{
	uikit_prop_val *v = bag_find(b, sp->name);
	if (v)
		return v;
	if (b->n == b->cap) {
		b->cap = b->cap ? b->cap * 2 : 8;
		b->v = realloc(b->v, b->cap * sizeof(*b->v));
	}
	v = &b->v[b->n++];
	memset(v, 0, sizeof(*v));
	v->spec = sp;
	return v;
}

void uikit_props_release(uikit_prop_bag *b)
{
	int n = b->n, k = 0;
	if (!n)
		return;
	/* collect first: a -dealloc run by a release may use this object again */
	id *dead = malloc(n * sizeof(id));
	for (int i = 0; i < n; i++)
		if (prop_owned(b->v[i].spec) && b->v[i].w[0])
			dead[k++] = b->v[i].w[0];
	b->n = 0;
	for (int i = 0; i < k; i++)
		objc_release(dead[i]);
	free(dead);
}

void uikit_base_free(uikit_obj_base *b)
{
	free(b->props.v);
	b->props.v = NULL;
	b->props.n = b->props.cap = 0;
	if (b->ext && b->ext_free)
		b->ext_free(b->ext);
	b->ext = NULL;
}

void *uikit_ext(id obj)
{
	uikit_obj_base *b = uikit_base_of(obj);
	return b ? b->ext : NULL;
}

void uikit_set_ext(id obj, void *ext, void (*fr)(void *))
{
	uikit_obj_base *b = uikit_base_of(obj);
	if (!b) {
		objc_warn_once("ext", "uikit: uikit_set_ext on an object that is not a view, controller or layer");
		return;
	}
	if (b->ext && b->ext != ext && b->ext_free)
		b->ext_free(b->ext);
	b->ext = ext;
	b->ext_free = fr;
}

const uint32_t *uikit_prop_get(id obj, const char *name)
{
	uikit_obj_base *b = uikit_base_of(obj);
	uikit_prop_val *v = b ? bag_find(&b->props, name) : NULL;
	return v ? v->w : NULL;
}

/* the stored words of the property (NULL when unset) and its spec (NULL when none) */
static const uikit_prop_spec *read_prop(id self, SEL cmd, const uint32_t **w)
{
	*w = NULL;
	const prop_rec *r = prop_find(self, cmd);
	if (!r)
		return NULL;
	uikit_obj_base *b = uikit_base_of(self);
	uikit_prop_val *v = b ? bag_find(&b->props, r->spec->name) : NULL;
	if (v)
		*w = v->w;
	return r->spec;
}

static void write_prop(id self, SEL cmd, const void *val, size_t size)
{
	const prop_rec *r = prop_find(self, cmd);
	uikit_obj_base *b = r ? uikit_base_of(self) : NULL;
	if (b)
		memcpy(bag_slot(&b->props, r->spec)->w, val, size);
}

/* objects: retain (unless unchanged), copy, or assign; a retained or copied old value is released */
static void write_object(id self, SEL cmd, id v)
{
	const prop_rec *r = prop_find(self, cmd);
	uikit_obj_base *b = r ? uikit_base_of(self) : NULL;
	if (!b)
		return;
	const uikit_prop_spec *sp = r->spec;
	uikit_prop_val *slot = bag_find(&b->props, sp->name);
	id old = slot ? slot->w[0] : 0;
	if (sp->kind == 'y') {
		v = v ? MSG(v, S("copy")) : 0;
	} else if (sp->kind == 'r') {
		if (v == old)
			return;
		objc_retain(v);
	}
	bag_slot(&b->props, sp)->w[0] = v;   /* found again: -copy ran guest code */
	if (prop_owned(sp))
		objc_release(old);
}

static float def0(const uikit_prop_spec *sp) { return sp ? sp->def[0] : 0; }

id uiprop_m_get_obj(id self, SEL _cmd)
{
	const uint32_t *w;
	read_prop(self, _cmd, &w);
	return w ? w[0] : 0;
}

void uiprop_m_set_obj(id self, SEL _cmd, id v) { write_object(self, _cmd, v); }

void *uiprop_m_get_ptr(id self, SEL _cmd) { return (void *)(uintptr_t)uiprop_m_get_obj(self, _cmd); }
void uiprop_m_set_ptr(id self, SEL _cmd, void *v) { write_object(self, _cmd, (id)(uintptr_t)v); }

SEL uiprop_m_get_sel(id self, SEL _cmd)
{
	const uint32_t *w;
	read_prop(self, _cmd, &w);
	return w ? w[0] : 0;
}

void uiprop_m_set_sel(id self, SEL _cmd, SEL v) { write_prop(self, _cmd, &v, 4); }

signed char uiprop_m_get_bool(id self, SEL _cmd)
{
	const uint32_t *w;
	const uikit_prop_spec *sp = read_prop(self, _cmd, &w);
	return w ? (signed char)w[0] : (signed char)def0(sp);
}

void uiprop_m_set_bool(id self, SEL _cmd, signed char v)
{
	uint32_t w = (uint32_t)(int)v;
	write_prop(self, _cmd, &w, 4);
}

int uiprop_m_get_int(id self, SEL _cmd)
{
	const uint32_t *w;
	const uikit_prop_spec *sp = read_prop(self, _cmd, &w);
	return w ? (int)w[0] : (int)def0(sp);
}

void uiprop_m_set_int(id self, SEL _cmd, int v) { write_prop(self, _cmd, &v, 4); }

unsigned int uiprop_m_get_uint(id self, SEL _cmd)
{
	const uint32_t *w;
	const uikit_prop_spec *sp = read_prop(self, _cmd, &w);
	return w ? w[0] : (unsigned int)def0(sp);
}

void uiprop_m_set_uint(id self, SEL _cmd, unsigned int v) { write_prop(self, _cmd, &v, 4); }

float uiprop_m_get_float(id self, SEL _cmd)
{
	const uint32_t *w;
	const uikit_prop_spec *sp = read_prop(self, _cmd, &w);
	return w ? w2f(w[0]) : def0(sp);
}

void uiprop_m_set_float(id self, SEL _cmd, float v) { write_prop(self, _cmd, &v, 4); }

double uiprop_m_get_double(id self, SEL _cmd)
{
	const uint32_t *w;
	const uikit_prop_spec *sp = read_prop(self, _cmd, &w);
	return w ? w2d(((uint64_t)w[1] << 32) | w[0]) : def0(sp);
}

void uiprop_m_set_double(id self, SEL _cmd, double v)
{
	uint32_t w[2] = { d_lo(v), d_hi(v) };
	write_prop(self, _cmd, w, 8);
}

/* structs: their floats, or the default's */
static void read_floats(id self, SEL cmd, float *out, int n)
{
	const uint32_t *w;
	const uikit_prop_spec *sp = read_prop(self, cmd, &w);
	for (int i = 0; i < n; i++)
		out[i] = w ? w2f(w[i]) : sp ? sp->def[i] : 0;
}

CGSize uiprop_m_get_size(id self, SEL _cmd)
{
	float f[2];
	read_floats(self, _cmd, f, 2);
	return (CGSize){ f[0], f[1] };
}

void uiprop_m_set_size(id self, SEL _cmd, CGSize v) { write_prop(self, _cmd, &v, sizeof(v)); }

CGRect uiprop_m_get_rect(id self, SEL _cmd)
{
	float f[4];
	read_floats(self, _cmd, f, 4);
	return (CGRect){ { f[0], f[1] }, { f[2], f[3] } };
}

void uiprop_m_set_rect(id self, SEL _cmd, CGRect v) { write_prop(self, _cmd, &v, sizeof(v)); }

UIEdgeInsets uiprop_m_get_insets(id self, SEL _cmd)
{
	float f[4];
	read_floats(self, _cmd, f, 4);
	return (UIEdgeInsets){ f[0], f[1], f[2], f[3] };
}

void uiprop_m_set_insets(id self, SEL _cmd, UIEdgeInsets v) { write_prop(self, _cmd, &v, sizeof(v)); }

/* ---- layer state and geometry ------------------------------------------------------ */

static void layer_free(void *p)
{
	layer_state *L = p;
	uikit_base_free(&L->base);
	free(L->sublayers);
	free(L);
}

layer_state *layer_state_of(id layer)
{
	if (!layer)
		return NULL;
	layer_state *L = objc_state(layer);
	if (L && L->base.magic == UIKIT_MAGIC_LAYER)
		return L;
	if (L)
		foreign_state(layer, "layer");
	L = calloc(1, sizeof(*L));
	L->base.magic = UIKIT_MAGIC_LAYER;
	L->anchor = (CGPoint){ 0.5f, 0.5f };
	memcpy(L->t3d, T3D_IDENTITY, sizeof(L->t3d));
	L->affine = (CGAffineTransform){ 1, 0, 0, 1, 0, 0 };
	L->contents_scale = 1;
	L->opacity = 1;
	objc_set_state(layer, L, layer_free);
	return L;
}

int affine_is_identity(CGAffineTransform t)
{
	return t.a == 1 && t.b == 0 && t.c == 0 && t.d == 1 && t.tx == 0 && t.ty == 0;
}

/* the bounding box of the transformed bounds, about the anchor point */
CGRect layer_frame(const layer_state *L)
{
	double w = L->bounds.size.width, h = L->bounds.size.height;
	double ax = L->anchor.x, ay = L->anchor.y, px = L->position.x, py = L->position.y;
	CGAffineTransform t = L->affine;
	if (affine_is_identity(t))
		return (CGRect){ { (float)(px - ax * w), (float)(py - ay * h) }, { (float)w, (float)h } };
	double x0 = INFINITY, y0 = INFINITY, x1 = -INFINITY, y1 = -INFINITY;
	const double cx[4] = { -ax * w, (1 - ax) * w, -ax * w, (1 - ax) * w };
	const double cy[4] = { -ay * h, -ay * h, (1 - ay) * h, (1 - ay) * h };
	for (int i = 0; i < 4; i++) {
		double x = (double)t.a * cx[i] + (double)t.c * cy[i] + t.tx;
		double y = (double)t.b * cx[i] + (double)t.d * cy[i] + t.ty;
		if (x < x0)
			x0 = x;
		if (x > x1)
			x1 = x;
		if (y < y0)
			y0 = y;
		if (y > y1)
			y1 = y;
	}
	return (CGRect){ { (float)(px + x0), (float)(py + y0) }, { (float)(x1 - x0), (float)(y1 - y0) } };
}

/* -setFrame: keeps bounds.origin. With a transform, the bounds size is the one
 * whose transformed bounding box has the frame's size (exact for rotations
 * by multiples of 90 degrees and for scales; CA calls other cases undefined). */
int layer_set_frame(layer_state *L, CGRect r)
{
	double x = r.origin.x, y = r.origin.y, w = r.size.width, h = r.size.height;
	double bw = w, bh = h, tx = 0, ty = 0;
	CGAffineTransform t = L->affine;
	if (!affine_is_identity(t)) {
		double A = fabs(t.a), B = fabs(t.b), C = fabs(t.c), D = fabs(t.d);
		double det = A * D - B * C;
		if (det != 0) {
			bw = (D * w - C * h) / det;
			bh = (A * h - B * w) / det;
		}
		tx = t.tx;
		ty = t.ty;
	}
	CGSize old = L->bounds.size;
	L->position = (CGPoint){ (float)(x + L->anchor.x * w - tx), (float)(y + L->anchor.y * h - ty) };
	L->bounds.size = (CGSize){ (float)bw, (float)bh };
	return L->bounds.size.width != old.width || L->bounds.size.height != old.height;
}

int layer_set_bounds(layer_state *L, CGRect r)
{
	CGSize old = L->bounds.size;
	L->bounds = r;
	return r.size.width != old.width || r.size.height != old.height;
}

void layer_set_affine(layer_state *L, CGAffineTransform t)
{
	L->affine = t;
	const float m[16] = { t.a, t.b, 0, 0, t.c, t.d, 0, 0, 0, 0, 1, 0, t.tx, t.ty, 0, 1 };
	memcpy(L->t3d, m, sizeof(m));
}

static void layer_set_t3d(layer_state *L, const float *m)
{
	memcpy(L->t3d, m, sizeof(L->t3d));
	L->affine = (CGAffineTransform){ m[0], m[1], m[4], m[5], m[12], m[13] };
}

uikit_dpoint layer_to_super(const layer_state *L, uikit_dpoint p)
{
	CGAffineTransform t = L->affine;
	double dx = p.x - ((double)L->bounds.origin.x + (double)L->anchor.x * L->bounds.size.width);
	double dy = p.y - ((double)L->bounds.origin.y + (double)L->anchor.y * L->bounds.size.height);
	return (uikit_dpoint){ L->position.x + t.a * dx + t.c * dy + t.tx, L->position.y + t.b * dx + t.d * dy + t.ty };
}

uikit_dpoint layer_from_super(const layer_state *L, uikit_dpoint p)
{
	/* CGAffineTransformInvert: a singular transform is used unchanged */
	double a = L->affine.a, b = L->affine.b, c = L->affine.c, d = L->affine.d, tx = L->affine.tx, ty = L->affine.ty;
	double det = a * d - b * c;
	if (det != 0) {
		double ia = d / det, ib = -b / det, ic = -c / det, id_ = a / det;
		double itx = (c * ty - d * tx) / det, ity = (b * tx - a * ty) / det;
		a = ia, b = ib, c = ic, d = id_, tx = itx, ty = ity;
	}
	double x = p.x - L->position.x, y = p.y - L->position.y;
	double lx = a * x + c * y + tx, ly = b * x + d * y + ty;
	return (uikit_dpoint){ lx + L->bounds.origin.x + (double)L->anchor.x * L->bounds.size.width,
	                       ly + L->bounds.origin.y + (double)L->anchor.y * L->bounds.size.height };
}

int uikit_rect_contains(CGRect r, double x, double y)
{
	return x >= r.origin.x && y >= r.origin.y && x < (double)r.origin.x + r.size.width &&
	       y < (double)r.origin.y + r.size.height;
}

/* ---- the layer tree --------------------------------------------------------------- */

int layer_index_of(const layer_state *S, id layer)
{
	for (int i = 0; i < S->nsub; i++)
		if (S->sublayers[i] == layer)
			return i;
	return -1;
}

void layer_remove_from_superlayer(id layer)
{
	layer_state *L = layer_state_of(layer);
	if (!L || !L->superlayer)
		return;
	layer_state *S = layer_state_of(L->superlayer);
	int i = layer_index_of(S, layer);
	L->superlayer = 0;
	if (i >= 0) {
		memmove(S->sublayers + i, S->sublayers + i + 1, (S->nsub - i - 1) * sizeof(id));
		S->nsub--;
		objc_release(layer);
	}
}

void layer_insert_sublayer(id self, id layer, int index)
{
	if (!layer || layer == self)
		return;
	layer_state *L = layer_state_of(layer), *S = layer_state_of(self);
	objc_retain(layer);
	layer_remove_from_superlayer(layer);
	if (S->nsub == S->capsub) {
		S->capsub = S->capsub ? S->capsub * 2 : 4;
		S->sublayers = realloc(S->sublayers, S->capsub * sizeof(id));
	}
	int i = index < 0 ? 0 : index > S->nsub ? S->nsub : index;
	memmove(S->sublayers + i + 1, S->sublayers + i, (S->nsub - i) * sizeof(id));
	S->sublayers[i] = layer;
	S->nsub++;
	L->superlayer = self;
}

/* the UIView owning a layer (its delegate), or 0 */
static id view_of_layer(const layer_state *L)
{
	return L->delegate && uikit_is_view(L->delegate) ? L->delegate : 0;
}

static void mark_layout(layer_state *L)
{
	id v = view_of_layer(L);
	if (v)
		uikit_view_set_needs_layout(v);
	else
		L->needs_layout = 1;
}

/* p in a layer's space -> the root of its superlayer chain, and back */
static uikit_dpoint chain_to_root(id layer, uikit_dpoint p)
{
	for (id l = layer; l; l = layer_state_of(l)->superlayer)
		p = layer_to_super(layer_state_of(l), p);
	return p;
}

static uikit_dpoint chain_from_root(id layer, uikit_dpoint p)
{
	if (!layer)
		return p;
	layer_state *L = layer_state_of(layer);
	return layer_from_super(L, chain_from_root(L->superlayer, p));
}

/* through the common superlayer chain (the screen when unrelated) */
static CGPoint convert(id self, CGPoint pt, id other, int to)
{
	uikit_dpoint p = { pt.x, pt.y };
	uikit_dpoint root = to ? chain_to_root(self, p) : other ? chain_to_root(other, p) : p;
	uikit_dpoint r = to ? (other ? chain_from_root(other, root) : root) : chain_from_root(self, root);
	return (CGPoint){ (float)r.x, (float)r.y };
}

static int clamp_index(unsigned int i) { return i > INT_MAX ? INT_MAX : (int)i; }

/* ---- CALayer ------------------------------------------------------------------------ */

#define LS layer_state_of

id layer_m_layer(id self, SEL _cmd)
{
	(void)_cmd;
	return objc_autorelease(MSG(MSG(self, S("alloc")), S("init")));
}

id layer_m_nil_obj(id self, SEL _cmd, id key) { (void)self; (void)_cmd; (void)key; return 0; }
signed char layer_m_no_obj(id self, SEL _cmd, id key) { (void)self; (void)_cmd; (void)key; return 0; }

id layer_m_init(id self, SEL _cmd)
{
	(void)_cmd;
	LS(self);
	return self;
}

id layer_m_init_with_layer(id self, SEL _cmd, id other)
{
	(void)_cmd;
	layer_state *L = LS(self);
	if (other && objc_is_kind(other, CLS("CALayer"))) {
		const layer_state *O = LS(other);
		L->bounds = O->bounds;
		L->position = O->position;
		L->anchor = O->anchor;
		memcpy(L->t3d, O->t3d, sizeof(L->t3d));
		L->affine = O->affine;
		L->contents_scale = O->contents_scale;
		L->opaque = O->opaque;
		L->hidden = O->hidden;
		L->opacity = O->opacity;
		L->masks_to_bounds = O->masks_to_bounds;
	}
	return self;
}

void layer_m_dealloc(id self, SEL _cmd)
{
	layer_state *L = LS(self);
	id *subs = L->sublayers;
	int n = L->nsub;
	L->sublayers = NULL;
	L->nsub = L->capsub = 0;
	for (int i = 0; i < n; i++) {
		LS(subs[i])->superlayer = 0;
		objc_release(subs[i]);
	}
	free(subs);
	L = LS(self);
	uikit_props_release(&L->base.props);
	id dp = L->drawable_properties;
	L->drawable_properties = 0;
	objc_release(dp);
	SUPER("CALayer", self, _cmd);
}

/* geometry */
CGRect layer_m_bounds(id self, SEL _cmd) { (void)_cmd; return LS(self)->bounds; }

void layer_m_set_bounds(id self, SEL _cmd, CGRect r)
{
	(void)_cmd;
	layer_state *L = LS(self);
	if (layer_set_bounds(L, r))
		mark_layout(L);
}

CGPoint layer_m_position(id self, SEL _cmd) { (void)_cmd; return LS(self)->position; }
void layer_m_set_position(id self, SEL _cmd, CGPoint p) { (void)_cmd; LS(self)->position = p; }
CGPoint layer_m_anchor(id self, SEL _cmd) { (void)_cmd; return LS(self)->anchor; }
void layer_m_set_anchor(id self, SEL _cmd, CGPoint p) { (void)_cmd; LS(self)->anchor = p; }
CGRect layer_m_frame(id self, SEL _cmd) { (void)_cmd; return layer_frame(LS(self)); }

void layer_m_set_frame(id self, SEL _cmd, CGRect r)
{
	(void)_cmd;
	layer_state *L = LS(self);
	if (layer_set_frame(L, r))
		mark_layout(L);
}

/* CATransform3D by value: 16 float words */
void layer_m_set_transform3d(id self, SEL _cmd, float m11, float m12, float m13, float m14, float m21, float m22,
                             float m23, float m24, float m31, float m32, float m33, float m34, float m41, float m42,
                             float m43, float m44)
{
	(void)_cmd;
	const float m[16] = { m11, m12, m13, m14, m21, m22, m23, m24, m31, m32, m33, m34, m41, m42, m43, m44 };
	layer_set_t3d(LS(self), m);
}

void layer_m_set_sublayer_transform(id self, SEL _cmd, float m11, float m12, float m13, float m14, float m21,
                                    float m22, float m23, float m24, float m31, float m32, float m33, float m34,
                                    float m41, float m42, float m43, float m44)
{
	(void)_cmd;
	const float m[16] = { m11, m12, m13, m14, m21, m22, m23, m24, m31, m32, m33, m34, m41, m42, m43, m44 };
	layer_state *L = LS(self);
	memcpy(L->sublayer_t, m, sizeof(m));
	L->has_sublayer_t = 1;
}

CGAffineTransform layer_m_affine(id self, SEL _cmd) { (void)_cmd; return LS(self)->affine; }
void layer_m_set_affine(id self, SEL _cmd, CGAffineTransform t) { (void)_cmd; layer_set_affine(LS(self), t); }
float layer_m_contents_scale(id self, SEL _cmd) { (void)_cmd; return LS(self)->contents_scale; }
void layer_m_set_contents_scale(id self, SEL _cmd, float s) { (void)_cmd; LS(self)->contents_scale = s; }
signed char layer_m_opaque(id self, SEL _cmd) { (void)_cmd; return (signed char)LS(self)->opaque; }
void layer_m_set_opaque(id self, SEL _cmd, signed char v) { (void)_cmd; LS(self)->opaque = v != 0; }
signed char layer_m_hidden(id self, SEL _cmd) { (void)_cmd; return (signed char)LS(self)->hidden; }
void layer_m_set_hidden(id self, SEL _cmd, signed char v) { (void)_cmd; LS(self)->hidden = v != 0; }
float layer_m_opacity(id self, SEL _cmd) { (void)_cmd; return LS(self)->opacity; }
void layer_m_set_opacity(id self, SEL _cmd, float v) { (void)_cmd; LS(self)->opacity = v; }
signed char layer_m_masks(id self, SEL _cmd) { (void)_cmd; return (signed char)LS(self)->masks_to_bounds; }
void layer_m_set_masks(id self, SEL _cmd, signed char v) { (void)_cmd; LS(self)->masks_to_bounds = v != 0; }
id layer_m_delegate(id self, SEL _cmd) { (void)_cmd; return LS(self)->delegate; }
void layer_m_set_delegate(id self, SEL _cmd, id d) { (void)_cmd; LS(self)->delegate = d; }

/* hierarchy */
id layer_m_superlayer(id self, SEL _cmd) { (void)_cmd; return LS(self)->superlayer; }

id layer_m_sublayers(id self, SEL _cmd)
{
	(void)_cmd;
	layer_state *L = LS(self);
	return L->nsub ? uikit_array(L->sublayers, L->nsub) : 0;
}

void layer_m_add_sublayer(id self, SEL _cmd, id l)
{
	(void)_cmd;
	layer_insert_sublayer(self, l, INT_MAX);
	mark_layout(LS(self));
}

void layer_m_insert_at(id self, SEL _cmd, id l, unsigned int i)
{
	(void)_cmd;
	layer_insert_sublayer(self, l, clamp_index(i));
	mark_layout(LS(self));
}

void layer_m_insert_below(id self, SEL _cmd, id l, id sib)
{
	(void)_cmd;
	int i = layer_index_of(LS(self), sib);
	layer_insert_sublayer(self, l, i < 0 ? 0 : i);
	mark_layout(LS(self));
}

void layer_m_insert_above(id self, SEL _cmd, id l, id sib)
{
	(void)_cmd;
	int i = layer_index_of(LS(self), sib);
	layer_insert_sublayer(self, l, i < 0 ? INT_MAX : i + 1);
	mark_layout(LS(self));
}

void layer_m_replace(id self, SEL _cmd, id old, id l)
{
	(void)_cmd;
	int i = layer_index_of(LS(self), old);
	if (i < 0)
		return;
	objc_retain(old);
	layer_remove_from_superlayer(old);
	layer_insert_sublayer(self, l, i);
	objc_release(old);
}

void layer_m_remove_from_superlayer(id self, SEL _cmd) { (void)_cmd; layer_remove_from_superlayer(self); }
CGPoint layer_m_convert_to(id self, SEL _cmd, CGPoint p, id to) { (void)_cmd; return convert(self, p, to, 1); }
CGPoint layer_m_convert_from(id self, SEL _cmd, CGPoint p, id from) { (void)_cmd; return convert(self, p, from, 0); }
signed char layer_m_contains(id self, SEL _cmd, CGPoint p) { (void)_cmd; return (signed char)uikit_rect_contains(LS(self)->bounds, p.x, p.y); }

/* p is in the superlayer's space */
id layer_m_hit_test(id self, SEL _cmd, CGPoint p)
{
	layer_state *L = LS(self);
	if (L->hidden)
		return 0;
	uikit_dpoint q = layer_from_super(L, (uikit_dpoint){ p.x, p.y });
	if (!uikit_rect_contains(L->bounds, q.x, q.y))
		return 0;
	CGPoint qf = { (float)q.x, (float)q.y };
	for (int i = LS(self)->nsub - 1; i >= 0; i--) {
		L = LS(self);
		if (i >= L->nsub)
			continue;
		id hit = MSG(L->sublayers[i], _cmd, W_POINT(qf));
		if (hit)
			return hit;
	}
	return self;
}

/* display and layout (nothing is drawn here: the game draws with GL) */
void layer_m_set_needs_display(id self, SEL _cmd) { (void)_cmd; LS(self)->needs_display = 1; }
void layer_m_set_needs_display_in(id self, SEL _cmd, CGRect r) { (void)_cmd; (void)r; LS(self)->needs_display = 1; }
signed char layer_m_needs_display(id self, SEL _cmd) { (void)_cmd; return (signed char)LS(self)->needs_display; }
void layer_m_display(id self, SEL _cmd) { (void)_cmd; LS(self)->needs_display = 0; }
void layer_m_draw_in(id self, SEL _cmd, void *ctx) { (void)self; (void)_cmd; (void)ctx; }

void layer_m_render_in(id self, SEL _cmd, void *ctx)
{
	(void)self;
	(void)_cmd;
	(void)ctx;
	objc_warn_once("renderInContext", "uikit: -[CALayer renderInContext:] draws nothing");
}

void layer_m_set_needs_layout(id self, SEL _cmd) { (void)_cmd; mark_layout(LS(self)); }

signed char layer_m_needs_layout(id self, SEL _cmd)
{
	(void)_cmd;
	layer_state *L = LS(self);
	id v = view_of_layer(L);
	return (signed char)(v ? uikit_view_needs_layout(v) : L->needs_layout);
}

void layer_m_layout_if_needed(id self, SEL _cmd)
{
	(void)_cmd;
	layer_state *L = LS(self);
	id v = view_of_layer(L);
	if (v)
		uikit_view_layout_if_needed(v);
	else
		L->needs_layout = 0;
}

void layer_m_nop(id self, SEL _cmd) { (void)self; (void)_cmd; }

/* animations are not run: properties take their final values at once */
void layer_m_add_animation(id self, SEL _cmd, id anim, id key)
{
	(void)self;
	(void)_cmd;
	(void)anim;
	(void)key;
	objc_warn_once("caanim", "uikit: -[CALayer addAnimation:forKey:] ignored (final values apply at once)");
}

void layer_m_nop_obj(id self, SEL _cmd, id o) { (void)self; (void)_cmd; (void)o; }
id layer_m_nil(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
id layer_m_self(id self, SEL _cmd) { (void)_cmd; return self; }

/* ---- CAEAGLLayer ---------------------------------------------------------------------- */
/* drawableProperties is a copy property; nil means the defaults
 * (kEAGLColorFormatRGBA8, retained backing NO). */

id layer_m_drawable_props(id self, SEL _cmd) { (void)_cmd; return LS(self)->drawable_properties; }

void layer_m_set_drawable_props(id self, SEL _cmd, id d)
{
	(void)_cmd;
	id copy = d ? MSG(d, S("copy")) : 0;
	layer_state *L = LS(self);
	id old = L->drawable_properties;
	L->drawable_properties = copy;
	objc_release(old);
}

signed char layer_m_presents_tx(id self, SEL _cmd) { (void)_cmd; return (signed char)LS(self)->presents_with_transaction; }
void layer_m_set_presents_tx(id self, SEL _cmd, signed char v) { (void)_cmd; LS(self)->presents_with_transaction = v != 0; }

/* ---- the C API (geometry.h) ------------------------------------------------------------ */

static layer_state *layer_or_null(id layer)
{
	return layer && objc_is_kind(layer, CLS("CALayer")) ? LS(layer) : NULL;
}

CGSize uikit_layer_bounds_size(id layer)
{
	layer_state *L = layer_or_null(layer);
	return L ? L->bounds.size : (CGSize){ 0, 0 };
}

float uikit_layer_contents_scale(id layer)
{
	layer_state *L = layer_or_null(layer);
	return L ? L->contents_scale : 0;
}

void uikit_layer_drawable_size(id layer, int *w, int *h)
{
	layer_state *L = layer_or_null(layer);
	float fw = L ? L->bounds.size.width * L->contents_scale : 0;
	float fh = L ? L->bounds.size.height * L->contents_scale : 0;
	*w = (int)floor(fw + 0.5);
	*h = (int)floor(fh + 0.5);
}

/* ---- CADisplayLink -------------------------------------------------------------------- */

#define VSYNC_MS (1000.0 / 60.0)   /* iPhone 5 refresh period */

typedef struct {
	char *name;
	int active;                /* a mode the main run loop runs */
} link_mode;

typedef struct {
	id target;                 /* retained until -invalidate */
	SEL sel;
	int frame_interval, paused, valid, firing, looped;
	double timestamp;          /* seconds */
	double last_ms, last_vs;   /* frame time and 60 Hz index of the last tick; last_ms < 0 before it */
	uint32_t rl_id;            /* the frame source, 0 when not registered */
	link_mode *modes;
	int nmodes;
} link_state;

static void link_free(void *p)
{
	link_state *st = p;
	for (int i = 0; i < st->nmodes; i++)
		free(st->modes[i].name);
	free(st->modes);
	free(st);
}

static link_state *DS(id link) { return objc_state(link); }

/*
 * Frame source tick mapped to a 60 Hz vsync index
 * (vs = round(now / P)) and fires when vs - lastVs >= frameInterval. The
 * Vita's frame loop runs at the display's 59.94 Hz with some jitter, which
 * would now and then put two frames on one index and drop a tick; so here a
 * tick is due once (frameInterval - 1/4) periods have passed since the last
 * one (still at most one per 60 Hz vsync), and the timestamp stays on the
 * 60 Hz grid, strictly increasing.
 */
static void link_tick(double now_ms, void *arg)
{
	id link = (id)(uintptr_t)arg;
	link_state *st = DS(link);
	if (!st || !st->valid || st->paused || st->firing || !st->target)
		return;
	if (st->last_ms >= 0 && now_ms - st->last_ms < (st->frame_interval - 0.25) * VSYNC_MS)
		return;
	double vs = floor(now_ms / VSYNC_MS + 0.5);
	if (st->last_ms >= 0 && vs <= st->last_vs)
		vs = st->last_vs + 1;
	st->last_ms = now_ms;
	st->last_vs = vs;
	st->timestamp = vs * VSYNC_MS / 1000.0;
	st->firing = 1;
	objc_retain(link);   /* the callout may invalidate it */
	if (uikit_display_link_will_fire)
		uikit_display_link_will_fire(now_ms);
	MSG(st->target, st->sel, link);
	DS(link)->firing = 0;
	objc_release(link);
}

static void add_source(id link)
{
	link_state *st = DS(link);
	if (!st->rl_id)
		st->rl_id = rl_add_frame_source(link_tick, (void *)(uintptr_t)link);
}

static void remove_source(link_state *st)
{
	if (!st->rl_id)
		return;
	rl_cancel(st->rl_id);
	st->rl_id = 0;
}

static void update_registration(id link)
{
	link_state *st = DS(link);
	int active = 0;
	for (int i = 0; i < st->nmodes; i++)
		active |= st->modes[i].active;
	if (st->valid && active)
		add_source(link);
	else
		remove_source(st);
}

static void link_invalidate(id link)
{
	link_state *st = DS(link);
	if (!st || !st->valid)
		return;
	st->valid = 0;
	remove_source(st);
	for (int i = 0; i < st->nmodes; i++)
		free(st->modes[i].name);
	st->nmodes = 0;
	id target = st->target;
	int looped = st->looped;
	st->target = 0;
	st->looped = 0;
	objc_release(target);
	if (looped)
		objc_release(link);   /* may free the link */
}

static const char *mode_name(id mode)
{
	const char *n = mode ? nsstr_utf8(mode) : NULL;
	return n ? n : "kCFRunLoopDefaultMode";
}

id dlink_m_with_target(id self, SEL _cmd, id target, SEL sel)
{
	(void)_cmd;
	id link = objc_alloc(self);
	link_state *st = calloc(1, sizeof(*st));
	st->target = objc_retain(target);
	st->sel = sel;
	st->frame_interval = 1;
	st->valid = 1;
	st->last_ms = -1;
	objc_set_state(link, st, link_free);
	return objc_autorelease(link);
}

void dlink_m_add(id self, SEL _cmd, id run_loop, id mode)
{
	(void)_cmd;
	(void)run_loop;
	link_state *st = DS(self);
	if (!st || !st->valid)
		return;
	const char *name = mode_name(mode);
	int active = rl_mode_is_active(mode);
	if (!active) {
		char key[96];
		snprintf(key, sizeof(key), "linkmode:%s", name);
		objc_warn_once(key, "uikit: CADisplayLink added for run loop mode %s, which never runs", name);
	}
	int known = 0;
	for (int i = 0; i < st->nmodes; i++)
		known |= strcmp(st->modes[i].name, name) == 0;
	if (!known) {
		st->modes = realloc(st->modes, (st->nmodes + 1) * sizeof(*st->modes));
		st->modes[st->nmodes++] = (link_mode){ strdup(name), active };
	}
	if (!st->looped) {
		st->looped = 1;
		objc_retain(self);
	}
	update_registration(self);
}

void dlink_m_remove(id self, SEL _cmd, id run_loop, id mode)
{
	(void)_cmd;
	(void)run_loop;
	link_state *st = DS(self);
	if (!st || !st->valid)
		return;
	const char *name = mode_name(mode);
	for (int i = 0; i < st->nmodes; i++)
		if (strcmp(st->modes[i].name, name) == 0) {
			free(st->modes[i].name);
			memmove(st->modes + i, st->modes + i + 1, (st->nmodes - i - 1) * sizeof(*st->modes));
			st->nmodes--;
			break;
		}
	update_registration(self);
	if (!st->nmodes && st->looped) {
		st->looped = 0;
		objc_release(self);
	}
}

void dlink_m_invalidate(id self, SEL _cmd) { (void)_cmd; link_invalidate(self); }

signed char dlink_m_paused(id self, SEL _cmd)
{
	(void)_cmd;
	link_state *st = DS(self);
	return (signed char)(st && st->paused);
}

void dlink_m_set_paused(id self, SEL _cmd, signed char v)
{
	(void)_cmd;
	link_state *st = DS(self);
	if (st)
		st->paused = v != 0;
}

int dlink_m_frame_interval(id self, SEL _cmd)
{
	(void)_cmd;
	link_state *st = DS(self);
	return st ? st->frame_interval : 1;
}

/* values below 1 are ignored, as on iOS */
void dlink_m_set_frame_interval(id self, SEL _cmd, int n)
{
	(void)_cmd;
	link_state *st = DS(self);
	if (st && n >= 1)
		st->frame_interval = n;
}

double dlink_m_timestamp(id self, SEL _cmd)
{
	(void)_cmd;
	link_state *st = DS(self);
	return st ? st->timestamp : 0;
}

double dlink_m_duration(id self, SEL _cmd) { (void)self; (void)_cmd; return VSYNC_MS / 1000.0; }

void dlink_m_dealloc(id self, SEL _cmd)
{
	link_state *st = DS(self);
	if (st) {
		remove_source(st);
		id target = st->target;
		st->target = 0;
		objc_release(target);
	}
	SUPER("CADisplayLink", self, _cmd);
}

/* ---- setup ---------------------------------------------------------------------------- */

static const uikit_prop_spec layer_props[] = {
	{ "CALayer", "zPosition", NULL, 'f', 0, { 0 } },
	{ "CALayer", "anchorPointZ", NULL, 'f', 0, { 0 } },
	{ "CALayer", "cornerRadius", NULL, 'f', 0, { 0 } },
	{ "CALayer", "borderWidth", NULL, 'f', 0, { 0 } },
	{ "CALayer", "shadowOpacity", NULL, 'f', 0, { 0 } },
	{ "CALayer", "shadowRadius", NULL, 'f', 0, { 3 } },
	{ "CALayer", "shadowOffset", NULL, 'Z', 0, { 0, -3 } },
	{ "CALayer", "rasterizationScale", NULL, 'f', 0, { 1 } },
	{ "CALayer", "shouldRasterize", NULL, 'c', 0, { 0 } },
	{ "CALayer", "doubleSided", "isDoubleSided", 'c', 0, { 1 } },
	{ "CALayer", "geometryFlipped", "isGeometryFlipped", 'c', 0, { 0 } },
	{ "CALayer", "needsDisplayOnBoundsChange", NULL, 'c', 0, { 0 } },
	{ "CALayer", "edgeAntialiasingMask", NULL, 'I', 0, { 15 } },
	{ "CALayer", "contentsRect", NULL, 'R', 0, { 0, 0, 1, 1 } },
	{ "CALayer", "contentsCenter", NULL, 'R', 0, { 0, 0, 1, 1 } },
	/* CGColorRef / CGPathRef: CF objects are Objective-C objects in this port */
	{ "CALayer", "backgroundColor", NULL, 'p', 'r', { 0 } },
	{ "CALayer", "borderColor", NULL, 'p', 'r', { 0 } },
	{ "CALayer", "shadowColor", NULL, 'p', 'r', { 0 } },
	{ "CALayer", "shadowPath", NULL, 'p', 'r', { 0 } },
	{ "CALayer", "contents", NULL, '@', 'r', { 0 } },
	{ "CALayer", "mask", NULL, '@', 'r', { 0 } },
	{ "CALayer", "name", NULL, '@', 'y', { 0 } },
	{ "CALayer", "contentsGravity", NULL, '@', 'y', { 0 } },
	{ "CALayer", "minificationFilter", NULL, '@', 'y', { 0 } },
	{ "CALayer", "magnificationFilter", NULL, '@', 'y', { 0 } },
	{ "CALayer", "style", NULL, '@', 'y', { 0 } },
	{ "CALayer", "actions", NULL, '@', 'y', { 0 } },
};

void quartz_init(void)
{
	uikit_props_register(layer_props, (int)(sizeof(layer_props) / sizeof(layer_props[0])));
}
