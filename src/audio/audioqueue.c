/*
 * AudioToolbox AudioFile and AudioQueue HLE for music and SFX playback.
 */
#include <psp2/io/fcntl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio.h"
#include "fs/vfs.h"
#include "log.h"
#include "objc.h"
#include "sys/hle_lock.h"

#define FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

enum {
	/* AudioFile properties */
	AF_FILE_FORMAT = FOURCC('f', 'f', 'm', 't'),     /* UInt32 AudioFileTypeID */
	AF_DATA_FORMAT = FOURCC('d', 'f', 'm', 't'),     /* AudioStreamBasicDescription */
	AF_DATA_BYTES = FOURCC('b', 'c', 'n', 't'),      /* UInt64 */
	AF_PACKETS = FOURCC('p', 'c', 'n', 't'),         /* UInt64 */
	AF_MAX_PACKET = FOURCC('p', 's', 'z', 'e'),      /* UInt32 */
	AF_PACKET_BOUND = FOURCC('p', 'k', 'u', 'b'),    /* UInt32 */
	AF_DATA_OFFSET = FOURCC('d', 'o', 'f', 'f'),     /* SInt64 */
	AF_DURATION = FOURCC('e', 'd', 'u', 'r'),        /* Float64 seconds */
	AF_BIT_RATE = FOURCC('b', 'r', 'a', 't'),        /* UInt32 */
	AF_OPTIMIZED = FOURCC('o', 'p', 't', 'm'),       /* UInt32 */
	AF_MAGIC_COOKIE = FOURCC('m', 'g', 'i', 'c'),
	AF_CHANNEL_LAYOUT = FOURCC('c', 'm', 'a', 'p'),
	/* AudioFileTypeID, AudioStreamBasicDescription */
	TYPE_WAVE = FOURCC('W', 'A', 'V', 'E'),
	FORMAT_LPCM = FOURCC('l', 'p', 'c', 'm'),
	FLAG_FLOAT = 1, FLAG_BIG_ENDIAN = 2, FLAG_SIGNED = 4, FLAG_PACKED = 8, FLAG_ALIGNED_HIGH = 16,
	FLAG_NON_INTERLEAVED = 32,
	/* AudioQueue properties and parameters */
	AQ_IS_RUNNING = FOURCC('a', 'q', 'r', 'n'),      /* UInt32 */
	AQ_DEVICE_RATE = FOURCC('a', 'q', 's', 'r'),     /* Float64 */
	AQ_DEVICE_CHANNELS = FOURCC('a', 'q', 'd', 'c'), /* UInt32 */
	AQ_STREAM_FORMAT = FOURCC('a', 'q', 'f', 't'),   /* AudioStreamBasicDescription */
	AQ_MAX_PACKET = FOURCC('x', 'o', 'p', 's'),      /* UInt32 */
	AQ_MAGIC_COOKIE = FOURCC('a', 'q', 'm', 'c'),
	AQ_CHANNEL_LAYOUT = FOURCC('a', 'q', 'c', 'l'),
	PARAM_VOLUME = 1, PARAM_PLAY_RATE = 2, PARAM_PITCH = 3, PARAM_RAMP_TIME = 4, PARAM_PAN = 13,
	/* AudioTimeStamp.mFlags */
	TS_SAMPLE_TIME = 1, TS_HOST_TIME = 2, TS_RATE_SCALAR = 4,
	/* OSStatus */
	ERR_PARAM = -50, ERR_MEM_FULL = -108,
	AF_ERR_NOT_OPEN = -38, AF_ERR_EOF = -39, AF_ERR_POSITION = -40, AF_ERR_NOT_FOUND = -43,
	AF_ERR_UNSPECIFIED = (int)FOURCC('w', 'h', 't', '?'), AF_ERR_TYPE = (int)FOURCC('t', 'y', 'p', '?'),
	AF_ERR_FORMAT = (int)FOURCC('f', 'm', 't', '?'), AF_ERR_PROPERTY = (int)FOURCC('p', 't', 'y', '?'),
	AF_ERR_SIZE = (int)FOURCC('!', 's', 'i', 'z'), AF_ERR_PERMISSIONS = (int)FOURCC('p', 'r', 'm', '?'),
	AF_ERR_PACKET = (int)FOURCC('p', 'c', 'k', '?'),
	AQ_ERR_INVALID_BUFFER = -66687, AQ_ERR_BUFFER_EMPTY = -66686, AQ_ERR_INVALID_PROPERTY = -66684,
	AQ_ERR_PROPERTY_SIZE = -66683, AQ_ERR_INVALID_PARAMETER = -66682, AQ_ERR_BUFFER_IN_QUEUE = -66679,
	AQ_ERR_RUN_STATE = -66678, AQ_ERR_ENQUEUED_TWICE = -66666,
	AQ_ERR_FORMAT = (int)FOURCC('f', 'm', 't', '?'),  /* kAudioFormatUnsupportedDataFormatError */
};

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

static void fourcc_str(uint32_t id, char out[5])
{
	for (int k = 0; k < 4; k++) {
		char ch = (char)(id >> (24 - 8 * k));
		out[k] = ch >= 32 && ch < 127 ? ch : '?';
	}
	out[4] = 0;
}

static uint32_t le16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return le16(p) | le16(p + 2) << 16; }

/* ==== AudioFile ================================================================ */

#define WAV_HEAD 4096               /* bytes of a WAV read for its fmt and data chunks */
#define WAV_HEAD_MAX (1u << 20)     /* ... or up to this many when they are further in */
#define HOST_PATH 512
#define CHUNK_FRAMES 1152           /* MPEG frames decoded per step of an unaligned read */

typedef struct af_file {
	struct af_file *next;
	char *path;                 /* the iOS path, for the log */
	char *host;                 /* WAV: the Vita file the data is read from */
	uint32_t type;              /* AudioFileTypeID ('ffmt') */
	asbd fmt;                   /* 'dfmt' */
	uint64_t data_offset;       /* WAV: the data chunk in the file */
	uint64_t data_bytes;        /* 'bcnt' */
	uint64_t frames;            /* 'pcnt': one frame per packet */
	uint32_t bit_rate;
	audio_stream *stream;       /* MPEG: the file, decoded as it is read */
	int users;                  /* reads going on without the HLE lock */
	int closed;                 /* AudioFileClose came during one: the last frees it */
} af_file;

static af_file *files;
/* the streams: one decode at a time, outside the HLE lock */
static SceKernelLwMutexWork stream_lock __attribute__((aligned(8)));
static int stream_lock_ready;

static af_file *find_file(void *ref)
{
	for (af_file *f = files; f; f = f->next)
		if (f == ref)
			return f;
	return NULL;
}

static void file_free(af_file *f)
{
	astream_close(f->stream);       /* frees the MPEG bytes */
	free(f->host);
	free(f->path);
	free(f);
}

/* a read is over: a file closed meanwhile goes now */
static void file_unpin(af_file *f)
{
	if (--f->users == 0 && f->closed)
		file_free(f);
}

/* Up to n bytes at `offset` of a Vita file: how many, -1 when it cannot be
 * opened. Only sceIo calls: run without the HLE lock. */
static int host_read(const char *host, uint64_t offset, void *buf, uint32_t n)
{
	SceUID fd = sceIoOpen(host, SCE_O_RDONLY, 0);
	if (fd < 0)
		return -1;
	uint32_t got = 0;
	while (got < n) {
		int r = sceIoPread(fd, (uint8_t *)buf + got, n - got, (SceOff)(offset + got));
		if (r <= 0)
			break;
		got += (uint32_t)r;
	}
	sceIoClose(fd);
	return (int)got;
}

/* A RIFF WAVE file from its first n bytes (`size` in all): 1 with f set up,
 * 0 when it is not a WAV, -1 for a WAV this port cannot read (neither integer
 * nor float PCM), -2 when its chunks go on past the bytes read. */
static int parse_wav(af_file *f, const uint8_t *b, uint32_t n, uint64_t size)
{
	if (n < 12 || memcmp(b, "RIFF", 4) || memcmp(b + 8, "WAVE", 4))
		return 0;
	uint32_t codec = 0, ch = 0, rate = 0, align = 0, bits = 0;
	int have_fmt = 0;
	for (uint64_t o = 12;;) {
		if (o + 8 > n)
			return n < size ? -2 : -1;
		uint32_t len = le32(b + o + 4);
		if (!memcmp(b + o, "fmt ", 4)) {
			/* WAVE_FORMAT_EXTENSIBLE (40 bytes): the format is the SubFormat GUID's tag */
			if (len < 16)
				return -1;
			if (o + 8 + (len >= 40 ? 26 : 16) > n)
				return n < size ? -2 : -1;
			codec = le16(b + o + 8);
			ch = le16(b + o + 10);
			rate = le32(b + o + 12);
			align = le16(b + o + 20);
			bits = le16(b + o + 22);
			if (codec == 0xfffe && len >= 40)
				codec = le16(b + o + 32);
			have_fmt = 1;
		} else if (!memcmp(b + o, "data", 4)) {
			uint32_t sb = (bits + 7) / 8;
			if (!have_fmt || (codec != 1 && codec != 3) || !ch || !rate || bits < 8 ||
			    (codec == 1 ? bits > 32 : bits != 32 && bits != 64) || align < ch * sb)
				return -1;
			uint64_t start = o + 8;
			f->type = TYPE_WAVE;
			f->data_offset = start;
			f->data_bytes = start < size ? (len < size - start ? len : size - start) : 0;
			f->frames = f->data_bytes / align;
			f->bit_rate = rate * align * 8;
			memset(&f->fmt, 0, sizeof(f->fmt));
			f->fmt.sample_rate = rate;
			f->fmt.format_id = FORMAT_LPCM;
			f->fmt.flags = (codec == 3 ? FLAG_FLOAT : bits > 8 ? FLAG_SIGNED : 0) |
			               (bits % 8 == 0 && align == ch * sb ? FLAG_PACKED : FLAG_ALIGNED_HIGH);
			f->fmt.bytes_per_packet = f->fmt.bytes_per_frame = align;
			f->fmt.frames_per_packet = 1;
			f->fmt.channels = ch;
			f->fmt.bits = bits;
			return 1;
		}
		o += 8 + (uint64_t)len + (len & 1);
	}
}

/* an MPEG file: offered as the 16-bit PCM it decodes to */
static void mpeg_format(af_file *f)
{
	const audio_info *in = astream_info(f->stream);
	uint32_t ch = (uint32_t)in->channels;
	f->type = FOURCC('M', 'P', 'G', '0' + in->layer);   /* kAudioFileMP1Type..MP3Type */
	memset(&f->fmt, 0, sizeof(f->fmt));
	f->fmt.sample_rate = in->sample_rate;
	f->fmt.format_id = FORMAT_LPCM;
	f->fmt.flags = FLAG_SIGNED | FLAG_PACKED;
	f->fmt.bytes_per_packet = f->fmt.bytes_per_frame = 2 * ch;
	f->fmt.frames_per_packet = 1;
	f->fmt.channels = ch;
	f->fmt.bits = 16;
	f->frames = in->samples;
	f->data_bytes = in->samples * 2 * ch;
	f->bit_rate = in->bitrate;
}

/* n bytes of the decoded PCM from byte `offset` into out; 0 when the stream
 * ended early (the rest is silence). Under stream_lock. */
static int decode(af_file *f, uint64_t offset, uint8_t *out, uint32_t n)
{
	uint32_t bpf = f->fmt.bytes_per_frame, skip = (uint32_t)(offset % bpf);
	astream_seek(f->stream, offset / bpf);
	if (!skip && n % bpf == 0) {    /* whole frames (AudioFileReadPackets): straight into out */
		uint32_t got = astream_read(f->stream, (int16_t *)(void *)out, n / bpf) * bpf;
		memset(out + got, 0, n - got);
		return got == n;
	}
	int16_t tmp[CHUNK_FRAMES * 2];
	while (n) {
		uint32_t frames = (skip + n + bpf - 1) / bpf;
		uint32_t got = astream_read(f->stream, tmp, frames < CHUNK_FRAMES ? frames : CHUNK_FRAMES);
		if (!got) {
			memset(out, 0, n);
			return 0;
		}
		uint32_t bytes = got * bpf - skip;
		if (bytes > n)
			bytes = n;
		memcpy(out, (const uint8_t *)tmp + skip, bytes);
		out += bytes;
		n -= bytes;
		skip = 0;
	}
	return 1;
}

/* Without the HLE lock: n bytes of the audio data from byte `offset` into out
 * (guest memory); what cannot be read is silence. 0 on a read error. */
static int read_data(af_file *f, uint64_t offset, uint8_t *out, uint32_t n)
{
	if (f->stream) {
		sceKernelLockLwMutex(&stream_lock, 1, NULL);
		int ok = decode(f, offset, out, n);
		sceKernelUnlockLwMutex(&stream_lock, 1);
		return ok;
	}
	int got = host_read(f->host, f->data_offset + offset, out, n);
	if (got < 0)
		got = 0;
	memset(out + got, 0, n - (uint32_t)got);
	return (uint32_t)got == n;
}

/* the read of an import: f pinned, the HLE lock let go meanwhile */
static int read_pinned(af_file *f, uint64_t offset, void *out, uint32_t n)
{
	int ok;
	f->users++;
	HLE_BLOCKING(ok = read_data(f, offset, out, n));
	if (!ok) {
		char key[HOST_PATH + 16];
		snprintf(key, sizeof(key), "af-read-%s", f->path);
		objc_warn_once(key, "audiofile: %s: read error, silence instead", f->path);
	}
	file_unpin(f);
	return ok;
}

int hle_AudioFileOpenURL(id url, signed char permissions, unsigned int type_hint, void *out)
{
	(void)type_hint;
	uint32_t zero = 0;
	if (!out)
		return ERR_PARAM;
	memcpy(out, &zero, 4);
	const char *raw = url ? nsstr_utf8((id)MSG(url, S("path"))) : NULL;
	if (!raw)
		return ERR_PARAM;
	if (permissions & 2) {          /* kAudioFileWritePermission */
		objc_warn_once("af-write", "audiofile: %s opened for writing (not supported)", raw);
		return AF_ERR_PERMISSIONS;
	}
	char *path = vfs_normalize(raw);
	char host[HOST_PATH];
	vfs_stat_t st;
	if (!path || vfs_stat(path, &st) < 0 || st.type != VFS_FILE || !vfs_host_path(path, host, sizeof(host))) {
		free(path);
		return AF_ERR_NOT_FOUND;
	}
	af_file *f = calloc(1, sizeof(*f));
	if (!f) {
		free(path);
		return ERR_MEM_FULL;
	}
	f->path = path;
	/* the head of the file (a WAV's header is 44 bytes: the 264 sound effects
	 * are opened at once), more of it when a WAV's chunks go on past it */
	int wav = -2;
	for (uint32_t want = WAV_HEAD; wav == -2;) {
		if (want > st.size)
			want = (uint32_t)st.size;
		uint8_t *head = malloc(want ? want : 1);
		int got = -1;
		if (head)
			HLE_BLOCKING(got = host_read(host, 0, head, want));
		wav = got > 0 ? parse_wav(f, head, (uint32_t)got, st.size) : 0;
		free(head);
		if (wav == -2 && (want == st.size || want >= WAV_HEAD_MAX))
			wav = -1;
		want = WAV_HEAD_MAX;
	}
	int err = 0;
	if (wav > 0) {
		f->host = strdup(host);
		err = f->host ? 0 : ERR_MEM_FULL;
	} else if (wav < 0) {
		err = AF_ERR_FORMAT;
	} else {
		/* MPEG audio: the whole file (a track is under 300 KB), decoded as it is read */
		uint32_t size = 0;
		uint8_t *bytes = vfs_read_all_blocking(path, &size);
		f->stream = bytes ? astream_open(bytes, size, 1) : NULL;
		if (!f->stream) {
			free(bytes);
			err = bytes ? AF_ERR_TYPE : AF_ERR_NOT_FOUND;
		} else if (astream_info(f->stream)->format != AUDIO_MP3) {
			err = AF_ERR_TYPE;
		} else {
			mpeg_format(f);
		}
	}
	if (err) {
		char key[HOST_PATH + 16];
		snprintf(key, sizeof(key), "af-open-%s", path);
		objc_warn_once(key, "audiofile: %s is not audio this port can read (OSStatus %d)", path, err);
		file_free(f);
		return err;
	}
	if (!stream_lock_ready) {
		sceKernelCreateLwMutex(&stream_lock, "audiofile", 0, 0, NULL);
		stream_lock_ready = 1;
	}
	f->next = files;
	files = f;
	if (f->stream) {
		const audio_info *in = astream_info(f->stream);
		tlog("audiofile: %s: MPEG-%s layer %d, %u Hz, %d ch, %.1f s, read as 16-bit PCM", path,
		     in->version10 == 10 ? "1" : in->version10 == 20 ? "2" : "2.5", in->layer, (unsigned)in->sample_rate,
		     in->channels, in->duration);
	}
	uint32_t handle = (uint32_t)(uintptr_t)f;
	memcpy(out, &handle, 4);
	return 0;
}

int hle_AudioFileClose(void *ref)
{
	af_file *f = find_file(ref);
	if (!f)
		return AF_ERR_NOT_OPEN;
	for (af_file **pp = &files; *pp; pp = &(*pp)->next)
		if (*pp == f) {
			*pp = f->next;
			break;
		}
	f->closed = 1;
	if (!f->users)
		file_free(f);
	return 0;
}

/* bytes of a property, 0 when the file has none */
static uint32_t af_property_size(uint32_t id)
{
	switch (id) {
	case AF_FILE_FORMAT: case AF_MAX_PACKET: case AF_PACKET_BOUND: case AF_BIT_RATE: case AF_OPTIMIZED:
		return 4;
	case AF_DATA_BYTES: case AF_PACKETS: case AF_DATA_OFFSET: case AF_DURATION:
		return 8;
	case AF_DATA_FORMAT:
		return 40;
	}
	return 0;
}

static int af_unsupported(const char *how, uint32_t id)
{
	/* every track is asked for a magic cookie and a channel layout: PCM has
	 * neither, as a WAV on iOS */
	if (id != AF_MAGIC_COOKIE && id != AF_CHANNEL_LAYOUT) {
		char key[32], cc[5];
		fourcc_str(id, cc);
		snprintf(key, sizeof(key), "af-get%s-%08x", how, (unsigned)id);
		objc_warn_once(key, "audiofile: AudioFileGetProperty%s '%s' is not supported", how, cc);
	}
	return AF_ERR_PROPERTY;
}

int hle_AudioFileGetPropertyInfo(void *ref, unsigned int id, void *out_size, void *out_writable)
{
	af_file *f = find_file(ref);
	if (!f)
		return AF_ERR_NOT_OPEN;
	uint32_t need = af_property_size(id), zero = 0;
	if (!need)
		return af_unsupported("Info", id);
	if (out_size)
		memcpy(out_size, &need, 4);
	if (out_writable)
		memcpy(out_writable, &zero, 4);
	return 0;
}

int hle_AudioFileGetProperty(void *ref, unsigned int id, void *io_size, void *out)
{
	af_file *f = find_file(ref);
	if (!f)
		return AF_ERR_NOT_OPEN;
	if (!io_size || !out)
		return ERR_PARAM;
	uint32_t need = af_property_size(id), have, u = 0;
	if (!need)
		return af_unsupported("", id);
	memcpy(&have, io_size, 4);
	if (have < need)
		return AF_ERR_SIZE;
	uint8_t buf[40];
	uint64_t q = 0;
	switch (id) {
	case AF_FILE_FORMAT: u = f->type; break;
	case AF_MAX_PACKET:
	case AF_PACKET_BOUND: u = f->fmt.bytes_per_packet; break;
	case AF_BIT_RATE: u = f->bit_rate; break;
	case AF_OPTIMIZED: u = 1; break;
	case AF_DATA_BYTES: q = f->data_bytes; break;
	case AF_PACKETS: q = f->frames; break;
	case AF_DATA_OFFSET: q = f->stream ? 0 : f->data_offset; break;
	case AF_DURATION: {
		double d = (double)f->frames / f->fmt.sample_rate;
		memcpy(&q, &d, 8);
		break;
	}
	case AF_DATA_FORMAT: write_asbd(buf, &f->fmt); break;
	}
	if (need == 4)
		memcpy(buf, &u, 4);
	else if (need == 8)
		memcpy(buf, &q, 8);
	memcpy(out, buf, need);
	memcpy(io_size, &need, 4);
	return 0;
}

int hle_AudioFileReadBytes(void *ref, unsigned char use_cache, int64_t start, void *io_bytes, void *out)
{
	(void)use_cache;
	af_file *f = find_file(ref);
	if (!f)
		return AF_ERR_NOT_OPEN;
	if (!io_bytes || !out)
		return ERR_PARAM;
	if (start < 0)
		return AF_ERR_POSITION;
	uint32_t want;
	memcpy(&want, io_bytes, 4);
	uint64_t left = (uint64_t)start < f->data_bytes ? f->data_bytes - (uint64_t)start : 0;
	uint32_t n = want < left ? want : (uint32_t)left;
	/* a read error still delivers n bytes (of silence): loadAudioData reads
	 * until it has them all */
	int ok = !n || read_pinned(f, (uint64_t)start, out, n);
	memcpy(io_bytes, &n, 4);
	return !ok ? AF_ERR_UNSPECIFIED : n < want ? AF_ERR_EOF : 0;
}

int hle_AudioFileReadPackets(void *ref, unsigned char use_cache, void *out_bytes, void *out_descs, int64_t start,
	void *io_packets, void *out)
{
	(void)use_cache;
	(void)out_descs;                /* CBR: no packet descriptions */
	af_file *f = find_file(ref);
	if (!f)
		return AF_ERR_NOT_OPEN;
	if (!io_packets || !out)
		return ERR_PARAM;
	if (start < 0)
		return AF_ERR_PACKET;
	uint32_t want, bpf = f->fmt.bytes_per_frame;
	memcpy(&want, io_packets, 4);
	uint64_t left = (uint64_t)start < f->frames ? f->frames - (uint64_t)start : 0;
	uint32_t n = want < left ? want : (uint32_t)left;
	if (n > UINT32_MAX / bpf)
		n = UINT32_MAX / bpf;
	/* the end of the file: no packets and no error (playbackCB loops or stops) */
	int ok = !n || read_pinned(f, (uint64_t)start * bpf, out, n * bpf);
	uint32_t bytes = n * bpf;
	if (out_bytes)
		memcpy(out_bytes, &bytes, 4);
	memcpy(io_packets, &n, 4);
	return ok ? 0 : AF_ERR_UNSPECIFIED;
}

/* ==== AudioQueue =============================================================== */

#define AQ_POLL_US 20000            /* how often the thread looks at a playing queue's voice */
/* Below the game's threads (0x60, 0x61): a callback decodes the next 0.5 s of
 * MP3 (AudioFileReadPackets), a burst of a few ms that must not take a core
 * from the frame loop, and the 3 buffers leave about 1 s to do it in. */
#define AQ_PRIORITY 0x70
#define AQ_STACK (256 * 1024)       /* the callbacks are guest code */
#define AQ_EVENTS 64
#define AQ_LISTENERS 8
#define AQ_DELIVERIES 64            /* events delivered per wake-up at most */
#define AQ_MAX_BYTES (16u << 20)
#define AQ_MAX_DESCS (1u << 20)

/* AudioQueueBuffer (28 bytes), as the game sees it */
enum { BUF_CAPACITY, BUF_DATA, BUF_SIZE, BUF_USER_DATA, BUF_DESC_CAPACITY, BUF_DESCS, BUF_DESC_COUNT, BUF_WORDS };

typedef struct aq_buffer {
	uint32_t pub[BUF_WORDS];    /* the AudioQueueBuffer: first, AudioQueueBufferRef points here */
	struct aq_buffer *next;     /* the queue's buffers */
	struct aq_buffer *qnext;    /* the queue's enqueued buffers */
	void *data, *descs;         /* what pub[BUF_DATA] and pub[BUF_DESCS] were made with */
	uint32_t frames;            /* enqueued: frames to play */
	int enqueued;
	int free_later;             /* freed during its own callback */
} aq_buffer;

enum { EV_BUFFER, EV_PROPERTY };

typedef struct {
	int kind;
	aq_buffer *buf;             /* EV_BUFFER: given back to the game */
	uint32_t prop;              /* EV_PROPERTY: changed */
} aq_event;

typedef struct { uint32_t prop, proc, data; } aq_listener;

typedef struct aq_queue {
	struct aq_queue *next;
	asbd fmt;
	uint32_t proc, user;        /* AudioQueueOutputCallback (guest code) and its inUserData */
	int voice;
	int started;                /* IsRunning: from AudioQueueStart to the stop */
	int paused;
	int stopping;               /* AudioQueueStop(q, false): stops once the queued buffers are played */
	int reorder;                /* buffers moved under the paused voice: it takes the new order at Start */
	uint64_t played_base;       /* frames played before the voice's count started again */
	float volume, pan, play_rate, pitch, ramp_time;
	aq_buffer *buffers;
	aq_buffer *head, *tail;     /* enqueued buffers, in order */
	int queued, fed;            /* how many; the first `fed` of them are the voice's */
	aq_event ev[AQ_EVENTS];     /* for the thread to deliver, in order */
	int ev_head, ev_count;
	uint32_t ev_lost;
	aq_listener listeners[AQ_LISTENERS];
	int nlisteners;
	uint32_t timeline;          /* its address is the AudioQueueTimelineRef */
	void *cookie, *layout;      /* kAudioQueueProperty_MagicCookie, _ChannelLayout: kept */
	uint32_t cookie_size, layout_size;
	int dead;                   /* disposed during its own callback */
} aq_queue;

static aq_queue *queues;
static SceUID aq_sema = -1;
static int aq_state;                /* the thread: 0 not yet, 1 running, -1 failed */
static volatile int aq_polling;     /* started, unpaused queues: the thread wakes every AQ_POLL_US */
static aq_queue *cb_queue;          /* the callback running on the thread, if any */
static aq_buffer *cb_buffer;

static aq_queue *find_queue(void *ref)
{
	for (aq_queue *q = queues; q; q = q->next)
		if (q == ref)
			return q;
	return NULL;
}

static aq_buffer *find_buffer(aq_queue *q, void *ref)
{
	for (aq_buffer *b = q->buffers; b; b = b->next)
		if (b == ref)
			return b;
	return NULL;
}

static void buffer_free(aq_buffer *b)
{
	free(b->data);
	free(b->descs);
	free(b);
}

static void queue_free(aq_queue *q)
{
	mixer_voice_free(q->voice);     /* the mixer lets go of the buffers first */
	for (aq_buffer *b = q->buffers, *next; b; b = next) {
		next = b->next;
		buffer_free(b);
	}
	free(q->cookie);
	free(q->layout);
	free(q);
}

static void wake(void)
{
	if (aq_sema >= 0)
		sceKernelSignalSema(aq_sema, 1);
}

static void update_polling(void)
{
	int n = 0;
	for (aq_queue *q = queues; q; q = q->next)
		n += q->started && !q->paused;
	int was = aq_polling;
	aq_polling = n;
	if (n && !was)
		wake();
}

/* ---- enqueued buffers and events ---- */

static void fifo_push(aq_queue *q, aq_buffer *b)
{
	b->qnext = NULL;
	if (q->tail)
		q->tail->qnext = b;
	else
		q->head = b;
	q->tail = b;
	q->queued++;
	b->enqueued = 1;
}

static void fifo_remove(aq_queue *q, aq_buffer *b)
{
	aq_buffer *prev = NULL;
	for (aq_buffer *x = q->head; x; prev = x, x = x->qnext)
		if (x == b) {
			if (prev)
				prev->qnext = b->qnext;
			else
				q->head = b->qnext;
			if (q->tail == b)
				q->tail = prev;
			q->queued--;
			b->qnext = NULL;
			b->enqueued = 0;
			return;
		}
}

static void post(aq_queue *q, int kind, aq_buffer *b, uint32_t prop)
{
	if (q->ev_count == AQ_EVENTS) {
		q->ev_lost++;
		return;
	}
	aq_event *e = &q->ev[(q->ev_head + q->ev_count) % AQ_EVENTS];
	e->kind = kind;
	e->buf = b;
	e->prop = prop;
	q->ev_count++;
}

/* drops the callbacks still to come for b (NULL: for every buffer) */
static void drop_buffer_events(aq_queue *q, const aq_buffer *b)
{
	int n = 0;
	for (int i = 0; i < q->ev_count; i++) {
		aq_event e = q->ev[(q->ev_head + i) % AQ_EVENTS];
		if (e.kind == EV_BUFFER && (!b || e.buf == b))
			continue;
		q->ev[(q->ev_head + n) % AQ_EVENTS] = e;
		n++;
	}
	q->ev_count = n;
}

/* ---- the voice ---- */

/* Volume and pan: a mono queue is heard at full level on both sides, as
 * CoreAudio copies its channel to both (a voice pans mono with equal power,
 * cos(pi/4) of it on each side at the centre). */
static void apply_params(aq_queue *q)
{
	float gain = q->fmt.channels == 1 ? q->volume * 1.41421356f : q->volume;
	mixer_voice_update(q->voice, gain, q->pan, 1, MIX_KEEP_LOOPS);
}

/* The voice gets the enqueued buffers it does not have yet, as many as it
 * takes, and starts again if it had run dry. */
static void feed(aq_queue *q)
{
	aq_buffer *b = q->head;
	for (int i = 0; i < q->fed && b; i++)
		b = b->qnext;
	for (; b; b = b->qnext) {
		if (!mixer_voice_queue_add(q->voice, b->data, b->frames))
			break;
		q->fed++;
	}
	if (q->fed && !q->paused && !mixer_voice_playing(q->voice))
		mixer_voice_queue_go(q->voice);
}

/* Starts the voice over with the enqueued buffers in their order (at Start
 * after buffers moved while it was paused); the sample time goes on. */
static void voice_restart(aq_queue *q)
{
	q->played_base += mixer_voice_queue_played(q->voice);
	mixer_voice_queue_start(q->voice, (int)q->fmt.channels, (uint32_t)(q->fmt.sample_rate + 0.5));
	apply_params(q);
	q->fed = 0;
	q->reorder = 0;
	feed(q);
}

/* The queue stops now: the voice lets go of the buffers, which are the
 * game's again; listeners hear of it from the thread. */
static void stop_now(aq_queue *q)
{
	mixer_voice_stop(q->voice);
	while (q->head)
		fifo_remove(q, q->head);
	q->fed = 0;
	q->paused = q->stopping = q->reorder = 0;
	q->played_base = 0;
	if (q->started) {
		q->started = 0;
		post(q, EV_PROPERTY, NULL, AQ_IS_RUNNING);
		wake();
	}
}

/* ---- the queue thread ---- */

/* Under the HLE lock: the buffers the voice finished go back to the game (in
 * order: the voice plays them as they were enqueued), and an asynchronous
 * stop ends once nothing is left to play. */
static void poll_queue(aq_queue *q)
{
	if (!q->started || q->paused)
		return;
	if (q->fed) {
		int n = mixer_voice_queue_done(q->voice);
		for (; n > 0 && q->fed > 0 && q->head; n--) {
			aq_buffer *b = q->head;
			fifo_remove(q, b);
			q->fed--;
			post(q, EV_BUFFER, b, 0);
		}
		feed(q);
	}
	if (q->stopping && !q->queued && !mixer_voice_playing(q->voice))
		stop_now(q);
}

static int listening(const aq_queue *q, const aq_listener *l)
{
	for (int i = 0; i < q->nlisteners; i++)
		if (!memcmp(&q->listeners[i], l, sizeof(*l)))
			return 1;
	return 0;
}

/* Under the HLE lock: q's next event, as guest code (guest_call lets the lock
 * go meanwhile), with an autorelease pool around it. */
static void deliver(aq_queue *q)
{
	aq_event e = q->ev[q->ev_head];
	q->ev_head = (q->ev_head + 1) % AQ_EVENTS;
	q->ev_count--;
	cb_queue = q;
	if (e.kind == EV_BUFFER) {
		if (q->proc) {
			cb_buffer = e.buf;
			uint32_t pool = objc_pool_push();
			GUEST_CALL(q->proc, q->user, (uint32_t)(uintptr_t)q, (uint32_t)(uintptr_t)e.buf);
			objc_pool_pop(pool);
			cb_buffer = NULL;
			if (e.buf->free_later)
				buffer_free(e.buf);
		}
	} else {
		aq_listener l[AQ_LISTENERS];
		int n = 0;
		for (int i = 0; i < q->nlisteners; i++)
			if (q->listeners[i].prop == e.prop)
				l[n++] = q->listeners[i];
		for (int i = 0; i < n && !q->dead; i++) {
			if (!listening(q, &l[i]))   /* removed by the one before */
				continue;
			uint32_t pool = objc_pool_push();
			GUEST_CALL(l[i].proc, l[i].data, (uint32_t)(uintptr_t)q, e.prop);
			objc_pool_pop(pool);
		}
	}
	cb_queue = NULL;
	if (q->dead)
		queue_free(q);
}

static void aq_service(void)
{
	for (aq_queue *q = queues; q; q = q->next)
		poll_queue(q);
	/* one event at a time: a callback may dispose of any queue */
	for (int k = 0; k < AQ_DELIVERIES; k++) {
		aq_queue *q = queues;
		while (q && !q->ev_count)
			q = q->next;
		if (!q)
			break;
		deliver(q);
	}
	for (aq_queue *q = queues; q; q = q->next) {
		if (q->ev_count)
			wake();                 /* more than AQ_DELIVERIES: the next round */
		if (q->ev_lost) {
			tlog("audioqueue: queue 0x%08x: %u notifications lost (its event list was full)",
			     (unsigned)(uintptr_t)q, (unsigned)q->ev_lost);
			q->ev_lost = 0;
		}
	}
	update_polling();
}

static int aq_main(SceSize args, void *argp)
{
	(void)args;
	(void)argp;
	for (;;) {
		SceUInt timeout = AQ_POLL_US;
		sceKernelWaitSema(aq_sema, 1, aq_polling ? &timeout : NULL);
		hle_enter();
		aq_service();
		hle_leave();
	}
	return 0;
}

/* The queue thread, at the first queue (under the HLE lock). 0 when it cannot run. */
static int aq_setup(void)
{
	if (aq_state)
		return aq_state > 0;
	aq_sema = sceKernelCreateSema("audioqueue", 0, 0, 0x7fffffff, NULL);
	/* on the cores the game's main thread leaves (as the mixer and decoders) */
	SceUID th = aq_sema < 0 ? aq_sema
	                        : sceKernelCreateThread("audioqueue", aq_main, AQ_PRIORITY, AQ_STACK, 0,
	                                                SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2, NULL);
	int r = th < 0 ? th : sceKernelStartThread(th, 0, NULL);
	if (r < 0) {
		tlog("audioqueue: no queue thread (0x%08x)", (unsigned)r);
		aq_state = -1;
		return 0;
	}
	aq_state = 1;
	return 1;
}

/* ---- AudioQueue ---- */

/* what a voice plays as it is: interleaved 16-bit signed native PCM, 1 or 2 channels */
static int playable(const asbd *f)
{
	return f->format_id == FORMAT_LPCM && (f->flags & FLAG_SIGNED) &&
	       !(f->flags & (FLAG_FLOAT | FLAG_BIG_ENDIAN | FLAG_NON_INTERLEAVED)) && f->bits == 16 &&
	       (f->channels == 1 || f->channels == 2) && f->frames_per_packet == 1 &&
	       f->bytes_per_frame == 2 * f->channels && f->bytes_per_packet == f->bytes_per_frame &&
	       f->sample_rate >= 1000 && f->sample_rate <= 192000;
}

int hle_AudioQueueNewOutput(void *format, void *proc, void *user, void *run_loop, void *run_loop_mode,
	unsigned int flags, void *out)
{
	(void)run_loop_mode;
	(void)flags;
	uint32_t zero = 0;
	if (!format || !out)
		return ERR_PARAM;
	memcpy(out, &zero, 4);
	asbd f;
	read_asbd(format, &f);
	if (!playable(&f)) {
		char key[48], cc[5];
		fourcc_str(f.format_id, cc);
		snprintf(key, sizeof(key), "aq-fmt-%08x-%08x-%u-%u", (unsigned)f.format_id, (unsigned)f.flags, (unsigned)f.bits,
		         (unsigned)f.channels);
		objc_warn_once(key, "audioqueue: output format '%s' refused (flags 0x%x, %u-bit, %u ch, %.0f Hz): "
		               "only 16-bit PCM of 1 or 2 channels plays", cc, (unsigned)f.flags, (unsigned)f.bits,
		               (unsigned)f.channels, f.sample_rate);
		return AQ_ERR_FORMAT;
	}
	if (run_loop)
		objc_warn_once("aq-runloop", "audioqueue: callbacks come from the queue thread, not the run loop given");
	if (!aq_setup())
		return ERR_MEM_FULL;
	aq_queue *q = calloc(1, sizeof(*q));
	if (!q)
		return ERR_MEM_FULL;
	q->voice = mixer_voice_new();
	if (!q->voice) {
		free(q);
		return ERR_MEM_FULL;
	}
	q->fmt = f;
	q->proc = (uint32_t)(uintptr_t)proc;
	q->user = (uint32_t)(uintptr_t)user;
	q->volume = 1;
	q->play_rate = 1;
	apply_params(q);
	q->next = queues;
	queues = q;
	uint32_t handle = (uint32_t)(uintptr_t)q;
	memcpy(out, &handle, 4);
	tlog("audioqueue: queue 0x%08x: %.0f Hz, %u ch, callback 0x%08x", (unsigned)handle, f.sample_rate,
	     (unsigned)f.channels, (unsigned)q->proc);
	return 0;
}

int hle_AudioQueueDispose(void *ref, unsigned char immediate)
{
	(void)immediate;                /* always at once (the game asks for that) */
	aq_queue *q = find_queue(ref);
	if (!q)
		return ERR_PARAM;
	for (aq_queue **pp = &queues; *pp; pp = &(*pp)->next)
		if (*pp == q) {
			*pp = q->next;
			break;
		}
	mixer_voice_stop(q->voice);
	q->started = 0;
	q->ev_count = 0;                /* nothing more is delivered */
	if (q == cb_queue)
		q->dead = 1;                /* its callback runs: freed when it returns */
	else
		queue_free(q);
	update_polling();
	return 0;
}

int hle_AudioQueueAllocateBufferWithPacketDescriptions(void *ref, unsigned int bytes, unsigned int descs, void *out)
{
	uint32_t zero = 0;
	if (out)
		memcpy(out, &zero, 4);
	aq_queue *q = find_queue(ref);
	if (!q || !out)
		return ERR_PARAM;
	if (bytes > AQ_MAX_BYTES || descs > AQ_MAX_DESCS)
		return AQ_ERR_INVALID_PARAMETER;
	/* plain malloc: the game reads and writes the buffers in the same address space */
	aq_buffer *b = calloc(1, sizeof(*b));
	void *data = b ? malloc(bytes ? bytes : 1) : NULL;
	void *d = descs ? calloc(descs, 16) : NULL;   /* AudioStreamPacketDescription: 16 bytes */
	if (!data || (descs && !d)) {
		free(b);
		free(data);
		free(d);
		return ERR_MEM_FULL;
	}
	b->data = data;
	b->descs = d;
	b->pub[BUF_CAPACITY] = bytes;
	b->pub[BUF_DATA] = (uint32_t)(uintptr_t)data;
	b->pub[BUF_DESC_CAPACITY] = descs;
	b->pub[BUF_DESCS] = (uint32_t)(uintptr_t)d;
	b->next = q->buffers;
	q->buffers = b;
	uint32_t handle = (uint32_t)(uintptr_t)b;
	memcpy(out, &handle, 4);
	return 0;
}

int hle_AudioQueueAllocateBuffer(void *ref, unsigned int bytes, void *out)
{
	return hle_AudioQueueAllocateBufferWithPacketDescriptions(ref, bytes, 0, out);
}

int hle_AudioQueueFreeBuffer(void *ref, void *buf)
{
	aq_queue *q = find_queue(ref);
	if (!q)
		return ERR_PARAM;
	aq_buffer *b = find_buffer(q, buf);
	if (!b)
		return AQ_ERR_INVALID_BUFFER;
	if (b->enqueued) {
		if (q->started)
			return AQ_ERR_BUFFER_IN_QUEUE;
		fifo_remove(q, b);          /* enqueued before a Start: no voice has it */
	}
	drop_buffer_events(q, b);
	for (aq_buffer **pp = &q->buffers; *pp; pp = &(*pp)->next)
		if (*pp == b) {
			*pp = b->next;
			break;
		}
	if (b == cb_buffer)
		b->free_later = 1;          /* freed when its callback returns */
	else
		buffer_free(b);
	return 0;
}

int hle_AudioQueueEnqueueBuffer(void *ref, void *buf, unsigned int ndescs, void *descs)
{
	(void)ndescs;
	(void)descs;                    /* PCM: whole frames, no packet descriptions */
	aq_queue *q = find_queue(ref);
	if (!q)
		return ERR_PARAM;
	aq_buffer *b = find_buffer(q, buf);
	if (!b)
		return AQ_ERR_INVALID_BUFFER;
	uint32_t size = b->pub[BUF_SIZE] < b->pub[BUF_CAPACITY] ? b->pub[BUF_SIZE] : b->pub[BUF_CAPACITY];
	uint32_t frames = size / q->fmt.bytes_per_frame;
	if (!frames)
		return AQ_ERR_BUFFER_EMPTY;
	if (b->enqueued) {
		/* startActual fills and enqueues every buffer again after stop()
		 * (AudioQueuePause): the new data goes to the end, in the order it
		 * was read, and the voice takes that order at AudioQueueStart */
		if (q->started && !q->paused)
			return AQ_ERR_ENQUEUED_TWICE;
		fifo_remove(q, b);
		if (q->started)
			q->reorder = 1;
	}
	drop_buffer_events(q, b);       /* the game took it back without waiting for the callback */
	b->frames = frames;
	fifo_push(q, b);
	if (q->started && !q->reorder)
		feed(q);
	return 0;
}

int hle_AudioQueuePrime(void *ref, unsigned int frames, void *out_prepared)
{
	(void)frames;                   /* PCM: nothing to decode ahead */
	aq_queue *q = find_queue(ref);
	if (!q)
		return ERR_PARAM;
	if (out_prepared) {
		uint64_t n = 0;
		for (aq_buffer *b = q->head; b; b = b->qnext)
			n += b->frames;
		uint32_t v = n > UINT32_MAX ? UINT32_MAX : (uint32_t)n;
		memcpy(out_prepared, &v, 4);
	}
	return 0;
}

int hle_AudioQueueStart(void *ref, void *start_time)
{
	(void)start_time;               /* now */
	aq_queue *q = find_queue(ref);
	if (!q)
		return ERR_PARAM;
	if (!q->started) {
		mixer_voice_queue_start(q->voice, (int)q->fmt.channels, (uint32_t)(q->fmt.sample_rate + 0.5));
		apply_params(q);
		q->fed = 0;
		q->played_base = 0;
		q->paused = q->stopping = q->reorder = 0;
		q->started = 1;
		feed(q);
		post(q, EV_PROPERTY, NULL, AQ_IS_RUNNING);
		wake();
	} else {
		q->stopping = 0;            /* started again before an asynchronous stop ended */
		if (q->paused) {
			q->paused = 0;
			if (q->reorder) {
				voice_restart(q);
			} else {
				mixer_voice_pause(q->voice, 0);
				feed(q);
			}
		}
	}
	update_polling();
	return 0;
}

int hle_AudioQueuePause(void *ref)
{
	aq_queue *q = find_queue(ref);
	if (!q)
		return ERR_PARAM;
	if (q->started && !q->paused) {  /* IsRunning stays 1 */
		q->paused = 1;
		mixer_voice_pause(q->voice, 1);
	}
	update_polling();
	return 0;
}

int hle_AudioQueueStop(void *ref, unsigned char immediate)
{
	aq_queue *q = find_queue(ref);
	if (!q)
		return ERR_PARAM;
	if (immediate || !q->started) {
		drop_buffer_events(q, NULL);
		stop_now(q);
	} else {
		q->stopping = 1;            /* the thread stops it when the queued buffers are played */
	}
	update_polling();
	return 0;
}

int hle_AudioQueueFlush(void *ref)
{
	/* the decoder's tail: PCM has none, every queued frame plays as it is */
	return find_queue(ref) ? 0 : ERR_PARAM;
}

static float *param_of(aq_queue *q, unsigned int id)
{
	switch (id) {
	case PARAM_VOLUME: return &q->volume;
	case PARAM_PLAY_RATE: return &q->play_rate;
	case PARAM_PITCH: return &q->pitch;
	case PARAM_RAMP_TIME: return &q->ramp_time;
	case PARAM_PAN: return &q->pan;
	}
	return NULL;
}

int hle_AudioQueueGetParameter(void *ref, unsigned int id, void *out)
{
	aq_queue *q = find_queue(ref);
	if (!q || !out)
		return ERR_PARAM;
	float *p = param_of(q, id);
	if (!p)
		return AQ_ERR_INVALID_PARAMETER;
	memcpy(out, p, 4);
	return 0;
}

int hle_AudioQueueSetParameter(void *ref, unsigned int id, float value)
{
	aq_queue *q = find_queue(ref);
	if (!q)
		return ERR_PARAM;
	float *p = param_of(q, id);
	if (!p || isnan(value))
		return AQ_ERR_INVALID_PARAMETER;
	if (id == PARAM_VOLUME)
		value = value < 0 ? 0 : value > 1 ? 1 : value;
	else if (id == PARAM_PAN)
		value = value < -1 ? -1 : value > 1 ? 1 : value;
	else if (id == PARAM_PLAY_RATE || id == PARAM_PITCH)
		objc_warn_once("aq-rate", "audioqueue: kAudioQueueParam_PlayRate and _Pitch are kept, not applied");
	*p = value;
	apply_params(q);
	return 0;
}

static int bad_property(const char *how, unsigned int id)
{
	char key[32], cc[5];
	fourcc_str(id, cc);
	snprintf(key, sizeof(key), "aq-%s-%08x", how, id);
	objc_warn_once(key, "audioqueue: AudioQueue%sProperty '%s' is not supported", how, cc);
	return AQ_ERR_INVALID_PROPERTY;
}

int hle_AudioQueueGetProperty(void *ref, unsigned int id, void *out, void *io_size)
{
	aq_queue *q = find_queue(ref);
	if (!q || !out || !io_size)
		return ERR_PARAM;
	uint8_t buf[40];
	const void *src = buf;
	uint32_t need = 4, v = 0, have;
	double d;
	switch (id) {
	case AQ_IS_RUNNING:
		v = (uint32_t)q->started;
		memcpy(buf, &v, 4);
		break;
	case AQ_DEVICE_CHANNELS:
		v = 2;
		memcpy(buf, &v, 4);
		break;
	case AQ_MAX_PACKET:
		memcpy(buf, &q->fmt.bytes_per_packet, 4);
		break;
	case AQ_DEVICE_RATE:            /* the AudioSession's hardware rate */
		d = AUDIO_HW_RATE;
		memcpy(buf, &d, 8);
		need = 8;
		break;
	case AQ_STREAM_FORMAT:
		write_asbd(buf, &q->fmt);
		need = 40;
		break;
	case AQ_MAGIC_COOKIE:
	case AQ_CHANNEL_LAYOUT:
		src = id == AQ_MAGIC_COOKIE ? q->cookie : q->layout;
		need = id == AQ_MAGIC_COOKIE ? q->cookie_size : q->layout_size;
		if (!src)
			return AQ_ERR_INVALID_PROPERTY;
		break;
	default:
		return bad_property("Get", id);
	}
	memcpy(&have, io_size, 4);
	if (have < need)
		return AQ_ERR_PROPERTY_SIZE;
	memcpy(out, src, need);
	memcpy(io_size, &need, 4);
	return 0;
}

int hle_AudioQueueSetProperty(void *ref, unsigned int id, void *data, unsigned int size)
{
	aq_queue *q = find_queue(ref);
	if (!q)
		return ERR_PARAM;
	if (id != AQ_MAGIC_COOKIE && id != AQ_CHANNEL_LAYOUT)
		return bad_property("Set", id);
	if (size && !data)
		return ERR_PARAM;
	if (size > 65536)
		return AQ_ERR_PROPERTY_SIZE;
	/* kept and read back: PCM needs neither */
	void *copy = NULL;
	if (size) {
		copy = malloc(size);
		if (!copy)
			return ERR_MEM_FULL;
		memcpy(copy, data, size);
	}
	void **slot = id == AQ_MAGIC_COOKIE ? &q->cookie : &q->layout;
	free(*slot);
	*slot = copy;
	*(id == AQ_MAGIC_COOKIE ? &q->cookie_size : &q->layout_size) = size;
	return 0;
}

int hle_AudioQueueAddPropertyListener(void *ref, unsigned int id, void *proc, void *data)
{
	aq_queue *q = find_queue(ref);
	if (!q || !proc)
		return ERR_PARAM;
	if (q->nlisteners == AQ_LISTENERS)
		return ERR_MEM_FULL;
	if (id != AQ_IS_RUNNING) {
		char key[32], cc[5];
		fourcc_str(id, cc);
		snprintf(key, sizeof(key), "aq-listen-%08x", id);
		objc_warn_once(key, "audioqueue: a listener for '%s' is never called (only IsRunning changes)", cc);
	}
	q->listeners[q->nlisteners++] = (aq_listener){ id, (uint32_t)(uintptr_t)proc, (uint32_t)(uintptr_t)data };
	return 0;
}

int hle_AudioQueueRemovePropertyListener(void *ref, unsigned int id, void *proc, void *data)
{
	aq_queue *q = find_queue(ref);
	if (!q)
		return ERR_PARAM;
	aq_listener l = { id, (uint32_t)(uintptr_t)proc, (uint32_t)(uintptr_t)data };
	for (int i = 0; i < q->nlisteners; i++)
		if (!memcmp(&q->listeners[i], &l, sizeof(l))) {
			memmove(&q->listeners[i], &q->listeners[i + 1], (size_t)(q->nlisteners - i - 1) * sizeof(l));
			q->nlisteners--;
			return 0;
		}
	return AQ_ERR_INVALID_PARAMETER;
}

int hle_AudioQueueCreateTimeline(void *ref, void *out)
{
	aq_queue *q = find_queue(ref);
	if (!q || !out)
		return ERR_PARAM;
	q->timeline = 1;
	uint32_t handle = (uint32_t)(uintptr_t)&q->timeline;   /* one per queue */
	memcpy(out, &handle, 4);
	return 0;
}

int hle_AudioQueueDisposeTimeline(void *ref, void *timeline)
{
	aq_queue *q = find_queue(ref);
	if (!q || timeline != (void *)&q->timeline)
		return ERR_PARAM;
	q->timeline = 0;
	return 0;
}

int hle_AudioQueueGetCurrentTime(void *ref, void *timeline, void *out, void *discontinuity)
{
	aq_queue *q = find_queue(ref);
	if (!q || (timeline && timeline != (void *)&q->timeline))
		return ERR_PARAM;
	if (!q->started)
		return AQ_ERR_RUN_STATE;    /* getMediaTime: the time is unknown */
	if (out) {
		/* AudioTimeStamp (64 bytes): mSampleTime (frames at the queue's rate
		 * since Start), mHostTime (ns: mach_absolute_time with a 1/1
		 * timebase), mRateScalar, ..., mFlags at 56 */
		uint32_t ts[16];
		double sample = (double)(q->played_base + mixer_voice_queue_played(q->voice)), scalar = 1.0;
		uint64_t host = (uint64_t)sceKernelGetProcessTimeWide() * 1000;
		memset(ts, 0, sizeof(ts));
		memcpy(&ts[0], &sample, 8);
		memcpy(&ts[2], &host, 8);
		memcpy(&ts[4], &scalar, 8);
		ts[14] = TS_SAMPLE_TIME | TS_HOST_TIME | TS_RATE_SCALAR;
		memcpy(out, ts, sizeof(ts));
	}
	if (discontinuity) {
		uint8_t no = 0;             /* Boolean */
		memcpy(discontinuity, &no, 1);
	}
	return 0;
}
