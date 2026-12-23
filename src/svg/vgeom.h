/*
 * Shared by the native tracer and the in-betweener (src/svg/ntrace.c, src/svg/ink.c, src/svg/inbetween.c):
 * SVG text out and cubic Bezier fitting. Internal to the library; the exported names carry the
 * b1u_vg_ prefix through the macros below, so the code reads with short names.
 *
 * Deterministic: only + - * / and sqrt.
 */
#ifndef B1U_VGEOM_H
#define B1U_VGEOM_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>

#define sb_grow b1u_vg_sb_grow
#define sb_put b1u_vg_sb_put
#define sb_printf b1u_vg_sb_printf
#define sb_str b1u_vg_sb_str
#define sb_num b1u_vg_sb_num
#define put_hex b1u_vg_put_hex
#define pv_push b1u_vg_pv_push
#define bv_push b1u_vg_bv_push
#define bez_at b1u_vg_bez_at
#define fit_points b1u_vg_fit_points
#define soft_off b1u_vg_soft_off

/* ---- text out */

typedef struct {
    char *p;
    size_t n, cap;
} sbuf;

void sb_grow(sbuf *b, size_t extra);
void sb_put(sbuf *b, const char *s, size_t n);
void sb_printf(sbuf *b, const char *fmt, ...);
void sb_str(sbuf *b, const char *s);
/* a coordinate to two decimals, trailing zeros dropped: exact integer rounding, no locale */
void sb_num(sbuf *b, double v);
/* a colour (0..255 per channel) as #rrggbb, each channel rounded and clamped */
void put_hex(sbuf *b, const double *c);

/* a drawing of the tracer's (SVG text, n bytes and a 0) with its soft shading taken out (src/svg/soft.c): the flat areas are
 * shown instead. NULL when it has none; else the caller frees it. */
char *soft_off(const char *text, size_t n, size_t *len);

/* ---- points and curves */

typedef struct {
    double x, y;
} pt;

typedef struct {
    pt *p;
    int n, cap;
} ptv;

typedef struct {
    pt p[4];
    int line;
} bez;

typedef struct {
    bez *b;
    int n, cap;
} bezv;

static inline pt P(double x, double y) {
    pt r;
    r.x = x, r.y = y;
    return r;
}
static inline pt padd(pt a, pt b) { return P(a.x + b.x, a.y + b.y); }
static inline pt psub(pt a, pt b) { return P(a.x - b.x, a.y - b.y); }
static inline pt pmul(pt a, double s) { return P(a.x * s, a.y * s); }
static inline double pdot(pt a, pt b) { return a.x * b.x + a.y * b.y; }
static inline double plen(pt a) { return sqrt(a.x * a.x + a.y * a.y); }
static inline pt pnorm(pt a) {
    double l = plen(a);
    return l > 1e-12 ? pmul(a, 1 / l) : P(0, 0);
}

void pv_push(ptv *v, double x, double y);
void bv_push(bezv *v, const pt *p, int line);
pt bez_at(const pt *b, double t);

/* Beziers through a closed or open run of points. Pinned points (pin != 0) stay put and end
 * the spans; the free ones get corners where the run turns more than about 63 degrees at a
 * three-step scale, binomial smoothing between pins, and Schneider fits within tol pixels.
 * Nearly straight curves become lines. An open run pins its two ends. */
void fit_points(const pt *q, uint8_t *pin, int nq, int closed, int passes, double tol, bezv *out);

#endif
