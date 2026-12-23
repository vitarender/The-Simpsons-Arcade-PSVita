/*
 * NSTimer HLE over the host run loop.
 */
#include <stdio.h>
#include <stdlib.h>

#include "objc.h"
#include "runloop.h"

int rl_mode_is_active(id mode);
double rl_ms_to_absolute(double ms);
double rl_absolute_to_ms(double abs);

typedef struct {
	id target, user_info;
	SEL sel;
	double interval;     /* ms */
	double at;           /* run loop clock, until scheduled */
	double tolerance;
	int repeats, valid, looped;
	uint32_t rl_id;      /* run loop timer, 0 when not firing in an active mode */
} timer_state;

static timer_state *TS(id t) { return objc_state(t); }

static id timer_init(id t, double secs, id target, SEL sel, id user_info, int repeats, double at)
{
	if (!(secs > 0))
		secs = 0.0001;
	timer_state *st = calloc(1, sizeof(*st));
	st->target = objc_retain(target);
	st->user_info = objc_retain(user_info);
	st->sel = sel;
	st->interval = secs * 1000.0;
	st->repeats = repeats;
	st->valid = 1;
	st->at = at >= 0 ? at : rl_now() + secs * 1000.0;
	objc_set_state(t, st, free);
	return t;
}

static void timer_invalidate(id t)
{
	timer_state *st = TS(t);
	if (!st || !st->valid)
		return;
	st->valid = 0;
	if (st->rl_id) {
		double at = rl_fire_time(st->rl_id);
		if (at >= 0)
			st->at = at;
		rl_cancel(st->rl_id);
		st->rl_id = 0;
	}
	id target = st->target, user_info = st->user_info;
	st->target = st->user_info = 0;
	objc_release(user_info);
	objc_release(target);
	if (st->looped) {   /* the run loop's reference (may dealloc t) */
		st->looped = 0;
		objc_release(t);
	}
}

/* the callout, retained around it as CFRunLoop does */
static void timer_fire(void *arg)
{
	id t = (id)(uintptr_t)arg;
	timer_state *st = TS(t);
	if (!st || !st->valid)
		return;
	objc_retain(t);
	MSG(st->target, st->sel, t);
	st = TS(t);
	if (st && !st->repeats && st->valid)
		timer_invalidate(t);
	objc_release(t);
}

void timer_schedule(id t, id mode)
{
	timer_state *st = TS(t);
	if (!st || !st->valid)
		return;
	if (!st->looped) {
		st->looped = 1;
		objc_retain(t);
	}
	if (!st->rl_id && rl_mode_is_active(mode))
		st->rl_id = rl_add_timer(st->at, st->repeats ? st->interval : 0, timer_fire, (void *)(uintptr_t)t);
}

static double fire_ms(timer_state *st)
{
	if (st->rl_id) {
		double at = rl_fire_time(st->rl_id);
		if (at >= 0)
			return at;
	}
	return st->at;
}

static id create(Class cls, double secs, id target, SEL sel, id user_info, signed char repeats)
{
	return timer_init(objc_alloc(cls), secs, target, sel, user_info, repeats != 0, -1);
}

id timer_m_scheduled(id cls, SEL _cmd, double secs, id target, SEL sel, id user_info, signed char repeats)
{
	(void)_cmd;
	id t = create(cls, secs, target, sel, user_info, repeats);
	timer_schedule(t, 0);
	return objc_autorelease(t);
}

id timer_m_timer(id cls, SEL _cmd, double secs, id target, SEL sel, id user_info, signed char repeats)
{
	(void)_cmd;
	return objc_autorelease(create(cls, secs, target, sel, user_info, repeats));
}

/* the invocation is the target; the callout is [invocation invoke] */
id timer_m_scheduled_inv(id cls, SEL _cmd, double secs, id inv, signed char repeats)
{
	(void)_cmd;
	id t = create(cls, secs, inv, S("invoke"), 0, repeats);
	timer_schedule(t, 0);
	return objc_autorelease(t);
}

id timer_m_timer_inv(id cls, SEL _cmd, double secs, id inv, signed char repeats)
{
	(void)_cmd;
	return objc_autorelease(create(cls, secs, inv, S("invoke"), 0, repeats));
}

id timer_m_init_fire_date(id self, SEL _cmd, id date, double secs, id target, SEL sel, id user_info, signed char repeats)
{
	(void)_cmd;
	double at = date ? rl_absolute_to_ms(MSGD(date, S("timeIntervalSinceReferenceDate"))) : rl_now();
	return timer_init(self, secs, target, sel, user_info, repeats != 0, at);
}

void timer_m_invalidate(id self, SEL _cmd) { (void)_cmd; timer_invalidate(self); }

signed char timer_m_is_valid(id self, SEL _cmd)
{
	(void)_cmd;
	timer_state *st = TS(self);
	return st && st->valid;
}

void timer_m_fire(id self, SEL _cmd)
{
	(void)_cmd;
	timer_state *st = TS(self);
	if (!st || !st->valid)
		return;
	objc_retain(self);
	MSG(st->target, st->sel, self);
	st = TS(self);
	if (st && !st->repeats && st->valid)
		timer_invalidate(self);
	objc_release(self);
}

id timer_m_fire_date(id self, SEL _cmd)
{
	(void)_cmd;
	timer_state *st = TS(self);
	if (!st)
		return 0;
	return MSG(CLS("NSDate"), S("dateWithTimeIntervalSinceReferenceDate:"), W_DOUBLE(rl_ms_to_absolute(fire_ms(st))));
}

void timer_m_set_fire_date(id self, SEL _cmd, id date)
{
	(void)_cmd;
	timer_state *st = TS(self);
	if (!st || !date)
		return;
	st->at = rl_absolute_to_ms(MSGD(date, S("timeIntervalSinceReferenceDate")));
	if (st->rl_id)
		rl_set_fire_time(st->rl_id, st->at);
}

double timer_m_interval(id self, SEL _cmd)
{
	(void)_cmd;
	timer_state *st = TS(self);
	return st && st->repeats ? st->interval / 1000.0 : 0;
}

id timer_m_user_info(id self, SEL _cmd)
{
	(void)_cmd;
	timer_state *st = TS(self);
	return st ? st->user_info : 0;
}

double timer_m_tolerance(id self, SEL _cmd)
{
	(void)_cmd;
	timer_state *st = TS(self);
	return st ? st->tolerance : 0;
}

void timer_m_set_tolerance(id self, SEL _cmd, double v)
{
	(void)_cmd;
	timer_state *st = TS(self);
	if (st)
		st->tolerance = v > 0 ? v : 0;
}

void timer_m_dealloc(id self, SEL _cmd)
{
	timer_state *st = TS(self);
	if (st && st->valid) {   /* never scheduled (a scheduled timer is retained by the loop) */
		st->valid = 0;
		if (st->rl_id)
			rl_cancel(st->rl_id);
		objc_release(st->user_info);
		objc_release(st->target);
	}
	SUPER("NSTimer", self, _cmd);
}

id timer_m_description(id self, SEL _cmd)
{
	(void)_cmd;
	timer_state *st = TS(self);
	char buf[160];
	if (st)
		snprintf(buf, sizeof(buf), "<NSTimer: 0x%08x> fire %.3f s, interval %g, %s", (unsigned)self, fire_ms(st) / 1000.0,
		         st->repeats ? st->interval / 1000.0 : 0.0, st->valid ? "valid" : "invalid");
	else
		snprintf(buf, sizeof(buf), "<NSTimer: 0x%08x>", (unsigned)self);
	return nsstr(buf);
}
