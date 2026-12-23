/*
 * GameKit / Game Center offline HLE stubs.
 */
#include <stdint.h>
#include <stdlib.h>

#include "foundation/runloop.h"
#include "log.h"
#include "objc.h"

/* ---- completion handlers, on the next run loop pass (as iOS answers later) ---- */

typedef struct {
	id block;
	int n;
	uint32_t a[2];
} later_call;

static void later_fn(void *arg)
{
	later_call *c = arg;
	if (c->n == 2)
		BLOCK_CALL(c->block, c->a[0], c->a[1]);
	else
		BLOCK_CALL(c->block, c->a[0]);
	objc_release((id)c->a[0]);
	objc_block_release(c->block);
	free(c);
}

/* handler(a0) or handler(a0, a1); a0 is retained until the call */
static void answer(id handler, int n, uint32_t a0, uint32_t a1)
{
	if (!handler)
		return;
	later_call *c = calloc(1, sizeof(*c));
	c->block = objc_block_copy(handler);
	c->n = n;
	c->a[0] = (uint32_t)objc_retain((id)a0);
	c->a[1] = a1;
	rl_post(later_fn, c);
}

static id empty_array(void) { return MSG(CLS("NSArray"), S("array")); }

/* ---- GKLocalPlayer / GKPlayer ---- */

id gk_m_local_player(id cls, SEL _cmd)
{
	(void)_cmd;
	static id player;
	if (!player) {
		player = objc_alloc(cls);
		objc_make_immortal(player);
	}
	return player;
}

void gk_m_authenticate(id self, SEL _cmd, id handler)
{
	(void)self;
	(void)_cmd;
	static int logged;
	if (!logged++)
		tlog("gamekit: the local player is signed in (offline Game Center)");
	answer(handler, 1, 0, 0);       /* error: nil */
}

signed char gk_m_yes(id self, SEL _cmd) { (void)self; (void)_cmd; return 1; }
id gk_m_player_id(id self, SEL _cmd) { (void)self; (void)_cmd; return nsstr_const("G:0000000001"); }
id gk_m_alias(id self, SEL _cmd) { (void)self; (void)_cmd; return nsstr_const("Vita"); }

/* +[GKPlayer loadPlayersForIdentifiers:withCompletionHandler:]: no players */
void gk_m_load_players(id self, SEL _cmd, id ids, id handler)
{
	(void)self;
	(void)_cmd;
	(void)ids;
	answer(handler, 2, (uint32_t)empty_array(), 0);
}

/* ---- GKAchievement ---- */

typedef struct {
	id identifier;
	double percent;
} ach_state;

static void ach_free(void *p)
{
	ach_state *a = p;
	objc_release(a->identifier);
	free(a);
}

static ach_state *ACH(id self)
{
	ach_state *a = objc_state(self);
	if (!a) {
		a = calloc(1, sizeof(*a));
		objc_set_state(self, a, ach_free);
	}
	return a;
}

id gk_m_ach_init_id(id self, SEL _cmd, id identifier)
{
	(void)_cmd;
	self = SUPER("GKAchievement", self, S("init"));
	if (self)
		ACH(self)->identifier = MSG(identifier, S("copy"));
	return self;
}

id gk_m_ach_identifier(id self, SEL _cmd) { (void)_cmd; return ACH(self)->identifier; }
double gk_m_ach_percent(id self, SEL _cmd) { (void)_cmd; return ACH(self)->percent; }
void gk_m_ach_set_percent(id self, SEL _cmd, double p) { (void)_cmd; ACH(self)->percent = p; }
signed char gk_m_ach_completed(id self, SEL _cmd) { (void)_cmd; return ACH(self)->percent >= 100.0; }

/* -reportAchievementWithCompletionHandler:, -[GKScore reportScoreWithCompletionHandler:],
 * +[GKAchievement resetAchievementsWithCompletionHandler:]: done, no error */
void gk_m_report(id self, SEL _cmd, id handler)
{
	(void)self;
	(void)_cmd;
	answer(handler, 1, 0, 0);
}

/* +[GKAchievement loadAchievementsWithCompletionHandler:],
 * -[GKLeaderboard loadScoresWithCompletionHandler:]: nothing earned, no scores */
void gk_m_load_none(id self, SEL _cmd, id handler)
{
	(void)self;
	(void)_cmd;
	answer(handler, 2, (uint32_t)empty_array(), 0);
}

/* ---- GKScore, GKLeaderboard: their settings are kept by nobody ---- */

id gk_m_init_category(id self, SEL _cmd, id category)
{
	(void)_cmd;
	(void)category;
	return SUPER("GKScore", self, S("init"));
}

void gk_m_set_obj(id self, SEL _cmd, id v) { (void)self; (void)_cmd; (void)v; }
void gk_m_set_int(id self, SEL _cmd, int v) { (void)self; (void)_cmd; (void)v; }
void gk_m_set_int64(id self, SEL _cmd, int64_t v) { (void)self; (void)_cmd; (void)v; }
void gk_m_set_range(id self, SEL _cmd, NSRange r) { (void)self; (void)_cmd; (void)r; }

/* ---- GKAchievementViewController, GKLeaderboardViewController ---- */

typedef struct {
	id controller;
	id delegate;
	SEL done;
} finish_call;

static void finish_fn(void *arg)
{
	finish_call *f = arg;
	if (f->delegate && objc_responds(f->delegate, f->done))
		MSG(f->delegate, f->done, f->controller);
	objc_release(f->controller);
	free(f);
}

/* the screen closes as soon as it is shown: its delegate hears so next pass */
static void close_soon(id controller, id delegate, const char *done)
{
	finish_call *f = calloc(1, sizeof(*f));
	f->controller = objc_retain(controller);
	f->delegate = delegate;
	f->done = sel_get(done);
	rl_post(finish_fn, f);
	tlog("gamekit: %s closes at once (no Game Center screens in the port)", object_class_name(controller));
}

void gk_m_set_ach_delegate(id self, SEL _cmd, id d)
{
	(void)_cmd;
	close_soon(self, d, "achievementViewControllerDidFinish:");
}

void gk_m_set_lb_delegate(id self, SEL _cmd, id d)
{
	(void)_cmd;
	close_soon(self, d, "leaderboardViewControllerDidFinish:");
}
