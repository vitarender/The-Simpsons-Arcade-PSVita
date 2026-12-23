/*
 * AVAudioPlayer HLE over the host audio mixer.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio.h"
#include "foundation/runloop.h"
#include "fs/vfs.h"
#include "objc.h"

#define UNSUPPORTED_FILE_TYPE 0x7479703f    /* kAudioFileUnsupportedFileTypeError 'typ?' */
#define FILE_NOT_FOUND (-43)                /* fnfErr */

enum { ST_STOPPED, ST_PLAYING, ST_PAUSED };

/* AudioPlayerCore */
typedef struct {
	audio_stream *stream;       /* the copied bytes; the voice decodes them */
	audio_info info;
	int voice;
	int state;
	double pos0, t0;
	double loops_left;          /* passes still to play after the current one (INFINITY: forever) */
	int loops;
	float vol, pan;
} player_core;

typedef struct player_state {
	struct player_state *next;  /* live players, for the frame source */
	id self;
	player_core *core;
	id data;                    /* retained NSData (-data) */
	id url;                     /* retained NSURL (-url) */
	id delegate;                /* assign, as on iOS */
} player_state;

static player_state *players;
static int ticking;

static double now(void) { return mixer_clock(); }
static double duration(const player_core *c) { return c->info.duration; }

/* ---- the core ------------------------------------------------------------------ */

static player_core *core_new(const uint8_t *bytes, uint32_t n)
{
	player_core *c = calloc(1, sizeof(*c));
	uint8_t *copy = malloc(n ? n : 1);   /* pack memory is not the NSData's to keep */
	if (!c || !copy) {
		free(c);
		free(copy);
		return NULL;
	}
	if (n)
		memcpy(copy, bytes, n);
	c->stream = astream_open(copy, n, 1);
	if (c->stream)
		c->info = *astream_info(c->stream);
	else
		free(copy);
	c->state = ST_STOPPED;
	c->vol = 1;
	c->voice = c->stream ? mixer_voice_new() : 0;
	return c;
}

static void stop_node(player_core *c) { mixer_voice_stop(c->voice); }

static void core_free(player_core *c)
{
	if (!c)
		return;
	stop_node(c);
	mixer_voice_free(c->voice);         /* the stream is the voice's no more */
	astream_close(c->stream);
	free(c);
}

/* passes still to play after the current one, as of now */
static double remaining_loops(const player_core *c)
{
	double d = duration(c);
	if (c->state != ST_PLAYING || !(d > 0))
		return c->loops_left;
	double passes = floor((c->pos0 + (now() - c->t0)) / d);
	return isinf(c->loops_left) ? INFINITY : fmax(0, c->loops_left - passes);
}

static void start_node(player_core *c)
{
	stop_node(c);
	if (!c->stream || c->state != ST_PLAYING)
		return;
	double d = duration(c), abs_pos = c->pos0 + (now() - c->t0);
	double pos = d > 0 ? abs_pos - floor(abs_pos / d) * d : 0;
	double left = remaining_loops(c);
	mixer_voice_update(c->voice, c->vol, c->pan, 1, isinf(left) ? -1 : left > 0x7fffffff ? 0x7fffffff : (int)left);
	mixer_voice_play_stream(c->voice, c->stream, (pos < d ? pos : d) * c->info.sample_rate);
}

/* move the anchor to now: position and remaining passes change together */
static void reanchor(player_core *c)
{
	double d = duration(c), t = now();
	double abs_pos = c->pos0 + (t - c->t0);
	double passes = d > 0 ? floor(abs_pos / d) : 0;
	if (!isinf(c->loops_left))
		c->loops_left = fmax(0, c->loops_left - passes);
	c->pos0 = d > 0 ? abs_pos - passes * d : 0;
	c->t0 = t;
}

static void finished(player_state *st);

static void finish(player_state *st)
{
	player_core *c = st->core;
	c->state = ST_STOPPED;
	c->pos0 = 0;
	stop_node(c);
	finished(st);
}

/* notice a natural end */
static void update(player_state *st)
{
	player_core *c = st->core;
	if (c->state != ST_PLAYING)
		return;
	double d = duration(c);
	if (!(d > 0)) {
		finish(st);
		return;
	}
	double abs_pos = c->pos0 + (now() - c->t0);
	if (!isinf(c->loops_left) && abs_pos >= (c->loops_left + 1) * d)
		finish(st);
}

static double current_time(player_state *st)
{
	player_core *c = st->core;
	update(st);
	if (c->state != ST_PLAYING)
		return c->pos0;
	double d = duration(c), abs_pos = c->pos0 + (now() - c->t0);
	return d > 0 ? abs_pos - floor(abs_pos / d) * d : 0;
}

static void set_current_time(player_state *st, double t)
{
	player_core *c = st->core;
	double d = duration(c);
	if (isnan(t))
		t = 0;
	t = fmax(0, fmin(t, d));
	update(st);
	if (c->state == ST_PLAYING) {
		reanchor(c);
		c->pos0 = t;
		start_node(c);
		update(st);
	} else {
		c->pos0 = t;
	}
}

static void set_number_of_loops(player_state *st, int n)
{
	player_core *c = st->core;
	c->loops = n;
	update(st);
	if (c->state == ST_PLAYING) {
		reanchor(c);
		c->loops_left = c->loops < 0 ? INFINITY : c->loops;   /* counted after the current pass */
		start_node(c);
	}
}

static int play(player_state *st)
{
	player_core *c = st->core;
	if (!c->stream)
		return 0;
	update(st);
	if (c->state == ST_PLAYING)
		return 1;
	if (c->state == ST_STOPPED)
		c->loops_left = c->loops < 0 ? INFINITY : c->loops;
	if (c->pos0 >= duration(c))
		c->pos0 = 0;
	c->state = ST_PLAYING;
	c->t0 = now();
	start_node(c);
	update(st);
	return 1;
}

static void pause_player(player_state *st)
{
	player_core *c = st->core;
	update(st);
	if (c->state != ST_PLAYING)
		return;
	reanchor(c);
	c->state = ST_PAUSED;
	stop_node(c);
}

static void stop_player(player_state *st)
{
	player_core *c = st->core;
	update(st);
	if (c->state == ST_PLAYING)
		reanchor(c);
	c->state = ST_STOPPED;
	stop_node(c);
}

/* ---- delegate callbacks and the frame source ----------------------------------- */

typedef struct { id self, delegate; } finish_post;

static void finished_callout(void *arg)
{
	finish_post *p = arg;
	player_state *st = objc_state(p->self);
	if (st && st->delegate == p->delegate)
		MSG(p->delegate, S("audioPlayerDidFinishPlaying:successfully:"), p->self, 1);
	objc_release(p->self);
	free(p);
}

/* a natural end: audioPlayerDidFinishPlaying:successfully: if a delegate wants it */
static void finished(player_state *st)
{
	id del = st->delegate;
	if (!del || !objc_responds(del, S("audioPlayerDidFinishPlaying:successfully:")))
		return;
	finish_post *p = malloc(sizeof(*p));
	if (!p)
		return;
	p->self = objc_retain(st->self);
	p->delegate = del;
	rl_post(finished_callout, p);
}

static void tick(double now_ms, void *arg)
{
	(void)now_ms;
	(void)arg;
	for (player_state *st = players; st; st = st->next)
		if (st->core && st->core->state == ST_PLAYING)
			update(st);
}

static void list_add(player_state *st)
{
	st->next = players;
	players = st;
	if (!ticking) {
		ticking = 1;
		rl_add_frame_source(tick, NULL);
	}
}

static void list_remove(player_state *st)
{
	for (player_state **pp = &players; *pp; pp = &(*pp)->next)
		if (*pp == st) {
			*pp = st->next;
			break;
		}
	st->next = NULL;
}

/* ---- AVAudioPlayer ------------------------------------------------------------- */

static player_state *ST(id self) { return objc_state(self); }

/* the state of an initialized player, NULL otherwise */
static player_state *P(id self)
{
	player_state *st = ST(self);
	return st && st->core ? st : NULL;
}

static player_state *state_for(id self)
{
	player_state *st = ST(self);
	if (!st) {
		st = calloc(1, sizeof(*st));
		if (!st)
			return NULL;
		st->self = self;
		objc_set_state(self, st, free);
	}
	return st;
}

/* a failed init: an NSOSStatusErrorDomain error through the out-pointer (nil
 * is never written on success: SoundPlayerImpl tests the variable) */
static void init_error(void *err_out, int code)
{
	if (err_out) {
		id e = MSG(CLS("NSError"), S("errorWithDomain:code:userInfo:"), nsstr("NSOSStatusErrorDomain"), code, 0);
		memcpy(err_out, &e, 4);
	}
}

/* both initializers, once the audio bytes are known (the core copies them) */
static id init_player(id self, const uint8_t *bytes, uint32_t n, id data, id url, void *err_out)
{
	player_state *st = state_for(self);
	if (!st) {
		objc_release(self);
		return 0;
	}
	if (st->core) {                     /* a second init */
		core_free(st->core);
		st->core = NULL;
		list_remove(st);
	}
	objc_release(st->data);
	objc_release(st->url);
	st->data = st->url = 0;
	st->core = core_new(bytes, n);
	if (!st->core || !st->core->stream) {
		char key[48];
		snprintf(key, sizeof(key), "avp-bad-%u", (unsigned)n);
		objc_warn_once(key, "avaudioplayer: %u bytes are not audio this port can play; returning nil", (unsigned)n);
		init_error(err_out, UNSUPPORTED_FILE_TYPE);
		objc_release(self);             /* -dealloc frees the core */
		return 0;
	}
	st->data = objc_retain(data);
	st->url = objc_retain(url);
	list_add(st);
	return self;
}

id avp_m_init_with_data(id self, SEL _cmd, id data, void *err_out)
{
	(void)_cmd;
	const uint8_t *bytes = data ? (const uint8_t *)(uintptr_t)MSG(data, S("bytes")) : NULL;
	uint32_t n = bytes ? MSG(data, S("length")) : 0;
	return init_player(self, bytes, n, data, 0, err_out);
}

id avp_m_init_with_url(id self, SEL _cmd, id url, void *err_out)
{
	(void)_cmd;
	const char *raw = url ? nsstr_utf8((id)MSG(url, S("path"))) : NULL;
	char *path = raw ? vfs_normalize(raw) : NULL;
	uint32_t n = 0;
	uint8_t *bytes = path ? vfs_read_all(path, &n) : NULL;
	if (!bytes) {
		objc_warn_once(path ? path : "avp-no-path", "avaudioplayer: initWithContentsOfURL: %s not found; returning nil",
		               path ? path : "(no path)");
		free(path);
		init_error(err_out, FILE_NOT_FOUND);
		objc_release(self);
		return 0;
	}
	free(path);
	id r = init_player(self, bytes, n, 0, url, err_out);
	free(bytes);
	return r;
}

signed char avp_m_prepare(id self, SEL _cmd)
{
	(void)_cmd;
	player_state *st = P(self);
	return st && st->core->stream ? 1 : 0;
}

signed char avp_m_play(id self, SEL _cmd)
{
	(void)_cmd;
	player_state *st = P(self);
	return st ? (signed char)play(st) : 0;
}

void avp_m_pause(id self, SEL _cmd)
{
	(void)_cmd;
	player_state *st = P(self);
	if (st)
		pause_player(st);
}

void avp_m_stop(id self, SEL _cmd)
{
	(void)_cmd;
	player_state *st = P(self);
	if (st)
		stop_player(st);
}

signed char avp_m_is_playing(id self, SEL _cmd)
{
	(void)_cmd;
	player_state *st = P(self);
	if (!st)
		return 0;
	update(st);
	return st->core->state == ST_PLAYING;
}

double avp_m_current_time(id self, SEL _cmd)
{
	(void)_cmd;
	player_state *st = P(self);
	return st ? current_time(st) : 0;
}

void avp_m_set_current_time(id self, SEL _cmd, double t)
{
	(void)_cmd;
	player_state *st = P(self);
	if (st)
		set_current_time(st, t);
}

double avp_m_duration(id self, SEL _cmd)
{
	(void)_cmd;
	player_state *st = P(self);
	return st ? duration(st->core) : 0;
}

int avp_m_number_of_loops(id self, SEL _cmd)
{
	(void)_cmd;
	player_state *st = P(self);
	return st ? st->core->loops : 0;
}

void avp_m_set_number_of_loops(id self, SEL _cmd, int n)
{
	(void)_cmd;
	player_state *st = P(self);
	if (st)
		set_number_of_loops(st, n);
}

float avp_m_volume(id self, SEL _cmd)
{
	(void)_cmd;
	player_state *st = P(self);
	return st ? st->core->vol : 1;
}

void avp_m_set_volume(id self, SEL _cmd, float v)
{
	(void)_cmd;
	player_state *st = P(self);
	if (!st)
		return;
	player_core *c = st->core;
	c->vol = isnan(v) ? 0 : v < 0 ? 0 : v > 1 ? 1 : v;
	mixer_voice_update(c->voice, c->vol, c->pan, 1, MIX_KEEP_LOOPS);
}

float avp_m_pan(id self, SEL _cmd)
{
	(void)_cmd;
	player_state *st = P(self);
	return st ? st->core->pan : 0;
}

void avp_m_set_pan(id self, SEL _cmd, float p)
{
	(void)_cmd;
	player_state *st = P(self);
	if (!st)
		return;
	player_core *c = st->core;
	c->pan = isnan(p) ? 0 : p < -1 ? -1 : p > 1 ? 1 : p;
	mixer_voice_update(c->voice, c->vol, c->pan, 1, MIX_KEEP_LOOPS);
}

unsigned int avp_m_number_of_channels(id self, SEL _cmd)
{
	(void)_cmd;
	player_state *st = P(self);
	return st && st->core->stream ? (unsigned int)st->core->info.channels : 0;
}

id avp_m_delegate(id self, SEL _cmd)
{
	(void)_cmd;
	player_state *st = ST(self);
	return st ? st->delegate : 0;
}

void avp_m_set_delegate(id self, SEL _cmd, id d)
{
	(void)_cmd;
	player_state *st = state_for(self);
	if (st)
		st->delegate = d;
}

id avp_m_data(id self, SEL _cmd)
{
	(void)_cmd;
	player_state *st = ST(self);
	return st ? st->data : 0;
}

id avp_m_url(id self, SEL _cmd)
{
	(void)_cmd;
	player_state *st = ST(self);
	return st ? st->url : 0;
}

void avp_m_dealloc(id self, SEL _cmd)
{
	player_state *st = ST(self);
	if (st) {
		list_remove(st);
		core_free(st->core);
		st->core = NULL;
		objc_release(st->data);
		objc_release(st->url);
		st->data = st->url = 0;
	}
	SUPER("AVAudioPlayer", self, _cmd);
}
