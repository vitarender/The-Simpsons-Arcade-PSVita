/*
 * Host run loop and NSRunLoop HLE.
 */
#include <psp2/kernel/processmgr.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "objc.h"
#include "runloop.h"

#define MAX_ROUNDS 8
#define NEVER 1e300

enum { K_POST, K_TIMER, K_SOURCE };

typedef struct rl_rec {
	uint32_t id, seq;
	int kind;
	double at, interval;
	rl_fn fn;
	void (*tick)(double now_ms, void *arg);
	void *arg;
	int cancelled, firing, reset;
} rl_rec;

typedef struct { rl_rec **v; int n, cap; } rec_list;
typedef struct { uint32_t *v; int n, cap; } id_list;

static rec_list posts, timers, sources, live;
static uint32_t serial;
static int pass_depth;

static void list_add(rec_list *l, rl_rec *r)
{
	if (l->n == l->cap) {
		l->cap = l->cap ? l->cap * 2 : 32;
		l->v = realloc(l->v, l->cap * sizeof(*l->v));
	}
	l->v[l->n++] = r;
}

static int list_remove(rec_list *l, rl_rec *r)
{
	for (int i = 0; i < l->n; i++)
		if (l->v[i] == r) {
			memmove(l->v + i, l->v + i + 1, (l->n - i - 1) * sizeof(*l->v));
			l->n--;
			return 1;
		}
	return 0;
}

static void ids_add(id_list *l, uint32_t v)
{
	if (l->n == l->cap) {
		l->cap = l->cap ? l->cap * 2 : 32;
		l->v = realloc(l->v, l->cap * sizeof(*l->v));
	}
	l->v[l->n++] = v;
}

/* live records by id: a callout may cancel records queued in the same pass,
 * so batches hold ids, never pointers */
static rl_rec *find(uint32_t id)
{
	for (int i = 0; i < live.n; i++)
		if (live.v[i]->id == id)
			return live.v[i];
	return NULL;
}

double rl_now(void) { return (double)sceKernelGetProcessTimeWide() / 1000.0; }

static rl_rec *new_rec(int kind)
{
	rl_rec *r = calloc(1, sizeof(*r));
	r->id = r->seq = ++serial;
	r->kind = kind;
	list_add(&live, r);
	return r;
}

/* the record is finished: it leaves the id registry and is freed */
static void done(rl_rec *r)
{
	list_remove(&live, r);
	free(r);
}

uint32_t rl_post(rl_fn fn, void *arg)
{
	rl_rec *r = new_rec(K_POST);
	r->fn = fn;
	r->arg = arg;
	list_add(&posts, r);
	return r->id;
}

uint32_t rl_add_timer(double fire_at_ms, double interval_ms, rl_fn fn, void *arg)
{
	rl_rec *r = new_rec(K_TIMER);
	r->at = isnan(fire_at_ms) ? NEVER : fire_at_ms;
	r->interval = interval_ms > 0 ? interval_ms : 0;
	r->fn = fn;
	r->arg = arg;
	list_add(&timers, r);
	return r->id;
}

uint32_t rl_after(double ms, rl_fn fn, void *arg) { return rl_add_timer(rl_now() + (ms > 0 ? ms : 0), 0, fn, arg); }

uint32_t rl_add_frame_source(void (*tick)(double now_ms, void *arg), void *arg)
{
	rl_rec *r = new_rec(K_SOURCE);
	r->tick = tick;
	r->arg = arg;
	list_add(&sources, r);
	return r->id;
}

int rl_cancel(uint32_t id)
{
	rl_rec *r = find(id);
	if (!r)
		return 0;
	r->cancelled = 1;
	list_remove(r->kind == K_POST ? &posts : r->kind == K_SOURCE ? &sources : &timers, r);
	if (r->firing)
		list_remove(&live, r);   /* freed when its callout returns */
	else
		done(r);
	return 1;
}

int rl_has(uint32_t id) { return find(id) != NULL; }

double rl_fire_time(uint32_t id)
{
	rl_rec *r = find(id);
	return r && r->kind == K_TIMER ? r->at : -1;
}

int rl_set_fire_time(uint32_t id, double at_ms)
{
	rl_rec *r = find(id);
	if (!r || r->kind != K_TIMER)
		return 0;
	r->at = isnan(at_ms) ? NEVER : at_ms;
	if (r->firing)
		r->reset = 1;
	return 1;
}

double rl_next_due(void)
{
	if (posts.n)
		return rl_now();
	double t = NEVER;
	for (int i = 0; i < timers.n; i++)
		if (!timers.v[i]->firing && timers.v[i]->at < t)
			t = timers.v[i]->at;
	return t;
}

/* ---- delivery ------------------------------------------------------------ */

static void callout(rl_fn fn, void *arg)
{
	uint32_t pool = objc_pool_push();
	fn(arg);
	objc_pool_pop(pool);
}

static void deliver_timer(rl_rec *r)
{
	r->firing = 1;
	r->reset = 0;
	if (r->interval <= 0)
		list_remove(&timers, r);   /* one-shot: removed when delivered */
	callout(r->fn, r->arg);
	r->firing = 0;
	if (r->cancelled) {            /* cancelled during its own callout: already unlisted */
		free(r);
		return;
	}
	if (r->interval <= 0) {
		done(r);
		return;
	}
	if (r->reset) {                /* the callout moved its fire time: keep it */
		r->reset = 0;
		return;
	}
	double iv = r->interval, now = rl_now(), next = r->at + iv;
	if (next <= now) {
		next = r->at + (floor((now - r->at) / iv) + 1) * iv;
		while (next <= now)
			next += iv;
	}
	r->at = next;
}

/* A timer due less than this after the loop turn fires in it: the loop runs
 * on vertical blanks, and the game's 20 Hz tick re-arms a one-shot timer for
 * (50 ms - its own time), which otherwise often lands just after the third
 * blank and waits for the fourth (15 ticks a second). */
#define RL_EARLY_MS 1.0

static int has_due_work(void)
{
	if (posts.n)
		return 1;
	double now = rl_now();
	for (int i = 0; i < timers.n; i++)
		if (!timers.v[i]->firing && timers.v[i]->at <= now + RL_EARLY_MS)
			return 1;
	return 0;
}

static int cmp_due(const void *a, const void *b)
{
	const rl_rec *x = *(rl_rec *const *)a, *y = *(rl_rec *const *)b;
	if (x->at != y->at)
		return x->at < y->at ? -1 : 1;
	return x->seq < y->seq ? -1 : x->seq > y->seq;
}

static void pass(double now_ms, int with_frame)
{
	id_list batch = { 0 };

	/* 1. the posts queued before the pass, in posting order */
	for (int i = 0; i < posts.n; i++)
		ids_add(&batch, posts.v[i]->id);
	posts.n = 0;
	for (int i = 0; i < batch.n; i++) {
		rl_rec *r = find(batch.v[i]);
		if (!r)
			continue;   /* cancelled by an earlier callout of this pass */
		list_remove(&live, r);
		callout(r->fn, r->arg);
		free(r);
	}

	/* 2. due timers, by fire time then creation order, each once */
	batch.n = 0;
	if (timers.n) {
		double now = rl_now();
		rec_list due = { 0 };
		for (int i = 0; i < timers.n; i++)
			if (!timers.v[i]->firing && timers.v[i]->at <= now + RL_EARLY_MS)
				list_add(&due, timers.v[i]);
		if (due.n > 1)
			qsort(due.v, due.n, sizeof(*due.v), cmp_due);
		for (int i = 0; i < due.n; i++)
			ids_add(&batch, due.v[i]->id);
		free(due.v);
		for (int i = 0; i < batch.n; i++) {
			rl_rec *r = find(batch.v[i]);
			if (r && !r->firing)
				deliver_timer(r);
		}
	}

	/* 3. one tick per frame source, in registration order */
	batch.n = 0;
	if (with_frame) {
		for (int i = 0; i < sources.n; i++)
			ids_add(&batch, sources.v[i]->id);
		for (int i = 0; i < batch.n; i++) {
			rl_rec *r = find(batch.v[i]);
			if (!r || r->firing)
				continue;
			r->firing = 1;
			uint32_t pool = objc_pool_push();
			r->tick(now_ms, r->arg);
			objc_pool_pop(pool);
			r->firing = 0;
			if (r->cancelled)
				free(r);
		}
	}
	free(batch.v);
}

void rl_frame(double now_ms)
{
	if (pass_depth)
		return;   /* re-entered from a callout: ignored */
	pass_depth++;
	for (int round = 0; round < MAX_ROUNDS; round++) {
		pass(now_ms, round == 0);
		if (!has_due_work())
			break;
	}
	pass_depth--;
}

/* ---- NSRunLoop -------------------------------------------------------------- */

double ios_cfabsolute_time(void);
void timer_schedule(id timer, id mode);   /* timer.c */

uint32_t hle_NSDefaultRunLoopMode, hle_kCFRunLoopDefaultMode, hle_kCFRunLoopCommonModes;
static id main_loop, default_mode, common_modes;

/* the only modes the main loop ever runs */
int rl_mode_is_active(id mode)
{
	if (!mode)
		return 1;
	const char *m = nsstr_utf8(mode);
	return !m || strcmp(m, "kCFRunLoopDefaultMode") == 0 || strcmp(m, "kCFRunLoopCommonModes") == 0 ||
	       strcmp(m, "NSDefaultRunLoopMode") == 0 || strcmp(m, "NSRunLoopCommonModes") == 0;
}

/* CFAbsoluteTime <-> run loop clock */
double rl_ms_to_absolute(double ms) { return ios_cfabsolute_time() + (ms - rl_now()) / 1000.0; }
double rl_absolute_to_ms(double abs) { return rl_now() + (abs - ios_cfabsolute_time()) * 1000.0; }

id rl_m_main(id self, SEL _cmd) { (void)self; (void)_cmd; return main_loop; }
id rl_m_current_mode(id self, SEL _cmd) { (void)self; (void)_cmd; return default_mode; }

void rl_m_add_timer(id self, SEL _cmd, id timer, id mode)
{
	(void)self;
	(void)_cmd;
	if (timer)
		timer_schedule(timer, mode ? mode : default_mode);
}

id rl_m_limit_date(id self, SEL _cmd, id mode)
{
	(void)self;
	(void)_cmd;
	(void)mode;
	double t = rl_next_due();
	if (t >= NEVER)
		return 0;
	return MSG(CLS("NSDate"), S("dateWithTimeIntervalSinceReferenceDate:"), W_DOUBLE(rl_ms_to_absolute(t)));
}

void rl_m_run(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	objc_warn_once("rl-run", "NSRunLoop: -run returns at once (the frame loop drives the run loop)");
}

void rl_m_nop1(id self, SEL _cmd, id a) { (void)self; (void)_cmd; (void)a; }
void rl_m_nop2(id self, SEL _cmd, id a, id b) { (void)self; (void)_cmd; (void)a; (void)b; }
signed char rl_m_run_mode(id self, SEL _cmd, id mode, id date) { (void)self; (void)_cmd; (void)mode; (void)date; return 0; }

id rl_m_description(id self, SEL _cmd)
{
	(void)_cmd;
	char buf[96];
	snprintf(buf, sizeof(buf), "<NSRunLoop: 0x%08x> (main, kCFRunLoopDefaultMode)", (unsigned)self);
	return nsstr(buf);
}

/* ---- CFRunLoop (cf.js): the main run loop object; secondary loops never run ---- */

id hle_CFRunLoopGetCurrent(void) { return main_loop; }

void hle_CFRunLoopRun(void) { objc_warn_once("cfrlrun", "CFRunLoopRun returns at once (no secondary run loops)"); }

int hle_CFRunLoopRunInMode(id mode, double seconds, signed char return_after)
{
	(void)mode;
	(void)seconds;
	(void)return_after;
	objc_warn_once("cfrlrunmode", "CFRunLoopRunInMode returns kCFRunLoopRunFinished (no secondary run loops)");
	return 1;   /* kCFRunLoopRunFinished */
}

void hle_CFRunLoopStop(id rl) { (void)rl; }
void hle_CFRunLoopAddSource(id rl, id source, id mode) { (void)rl; (void)source; (void)mode; }

id hle_CFRunLoopSourceCreate(void *allocator, int order, void *context)
{
	(void)allocator;
	(void)order;
	(void)context;
	return objc_alloc(CLS("NSObject"));   /* a CF object nobody signals */
}

void runloop_init(void)
{
	main_loop = objc_alloc(CLS("NSRunLoop"));
	objc_make_immortal(main_loop);
	default_mode = nsstr_const("kCFRunLoopDefaultMode");
	common_modes = nsstr_const("kCFRunLoopCommonModes");
	hle_NSDefaultRunLoopMode = hle_kCFRunLoopDefaultMode = default_mode;
	hle_kCFRunLoopCommonModes = common_modes;
}
