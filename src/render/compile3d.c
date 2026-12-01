/*
 * B1U 3D scene compiler: scene IR -> atom program.
 *
 * Pass 1 (per atom): camera ray, sphere-traced signed-distance scene (objects, terrain,
 *   water, figures), normals, materials + procedural patterns, sun light with soft
 *   shadows, ambient occlusion, sky/clouds/stars/aurora, fog, reflections.
 *   Writes lit colour (planes 4-6), depth (7), material id (8), luminance (9).
 * Pass 2 (per atom, neighbour reads): ink outlines, bloom, weather layers, style
 *   transforms, tone mapping, vignette, grain, display encoding -> planes 0-2.
 *
 * Register discipline: the scene distance function `map` is a subroutine that owns
 * registers r38..r63 (IO in r38..r42); the main body owns r0..r37.
 */
#include "b1u/scene.h"
#include "cg.h"

#include <stdlib.h>
#include <string.h>

/* map subroutine register window: IO at MAPBASE..MAPBASE+4, temporaries above */
#define MAPBASE 38
#define RP0 (MAPBASE + 0)
#define RP1 (MAPBASE + 1)
#define RP2 (MAPBASE + 2)
#define RD (MAPBASE + 3)
#define RM (MAPBASE + 4)
#define RQ (MAPBASE + 5) /* input: distance below which bounded parts are evaluated exactly */

#define ID_TERRAIN 200.0f
#define ID_WATER 201.0f
#define ID_FIG 210.0f

typedef struct {
    float alb[3], alb2[3], rough, metal, emit, pscale;
    int pattern;
} cmat;

typedef struct {
    const b1u_scene *s;
    b1u_pb *b;
    cmat mats[B1U_MAX_MATS + 16];
    int nm;
    int fig_mat0; /* first figure material index */
    float tmax;
    float ymax;   /* conservative scene ceiling: rays above it heading up cannot hit anything */
} cctx;

static float lin(float c) { return powf(b1u_clampf(c, 0.0f, 1.0f), 2.2f); }
static void lin3(const float *in, float *out) {
    for (int i = 0; i < 3; i++) out[i] = lin(in[i]);
}

static uint64_t window_main(void) { return ~((1ULL << MAPBASE) - 1); }
static uint64_t window_map(void) { return ((1ULL << MAPBASE) - 1) | (0x3FULL << MAPBASE); }

/* ------------------------------------------------------------------ primitives */

static int prim_sphere(b1u_pb *b, V3 q, int r) {
    int l = v3len(b, q);
    cgi2(b, OP_(SUB), l, r);
    return l;
}

static int prim_box(b1u_pb *b, V3 q, int bx, int by, int bz, float round) {
    int rr = cg_c(b, round);
    int ax = cg1(b, OP_(ABS), q.x), ay = cg1(b, OP_(ABS), q.y), az = cg1(b, OP_(ABS), q.z);
    int t = cg2(b, OP_(SUB), bx, rr); cgi2(b, OP_(SUB), ax, t); cg_f(b, t);
    t = cg2(b, OP_(SUB), by, rr); cgi2(b, OP_(SUB), ay, t); cg_f(b, t);
    t = cg2(b, OP_(SUB), bz, rr); cgi2(b, OP_(SUB), az, t); cg_f(b, t);
    int z = cg_c(b, 0.0f);
    int mx = cg2(b, OP_(MAX), ax, z), my = cg2(b, OP_(MAX), ay, z), mz = cg2(b, OP_(MAX), az, z);
    int out = cg3(b, OP_(LEN3), mx, my, mz);
    cg_f(b, mx); cg_f(b, my); cg_f(b, mz);
    int in = cg2(b, OP_(MAX), ay, az);
    cgi2(b, OP_(MAX), in, ax);
    cgi2(b, OP_(MIN), in, z);
    cgi2(b, OP_(ADD), out, in);
    cgi2(b, OP_(SUB), out, rr);
    cg_f(b, in); cg_f(b, ax); cg_f(b, ay); cg_f(b, az);
    return out;
}

static int prim_torus(b1u_pb *b, V3 q, int R, int r) {
    int l = cg2(b, OP_(LEN2), q.x, q.z);
    cgi2(b, OP_(SUB), l, R);
    int d = cg2(b, OP_(LEN2), l, q.y);
    cgi2(b, OP_(SUB), d, r);
    cg_f(b, l);
    return d;
}

static int prim_cyl(b1u_pb *b, V3 q, int r, int h) {
    int dx = cg2(b, OP_(LEN2), q.x, q.z);
    cgi2(b, OP_(SUB), dx, r);
    int dy = cg1(b, OP_(ABS), q.y);
    cgi2(b, OP_(SUB), dy, h);
    int z = cg_c(b, 0.0f);
    int in = cg2(b, OP_(MAX), dx, dy);
    cgi2(b, OP_(MIN), in, z);
    cgi2(b, OP_(MAX), dx, z);
    cgi2(b, OP_(MAX), dy, z);
    int out = cg2(b, OP_(LEN2), dx, dy);
    cgi2(b, OP_(ADD), out, in);
    cg_f(b, dx); cg_f(b, dy); cg_f(b, in);
    return out;
}

static int prim_capsule(b1u_pb *b, V3 q, int r, int h) {
    int nh = cg1(b, OP_(NEG), h);
    int cy = cg3(b, OP_(CLAMP), q.y, nh, h);
    int yy = cg2(b, OP_(SUB), q.y, cy);
    int d = cg3(b, OP_(LEN3), q.x, yy, q.z);
    cgi2(b, OP_(SUB), d, r);
    cg_f(b, nh); cg_f(b, cy); cg_f(b, yy);
    return d;
}

/* cone / pyramid: apex up, occupying y in [-h, h]; radius at base = r.  cheb=1 -> square */
static int prim_cone(b1u_pb *b, V3 q, int r, int h, float rr, float hh, int cheb) {
    int rad;
    if (cheb) {
        int ax = cg1(b, OP_(ABS), q.x), az = cg1(b, OP_(ABS), q.z);
        rad = cg2(b, OP_(MAX), ax, az);
        cg_f(b, ax); cg_f(b, az);
    } else rad = cg2(b, OP_(LEN2), q.x, q.z);
    /* width at height y: r * (h - y) / (2h) */
    int w = cg2(b, OP_(SUB), h, q.y);
    int k = cg_c(b, rr / (2.0f * hh));
    cgi2(b, OP_(MUL), w, k);
    cgi2(b, OP_(SUB), rad, w);
    float cs = (2.0f * hh) / sqrtf(4.0f * hh * hh + rr * rr);
    cgi2(b, OP_(MUL), rad, cg_c(b, cs));
    int dy = cg1(b, OP_(ABS), q.y);
    cgi2(b, OP_(SUB), dy, h);
    cgi2(b, OP_(MAX), rad, dy);
    cg_f(b, w); cg_f(b, dy);
    return rad;
}

static int prim_octa(b1u_pb *b, V3 q, int s) {
    int ax = cg1(b, OP_(ABS), q.x), ay = cg1(b, OP_(ABS), q.y), az = cg1(b, OP_(ABS), q.z);
    cgi2(b, OP_(ADD), ax, ay);
    cgi2(b, OP_(ADD), ax, az);
    cgi2(b, OP_(SUB), ax, s);
    cgi2(b, OP_(MUL), ax, cg_c(b, 0.57735f));
    cg_f(b, ay); cg_f(b, az);
    return ax;
}

static int prim_rock(b1u_pb *b, V3 q, int r, float rv) {
    int l = v3len(b, q);
    cgi2(b, OP_(SUB), l, r);
    int f = cg_c(b, 1.7f / rv);
    int nx = cg2(b, OP_(MUL), q.x, f), ny = cg2(b, OP_(MUL), q.y, f), nz = cg2(b, OP_(MUL), q.z, f);
    int n = cg3(b, OP_(NOISE3), nx, ny, nz);
    cg_op(b, OP_(MAD), l, n, cg_c(b, rv * 0.35f), l);
    cgi2(b, OP_(MUL), l, cg_c(b, 0.7f));
    cg_f(b, nx); cg_f(b, ny); cg_f(b, nz); cg_f(b, n);
    return l;
}

static int prim_halfsphere(b1u_pb *b, V3 q, int r) {
    int l = v3len(b, q);
    cgi2(b, OP_(SUB), l, r);
    int ny = cg1(b, OP_(NEG), q.y);
    cgi2(b, OP_(MAX), l, ny);
    cg_f(b, ny);
    return l;
}

/* rotate (x, z) by angle slot (about y) in place */
static void rot2(b1u_pb *b, int *x, int *z, int ang) {
    int c = cg1(b, OP_(COS), ang), s = cg1(b, OP_(SIN), ang);
    int nx = cg2(b, OP_(MUL), *x, c);
    int t = cg2(b, OP_(MUL), *z, s);
    cgi2(b, OP_(SUB), nx, t);
    cg_f(b, t);
    int nz = cg2(b, OP_(MUL), *x, s);
    cg_op(b, OP_(MAD), nz, *z, c, nz);
    cg_f(b, c); cg_f(b, s);
    cg_f(b, *x); cg_f(b, *z);
    *x = nx;
    *z = nz;
}

static void rot2c(b1u_pb *b, int *x, int *z, float ang) {
    if (fabsf(ang) < 1e-6f) return;
    int c = cg_c(b, cosf(ang)), s = cg_c(b, sinf(ang));
    int nx = cg2(b, OP_(MUL), *x, c);
    int t = cg2(b, OP_(MUL), *z, s);
    cgi2(b, OP_(SUB), nx, t);
    cg_f(b, t);
    int nz = cg2(b, OP_(MUL), *x, s);
    cg_op(b, OP_(MAD), nz, *z, c, nz);
    cg_f(b, *x); cg_f(b, *z);
    *x = nx;
    *z = nz;
}

/* time phase slot: time * speed + phase */
static int tphase(b1u_pb *b, float speed, float phase) {
    return cg3(b, OP_(MAD), cg_u(B1U_U_TIME), cg_c(b, speed), cg_c(b, phase));
}

/* ------------------------------------------------------------------ objects */

static int gen_object(cctx *cx, const b1u_object *o) {
    b1u_pb *b = cx->b;
    V3 q = {cg2(b, OP_(SUB), RP0, cg_c(b, o->pivot[0])), cg2(b, OP_(SUB), RP1, cg_c(b, o->pivot[1])),
            cg2(b, OP_(SUB), RP2, cg_c(b, o->pivot[2]))};
    if (o->dyn > 0) {
        int base = B1U_U_P0 + o->dyn;
        cgi2(b, OP_(SUB), q.x, cg_u(base));
        cgi2(b, OP_(SUB), q.y, cg_u(base + 1));
        cgi2(b, OP_(SUB), q.z, cg_u(base + 2));
    }
    float amp = o->anim_amp > 0 ? o->anim_amp : 0.3f;
    float spd = o->anim_speed != 0 ? o->anim_speed : 1.0f;
    if (o->anim & B1U_ANIM_BOB) {
        int ph = tphase(b, spd * 1.3f, o->phase);
        int s = cg1(b, OP_(SIN), ph);
        cg_op(b, OP_(MAD), q.y, s, cg_c(b, -amp), q.y);
        cg_f(b, ph); cg_f(b, s);
    }
    if (o->anim & B1U_ANIM_BOUNCE) {
        int ph = tphase(b, spd * 2.2f, o->phase);
        int s = cg1(b, OP_(SIN), ph);
        cgi2(b, OP_(ABS), s, s);
        cg_op(b, OP_(ABS), s, s, 0, 0);
        cg_op(b, OP_(MAD), q.y, s, cg_c(b, -amp * 3.0f), q.y);
        cg_f(b, ph); cg_f(b, s);
    }
    if (o->anim & B1U_ANIM_SPIN) {
        int ph = tphase(b, -spd * 0.6f, o->phase);
        rot2(b, &q.x, &q.z, ph);
        cg_f(b, ph);
    }
    if (o->anim & B1U_ANIM_SWAY) {
        int ph = tphase(b, spd * 0.9f, o->phase);
        int s = cg1(b, OP_(SIN), ph);
        cgi2(b, OP_(MUL), s, cg_c(b, 0.12f * amp / 0.3f));
        /* sway around the base: rotate (x, y) about z */
        rot2(b, &q.x, &q.y, s);
        cg_f(b, ph); cg_f(b, s);
    }
    /* move from pivot frame to object frame */
    float off[3] = {o->pos[0] - o->pivot[0], o->pos[1] - o->pivot[1], o->pos[2] - o->pivot[2]};
    if (off[0] != 0.0f) cgi2(b, OP_(SUB), q.x, cg_c(b, off[0]));
    if (off[1] != 0.0f) cgi2(b, OP_(SUB), q.y, cg_c(b, off[1]));
    if (off[2] != 0.0f) cgi2(b, OP_(SUB), q.z, cg_c(b, off[2]));
    /* limited repetition */
    int idx = -1, idz = -1;
    for (int ax = 0; ax < 2; ax++) {
        if (o->rep_n[ax] <= 0) continue;
        int *qa = ax == 0 ? &q.x : &q.z;
        int sp = cg_c(b, o->rep_s[ax]);
        int id = cg2(b, OP_(DIV), *qa, sp);
        cg_op(b, OP_(ROUND), id, id, 0, 0);
        cg_op(b, OP_(CLAMP), id, id, cg_c(b, -(float)o->rep_n[ax]), cg_c(b, (float)o->rep_n[ax]));
        int t = cg2(b, OP_(MUL), id, sp);
        cgi2(b, OP_(SUB), *qa, t);
        cg_f(b, t);
        if (ax == 0) idx = id; else idz = id;
    }
    float sx = o->size[0], sy = o->size[1], sz = o->size[2];
    int Sx = cg_c(b, sx), Sy = cg_c(b, sy), Sz = cg_c(b, sz);
    int vary_reg = -1;
    if (o->vary && (idx >= 0 || idz >= 0)) {
        int hx = idx >= 0 ? idx : cg_c(b, 0.0f), hz = idz >= 0 ? idz : cg_c(b, 0.0f);
        int hxs = cg2(b, OP_(ADD), hx, cg_c(b, 0.37f + (float)(o->mat * 13 % 97)));
        int h = cg2(b, OP_(HASH2), hxs, hz);
        cg_f(b, hxs);
        /* height factor 0.45 .. 1.6 */
        int fac = cg3(b, OP_(MAD), h, cg_c(b, 1.15f), cg_c(b, 0.45f));
        vary_reg = cg2(b, OP_(MUL), Sy, fac);
        /* keep base on the ground: shift by (sy - sy') */
        int shift = cg2(b, OP_(SUB), Sy, vary_reg);
        cgi2(b, OP_(ADD), q.y, shift);
        /* jitter position slightly */
        int j = cg2(b, OP_(HASH2), hz, hx);
        cg_op(b, OP_(MAD), j, j, cg_c(b, 0.5f), cg_c(b, -0.25f));
        int js = cg2(b, OP_(MUL), j, cg_c(b, (o->rep_s[0] > 0 ? o->rep_s[0] : 1.0f) * 0.3f));
        cgi2(b, OP_(ADD), q.x, js);
        cg_f(b, j); cg_f(b, js);
        cg_f(b, shift); cg_f(b, fac); cg_f(b, h);
        Sy = vary_reg;
    }
    int absent = -1, cellgap = -1;
    if (o->sparse && (idx >= 0 || idz >= 0)) {
        /* presence = hash(cell) < density; must match b1u_sparse_present() on the host */
        int hx = idx >= 0 ? idx : cg_c(b, 0.0f), hz = idz >= 0 ? idz : cg_c(b, 0.0f);
        int hxs = cg2(b, OP_(ADD), hx, cg_c(b, 7.31f + (float)o->mat));
        int h = cg2(b, OP_(HASH2), hxs, hz);
        absent = cg2(b, OP_(GE), h, cg_c(b, o->density));
        /* empty cell: step at most to the cell boundary */
        cellgap = cg1(b, OP_(MOV), cg_c(b, 1e5f));
        for (int ax = 0; ax < 2; ax++) {
            if (o->rep_n[ax] <= 0) continue;
            int qa = ax == 0 ? q.x : q.z;
            float ext = fmaxf(o->size[0], fmaxf(o->size[1], o->size[2])) + o->anim_amp;
            float clear = fmaxf(o->rep_s[ax] * 0.5f - ext, 0.0f);
            int g = cg1(b, OP_(ABS), qa);
            cg_op(b, OP_(SUB), g, cg_c(b, o->rep_s[ax] * 0.5f), g, 0);
            cgi2(b, OP_(MAX), g, cg_c(b, 0.0f));
            cgi2(b, OP_(ADD), g, cg_c(b, clear + 0.02f));
            cgi2(b, OP_(MIN), cellgap, g);
            cg_f(b, g);
        }
        cg_f(b, hxs); cg_f(b, h);
    }
    if (idx >= 0) cg_f(b, idx);
    if (idz >= 0) cg_f(b, idz);
    /* static orientation */
    rot2c(b, &q.x, &q.z, o->rot[1]);
    rot2c(b, &q.y, &q.z, o->rot[0]);
    rot2c(b, &q.x, &q.y, o->rot[2]);
    int pulse = -1;
    if (o->anim & B1U_ANIM_PULSE) {
        int ph = tphase(b, spd * 2.0f, o->phase);
        int s = cg1(b, OP_(SIN), ph);
        pulse = cg3(b, OP_(MAD), s, cg_c(b, amp * 0.35f), cg_c(b, 1.0f));
        int inv = cg1(b, OP_(RCP), pulse);
        cgi2(b, OP_(MUL), q.x, inv);
        cgi2(b, OP_(MUL), q.y, inv);
        cgi2(b, OP_(MUL), q.z, inv);
        cg_f(b, ph); cg_f(b, s); cg_f(b, inv);
    }
    int d;
    switch (o->shape) {
    case B1U_SH_SPHERE: d = prim_sphere(b, q, Sx); break;
    case B1U_SH_BOX: d = prim_box(b, q, Sx, Sy, Sz, o->round); break;
    case B1U_SH_TORUS: d = prim_torus(b, q, Sx, Sy); break;
    case B1U_SH_CYLINDER: d = prim_cyl(b, q, Sx, Sy); break;
    case B1U_SH_CAPSULE: d = prim_capsule(b, q, Sx, Sy); break;
    case B1U_SH_CONE: d = prim_cone(b, q, Sx, Sy, sx, sy, 0); break;
    case B1U_SH_PYRAMID: d = prim_cone(b, q, Sx, Sy, sx, sy, 1); break;
    case B1U_SH_OCTA: d = prim_octa(b, q, Sx); break;
    case B1U_SH_ROCK: d = prim_rock(b, q, Sx, sx); break;
    case B1U_SH_HALFSPHERE: d = prim_halfsphere(b, q, Sx); break;
    default: d = prim_sphere(b, q, Sx); break;
    }
    if (pulse >= 0) {
        cgi2(b, OP_(MUL), d, pulse);
        cg_f(b, pulse);
    }
    if (vary_reg >= 0) cg_f(b, vary_reg);
    if (absent >= 0) {
        cg_op(b, OP_(SEL), d, absent, cellgap, d);
        cg_f(b, absent);
        cg_f(b, cellgap);
    }
    v3free(b, q);
    (void)Sz;
    return d;
}

/* ------------------------------------------------------------------ terrain */

static int gen_terrain_height(cctx *cx, int x, int z, int detail) {
    b1u_pb *b = cx->b;
    const b1u_scene *s = cx->s;
    /* per-atom LOD: keep octaves whose wavelength exceeds ~2 pixels at this distance */
    float sc0 = s->terrain_scale > 0 ? s->terrain_scale : 0.08f;
    int dx = cg2(b, OP_(SUB), x, cg_u(B1U_U_CAMX));
    int dz = cg2(b, OP_(SUB), z, cg_u(B1U_U_CAMZ));
    int dist = cg2(b, OP_(LEN2), dx, dz);
    cg_f(b, dx); cg_f(b, dz);
    cgi2(b, OP_(MAX), dist, cg_c(b, 1.0f));
    int oct = cg2(b, OP_(MUL), dist, cg_c(b, sc0 * 1.9f));
    cg_op(b, OP_(DIV), oct, cg_u(B1U_U_HEIGHT), oct, 0);
    cg_op(b, OP_(LOG), oct, oct, 0, 0);
    cg_op(b, OP_(MUL), oct, oct, cg_c(b, 1.4426950f), 0);
    cg_op(b, OP_(CLAMP), oct, oct, cg_c(b, 2.0f), cg_c(b, detail ? 7.0f : 4.0f));
    cg_f(b, dist);
    float sc = s->terrain_scale > 0 ? s->terrain_scale : 0.08f;
    int X = cg2(b, OP_(MUL), x, cg_c(b, sc)), Z = cg2(b, OP_(MUL), z, cg_c(b, sc));
    int h;
    switch (s->terrain) {
    case B1U_TER_PLANE:
        h = cg1(b, OP_(MOV), cg_c(b, 0.0f));
        break;
    case B1U_TER_MOUNTAINS: {
        int n0 = cg3(b, OP_(FBM2), X, Z, oct);
        int n = cg1(b, OP_(ABS), n0);
        int r = cg3(b, OP_(MAD), n, cg_c(b, -2.2f), cg_c(b, 1.0f));
        cgi2(b, OP_(MAX), r, cg_c(b, 0.0f));
        cgi2(b, OP_(MUL), r, r);
        /* valley near origin so the subject stays visible */
        int rad = cg2(b, OP_(LEN2), x, z);
        int fall = cg3(b, OP_(SSTEP), cg_c(b, 4.0f), cg_c(b, 28.0f), rad);
        /* gentle valley floor reuses the same noise stack (no second fBm) */
        int lo = cg2(b, OP_(MUL), n0, cg_c(b, 0.15f));
        cg_f(b, n0);
        h = cg3(b, OP_(MIX), lo, r, fall);
        cgi2(b, OP_(MUL), h, cg_c(b, s->terrain_height));
        cg_f(b, n); cg_f(b, r); cg_f(b, rad); cg_f(b, fall); cg_f(b, lo);
        break;
    }
    case B1U_TER_DUNES: {
        int n = cg3(b, OP_(FBM2), X, Z, oct);
        int w = cg3(b, OP_(MAD), X, cg_c(b, 2.2f), cg_c(b, 0.0f));
        cg_op(b, OP_(MAD), w, n, cg_c(b, 3.0f), w);
        cg_op(b, OP_(MAD), w, Z, cg_c(b, 0.7f), w);
        int sn = cg1(b, OP_(SIN), w);
        cg_op(b, OP_(MAD), sn, sn, cg_c(b, 0.5f), cg_c(b, 0.5f));
        cgi2(b, OP_(MUL), sn, sn);
        h = cg3(b, OP_(MAD), n, cg_c(b, 0.5f), sn);
        cgi2(b, OP_(MUL), h, cg_c(b, s->terrain_height));
        cg_f(b, n); cg_f(b, w); cg_f(b, sn);
        break;
    }
    case B1U_TER_ISLANDS: {
        int n = cg3(b, OP_(FBM2), X, Z, oct);
        h = cg3(b, OP_(MAD), n, cg_c(b, s->terrain_height * 2.0f), cg_c(b, -s->terrain_height * 0.15f));
        cg_f(b, n);
        break;
    }
    default: { /* hills */
        int n = cg3(b, OP_(FBM2), X, Z, oct);
        h = cg2(b, OP_(MUL), n, cg_c(b, s->terrain_height));
        cg_f(b, n);
        break;
    }
    }
    cg_f(b, X); cg_f(b, Z);
    cg_f(b, oct);
    return h;
}

/* ------------------------------------------------------------------ figures (humanoids) */
/* joint order matches the choreography module */
enum { J_PELVIS, J_CHEST, J_NECK, J_HEAD, J_LSH, J_LEL, J_LHA, J_RSH, J_REL, J_RHA, J_LHIP, J_LKN, J_LFT, J_RHIP, J_RKN, J_RFT };

static V3 joint(int fig, int j) { return v3u(B1U_R3_FIG + (fig * B1U_FIG_JOINTS + j) * 3); }

/* capsule between two joint uniforms */
static int seg_dist(b1u_pb *b, int fig, int ja, int jb, float r) {
    V3 A = joint(fig, ja), B = joint(fig, jb);
    V3 P = {RP0, RP1, RP2};
    V3 pa = v3sub(b, P, A), ba = v3sub(b, B, A);
    int num = v3dot(b, pa, ba), den = v3dot(b, ba, ba);
    cgi2(b, OP_(MAX), den, cg_c(b, 1e-5f));
    int h = cg2(b, OP_(DIV), num, den);
    cg_op(b, OP_(SAT), h, h, 0, 0);
    cg_op(b, OP_(NEG), h, h, 0, 0);
    V3 q = v3mad(b, ba, h, pa);
    int d = v3len(b, q);
    cgi2(b, OP_(SUB), d, cg_c(b, r));
    v3free(b, pa); v3free(b, ba); v3free(b, q);
    cg_f(b, num); cg_f(b, den); cg_f(b, h);
    return d;
}

static void fig_union(b1u_pb *b, int *acc, int *macc, int d, float mid) {
    if (*acc < 0) {
        *acc = d;
        *macc = cg1(b, OP_(MOV), cg_c(b, mid));
        return;
    }
    int lt = cg2(b, OP_(LT), d, *acc);
    cg_op(b, OP_(SEL), *macc, lt, cg_c(b, mid), *macc);
    cgi2(b, OP_(MIN), *acc, d);
    cg_f(b, lt);
    cg_f(b, d);
}

/* figure limb groups: each has a host-computed bounding sphere (uniforms) so tiles that
 * are only near one limb evaluate only that limb */
enum { FG_TORSO = 0, FG_LARM, FG_RARM, FG_LLEG, FG_RLEG, FG_COUNT };

static V3 group_center(int fig, int g) { return v3u(B1U_R3_FIGEXTRA + (fig * FG_COUNT + g) * 4); }
static int group_radius(int fig, int g) { return cg_u(B1U_R3_FIGEXTRA + (fig * FG_COUNT + g) * 4 + 3); }

static void fig_group_exact(b1u_pb *b, int f, int g, float r, float base, int *acc, int *macc) {
    V3 P = {RP0, RP1, RP2};
    switch (g) {
    case FG_TORSO: {
        fig_union(b, acc, macc, seg_dist(b, f, J_PELVIS, J_CHEST, r * 1.9f), base + 1);
        fig_union(b, acc, macc, seg_dist(b, f, J_LSH, J_RSH, r * 1.05f), base + 1);
        fig_union(b, acc, macc, seg_dist(b, f, J_LHIP, J_RHIP, r * 1.3f), base + 2);
        V3 H = joint(f, J_HEAD);
        V3 d3 = v3sub(b, P, H);
        int hd = v3len(b, d3);
        cgi2(b, OP_(SUB), hd, cg_c(b, 0.115f * r / 0.085f));
        fig_union(b, acc, macc, hd, base + 0);
        int hy = cg2(b, OP_(SUB), d3.y, cg_c(b, 0.035f * r / 0.085f));
        int hl = cg3(b, OP_(LEN3), d3.x, hy, d3.z);
        cgi2(b, OP_(SUB), hl, cg_c(b, 0.125f * r / 0.085f));
        int cut = cg2(b, OP_(SUB), cg_c(b, -0.01f * r / 0.085f), d3.y);
        cgi2(b, OP_(MAX), hl, cut);
        cg_f(b, cut); cg_f(b, hy);
        fig_union(b, acc, macc, hl, base + 3);
        v3free(b, d3);
        fig_union(b, acc, macc, seg_dist(b, f, J_NECK, J_HEAD, r * 0.6f), base + 0);
        fig_union(b, acc, macc, seg_dist(b, f, J_CHEST, J_NECK, r * 0.75f), base + 0);
        break;
    }
    case FG_LARM:
    case FG_RARM: {
        int sh = g == FG_LARM ? J_LSH : J_RSH, el = g == FG_LARM ? J_LEL : J_REL, ha = g == FG_LARM ? J_LHA : J_RHA;
        fig_union(b, acc, macc, seg_dist(b, f, sh, el, r * 0.82f), base + 1);
        fig_union(b, acc, macc, seg_dist(b, f, el, ha, r * 0.68f), base + 0);
        V3 Hh = joint(f, ha);
        V3 a = v3sub(b, P, Hh);
        int da = v3len(b, a);
        cgi2(b, OP_(SUB), da, cg_c(b, r * 0.95f));
        v3free(b, a);
        fig_union(b, acc, macc, da, base + 0);
        break;
    }
    default: {
        int hp = g == FG_LLEG ? J_LHIP : J_RHIP, kn = g == FG_LLEG ? J_LKN : J_RKN, ft = g == FG_LLEG ? J_LFT : J_RFT;
        fig_union(b, acc, macc, seg_dist(b, f, hp, kn, r * 1.12f), base + 2);
        fig_union(b, acc, macc, seg_dist(b, f, kn, ft, r * 0.9f), base + 2);
        break;
    }
    }
}

/* union a distance/material pair into the scene accumulators */
static void scene_union(b1u_pb *b, int d, int m) {
    int lt = cg2(b, OP_(LT), d, RD);
    cg_op(b, OP_(SEL), RM, lt, m, RM);
    cg_op(b, OP_(MIN), RD, RD, d, 0);
    cg_f(b, lt);
}

static void gen_figures(cctx *cx) {
    b1u_pb *b = cx->b;
    const b1u_scene *s = cx->s;
    V3 P = {RP0, RP1, RP2};
    for (int f = 0; f < s->nfigures; f++) {
        float base = (float)(cx->fig_mat0 + f * 4);
        float hscale = s->figs[f].height > 0 ? s->figs[f].height / 1.75f : 1.0f;
        float r = 0.085f * hscale;
        /* outer test: whole figure */
        V3 pel = joint(f, J_PELVIS);
        V3 dp = v3sub(b, P, pel);
        int bd = v3len(b, dp);
        v3free(b, dp);
        cgi2(b, OP_(SUB), bd, cg_c(b, 1.6f * hscale));
        int near = cg2(b, OP_(LT), bd, RQ);
        int skip = b1u_pb_label(b), done = b1u_pb_label(b);
        b1u_pb_jmp(b, OP_(JNONE), near, skip);
        for (int g = 0; g < FG_COUNT; g++) {
            /* group bound; lanes not near the group use it (per-lane, tile independent) */
            V3 C = group_center(f, g);
            V3 dc = v3sub(b, P, C);
            int gd = v3len(b, dc);
            v3free(b, dc);
            cgi2(b, OP_(SUB), gd, group_radius(f, g));
            int gnear = cg2(b, OP_(LT), gd, RQ);
            int gskip = b1u_pb_label(b), gdone = b1u_pb_label(b);
            b1u_pb_jmp(b, OP_(JNONE), gnear, gskip);
            {
                int acc = -1, macc = -1;
                fig_group_exact(b, f, g, r, base, &acc, &macc);
                cg_op(b, OP_(SEL), acc, gnear, acc, gd);
                scene_union(b, acc, macc);
                cg_f(b, acc); cg_f(b, macc);
            }
            b1u_pb_jmp(b, OP_(JMP), 0, gdone);
            b1u_pb_place(b, gskip);
            scene_union(b, gd, cg_c(b, base + 1.0f));
            b1u_pb_place(b, gdone);
            cg_f(b, gd); cg_f(b, gnear);
        }
        b1u_pb_jmp(b, OP_(JMP), 0, done);
        b1u_pb_place(b, skip);
        /* whole tile is far from this figure: the bounding sphere is a conservative distance */
        scene_union(b, bd, cg_c(b, base + 1.0f));
        b1u_pb_place(b, done);
        cg_f(b, near);
        cg_f(b, bd);
    }
}

/* ------------------------------------------------------------------ map */

static void gen_map(cctx *cx, int detail) {
    b1u_pb *b = cx->b;
    const b1u_scene *s = cx->s;
    cg_op(b, OP_(MOV), RD, cg_c(b, 1e5f), 0, 0);
    cg_op(b, OP_(MOV), RM, cg_c(b, -1.0f), 0, 0);
    if (s->terrain != B1U_TER_NONE) {
        int h = gen_terrain_height(cx, RP0, RP2, detail);
        int d = cg2(b, OP_(SUB), RP1, h);
        float k = s->terrain == B1U_TER_PLANE ? 1.0f : (s->terrain == B1U_TER_MOUNTAINS ? 0.45f : 0.6f);
        if (k != 1.0f) cgi2(b, OP_(MUL), d, cg_c(b, k));
        cg_op(b, OP_(MOV), RD, d, 0, 0);
        cg_op(b, OP_(MOV), RM, cg_c(b, ID_TERRAIN), 0, 0);
        cg_f(b, h); cg_f(b, d);
    }
    if (s->water) {
        int d = cg2(b, OP_(SUB), RP1, cg_c(b, s->water_level));
        int lt = cg2(b, OP_(LT), d, RD);
        cg_op(b, OP_(SEL), RM, lt, cg_c(b, ID_WATER), RM);
        cg_op(b, OP_(MIN), RD, RD, d, 0);
        cg_f(b, d); cg_f(b, lt);
    }
    int prev = -1;
    for (int i = 0; i < s->nobjs; i++) {
        const b1u_object *o = &s->objs[i];
        int d = gen_object(cx, o);
        if (o->smooth && prev >= 0 && o->round > 0) {
            /* smooth-union with the scene so far */
            int k = cg_c(b, o->round);
            int h = cg2(b, OP_(SUB), RD, d);
            cgi2(b, OP_(DIV), h, k);
            cg_op(b, OP_(MAD), h, h, cg_c(b, 0.5f), cg_c(b, 0.5f));
            cg_op(b, OP_(SAT), h, h, 0, 0);
            int m = cg3(b, OP_(MIX), RD, d, h);
            int om = cg2(b, OP_(SUB), cg_c(b, 1.0f), h);
            cgi2(b, OP_(MUL), om, h);
            cgi2(b, OP_(MUL), om, k);
            cgi2(b, OP_(SUB), m, om);
            int lt = cg2(b, OP_(LT), d, RD);
            cg_op(b, OP_(SEL), RM, lt, cg_c(b, (float)o->mat), RM);
            cg_op(b, OP_(MOV), RD, m, 0, 0);
            cg_f(b, h); cg_f(b, m); cg_f(b, om); cg_f(b, lt);
        } else {
            int lt = cg2(b, OP_(LT), d, RD);
            cg_op(b, OP_(SEL), RM, lt, cg_c(b, (float)o->mat), RM);
            cg_op(b, OP_(MIN), RD, RD, d, 0);
            cg_f(b, lt);
        }
        cg_f(b, d);
        prev = i;
    }
    gen_figures(cx);
    b1u_pb_op(b, OP_(RET), 0, 0, 0, 0);
}

/* ------------------------------------------------------------------ sky */

static V3 gen_sky(cctx *cx, V3 rd, int detailed) {
    b1u_pb *b = cx->b;
    const b1u_scene *s = cx->s;
    float zen[3], hor[3], sun[3];
    lin3(s->sky_zenith, zen);
    lin3(s->sky_horizon, hor);
    lin3(s->sun_color, sun);
    int y = s->sky == B1U_SKY_SPACE ? cg1(b, OP_(ABS), rd.y) : cg2(b, OP_(MAX), rd.y, cg_c(b, 0.0f));
    int sy = cg1(b, OP_(SQRT), y);
    V3 Z = v3c(b, zen[0], zen[1], zen[2]), Hh = v3c(b, hor[0], hor[1], hor[2]);
    V3 col = v3mix(b, Hh, Z, sy);
    cg_f(b, sy);
    /* below horizon: darker haze */
    int below = cg2(b, OP_(LT), rd.y, cg_c(b, s->sky == B1U_SKY_SPACE ? -2.0f : 0.0f));
    float fogl[3];
    lin3(s->fog_color, fogl);
    V3 haze = v3c(b, hor[0] * 0.5f + fogl[0] * 0.4f, hor[1] * 0.5f + fogl[1] * 0.4f, hor[2] * 0.5f + fogl[2] * 0.4f);
    V3 c2 = v3sel(b, below, haze, col);
    v3assign(b, &col, c2);
    cg_f(b, below);
    V3 SD = v3u(B1U_U_SUNX);
    int sd = v3dot(b, rd, SD);
    cgi2(b, OP_(MAX), sd, cg_c(b, 0.0f));
    if (s->sky != B1U_SKY_NIGHT && s->sky != B1U_SKY_SPACE) {
        float sharp = 1.0f / (s->sun_size > 0 ? s->sun_size : 0.0015f);
        int disc = cg2(b, OP_(POW), sd, cg_c(b, sharp));
        int glow = cg2(b, OP_(POW), sd, cg_c(b, 6.0f));
        cgi2(b, OP_(MUL), disc, cg_c(b, s->sun_intensity * 6.0f));
        cg_op(b, OP_(MAD), disc, glow, cg_c(b, 0.35f * s->sun_intensity), disc);
        V3 add = v3scale(b, v3c(b, sun[0], sun[1], sun[2]), disc);
        V3 c3 = v3add(b, col, add);
        v3assign(b, &col, c3);
        v3free(b, add);
        cg_f(b, disc); cg_f(b, glow);
    }
    if (detailed && s->sky == B1U_SKY_SPACE) {
        int k = cg_c(b, 1.6f);
        int nx = cg2(b, OP_(MUL), rd.x, k), ny = cg2(b, OP_(MUL), rd.y, k), nz = cg2(b, OP_(MUL), rd.z, k);
        int n = cg3(b, OP_(FBM3), nx, ny, nz);
        cg_op(b, OP_(MAD), n, n, cg_c(b, 1.2f), cg_c(b, 0.25f));
        cg_op(b, OP_(SAT), n, n, 0, 0);
        cgi2(b, OP_(MUL), n, n);
        float a1[3], a2[3];
        lin3(s->fog_color, a1);
        lin3(s->sky_horizon, a2);
        int n2 = cg3(b, OP_(NOISE3), nz, nx, ny);
        cg_op(b, OP_(MAD), n2, n2, cg_c(b, 0.5f), cg_c(b, 0.5f));
        V3 neb = v3mix(b, v3c(b, a1[0], a1[1], a1[2]), v3c(b, a2[0], a2[1], a2[2]), n2);
        V3 nebs = v3scale(b, neb, n);
        V3 c3 = v3add(b, col, nebs);
        v3assign(b, &col, c3);
        v3free(b, neb); v3free(b, nebs);
        cg_f(b, nx); cg_f(b, ny); cg_f(b, nz); cg_f(b, n); cg_f(b, n2);
    }
    if (detailed && s->cloud_cover > 0.01f && s->sky != B1U_SKY_SPACE) {
        int den = cg2(b, OP_(ADD), rd.y, cg_c(b, 0.12f));
        int inv = cg1(b, OP_(RCP), den);
        int u = cg2(b, OP_(MUL), rd.x, inv), v = cg2(b, OP_(MUL), rd.z, inv);
        int tt = cg2(b, OP_(MUL), cg_u(B1U_U_TIME), cg_c(b, s->cloud_speed));
        cg_op(b, OP_(MAD), u, u, cg_c(b, 0.55f), tt);
        cg_op(b, OP_(MAD), v, v, cg_c(b, 0.55f), cg_c(b, 3.1f));
        int n = cg3(b, OP_(FBM2), u, v, cg_c(b, 6.0f));
        float lo = 0.35f - s->cloud_cover * 0.7f;
        int cov = cg3(b, OP_(SSTEP), cg_c(b, lo), cg_c(b, lo + 0.35f), n);
        int fade = cg3(b, OP_(SSTEP), cg_c(b, 0.0f), cg_c(b, 0.18f), rd.y);
        cgi2(b, OP_(MUL), cov, fade);
        /* lit side vs shadow side of the cloud from density gradient proxy */
        int sh = cg3(b, OP_(SSTEP), cg_c(b, lo), cg_c(b, lo + 0.9f), n);
        float cl_hi[3] = {sun[0] * 0.9f + 0.25f, sun[1] * 0.9f + 0.25f, sun[2] * 0.9f + 0.27f};
        float cl_lo[3] = {hor[0] * 0.55f + zen[0] * 0.2f, hor[1] * 0.55f + zen[1] * 0.2f, hor[2] * 0.6f + zen[2] * 0.25f};
        if (s->sky == B1U_SKY_STORM || s->sky == B1U_SKY_OVERCAST) {
            for (int i = 0; i < 3; i++) { cl_hi[i] = hor[i] * 1.05f; cl_lo[i] = hor[i] * 0.35f; }
        }
        V3 cc = v3mix(b, v3c(b, cl_hi[0], cl_hi[1], cl_hi[2]), v3c(b, cl_lo[0], cl_lo[1], cl_lo[2]), sh);
        V3 c3 = v3mix(b, col, cc, cov);
        v3assign(b, &col, c3);
        v3free(b, cc);
        cg_f(b, den); cg_f(b, inv); cg_f(b, u); cg_f(b, v); cg_f(b, tt); cg_f(b, n); cg_f(b, cov); cg_f(b, fade); cg_f(b, sh);
    }
    if (detailed && s->stars > 0.01f) {
        int k = cg_c(b, 260.0f);
        int gx = cg2(b, OP_(MUL), rd.x, k), gy = cg2(b, OP_(MUL), rd.y, k), gz = cg2(b, OP_(MUL), rd.z, k);
        int h = cg3(b, OP_(HASH3), gx, gy, gz);
        int st = cg3(b, OP_(SSTEP), cg_c(b, 0.9965f - 0.004f * s->stars), cg_c(b, 1.0f), h);
        int tw = cg2(b, OP_(MUL), h, cg_c(b, 900.0f));
        cg_op(b, OP_(MAD), tw, cg_u(B1U_U_TIME), cg_c(b, 3.0f), tw);
        cg_op(b, OP_(SIN), tw, tw, 0, 0);
        cg_op(b, OP_(MAD), tw, tw, cg_c(b, 0.3f), cg_c(b, 0.7f));
        cgi2(b, OP_(MUL), st, tw);
        cgi2(b, OP_(MUL), st, cg_c(b, 2.5f * s->stars));
        int up = s->sky == B1U_SKY_SPACE ? cg1(b, OP_(MOV), cg_c(b, 1.0f)) : cg3(b, OP_(SSTEP), cg_c(b, -0.02f), cg_c(b, 0.12f), rd.y);
        cgi2(b, OP_(MUL), st, up);
        V3 c3 = {cg2(b, OP_(ADD), col.x, st), cg2(b, OP_(ADD), col.y, st), cg3(b, OP_(MAD), st, cg_c(b, 1.1f), col.z)};
        v3assign(b, &col, c3);
        cg_f(b, gx); cg_f(b, gy); cg_f(b, gz); cg_f(b, h); cg_f(b, st); cg_f(b, tw); cg_f(b, up);
    }
    if (detailed && s->aurora > 0.01f) {
        int den = cg2(b, OP_(ADD), rd.y, cg_c(b, 0.2f));
        int inv = cg1(b, OP_(RCP), den);
        int u = cg2(b, OP_(MUL), rd.x, inv);
        int tt = cg2(b, OP_(MUL), cg_u(B1U_U_TIME), cg_c(b, 0.08f));
        cg_op(b, OP_(MAD), u, u, cg_c(b, 1.3f), tt);
        int v = cg2(b, OP_(MUL), rd.z, inv);
        int n = cg2(b, OP_(NOISE2), u, v);
        int band = cg1(b, OP_(ABS), n);
        int a = cg3(b, OP_(SSTEP), cg_c(b, 0.18f), cg_c(b, 0.0f), band);
        int hgt = cg2(b, OP_(SUB), rd.y, cg_c(b, 0.35f));
        cg_op(b, OP_(ABS), hgt, hgt, 0, 0);
        cgi2(b, OP_(MUL), hgt, cg_c(b, -5.0f));
        cg_op(b, OP_(EXP), hgt, hgt, 0, 0);
        cgi2(b, OP_(MUL), a, hgt);
        cgi2(b, OP_(MUL), a, cg_c(b, s->aurora * 1.4f));
        int tint = cg3(b, OP_(SSTEP), cg_c(b, 0.2f), cg_c(b, 0.7f), rd.y);
        V3 ac = v3mix(b, v3c(b, 0.05f, 0.9f, 0.45f), v3c(b, 0.5f, 0.15f, 0.8f), tint);
        V3 add = v3scale(b, ac, a);
        V3 c3 = v3add(b, col, add);
        v3assign(b, &col, c3);
        v3free(b, ac); v3free(b, add);
        cg_f(b, den); cg_f(b, inv); cg_f(b, u); cg_f(b, tt); cg_f(b, v); cg_f(b, n); cg_f(b, band); cg_f(b, a); cg_f(b, hgt); cg_f(b, tint);
    }
    if (s->moon > 0.01f) {
        /* moon opposite-ish to the sun direction, high in the sky */
        float md[3] = {-s->sun_dir[0] * 0.6f + 0.2f, 0.45f, -s->sun_dir[2] * 0.6f - 0.5f};
        float ml = sqrtf(md[0] * md[0] + md[1] * md[1] + md[2] * md[2]);
        V3 M = v3c(b, md[0] / ml, md[1] / ml, md[2] / ml);
        int dm = v3dot(b, rd, M);
        int disc = cg3(b, OP_(SSTEP), cg_c(b, 0.99935f), cg_c(b, 0.99955f), dm);
        int gl = cg2(b, OP_(MAX), dm, cg_c(b, 0.0f));
        cg_op(b, OP_(POW), gl, gl, cg_c(b, 60.0f), 0);
        cgi2(b, OP_(MUL), gl, cg_c(b, 0.12f));
        cg_op(b, OP_(MAD), disc, disc, cg_c(b, 1.6f * s->moon), gl);
        V3 add = v3scale(b, v3c(b, 0.9f, 0.92f, 1.0f), disc);
        V3 c3 = v3add(b, col, add);
        v3assign(b, &col, c3);
        v3free(b, add);
        cg_f(b, dm); cg_f(b, disc); cg_f(b, gl);
    }
    cg_f(b, y);
    cg_f(b, sd);
    return col;
}

/* ------------------------------------------------------------------ material table */

static void build_mats(cctx *cx) {
    const b1u_scene *s = cx->s;
    cx->nm = 0;
    for (int i = 0; i < s->nmats && cx->nm < B1U_MAX_MATS; i++) {
        cmat *m = &cx->mats[cx->nm++];
        lin3(s->mats[i].albedo, m->alb);
        lin3(s->mats[i].albedo2, m->alb2);
        m->rough = s->mats[i].rough;
        m->metal = s->mats[i].metal;
        m->emit = s->mats[i].emit;
        m->pscale = s->mats[i].pattern_scale > 0 ? s->mats[i].pattern_scale : 1.0f;
        m->pattern = s->mats[i].pattern;
    }
    if (cx->nm == 0) {
        cmat *m = &cx->mats[cx->nm++];
        float g[3] = {0.7f, 0.7f, 0.7f};
        lin3(g, m->alb);
        lin3(g, m->alb2);
        m->rough = 0.5f;
        m->metal = 0;
        m->emit = 0;
        m->pscale = 1;
        m->pattern = 0;
    }
    cx->fig_mat0 = cx->nm;
    for (int f = 0; f < s->nfigures; f++) {
        const b1u_figure_look *L = &s->figs[f];
        const float *cols[4] = {L->skin, L->cloth, L->cloth2, L->hair};
        for (int k = 0; k < 4; k++) {
            cmat *m = &cx->mats[cx->nm++];
            lin3(cols[k], m->alb);
            lin3(cols[k], m->alb2);
            m->rough = k == 0 ? 0.55f : 0.8f;
            m->metal = 0;
            m->emit = 0;
            m->pscale = 1;
            m->pattern = 0;
        }
    }
}

static int gen_pattern(cctx *cx, const cmat *m, V3 p) {
    b1u_pb *b = cx->b;
    int sc = cg_c(b, m->pscale);
    int x = cg2(b, OP_(MUL), p.x, sc), y = cg2(b, OP_(MUL), p.y, sc), z = cg2(b, OP_(MUL), p.z, sc);
    int v;
    switch (m->pattern) {
    case B1U_PAT_CHECKER: {
        int fx = cg1(b, OP_(FLOOR), x), fy = cg1(b, OP_(FLOOR), y), fz = cg1(b, OP_(FLOOR), z);
        cgi2(b, OP_(ADD), fx, fy);
        cgi2(b, OP_(ADD), fx, fz);
        v = cg2(b, OP_(MOD), fx, cg_c(b, 2.0f));
        cg_f(b, fx); cg_f(b, fy); cg_f(b, fz);
        break;
    }
    case B1U_PAT_STRIPES: {
        int t = cg2(b, OP_(ADD), x, z);
        cgi2(b, OP_(MUL), t, cg_c(b, 3.14159f));
        int sn = cg1(b, OP_(SIN), t);
        v = cg3(b, OP_(SSTEP), cg_c(b, -0.15f), cg_c(b, 0.15f), sn);
        cg_f(b, t); cg_f(b, sn);
        break;
    }
    case B1U_PAT_MARBLE: {
        int n = cg3(b, OP_(FBM3), x, y, z);
        int t = cg3(b, OP_(MAD), n, cg_c(b, 9.0f), x);
        cgi2(b, OP_(ADD), t, y);
        int sn = cg1(b, OP_(SIN), t);
        cgi2(b, OP_(ABS), sn, sn);
        cg_op(b, OP_(ABS), sn, sn, 0, 0);
        v = cg2(b, OP_(POW), sn, cg_c(b, 0.35f));
        cg_op(b, OP_(SUB), v, cg_c(b, 1.0f), v, 0);
        cg_f(b, n); cg_f(b, t); cg_f(b, sn);
        break;
    }
    case B1U_PAT_WOOD: {
        int r = cg2(b, OP_(LEN2), x, z);
        int n = cg3(b, OP_(NOISE3), x, cg2(b, OP_(MUL), y, cg_c(b, 0.2f)), z);
        cg_op(b, OP_(MAD), r, n, cg_c(b, 0.6f), r);
        cgi2(b, OP_(MUL), r, cg_c(b, 6.0f));
        v = cg1(b, OP_(FRACT), r);
        cg_op(b, OP_(SSTEP), v, cg_c(b, 0.2f), cg_c(b, 0.8f), v);
        cg_f(b, r); cg_f(b, n);
        break;
    }
    case B1U_PAT_GRID: {
        int fx = cg1(b, OP_(FRACT), x), fz = cg1(b, OP_(FRACT), z);
        cg_op(b, OP_(SUB), fx, fx, cg_c(b, 0.5f), 0);
        cg_op(b, OP_(ABS), fx, fx, 0, 0);
        cg_op(b, OP_(SUB), fz, fz, cg_c(b, 0.5f), 0);
        cg_op(b, OP_(ABS), fz, fz, 0, 0);
        int mx = cg2(b, OP_(MAX), fx, fz);
        v = cg3(b, OP_(SSTEP), cg_c(b, 0.45f), cg_c(b, 0.48f), mx);
        cg_f(b, fx); cg_f(b, fz); cg_f(b, mx);
        break;
    }
    case B1U_PAT_WINDOWS: {
        /* lit windows on building faces: grid in (x+z, y) */
        int u = cg2(b, OP_(ADD), x, z);
        cgi2(b, OP_(MUL), u, cg_c(b, 2.0f));
        int vv = cg2(b, OP_(MUL), y, cg_c(b, 2.5f));
        int fu = cg1(b, OP_(FRACT), u), fv = cg1(b, OP_(FRACT), vv);
        int wu = cg3(b, OP_(SSTEP), cg_c(b, 0.2f), cg_c(b, 0.3f), fu);
        int wu2 = cg3(b, OP_(SSTEP), cg_c(b, 0.8f), cg_c(b, 0.7f), fu);
        int wv = cg3(b, OP_(SSTEP), cg_c(b, 0.25f), cg_c(b, 0.35f), fv);
        int wv2 = cg3(b, OP_(SSTEP), cg_c(b, 0.8f), cg_c(b, 0.7f), fv);
        cgi2(b, OP_(MUL), wu, wu2);
        cgi2(b, OP_(MUL), wv, wv2);
        cgi2(b, OP_(MUL), wu, wv);
        int h = cg2(b, OP_(HASH2), u, vv);
        int on = cg2(b, OP_(STEP), cg_c(b, 0.45f), h);
        v = cg2(b, OP_(MUL), wu, on);
        cg_f(b, u); cg_f(b, vv); cg_f(b, fu); cg_f(b, fv); cg_f(b, wu); cg_f(b, wu2); cg_f(b, wv); cg_f(b, wv2); cg_f(b, h); cg_f(b, on);
        break;
    }
    case B1U_PAT_NOISE:
    default: {
        int n = cg3(b, OP_(FBM3), x, y, z);
        v = cg3(b, OP_(MAD), n, cg_c(b, 0.9f), cg_c(b, 0.5f));
        cg_op(b, OP_(SAT), v, v, 0, 0);
        cg_f(b, n);
        break;
    }
    }
    cg_f(b, x); cg_f(b, y); cg_f(b, z);
    return v;
}

/* ------------------------------------------------------------------ main pass */

static void call_map_q(b1u_pb *b, int lab, V3 p, int q) {
    cg_op(b, OP_(MOV), RQ, q, 0, 0);
    cg_op(b, OP_(MOV), RP0, p.x, 0, 0);
    cg_op(b, OP_(MOV), RP1, p.y, 0, 0);
    cg_op(b, OP_(MOV), RP2, p.z, 0, 0);
    b1u_pb_jmp(b, OP_(CALL), 0, lab);
}

static void call_map(b1u_pb *b, int lab, V3 p) {
    cg_op(b, OP_(MOV), RQ, b1u_pb_c(b, 0.4f), 0, 0);
    cg_op(b, OP_(MOV), RP0, p.x, 0, 0);
    cg_op(b, OP_(MOV), RP1, p.y, 0, 0);
    cg_op(b, OP_(MOV), RP2, p.z, 0, 0);
    b1u_pb_jmp(b, OP_(CALL), 0, lab);
}

static int ldn(b1u_pb *b, int plane, int dx, int dy) {
    int r = cg_r(b);
    cg_op(b, OP_(LDN), r, plane, dx & 0xFFFF, dy & 0xFFFF);
    return r;
}

static float style_steps(const b1u_scene *s) {
    float base = s->terrain == B1U_TER_MOUNTAINS ? 150.0f : (s->terrain != B1U_TER_NONE ? 120.0f : 96.0f);
    if (s->nfigures) base += 20.0f;
    if (s->quality == 0) base *= 0.6f;
    if (s->quality >= 2) base *= 1.5f;
    return base;
}

static void gen_main(cctx *cx, int lab_lo, int lab_hi) {
    b1u_pb *b = cx->b;
    const b1u_scene *s = cx->s;
    float tmax = cx->tmax;
    int sx = cg1(b, OP_(ATTR), B1U_ATTR_SX), sy = cg1(b, OP_(ATTR), B1U_ATTR_SY);
    if (s->style == B1U_STYLE_PIXEL) {
        float px = (float)(s->pixel_size > 1 ? s->pixel_size : 4);
        /* quantise screen coordinates to big pixels: scale by height/px */
        int k = cg2(b, OP_(DIV), cg_u(B1U_U_HEIGHT), cg_c(b, px * 2.0f));
        int ik = cg1(b, OP_(RCP), k);
        cgi2(b, OP_(MUL), sx, k); cg_op(b, OP_(FLOOR), sx, sx, 0, 0); cg_op(b, OP_(ADD), sx, sx, cg_c(b, 0.5f), 0); cgi2(b, OP_(MUL), sx, ik);
        cgi2(b, OP_(MUL), sy, k); cg_op(b, OP_(FLOOR), sy, sy, 0, 0); cg_op(b, OP_(ADD), sy, sy, cg_c(b, 0.5f), 0); cgi2(b, OP_(MUL), sy, ik);
        cg_f(b, k); cg_f(b, ik);
    }
    /* rd = normalize(F*fl + R*sx + U*sy) */
    V3 F = v3u(B1U_R3_FX), Rr = v3u(B1U_R3_RX), Uu = v3u(B1U_R3_UX);
    V3 dir = v3scale(b, F, cg_u(B1U_R3_FL));
    V3 t1 = v3mad(b, Rr, sx, dir);
    V3 t2 = v3mad(b, Uu, sy, t1);
    V3 rd = v3norm(b, t2);
    v3free(b, dir); v3free(b, t1); v3free(b, t2);
    cg_f(b, sx); cg_f(b, sy);
    V3 ro = v3u(B1U_U_CAMX);

    /* ---- sphere tracing ---- */
    int t = cg1(b, OP_(MOV), cg_c(b, 0.05f));
    int done = cg1(b, OP_(MOV), cg_c(b, 0.0f));
    int hitf = cg1(b, OP_(MOV), cg_c(b, 0.0f));
    cg_op(b, OP_(MOV), RQ, cg_c(b, 0.4f), 0, 0);
    int k = b1u_pb_k(b);
    int top = b1u_pb_label(b), out = b1u_pb_label(b);
    cg_op(b, OP_(KSET), k, (int)style_steps(s), 0, 0);
    b1u_pb_place(b, top);
    {
        cg_op(b, OP_(MAD), RP0, rd.x, t, ro.x);
        cg_op(b, OP_(MAD), RP1, rd.y, t, ro.y);
        cg_op(b, OP_(MAD), RP2, rd.z, t, ro.z);
        b1u_pb_jmp(b, OP_(CALL), 0, lab_lo);
        int eps = cg2(b, OP_(MUL), t, cg_c(b, 0.0012f));
        int hit = cg2(b, OP_(LT), RD, eps);
        int far = cg2(b, OP_(GT), t, cg_c(b, tmax));
        if (cx->ymax < 1e8f) {
            int esc = cg2(b, OP_(GT), RP1, cg_c(b, cx->ymax));
            int up = cg2(b, OP_(GT), rd.y, cg_c(b, 0.0f));
            cgi2(b, OP_(AND), esc, up);
            cgi2(b, OP_(OR), far, esc);
            cg_f(b, esc); cg_f(b, up);
        }
        int newhit = cg1(b, OP_(NOT), done);
        cgi2(b, OP_(AND), newhit, hit);
        cgi2(b, OP_(OR), hitf, newhit);
        cg_f(b, newhit);
        cgi2(b, OP_(OR), done, hit);
        cgi2(b, OP_(OR), done, far);
        int nd = cg1(b, OP_(NOT), done);
        int stp = cg2(b, OP_(MUL), RD, cg_c(b, s->nfigures ? 0.8f : 0.9f));
        cg_op(b, OP_(MAD), t, stp, nd, t);
        b1u_pb_jmp(b, OP_(JNONE), nd, out);
        cg_f(b, eps); cg_f(b, hit); cg_f(b, far); cg_f(b, nd); cg_f(b, stp);
    }
    b1u_pb_loop(b, k, top);
    b1u_pb_place(b, out);
    b1u_pb_free_k(b, k);
    cg_f(b, done);
    /* only converged rays are hits; rays that ran out of steps read as sky/fog */
    int hit = hitf;
    if (s->terrain == B1U_TER_PLANE && !s->water) {
        /* exact ground-plane intersection for grazing rays that exhausted their steps */
        int neg = cg2(b, OP_(LT), rd.y, cg_c(b, -1e-4f));
        int tp = cg2(b, OP_(DIV), ro.y, rd.y);
        cg_op(b, OP_(NEG), tp, tp, 0, 0);
        int valid = cg2(b, OP_(LT), tp, cg_c(b, tmax));
        cgi2(b, OP_(AND), valid, neg);
        int miss = cg1(b, OP_(NOT), hit);
        cgi2(b, OP_(AND), valid, miss);
        cg_op(b, OP_(SEL), t, valid, tp, t);
        cgi2(b, OP_(OR), hit, valid);
        cg_f(b, neg); cg_f(b, tp); cg_f(b, valid); cg_f(b, miss);
    }

    /* ---- sky: computed for every atom and spilled to the memory stack right away ---- */
    {
        V3 sky = gen_sky(cx, rd, 1);
        cg_op(b, OP_(STP), 4, sky.x, 0, 0);
        cg_op(b, OP_(STP), 5, sky.y, 0, 0);
        cg_op(b, OP_(STP), 6, sky.z, 0, 0);
        int lum = cg2(b, OP_(MUL), sky.x, cg_c(b, 0.2126f));
        cg_op(b, OP_(MAD), lum, sky.y, cg_c(b, 0.7152f), lum);
        cg_op(b, OP_(MAD), lum, sky.z, cg_c(b, 0.0722f), lum);
        cg_op(b, OP_(STP), 9, lum, 0, 0);
        cg_f(b, lum);
        v3free(b, sky);
        int dep = cg3(b, OP_(SEL), hit, t, cg_c(b, tmax * 4.0f));
        cg_op(b, OP_(STP), 7, dep, 0, 0);
        cg_f(b, dep);
        cg_op(b, OP_(STP), 8, cg_c(b, -1.0f), 0, 0);
    }
    int skip = b1u_pb_label(b);
    b1u_pb_jmp(b, OP_(JNONE), hit, skip);
    {
        V3 p = v3mad(b, rd, t, ro);
        /* normal (tetrahedral differences) */
        int e = cg3(b, OP_(MAD), t, cg_c(b, 0.0016f), cg_c(b, 0.0006f));
        int ne = cg1(b, OP_(NEG), e);
        V3 n = {cg1(b, OP_(MOV), cg_c(b, 0.0f)), cg1(b, OP_(MOV), cg_c(b, 0.0f)), cg1(b, OP_(MOV), cg_c(b, 0.0f))};
        const float ks[4][3] = {{1, -1, -1}, {-1, -1, 1}, {-1, 1, -1}, {1, 1, 1}};
        for (int i = 0; i < 4; i++) {
            V3 q = {cg2(b, OP_(ADD), p.x, ks[i][0] > 0 ? e : ne), cg2(b, OP_(ADD), p.y, ks[i][1] > 0 ? e : ne),
                    cg2(b, OP_(ADD), p.z, ks[i][2] > 0 ? e : ne)};
            call_map(b, lab_hi, q);
            v3free(b, q);
            cg_op(b, ks[i][0] > 0 ? OP_(ADD) : OP_(SUB), n.x, n.x, RD, 0);
            cg_op(b, ks[i][1] > 0 ? OP_(ADD) : OP_(SUB), n.y, n.y, RD, 0);
            cg_op(b, ks[i][2] > 0 ? OP_(ADD) : OP_(SUB), n.z, n.z, RD, 0);
        }
        cg_f(b, e); cg_f(b, ne);
        V3 nn = v3norm(b, n);
        v3assign(b, &n, nn);
        call_map(b, lab_hi, p);
        int matid = cg1(b, OP_(MOV), RM);

        /* ---- material lookup ---- */
        V3 alb = v3c(b, cx->mats[0].alb[0], cx->mats[0].alb[1], cx->mats[0].alb[2]);
        alb = v3mov(b, alb);
        int rough = cg1(b, OP_(MOV), cg_c(b, cx->mats[0].rough));
        int metal = cg1(b, OP_(MOV), cg_c(b, cx->mats[0].metal));
        int emit = cg1(b, OP_(MOV), cg_c(b, cx->mats[0].emit));
        for (int i = 1; i < cx->nm; i++) {
            const cmat *m = &cx->mats[i];
            int eq = cg2(b, OP_(EQ), matid, cg_c(b, (float)i));
            cg_op(b, OP_(SEL), alb.x, eq, cg_c(b, m->alb[0]), alb.x);
            cg_op(b, OP_(SEL), alb.y, eq, cg_c(b, m->alb[1]), alb.y);
            cg_op(b, OP_(SEL), alb.z, eq, cg_c(b, m->alb[2]), alb.z);
            cg_op(b, OP_(SEL), rough, eq, cg_c(b, m->rough), rough);
            cg_op(b, OP_(SEL), metal, eq, cg_c(b, m->metal), metal);
            cg_op(b, OP_(SEL), emit, eq, cg_c(b, m->emit), emit);
            cg_f(b, eq);
        }
        for (int i = 0; i < cx->nm; i++) {
            const cmat *m = &cx->mats[i];
            if (m->pattern == B1U_PAT_SOLID) continue;
            int eq = cg2(b, OP_(EQ), matid, cg_c(b, (float)i));
            int skipp = b1u_pb_label(b);
            b1u_pb_jmp(b, OP_(JNONE), eq, skipp);
            int pv = gen_pattern(cx, m, p);
            {
                /* pattern LOD: high-frequency patterns average out with distance instead of
                 * aliasing (footprint grows with t * pattern frequency) */
                float mean = m->pattern == B1U_PAT_WINDOWS ? 0.28f : (m->pattern == B1U_PAT_GRID ? 0.1f : 0.5f);
                float freq = m->pscale * (m->pattern == B1U_PAT_WINDOWS ? 2.5f : 1.0f);
                int fade = cg2(b, OP_(MUL), t, cg_c(b, freq * 0.035f));
                cg_op(b, OP_(SSTEP), fade, cg_c(b, 0.35f), cg_c(b, 1.0f), fade);
                cg_op(b, OP_(MIX), pv, pv, cg_c(b, mean), fade);
                cg_f(b, fade);
            }
            cgi2(b, OP_(MUL), pv, eq);
            V3 a2 = v3c(b, m->alb2[0], m->alb2[1], m->alb2[2]);
            V3 na = v3mix(b, alb, a2, pv);
            v3into(b, alb, na);
            if (m->pattern == B1U_PAT_WINDOWS) cg_op(b, OP_(MAD), emit, pv, cg_c(b, 2.5f), emit);
            cg_f(b, pv);
            b1u_pb_place(b, skipp);
            cg_f(b, eq);
        }
        /* terrain shading: grass/sand/rock/snow by slope + altitude */
        if (s->terrain != B1U_TER_NONE) {
            int eq = cg2(b, OP_(EQ), matid, cg_c(b, ID_TERRAIN));
            int skipt = b1u_pb_label(b);
            b1u_pb_jmp(b, OP_(JNONE), eq, skipt);
            const b1u_material *tm = &s->mats[s->terrain_mat < s->nmats ? s->terrain_mat : 0];
            float base[3], rock[3] = {0.36f, 0.33f, 0.31f}, snow[3] = {0.93f, 0.95f, 1.0f}, bl[3], rl[3], sl[3];
            if (s->terrain_mat < s->nmats) memcpy(base, tm->albedo, sizeof base);
            else { base[0] = 0.35f; base[1] = 0.5f; base[2] = 0.25f; }
            lin3(base, bl); lin3(rock, rl); lin3(snow, sl);
            int nz1 = cg2(b, OP_(MUL), p.x, cg_c(b, 0.7f)), nz2 = cg2(b, OP_(MUL), p.z, cg_c(b, 0.7f));
            int vv = cg2(b, OP_(NOISE2), nz1, nz2);
            V3 g = v3c(b, bl[0], bl[1], bl[2]);
            int var = cg3(b, OP_(MAD), vv, cg_c(b, 0.25f), cg_c(b, 1.0f));
            V3 gv = v3scale(b, g, var);
            int slope = cg3(b, OP_(SSTEP), cg_c(b, 0.82f), cg_c(b, 0.62f), n.y);
            V3 tc = v3mix(b, gv, v3c(b, rl[0], rl[1], rl[2]), slope);
            if (s->snow_line < 900.0f) {
                int sh = cg3(b, OP_(MAD), vv, cg_c(b, 1.5f), p.y);
                int sn = cg3(b, OP_(SSTEP), cg_c(b, s->snow_line), cg_c(b, s->snow_line + 1.0f), sh);
                int flat = cg3(b, OP_(SSTEP), cg_c(b, 0.5f), cg_c(b, 0.8f), n.y);
                cgi2(b, OP_(MUL), sn, flat);
                V3 t3 = v3mix(b, tc, v3c(b, sl[0], sl[1], sl[2]), sn);
                v3assign(b, &tc, t3);
                cg_f(b, sh); cg_f(b, sn); cg_f(b, flat);
            }
            V3 na = v3sel(b, eq, tc, alb);
            v3into(b, alb, na);
            cg_op(b, OP_(SEL), rough, eq, cg_c(b, 0.92f), rough);
            cg_op(b, OP_(SEL), metal, eq, cg_c(b, 0.0f), metal);
            v3free(b, gv); v3free(b, tc);
            cg_f(b, nz1); cg_f(b, nz2); cg_f(b, vv); cg_f(b, var); cg_f(b, slope);
            b1u_pb_place(b, skipt);
            cg_f(b, eq);
        }
        int wmask = -1;
        if (s->water) {
            wmask = cg2(b, OP_(EQ), matid, cg_c(b, ID_WATER));
            int skipw = b1u_pb_label(b);
            b1u_pb_jmp(b, OP_(JNONE), wmask, skipw);
            /* ripple normal */
            int tt = cg2(b, OP_(MUL), cg_u(B1U_U_TIME), cg_c(b, 0.6f));
            int u = cg3(b, OP_(MAD), p.x, cg_c(b, 1.3f), tt), v = cg3(b, OP_(MAD), p.z, cg_c(b, 1.3f), tt);
            int n1 = cg2(b, OP_(NOISE2), u, v);
            int u2 = cg2(b, OP_(MUL), p.x, cg_c(b, 3.1f));
            cgi2(b, OP_(SUB), u2, tt);
            int v2 = cg2(b, OP_(MUL), p.z, cg_c(b, 2.7f));
            int n2 = cg2(b, OP_(NOISE2), v2, u2);
            int dx = cg2(b, OP_(MUL), n2, cg_c(b, 0.05f));
            cg_op(b, OP_(MAD), dx, n1, cg_c(b, 0.12f), dx);
            int dz = cg2(b, OP_(MUL), n1, cg_c(b, -0.05f));
            cg_op(b, OP_(MAD), dz, n2, cg_c(b, 0.12f), dz);
            int att = cg3(b, OP_(MAD), t, cg_c(b, 0.06f), cg_c(b, 1.0f));
            cg_op(b, OP_(RCP), att, att, 0, 0);
            cgi2(b, OP_(MUL), dx, att);
            cgi2(b, OP_(MUL), dz, att);
            cg_f(b, att);
            V3 wn0 = {dx, cg1(b, OP_(MOV), cg_c(b, 1.0f)), dz};
            V3 wn = v3norm(b, wn0);
            V3 nsel = v3sel(b, wmask, wn, n);
            v3into(b, n, nsel);
            v3free(b, wn);
            cg_f(b, wn0.y);
            float wc[3];
            lin3(s->water_color, wc);
            V3 wcol = v3c(b, wc[0], wc[1], wc[2]);
            V3 na = v3sel(b, wmask, wcol, alb);
            v3into(b, alb, na);
            cg_op(b, OP_(SEL), rough, wmask, cg_c(b, 0.05f), rough);
            cg_f(b, tt); cg_f(b, u); cg_f(b, v); cg_f(b, n1); cg_f(b, u2); cg_f(b, v2); cg_f(b, n2); cg_f(b, dx); cg_f(b, dz);
            b1u_pb_place(b, skipw);
        }

        /* ---- lighting ---- */
        V3 L = v3u(B1U_U_SUNX);
        int ndl = v3dot(b, n, L);
        cgi2(b, OP_(MAX), ndl, cg_c(b, 0.0f));
        /* soft shadow */
        int sh = cg1(b, OP_(MOV), cg_c(b, 1.0f));
        {
            int st = cg1(b, OP_(MOV), cg_c(b, 0.03f));
            V3 po = v3mad(b, n, cg_c(b, 0.02f), p);
            int ks = b1u_pb_k(b);
            int stop = b1u_pb_label(b), send = b1u_pb_label(b);
            int act0 = cg2(b, OP_(GT), ndl, cg_c(b, 0.0f));
            cgi2(b, OP_(AND), act0, hit);
            int act = cg1(b, OP_(MOV), act0);
            cg_f(b, act0);
            b1u_pb_jmp(b, OP_(JNONE), act, send);
            cg_op(b, OP_(KSET), ks, s->quality == 0 ? 20 : 32, 0, 0);
            b1u_pb_place(b, stop);
            {
                cg_op(b, OP_(MAD), RP0, L.x, st, po.x);
                cg_op(b, OP_(MAD), RP1, L.y, st, po.y);
                cg_op(b, OP_(MAD), RP2, L.z, st, po.z);
                cg_op(b, OP_(MAD), RQ, st, cg_c(b, 0.15f), cg_c(b, 0.4f));
                b1u_pb_jmp(b, OP_(CALL), 0, lab_lo);
                /* masked updates: finished lanes must not keep accumulating while the tile
                 * is still marching (otherwise results depend on neighbouring atoms) */
                int r = cg2(b, OP_(DIV), RD, st);
                cgi2(b, OP_(MUL), r, cg_c(b, 10.0f));
                cg_op(b, OP_(SEL), r, act, r, cg_c(b, 1.0f));
                cgi2(b, OP_(MIN), sh, r);
                int inc = cg3(b, OP_(CLAMP), RD, cg_c(b, 0.03f), cg_c(b, 0.6f));
                cg_op(b, OP_(MAD), st, inc, act, st);
                int a1 = cg2(b, OP_(GT), sh, cg_c(b, 0.02f));
                int a2 = cg2(b, OP_(LT), st, cg_c(b, 30.0f));
                cgi2(b, OP_(AND), act, a1);
                cgi2(b, OP_(AND), act, a2);
                if (cx->ymax < 1e8f) {
                    /* the sun is above the horizon: once above the ceiling nothing can occlude */
                    int below = cg2(b, OP_(LT), RP1, cg_c(b, cx->ymax));
                    cgi2(b, OP_(AND), act, below);
                    cg_f(b, below);
                }
                b1u_pb_jmp(b, OP_(JNONE), act, send);
                cg_f(b, r); cg_f(b, inc); cg_f(b, a1); cg_f(b, a2);
            }
            b1u_pb_loop(b, ks, stop);
            b1u_pb_place(b, send);
            b1u_pb_free_k(b, ks);
            cg_op(b, OP_(SAT), sh, sh, 0, 0);
            cg_op(b, OP_(SSTEP), sh, cg_c(b, 0.0f), cg_c(b, 1.0f), sh);
            cg_f(b, st); cg_f(b, act);
            v3free(b, po);
        }
        /* ambient occlusion (4 taps) */
        int ao = cg1(b, OP_(MOV), cg_c(b, 0.0f));
        for (int i = 0; i < 4; i++) {
            float hh = 0.03f + 0.16f * (float)i;
            V3 q = v3mad(b, n, cg_c(b, hh), p);
            call_map_q(b, lab_lo, q, cg_c(b, 2.0f));
            v3free(b, q);
            int dd = cg2(b, OP_(SUB), cg_c(b, hh), RD);
            cg_op(b, OP_(MAD), ao, dd, cg_c(b, powf(0.8f, (float)i) * 1.6f), ao);
            cg_f(b, dd);
        }
        cg_op(b, OP_(SUB), ao, cg_c(b, 1.0f), ao, 0);
        cg_op(b, OP_(SAT), ao, ao, 0, 0);
        v3free(b, p); /* position no longer needed */
        /* material id goes to the memory stack now; frees a register for shading */
        {
            int mid = cg3(b, OP_(SEL), hit, matid, cg_c(b, -1.0f));
            cg_op(b, OP_(STP), 8, mid, 0, 0);
            cg_f(b, mid);
            cg_f(b, matid);
        }

        float sunc[3], amb[3];
        lin3(s->sun_color, sunc);
        lin3(s->ambient, amb);
        int dif = cg2(b, OP_(MUL), ndl, sh);
        if (s->style == B1U_STYLE_CEL || s->style == B1U_STYLE_FLAT || s->style == B1U_STYLE_NEON) {
            /* 2-3 tone cel quantisation with a soft edge */
            int b1 = cg3(b, OP_(SSTEP), cg_c(b, 0.08f), cg_c(b, 0.14f), dif);
            if (s->cel_bands >= 3 && s->style != B1U_STYLE_FLAT) {
                int b2 = cg3(b, OP_(SSTEP), cg_c(b, 0.55f), cg_c(b, 0.6f), dif);
                cgi2(b, OP_(MUL), b1, cg_c(b, 0.65f));
                cg_op(b, OP_(MAD), b1, b2, cg_c(b, 0.35f), b1);
                cg_f(b, b2);
            }
            cgassign(b, &dif, b1);
            /* stylised AO: flatten */
            cg_op(b, OP_(MAD), ao, ao, cg_c(b, 0.35f), cg_c(b, 0.65f));
        }
        /* diffuse + hemisphere ambient + emission */
        V3 dcol;
        {
            int hemi = cg3(b, OP_(MAD), n.y, cg_c(b, 0.35f), cg_c(b, 0.65f));
            cgi2(b, OP_(MUL), hemi, ao);
            V3 light = v3scale(b, v3c(b, sunc[0] * s->sun_intensity, sunc[1] * s->sun_intensity, sunc[2] * s->sun_intensity), dif);
            V3 ambl = v3scale(b, v3c(b, amb[0], amb[1], amb[2]), hemi);
            V3 tl = v3add(b, light, ambl);
            v3free(b, light); v3free(b, ambl);
            cg_f(b, hemi);
            cg_f(b, dif);
            int nmetal = cg2(b, OP_(SUB), cg_c(b, 1.0f), metal);
            V3 diffc = v3mul(b, alb, tl);
            dcol = v3scale(b, diffc, nmetal);
            v3free(b, diffc); v3free(b, tl);
            cg_f(b, nmetal);
            V3 em = v3scale(b, alb, emit);
            V3 d2 = v3add(b, dcol, em);
            v3assign(b, &dcol, d2);
            v3free(b, em);
            cg_f(b, emit);
        }
        /* specular (Blinn-Phong) + Fresnel */
        int fr, fr2, spec;
        {
            V3 nrd = {cg1(b, OP_(NEG), rd.x), cg1(b, OP_(NEG), rd.y), cg1(b, OP_(NEG), rd.z)};
            V3 hv0 = v3add(b, L, nrd);
            V3 hv = v3norm(b, hv0);
            v3free(b, hv0);
            int ndh = v3dot(b, n, hv);
            cgi2(b, OP_(MAX), ndh, cg_c(b, 0.0f));
            v3free(b, hv);
            int shin = cg2(b, OP_(SUB), cg_c(b, 1.0f), rough);
            cgi2(b, OP_(MUL), shin, shin);
            cg_op(b, OP_(MAD), shin, shin, cg_c(b, 220.0f), cg_c(b, 4.0f));
            spec = cg2(b, OP_(POW), ndh, shin);
            int norm = cg3(b, OP_(MAD), shin, cg_c(b, 0.04f), cg_c(b, 0.3f));
            cgi2(b, OP_(MUL), spec, norm);
            cgi2(b, OP_(MUL), spec, sh);
            cgi2(b, OP_(MUL), spec, ndl);
            if (s->style == B1U_STYLE_CEL || s->style == B1U_STYLE_FLAT) {
                cg_op(b, OP_(SSTEP), spec, cg_c(b, 0.5f), cg_c(b, 0.6f), spec);
                cgi2(b, OP_(MUL), spec, cg_c(b, 0.6f));
            }
            cg_f(b, ndh); cg_f(b, norm); cg_f(b, shin);
            cg_f(b, ndl); cg_f(b, sh);
            int ndv = v3dot(b, n, nrd);
            cgi2(b, OP_(MAX), ndv, cg_c(b, 0.0f));
            v3free(b, nrd);
            fr = cg2(b, OP_(SUB), cg_c(b, 1.0f), ndv);
            cg_f(b, ndv);
            fr2 = cg2(b, OP_(MUL), fr, fr);
            cgi2(b, OP_(MUL), fr2, fr2);
            cgi2(b, OP_(MUL), fr2, fr);
            cg_op(b, OP_(MAD), fr2, fr2, cg_c(b, 0.96f), cg_c(b, 0.04f));
        }
        /* spec colour: white for dielectrics, albedo for metals */
        V3 scol = v3mix(b, v3c(b, 1, 1, 1), alb, metal);
        v3free(b, alb);
        V3 lit;
        {
            V3 sadd0 = v3scale(b, scol, spec);
            V3 sadd2 = v3mul(b, sadd0, v3c(b, sunc[0], sunc[1], sunc[2]));
            lit = v3add(b, dcol, sadd2);
            v3free(b, sadd0); v3free(b, sadd2); v3free(b, dcol);
            cg_f(b, spec);
        }
        /* reflection of the sky for metals, water and glossy surfaces */
        {
            int rw = cg2(b, OP_(SUB), cg_c(b, 1.0f), rough);
            cgi2(b, OP_(MUL), rw, fr2);
            cg_op(b, OP_(MAD), rw, metal, cg_c(b, 0.85f), rw);
            if (wmask >= 0) cg_op(b, OP_(MAD), rw, wmask, cg_c(b, 0.55f), rw);
            cg_op(b, OP_(SAT), rw, rw, 0, 0);
            cgi2(b, OP_(MUL), rw, ao);
            cg_f(b, rough); cg_f(b, metal); cg_f(b, fr2); cg_f(b, ao);
            if (wmask >= 0) cg_f(b, wmask);
            int ndr = v3dot(b, n, rd);
            int two = cg2(b, OP_(MUL), ndr, cg_c(b, -2.0f));
            V3 refl = v3mad(b, n, two, rd);
            cg_f(b, ndr); cg_f(b, two);
            v3free(b, n);
            V3 env = gen_sky(cx, refl, 0);
            v3free(b, refl);
            V3 envt = v3mul(b, env, scol);
            v3free(b, env);
            V3 nl = v3mix(b, lit, envt, rw);
            v3assign(b, &lit, nl);
            v3free(b, envt);
            cg_f(b, rw);
        }
        v3free(b, scol);
        /* rim light for cel looks */
        if (s->style == B1U_STYLE_CEL || s->style == B1U_STYLE_NEON) {
            int rim = cg3(b, OP_(SSTEP), cg_c(b, 0.55f), cg_c(b, 0.62f), fr);
            cgi2(b, OP_(MUL), rim, cg_c(b, 0.35f));
            V3 ra = v3scale(b, v3c(b, sunc[0], sunc[1], sunc[2]), rim);
            V3 l3 = v3add(b, lit, ra);
            v3assign(b, &lit, l3);
            v3free(b, ra);
            cg_f(b, rim);
        }
        cg_f(b, fr);
        /* fog with sun scattering */
        if (s->fog_density > 0.0f) {
            int fa = cg2(b, OP_(MUL), t, cg_c(b, -s->fog_density));
            cg_op(b, OP_(EXP), fa, fa, 0, 0);
            cg_op(b, OP_(SUB), fa, cg_c(b, 1.0f), fa, 0);
            float fc[3];
            lin3(s->fog_color, fc);
            int sd = v3dot(b, rd, L);
            cgi2(b, OP_(MAX), sd, cg_c(b, 0.0f));
            cg_op(b, OP_(POW), sd, sd, cg_c(b, 8.0f), 0);
            cgi2(b, OP_(MUL), sd, cg_c(b, 0.4f));
            V3 fcv = v3c(b, fc[0], fc[1], fc[2]);
            V3 fsun = v3mad(b, v3c(b, sunc[0], sunc[1], sunc[2]), sd, fcv);
            V3 nl = v3mix(b, lit, fsun, fa);
            v3assign(b, &lit, nl);
            v3free(b, fsun);
            cg_f(b, fa); cg_f(b, sd);
        }
        /* final: lit where hit, spilled sky elsewhere */
        V3 sky = {cg1(b, OP_(LDP), 4), cg1(b, OP_(LDP), 5), cg1(b, OP_(LDP), 6)};
        V3 fin = v3sel(b, hit, lit, sky);
        v3free(b, sky);
        v3free(b, lit);
        cg_op(b, OP_(STP), 4, fin.x, 0, 0);
        cg_op(b, OP_(STP), 5, fin.y, 0, 0);
        cg_op(b, OP_(STP), 6, fin.z, 0, 0);
        int lum = cg2(b, OP_(MUL), fin.x, cg_c(b, 0.2126f));
        cg_op(b, OP_(MAD), lum, fin.y, cg_c(b, 0.7152f), lum);
        cg_op(b, OP_(MAD), lum, fin.z, cg_c(b, 0.0722f), lum);
        cg_op(b, OP_(STP), 9, lum, 0, 0);
        cg_f(b, lum);
        v3free(b, fin);
    }
    b1u_pb_place(b, skip);
    v3free(b, rd);
    cg_f(b, t); cg_f(b, hit);
}

/* ------------------------------------------------------------------ post pass */

static void gen_post(cctx *cx) {
    b1u_pb *b = cx->b;
    const b1u_scene *s = cx->s;
    V3 c;
    int u = cg1(b, OP_(ATTR), B1U_ATTR_U), v = cg1(b, OP_(ATTR), B1U_ATTR_V);
    if (s->style == B1U_STYLE_PAINT) {
        /* brush displacement: sample the lit image through a flow field */
        int k1 = cg2(b, OP_(MUL), u, cg_c(b, 9.0f)), k2 = cg2(b, OP_(MUL), v, cg_c(b, 9.0f));
        int n1 = cg3(b, OP_(FBM2), k1, k2, cg_c(b, 4.0f));
        int n2 = cg3(b, OP_(FBM2), k2, k1, cg_c(b, 4.0f));
        int uu = cg3(b, OP_(MAD), n1, cg_c(b, 0.012f), u), vv = cg3(b, OP_(MAD), n2, cg_c(b, 0.012f), v);
        c.x = cg3(b, OP_(SAMPLE), 4, uu, vv);
        c.y = cg3(b, OP_(SAMPLE), 5, uu, vv);
        c.z = cg3(b, OP_(SAMPLE), 6, uu, vv);
        cg_f(b, k1); cg_f(b, k2); cg_f(b, n1); cg_f(b, n2); cg_f(b, uu); cg_f(b, vv);
    } else {
        c.x = cg1(b, OP_(LDP), 4);
        c.y = cg1(b, OP_(LDP), 5);
        c.z = cg1(b, OP_(LDP), 6);
    }
    int dep = cg1(b, OP_(LDP), 7), mid = cg1(b, OP_(LDP), 8);
    /* subject mask (engine plane 16): where the fighters are, for the post stage (SYNTH) */
    if (s->nfigures > 0) {
        int sf = cg2(b, OP_(GE), mid, cg_c(b, (float)cx->fig_mat0));
        int s1 = cg2(b, OP_(LT), mid, cg_c(b, (float)(cx->fig_mat0 + 4 * s->nfigures)));
        cgi2(b, OP_(MUL), sf, s1);
        cg_op(b, OP_(STP), B1U_PL_SUBJECT, sf, 0, 0);
        cg_f(b, sf);
        cg_f(b, s1);
    }
    /* ---- edge detection (depth + material) ---- */
    int edge = cg1(b, OP_(MOV), cg_c(b, 0.0f));
    float ow = s->outline;
    if (s->style == B1U_STYLE_INK || s->style == B1U_STYLE_BLUEPRINT) ow = ow > 0.8f ? ow : 0.9f;
    if (ow > 0.01f) {
        int w = s->style == B1U_STYLE_INK ? 2 : 1;
        /* Edges = material changes OR creases/silhouettes in depth. 1/depth is linear across
         * any plane in screen space, so its second difference is ~0 on flat ground even at
         * grazing angles (a first-difference test paints false bands near the horizon). */
        int iz = cg1(b, OP_(RCP), dep);
        for (int axis = 0; axis < 2; axis++) {
            int ox = axis == 0 ? w : 0, oy = axis == 0 ? 0 : w;
            int d1 = ldn(b, 7, ox, oy), d2 = ldn(b, 7, -ox, -oy);
            int m1 = ldn(b, 8, ox, oy), m2 = ldn(b, 8, -ox, -oy);
            cg_op(b, OP_(RCP), d1, d1, 0, 0);
            cg_op(b, OP_(RCP), d2, d2, 0, 0);
            int lap = cg2(b, OP_(ADD), d1, d2);
            cg_op(b, OP_(MAD), lap, iz, cg_c(b, -2.0f), lap);
            cg_op(b, OP_(ABS), lap, lap, 0, 0);
            int thr = cg2(b, OP_(MUL), iz, cg_c(b, 0.06f));
            int de = cg2(b, OP_(GT), lap, thr);
            int me = cg2(b, OP_(NE), m1, mid);
            int me2 = cg2(b, OP_(NE), m2, mid);
            cgi2(b, OP_(OR), me, me2);
            cgi2(b, OP_(OR), de, me);
            cgi2(b, OP_(MAX), edge, de);
            cg_f(b, d1); cg_f(b, d2); cg_f(b, m1); cg_f(b, m2); cg_f(b, lap); cg_f(b, thr); cg_f(b, de); cg_f(b, me); cg_f(b, me2);
        }
        cg_f(b, iz);
        /* thin edges fade with distance so far detail doesn't turn to noise */
        int fade = cg3(b, OP_(SSTEP), cg_c(b, cx->tmax * 0.16f), cg_c(b, cx->tmax * 0.05f), dep);
        cgi2(b, OP_(MUL), edge, fade);
        cgi2(b, OP_(MUL), edge, cg_c(b, b1u_clampf(ow, 0, 1)));
        cg_f(b, fade);
    }
    /* ---- bloom from bright neighbours ---- */
    if (s->bloom > 0.01f) {
        V3 acc = v3c(b, 0, 0, 0);
        acc = v3mov(b, acc);
        const int taps[8][2] = {{4, 0}, {-4, 0}, {0, 4}, {0, -4}, {7, 7}, {-7, 7}, {7, -7}, {-7, -7}};
        for (int i = 0; i < 8; i++) {
            int lumn = ldn(b, 9, taps[i][0], taps[i][1]);
            int wgt = cg3(b, OP_(SSTEP), cg_c(b, 0.7f), cg_c(b, 1.6f), lumn);
            int r = ldn(b, 4, taps[i][0], taps[i][1]);
            int g = ldn(b, 5, taps[i][0], taps[i][1]);
            int bb = ldn(b, 6, taps[i][0], taps[i][1]);
            cg_op(b, OP_(MAD), acc.x, r, wgt, acc.x);
            cg_op(b, OP_(MAD), acc.y, g, wgt, acc.y);
            cg_op(b, OP_(MAD), acc.z, bb, wgt, acc.z);
            cg_f(b, lumn); cg_f(b, wgt); cg_f(b, r); cg_f(b, g); cg_f(b, bb);
        }
        int k = cg_c(b, s->bloom * 0.12f);
        cg_op(b, OP_(MAD), c.x, acc.x, k, c.x);
        cg_op(b, OP_(MAD), c.y, acc.y, k, c.y);
        cg_op(b, OP_(MAD), c.z, acc.z, k, c.z);
        v3free(b, acc);
    }
    /* ---- exposure + tone mapping (linear -> display) ---- */
    int ex = cg_c(b, s->exposure > 0 ? s->exposure : 1.0f);
    cgi2(b, OP_(MUL), c.x, ex);
    cgi2(b, OP_(MUL), c.y, ex);
    cgi2(b, OP_(MUL), c.z, ex);
    int ch[3] = {c.x, c.y, c.z};
    for (int i = 0; i < 3; i++) {
        /* ACES filmic fit */
        int x = ch[i];
        int num = cg3(b, OP_(MAD), x, cg_c(b, 2.51f), cg_c(b, 0.03f));
        cgi2(b, OP_(MUL), num, x);
        int den = cg3(b, OP_(MAD), x, cg_c(b, 2.43f), cg_c(b, 0.59f));
        cgi2(b, OP_(MUL), den, x);
        cgi2(b, OP_(ADD), den, cg_c(b, 0.14f));
        cg_op(b, OP_(DIV), x, num, den, 0);
        cg_op(b, OP_(SAT), x, x, 0, 0);
        cg_op(b, OP_(POW), x, x, cg_c(b, 1.0f / 2.2f), 0);
        cg_f(b, num); cg_f(b, den);
    }
    /* ---- grading: saturation, contrast ---- */
    int lum = cg2(b, OP_(MUL), c.x, cg_c(b, 0.2126f));
    cg_op(b, OP_(MAD), lum, c.y, cg_c(b, 0.7152f), lum);
    cg_op(b, OP_(MAD), lum, c.z, cg_c(b, 0.0722f), lum);
    float sat = s->saturation > 0 ? s->saturation : 1.0f;
    float con = s->contrast > 0 ? s->contrast : 1.0f;
    if (s->style == B1U_STYLE_NOIR || s->style == B1U_STYLE_INK) sat = 0.0f;
    if (s->style == B1U_STYLE_PASTEL) sat *= 0.75f;
    int sk = cg_c(b, sat);
    cg_op(b, OP_(MIX), c.x, lum, c.x, sk);
    cg_op(b, OP_(MIX), c.y, lum, c.y, sk);
    cg_op(b, OP_(MIX), c.z, lum, c.z, sk);
    if (con != 1.0f) {
        int ck = cg_c(b, con), h = cg_c(b, 0.5f);
        for (int i = 0; i < 3; i++) {
            int x = i == 0 ? c.x : (i == 1 ? c.y : c.z);
            cgi2(b, OP_(SUB), x, h);
            cg_op(b, OP_(MAD), x, x, ck, h);
        }
    }
    /* ---- style transforms ---- */
    float ink[3] = {s->ink_color[0], s->ink_color[1], s->ink_color[2]};
    switch (s->style) {
    case B1U_STYLE_INK: {
        /* Paper first, at pixel scale (normalised to 720p): tooth (2 px grain), fibres
         * (thin ridges of stretched noise in two directions), slow mottling, rare flecks. */
        int px = cg1(b, OP_(ATTR), B1U_ATTR_X), py = cg1(b, OP_(ATTR), B1U_ATTR_Y);
        {
            int scl = cg2(b, OP_(DIV), cg_c(b, 720.0f), cg_u(B1U_U_HEIGHT));
            cgi2(b, OP_(MUL), px, scl);
            cgi2(b, OP_(MUL), py, scl);
            cg_f(b, scl);
        }
        int ta = cg2(b, OP_(MUL), px, cg_c(b, 0.55f)), tb = cg2(b, OP_(MUL), py, cg_c(b, 0.55f));
        int tooth = cg3(b, OP_(FBM2), ta, tb, cg_c(b, 2.0f));
        int pk = cg3(b, OP_(MAD), tooth, cg_c(b, 0.07f), cg_c(b, 1.0f));
        {
            /* fibres: thin ridges where stretched noise crosses zero, two directions */
            cg_op(b, OP_(MUL), ta, px, cg_c(b, 0.9f), 0);
            cg_op(b, OP_(MUL), tb, py, cg_c(b, 0.07f), 0);
            int f1 = cg2(b, OP_(NOISE2), ta, tb);
            cg_op(b, OP_(MAD), ta, px, cg_c(b, 0.06f), cg_c(b, 31.0f));
            cg_op(b, OP_(MUL), tb, py, cg_c(b, 0.85f), 0);
            int f2 = cg2(b, OP_(NOISE2), ta, tb);
            cg_op(b, OP_(ABS), f1, f1, 0, 0);
            cg_op(b, OP_(ABS), f2, f2, 0, 0);
            cgi2(b, OP_(MIN), f1, f2);
            cg_op(b, OP_(SSTEP), f1, cg_c(b, 0.05f), cg_c(b, 0.0f), f1);
            cg_op(b, OP_(MAD), pk, f1, cg_c(b, -0.045f), pk);
            /* slow mottling */
            cg_op(b, OP_(MUL), ta, px, cg_c(b, 0.004f), 0);
            cg_op(b, OP_(MUL), tb, py, cg_c(b, 0.004f), 0);
            cg_op(b, OP_(FBM2), f2, ta, tb, cg_c(b, 3.0f));
            cg_op(b, OP_(MAD), pk, f2, cg_c(b, 0.07f), pk);
            /* rare flecks */
            cg_op(b, OP_(MUL), ta, px, cg_c(b, 0.5f), 0);
            cg_op(b, OP_(MUL), tb, py, cg_c(b, 0.5f), 0);
            cg_op(b, OP_(HASH2), f2, ta, tb, 0);
            cg_op(b, OP_(GT), f2, f2, cg_c(b, 0.9965f), 0);
            cg_op(b, OP_(MAD), pk, f2, cg_c(b, -0.3f), pk);
            cg_f(b, f1); cg_f(b, f2);
        }
        cg_f(b, ta); cg_f(b, tb);
        V3 paper = {cg2(b, OP_(MUL), pk, cg_c(b, s->paper_color[0])), cg2(b, OP_(MUL), pk, cg_c(b, s->paper_color[1])),
                    cg2(b, OP_(MUL), pk, cg_c(b, s->paper_color[2]))};
        /* posterised grey wash for the world; dry brush breaks thin wash on the tooth */
        int tone = cg2(b, OP_(MUL), tooth, cg_c(b, 0.7f)); /* posterise, dithered by the tooth */
        cg_op(b, OP_(MAD), tone, lum, cg_c(b, 3.0f), tone);
        cg_op(b, OP_(FLOOR), tone, tone, 0, 0);
        cgi2(b, OP_(MUL), tone, cg_c(b, 1.0f / 3.0f));
        cg_op(b, OP_(MAD), tone, tone, cg_c(b, 0.8f), cg_c(b, 0.25f));
        cg_op(b, OP_(MAD), tone, tooth, cg_c(b, 0.05f), tone);
        cg_op(b, OP_(SAT), tone, tone, 0, 0);
        int it = cg2(b, OP_(SUB), cg_c(b, 1.0f), tone);
        int dry = cg3(b, OP_(MAD), it, cg_c(b, 1.6f), tooth);
        cg_op(b, OP_(SSTEP), dry, cg_c(b, 0.1f), cg_c(b, 0.45f), dry);
        cgi2(b, OP_(MUL), it, dry);
        /* brush outline: pressure varies along the stroke, the tooth breaks its edge */
        {
            int qa = cg2(b, OP_(MUL), px, cg_c(b, 0.045f)), qb = cg2(b, OP_(MUL), py, cg_c(b, 0.045f));
            int pr = cg2(b, OP_(NOISE2), qa, qb);
            cg_f(b, qa); cg_f(b, qb);
            cg_op(b, OP_(MAD), pr, pr, cg_c(b, 0.9f), cg_c(b, 0.85f));
            cg_op(b, OP_(MAD), pr, tooth, cg_c(b, 0.6f), pr);
            cg_op(b, OP_(SAT), pr, pr, 0, 0);
            int e2 = cg2(b, OP_(MUL), edge, pr);
            cgi2(b, OP_(MAX), it, e2);
            cg_f(b, pr); cg_f(b, e2);
        }
        cg_op(b, OP_(MIX), c.x, paper.x, cg_c(b, ink[0]), it);
        cg_op(b, OP_(MIX), c.y, paper.y, cg_c(b, ink[1]), it);
        cg_op(b, OP_(MIX), c.z, paper.z, cg_c(b, ink[2]), it);
        /* fighters: flat spot-colour silhouettes, a second pass of the same ink in shadow */
        if (s->nfigures > 0) {
            int fig = cg2(b, OP_(GE), mid, cg_c(b, (float)cx->fig_mat0));
            int f1 = cg2(b, OP_(LT), mid, cg_c(b, (float)(cx->fig_mat0 + 4 * s->nfigures)));
            cgi2(b, OP_(MUL), fig, f1);
            cg_op(b, OP_(GE), f1, mid, cg_c(b, (float)(cx->fig_mat0 + 4)), 0);
            V3 fc = {cg3(b, OP_(SEL), f1, cg_c(b, s->figs[1].cloth[0]), cg_c(b, s->figs[0].cloth[0])),
                     cg3(b, OP_(SEL), f1, cg_c(b, s->figs[1].cloth[1]), cg_c(b, s->figs[0].cloth[1])),
                     cg3(b, OP_(SEL), f1, cg_c(b, s->figs[1].cloth[2]), cg_c(b, s->figs[0].cloth[2]))};
            int sh = cg3(b, OP_(SSTEP), cg_c(b, 0.55f), cg_c(b, 0.25f), lum);
            int cov = cg3(b, OP_(MAD), sh, cg_c(b, 0.12f), cg_c(b, 0.86f));
            cg_op(b, OP_(MAD), cov, tooth, cg_c(b, 0.08f), cov);
            cg_op(b, OP_(SAT), cov, cov, 0, 0);
            int sh2 = cg2(b, OP_(MUL), sh, cg_c(b, 0.35f));
            cg_op(b, OP_(MIX), fc.x, fc.x, cg_c(b, ink[0]), sh2);
            cg_op(b, OP_(MIX), fc.y, fc.y, cg_c(b, ink[1]), sh2);
            cg_op(b, OP_(MIX), fc.z, fc.z, cg_c(b, ink[2]), sh2);
            int pr = cg2(b, OP_(MUL), fig, cov);
            V3 fpx = {cg3(b, OP_(MIX), paper.x, fc.x, cov), cg3(b, OP_(MIX), paper.y, fc.y, cov), cg3(b, OP_(MIX), paper.z, fc.z, cov)};
            cg_op(b, OP_(MUL), sh2, edge, cg_c(b, 0.85f), 0);
            cg_op(b, OP_(MIX), fpx.x, fpx.x, cg_c(b, ink[0]), sh2);
            cg_op(b, OP_(MIX), fpx.y, fpx.y, cg_c(b, ink[1]), sh2);
            cg_op(b, OP_(MIX), fpx.z, fpx.z, cg_c(b, ink[2]), sh2);
            cg_op(b, OP_(SEL), c.x, fig, fpx.x, c.x);
            cg_op(b, OP_(SEL), c.y, fig, fpx.y, c.y);
            cg_op(b, OP_(SEL), c.z, fig, fpx.z, c.z);
            v3free(b, fc); v3free(b, fpx);
            cg_f(b, fig); cg_f(b, f1); cg_f(b, sh); cg_f(b, cov); cg_f(b, sh2); cg_f(b, pr);
        }
        v3free(b, paper);
        cg_f(b, tone); cg_f(b, it); cg_f(b, dry); cg_f(b, tooth); cg_f(b, pk); cg_f(b, px); cg_f(b, py);
        break;
    }
    case B1U_STYLE_BLUEPRINT: {
        int gx = cg2(b, OP_(MUL), u, cg_c(b, 48.0f)), gy = cg2(b, OP_(MUL), v, cg_c(b, 27.0f));
        cg_op(b, OP_(FRACT), gx, gx, 0, 0);
        cg_op(b, OP_(FRACT), gy, gy, 0, 0);
        int lx = cg3(b, OP_(SSTEP), cg_c(b, 0.06f), cg_c(b, 0.0f), gx);
        int ly = cg3(b, OP_(SSTEP), cg_c(b, 0.06f), cg_c(b, 0.0f), gy);
        cgi2(b, OP_(MAX), lx, ly);
        cgi2(b, OP_(MUL), lx, cg_c(b, 0.18f));
        int fill = cg2(b, OP_(MUL), lum, cg_c(b, 0.25f));
        cgi2(b, OP_(ADD), fill, lx);
        cgi2(b, OP_(MAX), fill, edge);
        cg_op(b, OP_(MIX), c.x, cg_c(b, 0.05f), cg_c(b, 0.9f), fill);
        cg_op(b, OP_(MIX), c.y, cg_c(b, 0.22f), cg_c(b, 0.95f), fill);
        cg_op(b, OP_(MIX), c.z, cg_c(b, 0.48f), cg_c(b, 1.0f), fill);
        cg_f(b, gx); cg_f(b, gy); cg_f(b, lx); cg_f(b, ly); cg_f(b, fill);
        break;
    }
    case B1U_STYLE_NEON: {
        int hue = cg3(b, OP_(MAD), u, cg_c(b, 2.0f), cg2(b, OP_(MUL), cg_u(B1U_U_TIME), cg_c(b, 0.3f)));
        int r = cg1(b, OP_(SIN), hue);
        int g = cg1(b, OP_(SIN), cg2(b, OP_(ADD), hue, cg_c(b, 2.1f)));
        int bb = cg1(b, OP_(SIN), cg2(b, OP_(ADD), hue, cg_c(b, 4.2f)));
        cg_op(b, OP_(MAD), r, r, cg_c(b, 0.5f), cg_c(b, 0.5f));
        cg_op(b, OP_(MAD), g, g, cg_c(b, 0.5f), cg_c(b, 0.5f));
        cg_op(b, OP_(MAD), bb, bb, cg_c(b, 0.5f), cg_c(b, 0.5f));
        cg_op(b, OP_(MIX), c.x, c.x, r, edge);
        cg_op(b, OP_(MIX), c.y, c.y, g, edge);
        cg_op(b, OP_(MIX), c.z, c.z, bb, edge);
        cg_f(b, hue); cg_f(b, r); cg_f(b, g); cg_f(b, bb);
        break;
    }
    case B1U_STYLE_PIXEL: {
        int lv = cg_c(b, 6.0f), il = cg_c(b, 1.0f / 6.0f);
        int xs[3] = {c.x, c.y, c.z};
        for (int i = 0; i < 3; i++) {
            cgi2(b, OP_(MUL), xs[i], lv);
            cg_op(b, OP_(ROUND), xs[i], xs[i], 0, 0);
            cgi2(b, OP_(MUL), xs[i], il);
        }
        if (ow > 0.01f) {
            int k = cg2(b, OP_(SUB), cg_c(b, 1.0f), edge);
            cgi2(b, OP_(MUL), c.x, k); cgi2(b, OP_(MUL), c.y, k); cgi2(b, OP_(MUL), c.z, k);
            cg_f(b, k);
        }
        break;
    }
    case B1U_STYLE_PAINT: {
        int pu = cg2(b, OP_(MUL), u, cg_c(b, 220.0f)), pv = cg2(b, OP_(MUL), v, cg_c(b, 124.0f));
        int paper = cg3(b, OP_(FBM2), pu, pv, cg_c(b, 4.0f));
        cg_op(b, OP_(MAD), paper, paper, cg_c(b, 0.08f), cg_c(b, 1.0f));
        cgi2(b, OP_(MUL), c.x, paper); cgi2(b, OP_(MUL), c.y, paper); cgi2(b, OP_(MUL), c.z, paper);
        int k = cg_c(b, 0.35f);
        cg_op(b, OP_(MIX), c.x, c.x, cg_c(b, ink[0]), cg2(b, OP_(MUL), edge, k));
        cg_op(b, OP_(MIX), c.y, c.y, cg_c(b, ink[1]), cg2(b, OP_(MUL), edge, k));
        cg_op(b, OP_(MIX), c.z, c.z, cg_c(b, ink[2]), cg2(b, OP_(MUL), edge, k));
        cg_f(b, pu); cg_f(b, pv); cg_f(b, paper);
        break;
    }
    case B1U_STYLE_PASTEL: {
        int k = cg_c(b, 0.22f);
        cg_op(b, OP_(MIX), c.x, c.x, cg_c(b, 1.0f), k);
        cg_op(b, OP_(MIX), c.y, c.y, cg_c(b, 0.97f), k);
        cg_op(b, OP_(MIX), c.z, c.z, cg_c(b, 0.95f), k);
        if (ow > 0.01f) {
            cg_op(b, OP_(MIX), c.x, c.x, cg_c(b, ink[0]), edge);
            cg_op(b, OP_(MIX), c.y, c.y, cg_c(b, ink[1]), edge);
            cg_op(b, OP_(MIX), c.z, c.z, cg_c(b, ink[2]), edge);
        }
        break;
    }
    default:
        if (ow > 0.01f) {
            cg_op(b, OP_(MIX), c.x, c.x, cg_c(b, ink[0]), edge);
            cg_op(b, OP_(MIX), c.y, c.y, cg_c(b, ink[1]), edge);
            cg_op(b, OP_(MIX), c.z, c.z, cg_c(b, ink[2]), edge);
        }
        break;
    }
    /* ---- anime impact frames at choreography contacts: flash, starburst, shock ring ---- */
    if (s->nfigures >= 2) {
        int sxr = cg1(b, OP_(ATTR), B1U_ATTR_SX), syr = cg1(b, OP_(ATTR), B1U_ATTR_SY);
        for (int k = 0; k < B1U_R3_NFX; k++) {
            int ub = B1U_R3_IMPACT + k * 4;
            int skipfx = b1u_pb_label(b);
            int live = cg2(b, OP_(LT), cg_u(ub + 2), cg_c(b, 0.33f));
            b1u_pb_jmp(b, OP_(JNONE), live, skipfx);
            int dx = cg2(b, OP_(SUB), sxr, cg_u(ub)), dy = cg2(b, OP_(SUB), syr, cg_u(ub + 1));
            int d = cg2(b, OP_(LEN2), dx, dy);
            int age = cg2(b, OP_(MUL), cg_u(ub + 2), cg_c(b, 1.0f / 0.33f));
            int fade = cg2(b, OP_(SUB), cg_c(b, 1.0f), age);
            /* starburst rays */
            int ang = cg2(b, OP_(ATAN2), dy, dx);
            cg_op(b, OP_(MUL), ang, ang, cg_c(b, 7.0f), 0);
            cg_op(b, OP_(ADD), ang, ang, cg_c(b, (float)k * 1.7f), 0);
            int ray = cg1(b, OP_(COS), ang);
            cg_op(b, OP_(ABS), ray, ray, 0, 0);
            cg_op(b, OP_(POW), ray, ray, cg_c(b, 18.0f), 0);
            int reach = cg3(b, OP_(MAD), age, cg_c(b, 0.5f), cg_c(b, 0.12f));
            int rfall = cg3(b, OP_(SSTEP), reach, cg_c(b, 0.0f), d);
            cgi2(b, OP_(MUL), ray, rfall);
            /* shock ring expanding with age */
            int rr = cg2(b, OP_(MUL), age, cg_c(b, 0.42f));
            int rd2 = cg2(b, OP_(SUB), d, rr);
            cg_op(b, OP_(ABS), rd2, rd2, 0, 0);
            int ring = cg3(b, OP_(SSTEP), cg_c(b, 0.012f), cg_c(b, 0.0f), rd2);
            /* core flash */
            int flash = cg2(b, OP_(MUL), d, cg_c(b, -28.0f));
            cg_op(b, OP_(EXP), flash, flash, 0, 0);
            int amt = cg2(b, OP_(MAX), ray, ring);
            cgi2(b, OP_(MAX), amt, flash);
            cgi2(b, OP_(MUL), amt, fade);
            /* hits are white-gold, blocks white-blue, parries orange */
            int ishit = cg2(b, OP_(EQ), cg_u(ub + 3), cg_c(b, (float)1));
            int ispar = cg2(b, OP_(EQ), cg_u(ub + 3), cg_c(b, (float)3));
            int cr = cg3(b, OP_(SEL), ishit, cg_c(b, 1.0f), cg_c(b, 0.85f));
            int cgc = cg3(b, OP_(SEL), ishit, cg_c(b, 0.92f), cg_c(b, 0.93f));
            int cbc = cg3(b, OP_(SEL), ishit, cg_c(b, 0.6f), cg_c(b, 1.0f));
            cg_op(b, OP_(SEL), cr, ispar, cg_c(b, 1.0f), cr);
            cg_op(b, OP_(SEL), cgc, ispar, cg_c(b, 0.62f), cgc);
            cg_op(b, OP_(SEL), cbc, ispar, cg_c(b, 0.2f), cbc);
            cg_op(b, OP_(SAT), amt, amt, 0, 0);
            /* manga focus lines: ink wedges from the frame edge toward the contact, each
             * with its own width and reach, leaving the centre clear */
            if (s->style == B1U_STYLE_INK || s->style == B1U_STYLE_CEL || s->style == B1U_STYLE_FLAT) {
                int la = cg2(b, OP_(ATAN2), dy, dx);
                cg_op(b, OP_(MAD), la, la, cg_c(b, 90.0f / 6.2831853f), cg_c(b, (float)k * 7.31f + 0.5f));
                int lid = cg1(b, OP_(FLOOR), la);
                cg_op(b, OP_(FRACT), la, la, 0, 0);
                cg_op(b, OP_(SUB), la, la, cg_c(b, 0.5f), 0);
                cg_op(b, OP_(ABS), la, la, 0, 0);
                int lh = cg2(b, OP_(HASH2), lid, cg_c(b, (float)k * 3.0f + 5.0f));
                int r0 = cg2(b, OP_(HASH2), lid, cg_c(b, (float)k * 3.0f + 9.0f));
                cg_op(b, OP_(MAD), r0, r0, cg_c(b, 0.4f), cg_c(b, 0.34f));
                cg_op(b, OP_(MAD), r0, age, cg_c(b, -0.12f), r0);
                int wdt = cg3(b, OP_(MAD), lh, cg_c(b, 0.2f), cg_c(b, 0.03f));
                int grow = cg2(b, OP_(ADD), r0, cg_c(b, 0.7f));
                cg_op(b, OP_(SSTEP), grow, r0, grow, d);
                cgi2(b, OP_(MUL), wdt, grow);
                cg_op(b, OP_(MAX), wdt, wdt, cg_c(b, 0.002f), 0); /* a zero-width sstep is a full step */
                cg_op(b, OP_(MUL), grow, wdt, cg_c(b, 0.6f), 0);
                int lin = cg3(b, OP_(SSTEP), wdt, grow, la);
                cg_op(b, OP_(ADD), grow, r0, cg_c(b, 0.05f), 0);
                cg_op(b, OP_(SSTEP), grow, r0, grow, d);
                cgi2(b, OP_(MUL), lin, grow);
                cg_op(b, OP_(GT), grow, lh, cg_c(b, 0.45f), 0);
                cgi2(b, OP_(MUL), lin, grow);
                cgi2(b, OP_(MUL), lin, fade);
                cgi2(b, OP_(MUL), lin, fade);
                cg_op(b, OP_(NE), grow, cg_u(ub + 3), cg_c(b, 2.0f), 0); /* not for blocks */
                cgi2(b, OP_(MUL), lin, grow);
                cgi2(b, OP_(MUL), lin, cg_c(b, s->style == B1U_STYLE_INK ? 0.95f : 0.8f));
                float lc = s->style == B1U_STYLE_INK ? ink[0] : 0.04f;
                cg_op(b, OP_(MIX), c.x, c.x, cg_c(b, lc), lin);
                cg_op(b, OP_(MIX), c.y, c.y, cg_c(b, s->style == B1U_STYLE_INK ? ink[1] : 0.04f), lin);
                cg_op(b, OP_(MIX), c.z, c.z, cg_c(b, s->style == B1U_STYLE_INK ? ink[2] : 0.06f), lin);
                cg_f(b, la); cg_f(b, lid); cg_f(b, lh); cg_f(b, r0); cg_f(b, wdt); cg_f(b, grow); cg_f(b, lin);
            }
            cg_op(b, OP_(MIX), c.x, c.x, cr, amt);
            cg_op(b, OP_(MIX), c.y, c.y, cgc, amt);
            cg_op(b, OP_(MIX), c.z, c.z, cbc, amt);
            cg_f(b, dx); cg_f(b, dy); cg_f(b, d); cg_f(b, age); cg_f(b, fade); cg_f(b, ang); cg_f(b, ray); cg_f(b, reach);
            cg_f(b, rfall); cg_f(b, rr); cg_f(b, rd2); cg_f(b, ring); cg_f(b, flash); cg_f(b, amt); cg_f(b, ishit);
            cg_f(b, ispar); cg_f(b, cr); cg_f(b, cgc); cg_f(b, cbc);
            b1u_pb_place(b, skipfx);
            cg_f(b, live);
        }
        /* strike smears: a tapered crescent along each fast hand / foot path (zero width at
         * the fist, swelling mid-arc, thinning to the tail), skipped when nothing strikes */
        {
            int pix = cg2(b, OP_(DIV), cg_c(b, 2.4f), cg_u(B1U_U_HEIGHT)); /* ~1.2 px in screen units */
            int npix = cg1(b, OP_(NEG), pix);
            for (int i = 0; i < B1U_R3_NTRAIL; i++) {
                int ub = B1U_R3_TRAIL + i * B1U_R3_TRAILSZ;
                int str = cg_u(ub + B1U_R3_TRAILPTS * 2), wid = cg_u(ub + B1U_R3_TRAILPTS * 2 + 1);
                int skp = b1u_pb_label(b);
                int on = cg2(b, OP_(GT), str, cg_c(b, 0.02f));
                b1u_pb_jmp(b, OP_(JNONE), on, skp);
                int best = cg1(b, OP_(MOV), cg_c(b, 1e9f)), bs = cg1(b, OP_(MOV), cg_c(b, 0.0f));
                int ex = cg_r(b), ey = cg_r(b), rx = cg_r(b), ry = cg_r(b), h = cg_r(b), t = cg_r(b), sv = cg_r(b);
                for (int k = 0; k < B1U_R3_TRAILPTS - 1; k++) {
                    int ax = cg_u(ub + 2 * k), ay = cg_u(ub + 2 * k + 1), bx = cg_u(ub + 2 * k + 2), by = cg_u(ub + 2 * k + 3);
                    cg_op(b, OP_(SUB), ex, bx, ax, 0);
                    cg_op(b, OP_(SUB), ey, by, ay, 0);
                    cg_op(b, OP_(SUB), rx, sxr, ax, 0);
                    cg_op(b, OP_(SUB), ry, syr, ay, 0);
                    cg_op(b, OP_(MUL), h, rx, ex, 0);
                    cg_op(b, OP_(MAD), h, ry, ey, h);
                    cg_op(b, OP_(MUL), t, ex, ex, 0);
                    cg_op(b, OP_(MAD), t, ey, ey, t);
                    cg_op(b, OP_(MAX), t, t, cg_c(b, 1e-8f), 0);
                    cgi2(b, OP_(DIV), h, t);
                    cg_op(b, OP_(SAT), h, h, 0, 0);
                    cg_op(b, OP_(MUL), t, h, ex, 0);
                    cgi2(b, OP_(SUB), rx, t);
                    cg_op(b, OP_(MUL), t, h, ey, 0);
                    cgi2(b, OP_(SUB), ry, t);
                    cg_op(b, OP_(LEN2), t, rx, ry, 0);
                    /* trail parameter s in [0,1]; width profile sin(pi * s^0.7) */
                    cg_op(b, OP_(ADD), sv, h, cg_c(b, (float)k), 0);
                    cgi2(b, OP_(MUL), sv, cg_c(b, 1.0f / (float)(B1U_R3_TRAILPTS - 1)));
                    cg_op(b, OP_(POW), h, sv, cg_c(b, 0.7f), 0);
                    cgi2(b, OP_(MUL), h, cg_c(b, 3.14159265f));
                    cg_op(b, OP_(SIN), h, h, 0, 0);
                    cgi2(b, OP_(MUL), h, wid);
                    cgi2(b, OP_(SUB), t, h); /* signed distance to the crescent */
                    cg_op(b, OP_(LT), h, t, best, 0);
                    cg_op(b, OP_(SEL), best, h, t, best);
                    cg_op(b, OP_(SEL), bs, h, sv, bs);
                }
                int a = cg3(b, OP_(SSTEP), pix, npix, best);
                cgi2(b, OP_(MUL), a, str);
                cg_op(b, OP_(MAD), t, bs, cg_c(b, -0.55f), cg_c(b, 1.0f));
                cgi2(b, OP_(MUL), a, t);
                /* streak texture along the arc */
                cg_op(b, OP_(MUL), t, best, cg_c(b, 260.0f), 0);
                cg_op(b, OP_(SIN), t, t, 0, 0);
                cg_op(b, OP_(MAD), t, t, cg_c(b, 0.12f), cg_c(b, 0.88f));
                cgi2(b, OP_(MUL), a, t);
                float col[3] = {1.0f, 0.97f, 0.92f};
                if (s->style == B1U_STYLE_INK) { col[0] = ink[0]; col[1] = ink[1]; col[2] = ink[2]; }
                else if (s->style == B1U_STYLE_FLAT || s->style == B1U_STYLE_NOIR) { col[0] = col[1] = col[2] = 0.96f; }
                cgi2(b, OP_(MUL), a, cg_c(b, 0.9f));
                cg_op(b, OP_(MIX), c.x, c.x, cg_c(b, col[0]), a);
                cg_op(b, OP_(MIX), c.y, c.y, cg_c(b, col[1]), a);
                cg_op(b, OP_(MIX), c.z, c.z, cg_c(b, col[2]), a);
                cg_f(b, best); cg_f(b, bs); cg_f(b, ex); cg_f(b, ey); cg_f(b, rx); cg_f(b, ry); cg_f(b, h); cg_f(b, t); cg_f(b, sv);
                cg_f(b, a);
                b1u_pb_place(b, skp);
                cg_f(b, on);
            }
            cg_f(b, pix); cg_f(b, npix);
        }
        cg_f(b, sxr); cg_f(b, syr);
    }
    /* ---- weather layers (screen space, after styling so every style keeps them) ---- */
    if (s->weather != B1U_WX_NONE) {
        int px = cg1(b, OP_(ATTR), B1U_ATTR_X), py = cg1(b, OP_(ATTR), B1U_ATTR_Y);
        int sc = cg2(b, OP_(DIV), cg_c(b, 720.0f), cg_u(B1U_U_HEIGHT));
        cgi2(b, OP_(MUL), px, sc);
        cgi2(b, OP_(MUL), py, sc);
        int layer = cg1(b, OP_(MOV), cg_c(b, 0.0f));
        float amt = s->weather_amount > 0 ? s->weather_amount : 0.6f;
        for (int L = 0; L < 3; L++) {
            float scale = 1.0f + (float)L * 0.6f;
            if (s->weather == B1U_WX_RAIN) {
                /* streaks: cells 6 x 60 px falling fast, slanted */
                int x = cg3(b, OP_(MAD), py, cg_c(b, 0.18f), px);
                cgi2(b, OP_(MUL), x, cg_c(b, scale / 7.0f));
                int y = cg3(b, OP_(MAD), cg_u(B1U_U_TIME), cg_c(b, 900.0f / scale), py);
                cgi2(b, OP_(MUL), y, cg_c(b, scale / 70.0f));
                int col = cg1(b, OP_(FLOOR), x);
                int off = cg2(b, OP_(HASH2), col, cg_c(b, (float)L * 13.0f));
                cgi2(b, OP_(ADD), y, off);
                int fy = cg1(b, OP_(FRACT), y);
                int fx = cg1(b, OP_(FRACT), x);
                int on = cg2(b, OP_(HASH2), col, cg1(b, OP_(FLOOR), y));
                int sel = cg3(b, OP_(SSTEP), cg_c(b, 1.0f - amt * 0.35f), cg_c(b, 1.0f), on);
                int sx2 = cg2(b, OP_(SUB), fx, cg_c(b, 0.5f));
                cg_op(b, OP_(ABS), sx2, sx2, 0, 0);
                int lx = cg3(b, OP_(SSTEP), cg_c(b, 0.12f), cg_c(b, 0.0f), sx2);
                int ly = cg3(b, OP_(SSTEP), cg_c(b, 0.0f), cg_c(b, 0.6f), fy);
                cgi2(b, OP_(MUL), lx, ly);
                cgi2(b, OP_(MUL), lx, sel);
                cg_op(b, OP_(MAD), layer, lx, cg_c(b, 0.35f / scale), layer);
                cg_f(b, x); cg_f(b, y); cg_f(b, col); cg_f(b, off); cg_f(b, fy); cg_f(b, fx); cg_f(b, on); cg_f(b, sel); cg_f(b, sx2); cg_f(b, lx); cg_f(b, ly);
            } else {
                /* flakes / embers / petals: drifting soft dots */
                float cell = 38.0f / scale;
                float fall = s->weather == B1U_WX_EMBERS ? -50.0f : (s->weather == B1U_WX_SNOW ? 45.0f : 60.0f);
                int y = cg3(b, OP_(MAD), cg_u(B1U_U_TIME), cg_c(b, -fall / scale), py);
                int sway = cg3(b, OP_(MAD), cg_u(B1U_U_TIME), cg_c(b, 0.9f), cg2(b, OP_(MUL), py, cg_c(b, 0.01f)));
                cg_op(b, OP_(SIN), sway, sway, 0, 0);
                int x = cg3(b, OP_(MAD), sway, cg_c(b, 12.0f), px);
                cgi2(b, OP_(MUL), x, cg_c(b, 1.0f / cell));
                cgi2(b, OP_(MUL), y, cg_c(b, 1.0f / cell));
                int cxr = cg1(b, OP_(FLOOR), x), cyr = cg1(b, OP_(FLOOR), y);
                cgi2(b, OP_(ADD), cxr, cg_c(b, (float)L * 31.0f));
                int h = cg2(b, OP_(HASH2), cxr, cyr);
                int h2 = cg2(b, OP_(HASH2), cyr, cxr);
                int fx = cg1(b, OP_(FRACT), x), fy = cg1(b, OP_(FRACT), y);
                int ox = cg3(b, OP_(MAD), h, cg_c(b, 0.6f), cg_c(b, 0.2f));
                int oy = cg3(b, OP_(MAD), h2, cg_c(b, 0.6f), cg_c(b, 0.2f));
                cgi2(b, OP_(SUB), fx, ox);
                cgi2(b, OP_(SUB), fy, oy);
                int d = cg2(b, OP_(LEN2), fx, fy);
                float rad = 0.06f * scale * (s->weather == B1U_WX_PETALS ? 1.4f : 1.0f);
                int dot = cg3(b, OP_(SSTEP), cg_c(b, rad), cg_c(b, rad * 0.4f), d);
                int keep = cg3(b, OP_(SSTEP), cg_c(b, 1.0f - amt * 0.7f), cg_c(b, 1.0f), cg2(b, OP_(HASH2), cyr, cg2(b, OP_(ADD), cxr, cg_c(b, 7.0f))));
                cgi2(b, OP_(MUL), dot, keep);
                cg_op(b, OP_(MAD), layer, dot, cg_c(b, 0.9f / scale), layer);
                cg_f(b, y); cg_f(b, sway); cg_f(b, x); cg_f(b, cxr); cg_f(b, cyr); cg_f(b, h); cg_f(b, h2); cg_f(b, fx); cg_f(b, fy); cg_f(b, ox); cg_f(b, oy); cg_f(b, d); cg_f(b, dot); cg_f(b, keep);
            }
        }
        cg_op(b, OP_(SAT), layer, layer, 0, 0);
        float wc[3] = {0.85f, 0.88f, 0.95f};
        if (s->weather == B1U_WX_EMBERS) { wc[0] = 1.0f; wc[1] = 0.55f; wc[2] = 0.15f; }
        if (s->weather == B1U_WX_PETALS) { wc[0] = 1.0f; wc[1] = 0.72f; wc[2] = 0.82f; }
        if (s->weather == B1U_WX_SNOW) { wc[0] = 1.0f; wc[1] = 1.0f; wc[2] = 1.0f; }
        cg_op(b, OP_(MIX), c.x, c.x, cg_c(b, wc[0]), layer);
        cg_op(b, OP_(MIX), c.y, c.y, cg_c(b, wc[1]), layer);
        cg_op(b, OP_(MIX), c.z, c.z, cg_c(b, wc[2]), layer);
        cg_f(b, px); cg_f(b, py); cg_f(b, sc); cg_f(b, layer);
    }
    /* ---- vignette + film grain ---- */
    if (s->vignette > 0.0f) {
        int dx = cg2(b, OP_(SUB), u, cg_c(b, 0.5f)), dy = cg2(b, OP_(SUB), v, cg_c(b, 0.5f));
        int r2 = cg2(b, OP_(MUL), dx, dx);
        cg_op(b, OP_(MAD), r2, dy, dy, r2);
        int vg = cg3(b, OP_(MAD), r2, cg_c(b, -s->vignette * 1.6f), cg_c(b, 1.0f));
        cg_op(b, OP_(SAT), vg, vg, 0, 0);
        cgi2(b, OP_(MUL), c.x, vg); cgi2(b, OP_(MUL), c.y, vg); cgi2(b, OP_(MUL), c.z, vg);
        cg_f(b, dx); cg_f(b, dy); cg_f(b, r2); cg_f(b, vg);
    }
    if (s->grain > 0.0f) {
        int px = cg1(b, OP_(ATTR), B1U_ATTR_X), py = cg1(b, OP_(ATTR), B1U_ATTR_Y);
        int g = cg3(b, OP_(HASH3), px, py, cg_u(B1U_U_FRAME));
        cg_op(b, OP_(MAD), g, g, cg_c(b, s->grain), cg_c(b, -s->grain * 0.5f));
        cgi2(b, OP_(ADD), c.x, g); cgi2(b, OP_(ADD), c.y, g); cgi2(b, OP_(ADD), c.z, g);
        cg_f(b, px); cg_f(b, py); cg_f(b, g);
    }
    cg_op(b, OP_(STP), 0, c.x, 0, 0);
    cg_op(b, OP_(STP), 1, c.y, 0, 0);
    cg_op(b, OP_(STP), 2, c.z, 0, 0);
    v3free(b, c);
    cg_f(b, dep); cg_f(b, mid); cg_f(b, edge); cg_f(b, lum); cg_f(b, u); cg_f(b, v);
}

/* ------------------------------------------------------------------ entry */

int b1u_compile_3d(const b1u_scene *s, b1u_program *out, char *err, size_t errn) {
    b1u_program_init(out);
    out->seed = s->seed;
    out->nplanes = s->nfigures > 0 ? B1U_ENGINE_PLANES : B1U_3D_PLANES;
    b1u_pb pb;
    b1u_pb_init(&pb, out);
    cctx cx;
    memset(&cx, 0, sizeof cx);
    cx.s = s;
    cx.b = &pb;
    cx.tmax = s->terrain == B1U_TER_NONE ? 120.0f : 260.0f;
    if (s->sky == B1U_SKY_SPACE) cx.tmax = 400.0f;
    {
        float ym = -1e9f;
        if (s->terrain != B1U_TER_NONE) {
            float k = s->terrain == B1U_TER_PLANE ? 0.0f : (s->terrain == B1U_TER_ISLANDS ? 2.2f : (s->terrain == B1U_TER_DUNES ? 1.7f : 1.15f));
            ym = fmaxf(ym, s->terrain_height * k + 0.05f);
        }
        if (s->water) ym = fmaxf(ym, s->water_level + 0.05f);
        for (int i = 0; i < s->nobjs; i++) {
            const b1u_object *o = &s->objs[i];
            if (o->dyn > 0) { ym = 1e9f; break; } /* host-driven: no static bound */
            float ext = fmaxf(o->size[0], fmaxf(o->size[1], o->size[2]));
            if (o->vary) ext *= 1.7f;
            if (o->anim & B1U_ANIM_PULSE) ext *= 1.5f;
            float dpiv = sqrtf((o->pos[0] - o->pivot[0]) * (o->pos[0] - o->pivot[0]) + (o->pos[1] - o->pivot[1]) * (o->pos[1] - o->pivot[1]) +
                               (o->pos[2] - o->pivot[2]) * (o->pos[2] - o->pivot[2]));
            float amp = (o->anim & (B1U_ANIM_BOB | B1U_ANIM_BOUNCE)) ? (o->anim_amp > 0 ? o->anim_amp : 0.3f) * 3.0f : 0.0f;
            float top = (o->anim & (B1U_ANIM_SPIN | B1U_ANIM_SWAY)) ? o->pivot[1] + dpiv + ext : o->pos[1] + ext;
            ym = fmaxf(ym, top + amp + 0.1f);
        }
        if (s->nfigures) ym = fmaxf(ym, s->arena_center[1] + 2.4f);
        cx.ymax = ym > -1e8f ? ym : 1e9f;
    }
    build_mats(&cx);
    int lab_main = b1u_pb_label(&pb), lab_lo = b1u_pb_label(&pb), lab_hi = b1u_pb_label(&pb);
    b1u_pb_jmp(&pb, OP_(JMP), 0, lab_main);
    /* map subroutines own r32..r63 */
    pb.regs_used = window_map();
    b1u_pb_place(&pb, lab_lo);
    gen_map(&cx, 0);
    pb.regs_used = window_map();
    b1u_pb_place(&pb, lab_hi);
    gen_map(&cx, 1);
    int map_hi = pb.hiwater;
    /* main body owns r0..r(MAPBASE-1) */
    pb.regs_used = window_main();
    pb.hiwater = 0;
    b1u_pb_place(&pb, lab_main);
    gen_main(&cx, lab_lo, lab_hi);
    if (getenv("B1U_DEBUG_REGS")) fprintf(stderr, "compile3d: map hiwater r%d, main hiwater r%d\n", map_hi, pb.hiwater);
    b1u_pb_op(&pb, OP_(BARRIER), 0, 0, 0, 0);
    pb.regs_used = 0;
    gen_post(&cx);
    b1u_pb_op(&pb, OP_(HALT), 0, 0, 0, 0);
    int rc = b1u_pb_finish(&pb);
    if (rc != 0) snprintf(err, errn, "compile3d: %s", pb.errmsg);
    b1u_pb_free(&pb);
    char buf[64];
    b1u_program_meta(out, "compiler", "b1u-compile3d/1");
    b1u_program_meta(out, "prompt", s->prompt);
    snprintf(buf, sizeof buf, "%llu", (unsigned long long)s->seed);
    b1u_program_meta(out, "scene_seed", buf);
    if (s->unbound[0]) b1u_program_meta(out, "unbound_concepts", s->unbound);
    return rc;
}
