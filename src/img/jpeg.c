/*
 * JPEG decoding for UIImage via stb_image.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "img.h"

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_MAX_DIMENSIONS (1 << 16)
#if defined(__ARM_NEON) && !defined(STBI_NEON)
#define STBI_NEON
#endif
/* for the whole file: the static stb_image declares functions STBI_ONLY_JPEG
 * leaves undefined, which GCC reports at the end of the translation unit */
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wsign-compare"
#include "stb_image.h"
#pragma GCC diagnostic pop

#define MAX_PIXELS (1u << 26)   /* as the PNG decoder: larger is a corrupt header, not a texture */

int img_is_jpeg(const uint8_t *b, uint32_t n)
{
	return b && n >= 3 && b[0] == 0xff && b[1] == 0xd8 && b[2] == 0xff;
}

int img_decode_jpeg(const uint8_t *b, uint32_t n, img_image *out, char *err, size_t errn)
{
	memset(out, 0, sizeof(*out));
	if (!img_is_jpeg(b, n)) {
		if (err && errn)
			snprintf(err, errn, "JPEG: bad signature");
		return -1;
	}
	if (n > 0x7fffffffu) {
		if (err && errn)
			snprintf(err, errn, "JPEG: file too large");
		return -1;
	}
	int w = 0, h = 0, comp = 0;
	/* the header first, so a corrupt size is refused before stb allocates */
	if (!stbi_info_from_memory(b, (int)n, &w, &h, &comp)) {
		if (err && errn)
			snprintf(err, errn, "JPEG: %s", stbi_failure_reason() ? stbi_failure_reason() : "corrupt file");
		return -1;
	}
	if (w <= 0 || h <= 0 || (uint64_t)w * (uint64_t)h > MAX_PIXELS) {
		if (err && errn)
			snprintf(err, errn, "JPEG: image too large (%dx%d)", w, h);
		return -1;
	}
	uint8_t *px = stbi_load_from_memory(b, (int)n, &w, &h, &comp, 4);
	if (!px) {
		if (err && errn)
			snprintf(err, errn, "JPEG: %s", stbi_failure_reason() ? stbi_failure_reason() : "corrupt file");
		return -1;
	}
	/* stb allocates with malloc (STBI_MALLOC is not overridden): img_free's free() matches */
	out->width = w;
	out->height = h;
	out->data = px;
	out->has_alpha = 0;
	out->premultiplied = 0;
	return 0;
}
