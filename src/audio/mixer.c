/*
 * Host audio mixer: one SceAudio MAIN port thread (48 kHz stereo) mixing
 * RemoteIO render units and streaming/buffered audio voices.
 */
#include <psp2/audioout.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "audio.h"
#include "log.h"

#define GRAIN 256              /* output frames per sceAudioOutOutput */
#define CHUNK 1152             /* stream frames a voice reads ahead (about one MP3 frame) */
#define HALF_PI 1.57079632679489661923
#define STACK_SIZE 0x20000     /* 128 KiB: the RemoteIO render callback runs on this thread */

typedef struct {
	int playing;
	/* source: PCM, or a stream decoded while playing */
	const int16_t *pcm;
	audio_stream *stream;
	int16_t *chunk;            /* stream frames read ahead */
	size_t chunk_cap;          /* samples */
	uint32_t chunk_len, chunk_pos;
	uint32_t frames;           /* source length */
	uint32_t read_pos;         /* PCM: next frame to read */
	int channels;              /* of the source; only the first two are heard */
	uint32_t rate;
	int loops;                 /* passes left after the current one, -1 forever */
	/* resampling: output between source frames s0 and s1 at frac (0.32) */
	uint32_t frac;
	uint64_t step;             /* source frames per output frame, 32.32 */
	int16_t s0[2], s1[2];
	/* parameters and the output matrix: L = m0 l + m1 r, R = m2 l + m3 r */
	float gain, pan, pitch;
	float m[4];
	/* queue mode (OpenAL streaming): PCM buffers played one after the other */
	int queued;
	struct { const int16_t *pcm; uint32_t frames; } q[MIX_QUEUE_MAX];
	int q_head, q_count;
	int q_done;                /* buffers finished since mixer_voice_queue_done last asked */
	uint64_t q_played;         /* frames of the buffers finished since queue_start */
	int paused;                /* not mixed, keeps its position */
} voice;

static voice **voices;         /* handle - 1 -> voice, NULL for a free slot */
static int nvoices, cap_voices;
static SceKernelLwMutexWork lock;
static int started;

static void lock_mix(void) { sceKernelLockLwMutex(&lock, 1, NULL); }
static void unlock_mix(void) { sceKernelUnlockLwMutex(&lock, 1); }

/* under the lock */
static voice *V(int v) { return v > 0 && v <= nvoices ? voices[v - 1] : NULL; }

double mixer_clock(void) { return (double)sceKernelGetProcessTimeWide() / 1e6; }

/* ---- voices ----------------------------------------------------------------- */

/* Equal-power stereo panning applied per voice
 * source's gain: a mono source at pan 0 is heard at cos(pi/4) on both sides,
 * as Apple's OpenAL renders a mono source at the listener's position. */
static void set_matrix(voice *v)
{
	float g = v->gain, p = v->pan < -1 ? -1 : v->pan > 1 ? 1 : v->pan;
	if (v->channels == 1) {
		double x = (p + 1) * 0.5 * HALF_PI;
		v->m[0] = g * (float)cos(x);
		v->m[1] = v->m[2] = 0;
		v->m[3] = g * (float)sin(x);
	} else if (p <= 0) {
		double x = (p + 1) * HALF_PI;
		v->m[0] = g;
		v->m[1] = g * (float)cos(x);
		v->m[2] = 0;
		v->m[3] = g * (float)sin(x);
	} else {
		double x = p * HALF_PI;
		v->m[0] = g * (float)cos(x);
		v->m[1] = 0;
		v->m[2] = g * (float)sin(x);
		v->m[3] = g;
	}
}

static void set_step(voice *v)
{
	double s = (double)(v->rate ? v->rate : MIX_RATE) * v->pitch / MIX_RATE;
	v->step = (uint64_t)(s * 4294967296.0 + 0.5);
}

/* The next source frame (mono doubled), wrapping while passes are left;
 * 0 at the end. */
static int next_frame(voice *v, int16_t out[2])
{
	const int16_t *p;
	if (v->queued) {
		while (v->q_count && v->read_pos >= v->q[v->q_head].frames) {
			v->q_played += v->q[v->q_head].frames;
			v->q_head = (v->q_head + 1) % MIX_QUEUE_MAX;
			v->q_count--;
			v->q_done++;
			v->read_pos = 0;
		}
		if (!v->q_count)
			return 0;
		p = v->q[v->q_head].pcm + (size_t)v->read_pos++ * v->channels;
	} else if (v->stream) {
		if (v->chunk_pos >= v->chunk_len) {
			v->chunk_len = astream_read(v->stream, v->chunk, CHUNK);
			v->chunk_pos = 0;
			if (!v->chunk_len) {
				if (!v->loops || !v->frames)
					return 0;
				if (v->loops > 0)
					v->loops--;
				astream_seek(v->stream, 0);
				v->chunk_len = astream_read(v->stream, v->chunk, CHUNK);
				if (!v->chunk_len)
					return 0;
			}
		}
		p = v->chunk + (size_t)v->chunk_pos++ * v->channels;
	} else {
		if (v->read_pos >= v->frames) {
			if (!v->loops || !v->frames)
				return 0;
			if (v->loops > 0)
				v->loops--;
			v->read_pos = 0;
		}
		p = v->pcm + (size_t)v->read_pos++ * v->channels;
	}
	out[0] = p[0];
	out[1] = v->channels > 1 ? p[1] : p[0];
	return 1;
}

/* Start at source frame `offset` (fractional); 0 when nothing is left to play. */
static int set_position(voice *v, double offset)
{
	if (!(offset > 0))
		offset = 0;
	if (offset > v->frames)
		offset = v->frames;
	uint32_t start = (uint32_t)offset;
	double f = (offset - start) * 4294967296.0;
	v->frac = f >= 4294967295.0 ? 0xffffffffu : (uint32_t)f;
	if (v->queued) {
		v->read_pos = 0;   /* the queue always starts at its first buffer */
	} else if (v->stream) {
		astream_seek(v->stream, start);
		v->chunk_len = v->chunk_pos = 0;
	} else {
		v->read_pos = start;
	}
	if (!next_frame(v, v->s0))
		return 0;
	if (!next_frame(v, v->s1)) {           /* one frame left: it ends at the next step */
		v->s1[0] = v->s0[0];
		v->s1[1] = v->s0[1];
	}
	return 1;
}

int mixer_voice_new(void)
{
	mixer_start();
	voice *v = calloc(1, sizeof(*v));
	if (!v)
		return 0;
	v->gain = v->pitch = 1;
	v->channels = 1;
	v->rate = MIX_RATE;
	set_matrix(v);
	set_step(v);
	int id = 0;
	lock_mix();
	for (int i = 0; i < nvoices && !id; i++)
		if (!voices[i]) {
			voices[i] = v;
			id = i + 1;
		}
	if (!id) {
		if (nvoices == cap_voices) {
			int cap = cap_voices ? cap_voices * 2 : 64;
			voice **grown = realloc(voices, cap * sizeof(*voices));
			if (grown) {
				voices = grown;
				cap_voices = cap;
			}
		}
		if (nvoices < cap_voices) {
			voices[nvoices++] = v;
			id = nvoices;
		}
	}
	unlock_mix();
	if (!id)
		free(v);
	return id;
}

void mixer_voice_free(int id)
{
	if (!started)
		return;
	lock_mix();
	voice *v = V(id);
	if (v)
		voices[id - 1] = NULL;
	unlock_mix();
	if (v) {
		free(v->chunk);
		free(v);
	}
}

void mixer_voice_update(int id, float gain, float pan, float pitch, int loops)
{
	if (!started)
		return;
	lock_mix();
	voice *v = V(id);
	if (v) {
		v->gain = gain;
		v->pan = pan;
		v->pitch = pitch > 0 ? pitch : 1;
		if (loops != MIX_KEEP_LOOPS)
			v->loops = loops;
		set_matrix(v);
		set_step(v);
	}
	unlock_mix();
}

void mixer_voice_play_pcm(int id, const int16_t *pcm, uint32_t frames, int channels, uint32_t rate, double offset)
{
	if (!started)
		return;
	lock_mix();
	voice *v = V(id);
	if (v) {
		v->queued = v->paused = 0;
		v->stream = NULL;
		v->pcm = pcm;
		v->frames = pcm ? frames : 0;
		v->channels = channels > 1 ? channels : 1;
		v->rate = rate;
		set_matrix(v);
		set_step(v);
		v->playing = v->frames && set_position(v, offset);
	}
	unlock_mix();
}

void mixer_voice_play_stream(int id, audio_stream *s, double offset)
{
	if (!started)
		return;
	const audio_info *in = astream_info(s);
	size_t need = (size_t)CHUNK * in->channels;
	lock_mix();
	voice *v = V(id);
	if (v && v->chunk_cap < need) {
		/* malloc under the lock is safe: the mixer thread never allocates */
		int16_t *chunk = realloc(v->chunk, need * sizeof(int16_t));
		if (chunk) {
			v->chunk = chunk;
			v->chunk_cap = need;
		}
	}
	if (v) {
		v->queued = v->paused = 0;
		v->pcm = NULL;
		v->stream = v->chunk_cap >= need ? s : NULL;
		v->frames = in->samples > 0xffffffffu ? 0xffffffffu : (uint32_t)in->samples;
		v->channels = in->channels;
		v->rate = in->sample_rate;
		set_matrix(v);
		set_step(v);
		v->playing = v->stream && v->frames && set_position(v, offset);
		if (!v->playing)
			v->stream = NULL;
	}
	unlock_mix();
}

void mixer_voice_stop(int id)
{
	if (!started)
		return;
	lock_mix();
	voice *v = V(id);
	if (v) {
		v->playing = 0;
		v->pcm = NULL;
		v->stream = NULL;
		v->queued = v->paused = 0;
		v->q_count = v->q_done = 0;
		v->q_played = 0;
	}
	unlock_mix();
}

/* ---- queue mode ------------------------------------------------------------- */

void mixer_voice_queue_start(int id, int channels, uint32_t rate)
{
	if (!started)
		return;
	lock_mix();
	voice *v = V(id);
	if (v) {
		v->playing = 0;
		v->pcm = NULL;
		v->stream = NULL;
		v->queued = 1;
		v->paused = 0;
		v->q_head = v->q_count = v->q_done = 0;
		v->q_played = 0;
		v->read_pos = 0;
		v->frames = 0xffffffffu;
		v->loops = 0;
		v->channels = channels > 1 ? 2 : 1;
		v->rate = rate;
		set_matrix(v);
		set_step(v);
	}
	unlock_mix();
}

int mixer_voice_queue_add(int id, const int16_t *pcm, uint32_t frames)
{
	if (!started)
		return 0;
	int ok = 0;
	lock_mix();
	voice *v = V(id);
	if (v && v->queued && v->q_count < MIX_QUEUE_MAX) {
		int slot = (v->q_head + v->q_count) % MIX_QUEUE_MAX;
		v->q[slot].pcm = pcm;
		v->q[slot].frames = pcm ? frames : 0;
		v->q_count++;
		ok = 1;
	}
	unlock_mix();
	return ok;
}

void mixer_voice_queue_go(int id)
{
	if (!started)
		return;
	lock_mix();
	voice *v = V(id);
	if (v && v->queued)
		v->playing = v->q_count && set_position(v, 0);
	unlock_mix();
}

int mixer_voice_queue_done(int id)
{
	if (!started)
		return 0;
	lock_mix();
	voice *v = V(id);
	int n = v ? v->q_done : 0;
	if (v)
		v->q_done = 0;
	unlock_mix();
	return n;
}

uint64_t mixer_voice_queue_played(int id)
{
	if (!started)
		return 0;
	lock_mix();
	voice *v = V(id);
	uint64_t n = 0;
	if (v && v->queued) {
		/* a playing voice is heard between s0 and s1: the frames before
		 * read_pos - 1 and read_pos (s1 was read last) */
		n = v->q_played + v->read_pos;
		if (v->playing)
			n = n >= 2 ? n - 2 : 0;
	}
	unlock_mix();
	return n;
}

void mixer_voice_pause(int id, int paused)
{
	if (!started)
		return;
	lock_mix();
	voice *v = V(id);
	if (v)
		v->paused = paused;
	unlock_mix();
}

int mixer_voice_playing(int id)
{
	if (!started)
		return 0;
	lock_mix();
	voice *v = V(id);
	int r = v && v->playing;
	unlock_mix();
	return r;
}

void mixer_forget_pcm(const int16_t *pcm)
{
	if (!started || !pcm)
		return;
	lock_mix();
	for (int i = 0; i < nvoices; i++) {
		voice *v = voices[i];
		if (v && v->pcm == pcm) {
			v->playing = 0;
			v->pcm = NULL;
		}
		for (int k = 0; v && v->queued && k < v->q_count; k++)
			if (v->q[(v->q_head + k) % MIX_QUEUE_MAX].pcm == pcm) {
				v->playing = 0;
				v->q_count = 0;
			}
	}
	unlock_mix();
}

void mixer_forget_stream(audio_stream *s)
{
	if (!started || !s)
		return;
	lock_mix();
	for (int i = 0; i < nvoices; i++) {
		voice *v = voices[i];
		if (v && v->stream == s) {
			v->playing = 0;
			v->stream = NULL;
		}
	}
	unlock_mix();
}

/* ---- the mixer thread ---------------------------------------------------- */

static void mix_voice(voice *v, float *acc, int n)
{
	const float m0 = v->m[0], m1 = v->m[1], m2 = v->m[2], m3 = v->m[3];
	const uint32_t step_frac = (uint32_t)v->step, step_int = (uint32_t)(v->step >> 32);
	for (int i = 0; i < n; i++) {
		float t = v->frac * (1.0f / 4294967296.0f);
		float l = v->s0[0] + (v->s1[0] - v->s0[0]) * t;
		float r = v->s0[1] + (v->s1[1] - v->s0[1]) * t;
		acc[2 * i] += m0 * l + m1 * r;
		acc[2 * i + 1] += m2 * l + m3 * r;
		uint64_t f = (uint64_t)v->frac + step_frac;
		v->frac = (uint32_t)f;
		for (uint32_t adv = step_int + (uint32_t)(f >> 32); adv; adv--) {
			v->s0[0] = v->s1[0];
			v->s0[1] = v->s1[1];
			if (!next_frame(v, v->s1)) {
				v->playing = 0;
				return;
			}
		}
	}
}

static int mixer_thread(SceSize args, void *argp)
{
	(void)args;
	(void)argp;
	int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, GRAIN, MIX_RATE, SCE_AUDIO_OUT_MODE_STEREO);
	if (port < 0) {
		tlog("audio: sceAudioOutOpenPort failed 0x%08X", (unsigned)port);
		return 0;
	}
	int vol[2] = { SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB };
	sceAudioOutSetVolume(port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vol);
	static int16_t out[2][GRAIN * 2];
	static float acc[GRAIN * 2];
	int cur = 0;
	for (;;) {
		memset(acc, 0, sizeof(acc));
		audiounit_render(acc, GRAIN);      /* the game's own mixer (guest code), outside the voice lock */
		lock_mix();
		for (int i = 0; i < nvoices; i++) {
			voice *v = voices[i];
			if (v && v->playing && !v->paused)
				mix_voice(v, acc, GRAIN);
		}
		unlock_mix();
		for (int i = 0; i < GRAIN * 2; i++) {
			float x = acc[i];
			out[cur][i] = (int16_t)(x >= 32767.0f ? 32767 : x <= -32768.0f ? -32768 : (int)(x + (x >= 0 ? 0.5f : -0.5f)));
		}
		sceAudioOutOutput(port, out[cur]);
		cur ^= 1;
	}
	return 0;
}

void mixer_start(void)
{
	if (started)
		return;
	started = 1;
	sceKernelCreateLwMutex(&lock, "game_audio", 2, 0, NULL);
	audiounit_setup();
	SceUID th = sceKernelCreateThread("game_audio", mixer_thread, 0x40, STACK_SIZE, 0, 0x40000 /* CPU 2 */, NULL);
	if (th < 0) {
		tlog("audio: mixer thread creation failed 0x%08X", (unsigned)th);
		return;
	}
	sceKernelStartThread(th, 0, NULL);
	tlog("audio: mixer started (%d Hz, %d-frame grains)", MIX_RATE, GRAIN);
}
