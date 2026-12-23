/*
 * NSNotification and NSNotificationCenter HLE.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "objc.h"

/* ---- NSNotification: name (copied), object, userInfo (retained) ---- */

typedef struct { id name, object, user_info; } note_state;

static id note_init(id n, id name, id object, id user_info)
{
	note_state *st = calloc(1, sizeof(*st));
	st->name = name ? MSG(name, S("copy")) : 0;
	st->object = objc_retain(object);
	st->user_info = objc_retain(user_info);
	objc_set_state(n, st, free);
	return n;
}

static note_state *NS(id n)
{
	static note_state none;
	note_state *st = objc_state(n);
	return st ? st : &none;
}

id note_m_with_name(id cls, SEL _cmd, id name, id object)
{
	(void)_cmd;
	return objc_autorelease(note_init(objc_alloc(cls), name, object, 0));
}

id note_m_with_name_info(id cls, SEL _cmd, id name, id object, id user_info)
{
	(void)_cmd;
	return objc_autorelease(note_init(objc_alloc(cls), name, object, user_info));
}

id note_m_init(id self, SEL _cmd, id name, id object, id user_info) { (void)_cmd; return note_init(self, name, object, user_info); }
id note_m_name(id self, SEL _cmd) { (void)_cmd; return NS(self)->name; }
id note_m_object(id self, SEL _cmd) { (void)_cmd; return NS(self)->object; }
id note_m_user_info(id self, SEL _cmd) { (void)_cmd; return NS(self)->user_info; }
id note_m_copy(id self, SEL _cmd, void *zone) { (void)_cmd; (void)zone; return objc_retain(self); }

void note_m_dealloc(id self, SEL _cmd)
{
	note_state *st = objc_state(self);
	if (st) {
		objc_release(st->name);
		objc_release(st->object);
		objc_release(st->user_info);
	}
	SUPER("NSNotification", self, _cmd);
}

id note_m_description(id self, SEL _cmd)
{
	(void)_cmd;
	note_state *st = NS(self);
	const char *name = nsstr_utf8(st->name);
	char buf[256];
	if (st->object)
		snprintf(buf, sizeof(buf), "NSConcreteNotification 0x%08x {name = %s; object = 0x%08x}", (unsigned)self,
		         name ? name : "(null)", (unsigned)st->object);
	else
		snprintf(buf, sizeof(buf), "NSConcreteNotification 0x%08x {name = %s}", (unsigned)self, name ? name : "(null)");
	return nsstr(buf);
}

/* ---- block observer tokens: their state holds the block copy ---- */

typedef struct { id block; } token_state;

static void token_free(void *p)
{
	token_state *st = p;
	objc_block_release(st->block);
	free(st);
}

/* ---- NSNotificationCenter ---- */

typedef struct {
	id observer;   /* or the token of a block observer */
	SEL sel;
	char *name;    /* NULL: every name */
	id object;     /* 0: every sender */
	id block;
	int token;     /* the center holds a reference to the observer token */
	int removed;
	int refs;      /* 1 while registered, +1 while a delivery holds it */
} observer;

typedef struct { observer **v; int n, cap; } center_state;

static id center;

static center_state *CS(id c)
{
	center_state *st = objc_state(c);
	if (!st) {
		st = calloc(1, sizeof(*st));
		objc_set_state(c, st, NULL);   /* the default center is immortal */
	}
	return st;
}

static void obs_unref(observer *o)
{
	if (--o->refs == 0) {
		free(o->name);
		free(o);
	}
}

static void add_observer(center_state *st, observer *o)
{
	if (st->n == st->cap) {
		st->cap = st->cap ? st->cap * 2 : 16;
		st->v = realloc(st->v, st->cap * sizeof(*st->v));
	}
	o->refs = 1;
	st->v[st->n++] = o;
}

typedef int (*obs_pred)(const observer *o, id who, const char *name, id object);

static void remove_where(center_state *st, obs_pred pred, id who, const char *name, id object)
{
	int k = 0;
	for (int i = 0; i < st->n; i++) {
		observer *o = st->v[i];
		if (!pred(o, who, name, object)) {
			st->v[k++] = o;
			continue;
		}
		o->removed = 1;
		if (o->token)
			objc_release(o->observer);
		obs_unref(o);
	}
	st->n = k;
}

static int same_observer(const observer *o, id who, const char *name, id object)
{
	(void)name;
	(void)object;
	return o->observer == who;
}

static int same_registration(const observer *o, id who, const char *name, id object)
{
	return o->observer == who && (!name || (o->name && strcmp(o->name, name) == 0)) && (!object || o->object == object);
}

static void deliver(id c, id note)
{
	center_state *st = CS(c);
	if (!st->n)
		return;
	note_state *ns = objc_state(note);
	id name_obj = ns ? ns->name : MSG(note, S("name"));
	id object = ns ? ns->object : MSG(note, S("object"));
	const char *name = nsstr_utf8(name_obj);
	/* the observers that match when the post starts */
	int n = 0;
	observer **list = malloc((st->n + 1) * sizeof(*list));
	for (int i = 0; i < st->n; i++) {
		observer *o = st->v[i];
		if ((!o->name || (name && strcmp(o->name, name) == 0)) && (!o->object || o->object == object)) {
			o->refs++;
			list[n++] = o;
		}
	}
	for (int i = 0; i < n; i++) {
		observer *o = list[i];
		if (!o->removed) {
			if (o->block) {
				BLOCK_CALL(o->block, note);
			} else if (!object_class(o->observer)) {
				char key[48];
				snprintf(key, sizeof(key), "nc-dead:%08x", (unsigned)o->observer);
				objc_warn_once(key, "NSNotificationCenter: observer 0x%08x of %s was freed without removing itself; dropped",
				               (unsigned)o->observer, name ? name : "?");
				remove_where(st, same_observer, o->observer, NULL, 0);
			} else {
				MSG(o->observer, o->sel, note);
			}
		}
		obs_unref(o);
	}
	free(list);
}

static void post(id c, id name, id object, id user_info)
{
	if (!name) {
		objc_warn_once("nc-nilname", "NSNotificationCenter: post with a nil name ignored");
		return;
	}
	id note = note_init(objc_alloc(CLS("NSNotification")), name, object, user_info);
	deliver(c, note);
	objc_release(note);
}

id nc_m_default(id cls, SEL _cmd) { (void)cls; (void)_cmd; return center; }
id nc_m_init(id self, SEL _cmd) { (void)_cmd; CS(self); return self; }

void nc_m_add(id self, SEL _cmd, id who, SEL sel, id name, id object)
{
	(void)_cmd;
	if (!who || !sel)
		return;
	observer *o = calloc(1, sizeof(*o));
	o->observer = who;
	o->sel = sel;
	const char *n = name ? nsstr_utf8(name) : NULL;
	o->name = n ? strdup(n) : NULL;
	o->object = object;
	add_observer(CS(self), o);
}

id nc_m_add_block(id self, SEL _cmd, id name, id object, id queue, id block)
{
	(void)_cmd;
	(void)queue;
	if (!block)
		return 0;
	id token = objc_alloc(CLS("__NSObserver"));   /* +1: held by the center */
	token_state *ts = calloc(1, sizeof(*ts));
	ts->block = objc_block_copy(block);
	objc_set_state(token, ts, token_free);
	observer *o = calloc(1, sizeof(*o));
	o->observer = token;
	const char *n = name ? nsstr_utf8(name) : NULL;
	o->name = n ? strdup(n) : NULL;
	o->object = object;
	o->block = ts->block;
	o->token = 1;
	add_observer(CS(self), o);
	return objc_autorelease(objc_retain(token));
}

void nc_m_remove(id self, SEL _cmd, id who)
{
	(void)_cmd;
	if (who)
		remove_where(CS(self), same_observer, who, NULL, 0);
}

void nc_m_remove_name(id self, SEL _cmd, id who, id name, id object)
{
	(void)_cmd;
	if (!who)
		return;
	const char *n = name ? nsstr_utf8(name) : NULL;
	char *copy = n ? strdup(n) : NULL;   /* the string may go away during the removal */
	remove_where(CS(self), same_registration, who, copy, object);
	free(copy);
}

void nc_m_post(id self, SEL _cmd, id note)
{
	(void)_cmd;
	if (!note)
		return;
	objc_retain(note);
	deliver(self, note);
	objc_release(note);
}

void nc_m_post_name(id self, SEL _cmd, id name, id object) { (void)_cmd; post(self, name, object, 0); }
void nc_m_post_name_info(id self, SEL _cmd, id name, id object, id user_info) { (void)_cmd; post(self, name, object, user_info); }

/* for other modules: post on the default center */
void notify_post(const char *name, id object, id user_info) { post(center, nsstr_const(name), object, user_info); }

void notifications_init(void)
{
	center = objc_alloc(CLS("NSNotificationCenter"));
	objc_make_immortal(center);
	CS(center);
}
