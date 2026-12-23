/*
 * NSThread, performSelector helpers, and libdispatch HLE.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs/vfs.h"
#include "objc.h"
#include "runloop.h"

int rl_mode_is_active(id mode);
double ios_cfabsolute_time(void);

/* ---- performs ---------------------------------------------------------------- */

typedef struct perform {
	uint32_t rl_id;
	id target, arg;
	SEL sel;
	int delayed;             /* a delayed perform not started yet: cancelable */
	struct perform *next;
} perform;

static perform *delayed;     /* delayed performs not started */

static void unlink_delayed(perform *p)
{
	for (perform **q = &delayed; *q; q = &(*q)->next)
		if (*q == p) {
			*q = p->next;
			return;
		}
}

static void perform_run(void *a)
{
	perform *p = a;
	if (p->delayed) {
		p->delayed = 0;
		unlink_delayed(p);   /* running: no longer cancelable */
	}
	MSG(p->target, p->sel, p->arg);
	objc_release(p->arg);
	objc_release(p->target);
	free(p);
}

static perform *new_perform(id target, SEL sel, id arg)
{
	perform *p = calloc(1, sizeof(*p));
	p->target = objc_retain(target);
	p->arg = objc_retain(arg);
	p->sel = sel;
	return p;
}

static void after_delay(id target, SEL sel, id arg, double secs)
{
	perform *p = new_perform(target, sel, arg);
	p->delayed = 1;
	p->next = delayed;
	delayed = p;
	p->rl_id = rl_after(secs > 0 ? secs * 1000.0 : 0, perform_run, p);
}

static void on_main_thread(id target, SEL sel, id arg) { rl_post(perform_run, new_perform(target, sel, arg)); }

/* the modes array of the *inModes: / modes: variants: true when one of them runs */
static int runs_in(id modes)
{
	if (!modes)
		return 1;
	uint32_t n = MSG(modes, S("count"));
	for (uint32_t i = 0; i < n; i++)
		if (rl_mode_is_active(MSG(modes, S("objectAtIndex:"), i)))
			return 1;
	return 0;
}

static void cancel_where(id target, SEL sel, id arg, int match_all)
{
	perform **q = &delayed;
	while (*q) {
		perform *p = *q;
		int match = p->target == target;
		if (match && !match_all) {
			match = strcmp(sel_name(p->sel), sel_name(sel)) == 0 &&
			        (arg == p->arg || (arg && p->arg && (MSG(arg, S("isEqual:"), p->arg) & 0xff)));
		}
		if (!match) {
			q = &p->next;
			continue;
		}
		*q = p->next;
		rl_cancel(p->rl_id);
		objc_release(p->arg);
		objc_release(p->target);
		free(p);
	}
}

void th_m_after_delay(id self, SEL _cmd, SEL sel, id arg, double secs) { (void)_cmd; after_delay(self, sel, arg, secs); }

void th_m_after_delay_modes(id self, SEL _cmd, SEL sel, id arg, double secs, id modes)
{
	(void)_cmd;
	if (runs_in(modes))
		after_delay(self, sel, arg, secs);
}

void th_m_cancel_target(id cls, SEL _cmd, id target) { (void)cls; (void)_cmd; cancel_where(target, 0, 0, 1); }
void th_m_cancel(id cls, SEL _cmd, id target, SEL sel, id arg) { (void)cls; (void)_cmd; cancel_where(target, sel, arg, 0); }

void th_m_on_main(id self, SEL _cmd, SEL sel, id arg, signed char wait)
{
	(void)_cmd;
	if (wait)
		MSG(self, sel, arg);
	else
		on_main_thread(self, sel, arg);
}

void th_m_on_main_modes(id self, SEL _cmd, SEL sel, id arg, signed char wait, id modes)
{
	(void)_cmd;
	if (wait)
		MSG(self, sel, arg);
	else if (runs_in(modes))
		on_main_thread(self, sel, arg);
}

static id main_thread, process_info;

static void other_thread(SEL sel)
{
	char key[160];
	snprintf(key, sizeof(key), "perform-thread:%s", sel_name(sel));
	objc_warn_once(key, "performSelector:%s onThread: a thread that never runs (threads are not emulated); dropped", sel_name(sel));
}

void th_m_on_thread(id self, SEL _cmd, SEL sel, id thread, id arg, signed char wait)
{
	(void)_cmd;
	if (thread != main_thread)
		other_thread(sel);
	else if (wait)
		MSG(self, sel, arg);
	else
		on_main_thread(self, sel, arg);
}

void th_m_on_thread_modes(id self, SEL _cmd, SEL sel, id thread, id arg, signed char wait, id modes)
{
	(void)_cmd;
	if (thread != main_thread)
		other_thread(sel);
	else if (wait)
		MSG(self, sel, arg);
	else if (runs_in(modes))
		on_main_thread(self, sel, arg);
}

/* no background threads: the method runs later on the main thread */
void th_m_in_background(id self, SEL _cmd, SEL sel, id arg)
{
	(void)_cmd;
	char key[160];
	snprintf(key, sizeof(key), "perform-bg:%s", sel_name(sel));
	objc_warn_once(key, "performSelectorInBackground:%s runs on the main run loop (threads are not emulated)", sel_name(sel));
	on_main_thread(self, sel, arg);
}

/* ---- NSThread ---------------------------------------------------------------------- */

typedef struct {
	id name, dict;
	const char *entry;
	double priority;
	int cancelled;
} thread_state;

static thread_state *TS(id t)
{
	thread_state *st = objc_state(t);
	if (!st) {
		st = calloc(1, sizeof(*st));
		st->priority = 0.5;
		objc_set_state(t, st, free);
	}
	return st;
}

static void not_started(const char *what)
{
	char key[160];
	snprintf(key, sizeof(key), "thread-%s", what);
	objc_warn_once(key, "NSThread: %s: secondary threads are not emulated; the thread never runs", what);
}

id th_m_current(id cls, SEL _cmd) { (void)cls; (void)_cmd; return main_thread; }
signed char th_m_yes(id cls, SEL _cmd) { (void)cls; (void)_cmd; return 1; }
signed char th_m_no(id cls, SEL _cmd) { (void)cls; (void)_cmd; return 0; }
void th_m_sleep_interval(id cls, SEL _cmd, double secs) { (void)cls; (void)_cmd; (void)secs; }
void th_m_sleep_date(id cls, SEL _cmd, id date) { (void)cls; (void)_cmd; (void)date; }
void th_m_exit(id cls, SEL _cmd) { (void)cls; (void)_cmd; objc_warn_once("thread-exit", "NSThread +exit on the main thread ignored"); }
double th_m_class_priority(id cls, SEL _cmd) { (void)cls; (void)_cmd; return 0.5; }
signed char th_m_set_class_priority(id cls, SEL _cmd, double p) { (void)cls; (void)_cmd; (void)p; return 1; }

void threads_detach(SEL sel, id target, id object);
int threads_is_main(void);

/* backed by a real Vita thread (sys/threads.c) */
void th_m_detach(id cls, SEL _cmd, SEL sel, id target, id arg)
{
	(void)cls;
	(void)_cmd;
	threads_detach(sel, target, arg);
}

signed char th_m_is_main_class(id cls, SEL _cmd) { (void)cls; (void)_cmd; return (signed char)threads_is_main(); }

id th_m_init(id self, SEL _cmd) { (void)_cmd; TS(self); return self; }

id th_m_init_target(id self, SEL _cmd, id target, SEL sel, id arg)
{
	(void)_cmd;
	(void)target;
	(void)arg;
	TS(self)->entry = sel_name(sel);
	return self;
}

void th_m_start(id self, SEL _cmd)
{
	(void)_cmd;
	char what[128];
	snprintf(what, sizeof(what), "-start (%s)", TS(self)->entry ? TS(self)->entry : "main");
	not_started(what);
}

void th_m_main(id self, SEL _cmd) { (void)self; (void)_cmd; }
void th_m_cancel_thread(id self, SEL _cmd) { (void)_cmd; TS(self)->cancelled = 1; }
signed char th_m_is_cancelled(id self, SEL _cmd) { (void)_cmd; return (signed char)TS(self)->cancelled; }
signed char th_m_is_main(id self, SEL _cmd) { (void)_cmd; return self == main_thread; }
signed char th_m_is_finished(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
id th_m_name(id self, SEL _cmd) { (void)_cmd; return TS(self)->name ? TS(self)->name : nsstr_const(""); }

void th_m_set_name(id self, SEL _cmd, id name)
{
	(void)_cmd;
	thread_state *st = TS(self);
	id old = st->name;
	st->name = name ? MSG(name, S("copy")) : 0;
	objc_release(old);
}

id th_m_dictionary(id self, SEL _cmd)
{
	(void)_cmd;
	thread_state *st = TS(self);
	if (!st->dict)
		st->dict = objc_retain(MSG(CLS("NSMutableDictionary"), S("dictionary")));
	return st->dict;
}

unsigned int th_m_stack_size(id self, SEL _cmd) { (void)_cmd; return self == main_thread ? 1u << 20 : 512u << 10; }
void th_m_set_stack_size(id self, SEL _cmd, unsigned int n) { (void)self; (void)_cmd; (void)n; }
double th_m_priority(id self, SEL _cmd) { (void)_cmd; return TS(self)->priority; }
void th_m_set_priority(id self, SEL _cmd, double p) { (void)_cmd; TS(self)->priority = p; }

void th_m_dealloc(id self, SEL _cmd)
{
	thread_state *st = objc_state(self);
	if (st) {
		objc_release(st->name);
		objc_release(st->dict);
	}
	SUPER("NSThread", self, _cmd);
}

id th_m_description(id self, SEL _cmd)
{
	(void)_cmd;
	const char *name = nsstr_utf8(TS(self)->name);
	char buf[160];
	snprintf(buf, sizeof(buf), "<NSThread: 0x%08x>{name = %s, num = %d}", (unsigned)self, name ? name : "(null)",
	         self == main_thread ? 1 : 2);
	return nsstr(buf);
}

/* ---- NSProcessInfo ------------------------------------------------------------------ */

#define PID 1593
static double start_ms;
static unsigned unique_serial;

id pi_m_process_info(id cls, SEL _cmd) { (void)cls; (void)_cmd; return process_info; }
id pi_m_process_name(id self, SEL _cmd) { (void)self; (void)_cmd; return nsstr_const(APP_EXECUTABLE); }
void pi_m_set_process_name(id self, SEL _cmd, id name) { (void)self; (void)_cmd; (void)name; }
int pi_m_pid(id self, SEL _cmd) { (void)self; (void)_cmd; return PID; }

id pi_m_unique_string(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	char buf[96];
	unsigned r[8];
	for (int i = 0; i < 8; i++)
		r[i] = (unsigned)rand() & 0xffff;
	unique_serial++;
	uint64_t stamp = (uint64_t)((ios_cfabsolute_time() + 978307200.0) * 1000.0) + unique_serial;
	snprintf(buf, sizeof(buf), "%04X%04X-%04X-4%03X-%X%03X-%04X%04X%04X-%d-%016llX", r[0], r[1], r[2], r[3] & 0xfff,
	         8 + (r[4] & 3), (r[4] >> 4) & 0xfff, r[5], r[6], r[7], PID, (unsigned long long)stamp);
	return nsstr(buf);
}

id pi_m_arguments(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return MSG(CLS("NSArray"), S("arrayWithObject:"), nsstr_const(IOS_EXECUTABLE));
}

id pi_m_environment(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	static const char *const kv[][2] = {
		{ "HOME", IOS_HOME }, { "CFFIXED_USER_HOME", IOS_HOME }, { "TMPDIR", IOS_HOME "/tmp/" },
		{ "PATH", "/usr/bin:/bin:/usr/sbin:/sbin" }, { "USER", "mobile" }, { "LOGNAME", "mobile" }, { "SHELL", "/bin/sh" },
	};
	id d = MSG(CLS("NSMutableDictionary"), S("dictionary"));
	for (unsigned i = 0; i < sizeof(kv) / sizeof(kv[0]); i++)
		MSG(d, S("setObject:forKey:"), nsstr_const(kv[i][1]), nsstr_const(kv[i][0]));
	return d;
}

id pi_m_host_name(id self, SEL _cmd) { (void)self; (void)_cmd; return nsstr_const("localhost"); }
unsigned int pi_m_os(id self, SEL _cmd) { (void)self; (void)_cmd; return 5; }   /* NSMACHOperatingSystem */
id pi_m_os_name(id self, SEL _cmd) { (void)self; (void)_cmd; return nsstr_const("NSMACHOperatingSystem"); }
id pi_m_os_version(id self, SEL _cmd) { (void)self; (void)_cmd; return nsstr_const("Version 7.1.2 (Build 11D257)"); }
unsigned int pi_m_processors(id self, SEL _cmd) { (void)self; (void)_cmd; return 2; }
uint64_t pi_m_memory(id self, SEL _cmd) { (void)self; (void)_cmd; return 1015808000ull; }   /* iPhone 5: 969 MiB reported */
double pi_m_uptime(id self, SEL _cmd) { (void)self; (void)_cmd; return 3600.0 + (rl_now() - start_ms) / 1000.0; }

/* ---- dispatch (libsystem.js) ------------------------------------------------------- */

typedef struct sem { int32_t count; struct sem *next; } sem;
static sem *sems;
static uint32_t queues[8][16];   /* fake global queue objects, by identifier */

void *hle_dispatch_get_global_queue(int identifier, unsigned int flags)
{
	(void)flags;
	return queues[(unsigned)(identifier + 2) & 7];   /* HIGH 2, DEFAULT 0, LOW -2, BACKGROUND -32768 */
}

void *hle_dispatch_semaphore_create(int value)
{
	if (value < 0)
		return NULL;
	sem *s = calloc(1, 16);
	s->count = value;
	s->next = sems;
	sems = s;
	return s;
}

static sem *find_sem(void *p)
{
	for (sem *s = sems; s; s = s->next)
		if (s == p)
			return s;
	return NULL;
}

int hle_dispatch_semaphore_signal(void *p)
{
	sem *s = find_sem(p);
	if (s)
		s->count++;
	return 0;   /* no waiter woken */
}

/* dispatch_semaphore_wait(sema, dispatch_time_t timeout) */
int hle_dispatch_semaphore_wait(void *p, uint64_t timeout)
{
	sem *s = find_sem(p);
	if (s && s->count > 0) {
		s->count--;
		return 0;
	}
	if (timeout == 0)
		return 49;   /* DISPATCH_TIME_NOW: KERN_OPERATION_TIMED_OUT */
	/* nobody else can signal on the single guest thread: treat as signalled */
	objc_warn_once("semwait", "dispatch_semaphore_wait would block forever; continuing");
	return 0;
}

void hle_dispatch_release(void *p)
{
	for (sem **q = &sems; *q; q = &(*q)->next)
		if (*q == p) {
			sem *s = *q;
			*q = s->next;
			free(s);
			return;
		}
}

static void run_block(void *a)
{
	id b = (id)(uintptr_t)a;
	BLOCK_CALL(b);
	objc_block_release(b);
}

/* dispatch_async(queue, block): copy the block (usually on the caller's
 * stack) and run it later as a run loop callout */
void hle_dispatch_async(void *queue, id block)
{
	(void)queue;
	rl_post(run_block, (void *)(uintptr_t)objc_block_copy(block));
}

void thread_init(void)
{
	main_thread = objc_alloc(CLS("NSThread"));
	objc_make_immortal(main_thread);
	TS(main_thread);
	process_info = objc_alloc(CLS("NSProcessInfo"));
	objc_make_immortal(process_info);
	start_ms = rl_now();
}
