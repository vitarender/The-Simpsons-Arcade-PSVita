/*
 * OpenAL 1.1 HLE over the host audio mixer.
 */
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "audio.h"
#include "objc.h"

enum {
	AL_NO_ERROR = 0, AL_INVALID_NAME = 0xa001, AL_INVALID_ENUM = 0xa002, AL_INVALID_VALUE = 0xa003,
	AL_INVALID_OPERATION = 0xa004, AL_OUT_OF_MEMORY = 0xa005,
	AL_SOURCE_RELATIVE = 0x202, AL_CONE_INNER_ANGLE = 0x1001, AL_CONE_OUTER_ANGLE = 0x1002, AL_PITCH = 0x1003,
	AL_POSITION = 0x1004, AL_DIRECTION = 0x1005, AL_VELOCITY = 0x1006, AL_LOOPING = 0x1007, AL_BUFFER = 0x1009,
	AL_GAIN = 0x100a, AL_MIN_GAIN = 0x100d, AL_MAX_GAIN = 0x100e, AL_SOURCE_STATE = 0x1010,
	AL_INITIAL = 0x1011, AL_PLAYING = 0x1012, AL_PAUSED = 0x1013, AL_STOPPED = 0x1014,
	AL_BUFFERS_QUEUED = 0x1015, AL_BUFFERS_PROCESSED = 0x1016,
	AL_REFERENCE_DISTANCE = 0x1020, AL_ROLLOFF_FACTOR = 0x1021, AL_CONE_OUTER_GAIN = 0x1022, AL_MAX_DISTANCE = 0x1023,
	AL_SEC_OFFSET = 0x1024, AL_SAMPLE_OFFSET = 0x1025, AL_BYTE_OFFSET = 0x1026, AL_SOURCE_TYPE = 0x1027,
	AL_STATIC = 0x1028, AL_STREAMING = 0x1029, AL_UNDETERMINED = 0x1030,
	AL_FORMAT_MONO8 = 0x1100, AL_FORMAT_MONO16 = 0x1101, AL_FORMAT_STEREO8 = 0x1102, AL_FORMAT_STEREO16 = 0x1103,
	AL_FREQUENCY = 0x2001, AL_BITS = 0x2002, AL_CHANNELS = 0x2003, AL_SIZE = 0x2004,
};

typedef struct {
	uint32_t name;
	int channels, bits, freq, size;
	uint32_t frames, frame_bytes;
	double duration;
	int16_t *pcm;               /* s16 copy of the data, NULL when it has no frames */
	int refs;                   /* sources attached */
} al_buffer;

typedef struct al_device {
	struct al_device *next;
	uint32_t pad[3];            /* 16-byte handle */
} al_device;

typedef struct al_context {
	struct al_context *next;
	al_device *device;
	int frozen;                 /* not current: its clock stands still at frozen_at */
	double frozen_at, lost;
	int suspended;
} al_context;

typedef struct {
	uint32_t name;
	al_context *ctx;
	int state;
	al_buffer *buffer;
	double gain, min_gain, max_gain, pitch;
	int looping, relative;
	double position[3], velocity[3], direction[3];
	double ref_distance, rolloff, max_distance;
	double cone_inner, cone_outer, cone_outer_gain;
	double pos0, t0;            /* buffer time pos0 at context time t0 (playing), the position (paused) */
	int has_pending;            /* an offset set while stopped, applied by the next play */
	double pending;
	int voice;                  /* mixer voice */
	/* AL_STREAMING: the queue in order; the first qdone of them are finished */
	int streaming;
	al_buffer *queue[MIX_QUEUE_MAX];
	int qlen, qdone;
} al_source;

/* ---- names: buffers and sources share one counter; sorted (names only grow) */

enum { K_BUFFER = 1, K_SOURCE = 2 };
typedef struct { uint32_t name; int kind; void *obj; } name_rec;

static name_rec *names;
static int nnames, cap_names;
static uint32_t next_name = 1;
static al_device *devices;
static al_context *contexts;
static al_context *current;
static int al_error = AL_NO_ERROR;

static int name_index(uint32_t name)
{
	int lo = 0, hi = nnames - 1;
	while (lo <= hi) {
		int mid = (lo + hi) / 2;
		if (names[mid].name == name)
			return mid;
		if (names[mid].name < name)
			lo = mid + 1;
		else
			hi = mid - 1;
	}
	return -1;
}

static int name_add(uint32_t name, int kind, void *obj)
{
	if (nnames == cap_names) {
		int cap = cap_names ? cap_names * 2 : 256;
		name_rec *grown = realloc(names, cap * sizeof(*names));
		if (!grown)
			return 0;
		names = grown;
		cap_names = cap;
	}
	names[nnames++] = (name_rec){ name, kind, obj };
	return 1;
}

static void name_remove(uint32_t name)
{
	int i = name_index(name);
	if (i >= 0) {
		memmove(names + i, names + i + 1, (nnames - i - 1) * sizeof(*names));
		nnames--;
	}
}

static void *lookup(uint32_t name, int kind)
{
	int i = name_index(name);
	return i >= 0 && names[i].kind == kind ? names[i].obj : NULL;
}

static void set_error(int e)
{
	if (al_error == AL_NO_ERROR)
		al_error = e;
}

/* ---- the backend: mixer voices ------------------------------------------ */

/* mixParams(): effective gain and stereo pan (OpenAL default distance model) */
static void mix_params(const al_source *s, double *gain_out, double *pan_out)
{
	double gain = s->gain, pan = 0;
	const al_buffer *b = s->buffer;
	if (b && b->channels == 1) {
		double x = s->position[0], y = s->position[1], z = s->position[2];
		double dist = sqrt(x * x + y * y + z * z);
		double ref = s->ref_distance, roll = s->rolloff;
		if (roll > 0 && ref > 0) {
			double hi = ref > s->max_distance ? ref : s->max_distance;
			double d = dist > ref ? dist : ref;
			if (d > hi)
				d = hi;
			gain *= ref / (ref + roll * (d - ref));
		}
		double h = sqrt(x * x + z * z);
		pan = h > 0 ? x / h : 0;
	}
	gain = gain > s->min_gain ? gain : s->min_gain;
	*gain_out = gain < s->max_gain ? gain : s->max_gain;
	*pan_out = pan < -1 ? -1 : pan > 1 ? 1 : pan;
}

/* push loop/pitch/gain/pan to the voice */
static void be_update(al_source *s)
{
	double gain, pan;
	mix_params(s, &gain, &pan);
	mixer_voice_update(s->voice, (float)gain, (float)pan, (float)s->pitch, s->looping ? -1 : 0);
}

static void be_stop(al_source *s) { mixer_voice_stop(s->voice); }

/* start the source's buffer at `offset` seconds of buffer time */
static void be_start(al_source *s, double offset)
{
	al_buffer *b = s->buffer;
	if (!b || !b->pcm) {
		be_stop(s);
		return;
	}
	be_update(s);
	if (!(offset > 0))
		offset = 0;
	if (offset > b->duration)
		offset = b->duration;
	mixer_voice_play_pcm(s->voice, b->pcm, b->frames, b->channels, (uint32_t)b->freq, offset * b->freq);
}

/* ---- clocks: a context's time stands still while it is not current ------- */

static double ctx_now(const al_context *c) { return (c->frozen ? c->frozen_at : mixer_clock()) - c->lost; }

static void settle(al_source *s);
static double position(al_source *s);

static int ctx_sources(al_context *c, al_source ***out)
{
	int n = 0;
	al_source **v = malloc((nnames ? nnames : 1) * sizeof(*v));
	if (!v)
		return 0;
	for (int i = 0; i < nnames; i++)
		if (names[i].kind == K_SOURCE && ((al_source *)names[i].obj)->ctx == c)
			v[n++] = names[i].obj;
	*out = v;
	return n;
}

static void detach(al_context *c)
{
	if (!c || c->frozen)
		return;
	al_source **v = NULL;
	int n = ctx_sources(c, &v);
	for (int i = 0; i < n; i++)
		settle(v[i]);
	c->frozen_at = mixer_clock();
	c->frozen = 1;
	for (int i = 0; i < n; i++)
		if (v[i]->state == AL_PLAYING) {
			if (v[i]->streaming)
				mixer_voice_pause(v[i]->voice, 1);
			else
				be_stop(v[i]);
		}
	free(v);
}

static void attach(al_context *c)
{
	if (!c || !c->frozen)
		return;
	c->lost += mixer_clock() - c->frozen_at;
	c->frozen = 0;
	al_source **v = NULL;
	int n = ctx_sources(c, &v);
	for (int i = 0; i < n; i++)
		if (v[i]->state == AL_PLAYING) {
			if (v[i]->streaming)
				mixer_voice_pause(v[i]->voice, 0);
			else
				be_start(v[i], position(v[i]));
		}
	free(v);
}

/* ---- the source model ---------------------------------------------------- */

static al_source *new_source(al_context *c)
{
	al_source *s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	s->name = next_name++;
	s->ctx = c;
	s->state = AL_INITIAL;
	s->gain = 1;
	s->max_gain = 1;
	s->pitch = 1;
	s->ref_distance = 1;
	s->rolloff = 1;
	s->max_distance = FLT_MAX;
	s->cone_inner = s->cone_outer = 360;
	s->voice = mixer_voice_new();
	return s;
}

/* ---- streaming sources -------------------------------------------------- */

/* the voice's finished buffers into qdone; a voice that ran dry stops the source */
static void stream_sync(al_source *s)
{
	if (s->state != AL_PLAYING && s->state != AL_PAUSED)
		return;
	s->qdone += mixer_voice_queue_done(s->voice);
	if (s->qdone > s->qlen)
		s->qdone = s->qlen;
	if (s->state == AL_PLAYING && !mixer_voice_playing(s->voice)) {
		s->state = AL_STOPPED;
		s->qdone = s->qlen;
	}
}

static void stream_play(al_source *s)
{
	if (s->state == AL_PAUSED) {
		mixer_voice_pause(s->voice, 0);
		s->state = AL_PLAYING;
		return;
	}
	/* from the start of the queue */
	s->qdone = 0;
	al_buffer *first = s->qlen ? s->queue[0] : NULL;
	mixer_voice_queue_start(s->voice, first ? first->channels : 1, first ? (uint32_t)first->freq : MIX_RATE);
	for (int i = 0; i < s->qlen; i++)
		mixer_voice_queue_add(s->voice, s->queue[i]->pcm, s->queue[i]->frames);
	be_update(s);
	mixer_voice_queue_go(s->voice);
	s->state = AL_PLAYING;
	if (!mixer_voice_playing(s->voice)) {
		s->state = AL_STOPPED;
		s->qdone = s->qlen;
	}
}

static void stream_clear(al_source *s)
{
	for (int i = 0; i < s->qlen; i++)
		s->queue[i]->refs--;
	s->qlen = s->qdone = 0;
	s->streaming = 0;
}

/* bring a playing source up to date with the clock (end of buffer, loops) */
static void settle(al_source *s)
{
	if (s->streaming) {
		stream_sync(s);
		return;
	}
	if (s->state != AL_PLAYING)
		return;
	double dur = s->buffer ? s->buffer->duration : 0;
	double now = ctx_now(s->ctx);
	if (now < s->t0)
		return;
	double p = s->pos0 + (now - s->t0) * s->pitch;
	if (s->looping && dur > 0) {
		if (p >= dur) {
			s->pos0 = fmod(p, dur);
			s->t0 = now;
		}
	} else if (p >= dur) {
		s->state = AL_STOPPED;
		s->pos0 = 0;
		s->has_pending = 0;
		be_stop(s);
	}
}

/* playback position in seconds of buffer time (0 unless playing or paused) */
static double position(al_source *s)
{
	settle(s);
	if (s->streaming)
		return 0;
	if (s->state == AL_PLAYING) {
		double now = ctx_now(s->ctx);
		double p = s->pos0 + (now > s->t0 ? now - s->t0 : 0) * s->pitch;
		double dur = s->buffer ? s->buffer->duration : 0;
		return s->looping && dur > 0 ? fmod(p, dur) : p < dur ? p : dur;
	}
	return s->state == AL_PAUSED ? s->pos0 : 0;
}

static void start_at(al_source *s, double offset)
{
	s->state = AL_PLAYING;
	s->pos0 = offset;
	s->t0 = ctx_now(s->ctx);
	s->has_pending = 0;
	if (!s->ctx->frozen)
		be_start(s, offset);
	settle(s);                          /* a zero-length remainder stops at once */
}

static void play(al_source *s)
{
	if (s->streaming) {
		stream_sync(s);
		stream_play(s);
		return;
	}
	if (!s->buffer || !s->buffer->frames) {
		be_stop(s);
		s->state = AL_STOPPED;
		s->pos0 = 0;
		s->has_pending = 0;
		return;
	}
	settle(s);
	if (s->state == AL_PAUSED) {
		start_at(s, s->pos0);
		return;
	}
	/* a playing source restarts from the beginning; a pending offset applies otherwise */
	double off = s->state == AL_PLAYING ? 0 : s->has_pending ? s->pending : 0;
	start_at(s, off < s->buffer->duration ? off : s->buffer->duration);
}

static void stop(al_source *s)
{
	be_stop(s);
	if (s->streaming)
		s->qdone = s->qlen;
	if (s->state != AL_INITIAL)
		s->state = AL_STOPPED;
	s->pos0 = 0;
	s->has_pending = 0;
}

static void pause_source(al_source *s)
{
	settle(s);
	if (s->state != AL_PLAYING)
		return;
	if (s->streaming) {
		mixer_voice_pause(s->voice, 1);
		s->state = AL_PAUSED;
		return;
	}
	s->pos0 = position(s);
	s->state = AL_PAUSED;
	be_stop(s);
}

static void rewind_source(al_source *s)
{
	be_stop(s);
	s->qdone = 0;
	s->state = AL_INITIAL;
	s->pos0 = 0;
	s->has_pending = 0;
}

/* re-anchor the clock model before pitch or looping change */
static void rebase(al_source *s)
{
	settle(s);
	if (s->state == AL_PLAYING && ctx_now(s->ctx) >= s->t0) {
		s->pos0 = position(s);
		s->t0 = ctx_now(s->ctx);
	}
}

/* AL_*_OFFSET: immediate on a playing/paused source (out of range ->
 * AL_INVALID_VALUE, playback unchanged), else applied by the next play */
static void seek(al_source *s, double seconds)
{
	if (!(seconds >= 0) || !isfinite(seconds)) {
		set_error(AL_INVALID_VALUE);
		return;
	}
	settle(s);
	if (s->state == AL_PLAYING || s->state == AL_PAUSED) {
		if (!s->buffer || seconds >= s->buffer->duration) {
			set_error(AL_INVALID_VALUE);
			return;
		}
		s->pos0 = seconds;
		if (s->state == AL_PAUSED)
			return;
		s->t0 = ctx_now(s->ctx);
		if (!s->ctx->frozen)
			be_start(s, seconds);
	} else {
		s->pending = seconds;
		s->has_pending = 1;
	}
}

/* a source of the current context, or NULL with the AL error set */
static al_source *src(uint32_t name)
{
	if (!current) {
		set_error(AL_INVALID_OPERATION);
		return NULL;
	}
	al_source *s = lookup(name, K_SOURCE);
	if (!s || s->ctx != current) {
		set_error(AL_INVALID_NAME);
		return NULL;
	}
	return s;
}

static al_buffer *buf(uint32_t name)
{
	al_buffer *b = lookup(name, K_BUFFER);
	if (!b)
		set_error(AL_INVALID_NAME);
	return b;
}

/* ---- setters, shared by the float and integer entry points ----------------- */

static void set_int(al_source *s, int p, int v);

/* JavaScript's Math.trunc for the integer setters (out of range: invalid) */
static int trunc_int(double v)
{
	return isfinite(v) && v > -2147483649.0 && v < 2147483648.0 ? (int)v : INT32_MIN;
}

static void set_float(al_source *s, int p, double v)
{
	switch (p) {
	case AL_GAIN:
		if (!(v >= 0)) { set_error(AL_INVALID_VALUE); return; }
		s->gain = v;
		break;
	case AL_MIN_GAIN:
		if (!(v >= 0 && v <= 1)) { set_error(AL_INVALID_VALUE); return; }
		s->min_gain = v;
		break;
	case AL_MAX_GAIN:
		if (!(v >= 0 && v <= 1)) { set_error(AL_INVALID_VALUE); return; }
		s->max_gain = v;
		break;
	case AL_PITCH:
		if (!(v > 0) || !isfinite(v)) { set_error(AL_INVALID_VALUE); return; }
		rebase(s);
		s->pitch = v;
		break;
	case AL_REFERENCE_DISTANCE:
		if (!(v >= 0)) { set_error(AL_INVALID_VALUE); return; }
		s->ref_distance = v;
		break;
	case AL_ROLLOFF_FACTOR:
		if (!(v >= 0)) { set_error(AL_INVALID_VALUE); return; }
		s->rolloff = v;
		break;
	case AL_MAX_DISTANCE:
		if (!(v >= 0)) { set_error(AL_INVALID_VALUE); return; }
		s->max_distance = v;
		break;
	case AL_CONE_INNER_ANGLE:
		if (!(v >= 0 && v <= 360)) { set_error(AL_INVALID_VALUE); return; }
		s->cone_inner = v;
		break;
	case AL_CONE_OUTER_ANGLE:
		if (!(v >= 0 && v <= 360)) { set_error(AL_INVALID_VALUE); return; }
		s->cone_outer = v;
		break;
	case AL_CONE_OUTER_GAIN:
		if (!(v >= 0 && v <= 1)) { set_error(AL_INVALID_VALUE); return; }
		s->cone_outer_gain = v;
		break;
	case AL_SEC_OFFSET:
		seek(s, v);
		return;
	case AL_SAMPLE_OFFSET:
		seek(s, s->buffer ? v / s->buffer->freq : v);
		return;
	case AL_BYTE_OFFSET:
		seek(s, s->buffer ? floor(v / s->buffer->frame_bytes) / s->buffer->freq : v);
		return;
	case AL_LOOPING: case AL_SOURCE_RELATIVE: case AL_BUFFER: case AL_SOURCE_STATE:
		set_int(s, p, trunc_int(v));
		return;
	default:
		set_error(AL_INVALID_ENUM);
		return;
	}
	be_update(s);
}

static void set_int(al_source *s, int p, int v)
{
	switch (p) {
	case AL_LOOPING:
		if (v != 0 && v != 1) { set_error(AL_INVALID_VALUE); return; }
		rebase(s);
		s->looping = v == 1;
		break;
	case AL_SOURCE_RELATIVE:
		if (v != 0 && v != 1) { set_error(AL_INVALID_VALUE); return; }
		s->relative = v == 1;
		break;
	case AL_BUFFER: {
		settle(s);
		if (s->state == AL_PLAYING || s->state == AL_PAUSED) { set_error(AL_INVALID_OPERATION); return; }
		al_buffer *b = v ? lookup((uint32_t)v, K_BUFFER) : NULL;
		if (v && !b) { set_error(AL_INVALID_VALUE); return; }
		if (s->streaming)
			stream_clear(s);
		if (s->buffer)
			s->buffer->refs--;
		s->buffer = b;
		if (b)
			b->refs++;
		break;
	}
	case AL_SOURCE_STATE: case AL_SOURCE_TYPE: case AL_BUFFERS_QUEUED: case AL_BUFFERS_PROCESSED:
		set_error(AL_INVALID_OPERATION);
		return;
	case AL_SEC_OFFSET: case AL_SAMPLE_OFFSET: case AL_BYTE_OFFSET:
	case AL_GAIN: case AL_MIN_GAIN: case AL_MAX_GAIN: case AL_PITCH:
	case AL_REFERENCE_DISTANCE: case AL_ROLLOFF_FACTOR: case AL_MAX_DISTANCE:
	case AL_CONE_INNER_ANGLE: case AL_CONE_OUTER_ANGLE: case AL_CONE_OUTER_GAIN:
		set_float(s, p, v);
		return;
	default:
		set_error(AL_INVALID_ENUM);
		return;
	}
	be_update(s);
}

static void set_vec(al_source *s, int p, double x, double y, double z)
{
	double *dst;
	if (!(isfinite(x) && isfinite(y) && isfinite(z))) {
		set_error(AL_INVALID_VALUE);
		return;
	}
	if (p == AL_POSITION)
		dst = s->position;
	else if (p == AL_VELOCITY)
		dst = s->velocity;
	else if (p == AL_DIRECTION)
		dst = s->direction;
	else {
		set_error(AL_INVALID_ENUM);
		return;
	}
	dst[0] = x;
	dst[1] = y;
	dst[2] = z;
	be_update(s);
}

/* getProp(): a source property as a number; 0 for an invalid enum */
static int get_prop(al_source *s, int p, int as_int, double *out)
{
	al_buffer *b = s->buffer;
	double t;
	switch (p) {
	case AL_SOURCE_STATE: settle(s); *out = s->state; return 1;
	case AL_BUFFER: *out = b ? b->name : 0; return 1;
	case AL_LOOPING: *out = s->looping; return 1;
	case AL_SOURCE_RELATIVE: *out = s->relative; return 1;
	case AL_SOURCE_TYPE: *out = s->streaming ? AL_STREAMING : b ? AL_STATIC : AL_UNDETERMINED; return 1;
	case AL_BUFFERS_QUEUED: *out = s->streaming ? s->qlen : b ? 1 : 0; return 1;
	case AL_BUFFERS_PROCESSED:
		settle(s);
		if (s->streaming)
			*out = s->state == AL_INITIAL ? 0 : s->qdone;
		else
			*out = b && s->state == AL_STOPPED ? 1 : 0;
		return 1;
	case AL_SEC_OFFSET: t = position(s); *out = as_int ? floor(t) : t; return 1;
	case AL_SAMPLE_OFFSET: t = b ? position(s) * b->freq : 0; *out = as_int ? floor(t) : t; return 1;
	case AL_BYTE_OFFSET: *out = b ? floor(position(s) * b->freq) * b->frame_bytes : 0; return 1;
	case AL_GAIN: *out = s->gain; return 1;
	case AL_MIN_GAIN: *out = s->min_gain; return 1;
	case AL_MAX_GAIN: *out = s->max_gain; return 1;
	case AL_PITCH: *out = s->pitch; return 1;
	case AL_REFERENCE_DISTANCE: *out = s->ref_distance; return 1;
	case AL_ROLLOFF_FACTOR: *out = s->rolloff; return 1;
	case AL_MAX_DISTANCE: *out = s->max_distance; return 1;
	case AL_CONE_INNER_ANGLE: *out = s->cone_inner; return 1;
	case AL_CONE_OUTER_ANGLE: *out = s->cone_outer; return 1;
	case AL_CONE_OUTER_GAIN: *out = s->cone_outer_gain; return 1;
	default: return 0;
	}
}

static void delete_source(al_source *s)
{
	mixer_voice_free(s->voice);
	stream_clear(s);
	if (s->buffer)
		s->buffer->refs--;
	name_remove(s->name);
	free(s);
}

/* ---- alc ------------------------------------------------------------------ */

static al_device *find_device(void *h)
{
	for (al_device *d = devices; d; d = d->next)
		if (d == h)
			return d;
	return NULL;
}

static al_context *find_context(void *h)
{
	for (al_context *c = contexts; c; c = c->next)
		if (c == h)
			return c;
	return NULL;
}

static void destroy_context(al_context *c)
{
	al_source **v = NULL;
	int n = ctx_sources(c, &v);
	for (int i = 0; i < n; i++)
		delete_source(v[i]);
	free(v);
	if (current == c)
		current = NULL;
	for (al_context **pp = &contexts; *pp; pp = &(*pp)->next)
		if (*pp == c) {
			*pp = c->next;
			break;
		}
	free(c);
}

void *hle_alcOpenDevice(void *devicename)
{
	(void)devicename;
	al_device *d = calloc(1, sizeof(*d));
	if (!d)
		return NULL;
	d->next = devices;
	devices = d;
	mixer_voice_free(mixer_voice_new());   /* starts the mixer thread now, not at the first sound */
	return d;
}

signed char hle_alcCloseDevice(void *h)
{
	al_device *d = find_device(h);
	if (!d)
		return 0;
	for (al_context *c = contexts, *next; c; c = next) {
		next = c->next;
		if (c->device == d)
			destroy_context(c);
	}
	for (al_device **pp = &devices; *pp; pp = &(*pp)->next)
		if (*pp == d) {
			*pp = d->next;
			break;
		}
	free(d);
	return 1;
}

void *hle_alcCreateContext(void *h, void *attrs)
{
	(void)attrs;
	al_device *d = find_device(h);
	if (!d)
		return NULL;
	al_context *c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;
	c->device = d;
	c->frozen = 1;                      /* not current yet */
	c->frozen_at = mixer_clock();
	c->next = contexts;
	contexts = c;
	return c;
}

void hle_alcDestroyContext(void *h)
{
	al_context *c = find_context(h);
	if (c)
		destroy_context(c);
}

signed char hle_alcMakeContextCurrent(void *h)
{
	al_context *c = h ? find_context(h) : NULL;
	if (h && !c)
		return 0;
	if (c != current) {
		detach(current);
		attach(c);
		current = c;
	}
	return 1;
}

void hle_alcSuspendContext(void *h)
{
	al_context *c = find_context(h);
	if (c)
		c->suspended = 1;
}

void hle_alcProcessContext(void *h)
{
	al_context *c = find_context(h);
	if (c)
		c->suspended = 0;
}

/* ---- errors --------------------------------------------------------------- */

int hle_alGetError(void)
{
	int e = al_error;
	al_error = AL_NO_ERROR;
	return e;
}

/* ---- buffers -------------------------------------------------------------- */

void hle_alGenBuffers(int n, void *p)
{
	uint32_t *out = p;
	if (n < 0 || (n > 0 && !out)) {
		set_error(AL_INVALID_VALUE);
		return;
	}
	for (int i = 0; i < n; i++) {
		al_buffer *b = calloc(1, sizeof(*b));
		if (!b || !name_add(next_name, K_BUFFER, b)) {
			free(b);
			set_error(AL_OUT_OF_MEMORY);
			return;
		}
		b->name = next_name++;
		b->channels = 1;
		b->bits = 16;
		b->freq = 44100;
		b->frame_bytes = 2;
		out[i] = b->name;
	}
}

void hle_alDeleteBuffers(int n, void *p)
{
	const uint32_t *in = p;
	if (n < 0 || (n > 0 && !in)) {
		set_error(AL_INVALID_VALUE);
		return;
	}
	for (int i = 0; i < n; i++) {
		if (!in[i])
			continue;
		al_buffer *b = lookup(in[i], K_BUFFER);
		if (!b) {
			set_error(AL_INVALID_NAME);
			return;
		}
		if (b->refs > 0) {
			set_error(AL_INVALID_OPERATION);
			objc_warn_once("openal:delbuf", "openal: alDeleteBuffers(%u) while attached to a source", (unsigned)in[i]);
			return;
		}
	}
	for (int i = 0; i < n; i++) {
		al_buffer *b = in[i] ? lookup(in[i], K_BUFFER) : NULL;
		if (!b)
			continue;                   /* a name listed twice */
		mixer_forget_pcm(b->pcm);
		free(b->pcm);
		name_remove(b->name);
		free(b);
	}
}

void hle_alBufferData(unsigned int name, int format, void *data, int size, int freq)
{
	al_buffer *b = buf(name);
	if (!b)
		return;
	int channels, bits;
	switch (format) {
	case AL_FORMAT_MONO8: channels = 1; bits = 8; break;
	case AL_FORMAT_MONO16: channels = 1; bits = 16; break;
	case AL_FORMAT_STEREO8: channels = 2; bits = 8; break;
	case AL_FORMAT_STEREO16: channels = 2; bits = 16; break;
	default: set_error(AL_INVALID_ENUM); return;
	}
	if (size < 0 || freq < 1) {
		set_error(AL_INVALID_VALUE);
		return;
	}
	if (b->refs > 0) {
		set_error(AL_INVALID_OPERATION);
		return;
	}
	uint32_t frame_bytes = channels * bits / 8;
	uint32_t frames = (uint32_t)size / frame_bytes;
	/* the data is copied now: the game frees its PCM right after the call */
	int16_t *pcm = NULL;
	if (frames) {
		size_t n = (size_t)frames * channels;
		pcm = malloc(n * sizeof(int16_t));
		if (!pcm) {
			set_error(AL_OUT_OF_MEMORY);
			return;
		}
		if (!data)
			memset(pcm, 0, n * sizeof(int16_t));
		else if (bits == 16)
			memcpy(pcm, data, n * sizeof(int16_t));
		else
			for (size_t i = 0; i < n; i++)
				pcm[i] = (int16_t)((((const uint8_t *)data)[i] - 128) * 256);
	}
	mixer_forget_pcm(b->pcm);
	free(b->pcm);
	b->pcm = pcm;
	b->channels = channels;
	b->bits = bits;
	b->freq = freq;
	b->size = size;
	b->frames = frames;
	b->frame_bytes = frame_bytes;
	b->duration = (double)frames / freq;
}

void hle_alGetBufferi(unsigned int name, int p, void *out)
{
	al_buffer *b = buf(name);
	if (!b)
		return;
	if (!out) {
		set_error(AL_INVALID_VALUE);
		return;
	}
	int v;
	switch (p) {
	case AL_FREQUENCY: v = b->freq; break;
	case AL_BITS: v = b->bits; break;
	case AL_CHANNELS: v = b->channels; break;
	case AL_SIZE: v = b->size; break;
	default: set_error(AL_INVALID_ENUM); return;
	}
	memcpy(out, &v, 4);
}

/* ---- sources -------------------------------------------------------------- */

void hle_alGenSources(int n, void *p)
{
	uint32_t *out = p;
	if (!current) {
		set_error(AL_INVALID_OPERATION);
		return;
	}
	if (n < 0 || (n > 0 && !out)) {
		set_error(AL_INVALID_VALUE);
		return;
	}
	for (int i = 0; i < n; i++) {
		al_source *s = new_source(current);
		if (!s || !name_add(s->name, K_SOURCE, s)) {
			if (s)
				mixer_voice_free(s->voice);
			free(s);
			set_error(AL_OUT_OF_MEMORY);
			return;
		}
		out[i] = s->name;
	}
}

void hle_alDeleteSources(int n, void *p)
{
	const uint32_t *in = p;
	if (!current) {
		set_error(AL_INVALID_OPERATION);
		return;
	}
	if (n < 0 || (n > 0 && !in)) {
		set_error(AL_INVALID_VALUE);
		return;
	}
	for (int i = 0; i < n; i++) {
		al_source *s = lookup(in[i], K_SOURCE);
		if (!s || s->ctx != current) {
			set_error(AL_INVALID_NAME);
			return;
		}
	}
	for (int i = 0; i < n; i++) {
		al_source *s = lookup(in[i], K_SOURCE);
		if (s)
			delete_source(s);
	}
}

void hle_alSourcei(unsigned int name, int p, int v)
{
	al_source *s = src(name);
	if (s)
		set_int(s, p, v);
}

void hle_alSourcef(unsigned int name, int p, float v)
{
	al_source *s = src(name);
	if (s)
		set_float(s, p, v);
}

void hle_alSource3f(unsigned int name, int p, float x, float y, float z)
{
	al_source *s = src(name);
	if (s)
		set_vec(s, p, x, y, z);
}

/* JavaScript's ToInt32 (m.w32 of an integral number) */
static int32_t to_int32(double v)
{
	double m = fmod(v, 4294967296.0);
	if (m < 0)
		m += 4294967296.0;
	return (int32_t)(uint32_t)m;
}

void hle_alGetSourcei(unsigned int name, int p, void *out)
{
	al_source *s = src(name);
	double v;
	if (!s)
		return;
	if (!out) {
		set_error(AL_INVALID_VALUE);
		return;
	}
	if (!get_prop(s, p, 1, &v)) {
		set_error(AL_INVALID_ENUM);
		return;
	}
	int32_t w;
	if (v == floor(v))
		w = to_int32(v);
	else
		w = (int32_t)(v < 2147483647.0 ? (v > -2147483648.0 ? v : -2147483648.0) : 2147483647.0);
	memcpy(out, &w, 4);
}

void hle_alGetSourcef(unsigned int name, int p, void *out)
{
	al_source *s = src(name);
	double v;
	if (!s)
		return;
	if (!out) {
		set_error(AL_INVALID_VALUE);
		return;
	}
	if (p == AL_BUFFER || !get_prop(s, p, 0, &v)) {
		set_error(AL_INVALID_ENUM);
		return;
	}
	float f = (float)v;
	memcpy(out, &f, 4);
}

void hle_alSourcePlay(unsigned int name)
{
	al_source *s = src(name);
	if (s)
		play(s);
}

void hle_alSourceStop(unsigned int name)
{
	al_source *s = src(name);
	if (s)
		stop(s);
}

void hle_alSourcePause(unsigned int name)
{
	al_source *s = src(name);
	if (s)
		pause_source(s);
}

void hle_alSourceRewind(unsigned int name)
{
	al_source *s = src(name);
	if (s)
		rewind_source(s);
}

void hle_alSourceQueueBuffers(unsigned int name, int n, const uint32_t *names)
{
	al_source *s = src(name);
	if (!s)
		return;
	if (n < 0 || (n && !names)) {
		set_error(AL_INVALID_VALUE);
		return;
	}
	if (s->buffer) {                    /* a static source cannot take a queue */
		set_error(AL_INVALID_OPERATION);
		return;
	}
	for (int i = 0; i < n; i++)
		if (!lookup(names[i], K_BUFFER)) {
			set_error(AL_INVALID_NAME);
			return;
		}
	if (s->qlen + n > MIX_QUEUE_MAX) {
		set_error(AL_INVALID_OPERATION);
		return;
	}
	settle(s);
	s->streaming = 1;
	for (int i = 0; i < n; i++) {
		al_buffer *b = lookup(names[i], K_BUFFER);
		b->refs++;
		s->queue[s->qlen++] = b;
		if (s->state == AL_PLAYING || s->state == AL_PAUSED)
			mixer_voice_queue_add(s->voice, b->pcm, b->frames);
	}
}

void hle_alSourceUnqueueBuffers(unsigned int name, int n, uint32_t *names)
{
	al_source *s = src(name);
	if (!s)
		return;
	if (n < 0 || (n && !names)) {
		set_error(AL_INVALID_VALUE);
		return;
	}
	settle(s);
	int done = s->state == AL_INITIAL ? 0 : s->qdone;
	if (n > done || !s->streaming) {
		if (n)
			set_error(AL_INVALID_VALUE);
		return;
	}
	for (int i = 0; i < n; i++) {
		names[i] = s->queue[i]->name;
		s->queue[i]->refs--;
	}
	memmove(s->queue, s->queue + n, (s->qlen - n) * sizeof(s->queue[0]));
	s->qlen -= n;
	s->qdone -= n;
}

void *hle_alcGetCurrentContext(void) { return current; }

int hle_alcGetError(void *device) { (void)device; return 0; }
