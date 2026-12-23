/*
 * Internal API of the iOS audio HLE modules (mixer, AudioUnit, AudioQueue,
 * AudioToolbox, AVAudioPlayer, OpenAL, and decoder).
 */
#ifndef AUDIO_AUDIO_H
#define AUDIO_AUDIO_H

#include <stddef.h>
#include <stdint.h>

/* ---- stream facts (decoder.c, mp3info.js) ---------------------------------- */

#define MP3_DECODER_DELAY 529    /* mpg123/FFmpeg Layer III decoder delay (528 + 1) */

enum { AUDIO_NONE = 0, AUDIO_MP3 = 1, AUDIO_WAV = 2 };
enum { VBR_NONE = 0, VBR_XING, VBR_INFO, VBR_VBRI };

typedef struct {
	int format;                  /* AUDIO_MP3 or AUDIO_WAV */
	uint32_t sample_rate;
	int channels;
	/* MPEG */
	int version10;               /* MPEG version x 10: 10, 20 or 25 (2.5) */
	int layer;
	uint32_t bitrate;            /* bit/s of the first frame */
	uint32_t samples_per_frame;
	uint32_t first_frame;        /* byte offset of the first frame (the tag frame if any) */
	uint32_t frames;             /* audio frames walked */
	uint32_t resyncs;
	int vbr;                     /* VBR_*: a Xing/Info/VBRI frame (metadata, not audio) */
	int64_t vbr_frames, vbr_bytes;   /* -1 when the tag has no such field */
	int lame;                    /* LAME/Lavf/Lavc tag: delay and padding are valid */
	char lame_version[10];
	uint32_t lame_delay, lame_padding;
	/* WAV */
	int codec, bits;             /* WAVE format tag (1 PCM, 3 float), bits per sample */
	uint32_t data_offset, data_size, block_align;
	/* both */
	uint64_t raw_samples;        /* frames * samples_per_frame (WAV: whole blocks) */
	uint64_t skip;               /* leading samples a gapless decoder drops */
	uint64_t samples;            /* exact PCM frame count */
	double duration;             /* samples / sample_rate */
} audio_info;

/* audioInfo(): wavInfo, else mp3Info. 1 with *out filled, 0 when the bytes are
 * neither. offsets (may be NULL; MPEG only) gets the malloc'ed byte offset of
 * every walked audio frame (out->frames entries, NULL when there are none). */
int audio_info_parse(const uint8_t *b, uint32_t n, audio_info *out, uint32_t **offsets);

/* ---- PCM streams (decoder.c) ---------------------------------------------- */

/* A file's audio as s16 interleaved frames at its own rate (info.channels
 * channels, WAV files of more than 2 channels included), exactly info.samples
 * frames long and aligned like FFmpeg's output (decoder.c). Reading MPEG audio
 * decodes it a frame at a time, so a stream can also be played while it
 * decodes (AVAudioPlayer). Not thread-safe: one user at a time. */
typedef struct audio_stream audio_stream;

/* NULL when the bytes are neither MPEG audio nor WAV (or out of memory).
 * `bytes` must stay valid while the stream lives; own: freed by astream_close. */
audio_stream *astream_open(const uint8_t *bytes, uint32_t n, int own);
void astream_close(audio_stream *s);
const audio_info *astream_info(const audio_stream *s);
void astream_seek(audio_stream *s, uint64_t frame);          /* clamped to info.samples */
uint64_t astream_tell(const audio_stream *s);
/* Up to `frames` frames into out (frames * channels samples); 0 at the end. */
uint32_t astream_read(audio_stream *s, int16_t *out, uint32_t frames);
/* The whole stream from frame 0: malloc'ed, info.samples * channels samples
 * (at least one allocated sample), NULL when out of memory. */
int16_t *astream_decode_all(audio_stream *s);

/* resample() of decoder.js (windowed sinc, Lanczos a = 3, cutoff lowered when
 * downsampling): out[i] is the input at position start + i * src_rate / dst_rate;
 * input outside src counts as silence. */
void audio_resample(const float *src, uint32_t n, double src_rate, double dst_rate,
	float *out, uint32_t out_len, double start);

/* ---- mixer (mixer.c) ------------------------------------------------------ */

#define MIX_RATE 48000

/* Seconds on the process-time clock used by audio sources and players. */
double mixer_clock(void);

/* Starts the mixer thread once (game thread; idempotent). mixer_voice_new and
 * AudioComponentInstanceNew call it. */
void mixer_start(void);

/* A voice plays one source at a time; > 0, never reused while allocated. The
 * first call starts the mixer thread. */
int mixer_voice_new(void);
void mixer_voice_free(int v);
/* Gain (linear), pan (-1..1, equal power like a Web Audio StereoPanner),
 * pitch (playback rate factor) and the passes left after the current one
 * (-1 forever, 0 none, MIX_KEEP_LOOPS: unchanged, as the voice counts them
 * down while it plays). Takes effect at the next mixed frame. */
#define MIX_KEEP_LOOPS (-2)
void mixer_voice_update(int v, float gain, float pan, float pitch, int loops);
/* Play s16 interleaved PCM (1 or 2 channels; `frames` frames at `rate`) from
 * frame `offset` (fractional). The PCM must stay valid until the voice is
 * stopped, restarted, freed or the PCM is mixer_forget_pcm'ed. */
void mixer_voice_play_pcm(int v, const int16_t *pcm, uint32_t frames, int channels,
	uint32_t rate, double offset);
/* Play a stream from frame `offset`; the mixer thread decodes it as it plays.
 * The stream belongs to the voice until it is stopped, restarted, freed or
 * mixer_forget_stream'ed (no other use meanwhile). */
void mixer_voice_play_stream(int v, audio_stream *s, double offset);
void mixer_voice_stop(int v);
/* Queue mode (OpenAL streaming): queue_start empties the voice's queue and
 * sets its format; queue_add appends a PCM buffer (0 when the queue is full),
 * which must stay valid until it is finished or the voice stops; queue_go
 * starts at the first buffer. The voice stops when the queue runs dry.
 * queue_done returns how many buffers finished since it was last called. */
#define MIX_QUEUE_MAX 32
void mixer_voice_queue_start(int v, int channels, uint32_t rate);
int mixer_voice_queue_add(int v, const int16_t *pcm, uint32_t frames);
void mixer_voice_queue_go(int v);
int mixer_voice_queue_done(int v);
/* Source frames a queue-mode voice has played since queue_start: the finished
 * buffers and the position in the current one (AudioQueue's sample time). */
uint64_t mixer_voice_queue_played(int v);
/* A paused voice is not mixed and keeps its position. */
void mixer_voice_pause(int v, int paused);
int mixer_voice_playing(int v);              /* 0 once stopped or finished */
/* Stop every voice that plays this PCM / stream (before freeing it). */
void mixer_forget_pcm(const int16_t *pcm);
void mixer_forget_stream(audio_stream *s);

/* ---- RemoteIO (audiounit.c) and the AudioSession (audiotoolbox.c) --------- */

/* The "hardware" sample rate the AudioSession reports ('chsr') and RemoteIO's
 * default client format runs at: 44.1 kHz, as the iPhones of the time. The
 * game's sound effect mixer assumes it (CT_SndResource::GetFrameCount). */
#define AUDIO_HW_RATE 44100.0

/* The IO buffer of the emulated hardware in frames at AUDIO_HW_RATE: the
 * session's preferred IO buffer duration ('iobd') rounded to the nearest
 * power of two (128..4096), 1024 (23 ms, iOS's default) when none was set. */
uint32_t audio_session_io_frames(void);

/* The lock of the units; mixer_start calls it before the thread exists. */
void audiounit_setup(void);
/* Mixer thread, once per output grain and outside the mixer lock: renders
 * the started units (their callbacks are guest code) and adds them to acc
 * (frames stereo frames at MIX_RATE, s16 scale). */
void audiounit_render(float *acc, int frames);
/* Game thread: the session's IO buffer duration changed; started units take
 * the new slice size. */
void audiounit_io_changed(void);

/* ---- hooks for the platform (audiotoolbox.c) ------------------------------- */

/* Deliver an AudioSession interruption (suspend: begin = 1, resume: 0) to the
 * listener the game registered, as a run loop callout. Main thread only.
 * 0 when no listener is registered yet. */
int audio_session_interruption(int begin);

#endif
