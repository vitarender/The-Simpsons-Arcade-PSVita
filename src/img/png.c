/*
 * PNG decoding and encoding (including Apple CgBI PNGs) via zlib.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "img.h"

#define MAX_PIXELS (1u << 26)   /* 8192x8192: anything larger is a corrupt header, not a texture */

static int fail(char *err, size_t errn, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static int fail(char *err, size_t errn, const char *fmt, ...)
{
	if (err && errn > 5) {
		memcpy(err, "PNG: ", 5);
		va_list ap;
		va_start(ap, fmt);
		vsnprintf(err + 5, errn - 5, fmt, ap);
		va_end(ap);
	} else if (err && errn) {
		err[0] = 0;
	}
	return -1;
}

static uint32_t be32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

int img_is_png(const uint8_t *b, uint32_t n)
{
	static const uint8_t sig[8] = { 0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a };
	return b && n >= 8 && !memcmp(b, sig, 8);
}

/* Adam7: x0, y0, dx, dy per pass */
static const uint8_t PASSES[7][4] = { { 0, 0, 8, 8 }, { 4, 0, 8, 8 }, { 0, 4, 4, 8 }, { 2, 0, 4, 4 }, { 0, 2, 2, 4 }, { 1, 0, 2, 2 }, { 0, 1, 1, 2 } };
static const uint8_t CHANNELS[7] = { 1, 0, 3, 1, 2, 0, 4 };

static int depth_ok(int ct, int depth)
{
	switch (ct) {
	case 0: return depth == 1 || depth == 2 || depth == 4 || depth == 8 || depth == 16;
	case 3: return depth == 1 || depth == 2 || depth == 4 || depth == 8;
	case 2: case 4: case 6: return depth == 8 || depth == 16;
	default: return 0;
	}
}

/* Reverse one scanline's filter in place. prev: the previous row of the same
 * pass (already unfiltered), or NULL on a pass's first row (reads as zeros).
 * -1 for an unknown filter type. */
static int unfilter(uint8_t *row, const uint8_t *prev, uint32_t len, uint32_t bpp, int type)
{
	uint32_t i;
	switch (type) {
	case 0:
		return 0;
	case 1:
		for (i = bpp; i < len; i++)
			row[i] += row[i - bpp];
		return 0;
	case 2:
		if (prev)
			for (i = 0; i < len; i++)
				row[i] += prev[i];
		return 0;
	case 3:
		if (!prev) {
			for (i = bpp; i < len; i++)
				row[i] += row[i - bpp] >> 1;
			return 0;
		}
		for (i = 0; i < bpp; i++)
			row[i] += prev[i] >> 1;
		for (; i < len; i++)
			row[i] += (row[i - bpp] + prev[i]) >> 1;
		return 0;
	case 4:
		if (!prev) {   /* Paeth(a, 0, 0) = a */
			for (i = bpp; i < len; i++)
				row[i] += row[i - bpp];
			return 0;
		}
		for (i = 0; i < bpp; i++)   /* Paeth(0, b, 0) = b */
			row[i] += prev[i];
		for (; i < len; i++) {
			int a = row[i - bpp], b = prev[i], c = prev[i - bpp];
			int pa = abs(b - c), pb = abs(a - c), pc = abs(a + b - 2 * c);   /* |p - a|, |p - b|, |p - c|, p = a + b - c */
			row[i] += pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
		}
		return 0;
	default:
		return -1;
	}
}

/* per-format state for emit(): palette as RGBA, or the tRNS color key */
typedef struct {
	int ct, depth;
	int has_key;
	int key[3];          /* ct 0: key[0]; ct 2: r, g, b (raw samples) */
	uint8_t lut[1024];   /* ct 3 */
} png_fmt;

/* Expand n pixels of an unfiltered scanline at s to RGBA at o, `step` bytes
 * apart (4, or 4 * dx inside an Adam7 pass). */
static void emit(const png_fmt *f, const uint8_t *s, uint32_t n, uint8_t *o, uint32_t step)
{
	const int ct = f->ct, depth = f->depth;
	uint32_t i;
	if (ct == 6) {
		if (depth == 8)
			for (i = 0; i < n; i++, s += 4, o += step) {
				o[0] = s[0]; o[1] = s[1]; o[2] = s[2]; o[3] = s[3];
			}
		else
			for (i = 0; i < n; i++, s += 8, o += step) {
				o[0] = s[0]; o[1] = s[2]; o[2] = s[4]; o[3] = s[6];
			}
	} else if (ct == 2) {
		const int kr = f->has_key ? f->key[0] : -1, kg = f->has_key ? f->key[1] : -1, kb = f->has_key ? f->key[2] : -1;
		if (depth == 8)
			for (i = 0; i < n; i++, s += 3, o += step) {
				const int r = s[0], g = s[1], b = s[2];
				o[0] = r; o[1] = g; o[2] = b;
				o[3] = r == kr && g == kg && b == kb ? 0 : 255;
			}
		else
			for (i = 0; i < n; i++, s += 6, o += step) {
				o[0] = s[0]; o[1] = s[2]; o[2] = s[4];
				o[3] = ((s[0] << 8) | s[1]) == kr && ((s[2] << 8) | s[3]) == kg && ((s[4] << 8) | s[5]) == kb ? 0 : 255;
			}
	} else if (ct == 4) {
		const uint32_t sz = depth >> 2;   /* 2 or 4 bytes per pixel */
		for (i = 0; i < n; i++, s += sz, o += step) {
			const uint8_t g = s[0];
			o[0] = g; o[1] = g; o[2] = g; o[3] = s[sz >> 1];
		}
	} else if (ct == 0) {
		const int k = f->has_key ? f->key[0] : -1;
		if (depth == 8)
			for (i = 0; i < n; i++, o += step) {
				const uint8_t g = s[i];
				o[0] = g; o[1] = g; o[2] = g; o[3] = g == k ? 0 : 255;
			}
		else if (depth == 16)
			for (i = 0; i < n; i++, s += 2, o += step) {
				const uint8_t g = s[0];
				o[0] = g; o[1] = g; o[2] = g; o[3] = ((g << 8) | s[1]) == k ? 0 : 255;
			}
		else {
			const int mask = (1 << depth) - 1, scale = 255 / mask;   /* bit replication: 1->255, 2->85, 4->17 */
			uint32_t bit = 0;
			for (i = 0; i < n; i++, bit += depth, o += step) {
				const int v = (s[bit >> 3] >> (8 - depth - (bit & 7))) & mask;
				const uint8_t g = (uint8_t)(v * scale);
				o[0] = g; o[1] = g; o[2] = g; o[3] = v == k ? 0 : 255;
			}
		}
	} else {   /* palette */
		const uint8_t *lut = f->lut;
		if (depth == 8)
			for (i = 0; i < n; i++, o += step) {
				const uint8_t *e = lut + (s[i] << 2);
				o[0] = e[0]; o[1] = e[1]; o[2] = e[2]; o[3] = e[3];
			}
		else {
			const int mask = (1 << depth) - 1;
			uint32_t bit = 0;
			for (i = 0; i < n; i++, bit += depth, o += step) {
				const uint8_t *e = lut + ((((s[bit >> 3] >> (8 - depth - (bit & 7))) & mask)) << 2);
				o[0] = e[0]; o[1] = e[1]; o[2] = e[2]; o[3] = e[3];
			}
		}
	}
}

typedef struct { const uint8_t *p; uint32_t n; } idat_part;

/* Inflate the IDAT parts into out (size bytes); the stream may hold more,
 * which is ignored. Returns the bytes produced, or -1 with a message. */
static int64_t inflate_parts(const idat_part *parts, int nparts, int raw, uint8_t *out, uint32_t size, char *err,
                             size_t errn)
{
	z_stream zs;
	memset(&zs, 0, sizeof(zs));
	if (inflateInit2(&zs, raw ? -15 : 15) != Z_OK)
		return fail(err, errn, "inflate: out of memory");
	zs.next_out = out;
	zs.avail_out = size;
	for (int i = 0; i < nparts && zs.avail_out; i++) {
		zs.next_in = (Bytef *)(uintptr_t)parts[i].p;
		zs.avail_in = parts[i].n;
		while (zs.avail_in && zs.avail_out) {
			int rc = inflate(&zs, Z_NO_FLUSH);
			if (rc == Z_STREAM_END)
				goto done;
			if (rc == Z_OK)
				continue;
			if (rc == Z_BUF_ERROR)   /* needs the next part */
				break;
			const char *msg = zs.msg ? zs.msg : "corrupt data";
			if (rc == Z_NEED_DICT)
				msg = "zlib preset dictionary not supported";
			else if (rc == Z_MEM_ERROR)
				msg = "out of memory";
			else if (!raw && (strstr(msg, "header") || strstr(msg, "compression method") || strstr(msg, "window size")))
				msg = "bad zlib header";
			fail(err, errn, "inflate: %s", msg);
			inflateEnd(&zs);
			return -1;
		}
	}
done:;
	int64_t got = (int64_t)size - zs.avail_out;
	inflateEnd(&zs);
	return got;
}

int img_decode_png(const uint8_t *b, uint32_t n, img_image *out, char *err, size_t errn)
{
	memset(out, 0, sizeof(*out));
	if (!img_is_png(b, n))
		return fail(err, errn, "bad signature");
	uint32_t pos = 8, w = 0, h = 0;
	int have_hdr = 0, cgbi = 0, depth = 0, ct = 0, interlace = 0;
	const uint8_t *plte = NULL, *trns = NULL;
	uint32_t plte_len = 0, trns_len = 0;
	idat_part *parts = NULL;
	int nparts = 0, cap_parts = 0;
	uint8_t *raw = NULL, *px = NULL;
	png_fmt *f = NULL;
	int rc = -1;
#define FAIL(...) do { fail(err, errn, __VA_ARGS__); goto out; } while (0)
	for (;;) {
		if ((uint64_t)pos + 12 > n) {
			if (nparts)
				break;
			FAIL("unexpected end of file");
		}
		const uint32_t len = be32(b + pos), d = pos + 8;
		char type[5] = { (char)b[pos + 4], (char)b[pos + 5], (char)b[pos + 6], (char)b[pos + 7], 0 };
		if (nparts && strcmp(type, "IDAT"))
			break;   /* image data complete: later chunks never matter */
		if (len > n - d - 4)
			FAIL("truncated %s chunk", type);
		const int is_ihdr = !strcmp(type, "IHDR"), is_cgbi = !strcmp(type, "CgBI"), is_trns = !strcmp(type, "tRNS");
		const int is_plte = !strcmp(type, "PLTE"), is_idat = !strcmp(type, "IDAT"), is_iend = !strcmp(type, "IEND");
		if (!have_hdr && !is_ihdr && !is_cgbi)
			FAIL("%s before IHDR", type);
		/* libpng defaults: a CRC error is fatal in critical chunks; an ancillary
		 * chunk with one is dropped. tRNS is the only ancillary chunk read here. */
		if (is_ihdr || is_plte || is_idat || is_cgbi || is_trns) {
			uint32_t crc = (uint32_t)crc32(0, b + pos + 4, len + 4);
			if (crc != be32(b + d + len)) {
				if (!is_trns)
					FAIL("bad CRC in %s", type);
				pos = d + len + 4;
				continue;
			}
		}
		if (is_cgbi) {
			cgbi = 1;
		} else if (is_ihdr) {
			if (have_hdr)
				FAIL("duplicate IHDR");
			if (len != 13)
				FAIL("bad IHDR length");
			w = be32(b + d);
			h = be32(b + d + 4);
			depth = b[d + 8];
			ct = b[d + 9];
			interlace = b[d + 12];
			if (!w || !h || w > 0x7fffffffu || h > 0x7fffffffu)
				FAIL("bad size %ux%u", (unsigned)w, (unsigned)h);
			if ((uint64_t)w * h > MAX_PIXELS)
				FAIL("image too large (%ux%u)", (unsigned)w, (unsigned)h);
			if (!depth_ok(ct, depth))
				FAIL("bad color type %d / bit depth %d", ct, depth);
			if (b[d + 10] || b[d + 11] || interlace > 1)
				FAIL("bad compression, filter or interlace method");
			have_hdr = 1;
		} else if (is_plte) {
			if (len % 3 || !len || len > 768)
				FAIL("bad PLTE length");
			plte = b + d;
			plte_len = len;
		} else if (is_trns) {
			trns = b + d;
			trns_len = len;
		} else if (is_idat) {
			if (nparts == cap_parts) {
				cap_parts = cap_parts ? cap_parts * 2 : 16;
				idat_part *np = realloc(parts, cap_parts * sizeof(*parts));
				if (!np)
					FAIL("out of memory");
				parts = np;
			}
			parts[nparts].p = b + d;
			parts[nparts].n = len;
			nparts++;
		} else if (is_iend) {
			FAIL("no image data");
		} else if (!(b[pos + 4] & 0x20)) {
			/* libpng rejects unknown critical chunks (uppercase first letter) */
			FAIL("unknown critical chunk %s", type);
		}
		pos = d + len + 4;
	}
	if (!have_hdr)
		FAIL("missing IHDR");
	if (ct == 3 && !plte)
		FAIL("missing PLTE");

	/* Per-format state: palette as RGBA (entries past PLTE stay opaque black,
	 * like libpng's zeroed 256-entry palette), or the tRNS color key. */
	f = calloc(1, sizeof(*f));
	if (!f)
		FAIL("out of memory");
	f->ct = ct;
	f->depth = depth;
	int has_alpha = ct == 4 || ct == 6;
	if (ct == 3) {
		for (int i = 0; i < 256; i++)
			f->lut[i * 4 + 3] = 255;
		for (uint32_t i = 0; i < plte_len / 3; i++) {
			f->lut[i * 4] = plte[i * 3];
			f->lut[i * 4 + 1] = plte[i * 3 + 1];
			f->lut[i * 4 + 2] = plte[i * 3 + 2];
		}
		if (trns && trns_len <= plte_len / 3) {   /* libpng drops a tRNS longer than PLTE */
			for (uint32_t i = 0; i < trns_len; i++)
				f->lut[i * 4 + 3] = trns[i];
			has_alpha = 1;
		}
	} else if (trns && (ct == 0 || ct == 2)) {
		const int mask = depth == 16 ? 0xffff : (1 << depth) - 1;
#define KEY(i) ((((int)trns[i] << 8) | trns[(i) + 1]) & mask)
		if (ct == 0 && trns_len >= 2) {
			f->key[0] = KEY(0);
			f->has_key = has_alpha = 1;
		}
		if (ct == 2 && trns_len >= 6) {
			f->key[0] = KEY(0);
			f->key[1] = KEY(2);
			f->key[2] = KEY(4);
			f->has_key = has_alpha = 1;
		}
#undef KEY
	}

	const uint32_t bits = CHANNELS[ct] * depth, bpp = bits >> 3 ? bits >> 3 : 1;
#define ROW_BYTES(npx) ((uint32_t)(((uint64_t)(npx) * bits + 7) / 8))
	uint64_t size = 0;
	if (!interlace)
		size = (uint64_t)h * (1 + ROW_BYTES(w));
	else
		for (int p = 0; p < 7; p++) {
			const uint32_t x0 = PASSES[p][0], y0 = PASSES[p][1], dx = PASSES[p][2], dy = PASSES[p][3];
			if (w <= x0 || h <= y0)
				continue;
			const uint32_t pw = (w - x0 + dx - 1) / dx, ph = (h - y0 + dy - 1) / dy;
			size += (uint64_t)ph * (1 + ROW_BYTES(pw));
		}
	if (size > 0xffffffffu)
		FAIL("image too large (%ux%u)", (unsigned)w, (unsigned)h);
	raw = malloc(size);
	px = malloc((size_t)w * h * 4);
	if (!raw || !px)
		FAIL("out of memory (%ux%u)", (unsigned)w, (unsigned)h);
	const int64_t got = inflate_parts(parts, nparts, cgbi, raw, (uint32_t)size, err, errn);
	if (got < 0)
		goto out;
	if ((uint64_t)got < size)
		FAIL("image data too short (%u of %u bytes)", (unsigned)got, (unsigned)size);

	if (!interlace && ct == 6 && depth == 8) {
		/* common case: unfilter straight into the output, the row above as predictor */
		const uint32_t rb = w * 4;
		const uint8_t *r = raw;
		for (uint32_t y = 0; y < h; y++, r += rb + 1) {
			uint8_t *row = px + (size_t)y * rb;
			memcpy(row, r + 1, rb);
			if (unfilter(row, y ? row - rb : NULL, rb, 4, r[0]) < 0)
				FAIL("bad filter type %d", r[0]);
		}
	} else if (!interlace) {
		const uint32_t rb = ROW_BYTES(w);
		uint8_t *r = raw;
		for (uint32_t y = 0; y < h; y++, r += rb + 1) {
			if (unfilter(r + 1, y ? r + 1 - (rb + 1) : NULL, rb, bpp, r[0]) < 0)
				FAIL("bad filter type %d", r[0]);
			emit(f, r + 1, w, px + (size_t)y * w * 4, 4);
		}
	} else {
		uint8_t *r = raw;
		for (int p = 0; p < 7; p++) {
			const uint32_t x0 = PASSES[p][0], y0 = PASSES[p][1], dx = PASSES[p][2], dy = PASSES[p][3];
			if (w <= x0 || h <= y0)
				continue;
			const uint32_t pw = (w - x0 + dx - 1) / dx, ph = (h - y0 + dy - 1) / dy, rb = ROW_BYTES(pw);
			for (uint32_t j = 0; j < ph; j++, r += rb + 1) {
				if (unfilter(r + 1, j ? r + 1 - (rb + 1) : NULL, rb, bpp, r[0]) < 0)
					FAIL("bad filter type %d", r[0]);
				emit(f, r + 1, pw, px + (((size_t)(y0 + j * dy) * w + x0) * 4), dx * 4);
			}
		}
	}
#undef ROW_BYTES

	out->width = (int)w;
	out->height = (int)h;
	out->has_alpha = has_alpha;
	if (cgbi && (ct == 2 || ct == 6) && depth == 8) {
		/* stored as BGR(A); with alpha, also premultiplied (kept as is) */
		const size_t total = (size_t)w * h * 4;
		for (size_t i = 0; i < total; i += 4) {
			const uint8_t t = px[i];
			px[i] = px[i + 2];
			px[i + 2] = t;
		}
		if (ct == 6)
			out->premultiplied = 1;
	}
	out->data = px;
	px = NULL;
	rc = 0;
out:
#undef FAIL
	free(parts);
	free(raw);
	free(px);
	free(f);
	return rc;
}

void img_unpremultiply(const uint8_t *src, uint8_t *dst, uint32_t npixels)
{
	for (uint32_t i = 0; i < npixels * 4; i += 4) {
		const unsigned a = src[i + 3];
		if (a == 255) {
			dst[i] = src[i];
			dst[i + 1] = src[i + 1];
			dst[i + 2] = src[i + 2];
			dst[i + 3] = 255;
			continue;
		}
		if (a == 0) {   /* no color survives premultiplication by 0 */
			dst[i] = dst[i + 1] = dst[i + 2] = dst[i + 3] = 0;
			continue;
		}
		const unsigned half = a >> 1;
		for (int c = 0; c < 3; c++) {
			const unsigned v = (src[i + c] * 255u + half) / a;
			dst[i + c] = v > 255 ? 255 : (uint8_t)v;
		}
		dst[i + 3] = (uint8_t)a;
	}
}

/* ---- decodeImage ---------------------------------------------------------- */

int img_decode_image(const uint8_t *b, uint32_t n, img_image *out, char *err, size_t errn)
{
	if (img_is_png(b, n))
		return img_decode_png(b, n, out, err, errn);
	if (img_is_jpeg(b, n))
		return img_decode_jpeg(b, n, out, err, errn);
	memset(out, 0, sizeof(*out));
	if (err && errn)
		snprintf(err, errn, "decodeImage: not a PNG or JPEG");
	return -1;
}

void img_free(img_image *img)
{
	if (!img)
		return;
	free(img->data);
	img->data = NULL;
}

uint8_t *img_decode(const uint8_t *data, uint32_t n, int *w, int *h, int *premultiplied)
{
	img_image img;
	if (img_decode_image(data, n, &img, NULL, 0) < 0)
		return NULL;
	if (w)
		*w = img.width;
	if (h)
		*h = img.height;
	if (premultiplied)
		*premultiplied = img.premultiplied;
	return img.data;
}

/* ---- encoder ----------------------------------- */

static uint8_t *put_chunk(uint8_t *o, const char *type, const uint8_t *data, uint32_t len)
{
	o[0] = (uint8_t)(len >> 24);
	o[1] = (uint8_t)(len >> 16);
	o[2] = (uint8_t)(len >> 8);
	o[3] = (uint8_t)len;
	memcpy(o + 4, type, 4);
	if (len)
		memmove(o + 8, data, len);
	const uint32_t crc = (uint32_t)crc32(0, o + 4, len + 4);
	o[8 + len] = (uint8_t)(crc >> 24);
	o[9 + len] = (uint8_t)(crc >> 16);
	o[10 + len] = (uint8_t)(crc >> 8);
	o[11 + len] = (uint8_t)crc;
	return o + 12 + len;
}

/* 8-bit RGBA, or RGB when opaque, with libpng's per-row filter choice
 * (minimum sum of absolute differences), deflate level 6. */
uint8_t *img_encode_png(int w, int h, const uint8_t *rgba, int alpha, uint32_t *size)
{
	if (size)
		*size = 0;
	if (w <= 0 || h <= 0)
		return NULL;
	const uint32_t bpp = alpha ? 4 : 3, rb = (uint32_t)w * bpp;
	const uLong rawlen = (uLong)h * (rb + 1);
	uint8_t *raw = malloc(rawlen), *rows = malloc((size_t)rb * 4), *z = NULL, *file = NULL;
	if (!raw || !rows)
		goto out;
	uint8_t *cur = rows, *prev = rows + rb, *cand = rows + 2 * rb, *best = rows + 3 * rb;
	for (int y = 0; y < h; y++) {
		const uint8_t *s = rgba + (size_t)y * w * 4;
		for (uint32_t x = 0, o = 0; x < (uint32_t)w; x++, s += 4) {
			cur[o++] = s[0];
			cur[o++] = s[1];
			cur[o++] = s[2];
			if (alpha)
				cur[o++] = s[3];
		}
		int best_type = 0;
		uint64_t best_sum = UINT64_MAX;
		for (int type = 0; type < 5; type++) {
			uint64_t sum = 0;
			for (uint32_t i = 0; i < rb; i++) {
				const int a = i >= bpp ? cur[i - bpp] : 0, b = y ? prev[i] : 0, c = i >= bpp && y ? prev[i - bpp] : 0;
				int p;
				switch (type) {
				case 0: p = 0; break;
				case 1: p = a; break;
				case 2: p = b; break;
				case 3: p = (a + b) >> 1; break;
				default: {
					const int pp = a + b - c, pa = abs(pp - a), pb = abs(pp - b), pc = abs(pp - c);
					p = pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
				}
				}
				const uint8_t v = (uint8_t)(cur[i] - p);
				cand[i] = v;
				sum += v < 128 ? v : 256 - v;
			}
			if (sum < best_sum) {
				best_sum = sum;
				best_type = type;
				memcpy(best, cand, rb);
			}
		}
		raw[(size_t)y * (rb + 1)] = (uint8_t)best_type;
		memcpy(raw + (size_t)y * (rb + 1) + 1, best, rb);
		memcpy(prev, cur, rb);
	}
	uLongf zlen = compressBound(rawlen);
	z = malloc(zlen);
	if (!z || compress2(z, &zlen, raw, rawlen, 6) != Z_OK)
		goto out;
	const uint32_t total = 8 + 25 + 12 + (uint32_t)zlen + 12;
	file = malloc(total);
	if (!file)
		goto out;
	static const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
	uint8_t ihdr[13] = { (uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w,
	                     (uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h,
	                     8, alpha ? 6 : 2, 0, 0, 0 };
	memcpy(file, sig, 8);
	uint8_t *o = put_chunk(file + 8, "IHDR", ihdr, 13);
	o = put_chunk(o, "IDAT", z, (uint32_t)zlen);
	put_chunk(o, "IEND", NULL, 0);
	if (size)
		*size = total;
out:
	free(raw);
	free(rows);
	free(z);
	return file;
}
