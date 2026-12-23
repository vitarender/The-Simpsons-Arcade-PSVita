/*
 * UIApplication, UIResponder, and UIKit constants HLE.
 */
#include <psp2/display.h>

#include <float.h>
#include <stdlib.h>
#include <string.h>

#include "sys/hle_lock.h"
#include "foundation/runloop.h"
#include "log.h"
#include "uikit.h"

uikit_app_state UIAPP = {
	.state = 1,
	.status_bar_hidden = 1,
	.status_bar_orientation = 3,
	.supported_orientations = 1u << 3,
	.device_orientation = 3,
};
int uikit_frame_presented;
unsigned int uikit_turn_vcount;
int uikit_main_reached;

void nib_instantiate_main_window(id owner);   /* nib.c */

/* ---- windows and helpers --------------------------------------------------------- */

void uikit_window_remove(id w)
{
	for (int i = 0; i < UIAPP.nwindows; i++)
		if (UIAPP.windows[i] == w) {
			memmove(UIAPP.windows + i, UIAPP.windows + i + 1, (UIAPP.nwindows - i - 1) * sizeof(id));
			UIAPP.nwindows--;
			break;
		}
	if (UIAPP.key_window == w)
		UIAPP.key_window = 0;
}

void uikit_window_front(id w)
{
	for (int i = 0; i < UIAPP.nwindows; i++)
		if (UIAPP.windows[i] == w) {
			memmove(UIAPP.windows + i, UIAPP.windows + i + 1, (UIAPP.nwindows - i - 1) * sizeof(id));
			UIAPP.nwindows--;
			break;
		}
	if (UIAPP.nwindows == UIAPP.cap_windows) {
		UIAPP.cap_windows = UIAPP.cap_windows ? UIAPP.cap_windows * 2 : 8;
		UIAPP.windows = realloc(UIAPP.windows, UIAPP.cap_windows * sizeof(id));
	}
	UIAPP.windows[UIAPP.nwindows++] = w;
}

void uikit_window_add(id w)
{
	for (int i = 0; i < UIAPP.nwindows; i++)
		if (UIAPP.windows[i] == w)
			return;
	uikit_window_front(w);
}

id uikit_array(const id *v, int n)
{
	id a = MSG(CLS("NSMutableArray"), S("arrayWithCapacity:"), (uint32_t)n);
	for (int i = 0; i < n; i++)
		MSG(a, S("addObject:"), v[i]);
	return a;
}

/* ---- UIResponder (view.js): the end of every responder chain ---------------------- */

static void forward(id self, SEL sel, id touches, id event)
{
	id n = MSG(self, S("nextResponder"));
	if (n)
		MSG(n, sel, touches, event);
}

id resp_m_nil(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
signed char resp_m_no(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
signed char resp_m_yes(id self, SEL _cmd) { (void)self; (void)_cmd; return 1; }
void resp_m_touches(id self, SEL _cmd, id touches, id event) { forward(self, _cmd, touches, event); }
void resp_m_motion(id self, SEL _cmd, int motion, id event) { (void)self; (void)_cmd; (void)motion; (void)event; }
void resp_m_remote(id self, SEL _cmd, id event) { (void)self; (void)_cmd; (void)event; }
signed char resp_m_can_perform(id self, SEL _cmd, SEL action, id sender) { (void)self; (void)_cmd; (void)action; (void)sender; return 0; }

/* ---- UIApplication ------------------------------------------------------------------ */

static void ignore_once(const char *key, const char *msg) { objc_warn_once(key, "uikit: %s", msg); }

id app_m_shared(id cls, SEL _cmd) { (void)cls; (void)_cmd; return UIAPP.app; }

id app_m_init(id self, SEL _cmd)
{
	(void)_cmd;
	if (UIAPP.app && UIAPP.app != self)
		ignore_once("app2", "a second UIApplication was created (UIKit would raise)");
	else
		UIAPP.app = self;
	return self;
}

id app_m_delegate(id self, SEL _cmd) { (void)self; (void)_cmd; return UIAPP.delegate; }
void app_m_set_delegate(id self, SEL _cmd, id d) { (void)self; (void)_cmd; UIAPP.delegate = d; }
id app_m_key_window(id self, SEL _cmd) { (void)self; (void)_cmd; return UIAPP.key_window; }
id app_m_windows(id self, SEL _cmd) { (void)self; (void)_cmd; return uikit_array(UIAPP.windows, UIAPP.nwindows); }

id app_m_next_responder(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	id d = UIAPP.delegate;
	return d && objc_is_kind(d, CLS("UIResponder")) ? d : 0;
}

int app_m_state(id self, SEL _cmd) { (void)self; (void)_cmd; return UIAPP.state; }
unsigned int app_m_orientations_for(id self, SEL _cmd, id w) { (void)self; (void)_cmd; (void)w; return UIAPP.supported_orientations; }

/* status bar (hidden: UIStatusBarHidden in Info.plist) */
signed char app_m_status_hidden(id self, SEL _cmd) { (void)self; (void)_cmd; return (signed char)UIAPP.status_bar_hidden; }
void app_m_set_status_hidden(id self, SEL _cmd, signed char h) { (void)self; (void)_cmd; UIAPP.status_bar_hidden = h != 0; }
void app_m_set_status_hidden_anim(id self, SEL _cmd, signed char h, signed char a) { (void)a; app_m_set_status_hidden(self, _cmd, h); }
void app_m_set_status_hidden_with(id self, SEL _cmd, signed char h, int a) { (void)a; app_m_set_status_hidden(self, _cmd, h); }

CGRect app_m_status_frame(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	CGRect r = { { 0, 0 }, { 0, 0 } };
	if (!UIAPP.status_bar_hidden)
		r.size = (CGSize){ 320, 20 };
	return r;
}

int app_m_status_orientation(id self, SEL _cmd) { (void)self; (void)_cmd; return UIAPP.status_bar_orientation; }

void app_m_set_status_orientation(id self, SEL _cmd, int o)
{
	(void)self;
	(void)_cmd;
	if (o >= 1 && o <= 4)
		UIAPP.status_bar_orientation = o;
}

void app_m_set_status_orientation_anim(id self, SEL _cmd, int o, signed char a) { (void)a; app_m_set_status_orientation(self, _cmd, o); }
double app_m_status_anim_duration(id self, SEL _cmd) { (void)self; (void)_cmd; return 0.3; }
int app_m_status_style(id self, SEL _cmd) { (void)self; (void)_cmd; return UIAPP.status_bar_style; }
void app_m_set_status_style(id self, SEL _cmd, int v) { (void)self; (void)_cmd; UIAPP.status_bar_style = v; }
void app_m_set_status_style_anim(id self, SEL _cmd, int v, signed char a) { (void)a; app_m_set_status_style(self, _cmd, v); }
signed char app_m_idle_disabled(id self, SEL _cmd) { (void)self; (void)_cmd; return (signed char)UIAPP.idle_timer_disabled; }
void app_m_set_idle_disabled(id self, SEL _cmd, signed char v) { (void)self; (void)_cmd; UIAPP.idle_timer_disabled = v != 0; }
signed char app_m_net_visible(id self, SEL _cmd) { (void)self; (void)_cmd; return (signed char)UIAPP.network_indicator; }
void app_m_set_net_visible(id self, SEL _cmd, signed char v) { (void)self; (void)_cmd; UIAPP.network_indicator = v != 0; }

/* notifications: no token is ever delivered (no APNs), nor a failure */
void app_m_register_remote(id self, SEL _cmd, unsigned int types)
{
	(void)self;
	(void)_cmd;
	(void)types;
	ignore_once("apns", "remote notifications are not available (no token is delivered)");
}

void app_m_nop(id self, SEL _cmd) { (void)self; (void)_cmd; }
void app_m_nop_obj(id self, SEL _cmd, id o) { (void)self; (void)_cmd; (void)o; }
unsigned int app_m_zero(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
id app_m_nil(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
int app_m_badge(id self, SEL _cmd) { (void)self; (void)_cmd; return UIAPP.badge; }
void app_m_set_badge(id self, SEL _cmd, int n) { (void)self; (void)_cmd; UIAPP.badge = n; }

void app_m_local_note(id self, SEL _cmd, id note)
{
	(void)self;
	(void)_cmd;
	(void)note;
	ignore_once("localnote", "local notifications are never delivered");
}

/* URLs: nothing can be opened by scheme (the cydia:// tamper check must fail) */
signed char app_m_can_open(id self, SEL _cmd, id url) { (void)self; (void)_cmd; (void)url; return 0; }

signed char app_m_open(id self, SEL _cmd, id url)
{
	(void)self;
	(void)_cmd;
	const char *s = nsstr_is(url) ? nsstr_utf8(url) : url ? nsstr_utf8(MSG(url, S("absoluteString"))) : NULL;
	tlog("[UIApplication openURL:] %s", s ? s : "(nil)");
	return 0;
}

/* background execution: the game never gets a background task */
unsigned int app_m_begin_bg(id self, SEL _cmd, id handler) { (void)self; (void)_cmd; (void)handler; return 0; }
unsigned int app_m_begin_bg_name(id self, SEL _cmd, id name, id handler) { (void)self; (void)_cmd; (void)name; (void)handler; return 0; }
void app_m_end_bg(id self, SEL _cmd, unsigned int task) { (void)self; (void)_cmd; (void)task; }
double app_m_bg_remaining(id self, SEL _cmd) { (void)self; (void)_cmd; return DBL_MAX; }   /* in the foreground */
signed char app_m_keep_alive(id self, SEL _cmd, double t, id handler) { (void)self; (void)_cmd; (void)t; (void)handler; return 0; }
void app_m_fetch_interval(id self, SEL _cmd, double t) { (void)self; (void)_cmd; (void)t; }

/* events */
void app_m_begin_ignoring(id self, SEL _cmd) { (void)self; (void)_cmd; UIAPP.ignoring++; }

void app_m_end_ignoring(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	if (UIAPP.ignoring > 0)
		UIAPP.ignoring--;
}

signed char app_m_is_ignoring(id self, SEL _cmd) { (void)self; (void)_cmd; return UIAPP.ignoring > 0; }

/* redelivered by the touch module (touch.c: UIEvent's HLE method) */
void app_m_send_event(id self, SEL _cmd, id event)
{
	(void)self;
	(void)_cmd;
	if (event && objc_responds(event, S("hleSendTouchesToWindow:")))
		MSG(event, S("hleSendTouchesToWindow:"), 0);
}

signed char app_m_send_action(id self, SEL _cmd, SEL action, id target, id sender, id event)
{
	(void)self;
	(void)_cmd;
	(void)event;
	if (!target || !action)
		return 0;
	MSG(target, action, sender);
	return 1;
}

int app_m_layout_direction(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
id app_m_content_size(id self, SEL _cmd) { (void)self; (void)_cmd; return nsstr_const("UICTContentSizeCategoryM"); }

/* ---- launch ------------------------------------------------------------------------ */

static void send_if(id d, const char *sel, id a, id b, int nargs)
{
	SEL s = sel_get(sel);
	if (!d || !objc_responds(d, s))
		return;
	tlog("uikit: launch: -[%s %s]", object_class_name(d), sel);
	if (nargs == 1)
		MSG(d, s, a);
	else
		MSG(d, s, a, b);
}

static void launch(void *arg)
{
	const char *delegate_name = arg;
	id app = UIAPP.app;
	if (delegate_name) {
		Class c = objc_class(delegate_name);
		if (!c)
			objc_warn_once("nodelegate", "uikit: UIApplicationMain: no delegate class %s", delegate_name);
		else
			UIAPP.delegate = MSG(MSG(c, S("alloc")), S("init"));
	}
	/* apps that pass a delegate class name with no NSMainNibFile:
	 * its delegate makes the window and the views itself */
	if (!delegate_name)
		nib_instantiate_main_window(app);
	id d = UIAPP.delegate;
	tlog("uikit: launch: delegate %s at 0x%08x", object_class_name(d), (unsigned)d);
	send_if(d, "application:willFinishLaunchingWithOptions:", app, 0, 2);
	if (d && objc_responds(d, S("application:didFinishLaunchingWithOptions:")))
		send_if(d, "application:didFinishLaunchingWithOptions:", app, 0, 2);
	else
		send_if(d, "applicationDidFinishLaunching:", app, 0, 1);
	notify_post("UIApplicationDidFinishLaunchingNotification", app, 0);
	UIAPP.state = 0;   /* UIApplicationStateActive */
	UIAPP.launched = 1;
	send_if(d, "applicationDidBecomeActive:", app, 0, 1);
	notify_post("UIApplicationDidBecomeActiveNotification", app, 0);
	tlog("uikit: launch done");
}

static void frame_loop(void)
{
	uint32_t frames = 0, presented = 0;
	for (;;) {
		double now = rl_now();
		uikit_frame_presented = 0;
		uikit_turn_vcount = sceDisplayGetVcount();
		if (uikit_input_frame)
			uikit_input_frame(now);
		rl_frame(now);
		if (!uikit_frame_presented && gles_idle_present)
			gles_idle_present(now);
		if (uikit_frame_presented)
			presented++;
		else
			HLE_BLOCKING(sceDisplayWaitVblankStart());
		if (++frames == 60)
			tlog("uikit: 60 frames run");
		else if (frames % 1200 == 0)
			tlog("uikit: %u loop turns, %u frames presented", (unsigned)frames, (unsigned)presented);
	}
}

int hle_UIApplicationMain(int argc, void *argv, id principal, id delegate)
{
	(void)argc;
	(void)argv;
	if (UIAPP.main) {
		objc_warn_once("main2", "uikit: UIApplicationMain called twice");
		return 0;
	}
	UIAPP.main = 1;
	uikit_main_reached = 1;
	const char *pname = principal ? nsstr_utf8(principal) : "UIApplication";
	const char *dname = delegate ? nsstr_utf8(delegate) : NULL;
	tlog("UIApplicationMain: principal %s, delegate %s", pname ? pname : "?", dname ? dname : "(nil: MainWindow.nib)");
	Class pc = pname ? objc_class(pname) : 0;
	if (!pc || !class_is_subclass(pc, CLS("UIApplication"))) {
		objc_warn_once("principal", "uikit: UIApplicationMain: principal class %s unusable, using UIApplication", pname ? pname : "?");
		pc = CLS("UIApplication");
	}
	id app = objc_alloc(pc);
	objc_make_immortal(app);
	MSG(app, S("init"));
	UIAPP.app = app;
	rl_post(launch, dname ? strdup(dname) : NULL);
	frame_loop();
	return 0;
}

/* ---- constants (application.js): NSString values are their names on iOS 7 ---------- */

uint32_t hle_UIApplicationDidBecomeActiveNotification, hle_UIDeviceOrientationDidChangeNotification,
	hle_UIImagePickerControllerEditedImage, hle_UIImagePickerControllerMediaType,
	hle_UIImagePickerControllerOriginalImage, hle_UIKeyboardAnimationCurveUserInfoKey,
	hle_UIKeyboardAnimationDurationUserInfoKey, hle_UIKeyboardBoundsUserInfoKey, hle_UIKeyboardDidHideNotification,
	hle_UIKeyboardDidShowNotification, hle_UIKeyboardFrameEndUserInfoKey, hle_UIKeyboardWillHideNotification,
	hle_UIKeyboardWillShowNotification;

void application_init(void)
{
	static const struct { uint32_t *var; const char *value; } constants[] = {
		{ &hle_UIApplicationDidBecomeActiveNotification, "UIApplicationDidBecomeActiveNotification" },
		{ &hle_UIDeviceOrientationDidChangeNotification, "UIDeviceOrientationDidChangeNotification" },
		{ &hle_UIImagePickerControllerEditedImage, "UIImagePickerControllerEditedImage" },
		{ &hle_UIImagePickerControllerMediaType, "UIImagePickerControllerMediaType" },
		{ &hle_UIImagePickerControllerOriginalImage, "UIImagePickerControllerOriginalImage" },
		{ &hle_UIKeyboardAnimationCurveUserInfoKey, "UIKeyboardAnimationCurveUserInfoKey" },
		{ &hle_UIKeyboardAnimationDurationUserInfoKey, "UIKeyboardAnimationDurationUserInfoKey" },
		{ &hle_UIKeyboardBoundsUserInfoKey, "UIKeyboardBoundsUserInfoKey" },
		{ &hle_UIKeyboardDidHideNotification, "UIKeyboardDidHideNotification" },
		{ &hle_UIKeyboardDidShowNotification, "UIKeyboardDidShowNotification" },
		{ &hle_UIKeyboardFrameEndUserInfoKey, "UIKeyboardFrameEndUserInfoKey" },
		{ &hle_UIKeyboardWillHideNotification, "UIKeyboardWillHideNotification" },
		{ &hle_UIKeyboardWillShowNotification, "UIKeyboardWillShowNotification" },
	};
	for (unsigned i = 0; i < sizeof(constants) / sizeof(constants[0]); i++)
		*constants[i].var = nsstr_const(constants[i].value);
}
