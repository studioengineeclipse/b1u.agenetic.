/*
 * B1U STROKE — the finish stage: paints or draws any rendered frame, stroke by stroke.
 *
 * Appended to a compiled program as extra passes over the atom memory stack, so it works
 * the same after the 3D compiler, PAINT, or the motion director, live or offline:
 *
 *   pass A  display planes 0-2 -> source colour (4-6) and luminance (9)
 *   pass B  Sobel gradients -> structure tensor Jxx, Jxy, Jyy (10-12)
 *   pass C  tensor smoothed horizontally (10-12 -> 13-15)
 *   pass D  ... and vertically (13-15 -> 10-12): a coherent flow field of the image
 *   pass E  synthesis into 0-2 (+ paint height in 9)
 *             oil:    three layers of oriented, bristled brush strokes, coarse to fine.
 *                     Every atom gathers the strokes whose seeds lie in the neighbouring
 *                     cells: a stroke follows the flow at its seed, takes its colour from
 *                     the source along its spine, tapers, runs dry toward its tail and
 *                     shows its bristles. Fine strokes only land where the image has
 *                     detail, as a painter refines.
 *             sketch: graphite on toothy paper: three hatching families switched on by
 *                     tone, wobbling and lifting with pencil pressure, plus doubled
 *                     contour lines drawn from jittered luminance edges.
 *   pass F  (oil) impasto: the paint height lit from the upper left, canvas weave where
 *           the paint is thin, a little specular sheen on the ridges.
 *
 * Sizes are in 540p pixels and scale with the frame height, so a program compiled once
 * renders the same picture at any resolution (and under dynamic-resolution streaming).
 */
#include "b1u/scene.h"
#include "../render/cg.h"

#include <string.h>

#define C(v) cg_c(b, (v))
#define SCOPE_BEGIN uint64_t scope_save__ = b->regs_used;
#define SCOPE_END b->regs_used = scope_save__;
#define FREE(...) do { int _r[] = {__VA_ARGS__}; for (size_t _i = 0; _i < sizeof _r / sizeof _r[0]; _i++) cg_f(b, _r[_i]); } while (0)

enum { PL_SRC = 4, PL_LUM = 9, PL_J = 10, PL_JT = 13, PL_H = 9 };

static void barrier(b1u_pb *b) {
    b1u_pb_op(b, OP_(BARRIER), 0, 0, 0, 0);
    b->regs_used = 0;
}

/* frame-height scale (H / 540) and one-pixel steps in u and v */
typedef struct { int s, du, dv; } scl_t;
static scl_t scales(b1u_pb *b) {
    scl_t r;
    r.s = cg2(b, OP_(MUL), cg_u(B1U_U_HEIGHT), C(1.0f / 540.0f));
    r.du = cg1(b, OP_(RCP), cg_u(B1U_U_WIDTH));
    r.dv = cg1(b, OP_(RCP), cg_u(B1U_U_HEIGHT));
    return r;
}

/* sample plane at the atom's (u, v) shifted by (ox, oy) pixels (scaled by k) */
static int samp(b1u_pb *b, int plane, int u, int v, const scl_t *sc, float ox, float oy, int k) {
    int uu = cg2(b, OP_(MUL), sc->du, k);
    cg_op(b, OP_(MAD), uu, uu, C(ox), u);
    int vv = cg2(b, OP_(MUL), sc->dv, k);
    cg_op(b, OP_(MAD), vv, vv, C(oy), v);
    int r = cg3(b, OP_(SAMPLE), plane, uu, vv);
    FREE(uu, vv);
    return r;
}

/* stroke direction (unit tangent along image edges) from a structure tensor, blended
 * toward a slow default flow where the image is flat; returns edge magnitude in *mag */
static void flow_dir(b1u_pb *b, int jxx, int jxy, int jyy, int x, int y, const scl_t *sc, int *dx, int *dy, int *mag) {
    int d = cg2(b, OP_(SUB), jxx, jyy);
    int t2 = cg2(b, OP_(ADD), jxy, jxy);
    int phi = cg2(b, OP_(ATAN2), t2, d); /* 2 * gradient angle */
    cgi2(b, OP_(MUL), phi, C(0.5f));
    /* tangent = gradient rotated 90 degrees */
    int tx = cg1(b, OP_(SIN), phi);
    cg_op(b, OP_(NEG), tx, tx, 0, 0);
    int ty = cg1(b, OP_(COS), phi);
    int m = cg2(b, OP_(ADD), jxx, jyy);
    cg_op(b, OP_(MAX), m, m, C(0.0f), 0);
    cg_op(b, OP_(SQRT), m, m, 0, 0);
    /* default flow: a gentle diagonal swirl */
    int nx = cg2(b, OP_(DIV), x, sc->s), ny = cg2(b, OP_(DIV), y, sc->s);
    cgi2(b, OP_(MUL), nx, C(0.004f));
    cgi2(b, OP_(MUL), ny, C(0.004f));
    int a0 = cg2(b, OP_(NOISE2), nx, ny);
    cg_op(b, OP_(MAD), a0, a0, C(2.2f), C(-0.55f));
    int ux = cg1(b, OP_(COS), a0), uy = cg1(b, OP_(SIN), a0);
    /* orient the tensor tangent like the default, then blend by edge strength */
    int dt = cg2(b, OP_(MUL), tx, ux);
    cg_op(b, OP_(MAD), dt, ty, uy, dt);
    cg_op(b, OP_(SIGN), dt, dt, 0, 0);
    cg_op(b, OP_(SEL), dt, cg2(b, OP_(EQ), dt, C(0.0f)), C(1.0f), dt);
    cgi2(b, OP_(MUL), tx, dt);
    cgi2(b, OP_(MUL), ty, dt);
    int w = cg3(b, OP_(SSTEP), C(0.015f), C(0.12f), m);
    cg_op(b, OP_(MIX), tx, ux, tx, w);
    cg_op(b, OP_(MIX), ty, uy, ty, w);
    int l = cg2(b, OP_(LEN2), tx, ty);
    cg_op(b, OP_(MAX), l, l, C(1e-4f), 0);
    cgi2(b, OP_(DIV), tx, l);
    cgi2(b, OP_(DIV), ty, l);
    FREE(d, t2, phi, nx, ny, a0, ux, uy, dt, w, l);
    *dx = tx;
    *dy = ty;
    *mag = m;
}

/* ------------------------------------------------------------------ analysis passes */

static void pass_source(b1u_pb *b) {
    V3 c = {cg1(b, OP_(LDP), 0), cg1(b, OP_(LDP), 1), cg1(b, OP_(LDP), 2)};
    cg_op(b, OP_(STP), PL_SRC, c.x, 0, 0);
    cg_op(b, OP_(STP), PL_SRC + 1, c.y, 0, 0);
    cg_op(b, OP_(STP), PL_SRC + 2, c.z, 0, 0);
    int l = cg2(b, OP_(MUL), c.x, C(0.299f));
    cg_op(b, OP_(MAD), l, c.y, C(0.587f), l);
    cg_op(b, OP_(MAD), l, c.z, C(0.114f), l);
    cg_op(b, OP_(STP), PL_LUM, l, 0, 0);
    v3free(b, c);
    cg_f(b, l);
}

static void pass_tensor(b1u_pb *b) {
    scl_t sc = scales(b);
    int u = cg1(b, OP_(ATTR), B1U_ATTR_U), v = cg1(b, OP_(ATTR), B1U_ATTR_V);
    int one = C(1.0f);
    /* Sobel at a one-pixel step (sharp structure), normalised per 540p pixel */
    static const float off[8][2] = {{-1, -1}, {0, -1}, {1, -1}, {-1, 0}, {1, 0}, {-1, 1}, {0, 1}, {1, 1}};
    static const float wx[8] = {-1, 0, 1, -2, 2, -1, 0, 1}, wy[8] = {-1, -2, -1, 0, 0, 1, 2, 1};
    int gx = cg1(b, OP_(MOV), C(0.0f)), gy = cg1(b, OP_(MOV), C(0.0f));
    for (int i = 0; i < 8; i++) {
        int s = samp(b, PL_LUM, u, v, &sc, off[i][0], off[i][1], one);
        if (wx[i] != 0) cg_op(b, OP_(MAD), gx, s, C(wx[i] * 0.25f), gx);
        if (wy[i] != 0) cg_op(b, OP_(MAD), gy, s, C(wy[i] * 0.25f), gy);
        cg_f(b, s);
    }
    cgi2(b, OP_(MUL), gx, sc.s);
    cgi2(b, OP_(MUL), gy, sc.s);
    int jxx = cg2(b, OP_(MUL), gx, gx), jxy = cg2(b, OP_(MUL), gx, gy), jyy = cg2(b, OP_(MUL), gy, gy);
    cg_op(b, OP_(STP), PL_J, jxx, 0, 0);
    cg_op(b, OP_(STP), PL_J + 1, jxy, 0, 0);
    cg_op(b, OP_(STP), PL_J + 2, jyy, 0, 0);
}

static void pass_blur(b1u_pb *b, int src, int dst, int horizontal) {
    scl_t sc = scales(b);
    int u = cg1(b, OP_(ATTR), B1U_ATTR_U), v = cg1(b, OP_(ATTR), B1U_ATTR_V);
    static const float w[7] = {0.06f, 0.13f, 0.19f, 0.24f, 0.19f, 0.13f, 0.06f};
    int step = cg2(b, OP_(MUL), sc.s, C(1.6f));
    for (int ch = 0; ch < 3; ch++) {
        int acc = cg1(b, OP_(MOV), C(0.0f));
        for (int i = 0; i < 7; i++) {
            float o = (float)(i - 3);
            int s = samp(b, src + ch, u, v, &sc, horizontal ? o : 0, horizontal ? 0 : o, step);
            cg_op(b, OP_(MAD), acc, s, C(w[i]), acc);
            cg_f(b, s);
        }
        cg_op(b, OP_(STP), dst + ch, acc, 0, 0);
        cg_f(b, acc);
    }
}

/* ------------------------------------------------------------------ oil strokes */

typedef struct { float cell, len, wid, detail_lo, detail_hi; int nb; } layer_t;

static const layer_t LAYERS[3] = {{12.5f, 1.3f, 0.40f, -1.0f, -0.5f, 9},
                                  {7.0f, 1.2f, 0.38f, 0.012f, 0.05f, 7},
                                  {3.6f, 1.1f, 0.36f, 0.035f, 0.11f, 5}};
/* per-cell stroke record, one plane per field, indexed by cell (cy * W + cx) */
enum { CP_DX = 3, CP_DY = 7, CP_R = 8, CP_G = 13, CP_B = 14, CP_MAG = 15 };

/* the stroke field is repainted every third frame (painted animation "on threes"): the
 * paint boils at 8 fps over smooth motion instead of the picture sliding under fixed strokes */
static int boil_base(b1u_pb *b, float lz) {
    int k = cg2(b, OP_(MUL), cg_u(B1U_U_FRAME), C(1.0f / 3.0f));
    cg_op(b, OP_(FLOOR), k, k, 0, 0);
    cg_op(b, OP_(MAD), k, k, C(7.31f), C(lz));
    return k;
}
/* the three hashes that define a stroke in cell (cx, cy); lzr from boil_base */
static void cell_hash(b1u_pb *b, int cx, int cy, int lzr, int *h1, int *h2, int *h3) {
    int z = cg2(b, OP_(ADD), lzr, C(1.0f));
    *h1 = cg3(b, OP_(HASH3), cx, cy, z);
    cgi2(b, OP_(ADD), z, C(1.0f));
    *h2 = cg3(b, OP_(HASH3), cy, cx, z);
    cgi2(b, OP_(ADD), z, C(1.0f));
    *h3 = cg3(b, OP_(HASH3), cx, cy, z);
    cg_f(b, z);
}
/* seed position in pixels */
static void cell_seed(b1u_pb *b, int cx, int cy, int h1, int h2, int ck, int *sx, int *sy) {
    *sx = cg3(b, OP_(MAD), h1, C(0.9f), C(0.05f));
    cgi2(b, OP_(ADD), *sx, cx);
    cgi2(b, OP_(MUL), *sx, ck);
    *sy = cg3(b, OP_(MAD), h2, C(0.9f), C(0.05f));
    cgi2(b, OP_(ADD), *sy, cy);
    cgi2(b, OP_(MUL), *sy, ck);
}
static int half_len(b1u_pb *b, const layer_t *ly, int h3, int ck) {
    int hl = cg3(b, OP_(MAD), h3, C(0.55f), C(0.75f));
    cgi2(b, OP_(MUL), hl, C(ly->len));
    cgi2(b, OP_(MUL), hl, ck);
    return hl;
}

/* Stroke records for one layer: the atom at pixel (x, y) computes the stroke of cell
 * (x, y) once — flow at the seed, colour averaged along the spine, local detail — so the
 * synthesis pass gathers ready strokes instead of re-deriving them per covered atom. */
static void pass_cells(b1u_pb *b, int li, uint64_t seed) {
    const layer_t *ly = &LAYERS[li];
    scl_t sc = scales(b);
    float lz = (float)(seed % 997) + (float)li * 31.0f;
    int cx = cg1(b, OP_(ATTR), B1U_ATTR_X), cy = cg1(b, OP_(ATTR), B1U_ATTR_Y);
    cg_op(b, OP_(FLOOR), cx, cx, 0, 0);
    cg_op(b, OP_(FLOOR), cy, cy, 0, 0);
    int ck = cg2(b, OP_(MUL), sc.s, C(ly->cell));
    int lzr = boil_base(b, lz);
    int h1, h2, h3, sx, sy;
    cell_hash(b, cx, cy, lzr, &h1, &h2, &h3);
    cell_seed(b, cx, cy, h1, h2, ck, &sx, &sy);
    int su = cg2(b, OP_(MUL), sx, sc.du), sv = cg2(b, OP_(MUL), sy, sc.dv);
    int jxx = cg3(b, OP_(SAMPLE), PL_J, su, sv), jxy = cg3(b, OP_(SAMPLE), PL_J + 1, su, sv);
    int jyy = cg3(b, OP_(SAMPLE), PL_J + 2, su, sv);
    int dx, dy, mag;
    flow_dir(b, jxx, jxy, jyy, sx, sy, &sc, &dx, &dy, &mag);
    int hl = half_len(b, ly, h3, ck);
    int ou = cg2(b, OP_(MUL), dx, hl), ov = cg2(b, OP_(MUL), dy, hl);
    cgi2(b, OP_(MUL), ou, C(0.45f));
    cgi2(b, OP_(MUL), ov, C(0.45f));
    cgi2(b, OP_(MUL), ou, sc.du);
    cgi2(b, OP_(MUL), ov, sc.dv);
    int ua = cg2(b, OP_(ADD), su, ou), va = cg2(b, OP_(ADD), sv, ov);
    int ub = cg2(b, OP_(SUB), su, ou), vb = cg2(b, OP_(SUB), sv, ov);
    /* per-stroke value and temperature variation, like a painter remixing the colour */
    int vj = cg3(b, OP_(MAD), h1, C(0.14f), C(0.93f));
    int tj = cg2(b, OP_(SUB), h3, C(0.5f));
    static const float tk[3] = {0.06f, 0.0f, -0.05f};
    static const int dstp[3] = {CP_R, CP_G, CP_B};
    for (int ch = 0; ch < 3; ch++) {
        int c0 = cg3(b, OP_(SAMPLE), PL_SRC + ch, su, sv);
        int c1 = cg3(b, OP_(SAMPLE), PL_SRC + ch, ua, va);
        cgi2(b, OP_(ADD), c0, c1);
        cg_op(b, OP_(SAMPLE), c1, PL_SRC + ch, ub, vb);
        cgi2(b, OP_(ADD), c0, c1);
        cgi2(b, OP_(MUL), c0, C(1.0f / 3.0f));
        cgi2(b, OP_(MUL), c0, vj);
        if (tk[ch] != 0) cg_op(b, OP_(MAD), c0, tj, C(tk[ch]), c0);
        cg_op(b, OP_(STP), dstp[ch], c0, 0, 0);
        FREE(c0, c1);
    }
    cg_op(b, OP_(STP), CP_DX, dx, 0, 0);
    cg_op(b, OP_(STP), CP_DY, dy, 0, 0);
    cg_op(b, OP_(STP), CP_MAG, mag, 0, 0);
}

/* Synthesis of one layer: every atom gathers the strokes seeded in the 3x3 cells around it,
 * keeps the covering stroke with the highest priority, and lays it over the canvas. */
static void pass_layer(b1u_pb *b, int li, uint64_t seed) {
    const layer_t *ly = &LAYERS[li];
    scl_t sc = scales(b);
    float lz = (float)(seed % 997) + (float)li * 31.0f;
    int px = cg1(b, OP_(ATTR), B1U_ATTR_X), py = cg1(b, OP_(ATTR), B1U_ATTR_Y);
    V3 out;
    int height;
    if (li == 0) {
        /* ground: a toned canvas showing through the gaps, under a thin wash of the source */
        out = (V3){cg1(b, OP_(LDP), PL_SRC), cg1(b, OP_(LDP), PL_SRC + 1), cg1(b, OP_(LDP), PL_SRC + 2)};
        int k = C(0.8f);
        cg_op(b, OP_(MIX), out.x, C(0.62f), out.x, k);
        cg_op(b, OP_(MIX), out.y, C(0.52f), out.y, k);
        cg_op(b, OP_(MIX), out.z, C(0.40f), out.z, k);
        height = cg1(b, OP_(MOV), C(0.0f));
    } else {
        out = (V3){cg1(b, OP_(LDP), 0), cg1(b, OP_(LDP), 1), cg1(b, OP_(LDP), 2)};
        height = cg1(b, OP_(LDP), PL_H);
    }
    int ck = cg2(b, OP_(MUL), sc.s, C(ly->cell));
    int gx = cg2(b, OP_(DIV), px, ck), gy = cg2(b, OP_(DIV), py, ck);
    cg_op(b, OP_(FLOOR), gx, gx, 0, 0);
    cg_op(b, OP_(FLOOR), gy, gy, 0, 0);
    /* last valid cell indices, for clamping gathers at the borders */
    int mx = cg2(b, OP_(DIV), cg_u(B1U_U_WIDTH), ck), my = cg2(b, OP_(DIV), cg_u(B1U_U_HEIGHT), ck);
    cg_op(b, OP_(FLOOR), mx, mx, 0, 0);
    cg_op(b, OP_(FLOOR), my, my, 0, 0);
    int lzr = boil_base(b, lz);
    int bpri = cg1(b, OP_(MOV), C(-1.0f));
    V3 bc = v3r(b);
    int ba = cg_r(b), bh = cg_r(b);
    cg_op(b, OP_(MOV), bc.x, C(0.0f), 0, 0);
    cg_op(b, OP_(MOV), bc.y, C(0.0f), 0, 0);
    cg_op(b, OP_(MOV), bc.z, C(0.0f), 0, 0);
    cg_op(b, OP_(MOV), ba, C(0.0f), 0, 0);
    cg_op(b, OP_(MOV), bh, C(0.0f), 0, 0);
    for (int dj = -1; dj <= 1; dj++)
        for (int di = -1; di <= 1; di++) {
            SCOPE_BEGIN
            int cx = cg2(b, OP_(ADD), gx, C((float)di)), cy = cg2(b, OP_(ADD), gy, C((float)dj));
            int h1, h2, h3, sx, sy;
            cell_hash(b, cx, cy, lzr, &h1, &h2, &h3);
            cell_seed(b, cx, cy, h1, h2, ck, &sx, &sy);
            int idx = cg2(b, OP_(MAX), cy, C(0.0f));
            cg_op(b, OP_(MIN), idx, idx, my, 0);
            cgi2(b, OP_(MUL), idx, cg_u(B1U_U_WIDTH));
            int t0 = cg2(b, OP_(MAX), cx, C(0.0f));
            cg_op(b, OP_(MIN), t0, t0, mx, 0);
            cgi2(b, OP_(ADD), idx, t0);
            int dx = cg_r(b), dy = cg_r(b), mag = cg_r(b);
            cg_op(b, OP_(GATHER), dx, CP_DX, idx, 0);
            cg_op(b, OP_(GATHER), dy, CP_DY, idx, 0);
            cg_op(b, OP_(GATHER), mag, CP_MAG, idx, 0);
            /* geometry in the stroke's frame */
            int along = cg2(b, OP_(SUB), px, sx), across = cg2(b, OP_(SUB), py, sy);
            cg_op(b, OP_(MUL), t0, along, dx, 0);
            cg_op(b, OP_(MAD), t0, across, dy, t0);  /* along  = r . d */
            cgi2(b, OP_(MUL), across, dx);
            cgi2(b, OP_(MUL), along, dy);
            cgi2(b, OP_(SUB), across, along);         /* across = r x d */
            cg_op(b, OP_(MOV), along, t0, 0, 0);
            FREE(sx, sy, dx, dy);
            int hl = half_len(b, ly, h3, ck);
            int t = cg2(b, OP_(DIV), along, hl);
            int hw = cg3(b, OP_(MAD), h2, C(0.18f), C(ly->wid));
            cgi2(b, OP_(MUL), hw, ck);
            /* tile-uniform early out: skip the bristles and colour when this candidate
             * covers no atom of the tile (or, on fine layers, lands on no detail) */
            int skipc = b1u_pb_label(b);
            {
                int inb = cg1(b, OP_(ABS), t);
                cg_op(b, OP_(LT), inb, inb, C(1.0f), 0);
                cg_op(b, OP_(ABS), t0, across, 0, 0);
                cg_op(b, OP_(LT), t0, t0, hw, 0);
                cgi2(b, OP_(MUL), inb, t0);
                if (ly->detail_lo >= 0) {
                    cg_op(b, OP_(GT), t0, mag, C(ly->detail_lo), 0);
                    cgi2(b, OP_(MUL), inb, t0);
                }
                b1u_pb_jmp(b, OP_(JNONE), inb, skipc);
                cg_f(b, inb);
            }
            cg_op(b, OP_(MUL), t0, t, t, 0);
            cg_op(b, OP_(MAD), t0, t0, C(-0.32f), C(1.0f));
            cgi2(b, OP_(MUL), hw, t0); /* taper toward both ends */
            cg_op(b, OP_(ABS), t0, t, 0, 0);
            int alpha = cg3(b, OP_(SSTEP), C(1.0f), C(0.86f), t0);
            cg_op(b, OP_(ABS), t0, across, 0, 0);
            int e = cg2(b, OP_(SUB), hw, C(1.0f));
            cg_op(b, OP_(SSTEP), e, hw, e, t0);
            cgi2(b, OP_(MUL), alpha, e);
            /* bristles: streaks across the width, the brush running dry toward the tail */
            cg_op(b, OP_(MAX), t0, hw, C(0.5f), 0);
            int q = cg2(b, OP_(DIV), across, t0);
            cg_op(b, OP_(MAD), q, q, C(0.5f * (float)ly->nb), C(0.5f * (float)ly->nb));
            int bid = cg1(b, OP_(FLOOR), q);
            cg_op(b, OP_(FRACT), q, q, 0, 0);
            cg_op(b, OP_(ADD), t0, cy, lzr, 0);
            int load = cg3(b, OP_(HASH3), bid, cx, t0);
            cg_op(b, OP_(MAD), load, load, C(0.55f), C(0.62f));
            cg_op(b, OP_(SSTEP), e, C(-0.3f), C(1.0f), t);
            cg_op(b, OP_(MAD), load, e, C(-0.5f), load);
            cg_op(b, OP_(DIV), e, along, sc.s, 0);
            cgi2(b, OP_(MUL), e, C(0.16f));
            cg_op(b, OP_(MUL), t0, bid, C(3.1f), 0);
            cg_op(b, OP_(NOISE2), e, e, t0, 0);
            cg_op(b, OP_(MAD), load, e, C(0.35f), load);
            cg_op(b, OP_(SSTEP), load, C(0.18f), C(0.38f), load);
            cgi2(b, OP_(MUL), alpha, load);
            /* fine layers paint only where the image has detail */
            if (ly->detail_lo >= 0) {
                cg_op(b, OP_(SSTEP), e, C(ly->detail_lo), C(ly->detail_hi), mag);
                cgi2(b, OP_(MUL), alpha, e);
            }
            /* paint ridge per bristle, for the impasto pass */
            cg_op(b, OP_(SUB), q, q, C(0.5f), 0);
            cg_op(b, OP_(ABS), q, q, 0, 0);
            cg_op(b, OP_(MAD), q, q, C(-1.2f), C(1.0f));
            cgi2(b, OP_(MUL), q, alpha);
            /* the covering stroke with the highest priority wins */
            int take = cg2(b, OP_(GT), alpha, C(0.08f));
            cg_op(b, OP_(GT), e, h3, bpri, 0);
            cgi2(b, OP_(MUL), take, e);
            cg_op(b, OP_(SEL), bpri, take, h3, bpri);
            int cr = cg_r(b);
            cg_op(b, OP_(GATHER), cr, CP_R, idx, 0);
            cg_op(b, OP_(SEL), bc.x, take, cr, bc.x);
            cg_op(b, OP_(GATHER), cr, CP_G, idx, 0);
            cg_op(b, OP_(SEL), bc.y, take, cr, bc.y);
            cg_op(b, OP_(GATHER), cr, CP_B, idx, 0);
            cg_op(b, OP_(SEL), bc.z, take, cr, bc.z);
            cg_op(b, OP_(SEL), ba, take, alpha, ba);
            cg_op(b, OP_(SEL), bh, take, q, bh);
            b1u_pb_place(b, skipc);
            SCOPE_END
        }
    cg_op(b, OP_(MIX), out.x, out.x, bc.x, ba);
    cg_op(b, OP_(MIX), out.y, out.y, bc.y, ba);
    cg_op(b, OP_(MIX), out.z, out.z, bc.z, ba);
    cg_op(b, OP_(MUL), bh, bh, C(0.6f + 0.2f * (float)li), 0);
    cg_op(b, OP_(MIX), height, height, bh, ba);
    cg_op(b, OP_(STP), 0, out.x, 0, 0);
    cg_op(b, OP_(STP), 1, out.y, 0, 0);
    cg_op(b, OP_(STP), 2, out.z, 0, 0);
    cg_op(b, OP_(STP), PL_H, height, 0, 0);
}

/* impasto relief + canvas weave + sheen */
/* a PAINT frame drawn with letterbox bars (post.letterbox): keep them clean */
static void letterbox(b1u_pb *b, V3 c) {
    int v = cg1(b, OP_(ATTR), B1U_ATTR_V);
    int top = cg2(b, OP_(LT), v, C(0.03f)), bot = cg2(b, OP_(GT), v, C(0.985f));
    cgi2(b, OP_(OR), top, bot);
    cg_op(b, OP_(NOT), top, top, 0, 0);
    cgi2(b, OP_(MUL), c.x, top);
    cgi2(b, OP_(MUL), c.y, top);
    cgi2(b, OP_(MUL), c.z, top);
    FREE(v, top, bot);
}

static void pass_impasto(b1u_pb *b, int lb) {
    scl_t sc = scales(b);
    int px = cg1(b, OP_(ATTR), B1U_ATTR_X), py = cg1(b, OP_(ATTR), B1U_ATTR_Y);
    int h = cg1(b, OP_(LDP), PL_H);
    int hx = cg_r(b), hy = cg_r(b), t = cg_r(b);
    cg_op(b, OP_(LDN), hx, PL_H, 1, 0);
    cg_op(b, OP_(LDN), t, PL_H, 0xFFFF, 0);
    cgi2(b, OP_(SUB), hx, t);
    cg_op(b, OP_(LDN), hy, PL_H, 0, 1);
    cg_op(b, OP_(LDN), t, PL_H, 0, 0xFFFF);
    cgi2(b, OP_(SUB), hy, t);
    /* normal from the height field; light from the upper left (screen y points down) */
    int k = cg2(b, OP_(DIV), C(1.1f), sc.s);
    cgi2(b, OP_(MUL), hx, k);
    cgi2(b, OP_(MUL), hy, k);
    int nz = cg2(b, OP_(MUL), hx, hx);
    cg_op(b, OP_(MAD), nz, hy, hy, nz);
    cgi2(b, OP_(ADD), nz, C(1.0f));
    cg_op(b, OP_(RSQ), nz, nz, 0, 0);
    int ndl = cg2(b, OP_(MUL), hx, C(0.55f)); /* -(-hx)*Lx with Lx = -0.55 */
    cg_op(b, OP_(MAD), ndl, hy, C(0.6f), ndl);
    cgi2(b, OP_(ADD), ndl, C(0.58f));
    cgi2(b, OP_(MUL), ndl, nz);
    int shade = cg3(b, OP_(MAD), ndl, C(1.0f / 0.58f), C(0.0f));
    cg_op(b, OP_(MIX), shade, C(1.0f), shade, C(0.55f));
    int spec = cg3(b, OP_(SSTEP), C(0.92f), C(1.0f), ndl);
    cgi2(b, OP_(MUL), spec, C(0.12f));
    /* canvas weave where the paint is thin */
    int wx = cg2(b, OP_(DIV), px, sc.s), wy = cg2(b, OP_(DIV), py, sc.s);
    cgi2(b, OP_(MUL), wx, C(3.14159f / 1.7f));
    cgi2(b, OP_(MUL), wy, C(3.14159f / 1.7f));
    cg_op(b, OP_(SIN), wx, wx, 0, 0);
    cg_op(b, OP_(SIN), wy, wy, 0, 0);
    cgi2(b, OP_(MUL), wx, wy);
    int thin = cg3(b, OP_(SSTEP), C(0.5f), C(0.0f), h);
    cgi2(b, OP_(MUL), wx, thin);
    cg_op(b, OP_(MAD), wx, wx, C(0.07f), C(1.0f));
    cgi2(b, OP_(MUL), shade, wx);
    V3 c = {cg1(b, OP_(LDP), 0), cg1(b, OP_(LDP), 1), cg1(b, OP_(LDP), 2)};
    int cs[3] = {c.x, c.y, c.z};
    for (int ch = 0; ch < 3; ch++) {
        cgi2(b, OP_(MUL), cs[ch], shade);
        cgi2(b, OP_(ADD), cs[ch], spec);
        cg_op(b, OP_(SAT), cs[ch], cs[ch], 0, 0);
    }
    if (lb) letterbox(b, c);
    for (int ch = 0; ch < 3; ch++) cg_op(b, OP_(STP), ch, cs[ch], 0, 0);
}

/* ------------------------------------------------------------------ sketch */

static void pass_sketch(b1u_pb *b, uint64_t seed, float tint, int lb) {
    scl_t sc = scales(b);
    int px = cg1(b, OP_(ATTR), B1U_ATTR_X), py = cg1(b, OP_(ATTR), B1U_ATTR_Y);
    int u = cg1(b, OP_(ATTR), B1U_ATTR_U), v = cg1(b, OP_(ATTR), B1U_ATTR_V);
    int qx = cg2(b, OP_(DIV), px, sc.s), qy = cg2(b, OP_(DIV), py, sc.s); /* 540p pixel coords */
    V3 src = {cg1(b, OP_(LDP), PL_SRC), cg1(b, OP_(LDP), PL_SRC + 1), cg1(b, OP_(LDP), PL_SRC + 2)};
    int lum = cg1(b, OP_(LDP), PL_LUM);
    int tone = cg2(b, OP_(SUB), C(1.0f), lum);
    cg_op(b, OP_(MAX), tone, tone, C(0.0f), 0);
    cg_op(b, OP_(POW), tone, tone, C(1.25f), 0);
    /* paper tooth: graphite catches the peaks */
    int tooth = cg3(b, OP_(FBM2), cg2(b, OP_(MUL), qx, C(0.7f)), cg2(b, OP_(MUL), qy, C(0.7f)), C(2.0f));
    int ink = cg1(b, OP_(MOV), C(0.0f));
    float sd = (float)(seed % 991);
    /* three hatching families switched on by tone */
    const float ang[3] = {0.785f, -0.52f, 1.35f}, gap[3] = {4.2f, 3.4f, 2.7f}, th[3] = {0.18f, 0.42f, 0.66f};
    for (int k = 0; k < 3; k++) {
        SCOPE_BEGIN
        int wob = cg2(b, OP_(NOISE2), cg3(b, OP_(MAD), qx, C(0.006f), C(sd + k * 5.0f)), cg2(b, OP_(MUL), qy, C(0.006f)));
        cg_op(b, OP_(MAD), wob, wob, C(0.08f), C(ang[k]));
        int nx = cg1(b, OP_(COS), wob), ny = cg1(b, OP_(SIN), wob);
        int coord = cg2(b, OP_(MUL), qx, nx);
        cg_op(b, OP_(MAD), coord, qy, ny, coord);
        int along = cg2(b, OP_(MUL), qy, nx);
        cg_op(b, OP_(MAD), along, qx, cg1(b, OP_(NEG), ny), along);
        int jit = cg2(b, OP_(NOISE2), cg2(b, OP_(MUL), along, C(0.05f)), cg2(b, OP_(MUL), coord, C(0.2f)));
        cg_op(b, OP_(MAD), coord, jit, C(0.9f), coord);
        cgi2(b, OP_(MUL), coord, C(1.0f / gap[k]));
        int line = cg1(b, OP_(FLOOR), coord);
        int hl = cg2(b, OP_(HASH2), line, C(sd + k * 13.0f));
        cg_op(b, OP_(FRACT), coord, coord, 0, 0);
        cg_op(b, OP_(SUB), coord, coord, C(0.5f), 0);
        cg_op(b, OP_(ABS), coord, coord, 0, 0);
        cgi2(b, OP_(MUL), coord, C(gap[k])); /* distance to the line, 540p px */
        int on = cg3(b, OP_(SSTEP), C(th[k]), C(th[k] + 0.16f), tone);
        int wdt = cg3(b, OP_(MAD), tone, C(0.55f), C(0.25f));
        cgi2(b, OP_(MUL), wdt, on);
        int e = cg2(b, OP_(ADD), wdt, C(0.75f));
        int l = cg3(b, OP_(SSTEP), e, wdt, coord);
        /* pressure: strokes lift and break along their length */
        int pr = cg2(b, OP_(NOISE2), cg3(b, OP_(MAD), along, C(0.035f), cg2(b, OP_(MUL), hl, C(40.0f))), cg2(b, OP_(MUL), line, C(0.7f)));
        cg_op(b, OP_(SSTEP), pr, C(-0.25f), C(0.15f), pr);
        cgi2(b, OP_(MUL), l, pr);
        cgi2(b, OP_(MUL), l, on);
        cg_op(b, OP_(MAD), l, tooth, C(0.5f), l);
        cg_op(b, OP_(SAT), l, l, 0, 0);
        cgi2(b, OP_(MUL), l, on);
        cg_op(b, OP_(MUL), l, l, C(0.62f + 0.1f * k), 0);
        cgi2(b, OP_(MAX), ink, l);
        SCOPE_END
    }
    /* contours: luminance edges at two jittered offsets -> doubled, searching lines */
    for (int pass = 0; pass < 2; pass++) {
        SCOPE_BEGIN
        int jx = cg2(b, OP_(NOISE2), cg3(b, OP_(MAD), qx, C(0.02f), C(sd + 50.0f * pass)), cg2(b, OP_(MUL), qy, C(0.02f)));
        int jy = cg2(b, OP_(NOISE2), cg2(b, OP_(MUL), qx, C(0.02f)), cg3(b, OP_(MAD), qy, C(0.02f), C(sd + 70.0f * pass)));
        cgi2(b, OP_(MUL), jx, C(1.6f));
        cgi2(b, OP_(MUL), jy, C(1.6f));
        int uu = cg2(b, OP_(MUL), jx, sc.s);
        cg_op(b, OP_(MAD), uu, uu, sc.du, u);
        int vv = cg2(b, OP_(MUL), jy, sc.s);
        cg_op(b, OP_(MAD), vv, vv, sc.dv, v);
        int s1 = cg2(b, OP_(MUL), sc.s, C(1.2f));
        int gxv = cg_r(b), gyv = cg_r(b), t = cg_r(b), o1 = cg_r(b), o2 = cg_r(b);
        /* central differences of luminance */
        cg_op(b, OP_(MUL), o1, sc.du, s1, 0);
        cg_op(b, OP_(ADD), o2, uu, o1, 0);
        cg_op(b, OP_(SAMPLE), gxv, PL_LUM, o2, vv);
        cg_op(b, OP_(SUB), o2, uu, o1, 0);
        cg_op(b, OP_(SAMPLE), t, PL_LUM, o2, vv);
        cgi2(b, OP_(SUB), gxv, t);
        cg_op(b, OP_(MUL), o1, sc.dv, s1, 0);
        cg_op(b, OP_(ADD), o2, vv, o1, 0);
        cg_op(b, OP_(SAMPLE), gyv, PL_LUM, uu, o2);
        cg_op(b, OP_(SUB), o2, vv, o1, 0);
        cg_op(b, OP_(SAMPLE), t, PL_LUM, uu, o2);
        cgi2(b, OP_(SUB), gyv, t);
        int m = cg2(b, OP_(LEN2), gxv, gyv);
        int line = cg3(b, OP_(SSTEP), C(0.06f), C(0.2f), m);
        int pr = cg2(b, OP_(NOISE2), cg2(b, OP_(MUL), qx, C(0.05f)), cg3(b, OP_(MAD), qy, C(0.05f), C(sd + 90.0f * pass)));
        cg_op(b, OP_(SSTEP), pr, C(-0.45f), C(0.05f), pr);
        cgi2(b, OP_(MUL), line, pr);
        cg_op(b, OP_(MUL), line, line, C(pass ? 0.55f : 0.85f), 0);
        cgi2(b, OP_(MAX), ink, line);
        SCOPE_END
    }
    /* paper, a light wash of the scene's colour, graphite on top */
    int pk = cg3(b, OP_(MAD), tooth, C(0.05f), C(1.0f));
    V3 paper = {cg2(b, OP_(MUL), pk, C(0.965f)), cg2(b, OP_(MUL), pk, C(0.952f)), cg2(b, OP_(MUL), pk, C(0.918f))};
    if (tint > 0) {
        int tk = C(tint);
        int lt = cg2(b, OP_(ADD), lum, C(0.35f));
        cg_op(b, OP_(MIN), lt, lt, C(1.0f), 0);
        int sat = cg2(b, OP_(MAX), lt, C(0.2f));
        V3 w = {cg2(b, OP_(DIV), src.x, sat), cg2(b, OP_(DIV), src.y, sat), cg2(b, OP_(DIV), src.z, sat)};
        cg_op(b, OP_(MIN), w.x, w.x, C(1.0f), 0);
        cg_op(b, OP_(MIN), w.y, w.y, C(1.0f), 0);
        cg_op(b, OP_(MIN), w.z, w.z, C(1.0f), 0);
        cgi2(b, OP_(MUL), paper.x, cg3(b, OP_(MIX), C(1.0f), w.x, tk));
        cgi2(b, OP_(MUL), paper.y, cg3(b, OP_(MIX), C(1.0f), w.y, tk));
        cgi2(b, OP_(MUL), paper.z, cg3(b, OP_(MIX), C(1.0f), w.z, tk));
    }
    cg_op(b, OP_(MIX), paper.x, paper.x, C(0.15f), ink);
    cg_op(b, OP_(MIX), paper.y, paper.y, C(0.15f), ink);
    cg_op(b, OP_(MIX), paper.z, paper.z, C(0.18f), ink);
    if (lb) letterbox(b, paper);
    cg_op(b, OP_(STP), 0, paper.x, 0, 0);
    cg_op(b, OP_(STP), 1, paper.y, 0, 0);
    cg_op(b, OP_(STP), 2, paper.z, 0, 0);
}

/* ------------------------------------------------------------------ film */

/* Photochemical print: the frame weaves in the gate, highlights bloom red through the
 * emulsion (halation), grain clumps per dye layer and is strongest in the midtones,
 * exposure flickers, and the print carries dust and the odd scratch. All of it keyed on
 * the frame number, so every frame is different and every render identical. */
static void pass_film(b1u_pb *b, uint64_t seed, int lb) {
    scl_t sc = scales(b);
    float sd = (float)(seed % 983);
    int u = cg1(b, OP_(ATTR), B1U_ATTR_U), v = cg1(b, OP_(ATTR), B1U_ATTR_V);
    int px = cg1(b, OP_(ATTR), B1U_ATTR_X), py = cg1(b, OP_(ATTR), B1U_ATTR_Y);
    int fr = cg_u(B1U_U_FRAME);
    /* gate weave: sub-pixel drift, uniform across the frame */
    int wx = cg2(b, OP_(NOISE2), cg2(b, OP_(MUL), fr, C(0.13f)), C(sd + 0.5f));
    int wy = cg2(b, OP_(NOISE2), C(sd + 3.5f), cg2(b, OP_(MUL), fr, C(0.11f)));
    cgi2(b, OP_(MUL), wx, C(0.9f));
    cgi2(b, OP_(MUL), wy, C(1.3f));
    cgi2(b, OP_(MUL), wx, sc.s);
    cgi2(b, OP_(MUL), wy, sc.s);
    cg_op(b, OP_(MAD), wx, wx, sc.du, u);
    cg_op(b, OP_(MAD), wy, wy, sc.dv, v);
    V3 c = {cg3(b, OP_(SAMPLE), PL_SRC, wx, wy), cg3(b, OP_(SAMPLE), PL_SRC + 1, wx, wy), cg3(b, OP_(SAMPLE), PL_SRC + 2, wx, wy)};
    /* halation: highlights within ~8 px bleed red-orange into their surroundings */
    {
        int acc = cg1(b, OP_(MOV), C(0.0f));
        int r8 = cg2(b, OP_(MUL), sc.s, C(7.0f));
        for (int k = 0; k < 8; k++) {
            float a = (float)k * 0.785398f + 0.3f;
            int l = samp(b, PL_LUM, wx, wy, &sc, cosf(a), sinf(a), r8);
            cg_op(b, OP_(SSTEP), l, C(0.72f), C(1.0f), l);
            cgi2(b, OP_(ADD), acc, l);
            cg_f(b, l);
        }
        cgi2(b, OP_(MUL), acc, C(1.0f / 8.0f));
        cg_op(b, OP_(MAD), c.x, acc, C(0.16f), c.x);
        cg_op(b, OP_(MAD), c.y, acc, C(0.05f), c.y);
        cg_op(b, OP_(MAD), c.z, acc, C(0.01f), c.z);
        FREE(acc, r8);
    }
    /* print response: gentle S-curve and flicker */
    {
        int fl = cg2(b, OP_(NOISE2), cg2(b, OP_(MUL), fr, C(0.7f)), C(sd + 9.0f));
        cg_op(b, OP_(MAD), fl, fl, C(0.035f), C(1.0f));
        int cs[3] = {c.x, c.y, c.z};
        for (int ch = 0; ch < 3; ch++) {
            int x = cs[ch];
            cgi2(b, OP_(MUL), x, fl);
            cg_op(b, OP_(SAT), x, x, 0, 0);
            int t = cg2(b, OP_(MUL), x, x);
            cg_op(b, OP_(MUL), t, t, cg3(b, OP_(MAD), x, C(-2.0f), C(3.0f)), 0); /* smoothstep */
            cg_op(b, OP_(MIX), x, x, t, C(0.35f));
            cg_f(b, t);
        }
        cg_f(b, fl);
    }
    /* grain: two clump sizes per dye layer, weighted toward the midtones */
    {
        int l = cg2(b, OP_(MUL), c.x, C(0.3f));
        cg_op(b, OP_(MAD), l, c.y, C(0.59f), l);
        cg_op(b, OP_(MAD), l, c.z, C(0.11f), l);
        int mid = cg2(b, OP_(SUB), C(1.0f), l);
        cgi2(b, OP_(MUL), mid, l);
        cg_op(b, OP_(MAD), mid, mid, C(0.24f), C(0.02f));
        int qx = cg2(b, OP_(DIV), px, sc.s), qy = cg2(b, OP_(DIV), py, sc.s);
        int cs[3] = {c.x, c.y, c.z};
        for (int ch = 0; ch < 3; ch++) {
            int g = cg3(b, OP_(HASH3), qx, qy, cg2(b, OP_(ADD), fr, C(sd + 101.0f * ch)));
            int g2 = cg3(b, OP_(HASH3), cg2(b, OP_(MUL), qx, C(0.5f)), cg2(b, OP_(MUL), qy, C(0.5f)), cg2(b, OP_(ADD), fr, C(sd + 57.0f * ch + 7.0f)));
            cgi2(b, OP_(ADD), g, g2);
            cgi2(b, OP_(SUB), g, C(1.0f));
            cg_op(b, OP_(MAD), cs[ch], g, mid, cs[ch]);
            FREE(g, g2);
        }
        /* dust: a few dark specks per frame; a scratch on some frames */
        int dcx = cg2(b, OP_(MUL), qx, C(0.25f)), dcy = cg2(b, OP_(MUL), qy, C(0.25f));
        int dh = cg3(b, OP_(HASH3), dcx, dcy, cg2(b, OP_(ADD), fr, C(sd + 313.0f)));
        cg_op(b, OP_(GT), dh, dh, C(0.99965f), 0);
        cg_op(b, OP_(FRACT), dcx, dcx, 0, 0);
        cg_op(b, OP_(FRACT), dcy, dcy, 0, 0);
        cgi2(b, OP_(SUB), dcx, C(0.5f));
        cgi2(b, OP_(SUB), dcy, C(0.5f));
        cg_op(b, OP_(LEN2), dcx, dcx, dcy, 0);
        cg_op(b, OP_(SSTEP), dcx, C(0.32f), C(0.12f), dcx); /* round speck */
        cgi2(b, OP_(MUL), dh, dcx);
        FREE(dcx, dcy);
        int sh = cg2(b, OP_(HASH2), fr, C(sd + 17.0f));
        int sxp = cg2(b, OP_(HASH2), fr, C(sd + 23.0f));
        cgi2(b, OP_(MUL), sxp, cg_u(B1U_U_WIDTH));
        cg_op(b, OP_(SUB), sxp, px, sxp, 0);
        cg_op(b, OP_(ABS), sxp, sxp, 0, 0);
        int scr = cg3(b, OP_(SSTEP), cg2(b, OP_(MUL), sc.s, C(1.2f)), C(0.0f), sxp);
        cg_op(b, OP_(GT), sh, sh, C(0.86f), 0);
        cgi2(b, OP_(MUL), scr, sh);
        cg_op(b, OP_(NOISE2), sh, cg2(b, OP_(MUL), qy, C(0.03f)), cg2(b, OP_(ADD), fr, C(sd)), 0);
        cg_op(b, OP_(SSTEP), sh, C(-0.2f), C(0.3f), sh);
        cgi2(b, OP_(MUL), scr, sh);
        cgi2(b, OP_(MUL), scr, C(0.35f));
        cg_op(b, OP_(MAX), dh, dh, scr, 0);
        cg_op(b, OP_(MAD), dh, dh, C(-0.75f), C(1.0f));
        for (int ch = 0; ch < 3; ch++) cgi2(b, OP_(MUL), cs[ch], dh);
        /* vignette of the projector lens */
        int du = cg2(b, OP_(SUB), u, C(0.5f)), dv = cg2(b, OP_(SUB), v, C(0.5f));
        int r2 = cg2(b, OP_(MUL), du, du);
        cg_op(b, OP_(MAD), r2, dv, dv, r2);
        cg_op(b, OP_(MAD), r2, r2, C(-0.35f), C(1.0f));
        for (int ch = 0; ch < 3; ch++) {
            cgi2(b, OP_(MUL), cs[ch], r2);
            cg_op(b, OP_(SAT), cs[ch], cs[ch], 0, 0);
        }
    }
    if (lb) letterbox(b, c);
    cg_op(b, OP_(STP), 0, c.x, 0, 0);
    cg_op(b, OP_(STP), 1, c.y, 0, 0);
    cg_op(b, OP_(STP), 2, c.z, 0, 0);
}

/* ------------------------------------------------------------------ entry */

int b1u_finish_append(const b1u_scene *s, b1u_program *p, char *err, size_t errn) {
    if (s->finish == B1U_FINISH_NONE) return 0;
    if (p->nplanes < 16) p->nplanes = 16;
    b1u_pb pb;
    b1u_pb_init(&pb, p);
    b1u_pb *b = &pb;
    barrier(b);
    pass_source(b);
    barrier(b);
    if (s->finish == B1U_FINISH_FILM) {
        pass_film(b, s->seed, s->mode == B1U_MODE_PAINT && b1u_paint_letterbox(s));
        b1u_pb_op(b, OP_(HALT), 0, 0, 0, 0);
        int rc = b1u_pb_finish(b);
        if (rc) snprintf(err, errn, "finish: %s", pb.errmsg);
        b1u_pb_free(b);
        b1u_program_meta(p, "finish", "film");
        return rc;
    }
    pass_tensor(b);
    barrier(b);
    pass_blur(b, PL_J, PL_JT, 1);
    barrier(b);
    pass_blur(b, PL_JT, PL_J, 0);
    barrier(b);
    if (s->finish == B1U_FINISH_OIL) {
        for (int li = 0; li < 3; li++) {
            pass_cells(b, li, s->seed);
            barrier(b);
            pass_layer(b, li, s->seed);
            barrier(b);
        }
        pass_impasto(b, s->mode == B1U_MODE_PAINT && b1u_paint_letterbox(s));
    } else {
        pass_sketch(b, s->seed, s->finish == B1U_FINISH_SKETCH ? 0.28f : 0.0f, s->mode == B1U_MODE_PAINT && b1u_paint_letterbox(s));
    }
    b1u_pb_op(b, OP_(HALT), 0, 0, 0, 0);
    int rc = b1u_pb_finish(b);
    if (rc) snprintf(err, errn, "finish: %s", pb.errmsg);
    b1u_pb_free(b);
    b1u_program_meta(p, "finish", s->finish == B1U_FINISH_OIL ? "oil" : s->finish == B1U_FINISH_SKETCH ? "sketch" : "graphite");
    return rc;
}
