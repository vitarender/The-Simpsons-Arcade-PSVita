/*
 * UIDevice, UIScreen, and UIImagePickerController HLE.
 */
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "uikit.h"

void device_init(void)
{
	static const char *const supers[] = { "UINavigationController", "UIViewController", "NSObject" };
	const char *sup = supers[2];
	for (int i = 0; i < 2; i++)
		if (objc_class(supers[i])) {
			sup = supers[i];
			break;
		}
	objc_define_class("UIImagePickerController", sup);
	if (strcmp(sup, supers[0]) != 0)
		tlog("uikit: UIImagePickerController subclasses %s (no UINavigationController)", sup);
}

int uikit_screen_h_pt = 480;

/* ---- UIDevice ------------------------------------------------------------------- */

static id the_device;
static int orientation_notifications;   /* begin/endGeneratingDeviceOrientationNotifications depth */

id dev_m_current(id cls, SEL _cmd)
{
	(void)cls;
	(void)_cmd;
	if (!the_device) {
		the_device = objc_alloc(CLS("UIDevice"));
		objc_make_immortal(the_device);
	}
	return the_device;
}

id dev_m_system_version(id self, SEL _cmd) { (void)self; (void)_cmd; return nsstr_const("4.3.3"); }
id dev_m_system_name(id self, SEL _cmd) { (void)self; (void)_cmd; return nsstr_const("iPhone OS"); }
id dev_m_model(id self, SEL _cmd) { (void)self; (void)_cmd; return nsstr_const("iPhone"); }   /* also localizedModel, name */
int dev_m_idiom(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }                    /* UIUserInterfaceIdiomPhone */
int dev_m_orientation(id self, SEL _cmd) { (void)self; (void)_cmd; return UIAPP.device_orientation; }
signed char dev_m_yes(id self, SEL _cmd) { (void)self; (void)_cmd; return 1; }
signed char dev_m_no(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
signed char dev_m_generating(id self, SEL _cmd) { (void)self; (void)_cmd; return orientation_notifications > 0; }
void dev_m_begin_generating(id self, SEL _cmd) { (void)self; (void)_cmd; orientation_notifications++; }

void dev_m_end_generating(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	if (orientation_notifications > 0)
		orientation_notifications--;
}

float dev_m_battery_level(id self, SEL _cmd) { (void)self; (void)_cmd; return -1; }   /* monitoring disabled */
int dev_m_battery_state(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }      /* UIDeviceBatteryStateUnknown */
void dev_m_set_bool(id self, SEL _cmd, signed char v) { (void)self; (void)_cmd; (void)v; }
void dev_m_nop(id self, SEL _cmd) { (void)self; (void)_cmd; }

/* iOS 4 UDID: 40 hex digits. Only gkcpp::UDID (online play) reads it, and it copies
 * the UTF8String, so nil would crash there; a fixed value is enough. */
id dev_m_udid(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return nsstr_const("0000000000000000000000000000000000000000");
}

/* NSUUID is not part of the port */
id dev_m_idfv(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	objc_warn_once("idfv", "uikit: -[UIDevice identifierForVendor] is nil");
	return 0;
}

/* ---- UIScreen ------------------------------------------------------------------- */

static id the_screen;
static float brightness = 1;

id scr_m_main(id cls, SEL _cmd)
{
	(void)cls;
	(void)_cmd;
	if (!the_screen) {
		the_screen = objc_alloc(CLS("UIScreen"));
		objc_make_immortal(the_screen);
	}
	return the_screen;
}

id scr_m_screens(id cls, SEL _cmd)
{
	id s = scr_m_main(cls, _cmd);
	return uikit_array(&s, 1);
}

CGRect scr_m_bounds(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return (CGRect){ { 0, 0 }, { SCREEN_W_PT, SCREEN_H_PT } };
}

/* the status bar is 20 pt tall in portrait when shown */
CGRect scr_m_application_frame(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	if (UIAPP.status_bar_hidden)
		return (CGRect){ { 0, 0 }, { SCREEN_W_PT, SCREEN_H_PT } };
	return (CGRect){ { 0, 20 }, { SCREEN_W_PT, SCREEN_H_PT - 20 } };
}

float scr_m_scale(id self, SEL _cmd) { (void)self; (void)_cmd; return SCREEN_SCALE; }
float scr_m_brightness(id self, SEL _cmd) { (void)self; (void)_cmd; return brightness; }

void scr_m_set_brightness(id self, SEL _cmd, float v)
{
	(void)self;
	(void)_cmd;
	brightness = v < 0 ? 0 : v > 1 ? 1 : v;
}

id scr_m_nil(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }   /* currentMode, availableModes, mirroredScreen */

/* ---- UIImagePickerController ---------------------------------------------------- */

typedef struct picker_st {
	id obj;
	struct picker_st *next;
	int source_type, camera_device, video_quality;
	signed char allows_editing, allows_image_editing, shows_camera_controls;
	id media_types;   /* copy */
	double video_max_duration;
} picker_st;

static picker_st *pickers;

/* the properties of a picker, made on first use with UIKit's defaults */
static picker_st *PS(id self)
{
	for (picker_st *p = pickers; p; p = p->next)
		if (p->obj == self)
			return p;
	picker_st *p = calloc(1, sizeof(*p));
	p->obj = self;
	p->shows_camera_controls = 1;
	p->video_quality = 1;            /* UIImagePickerControllerQualityTypeMedium */
	p->video_max_duration = 600;
	p->next = pickers;
	pickers = p;
	return p;
}

signed char picker_m_no_i(id cls, SEL _cmd, int v) { (void)cls; (void)_cmd; (void)v; return 0; }   /* no camera, no library */
id picker_m_nil_i(id cls, SEL _cmd, int v) { (void)cls; (void)_cmd; (void)v; return 0; }

int picker_m_source_type(id self, SEL _cmd) { (void)_cmd; return PS(self)->source_type; }
void picker_m_set_source_type(id self, SEL _cmd, int v) { (void)_cmd; PS(self)->source_type = v; }
id picker_m_media_types(id self, SEL _cmd) { (void)_cmd; return PS(self)->media_types; }

void picker_m_set_media_types(id self, SEL _cmd, id v)
{
	(void)_cmd;
	picker_st *p = PS(self);
	id old = p->media_types;
	p->media_types = v ? MSG(v, S("copy")) : 0;
	objc_release(old);
}

signed char picker_m_allows_editing(id self, SEL _cmd) { (void)_cmd; return PS(self)->allows_editing; }
void picker_m_set_allows_editing(id self, SEL _cmd, signed char v) { (void)_cmd; PS(self)->allows_editing = v; }
signed char picker_m_allows_image_editing(id self, SEL _cmd) { (void)_cmd; return PS(self)->allows_image_editing; }
void picker_m_set_allows_image_editing(id self, SEL _cmd, signed char v) { (void)_cmd; PS(self)->allows_image_editing = v; }
signed char picker_m_shows_controls(id self, SEL _cmd) { (void)_cmd; return PS(self)->shows_camera_controls; }
void picker_m_set_shows_controls(id self, SEL _cmd, signed char v) { (void)_cmd; PS(self)->shows_camera_controls = v; }
int picker_m_camera_device(id self, SEL _cmd) { (void)_cmd; return PS(self)->camera_device; }
void picker_m_set_camera_device(id self, SEL _cmd, int v) { (void)_cmd; PS(self)->camera_device = v; }
int picker_m_video_quality(id self, SEL _cmd) { (void)_cmd; return PS(self)->video_quality; }
void picker_m_set_video_quality(id self, SEL _cmd, int v) { (void)_cmd; PS(self)->video_quality = v; }
double picker_m_video_max(id self, SEL _cmd) { (void)_cmd; return PS(self)->video_max_duration; }
void picker_m_set_video_max(id self, SEL _cmd, double v) { (void)_cmd; PS(self)->video_max_duration = v; }

void picker_m_dealloc(id self, SEL _cmd)
{
	for (picker_st **pp = &pickers; *pp; pp = &(*pp)->next)
		if ((*pp)->obj == self) {
			picker_st *p = *pp;
			*pp = p->next;
			objc_release(p->media_types);
			free(p);
			break;
		}
	SUPER("UIImagePickerController", self, _cmd);
}
