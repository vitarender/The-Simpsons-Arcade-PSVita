/*
 * GL_OES_matrix_palette on the CPU (gl/skin.c): vertex blending of positions
 * and normals for skinned meshes. gl/gles.c keeps the palette and matrix index
 * / weight arrays, resolves them to memory, calls skin_vertices() at draw time,
 * and draws the blended eye-space vertices with an identity modelview.
 */
#ifndef SKIN_H
#define SKIN_H

#include <stdint.h>

/* One vertex attribute array resolved to memory: element i starts at
 * p + i * stride (stride already resolved: never 0). type is the GL enum. */
typedef struct {
	const uint8_t *p;
	int size;
	int stride;
	uint32_t type;
} skin_array;

/* The 3x3 matrix that transforms normals for palette matrix m (column-major
 * 4x4): the inverse transpose of its upper-left 3x3, row-major in n. */
void skin_normal_matrix(const float m[16], float n[9]);

/*
 * Blends vertices first .. first + count - 1 (OES_matrix_palette 2.10.1):
 *   eye position = sum over the units of w[k] * P[i[k]] * position
 *   eye normal   = sum over the units of w[k] * N[i[k]] * normal
 * with P the palette (column-major 4x4), N its normal matrices
 * (skin_normal_matrix) and `units` vertex units (1..4). out_pos gets 4 floats
 * per vertex (x y z w), out_nrm 3 (unused when nrm is NULL). wgt NULL: one
 * unit of weight 1; idx NULL: palette matrix 0. Indices past npal - 1 are
 * clamped. Supported types: positions BYTE/SHORT/FIXED/FLOAT, normals
 * BYTE/SHORT/FIXED/FLOAT (signed integers normalized as ES 1.1 table 2.7),
 * weights FIXED/FLOAT, matrix indices UNSIGNED_BYTE/UNSIGNED_SHORT.
 */
void skin_vertices(const skin_array *pos, const skin_array *nrm, const skin_array *wgt, const skin_array *idx,
                   int units, const float (*pal)[16], const float (*paln)[9], int npal, int first, int count,
                   float *out_pos, float *out_nrm);

#endif
