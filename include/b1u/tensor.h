/*
 * B1U tensors: exact numeric containers for everything the engine computes or is
 * parameterised by — fabric planes, frames, atom programs, palettes, light and grading
 * parameters.
 *
 * A tensor is a named, typed, shaped array (rank <= 4) with optional per-tensor metadata.
 * Element types: F32 (IEEE-754 binary32), F16 (binary16, round-to-nearest-even with
 * subnormals, inf and NaN), U8 (affine-quantised: value = qzero + q * qscale), I32.
 *
 * A pack (.b1w) is an ordered set of tensors plus pack metadata, serialised little-endian
 * and sealed with a SHA-256 of every preceding byte; a single flipped bit is rejected.
 * The parameters of B1U's own engine are authored and procedurally derived, not trained, and a
 * pack says where its numbers came from. Two packs hold trained weights: the enlarger's
 * (b1u/enlarge.h) and those of the network that finds the motion between two pictures (b1u/flow.h).
 */
#ifndef B1U_TENSOR_H
#define B1U_TENSOR_H

#include "b1u/core.h"
#ifdef __cplusplus
extern "C" {
#endif

enum { B1U_DT_F32 = 0, B1U_DT_F16 = 1, B1U_DT_U8 = 2, B1U_DT_I32 = 3, B1U_DT_COUNT };
#define B1U_TENSOR_MAXRANK 4

typedef struct {
    char name[64];
    int dtype;
    int rank;
    uint32_t shape[B1U_TENSOR_MAXRANK];
    float qscale, qzero; /* U8 only: value = qzero + q * qscale */
    void *data;          /* native element array */
    char meta[256];      /* free-form "key=value" lines */
} b1u_tensor;

size_t      b1u_dtype_size(int dtype);
const char *b1u_dtype_name(int dtype);
int         b1u_dtype_parse(const char *name); /* -1 if unknown */

/* allocate a zeroed tensor; returns 0 on success */
int    b1u_tensor_init(b1u_tensor *t, const char *name, int dtype, int rank, const uint32_t *shape);
void   b1u_tensor_free(b1u_tensor *t);
size_t b1u_tensor_numel(const b1u_tensor *t);
size_t b1u_tensor_nbytes(const b1u_tensor *t);
float  b1u_tensor_get(const b1u_tensor *t, size_t i);        /* dequantised value */
void   b1u_tensor_set(b1u_tensor *t, size_t i, float v);     /* quantising store */
void   b1u_tensor_shape_str(const b1u_tensor *t, char *out, size_t n);
/* convert to another dtype into dst (allocated). U8 picks an affine scale covering the
 * finite range of src. Returns 0 on success. */
int    b1u_tensor_convert(const b1u_tensor *src, b1u_tensor *dst, int dtype);
void   b1u_tensor_digest(const b1u_tensor *t, uint8_t out[32]); /* SHA-256 of the LE payload */

/* IEEE-754 binary16 <-> binary32, bit-exact; round-to-nearest-even */
uint16_t b1u_f32_to_f16(float f);
float    b1u_f16_to_f32(uint16_t h);
uint32_t b1u_f32_bits(float f);
float    b1u_bits_f32(uint32_t u);
/* number of representable binary32 values between a and b (0 for a == b, +0 == -0) */
int64_t  b1u_ulp_distance(float a, float b);

typedef struct {
    size_t n, nan, inf, zero;
    double min, max, mean, std;
    uint64_t hist[32]; /* finite values over [min, max] */
} b1u_tstats;
void b1u_tensor_stats(const b1u_tensor *t, b1u_tstats *st);

typedef struct {
    size_t n, ndiff;   /* elements compared, elements not bit-identical (as F32) */
    double max_abs, rms;
    int64_t max_ulp;
    size_t worst;      /* index of max_abs */
} b1u_tdiff;
/* compare two tensors of equal element count (any dtypes, compared dequantised) */
int b1u_tensor_diff(const b1u_tensor *a, const b1u_tensor *b, b1u_tdiff *d);

/* ---------- packs (.b1w) ---------- */
typedef struct {
    b1u_tensor *t;
    int n, cap;
    char meta[2048];
} b1u_tpack;

void        b1u_tpack_init(b1u_tpack *p);
void        b1u_tpack_free(b1u_tpack *p);
b1u_tensor *b1u_tpack_add(b1u_tpack *p, const char *name, int dtype, int rank, const uint32_t *shape);
b1u_tensor *b1u_tpack_add_f32(b1u_tpack *p, const char *name, const float *v, int n); /* rank-1 */
const b1u_tensor *b1u_tpack_find(const b1u_tpack *p, const char *name);
void        b1u_tpack_meta(b1u_tpack *p, const char *key, const char *value);
const char *b1u_meta_get(const char *meta, const char *key, char *out, size_t n); /* NULL if absent */
int         b1u_tpack_write(const b1u_tpack *p, b1u_buf *o);
int         b1u_tpack_read(b1u_tpack *p, const uint8_t *data, size_t n, char *err, size_t errn);
int         b1u_tpack_save(const b1u_tpack *p, const char *path);
int         b1u_tpack_load(b1u_tpack *p, const char *path, char *err, size_t errn);

#ifdef __cplusplus
}
#endif

#endif
