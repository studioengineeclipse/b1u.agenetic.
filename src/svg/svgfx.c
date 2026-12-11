/*
 * B1U SVG filters: the primitives of <filter>, from scratch, on premultiplied float RGBA.
 *
 * Every pixel of a result depends only on input pixels within a fixed reach of it (see
 * b1u_fx_margin), and is computed the same way wherever the buffer starts: box blurs run on
 * exact integer sums, a small Gaussian sums its taps in a fixed order. So a band of rows
 * filtered with that margin of rows above and below gives the same bytes as the whole
 * image, and the renderer's threads stay exact.
 */
#include "svgfx.h"

#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ colour spaces */

#define LUTN 4096
static float lut_lin[LUTN + 2], lut_srgb[LUTN + 2];
static pthread_once_t lut_once = PTHREAD_ONCE_INIT;

static void lut_init(void) {
    for (int i = 0; i <= LUTN + 1; i++) {
        double c = (double)i / LUTN;
        if (c > 1) c = 1;
        lut_lin[i] = (float)(c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4));
        lut_srgb[i] = (float)(c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1 / 2.4) - 0.055);
    }
}

static float lut_get(const float *t, float c) {
    if (c <= 0) return 0;
    if (c >= 1) return 1;
    float f = c * LUTN;
    int i = (int)f;
    return t[i] + (t[i + 1] - t[i]) * (f - (float)i);
}

/* into [0, 1]; NaN to 0 */
static float clampf(float v) { return !(v > 0) ? 0 : v > 1 ? 1 : v; }

/* a premultiplied buffer from one space to the other */
static void convert(float *b, size_t n, int to_linear) {
    pthread_once(&lut_once, lut_init);
    const float *t = to_linear ? lut_lin : lut_srgb;
    for (size_t i = 0; i < n; i++) {
        float *p = b + 4 * i, a = p[3];
        if (a <= 0) continue;
        for (int k = 0; k < 3; k++) p[k] = lut_get(t, p[k] / a) * a;
    }
}

static void color_in_space(const float c[4], int linear, float out[4]) {
    pthread_once(&lut_once, lut_init);
    for (int k = 0; k < 3; k++) out[k] = linear ? lut_get(lut_lin, c[k]) : c[k];
    out[3] = c[3];
    for (int k = 0; k < 3; k++) out[k] *= out[3];
}

/* ------------------------------------------------------------------ geometry */

static float len2(float a, float b) { return sqrtf(a * a + b * b); }

#define FX_MAX_MORPH 128.0f /* pixels */

/* a pixel shift, bounded */
static int shift_px(float v) { return !(v == v) ? 0 : v > 1e6f ? 1000000 : v < -1e6f ? -1000000 : (int)lrintf(v); }

static void px_scale(const float tf[6], float *sx, float *sy) {
    *sx = len2(tf[0], tf[1]);
    *sy = len2(tf[2], tf[3]);
}

static int box_d(float sigma) {
    float d = floorf(sigma * 3.0f * sqrtf(2.0f * 3.14159265f) / 4.0f + 0.5f);
    return !(d > 0) ? 0 : d > 65536 ? 65536 : (int)d;
}

static int blur_reach(float sigma) {
    int d = sigma > 0 ? box_d(sigma) : 0;
    return d > 1 ? 3 * (d / 2 + 1) + 1 : 0;
}

void b1u_fx_margin(const b1u_fx *f, const float tf[6], int *mx, int *my) {
    float sx, sy;
    px_scale(tf, &sx, &sy);
    long x = 0, y = 0;
    for (int i = 0; i < f->nprim; i++) {
        const b1u_fxprim *p = &f->p[i];
        switch (p->type) {
        case FX_BLUR:
            x += blur_reach(p->a * sx);
            y += blur_reach(p->b * sy);
            break;
        case FX_OFFSET:
        case FX_DROPSHADOW: {
            float ox = p->type == FX_OFFSET ? p->a : p->dx, oy = p->type == FX_OFFSET ? p->b : p->dy;
            x += (long)ceilf(fminf(fabsf(ox * tf[0] + oy * tf[2]), 1e6f)) + 1;
            y += (long)ceilf(fminf(fabsf(ox * tf[1] + oy * tf[3]), 1e6f)) + 1;
            if (p->type == FX_DROPSHADOW) {
                x += blur_reach(p->a * sx);
                y += blur_reach(p->b * sy);
            }
            break;
        }
        case FX_MORPH:
            x += (long)ceilf(fminf(fmaxf(p->a * sx, 0), FX_MAX_MORPH)) + 1;
            y += (long)ceilf(fminf(fmaxf(p->b * sy, 0), FX_MAX_MORPH)) + 1;
            break;
        case FX_DISP:
            x += (long)ceilf(fminf(fabsf(p->a) * sx * 0.5f, 1e6f)) + 2;
            y += (long)ceilf(fminf(fabsf(p->a) * sy * 0.5f, 1e6f)) + 2;
            break;
        case FX_TILE:
            x += 1 << 20;
            y += 1 << 20;
            break;
        default:
            break;
        }
    }
    *mx = (int)(x > (1 << 22) ? (1 << 22) : x);
    *my = (int)(y > (1 << 22) ? (1 << 22) : y);
}

/* ------------------------------------------------------------------ blur */

/* scratch for blurring lines of up to cap pixels */
typedef struct {
    int32_t *q, *q2;
    int64_t *pre;
    float *line;
    int cap;
} blurtmp;

static int blur_tmp_grow(blurtmp *T, int n) {
    if (n <= T->cap) return 0;
    free(T->q);
    free(T->q2);
    free(T->pre);
    free(T->line);
    T->q = malloc(sizeof(int32_t) * 4 * (size_t)n);
    T->q2 = malloc(sizeof(int32_t) * 4 * (size_t)n);
    T->pre = malloc(sizeof(int64_t) * ((size_t)n + 1));
    T->line = malloc(sizeof(float) * 4 * (size_t)n);
    T->cap = n;
    return T->q && T->q2 && T->pre && T->line ? 0 : -1;
}

static void box_pass(const int32_t *in, int32_t *out, int64_t *pre, int n, int lo, int hi) {
    int d = lo + hi + 1;
    for (int c = 0; c < 4; c++) {
        pre[0] = 0;
        for (int i = 0; i < n; i++) pre[i + 1] = pre[i] + in[4 * i + c];
        for (int i = 0; i < n; i++) {
            int a = i - lo, b = i + hi + 1;
            if (a < 0) a = 0;
            if (b > n) b = n;
            int64_t s = pre[b] - pre[a];
            out[4 * i + c] = (int32_t)((s + d / 2) / d);
        }
    }
}

/* three box blurs of width d = round(sigma * 3 sqrt(2 pi) / 4), the specification's
 * approximation; browsers use it for every sigma, so a small one (d = 1) does nothing */
static void blur_line(float *line, int n, float sigma, blurtmp *T) {
    if (sigma <= 0 || n <= 0) return;
    int d = box_d(sigma);
    if (d <= 1) return;
    for (int i = 0; i < 4 * n; i++) T->q[i] = (int32_t)lrintf(clampf(line[i]) * 65535.0f);
    if (d & 1) {
        box_pass(T->q, T->q2, T->pre, n, d / 2, d / 2);
        box_pass(T->q2, T->q, T->pre, n, d / 2, d / 2);
        box_pass(T->q, T->q2, T->pre, n, d / 2, d / 2);
    } else {
        box_pass(T->q, T->q2, T->pre, n, d / 2, d / 2 - 1);
        box_pass(T->q2, T->q, T->pre, n, d / 2 - 1, d / 2);
        box_pass(T->q, T->q2, T->pre, n, d / 2, d / 2);
    }
    for (int i = 0; i < 4 * n; i++) line[i] = (float)T->q2[i] / 65535.0f;
}

static int blur(float *b, int w, int h, float sx, float sy) {
    blurtmp T = {0};
    if (blur_tmp_grow(&T, w > h ? w : h)) {
        free(T.q), free(T.q2), free(T.pre), free(T.line);
        return -1;
    }
    if (sx > 0)
        for (int y = 0; y < h; y++) blur_line(b + (size_t)y * (size_t)w * 4, w, sx, &T);
    if (sy > 0)
        for (int x = 0; x < w; x++) {
            for (int y = 0; y < h; y++) memcpy(T.line + 4 * y, b + ((size_t)y * (size_t)w + (size_t)x) * 4, 4 * sizeof(float));
            blur_line(T.line, h, sy, &T);
            for (int y = 0; y < h; y++) memcpy(b + ((size_t)y * (size_t)w + (size_t)x) * 4, T.line + 4 * y, 4 * sizeof(float));
        }
    free(T.q), free(T.q2), free(T.pre), free(T.line);
    return 0;
}

/* ------------------------------------------------------------------ morphology */

static int morph(const float *in, float *out, int w, int h, int rx, int ry, int dilate) {
    float *t = malloc(sizeof(float) * 4 * (size_t)w * (size_t)h);
    if (!t) return -1;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            for (int c = 0; c < 4; c++) {
                float v = dilate ? 0 : 1;
                for (int k = -rx; k <= rx; k++) {
                    int j = x + k;
                    float s = j >= 0 && j < w ? in[((size_t)y * (size_t)w + (size_t)j) * 4 + c] : 0;
                    v = dilate ? fmaxf(v, s) : fminf(v, s);
                }
                t[((size_t)y * (size_t)w + (size_t)x) * 4 + c] = v;
            }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            for (int c = 0; c < 4; c++) {
                float v = dilate ? 0 : 1;
                for (int k = -ry; k <= ry; k++) {
                    int j = y + k;
                    float s = j >= 0 && j < h ? t[((size_t)j * (size_t)w + (size_t)x) * 4 + c] : 0;
                    v = dilate ? fmaxf(v, s) : fminf(v, s);
                }
                out[((size_t)y * (size_t)w + (size_t)x) * 4 + c] = v;
            }
    free(t);
    return 0;
}

/* ------------------------------------------------------------------ turbulence (the reference code of the specification) */

#define TB 0x100
#define TBM 0xff
#define TPN 0x1000

typedef struct {
    int lat[TB + TB + 2];
    double grad[4][TB + TB + 2][2];
} turbtab;

typedef struct {
    int64_t w, h, wrapx, wrapy; /* doubled each octave: past the lattice they no longer wrap anything */
} stitchinfo;

/* 2v, held once it is far past any lattice index (an octave doubles it; 24 octaves would
 * overflow an int) */
static int64_t stitch_twice(int64_t v) { return v > ((int64_t)1 << 40) || v < -((int64_t)1 << 40) ? v : 2 * v; }

static long tseed_setup(long s) {
    if (s <= 0) s = -(s % (2147483647 - 1)) + 1;
    if (s > 2147483647 - 1) s = 2147483647 - 1;
    return s;
}

static long trand(long s) {
    long r = 16807 * (s % 127773) - 2836 * (s / 127773);
    if (r <= 0) r += 2147483647;
    return r;
}

static void turb_init(turbtab *T, long seed) {
    int i, j, k;
    seed = tseed_setup(seed);
    for (k = 0; k < 4; k++)
        for (i = 0; i < TB; i++) {
            T->lat[i] = i;
            for (j = 0; j < 2; j++) T->grad[k][i][j] = (double)(((seed = trand(seed)) % (TB + TB)) - TB) / TB;
            double s = sqrt(T->grad[k][i][0] * T->grad[k][i][0] + T->grad[k][i][1] * T->grad[k][i][1]);
            if (s > 0) {
                T->grad[k][i][0] /= s;
                T->grad[k][i][1] /= s;
            }
        }
    while (--i) {
        k = T->lat[i];
        T->lat[i] = T->lat[j = (int)((seed = trand(seed)) % TB)];
        T->lat[j] = k;
    }
    for (i = 0; i < TB + 2; i++) {
        T->lat[TB + i] = T->lat[i];
        for (k = 0; k < 4; k++)
            for (j = 0; j < 2; j++) T->grad[k][TB + i][j] = T->grad[k][i][j];
    }
}

#define SCURVE(t) ((t) * (t) * (3. - 2. * (t)))
#define LERP(t, a, b) ((a) + (t) * ((b) - (a)))

static double noise2(const turbtab *T, int ch, const double vec[2], const stitchinfo *st) {
    double t = vec[0] + TPN;
    int bx0 = ((int)t) & TBM, bx1 = (bx0 + 1) & TBM;
    double rx0 = t - (int)t, rx1 = rx0 - 1.0;
    t = vec[1] + TPN;
    int by0 = ((int)t) & TBM, by1 = (by0 + 1) & TBM;
    double ry0 = t - (int)t, ry1 = ry0 - 1.0;
    if (st) {
        if (bx0 >= st->wrapx) bx0 = (int)((bx0 - st->w) & TBM);
        if (bx1 >= st->wrapx) bx1 = (int)((bx1 - st->w) & TBM);
        if (by0 >= st->wrapy) by0 = (int)((by0 - st->h) & TBM);
        if (by1 >= st->wrapy) by1 = (int)((by1 - st->h) & TBM);
    }
    bx0 &= TBM;
    bx1 &= TBM;
    by0 &= TBM;
    by1 &= TBM;
    int i = T->lat[bx0], j = T->lat[bx1];
    int b00 = T->lat[i + by0], b10 = T->lat[j + by0], b01 = T->lat[i + by1], b11 = T->lat[j + by1];
    double sx = SCURVE(rx0), sy = SCURVE(ry0);
    const double *q = T->grad[ch][b00];
    double u = rx0 * q[0] + ry0 * q[1];
    q = T->grad[ch][b10];
    double v = rx1 * q[0] + ry0 * q[1];
    double a = LERP(sx, u, v);
    q = T->grad[ch][b01];
    u = rx0 * q[0] + ry1 * q[1];
    q = T->grad[ch][b11];
    v = rx1 * q[0] + ry1 * q[1];
    double b = LERP(sx, u, v);
    return LERP(sy, a, b);
}

static double turbulence(const turbtab *T, int ch, const double pt[2], double fx, double fy, int oct, int fractal, int stitch, double tx,
                         double ty, double tw, double th) {
    stitchinfo si, *sp = NULL;
    if (fabs(tw * fx) > 1e8 || fabs(th * fy) > 1e8 || fabs(tx * fx) > 1e8 || fabs(ty * fy) > 1e8) stitch = 0; /* no integer tile */
    if (stitch) {
        if (fx != 0.0 && tw > 0) {
            double lo = floor(tw * fx) / tw, hi = ceil(tw * fx) / tw;
            fx = (lo > 0 && fx / lo < hi / fx) ? lo : hi;
        }
        if (fy != 0.0 && th > 0) {
            double lo = floor(th * fy) / th, hi = ceil(th * fy) / th;
            fy = (lo > 0 && fy / lo < hi / fy) ? lo : hi;
        }
        sp = &si;
        si.w = (int64_t)(tw * fx + 0.5);
        si.wrapx = (int64_t)(tx * fx + TPN + (double)si.w);
        si.h = (int64_t)(th * fy + 0.5);
        si.wrapy = (int64_t)(ty * fy + TPN + (double)si.h);
    }
    double sum = 0, vec[2] = {pt[0] * fx, pt[1] * fy}, ratio = 1;
    for (int o = 0; o < oct; o++) {
        if (fabs(vec[0]) > 1e9 || fabs(vec[1]) > 1e9) break; /* beyond the lattice's integers */
        double n = noise2(T, ch, vec, sp);
        sum += (fractal ? n : fabs(n)) / ratio;
        vec[0] *= 2;
        vec[1] *= 2;
        ratio *= 2;
        if (sp) {
            si.w = stitch_twice(si.w);
            si.wrapx = stitch_twice(si.wrapx) - TPN;
            si.h = stitch_twice(si.h);
            si.wrapy = stitch_twice(si.wrapy) - TPN;
        }
    }
    return sum;
}

/* ------------------------------------------------------------------ blend modes */

static float blend_sep(int mode, float cb, float cs) {
    switch (mode) {
    case FXB_MULTIPLY: return cb * cs;
    case FXB_SCREEN: return cb + cs - cb * cs;
    case FXB_DARKEN: return fminf(cb, cs);
    case FXB_LIGHTEN: return fmaxf(cb, cs);
    case FXB_OVERLAY: return cb <= 0.5f ? cs * 2 * cb : cs + (2 * cb - 1) - cs * (2 * cb - 1);
    case FXB_DODGE: return cb <= 0 ? 0 : cs >= 1 ? 1 : fminf(1, cb / (1 - cs));
    case FXB_BURN: return cb >= 1 ? 1 : cs <= 0 ? 0 : 1 - fminf(1, (1 - cb) / cs);
    case FXB_HARD: return cs <= 0.5f ? cb * 2 * cs : cb + (2 * cs - 1) - cb * (2 * cs - 1);
    case FXB_SOFT: {
        if (cs <= 0.5f) return cb - (1 - 2 * cs) * cb * (1 - cb);
        float d = cb <= 0.25f ? ((16 * cb - 12) * cb + 4) * cb : sqrtf(cb);
        return cb + (2 * cs - 1) * (d - cb);
    }
    case FXB_DIFF: return fabsf(cb - cs);
    case FXB_EXCL: return cb + cs - 2 * cb * cs;
    default: return cs;
    }
}

static float lum3(const float c[3]) { return 0.3f * c[0] + 0.59f * c[1] + 0.11f * c[2]; }

static void clip_color(float c[3]) {
    float l = lum3(c), n = fminf(c[0], fminf(c[1], c[2])), x = fmaxf(c[0], fmaxf(c[1], c[2]));
    for (int k = 0; k < 3; k++) {
        if (n < 0 && l - n > 0) c[k] = l + (c[k] - l) * l / (l - n);
        if (x > 1 && x - l > 0) c[k] = l + (c[k] - l) * (1 - l) / (x - l);
    }
}

static void set_lum(float c[3], float l) {
    float d = l - lum3(c);
    for (int k = 0; k < 3; k++) c[k] += d;
    clip_color(c);
}

static float sat3(const float c[3]) { return fmaxf(c[0], fmaxf(c[1], c[2])) - fminf(c[0], fminf(c[1], c[2])); }

static void set_sat(float c[3], float s) {
    int mx = 0, mn = 0;
    for (int k = 1; k < 3; k++) {
        if (c[k] > c[mx]) mx = k;
        if (c[k] < c[mn]) mn = k;
    }
    if (mx == mn) {
        c[0] = c[1] = c[2] = 0;
        return;
    }
    int md = 3 - mx - mn;
    float range = c[mx] - c[mn];
    c[md] = (c[md] - c[mn]) * s / range;
    c[mx] = s;
    c[mn] = 0;
}

static void blend_nonsep(int mode, const float cb[3], const float cs[3], float out[3]) {
    float t[3];
    memcpy(t, cs, sizeof t);
    switch (mode) {
    case FXB_HUE:
        set_sat(t, sat3(cb));
        set_lum(t, lum3(cb));
        break;
    case FXB_SAT:
        memcpy(t, cb, sizeof t);
        set_sat(t, sat3(cs));
        set_lum(t, lum3(cb));
        break;
    case FXB_COLOR:
        set_lum(t, lum3(cb));
        break;
    default: /* luminosity */
        memcpy(t, cb, sizeof t);
        set_lum(t, lum3(cs));
        break;
    }
    memcpy(out, t, sizeof t);
}

/* ------------------------------------------------------------------ component functions */

static float func_apply(const b1u_fxfunc *f, float c) {
    switch (f->type) {
    case FXF_TABLE: {
        if (f->nv < 1) return c;
        if (f->nv == 1) return f->v[0];
        int n = f->nv - 1, k = (int)floorf(c * (float)n);
        if (k >= n) return f->v[n];
        if (k < 0) k = 0;
        return f->v[k] + (c - (float)k / (float)n) * (float)n * (f->v[k + 1] - f->v[k]);
    }
    case FXF_DISCRETE: {
        if (f->nv < 1) return c;
        int k = (int)floorf(c * (float)f->nv);
        if (k >= f->nv) k = f->nv - 1;
        if (k < 0) k = 0;
        return f->v[k];
    }
    case FXF_LINEAR: return f->slope * c + f->intercept;
    case FXF_GAMMA: return f->amplitude * powf(c, f->exponent) + f->offset;
    default: return c;
    }
}

static void color_matrix(const b1u_fxprim *p, float M[20]) {
    memset(M, 0, sizeof(float) * 20);
    if (p->op == 0) {
        memcpy(M, p->m, sizeof(float) * 20);
        return;
    }
    if (p->op == 1) {
        float s = p->m[0];
        float S[20] = {0.213f + 0.787f * s, 0.715f - 0.715f * s, 0.072f - 0.072f * s, 0, 0, 0.213f - 0.213f * s, 0.715f + 0.285f * s, 0.072f - 0.072f * s, 0, 0,
                       0.213f - 0.213f * s, 0.715f - 0.715f * s, 0.072f + 0.928f * s, 0, 0, 0,                   0,                   0,                   1, 0};
        memcpy(M, S, sizeof S);
        return;
    }
    if (p->op == 2) {
        float a = p->m[0] * 3.14159265f / 180.0f, cs = cosf(a), sn = sinf(a);
        float H[20] = {0.213f + cs * 0.787f - sn * 0.213f, 0.715f - cs * 0.715f - sn * 0.715f, 0.072f - cs * 0.072f + sn * 0.928f, 0, 0,
                       0.213f - cs * 0.213f + sn * 0.143f, 0.715f + cs * 0.285f + sn * 0.140f, 0.072f - cs * 0.072f - sn * 0.283f, 0, 0,
                       0.213f - cs * 0.213f - sn * 0.787f, 0.715f - cs * 0.715f + sn * 0.715f, 0.072f + cs * 0.928f + sn * 0.072f, 0, 0,
                       0,                                  0,                                  0,                                  1, 0};
        memcpy(M, H, sizeof H);
        return;
    }
    /* luminanceToAlpha */
    M[15] = 0.2125f;
    M[16] = 0.7154f;
    M[17] = 0.0721f;
}

/* ------------------------------------------------------------------ the run */

typedef struct {
    float *b;
    int linear, own;
    int r[4]; /* subregion in buffer pixels: x0, y0, x1, y1 */
} fxres;

static float *newbuf(size_t n) { return calloc(n * 4, sizeof(float)); }

/* a primitive's input in the wanted space: a borrowed buffer, or a converted copy (*own) */
static float *input(const b1u_fx *f, int idx, int want_linear, int keep_space, const float *src, fxres *R, size_t n, int *own, int *lin,
                    int sub[4], const int region[4]) {
    *own = 0;
    const float *b;
    int bl;
    memcpy(sub, region, 4 * sizeof(int));
    if (idx >= 0 && idx < f->nprim && R[idx].b) {
        b = R[idx].b;
        bl = R[idx].linear;
        memcpy(sub, R[idx].r, 4 * sizeof(int));
    } else if (idx == FXI_ALPHA) {
        float *t = newbuf(n);
        if (!t) return NULL;
        for (size_t i = 0; i < n; i++) t[4 * i + 3] = src[4 * i + 3];
        *own = 1;
        *lin = want_linear;
        return t;
    } else if (idx == FXI_SOURCE || idx >= 0) {
        b = src;
        bl = 0;
    } else {
        *own = 1;
        *lin = want_linear;
        return newbuf(n);
    }
    if (keep_space || bl == want_linear) {
        *lin = bl;
        return (float *)b;
    }
    float *t = malloc(sizeof(float) * 4 * n);
    if (!t) return NULL;
    memcpy(t, b, sizeof(float) * 4 * n);
    convert(t, n, want_linear);
    *own = 1;
    *lin = want_linear;
    return t;
}

/* a primitive's subregion in canvas pixels: x, y, width and height where given, else from
 * the union of its inputs' subregions (the filter region when an input is the source
 * graphic, or there is none) */
static void sub_rect(const b1u_fx *f, int i, const b1u_fxrun *r, const fxres *R, int out[4]) {
    const b1u_fxprim *p = &f->p[i];
    int ins[FX_MAX_MERGE + 2], ni = 0;
    if (p->type == FX_MERGE)
        for (int k = 0; k < p->nmerge; k++) ins[ni++] = p->merge[k];
    else if (p->type != FX_FLOOD && p->type != FX_TURB && p->type != FX_TILE) { /* a tile fills the filter region */
        ins[ni++] = p->in1;
        if (p->type == FX_COMPOSITE || p->type == FX_BLEND || p->type == FX_DISP) ins[ni++] = p->in2;
    }
    int d[4] = {r->region[0], r->region[1], r->region[2], r->region[3]};
    if (ni) {
        int u[4] = {1 << 30, 1 << 30, -(1 << 30), -(1 << 30)}, all = 1;
        for (int k = 0; k < ni && all; k++) {
            int j = ins[k];
            if (j < 0 || j >= i) all = 0;
            else {
                if (R[j].r[0] < u[0]) u[0] = R[j].r[0];
                if (R[j].r[1] < u[1]) u[1] = R[j].r[1];
                if (R[j].r[2] > u[2]) u[2] = R[j].r[2];
                if (R[j].r[3] > u[3]) u[3] = R[j].r[3];
            }
        }
        if (all) memcpy(d, u, sizeof d);
    }
    memcpy(out, d, sizeof d);
    const float *m = r->tf;
    if (fabsf(m[1]) > 1e-6f || fabsf(m[2]) > 1e-6f) return; /* rotated: no explicit subregions */
    for (int ax = 0; ax < 2; ax++) {
        if (!p->has_sub[ax] && !p->has_sub[ax + 2]) continue;
        float sc = m[ax ? 3 : 0], of = m[ax ? 5 : 4];
        float lo = p->has_sub[ax] ? p->sub[ax] * sc + of : (float)d[ax];
        float hi = p->has_sub[ax + 2] ? lo + p->sub[ax + 2] * sc : lo + (float)(d[ax + 2] - d[ax]);
        if (hi < lo) {
            float t = lo;
            lo = hi;
            hi = t;
        }
        out[ax] = (int)floorf(lo + 0.5f);
        out[ax + 2] = (int)floorf(hi + 0.5f);
    }
    for (int k = 0; k < 2; k++) {
        if (out[k] < r->region[k]) out[k] = r->region[k];
        if (out[k + 2] > r->region[k + 2]) out[k + 2] = r->region[k + 2];
    }
}

/* zero outside the subregion (canvas pixels) and keep values premultiplied in [0, 1] */
static void finish(float *b, const b1u_fxrun *r, const int sub[4]) {
    for (int y = 0; y < r->h; y++) {
        int cy = r->y0 + y;
        for (int x = 0; x < r->w; x++) {
            int cx = r->x0 + x;
            float *p = b + ((size_t)y * (size_t)r->w + (size_t)x) * 4;
            if (cx < sub[0] || cx >= sub[2] || cy < sub[1] || cy >= sub[3]) {
                p[0] = p[1] = p[2] = p[3] = 0;
                continue;
            }
            p[3] = clampf(p[3]);
            for (int k = 0; k < 3; k++) p[k] = !(p[k] > 0) ? 0 : p[k] > p[3] ? p[3] : p[k];
        }
    }
}

static void shift(const float *in, float *out, int w, int h, int dx, int dy) {
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int sx = x - dx, sy = y - dy;
            float *o = out + ((size_t)y * (size_t)w + (size_t)x) * 4;
            if (sx < 0 || sy < 0 || sx >= w || sy >= h) {
                o[0] = o[1] = o[2] = o[3] = 0;
                continue;
            }
            memcpy(o, in + ((size_t)sy * (size_t)w + (size_t)sx) * 4, 4 * sizeof(float));
        }
}

int b1u_fx_apply(const b1u_fx *f, const b1u_fxrun *r, const float *src, float *out) {
    size_t n = (size_t)r->w * (size_t)r->h;
    if (!n) return 0;
    if (f->nprim <= 0) {
        memset(out, 0, sizeof(float) * 4 * n);
        return 0;
    }
    fxres *R = calloc((size_t)f->nprim, sizeof(fxres));
    int *last = malloc(sizeof(int) * (size_t)f->nprim);
    if (!R || !last) {
        free(R);
        free(last);
        return -1;
    }
    for (int i = 0; i < f->nprim; i++) last[i] = i;
    for (int i = 0; i < f->nprim; i++) {
        const b1u_fxprim *p = &f->p[i];
        if (p->in1 >= 0 && p->in1 < i) last[p->in1] = i;
        if (p->in2 >= 0 && p->in2 < i) last[p->in2] = i;
        for (int k = 0; k < p->nmerge; k++)
            if (p->merge[k] >= 0 && p->merge[k] < i) last[p->merge[k]] = i;
    }
    last[f->nprim - 1] = f->nprim;
    float sx, sy;
    px_scale(r->tf, &sx, &sy);
    int rc = 0;
    for (int i = 0; i < f->nprim && !rc; i++) {
        const b1u_fxprim *p = &f->p[i];
        fxres *o = &R[i];
        int lin = p->linear;
        sub_rect(f, i, r, R, o->r);
        o->b = newbuf(n);
        o->own = 1;
        o->linear = lin;
        if (!o->b) {
            rc = -1;
            break;
        }
        int own1 = 0, own2 = 0, l1 = lin, l2 = lin, s1[4], s2[4];
        float *A = NULL, *B = NULL;
        int keep = p->type == FX_OFFSET || p->type == FX_TILE || p->type == FX_PASS || p->type == FX_DISP;
        if (p->type != FX_FLOOD && p->type != FX_TURB && p->type != FX_MERGE) {
            A = input(f, p->in1, lin, keep, src, R, n, &own1, &l1, s1, r->region);
            if (!A) {
                rc = -1;
                break;
            }
            if (keep) o->linear = l1;
        }
        if (p->type == FX_COMPOSITE || p->type == FX_BLEND || p->type == FX_DISP) {
            B = input(f, p->in2, lin, 0, src, R, n, &own2, &l2, s2, r->region);
            if (!B) {
                rc = -1;
                if (own1) free(A);
                break;
            }
        }
        float *D = o->b;
        switch (p->type) {
        case FX_BLUR:
        case FX_PASS:
            memcpy(D, A, sizeof(float) * 4 * n);
            if (p->type == FX_BLUR && (p->a > 0 || p->b > 0)) rc = blur(D, r->w, r->h, p->a * sx, p->b * sy);
            break;
        case FX_OFFSET:
            shift(A, D, r->w, r->h, shift_px(p->a * r->tf[0] + p->b * r->tf[2]), shift_px(p->a * r->tf[1] + p->b * r->tf[3]));
            break;
        case FX_FLOOD: {
            float c[4];
            color_in_space(p->c, lin, c);
            for (size_t k = 0; k < n; k++) memcpy(D + 4 * k, c, sizeof c);
            break;
        }
        case FX_DROPSHADOW: {
            float c[4], *t = newbuf(n);
            if (!t) {
                rc = -1;
                break;
            }
            for (size_t k = 0; k < n; k++) t[4 * k + 3] = A[4 * k + 3];
            if (p->a > 0 || p->b > 0) rc = blur(t, r->w, r->h, p->a * sx, p->b * sy);
            shift(t, D, r->w, r->h, shift_px(p->dx * r->tf[0] + p->dy * r->tf[2]), shift_px(p->dx * r->tf[1] + p->dy * r->tf[3]));
            free(t);
            color_in_space(p->c, lin, c);
            for (size_t k = 0; k < n; k++) {
                float *d = D + 4 * k, a = d[3], ia = 1 - A[4 * k + 3];
                for (int ch = 0; ch < 4; ch++) d[ch] = A[4 * k + ch] + c[ch] * a * ia;
            }
            break;
        }
        case FX_COMPOSITE:
            for (size_t k = 0; k < n; k++) {
                const float *a = A + 4 * k, *b = B + 4 * k;
                float *d = D + 4 * k;
                for (int ch = 0; ch < 4; ch++) {
                    float v;
                    switch (p->op) {
                    case FXC_IN: v = a[ch] * b[3]; break;
                    case FXC_OUT: v = a[ch] * (1 - b[3]); break;
                    case FXC_ATOP: v = a[ch] * b[3] + b[ch] * (1 - a[3]); break;
                    case FXC_XOR: v = a[ch] * (1 - b[3]) + b[ch] * (1 - a[3]); break;
                    case FXC_ARITH: v = p->k[0] * a[ch] * b[ch] + p->k[1] * a[ch] + p->k[2] * b[ch] + p->k[3]; break;
                    case FXC_LIGHTER: v = a[ch] + b[ch]; break;
                    default: v = a[ch] + b[ch] * (1 - a[3]); break;
                    }
                    d[ch] = clampf(v);
                }
            }
            break;
        case FX_MERGE:
            for (int m = 0; m < p->nmerge && !rc; m++) {
                int om = 0, lm = lin, sm[4];
                float *M = input(f, p->merge[m], lin, 0, src, R, n, &om, &lm, sm, r->region);
                if (!M) {
                    rc = -1;
                    break;
                }
                for (size_t k = 0; k < n; k++) {
                    float *d = D + 4 * k, *s = M + 4 * k, ia = 1 - s[3];
                    for (int ch = 0; ch < 4; ch++) d[ch] = s[ch] + d[ch] * ia;
                }
                if (om) free(M);
            }
            break;
        case FX_BLEND:
            for (size_t k = 0; k < n; k++) {
                const float *s = A + 4 * k, *b = B + 4 * k;
                float *d = D + 4 * k, as = s[3], ab = b[3];
                float cs[3], cb[3], bl[3];
                for (int ch = 0; ch < 3; ch++) {
                    cs[ch] = as > 0 ? s[ch] / as : 0;
                    cb[ch] = ab > 0 ? b[ch] / ab : 0;
                }
                if (p->op >= FXB_HUE) blend_nonsep(p->op, cb, cs, bl);
                else
                    for (int ch = 0; ch < 3; ch++) bl[ch] = blend_sep(p->op, cb[ch], cs[ch]);
                for (int ch = 0; ch < 3; ch++) d[ch] = s[ch] * (1 - ab) + b[ch] * (1 - as) + as * ab * bl[ch];
                d[3] = as + ab - as * ab;
            }
            break;
        case FX_CMATRIX: {
            float M[20];
            color_matrix(p, M);
            for (size_t k = 0; k < n; k++) {
                const float *s = A + 4 * k;
                float *d = D + 4 * k, c[4];
                float a = s[3];
                for (int ch = 0; ch < 3; ch++) c[ch] = a > 0 ? s[ch] / a : 0;
                c[3] = a;
                float res[4];
                for (int row = 0; row < 4; row++)
                    res[row] = clampf(M[row * 5] * c[0] + M[row * 5 + 1] * c[1] + M[row * 5 + 2] * c[2] + M[row * 5 + 3] * c[3] + M[row * 5 + 4]);
                for (int ch = 0; ch < 3; ch++) d[ch] = res[ch] * res[3];
                d[3] = res[3];
            }
            break;
        }
        case FX_COMPONENT:
            for (size_t k = 0; k < n; k++) {
                const float *s = A + 4 * k;
                float *d = D + 4 * k, c[4], a = s[3];
                for (int ch = 0; ch < 3; ch++) c[ch] = a > 0 ? s[ch] / a : 0;
                c[3] = a;
                for (int ch = 0; ch < 4; ch++) c[ch] = clampf(func_apply(&p->fn[ch], c[ch]));
                for (int ch = 0; ch < 3; ch++) d[ch] = c[ch] * c[3];
                d[3] = c[3];
            }
            break;
        case FX_MORPH: {
            float fx = fminf(p->a * sx, FX_MAX_MORPH), fy = fminf(p->b * sy, FX_MAX_MORPH);
            int rx = fx > 0 ? (int)lrintf(fx) : 0, ry = fy > 0 ? (int)lrintf(fy) : 0;
            if (rx < 0 || ry < 0 || (rx == 0 && ry == 0)) {
                memcpy(D, A, sizeof(float) * 4 * n); /* a zero radius disables the primitive */
                break;
            }
            rc = morph(A, D, r->w, r->h, rx, ry, p->op);
            break;
        }
        case FX_TURB: {
            turbtab *T = malloc(sizeof *T);
            float inv[6], det = r->tf[0] * r->tf[3] - r->tf[1] * r->tf[2];
            if (!T || fabsf(det) < 1e-12f) {
                free(T);
                break;
            }
            turb_init(T, (long)p->k[0]);
            inv[0] = r->tf[3] / det;
            inv[1] = -r->tf[1] / det;
            inv[2] = -r->tf[2] / det;
            inv[3] = r->tf[0] / det;
            inv[4] = -(inv[0] * r->tf[4] + inv[2] * r->tf[5]);
            inv[5] = -(inv[1] * r->tf[4] + inv[3] * r->tf[5]);
            /* the tile for stitching: the subregion in primitive units */
            double tx = inv[0] * o->r[0] + inv[2] * o->r[1] + inv[4], ty = inv[1] * o->r[0] + inv[3] * o->r[1] + inv[5];
            double tw = fabs(inv[0] * (o->r[2] - o->r[0])) + fabs(inv[2] * (o->r[3] - o->r[1]));
            double th = fabs(inv[1] * (o->r[2] - o->r[0])) + fabs(inv[3] * (o->r[3] - o->r[1]));
            int oct = p->op2 < 0 ? 0 : p->op2 > 24 ? 24 : p->op2;
            for (int y = 0; y < r->h; y++)
                for (int x = 0; x < r->w; x++) {
                    float cx = (float)(r->x0 + x) + 0.5f, cy = (float)(r->y0 + y) + 0.5f;
                    double pt[2] = {inv[0] * cx + inv[2] * cy + inv[4], inv[1] * cx + inv[3] * cy + inv[5]};
                    float c[4];
                    for (int ch = 0; ch < 4; ch++) {
                        double v = turbulence(T, ch, pt, p->a, p->b, oct, p->op, p->k[1] != 0, tx, ty, tw, th);
                        c[ch] = clampf((float)(p->op ? (v + 1) * 0.5 : v));
                    }
                    float *d = D + ((size_t)y * (size_t)r->w + (size_t)x) * 4;
                    for (int ch = 0; ch < 3; ch++) d[ch] = c[ch] * c[3];
                    d[3] = c[3];
                }
            free(T);
            break;
        }
        case FX_DISP: {
            float scx = p->a * sx, scy = p->a * sy;
            for (int y = 0; y < r->h; y++)
                for (int x = 0; x < r->w; x++) {
                    const float *m = B + ((size_t)y * (size_t)r->w + (size_t)x) * 4;
                    float ma = m[3], cx = 0, cy = 0; /* the map's straight colour; none where it is clear */
                    if (ma > 0) {
                        cx = p->op == 3 ? ma : m[p->op] / ma;
                        cy = p->op2 == 3 ? ma : m[p->op2] / ma;
                    }
                    /* the nearest source pixel */
                    int ix = x + shift_px(floorf(scx * (cx - 0.5f) + 0.5f)), iy = y + shift_px(floorf(scy * (cy - 0.5f) + 0.5f));
                    float *d = D + ((size_t)y * (size_t)r->w + (size_t)x) * 4;
                    if (ix < 0 || iy < 0 || ix >= r->w || iy >= r->h) continue;
                    memcpy(d, A + ((size_t)iy * (size_t)r->w + (size_t)ix) * 4, 4 * sizeof(float));
                }
            break;
        }
        case FX_TILE: {
            int tx0 = s1[0] - r->x0, ty0 = s1[1] - r->y0, tw = s1[2] - s1[0], th = s1[3] - s1[1];
            if (tw <= 0 || th <= 0) break;
            for (int y = 0; y < r->h; y++)
                for (int x = 0; x < r->w; x++) {
                    int ux = ((x - tx0) % tw + tw) % tw + tx0, uy = ((y - ty0) % th + th) % th + ty0;
                    if (ux < 0 || uy < 0 || ux >= r->w || uy >= r->h) continue;
                    memcpy(D + ((size_t)y * (size_t)r->w + (size_t)x) * 4, A + ((size_t)uy * (size_t)r->w + (size_t)ux) * 4, 4 * sizeof(float));
                }
            break;
        }
        default:
            memcpy(D, A, sizeof(float) * 4 * n);
            break;
        }
        if (own1) free(A);
        if (own2) free(B);
        finish(D, r, o->r);
        /* free results nobody reads again */
        for (int j = 0; j < i; j++)
            if (R[j].b && last[j] <= i) {
                free(R[j].b);
                R[j].b = NULL;
            }
    }
    if (!rc) {
        fxres *L = &R[f->nprim - 1];
        memcpy(out, L->b, sizeof(float) * 4 * n);
        if (L->linear) convert(out, n, 0);
    }
    for (int i = 0; i < f->nprim; i++) free(R[i].b);
    free(R);
    free(last);
    return rc;
}
