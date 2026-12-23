/*
 * CoreAudio RemoteIO AudioUnit HLE.
 */
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio.h"
#include "imports.h"
#include "log.h"
#include "objc.h"

#define FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

enum {
	/* AudioComponentDescription */
	TYPE_OUTPUT = FOURCC('a', 'u', 'o', 'u'),
	SUB_REMOTE_IO = FOURCC('r', 'i', 'o', 'c'),
	SUB_VOICE_IO = FOURCC('v', 'p', 'i', 'o'),
	MANUFACTURER_APPLE = FOURCC('a', 'p', 'p', 'l'),
	FORMAT_LPCM = FOURCC('l', 'p', 'c', 'm'),
	/* AudioUnit properties and scopes */
	PROP_SAMPLE_RATE = 2, PROP_STREAM_FORMAT = 8, PROP_ELEMENT_COUNT = 11, PROP_LATENCY = 12,
	PROP_MAX_FRAMES = 14, PROP_RENDER_CALLBACK = 23, PROP_SHOULD_ALLOCATE = 51,
	PROP_IS_RUNNING = 2001, PROP_ENABLE_IO = 2003, PROP_INPUT_CALLBACK = 2005,
	SCOPE_GLOBAL = 0, SCOPE_INPUT = 1, SCOPE_OUTPUT = 2,
	/* AudioStreamBasicDescription.mFormatFlags */
	FLAG_FLOAT = 1, FLAG_BIG_ENDIAN = 2, FLAG_SIGNED = 4, FLAG_PACKED = 8, FLAG_ALIGNED_HIGH = 16,
	FLAG_NON_INTERLEAVED = 32, FRACTION_SHIFT = 7, FRACTION_MASK = 0x3f << 7,
	/* render action flags, AudioTimeStamp.mFlags */
	ACTION_OUTPUT_IS_SILENCE = 1 << 4,
	TS_SAMPLE_TIME = 1, TS_HOST_TIME = 2, TS_RATE_SCALAR = 4,
	/* OSStatus */
	ERR_PARAM = -50, ERR_MEM_FULL = -108,
	ERR_INVALID_PROPERTY = -10879, ERR_INVALID_ELEMENT = -10877, ERR_FORMAT_NOT_SUPPORTED = -10868,
	ERR_UNINITIALIZED = -10867, ERR_INVALID_SCOPE = -10866, ERR_INVALID_PROPERTY_VALUE = -10851,
};

#define COMPONENT_MAGIC 0x41434d50   /* 'ACMP' */
#define UNIT_MAGIC 0x52494f55        /* 'RIOU' */
#define DEFAULT_MAX_FRAMES 1156      /* MaximumFramesPerSlice by default (Apple QA1606) */
#define MAX_FRAMES_LIMIT 16384
#define MIN_SLICE 16
#define MAX_BUFFERS 8                /* channels of a client format */

/* AudioStreamBasicDescription: 40 bytes, Float64 mSampleRate at 0 (only
 * 4-byte aligned on iOS) */
typedef struct {
	double sample_rate;
	uint32_t format_id, flags, bytes_per_packet, frames_per_packet, bytes_per_frame, channels, bits, reserved;
} asbd;

/* how to read one sample of a client format */
typedef struct {
	int is_float, is_signed, big_endian, high;
	uint32_t bytes;             /* its container */
	uint32_t bits;              /* significant bits */
	float scale;                /* integer value -> s16 scale */
} sample_fmt;

/* the AudioComponent handles: opaque to the game */
typedef struct {
	uint32_t magic, subtype;
	const char *name;
} au_component;

static const au_component components[] = {
	{ COMPONENT_MAGIC, SUB_REMOTE_IO, "RemoteIO" },
	{ COMPONENT_MAGIC, SUB_VOICE_IO, "VoiceProcessingIO" },
};
#define NCOMPONENTS ((int)(sizeof(components) / sizeof(components[0])))

typedef struct au_unit {
	struct au_unit *next;
	uint32_t magic;
	const au_component *component;
	int initialized, running;
	uint32_t proc, refcon;          /* AURenderCallbackStruct: guest code and its argument */
	uint32_t in_proc, in_refcon;    /* the input callback: recorded only */
	asbd client;                    /* input scope of the output element: what the callback renders */
	asbd hw_out;                    /* output scope of the output element (hardware side): recorded */
	asbd mic_hw, mic_client;        /* the input element's scopes: recorded */
	uint32_t max_frames;
	uint32_t enable_io[2];          /* per element: 0 output (on), 1 input (off) */
	int dirty;                      /* a property changed during a render */
	int rendering;
	/* set up by prepare() on the game thread; the render uses nothing else */
	asbd fmt;
	sample_fmt sf;
	uint32_t slice;                 /* frames per callback */
	uint32_t nbufs, buf_bytes, buf_room;
	uint8_t *mem;                   /* nbufs buffers of buf_room bytes */
	float *chunk;                   /* the last slice, stereo, s16 scale */
	uint32_t chunk_len, chunk_pos;
	uint64_t step;                  /* client frames per output frame, 32.32 */
	uint32_t frac;
	float s0[2], s1[2];
	double sample_time;
	/* counted by the render, reported by the game thread */
	uint32_t failures;
	int last_status;
} au_unit;

static au_unit *units;
static SceKernelLwMutexWork lock;
static int lock_ready;
static volatile int nrunning;   /* started units: the mixer thread skips the lock when 0 */

static void lock_units(void) { sceKernelLockLwMutex(&lock, 1, NULL); }
static void unlock_units(void) { sceKernelUnlockLwMutex(&lock, 1); }

void audiounit_setup(void)
{
	if (lock_ready)
		return;
	sceKernelCreateLwMutex(&lock, "audiounit", 2 /* recursive */, 0, NULL);
	lock_ready = 1;
}

/* under the lock: the unit of a guest handle, NULL when it is not one */
static au_unit *find_unit(void *ref)
{
	for (au_unit *u = units; u; u = u->next)
		if (u == ref)
			return u;
	return NULL;
}

static void fourcc_str(uint32_t id, char out[5])
{
	for (int k = 0; k < 4; k++) {
		char ch = (char)(id >> (24 - 8 * k));
		out[k] = ch >= 32 && ch < 127 ? ch : '?';
	}
	out[4] = 0;
}

/* ---- formats ----------------------------------------------------------------- */

static void read_asbd(const void *p, asbd *f)
{
	uint32_t w[8];
	memcpy(&f->sample_rate, p, 8);
	memcpy(w, (const uint8_t *)p + 8, 32);
	f->format_id = w[0];
	f->flags = w[1];
	f->bytes_per_packet = w[2];
	f->frames_per_packet = w[3];
	f->bytes_per_frame = w[4];
	f->channels = w[5];
	f->bits = w[6];
	f->reserved = w[7];
}

static void write_asbd(void *p, const asbd *f)
{
	uint32_t w[8] = { f->format_id, f->flags, f->bytes_per_packet, f->frames_per_packet, f->bytes_per_frame,
		f->channels, f->bits, f->reserved };
	memcpy(p, &f->sample_rate, 8);
	memcpy((uint8_t *)p + 8, w, 32);
}

/* RemoteIO's default: the hardware rate, interleaved stereo s16 */
static void default_format(asbd *f)
{
	memset(f, 0, sizeof(*f));
	f->sample_rate = AUDIO_HW_RATE;
	f->format_id = FORMAT_LPCM;
	f->flags = FLAG_SIGNED | FLAG_PACKED;
	f->bytes_per_packet = f->bytes_per_frame = 4;
	f->frames_per_packet = 1;
	f->channels = 2;
	f->bits = 16;
}

/* bytes of one sample's container */
static uint32_t sample_bytes(const asbd *f)
{
	if (f->flags & FLAG_NON_INTERLEAVED)
		return f->bytes_per_frame;
	return f->channels ? f->bytes_per_frame / f->channels : 0;
}

/* 0 when the render callback can deliver f, else the OSStatus */
static int check_client(const asbd *f)
{
	uint32_t ch = f->channels, sb = sample_bytes(f), frac = (f->flags & FRACTION_MASK) >> FRACTION_SHIFT;
	if (f->format_id != FORMAT_LPCM)
		return ERR_FORMAT_NOT_SUPPORTED;
	if (ch < 1 || ch > MAX_BUFFERS || f->frames_per_packet != 1 || !f->bytes_per_frame ||
	    f->bytes_per_packet != f->bytes_per_frame)
		return ERR_FORMAT_NOT_SUPPORTED;
	if (!(f->flags & FLAG_NON_INTERLEAVED) && f->bytes_per_frame % ch)
		return ERR_FORMAT_NOT_SUPPORTED;
	if (f->flags & FLAG_FLOAT)
		return (f->bits == 32 && sb == 4) || (f->bits == 64 && sb == 8) ? 0 : ERR_FORMAT_NOT_SUPPORTED;
	return f->bits >= 8 && f->bits <= 32 && sb >= (f->bits + 7) / 8 && sb <= 4 && frac < f->bits ? 0
	                                                                                             : ERR_FORMAT_NOT_SUPPORTED;
}

static void make_sample_fmt(const asbd *f, sample_fmt *s)
{
	uint32_t frac = (f->flags & FRACTION_MASK) >> FRACTION_SHIFT;
	s->is_float = (f->flags & FLAG_FLOAT) != 0;
	s->is_signed = (f->flags & FLAG_SIGNED) != 0;
	s->big_endian = (f->flags & FLAG_BIG_ENDIAN) != 0;
	s->high = (f->flags & FLAG_ALIGNED_HIGH) != 0;
	s->bytes = sample_bytes(f);
	s->bits = f->bits;
	/* 8.24 fixed point: 1.0 is 2^24; plain integers: full scale is 2^(bits - 1) */
	s->scale = s->is_float ? 32768.0f : (float)ldexp(32768.0, -(int)(frac ? frac : f->bits - 1));
}

/* one sample as s16 scale */
static float read_sample(const sample_fmt *s, const uint8_t *p)
{
	if (s->is_float) {
		uint64_t u = 0;
		for (uint32_t k = 0; k < s->bytes; k++)
			u |= (uint64_t)p[s->big_endian ? s->bytes - 1 - k : k] << (8 * k);
		if (s->bytes == 8) {
			double d;
			memcpy(&d, &u, 8);
			return (float)(d * 32768.0);
		}
		uint32_t u32 = (uint32_t)u;
		float x;
		memcpy(&x, &u32, 4);
		return x * 32768.0f;
	}
	uint32_t u = 0;
	for (uint32_t k = 0; k < s->bytes; k++)
		u |= (uint32_t)p[s->big_endian ? s->bytes - 1 - k : k] << (8 * k);
	/* the sample's bits at the top of a word, then shifted down with its sign */
	uint32_t top = s->high || s->bits == 8 * s->bytes ? u << (32 - 8 * s->bytes) : u << (32 - s->bits);
	int32_t v = s->is_signed ? (int32_t)top >> (32 - s->bits)
	                         : (int32_t)((top >> (32 - s->bits)) - (1u << (s->bits - 1)));
	return (float)v * s->scale;
}

/* the format of (scope, element); NULL with *err set when there is none */
static asbd *format_slot(au_unit *u, unsigned int scope, unsigned int element, int *err)
{
	*err = 0;
	if (scope > SCOPE_OUTPUT) {
		*err = ERR_INVALID_SCOPE;
		return NULL;
	}
	if (element == 0)
		return scope == SCOPE_OUTPUT ? &u->hw_out : &u->client;
	if (element == 1)
		return scope == SCOPE_INPUT ? &u->mic_hw : &u->mic_client;
	*err = ERR_INVALID_ELEMENT;
	return NULL;
}

/* ---- rendering ----------------------------------------------------------------- */

/* Game thread, under the lock: buffers and resampling for the client format
 * and the session's IO buffer size. 0 when out of memory (nothing changed). */
static int prepare(au_unit *u)
{
	asbd f = u->client;
	if (!(f.sample_rate > 0))
		f.sample_rate = AUDIO_HW_RATE;
	uint32_t stride = f.bytes_per_frame;
	uint32_t slice = (uint32_t)floor(audio_session_io_frames() * f.sample_rate / AUDIO_HW_RATE + 0.5);
	if (slice > u->max_frames)
		slice = u->max_frames;
	if (slice < MIN_SLICE)
		slice = MIN_SLICE;
	uint32_t nb = (f.flags & FLAG_NON_INTERLEAVED) ? f.channels : 1;
	/* room for a callback that writes more than asked, such as stereo s16
	 * into every buffer (OutputCallback_OS30 does with several buffers) */
	uint32_t room = slice * (stride > 8 ? stride : 8);
	if (!u->mem || !u->chunk || slice != u->slice || nb != u->nbufs || room != u->buf_room) {
		uint8_t *mem = calloc(nb, room);
		float *chunk = calloc((size_t)slice * 2, sizeof(float));
		if (!mem || !chunk) {
			free(mem);
			free(chunk);
			return 0;
		}
		free(u->mem);
		free(u->chunk);
		u->mem = mem;
		u->chunk = chunk;
		u->slice = slice;
		u->nbufs = nb;
		u->buf_room = room;
	}
	u->fmt = f;
	make_sample_fmt(&f, &u->sf);
	u->buf_bytes = slice * stride;
	u->chunk_len = u->chunk_pos = 0;
	u->step = (uint64_t)(f.sample_rate / MIX_RATE * 4294967296.0 + 0.5);
	u->dirty = 0;
	return 1;
}

static void stop_unit(au_unit *u)
{
	if (u->running) {
		u->running = 0;
		nrunning--;
	}
}

/* a format, the slice size or the maximum changed: a started unit takes it now */
static void changed(au_unit *u)
{
	if (!u->running)
		return;
	if (u->rendering) {
		u->dirty = 1;               /* set from inside the callback: no allocation on the mixer thread */
		return;
	}
	if (!prepare(u)) {
		tlog("audiounit: out of memory for the new format; unit stopped");
		stop_unit(u);
	}
}

/* the rendered slice (as the callback left the buffer list) to stereo */
static void convert(au_unit *u, const uint32_t *abl, uint32_t n)
{
	const sample_fmt *s = &u->sf;
	uint32_t stride = u->fmt.bytes_per_frame, ch = u->fmt.channels, got = 0;
	uint32_t nb = abl[0] < u->nbufs ? abl[0] : u->nbufs;
	float *out = u->chunk;
	if (nb) {
		const uint8_t *l = (const uint8_t *)(uintptr_t)abl[3], *r = l;
		uint32_t frames = abl[2] / stride;
		if (u->fmt.flags & FLAG_NON_INTERLEAVED) {
			if (ch > 1 && nb > 1) {
				r = (const uint8_t *)(uintptr_t)abl[6];
				if (abl[5] / stride < frames)
					frames = abl[5] / stride;
			}
		} else if (ch > 1) {
			r = l + s->bytes;
		}
		if (frames > n)
			frames = n;
		if (l && r) {
			if (!s->is_float && s->is_signed && !s->big_endian && s->bytes == 2 && s->bits == 16 && s->scale == 1.0f) {
				/* the game's format: s16 as it is */
				for (uint32_t i = 0; i < frames; i++) {
					int16_t a, b;
					memcpy(&a, l + (size_t)i * stride, 2);
					memcpy(&b, r + (size_t)i * stride, 2);
					out[2 * i] = a;
					out[2 * i + 1] = b;
				}
			} else {
				for (uint32_t i = 0; i < frames; i++) {
					out[2 * i] = read_sample(s, l + (size_t)i * stride);
					out[2 * i + 1] = read_sample(s, r + (size_t)i * stride);
				}
			}
			got = frames;
		}
	}
	memset(out + 2 * (size_t)got, 0, (size_t)(n - got) * 2 * sizeof(float));
}

/* Mixer thread, under the lock: the next slice from the render callback. */
static void render_slice(au_unit *u)
{
	uint32_t n = u->slice, nb = u->nbufs;
	u->chunk_len = n;
	u->chunk_pos = 0;
	if (!u->proc || u->dirty) {         /* no callback, or buffers for an old format */
		memset(u->chunk, 0, (size_t)n * 2 * sizeof(float));
		u->sample_time += n;
		return;
	}
	/* AudioBufferList: mNumberBuffers, then {mNumberChannels, mDataByteSize, mData} */
	uint32_t abl[1 + 3 * MAX_BUFFERS];
	memset(u->mem, 0, (size_t)nb * u->buf_room);
	abl[0] = nb;
	for (uint32_t k = 0; k < nb; k++) {
		abl[1 + 3 * k] = nb > 1 ? 1 : u->fmt.channels;
		abl[2 + 3 * k] = u->buf_bytes;
		abl[3 + 3 * k] = (uint32_t)(uintptr_t)(u->mem + (size_t)k * u->buf_room);
	}
	/* AudioTimeStamp (64 bytes): mSampleTime, mHostTime (ns: mach_absolute_time
	 * with a 1/1 timebase), mRateScalar, ..., mFlags at 56 */
	uint32_t ts[16];
	uint64_t host = (uint64_t)sceKernelGetProcessTimeWide() * 1000;
	double rate_scalar = 1.0;
	memset(ts, 0, sizeof(ts));
	memcpy(&ts[0], &u->sample_time, 8);
	memcpy(&ts[2], &host, 8);
	memcpy(&ts[4], &rate_scalar, 8);
	ts[14] = TS_SAMPLE_TIME | TS_HOST_TIME | TS_RATE_SCALAR;
	uint32_t flags = 0;
	u->rendering = 1;
	int status = (int)(uint32_t)GUEST_CALL(u->proc, u->refcon, (uint32_t)(uintptr_t)&flags, (uint32_t)(uintptr_t)ts, 0, n,
		(uint32_t)(uintptr_t)abl);
	u->rendering = 0;
	u->sample_time += n;
	if (status || (flags & ACTION_OUTPUT_IS_SILENCE)) {
		if (status) {
			u->failures++;
			u->last_status = status;
		}
		memset(u->chunk, 0, (size_t)n * 2 * sizeof(float));
		return;
	}
	convert(u, abl, n);
}

/* adds n output frames of a started unit to acc, rendering slices as needed */
static void mix_unit(au_unit *u, float *acc, int n)
{
	const uint32_t step_frac = (uint32_t)u->step, step_int = (uint32_t)(u->step >> 32);
	for (int i = 0; i < n && u->running; i++) {
		float t = u->frac * (1.0f / 4294967296.0f);
		acc[2 * i] += u->s0[0] + (u->s1[0] - u->s0[0]) * t;
		acc[2 * i + 1] += u->s0[1] + (u->s1[1] - u->s0[1]) * t;
		uint64_t f = (uint64_t)u->frac + step_frac;
		u->frac = (uint32_t)f;
		for (uint32_t adv = step_int + (uint32_t)(f >> 32); adv; adv--) {
			if (u->chunk_pos >= u->chunk_len)
				render_slice(u);
			u->s0[0] = u->s1[0];
			u->s0[1] = u->s1[1];
			u->s1[0] = u->chunk[2 * u->chunk_pos];
			u->s1[1] = u->chunk[2 * u->chunk_pos + 1];
			u->chunk_pos++;
		}
	}
}

void audiounit_render(float *acc, int frames)
{
	if (!nrunning || !lock_ready)
		return;
	lock_units();
	for (au_unit *u = units; u; u = u->next)
		if (u->running)
			mix_unit(u, acc, frames);
	unlock_units();
}

void audiounit_io_changed(void)
{
	if (!lock_ready)
		return;
	lock_units();
	for (au_unit *u = units; u; u = u->next)
		changed(u);
	unlock_units();
}

/* game thread: what the render counted since the last report */
static void report(au_unit *u)
{
	if (!u->failures)
		return;
	tlog("audiounit: the render callback failed %u times (last OSStatus %d); those slices were silent",
	     (unsigned)u->failures, u->last_status);
	u->failures = 0;
}

/* ---- AudioComponent --------------------------------------------------------------- */

void *hle_AudioComponentFindNext(void *component, void *desc)
{
	if (!desc)
		return NULL;
	/* AudioComponentDescription: type, subType, manufacturer, flags, flagsMask
	 * (0 matches anything); a search continues after `component` */
	uint32_t d[5];
	memcpy(d, desc, sizeof(d));
	int i = 0;
	if (component) {
		while (i < NCOMPONENTS && (const void *)&components[i] != component)
			i++;
		i++;
	}
	for (; i < NCOMPONENTS; i++) {
		const au_component *c = &components[i];
		if ((!d[0] || d[0] == TYPE_OUTPUT) && (!d[1] || d[1] == c->subtype) && (!d[2] || d[2] == MANUFACTURER_APPLE))
			return (void *)(uintptr_t)c;
	}
	if (!component) {
		char key[48], t[5], s[5], m[5];
		fourcc_str(d[0], t);
		fourcc_str(d[1], s);
		fourcc_str(d[2], m);
		snprintf(key, sizeof(key), "au-find-%s-%s", t, s);
		objc_warn_once(key, "audiounit: no audio component '%s' '%s' '%s' (only RemoteIO and VoiceProcessingIO)", t, s, m);
	}
	return NULL;
}

int hle_AudioComponentInstanceNew(void *component, void *out)
{
	uint32_t handle = 0;
	if (out)
		memcpy(out, &handle, 4);
	const au_component *c = NULL;
	for (int i = 0; i < NCOMPONENTS; i++)
		if ((const void *)&components[i] == component)
			c = &components[i];
	if (!out || !c)
		return ERR_PARAM;
	mixer_start();                     /* the mixer thread renders the units (and makes their lock) */
	au_unit *u = calloc(1, sizeof(*u));
	if (!u)
		return ERR_MEM_FULL;
	u->magic = UNIT_MAGIC;
	u->component = c;
	default_format(&u->client);
	u->hw_out = u->mic_hw = u->mic_client = u->client;
	u->max_frames = DEFAULT_MAX_FRAMES;
	u->enable_io[0] = 1;
	lock_units();
	u->next = units;
	units = u;
	unlock_units();
	handle = (uint32_t)(uintptr_t)u;
	memcpy(out, &handle, 4);
	tlog("audiounit: %s instance 0x%08x", c->name, (unsigned)handle);
	return 0;
}

int hle_AudioComponentInstanceDispose(void *ref)
{
	if (!lock_ready)
		return ERR_PARAM;
	lock_units();
	au_unit *u = find_unit(ref);
	if (!u) {
		unlock_units();
		return ERR_PARAM;              /* guest may dispose NULL after End */
	}
	stop_unit(u);
	for (au_unit **pp = &units; *pp; pp = &(*pp)->next)
		if (*pp == u) {
			*pp = u->next;
			break;
		}
	unlock_units();
	report(u);
	free(u->mem);
	free(u->chunk);
	u->magic = 0;
	free(u);
	return 0;
}

/* ---- AudioUnit ------------------------------------------------------------------ */

int hle_AudioUnitInitialize(void *ref)
{
	if (!lock_ready)
		return ERR_PARAM;
	lock_units();
	au_unit *u = find_unit(ref);
	if (u)
		u->initialized = 1;
	unlock_units();
	return u ? 0 : ERR_PARAM;
}

int hle_AudioUnitUninitialize(void *ref)
{
	if (!lock_ready)
		return ERR_PARAM;
	lock_units();
	au_unit *u = find_unit(ref);
	if (u)
		u->initialized = 0;
	unlock_units();
	return u ? 0 : ERR_PARAM;
}

static int bad_property(const char *how, unsigned int id, unsigned int scope, unsigned int element)
{
	char key[48];
	snprintf(key, sizeof(key), "au-%s-%u-%u", how, id, scope);
	objc_warn_once(key, "audiounit: AudioUnit%sProperty %u (scope %u, element %u) is not supported", how, id, scope, element);
	return ERR_INVALID_PROPERTY;
}

static int set_property(au_unit *u, unsigned int id, unsigned int scope, unsigned int element, const void *data,
	unsigned int size)
{
	uint32_t v = 0;
	int err;
	if (data && size >= 4)
		memcpy(&v, data, 4);
	switch (id) {
	case PROP_RENDER_CALLBACK:
	case PROP_INPUT_CALLBACK: {
		/* AURenderCallbackStruct {inputProc, inputProcRefCon}; NULL data clears it */
		uint32_t cb[2] = { 0, 0 };
		if (data) {
			if (size < 8)
				return ERR_INVALID_PROPERTY_VALUE;
			memcpy(cb, data, 8);
		}
		if (id == PROP_INPUT_CALLBACK) {
			u->in_proc = cb[0];
			u->in_refcon = cb[1];
			if (cb[0])
				objc_warn_once("au-input-cb", "audiounit: an input callback is set (no microphone in this port: never called)");
			return 0;
		}
		if (element != 0)
			return ERR_INVALID_ELEMENT;
		if (scope == SCOPE_OUTPUT)
			return ERR_INVALID_SCOPE;
		u->proc = cb[0];
		u->refcon = cb[1];
		return 0;
	}
	case PROP_STREAM_FORMAT: {
		if (!data || size < 40)
			return ERR_INVALID_PROPERTY_VALUE;
		asbd f;
		read_asbd(data, &f);
		asbd *slot = format_slot(u, scope, element, &err);
		if (!slot)
			return err;
		if (slot != &u->client) {
			if (f.format_id != FORMAT_LPCM)
				return ERR_FORMAT_NOT_SUPPORTED;
			*slot = f;                 /* hardware side or microphone: recorded, not applied */
			return 0;
		}
		int bad = check_client(&f);
		if (bad) {
			char key[48];
			snprintf(key, sizeof(key), "au-fmt-%08x-%u-%u", (unsigned)f.flags, (unsigned)f.bits, (unsigned)f.channels);
			objc_warn_once(key, "audiounit: client format refused (flags 0x%x, %u bits, %u channels, %u bytes/frame)",
			               (unsigned)f.flags, (unsigned)f.bits, (unsigned)f.channels, (unsigned)f.bytes_per_frame);
			return bad;
		}
		if (!(f.sample_rate > 0))
			f.sample_rate = u->client.sample_rate;   /* no rate (CT_SndAdapter50): the current one */
		u->client = f;
		changed(u);
		return 0;
	}
	case PROP_SAMPLE_RATE: {
		double rate;
		if (!data || size < 8)
			return ERR_INVALID_PROPERTY_VALUE;
		memcpy(&rate, data, 8);
		asbd *slot = format_slot(u, scope, element, &err);
		if (!slot)
			return err;
		if (!(rate > 0))
			return ERR_INVALID_PROPERTY_VALUE;
		slot->sample_rate = rate;
		if (slot == &u->client)
			changed(u);
		return 0;
	}
	case PROP_MAX_FRAMES:
		if (!data || size < 4)
			return ERR_INVALID_PROPERTY_VALUE;
		if (v < MIN_SLICE || v > MAX_FRAMES_LIMIT)
			return ERR_INVALID_PROPERTY_VALUE;
		u->max_frames = v;
		changed(u);
		return 0;
	case PROP_ENABLE_IO:
		if (!data || size < 4)
			return ERR_INVALID_PROPERTY_VALUE;
		if (element > 1)
			return ERR_INVALID_ELEMENT;
		u->enable_io[element] = v != 0;
		if (element == 1 && v)
			objc_warn_once("au-mic", "audiounit: input enabled on the RemoteIO unit (no microphone in this port)");
		return 0;
	case PROP_SHOULD_ALLOCATE:
		return data && size >= 4 ? 0 : ERR_INVALID_PROPERTY_VALUE;
	}
	return bad_property("Set", id, scope, element);
}

int hle_AudioUnitSetProperty(void *ref, unsigned int id, unsigned int scope, unsigned int element, void *data,
	unsigned int size)
{
	if (!lock_ready)
		return ERR_PARAM;
	lock_units();
	au_unit *u = find_unit(ref);
	int r = u ? set_property(u, id, scope, element, data, size) : ERR_PARAM;
	unlock_units();
	return r;
}

static int get_property(au_unit *u, unsigned int id, unsigned int scope, unsigned int element, void *out, void *io_size)
{
	uint8_t buf[40];
	uint32_t need = 4, have, v = 0;
	double d;
	int err;
	asbd *slot;
	if (!out || !io_size)
		return ERR_PARAM;
	memcpy(&have, io_size, 4);
	switch (id) {
	case PROP_STREAM_FORMAT:
		if (!(slot = format_slot(u, scope, element, &err)))
			return err;
		write_asbd(buf, slot);
		need = 40;
		break;
	case PROP_SAMPLE_RATE:
		if (!(slot = format_slot(u, scope, element, &err)))
			return err;
		d = slot->sample_rate;
		memcpy(buf, &d, 8);
		need = 8;
		break;
	case PROP_LATENCY:
		d = 0;
		memcpy(buf, &d, 8);
		need = 8;
		break;
	case PROP_MAX_FRAMES:
		v = u->max_frames;
		break;
	case PROP_IS_RUNNING:
		v = (uint32_t)u->running;
		break;
	case PROP_ENABLE_IO:
		if (element > 1)
			return ERR_INVALID_ELEMENT;
		v = u->enable_io[element];
		break;
	case PROP_ELEMENT_COUNT:
		v = scope == SCOPE_GLOBAL ? 1 : 2;   /* element 0 output, element 1 input */
		break;
	case PROP_SHOULD_ALLOCATE:
		v = 1;
		break;
	default:
		return bad_property("Get", id, scope, element);
	}
	if (need == 4)
		memcpy(buf, &v, 4);
	if (have < need)
		return ERR_INVALID_PROPERTY_VALUE;
	memcpy(out, buf, need);
	memcpy(io_size, &need, 4);
	return 0;
}

int hle_AudioUnitGetProperty(void *ref, unsigned int id, unsigned int scope, unsigned int element, void *out,
	void *io_size)
{
	if (!lock_ready)
		return ERR_PARAM;
	lock_units();
	au_unit *u = find_unit(ref);
	int r = u ? get_property(u, id, scope, element, out, io_size) : ERR_PARAM;
	unlock_units();
	return r;
}

/* ---- AudioOutputUnit ------------------------------------------------------------- */

int hle_AudioOutputUnitStart(void *ref)
{
	if (!lock_ready)
		return ERR_PARAM;
	lock_units();
	au_unit *u = find_unit(ref);
	int r = 0;
	if (!u) {
		r = ERR_PARAM;
	} else if (!u->initialized) {
		r = ERR_UNINITIALIZED;
	} else if (!u->running) {
		if (!prepare(u)) {
			r = ERR_MEM_FULL;
		} else {
			u->frac = 0;
			u->s0[0] = u->s0[1] = u->s1[0] = u->s1[1] = 0;
			u->sample_time = 0;
			u->running = 1;
			nrunning++;
			static int told;
			if (!told) {
				told = 1;
				const asbd *f = &u->fmt;
				tlog("audiounit: %s started: %.0f Hz, %u ch, %u-bit%s%s, %u-frame slices, render callback 0x%08x",
				     u->component->name, f->sample_rate, (unsigned)f->channels, (unsigned)f->bits,
				     (f->flags & FLAG_FLOAT) ? " float" : "", (f->flags & FLAG_NON_INTERLEAVED) ? " non-interleaved" : "",
				     (unsigned)u->slice, (unsigned)u->proc);
			}
		}
	} else if (u->dirty) {
		changed(u);
	}
	unlock_units();
	return r;
}

int hle_AudioOutputUnitStop(void *ref)
{
	if (!lock_ready)
		return ERR_PARAM;
	lock_units();                      /* waits for a render in progress, as iOS */
	au_unit *u = find_unit(ref);
	if (u) {
		stop_unit(u);
		report(u);
	}
	unlock_units();
	return u ? 0 : ERR_PARAM;
}
