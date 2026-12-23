/*
 * Image decoding and encoding interface (PNG and JPEG).
 */
#ifndef IMG_H
#define IMG_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
	int width, height;
	uint8_t *data;       /* RGBA8, width * height * 4 bytes, malloc'ed */
	int has_alpha;       /* a color type with alpha, or a tRNS chunk (PNG); 0 for JPEG */
	int premultiplied;   /* data holds premultiplied alpha (CgBI with alpha) */
} img_image;

int img_is_png(const uint8_t *b, uint32_t n);
int img_is_jpeg(const uint8_t *b, uint32_t n);

/* 0 on success; -1 with a message starting "PNG: ", "JPEG: " or
 * "decodeImage: " in err (errn bytes, may be 0) on failure. */
int img_decode_png(const uint8_t *b, uint32_t n, img_image *out, char *err, size_t errn);
int img_decode_jpeg(const uint8_t *b, uint32_t n, img_image *out, char *err, size_t errn);
/* Sniffs the signature (PNG or JPEG), whatever the file name says. */
int img_decode_image(const uint8_t *b, uint32_t n, img_image *out, char *err, size_t errn);
void img_free(img_image *img);

/* Convenience for textures: RGBA8 pixels (malloc'ed) or NULL; *premultiplied
 * is 1 when they are premultiplied (CgBI), 0 when straight. */
uint8_t *img_decode(const uint8_t *data, uint32_t n, int *w, int *h, int *premultiplied);

/* Nearest-integer inverse of premultiplication,
 * so premultiplying the result again with round(c * a / 255) gives back the
 * input exactly. src and dst may be the same buffer. */
void img_unpremultiply(const uint8_t *src, uint8_t *dst, uint32_t npixels);

/* PNG file of straight RGBA pixels (UIImagePNGRepresentation): 8-bit RGBA, or
 * RGB when `alpha` is 0, with libpng's per-row filter choice; malloc'ed, its
 * size in *size; NULL when out of memory. */
uint8_t *img_encode_png(int w, int h, const uint8_t *rgba, int alpha, uint32_t *size);

#endif
