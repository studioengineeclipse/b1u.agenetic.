/*
 * B1U core: deterministic primitives shared by every engine layer.
 *
 * Everything in B1U is reproducible from (input, seed). The RNG, hashing and
 * digest routines here are the only sources of "randomness" in the engine.
 */
#ifndef B1U_CORE_H
#define B1U_CORE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <math.h>
#ifdef __cplusplus
extern "C" {
#endif

#define B1U_VERSION_MAJOR 1
#define B1U_VERSION_MINOR 0
#define B1U_VERSION_PATCH 0
#define B1U_VERSION_STRING "1.0.0"

#ifndef B1U_PI
#define B1U_PI 3.14159265358979323846f
#endif

/* ---------- deterministic RNG (xoshiro256**, seeded by splitmix64) ---------- */
typedef struct { uint64_t s[4]; } b1u_rng;

uint64_t b1u_splitmix64(uint64_t *state);
uint64_t b1u_mix64(uint64_t x);
void     b1u_rng_seed(b1u_rng *r, uint64_t seed);
uint64_t b1u_rng_next(b1u_rng *r);
double   b1u_rng_unit(b1u_rng *r);                 /* [0,1) */
float    b1u_rng_range(b1u_rng *r, float lo, float hi);
int      b1u_rng_int(b1u_rng *r, int lo, int hi);  /* inclusive */
float    b1u_rng_gauss(b1u_rng *r);

uint64_t b1u_hash_str(const char *s);
uint64_t b1u_hash_bytes(const void *p, size_t n, uint64_t seed);
uint32_t b1u_hash_u32(uint32_t x);

/* ---------- digests ---------- */
typedef struct {
    uint32_t h[8];
    uint64_t len;
    uint8_t  buf[64];
    size_t   blen;
} b1u_sha256;

void b1u_sha256_init(b1u_sha256 *c);
void b1u_sha256_update(b1u_sha256 *c, const void *data, size_t n);
void b1u_sha256_final(b1u_sha256 *c, uint8_t out[32]);
void b1u_sha256_oneshot(const void *data, size_t n, uint8_t out[32]);
void b1u_hex(const uint8_t *bytes, size_t n, char *out); /* out: 2n+1 */

uint32_t b1u_crc32(uint32_t crc, const void *data, size_t n);
uint32_t b1u_adler32(uint32_t adler, const void *data, size_t n);

/* ---------- growable byte buffer ---------- */
typedef struct {
    uint8_t *data;
    size_t   len, cap;
} b1u_buf;

void b1u_buf_init(b1u_buf *b);
void b1u_buf_free(b1u_buf *b);
void b1u_buf_reserve(b1u_buf *b, size_t extra);
void b1u_buf_put(b1u_buf *b, const void *p, size_t n);
void b1u_buf_u8(b1u_buf *b, uint8_t v);
void b1u_buf_u16le(b1u_buf *b, uint16_t v);
void b1u_buf_u32le(b1u_buf *b, uint32_t v);
void b1u_buf_u64le(b1u_buf *b, uint64_t v);
void b1u_buf_u16be(b1u_buf *b, uint16_t v);
void b1u_buf_u32be(b1u_buf *b, uint32_t v);
void b1u_buf_f32le(b1u_buf *b, float v);
void b1u_buf_str(b1u_buf *b, const char *s);
void b1u_buf_printf(b1u_buf *b, const char *fmt, ...);
void b1u_buf_patch_u32le(b1u_buf *b, size_t at, uint32_t v);

/* ---------- files / time / system ---------- */
int      b1u_write_file(const char *path, const void *data, size_t n);
uint8_t *b1u_read_file(const char *path, size_t *len);
double   b1u_now_ms(void);
int      b1u_cpu_count(void);
char    *b1u_strdup(const char *s);
void    *b1u_xmalloc(size_t n);
void    *b1u_xcalloc(size_t n, size_t sz);
void    *b1u_xrealloc(void *p, size_t n);

/* ---------- scalar math ---------- */
static inline float b1u_clampf(float x, float a, float b) { return x < a ? a : (x > b ? b : x); }
static inline float b1u_mixf(float a, float b, float t) { return a + (b - a) * t; }
static inline float b1u_saturate(float x) { return b1u_clampf(x, 0.0f, 1.0f); }
static inline float b1u_smoothstep(float e0, float e1, float x) {
    float t = b1u_saturate((x - e0) / (e1 - e0));
    return t * t * (3.0f - 2.0f * t);
}
static inline float b1u_fract(float x) { return x - floorf(x); }

#ifdef __cplusplus
}
#endif

#endif
