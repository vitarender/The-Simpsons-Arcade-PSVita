/*
 * UIKit shared state and host presentation hooks.
 */
#ifndef UIKIT_H
#define UIKIT_H

#include "objc.h"

#define SCREEN_W_PT 320
/* The screen's long side in points: 564 (services/simpsons.c, widescreen: the
 * game lays its 564x320 canvas out from the renderbuffer's size, which
 * fills the Vita's 16:9 display at x1.7), or 480 with the switch file
 * "nowide" (the iPhone's 3:2, with bars at the sides). */
extern int uikit_screen_h_pt;
#define SCREEN_H_PT uikit_screen_h_pt
#define SCREEN_SCALE 2

typedef struct {
	int main, launched;
	id app, delegate;            /* the delegate is not retained (assign, as in UIKit) */
	id *windows;                 /* front-most last; not retained */
	int nwindows, cap_windows;
	id key_window;
	int state;                   /* UIApplicationState: 1 inactive until launched, then 0 active */
	int status_bar_hidden, status_bar_style;
	int status_bar_orientation;  /* UIInterfaceOrientationLandscapeRight (3), as Info.plist */
	unsigned supported_orientations;
	int device_orientation;      /* UIDeviceOrientationLandscapeLeft (3): home button on the right */
	int idle_timer_disabled, network_indicator, badge, ignoring;
} uikit_app_state;

extern uikit_app_state UIAPP;

/* window list (views module): add at the front, remove, bring to front */
void uikit_window_add(id w);
void uikit_window_remove(id w);
void uikit_window_front(id w);

/* NSArray of `n` objects (+0) */
id uikit_array(const id *v, int n);

/* Post a notification on the default center (foundation/notifications.c). */
void notify_post(const char *name, id object, id user_info);

/*
 * The frame loop of UIApplicationMain calls, once per frame:
 *   uikit_input_frame(now)   the touch module: poll the touch panel and deliver events
 *   rl_frame(now)            the run loop: posts, timers, display link ticks
 * and then, when nothing presented a frame (uikit_frame_presented is still 0),
 * waits for the next vertical blank so an idle game does not spin. EAGL's
 * presentRenderbuffer: sets uikit_frame_presented. Modules that are not
 * linked yet are simply skipped (weak symbols).
 */
void uikit_input_frame(double now_ms) __attribute__((weak));
int gles_idle_present(double now_ms) __attribute__((weak));   /* gl/gles.c: the 60 fps pictures between ticks */
/* CADisplayLink (quartz.c), right before each callout to its target:
 * frame pacing hooks may run there. */
void uikit_display_link_will_fire(double now_ms) __attribute__((weak));
extern int uikit_frame_presented;
extern unsigned int uikit_turn_vcount;   /* sceDisplayGetVcount() when the loop turn began */

#endif
