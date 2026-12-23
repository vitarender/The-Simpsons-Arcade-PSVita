/*
 * MainWindow.nib emulation and HLE NIB decoder.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "uikit.h"

enum { K_RECT, K_POINT, K_INT, K_BOOL, K_STRING, K_COLOR, K_RGBA, K_OBJECT };

struct nib_obj;
typedef struct {
	const char *name;
	int type;
	float v[4];
	const char *s;               /* K_STRING: the string; K_COLOR: the UIColor class method */
	const struct nib_obj *obj;   /* K_OBJECT: the archived object */
} nib_key;

/* an archived object: its class (or the original class when the image has
 * no such class) and its keys */
typedef struct nib_obj {
	const char *cls, *orig;
	const nib_key *keys;
	int n;
} nib_obj;

static const nib_key window_keys[] = {
	{ "UIBounds", K_RECT, { 0, 0, 320, 480 }, NULL, NULL },
	{ "UICenter", K_POINT, { 160, 240 }, NULL, NULL },
	{ "UIBackgroundColor", K_RGBA, { 1, 1, 1, 1 }, NULL, NULL },
	{ "UIOpaque", K_BOOL, { 1 }, NULL, NULL },
	{ "UIHidden", K_BOOL, { 1 }, NULL, NULL },
	{ "UIAutoresizeSubviews", K_BOOL, { 1 }, NULL, NULL },
	{ "UIAutoresizingMask", K_INT, { 36 }, NULL, NULL },
	{ "UIClearsContextBeforeDrawing", K_BOOL, { 0 }, NULL, NULL },
};

static const nib_key gl_view_keys[] = {
	{ "UIBounds", K_RECT, { 0, 0, 320, 480 }, NULL, NULL },
	{ "UICenter", K_POINT, { 160, 240 }, NULL, NULL },
	{ "UIBackgroundColor", K_RGBA, { 1, 1, 1, 1 }, NULL, NULL },
	{ "UIOpaque", K_BOOL, { 1 }, NULL, NULL },
	{ "UIAutoresizeSubviews", K_BOOL, { 1 }, NULL, NULL },
	{ "UIAutoresizingMask", K_INT, { 18 }, NULL, NULL },
	{ "UIClearsContextBeforeDrawing", K_BOOL, { 0 }, NULL, NULL },
	{ "UIClassName", K_STRING, { 0 }, "EAGLView", NULL },
	{ "UIOriginalClassName", K_STRING, { 0 }, "UIView", NULL },
};
static const nib_obj gl_view = { "EAGLView", "UIView", gl_view_keys,
                                 (int)(sizeof(gl_view_keys) / sizeof(gl_view_keys[0])) };

typedef struct { const nib_key *keys; int n; } decoder_state;

static const nib_key *key_of(id self, id key)
{
	decoder_state *st = objc_state(self);
	const char *k = nsstr_utf8(key);
	if (!st || !k)
		return NULL;
	for (int i = 0; i < st->n; i++)
		if (strcmp(st->keys[i].name, k) == 0)
			return &st->keys[i];
	return NULL;
}

static float num(const nib_key *v)
{
	return v && (v->type == K_INT || v->type == K_BOOL) ? v->v[0] : 0;
}

static id new_decoder(const nib_key *keys, int n);

/* objects decoded from K_OBJECT keys, once each (the nib keeps them) */
static struct { const nib_obj *obj; id made; } decoded[4];

static id decode(const nib_obj *o)
{
	for (unsigned i = 0; i < sizeof(decoded) / sizeof(decoded[0]); i++)
		if (decoded[i].obj == o)
			return decoded[i].made;
	Class c = objc_class(o->cls);
	if (!c) {
		objc_warn_once(o->cls, "uikit: MainWindow.nib: no class %s, using %s", o->cls, o->orig);
		c = CLS(o->orig);
	}
	id coder = new_decoder(o->keys, o->n);
	id made = MSG(MSG(c, S("alloc")), S("initWithCoder:"), coder);
	objc_release(coder);
	for (unsigned i = 0; i < sizeof(decoded) / sizeof(decoded[0]); i++)
		if (!decoded[i].obj) {
			decoded[i].obj = o;
			decoded[i].made = made;
			break;
		}
	tlog("uikit: MainWindow.nib: decoded %s 0x%08x", object_class_name(made), (unsigned)made);
	return made;
}

static id object_for(const nib_key *v)
{
	if (!v)
		return 0;
	if (v->type == K_STRING)
		return nsstr(v->s);
	if (v->type == K_COLOR)
		return MSG(CLS("UIColor"), sel_get(v->s));
	if (v->type == K_RGBA)
		return MSG(CLS("UIColor"), S("colorWithRed:green:blue:alpha:"), f2w(v->v[0]), f2w(v->v[1]), f2w(v->v[2]),
		           f2w(v->v[3]));
	if (v->type == K_OBJECT)
		return decode(v->obj);
	return 0;
}

signed char nib_m_yes(id self, SEL _cmd) { (void)self; (void)_cmd; return 1; }
signed char nib_m_no(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
unsigned int nib_m_system_version(id self, SEL _cmd) { (void)self; (void)_cmd; return 2000; }
signed char nib_m_contains(id self, SEL _cmd, id k) { (void)_cmd; return key_of(self, k) != NULL; }
id nib_m_object(id self, SEL _cmd, id k) { (void)_cmd; return object_for(key_of(self, k)); }
id nib_m_object_of_class(id self, SEL _cmd, id cls, id k) { (void)_cmd; (void)cls; return object_for(key_of(self, k)); }
id nib_m_decode_object(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
signed char nib_m_bool(id self, SEL _cmd, id k) { (void)_cmd; return num(key_of(self, k)) != 0; }
int nib_m_int(id self, SEL _cmd, id k) { (void)_cmd; return (int)num(key_of(self, k)); }
int64_t nib_m_int64(id self, SEL _cmd, id k) { (void)_cmd; return (int64_t)num(key_of(self, k)); }
float nib_m_float(id self, SEL _cmd, id k) { (void)_cmd; return num(key_of(self, k)); }
double nib_m_double(id self, SEL _cmd, id k) { (void)_cmd; return num(key_of(self, k)); }

CGRect nib_m_rect(id self, SEL _cmd, id k)
{
	(void)_cmd;
	const nib_key *v = key_of(self, k);
	CGRect r = { { 0, 0 }, { 0, 0 } };
	if (v && v->type == K_RECT)
		r = (CGRect){ { v->v[0], v->v[1] }, { v->v[2], v->v[3] } };
	return r;
}

CGPoint nib_m_point(id self, SEL _cmd, id k)
{
	(void)_cmd;
	const nib_key *v = key_of(self, k);
	return v && v->type == K_POINT ? (CGPoint){ v->v[0], v->v[1] } : (CGPoint){ 0, 0 };
}

CGSize nib_m_size(id self, SEL _cmd, id k) { (void)self; (void)_cmd; (void)k; return (CGSize){ 0, 0 }; }
CGAffineTransform nib_m_affine(id self, SEL _cmd, id k) { (void)self; (void)_cmd; (void)k; return (CGAffineTransform){ 1, 0, 0, 1, 0, 0 }; }
UIEdgeInsets nib_m_insets(id self, SEL _cmd, id k) { (void)self; (void)_cmd; (void)k; return (UIEdgeInsets){ 0, 0, 0, 0 }; }

void *nib_m_bytes(id self, SEL _cmd, id k, void *lenp)
{
	(void)self;
	(void)_cmd;
	(void)k;
	if (lenp)
		*(uint32_t *)lenp = 0;
	return NULL;
}

/* UIKit's NSObject(UINibLoadingAdditions) */
void nib_m_awake(id self, SEL _cmd) { (void)self; (void)_cmd; }

/* a decoder for one object's keys (+1) */
static id new_decoder(const nib_key *keys, int n)
{
	id c = objc_alloc(CLS("UINibDecoder"));
	decoder_state *st = calloc(1, sizeof(*st));
	st->keys = keys;
	st->n = n;
	objc_set_state(c, st, free);
	return c;
}

/* connect an outlet with its setter, or KVC on the ivar `label` / `_label` (retained) */
static void connect(id src, const char *label, id dst)
{
	char setter[64];
	snprintf(setter, sizeof(setter), "set%c%s:", label[0] - 32, label + 1);
	SEL s = sel_get(setter);
	if (objc_responds(src, s)) {
		MSG(src, s, dst);
		return;
	}
	char under[64];
	snprintf(under, sizeof(under), "_%s", label);
	int off = class_ivar_offset(object_class(src), label);
	if (off < 0)
		off = class_ivar_offset(object_class(src), under);
	if (off < 0) {
		objc_warn_once(label, "uikit: MainWindow.nib: %s has no outlet %s", object_class_name(src), label);
		return;
	}
	uint32_t *slot = (uint32_t *)(uintptr_t)(src + off);
	id old = *slot;
	*slot = objc_retain(dst);
	objc_release(old);
}

void nib_instantiate_main_window(id owner)
{
	tlog("uikit: MainWindow.nib");
	/* #17 iphoneLibAppDelegate (UICustomObject): alloc/init */
	Class dc = objc_class("iphoneLibAppDelegate");
	id delegate = dc ? MSG(MSG(dc, S("alloc")), S("init")) : 0;
	if (!dc)
		objc_warn_once("nibcls:iphoneLibAppDelegate", "uikit: MainWindow.nib: no class iphoneLibAppDelegate");
	/* #6 UIWindow: alloc/initWithCoder:, which decodes its subview #22 (EAGLView) */
	id coder = new_decoder(window_keys, (int)(sizeof(window_keys) / sizeof(window_keys[0])));
	id window = MSG(MSG(CLS("UIWindow"), S("alloc")), S("initWithCoder:"), coder);
	objc_release(coder);
	id view = decode(&gl_view);
	if (window && view)
		MSG(window, S("addSubview:"), view);
	tlog("uikit: MainWindow.nib: delegate %s 0x%08x, window %s 0x%08x, glView %s 0x%08x",
	     object_class_name(delegate), (unsigned)delegate, object_class_name(window), (unsigned)window,
	     object_class_name(view), (unsigned)view);
	/* outlets: owner.delegate = #17, #17.window = #6, #17.glView = #22 */
	if (owner)
		connect(owner, "delegate", delegate);
	if (delegate) {
		connect(delegate, "window", window);
		connect(delegate, "glView", view);
	}
	id made[3] = { delegate, window, view };
	for (int i = 0; i < 3; i++)
		if (made[i] && objc_responds(made[i], S("awakeFromNib")))
			MSG(made[i], S("awakeFromNib"));
	/* UINibVisibleWindowsKey lists the window ("Visible at Launch"): UIKit
	 * makes it key and visible once the nib is loaded */
	if (window)
		MSG(window, S("makeKeyAndVisible"));
}
