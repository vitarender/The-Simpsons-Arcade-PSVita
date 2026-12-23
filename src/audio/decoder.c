/*
 * Audio decoder and resampler (MP3, WAV, CAF, IMA-ADPCM) using dr_mp3 / dr_wav.
 */
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define DR_MP3_IMPLEMENTATION
#define DR_MP3_NO_STDIO
#include "dr_mp3.h"

#include "audio.h"

#define SYNC_LIMIT (1 << 16)    /* bytes searched for the next frame (findSync) */
#define PRIME_BYTES 2048        /* stream bytes decoded before a seek target (see ensure_frame) */

/* ---- frame headers ---------------------------------------------------------- */

typedef struct {
	int version10, layer, crc;
	uint32_t bitrate, sample_rate;
	int padding, mode, channels;
	uint32_t samples, size;     /* PCM frames it decodes to; whole frame in bytes */
} mp3_header;

/* kbit/s by bitrate index 0..14 (15 is invalid, 0 is free format: unsupported) */
static const uint16_t BITRATES[5][15] = {
	{ 0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448 },   /* v1 l1 */
	{ 0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384 },      /* v1 l2 */
	{ 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320 },       /* v1 l3 */
	{ 0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256 },      /* v2 l1 */
	{ 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160 },          /* v2 l2, l3 */
};
static const uint32_t RATES[3][3] = { { 44100, 48000, 32000 }, { 22050, 24000, 16000 }, { 11025, 12000, 8000 } };
static const int VERSIONS[4] = { 25, 0, 20, 10 };   /* header bits 20..19 */

/* frameHeader(): the 4-byte header at b[o], 0 when it is not a valid one */
static int frame_header(const uint8_t *b, uint32_t n, uint64_t o, mp3_header *h)
{
	if (o + 4 > n || b[o] != 0xff || (b[o + 1] & 0xe0) != 0xe0)
		return 0;
	int version = VERSIONS[(b[o + 1] >> 3) & 3];
	int layer = 4 - ((b[o + 1] >> 1) & 3);
	int bri = b[o + 2] >> 4, sri = (b[o + 2] >> 2) & 3;
	if (!version || layer == 4 || bri == 0 || bri == 15 || sri == 3)
		return 0;
	const uint16_t *table = version == 10 ? BITRATES[layer - 1] : BITRATES[layer == 1 ? 3 : 4];
	h->version10 = version;
	h->layer = layer;
	h->crc = (b[o + 1] & 1) == 0;
	h->bitrate = table[bri] * 1000u;
	h->sample_rate = RATES[version == 10 ? 0 : version == 20 ? 1 : 2][sri];
	h->padding = (b[o + 2] >> 1) & 1;
	h->mode = b[o + 3] >> 6;                 /* 0 stereo, 1 joint, 2 dual, 3 mono */
	h->channels = h->mode == 3 ? 1 : 2;
	if (layer == 1) {
		h->samples = 384;
		h->size = (12 * h->bitrate / h->sample_rate + h->padding) * 4;
	} else if (layer == 2 || version == 10) {
		h->samples = 1152;
		h->size = 144 * h->bitrate / h->sample_rate + h->padding;
	} else {
		h->samples = 576;
		h->size = 72 * h->bitrate / h->sample_rate + h->padding;
	}
	return 1;
}

static int same_stream(const mp3_header *a, const mp3_header *h)
{
	return h->version10 == a->version10 && h->layer == a->layer && h->sample_rate == a->sample_rate;
}

/* bytes past the end read as 0, as JavaScript's undefined does in bit operations */
static uint32_t byte_at(const uint8_t *b, uint32_t n, uint64_t o) { return o < n ? b[o] : 0; }

static uint32_t be32_at(const uint8_t *b, uint32_t n, uint64_t o)
{
	return byte_at(b, n, o) << 24 | byte_at(b, n, o + 1) << 16 | byte_at(b, n, o + 2) << 8 | byte_at(b, n, o + 3);
}

static uint32_t le16_at(const uint8_t *b, uint32_t n, uint64_t o) { return byte_at(b, n, o) | byte_at(b, n, o + 1) << 8; }

static uint32_t le32_at(const uint8_t *b, uint32_t n, uint64_t o)
{
	return le16_at(b, n, o) | le16_at(b, n, o + 2) << 16;
}

static int tag_is(const uint8_t *b, uint32_t n, uint64_t o, const char *tag)
{
	return o + 4 <= n && !memcmp(b + o, tag, 4);
}

/* skipID3v2(): offset of the first byte after the ID3v2 tag(s) at the start */
static uint32_t skip_id3v2(const uint8_t *b, uint32_t n)
{
	uint64_t o = 0;
	while (o + 10 <= n && b[o] == 'I' && b[o + 1] == 'D' && b[o + 2] == '3') {
		uint32_t size = (uint32_t)(b[o + 6] & 0x7f) << 21 | (uint32_t)(b[o + 7] & 0x7f) << 14 |
			(uint32_t)(b[o + 8] & 0x7f) << 7 | (b[o + 9] & 0x7f);
		o += 10 + (uint64_t)size + ((b[o + 5] & 0x10) ? 10 : 0);
	}
	return o < n ? (uint32_t)o : n;
}

/* syncAt(): a frame followed by another frame of the same stream (or by the
 * end of the data) is a real sync point */
static int sync_at(const uint8_t *b, uint32_t n, uint64_t o)
{
	mp3_header h, h2;
	if (!frame_header(b, n, o, &h))
		return 0;
	uint64_t next = o + h.size;
	if (next == n)
		return 1;
	if (next > n)
		return 0;
	return frame_header(b, n, next, &h2) && same_stream(&h, &h2);
}

static int64_t find_sync(const uint8_t *b, uint32_t n, int64_t o, int64_t limit)
{
	int64_t end = (int64_t)n - 4 < o + limit ? (int64_t)n - 4 : o + limit;
	for (; o <= end; o++)
		if (b[o] == 0xff && sync_at(b, n, (uint64_t)o))
			return o;
	return -1;
}

/* vbrTag(): Xing/Info (+ LAME extension) or VBRI tag inside the first frame */
static void vbr_tag(const uint8_t *b, uint32_t n, uint32_t o, const mp3_header *h, audio_info *out)
{
	out->vbr = VBR_NONE;
	out->vbr_frames = out->vbr_bytes = -1;
	out->lame = 0;
	if (h->layer != 3)
		return;
	uint64_t xo = (uint64_t)o + 4 + (h->version10 == 10 ? (h->channels == 1 ? 17 : 32) : (h->channels == 1 ? 9 : 17));
	uint64_t end = (uint64_t)o + h->size;
	if (xo + 8 <= end && (tag_is(b, n, xo, "Xing") || tag_is(b, n, xo, "Info"))) {
		out->vbr = b[xo] == 'X' ? VBR_XING : VBR_INFO;
		uint32_t flags = be32_at(b, n, xo + 4);
		uint64_t q = xo + 8;
		if (flags & 1) {
			out->vbr_frames = be32_at(b, n, q);
			q += 4;
		}
		if (flags & 2) {
			out->vbr_bytes = be32_at(b, n, q);
			q += 4;
		}
		if (flags & 4)
			q += 100;
		if (flags & 8)
			q += 4;
		if (q + 24 <= n) {
			/* FFmpeg reads the delay fields after these 4-character encoder ids only */
			if (!memcmp(b + q, "LAME", 4) || !memcmp(b + q, "Lavf", 4) || !memcmp(b + q, "Lavc", 4)) {
				uint32_t v = (uint32_t)b[q + 21] << 16 | (uint32_t)b[q + 22] << 8 | b[q + 23];
				int k;
				out->lame = 1;
				out->lame_delay = v >> 12;
				out->lame_padding = v & 0xfff;
				for (k = 0; k < 9 && b[q + k]; k++)
					out->lame_version[k] = (char)b[q + k];
				out->lame_version[k] = 0;
			}
		}
		return;
	}
	if ((uint64_t)o + 36 + 18 <= end && tag_is(b, n, (uint64_t)o + 36, "VBRI")) {
		out->vbr = VBR_VBRI;
		out->vbr_frames = be32_at(b, n, (uint64_t)o + 36 + 14);
		out->vbr_bytes = be32_at(b, n, (uint64_t)o + 36 + 10);
	}
}

/* mp3Info(), also collecting the offset of every walked frame */
static int mp3_info(const uint8_t *b, uint32_t n, audio_info *out, uint32_t **offsets)
{
	int64_t first = find_sync(b, n, skip_id3v2(b, n), SYNC_LIMIT);
	if (first < 0)
		return 0;
	mp3_header h0, h;
	frame_header(b, n, (uint64_t)first, &h0);
	memset(out, 0, sizeof(*out));
	vbr_tag(b, n, (uint32_t)first, &h0, out);
	uint64_t o = (uint64_t)first;
	uint32_t frames = 0, resyncs = 0, cap = 0, *offs = NULL;
	if (out->vbr)
		o += h0.size;                        /* the tag frame decodes to nothing */
	while (o + 4 <= n) {
		if (frame_header(b, n, o, &h) && same_stream(&h0, &h)) {
			if (o + h.size > n)
				break;                       /* truncated last frame: decoders drop it */
			if (offsets) {
				if (frames == cap) {
					cap = cap ? cap * 2 : 256;
					uint32_t *grown = realloc(offs, cap * sizeof(*offs));
					if (!grown) {
						free(offs);
						return 0;
					}
					offs = grown;
				}
				offs[frames] = (uint32_t)o;
			}
			frames++;
			o += h.size;
			continue;
		}
		if (b[o] == 'T' && b[o + 1] == 'A' && b[o + 2] == 'G')
			break;                           /* ID3v1 */
		if (tag_is(b, n, o, "APET") || tag_is(b, n, o, "LYRI"))
			break;                           /* APE / Lyrics3 */
		int64_t next = find_sync(b, n, (int64_t)o + 1, SYNC_LIMIT);
		if (next < 0)
			break;
		resyncs++;
		o = (uint64_t)next;
	}
	uint64_t raw = (uint64_t)frames * h0.samples;
	int64_t skip = 0, samples = (int64_t)raw;
	if (out->vbr && out->lame) {
		skip = (int64_t)out->lame_delay + MP3_DECODER_DELAY;
		int64_t end = (int64_t)raw;
		if (out->vbr_frames > 0) {
			int64_t tagged = out->vbr_frames * h0.samples - out->lame_padding + MP3_DECODER_DELAY;
			if (tagged < end)
				end = tagged;
		}
		samples = end - skip > 0 ? end - skip : 0;
	}
	out->format = AUDIO_MP3;
	out->version10 = h0.version10;
	out->layer = h0.layer;
	out->sample_rate = h0.sample_rate;
	out->channels = h0.channels;
	out->bitrate = h0.bitrate;
	out->samples_per_frame = h0.samples;
	out->first_frame = (uint32_t)first;
	out->frames = frames;
	out->resyncs = resyncs;
	out->raw_samples = raw;
	out->skip = (uint64_t)skip;
	out->samples = (uint64_t)samples;
	out->duration = (double)samples / h0.sample_rate;
	if (offsets)
		*offsets = offs;
	return 1;
}

/* wavInfo(): RIFF/WAVE facts. Differs: a file that says 0 channels is not
 * accepted gracefully. */
static int wav_info(const uint8_t *b, uint32_t n, audio_info *out)
{
	if (n < 12 || memcmp(b, "RIFF", 4) || memcmp(b + 8, "WAVE", 4))
		return 0;
	int have_fmt = 0, have_data = 0;
	uint32_t codec = 0, channels = 0, rate = 0, align = 0, bits = 0, data_offset = 0, data_size = 0;
	for (uint64_t o = 12; o + 8 <= n;) {
		uint32_t len = le32_at(b, n, o + 4);
		if (!memcmp(b + o, "fmt ", 4) && len >= 16) {
			codec = le16_at(b, n, o + 8);
			channels = le16_at(b, n, o + 10);
			rate = le32_at(b, n, o + 12);
			align = le16_at(b, n, o + 20);
			bits = le16_at(b, n, o + 22);
			have_fmt = 1;
		} else if (!memcmp(b + o, "data", 4)) {
			data_offset = (uint32_t)(o + 8);
			data_size = len < n - o - 8 ? len : (uint32_t)(n - o - 8);
			have_data = 1;
			break;
		}
		o += 8 + (uint64_t)len + (len & 1);
	}
	if (!have_fmt || !have_data || !align || !rate || !channels)
		return 0;
	memset(out, 0, sizeof(*out));
	out->format = AUDIO_WAV;
	out->codec = (int)codec;
	out->sample_rate = rate;
	out->channels = (int)channels;
	out->bits = (int)bits;
	out->data_offset = data_offset;
	out->data_size = data_size;
	out->block_align = align;
	out->vbr_frames = out->vbr_bytes = -1;
	out->raw_samples = out->samples = data_size / align;
	out->duration = (double)out->samples / rate;
	return 1;
}

int audio_info_parse(const uint8_t *b, uint32_t n, audio_info *out, uint32_t **offsets)
{
	if (offsets)
		*offsets = NULL;
	if (!b)
		n = 0;
	return wav_info(b, n, out) || mp3_info(b, n, out, offsets);
}

/* ---- streams ---------------------------------------------------------------- */

struct audio_stream {
	audio_info info;
	const uint8_t *bytes;
	uint32_t size;
	int own;
	uint64_t pos;               /* next frame astream_read returns */
	/* MPEG */
	uint32_t *offsets;          /* byte offset of each walked frame */
	drmp3dec *dec;
	int16_t *frame;             /* walked frame `cur`, decoded: spf * channels samples */
	int16_t *tmp;               /* minimp3 output (its own channel count) */
	int64_t cur;                /* frame in `frame`, -1 for none */
	int64_t next;               /* frame the decoder state continues with */
};

audio_stream *astream_open(const uint8_t *bytes, uint32_t n, int own)
{
	audio_stream *s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	if (!audio_info_parse(bytes, n, &s->info, &s->offsets)) {
		free(s);
		return NULL;
	}
	s->bytes = bytes;
	s->size = n;
	s->cur = -1;
	if (s->info.format == AUDIO_MP3) {
		s->dec = malloc(sizeof(*s->dec));
		s->frame = malloc(s->info.samples_per_frame * s->info.channels * sizeof(int16_t));
		s->tmp = malloc(DRMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t));
		if (!s->dec || !s->frame || !s->tmp) {
			free(s->dec);
			free(s->frame);
			free(s->tmp);
			free(s->offsets);
			free(s);
			return NULL;
		}
		drmp3dec_init(s->dec);
	}
	s->own = own;
	return s;
}

void astream_close(audio_stream *s)
{
	if (!s)
		return;
	free(s->offsets);
	free(s->dec);
	free(s->frame);
	free(s->tmp);
	if (s->own)
		free((void *)s->bytes);
	free(s);
}

const audio_info *astream_info(const audio_stream *s) { return &s->info; }
uint64_t astream_tell(const audio_stream *s) { return s->pos; }

void astream_seek(audio_stream *s, uint64_t frame)
{
	s->pos = frame < s->info.samples ? frame : s->info.samples;
}

/* Decode walked frame k into out (spf * channels samples of the stream's
 * channel count); silence when minimp3 does not deliver a whole frame. */
static void decode_frame(audio_stream *s, uint32_t k, int16_t *out)
{
	uint32_t spf = s->info.samples_per_frame;
	int ch = s->info.channels;
	uint32_t o = s->offsets[k];
	mp3_header h;
	drmp3dec_frame_info fi;
	int got = 0;
	if (frame_header(s->bytes, s->size, o, &h))
		got = drmp3dec_decode_frame(s->dec, s->bytes + o, (int)h.size, s->tmp, &fi);
	s->next = (int64_t)k + 1;
	if (got != (int)spf) {
		memset(out, 0, spf * ch * sizeof(int16_t));
		return;
	}
	if (fi.channels == ch) {
		memcpy(out, s->tmp, spf * ch * sizeof(int16_t));
	} else if (fi.channels == 2) {          /* a mono stream with a stereo frame */
		for (uint32_t i = 0; i < spf; i++)
			out[i] = (int16_t)((s->tmp[2 * i] + s->tmp[2 * i + 1]) / 2);
	} else {                                /* a stereo stream with a mono frame */
		for (uint32_t i = 0; i < spf; i++)
			out[2 * i] = out[2 * i + 1] = s->tmp[i];
	}
}

/* Make `frame` hold walked frame k. Sequential reads continue the decoder; a
 * jump restarts it at least PRIME_BYTES of stream before frame k - 2 (more
 * than the 511-byte bit reservoir at any bit rate), so frames k - 2 and k - 1
 * decode in full and k gets its reservoir, IMDCT overlap and synthesis filter
 * state exactly as in a decode from the start. Frame 0 needs no priming. */
static void ensure_frame(audio_stream *s, uint32_t k)
{
	if (s->cur == (int64_t)k)
		return;
	if (s->next != (int64_t)k) {
		drmp3dec_init(s->dec);
		uint32_t j = k >= 2 ? k - 2 : 0;
		while (j > 0 && s->offsets[k - 2] - s->offsets[j] < PRIME_BYTES)
			j--;
		for (; j < k; j++)
			decode_frame(s, j, s->frame);
	}
	decode_frame(s, k, s->frame);
	s->cur = k;
}

/* one WAV sample as s16 (any integer width: its top 16 bits; float: rounded) */
static int16_t wav_sample(const audio_stream *s, uint64_t frame, int c)
{
	const audio_info *in = &s->info;
	uint32_t bps = in->block_align / in->channels;
	uint64_t o = in->data_offset + frame * in->block_align + (uint64_t)c * bps;
	if (!bps || o + bps > s->size)
		return 0;
	const uint8_t *p = s->bytes + o;
	if (in->codec == 3) {
		double x;
		if (bps >= 8) {
			uint64_t u = 0;
			for (int k = 7; k >= 0; k--)
				u = u << 8 | p[k];
			memcpy(&x, &u, 8);
		} else if (bps >= 4) {
			uint32_t u = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
			float f;
			memcpy(&f, &u, 4);
			x = f;
		} else {
			return 0;
		}
		double v = floor(x * 32768.0 + 0.5);
		return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
	}
	if (bps == 1)
		return (int16_t)((p[0] - 128) * 256);
	return (int16_t)(p[bps - 2] | p[bps - 1] << 8);
}

uint32_t astream_read(audio_stream *s, int16_t *out, uint32_t frames)
{
	const audio_info *in = &s->info;
	int ch = in->channels;
	uint32_t done = 0;
	while (done < frames && s->pos < in->samples) {
		uint64_t left = in->samples - s->pos;
		uint32_t take = frames - done;
		if (left < take)
			take = (uint32_t)left;
		int16_t *o = out + (size_t)done * ch;
		if (in->format == AUDIO_WAV) {
			for (uint32_t i = 0; i < take; i++)
				for (int c = 0; c < ch; c++)
					o[i * ch + c] = wav_sample(s, s->pos + i, c);
		} else {
			uint32_t spf = in->samples_per_frame;
			uint64_t raw = s->pos + in->skip;
			uint64_t k = raw / spf;
			uint32_t within = (uint32_t)(raw % spf);
			if (spf - within < take)
				take = spf - within;
			if (k >= in->frames) {          /* cannot happen: samples <= raw_samples - skip */
				memset(o, 0, (size_t)take * ch * sizeof(int16_t));
			} else {
				ensure_frame(s, (uint32_t)k);
				memcpy(o, s->frame + (size_t)within * ch, (size_t)take * ch * sizeof(int16_t));
			}
		}
		done += take;
		s->pos += take;
	}
	return done;
}

int16_t *astream_decode_all(audio_stream *s)
{
	uint64_t frames = s->info.samples, total = frames * s->info.channels;
	if (total > SIZE_MAX / sizeof(int16_t))
		return NULL;
	int16_t *pcm = malloc(total ? (size_t)total * sizeof(int16_t) : sizeof(int16_t));
	if (!pcm)
		return NULL;
	astream_seek(s, 0);
	uint64_t got = 0;
	while (got < frames) {
		uint64_t want = frames - got;
		uint32_t r = astream_read(s, pcm + got * s->info.channels, want > (1u << 20) ? 1u << 20 : (uint32_t)want);
		if (!r)
			break;
		got += r;
	}
	if (got < frames)
		memset(pcm + got * s->info.channels, 0, (size_t)(total - got * s->info.channels) * sizeof(int16_t));
	return pcm;
}

/* ---- resampler (decoder.js resample) ---------------------------------------- */

#define RS_A 3
#define RS_PH 512
#define RS_KERNELS 4
#define RS_PI 3.14159265358979323846

typedef struct {
	double ratio;
	float *table;               /* (RS_PH + 1) phases x taps */
	int taps, half;
} rs_kernel;

static rs_kernel kernels[RS_KERNELS];
static int kernel_next;

static double sinc(double x) { return x == 0 ? 1 : sin(RS_PI * x) / (RS_PI * x); }

/* kernel(): the windowed-sinc table of a ratio, each phase at unity DC gain;
 * a few ratios are cached */
static const rs_kernel *kernel_for(double ratio)
{
	for (int i = 0; i < RS_KERNELS; i++)
		if (kernels[i].table && fabs(kernels[i].ratio - ratio) < 5e-10)
			return &kernels[i];
	double scale = ratio > 1 ? 1 / ratio : 1;
	int half = (int)ceil(RS_A / scale);
	int taps = 2 * half;
	float *table = malloc(sizeof(float) * (RS_PH + 1) * taps);
	double *row = malloc(sizeof(double) * taps);
	if (!table || !row) {
		free(table);
		free(row);
		return NULL;
	}
	for (int ph = 0; ph <= RS_PH; ph++) {
		double fr = (double)ph / RS_PH, sum = 0;
		for (int j = 0; j < taps; j++) {
			double t = (j - half + 1 - fr) * scale;
			row[j] = fabs(t) < RS_A ? sinc(t) * sinc(t / RS_A) : 0;
			sum += row[j];
		}
		for (int j = 0; j < taps; j++)
			table[ph * taps + j] = (float)(row[j] / sum);
	}
	free(row);
	rs_kernel *k = &kernels[kernel_next];
	kernel_next = (kernel_next + 1) % RS_KERNELS;
	free(k->table);
	k->ratio = ratio;
	k->table = table;
	k->taps = taps;
	k->half = half;
	return k;
}

void audio_resample(const float *src, uint32_t n, double src_rate, double dst_rate,
	float *out, uint32_t out_len, double start)
{
	memset(out, 0, sizeof(float) * out_len);
	if (src_rate == dst_rate && start == floor(start)) {
		for (uint32_t i = 0; i < out_len; i++) {
			double k = start + i;
			if (k >= 0 && k < n)
				out[i] = src[(uint32_t)k];
		}
		return;
	}
	double ratio = src_rate / dst_rate;
	const rs_kernel *k = kernel_for(ratio);
	if (!k)
		return;
	int taps = k->taps;
	for (uint32_t i = 0; i < out_len; i++) {
		double x = start + i * ratio;
		double xi = floor(x);
		int ph = (int)floor((x - xi) * RS_PH + 0.5);
		if (ph == RS_PH) {
			xi += 1;
			ph = 0;
		}
		int64_t base = (int64_t)xi - k->half + 1;
		const float *t = k->table + ph * taps;
		float acc = 0;
		if (base >= 0 && base + taps <= (int64_t)n) {
			for (int j = 0; j < taps; j++)
				acc += src[base + j] * t[j];
		} else {
			for (int j = 0; j < taps; j++) {
				int64_t p = base + j;
				if (p >= 0 && p < (int64_t)n)
					acc += src[p] * t[j];
			}
		}
		out[i] = acc;
	}
}
