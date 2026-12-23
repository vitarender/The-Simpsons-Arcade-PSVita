/*
 * UIAccelerometer (accelerometer.def): -[Bio4AppView setupView] takes the
 * shared accelerometer, sets the update interval (5 Hz) and itself as the
 * delegate, to reload weapons when the player shakes the phone. The Vita
 * port delivers no accelerations: reloading gets a button instead, so the
 * delegate is kept but never called.
 */
#include "objc.h"

static id shared;
static id delegate;          /* assign, as in UIKit */
static double interval = 0.1;

id acc_m_shared(id cls, SEL _cmd)
{
	(void)_cmd;
	if (!shared) {
		shared = objc_alloc(cls);
		objc_make_immortal(shared);
	}
	return shared;
}

id acc_m_delegate(id self, SEL _cmd) { (void)self; (void)_cmd; return delegate; }
void acc_m_set_delegate(id self, SEL _cmd, id d) { (void)self; (void)_cmd; delegate = d; }
double acc_m_interval(id self, SEL _cmd) { (void)self; (void)_cmd; return interval; }
void acc_m_set_interval(id self, SEL _cmd, double v) { (void)self; (void)_cmd; interval = v; }
