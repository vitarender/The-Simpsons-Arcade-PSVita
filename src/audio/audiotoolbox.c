/*
 * AudioToolbox HLE: AudioSession, ExtAudioFile, AudioFileStream, and
 * AudioServices system sounds.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include "audio.h"
#include "foundation/runloop.h"
#include "fs/vfs.h"
#include "log.h"
#include "objc.h"
#include "sys/hle_lock.h"

#define FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

enum {
	PROP_FILE_DATA_FORMAT = FOURCC('f', 'f', 'm', 't'),
	PROP_CLIENT_DATA_FORMAT = FOURCC('c', 'f', 'm', 't'),
	PROP_FILE_LENGTH_FRAMES = FOURCC('#', 'f', 'r', 'm'),
	FORMAT_LPCM = FOURCC('l', 'p', 'c', 'm'),
	FLAG_FLOAT = 1, FLAG_BIG_ENDIAN = 2, FLAG_SIGNED = 4, FLAG_PACKED = 8, FLAG_ALIGNED_HIGH = 16,
	FLAG_NON_INTERLEAVED = 32,
};

enum {
	ERR_PARAM = -50, ERR_FILE_NOT_FOUND = -43,
	ERR_INVALID_PROPERTY = -66561, ERR_INVALID_PROPERTY_SIZE = -66562, ERR_NON_PCM_CLIENT_FORMAT = -66563,
	ERR_INVALID_SEEK = -66568,
	ERR_UNSUPPORTED_FILE_TYPE = (int)FOURCC('t', 'y', 'p', '?'), ERR_FORMAT_NOT_SUPPORTED = (int)FOURCC('f', 'm', 't', '?'),
	ERR_UNSPECIFIED = (int)FOURCC('w', 'h', 't', '?'),
	ERR_SESSION_NOT_INITIALIZED = (int)FOURCC('!', 'i', 'n', 'i'), ERR_SESSION_ALREADY_INITIALIZED = (int)FOURCC('i', 'n', 'i', 't'),
	ERR_SESSION_UNSUPPORTED_PROPERTY = (int)FOURCC('p', 't', 'y', '?'),
	ERR_SESSION_BAD_PROPERTY_SIZE = (int)FOURCC('!', 's', 'i', 'z'),
};

/* kAudioSessionProperty_* and values */
enum {
	SP_PREFERRED_SAMPLE_RATE = FOURCC('h', 'w', 's', 'r'),   /* Float64 get/set */
	SP_PREFERRED_IO_DURATION = FOURCC('i', 'o', 'b', 'd'),   /* Float32 get/set */
	SP_CATEGORY = FOURCC('a', 'c', 'a', 't'),                /* UInt32 get/set */
	SP_MODE = FOURCC('m', 'o', 'd', 'e'),
	SP_MIX_WITH_OTHERS = FOURCC('c', 'm', 'i', 'x'),
	SP_DEFAULT_TO_SPEAKER = FOURCC('c', 's', 'p', 'k'),
	SP_BLUETOOTH_INPUT = FOURCC('c', 'b', 'l', 'u'),
	SP_DUCK = FOURCC('d', 'u', 'c', 'k'),
	SP_OVERRIDE_ROUTE = FOURCC('o', 'v', 'r', 'd'),          /* UInt32 set only */
	SP_SAMPLE_RATE = FOURCC('c', 'h', 's', 'r'),             /* Float64 get only */
	SP_INPUT_CHANNELS = FOURCC('c', 'h', 'i', 'c'),          /* UInt32 get only */
	SP_OUTPUT_CHANNELS = FOURCC('c', 'h', 'o', 'c'),
	SP_OTHER_AUDIO = FOURCC('o', 't', 'h', 'r'),
	SP_INPUT_AVAILABLE = FOURCC('a', 'i', 'a', 'v'),
	SP_OUTPUT_VOLUME = FOURCC('c', 'h', 'o', 'v'),           /* Float32 get only */
	SP_INPUT_LATENCY = FOURCC('c', 'i', 'l', 't'),
	SP_OUTPUT_LATENCY = FOURCC('c', 'o', 'l', 't'),
	SP_IO_DURATION = FOURCC('c', 'h', 'b', 'd'),
	SP_ROUTE = FOURCC('r', 'o', 'u', 't'),                   /* CFStringRef get only (+1) */
	CATEGORY_SOLO_AMBIENT = FOURCC('s', 'o', 'l', 'o'),
	MODE_DEFAULT = FOURCC('d', 'f', 'l', 't'),
};

/* the SceAudio port's delay (mixer.c: about two 256-frame grains at 48 kHz) */
#define OUTPUT_LATENCY (512.0f / 48000.0f)

/* AudioStreamBasicDescription: 40 bytes, Float64 mSampleRate at 0 (4-byte aligned on iOS) */
typedef struct {
	double sample_rate;
	uint32_t format_id, flags, bytes_per_packet, frames_per_packet, bytes_per_frame, channels, bits, reserved;
} asbd;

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

/* the data format of a file, as AudioToolbox reports it */
static void file_format(const audio_info *i, asbd *f)
{
	memset(f, 0, sizeof(*f));
	f->sample_rate = i->sample_rate;
	f->channels = (uint32_t)i->channels;
	if (i->format == AUDIO_MP3) {
		f->format_id = FOURCC('.', 'm', 'p', '0' + i->layer);
		f->frames_per_packet = i->samples_per_frame;
		return;
	}
	int is_float = i->codec == 3;
	uint32_t bytes = (uint32_t)(i->bits + 7) / 8;
	f->format_id = FORMAT_LPCM;
	f->flags = is_float ? FLAG_FLOAT | FLAG_PACKED : (i->bits > 8 ? FLAG_SIGNED : 0) | FLAG_PACKED;
	f->bytes_per_packet = f->bytes_per_frame = bytes * f->channels;
	f->frames_per_packet = 1;
	f->bits = (uint32_t)i->bits;
}

/* 0 if f is a client format ExtAudioFile accepts, else the OSStatus */
static int check_client(const asbd *f)
{
	if (f->format_id != FORMAT_LPCM)
		return ERR_NON_PCM_CLIENT_FORMAT;
	int is_float = (f->flags & FLAG_FLOAT) != 0, non_inter = (f->flags & FLAG_NON_INTERLEAVED) != 0;
	uint32_t bytes = (f->bits + 7) / 8;
	int ok = f->sample_rate > 0 && f->channels >= 1 && f->channels <= 8 && f->frames_per_packet == 1 &&
		f->bytes_per_frame == f->bytes_per_packet &&
		(is_float ? f->bits == 32 || f->bits == 64 : f->bits >= 8 && f->bits <= 32) &&
		f->bytes_per_frame >= (non_inter ? bytes : bytes * f->channels) &&
		(non_inter || f->bytes_per_frame % f->channels == 0);
	return ok ? 0 : ERR_FORMAT_NOT_SUPPORTED;
}

/* ---- open files --------------------------------------------------------------- */

typedef struct at_file {
	struct at_file *next;
	char *path;
	audio_info info;
	audio_stream *stream;       /* the file bytes, until they are decoded */
	const uint8_t *bytes;       /* those bytes (the stream owns them) */
	asbd file, client;
	int has_client;
	uint64_t pos;               /* client frames */
	int16_t *pcm;               /* s16 at the file rate, info.samples frames (first Read) */
	double conv_rate;           /* the PCM at another client rate */
	uint64_t conv_frames;
	int16_t *conv;
	/* background decoding (below): the decoder thread owns stream while dec is
	 * DEC_QUEUED or DEC_RUNNING, and fills pcm up to ready frames */
	int dec;
	uint32_t ready;
	int cancel;
	struct at_file *dec_next;
} at_file;

static at_file *files;

/* ---- background decoding -------------------------------------------------------
 * Background decoder thread decodes opened ExtAudioFile tracks into PCM so
 * ExtAudioFileRead waits, without the HLE lock, only for frames not decoded yet. */
enum { DEC_NONE, DEC_QUEUED, DEC_RUNNING, DEC_DONE };
#define DEC_STEP 4096               /* frames decoded between progress updates */

static SceKernelLwMutexWork dec_lock __attribute__((aligned(8)));
static SceUID dec_sema = -1;
static at_file *dec_head, *dec_tail;

static int decoder_main(SceSize args, void *argp)
{
	(void)args;
	(void)argp;
	for (;;) {
		sceKernelWaitSema(dec_sema, 1, NULL);
		sceKernelLockLwMutex(&dec_lock, 1, NULL);
		at_file *f = dec_head;
		if (f) {
			dec_head = f->dec_next;
			if (!dec_head)
				dec_tail = NULL;
			f->dec = DEC_RUNNING;
		}
		sceKernelUnlockLwMutex(&dec_lock, 1);
		if (!f)
			continue;
		int ch = f->info.channels;
		uint32_t frames = (uint32_t)f->info.samples, got = 0;
		SceUInt64 t0 = sceKernelGetProcessTimeWide();
		astream_seek(f->stream, 0);
		while (got < frames && !__atomic_load_n(&f->cancel, __ATOMIC_ACQUIRE)) {
			uint32_t want = frames - got < DEC_STEP ? frames - got : DEC_STEP;
			uint32_t r = astream_read(f->stream, f->pcm + (size_t)got * ch, want);
			if (!r)
				break;
			got += r;
			__atomic_store_n(&f->ready, got, __ATOMIC_RELEASE);
		}
		if (got < frames) /* as astream_decode_all: silence after a short stream */
			memset(f->pcm + (size_t)got * ch, 0, (size_t)(frames - got) * ch * sizeof(int16_t));
		unsigned ms = (unsigned)((sceKernelGetProcessTimeWide() - t0) / 1000);
		if (ms >= 100)   /* the music, not the sound effects */
			tlog("audiotoolbox: %s decoded in the background: %.1f s of sound in %u ms", f->path,
			     f->info.sample_rate ? (double)frames / f->info.sample_rate : 0.0, ms);
		sceKernelLockLwMutex(&dec_lock, 1, NULL);
		astream_close(f->stream);   /* frees the file bytes */
		f->stream = NULL;
		__atomic_store_n(&f->ready, frames, __ATOMIC_RELEASE);
		__atomic_store_n(&f->dec, DEC_DONE, __ATOMIC_RELEASE);
		sceKernelUnlockLwMutex(&dec_lock, 1);
	}
	return 0;
}

/* Queues f; 0 when the decoder cannot take it (it is then decoded on its
 * first Read, as before). */
static int decode_in_background(at_file *f)
{
	if (dec_sema < 0) {
		sceKernelCreateLwMutex(&dec_lock, "eaf_decode", 0, 0, NULL);
		dec_sema = sceKernelCreateSema("eaf_decode", 0, 0, 0x7fffffff, NULL);
		/* below the game's threads, on the cores they leave idle (pthread 1's,
		 * the mixer's) */
		SceUID th = sceKernelCreateThread("eaf_decode", decoder_main, 0xA0, 0x10000, 0,
		                                  SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2, NULL);
		if (dec_sema < 0 || th < 0 || sceKernelStartThread(th, 0, NULL) < 0) {
			tlog("audiotoolbox: no decoder thread (0x%08x, 0x%08x)", (unsigned)dec_sema, (unsigned)th);
			dec_sema = -2;   /* not again */
			return 0;
		}
	}
	if (dec_sema < 0)
		return 0;
	uint64_t total = f->info.samples * (uint64_t)f->info.channels;
	if (f->info.samples > UINT32_MAX || total > SIZE_MAX / sizeof(int16_t))
		return 0;
	f->pcm = malloc(total ? (size_t)total * sizeof(int16_t) : sizeof(int16_t));
	if (!f->pcm)
		return 0;
	sceKernelLockLwMutex(&dec_lock, 1, NULL);
	f->dec = DEC_QUEUED;
	f->dec_next = NULL;
	if (dec_tail)
		dec_tail->dec_next = f;
	else
		dec_head = f;
	dec_tail = f;
	sceKernelUnlockLwMutex(&dec_lock, 1);
	sceKernelSignalSema(dec_sema, 1);
	return 1;
}

/* Waits, without the HLE lock, until the first `frames` frames are decoded. */
static void wait_decoded(at_file *f, uint64_t frames)
{
	if (f->dec == DEC_NONE)
		return;
	while (__atomic_load_n(&f->dec, __ATOMIC_ACQUIRE) != DEC_DONE &&
	       __atomic_load_n(&f->ready, __ATOMIC_ACQUIRE) < frames)
		HLE_BLOCKING(sceKernelDelayThread(500));
}

/* Takes f back from the decoder: drops it from the queue, or stops its
 * decoding and waits for that. */
static void decode_cancel(at_file *f)
{
	if (f->dec == DEC_NONE)
		return;
	sceKernelLockLwMutex(&dec_lock, 1, NULL);
	if (f->dec == DEC_QUEUED) {
		at_file *prev = NULL;
		for (at_file *q = dec_head; q; prev = q, q = q->dec_next)
			if (q == f) {
				if (prev)
					prev->dec_next = f->dec_next;
				else
					dec_head = f->dec_next;
				if (dec_tail == f)
					dec_tail = prev;
				break;
			}
		f->dec = DEC_DONE;   /* the semaphore's extra count finds the queue without it */
	}
	__atomic_store_n(&f->cancel, 1, __ATOMIC_RELEASE);
	sceKernelUnlockLwMutex(&dec_lock, 1);
	while (__atomic_load_n(&f->dec, __ATOMIC_ACQUIRE) != DEC_DONE)
		HLE_BLOCKING(sceKernelDelayThread(500));
}

static at_file *find_file(void *ref)
{
	for (at_file *f = files; f; f = f->next)
		if (f == ref)
			return f;
	return NULL;
}

static double client_rate(const at_file *f) { return f->has_client ? f->client.sample_rate : f->info.sample_rate; }

/* frames at the client's sample rate */
static uint64_t client_frames(const at_file *f)
{
	double rate = client_rate(f);
	if (rate == f->info.sample_rate)
		return f->info.samples;
	return (uint64_t)floor((double)f->info.samples * rate / f->info.sample_rate + 0.5);
}

/* The PCM at the client's rate (s16, file channels), *frames long; NULL when
 * out of memory. Decodes on first use, resamples when the rate differs. */
static const int16_t *client_data(at_file *f, uint64_t *frames)
{
	if (!f->pcm) {
		f->pcm = astream_decode_all(f->stream);
		if (!f->pcm)
			return NULL;
		astream_close(f->stream);       /* frees the file bytes */
		f->stream = NULL;
	}
	double rate = client_rate(f), src_rate = f->info.sample_rate;
	if (rate == src_rate) {
		*frames = f->info.samples;
		return f->pcm;
	}
	if (!f->conv || f->conv_rate != rate) {
		int ch = f->info.channels;
		uint64_t n = f->info.samples, m = client_frames(f);
		free(f->conv);
		f->conv = malloc((size_t)m * ch * sizeof(int16_t) + sizeof(int16_t));
		float *plane = malloc((size_t)n * sizeof(float) + sizeof(float));
		float *out = malloc((size_t)m * sizeof(float) + sizeof(float));
		if (!f->conv || !plane || !out) {
			free(f->conv);
			free(plane);
			free(out);
			f->conv = NULL;
			return NULL;
		}
		for (int c = 0; c < ch; c++) {
			for (uint64_t i = 0; i < n; i++)
				plane[i] = f->pcm[i * ch + c] / 32768.0f;
			audio_resample(plane, (uint32_t)n, src_rate, rate, out, (uint32_t)m, 0);
			for (uint64_t i = 0; i < m; i++) {
				double v = floor(out[i] * 32768.0 + 0.5);
				f->conv[i * ch + c] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
			}
		}
		free(plane);
		free(out);
		f->conv_rate = rate;
		f->conv_frames = m;
	}
	*frames = f->conv_frames;
	return f->conv;
}

/* ---- writePCM: client-format output ------------------------------------------- */

typedef struct { uint8_t *data; uint8_t *size_at; uint32_t size; } at_buf;

typedef struct {
	const asbd *f;
	int is_float, be, is_signed, sb, shift;
} pcm_writer;

/* byte k (little-endian order) of value * 2^shift in two's complement */
static uint8_t shifted_byte(int64_t value, int shift, int k)
{
	int bit = 8 * k - shift;
	if (bit <= -8)
		return 0;
	if (bit < 0)
		return (uint8_t)((uint64_t)value << -bit);
	if (bit >= 63)
		return value < 0 ? 0xff : 0;
	return (uint8_t)(value >> bit);
}

static void put(const pcm_writer *w, uint8_t *a, double x)
{
	const asbd *f = w->f;
	uint8_t le[8];
	int n;
	if (w->is_float) {
		if (f->bits == 32) {
			float v = (float)x;
			memcpy(le, &v, 4);
			n = 4;
		} else {
			memcpy(le, &x, 8);
			n = 8;
		}
		for (int k = 0; k < n; k++)
			a[w->be ? n - 1 - k : k] = le[k];
		return;
	}
	double full = ldexp(1.0, (int)f->bits - 1);
	double v = floor(x * full + 0.5);
	if (v > full - 1)
		v = full - 1;
	else if (v < -full)
		v = -full;
	if (!w->is_signed)
		v += full;
	for (int k = 0; k < w->sb; k++)
		a[w->be ? w->sb - 1 - k : k] = shifted_byte((int64_t)v, w->shift, k);
}

/* sample of client channel c at frame i: the file channel min(c, last);
 * stereo to mono is averaged */
static double sample(const int16_t *src, int src_ch, int mix_down, int c, uint64_t i)
{
	if (mix_down)
		return (src[i * 2] / 32768.0 + src[i * 2 + 1] / 32768.0) * 0.5;
	return src[i * src_ch + (c < src_ch ? c : src_ch - 1)] / 32768.0;
}

static void write_pcm(const int16_t *src, int src_ch, uint64_t from, uint32_t count, const asbd *f, at_buf *bufs, uint32_t nb)
{
	pcm_writer w = { f, (f->flags & FLAG_FLOAT) != 0, 0, 0, 0, 0 };
	w.be = (f->flags & FLAG_BIG_ENDIAN) != 0 && f->bits > 8;
	w.is_signed = w.is_float || (f->flags & FLAG_SIGNED) != 0;
	int non_inter = (f->flags & FLAG_NON_INTERLEAVED) != 0;
	w.sb = (int)(non_inter ? f->bytes_per_frame : f->bytes_per_frame / f->channels);
	w.shift = (f->flags & FLAG_ALIGNED_HIGH) && !w.is_float ? w.sb * 8 - (int)f->bits : 0;
	int mix_down = src_ch == 2 && f->channels == 1;
	uint32_t bpf = f->bytes_per_frame, nch = f->channels;
	if (!non_inter) {
		uint8_t *data = bufs[0].data;
		if (!w.is_float && w.is_signed && w.sb == 2 && !w.be && !w.shift && !mix_down && bpf == 2 * nch) {
			/* the game's format: interleaved s16le, a copy of the decoded samples */
			for (uint32_t i = 0; i < count; i++)
				for (uint32_t c = 0; c < nch; c++) {
					int16_t v = src[(from + i) * src_ch + ((int)c < src_ch ? (int)c : src_ch - 1)];
					memcpy(data + ((size_t)i * nch + c) * 2, &v, 2);
				}
			return;
		}
		for (uint32_t i = 0; i < count; i++)
			for (uint32_t c = 0; c < nch; c++)
				put(&w, data + (size_t)i * bpf + (size_t)c * w.sb, sample(src, src_ch, mix_down, (int)c, from + i));
		return;
	}
	for (uint32_t c = 0; c < nb && c < nch; c++)
		for (uint32_t i = 0; i < count; i++)
			put(&w, bufs[c].data + (size_t)i * bpf, sample(src, src_ch, mix_down, (int)c, from + i));
}

/* ---- ExtAudioFile ------------------------------------------------------------- */

int hle_ExtAudioFileOpenURL(id url, void *out)
{
	uint8_t *ref = out;
	uint32_t zero = 0;
	if (!ref)
		return ERR_PARAM;
	const char *raw = url ? nsstr_utf8((id)MSG(url, S("path"))) : NULL;
	if (!raw) {
		memcpy(ref, &zero, 4);
		return url ? ERR_FILE_NOT_FOUND : ERR_PARAM;
	}
	char *path = vfs_normalize(raw);
	uint32_t size = 0;
	/* read audio file without holding the HLE lock */
	uint8_t *bytes = path ? vfs_read_all_blocking(path, &size) : NULL;
	if (!bytes) {
		free(path);
		memcpy(ref, &zero, 4);
		return ERR_FILE_NOT_FOUND;
	}
	audio_stream *s = astream_open(bytes, size, 1);
	at_file *f = s ? calloc(1, sizeof(*f)) : NULL;
	if (!f) {
		if (s)
			astream_close(s);
		else
			free(bytes);
		objc_warn_once(path, "audiotoolbox: %s is not audio this port can decode", path);
		free(path);
		memcpy(ref, &zero, 4);
		return ERR_UNSUPPORTED_FILE_TYPE;
	}
	f->path = path;
	f->stream = s;
	f->bytes = bytes;
	f->info = *astream_info(s);
	file_format(&f->info, &f->file);
	f->next = files;
	files = f;
	if (f->info.format != AUDIO_WAV)   /* a WAV is decoded only if a Read needs it (wav_copy) */
		decode_in_background(f);
	uint32_t handle = (uint32_t)(uintptr_t)f;
	memcpy(ref, &handle, 4);
	return 0;
}

int hle_ExtAudioFileDispose(void *ref)
{
	at_file *f = find_file(ref);
	if (!f)
		return ERR_PARAM;
	for (at_file **pp = &files; *pp; pp = &(*pp)->next)
		if (*pp == f) {
			*pp = f->next;
			break;
		}
	decode_cancel(f);
	astream_close(f->stream);
	free(f->pcm);
	free(f->conv);
	free(f->path);
	free(f);
	return 0;
}

static void fourcc_str(uint32_t id, char out[5])
{
	for (int k = 0; k < 4; k++) {
		char ch = (char)(id >> (24 - 8 * k));
		out[k] = ch >= 32 && ch < 127 ? ch : '?';
	}
	out[4] = 0;
}

int hle_ExtAudioFileGetProperty(void *ref, unsigned int id, void *io_size, void *out)
{
	at_file *f = find_file(ref);
	if (!f || !io_size || !out)
		return ERR_PARAM;
	uint32_t have, need;
	memcpy(&have, io_size, 4);
	if (id == PROP_FILE_DATA_FORMAT || id == PROP_CLIENT_DATA_FORMAT) {
		need = 40;
	} else if (id == PROP_FILE_LENGTH_FRAMES) {
		need = 8;
	} else {
		char key[32], cc[5];
		fourcc_str(id, cc);
		snprintf(key, sizeof(key), "eaf-get-%08x", id);
		objc_warn_once(key, "audiotoolbox: ExtAudioFileGetProperty '%s' unsupported", cc);
		return ERR_INVALID_PROPERTY;
	}
	if (have < need)
		return ERR_INVALID_PROPERTY_SIZE;
	if (id == PROP_FILE_DATA_FORMAT) {
		write_asbd(out, &f->file);
	} else if (id == PROP_CLIENT_DATA_FORMAT) {
		write_asbd(out, f->has_client ? &f->client : &f->file);
	} else {
		/* SInt64 frames at the file's own sample rate (Apple's convention) */
		int64_t n = (int64_t)f->info.samples;
		memcpy(out, &n, 8);
	}
	memcpy(io_size, &need, 4);
	return 0;
}

int hle_ExtAudioFileSetProperty(void *ref, unsigned int id, unsigned int size, void *data)
{
	at_file *f = find_file(ref);
	if (!f || !data)
		return ERR_PARAM;
	if (id != PROP_CLIENT_DATA_FORMAT) {
		char key[32], cc[5];
		fourcc_str(id, cc);
		snprintf(key, sizeof(key), "eaf-set-%08x", id);
		objc_warn_once(key, "audiotoolbox: ExtAudioFileSetProperty '%s' unsupported", cc);
		return ERR_INVALID_PROPERTY;
	}
	if (size < 40)
		return ERR_INVALID_PROPERTY_SIZE;
	asbd fmt;
	read_asbd(data, &fmt);
	int bad = check_client(&fmt);
	if (bad)
		return bad;
	double old_rate = client_rate(f);
	f->client = fmt;
	f->has_client = 1;
	f->pos = (uint64_t)floor((double)f->pos * fmt.sample_rate / old_rate + 0.5);
	return 0;
}

int hle_ExtAudioFileSeek(void *ref, int64_t frame)
{
	at_file *f = find_file(ref);
	if (!f)
		return ERR_PARAM;
	if (frame < 0)
		return ERR_INVALID_SEEK;
	uint64_t n = client_frames(f);
	f->pos = (uint64_t)frame < n ? (uint64_t)frame : n;
	return 0;
}

/* 1 when a Read in client format c is a copy of the file's bytes: an integer
 * PCM WAV still in the decoder's hands (not decoded), and c the same rate,
 * channels, interleaving and sample layout (8-bit unsigned, or signed little
 * endian above). supports 8-bit mono 22,050 Hz WAV and
 * it asks for just that, so nothing is ever decoded. */
static int wav_copy(const at_file *f, const asbd *c)
{
	const audio_info *i = &f->info;
	if (i->format != AUDIO_WAV || i->codec != 1 || !f->stream || f->dec != DEC_NONE || f->pcm)
		return 0;
	uint32_t bytes = (uint32_t)(i->bits + 7) / 8;
	int is_signed = (c->flags & FLAG_SIGNED) != 0;
	static int said;
	int ok = c->format_id == FORMAT_LPCM && !(c->flags & (FLAG_FLOAT | FLAG_NON_INTERLEAVED)) &&
	         c->sample_rate == i->sample_rate && c->channels == (uint32_t)i->channels &&
	         c->bits == (uint32_t)i->bits && bytes * 8 == (uint32_t)i->bits &&
	         c->bytes_per_frame == i->block_align && bytes * (uint32_t)i->channels == i->block_align &&
	         (bytes == 1 ? !is_signed : is_signed && (c->flags & FLAG_BIG_ENDIAN) == 0);
	if (!(said & (1 << ok))) {
		said |= 1 << ok;
		tlog("audiotoolbox: %s: %s (client %.0f Hz, %u ch, %u-bit, flags 0x%x; file %u Hz, %d ch, %d-bit)", f->path,
		     ok ? "reads copy the WAV's samples as stored" : "reads convert the WAV's samples", c->sample_rate,
		     (unsigned)c->channels, (unsigned)c->bits, (unsigned)c->flags, (unsigned)i->sample_rate, i->channels, i->bits);
	}
	return ok;
}

int hle_ExtAudioFileRead(void *ref, void *io_frames, void *abl)
{
	at_file *f = find_file(ref);
	if (!f || !io_frames || !abl)
		return ERR_PARAM;
	if (!f->has_client && f->file.format_id != FORMAT_LPCM)
		return ERR_NON_PCM_CLIENT_FORMAT;
	const asbd *fmt = f->has_client ? &f->client : &f->file;
	/* AudioBufferList: mNumberBuffers, then {mNumberChannels, mDataByteSize, mData}
	 * (differs: more than 64 buffers is refused as a bad list) */
	uint8_t *list = abl;
	uint32_t nb;
	memcpy(&nb, list, 4);
	if (!nb || nb > 64)
		return ERR_PARAM;
	at_buf bufs[64];
	for (uint32_t i = 0; i < nb; i++) {
		uint32_t w[3];
		memcpy(w, list + 4 + 12 * i, 12);
		bufs[i].size_at = list + 4 + 12 * i + 4;
		bufs[i].size = w[1];
		bufs[i].data = (uint8_t *)(uintptr_t)w[2];
		if (!bufs[i].data)
			return ERR_PARAM;
	}
	if ((fmt->flags & FLAG_NON_INTERLEAVED) && nb < fmt->channels)
		return ERR_PARAM;
	uint32_t want;
	memcpy(&want, io_frames, 4);
	if (nb == 1 && wav_copy(f, fmt)) {
		/* the client's format is the file's own: the frames are copied as stored */
		uint32_t align = f->info.block_align;
		uint64_t left = f->info.samples > f->pos ? f->info.samples - f->pos : 0;
		uint32_t count = want < left ? want : (uint32_t)left;
		if (bufs[0].size / align < count)
			count = bufs[0].size / align;
		memcpy(bufs[0].data, f->bytes + f->info.data_offset + f->pos * align, (size_t)count * align);
		uint32_t bytes = count * align;
		memcpy(bufs[0].size_at, &bytes, 4);
		memcpy(io_frames, &count, 4);
		f->pos += count;
		return 0;
	}
	if (!f->pcm && f->dec == DEC_NONE)
		decode_in_background(f);   /* a WAV in another format than the file's */
	/* the decoder's frames this read needs (all of them for a resampled read) */
	if (client_rate(f) == f->info.sample_rate)
		wait_decoded(f, f->pos + want);
	else
		wait_decoded(f, f->info.samples);
	uint64_t frames;
	const int16_t *pcm = client_data(f, &frames);
	if (!pcm) {
		objc_warn_once("eaf-oom", "audiotoolbox: out of memory decoding %s", f->path);
		return ERR_UNSPECIFIED;
	}
	uint64_t left = frames > f->pos ? frames - f->pos : 0;
	uint32_t count = want < left ? want : (uint32_t)left;
	for (uint32_t i = 0; i < nb; i++)
		if (fmt->bytes_per_frame && bufs[i].size / fmt->bytes_per_frame < count)
			count = bufs[i].size / fmt->bytes_per_frame;
	if (count > 0)
		write_pcm(pcm, f->info.channels, f->pos, count, fmt, bufs, nb);
	uint32_t bytes = count * fmt->bytes_per_frame;
	for (uint32_t i = 0; i < nb; i++)
		memcpy(bufs[i].size_at, &bytes, 4);
	memcpy(io_frames, &count, 4);
	f->pos += count;
	return 0;
}

/* ---- AudioSession --------------------------------------------------------------- */

static struct {
	int initialized, active;
	uintptr_t listener;         /* AudioSessionInterruptionListener (guest code) */
	uint32_t client_data;
	float io_duration;          /* preferred IO buffer duration ('iobd'), 0: none */
	double preferred_rate;      /* 'hwsr', 0: none (the hardware stays at 44.1 kHz) */
	uint32_t category, mode, mix_with_others, default_to_speaker, bluetooth_input, duck, override_route;
} session = { .category = CATEGORY_SOLO_AMBIENT, .mode = MODE_DEFAULT };

/* the UInt32 properties a game may set and read back */
static uint32_t *uint32_property(uint32_t id)
{
	switch (id) {
	case SP_CATEGORY: return &session.category;
	case SP_MODE: return &session.mode;
	case SP_MIX_WITH_OTHERS: return &session.mix_with_others;
	case SP_DEFAULT_TO_SPEAKER: return &session.default_to_speaker;
	case SP_BLUETOOTH_INPUT: return &session.bluetooth_input;
	case SP_DUCK: return &session.duck;
	case SP_OVERRIDE_ROUTE: return &session.override_route;
	}
	return NULL;
}

static int unsupported_property(const char *how, uint32_t id)
{
	char key[32], cc[5];
	fourcc_str(id, cc);
	snprintf(key, sizeof(key), "as-%s-%08x", how, (unsigned)id);
	objc_warn_once(key, "audiosession: AudioSession%sProperty '%s' is not supported", how, cc);
	return ERR_SESSION_UNSUPPORTED_PROPERTY;
}

uint32_t audio_session_io_frames(void)
{
	double frames = (session.io_duration > 0 ? session.io_duration : 1024 / AUDIO_HW_RATE) * AUDIO_HW_RATE;
	uint32_t n = 128;
	while (n < 4096 && n * 1.41421356 < frames)   /* the nearest power of two (on a log scale) */
		n *= 2;
	return n;
}

int hle_AudioSessionInitialize(void *run_loop, void *mode, void *listener, void *client_data)
{
	(void)run_loop;
	(void)mode;
	if (session.initialized)
		return ERR_SESSION_ALREADY_INITIALIZED;
	session.initialized = 1;
	session.listener = (uintptr_t)listener;
	session.client_data = (uint32_t)(uintptr_t)client_data;
	return 0;
}

int hle_AudioSessionGetProperty(unsigned int id, void *io_size, void *out)
{
	if (!session.initialized)
		return ERR_SESSION_NOT_INITIALIZED;
	if (!io_size || !out)
		return ERR_PARAM;
	uint32_t have, need = 4, *p = uint32_property(id);
	union { double d; float f; uint32_t u; } v = { 0 };
	memcpy(&have, io_size, 4);
	if (p && id != SP_OVERRIDE_ROUTE) {
		v.u = *p;
	} else {
		switch (id) {
		case SP_SAMPLE_RATE:
			v.d = AUDIO_HW_RATE;
			need = 8;
			break;
		case SP_PREFERRED_SAMPLE_RATE:
			v.d = session.preferred_rate > 0 ? session.preferred_rate : AUDIO_HW_RATE;
			need = 8;
			break;
		case SP_OUTPUT_CHANNELS: v.u = 2; break;
		case SP_INPUT_CHANNELS: v.u = 0; break;           /* no microphone */
		case SP_INPUT_AVAILABLE: v.u = 0; break;
		case SP_OTHER_AUDIO: v.u = 0; break;              /* nothing else plays on the Vita */
		case SP_OUTPUT_VOLUME: v.f = 1; break;
		case SP_INPUT_LATENCY: v.f = 0; break;
		case SP_OUTPUT_LATENCY: v.f = OUTPUT_LATENCY; break;
		case SP_IO_DURATION: v.f = (float)(audio_session_io_frames() / AUDIO_HW_RATE); break;
		case SP_PREFERRED_IO_DURATION:
			v.f = session.io_duration > 0 ? session.io_duration : (float)(audio_session_io_frames() / AUDIO_HW_RATE);
			break;
		case SP_ROUTE:
			if (have < 4)
				return ERR_SESSION_BAD_PROPERTY_SIZE;
			v.u = nsstr_new("Speaker");               /* a CFStringRef the caller releases */
			break;
		default:
			return unsupported_property("Get", id);
		}
	}
	if (have < need)
		return ERR_SESSION_BAD_PROPERTY_SIZE;
	memcpy(out, &v, need);
	memcpy(io_size, &need, 4);
	return 0;
}

int hle_AudioSessionSetProperty(unsigned int id, unsigned int size, void *data)
{
	if (!session.initialized)
		return ERR_SESSION_NOT_INITIALIZED;
	if (!data)
		return ERR_PARAM;
	uint32_t *p = uint32_property(id);
	if (p) {
		if (size != 4)
			return ERR_SESSION_BAD_PROPERTY_SIZE;
		memcpy(p, data, 4);
		return 0;
	}
	if (id == SP_PREFERRED_IO_DURATION) {
		float d;
		if (size != 4)
			return ERR_SESSION_BAD_PROPERTY_SIZE;
		memcpy(&d, data, 4);
		session.io_duration = d > 0 && d < 1 ? d : 0;
		audiounit_io_changed();           /* a started RemoteIO unit takes the new slice */
		return 0;
	}
	if (id == SP_PREFERRED_SAMPLE_RATE) {
		double r;
		if (size != 8)
			return ERR_SESSION_BAD_PROPERTY_SIZE;
		memcpy(&r, data, 8);
		session.preferred_rate = r > 0 ? r : 0;
		return 0;
	}
	return unsupported_property("Set", id);
}

int hle_AudioSessionSetActive(unsigned int active)
{
	if (!session.initialized)
		return ERR_SESSION_NOT_INITIALIZED;
	session.active = (active & 0xff) != 0;   /* Boolean: the low byte */
	return 0;
}

static void interruption_callout(void *arg)
{
	if (session.listener)
		GUEST_CALL(session.listener, session.client_data, (uint32_t)(uintptr_t)arg);
}

int audio_session_interruption(int begin)
{
	if (!session.listener)
		return 0;
	rl_post(interruption_callout, (void *)(uintptr_t)(begin ? 1 : 0));
	return 1;
}

/* ---- system sounds (AudioServicesPlaySystemSound)
 * WAV files of the bundle), decoded whole when made, each on a voice of its own.
 * A completion routine runs from the run loop once
 * the sound has finished. ---- */

#define MAX_SOUNDS 32
#define SOUND_ID_BASE 0x10000

static struct {
	int used, voice, playing;
	int16_t *pcm;
	uint32_t frames, rate;
	int channels;
	uint32_t proc, data;            /* AudioServicesSystemSoundCompletionProc and its client data */
} sounds[MAX_SOUNDS];

static int sound_index(unsigned int id)
{
	int i = (int)id - SOUND_ID_BASE;
	return i >= 0 && i < MAX_SOUNDS && sounds[i].used ? i : -1;
}

static void sounds_tick(double now_ms, void *arg)
{
	(void)now_ms;
	(void)arg;
	for (int i = 0; i < MAX_SOUNDS; i++) {
		if (!sounds[i].used || !sounds[i].playing || mixer_voice_playing(sounds[i].voice))
			continue;
		sounds[i].playing = 0;
		if (sounds[i].proc)              /* may dispose of the sound */
			GUEST_CALL(sounds[i].proc, SOUND_ID_BASE + i, sounds[i].data);
	}
}

int hle_AudioServicesCreateSystemSoundID(id url, unsigned int *out)
{
	id path = url ? MSG(url, S("path")) : 0;
	const char *p = path ? nsstr_utf8(path) : NULL;
	uint32_t n = 0;
	uint8_t *bytes = p ? vfs_read_all(p, &n) : NULL;
	audio_stream *st = bytes ? astream_open(bytes, n, 1) : NULL;
	if (!st) {
		free(bytes);
		objc_warn_once(p ? p : "sysound", "audiotoolbox: system sound %s cannot be read", p ? p : "(no path)");
		return ERR_UNSPECIFIED;
	}
	int i = 0;
	while (i < MAX_SOUNDS && sounds[i].used)
		i++;
	int16_t *pcm = i < MAX_SOUNDS ? astream_decode_all(st) : NULL;
	if (!pcm) {
		astream_close(st);
		return ERR_UNSPECIFIED;
	}
	const audio_info *info = astream_info(st);
	memset(&sounds[i], 0, sizeof(sounds[i]));
	sounds[i].used = 1;
	sounds[i].pcm = pcm;
	sounds[i].frames = (uint32_t)info->samples;
	sounds[i].rate = info->sample_rate;
	sounds[i].channels = info->channels > 1 ? 2 : 1;
	astream_close(st);
	static int ticking;
	if (!ticking) {
		ticking = 1;
		rl_add_frame_source(sounds_tick, NULL);
	}
	if (out)
		*out = SOUND_ID_BASE + i;
	return 0;
}

int hle_AudioServicesDisposeSystemSoundID(unsigned int sound)
{
	int i = sound_index(sound);
	if (i < 0)
		return ERR_UNSPECIFIED;
	if (sounds[i].voice) {
		mixer_voice_stop(sounds[i].voice);
		mixer_voice_free(sounds[i].voice);
	}
	free(sounds[i].pcm);
	memset(&sounds[i], 0, sizeof(sounds[i]));
	return 0;
}

int hle_AudioServicesAddSystemSoundCompletion(unsigned int sound, void *runloop, void *mode, uint32_t proc, uint32_t data)
{
	(void)runloop;
	(void)mode;
	int i = sound_index(sound);
	if (i < 0)
		return ERR_UNSPECIFIED;
	sounds[i].proc = proc;
	sounds[i].data = data;
	return 0;
}

void hle_AudioServicesRemoveSystemSoundCompletion(unsigned int sound)
{
	int i = sound_index(sound);
	if (i >= 0)
		sounds[i].proc = sounds[i].data = 0;
}

void hle_AudioServicesPlaySystemSound(unsigned int sound)
{
	int i = sound_index(sound);
	if (i < 0)
		return;                         /* kSystemSoundID_Vibrate and the like */
	if (!sounds[i].voice)
		sounds[i].voice = mixer_voice_new();
	mixer_voice_update(sounds[i].voice, 1, 0, 1, 0);
	mixer_voice_play_pcm(sounds[i].voice, sounds[i].pcm, sounds[i].frames, sounds[i].channels, sounds[i].rate, 0);
	sounds[i].playing = 1;
}

/* route and interruption listeners: the Vita's audio never changes route */
int hle_AudioSessionAddPropertyListener(unsigned int prop, uint32_t proc, uint32_t data)
{
	(void)prop;
	(void)proc;
	(void)data;
	return 0;
}

/* ---- AudioFileStream: only the dead AudioStreamer class uses it (AudioFile and
 * AudioQueue are in audioqueue.c) ---- */

#define AT_STUB(name) \
	int hle_##name(void) \
	{ \
		objc_warn_once(#name, "audiotoolbox: " #name " called (AudioStreamer is not supported)"); \
		return ERR_UNSPECIFIED; \
	}

AT_STUB(AudioFileStreamClose)
AT_STUB(AudioFileStreamGetProperty)
AT_STUB(AudioFileStreamGetPropertyInfo)
AT_STUB(AudioFileStreamOpen)
AT_STUB(AudioFileStreamParseBytes)
AT_STUB(AudioFileStreamSeek)
