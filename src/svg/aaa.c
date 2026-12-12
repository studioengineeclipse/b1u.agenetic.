/* B1U SVG renderer: anti-aliased filling as Chromium's Skia computes it.
 *
 * Chromium fills every path with Skia's analytic anti-aliasing (SkScan_AAAPath). Edges are
 * fixed point: x to 1/256 of a pixel, y snapped to a quarter; curves are stepped by forward
 * differences into short lines whose ends are snapped the same way; each strip between two
 * snapped y values is cut into trapezoids whose area over each pixel gives an 8-bit coverage.
 * A convex path takes a faster walk that rounds x to 1/16 of a pixel. Plain rectangles skip
 * all that (SkScan::AntiFillRect and AntiFrameRect, 24.8 fixed point).
 *
 * This file follows Skia's code closely, names included, so the two can be compared line by
 * line: SkAnalyticEdge.cpp, SkEdgeBuilder.cpp, SkScan_AAAPath.cpp, SkEdgeClipper.cpp,
 * SkLineClipper.cpp, parts of SkGeometry.cpp, SkCubics.cpp, SkQuads.cpp and SkBezierCurves.cpp,
 * SkPathPriv.cpp (convexity, rectangles) and SkScan_Antihair.cpp, as Chromium 158 builds them.
 * A path that leaves the device is cut to it the way Skia cuts it: curves are chopped where
 * they cross the device's top, bottom, left and right, and what lies left (and, for a path
 * that is not convex, right) of the device becomes vertical lines on its edge. */

#include "aaa.h"

#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>

/* ------------------------------------------------------------------ the path */

static int grow_buf(void **p, int *cap, int need, size_t sz) {
    if (need <= *cap) return 0;
    int n = *cap ? *cap : 16;
    while (n < need) {
        if (n > INT_MAX / 2) return -1;
        n *= 2;
    }
    void *q = realloc(*p, (size_t)n * sz);
    if (!q) return -1;
    *p = q;
    *cap = n;
    return 0;
}

void aaa_path_reset(aaa_path *p) {
    p->nv = p->np = p->nw = 0;
    p->last_move = 0;
    p->need_move = 0;
    p->err = 0;
}

void aaa_path_free(aaa_path *p) {
    free(p->vb);
    free(p->pt);
    free(p->wt);
    memset(p, 0, sizeof *p);
}

static void put_verb(aaa_path *p, int v) {
    if (grow_buf((void **)&p->vb, &p->capv, p->nv + 1, 1)) {
        p->err = 1;
        return;
    }
    p->vb[p->nv++] = (uint8_t)v;
}

static void put_pt(aaa_path *p, float x, float y) {
    if (grow_buf((void **)&p->pt, &p->capp, p->np + 1, 2 * sizeof(float))) {
        p->err = 1;
        return;
    }
    p->pt[2 * p->np] = x;
    p->pt[2 * p->np + 1] = y;
    p->np++;
}

void aaa_move(aaa_path *p, float x, float y) {
    p->last_move = p->np;
    put_pt(p, x, y);
    put_verb(p, AAA_MOVE);
    p->need_move = 0;
}

/* SkPathBuilder::ensureMove: a segment after a close starts at the contour's first point */
static void ensure_move(aaa_path *p) {
    if (p->need_move || !p->nv) {
        float x = p->np ? p->pt[2 * p->last_move] : 0, y = p->np ? p->pt[2 * p->last_move + 1] : 0;
        aaa_move(p, x, y);
    }
}

void aaa_line(aaa_path *p, float x, float y) {
    ensure_move(p);
    put_pt(p, x, y);
    put_verb(p, AAA_LINE);
}

void aaa_quad(aaa_path *p, float x1, float y1, float x2, float y2) {
    ensure_move(p);
    put_pt(p, x1, y1);
    put_pt(p, x2, y2);
    put_verb(p, AAA_QUAD);
}

void aaa_conic(aaa_path *p, float x1, float y1, float x2, float y2, float w) {
    ensure_move(p);
    put_pt(p, x1, y1);
    put_pt(p, x2, y2);
    put_verb(p, AAA_CONIC);
    if (grow_buf((void **)&p->wt, &p->capw, p->nw + 1, sizeof(float))) {
        p->err = 1;
        return;
    }
    p->wt[p->nw++] = w;
}

void aaa_cubic(aaa_path *p, float x1, float y1, float x2, float y2, float x3, float y3) {
    ensure_move(p);
    put_pt(p, x1, y1);
    put_pt(p, x2, y2);
    put_pt(p, x3, y3);
    put_verb(p, AAA_CUBIC);
}

void aaa_close(aaa_path *p) {
    if (p->nv && p->vb[p->nv - 1] != AAA_CLOSE) put_verb(p, AAA_CLOSE);
    p->need_move = 1;
}

static int verb_pts(int v) { return v == AAA_LINE ? 1 : v == AAA_QUAD || v == AAA_CONIC ? 2 : v == AAA_CUBIC ? 3 : v == AAA_MOVE ? 1 : 0; }

/* ------------------------------------------------------------------ fixed point */

typedef int32_t SkFixed; /* 16.16 */
typedef int32_t SkFDot6; /* 26.6 */
typedef uint8_t SkAlpha;

#define SK_Fixed1 65536
#define SK_FixedHalf 32768
#define SK_MaxS32 INT32_MAX
#define SK_MinS32 (-INT32_MAX)

static inline int32_t pin_s32(int64_t v) { return v > INT32_MAX ? INT32_MAX : v < INT32_MIN ? INT32_MIN : (int32_t)v; }
static inline int32_t sat_add(int32_t a, int32_t b) { return pin_s32((int64_t)a + b); }
static inline int32_t sat_sub(int32_t a, int32_t b) { return pin_s32((int64_t)a - b); }
static inline int32_t shl(int32_t v, int s) { return (int32_t)((uint32_t)v << s); }
static inline int32_t abs32(int32_t v) { return v < 0 ? (int32_t)(0u - (uint32_t)v) : v; }
static inline SkFixed fixed_mul(SkFixed a, SkFixed b) { return (SkFixed)(((int64_t)a * b) >> 16); }
static inline int floor_int(SkFixed x) { return x >> 16; }
static inline int ceil_int(SkFixed x) { return (int)(((int64_t)x + SK_Fixed1 - 1) >> 16); }
static inline SkFixed round_fixed(SkFixed x) { return (SkFixed)(((uint32_t)x + SK_FixedHalf) & 0xFFFF0000u); }
static inline SkFixed ceil_fixed(SkFixed x) { return (SkFixed)(((uint32_t)x + SK_Fixed1 - 1) & 0xFFFF0000u); }
static inline SkFixed floor_fixed(SkFixed x) { return (SkFixed)((uint32_t)x & 0xFFFF0000u); }
static inline SkFixed int_to_fixed(int v) { return shl(v, 16); }
static inline SkFixed fdot6_to_fixed(SkFDot6 v) { return shl(v, 10); }
static inline SkFDot6 fixed_to_fdot6(SkFixed v) { return v >> 10; }
static inline int fdot6_round(SkFDot6 v) { return (v + 32) >> 6; }
static inline int clz32(uint32_t v) { return v ? __builtin_clz(v) : 32; }

static inline SkFixed fixed_div(int32_t n, int32_t d) {
    int64_t q = (int64_t)((uint64_t)(int64_t)n << 16) / d;
    return q > SK_MaxS32 ? SK_MaxS32 : q < SK_MinS32 ? SK_MinS32 : (SkFixed)q;
}

/* int32 sums as the compiled C++ does them (wrapping) */
static inline int32_t wadd(int32_t a, int32_t b) { return (int32_t)((uint32_t)a + (uint32_t)b); }
static inline int32_t wsub(int32_t a, int32_t b) { return (int32_t)((uint32_t)a - (uint32_t)b); }

static inline SkFixed fdot6_div(SkFDot6 a, SkFDot6 b) {
    if (a >= INT16_MIN && a <= INT16_MAX) return shl(a, 16) / b;
    return fixed_div(a, b);
}

/* Skia's 1024-entry table of 2^22 / x, truncated */
static inline SkFixed quick_inverse(SkFDot6 x) {
    if (x > 0) return (1 << 22) / x;
    if (x < 0) return -((1 << 22) / -x);
    return 0;
}

static inline SkFixed quick_div(SkFDot6 a, SkFDot6 b) {
    SkFDot6 abs_a = abs32(a), abs_b = abs32(b);
    if (abs_b >= 8 && abs_b < 1024 && abs_a < 4096) return (a * quick_inverse(b)) >> 6;
    return fdot6_div(a, b);
}

/* SkAnalyticEdge::SnapY: to the nearest quarter */
static inline SkFixed snap_y(SkFixed y) { return (SkFixed)((((uint32_t)y + (SK_Fixed1 >> 3)) >> 14) << 14); }

/* ------------------------------------------------------------------ edges (SkAnalyticEdge) */

enum { E_LINE, E_QUAD, E_CUBIC };

typedef struct aedge {
    struct aedge *next, *prev;
    SkFixed x, dx, upper_x, y, upper_y, lower_y, dy;
    int8_t type, curve_count, winding;
    uint8_t curve_shift, to_fixed_shift;
    /* SkAnalyticQuadraticEdge */
    SkFixed qx, qy, qdx, qdy, qddx, qddy, qlastx, qlasty, snapped_x, snapped_y;
    /* SkAnalyticCubicEdge */
    SkFixed cx, cy, cdx, cdy, cddx, cddy, cdddx, cdddy, clastx, clasty, c_snapped_y;
} aedge;

static inline void go_y(aedge *e, SkFixed y) {
    if (y == e->y + SK_Fixed1) {
        e->x = sat_add(e->x, e->dx);
        e->y = y;
    } else if (y != e->y) {
        e->x = pin_s32((int64_t)e->upper_x + (((int64_t)e->dx * ((int64_t)y - e->upper_y)) >> 16));
        e->y = y;
    }
}

static inline void go_y_shift(aedge *e, SkFixed y, int y_shift) {
    e->y = y;
    e->x = sat_add(e->x, e->dx >> y_shift);
}

static int set_line(aedge *e, float p0x, float p0y, float p1x, float p1y) {
    SkFixed x0 = fdot6_to_fixed((SkFDot6)((p0x * 4.0f) * 64.0f)) >> 2;
    SkFixed y0 = snap_y(fdot6_to_fixed((SkFDot6)((p0y * 4.0f) * 64.0f)) >> 2);
    SkFixed x1 = fdot6_to_fixed((SkFDot6)((p1x * 4.0f) * 64.0f)) >> 2;
    SkFixed y1 = snap_y(fdot6_to_fixed((SkFDot6)((p1y * 4.0f) * 64.0f)) >> 2);
    int winding = 1;
    if (y0 > y1) {
        SkFixed t = x0;
        x0 = x1;
        x1 = t;
        t = y0;
        y0 = y1;
        y1 = t;
        winding = -1;
    }
    SkFDot6 dy = fixed_to_fdot6(y1 - y0);
    if (dy == 0) return 0;
    SkFDot6 dx = fixed_to_fdot6(x1 - x0);
    SkFixed slope = quick_div(dx, dy), abs_slope = abs32(slope);
    e->x = x0;
    e->dx = slope;
    e->upper_x = x0;
    e->y = y0;
    e->upper_y = y0;
    e->lower_y = y1;
    /* the slope is passed to the inverse as it is, in 16.16 (as Skia does for lines) */
    e->dy = dx == 0 || slope == 0 ? SK_MaxS32 : abs_slope < 1024 ? quick_inverse(abs_slope) : abs32(quick_div(dy, dx));
    e->type = E_LINE;
    e->curve_count = 0;
    e->winding = (int8_t)winding;
    e->curve_shift = 0;
    return 1;
}

static int update_line(aedge *e, SkFixed x0, SkFixed y0, SkFixed x1, SkFixed y1, SkFixed slope) {
    if (y0 > y1) {
        SkFixed t = x0;
        x0 = x1;
        x1 = t;
        t = y0;
        y0 = y1;
        y1 = t;
        e->winding = (int8_t)-e->winding;
    }
    SkFDot6 dx = fixed_to_fdot6(x1 - x0), dy = fixed_to_fdot6(y1 - y0);
    if (dy == 0) return 0;
    SkFDot6 abs_slope = abs32(fixed_to_fdot6(slope));
    e->x = x0;
    e->dx = slope;
    e->upper_x = x0;
    e->y = y0;
    e->upper_y = y0;
    e->lower_y = y1;
    e->dy = dx == 0 || slope == 0 ? SK_MaxS32 : abs_slope < 1024 ? quick_inverse(abs_slope) : abs32(quick_div(dy, dx));
    return 1;
}

#define MAX_COEFF_SHIFT 6

static inline SkFDot6 cheap_distance(SkFDot6 dx, SkFDot6 dy) {
    dx = abs32(dx);
    dy = abs32(dy);
    if (dx > dy) dx += dy >> 1;
    else dx = dy + (dx >> 1);
    return dx;
}

static inline int diff_to_shift(SkFDot6 dx, SkFDot6 dy, int shift_aa) {
    SkFDot6 dist = cheap_distance(dx, dy);
    dist = (dist + (1 << (2 + shift_aa))) >> (3 + shift_aa);
    return (32 - clz32((uint32_t)dist)) >> 1;
}

static int update_quadratic(aedge *e) {
    int success = 0, count = e->curve_count, shift = e->curve_shift;
    SkFixed oldx = e->qx, oldy = e->qy, dx = e->qdx, dy = e->qdy, newx = 0, newy = 0, nsx = 0, nsy = 0;
    do {
        SkFixed slope;
        if (--count > 0) {
            newx = oldx + (dx >> shift);
            newy = oldy + (dy >> shift);
            if (abs32(dy >> shift) >= SK_Fixed1 * 2 && ((int64_t)abs32(dy) << 6) > abs32(dx)) {
                SkFDot6 diff_y = fixed_to_fdot6(newy - e->snapped_y);
                slope = diff_y ? quick_div(fixed_to_fdot6(newx - e->snapped_x), diff_y) : SK_MaxS32;
                nsy = round_fixed(newy);
                if (e->qlasty < nsy) nsy = e->qlasty;
                nsx = newx - fixed_mul(slope, newy - nsy);
            } else {
                nsy = snap_y(newy);
                if (e->qlasty < nsy) nsy = e->qlasty;
                nsx = newx;
                SkFDot6 diff_y = fixed_to_fdot6(nsy - e->snapped_y);
                slope = diff_y ? quick_div(fixed_to_fdot6(newx - e->snapped_x), diff_y) : SK_MaxS32;
            }
            dx += e->qddx;
            dy += e->qddy;
        } else {
            newx = e->qlastx;
            newy = e->qlasty;
            nsy = newy;
            nsx = newx;
            SkFDot6 diff_y = fixed_to_fdot6(newy - e->snapped_y);
            slope = diff_y ? quick_div(fixed_to_fdot6(newx - e->snapped_x), diff_y) : SK_MaxS32;
        }
        if (slope < SK_MaxS32) success = update_line(e, e->snapped_x, e->snapped_y, nsx, nsy, slope);
        oldx = newx;
        oldy = newy;
    } while (count > 0 && !success);
    e->qx = newx;
    e->qy = newy;
    e->qdx = dx;
    e->qdy = dy;
    e->snapped_x = nsx;
    e->snapped_y = nsy;
    e->curve_count = (int8_t)count;
    return success;
}

static int set_quadratic(aedge *e, const float *pts) {
    const float scale = 256.0f; /* 1 << (shift + 6), shift 2 */
    SkFDot6 x0 = (int)(pts[0] * scale), y0 = (int)(pts[1] * scale), x1 = (int)(pts[2] * scale);
    SkFDot6 y1 = (int)(pts[3] * scale), x2 = (int)(pts[4] * scale), y2 = (int)(pts[5] * scale);
    int winding = 1;
    if (y0 > y2) {
        SkFDot6 t = x0;
        x0 = x2;
        x2 = t;
        t = y0;
        y0 = y2;
        y2 = t;
        winding = -1;
    }
    if (fdot6_round(y0) == fdot6_round(y2)) return 0;
    int shift;
    {
        SkFDot6 dx = (shl(x1, 1) - x0 - x2) >> 2, dy = (shl(y1, 1) - y0 - y2) >> 2;
        shift = diff_to_shift(dx, dy, 2);
    }
    if (shift == 0) shift = 1;
    else if (shift > MAX_COEFF_SHIFT) shift = MAX_COEFF_SHIFT;
    e->winding = (int8_t)winding;
    e->type = E_QUAD;
    e->curve_count = (int8_t)(1 << shift);
    e->curve_shift = (uint8_t)(shift - 1);
    SkFixed A = shl(x0 - x1 - x1 + x2, 16 - 6 - 1), B = fdot6_to_fixed(x1 - x0);
    e->qx = fdot6_to_fixed(x0);
    e->qdx = B + (A >> shift);
    e->qddx = A >> (shift - 1);
    A = shl(y0 - y1 - y1 + y2, 16 - 6 - 1);
    B = fdot6_to_fixed(y1 - y0);
    e->qy = fdot6_to_fixed(y0);
    e->qdy = B + (A >> shift);
    e->qddy = A >> (shift - 1);
    e->qlastx = fdot6_to_fixed(x2);
    e->qlasty = fdot6_to_fixed(y2);
    /* setQuadratic: back from the 4x scale, ends snapped */
    e->qx >>= 2;
    e->qy >>= 2;
    e->qdx >>= 2;
    e->qdy >>= 2;
    e->qddx >>= 2;
    e->qddy >>= 2;
    e->qlastx >>= 2;
    e->qlasty >>= 2;
    e->qy = snap_y(e->qy);
    e->qlasty = snap_y(e->qlasty);
    e->snapped_x = e->qx;
    e->snapped_y = e->qy;
    return update_quadratic(e);
}

static int update_cubic(aedge *e) {
    int success, count = e->curve_count;
    SkFixed oldx = e->cx, oldy = e->cy, newx, newy;
    const int ddshift = e->curve_shift, dshift = e->to_fixed_shift;
    do {
        if (++count < 0) {
            newx = oldx + (e->cdx >> dshift);
            e->cdx += e->cddx >> ddshift;
            e->cddx += e->cdddx;
            newy = oldy + (e->cdy >> dshift);
            e->cdy += e->cddy >> ddshift;
            e->cddy += e->cdddy;
        } else {
            newx = e->clastx;
            newy = e->clasty;
        }
        if (newy < oldy) newy = oldy;
        SkFixed nsy = snap_y(newy);
        if (e->clasty < nsy) {
            nsy = e->clasty;
            count = 0;
        }
        SkFixed slope = fixed_to_fdot6(nsy - e->c_snapped_y) == 0 ? SK_MaxS32 : fdot6_div(fixed_to_fdot6(newx - oldx), fixed_to_fdot6(nsy - e->c_snapped_y));
        success = update_line(e, oldx, e->c_snapped_y, newx, nsy, slope);
        oldx = newx;
        oldy = newy;
        e->c_snapped_y = nsy;
    } while (count < 0 && !success);
    e->cx = newx;
    e->cy = newy;
    e->curve_count = (int8_t)count;
    return success;
}

static SkFDot6 cubic_delta_from_line(SkFDot6 a, SkFDot6 b, SkFDot6 c, SkFDot6 d) {
    SkFDot6 one_third = (a * 8 - b * 15 + 6 * c + d) * 19 >> 9;
    SkFDot6 two_third = (a + 6 * b - c * 15 + d * 8) * 19 >> 9;
    one_third = abs32(one_third);
    two_third = abs32(two_third);
    return one_third > two_third ? one_third : two_third;
}

static int set_cubic(aedge *e, const float *pts) {
    const float scale = 256.0f;
    SkFDot6 x0 = (int)(pts[0] * scale), y0 = (int)(pts[1] * scale), x1 = (int)(pts[2] * scale), y1 = (int)(pts[3] * scale);
    SkFDot6 x2 = (int)(pts[4] * scale), y2 = (int)(pts[5] * scale), x3 = (int)(pts[6] * scale), y3 = (int)(pts[7] * scale);
    int winding = 1;
    if (y0 > y3) {
        SkFDot6 t = x0;
        x0 = x3;
        x3 = t;
        t = x1;
        x1 = x2;
        x2 = t;
        t = y0;
        y0 = y3;
        y3 = t;
        t = y1;
        y1 = y2;
        y2 = t;
        winding = -1;
    }
    if (fdot6_round(y0) == fdot6_round(y3)) return 0;
    int shift;
    {
        SkFDot6 dx = cubic_delta_from_line(x0, x1, x2, x3), dy = cubic_delta_from_line(y0, y1, y2, y3);
        shift = diff_to_shift(dx, dy, 2) + 1;
    }
    if (shift > MAX_COEFF_SHIFT) shift = MAX_COEFF_SHIFT;
    int up_shift = 6, down_shift = shift + up_shift - 10;
    if (down_shift < 0) {
        down_shift = 0;
        up_shift = 10 - shift;
    }
    e->winding = (int8_t)winding;
    e->type = E_CUBIC;
    e->curve_count = (int8_t)shl(-1, shift);
    e->curve_shift = (uint8_t)shift;
    e->to_fixed_shift = (uint8_t)down_shift;
    SkFixed B = shl(3 * (x1 - x0), up_shift), C = shl(3 * (x0 - x1 - x1 + x2), up_shift), D = shl(x3 + 3 * (x1 - x2) - x0, up_shift);
    e->cx = fdot6_to_fixed(x0);
    e->cdx = B + (C >> shift) + (D >> 2 * shift);
    e->cddx = (int32_t)(2LL * C + ((3LL * D) >> (shift - 1)));
    e->cdddx = (int32_t)((3LL * D) >> (shift - 1));
    B = shl(3 * (y1 - y0), up_shift);
    C = shl(3 * (y0 - y1 - y1 + y2), up_shift);
    D = shl(y3 + 3 * (y1 - y2) - y0, up_shift);
    e->cy = fdot6_to_fixed(y0);
    e->cdy = B + (C >> shift) + (D >> 2 * shift);
    e->cddy = (int32_t)(2LL * C + ((3LL * D) >> (shift - 1)));
    e->cdddy = (int32_t)((3LL * D) >> (shift - 1));
    e->clastx = fdot6_to_fixed(x3);
    e->clasty = fdot6_to_fixed(y3);
    /* setCubic */
    e->cx >>= 2;
    e->cy >>= 2;
    e->cdx >>= 2;
    e->cdy >>= 2;
    e->cddx >>= 2;
    e->cddy >>= 2;
    e->cdddx >>= 2;
    e->cdddy >>= 2;
    e->clastx >>= 2;
    e->clasty >>= 2;
    e->cy = snap_y(e->cy);
    e->c_snapped_y = e->cy;
    e->clasty = snap_y(e->clasty);
    return update_cubic(e);
}

/* true while the edge has more of its curve to give */
static int edge_update(aedge *e) {
    if (e->curve_count < 0) return update_cubic(e);
    if (e->curve_count > 0) return update_quadratic(e);
    return 0;
}

static inline void keep_continuous(aedge *e) {
    if (e->curve_count < 0) {
        e->cx = e->x;
        e->c_snapped_y = e->y;
    } else {
        e->snapped_x = e->x;
        e->snapped_y = e->y;
    }
}

/* ------------------------------------------------------------------ curve chopping (SkGeometry) */

static int valid_unit_divide(float numer, float denom, float *ratio) {
    if (numer < 0) {
        numer = -numer;
        denom = -denom;
    }
    if (denom == 0 || numer == 0 || numer >= denom) return 0;
    float r = numer / denom;
    if (isnan(r) || r == 0) return 0;
    *ratio = r;
    return 1;
}

/* SkFindUnitQuadRoots: the roots of At^2 + Bt + C in (0, 1), sorted; the discriminant in double,
 * the rest in float */
static int find_unit_quad_roots(float A, float B, float C, float roots[2]) {
    if (A == 0) return valid_unit_divide(-C, B, roots);
    float *r = roots;
    double dr = (double)B * B - 4 * (double)A * C;
    if (dr < 0) return 0;
    dr = sqrt(dr);
    float R = (float)dr;
    if (!isfinite(R)) return 0;
    float Q = (B < 0) ? -(B - R) / 2 : -(B + R) / 2;
    r += valid_unit_divide(Q, A, r);
    r += valid_unit_divide(C, Q, r);
    if (r - roots == 2) {
        if (roots[0] > roots[1]) {
            float t = roots[0];
            roots[0] = roots[1];
            roots[1] = t;
        } else if (roots[0] == roots[1]) {
            r -= 1;
        }
    }
    return (int)(r - roots);
}

static int is_not_monotonic(float a, float b, float c) {
    float ab = a - b, bc = b - c;
    if (ab < 0) bc = -bc;
    return ab == 0 || bc < 0;
}

static void chop_quad_at(const float *src, float *dst, float t) {
    for (int k = 0; k < 2; k++) {
        float p0 = src[k], p1 = src[2 + k], p2 = src[4 + k];
        float p01 = p0 + (p1 - p0) * t, p12 = p1 + (p2 - p1) * t;
        dst[k] = p0;
        dst[2 + k] = p01;
        dst[4 + k] = p01 + (p12 - p01) * t;
        dst[6 + k] = p12;
        dst[8 + k] = p2;
    }
}

/* SkChopQuadAtYExtrema (axis 1) and SkChopQuadAtXExtrema (axis 0): one or two quads monotonic
 * along the axis; the count less one */
static int chop_quad_at_extrema(const float *src, float *dst, int axis) {
    float a = src[axis], b = src[2 + axis], c = src[4 + axis];
    if (is_not_monotonic(a, b, c)) {
        float t;
        if (valid_unit_divide(a - b, a - b - b + c, &t)) {
            chop_quad_at(src, dst, t);
            dst[2 + axis] = dst[6 + axis] = dst[4 + axis]; /* flatten the extremum */
            return 1;
        }
        b = fabsf(a - b) < fabsf(b - c) ? a : c;
    }
    memcpy(dst, src, 6 * sizeof(float));
    dst[axis] = a;
    dst[2 + axis] = b;
    dst[4 + axis] = c;
    return 0;
}

static int chop_quad_at_y_extrema(const float *src, float *dst) { return chop_quad_at_extrema(src, dst, 1); }

static void chop_cubic_at(const float *src, float *dst, float t) {
    if (t == 1) {
        memcpy(dst, src, 8 * sizeof(float));
        for (int k = 4; k < 7; k++) {
            dst[2 * k] = src[6];
            dst[2 * k + 1] = src[7];
        }
        return;
    }
    for (int k = 0; k < 2; k++) {
        float p0 = src[k], p1 = src[2 + k], p2 = src[4 + k], p3 = src[6 + k];
        float ab = (p1 - p0) * t + p0, bc = (p2 - p1) * t + p1, cd = (p3 - p2) * t + p2;
        float abc = (bc - ab) * t + ab, bcd = (cd - bc) * t + bc, abcd = (bcd - abc) * t + abc;
        dst[k] = p0;
        dst[2 + k] = ab;
        dst[4 + k] = abc;
        dst[6 + k] = abcd;
        dst[8 + k] = bcd;
        dst[10 + k] = cd;
        dst[12 + k] = p3;
    }
}

/* two chops at once, as Skia's 4-lane version computes them */
static void chop_cubic_at2(const float *src, float *dst, float t0, float t1) {
    if (t1 == 1) {
        chop_cubic_at(src, dst, t0);
        for (int k = 7; k < 10; k++) {
            dst[2 * k] = src[6];
            dst[2 * k + 1] = src[7];
        }
        return;
    }
    for (int k = 0; k < 2; k++) {
        float p0 = src[k], p1 = src[2 + k], p2 = src[4 + k], p3 = src[6 + k];
        float ab0 = (p1 - p0) * t0 + p0, bc0 = (p2 - p1) * t0 + p1, cd0 = (p3 - p2) * t0 + p2;
        float ab1 = (p1 - p0) * t1 + p0, bc1 = (p2 - p1) * t1 + p1, cd1 = (p3 - p2) * t1 + p2;
        float abc0 = (bc0 - ab0) * t0 + ab0, bcd0 = (cd0 - bc0) * t0 + bc0;
        float abc1 = (bc1 - ab1) * t1 + ab1, bcd1 = (cd1 - bc1) * t1 + bc1;
        float abcd0 = (bcd0 - abc0) * t0 + abc0, abcd1 = (bcd1 - abc1) * t1 + abc1;
        float mid0 = (bcd0 - abc0) * t1 + abc0, mid1 = (bcd1 - abc1) * t0 + abc1;
        dst[k] = p0;
        dst[2 + k] = ab0;
        dst[4 + k] = abc0;
        dst[6 + k] = abcd0;
        dst[8 + k] = mid0;
        dst[10 + k] = mid1;
        dst[12 + k] = abcd1;
        dst[14 + k] = bcd1;
        dst[16 + k] = cd1;
        dst[18 + k] = p3;
    }
}

/* SkChopCubicAtYExtrema (axis 1) and SkChopCubicAtXExtrema (axis 0): up to three cubics
 * monotonic along the axis; the count less one */
static int chop_cubic_at_extrema(const float *src, float *dst, int axis) {
    float a = src[axis], b = src[2 + axis], c = src[4 + axis], d = src[6 + axis], t[2];
    int roots = find_unit_quad_roots(d - a + 3 * (b - c), 2 * (a - b - b + c), b - a, t);
    if (roots == 0) memcpy(dst, src, 8 * sizeof(float));
    else if (roots == 2) chop_cubic_at2(src, dst, t[0], t[1]);
    else chop_cubic_at(src, dst, t[0]);
    if (roots > 0) {
        dst[4 + axis] = dst[8 + axis] = dst[6 + axis];
        if (roots == 2) dst[10 + axis] = dst[14 + axis] = dst[12 + axis];
    }
    return roots;
}

static int chop_cubic_at_y_extrema(const float *src, float *dst) { return chop_cubic_at_extrema(src, dst, 1); }

/* SkConic::chop as Chromium builds Skia (SK_SUPPORT_LEGACY_CONIC_CHOP) */
static void conic_chop(const float *p, float w, float *d0, float *d1, float *nw) {
    const float scale = 1.0f / (1.0f + w);
    float m[2];
    for (int k = 0; k < 2; k++) {
        float wp1 = w * p[2 + k];
        m[k] = (p[k] + (wp1 + wp1) + p[4 + k]) * scale * 0.5f;
        d0[k] = p[k];
        d0[2 + k] = (p[k] + wp1) * scale;
        d1[2 + k] = (wp1 + p[4 + k]) * scale;
        d1[4 + k] = p[4 + k];
    }
    if (!isfinite(m[0]) || !isfinite(m[1])) {
        double w2 = (double)w * 2, sh = 1 / (1 + (double)w) * 0.5;
        m[0] = (float)((p[0] + w2 * p[2] + p[4]) * sh);
        m[1] = (float)((p[1] + w2 * p[3] + p[5]) * sh);
    }
    d0[4] = d1[0] = m[0];
    d0[5] = d1[1] = m[1];
    *nw = sqrtf(0.5f + w * 0.5f);
}

static int between(float a, float b, float c) { return (a - b) * (c - b) <= 0; }

static float *conic_subdivide(const float *p, float w, float *out, int level) {
    if (!level) {
        memcpy(out, p + 2, 4 * sizeof(float));
        return out + 4;
    }
    float d0[6], d1[6], nw;
    conic_chop(p, w, d0, d1, &nw);
    float sy = p[1], ey = p[5];
    if (between(sy, p[3], ey)) {
        float my = d0[5];
        if (!between(sy, my, ey)) d0[5] = d1[1] = fabsf(my - sy) < fabsf(my - ey) ? sy : ey;
        if (!between(sy, d0[3], d0[5])) d0[3] = sy;
        if (!between(d1[1], d1[3], ey)) d1[3] = ey;
    }
    out = conic_subdivide(d0, nw, out, level - 1);
    return conic_subdivide(d1, nw, out, level - 1);
}

/* SkPointPriv::EqualsWithinTolerance(a, b): no finite, non-zero difference */
static int same_point(const float *a, const float *b) {
    float dx = a[0] - b[0], dy = a[1] - b[1];
    return !(isfinite(dx) && isfinite(dy) && (dx != 0 || dy != 0));
}

/* SkAutoConicToQuads with tolerance tol: the quads' points (2 * count + 1) into out; the count */
static int conic_to_quads(const float *p, float w, float tol, float *out) {
    int pow2 = 0;
    int bad_w = w < 0 || !isfinite(w);
    if (!bad_w && isfinite(p[0]) && isfinite(p[1]) && isfinite(p[2]) && isfinite(p[3]) && isfinite(p[4]) && isfinite(p[5])) {
        float a = w - 1, k = a / (4 * (2 + a)), x = k * (p[0] - 2 * p[2] + p[4]), y = k * (p[1] - 2 * p[3] + p[5]);
        float err = sqrtf(x * x + y * y);
        for (pow2 = 0; pow2 < 5; ++pow2) {
            if (err <= tol) break;
            err *= 0.25f;
        }
    }
    out[0] = p[0];
    out[1] = p[1];
    if (pow2 == 5) {
        float d0[6], d1[6], nw;
        conic_chop(p, w, d0, d1, &nw);
        if (same_point(d0 + 2, d0 + 4) && same_point(d1, d1 + 2)) {
            out[2] = out[4] = out[6] = d0[2];
            out[3] = out[5] = out[7] = d0[3];
            out[8] = d1[4];
            out[9] = d1[5];
            pow2 = -1; /* the pair of lines: one chop, already written */
        }
    }
    if (pow2 >= 0) conic_subdivide(p, w, out + 2, pow2);
    else pow2 = 1;
    int n = 1 << pow2, np = 2 * n + 1;
    for (int i = 0; i < 2 * np; i++)
        if (!isfinite(out[i])) {
            for (int j = 1; j < np - 1; j++) {
                out[2 * j] = p[2];
                out[2 * j + 1] = p[3];
            }
            break;
        }
    return n;
}

/* ------------------------------------------------------------------ convexity (SkPathPriv) */

enum { DIR_UNKNOWN, DIR_LEFT, DIR_RIGHT, DIR_STRAIGHT, DIR_BACKWARDS, DIR_INVALID };
enum { FIRST_CW, FIRST_CCW, FIRST_UNKNOWN };

typedef struct {
    float fpx, fpy, fvx, fvy, lpx, lpy, lvx, lvy;
    int expected, first_dir, reversals, finite;
} convexicator;

static int cvx_dir_change(convexicator *c, float vx, float vy) {
    float cross = c->lvx * vy - c->lvy * vx;
    if (!isfinite(cross)) return DIR_UNKNOWN;
    if (cross == 0) return c->lvx * vx + c->lvy * vy < 0 ? DIR_BACKWARDS : DIR_STRAIGHT;
    return cross > 0 ? DIR_RIGHT : DIR_LEFT;
}

static int cvx_add_vec(convexicator *c, float vx, float vy) {
    int dir = cvx_dir_change(c, vx, vy);
    switch (dir) {
    case DIR_LEFT:
    case DIR_RIGHT:
        if (c->expected == DIR_INVALID) {
            c->expected = dir;
            c->first_dir = dir == DIR_RIGHT ? FIRST_CW : FIRST_CCW;
        } else if (dir != c->expected) {
            c->first_dir = FIRST_UNKNOWN;
            return 0;
        }
        c->lvx = vx;
        c->lvy = vy;
        break;
    case DIR_STRAIGHT:
        break;
    case DIR_BACKWARDS:
        c->lvx = vx;
        c->lvy = vy;
        return ++c->reversals < 3;
    case DIR_UNKNOWN:
        return c->finite = 0;
    }
    return 1;
}

static void cvx_move(convexicator *c, float x, float y) {
    c->fpx = c->lpx = x;
    c->fpy = c->lpy = y;
    c->expected = DIR_INVALID;
}

static int cvx_add_pt(convexicator *c, float x, float y) {
    if (c->lpx == x && c->lpy == y) return 1;
    if (c->fpx == c->lpx && c->fpy == c->lpy && c->expected == DIR_INVALID && c->lvx == 0 && c->lvy == 0) {
        c->lvx = x - c->lpx;
        c->lvy = y - c->lpy;
        c->fvx = c->lvx;
        c->fvy = c->lvy;
    } else if (!cvx_add_vec(c, x - c->lpx, y - c->lpy)) {
        return 0;
    }
    c->lpx = x;
    c->lpy = y;
    return 1;
}

static int cvx_close(convexicator *c) { return cvx_add_pt(c, c->fpx, c->fpy) && cvx_add_vec(c, c->fvx, c->fvy); }

static int concave_by_sign(const float *pts, int count) {
    if (count <= 3) return 0;
    const float *p = pts, *last = pts + 2 * count;
    float cx = p[0], cy = p[1];
    p += 2;
    int dxes = 0, dyes = 0, lsx = 2, lsy = 2;
    const float *first = pts;
    for (int outer = 0; outer < 2; ++outer) {
        while (p != last) {
            float vx = p[0] - cx, vy = p[1] - cy;
            if (vx != 0 || vy != 0) {
                if (!isfinite(vx) || !isfinite(vy)) return 1;
                int sx = vx < 0, sy = vy < 0;
                dxes += sx != lsx;
                dyes += sy != lsy;
                if (dxes > 3 || dyes > 3) return 1;
                lsx = sx;
                lsy = sy;
            }
            cx = p[0];
            cy = p[1];
            p += 2;
            if (outer) break;
        }
        p = first;
        last = first + 2; /* the second pass looks at the first point once */
    }
    return 0;
}

/* SkPathPriv::ComputeConvexity, true for convex */
static int path_is_convex(const aaa_path *P) {
    int nv = P->nv, np = P->np;
    while (nv > 0 && P->vb[nv - 1] == AAA_MOVE) {
        nv--;
        np--;
    }
    if (!nv) return 1;
    if (concave_by_sign(P->pt, np)) return 0;
    convexicator c;
    memset(&c, 0, sizeof c);
    c.expected = DIR_INVALID;
    c.first_dir = FIRST_UNKNOWN;
    c.finite = 1;
    int contours = 0, needs_close = 0, pi = 0;
    for (int i = 0; i < nv; i++) {
        int v = P->vb[i];
        const float *pts = P->pt + 2 * (pi - 1); /* pts[0] is the segment's start */
        if (v == AAA_MOVE) pts = P->pt + 2 * pi;
        pi += verb_pts(v);
        if (contours == 0) {
            if (v == AAA_MOVE) cvx_move(&c, pts[0], pts[1]);
            else {
                contours++;
                needs_close = 1;
            }
        }
        if (contours == 1) {
            if (v == AAA_CLOSE || v == AAA_MOVE) {
                if (!cvx_close(&c)) return 0;
                needs_close = 0;
                contours++;
            } else {
                int n = verb_pts(v);
                for (int k = 1; k <= n; k++)
                    if (!cvx_add_pt(&c, pts[2 * k], pts[2 * k + 1])) return 0;
            }
        } else if (v != AAA_MOVE) {
            return 0;
        }
    }
    if (needs_close && !cvx_close(&c)) return 0;
    if (c.first_dir == FIRST_UNKNOWN && c.reversals >= 3) return 0;
    return 1;
}

/* SkPathPriv::IsRectContour (not partial): the rectangle a line-only path is, if it is one */
static int rect_make_dir(float dx, float dy) { return ((0 != dx) << 0) | ((dx > 0 || dy > 0) << 1); }

static int path_is_rect(const aaa_path *P, float r[4]) {
    if (P->np < 4 || P->nv < 4) return 0;
    for (int i = 0; i < P->nv; i++)
        if (P->vb[i] != AAA_MOVE && P->vb[i] != AAA_LINE && P->vb[i] != AAA_CLOSE) return 0;
    const float *pts = P->pt;
    if (P->np == 4 && P->nv == 5 && P->vb[0] == AAA_MOVE && P->vb[1] == AAA_LINE && P->vb[2] == AAA_LINE && P->vb[3] == AAA_LINE &&
        P->vb[4] == AAA_CLOSE) {
        float v[8];
        for (int i = 0; i < 4; i++) {
            int j = (i + 1) & 3;
            v[2 * i] = pts[2 * j] - pts[2 * i];
            v[2 * i + 1] = pts[2 * j + 1] - pts[2 * i + 1];
        }
#define AAO(a, b) ((((v[2 * (a)] == 0) ^ (v[2 * (b)] == 0)) & ((v[2 * (a) + 1] == 0) ^ (v[2 * (b) + 1] == 0))))
        if (!(((v[0] == 0) ^ (v[1] == 0)) & AAO(0, 1) & AAO(1, 2) & AAO(2, 3))) return 0;
#undef AAO
        r[0] = fminf(pts[0], pts[4]);
        r[2] = fmaxf(pts[0], pts[4]);
        r[1] = fminf(pts[1], pts[5]);
        r[3] = fmaxf(pts[1], pts[5]);
        return 1;
    }
    int corners = 0, closed_or_moved = 0, auto_close = 0, dirs[5] = {-1, -1, -1, -1, -1};
    float lsx = 0, lsy = 0, fcx = 0, fcy = 0, tcx = 0, tcy = 0;
    const float *first = NULL, *lastp = NULL, *p = pts;
    for (int i = 0; i < P->nv; i++) {
        int v = P->vb[i];
        if (v == AAA_CLOSE || v == AAA_LINE) {
            if (v == AAA_CLOSE) auto_close = 1;
            else lastp = p;
            float ex, ey;
            if (v == AAA_CLOSE) {
                if (!first) return 0;
                ex = first[0];
                ey = first[1];
            } else {
                ex = p[0];
                ey = p[1];
                p += 2;
            }
            float dx = ex - lsx, dy = ey - lsy;
            if (dx != 0 && dy != 0) return 0;
            if (!isfinite(dx) || !isfinite(dy)) return 0;
            if (lsx == ex && lsy == ey) continue;
            int nd = rect_make_dir(dx, dy);
            if (corners == 0) {
                dirs[0] = nd;
                corners = 1;
                closed_or_moved = 0;
                lsx = ex;
                lsy = ey;
                continue;
            }
            if (closed_or_moved) return 0;
            if (auto_close && nd == dirs[0]) continue;
            closed_or_moved = auto_close;
            if (dirs[corners - 1] == nd) {
                if (corners == 3 && v == AAA_LINE) {
                    tcx = ex;
                    tcy = ey;
                }
                lsx = ex;
                lsy = ey;
                continue;
            }
            dirs[corners++] = nd;
            switch (corners) {
            case 2:
                fcx = lsx;
                fcy = lsy;
                break;
            case 3:
                if ((dirs[0] ^ dirs[2]) != 2) return 0;
                tcx = ex;
                tcy = ey;
                break;
            case 4:
                if ((dirs[1] ^ dirs[3]) != 2) return 0;
                break;
            default:
                return 0;
            }
            lsx = ex;
            lsy = ey;
        } else if (v == AAA_MOVE) {
            if (!corners) first = p;
            else {
                if (!first || !lastp) return 0;
                if (first[0] - lastp[0] != 0 && first[1] - lastp[1] != 0) return 0;
            }
            lsx = p[0];
            lsy = p[1];
            p += 2;
            closed_or_moved = 1;
        }
    }
    if (corners < 3 || corners > 4 || !first || !lastp) return 0;
    if (first[0] - lastp[0] != 0 && first[1] - lastp[1] != 0) return 0;
    r[0] = fminf(fcx, tcx);
    r[2] = fmaxf(fcx, tcx);
    r[1] = fminf(fcy, tcy);
    r[3] = fmaxf(fcy, tcy);
    return 1;
}

/* ------------------------------------------------------------------ edge building */

typedef struct {
    aedge *pool;
    int n, cap;
    aedge **list;
    int nl, capl;
    int cull_right; /* fCanCullToTheRight: the path is not convex */
    int err;
} builder;

static aedge *new_edge(builder *b) {
    if (grow_buf((void **)&b->pool, &b->cap, b->n + 1, sizeof(aedge))) {
        b->err = 1;
        return NULL;
    }
    aedge *e = &b->pool[b->n];
    memset(e, 0, sizeof *e);
    return e;
}

static void push_edge(builder *b) {
    if (grow_buf((void **)&b->list, &b->capl, b->nl + 1, sizeof(aedge *))) {
        b->err = 1;
        return;
    }
    b->list[b->nl++] = (aedge *)(intptr_t)b->n; /* an index until the pool stops moving */
    b->n++;
}

enum { NO_COMBINE, PARTIAL_COMBINE, TOTAL_COMBINE };

static int approx_eq(SkFixed a, SkFixed b) { return abs32(a - b) < 0x100; }

/* SkAnalyticEdgeBuilder::combineVertical */
static int combine_vertical(const builder *b, const aedge *edge, aedge *last) {
    if (last->type != E_LINE || last->dx || edge->x != last->x) return NO_COMBINE;
    if (edge->winding == last->winding) {
        if (edge->lower_y == last->upper_y) {
            last->upper_y = edge->upper_y;
            last->y = last->upper_y;
            return PARTIAL_COMBINE;
        }
        if (approx_eq(edge->upper_y, last->lower_y)) {
            last->lower_y = edge->lower_y;
            return PARTIAL_COMBINE;
        }
        return NO_COMBINE;
    }
    if (!b->cull_right) return NO_COMBINE;
    if (approx_eq(edge->upper_y, last->upper_y)) {
        if (approx_eq(edge->lower_y, last->lower_y)) return TOTAL_COMBINE;
        if (edge->lower_y < last->lower_y) {
            last->upper_y = edge->lower_y;
            last->y = last->upper_y;
            return PARTIAL_COMBINE;
        }
        last->upper_y = last->lower_y;
        last->y = last->upper_y;
        last->lower_y = edge->lower_y;
        last->winding = edge->winding;
        return PARTIAL_COMBINE;
    }
    if (approx_eq(edge->lower_y, last->lower_y)) {
        if (edge->upper_y > last->upper_y) {
            last->lower_y = edge->upper_y;
            return PARTIAL_COMBINE;
        }
        last->lower_y = last->upper_y;
        last->upper_y = edge->upper_y;
        last->y = last->upper_y;
        last->winding = edge->winding;
        return PARTIAL_COMBINE;
    }
    return NO_COMBINE;
}

static void add_line(builder *b, const float *p0, const float *p1) {
    aedge *e = new_edge(b);
    if (!e || !set_line(e, p0[0], p0[1], p1[0], p1[1])) return;
    if (e->dx == 0 && e->type == E_LINE && b->nl) {
        aedge *last = &b->pool[(intptr_t)b->list[b->nl - 1]];
        switch (combine_vertical(b, e, last)) {
        case TOTAL_COMBINE:
            b->nl--;
            return;
        case PARTIAL_COMBINE:
            return;
        default:
            break;
        }
    }
    push_edge(b);
}

static void add_quad(builder *b, const float *pts) {
    aedge *e = new_edge(b);
    if (e && set_quadratic(e, pts)) push_edge(b);
}

static void add_cubic(builder *b, const float *pts) {
    aedge *e = new_edge(b);
    if (e && set_cubic(e, pts)) push_edge(b);
}

/* The fixed-point setup of a curve overflows int32 once its control points span about 4096 pixels
 * (Skia meets that only in paths it would have clipped). Larger pieces are halved first. */
#define AAA_MAX_CURVE 2048.0f

static float pts_extent(const float *p, int n) {
    float x0 = p[0], x1 = p[0], y0 = p[1], y1 = p[1];
    for (int i = 1; i < n; i++) {
        x0 = fminf(x0, p[2 * i]);
        x1 = fmaxf(x1, p[2 * i]);
        y0 = fminf(y0, p[2 * i + 1]);
        y1 = fmaxf(y1, p[2 * i + 1]);
    }
    return fmaxf(x1 - x0, y1 - y0);
}

static void add_quad_sized(builder *b, const float *q, int depth) {
    if (depth < 12 && pts_extent(q, 3) > AAA_MAX_CURVE) {
        float d[10];
        chop_quad_at(q, d, 0.5f);
        add_quad_sized(b, d, depth + 1);
        add_quad_sized(b, d + 4, depth + 1);
        return;
    }
    add_quad(b, q);
}

static void add_cubic_sized(builder *b, const float *c, int depth) {
    if (depth < 12 && pts_extent(c, 4) > AAA_MAX_CURVE) {
        float d[14];
        chop_cubic_at(c, d, 0.5f);
        add_cubic_sized(b, d, depth + 1);
        add_cubic_sized(b, d + 6, depth + 1);
        return;
    }
    add_cubic(b, c);
}

static void handle_quad(builder *b, const float *pts) {
    float mono[10];
    int n = chop_quad_at_y_extrema(pts, mono);
    for (int i = 0; i <= n; i++) add_quad_sized(b, mono + 4 * i, 0);
}

/* ------------------------------------------------------------------ clipping (SkLineClipper, SkEdgeClipper) */

/* the solvers SkEdgeClipper chops cubics with: SkQuads, SkCubics and SkBezierCubic, in double */

#define DOUBLE_PI 3.14159265358979323846264338327950288

/* sk_double_nearly_zero */
static int d_nearly_zero(double a) { return a == 0 || fabs(a) < (double)FLT_EPSILON; }

/* the power of two of a double's exponent: 0 for a subnormal, infinity for a NaN */
static double d_magnitude(double a) {
    uint64_t bits;
    memcpy(&bits, &a, sizeof bits);
    bits &= 0x7FF0000000000000ull;
    double out;
    memcpy(&out, &bits, sizeof out);
    return out;
}

/* sk_doubles_nearly_equal_ulps with 16 ulps */
static int d_nearly_equal_ulps(double a, double b) {
    double ma = d_magnitude(a), mb = d_magnitude(b);
    double mx = ma < DBL_MIN ? DBL_MIN : ma;
    mx = mx < mb ? mb : mx;
    double tolerance = mx * (DBL_EPSILON * (16 + 1));
    return a == b || fabs(b - a) < tolerance;
}

/* SkCubics' nearly_equal */
static int d_nearly_equal(double x, double y) {
    if (d_nearly_zero(x)) return d_nearly_zero(y);
    return d_nearly_equal_ulps(x, y);
}

/* SkQuads::Discriminant of a x^2 - 2 b x + c, its rounding error put back when it matters */
static double quads_discriminant(double a, double b, double c) {
    const double b2 = b * b, ac = a * c;
    const double rough = b2 - ac;
    if (3 * fabs(rough) >= b2 + ac) return rough;
    const double b2_err = fma(b, b, -b2), ac_err = fma(a, c, -ac);
    return (b2 - ac) + (b2_err - ac_err);
}

static double d_zero_if_tiny(double x) { return d_nearly_zero(x) ? 0 : x; }

/* SkQuads::RootsReal: the real roots of A x^2 + B x + C */
static int quads_roots_real(double A, double B, double C, double s[2]) {
    if (A == 0 || fabs(B / A) >= 1.0e+16) { /* close to linear */
        if (d_nearly_zero(B)) {
            s[0] = 0;
            return d_nearly_zero(C) ? 1 : 0;
        }
        s[0] = -C / B;
        return isfinite(s[0]) ? 1 : 0;
    }
    /* SkQuads::Roots(A, -B/2, C) */
    const double b = -0.5 * B;
    const double disc = quads_discriminant(A, b, C);
    double r0, r1;
    if (disc == 0) {
        r0 = r1 = b / A;
    } else if (disc > 0) {
        const double D = sqrt(disc);
        const double R = b > 0 ? b + D : b - D;
        r0 = R / A;
        r1 = C / R;
    } else {
        r0 = r1 = NAN;
    }
    if (!isfinite(disc) || disc < 0) return 0;
    int n = 0;
    double z0 = d_zero_if_tiny(r0), z1 = d_zero_if_tiny(r1);
    if (isfinite(z0)) s[n++] = z0;
    if (isfinite(z1)) s[n++] = z1;
    if (n == 2 && d_nearly_equal_ulps(s[0], s[1])) n = 1;
    return n;
}

static double d_pin(double x, double lo, double hi) {
    double v = hi < x ? hi : x;
    return lo < v ? v : lo;
}

/* SkCubics::RootsReal: the real roots of A t^3 + B t^2 + C t + D */
static int cubics_roots_real(double A, double B, double C, double D, double s[3]) {
    if (d_nearly_zero(B) ? d_nearly_zero(A) : fabs(A / B) < 1.0e-7) return quads_roots_real(B, C, D, s);
    if (d_nearly_zero(D)) { /* 0 is one root */
        int num = quads_roots_real(A, B, C, s);
        for (int i = 0; i < num; ++i)
            if (d_nearly_zero(s[i])) return num;
        s[num++] = 0;
        return num;
    }
    if (d_nearly_zero(A + B + C + D)) { /* 1 is one root */
        int num = quads_roots_real(A, A + B, -D, s);
        for (int i = 0; i < num; ++i)
            if (d_nearly_equal_ulps(s[i], 1)) return num;
        s[num++] = 1;
        return num;
    }
    double a, b, c;
    {
        double inv_a = 1 / A;
        a = B * inv_a;
        b = C * inv_a;
        c = D * inv_a;
    }
    double a2 = a * a;
    double Q = (a2 - b * 3) / 9;
    double R = (2 * a2 * a - 9 * a * b + 27 * c) / 54;
    double R2 = R * R;
    double Q3 = Q * Q * Q;
    double R2_minus_Q3 = R2 - Q3;
    if (!isfinite(R2_minus_Q3)) return 0;
    double adiv3 = a / 3;
    double r;
    double *roots = s;
    if (R2_minus_Q3 < 0) { /* three real roots */
        const double theta = acos(d_pin(R / sqrt(Q3), -1., 1.));
        const double neg2_root_Q = -2 * sqrt(Q);
        r = neg2_root_Q * cos(theta / 3) - adiv3;
        *roots++ = r;
        r = neg2_root_Q * cos((theta + 2 * DOUBLE_PI) / 3) - adiv3;
        if (!d_nearly_equal(s[0], r)) *roots++ = r;
        r = neg2_root_Q * cos((theta - 2 * DOUBLE_PI) / 3) - adiv3;
        if (!d_nearly_equal(s[0], r) && (roots - s == 1 || !d_nearly_equal(s[1], r))) *roots++ = r;
    } else { /* one real root */
        const double sqrt_R2_minus_Q3 = sqrt(R2_minus_Q3);
        A = fabs(R) + sqrt_R2_minus_Q3;
        A = cbrt(A);
        if (R > 0) A = -A;
        if (!d_nearly_zero(A)) A += Q / A;
        r = A - adiv3;
        *roots++ = r;
        if (!d_nearly_zero(R2) && d_nearly_equal_ulps(R2, Q3)) {
            r = -A / 2 - adiv3;
            if (!d_nearly_equal(s[0], r)) *roots++ = r;
        }
    }
    return (int)(roots - s);
}

/* SkCubics::RootsValidT: the roots in [0, 1], those a hair outside taken as 0 or 1 */
static int cubics_roots_valid_t(double A, double B, double C, double D, double s[3]) {
    double all[3] = {0, 0, 0};
    int real = cubics_roots_real(A, B, C, D, all), found = 0;
    for (int i = 0; i < real; ++i) {
        double t = all[i];
        if (t <= 1.00005 && (t >= 1.0 || d_nearly_equal_ulps(t, 1.0))) {
            if ((found < 1 || !d_nearly_equal_ulps(s[0], 1)) && (found < 2 || !d_nearly_equal_ulps(s[1], 1))) s[found++] = 1;
        } else if (t >= -0.00005 && (t <= 0.0 || d_nearly_zero(t))) {
            if ((found < 1 || !d_nearly_zero(s[0])) && (found < 2 || !d_nearly_zero(s[1]))) s[found++] = 0;
        } else if (t > 0.0 && t < 1.0) {
            s[found++] = t;
        }
    }
    return found;
}

static double cubics_eval(double A, double B, double C, double D, double t) { return fma(t, fma(t, fma(t, A, B), C), D); }

static int d_approximately_zero(double x) { return fabs(x) < 0.00000001; }

static double cubics_binary_search(double A, double B, double C, double D, double start, double stop) {
    double left = cubics_eval(A, B, C, D, start);
    if (d_approximately_zero(left)) return start;
    double right = cubics_eval(A, B, C, D, stop);
    if (!isfinite(left) || !isfinite(right)) return -1;
    if ((left > 0 && right > 0) || (left < 0 && right < 0)) return -1;
    for (int i = 0; i < 1000; i++) {
        double step = (start + stop) / 2;
        double curr = cubics_eval(A, B, C, D, step);
        if (d_approximately_zero(curr)) return step;
        if ((curr < 0 && left < 0) || (curr > 0 && left > 0)) start = step;
        else stop = step;
    }
    return -1;
}

/* SkCubics::BinarySearchRootsValidT */
static int cubics_binary_search_roots_valid_t(double A, double B, double C, double D, double s[3]) {
    if (!isfinite(A) || !isfinite(B) || !isfinite(C) || !isfinite(D)) return 0;
    double regions[4] = {0, 0, 0, 1};
    double mm[2] = {0, 0}, ext[2] = {0, 0};
    int nr = quads_roots_real(3 * A, 2 * B, C, ext), ec = 0;
    for (int i = 0; i < nr; i++)
        if (ext[i] >= 0 && ext[i] <= 1.0) mm[ec++] = ext[i];
    int start = 2 - ec;
    if (ec == 1) regions[start + 1] = mm[0];
    if (ec == 2) {
        regions[start + 1] = mm[1] < mm[0] ? mm[1] : mm[0];
        regions[start + 2] = mm[0] < mm[1] ? mm[1] : mm[0];
    }
    int found = 0;
    for (; start < 3; start++) {
        double root = cubics_binary_search(A, B, C, D, regions[start], regions[start + 1]);
        if (root >= 0 && (found < 1 || !d_approximately_zero(s[0] - root)) && (found < 2 || !d_approximately_zero(s[1] - root))) s[found++] = root;
    }
    return found;
}

/* SkGeometry's first_axis_intersection: where the cubic co (x y pairs) first meets the line
 * x = v (axis 0) or y = v (axis 1) */
static int first_axis_intersection(const double co[8], int axis, double v, double *solution) {
    const double *P = co + axis;
    double A = -P[0] + 3 * P[2] - 3 * P[4] + P[6];
    double B = 3 * P[0] - 6 * P[2] + 3 * P[4];
    double C = -3 * P[0] + 3 * P[2];
    double D = P[0];
    D -= v;
    double roots[3] = {0, 0, 0};
    int count = cubics_roots_valid_t(A, B, C, D, roots);
    if (count == 0) return 0;
    for (int i = 0; i < count; i++)
        if (fabs(cubics_eval(A, B, C, D, roots[i])) < 0.00001) {
            *solution = roots[i];
            return 1;
        }
    count = cubics_binary_search_roots_valid_t(A, B, C, D, roots);
    for (int i = 0; i < count; i++)
        if (fabs(cubics_eval(A, B, C, D, roots[i])) < 0.00001) {
            *solution = roots[i];
            return 1;
        }
    return 0;
}

static inline double d_interp(double a, double b, double t) { return a + (b - a) * t; }

/* SkChopMonoCubicAtX/Y: the cubic chopped where it meets x = v (axis 0) or y = v (axis 1),
 * found and cut in double (SkBezierCubic::Subdivide) */
static int chop_mono_cubic_exact(const float *src, float v, float *dst, int axis) {
    double co[8], t = 0, out[14];
    for (int i = 0; i < 8; i++) co[i] = src[i];
    if (!first_axis_intersection(co, axis, v, &t)) return 0;
    for (int k = 0; k < 2; k++) {
        double p01 = d_interp(co[k], co[2 + k], t), p12 = d_interp(co[2 + k], co[4 + k], t), p23 = d_interp(co[4 + k], co[6 + k], t);
        out[k] = co[k];
        out[12 + k] = co[6 + k];
        out[2 + k] = p01;
        out[10 + k] = p23;
        out[4 + k] = d_interp(p01, p12, t);
        out[8 + k] = d_interp(p12, p23, t);
        out[6 + k] = d_interp(out[4 + k], out[8 + k], t);
    }
    for (int i = 0; i < 14; i++) dst[i] = (float)out[i];
    return 1;
}

/* mono_cubic_closestT: a binary search for where one coordinate (stride 2) of a monotonic cubic
 * comes nearest x */
static float mono_cubic_closest_t(const float *src, float x) {
    float t = 0.5f, last_t, best_t = 0, step = 0.25f;
    float D = src[0];
    float A = src[6] + 3 * (src[2] - src[4]) - D;
    float B = 3 * (src[4] - src[2] - src[2] + D);
    float C = 3 * (src[2] - D);
    x -= D;
    float closest = FLT_MAX;
    do {
        float loc = ((A * t + B) * t + C) * t;
        float dist = fabsf(loc - x);
        if (closest > dist) {
            closest = dist;
            best_t = t;
        }
        last_t = t;
        t += loc < x ? step : -step;
        step *= 0.5f;
    } while (closest > 0.25f && last_t != t);
    return best_t;
}

static void chop_mono_cubic_at(const float *src, float v, float *dst, int axis) {
    if (chop_mono_cubic_exact(src, v, dst, axis)) return;
    chop_cubic_at(src, dst, mono_cubic_closest_t(src + axis, v));
}

/* SkLineClipper */

static float pin_unsorted(float v, float a, float b) {
    if (b < a) {
        float t = a;
        a = b;
        b = t;
    }
    return v < a ? a : v > b ? b : v;
}

static double pin_unsorted_d(double v, double a, double b) {
    if (b < a) {
        double t = a;
        a = b;
        b = t;
    }
    return v < a ? a : v > b ? b : v;
}

static inline int f_nearly_zero(float x) { return fabsf(x) <= 1.0f / (1 << 12); }
static inline float f_midpoint(float a, float b) { return (float)(0.5 * ((double)a + b)); }

/* x where the line s (x0 y0 x1 y1) crosses y = Y */
static float sect_with_horizontal(const float *s, float Y) {
    float dy = s[3] - s[1];
    if (f_nearly_zero(dy)) return f_midpoint(s[0], s[2]);
    double X0 = s[0], Y0 = s[1], X1 = s[2], Y1 = s[3];
    double result = X0 + ((double)Y - Y0) * (X1 - X0) / (Y1 - Y0);
    return (float)pin_unsorted_d(result, X0, X1);
}

/* y where the line s crosses x = X, kept within the line's ys */
static float sect_clamp_with_vertical(const float *s, float X) {
    float y, dx = s[2] - s[0];
    if (f_nearly_zero(dx)) y = f_midpoint(s[1], s[3]);
    else {
        double X0 = s[0], Y0 = s[1], X1 = s[2], Y1 = s[3];
        y = (float)(Y0 + ((double)X - X0) * (Y1 - Y0) / (X1 - X0));
    }
    return pin_unsorted(y, s[1], s[3]);
}

/* y where the line s crosses x = X (not kept within the line's ys) */
static float sect_with_vertical(const float *s, float X) {
    float dx = s[2] - s[0];
    if (f_nearly_zero(dx)) return f_midpoint(s[1], s[3]);
    double X0 = s[0], Y0 = s[1], X1 = s[2], Y1 = s[3];
    return (float)(Y0 + ((double)X - X0) * (Y1 - Y0) / (X1 - X0));
}

static inline int nested_lt(float a, float b, float dim) { return a <= b && (a < b || dim > 0); }

int aaa_intersect_line(const float src[4], const float c[4], float dst[4]) {
    float l = fminf(src[0], src[2]), t = fminf(src[1], src[3]), r = fmaxf(src[0], src[2]), b = fmaxf(src[1], src[3]);
    if (c[0] <= l && c[1] <= t && c[2] >= r && c[3] >= b) { /* containsNoEmptyCheck */
        if (dst != src) memcpy(dst, src, 4 * sizeof(float));
        return 1;
    }
    /* no overlap, an edge shared only by a line along it */
    if (nested_lt(r, c[0], r - l) || nested_lt(c[2], l, r - l) || nested_lt(b, c[1], b - t) || nested_lt(c[3], t, b - t)) return 0;
    float tmp[4];
    memcpy(tmp, src, sizeof tmp);
    int i0 = src[1] < src[3] ? 0 : 1, i1 = 1 - i0;
    if (tmp[2 * i0 + 1] < c[1]) {
        tmp[2 * i0] = sect_with_horizontal(src, c[1]);
        tmp[2 * i0 + 1] = c[1];
    }
    if (tmp[2 * i1 + 1] > c[3]) {
        tmp[2 * i1] = sect_with_horizontal(src, c[3]);
        tmp[2 * i1 + 1] = c[3];
    }
    i0 = tmp[0] < tmp[2] ? 0 : 1;
    i1 = 1 - i0;
    if (tmp[2 * i1] <= c[0] || tmp[2 * i0] >= c[2]) { /* outside in x after the cut, unless along an edge */
        if (tmp[0] != tmp[2] || tmp[0] < c[0] || tmp[0] > c[2]) return 0;
    }
    if (tmp[2 * i0] < c[0]) {
        float y = sect_with_vertical(tmp, c[0]);
        tmp[2 * i0] = c[0];
        tmp[2 * i0 + 1] = y;
    }
    if (tmp[2 * i1] > c[2]) {
        float y = sect_with_vertical(tmp, c[2]);
        tmp[2 * i1] = c[2];
        tmp[2 * i1 + 1] = y;
    }
    memcpy(dst, tmp, sizeof tmp);
    return 1;
}

/* SkLineClipper::ClipLine: the line pts (x0 y0 x1 y1) cut to clip c (left top right bottom) as a
 * run of 1 to 3 lines whose points (count + 1 of them) go to lines; the count, 0 when nothing is
 * left. What lies left of the clip becomes a vertical line on its left edge, and so on the
 * right unless cull_right. */
static int clip_line(const float *pts, const float *c, float *lines, int cull_right) {
    int i0, i1;
    if (pts[1] < pts[3]) {
        i0 = 0;
        i1 = 1;
    } else {
        i0 = 1;
        i1 = 0;
    }
    if (pts[2 * i1 + 1] <= c[1]) return 0; /* above the clip */
    if (pts[2 * i0 + 1] >= c[3]) return 0; /* below */
    float tmp[4];
    memcpy(tmp, pts, sizeof tmp);
    if (pts[2 * i0 + 1] < c[1]) {
        tmp[2 * i0] = sect_with_horizontal(pts, c[1]);
        tmp[2 * i0 + 1] = c[1];
    }
    if (tmp[2 * i1 + 1] > c[3]) {
        tmp[2 * i1] = sect_with_horizontal(pts, c[3]);
        tmp[2 * i1 + 1] = c[3];
    }
    float store[8], *result;
    int count = 1, reverse;
    if (pts[0] < pts[2]) {
        i0 = 0;
        i1 = 1;
        reverse = 0;
    } else {
        i0 = 1;
        i1 = 0;
        reverse = 1;
    }
    if (tmp[2 * i1] <= c[0]) { /* wholly to the left */
        tmp[0] = tmp[2] = c[0];
        result = tmp;
        reverse = 0;
    } else if (tmp[2 * i0] >= c[2]) { /* wholly to the right */
        if (cull_right) return 0;
        tmp[0] = tmp[2] = c[2];
        result = tmp;
        reverse = 0;
    } else {
        float *r = result = store;
        if (tmp[2 * i0] < c[0]) {
            r[0] = c[0];
            r[1] = tmp[2 * i0 + 1];
            r += 2;
            r[0] = c[0];
            r[1] = sect_clamp_with_vertical(tmp, c[0]);
        } else {
            r[0] = tmp[2 * i0];
            r[1] = tmp[2 * i0 + 1];
        }
        r += 2;
        if (tmp[2 * i1] > c[2]) {
            r[0] = c[2];
            r[1] = sect_clamp_with_vertical(tmp, c[2]);
            r += 2;
            r[0] = c[2];
            r[1] = tmp[2 * i1 + 1];
        } else {
            r[0] = tmp[2 * i1];
            r[1] = tmp[2 * i1 + 1];
        }
        count = (int)((r - result) / 2);
    }
    if (reverse) {
        for (int i = 0; i <= count; i++) {
            lines[2 * (count - i)] = result[2 * i];
            lines[2 * (count - i) + 1] = result[2 * i + 1];
        }
    } else {
        memcpy(lines, result, sizeof(float) * 2 * (size_t)(count + 1));
    }
    return count;
}

/* SkEdgeClipper: each piece of a segment cut to the clip goes straight to the builder, in the
 * order Skia hands them over */
typedef struct {
    builder *b;
    float c[4]; /* left top right bottom */
    int cull_right;
    int nonfinite; /* a piece came out not finite: Skia then builds no edges at all */
} eclip;

static int all_finite(const float *p, int n) {
    for (int i = 0; i < n; i++)
        if (!isfinite(p[i])) return 0;
    return 1;
}

static void ec_line(eclip *E, const float *p0, const float *p1) {
    float p[4] = {p0[0], p0[1], p1[0], p1[1]};
    if (E->nonfinite || !all_finite(p, 4)) {
        E->nonfinite = 1;
        return;
    }
    add_line(E->b, p, p + 2);
}

static void ec_vline(eclip *E, float x, float y0, float y1, int reverse) {
    float p[4] = {x, reverse ? y1 : y0, x, reverse ? y0 : y1};
    ec_line(E, p, p + 2);
}

static void ec_quad(eclip *E, const float *q, int reverse) {
    float p[6];
    memcpy(p, q, sizeof p);
    if (reverse) {
        p[0] = q[4];
        p[1] = q[5];
        p[4] = q[0];
        p[5] = q[1];
    }
    if (E->nonfinite || !all_finite(p, 6)) {
        E->nonfinite = 1;
        return;
    }
    add_quad_sized(E->b, p, 0);
}

static void ec_cubic(eclip *E, const float *q, int reverse) {
    float p[8];
    for (int i = 0; i < 4; i++) {
        int j = reverse ? 3 - i : i;
        p[2 * i] = q[2 * j];
        p[2 * i + 1] = q[2 * j + 1];
    }
    if (E->nonfinite || !all_finite(p, 8)) {
        E->nonfinite = 1;
        return;
    }
    add_cubic_sized(E->b, p, 0);
}

static void ec_clip_line(eclip *E, const float *p0, const float *p1) {
    float pts[4] = {p0[0], p0[1], p1[0], p1[1]}, lines[8];
    int n = clip_line(pts, E->c, lines, E->cull_right);
    for (int i = 0; i < n; i++) ec_line(E, lines + 2 * i, lines + 2 * i + 2);
}

/* the points (stride 2) in increasing y; 1 when that reversed them */
static int sort_increasing_y(float *dst, const float *src, int count) {
    if (src[1] > src[2 * (count - 1) + 1]) {
        for (int i = 0; i < count; i++) {
            dst[2 * i] = src[2 * (count - 1 - i)];
            dst[2 * i + 1] = src[2 * (count - 1 - i) + 1];
        }
        return 1;
    }
    memcpy(dst, src, sizeof(float) * 2 * (size_t)count);
    return 0;
}

/* chopMonoQuadAt: where a monotonic quad coordinate c0 c1 c2 reaches target */
static int chop_mono_quad_at(float c0, float c1, float c2, float target, float *t) {
    float A = c0 - c1 - c1 + c2, B = 2 * (c1 - c0), C = c0 - target, roots[2];
    if (find_unit_quad_roots(A, B, C, roots)) {
        *t = roots[0];
        return 1;
    }
    return 0;
}

/* chop_quad_in_Y: pts (monotonic, increasing y) cut to the clip's top and bottom in place */
static void chop_quad_in_y(float *pts, const float *c) {
    float t, tmp[10];
    if (pts[1] < c[1]) {
        if (chop_mono_quad_at(pts[1], pts[3], pts[5], c[1], &t)) {
            chop_quad_at(pts, tmp, t);
            tmp[5] = c[1];
            if (tmp[7] < c[1]) tmp[7] = c[1];
            memcpy(pts, tmp + 4, 4 * sizeof(float));
        } else {
            for (int i = 0; i < 3; i++)
                if (pts[2 * i + 1] < c[1]) pts[2 * i + 1] = c[1];
        }
    }
    if (pts[5] > c[3]) {
        if (chop_mono_quad_at(pts[1], pts[3], pts[5], c[3], &t)) {
            chop_quad_at(pts, tmp, t);
            if (tmp[3] > c[3]) tmp[3] = c[3];
            tmp[5] = c[3];
            memcpy(pts + 2, tmp + 2, 4 * sizeof(float));
        } else {
            for (int i = 0; i < 3; i++)
                if (pts[2 * i + 1] > c[3]) pts[2 * i + 1] = c[3];
        }
    }
}

/* SkEdgeClipper::clipMonoQuad: a quad monotonic in x and y */
static void clip_mono_quad(eclip *E, const float *src) {
    const float *c = E->c;
    float pts[6];
    int reverse = sort_increasing_y(pts, src, 3);
    if (pts[5] <= c[1] || pts[1] >= c[3]) return; /* wholly above or below */
    chop_quad_in_y(pts, c);
    if (pts[0] > pts[4]) {
        float x = pts[0], y = pts[1];
        pts[0] = pts[4];
        pts[1] = pts[5];
        pts[4] = x;
        pts[5] = y;
        reverse = !reverse;
    }
    if (pts[4] <= c[0]) { /* wholly to the left */
        ec_vline(E, c[0], pts[1], pts[5], reverse);
        return;
    }
    if (pts[0] >= c[2]) { /* wholly to the right */
        if (!E->cull_right) ec_vline(E, c[2], pts[1], pts[5], reverse);
        return;
    }
    float t, tmp[10];
    if (pts[0] < c[0]) { /* partly to the left */
        if (chop_mono_quad_at(pts[0], pts[2], pts[4], c[0], &t)) {
            chop_quad_at(pts, tmp, t);
            ec_vline(E, c[0], tmp[1], tmp[5], reverse);
            tmp[4] = c[0];
            if (tmp[6] < c[0]) tmp[6] = c[0];
            memcpy(pts, tmp + 4, 4 * sizeof(float));
        } else {
            ec_vline(E, c[0], pts[1], pts[5], reverse);
            return;
        }
    }
    if (pts[4] > c[2]) { /* partly to the right */
        if (chop_mono_quad_at(pts[0], pts[2], pts[4], c[2], &t)) {
            chop_quad_at(pts, tmp, t);
            if (tmp[2] > c[2]) tmp[2] = c[2];
            tmp[4] = c[2];
            ec_quad(E, tmp, reverse);
            ec_vline(E, c[2], tmp[5], tmp[9], reverse);
        } else {
            if (c[2] < pts[2]) pts[2] = c[2];
            if (c[2] < pts[4]) pts[4] = c[2];
            ec_quad(E, pts, reverse);
        }
    } else {
        ec_quad(E, pts, reverse);
    }
}

/* the y range of n points; empty (0, 0) when one is not finite (SkRect::BoundsOrEmpty) */
static void y_bounds(const float *p, int n, float *top, float *bot) {
    float t = p[1], b = p[1];
    for (int i = 0; i < n; i++) {
        if (!isfinite(p[2 * i]) || !isfinite(p[2 * i + 1])) {
            *top = *bot = 0;
            return;
        }
        t = fminf(t, p[2 * i + 1]);
        b = fmaxf(b, p[2 * i + 1]);
    }
    *top = t;
    *bot = b;
}

/* SkEdgeClipper::clipQuad */
static void clip_quad(eclip *E, const float *src) {
    float top, bot;
    y_bounds(src, 3, &top, &bot);
    if (top >= E->c[3] || bot <= E->c[1]) return;
    float mono_y[10];
    int ny = chop_quad_at_extrema(src, mono_y, 1);
    for (int y = 0; y <= ny; y++) {
        float mono_x[10];
        int nx = chop_quad_at_extrema(mono_y + 4 * y, mono_x, 0);
        for (int x = 0; x <= nx; x++) clip_mono_quad(E, mono_x + 4 * x);
    }
}

/* chop_cubic_in_Y: pts (monotonic, increasing y) cut to the clip's top and bottom in place */
static void chop_cubic_in_y(float *pts, const float *c) {
    if (pts[1] < c[1]) {
        float tmp[14];
        chop_mono_cubic_at(pts, c[1], tmp, 1);
        /* a poor chop of a cubic with a large range leaves the lower piece partly above: chop
         * that piece again */
        if (tmp[7] < c[1] && tmp[9] < c[1] && tmp[11] < c[1]) {
            float tmp2[8];
            memcpy(tmp2, tmp + 6, sizeof tmp2);
            chop_mono_cubic_at(tmp2, c[1], tmp, 1);
        }
        tmp[7] = c[1];
        if (tmp[9] < c[1]) tmp[9] = c[1];
        memcpy(pts, tmp + 6, 6 * sizeof(float));
    }
    if (pts[7] > c[3]) {
        float tmp[14];
        chop_mono_cubic_at(pts, c[3], tmp, 1);
        tmp[7] = c[3];
        if (tmp[5] > c[3]) tmp[5] = c[3];
        memcpy(pts + 2, tmp + 2, 6 * sizeof(float));
    }
}

/* SkEdgeClipper::clipMonoCubic: a cubic monotonic in x and y */
static void clip_mono_cubic(eclip *E, const float *src) {
    const float *c = E->c;
    float pts[8];
    int reverse = sort_increasing_y(pts, src, 4);
    if (pts[7] <= c[1] || pts[1] >= c[3]) return; /* wholly above or below */
    chop_cubic_in_y(pts, c);
    if (pts[0] > pts[6]) {
        for (int k = 0; k < 2; k++) {
            float t = pts[k];
            pts[k] = pts[6 + k];
            pts[6 + k] = t;
            t = pts[2 + k];
            pts[2 + k] = pts[4 + k];
            pts[4 + k] = t;
        }
        reverse = !reverse;
    }
    if (pts[6] <= c[0]) { /* wholly to the left */
        ec_vline(E, c[0], pts[1], pts[7], reverse);
        return;
    }
    if (pts[0] >= c[2]) { /* wholly to the right */
        if (!E->cull_right) ec_vline(E, c[2], pts[1], pts[7], reverse);
        return;
    }
    if (pts[0] < c[0]) { /* partly to the left */
        float tmp[14];
        chop_mono_cubic_at(pts, c[0], tmp, 0);
        ec_vline(E, c[0], tmp[1], tmp[7], reverse);
        tmp[6] = c[0];
        if (tmp[8] < c[0]) tmp[8] = c[0];
        memcpy(pts, tmp + 6, 6 * sizeof(float));
    }
    if (pts[6] > c[2]) { /* partly to the right */
        float tmp[14];
        chop_mono_cubic_at(pts, c[2], tmp, 0);
        tmp[6] = c[2];
        if (tmp[4] > c[2]) tmp[4] = c[2];
        ec_cubic(E, tmp, reverse);
        ec_vline(E, c[2], tmp[7], tmp[13], reverse);
    } else {
        ec_cubic(E, pts, reverse);
    }
}

/* SkEdgeClipper::clipCubic */
static void clip_cubic(eclip *E, const float *src) {
    float l = src[0], t = src[1], r = src[0], b = src[1];
    int finite = all_finite(src, 8);
    for (int i = 1; i < 4; i++) {
        l = fminf(l, src[2 * i]);
        r = fmaxf(r, src[2 * i]);
        t = fminf(t, src[2 * i + 1]);
        b = fmaxf(b, src[2 * i + 1]);
    }
    if (!finite) l = t = r = b = 0;
    if (!(b > E->c[1] && t < E->c[3])) return;
    const float limit = (float)(1 << 22);
    if (l < -limit || t < -limit || r > limit || b > limit) { /* too big for float: a line */
        ec_clip_line(E, src, src + 6);
        return;
    }
    float mono_y[20];
    int ny = chop_cubic_at_extrema(src, mono_y, 1);
    for (int y = 0; y <= ny; y++) {
        float mono_x[20];
        int nx = chop_cubic_at_extrema(mono_y + 6 * y, mono_x, 0);
        for (int x = 0; x <= nx; x++) clip_mono_cubic(E, mono_x + 6 * x);
    }
}

/* SkEdgeBuilder::build over SkPathEdgeIter: every contour closed by a line. With a clipper E
 * (the path is not within the device) each segment is cut to the device first, as
 * SkEdgeClipper::ClipPath cuts it; without, quads and cubics are chopped where they turn in y. */
static void build_edges(builder *b, const aaa_path *P, eclip *E) {
    const float *pt = P->pt, *move = NULL;
    int pi = 0, wi = 0, need_close = 0;
    float last[2] = {0, 0};
    for (int i = 0; i <= P->nv; i++) {
        int v = i < P->nv ? P->vb[i] : AAA_MOVE;
        if (v == AAA_MOVE || v == AAA_CLOSE) {
            if (need_close && move) {
                if (E) ec_clip_line(E, last, move);
                else add_line(b, last, move);
            }
            need_close = 0;
            if (v == AAA_MOVE && i < P->nv) {
                move = pt + 2 * pi;
                pi++;
            }
            continue;
        }
        const float *s = pt + 2 * (pi - 1); /* the segment's start */
        int n = verb_pts(v);
        float seg[8];
        memcpy(seg, s, sizeof(float) * 2 * (size_t)(n + 1));
        pi += n;
        if (v == AAA_LINE) {
            if (E) ec_clip_line(E, seg, seg + 2);
            else add_line(b, seg, seg + 2);
        } else if (v == AAA_QUAD) {
            if (E) clip_quad(E, seg);
            else handle_quad(b, seg);
        } else if (v == AAA_CONIC) {
            float q[2 * 65];
            int nq = conic_to_quads(seg, P->wt[wi++], 0.25f, q);
            for (int k = 0; k < nq; k++) {
                if (E) clip_quad(E, q + 4 * k);
                else handle_quad(b, q + 4 * k);
            }
        } else if (v == AAA_CUBIC) {
            if (E) clip_cubic(E, seg);
            else {
                float mono[20];
                int n2 = chop_cubic_at_y_extrema(seg, mono);
                for (int k = 0; k <= n2; k++) add_cubic_sized(b, mono + 6 * k, 0);
            }
        }
        last[0] = seg[2 * n];
        last[1] = seg[2 * n + 1];
        need_close = 1;
    }
}

/* ------------------------------------------------------------------ blitters */

/* the real blitter: blends at once, within the clip and the caller's window */
typedef struct {
    const aaa_blitter *B;
    int x0, x1, y0, y1; /* the clip met with the caller's window */
    int wrapped;        /* the path is cut by the clip's sides: Skia wraps its blitter in an
                         * SkRectClipBlitter, which has no blitAntiH2 of its own */
    uint8_t *ones;      /* a row of 255 */
    int nones;
} real_t;

/* the clip met with the caller's window, in device pixels */
static void real_window(real_t *R, const int clip[4], const aaa_blitter *Bl) {
    int xa = Bl->xa - Bl->ox, xb = Bl->xb - Bl->ox, ya = Bl->ya - Bl->oy, yb = Bl->yb - Bl->oy;
    R->B = Bl;
    R->x0 = clip[0] > xa ? clip[0] : xa;
    R->x1 = clip[2] < xb ? clip[2] : xb;
    R->y0 = clip[1] > ya ? clip[1] : ya;
    R->y1 = clip[3] < yb ? clip[3] : yb;
}

static void real_blit(const real_t *R, int y, int x, int n, const uint8_t *a, int kind) {
    if (y < R->y0 || y >= R->y1 || n <= 0) return;
    if (x < R->x0) {
        int d = R->x0 - x;
        if (d >= n) return;
        a += d;
        n -= d;
        x = R->x0;
    }
    if (x + n > R->x1) n = R->x1 - x;
    if (n <= 0) return;
    R->B->blit(R->B->ctx, y + R->B->oy, x + R->B->ox, n, a, kind);
}

/* blitAntiH, blitV: a row of coverage */
static void real_row(const real_t *R, int y, int x, int n, const uint8_t *a) { real_blit(R, y, x, n, a, AAA_RUN); }

static void real_h(const real_t *R, int x, int y, int w) {
    if (w <= 0 || y < R->y0 || y >= R->y1) return;
    int a = x < R->x0 ? R->x0 : x, b = x + w > R->x1 ? R->x1 : x + w;
    while (a < b) {
        int n = b - a < R->nones ? b - a : R->nones;
        R->B->blit(R->B->ctx, y + R->B->oy, a + R->B->ox, n, R->ones, AAA_RUN);
        a += n;
    }
}

/* a row of one alpha (call_hline_blitter) */
static void real_hline(const real_t *R, int x, int y, int w, SkAlpha alpha) {
    if (w <= 0 || y < R->y0 || y >= R->y1) return;
    uint8_t buf[256];
    memset(buf, alpha, sizeof buf);
    while (w > 0) {
        int n = w < 256 ? w : 256;
        real_row(R, y, x, n, buf);
        x += n;
        w -= n;
    }
}

static void real_v(const real_t *R, int x, int y, int h, SkAlpha alpha) {
    for (int i = 0; i < h; i++) real_row(R, y + i, x, 1, &alpha);
}

static void real_rect(const real_t *R, int x, int y, int w, int h) {
    for (int i = 0; i < h; i++) real_h(R, x, y + i, w);
}

static void real_anti_rect(const real_t *R, int x, int y, int w, int h, SkAlpha la, SkAlpha ra) {
    if (la > 0) real_v(R, x, y, h, la);
    x++;
    if (w > 0) {
        real_rect(R, x, y, w, h);
        x += w;
    }
    if (ra > 0) real_v(R, x, y, h, ra);
}

/* blitAntiH2; through an SkRectClipBlitter, SkBlitter's own: a run of the two */
static void real_anti_h2(const real_t *R, int x, int y, SkAlpha a0, SkAlpha a1) {
    uint8_t a[2] = {a0, a1};
    real_blit(R, y, x, 2, a, R->wrapped ? AAA_RUN : AAA_PAIR);
}

enum { MODE_MASK, MODE_RLE, MODE_SAFE_RLE };

/* the additive blitter: a mask (MaskAdditiveBlitter) or one row of runs
 * (RunBasedAdditiveBlitter, or SafeRLEAdditiveBlitter which clamps instead of wrapping) */
typedef struct {
    int mode;
    real_t *real;
    /* mask */
    uint8_t *store; /* the mask is store + 1, rows of width bytes */
    int mleft, mtop, mwidth, mheight;
    int clip[4]; /* the mask's clip: ir met with the device */
    int row_y;
    uint8_t *row;
    /* runs */
    int left, width, top, cur_y;
    uint8_t *alpha;
    int dirty;
} addb;

static inline SkAlpha catch_overflow(int a) { return (SkAlpha)(a - (a >> 8)); }

static inline void add_alpha(SkAlpha *a, SkAlpha delta) { *a = catch_overflow(*a + delta); }

static inline void safely_add_alpha(SkAlpha *a, SkAlpha delta) {
    int v = *a + delta;
    *a = (SkAlpha)(v > 255 ? 255 : v);
}

static uint8_t *mask_row(addb *A, int y) {
    if (y != A->row_y) {
        A->row_y = y;
        A->row = A->store + (1 + (ptrdiff_t)(y - A->mtop) * A->mwidth - A->mleft);
    }
    return A->row;
}

static inline SkAlpha snap_alpha(SkAlpha a) { return a > 247 ? 0xFF : a < 8 ? 0 : a; }

static void rle_flush(addb *A) {
    if (A->cur_y >= A->top) {
        if (A->dirty) {
            for (int i = 0; i < A->width; i++) A->alpha[i] = snap_alpha(A->alpha[i]);
            real_row(A->real, A->cur_y, A->left, A->width, A->alpha);
            memset(A->alpha, 0, (size_t)A->width);
            A->dirty = 0;
        }
        A->cur_y = A->top - 1;
    }
}

static inline void rle_check_y(addb *A, int y) {
    if (y != A->cur_y) {
        rle_flush(A);
        A->cur_y = y;
    }
}

static inline void rle_add(addb *A, int x, SkAlpha a) {
    if (A->mode == MODE_SAFE_RLE) safely_add_alpha(&A->alpha[x], a);
    else add_alpha(&A->alpha[x], a);
    A->dirty = 1;
}

/* blitAntiH(x, y, alpha) */
static void add_h1(addb *A, int x, int y, SkAlpha a) {
    if (A->mode == MODE_MASK) {
        add_alpha(&mask_row(A, y)[x], a);
        return;
    }
    rle_check_y(A, y);
    x -= A->left;
    if (x >= 0 && x + 1 <= A->width) rle_add(A, x, a);
}

/* blitAntiH(x, y, width, alpha) */
static void add_hn(addb *A, int x, int y, int width, SkAlpha a) {
    if (A->mode == MODE_MASK) {
        uint8_t *row = mask_row(A, y);
        for (int i = 0; i < width; ++i) add_alpha(&row[x + i], a);
        return;
    }
    rle_check_y(A, y);
    x -= A->left;
    if (x < 0) {
        width += x;
        x = 0;
    }
    if (width > A->width - x) width = A->width - x;
    if (width <= 0) return;
    for (int i = 0; i < width; i++) rle_add(A, x + i, a);
}

/* blitAntiH(x, y, alphas, len) */
static void add_row(addb *A, int x, int y, const SkAlpha *aa, int len) {
    rle_check_y(A, y);
    x -= A->left;
    if (x < 0) {
        len += x;
        aa -= x;
        x = 0;
    }
    if (len > A->width - x) len = A->width - x;
    for (int i = 0; i < len; i++) rle_add(A, x + i, aa[i]);
}

static void flush_if_y_changed(addb *A, SkFixed y, SkFixed next_y) {
    if (A->mode != MODE_MASK && floor_int(y) != floor_int(next_y)) rle_flush(A);
}

/* getRealBlitter(): the mask itself when there is one (writes set the alpha) */
static void rb_v(addb *A, int x, int y, int h, SkAlpha a) {
    if (A->mode != MODE_MASK) {
        real_v(A->real, x, y, h, a);
        return;
    }
    if (a == 0) return;
    for (int i = 0; i < h; i++) mask_row(A, y + i)[x] = a;
}

static void rb_rect(addb *A, int x, int y, int w, int h) {
    if (A->mode != MODE_MASK) {
        real_rect(A->real, x, y, w, h);
        return;
    }
    for (int i = 0; i < h; i++) memset(mask_row(A, y + i) + x, 0xFF, (size_t)(w > 0 ? w : 0));
}

static void rb_anti_rect(addb *A, int x, int y, int w, int h, SkAlpha la, SkAlpha ra) {
    if (A->mode != MODE_MASK) {
        real_anti_rect(A->real, x, y, w, h, la, ra);
        return;
    }
    rb_v(A, x, y, h, la);
    rb_v(A, x + 1 + w, y, h, ra);
    rb_rect(A, x + 1, y, w, h);
}

/* ------------------------------------------------------------------ the AAA blits */

static inline SkAlpha trapezoid_to_alpha(SkFixed l1, SkFixed l2) {
    SkFixed area = (l1 + l2) / 2;
    return (SkAlpha)(area >> 8);
}

static inline SkAlpha partial_triangle_to_alpha(SkFixed a, SkFixed b) {
    SkFixed area = (a >> 11) * (a >> 11) * (b >> 11);
    return (SkAlpha)((area >> 8) & 0xFF);
}

static inline SkAlpha partial_alpha_h(SkAlpha alpha, SkFixed partial_height) {
    return (SkAlpha)((alpha * partial_height + SK_FixedHalf) >> 16);
}

static inline SkAlpha partial_alpha_a(SkAlpha alpha, SkAlpha full) { return (SkAlpha)((alpha * full) >> 8); }

static inline SkAlpha fixed_to_alpha(SkFixed f) { return partial_alpha_h(0xFF, f); }

static SkFixed approximate_intersection(SkFixed l1, SkFixed r1, SkFixed l2, SkFixed r2) {
    if (l1 > r1) {
        SkFixed t = l1;
        l1 = r1;
        r1 = t;
    }
    if (l2 > r2) {
        SkFixed t = l2;
        l2 = r2;
        r2 = t;
    }
    return ((l1 > l2 ? l1 : l2) + (r1 < r2 ? r1 : r2)) / 2;
}

static void compute_alpha_above_line(SkAlpha *alphas, SkFixed l, SkFixed r, SkFixed dY, SkAlpha full) {
    int R = ceil_int(r);
    if (R == 0) return;
    if (R == 1) {
        alphas[0] = partial_alpha_a((SkAlpha)((shl(R, 17) - l - r) >> 9), full);
        return;
    }
    SkFixed first = SK_Fixed1 - l, last = r - shl(R - 1, 16), first_h = fixed_mul(first, dY);
    alphas[0] = (SkAlpha)(fixed_mul(first, first_h) >> 9);
    SkFixed alpha16 = sat_add(first_h, dY >> 1);
    for (int i = 1; i < R - 1; ++i) {
        alphas[i] = (SkAlpha)(alpha16 >> 8);
        alpha16 = sat_add(alpha16, dY);
    }
    alphas[R - 1] = (SkAlpha)(full - partial_triangle_to_alpha(last, dY));
}

static void compute_alpha_below_line(SkAlpha *alphas, SkFixed l, SkFixed r, SkFixed dY, SkAlpha full) {
    int R = ceil_int(r);
    if (R == 0) return;
    if (R == 1) {
        alphas[0] = partial_alpha_a(trapezoid_to_alpha(l, r), full);
        return;
    }
    SkFixed first = SK_Fixed1 - l, last = r - shl(R - 1, 16), last_h = fixed_mul(last, dY);
    alphas[R - 1] = (SkAlpha)(fixed_mul(last, last_h) >> 9);
    SkFixed alpha16 = sat_add(last_h, dY >> 1);
    for (int i = R - 2; i > 0; i--) {
        alphas[i] = (SkAlpha)((alpha16 >> 8) & 0xFF);
        alpha16 = sat_add(alpha16, dY);
    }
    alphas[0] = (SkAlpha)(full - partial_triangle_to_alpha(first, dY));
}

static void blit_single_alpha(addb *A, int y, int x, SkAlpha alpha, SkAlpha full, SkAlpha *mask_row_p, int no_real) {
    if (mask_row_p) {
        if (full == 0xFF && !no_real) mask_row_p[x] = alpha;
        else safely_add_alpha(&mask_row_p[x], partial_alpha_a(alpha, full));
    } else {
        if (full == 0xFF && !no_real) real_v(A->real, x, y, 1, alpha);
        else add_h1(A, x, y, partial_alpha_a(alpha, full));
    }
}

static void blit_two_alphas(addb *A, int y, int x, SkAlpha a1, SkAlpha a2, SkAlpha full, SkAlpha *mask_row_p, int no_real) {
    if (mask_row_p) {
        safely_add_alpha(&mask_row_p[x], a1);
        safely_add_alpha(&mask_row_p[x + 1], a2);
    } else {
        if (full == 0xFF && !no_real) real_anti_h2(A->real, x, y, a1, a2);
        else {
            add_h1(A, x, y, a1);
            add_h1(A, x + 1, y, a2);
        }
    }
}

static void blit_full_alpha(addb *A, int y, int x, int len, SkAlpha full, SkAlpha *mask_row_p, int no_real) {
    if (mask_row_p) {
        for (int i = 0; i < len; ++i) safely_add_alpha(&mask_row_p[x + i], full);
    } else {
        if (full == 0xFF && !no_real) real_h(A->real, x, y, len);
        else add_hn(A, x, y, len, full);
    }
}

static void blit_aaa_trapezoid_row(addb *A, int y, SkFixed ul, SkFixed ur, SkFixed ll, SkFixed lr, SkFixed lDY, SkFixed rDY, SkAlpha full,
                                   SkAlpha *mask_row_p, int no_real) {
    int L = floor_int(ul), R = ceil_int(lr), len = R - L;
    if (len == 1) {
        SkAlpha alpha = trapezoid_to_alpha(ur - ul, lr - ll);
        blit_single_alpha(A, y, L, alpha, full, mask_row_p, no_real);
        return;
    }
    if (len <= 0) return;
    SkAlpha quick[2 * 32], *alphas = len <= 31 ? quick : malloc((size_t)(len + 1) * 2);
    if (!alphas) return;
    SkAlpha *temp = alphas + len + 1;
    for (int i = 0; i < len; ++i) alphas[i] = full;
    int uL = floor_int(ul), lL = ceil_int(ll);
    if (uL + 2 == lL) {
        SkFixed first = int_to_fixed(uL) + SK_Fixed1 - ul, second = ll - ul - first;
        SkAlpha a1 = (SkAlpha)(full - partial_triangle_to_alpha(first, lDY)), a2 = partial_triangle_to_alpha(second, lDY);
        alphas[0] = alphas[0] > a1 ? (SkAlpha)(alphas[0] - a1) : 0;
        alphas[1] = alphas[1] > a2 ? (SkAlpha)(alphas[1] - a2) : 0;
    } else {
        compute_alpha_below_line(temp + uL - L, ul - int_to_fixed(uL), ll - int_to_fixed(uL), lDY, full);
        for (int i = uL; i < lL; ++i) {
            if (alphas[i - L] > temp[i - L]) alphas[i - L] = (SkAlpha)(alphas[i - L] - temp[i - L]);
            else alphas[i - L] = 0;
        }
    }
    int uR = floor_int(ur), lR = ceil_int(lr);
    if (uR + 2 == lR) {
        SkFixed first = int_to_fixed(uR) + SK_Fixed1 - ur, second = lr - ur - first;
        SkAlpha a1 = partial_triangle_to_alpha(first, rDY), a2 = (SkAlpha)(full - partial_triangle_to_alpha(second, rDY));
        alphas[len - 2] = alphas[len - 2] > a1 ? (SkAlpha)(alphas[len - 2] - a1) : 0;
        alphas[len - 1] = alphas[len - 1] > a2 ? (SkAlpha)(alphas[len - 1] - a2) : 0;
    } else {
        compute_alpha_above_line(temp + uR - L, ur - int_to_fixed(uR), lr - int_to_fixed(uR), rDY, full);
        for (int i = uR; i < lR; ++i) {
            if (alphas[i - L] > temp[i - L]) alphas[i - L] = (SkAlpha)(alphas[i - L] - temp[i - L]);
            else alphas[i - L] = 0;
        }
    }
    if (mask_row_p) {
        for (int i = 0; i < len; ++i) safely_add_alpha(&mask_row_p[L + i], alphas[i]);
    } else {
        if (full == 0xFF && !no_real) real_row(A->real, y, L, len, alphas);
        else add_row(A, L, y, alphas, len);
    }
    if (alphas != quick) free(alphas);
}

static void blit_trapezoid_row(addb *A, int y, SkFixed ul, SkFixed ur, SkFixed ll, SkFixed lr, SkFixed lDY, SkFixed rDY, SkAlpha full,
                               SkAlpha *mask_row_p, int no_real) {
    if (ul > ur) return;
    if (ll > lr) ll = lr = approximate_intersection(ul, ll, ur, lr);
    if (ul == ur && ll == lr) return;
    if (ul > ll) {
        SkFixed t = ul;
        ul = ll;
        ll = t;
    }
    if (ur > lr) {
        SkFixed t = ur;
        ur = lr;
        lr = t;
    }
    SkFixed join_left = ceil_fixed(ll), join_rite = floor_fixed(ur);
    if (join_left <= join_rite) {
        if (ul < join_left) {
            int len = ceil_int(join_left - ul);
            if (len == 1) {
                SkAlpha alpha = trapezoid_to_alpha(join_left - ul, join_left - ll);
                blit_single_alpha(A, y, ul >> 16, alpha, full, mask_row_p, no_real);
            } else if (len == 2) {
                SkFixed first = join_left - SK_Fixed1 - ul, second = ll - ul - first;
                SkAlpha a1 = partial_triangle_to_alpha(first, lDY), a2 = (SkAlpha)(full - partial_triangle_to_alpha(second, lDY));
                blit_two_alphas(A, y, ul >> 16, a1, a2, full, mask_row_p, no_real);
            } else {
                blit_aaa_trapezoid_row(A, y, ul, join_left, ll, join_left, lDY, SK_MaxS32, full, mask_row_p, no_real);
            }
        }
        if (join_left < join_rite)
            blit_full_alpha(A, y, floor_int(join_left), floor_int(join_rite - join_left), full, mask_row_p, no_real);
        if (lr > join_rite) {
            int len = ceil_int(lr - join_rite);
            if (len == 1) {
                SkAlpha alpha = trapezoid_to_alpha(ur - join_rite, lr - join_rite);
                blit_single_alpha(A, y, join_rite >> 16, alpha, full, mask_row_p, no_real);
            } else if (len == 2) {
                SkFixed first = join_rite + SK_Fixed1 - ur, second = lr - ur - first;
                SkAlpha a1 = (SkAlpha)(full - partial_triangle_to_alpha(first, rDY)), a2 = partial_triangle_to_alpha(second, rDY);
                blit_two_alphas(A, y, join_rite >> 16, a1, a2, full, mask_row_p, no_real);
            } else {
                blit_aaa_trapezoid_row(A, y, join_rite, ur, join_rite, lr, SK_MaxS32, rDY, full, mask_row_p, no_real);
            }
        }
    } else {
        blit_aaa_trapezoid_row(A, y, ul, ur, ll, lr, lDY, rDY, full, mask_row_p, no_real);
    }
}

/* ------------------------------------------------------------------ edge lists */

static int compare_edges(const aedge *a, const aedge *b) {
    if (a->upper_y != b->upper_y) return a->upper_y < b->upper_y;
    if (a->x != b->x) return a->x < b->x;
    return a->dx < b->dx;
}

/* SkTQSort: an introsort, insertion sort under 33 */
static void insertion_sort(aedge **left, int count) {
    aedge **right = left + count - 1;
    for (aedge **next = left + 1; next <= right; ++next) {
        if (!compare_edges(*next, *(next - 1))) continue;
        aedge *insert = *next, **hole = next;
        do {
            *hole = *(hole - 1);
            --hole;
        } while (left < hole && compare_edges(insert, *(hole - 1)));
        *hole = insert;
    }
}

static void heap_sift_down(aedge **array, size_t root, size_t bottom) {
    aedge *x = array[root - 1];
    size_t child = root << 1;
    while (child <= bottom) {
        if (child < bottom && compare_edges(array[child - 1], array[child])) ++child;
        if (compare_edges(x, array[child - 1])) {
            array[root - 1] = array[child - 1];
            root = child;
            child = root << 1;
        } else {
            break;
        }
    }
    array[root - 1] = x;
}

static void heap_sift_up(aedge **array, size_t root, size_t bottom) {
    aedge *x = array[root - 1];
    size_t start = root, j = root << 1;
    while (j <= bottom) {
        if (j < bottom && compare_edges(array[j - 1], array[j])) ++j;
        array[root - 1] = array[j - 1];
        root = j;
        j = root << 1;
    }
    j = root >> 1;
    while (j >= start) {
        if (compare_edges(array[j - 1], x)) {
            array[root - 1] = array[j - 1];
            root = j;
            j = root >> 1;
        } else {
            break;
        }
    }
    array[root - 1] = x;
}

static void heap_sort(aedge **array, size_t count) {
    for (size_t i = count >> 1; i > 0; --i) heap_sift_down(array, i, count);
    for (size_t i = count - 1; i > 0; --i) {
        aedge *t = array[0];
        array[0] = array[i];
        array[i] = t;
        heap_sift_up(array, 1, i);
    }
}

static aedge **partition(aedge **left, int count, aedge **pivot) {
    aedge **right = left + count - 1, *pv = *pivot, *t;
    *pivot = *right;
    *right = pv;
    aedge **np = left;
    while (left < right) {
        if (compare_edges(*left, pv)) {
            t = *left;
            *left = *np;
            *np = t;
            np += 1;
        }
        left += 1;
    }
    t = *np;
    *np = *right;
    *right = t;
    return np;
}

static void intro_sort(int depth, aedge **left, int count) {
    for (;;) {
        if (count <= 32) {
            if (count > 1) insertion_sort(left, count);
            return;
        }
        if (depth == 0) {
            heap_sort(left, (size_t)count);
            return;
        }
        --depth;
        aedge **middle = left + ((count - 1) >> 1), **pivot = partition(left, count, middle);
        int pc = (int)(pivot - left);
        intro_sort(depth, left, pc);
        left += pc + 1;
        count -= pc + 1;
    }
}

static void sort_edge_list(aedge **list, int n) {
    if (n <= 1) return;
    int depth = 2 * (32 - clz32((uint32_t)(n - 2))); /* 2 * SkNextLog2(n - 1) */
    intro_sort(depth, list, n);
}

static inline void remove_edge(aedge *e) {
    e->prev->next = e->next;
    e->next->prev = e->prev;
}

static inline void insert_edge_after(aedge *e, aedge *after) {
    e->prev = after;
    e->next = after->next;
    after->next->prev = e;
    after->next = e;
}

static void backward_insert_edge_based_on_x(aedge *e) {
    SkFixed x = e->x;
    aedge *prev = e->prev;
    while (prev->prev && prev->x > x) prev = prev->prev;
    if (prev->next != e) {
        remove_edge(e);
        insert_edge_after(e, prev);
    }
}

static aedge *backward_insert_start(aedge *prev, SkFixed x) {
    while (prev->prev && prev->x > x) prev = prev->prev;
    return prev;
}

static int is_smooth_enough1(const aedge *this_e, const aedge *next_e) {
    if (this_e->curve_count < 0) {
        int ddshift = this_e->curve_shift;
        return abs32(this_e->cdx) >> 1 >= abs32(this_e->cddx) >> ddshift && abs32(this_e->cdy) >> 1 >= abs32(this_e->cddy) >> ddshift &&
               (this_e->cdy - (this_e->cddy >> ddshift)) >> this_e->to_fixed_shift >= SK_Fixed1;
    }
    if (this_e->curve_count > 0) {
        return abs32(this_e->qdx) >> 1 >= abs32(this_e->qddx) && abs32(this_e->qdy) >> 1 >= abs32(this_e->qddy) &&
               (this_e->qdy - this_e->qddy) >> this_e->curve_shift >= SK_Fixed1;
    }
    return abs32(sat_sub(next_e->dx, this_e->dx)) <= SK_Fixed1 && next_e->lower_y - next_e->upper_y >= SK_Fixed1;
}

static int is_smooth_enough(const aedge *left_e, const aedge *rite_e, const aedge *curr_e, int stop_y) {
    if ((int64_t)curr_e->upper_y >= (int64_t)stop_y * 65536) return 0;
    if ((int64_t)left_e->lower_y + SK_Fixed1 < rite_e->lower_y) return is_smooth_enough1(left_e, curr_e);
    if ((int64_t)left_e->lower_y > (int64_t)rite_e->lower_y + SK_Fixed1) return is_smooth_enough1(rite_e, curr_e);
    const aedge *next_curr = curr_e->next;
    if ((int64_t)next_curr->upper_y >= (int64_t)stop_y * 65536) return 0;
    if (next_curr->upper_x < curr_e->upper_x) {
        const aedge *t = curr_e;
        curr_e = next_curr;
        next_curr = t;
    }
    return is_smooth_enough1(left_e, curr_e) && is_smooth_enough1(rite_e, next_curr);
}

static SkFixed clampf(SkFixed v, SkFixed lo, SkFixed hi) { return v < lo ? lo : v > hi ? hi : v; }

/* ------------------------------------------------------------------ the walks */

static void walk_convex_edges(aedge *prev_head, addb *A, int start_y, int stop_y, SkFixed left_bound, SkFixed rite_bound, int using_mask,
                              int window_end) {
    (void)start_y;
    aedge *left_e = prev_head->next, *rite_e = left_e->next, *curr_e = rite_e->next;
    SkFixed y = left_e->upper_y > rite_e->upper_y ? left_e->upper_y : rite_e->upper_y;
    for (;;) {
        while (left_e->lower_y <= y || rite_e->lower_y <= y) {
            while (left_e->lower_y <= y) {
                if (!edge_update(left_e)) {
                    if (floor_int(curr_e->upper_y) >= stop_y) return;
                    left_e = curr_e;
                    curr_e = curr_e->next;
                }
            }
            while (rite_e->lower_y <= y) {
                if (!edge_update(rite_e)) {
                    if (floor_int(curr_e->upper_y) >= stop_y) return;
                    rite_e = curr_e;
                    curr_e = curr_e->next;
                }
            }
            SkFixed prev_y = y;
            if (left_e->upper_y > y) y = left_e->upper_y;
            if (rite_e->upper_y > y) y = rite_e->upper_y;
            flush_if_y_changed(A, prev_y, y);
        }
        if (floor_int(y) >= stop_y || floor_int(y) >= window_end) break;
        go_y(left_e, y);
        go_y(rite_e, y);
        if (left_e->x > rite_e->x || (left_e->x == rite_e->x && left_e->dx > rite_e->dx)) {
            aedge *t = left_e;
            left_e = rite_e;
            rite_e = t;
        }
        SkFixed local_bot = left_e->lower_y < rite_e->lower_y ? left_e->lower_y : rite_e->lower_y;
        if (is_smooth_enough(left_e, rite_e, curr_e, stop_y)) local_bot = ceil_fixed(local_bot);
        if ((int64_t)local_bot > (int64_t)stop_y * 65536) local_bot = int_to_fixed(stop_y);
        SkFixed left = clampf(left_e->x, left_bound, rite_bound), d_left = left_e->dx;
        SkFixed rite = clampf(rite_e->x, left_bound, rite_bound), d_rite = rite_e->dx;
        if (0 == (d_left | d_rite)) {
            int full_left = ceil_int(left), full_rite = floor_int(rite);
            SkFixed partial_left = int_to_fixed(full_left) - left, partial_rite = rite - int_to_fixed(full_rite);
            int full_top = ceil_int(y), full_bot = floor_int(local_bot);
            SkFixed partial_top = int_to_fixed(full_top) - y, partial_bot = local_bot - int_to_fixed(full_bot);
            if (full_top > full_bot) {
                partial_top -= (SK_Fixed1 - partial_bot);
                partial_bot = 0;
            }
            if (full_rite >= full_left) {
                if (partial_top > 0) {
                    if (partial_left > 0) add_h1(A, full_left - 1, full_top - 1, fixed_to_alpha(fixed_mul(partial_top, partial_left)));
                    add_hn(A, full_left, full_top - 1, full_rite - full_left, fixed_to_alpha(partial_top));
                    if (partial_rite > 0) add_h1(A, full_rite, full_top - 1, fixed_to_alpha(fixed_mul(partial_top, partial_rite)));
                    flush_if_y_changed(A, y, y + partial_top);
                }
                if (full_bot > full_top &&
                    (full_rite > full_left || fixed_to_alpha(partial_left) > 0 || fixed_to_alpha(partial_rite) > 0))
                    rb_anti_rect(A, full_left - 1, full_top, full_rite - full_left, full_bot - full_top, fixed_to_alpha(partial_left),
                                 fixed_to_alpha(partial_rite));
                if (partial_bot > 0) {
                    if (partial_left > 0) add_h1(A, full_left - 1, full_bot, fixed_to_alpha(fixed_mul(partial_bot, partial_left)));
                    add_hn(A, full_left, full_bot, full_rite - full_left, fixed_to_alpha(partial_bot));
                    if (partial_rite > 0) add_h1(A, full_rite, full_bot, fixed_to_alpha(fixed_mul(partial_bot, partial_rite)));
                }
            } else {
                SkFixed width = rite - left;
                if (width > 0) {
                    if (partial_top > 0) {
                        add_hn(A, full_left - 1, full_top - 1, 1, fixed_to_alpha(fixed_mul(partial_top, width)));
                        flush_if_y_changed(A, y, y + partial_top);
                    }
                    if (full_bot > full_top) rb_v(A, full_left - 1, full_top, full_bot - full_top, fixed_to_alpha(width));
                    if (partial_bot > 0) add_hn(A, full_left - 1, full_bot, 1, fixed_to_alpha(fixed_mul(partial_bot, width)));
                }
            }
            y = local_bot;
        } else {
            const SkFixed snap_digit = SK_Fixed1 >> 4, snap_half = snap_digit >> 1, snap_mask = -1 ^ (snap_digit - 1);
            left += snap_half;
            rite += snap_half;
            const SkFixed min_x = left_bound + snap_half, max_x = rite_bound + snap_half;
            int count = ceil_int(local_bot) - floor_int(y);
            SkAlpha *mrow = using_mask ? mask_row(A, y >> 16) : NULL;
            if (count > 1) {
                if ((int)(y & (int32_t)0xFFFF0000) != y) {
                    count--;
                    SkFixed next_y = ceil_fixed(y + 1), dY = next_y - y;
                    SkFixed next_left = clampf(sat_add(left, fixed_mul(d_left, dY)), min_x, max_x);
                    SkFixed next_rite = clampf(sat_add(rite, fixed_mul(d_rite, dY)), min_x, max_x);
                    blit_trapezoid_row(A, y >> 16, left & snap_mask, rite & snap_mask, next_left & snap_mask, next_rite & snap_mask, left_e->dy,
                                       rite_e->dy, partial_alpha_h(0xFF, dY), mrow, 0);
                    flush_if_y_changed(A, y, next_y);
                    left = next_left;
                    rite = next_rite;
                    y = next_y;
                }
                while (count > 1) {
                    count--;
                    if (using_mask) mrow = mask_row(A, y >> 16);
                    SkFixed next_y = y + SK_Fixed1;
                    SkFixed next_left = clampf(sat_add(left, d_left), min_x, max_x), next_rite = clampf(sat_add(rite, d_rite), min_x, max_x);
                    blit_trapezoid_row(A, y >> 16, left & snap_mask, rite & snap_mask, next_left & snap_mask, next_rite & snap_mask, left_e->dy,
                                       rite_e->dy, 0xFF, mrow, 0);
                    flush_if_y_changed(A, y, next_y);
                    left = next_left;
                    rite = next_rite;
                    y = next_y;
                }
            }
            if (using_mask) mrow = mask_row(A, y >> 16);
            SkFixed dY = local_bot - y;
            SkFixed next_left = clampf(sat_add(left, fixed_mul(d_left, dY)), min_x, max_x);
            SkFixed next_rite = clampf(sat_add(rite, fixed_mul(d_rite, dY)), min_x, max_x);
            blit_trapezoid_row(A, y >> 16, left & snap_mask, rite & snap_mask, next_left & snap_mask, next_rite & snap_mask, left_e->dy, rite_e->dy,
                               partial_alpha_h(0xFF, dY), mrow, 0);
            flush_if_y_changed(A, y, local_bot);
            left = next_left;
            rite = next_rite;
            y = local_bot;
            left -= snap_half;
            rite -= snap_half;
        }
        left_e->x = left;
        rite_e->x = rite;
        left_e->y = rite_e->y = y;
    }
}

static void update_next_next_y(SkFixed y, SkFixed next_y, SkFixed *nny) { *nny = y > next_y && y < *nny ? y : *nny; }

static void check_intersection(const aedge *e, SkFixed next_y, SkFixed *nny) {
    if (e->prev->prev && wadd(e->prev->x, e->prev->dx) > wadd(e->x, e->dx)) *nny = wadd(next_y, SK_Fixed1 >> 2);
}

static void check_intersection_fwd(const aedge *e, SkFixed next_y, SkFixed *nny) {
    if (e->next->next && wadd(e->x, e->dx) > wadd(e->next->x, e->next->dx)) *nny = wadd(next_y, SK_Fixed1 >> 2);
}

static void insert_new_edges(aedge *new_e, SkFixed y, SkFixed *nny) {
    if (new_e->upper_y > y) {
        update_next_next_y(new_e->upper_y, y, nny);
        return;
    }
    aedge *prev = new_e->prev;
    if (prev->x <= new_e->x) {
        while (new_e->upper_y <= y) {
            check_intersection(new_e, y, nny);
            update_next_next_y(new_e->lower_y, y, nny);
            new_e = new_e->next;
        }
        update_next_next_y(new_e->upper_y, y, nny);
        return;
    }
    aedge *start = backward_insert_start(prev, new_e->x);
    do {
        aedge *next = new_e->next;
        for (;;) {
            if (start->next == new_e) goto next_edge;
            aedge *after = start->next;
            if (after->x >= new_e->x) break;
            start = after;
        }
        remove_edge(new_e);
        insert_edge_after(new_e, start);
    next_edge:
        check_intersection(new_e, y, nny);
        check_intersection_fwd(new_e, y, nny);
        update_next_next_y(new_e->lower_y, y, nny);
        start = new_e;
        new_e = next;
    } while (new_e->upper_y <= y);
    update_next_next_y(new_e->upper_y, y, nny);
}

static int edges_too_close_e(const aedge *prev, const aedge *next, SkFixed lower_y) {
    return next && prev && next->upper_y < lower_y && wadd(prev->x, SK_Fixed1) >= wsub(next->x, abs32(next->dx));
}

static int edges_too_close_i(int prev_rite, SkFixed ul, SkFixed ll) { return prev_rite > floor_int(ul) || prev_rite > floor_int(ll); }

static void walk_edges(aedge *prev_head, aedge *next_tail, int evenodd, addb *A, int start_y, int stop_y, SkFixed left_clip, SkFixed right_clip,
                       int using_mask, int skip_intersect, int window_end) {
    prev_head->x = prev_head->upper_x = left_clip;
    next_tail->x = next_tail->upper_x = right_clip;
    SkFixed y = prev_head->next->upper_y > int_to_fixed(start_y) ? prev_head->next->upper_y : int_to_fixed(start_y);
    SkFixed nny = SK_MaxS32;
    {
        aedge *e;
        for (e = prev_head->next; e->upper_y <= y; e = e->next) {
            go_y(e, y);
            update_next_next_y(e->lower_y, y, &nny);
        }
        update_next_next_y(e->upper_y, y, &nny);
    }
    int winding_mask = evenodd ? 1 : -1;
    for (;;) {
        int w = 0, in_interval = 0;
        SkFixed prev_x = prev_head->x;
        SkFixed next_y = nny < ceil_fixed(y + 1) ? nny : ceil_fixed(y + 1);
        aedge *curr_e = prev_head->next, *left_e = prev_head;
        SkFixed left = left_clip, left_dy = 0;
        int prev_rite = floor_int(left_clip);
        nny = SK_MaxS32;
        int y_shift = 0;
        if ((next_y - y) & (SK_Fixed1 >> 2)) {
            y_shift = 2;
            next_y = y + (SK_Fixed1 >> 2);
        } else if ((next_y - y) & (SK_Fixed1 >> 1)) {
            y_shift = 1;
        }
        SkAlpha full = fixed_to_alpha(next_y - y);
        SkAlpha *mrow = using_mask ? mask_row(A, floor_int(y)) : NULL;
        int no_real = 0;
        while (curr_e->upper_y <= y) {
            w += curr_e->winding;
            int prev_in = in_interval;
            in_interval = !(w & winding_mask) == 0;
            int is_left = in_interval && !prev_in, is_rite = !in_interval && prev_in;
            if (is_rite) {
                SkFixed rite = curr_e->x;
                go_y_shift(curr_e, next_y, y_shift);
                SkFixed next_left = left_clip > left_e->x ? left_clip : left_e->x;
                if (rite > right_clip) rite = right_clip;
                SkFixed next_rite = right_clip < curr_e->x ? right_clip : curr_e->x;
                blit_trapezoid_row(A, y >> 16, left, rite, next_left, next_rite, left_dy, curr_e->dy, full, mrow,
                                   no_real || (full == 0xFF && (edges_too_close_i(prev_rite, left, left_e->x) ||
                                                                edges_too_close_e(curr_e, curr_e->next, next_y))));
                prev_rite = ceil_int(rite > curr_e->x ? rite : curr_e->x);
            } else {
                if (is_left) {
                    left = curr_e->x > left_clip ? curr_e->x : left_clip;
                    left_dy = curr_e->dy;
                    left_e = curr_e;
                }
                go_y_shift(curr_e, next_y, y_shift);
            }
            aedge *next = curr_e->next;
            while (curr_e->lower_y <= next_y) {
                if (curr_e->curve_count < 0) {
                    keep_continuous(curr_e);
                    if (!update_cubic(curr_e)) break;
                } else if (curr_e->curve_count > 0) {
                    keep_continuous(curr_e);
                    if (!update_quadratic(curr_e)) break;
                } else {
                    break;
                }
            }
            if (curr_e->lower_y <= next_y) {
                remove_edge(curr_e);
            } else {
                update_next_next_y(curr_e->lower_y, next_y, &nny);
                SkFixed new_x = curr_e->x;
                if (new_x < prev_x) backward_insert_edge_based_on_x(curr_e);
                else prev_x = new_x;
                if (!skip_intersect) check_intersection(curr_e, next_y, &nny);
            }
            curr_e = next;
        }
        if (in_interval) {
            blit_trapezoid_row(A, y >> 16, left, right_clip, left_clip > left_e->x ? left_clip : left_e->x, right_clip, left_dy, 0, full, mrow,
                               no_real || (full == 0xFF && edges_too_close_e(left_e->prev, left_e, next_y)));
        }
        y = next_y;
        if ((int64_t)y >= (int64_t)stop_y * 65536 || floor_int(y) >= window_end) break;
        insert_new_edges(curr_e, y, &nny);
    }
}

/* ------------------------------------------------------------------ filling */

static inline SkAlpha scalar_to_alpha(float v) {
    SkAlpha a = (SkAlpha)(v * 255);
    return a > 247 ? 0xFF : a < 8 ? 0 : a;
}

/* SkBlitter::blitFatAntiRect: the rect is within the clip and at least 3 pixels wide */
static int blit_fat_anti_rect(real_t *R, const float *rect) {
    int bl = (int)floorf(rect[0]), bt = (int)floorf(rect[1]), br = (int)ceilf(rect[2]), bb = (int)ceilf(rect[3]);
    int bw = br - bl, bh = bb - bt;
    if (bh == 0) return 0;
    uint8_t *row = malloc((size_t)bw);
    if (!row) return -1;
    float pl = (float)bl + 1 - rect[0], pr = rect[2] - (float)(br - 1), pt = (float)bt + 1 - rect[1], pb = rect[3] - (float)(bb - 1);
    if (bh == 1) pt = rect[3] - rect[1];
    row[0] = scalar_to_alpha(pl * pt);
    memset(row + 1, scalar_to_alpha(pt), (size_t)bw - 2);
    row[bw - 1] = scalar_to_alpha(pr * pt);
    real_row(R, bt, bl, bw, row);
    if (bh > 2) real_anti_rect(R, bl, bt + 1, bw - 2, bh - 2, scalar_to_alpha(pl), scalar_to_alpha(pr));
    if (bh > 1) {
        row[0] = scalar_to_alpha(pl * pb);
        memset(row + 1, scalar_to_alpha(pb), (size_t)bw - 2);
        row[bw - 1] = scalar_to_alpha(pr * pb);
        real_row(R, bb - 1, bl, bw, row);
    }
    free(row);
    return 0;
}

/* sk_float_saturate2int */
static int saturate_int(float x) {
    const float lim = 2147483520.0f; /* SK_MaxS32FitsInFloat */
    x = x < lim ? x : lim;
    x = x > -lim ? x : -lim;
    return (int)x;
}

int aaa_fill_path(const aaa_path *P, int evenodd, const int clip[4], const aaa_blitter *Bl) {
    if (P->err || !P->np || P->nv < 2) return P->err ? -1 : 0;
    /* the fixed-point walk holds device coordinates within 8191 (SkScan's short-shift limit) */
    if (clip[0] < -8191 || clip[1] < -8191 || clip[2] > 8191 || clip[3] > 8191 || clip[0] >= clip[2] || clip[1] >= clip[3]) return -1;
    float bx0 = P->pt[0], by0 = P->pt[1], bx1 = bx0, by1 = by0;
    for (int i = 0; i < P->np; i++) {
        float x = P->pt[2 * i], y = P->pt[2 * i + 1];
        if (!isfinite(x) || !isfinite(y)) return -1;
        bx0 = fminf(bx0, x);
        bx1 = fmaxf(bx1, x);
        by0 = fminf(by0, y);
        by1 = fmaxf(by1, y);
    }
    /* safeRoundOut: the bounds rounded out, saturated, and kept within 2^29 when that leaves any */
    int ir[4] = {saturate_int(floorf(bx0)), saturate_int(floorf(by0)), saturate_int(ceilf(bx1)), saturate_int(ceilf(by1))};
    {
        const int lim = SK_MaxS32 >> 2;
        int t[4] = {ir[0] > -lim ? ir[0] : -lim, ir[1] > -lim ? ir[1] : -lim, ir[2] < lim ? ir[2] : lim, ir[3] < lim ? ir[3] : lim};
        if (t[0] < t[2] && t[1] < t[3]) memcpy(ir, t, sizeof ir);
    }
    int64_t width64 = (int64_t)ir[2] - ir[0], height64 = (int64_t)ir[3] - ir[1];
    if (width64 <= 0 || height64 <= 0 || width64 > INT32_MAX || height64 > INT32_MAX) return 0;
    /* the bounds met with the device; a path wholly within it is not cut */
    int sect[4] = {ir[0] > clip[0] ? ir[0] : clip[0], ir[1] > clip[1] ? ir[1] : clip[1], ir[2] < clip[2] ? ir[2] : clip[2], ir[3] < clip[3] ? ir[3] : clip[3]};
    if (sect[0] >= sect[2] || sect[1] >= sect[3]) return 0;
    int contained = clip[0] <= ir[0] && clip[1] <= ir[1] && clip[2] >= ir[2] && clip[3] >= ir[3];
    real_t R;
    memset(&R, 0, sizeof R);
    real_window(&R, clip, Bl);
    R.wrapped = !contained && (clip[0] > ir[0] || clip[2] < ir[2]); /* SkScanClipper */
    if (R.x0 >= R.x1 || R.y0 >= R.y1) return 0;
    if (sect[2] <= R.x0 || sect[0] >= R.x1 || sect[3] <= R.y0 || sect[1] >= R.y1) return 0;
    int window_end = R.y1;
    int convex = path_is_convex(P);
    builder b;
    memset(&b, 0, sizeof b);
    b.cull_right = !convex;
    eclip E = {&b, {(float)clip[0], (float)clip[1], (float)clip[2], (float)clip[3]}, !convex, 0};
    build_edges(&b, P, contained ? NULL : &E);
    if (b.err) {
        free(b.pool);
        free(b.list);
        return -1;
    }
    if (E.nonfinite) b.nl = 0;
    for (int i = 0; i < b.nl; i++) b.list[i] = &b.pool[(intptr_t)b.list[i]];
    int count = b.nl, rc = 0;
    int width = (int)width64, height = (int)height64;
    int64_t rb = ((int64_t)width + 3) & ~(int64_t)3;
    int use_mask = width <= 32 && rb * height <= 1024; /* MaskAdditiveBlitter::CanHandleRect(ir) */
    addb A;
    memset(&A, 0, sizeof A);
    A.real = &R;
    R.nones = 256;
    R.ones = malloc(256);
    if (!R.ones) {
        rc = -1;
        goto done;
    }
    memset(R.ones, 0xFF, 256);
    if (use_mask) {
        float rect[4];
        if (path_is_rect(P, rect)) { /* try_blit_fat_anti_rect */
            if (rect[0] < clip[0]) rect[0] = (float)clip[0];
            if (rect[1] < clip[1]) rect[1] = (float)clip[1];
            if (rect[2] > clip[2]) rect[2] = (float)clip[2];
            if (rect[3] > clip[3]) rect[3] = (float)clip[3];
            if (!(rect[0] < rect[2] && rect[1] < rect[3])) goto done;
            if ((int)ceilf(rect[2]) - (int)floorf(rect[0]) >= 3) {
                rc = blit_fat_anti_rect(&R, rect);
                goto done;
            }
        }
        if (!count) goto done;
        A.mode = MODE_MASK;
        A.mleft = ir[0];
        A.mtop = ir[1];
        A.mwidth = width;
        A.mheight = height;
        /* Skia keeps the mask in a fixed buffer of 1032 bytes; edge drift may touch a byte past either
         * end of the mask, which must stay in bounds */
        A.store = calloc((size_t)width * (size_t)height + 8 > 1032 ? (size_t)width * (size_t)height + 8 : 1032, 1);
        if (!A.store) {
            rc = -1;
            goto done;
        }
        A.row_y = ir[1] - 1;
        A.clip[0] = ir[0] > clip[0] ? ir[0] : clip[0];
        A.clip[1] = ir[1] > clip[1] ? ir[1] : clip[1];
        A.clip[2] = ir[2] < clip[2] ? ir[2] : clip[2];
        A.clip[3] = ir[3] < clip[3] ? ir[3] : clip[3];
    } else {
        if (!count) goto done;
        A.mode = convex ? MODE_RLE : MODE_SAFE_RLE;
        A.left = sect[0];
        A.width = sect[2] - sect[0];
        A.top = sect[1];
        A.cur_y = A.top - 1;
        A.alpha = calloc((size_t)A.width + 1, 1);
        if (!A.alpha) {
            rc = -1;
            goto done;
        }
    }
    {
        sort_edge_list(b.list, count);
        aedge head, tail;
        memset(&head, 0, sizeof head);
        memset(&tail, 0, sizeof tail);
        for (int i = 1; i < count; ++i) {
            b.list[i - 1]->next = b.list[i];
            b.list[i]->prev = b.list[i - 1];
        }
        aedge *first = b.list[0], *last = b.list[count - 1];
        head.prev = NULL;
        head.next = first;
        head.upper_y = head.lower_y = SK_MinS32;
        head.x = SK_MinS32;
        head.dx = 0;
        head.dy = SK_MaxS32;
        head.upper_x = SK_MinS32;
        first->prev = &head;
        tail.prev = last;
        tail.next = NULL;
        tail.upper_y = tail.lower_y = SK_MaxS32;
        tail.x = SK_MaxS32;
        tail.dx = 0;
        tail.dy = SK_MaxS32;
        tail.upper_x = SK_MaxS32;
        last->next = &tail;
        int start_y = ir[1], stop_y = ir[3];
        if (!contained && start_y < clip[1]) start_y = clip[1];
        if (!contained && stop_y > clip[3]) stop_y = clip[3];
        SkFixed left_bound = int_to_fixed(clip[0]), rite_bound = int_to_fixed(clip[2]);
        if (use_mask) {
            if (left_bound < int_to_fixed(ir[0])) left_bound = int_to_fixed(ir[0]);
            if (rite_bound > int_to_fixed(ir[2])) rite_bound = int_to_fixed(ir[2]);
        }
        if (convex && count >= 2) {
            walk_convex_edges(&head, &A, start_y, stop_y, left_bound, rite_bound, use_mask, window_end);
        } else {
            int skip_intersect = (int64_t)P->np > (int64_t)(stop_y - start_y) * 2;
            walk_edges(&head, &tail, evenodd, &A, start_y, stop_y, left_bound, rite_bound, use_mask, skip_intersect, window_end);
        }
    }
    if (A.mode == MODE_MASK) {
        for (int y = A.clip[1]; y < A.clip[3]; y++) {
            const uint8_t *row = A.store + (1 + (ptrdiff_t)(y - A.mtop) * A.mwidth - A.mleft);
            real_blit(&R, y, A.clip[0], A.clip[2] - A.clip[0], row + A.clip[0], AAA_MASK);
        }
    } else {
        rle_flush(&A);
    }
done:
    free(A.store);
    free(A.alpha);
    free(R.ones);
    free(b.pool);
    free(b.list);
    return rc;
}

/* ------------------------------------------------------------------ rectangles (SkScan_Antihair) */

typedef int FDot8;

static inline FDot8 fixed_to_fdot8(SkFixed x) { return (x + 0x80) >> 8; }
static inline SkFixed float_to_fixed(float x) { /* sk_float_saturate2int(x * SK_Fixed1) */
    float v = x * 65536.0f;
    v = v < 2147483520.0f ? v : 2147483520.0f;
    v = v > -2147483520.0f ? v : -2147483520.0f;
    return (SkFixed)v;
}
static inline unsigned alpha_mul(unsigned value, unsigned alpha256) { return (value * alpha256) >> 8; }

static void do_scanline(const real_t *R, FDot8 L, int top, FDot8 Rr, unsigned alpha) {
    if ((L >> 8) == ((Rr - 1) >> 8)) {
        real_v(R, L >> 8, top, 1, (SkAlpha)alpha_mul(alpha, (unsigned)(Rr - L)));
        return;
    }
    int left = L >> 8;
    if (L & 0xFF) {
        real_v(R, left, top, 1, (SkAlpha)alpha_mul(alpha, 256u - (unsigned)(L & 0xFF)));
        left += 1;
    }
    int rite = Rr >> 8, width = rite - left;
    if (width > 0) real_hline(R, left, top, width, (SkAlpha)alpha);
    if (Rr & 0xFF) real_v(R, rite, top, 1, (SkAlpha)alpha_mul(alpha, (unsigned)(Rr & 0xFF)));
}

static void antifilldot8(const real_t *R, FDot8 L, FDot8 T, FDot8 Rr, FDot8 B, int fill_inner) {
    if (L >= Rr || T >= B) return;
    int top = T >> 8;
    if (top == ((B - 1) >> 8)) {
        do_scanline(R, L, top, Rr, (unsigned)(B - T - 1));
        return;
    }
    if (T & 0xFF) {
        do_scanline(R, L, top, Rr, 256u - (unsigned)(T & 0xFF));
        top += 1;
    }
    int bot = B >> 8, height = bot - top;
    if (height > 0) {
        int left = L >> 8;
        if (left == ((Rr - 1) >> 8)) {
            real_v(R, left, top, height, (SkAlpha)(Rr - L - 1));
        } else {
            if (L & 0xFF) {
                real_v(R, left, top, height, (SkAlpha)(256 - (L & 0xFF)));
                left += 1;
            }
            int rite = Rr >> 8, width = rite - left;
            if (width > 0 && fill_inner) real_rect(R, left, top, width, height);
            if (Rr & 0xFF) real_v(R, rite, top, height, (SkAlpha)(Rr & 0xFF));
        }
    }
    if (B & 0xFF) do_scanline(R, L, bot, Rr, (unsigned)(B & 0xFF));
}

static int setup_real(real_t *R, const int clip[4], const aaa_blitter *Bl) {
    real_window(R, clip, Bl);
    R->nones = 256;
    R->ones = malloc(256);
    if (!R->ones) return -1;
    memset(R->ones, 0xFF, 256);
    return R->x0 < R->x1 && R->y0 < R->y1 ? 0 : -1;
}

void aaa_fill_rect(float l, float t, float r, float b, const int clip[4], const aaa_blitter *Bl) {
    /* SkScan::AntiFillRect: clipped to the device in float first */
    float nl = l > (float)clip[0] ? l : (float)clip[0], nt = t > (float)clip[1] ? t : (float)clip[1];
    float nr = r < (float)clip[2] ? r : (float)clip[2], nb = b < (float)clip[3] ? b : (float)clip[3];
    if (!(nl < nr && nt < nb)) return;
    real_t R;
    if (setup_real(&R, clip, Bl)) {
        free(R.ones);
        return;
    }
    antifilldot8(&R, fixed_to_fdot8(float_to_fixed(nl)), fixed_to_fdot8(float_to_fixed(nt)), fixed_to_fdot8(float_to_fixed(nr)),
                 fixed_to_fdot8(float_to_fixed(nb)), 1);
    free(R.ones);
}

static inline FDot8 float_to_fdot8(float x) { return (int)(x * 256); }
static inline int fdot8_floor(FDot8 x) { return x >> 8; }
static inline int fdot8_ceil(FDot8 x) { return (x + 0xFF) >> 8; }

static inline unsigned mul_div255_round(unsigned a, unsigned b) {
    unsigned prod = a * b + 128;
    return (prod + (prod >> 8)) >> 8;
}

static inline unsigned inv_alpha_mul(unsigned a, unsigned b) { return (uint8_t)(a + b - mul_div255_round(a, b)); }

static void fillcheckrect(const real_t *R, int L, int T, int Rr, int B) {
    if (L < Rr && T < B) real_rect(R, L, T, Rr - L, B - T);
}

static void inner_scanline(const real_t *R, FDot8 L, int top, FDot8 Rr, unsigned alpha) {
    if ((L >> 8) == ((Rr - 1) >> 8)) {
        FDot8 wid = Rr - L;
        wid = wid - (wid >> 8);
        real_v(R, L >> 8, top, 1, (SkAlpha)inv_alpha_mul(alpha, (unsigned)wid));
        return;
    }
    int left = L >> 8;
    if (L & 0xFF) {
        real_v(R, left, top, 1, (SkAlpha)inv_alpha_mul(alpha, (unsigned)(L & 0xFF)));
        left += 1;
    }
    int rite = Rr >> 8, width = rite - left;
    if (width > 0) real_hline(R, left, top, width, (SkAlpha)alpha);
    if (Rr & 0xFF) real_v(R, rite, top, 1, (SkAlpha)inv_alpha_mul(alpha, (unsigned)(~Rr & 0xFF)));
}

static void innerstrokedot8(const real_t *R, FDot8 L, FDot8 T, FDot8 Rr, FDot8 B) {
    int top = T >> 8;
    if (top == ((B - 1) >> 8)) {
        int alpha = 256 - (B - T);
        if (alpha) inner_scanline(R, L, top, Rr, (unsigned)alpha);
        return;
    }
    if (T & 0xFF) {
        inner_scanline(R, L, top, Rr, (unsigned)(T & 0xFF));
        top += 1;
    }
    int bot = B >> 8, height = bot - top;
    if (height > 0) {
        if (L & 0xFF) real_v(R, L >> 8, top, height, (SkAlpha)(L & 0xFF));
        if (Rr & 0xFF) real_v(R, Rr >> 8, top, height, (SkAlpha)(~Rr & 0xFF));
    }
    if (B & 0xFF) inner_scanline(R, L, bot, Rr, (unsigned)(~B & 0xFF));
}

static void align_thin_stroke(FDot8 *e1, FDot8 *e2) {
    if (fdot8_floor(*e1) == fdot8_floor(*e2)) {
        *e2 -= (*e1 & 0xFF);
        *e1 &= ~0xFF;
    }
}

void aaa_frame_rect(float l, float t, float r, float b, float sx, float sy, const int clip[4], const aaa_blitter *Bl) {
    float rx = sx / 2.f, ry = sy / 2.f;
    if (r - l == 0) ry = 0;
    if (b - t == 0) rx = 0;
    FDot8 outerL = float_to_fdot8(l - rx), outerT = float_to_fdot8(t - ry), outerR = float_to_fdot8(r + rx), outerB = float_to_fdot8(b + ry);
    real_t R;
    if (setup_real(&R, clip, Bl)) {
        free(R.ones);
        return;
    }
    rx = sx - rx;
    ry = sy - ry;
    FDot8 innerL = float_to_fdot8(l + rx), innerT = float_to_fdot8(t + ry), innerR = float_to_fdot8(r - rx), innerB = float_to_fdot8(b - ry);
    if (sx < 1 || sy < 1) {
        align_thin_stroke(&outerL, &innerL);
        align_thin_stroke(&outerT, &innerT);
        align_thin_stroke(&innerR, &outerR);
        align_thin_stroke(&innerB, &outerB);
    }
    antifilldot8(&R, outerL, outerT, outerR, outerB, 0);
    int ol = fdot8_ceil(outerL), ot = fdot8_ceil(outerT), orr = fdot8_floor(outerR), ob = fdot8_floor(outerB);
    if (innerL >= innerR || innerT >= innerB) {
        fillcheckrect(&R, ol, ot, orr, ob);
    } else {
        int il = fdot8_floor(innerL), it = fdot8_floor(innerT), ir = fdot8_ceil(innerR), ib = fdot8_ceil(innerB);
        fillcheckrect(&R, ol, ot, orr, it);
        fillcheckrect(&R, ol, it, il, ib);
        fillcheckrect(&R, ir, it, orr, ib);
        fillcheckrect(&R, ol, ib, orr, ob);
        innerstrokedot8(&R, innerL, innerT, innerR, innerB);
    }
    free(R.ones);
}
