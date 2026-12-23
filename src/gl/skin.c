/*
 * GL_OES_matrix_palette vertex blending on the CPU (see gl/skin.h).
 * Fast path: float positions, float weights, and unsigned byte indices;
 * other formats go through the generic fetch.
 */
#include <math.h>
#include <string.h>

#include "gl/skin.h"

/* GL type enums */
#define T_BYTE 0x1400
#define T_UBYTE 0x1401
#define T_SHORT 0x1402
#define T_USHORT 0x1403
#define T_FLOAT 0x1406
#define T_FIXED 0x140C

#define MAX_UNITS 4

/* guest arrays may be unaligned */
static inline float ld_f32(const uint8_t *p) { float v; memcpy(&v, p, 4); return v; }
static inline int32_t ld_s32(const uint8_t *p) { int32_t v; memcpy(&v, p, 4); return v; }
static inline int16_t ld_s16(const uint8_t *p) { int16_t v; memcpy(&v, p, 2); return v; }
static inline uint16_t ld_u16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }

/* n components of element e into v; signed integers are normalized
 * ((2c + 1) / (2^b - 1), ES 1.1 table 2.7) when `norm` is set */
static void fetch(const skin_array *a, const uint8_t *e, float *v, int n, int norm)
{
	if (n > a->size)
		n = a->size;
	for (int c = 0; c < n; c++) {
		switch (a->type) {
		case T_FLOAT: v[c] = ld_f32(e + 4 * c); break;
		case T_FIXED: v[c] = (float)ld_s32(e + 4 * c) * (1.0f / 65536.0f); break;
		case T_SHORT: {
			int s = ld_s16(e + 2 * c);
			v[c] = norm ? (float)(2 * s + 1) * (1.0f / 65535.0f) : (float)s;
			break;
		}
		case T_BYTE: {
			int s = (int8_t)e[c];
			v[c] = norm ? (float)(2 * s + 1) * (1.0f / 255.0f) : (float)s;
			break;
		}
		default: v[c] = 0.0f; break;
		}
	}
}

static void fetch_indices(const skin_array *a, const uint8_t *e, int *mi, int n, int npal)
{
	if (n > a->size)
		n = a->size;
	for (int c = 0; c < n; c++) {
		int j = a->type == T_USHORT ? ld_u16(e + 2 * c) : e[c];
		mi[c] = j < npal ? j : npal - 1;
	}
}

void skin_normal_matrix(const float m[16], float n[9])
{
	/* A[r][c] = m[c * 4 + r]; inverse transpose = cofactors / determinant */
	float a00 = m[0], a01 = m[4], a02 = m[8];
	float a10 = m[1], a11 = m[5], a12 = m[9];
	float a20 = m[2], a21 = m[6], a22 = m[10];
	float c00 = a11 * a22 - a12 * a21, c01 = a12 * a20 - a10 * a22, c02 = a10 * a21 - a11 * a20;
	float c10 = a02 * a21 - a01 * a22, c11 = a00 * a22 - a02 * a20, c12 = a01 * a20 - a00 * a21;
	float c20 = a01 * a12 - a02 * a11, c21 = a02 * a10 - a00 * a12, c22 = a00 * a11 - a01 * a10;
	float det = a00 * c00 + a01 * c01 + a02 * c02;
	float s = fabsf(det) > 1e-30f ? 1.0f / det : 1.0f;   /* singular: keep the direction */
	n[0] = c00 * s; n[1] = c01 * s; n[2] = c02 * s;
	n[3] = c10 * s; n[4] = c11 * s; n[5] = c12 * s;
	n[6] = c20 * s; n[7] = c21 * s; n[8] = c22 * s;
}

/* One vertex: p (x y z w) and n (or NULL) blended by w[] over pal[mi[]]. */
static inline void blend(const float p[4], const float *n, const float *w, const int *mi, int units,
                         const float (*pal)[16], const float (*paln)[9], float *op, float *on)
{
	float x = 0.0f, y = 0.0f, z = 0.0f, h = 0.0f, a = 0.0f, b = 0.0f, c = 0.0f;
	for (int k = 0; k < units; k++) {
		float wk = w[k];
		if (wk == 0.0f)
			continue;
		const float *m = pal[mi[k]];
		x += wk * (m[0] * p[0] + m[4] * p[1] + m[8] * p[2] + m[12] * p[3]);
		y += wk * (m[1] * p[0] + m[5] * p[1] + m[9] * p[2] + m[13] * p[3]);
		z += wk * (m[2] * p[0] + m[6] * p[1] + m[10] * p[2] + m[14] * p[3]);
		h += wk * (m[3] * p[0] + m[7] * p[1] + m[11] * p[2] + m[15] * p[3]);
		if (n) {
			const float *q = paln[mi[k]];
			a += wk * (q[0] * n[0] + q[1] * n[1] + q[2] * n[2]);
			b += wk * (q[3] * n[0] + q[4] * n[1] + q[5] * n[2]);
			c += wk * (q[6] * n[0] + q[7] * n[1] + q[8] * n[2]);
		}
	}
	op[0] = x;
	op[1] = y;
	op[2] = z;
	op[3] = h;
	if (n) {
		on[0] = a;
		on[1] = b;
		on[2] = c;
	}
}

/* The game's arrays: float xyz positions, float weights, byte indices, and
 * short, float or no normals. */
static void skin_fast(const skin_array *pos, const skin_array *nrm, const skin_array *wgt, const skin_array *idx,
                      int units, const float (*pal)[16], const float (*paln)[9], int npal, int first, int count,
                      float *out_pos, float *out_nrm)
{
	int nw = wgt->size < units ? wgt->size : units, ni = idx->size < units ? idx->size : units;
	int nshort = nrm && nrm->type == T_SHORT;
	float w[MAX_UNITS] = { 0 };
	int mi[MAX_UNITS] = { 0 };
	const uint8_t *pp = pos->p + (size_t)first * pos->stride, *wp = wgt->p + (size_t)first * wgt->stride;
	const uint8_t *ip = idx->p + (size_t)first * idx->stride, *np = nrm ? nrm->p + (size_t)first * nrm->stride : NULL;
	for (int i = 0; i < count; i++) {
		float p[4] = { ld_f32(pp), ld_f32(pp + 4), ld_f32(pp + 8), 1.0f };
		float n[3];
		if (np) {
			if (nshort) {
				n[0] = (float)(2 * ld_s16(np) + 1) * (1.0f / 65535.0f);
				n[1] = (float)(2 * ld_s16(np + 2) + 1) * (1.0f / 65535.0f);
				n[2] = (float)(2 * ld_s16(np + 4) + 1) * (1.0f / 65535.0f);
			} else {
				n[0] = ld_f32(np);
				n[1] = ld_f32(np + 4);
				n[2] = ld_f32(np + 8);
			}
			np += nrm->stride;
		}
		for (int k = 0; k < nw; k++)
			w[k] = ld_f32(wp + 4 * k);
		for (int k = 0; k < ni; k++)
			mi[k] = ip[k] < npal ? ip[k] : npal - 1;
		blend(p, np ? n : NULL, w, mi, units, pal, paln, out_pos + 4 * i, out_nrm ? out_nrm + 3 * i : NULL);
		pp += pos->stride;
		wp += wgt->stride;
		ip += idx->stride;
	}
}

void skin_vertices(const skin_array *pos, const skin_array *nrm, const skin_array *wgt, const skin_array *idx,
                   int units, const float (*pal)[16], const float (*paln)[9], int npal, int first, int count,
                   float *out_pos, float *out_nrm)
{
	if (npal < 1 || count <= 0)
		return;
	if (units < 1)
		units = 1;
	if (units > MAX_UNITS)
		units = MAX_UNITS;
	if (!wgt)
		units = 1;                   /* weight 1 on the first unit */
	if (!nrm)
		out_nrm = NULL;
	if (wgt && idx && pos->type == T_FLOAT && pos->size == 3 && wgt->type == T_FLOAT && idx->type == T_UBYTE
	    && (!nrm || ((nrm->type == T_SHORT || nrm->type == T_FLOAT) && nrm->size == 3))) {
		skin_fast(pos, nrm, wgt, idx, units, pal, paln, npal, first, count, out_pos, out_nrm);
		return;
	}
	float w[MAX_UNITS] = { 1.0f, 0.0f, 0.0f, 0.0f };
	int mi[MAX_UNITS] = { 0 };
	for (int i = 0; i < count; i++) {
		size_t v = (size_t)(first + i);
		float p[4] = { 0.0f, 0.0f, 0.0f, 1.0f }, n[3] = { 0.0f, 0.0f, 1.0f };
		fetch(pos, pos->p + v * pos->stride, p, 4, 0);
		if (nrm)
			fetch(nrm, nrm->p + v * nrm->stride, n, 3, 1);
		if (wgt) {
			memset(w, 0, sizeof(w));
			fetch(wgt, wgt->p + v * wgt->stride, w, units, 0);
		}
		if (idx)
			fetch_indices(idx, idx->p + v * idx->stride, mi, units, npal);
		blend(p, nrm ? n : NULL, w, mi, units, pal, paln, out_pos + 4 * i, out_nrm ? out_nrm + 3 * i : NULL);
	}
}
