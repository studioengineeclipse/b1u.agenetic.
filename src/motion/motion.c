/*
 * B1U motion design (KAGENASHI JMV grammar): atom program + host-side director.
 *
 * Director model: the composition is ONE graphic system whose state advances phrase by
 * phrase. Each new state is derived from the previous one by an operation (stretch,
 * compress, split, merge, fold to grid, extrude to stairs, wrap to orbit, flip, wipe),
 * so every shape keeps its identity across cuts. Transitions use staggered easing with
 * anticipation/overshoot; inside a phrase, kick/snare/hat envelopes drive micro-motion;
 * section energy drives colour-information and density curves. The final frame is left
 * mid-transformation (END FORWARD) because phrases simply continue.
 */
#include "b1u/audio.h"
#include "b1u/motion.h"
#include "../render/cg.h"

#include <stdlib.h>
#include <string.h>

#define NS B1U_MOTION_SLOTS

static int slot_u(int slot, int field) { return B1U_MOTION_BASE + slot * B1U_MOTION_STRIDE + field; }

/* ------------------------------------------------------------------ atom program */

static int box_sdf(b1u_pb *b, int dx, int dy, int slot) {
    int rot = cg_u(slot_u(slot, MS_ROT));
    int c = cg1(b, OP_(COS), rot), s = cg1(b, OP_(SIN), rot);
    int lx = cg2(b, OP_(MUL), dx, c);
    cg_op(b, OP_(MAD), lx, dy, s, lx);
    int ly = cg2(b, OP_(MUL), dy, c);
    int t = cg2(b, OP_(MUL), dx, s);
    cgi2(b, OP_(SUB), ly, t);
    cg_f(b, t); cg_f(b, c); cg_f(b, s);
    int fl = cg1(b, OP_(ABS), cg_u(slot_u(slot, MS_FLIP)));
    int we = cg2(b, OP_(MUL), cg_u(slot_u(slot, MS_W)), fl);
    cgi2(b, OP_(MAX), we, cg_c(b, 0.0005f));
    int he = cg2(b, OP_(MAX), cg_u(slot_u(slot, MS_H)), cg_c(b, 0.0005f));
    int r = cg2(b, OP_(MIN), we, he);
    cgi2(b, OP_(MUL), r, cg_u(slot_u(slot, MS_ROUND)));
    int qx = cg1(b, OP_(ABS), lx), qy = cg1(b, OP_(ABS), ly);
    cgi2(b, OP_(SUB), qx, we);
    cgi2(b, OP_(ADD), qx, r);
    cgi2(b, OP_(SUB), qy, he);
    cgi2(b, OP_(ADD), qy, r);
    int z = cg_c(b, 0.0f);
    int mx = cg2(b, OP_(MAX), qx, z), my = cg2(b, OP_(MAX), qy, z);
    int d = cg2(b, OP_(LEN2), mx, my);
    int in = cg2(b, OP_(MAX), qx, qy);
    cgi2(b, OP_(MIN), in, z);
    cgi2(b, OP_(ADD), d, in);
    cgi2(b, OP_(SUB), d, r);
    /* stroke: |d| - stroke when stroke > 0 */
    int st = cg_u(slot_u(slot, MS_STROKE));
    int ad = cg1(b, OP_(ABS), d);
    cgi2(b, OP_(SUB), ad, st);
    int has = cg2(b, OP_(GT), st, z);
    cg_op(b, OP_(SEL), d, has, ad, d);
    cg_f(b, ad); cg_f(b, has);
    cg_f(b, fl); cg_f(b, we); cg_f(b, he); cg_f(b, r); cg_f(b, qx); cg_f(b, qy); cg_f(b, mx); cg_f(b, my); cg_f(b, in);
    /* keep local coords for patterns in r60/r61 */
    cg_op(b, OP_(MOV), 60, lx, 0, 0);
    cg_op(b, OP_(MOV), 61, ly, 0, 0);
    cg_f(b, lx); cg_f(b, ly);
    return d;
}

int b1u_compile_motion(const b1u_scene *s, b1u_program *out, char *err, size_t errn) {
    b1u_program_init(out);
    out->seed = s->seed;
    out->nplanes = 4;
    b1u_pb pb;
    b1u_pb_init(&pb, out);
    b1u_pb *b = &pb;
    b->regs_used = (1ULL << 60) | (1ULL << 61);
    int sx = cg1(b, OP_(ATTR), B1U_ATTR_SX), sy = cg1(b, OP_(ATTR), B1U_ATTR_SY);
    V3 col = {cg1(b, OP_(MOV), cg_u(MG_BGR)), cg1(b, OP_(MOV), cg_u(MG_BGG)), cg1(b, OP_(MOV), cg_u(MG_BGB))};
    int aak = cg2(b, OP_(MUL), cg_u(B1U_U_HEIGHT), cg_c(b, 0.5f));
    for (int i = 0; i < NS; i++) {
        int skip = b1u_pb_label(b);
        /* tile culling: bounding circle + extrusion */
        int dx = cg2(b, OP_(SUB), sx, cg_u(slot_u(i, MS_X)));
        int dy = cg2(b, OP_(SUB), sy, cg_u(slot_u(i, MS_Y)));
        int rad = cg2(b, OP_(LEN2), cg_u(slot_u(i, MS_W)), cg_u(slot_u(i, MS_H)));
        cgi2(b, OP_(ADD), rad, cg_u(slot_u(i, MS_DEPTH)));
        cgi2(b, OP_(ADD), rad, cg_u(slot_u(i, MS_STROKE)));
        cgi2(b, OP_(ADD), rad, cg_c(b, 0.03f));
        int dist = cg2(b, OP_(LEN2), dx, dy);
        int near = cg2(b, OP_(LT), dist, rad);
        int vis = cg2(b, OP_(GT), cg_u(slot_u(i, MS_A)), cg_c(b, 0.002f));
        cgi2(b, OP_(AND), near, vis);
        cg_f(b, rad); cg_f(b, dist); cg_f(b, vis);
        b1u_pb_jmp(b, OP_(JNONE), near, skip);
        cg_f(b, near);
        int A = cg_u(slot_u(i, MS_A));
        V3 sc = {cg_u(slot_u(i, MS_R)), cg_u(slot_u(i, MS_G)), cg_u(slot_u(i, MS_B))};
        /* 2.5D extrusion along the light vector */
        {
            int skipd = b1u_pb_label(b);
            int hasd = cg2(b, OP_(GT), cg_u(slot_u(i, MS_DEPTH)), cg_c(b, 0.002f));
            b1u_pb_jmp(b, OP_(JNONE), hasd, skipd);
            cg_f(b, hasd);
            int vx = cg2(b, OP_(MUL), cg_u(MG_LIGHTX), cg_u(slot_u(i, MS_DEPTH)));
            int vy = cg2(b, OP_(MUL), cg_u(MG_LIGHTY), cg_u(slot_u(i, MS_DEPTH)));
            int vv = cg2(b, OP_(MUL), vx, vx);
            cg_op(b, OP_(MAD), vv, vy, vy, vv);
            cgi2(b, OP_(ADD), vv, cg_c(b, 1e-6f));
            int tt = cg2(b, OP_(MUL), dx, vx);
            cg_op(b, OP_(MAD), tt, dy, vy, tt);
            cgi2(b, OP_(DIV), tt, vv);
            cg_op(b, OP_(SAT), tt, tt, 0, 0);
            int ex = cg2(b, OP_(MUL), vx, tt);
            cg_op(b, OP_(SUB), ex, dx, ex, 0);
            int ey = cg2(b, OP_(MUL), vy, tt);
            cg_op(b, OP_(SUB), ey, dy, ey, 0);
            int ds = box_sdf(b, ex, ey, i);
            int cv = cg2(b, OP_(MUL), ds, aak);
            cg_op(b, OP_(SUB), cv, cg_c(b, 0.5f), cv, 0);
            cg_op(b, OP_(SAT), cv, cv, 0, 0);
            cgi2(b, OP_(MUL), cv, A);
            /* side colour: darker, pulled toward ink */
            V3 side = {cg2(b, OP_(MUL), sc.x, cg_c(b, 0.5f)), cg2(b, OP_(MUL), sc.y, cg_c(b, 0.5f)), cg2(b, OP_(MUL), sc.z, cg_c(b, 0.5f))};
            cg_op(b, OP_(MAD), side.x, cg_u(MG_INKR), cg_c(b, 0.12f), side.x);
            cg_op(b, OP_(MAD), side.y, cg_u(MG_INKG), cg_c(b, 0.12f), side.y);
            cg_op(b, OP_(MAD), side.z, cg_u(MG_INKB), cg_c(b, 0.12f), side.z);
            cg_op(b, OP_(MIX), col.x, col.x, side.x, cv);
            cg_op(b, OP_(MIX), col.y, col.y, side.y, cv);
            cg_op(b, OP_(MIX), col.z, col.z, side.z, cv);
            v3free(b, side);
            cg_f(b, vx); cg_f(b, vy); cg_f(b, vv); cg_f(b, tt); cg_f(b, ex); cg_f(b, ey); cg_f(b, ds); cg_f(b, cv);
            b1u_pb_place(b, skipd);
        }
        int d = box_sdf(b, dx, dy, i);
        int cov = cg2(b, OP_(MUL), d, aak);
        cg_op(b, OP_(SUB), cov, cg_c(b, 0.5f), cov, 0);
        cg_op(b, OP_(SAT), cov, cov, 0, 0);
        cgi2(b, OP_(MUL), cov, A);
        V3 fc = {cg1(b, OP_(MOV), sc.x), cg1(b, OP_(MOV), sc.y), cg1(b, OP_(MOV), sc.z)};
        /* pattern fill (stripes / checker / grid / dots / stairs) */
        {
            int skipp = b1u_pb_label(b);
            int P = cg_u(slot_u(i, MS_PATTERN));
            int hasp = cg2(b, OP_(GT), P, cg_c(b, 0.5f));
            b1u_pb_jmp(b, OP_(JNONE), hasp, skipp);
            cg_f(b, hasp);
            int u = cg3(b, OP_(MAD), 60, cg_u(slot_u(i, MS_PSCALE)), cg_u(slot_u(i, MS_PHASE)));
            int v = cg2(b, OP_(MUL), 61, cg_u(slot_u(i, MS_PSCALE)));
            int fu = cg1(b, OP_(FRACT), u), fv = cg1(b, OP_(FRACT), v);
            int p1 = cg2(b, OP_(STEP), cg_c(b, 0.5f), fu);
            int p2 = cg1(b, OP_(FLOOR), u);
            int t2 = cg1(b, OP_(FLOOR), v);
            cgi2(b, OP_(ADD), p2, t2);
            cg_op(b, OP_(MOD), p2, p2, cg_c(b, 2.0f), 0);
            int p3 = cg2(b, OP_(STEP), cg_c(b, 0.86f), fu);
            int t3 = cg2(b, OP_(STEP), cg_c(b, 0.86f), fv);
            cgi2(b, OP_(MAX), p3, t3);
            int cu = cg2(b, OP_(SUB), fu, cg_c(b, 0.5f)), cvv = cg2(b, OP_(SUB), fv, cg_c(b, 0.5f));
            int p4 = cg2(b, OP_(LEN2), cu, cvv);
            cg_op(b, OP_(STEP), p4, p4, cg_c(b, 0.3f), 0);
            int p5 = cg2(b, OP_(STEP), fv, fu);
            int pv = cg1(b, OP_(MOV), p1);
            cg_op(b, OP_(SEL), pv, cg2(b, OP_(EQ), P, cg_c(b, 2.0f)), p2, pv);
            cg_op(b, OP_(SEL), pv, cg2(b, OP_(EQ), P, cg_c(b, 3.0f)), p3, pv);
            cg_op(b, OP_(SEL), pv, cg2(b, OP_(EQ), P, cg_c(b, 4.0f)), p4, pv);
            cg_op(b, OP_(SEL), pv, cg2(b, OP_(EQ), P, cg_c(b, 5.0f)), p5, pv);
            cg_op(b, OP_(MIX), fc.x, fc.x, cg_u(MG_BGR), pv);
            cg_op(b, OP_(MIX), fc.y, fc.y, cg_u(MG_BGG), pv);
            cg_op(b, OP_(MIX), fc.z, fc.z, cg_u(MG_BGB), pv);
            b1u_pb_place(b, skipp);
            /* the EQ temporaries above are leaked on purpose? no: release everything */
            cg_f(b, u); cg_f(b, v); cg_f(b, fu); cg_f(b, fv); cg_f(b, p1); cg_f(b, p2); cg_f(b, t2); cg_f(b, p3);
            cg_f(b, t3); cg_f(b, cu); cg_f(b, cvv); cg_f(b, p4); cg_f(b, p5); cg_f(b, pv);
        }
        /* back face after a flip: darker */
        int back = cg2(b, OP_(LT), cg_u(slot_u(i, MS_FLIP)), cg_c(b, 0.0f));
        int k = cg3(b, OP_(SEL), back, cg_c(b, 0.62f), cg_c(b, 1.0f));
        cgi2(b, OP_(MUL), fc.x, k); cgi2(b, OP_(MUL), fc.y, k); cgi2(b, OP_(MUL), fc.z, k);
        cg_f(b, back); cg_f(b, k);
        cg_op(b, OP_(MIX), col.x, col.x, fc.x, cov);
        cg_op(b, OP_(MIX), col.y, col.y, fc.y, cov);
        cg_op(b, OP_(MIX), col.z, col.z, fc.z, cov);
        v3free(b, fc);
        cg_f(b, d); cg_f(b, cov);
        b1u_pb_place(b, skip);
        cg_f(b, dx); cg_f(b, dy);
        if (b->error) break;
        /* reclaim any register leaked by inline EQ temporaries in the pattern block */
        b->regs_used &= (1ULL << sx) | (1ULL << sy) | (1ULL << col.x) | (1ULL << col.y) | (1ULL << col.z) |
                        (1ULL << aak) | (1ULL << 60) | (1ULL << 61);
    }
    /* paper / print texture + very light film grain + vignette */
    float gr = s->motion.grain;
    if (gr > 0) {
        int px = cg2(b, OP_(MUL), sx, cg_c(b, 140.0f)), py = cg2(b, OP_(MUL), sy, cg_c(b, 140.0f));
        int paper = cg3(b, OP_(FBM2), px, py, cg_c(b, 3.0f));
        int fx = cg1(b, OP_(ATTR), B1U_ATTR_X), fy = cg1(b, OP_(ATTR), B1U_ATTR_Y);
        int fg = cg3(b, OP_(HASH3), fx, fy, cg_u(B1U_U_FRAME));
        cg_op(b, OP_(MAD), fg, fg, cg_c(b, 0.5f), cg_c(b, -0.25f));
        cg_op(b, OP_(MAD), paper, paper, cg_c(b, gr), cg2(b, OP_(MUL), fg, cg_c(b, gr * 0.6f)));
        cgi2(b, OP_(ADD), col.x, paper);
        cgi2(b, OP_(ADD), col.y, paper);
        cgi2(b, OP_(ADD), col.z, paper);
    }
    int r2 = cg2(b, OP_(MUL), sx, sx);
    cg_op(b, OP_(MAD), r2, sy, sy, r2);
    int vg = cg3(b, OP_(MAD), r2, cg_c(b, -0.035f), cg_c(b, 1.0f));
    cgi2(b, OP_(MUL), col.x, vg);
    cgi2(b, OP_(MUL), col.y, vg);
    cgi2(b, OP_(MUL), col.z, vg);
    cg_op(b, OP_(STP), 0, col.x, 0, 0);
    cg_op(b, OP_(STP), 1, col.y, 0, 0);
    cg_op(b, OP_(STP), 2, col.z, 0, 0);
    cg_op(b, OP_(HALT), 0, 0, 0, 0);
    int rc = b1u_pb_finish(b);
    if (rc) snprintf(err, errn, "compile_motion: %s", b->errmsg);
    b1u_pb_free(b);
    b1u_program_meta(out, "compiler", "b1u-motion/1");
    b1u_program_meta(out, "prompt", s->prompt);
    return rc;
}

/* ------------------------------------------------------------------ director */

typedef struct {
    float p[B1U_MOTION_STRIDE];
    float vx, vy, vrot, pulse, wave, orbit_r, orbit_w, orbit_a;
    int ease;     /* 0 expo-out, 1 cubic in-out, 2 back-out, 3 hard cut */
    float delay;  /* stagger in seconds */
} slot_t;

typedef struct {
    slot_t s[NS];
    int layout;
    float gscale, gx, gy;   /* single-axis camera assist */
    float bg[3];
} state_t;

enum { LY_CIRCLES = 0, LY_BARS, LY_GRID, LY_STAIRS, LY_RINGS, LY_CHECKER, LY_LINES, LY_SPLIT, LY_ORBIT, LY_COUNT };

static float frand(b1u_rng *r, float a, float b) { return b1u_rng_range(r, a, b); }

static void palette_pick(const b1u_scene *sc, b1u_rng *r, float energy, float *rgb, int force_accent) {
    const b1u_motion_params *M = &sc->motion;
    int na = M->naccent > 0 ? M->naccent : 1;
    /* colour-information curve: low energy -> ink mostly, peak -> accents */
    float pa = force_accent ? 1.0f : 0.2f + 0.7f * energy;
    if (b1u_rng_unit(r) < pa) {
        int lim = energy < 0.45f ? 1 : (energy < 0.8f ? (na < 2 ? na : 2) : na);
        int k = b1u_rng_int(r, 0, lim - 1);
        memcpy(rgb, M->accent[k], sizeof(float) * 3);
    } else {
        memcpy(rgb, M->ink, sizeof(float) * 3);
    }
}

static void hide(slot_t *t, float x, float y) {
    t->p[MS_X] = x;
    t->p[MS_Y] = y;
    t->p[MS_W] = 0.0f;
    t->p[MS_H] = 0.0f;
    t->p[MS_A] = 0.0f;
    t->p[MS_STROKE] = 0;
    t->p[MS_DEPTH] = 0;
}

static void base_slot(slot_t *t) {
    memset(t, 0, sizeof *t);
    t->p[MS_FLIP] = 1.0f;
    t->p[MS_PSCALE] = 8.0f;
    t->p[MS_A] = 1.0f;
}

static int pick_next_layout(b1u_rng *r, int prev, int family_mask) {
    /* continuity graph: which layouts can grow out of which */
    static const int next[LY_COUNT][4] = {
        {LY_RINGS, LY_ORBIT, LY_BARS, LY_SPLIT},     /* circles */
        {LY_STAIRS, LY_GRID, LY_LINES, LY_SPLIT},    /* bars */
        {LY_CHECKER, LY_BARS, LY_CIRCLES, LY_STAIRS},/* grid */
        {LY_BARS, LY_GRID, LY_LINES, LY_CHECKER},    /* stairs */
        {LY_CIRCLES, LY_ORBIT, LY_LINES, LY_GRID},   /* rings */
        {LY_GRID, LY_SPLIT, LY_CIRCLES, LY_BARS},    /* checker */
        {LY_BARS, LY_STAIRS, LY_RINGS, LY_ORBIT},    /* lines */
        {LY_CIRCLES, LY_BARS, LY_CHECKER, LY_GRID},  /* split */
        {LY_CIRCLES, LY_RINGS, LY_GRID, LY_LINES},   /* orbit */
    };
    static const int fam_of[LY_COUNT] = {1, 2, 4, 8, 16, 32, 64, 2, 1};
    for (int tries = 0; tries < 12; tries++) {
        int c = next[prev][b1u_rng_int(r, 0, 3)];
        if (!family_mask || (fam_of[c] & family_mask) || tries > 8) return c;
    }
    return next[prev][0];
}

static void build_state(const b1u_scene *sc, int phrase, const state_t *prev, state_t *st, float energy, float A) {
    b1u_rng r;
    b1u_rng_seed(&r, sc->seed ^ ((uint64_t)phrase * 0x9E3779B97F4A7C15ULL) ^ 0x3D17ULL);
    const b1u_motion_params *M = &sc->motion;
    int layout = phrase == 0 ? (int)(b1u_rng_next(&r) % LY_COUNT) : pick_next_layout(&r, prev->layout, M->family_mask);
    if (phrase == 0 && M->family_mask) {
        static const int first_of[7] = {LY_CIRCLES, LY_BARS, LY_GRID, LY_STAIRS, LY_RINGS, LY_CHECKER, LY_LINES};
        for (int k = 0; k < 7; k++)
            if (M->family_mask & (1 << k)) { layout = first_of[k]; break; }
    }
    st->layout = layout;
    memcpy(st->bg, M->bg, sizeof st->bg);
    /* camera assist: mostly still; occasional single-axis push or slide */
    st->gscale = prev && phrase > 0 ? prev->gscale : 1.0f;
    st->gx = 0;
    st->gy = 0;
    int cam = b1u_rng_int(&r, 0, 5);
    if (cam == 0) st->gscale = frand(&r, 1.05f, 1.35f);
    else if (cam == 1) st->gscale = frand(&r, 0.8f, 0.95f);
    else st->gscale = 1.0f;
    float dens = M->density * (0.75f + 0.5f * energy);
    int budget = 2 + (int)(dens * (NS - 4));
    if (budget > NS - 1) budget = NS - 1;
    float depth = M->depth25 * frand(&r, 0.04f, 0.1f);
    for (int i = 0; i < NS; i++) {
        base_slot(&st->s[i]);
        /* hidden slots park at their previous position so they re-emerge from it */
        float px = prev ? prev->s[i].p[MS_X] : 0, py = prev ? prev->s[i].p[MS_Y] : 0;
        hide(&st->s[i], px, py);
        st->s[i].ease = b1u_rng_int(&r, 0, 2);
    }
    float stag = 0.012f + 0.03f * (1.0f - M->energy);
    float ox = frand(&r, -0.5f, 0.5f) * A, oy = frand(&r, -0.35f, 0.35f);
    int ts = 1; /* slot 0 reserved for wipes */
    switch (layout) {
    case LY_CIRCLES: {
        int n = 1 + (int)(dens * 4.5f);
        if (n > budget) n = budget;
        float big = frand(&r, 0.35f, 0.7f);
        for (int k = 0; k < n && ts < NS; k++, ts++) {
            slot_t *t = &st->s[ts];
            float rr = k == 0 ? big : big * frand(&r, 0.12f, 0.4f);
            t->p[MS_X] = k == 0 ? ox : ox + frand(&r, -1.2f, 1.2f);
            t->p[MS_Y] = k == 0 ? oy : oy + frand(&r, -0.7f, 0.7f);
            t->p[MS_W] = t->p[MS_H] = rr;
            t->p[MS_ROUND] = 1.0f;
            t->p[MS_A] = 1.0f;
            palette_pick(sc, &r, energy, &t->p[MS_R], k == 0);
            t->p[MS_DEPTH] = k == 0 ? depth * 1.5f : 0;
            t->pulse = k == 0 ? 0.06f : 0.12f;
            t->vx = frand(&r, -0.03f, 0.03f);
            t->delay = stag * k;
            if (k == 1 && b1u_rng_unit(&r) < 0.5) { t->p[MS_PATTERN] = 4; t->p[MS_PSCALE] = 9.0f; }
        }
        break;
    }
    case LY_BARS: {
        int n = 3 + (int)(dens * 9);
        if (n > budget) n = budget;
        int vertical = b1u_rng_unit(&r) < 0.4;
        float span = vertical ? 2.0f * A * 0.8f : 1.6f;
        for (int k = 0; k < n && ts < NS; k++, ts++) {
            slot_t *t = &st->s[ts];
            float u = n > 1 ? (float)k / (float)(n - 1) - 0.5f : 0.0f;
            float thick = span / (float)n * frand(&r, 0.18f, 0.42f);
            float len = frand(&r, 0.25f, 1.2f) * (vertical ? 0.9f : A * 0.8f);
            if (vertical) { t->p[MS_X] = u * span; t->p[MS_Y] = frand(&r, -0.2f, 0.2f); t->p[MS_W] = thick; t->p[MS_H] = len; }
            else { t->p[MS_Y] = u * span; t->p[MS_X] = ox * 0.3f + frand(&r, -0.4f, 0.4f); t->p[MS_W] = len; t->p[MS_H] = thick; }
            t->p[MS_ROUND] = b1u_rng_unit(&r) < 0.3 ? 1.0f : 0.0f;
            palette_pick(sc, &r, energy, &t->p[MS_R], 0);
            t->p[MS_DEPTH] = depth * 0.6f;
            if (vertical) t->vy = frand(&r, -0.15f, 0.15f); else t->vx = frand(&r, -0.25f, 0.25f);
            t->delay = stag * k;
            t->ease = k % 3 == 2 ? 3 : t->ease;
        }
        break;
    }
    case LY_GRID: {
        int cols = 4 + (int)(dens * 6), rows = 3 + (int)(dens * 3);
        while (cols * rows > budget && cols > 2) cols--;
        while (cols * rows > budget && rows > 2) rows--;
        float cell = fminf(1.5f * A / (float)cols, 1.5f / (float)rows);
        int odd = b1u_rng_int(&r, 0, cols * rows - 1);
        float rnd = b1u_rng_unit(&r) < 0.5 ? 1.0f : 0.15f;
        for (int k = 0; k < cols * rows && ts < NS; k++, ts++) {
            slot_t *t = &st->s[ts];
            int cx = k % cols, cy = k / cols;
            t->p[MS_X] = ((float)cx - (cols - 1) * 0.5f) * cell;
            t->p[MS_Y] = ((float)cy - (rows - 1) * 0.5f) * cell;
            t->p[MS_W] = t->p[MS_H] = cell * 0.32f;
            t->p[MS_ROUND] = rnd;
            if (k == odd) { palette_pick(sc, &r, 1.0f, &t->p[MS_R], 1); t->p[MS_W] *= 1.25f; t->p[MS_H] *= 1.25f; t->pulse = 0.25f; }
            else memcpy(&t->p[MS_R], M->ink, sizeof(float) * 3);
            t->wave = 0.06f;
            t->delay = stag * 0.5f * (float)(cx + cy);
            t->ease = 0;
        }
        break;
    }
    case LY_STAIRS: {
        int n = 4 + (int)(dens * 6);
        if (n > budget) n = budget;
        float w = 1.6f * A / (float)(n + 1);
        float rise = 1.4f / (float)(n + 1);
        for (int k = 0; k < n && ts < NS; k++, ts++) {
            slot_t *t = &st->s[ts];
            float hh = rise * (float)(k + 1) * 0.5f;
            t->p[MS_X] = ((float)k - (n - 1) * 0.5f) * w;
            t->p[MS_Y] = -0.75f + hh;
            t->p[MS_W] = w * 0.5f;
            t->p[MS_H] = hh;
            palette_pick(sc, &r, energy, &t->p[MS_R], k == n - 1);
            t->p[MS_DEPTH] = depth * 1.4f;
            t->delay = stag * k;
            t->ease = 2;
        }
        break;
    }
    case LY_RINGS: {
        int n = 2 + (int)(dens * 6);
        if (n > budget) n = budget;
        float base = frand(&r, 0.12f, 0.2f);
        for (int k = 0; k < n && ts < NS; k++, ts++) {
            slot_t *t = &st->s[ts];
            t->p[MS_X] = ox * 0.6f;
            t->p[MS_Y] = oy * 0.6f;
            t->p[MS_W] = t->p[MS_H] = base * (float)(k + 1);
            t->p[MS_ROUND] = 1.0f;
            t->p[MS_STROKE] = 0.006f + 0.01f * (k % 2);
            palette_pick(sc, &r, energy, &t->p[MS_R], k == 0);
            t->pulse = 0.04f;
            t->delay = stag * k;
            t->ease = 0;
        }
        break;
    }
    case LY_CHECKER: {
        int n = 1 + (b1u_rng_unit(&r) < 0.6);
        for (int k = 0; k < n && ts < NS; k++, ts++) {
            slot_t *t = &st->s[ts];
            t->p[MS_X] = k == 0 ? ox * 0.4f : -ox * 0.6f;
            t->p[MS_Y] = k == 0 ? 0 : oy;
            t->p[MS_W] = k == 0 ? A * frand(&r, 0.4f, 0.75f) : 0.3f;
            t->p[MS_H] = k == 0 ? frand(&r, 0.3f, 0.6f) : 0.3f;
            t->p[MS_ROT] = k == 0 ? 0 : 0.785f;
            memcpy(&t->p[MS_R], M->ink, sizeof(float) * 3);
            t->p[MS_PATTERN] = k == 0 ? 2 : 1;
            t->p[MS_PSCALE] = k == 0 ? frand(&r, 5.0f, 10.0f) : 14.0f;
            t->p[MS_DEPTH] = depth;
            t->delay = stag * k;
        }
        /* a single accent anomaly */
        if (ts < NS) {
            slot_t *t = &st->s[ts++];
            t->p[MS_X] = ox * 0.4f + frand(&r, -0.3f, 0.3f);
            t->p[MS_Y] = frand(&r, -0.2f, 0.2f);
            t->p[MS_W] = t->p[MS_H] = 0.09f;
            t->p[MS_ROUND] = 1.0f;
            palette_pick(sc, &r, 1.0f, &t->p[MS_R], 1);
            t->pulse = 0.3f;
            t->delay = stag * 3;
        }
        break;
    }
    case LY_LINES: {
        int n = 5 + (int)(dens * 14);
        if (n > budget) n = budget;
        float ang = b1u_rng_unit(&r) < 0.5 ? 0.0f : frand(&r, -0.6f, 0.6f);
        for (int k = 0; k < n && ts < NS; k++, ts++) {
            slot_t *t = &st->s[ts];
            float u = (float)k / (float)(n > 1 ? n - 1 : 1) - 0.5f;
            t->p[MS_X] = -sinf(ang) * u * 1.8f + frand(&r, -0.3f, 0.3f);
            t->p[MS_Y] = cosf(ang) * u * 1.8f;
            t->p[MS_W] = frand(&r, 0.3f, 1.3f) * A * 0.6f;
            t->p[MS_H] = 0.004f + 0.006f * (k % 3 == 0);
            t->p[MS_ROT] = ang;
            memcpy(&t->p[MS_R], M->ink, sizeof(float) * 3);
            if (k % 5 == 2) palette_pick(sc, &r, energy, &t->p[MS_R], 1);
            t->vx = frand(&r, -0.6f, 0.6f) * cosf(ang);
            t->delay = stag * 0.4f * k;
            t->ease = 0;
        }
        break;
    }
    case LY_SPLIT: {
        /* one big shape sliced into strips that slide apart */
        int n = 3 + (int)(dens * 5);
        if (n > budget) n = budget;
        float R = frand(&r, 0.45f, 0.7f);
        float rgb[3];
        palette_pick(sc, &r, energy, rgb, 1);
        for (int k = 0; k < n && ts < NS; k++, ts++) {
            slot_t *t = &st->s[ts];
            float u = ((float)k + 0.5f) / (float)n * 2.0f - 1.0f;
            float hw = R * sqrtf(fmaxf(0.0f, 1.0f - u * u));
            t->p[MS_X] = ox * 0.5f + (k % 2 ? 1.0f : -1.0f) * frand(&r, 0.02f, 0.25f);
            t->p[MS_Y] = u * R;
            t->p[MS_W] = fmaxf(hw, 0.02f);
            t->p[MS_H] = R / (float)n * 0.92f;
            memcpy(&t->p[MS_R], rgb, sizeof rgb);
            t->vx = (k % 2 ? 1.0f : -1.0f) * 0.08f;
            t->delay = stag * k;
            t->ease = 2;
        }
        break;
    }
    case LY_ORBIT:
    default: {
        int n = 5 + (int)(dens * 12);
        if (n > budget) n = budget;
        float R = frand(&r, 0.35f, 0.75f);
        for (int k = 0; k < n && ts < NS; k++, ts++) {
            slot_t *t = &st->s[ts];
            t->orbit_r = R * (k % 3 == 0 ? 1.0f : 0.62f);
            t->orbit_w = (k % 3 == 0 ? 0.35f : -0.5f) * (0.5f + M->energy);
            t->orbit_a = (float)k / (float)n * 6.2832f;
            t->p[MS_X] = ox * 0.5f + cosf(t->orbit_a) * t->orbit_r;
            t->p[MS_Y] = sinf(t->orbit_a) * t->orbit_r;
            t->p[MS_W] = t->p[MS_H] = k % 3 == 0 ? 0.045f : 0.025f;
            t->p[MS_ROUND] = 1.0f;
            palette_pick(sc, &r, energy, &t->p[MS_R], 0);
            t->delay = stag * 0.5f * k;
        }
        /* the track itself */
        if (ts < NS) {
            slot_t *t = &st->s[ts++];
            t->p[MS_X] = ox * 0.5f;
            t->p[MS_Y] = 0;
            t->p[MS_W] = t->p[MS_H] = R;
            t->p[MS_ROUND] = 1.0f;
            t->p[MS_STROKE] = 0.003f;
            memcpy(&t->p[MS_R], M->ink, sizeof(float) * 3);
        }
        break;
    }
    }
    /* every slot a layout used is visible */
    for (int i = 1; i < ts; i++) st->s[i].p[MS_A] = 1.0f;
    /* rare flips: a 2D panel reveals thickness by turning */
    for (int i = 1; i < ts; i++)
        if (b1u_rng_unit(&r) < 0.08f + 0.1f * energy) st->s[i].p[MS_FLIP] = -1.0f;
    /* full-screen wipe panel in slot 0 on section-level breaks */
    slot_t *w = &st->s[0];
    base_slot(w);
    hide(w, -3.0f * A, 0);
    if (phrase > 0 && b1u_rng_unit(&r) < 0.18f) {
        w->p[MS_X] = 3.0f * A;
        w->p[MS_Y] = 0;
        w->p[MS_W] = A * 1.2f;
        w->p[MS_H] = 1.2f;
        w->p[MS_A] = 1.0f;
        memcpy(&w->p[MS_R], M->ink, sizeof(float) * 3);
        w->ease = 1;
        w->delay = 0;
    }
}

static float ease_apply(int e, float x) {
    if (x <= 0) return 0;
    if (x >= 1) return 1;
    switch (e) {
    case 0: return 1.0f - powf(2.0f, -10.0f * x);
    case 1: return x < 0.5f ? 4 * x * x * x : 1 - powf(-2 * x + 2, 3) / 2;
    case 2: {
        const float c1 = 1.70158f, c3 = c1 + 1;
        float y = x - 1;
        return 1 + c3 * y * y * y + c1 * y * y;
    }
    default: return x < 0.5f ? 0.0f : 1.0f;
    }
}

void b1u_animate_motion(const b1u_scene *sc, b1u_fabric *f, float t, int frame) {
    float *U = f->uniforms;
    float A = (float)f->w / (float)f->h;
    b1u_music_state ms;
    b1u_music_state_at(sc, t, &ms);
    U[B1U_U_TIME] = t;
    U[B1U_U_FRAME] = (float)frame;
    U[B1U_U_BEAT] = ms.beat;
    U[B1U_U_BAR] = ms.bar;
    U[B1U_U_KICK] = ms.kick;
    U[B1U_U_SNARE] = ms.snare;
    U[B1U_U_HAT] = ms.hat;
    U[B1U_U_ENERGY] = ms.energy;
    U[B1U_U_SECTION] = (float)ms.section;
    float bar_len = 240.0f / (ms.bpm > 0 ? ms.bpm : 120.0f);
    float beat_len = bar_len / 4.0f;
    float phrase_len = bar_len * (sc->motion.energy > 0.85f ? 0.5f : 1.0f);
    if (phrase_len < 0.9f) phrase_len *= 2.0f;
    int k = (int)floorf(t / phrase_len);
    if (k < 0) k = 0;
    float local = t - (float)k * phrase_len;
    /* build states sequentially for continuity */
    state_t *prev = malloc(sizeof(state_t)), *cur = malloc(sizeof(state_t));
    for (int p = 0; p <= k; p++) {
        b1u_music_state m2;
        b1u_music_state_at(sc, (float)p * phrase_len + 0.01f, &m2);
        state_t *tmp = prev;
        prev = cur;
        cur = tmp;
        build_state(sc, p, p ? prev : NULL, cur, m2.energy, A);
        if (p == 0) memcpy(prev, cur, sizeof(state_t));
    }
    float trans = phrase_len * 0.42f;
    float gs = 1.0f, gx = 0, gy = 0;
    {
        float u = ease_apply(1, local / (phrase_len * 0.9f));
        gs = prev->gscale + (cur->gscale - prev->gscale) * u;
    }
    U[MG_BGR] = cur->bg[0];
    U[MG_BGG] = cur->bg[1];
    U[MG_BGB] = cur->bg[2];
    U[MG_INKR] = sc->motion.ink[0];
    U[MG_INKG] = sc->motion.ink[1];
    U[MG_INKB] = sc->motion.ink[2];
    float la = 2.35f + 0.25f * sinf(t * 0.1f);
    U[MG_LIGHTX] = cosf(la);
    U[MG_LIGHTY] = -fabsf(sinf(la));
    for (int i = 0; i < NS; i++) {
        const slot_t *a = &prev->s[i], *b = &cur->s[i];
        float x = (local - b->delay) / trans;
        /* anticipation: brief move against the direction before release */
        float e = ease_apply(b->ease, x);
        if (b->ease != 3 && x > 0 && x < 0.18f) e = -0.06f * sinf(x / 0.18f * B1U_PI);
        float out[B1U_MOTION_STRIDE];
        for (int q = 0; q < B1U_MOTION_STRIDE; q++) out[q] = a->p[q] + (b->p[q] - a->p[q]) * e;
        if (b->ease == 3) for (int q = 0; q < B1U_MOTION_STRIDE; q++) out[q] = x >= 0.5f ? b->p[q] : a->p[q];
        /* colour and pattern switch discretely at the midpoint (no muddy blends) */
        if (x < 0.5f) {
            out[MS_PATTERN] = a->p[MS_PATTERN];
            out[MS_R] = a->p[MS_R]; out[MS_G] = a->p[MS_G]; out[MS_B] = a->p[MS_B];
        } else {
            out[MS_PATTERN] = b->p[MS_PATTERN];
            out[MS_R] = b->p[MS_R]; out[MS_G] = b->p[MS_G]; out[MS_B] = b->p[MS_B];
        }
        /* flip: animate through edge-on (cos) rather than lerping sign */
        if (a->p[MS_FLIP] != b->p[MS_FLIP]) {
            float th = ease_apply(1, x) * B1U_PI;
            out[MS_FLIP] = a->p[MS_FLIP] > 0 ? cosf(th) : -cosf(th);
        }
        /* beat-level micro operations between phrase morphs: nudge, snap-rotate, pop, flip,
         * colour swap. Each is a step event with expo-out easing (crisp stops, no blur). */
        if (b->p[MS_A] > 0.0f && i > 0) {
            int nb = (int)(phrase_len / beat_len + 0.5f);
            for (int j = 1; j < nb; j++) {
                float tj = (float)j * beat_len;
                if (local < tj) break;
                uint32_t hsh = b1u_hash_u32((uint32_t)(sc->seed ^ (uint64_t)(k * 131 + j * 17 + i * 7919)));
                float pr = (float)(hsh & 0xFFFF) / 65535.0f;
                if (pr > 0.18f + 0.4f * ms.energy * sc->motion.energy) continue;
                float u = ease_apply(0, (local - tj) / (beat_len * 0.55f));
                int op = (int)((hsh >> 16) % 5);
                float dir = (hsh >> 21) & 1 ? 1.0f : -1.0f;
                switch (op) {
                case 0: out[MS_X] += dir * u * (0.06f + 0.5f * b->p[MS_W]); break;
                case 1: out[MS_Y] += dir * u * (0.06f + 0.5f * b->p[MS_H]); break;
                case 2: out[MS_ROT] += dir * u * (b->p[MS_ROUND] > 0.9f ? 0.0f : 1.5708f); break;
                case 3: {
                    float pop = 1.0f + 0.35f * sinf(B1U_PI * b1u_saturate((local - tj) / (beat_len * 0.5f)));
                    out[MS_W] *= pop;
                    out[MS_H] *= pop;
                    break;
                }
                default:
                    if (u > 0.5f) {
                        int na = sc->motion.naccent > 0 ? sc->motion.naccent : 1;
                        const float *ac = sc->motion.accent[(hsh >> 8) % (uint32_t)na];
                        out[MS_R] = ac[0]; out[MS_G] = ac[1]; out[MS_B] = ac[2];
                    }
                    break;
                }
            }
        }
        /* within-phrase life: drift, orbit, wave, beat pulse */
        float lt = local;
        out[MS_X] += b->vx * lt * 0.25f;
        out[MS_Y] += b->vy * lt * 0.25f;
        if (b->orbit_r > 0) {
            float ang = b->orbit_a + b->orbit_w * t;
            float cx = b->p[MS_X] - cosf(b->orbit_a) * b->orbit_r;
            float cy = b->p[MS_Y] - sinf(b->orbit_a) * b->orbit_r;
            float ox = cx + cosf(ang) * b->orbit_r, oy = cy + sinf(ang) * b->orbit_r;
            float m = b1u_saturate(x);
            out[MS_X] = out[MS_X] * (1 - m) + ox * m;
            out[MS_Y] = out[MS_Y] * (1 - m) + oy * m;
        }
        if (b->wave > 0) out[MS_Y] += b->wave * sinf(b->p[MS_X] * 3.0f - t * 3.0f) * b1u_saturate(x);
        float pulse = 1.0f + b->pulse * ms.kick;
        out[MS_W] *= pulse;
        out[MS_H] *= pulse;
        out[MS_ROT] += b->vrot * t + (b->pulse > 0.1f ? 0.04f * ms.hat : 0.0f);
        out[MS_PHASE] = b->p[MS_PATTERN] > 0 ? t * 0.4f : 0;
        /* camera assist */
        out[MS_X] = (out[MS_X] - gx) * gs;
        out[MS_Y] = (out[MS_Y] - gy) * gs;
        out[MS_W] *= gs;
        out[MS_H] *= gs;
        out[MS_DEPTH] *= gs;
        if (out[MS_W] < 0) out[MS_W] = 0;
        if (out[MS_H] < 0) out[MS_H] = 0;
        if (out[MS_A] < 0) out[MS_A] = 0;
        for (int q = 0; q < B1U_MOTION_STRIDE; q++) U[slot_u(i, q)] = out[q];
    }
    free(prev);
    free(cur);
}
