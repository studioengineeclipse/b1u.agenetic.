/*
 * B1U SYNTH — corpus learning and PatchMatch pixel synthesis on the Atom Fabric.
 * See include/b1u/synth.h for the model.
 *
 * Fabric layout (W x Hp*(K+1) atoms, Hp = H rounded up to the tile height):
 *
 *   rows [0, Hp)                 output region: planes 3-5 the guide's structure features,
 *                                6-8 / 9-11 the nearest-neighbour field (ping-pong), 12 the
 *                                match error, 13-15 the guide's colour, then the generated pixels
 *   rows [(k+1)Hp, (k+1)Hp + H)  corpus frame k: planes 0-2 its pixels, 3-5 its features
 *
 * Every pass starts with a tile-uniform branch that retires corpus tiles at once, so the
 * corpus costs memory, not time. A field entry (k, x, y) addresses corpus atom
 * ((k+1)Hp + y)W + x, read with GATHER.
 */
#include "b1u/synth.h"
#include "b1u/codec.h"
#include "b1u/fabric.h"
#include "../render/cg.h"
#include "../sem/lexicon.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define C(v) cg_c(b, (float)(v))
#define FREE(...) do { int _r[] = {__VA_ARGS__}; for (size_t _i = 0; _i < sizeof _r / sizeof _r[0]; _i++) cg_f(b, _r[_i]); } while (0)

/* PL_ENE exists only when the texture-energy term is on (it is the last plane) */
enum { PL_COL = 0, PL_FEA = 3, PL_NA = 6, PL_NB = 9, PL_ERR = 12, PL_OUT = 13, PL_SUBJ = 16, PL_PREF = 17, PL_GW = 18, PL_ENE = 19 };
#define SYN_PLANES(energy) ((energy) > 0 ? 20 : 19)
#define MAXK 16
#define U_SUBJ_SLOT B1U_U_P0 /* first stacked slot holding an aligned subject (1e6: none) */
/* guide term: the layout, compared on low-passed features at 5 sparse taps */
#define NGT 5
static const int GTAPS[NGT][2] = {{0, 0}, {-4, 0}, {4, 0}, {0, -4}, {0, 4}};
/* texture term: the drawing itself, full-resolution colour on a 3x3 grid at stride 2 */
#define NTT 9
static const int TTAPS[NTT][2] = {{-2, -2}, {0, -2}, {2, -2}, {-2, 0}, {0, 0}, {2, 0}, {-2, 2}, {0, 2}, {2, 2}};
#define MARGIN 4

typedef struct { int W, H, Hp, K; } sgeo;

/* ================================================================== atom programs */

static void barrier(b1u_pb *b) {
    b1u_pb_op(b, OP_(BARRIER), 0, 0, 0, 0);
    b->regs_used = 0;
}

/* retire tiles outside the output region; returns the label that ends the pass */
static int region(b1u_pb *b, const sgeo *g) {
    int y = cg1(b, OP_(ATTR), B1U_ATTR_Y);
    int in = cg2(b, OP_(LT), y, C(g->Hp));
    int end = b1u_pb_label(b);
    b1u_pb_jmp(b, OP_(JNONE), in, end);
    FREE(y, in);
    return end;
}

static void atom_xy(b1u_pb *b, int *px, int *py) {
    *px = cg1(b, OP_(ATTR), B1U_ATTR_X);
    cg_op(b, OP_(FLOOR), *px, *px, 0, 0);
    *py = cg1(b, OP_(ATTR), B1U_ATTR_Y);
    cg_op(b, OP_(FLOOR), *py, *py, 0, 0);
}

static void clamp_cand(b1u_pb *b, const sgeo *g, int ck, int cx, int cy) {
    cg_op(b, OP_(CLAMP), ck, ck, C(0), C(g->K - 1));
    cg_op(b, OP_(CLAMP), cx, cx, C(MARGIN), C(g->W - 1 - MARGIN));
    cg_op(b, OP_(CLAMP), cy, cy, C(MARGIN), C(g->H - 1 - MARGIN));
}

/* distance between the output atom's patch and corpus patch (k, cx, cy):
 *   guide term   |guide low-pass - corpus low-pass|^2 at GTAPS (features are pre-weighted)
 *   texture term |current output - corpus pixels|^2 at TTAPS (tp == NULL: not yet) */
typedef struct { int px, py, gs, ge, gw; float ly, lx, subj, anchor, hh; } place_t;
static int patch_dist(b1u_pb *b, const sgeo *g, const int *gp, const int *tp, const place_t *pl, int k, int cx, int cy) {
    const float band = (float)g->Hp * (float)g->W;
    int base = cg3(b, OP_(MAD), cy, C(g->W), cx);
    cg_op(b, OP_(MAD), base, k, C(band), base);
    int acc = cg_r(b), idx = cg_r(b), e = cg_r(b);
    /* placement prior: ground comes from ground, canopy from canopy */
    cg_op(b, OP_(SUB), e, cy, pl->py, 0);
    cg_op(b, OP_(MUL), acc, e, e, 0);
    cg_op(b, OP_(MUL), acc, acc, C(pl->ly), 0);
    cg_op(b, OP_(SUB), e, cx, pl->px, 0);
    cg_op(b, OP_(MUL), e, e, e, 0);
    cg_op(b, OP_(MAD), acc, e, C(pl->lx), acc);
    /* texture energy at the centre: busy foliage and drawn detail match busy, flat stone and
     * sky match flat, whatever the palette (both sides are normalised and pre-weighted) */
    if (pl->ge >= 0) {
        cg_op(b, OP_(ADD), idx, base, C(band), 0);
        cg_op(b, OP_(GATHER), e, PL_ENE, idx, 0);
        cg_op(b, OP_(SUB), e, e, pl->ge, 0);
        cg_op(b, OP_(MAD), acc, e, e, acc);
    }
    /* anchor: in the aligned subject slots the character already stands where the guide's
     * does, so moving away from that costs, in proportion to how much this atom is subject */
    if (pl->anchor > 0) {
        int t = cg2(b, OP_(GE), k, cg_u(U_SUBJ_SLOT));
        cg_op(b, OP_(MUL), t, t, pl->gs, 0);
        int dx = cg2(b, OP_(SUB), cx, pl->px), dy = cg2(b, OP_(SUB), cy, pl->py);
        cg_op(b, OP_(MUL), dx, dx, dx, 0);
        cg_op(b, OP_(MAD), dx, dy, dy, dx);
        cg_op(b, OP_(MUL), dx, dx, C(pl->anchor / (pl->hh * pl->hh)), 0);
        cg_op(b, OP_(MAD), acc, dx, t, acc);
        FREE(t, dx, dy);
    }
    /* subject channel: drawn subjects (ink-lined characters and creatures) are copied where
     * the guide has a drawn subject, painted scenery where the guide has scenery */
    if (pl->subj > 0) {
        cg_op(b, OP_(ADD), idx, base, C(band), 0);
        cg_op(b, OP_(GATHER), e, PL_SUBJ, idx, 0);
        cg_op(b, OP_(SUB), e, e, pl->gs, 0);
        cg_op(b, OP_(MUL), e, e, e, 0);
        cg_op(b, OP_(MAD), acc, e, C(pl->subj), acc);
    }
    /* guide term, weighted per atom: where the guide cannot be trusted (a hole in the plate,
     * over B1U's own flat geometry) the world is synthesised from the corpus by coherence
     * with its surroundings, as in PatchMatch inpainting */
    int ga = cg_r(b);
    cg_op(b, OP_(MOV), ga, C(0), 0, 0);
    for (int j = 0; j < NGT; j++) {
        cg_op(b, OP_(ADD), idx, base, C(band + (float)(GTAPS[j][1] * g->W + GTAPS[j][0])), 0);
        for (int c = 0; c < 3; c++) {
            cg_op(b, OP_(GATHER), e, PL_FEA + c, idx, 0);
            cg_op(b, OP_(SUB), e, e, gp[j * 3 + c], 0);
            cg_op(b, OP_(MAD), ga, e, e, ga);
        }
    }
    cg_op(b, OP_(MAD), acc, ga, pl->gw, acc);
    cg_f(b, ga);
    if (tp)
        for (int j = 0; j < NTT; j++) {
            cg_op(b, OP_(ADD), idx, base, C(band + (float)(TTAPS[j][1] * g->W + TTAPS[j][0])), 0);
            for (int c = 0; c < 3; c++) {
                cg_op(b, OP_(GATHER), e, PL_COL + c, idx, 0);
                cg_op(b, OP_(SUB), e, e, tp[j * 3 + c], 0);
                cg_op(b, OP_(MAD), acc, e, e, acc);
            }
        }
    FREE(base, idx, e);
    return acc;
}

/* keep the candidate if it is better: written in place so skipped tiles stay consistent */
static void take(b1u_pb *b, int bk, int bx, int by, int bd, int ck, int cx, int cy, int d) {
    int t = cg2(b, OP_(LT), d, bd);
    cg_op(b, OP_(SEL), bk, t, ck, bk);
    cg_op(b, OP_(SEL), bx, t, cx, bx);
    cg_op(b, OP_(SEL), by, t, cy, by);
    cg_op(b, OP_(MIN), bd, bd, d, 0);
    cg_f(b, t);
}

static int hash_at(b1u_pb *b, int px, int py, float salt, int swap) {
    /* z varies with the frame so a carried field keeps exploring */
    int z = cg3(b, OP_(MAD), cg_u(B1U_U_FRAME), C(0.6180339f), C(salt));
    int h = swap ? cg3(b, OP_(HASH3), py, px, z) : cg3(b, OP_(HASH3), px, py, z);
    cg_f(b, z);
    return h;
}

/* random field: a random corpus frame at the atom's own position, jittered */
static void pass_init(b1u_pb *b, const sgeo *g) {
    int end = region(b, g);
    int px, py;
    atom_xy(b, &px, &py);
    int hk = hash_at(b, px, py, 0.137f, 0);
    int ck = cg2(b, OP_(MUL), hk, C(g->K));
    cg_op(b, OP_(FLOOR), ck, ck, 0, 0);
    int hx = hash_at(b, px, py, 0.291f, 1), hy = hash_at(b, px, py, 0.443f, 0);
    float jit = (float)g->W * 0.08f;
    cg_op(b, OP_(SUB), hx, hx, C(0.5f), 0);
    int cx = cg3(b, OP_(MAD), hx, C(2.0f * jit), px);
    cg_op(b, OP_(FLOOR), cx, cx, 0, 0);
    cg_op(b, OP_(SUB), hy, hy, C(0.5f), 0);
    int cy = cg3(b, OP_(MAD), hy, C(2.0f * jit), py);
    cg_op(b, OP_(FLOOR), cy, cy, 0, 0);
    /* atoms on a guide figure start on the corpus subject aligned to that figure, in place */
    int gs = cg1(b, OP_(LDP), PL_SUBJ);
    int pref = cg1(b, OP_(LDP), PL_PREF);
    int on = cg2(b, OP_(GT), gs, C(0.5f));
    int has = cg2(b, OP_(GE), pref, C(0.0f));
    cg_op(b, OP_(MUL), on, on, has, 0);
    cg_op(b, OP_(SEL), ck, on, pref, ck);
    cg_op(b, OP_(SEL), cx, on, px, cx);
    cg_op(b, OP_(SEL), cy, on, py, cy);
    clamp_cand(b, g, ck, cx, cy);
    cg_op(b, OP_(STP), PL_NA + 0, ck, 0, 0);
    cg_op(b, OP_(STP), PL_NA + 1, cx, 0, 0);
    cg_op(b, OP_(STP), PL_NA + 2, cy, 0, 0);
    b1u_pb_place(b, end);
}

/* one PatchMatch pass: jump-flood propagation at distance s, then random search */
static void pass_iter(b1u_pb *b, const sgeo *g, int src, int dst, int s, int pi, float coh, int tex, float place, float rar, float energy, float anchor) {
    int end = region(b, g);
    int px, py;
    atom_xy(b, &px, &py);
    const float hh = 0.5f * (float)g->H;
    int gs = cg_r(b), ge = -1, gwr = cg_r(b);
    cg_op(b, OP_(LDP), gs, PL_SUBJ, 0, 0);
    cg_op(b, OP_(LDP), gwr, PL_GW, 0, 0);
    if (energy > 0) {
        ge = cg_r(b);
        cg_op(b, OP_(LDP), ge, PL_ENE, 0, 0);
    }
    place_t PL = {px, py, gs, ge, gwr, place / (hh * hh), 0.25f * place / (hh * hh), rar, anchor, hh};
    int gp[NGT * 3], tp[NTT * 3];
    for (int j = 0; j < NGT; j++)
        for (int c = 0; c < 3; c++) {
            gp[j * 3 + c] = cg_r(b);
            cg_op(b, OP_(LDN), gp[j * 3 + c], PL_FEA + c, GTAPS[j][0] & 0xFFFF, GTAPS[j][1] & 0xFFFF);
        }
    if (tex)
        for (int j = 0; j < NTT; j++)
            for (int c = 0; c < 3; c++) {
                tp[j * 3 + c] = cg_r(b);
                cg_op(b, OP_(LDN), tp[j * 3 + c], PL_OUT + c, TTAPS[j][0] & 0xFFFF, TTAPS[j][1] & 0xFFFF);
            }
    const int *T = tex ? tp : NULL;
    int bk = cg_r(b), bx = cg_r(b), by = cg_r(b);
    cg_op(b, OP_(LDN), bk, src + 0, 0, 0);
    cg_op(b, OP_(LDN), bx, src + 1, 0, 0);
    cg_op(b, OP_(LDN), by, src + 2, 0, 0);
    clamp_cand(b, g, bk, bx, by);
    int bd = patch_dist(b, g, gp, T, &PL, bk, bx, by);
    int ck = cg_r(b), cx = cg_r(b), cy = cg_r(b);
    /* propagation: a neighbour's match, shifted back by the neighbour's offset. Biased:
     * continuing a neighbour's copy is what keeps whole drawn structures intact */
    static const int dirs[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
    for (int q = 0; q < 4; q++) {
        int dx = dirs[q][0] * s, dy = dirs[q][1] * s;
        cg_op(b, OP_(LDN), ck, src + 0, dx & 0xFFFF, dy & 0xFFFF);
        cg_op(b, OP_(LDN), cx, src + 1, dx & 0xFFFF, dy & 0xFFFF);
        cg_op(b, OP_(LDN), cy, src + 2, dx & 0xFFFF, dy & 0xFFFF);
        if (dx) cg_op(b, OP_(SUB), cx, cx, C(dx), 0);
        if (dy) cg_op(b, OP_(SUB), cy, cy, C(dy), 0);
        clamp_cand(b, g, ck, cx, cy);
        int d = patch_dist(b, g, gp, T, &PL, ck, cx, cy);
        if (coh > 0) cg_op(b, OP_(MUL), d, d, C(1.0f - coh), 0);
        take(b, bk, bx, by, bd, ck, cx, cy, d);
        cg_f(b, d);
    }
    /* random search around the current best, radii shrinking */
    float rad = (float)g->W * 0.25f;
    for (int j = 0; j < 4 && rad >= 1.5f; j++, rad *= 0.25f) {
        int hx = hash_at(b, px, py, 1.17f + (float)pi * 0.071f + (float)j * 0.013f, 0);
        int hy = hash_at(b, px, py, 2.31f + (float)pi * 0.067f + (float)j * 0.017f, 1);
        cg_op(b, OP_(SUB), hx, hx, C(0.5f), 0);
        cg_op(b, OP_(SUB), hy, hy, C(0.5f), 0);
        cg_op(b, OP_(MAD), cx, hx, C(2.0f * rad), bx);
        cg_op(b, OP_(MAD), cy, hy, C(2.0f * rad), by);
        cg_op(b, OP_(FLOOR), cx, cx, 0, 0);
        cg_op(b, OP_(FLOOR), cy, cy, 0, 0);
        cg_op(b, OP_(MOV), ck, bk, 0, 0);
        FREE(hx, hy);
        clamp_cand(b, g, ck, cx, cy);
        int d = patch_dist(b, g, gp, T, &PL, ck, cx, cy);
        take(b, bk, bx, by, bd, ck, cx, cy, d);
        cg_f(b, d);
    }
    /* exploration: another corpus frame, near the atom's own place in the layout */
    {
        int hk = hash_at(b, px, py, 3.71f + (float)pi * 0.053f, 0);
        int hx = hash_at(b, px, py, 4.13f + (float)pi * 0.059f, 1);
        int hy = hash_at(b, px, py, 5.27f + (float)pi * 0.061f, 0);
        cg_op(b, OP_(MUL), ck, hk, C(g->K), 0);
        cg_op(b, OP_(FLOOR), ck, ck, 0, 0);
        cg_op(b, OP_(SUB), hx, hx, C(0.5f), 0);
        cg_op(b, OP_(SUB), hy, hy, C(0.5f), 0);
        cg_op(b, OP_(MAD), cx, hx, C(g->W * 0.5f), px);
        cg_op(b, OP_(MAD), cy, hy, C(g->H * 0.5f), py);
        cg_op(b, OP_(FLOOR), cx, cx, 0, 0);
        cg_op(b, OP_(FLOOR), cy, cy, 0, 0);
        FREE(hk, hx, hy);
        clamp_cand(b, g, ck, cx, cy);
        int d = patch_dist(b, g, gp, T, &PL, ck, cx, cy);
        take(b, bk, bx, by, bd, ck, cx, cy, d);
        cg_f(b, d);
    }
    cg_op(b, OP_(STP), dst + 0, bk, 0, 0);
    cg_op(b, OP_(STP), dst + 1, bx, 0, 0);
    cg_op(b, OP_(STP), dst + 2, by, 0, 0);
    cg_op(b, OP_(STP), PL_ERR, bd, 0, 0);
    b1u_pb_place(b, end);
}

/* every atom collects the corpus pixels that the 3x3 neighbourhood's matches place on it;
 * coherent regions reproduce the corpus exactly, seams average a few candidates */
static void pass_vote(b1u_pb *b, const sgeo *g, int src, float guide_mix, float center) {
    int end = region(b, g);
    const float band = (float)g->Hp * (float)g->W;
    int ar = cg_r(b), ag = cg_r(b), ab = cg_r(b), aw = cg_r(b);
    cg_op(b, OP_(MOV), ar, C(0), 0, 0);
    cg_op(b, OP_(MOV), ag, C(0), 0, 0);
    cg_op(b, OP_(MOV), ab, C(0), 0, 0);
    cg_op(b, OP_(MOV), aw, C(0), 0, 0);
    int nk = cg_r(b), nx = cg_r(b), ny = cg_r(b), e = cg_r(b), w = cg_r(b);
    for (int oy = -1; oy <= 1; oy++)
        for (int ox = -1; ox <= 1; ox++) {
            cg_op(b, OP_(LDN), nk, src + 0, ox & 0xFFFF, oy & 0xFFFF);
            cg_op(b, OP_(LDN), nx, src + 1, ox & 0xFFFF, oy & 0xFFFF);
            cg_op(b, OP_(LDN), ny, src + 2, ox & 0xFFFF, oy & 0xFFFF);
            /* weight: matches that fit well count more; the atom's own match a little more */
            cg_op(b, OP_(LDN), w, PL_ERR, ox & 0xFFFF, oy & 0xFFFF);
            cg_op(b, OP_(MAD), w, w, C(8.0f), C(1.0f));
            cg_op(b, OP_(RCP), w, w, 0, 0);
            if (!ox && !oy) cg_op(b, OP_(MUL), w, w, C(center), 0);
            if (ox) cg_op(b, OP_(SUB), nx, nx, C(ox), 0);
            if (oy) cg_op(b, OP_(SUB), ny, ny, C(oy), 0);
            cg_op(b, OP_(CLAMP), nk, nk, C(0), C(g->K - 1));
            cg_op(b, OP_(CLAMP), nx, nx, C(0), C(g->W - 1));
            cg_op(b, OP_(CLAMP), ny, ny, C(0), C(g->H - 1));
            cg_op(b, OP_(MAD), ny, ny, C(g->W), nx);
            cg_op(b, OP_(MAD), ny, nk, C(band), ny);
            cg_op(b, OP_(ADD), ny, ny, C(band), 0);
            cg_op(b, OP_(GATHER), e, PL_COL + 0, ny, 0);
            cg_op(b, OP_(MAD), ar, e, w, ar);
            cg_op(b, OP_(GATHER), e, PL_COL + 1, ny, 0);
            cg_op(b, OP_(MAD), ag, e, w, ag);
            cg_op(b, OP_(GATHER), e, PL_COL + 2, ny, 0);
            cg_op(b, OP_(MAD), ab, e, w, ab);
            cg_op(b, OP_(ADD), aw, aw, w, 0);
        }
    cg_op(b, OP_(RCP), aw, aw, 0, 0);
    cg_op(b, OP_(MUL), ar, ar, aw, 0);
    cg_op(b, OP_(MUL), ag, ag, aw, 0);
    cg_op(b, OP_(MUL), ab, ab, aw, 0);
    if (guide_mix > 0) {
        /* the output region's colour planes hold the guide's own colour (never gathered) */
        cg_op(b, OP_(LDP), e, PL_COL + 0, 0, 0);
        cg_op(b, OP_(MIX), ar, ar, e, C(guide_mix));
        cg_op(b, OP_(LDP), e, PL_COL + 1, 0, 0);
        cg_op(b, OP_(MIX), ag, ag, e, C(guide_mix));
        cg_op(b, OP_(LDP), e, PL_COL + 2, 0, 0);
        cg_op(b, OP_(MIX), ab, ab, e, C(guide_mix));
    }
    cg_op(b, OP_(STP), PL_OUT + 0, ar, 0, 0);
    cg_op(b, OP_(STP), PL_OUT + 1, ag, 0, 0);
    cg_op(b, OP_(STP), PL_OUT + 2, ab, 0, 0);
    b1u_pb_place(b, end);
}

/* PatchMatch passes from field A back to field A (n even) with a jump-flood schedule */
static void search(b1u_pb *b, const sgeo *g, int n, int s0, int *pi, float coh, int tex, float place, float rar, float energy, float anchor) {
    int s = s0;
    for (int i = 0; i < n; i++) {
        int src = (i & 1) ? PL_NB : PL_NA, dst = (i & 1) ? PL_NA : PL_NB;
        pass_iter(b, g, src, dst, s, (*pi)++, coh, tex, place, rar, energy, anchor);
        barrier(b);
        s = s > 1 ? s / 2 : 1;
    }
}

/* The shot program: random field; guide-only search (the layout); then EM rounds, each a
 * search with the texture term against the last vote and a new vote, so every output patch
 * converges to a real corpus patch. The continue program skips straight to EM rounds from
 * the previous frame's field and pixels. */
static int build_program(const sgeo *g, int init, int rounds, int passes, float coh, float guide_mix, float sharp,
                         float place, float rar, float energy, float anchor, uint64_t seed, b1u_program *p, char *err, size_t errn) {
    b1u_program_init(p);
    p->seed = seed;
    p->nplanes = SYN_PLANES(energy);
    b1u_pb pb;
    b1u_pb_init(&pb, p);
    b1u_pb *b = &pb;
    int maxs = 1;
    while (maxs * 2 < (g->W > g->H ? g->W : g->H) / 4) maxs *= 2;
    int pi = 0;
    if (init) {
        pass_init(b, g);
        barrier(b);
        search(b, g, 8, maxs, &pi, coh, 0, place, rar, energy, anchor);
        pass_vote(b, g, PL_NA, 0.0f, 2.0f);
        barrier(b);
    }
    for (int r = 0; r < rounds; r++) {
        search(b, g, passes, r == 0 && !init ? 8 : 16, &pi, coh, 1, place, rar, energy, anchor);
        pass_vote(b, g, PL_NA, r == rounds - 1 ? guide_mix : 0.0f, r == rounds - 1 ? sharp : 2.0f);
        if (r < rounds - 1) barrier(b);
    }
    b1u_pb_op(b, OP_(HALT), 0, 0, 0, 0);
    int rc = b1u_pb_finish(b);
    if (rc) snprintf(err, errn, "synth program: %s", pb.errmsg);
    b1u_pb_free(b);
    b1u_program_meta(p, "generator", "b1u synth");
    b1u_program_meta(p, "kind", init ? "patchmatch-em-shot" : "patchmatch-em-continue");
    if (!rc) {
        char verr[256];
        if (b1u_verify(p, SYN_PLANES(energy), verr, sizeof verr) != 0) {
            snprintf(err, errn, "synth program failed verification: %s", verr);
            rc = -1;
        }
    }
    return rc;
}

/* ================================================================== host side */

#define CHROMA_DEFAULT 0.6f

static void features(const uint8_t *rgb, int w, int h, float chroma, float *f3) {
    const size_t n = (size_t)w * h;
    for (size_t i = 0; i < n; i++) {
        float r = rgb[i * 3] * (1.0f / 255.0f), gg = rgb[i * 3 + 1] * (1.0f / 255.0f), bb = rgb[i * 3 + 2] * (1.0f / 255.0f);
        f3[i * 3 + 0] = 0.299f * r + 0.587f * gg + 0.114f * bb;
        f3[i * 3 + 1] = chroma * (r - gg);
        f3[i * 3 + 2] = chroma * (0.5f * (r + gg) - bb);
    }
}

/* low-pass: three box passes of radius r per axis (close to a Gaussian of sigma r), so the
 * guide term sees layout, light and colour masses but none of the drawing */
static void lowpass(float *f3, int w, int h, int r) {
    if (r < 1) return;
    int m = w > h ? w : h;
    float *line = b1u_xmalloc(sizeof(float) * 3 * (size_t)m), *outl = b1u_xmalloc(sizeof(float) * 3 * (size_t)m);
    for (int axis = 0; axis < 2; axis++) {
        int len = axis ? h : w, cnt = axis ? w : h;
        size_t step = axis ? (size_t)w * 3 : 3;
        for (int l = 0; l < cnt; l++) {
            float *p = f3 + (axis ? (size_t)l * 3 : (size_t)l * w * 3);
            for (int i = 0; i < len; i++)
                for (int c = 0; c < 3; c++) line[i * 3 + c] = p[i * step + c];
            for (int it = 0; it < 3; it++) {
                for (int c = 0; c < 3; c++) {
                    double acc = 0;
                    for (int i = -r; i <= r; i++) acc += line[(i < 0 ? 0 : i >= len ? len - 1 : i) * 3 + c];
                    for (int i = 0; i < len; i++) {
                        outl[i * 3 + c] = (float)(acc / (2 * r + 1));
                        int ia = i + r + 1, ir = i - r;
                        acc += line[(ia >= len ? len - 1 : ia) * 3 + c] - line[(ir < 0 ? 0 : ir) * 3 + c];
                    }
                }
                memcpy(line, outl, sizeof(float) * 3 * (size_t)len);
            }
            for (int i = 0; i < len; i++)
                for (int c = 0; c < 3; c++) p[i * step + c] = line[i * 3 + c];
        }
    }
    free(line);
    free(outl);
}

/* shot descriptor, used to rank corpus frames (within the frames whose captions fit the
 * prompt): mean features on a 4x4 grid (tone and colour layout), the frame's contrast, and
 * texture energy on a 4x4 grid (busy foliage and drawn detail vs flat walls and sky). */
#define DESC_N 68
static void descriptor(const float *f3, int w, int h, float *d) {
    double s[48] = {0}, cnt[16] = {0}, e[16] = {0}, sl = 0, sq = 0, n = 0;
    for (int y = 1; y < h - 1; y += 2)
        for (int x = 1; x < w - 1; x += 2) {
            int cell = (y * 4 / h) * 4 + (x * 4 / w);
            const float *v = f3 + ((size_t)y * w + x) * 3;
            for (int c = 0; c < 3; c++) s[cell * 3 + c] += v[c];
            cnt[cell] += 1;
            float gx = f3[((size_t)y * w + x + 1) * 3] - f3[((size_t)y * w + x - 1) * 3];
            float gy = f3[((size_t)(y + 1) * w + x) * 3] - f3[((size_t)(y - 1) * w + x) * 3];
            e[cell] += fabsf(gx) + fabsf(gy);
            sl += v[0];
            sq += (double)v[0] * v[0];
            n += 1;
        }
    for (int i = 0; i < 16; i++) {
        double k = cnt[i] > 0 ? cnt[i] : 1;
        for (int c = 0; c < 3; c++) d[i * 3 + c] = (float)(s[i * 3 + c] / k);
        d[52 + i] = (float)(3.0 * e[i] / k);
    }
    double m = sl / n;
    d[48] = (float)(2.0 * sqrt(fmax(0.0, sq / n - m * m)));
    d[49] = d[50] = d[51] = 0;
}

/* bilinear cover-resize of an RGB image to w x h (scale to fill, centre crop) */
static void cover_resize(const uint8_t *src, int sw, int sh, int sstride_ch, uint8_t *dst, int w, int h) {
    double sc = fmax((double)w / sw, (double)h / sh);
    double ox = (sw * sc - w) * 0.5, oy = (sh * sc - h) * 0.5;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            double fx = (x + 0.5 + ox) / sc - 0.5, fy = (y + 0.5 + oy) / sc - 0.5;
            int x0 = (int)floor(fx), y0 = (int)floor(fy);
            double ax = fx - x0, ay = fy - y0;
            int x1 = x0 + 1, y1 = y0 + 1;
            x0 = x0 < 0 ? 0 : x0 >= sw ? sw - 1 : x0;
            x1 = x1 < 0 ? 0 : x1 >= sw ? sw - 1 : x1;
            y0 = y0 < 0 ? 0 : y0 >= sh ? sh - 1 : y0;
            y1 = y1 < 0 ? 0 : y1 >= sh ? sh - 1 : y1;
            for (int c = 0; c < 3; c++) {
                double v00 = src[((size_t)y0 * sw + x0) * sstride_ch + c], v10 = src[((size_t)y0 * sw + x1) * sstride_ch + c];
                double v01 = src[((size_t)y1 * sw + x0) * sstride_ch + c], v11 = src[((size_t)y1 * sw + x1) * sstride_ch + c];
                double v = (v00 * (1 - ax) + v10 * ax) * (1 - ay) + (v01 * (1 - ax) + v11 * ax) * ay;
                dst[((size_t)y * w + x) * 3 + c] = (uint8_t)(v + 0.5);
            }
        }
}

static void subject_map(const uint8_t *rgb, int w, int h, float *out);
static void subject_map_seq(const uint8_t *frames, const int *src, int N, int i, int w, int h, float *out);

#define MAXLV 3
#define CM 24 /* silhouette grid */
#define MAXGC 2
/* one drawn subject (a connected component of a subject map) */
typedef struct {
    int frame;            /* corpus frame (-1: the guide) */
    float x0, y0, x1, y1; /* bounding box in that image's pixels */
    float cover;          /* fraction of the image */
    float f[3];           /* mean features over the component */
    float border;         /* how much of the box touches the image edge (0..1): cut-off subjects */
    int lost;             /* guide figures only: not found in the current frame */
    uint8_t m[CM * CM];   /* silhouette inside its box */
} scomp;

/* connected components of a subject map (> 0.5), at quarter resolution; components covering
 * at least min_cover of the image, largest first */
static int components(const float *sm, const uint8_t *rgb, int w, int h, float chroma, float min_cover, int frame,
                      scomp *out, int maxn) {
    const int q = 4, qw = w / q, qh = h / q;
    if (qw < 4 || qh < 4) return 0;
    uint8_t *on = b1u_xcalloc((size_t)qw * qh, 1);
    int *lab = b1u_xcalloc((size_t)qw * qh, sizeof(int)), *stack = b1u_xmalloc(sizeof(int) * (size_t)qw * qh);
    for (int y = 0; y < qh; y++)
        for (int x = 0; x < qw; x++) {
            float a = 0;
            for (int j = 0; j < q; j++)
                for (int i = 0; i < q; i++) a += sm[(size_t)(y * q + j) * w + x * q + i];
            on[(size_t)y * qw + x] = a > 0.5f * q * q;
        }
    /* opening (erode, then dilate, 3x3): thin bridges such as a floor line or a blade no longer
     * weld separate subjects into one, and thin limbs do not reshape a figure's box. Guide masks
     * need it as much as corpus maps: without it B1U's fighters regroup from frame to frame and
     * the clip flickers (median |dF| 12.45 -> 14.13 on the fight benchmark). */
    {
        uint8_t *t = b1u_xmalloc((size_t)qw * qh);
        for (int pass = 0; pass < 2; pass++) {
            for (int y = 0; y < qh; y++)
                for (int x = 0; x < qw; x++) {
                    int all = 1, any = 0;
                    for (int j = -1; j <= 1; j++)
                        for (int i = -1; i <= 1; i++) {
                            int xx = x + i, yy = y + j;
                            int v = (xx < 0 || yy < 0 || xx >= qw || yy >= qh) ? (pass == 0) : on[(size_t)yy * qw + xx];
                            all &= v;
                            any |= v;
                        }
                    t[(size_t)y * qw + x] = (uint8_t)(pass == 0 ? all : any);
                }
            memcpy(on, t, (size_t)qw * qh);
        }
        free(t);
    }
    int n = 0, nl = 0;
    scomp tmp[64];
    for (int y0 = 0; y0 < qh; y0++)
        for (int x0 = 0; x0 < qw; x0++) {
            size_t i0 = (size_t)y0 * qw + x0;
            if (!on[i0] || lab[i0]) continue;
            nl++;
            int sp = 0, area = 0, bx0 = qw, by0 = qh, bx1 = -1, by1 = -1;
            double f[3] = {0};
            stack[sp++] = (int)i0;
            lab[i0] = nl;
            while (sp) {
                int i = stack[--sp], x = i % qw, y = i / qw;
                area++;
                if (x < bx0) bx0 = x;
                if (x > bx1) bx1 = x;
                if (y < by0) by0 = y;
                if (y > by1) by1 = y;
                const uint8_t *px = rgb + ((size_t)(y * q + q / 2) * w + x * q + q / 2) * 3;
                float r = px[0] / 255.0f, g = px[1] / 255.0f, b = px[2] / 255.0f;
                f[0] += 0.299f * r + 0.587f * g + 0.114f * b;
                f[1] += chroma * (r - g);
                f[2] += chroma * (0.5f * (r + g) - b);
                static const int d4[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
                for (int k = 0; k < 4; k++) {
                    int nx = x + d4[k][0], ny = y + d4[k][1];
                    if (nx < 0 || ny < 0 || nx >= qw || ny >= qh) continue;
                    size_t ni = (size_t)ny * qw + nx;
                    if (on[ni] && !lab[ni]) {
                        lab[ni] = nl;
                        stack[sp++] = (int)ni;
                    }
                }
            }
            float cover = (float)area / (float)(qw * qh);
            if (cover < min_cover || n >= 64) continue;
            scomp *c = &tmp[n++];
            memset(c, 0, sizeof *c);
            c->frame = frame;
            c->x0 = (float)(bx0 * q);
            c->y0 = (float)(by0 * q);
            c->x1 = (float)((bx1 + 1) * q);
            c->y1 = (float)((by1 + 1) * q);
            c->cover = cover;
            for (int k = 0; k < 3; k++) c->f[k] = (float)(f[k] / area);
            c->border = 0.25f * ((bx0 == 0) + (by0 == 0) + (bx1 == qw - 1) + (by1 == qh - 1));
            for (int my = 0; my < CM; my++)
                for (int mx = 0; mx < CM; mx++) {
                    int x = bx0 + (int)((mx + 0.5f) * (bx1 - bx0 + 1) / CM), y = by0 + (int)((my + 0.5f) * (by1 - by0 + 1) / CM);
                    c->m[my * CM + mx] = lab[(size_t)y * qw + x] == nl;
                }
        }
    /* largest first (stable) */
    for (int i = 1; i < n; i++) {
        scomp t = tmp[i];
        int j = i - 1;
        while (j >= 0 && tmp[j].cover < t.cover) {
            tmp[j + 1] = tmp[j];
            j--;
        }
        tmp[j + 1] = t;
    }
    if (n > maxn) n = maxn;
    memcpy(out, tmp, sizeof(scomp) * (size_t)n);
    free(on);
    free(lab);
    free(stack);
    return n;
}

/* figures that stand together (boxes overlapping or nearly touching) become one group, so a
 * corpus pair of fighters can land on a guide pair; the group's silhouette is re-read from
 * the mask over the union box */
static int group_figures(scomp *c, int n, const float *sm, int w, int h) {
    for (int merged = 1; merged && n > 1;) {
        merged = 0;
        for (int i = 0; i < n && !merged; i++)
            for (int j = i + 1; j < n && !merged; j++) {
                float hmax = fmaxf(c[i].y1 - c[i].y0, c[j].y1 - c[j].y0);
                float gapx = fmaxf(c[i].x0, c[j].x0) - fminf(c[i].x1, c[j].x1);
                float gapy = fmaxf(c[i].y0, c[j].y0) - fminf(c[i].y1, c[j].y1);
                if (gapx > 0.25f * hmax || gapy > 0) continue;
                scomp u = c[i];
                float wi = c[i].cover, wj = c[j].cover;
                u.x0 = fminf(c[i].x0, c[j].x0);
                u.y0 = fminf(c[i].y0, c[j].y0);
                u.x1 = fmaxf(c[i].x1, c[j].x1);
                u.y1 = fmaxf(c[i].y1, c[j].y1);
                u.cover = wi + wj;
                for (int k = 0; k < 3; k++) u.f[k] = (c[i].f[k] * wi + c[j].f[k] * wj) / (wi + wj);
                u.border = fmaxf(c[i].border, c[j].border);
                for (int my = 0; my < CM; my++)
                    for (int mx = 0; mx < CM; mx++) {
                        int x = (int)(u.x0 + (mx + 0.5f) * (u.x1 - u.x0) / CM), y = (int)(u.y0 + (my + 0.5f) * (u.y1 - u.y0) / CM);
                        x = x >= w ? w - 1 : x;
                        y = y >= h ? h - 1 : y;
                        u.m[my * CM + mx] = sm[(size_t)y * w + x] > 0.5f;
                    }
                c[i] = u;
                c[j] = c[n - 1];
                n--;
                merged = 1;
            }
    }
    return n;
}

static float sil_iou(const scomp *a, const scomp *b) {
    int i = 0, u = 0;
    for (int k = 0; k < CM * CM; k++) {
        i += a->m[k] & b->m[k];
        u += a->m[k] | b->m[k];
    }
    return u ? (float)i / (float)u : 0.0f;
}

typedef struct {
    sgeo g;
    b1u_fabric *f;
    b1u_program p_main;   /* coarsest: the shot program; finer: refine from the upsampled field */
    b1u_program p_cont;   /* finest only: continue from the previous frame */
    int blur;
    float em[3], es[3];   /* feature statistics of the stacked corpus at this level */
    float eem, ees;       /* texture-energy statistics of the stacked corpus */
} slevel;

struct b1u_synth {
    b1u_synth_opts o;
    int N, cw, ch;        /* corpus */
    uint8_t *frames;      /* N * cw * ch * 3 */
    uint8_t *subj;        /* N * cw * ch: drawn-subject maps (0..255) */
    float *desc;          /* N * DESC_N */
    scomp *cand;          /* every drawn subject in the corpus */
    int ncand;
    int *src;             /* N: source index */
    char **tags;          /* per source: its caption words (from `b1u learn --tags`) */
    int nsrc;
    float *tscene, *tsubj; /* N: how many of the prompt's scenery / character words each frame's caption has */
    /* per output size */
    int W, H, nlv;
    slevel lv[MAXLV];     /* coarse to fine; lv[nlv-1] is full resolution */
    int built;
    int have_field, last_frame;
    int chosen[MAXK];
    int shared;           /* corpus arrays belong to another synthesiser (b1u_synth_share) */
    int nsubj;            /* how many of the chosen slots hold aligned subjects (the last ones) */
    scomp gc[MAXGC];      /* the guide's subjects (figures) */
    int ngc;
    int slot_cand[MAXK], slot_gc[MAXK]; /* per subject slot: corpus subject and guide figure */
    uint8_t *al_img[MAXK];               /* aligned corpus characters (full resolution) */
    int slot_cand0[MAXK];                /* the candidate each subject slot started the shot with */
    float every;                         /* corpus sampling interval (s) */
    float t_now, t_shot;                 /* time of the frame being made, and of the shot's first */
    float gthumb[64 * 36];               /* the last guide, tiny: a large change is a cut */
    int have_thumb;
    uint8_t *plate;                      /* background plate: the best world band, full resolution */
    float *plate_subj;                   /* its own subjects (kept out of the plate) */
    float pox, poy;                      /* the plate's pan, following B1U's camera */
    int plate_frame;
    int plate_filled;                    /* its character holes were filled (motion-backed masks) */
    float plate_w;                       /* the plate's strength for this shot */
    uint8_t *prev_guide;                 /* last guide, for the camera's shift */
    float *al_map[MAXK];
    b1u_synth_stats st;
};

void b1u_synth_defaults(b1u_synth_opts *o) {
    memset(o, 0, sizeof *o);
    o->k = 6;
    o->rounds = 3;
    o->rounds_cont = 2;
    o->passes = 4;
    o->structure = 2.0f;
    o->blur = 0;
    o->coherence = 0.30f;
    o->chroma = 0.35f;
    o->guide_mix = 0.0f;
    o->sharp = 4.0f;
    o->levels = 3;
    o->place = 0.04f;
    o->subject = 0.4f;
    o->energy = 0.0f;
    o->anchor = 20.0f;
    o->cut = 0.06f;
    o->plate = -1.0f;
    o->fill_holes = 0;
    o->grade = 0.5f;
    o->threads = 0;
    o->seed = 1;
}

b1u_synth *b1u_synth_new(const b1u_tpack *corpus, const b1u_synth_opts *opt, char *err, size_t errn) {
    const b1u_tensor *t = b1u_tpack_find(corpus, "frames");
    if (!t || t->dtype != B1U_DT_U8 || t->rank != 4 || t->shape[3] != 3 || t->shape[0] < 1) {
        snprintf(err, errn, "corpus has no u8 [N,H,W,3] \"frames\" tensor (make one with `b1u learn`)");
        return NULL;
    }
    b1u_synth *s = b1u_xcalloc(1, sizeof *s);
    if (opt) s->o = *opt;
    else b1u_synth_defaults(&s->o);
    if (s->o.k < 1) s->o.k = 1;
    if (s->o.k > MAXK) s->o.k = MAXK;
    if (s->o.rounds < 1) s->o.rounds = 1;
    if (s->o.rounds_cont < 1) s->o.rounds_cont = 1;
    if (s->o.passes < 2) s->o.passes = 2;
    s->o.passes = (s->o.passes + 1) & ~1;
    if (s->o.structure <= 0) s->o.structure = 2.0f;
    if (s->o.chroma <= 0) s->o.chroma = CHROMA_DEFAULT;
    if (s->o.sharp <= 0) s->o.sharp = 4.0f;
    if (s->o.levels < 1) s->o.levels = 1;
    if (s->o.levels > MAXLV) s->o.levels = MAXLV;
    s->N = (int)t->shape[0];
    s->ch = (int)t->shape[1];
    s->cw = (int)t->shape[2];
    if (s->o.k > s->N) s->o.k = s->N;
    size_t fb = (size_t)s->N * s->cw * s->ch * 3;
    s->frames = b1u_xmalloc(fb);
    memcpy(s->frames, t->data, fb);
    const size_t per = (size_t)s->cw * s->ch;
    s->subj = b1u_xmalloc(per * (size_t)s->N);
    const b1u_tensor *ts = b1u_tpack_find(corpus, "subject");
    int have = ts && ts->dtype == B1U_DT_U8 && ts->rank == 3 && ts->shape[0] == t->shape[0] && ts->shape[1] == t->shape[1] &&
               ts->shape[2] == t->shape[2];
    if (have) memcpy(s->subj, ts->data, per * (size_t)s->N);
    s->desc = b1u_xmalloc(sizeof(float) * DESC_N * (size_t)s->N);
    s->src = b1u_xcalloc((size_t)s->N, sizeof(int));
    s->tscene = b1u_xcalloc((size_t)s->N, sizeof(float));
    s->tsubj = b1u_xcalloc((size_t)s->N, sizeof(float));
    const b1u_tensor *tsrc = b1u_tpack_find(corpus, "source");
    if (tsrc && tsrc->dtype == B1U_DT_I32 && tsrc->rank == 2 && tsrc->shape[0] == t->shape[0])
        for (int i = 0; i < s->N; i++) {
            s->src[i] = ((const int32_t *)tsrc->data)[i * 2];
            if (s->src[i] + 1 > s->nsrc) s->nsrc = s->src[i] + 1;
        }
    if (s->nsrc > 4096) s->nsrc = 4096;
    {
        char ev[32];
        s->every = b1u_meta_get(corpus->meta, "every_sec", ev, sizeof ev) ? strtof(ev, NULL) : 0.25f;
        if (!(s->every > 0)) s->every = 0.25f;
    }
    s->tags = b1u_xcalloc((size_t)(s->nsrc ? s->nsrc : 1), sizeof(char *));
    for (int i = 0; i < s->nsrc; i++) {
        char key[32], val[512];
        snprintf(key, sizeof key, "tags.%d", i);
        if (b1u_meta_get(corpus->meta, key, val, sizeof val)) s->tags[i] = strdup(val);
    }
    float *f3 = b1u_xmalloc(sizeof(float) * 3 * per), *sm = b1u_xmalloc(sizeof(float) * per);
    int capc = 64;
    s->cand = b1u_xmalloc(sizeof(scomp) * (size_t)capc);
    for (int i = 0; i < s->N; i++) {
        const uint8_t *fr = s->frames + (size_t)i * per * 3;
        features(fr, s->cw, s->ch, s->o.chroma, f3);
        descriptor(f3, s->cw, s->ch, s->desc + (size_t)i * DESC_N);
        if (!have) {
            subject_map_seq(s->frames, s->src, s->N, i, s->cw, s->ch, sm);
            for (size_t j = 0; j < per; j++) s->subj[(size_t)i * per + j] = (uint8_t)(sm[j] * 255.0f + 0.5f);
        } else
            for (size_t j = 0; j < per; j++) sm[j] = s->subj[(size_t)i * per + j] * (1.0f / 255.0f);
        scomp cs[4];
        int nc = components(sm, fr, s->cw, s->ch, s->o.chroma, 0.02f, i, cs, 4);
        for (int c = 0; c < nc; c++) {
            if (s->ncand == capc) {
                capc *= 2;
                scomp *nc2 = realloc(s->cand, sizeof(scomp) * (size_t)capc);
                if (!nc2) {
                    snprintf(err, errn, "synth: out of memory indexing corpus subjects");
                    free(f3);
                    free(sm);
                    b1u_synth_free(s);
                    return NULL;
                }
                s->cand = nc2;
            }
            s->cand[s->ncand++] = cs[c];
        }
    }
    free(f3);
    free(sm);
    s->last_frame = -2;
    return s;
}

static void unbuild(b1u_synth *s) {
    free(s->plate);
    free(s->plate_subj);
    free(s->prev_guide);
    s->plate = NULL;
    s->plate_subj = NULL;
    s->prev_guide = NULL;
    for (int k = 0; k < MAXK; k++) {
        free(s->al_img[k]);
        free(s->al_map[k]);
        s->al_img[k] = NULL;
        s->al_map[k] = NULL;
    }
    if (!s->built) return;
    for (int l = 0; l < s->nlv; l++) {
        b1u_fabric_free(s->lv[l].f);
        b1u_program_free(&s->lv[l].p_main);
        if (l == s->nlv - 1) b1u_program_free(&s->lv[l].p_cont);
    }
    memset(s->lv, 0, sizeof s->lv);
    s->built = 0;
    s->have_field = 0;
}

static int build(b1u_synth *s, int w, int h, char *err, size_t errn) {
    if (s->built && s->W == w && s->H == h) return 0;
    unbuild(s);
    if (w < 16 || h < 16) {
        snprintf(err, errn, "synth: frame too small (%dx%d)", w, h);
        return -1;
    }
    s->W = w;
    s->H = h;
    /* levels: halve while the coarse frame keeps at least ~80 rows */
    int nlv = 1;
    while (nlv < s->o.levels && (h >> nlv) >= 80) nlv++;
    s->nlv = nlv;
    for (int l = 0; l < nlv; l++) {
        slevel *L = &s->lv[l];
        int sh = nlv - 1 - l;
        L->g.W = w >> sh;
        L->g.H = h >> sh;
        L->g.Hp = (L->g.H + B1U_TILE_H - 1) / B1U_TILE_H * B1U_TILE_H;
        L->g.K = s->o.k;
        if ((double)L->g.W * L->g.Hp * (L->g.K + 1) >= 16777216.0) {
            snprintf(err, errn, "synth: %dx%d with k=%d exceeds the fabric's exact gather range; lower k", w, h, s->o.k);
            s->built = 1;
            unbuild(s);
            return -1;
        }
        int fullblur = s->o.blur > 0 ? s->o.blur : (h + 59) / 60; /* 6 px at 360p */
        L->blur = fullblur >> sh;
        if (L->blur < 1) L->blur = 1;
        int rc = build_program(&L->g, l == 0, l == 0 ? s->o.rounds : 2, s->o.passes, s->o.coherence,
                               l == nlv - 1 ? s->o.guide_mix : 0.0f, l == nlv - 1 ? s->o.sharp : 2.0f, s->o.place, s->o.subject,
                               s->o.energy, s->o.anchor, s->o.seed, &L->p_main, err, errn);
        if (!rc && l == nlv - 1)
            rc = build_program(&L->g, 0, s->o.rounds_cont, s->o.passes, s->o.coherence, s->o.guide_mix, s->o.sharp, s->o.place, s->o.subject, s->o.energy, s->o.anchor, s->o.seed,
                               &L->p_cont, err, errn);
        L->f = b1u_fabric_new(L->g.W, L->g.Hp * (L->g.K + 1), SYN_PLANES(s->o.energy), s->o.threads);
        b1u_fabric_set_seed(L->f, s->o.seed + (uint64_t)l * 0x9E3779B97F4A7C15ull);
        if (rc) {
            s->built = 1;
            unbuild(s);
            return -1;
        }
    }
    s->built = 1;
    s->have_field = 0;
    return 0;
}

/* choose the corpus frames whose layout and tone best fit the guide, skipping near-duplicates */
static void choose(b1u_synth *s, const float *gdesc) {
    int N = s->N, K = s->o.k;
    double *sc = b1u_xmalloc(sizeof(double) * N);
    int *ord = b1u_xmalloc(sizeof(int) * N);
    for (int i = 0; i < N; i++) {
        double d = 0;
        const float *v = s->desc + (size_t)i * DESC_N;
        for (int j = 0; j < DESC_N; j++) d += (double)(v[j] - gdesc[j]) * (v[j] - gdesc[j]);
        sc[i] = d;
        ord[i] = i;
    }
    /* captions first: frames whose captions carry more of the prompt's words rank ahead of
     * any frame with fewer, the descriptor orders frames within a tier */
    float tlmax = 0;
    for (int i = 0; i < N; i++)
        if (s->tscene[i] > tlmax) tlmax = s->tscene[i];
    for (int i = 0; i < N; i++) sc[i] += 10.0 * (tlmax - s->tscene[i]);
    /* stable insertion sort by score, ties by index: deterministic */
    for (int i = 1; i < N; i++) {
        int k = ord[i], j = i - 1;
        while (j >= 0 && (sc[ord[j]] > sc[k] || (sc[ord[j]] == sc[k] && ord[j] > k))) {
            ord[j + 1] = ord[j];
            j--;
        }
        ord[j + 1] = k;
    }
    /* each figure in the guide gets subject slots: the corpus subject that best fits it by
     * caption, silhouette, completeness, colour and scale (aligned onto it in stack_corpus) */
    s->nsubj = 0;
    int per_fig = s->ngc == 1 ? (K >= 6 ? 2 : 1) : 1;
    if (K < 2) s->ngc = 0;
    float tsmax = 0;
    for (int c = 0; c < s->ncand; c++)
        if (s->tsubj[s->cand[c].frame] > tsmax) tsmax = s->tsubj[s->cand[c].frame];
    int sub[MAXK];
    for (int gi = 0; gi < s->ngc; gi++) {
        const scomp *g = &s->gc[gi];
        const float gh = g->y1 - g->y0;
        for (int q = 0; q < per_fig; q++) {
            double best = 1e30;
            int bc = -1;
            for (int c = 0; c < s->ncand; c++) {
                const scomp *cd = &s->cand[c];
                int used = 0;
                for (int j = 0; j < s->nsubj; j++)
                    if (abs(s->cand[sub[j]].frame - cd->frame) < 2) used = 1;
                if (used) continue;
                double d = 10.0 * (tsmax - s->tsubj[cd->frame]);
                for (int k = 0; k < 3; k++) d += (double)(cd->f[k] - g->f[k]) * (cd->f[k] - g->f[k]) * (k ? 3.0 : 1.0);
                d += 4.0 * (1.0 - sil_iou(cd, g));
                d += 1.5 * cd->border;
                {
                    double ac = (cd->y1 - cd->y0) / fmax(1.0, cd->x1 - cd->x0), ag = (g->y1 - g->y0) / fmax(1.0, g->x1 - g->x0);
                    d += 1.0 * fabs(log(ac / ag));
                }
                /* scale: magnifying a small corpus subject blurs it */
                float ch_px = (cd->y1 - cd->y0) * ((float)s->H / (float)s->ch);
                if (ch_px < gh) d += 0.3 * log2f(gh / fmaxf(ch_px, 1.0f));
                if (d < best) { best = d; bc = c; }
                if (getenv("B1U_SYNTH_DEBUG"))
                    fprintf(stderr, "    figure %d cand %d (frame %d) cost %.3f iou %.2f border %.2f caption %.2f box %.0fx%.0f\n", gi, c,
                            cd->frame, d, sil_iou(cd, g), cd->border, s->tsubj[cd->frame], cd->x1 - cd->x0, cd->y1 - cd->y0);
            }
            if (bc < 0) break;
            sub[s->nsubj] = bc;
            s->slot_gc[s->nsubj] = gi;
            s->nsubj++;
        }
    }
    K -= s->nsubj;
    int n = 0;
    for (int pass = 0; pass < 2 && n < K; pass++)
        for (int i = 0; i < N && n < K; i++) {
            int c = ord[i], dup = 0;
            for (int j = 0; j < n; j++) {
                if (s->chosen[j] == c) { dup = 1; break; }
                if (pass == 0) {
                    double d = 0;
                    const float *a = s->desc + (size_t)c * DESC_N, *bb = s->desc + (size_t)s->chosen[j] * DESC_N;
                    for (int q = 0; q < DESC_N; q++) d += (double)(a[q] - bb[q]) * (a[q] - bb[q]);
                    if (d < 0.004) { dup = 1; break; }
                }
            }
            if (!dup) s->chosen[n++] = c;
        }
    for (int q = 0; q < s->nsubj; q++) {
        s->slot_cand[n] = s->slot_cand0[n] = sub[q];
        s->slot_gc[n] = s->slot_gc[q];
        s->chosen[n++] = s->cand[sub[q]].frame;
    }
    free(sc);
    free(ord);
}

/* resample a corpus frame (and its subject map) so one of its subjects lands on a guide
 * figure: scale by the box heights, align the centres. Atoms that fall outside the source are
 * marked unusable (subject 2: no guide asks for that). */
static void align_subject(const b1u_synth *s, const scomp *c, const scomp *g, uint8_t *dst, float *dsm, int w, int h) {
    const int fi = c->frame;
    double k = (c->y1 - c->y0) / fmax(1.0, g->y1 - g->y0); /* corpus px per output px */
    k = k < 0.125 ? 0.125 : k > 8.0 ? 8.0 : k;
    double ccx = 0.5 * (c->x0 + c->x1), ccy = 0.5 * (c->y0 + c->y1);
    double gcx = 0.5 * (g->x0 + g->x1), gcy = 0.5 * (g->y0 + g->y1);
    const uint8_t *src = s->frames + (size_t)fi * s->cw * s->ch * 3;
    const uint8_t *sm = s->subj + (size_t)fi * s->cw * s->ch;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            double fx = ccx + (x + 0.5 - gcx) * k - 0.5, fy = ccy + (y + 0.5 - gcy) * k - 0.5;
            size_t o = (size_t)y * w + x;
            if (fx < 0 || fy < 0 || fx > s->cw - 1 || fy > s->ch - 1) {
                dst[o * 3] = dst[o * 3 + 1] = dst[o * 3 + 2] = 0;
                dsm[o] = 2.0f;
                continue;
            }
            int x0 = (int)fx, y0 = (int)fy, x1 = x0 + 1 < s->cw ? x0 + 1 : x0, y1 = y0 + 1 < s->ch ? y0 + 1 : y0;
            double ax = fx - x0, ay = fy - y0;
            for (int ch = 0; ch < 3; ch++) {
                double v = (src[((size_t)y0 * s->cw + x0) * 3 + ch] * (1 - ax) + src[((size_t)y0 * s->cw + x1) * 3 + ch] * ax) * (1 - ay) +
                           (src[((size_t)y1 * s->cw + x0) * 3 + ch] * (1 - ax) + src[((size_t)y1 * s->cw + x1) * 3 + ch] * ax) * ay;
                dst[o * 3 + ch] = (uint8_t)(v + 0.5);
            }
            double m = (sm[(size_t)y0 * s->cw + x0] * (1 - ax) + sm[(size_t)y0 * s->cw + x1] * ax) * (1 - ay) +
                       (sm[(size_t)y1 * s->cw + x0] * (1 - ax) + sm[(size_t)y1 * s->cw + x1] * ax) * ay;
            dsm[o] = (float)(m / 255.0);
        }
}

/* box-downsample an RGB8 image by 2^sh */
static void down_rgb(const uint8_t *src, int w, int h, int sh, uint8_t *dst, int dw, int dh) {
    int f = 1 << sh;
    for (int y = 0; y < dh; y++)
        for (int x = 0; x < dw; x++)
            for (int c = 0; c < 3; c++) {
                int acc = 0, n = 0;
                for (int j = 0; j < f; j++)
                    for (int i = 0; i < f; i++) {
                        int sx = x * f + i, sy = y * f + j;
                        if (sx >= w || sy >= h) continue;
                        acc += src[((size_t)sy * w + sx) * 3 + c];
                        n++;
                    }
                dst[((size_t)y * dw + x) * 3 + c] = (uint8_t)((acc + n / 2) / (n ? n : 1));
            }
}

/* where the frame has drawn subjects: anime characters and creatures are inked (thin dark
 * lines) and cel-filled, painted backgrounds are not. Line density, relative to the frame's
 * own median (so a halftone or a busy painting does not read as all subject), widened to
 * cover the fills between the lines. 0 = scenery, 1 = subject. */
static void subject_map(const uint8_t *rgb, int w, int h, float *out) {
    const size_t n = (size_t)w * h;
    float *L = b1u_xmalloc(sizeof(float) * n);
    float *buf = b1u_xmalloc(sizeof(float) * 3 * n);
    for (size_t i = 0; i < n; i++) L[i] = (0.299f * rgb[i * 3] + 0.587f * rgb[i * 3 + 1] + 0.114f * rgb[i * 3 + 2]) * (1.0f / 255.0f);
    int sc = (h + 180) / 360;
    if (sc < 1) sc = 1;
    static const int dirs[4][2] = {{1, 0}, {0, 1}, {1, 1}, {1, -1}};
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            float best = 0, c = L[(size_t)y * w + x];
            for (int d = sc; d <= 2 * sc; d += sc)
                for (int q = 0; q < 4; q++) {
                    int ax = x + dirs[q][0] * d, ay = y + dirs[q][1] * d, bx = x - dirs[q][0] * d, by = y - dirs[q][1] * d;
                    ax = ax < 0 ? 0 : ax >= w ? w - 1 : ax;
                    bx = bx < 0 ? 0 : bx >= w ? w - 1 : bx;
                    ay = ay < 0 ? 0 : ay >= h ? h - 1 : ay;
                    by = by < 0 ? 0 : by >= h ? h - 1 : by;
                    float a = L[(size_t)ay * w + ax], bb = L[(size_t)by * w + bx];
                    float r = (a < bb ? a : bb) - c;
                    if (r > best) best = r;
                }
            float v = (best - 0.06f) / 0.10f;
            buf[((size_t)y * w + x) * 3] = v < 0 ? 0 : v > 1 ? 1 : v;
            buf[((size_t)y * w + x) * 3 + 1] = buf[((size_t)y * w + x) * 3 + 2] = 0;
        }
    int r = (h + 30) / 60;
    lowpass(buf, w, h, r < 2 ? 2 : r);
    uint32_t hist[512] = {0};
    for (size_t i = 0; i < n; i++) {
        int q = (int)(buf[i * 3] * 2048.0f);
        hist[q < 0 ? 0 : q > 511 ? 511 : q]++;
    }
    size_t acc = 0;
    int med = 0;
    while (med < 511 && (acc += hist[med]) < n / 2) med++;
    float m = (float)med / 2048.0f;
    for (size_t i = 0; i < n; i++) {
        float v = (buf[i * 3] - 2.0f * m - 0.04f) / 0.10f;
        buf[i * 3] = v < 0 ? 0 : v > 1 ? 1 : v;
    }
    lowpass(buf, w, h, r / 2 < 1 ? 1 : r / 2);
    for (size_t i = 0; i < n; i++) {
        float v = buf[i * 3] * 1.5f;
        out[i] = v > 1 ? 1 : v;
    }
    free(L);
    free(buf);
}

/* single-channel box blur, `it` passes per axis */
static void box1(float *a, int w, int h, int r, int it) {
    if (r < 1) return;
    int m = w > h ? w : h;
    float *line = b1u_xmalloc(sizeof(float) * (size_t)m), *o = b1u_xmalloc(sizeof(float) * (size_t)m);
    for (int axis = 0; axis < 2; axis++) {
        int len = axis ? h : w, cnt = axis ? w : h;
        size_t step = axis ? (size_t)w : 1;
        for (int l = 0; l < cnt; l++) {
            float *p = a + (axis ? (size_t)l : (size_t)l * w);
            for (int i = 0; i < len; i++) line[i] = p[i * step];
            for (int t = 0; t < it; t++) {
                double acc = 0;
                for (int i = -r; i <= r; i++) acc += line[i < 0 ? 0 : i >= len ? len - 1 : i];
                for (int i = 0; i < len; i++) {
                    o[i] = (float)(acc / (2 * r + 1));
                    int ia = i + r + 1, ir = i - r;
                    acc += line[ia >= len ? len - 1 : ia] - line[ir < 0 ? 0 : ir];
                }
                memcpy(line, o, sizeof(float) * (size_t)len);
            }
            for (int i = 0; i < len; i++) p[i * step] = line[i];
        }
    }
    free(line);
    free(o);
}

static float median_of(const float *a, size_t n) {
    uint32_t hist[1024] = {0};
    for (size_t i = 0; i < n; i++) {
        int q = (int)(a[i] * 256.0f);
        hist[q < 0 ? 0 : q > 1023 ? 1023 : q]++;
    }
    size_t acc = 0;
    int k = 0;
    while (k < 1023 && (acc += hist[k]) < n / 2) k++;
    return (float)k / 256.0f;
}

/* How far the picture moved from A to B (pixels): a search over shifts up to M quarter-pixels
 * on quarter-resolution luminance (weights wt), refined to the pixel at full resolution.
 * M shrinks to fit small frames; returns 0 (shift 0,0) if it falls below min_m. Shared by the
 * motion cue of subject maps and the plate's camera follow. */
static int shift_search(const uint8_t *A, const uint8_t *B, int w, int h, int M, int min_m, const float wt[3], int *sx,
                        int *sy) {
    const int q = 4, qw = w / q, qh = h / q;
    if (M > (qh - 4) / 4) M = (qh - 4) / 4;
    if (M > (qw - 4) / 4) M = (qw - 4) / 4;
    *sx = *sy = 0;
    if (M < min_m) return 0;
    float *a = b1u_xmalloc(sizeof(float) * (size_t)qw * qh), *b = b1u_xmalloc(sizeof(float) * (size_t)qw * qh);
    for (int y = 0; y < qh; y++)
        for (int x = 0; x < qw; x++) {
            float sa = 0, sb = 0;
            for (int j = 0; j < q; j++)
                for (int i = 0; i < q; i++) {
                    size_t o = ((size_t)(y * q + j) * w + x * q + i) * 3;
                    sa += wt[0] * A[o] + wt[1] * A[o + 1] + wt[2] * A[o + 2];
                    sb += wt[0] * B[o] + wt[1] * B[o + 1] + wt[2] * B[o + 2];
                }
            a[(size_t)y * qw + x] = sa;
            b[(size_t)y * qw + x] = sb;
        }
    double best = 1e30;
    int bx = 0, by = 0;
    for (int dy = -M; dy <= M; dy++)
        for (int dx = -M; dx <= M; dx++) {
            double d = 0;
            for (int y = M; y < qh - M; y += 2)
                for (int x = M; x < qw - M; x += 2) d += fabsf(a[(size_t)y * qw + x] - b[(size_t)(y + dy) * qw + x + dx]);
            if (d < best || (d == best && abs(dx) + abs(dy) < abs(bx) + abs(by))) { best = d; bx = dx; by = dy; }
        }
    free(a);
    free(b);
    int cx0 = bx * q, cy0 = by * q, rx = cx0, ry = cy0, mg = (M + 1) * q;
    double rb = 1e30;
    for (int dy = cy0 - q + 1; dy <= cy0 + q - 1; dy++)
        for (int dx = cx0 - q + 1; dx <= cx0 + q - 1; dx++) {
            double d = 0;
            for (int y = mg; y < h - mg; y += 3)
                for (int x = mg; x < w - mg; x += 3) {
                    size_t o = ((size_t)y * w + x) * 3, o2 = ((size_t)(y + dy) * w + x + dx) * 3;
                    d += abs((int)A[o + 1] - (int)B[o2 + 1]) + abs((int)A[o] - (int)B[o2]);
                }
            if (d < rb || (d == rb && abs(dx - cx0) + abs(dy - cy0) < abs(rx - cx0) + abs(ry - cy0))) { rb = d; rx = dx; ry = dy; }
        }
    *sx = rx;
    *sy = ry;
    return 1;
}

/* Drawn subjects in frame i of a sequence. Three cues, no learned model:
 *  1. ink: line density (subject_map)
 *  2. motion: what still differs from the neighbouring frames of the same source after the
 *     camera's shift between them is taken out (characters move against their world)
 *  3. colour: the cores from 1 and 2 give a colour model of the subjects, the far-away rest
 *     of the frame one of the scenery; colours far likelier on the subjects, within reach of a
 *     core, join them, which fills the cel areas between the lines (a jacket, a wing) */
static void subject_map_seq(const uint8_t *frames, const int *src, int N, int i, int w, int h, float *out) {
    const size_t n = (size_t)w * h, per = n * 3;
    const uint8_t *F = frames + (size_t)i * per;
    const float sc = (float)h / 360.0f;
    float *core = b1u_xmalloc(sizeof(float) * n);
    subject_map(F, w, h, core);
    /* motion */
    float *res = NULL;
    if (src) {
        static const float lw[3] = {0.299f, 0.587f, 0.114f};
        for (int dj = -1; dj <= 1; dj += 2) {
            int j = i + dj;
            if (j < 0 || j >= N || src[j] != src[i]) continue;
            const uint8_t *G = frames + (size_t)j * per;
            int bdx, bdy;
            if (!shift_search(F, G, w, h, 10, 2, lw, &bdx, &bdy)) continue;
            float *r = b1u_xmalloc(sizeof(float) * n);
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    int sx = x + bdx, sy = y + bdy;
                    sx = sx < 0 ? 0 : sx >= w ? w - 1 : sx;
                    sy = sy < 0 ? 0 : sy >= h ? h - 1 : sy;
                    size_t o = ((size_t)y * w + x) * 3, o2 = ((size_t)sy * w + sx) * 3;
                    r[(size_t)y * w + x] = (abs((int)F[o] - G[o2]) + abs((int)F[o + 1] - G[o2 + 1]) + abs((int)F[o + 2] - G[o2 + 2])) / 255.0f;
                }
            if (!res) res = r;
            else {
                for (size_t k = 0; k < n; k++) res[k] = fminf(res[k], r[k]);
                free(r);
            }
        }
    }
    if (res) {
        box1(res, w, h, (int)(4 * sc + 0.5f) < 1 ? 1 : (int)(4 * sc + 0.5f), 2);
        float med = median_of(res, n), th = fmaxf(0.08f, 2.5f * med);
        for (size_t k = 0; k < n; k++) {
            float m = (res[k] - th) / 0.15f;
            m = m < 0 ? 0 : m > 1 ? 1 : m;
            if (m > core[k]) core[k] = m;
        }
        free(res);
    }
    /* colour model grown from the cores */
    enum { NB = 16 };
    float *hs = b1u_xcalloc(NB * NB * NB, sizeof(float)), *hb = b1u_xcalloc(NB * NB * NB, sizeof(float));
    float *near = b1u_xmalloc(sizeof(float) * n), *reach = b1u_xmalloc(sizeof(float) * n);
    for (size_t k = 0; k < n; k++) near[k] = reach[k] = core[k] > 0.5f ? 1.0f : 0.0f;
    box1(near, w, h, (int)(24 * sc + 0.5f), 2);
    box1(reach, w, h, (int)(40 * sc + 0.5f), 2);
    double ns = 0, nbg = 0;
    for (size_t k = 0; k < n; k++) {
        int bi = (F[k * 3] / 16) * NB * NB + (F[k * 3 + 1] / 16) * NB + F[k * 3 + 2] / 16;
        if (core[k] > 0.5f) { hs[bi] += 1; ns += 1; }
        else if (near[k] < 0.01f) { hb[bi] += 1; nbg += 1; }
    }
    if (ns >= 50 && nbg >= 50) {
        for (size_t k = 0; k < n; k++) {
            int bi = (F[k * 3] / 16) * NB * NB + (F[k * 3 + 1] / 16) * NB + F[k * 3 + 2] / 16;
            double ps = (hs[bi] + 0.5) / (ns + 0.5 * NB * NB * NB), pb = (hb[bi] + 0.5) / (nbg + 0.5 * NB * NB * NB);
            float lr = (float)(log2(ps / pb) / 3.0);
            lr = lr < 0 ? 0 : lr > 1 ? 1 : lr;
            float rc = reach[k] * 10.0f;
            out[k] = lr * (rc > 1 ? 1 : rc);
        }
        box1(out, w, h, (int)(3 * sc + 0.5f) < 1 ? 1 : (int)(3 * sc + 0.5f), 2);
        for (size_t k = 0; k < n; k++) out[k] = fminf(1.0f, out[k] * 1.4f);
    } else
        for (size_t k = 0; k < n; k++) out[k] = core[k];
    free(hs);
    free(hb);
    free(near);
    free(reach);
    free(core);
}

/* texture energy: luminance gradient magnitude, low-passed like the guide features */
static void energy(const uint8_t *img, int w, int h, int r, float *out) {
    const size_t n = (size_t)w * h;
    float *buf = b1u_xmalloc(sizeof(float) * 3 * n);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int xl = x > 0 ? x - 1 : 0, xr = x < w - 1 ? x + 1 : w - 1, yu = y > 0 ? y - 1 : 0, yd = y < h - 1 ? y + 1 : h - 1;
#define LUM(X, Y) (0.299f * img[((size_t)(Y) * w + (X)) * 3] + 0.587f * img[((size_t)(Y) * w + (X)) * 3 + 1] + 0.114f * img[((size_t)(Y) * w + (X)) * 3 + 2])
            float gx = LUM(xr, y) - LUM(xl, y), gy = LUM(x, yd) - LUM(x, yu);
#undef LUM
            size_t i = (size_t)y * w + x;
            buf[i * 3] = (fabsf(gx) + fabsf(gy)) * (1.0f / 255.0f);
            buf[i * 3 + 1] = buf[i * 3 + 2] = 0;
        }
    lowpass(buf, w, h, r);
    for (size_t i = 0; i < n; i++) out[i] = buf[i * 3];
    free(buf);
}

/* box-downsample a float map by 2^sh */
static void down_map(const float *src, int w, int h, int sh, float *dst, int dw, int dh) {
    int f = 1 << sh;
    for (int y = 0; y < dh; y++)
        for (int x = 0; x < dw; x++) {
            float acc = 0;
            int n = 0;
            for (int j = 0; j < f; j++)
                for (int i = 0; i < f; i++) {
                    int sx = x * f + i, sy = y * f + j;
                    if (sx >= w || sy >= h) continue;
                    acc += src[(size_t)sy * w + sx];
                    n++;
                }
            dst[(size_t)y * dw + x] = acc / (float)(n ? n : 1);
        }
}

/* write corpus band k at levels [lfrom, nlv) from a full-resolution image and subject map,
 * raw (unscaled); optional statistics accumulation */
typedef struct { double sum[MAXLV][3], sq[MAXLV][3], cnt[MAXLV], esum[MAXLV], esq[MAXLV]; } bstats;
static void write_slot(b1u_synth *s, int k, const uint8_t *full, const float *sfull, int lfrom, bstats *bs) {
    uint8_t *img = b1u_xmalloc((size_t)s->W * s->H * 3);
    float *f3 = b1u_xmalloc(sizeof(float) * 3 * (size_t)s->W * s->H), *smap = b1u_xmalloc(sizeof(float) * (size_t)s->W * s->H);
    for (int l = lfrom; l < s->nlv; l++) {
        slevel *L = &s->lv[l];
        const sgeo *g = &L->g;
        down_rgb(full, s->W, s->H, s->nlv - 1 - l, img, g->W, g->H);
        down_map(sfull, s->W, s->H, s->nlv - 1 - l, smap, g->W, g->H);
        for (int y = 0; y < g->H; y++)
            memcpy(L->f->planes[PL_SUBJ] + ((size_t)(k + 1) * g->Hp + y) * g->W, smap + (size_t)y * g->W, sizeof(float) * g->W);
        if (s->o.energy > 0) {
            energy(img, g->W, g->H, L->blur, smap);
            for (int y = 0; y < g->H; y++) {
                memcpy(L->f->planes[PL_ENE] + ((size_t)(k + 1) * g->Hp + y) * g->W, smap + (size_t)y * g->W, sizeof(float) * g->W);
                if (bs)
                    for (int x = 0; x < g->W; x++) {
                        bs->esum[l] += smap[(size_t)y * g->W + x];
                        bs->esq[l] += (double)smap[(size_t)y * g->W + x] * smap[(size_t)y * g->W + x];
                    }
            }
        }
        features(img, g->W, g->H, s->o.chroma, f3);
        lowpass(f3, g->W, g->H, L->blur);
        for (int y = 0; y < g->H; y++) {
            size_t row = ((size_t)(k + 1) * g->Hp + y) * g->W;
            for (int x = 0; x < g->W; x++) {
                size_t i = (size_t)y * g->W + x;
                for (int c = 0; c < 3; c++) {
                    L->f->planes[PL_COL + c][row + x] = img[i * 3 + c] * (1.0f / 255.0f);
                    L->f->planes[PL_FEA + c][row + x] = f3[i * 3 + c];
                    if (bs) {
                        bs->sum[l][c] += f3[i * 3 + c];
                        bs->sq[l][c] += (double)f3[i * 3 + c] * f3[i * 3 + c];
                    }
                }
            }
        }
        if (bs) bs->cnt[l] += (double)g->W * g->H;
    }
    free(img);
    free(f3);
    free(smap);
}

/* weight band k's features at level l with the stacked statistics (the guide is scaled to match) */
static void scale_slot(b1u_synth *s, int l, int k) {
    slevel *L = &s->lv[l];
    const float sw = sqrtf(s->o.structure);
    const size_t n = (size_t)L->g.W * L->g.H, off = (size_t)(k + 1) * L->g.Hp * L->g.W;
    for (int c = 0; c < 3; c++) {
        float *P = L->f->planes[PL_FEA + c] + off;
        for (size_t i = 0; i < n; i++) P[i] *= sw;
    }
    if (s->o.energy > 0) {
        const float ew = sqrtf(s->o.energy) / L->ees;
        float *P = L->f->planes[PL_ENE] + off;
        for (size_t i = 0; i < n; i++) P[i] = (P[i] - L->eem) * ew;
    }
}

/* the aligned corpus characters: band images and maps at full resolution, kept so the guide
 * can be composited with them */
static void align_slots(b1u_synth *s) {
    const size_t n = (size_t)s->W * s->H;
    for (int k = s->o.k - s->nsubj; k < s->o.k; k++) {
        if (!s->al_img[k]) {
            s->al_img[k] = b1u_xmalloc(n * 3);
            s->al_map[k] = b1u_xmalloc(sizeof(float) * n);
        }
        align_subject(s, &s->cand[s->slot_cand[k]], &s->gc[s->slot_gc[k]], s->al_img[k], s->al_map[k], s->W, s->H);
    }
}

static void stack_corpus(b1u_synth *s) {
    uint8_t *full = b1u_xmalloc((size_t)s->W * s->H * 3);
    float *sfull = b1u_xmalloc(sizeof(float) * (size_t)s->W * s->H);
    bstats *bs = b1u_xcalloc(1, sizeof *bs);
    align_slots(s);
    for (int k = 0; k < s->o.k; k++) {
        const int fi = s->chosen[k];
        const uint8_t *src = s->frames + (size_t)fi * s->cw * s->ch * 3;
        const size_t per = (size_t)s->cw * s->ch;
        if (k >= s->o.k - s->nsubj) {
            write_slot(s, k, s->al_img[k], s->al_map[k], 0, bs);
            continue;
        }
        if (s->cw == s->W && s->ch == s->H) memcpy(full, src, (size_t)s->W * s->H * 3);
        else cover_resize(src, s->cw, s->ch, 3, full, s->W, s->H);
        /* subject map through the same cover resize */
        uint8_t *m3 = b1u_xmalloc(per * 3), *o3 = b1u_xmalloc((size_t)s->W * s->H * 3);
        for (size_t j = 0; j < per; j++) m3[j * 3] = m3[j * 3 + 1] = m3[j * 3 + 2] = s->subj[(size_t)fi * per + j];
        cover_resize(m3, s->cw, s->ch, 3, o3, s->W, s->H);
        for (size_t j = 0; j < (size_t)s->W * s->H; j++) sfull[j] = o3[j * 3] * (1.0f / 255.0f);
        free(m3);
        free(o3);
        write_slot(s, k, full, sfull, 0, bs);
    }
    for (int l = 0; l < s->nlv; l++) {
        slevel *L = &s->lv[l];
        for (int c = 0; c < 3; c++) {
            double m = bs->sum[l][c] / bs->cnt[l];
            L->em[c] = (float)m;
            L->es[c] = (float)sqrt(fmax(1e-8, bs->sq[l][c] / bs->cnt[l] - m * m));
        }
        double em = bs->esum[l] / bs->cnt[l];
        L->eem = (float)em;
        L->ees = (float)sqrt(fmax(1e-10, bs->esq[l] / bs->cnt[l] - em * em));
        for (int k = 0; k < s->o.k; k++) scale_slot(s, l, k);
    }
    free(bs);
    free(full);
    free(sfull);
}

/* how far the picture moved between two frames (pixels, b relative to a): quarter-resolution
 * search, refined to the pixel */
static void image_shift(const uint8_t *A, const uint8_t *B, int w, int h, int *sx, int *sy) {
    static const float wt[3] = {1.0f, 2.0f, 1.0f};
    shift_search(A, B, w, h, 8, 1, wt, sx, sy);
}

/* push-pull fill: col holds colour premultiplied by weight wgt (0..1). Where the weight is
 * below 1, the colour is completed from coarser averages of the weighted image. On return
 * col holds plain colour everywhere. */
static void pushpull_fill(float *col, float *wgt, int w, int h) {
    if (w <= 1 && h <= 1) {
        if (wgt[0] > 0)
            for (int c = 0; c < 3; c++) col[c] /= wgt[0];
        return;
    }
    const int cw = (w + 1) / 2, chh = (h + 1) / 2;
    float *cc = b1u_xcalloc((size_t)cw * chh * 3, sizeof(float)), *cwt = b1u_xcalloc((size_t)cw * chh, sizeof(float));
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            size_t i = (size_t)y * w + x, k = (size_t)(y / 2) * cw + x / 2;
            cwt[k] += 0.25f * wgt[i];
            for (int c = 0; c < 3; c++) cc[k * 3 + c] += 0.25f * col[i * 3 + c];
        }
    for (size_t k = 0; k < (size_t)cw * chh; k++)
        if (cwt[k] > 1.0f) {
            for (int c = 0; c < 3; c++) cc[k * 3 + c] /= cwt[k];
            cwt[k] = 1.0f;
        }
    pushpull_fill(cc, cwt, cw, chh);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            size_t i = (size_t)y * w + x, k = (size_t)(y / 2) * cw + x / 2;
            float a = wgt[i] > 1 ? 1 : wgt[i];
            for (int c = 0; c < 3; c++) {
                float own = wgt[i] > 0 ? col[i * 3 + c] / wgt[i] : 0;
                col[i * 3 + c] = own * a + cc[k * 3 + c] * (1 - a);
            }
        }
    free(cc);
    free(cwt);
}

/* background plate: the world band the shot ranked first, without its own characters, laid
 * under the guide so the world copies coherently from a real background. It pans with the
 * guide's camera. */
static void make_plate(b1u_synth *s) {
    const size_t n = (size_t)s->W * s->H, per = (size_t)s->cw * s->ch;
    if (!s->plate) {
        s->plate = b1u_xmalloc(n * 3);
        s->plate_subj = b1u_xmalloc(sizeof(float) * n);
    }
    /* the cleanest of the shot's world bands: rank order, and as little subject as possible */
    int fi = s->chosen[0];
    double best = 1e30;
    for (int k = 0; k < s->o.k - s->nsubj; k++) {
        const uint8_t *m = s->subj + (size_t)s->chosen[k] * per;
        double cov = 0;
        for (size_t j = 0; j < per; j += 7) cov += m[j];
        cov /= 255.0 * (double)((per + 6) / 7);
        double sc = 0.05 * k + 3.0 * cov;
        if (sc < best) { best = sc; fi = s->chosen[k]; }
    }
    s->plate_frame = fi;
    const uint8_t *src = s->frames + (size_t)fi * per * 3;
    if (s->cw == s->W && s->ch == s->H) memcpy(s->plate, src, n * 3);
    else cover_resize(src, s->cw, s->ch, 3, s->plate, s->W, s->H);
    uint8_t *m3 = b1u_xmalloc(per * 3), *o3 = b1u_xmalloc(n * 3);
    for (size_t j = 0; j < per; j++) m3[j * 3] = m3[j * 3 + 1] = m3[j * 3 + 2] = s->subj[(size_t)fi * per + j];
    cover_resize(m3, s->cw, s->ch, 3, o3, s->W, s->H);
    for (size_t j = 0; j < n; j++) s->plate_subj[j] = o3[j * 3] * (1.0f / 255.0f);
    free(m3);
    free(o3);
    box1(s->plate_subj, s->W, s->H, (s->H + 45) / 90, 2); /* keep a margin around its characters */
    /* With --fill-holes (opt-in): a frame from a video clip had motion evidence for its masks
     * (its characters moved against their world), so its holes really are characters. Those
     * holes are filled by
     * continuing the background around them (push-pull), so neither the guide nor the shot's
     * starting picture carries B1U's own geometry there. A still's masks rest on ink alone and
     * can mark large false regions (outlined foliage); its holes are left to the guide weight.
     * The trade, measured on the fight benchmarks: flicker -21..25%, jumps 10-14 -> 1-2, patch
     * error -55%, coherence -1.1..1.3 points (also among atoms with drawn detail). Not a pure
     * improvement, so it is not the default. */
    const int video = (fi > 0 && s->src[fi - 1] == s->src[fi]) || (fi + 1 < s->N && s->src[fi + 1] == s->src[fi]);
    s->plate_filled = video && s->o.fill_holes;
    if (s->plate_filled) {
        float *wgt = b1u_xmalloc(sizeof(float) * n), *col = b1u_xmalloc(sizeof(float) * n * 3);
        for (size_t j = 0; j < n; j++) {
            float a = 1.0f - 3.0f * s->plate_subj[j];
            wgt[j] = a < 0 ? 0 : a;
            for (int c = 0; c < 3; c++) col[j * 3 + c] = s->plate[j * 3 + c] * wgt[j];
        }
        pushpull_fill(col, wgt, s->W, s->H);
        for (size_t j = 0; j < n * 3; j++) {
            float v = col[j];
            s->plate[j] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v + 0.5f);
        }
        free(wgt);
        free(col);
    }
    s->pox = s->poy = 0;
}

static void plate_under(const b1u_synth *s, uint8_t *g, float *wout, float *hole) {
    const int w = s->W, h = s->H;
    const float pw = s->plate_w;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int px = x + (int)lrintf(s->pox), py = y + (int)lrintf(s->poy);
            px = px < 0 ? 0 : px >= w ? w - 1 : px;
            py = py < 0 ? 0 : py >= h ? h - 1 : py;
            size_t i = (size_t)y * w + x, j = (size_t)py * w + px;
            float sj = s->plate_subj[j] * 3.0f;
            sj = sj > 1 ? 1 : sj;
            hole[i] = sj; /* the plate had a character here: no trustworthy guide below */
            float a = s->plate_filled ? pw : pw * (1.0f - sj); /* filled holes carry the plate */
            if (a <= 0) continue;
            for (int c = 0; c < 3; c++) g[i * 3 + c] = (uint8_t)(g[i * 3 + c] + (s->plate[j * 3 + c] - g[i * 3 + c]) * a + 0.5f);
            if (a > wout[i]) wout[i] = a;
        }
}

/* Composite the aligned corpus characters into the guide. B1U's figure decides where a
 * character stands and how large it is; the corpus character brings its own silhouette,
 * drawing and pose. Around each figure the guide becomes the aligned corpus frame (the
 * character and what was around it), feathered into B1U's world; the subject mask there is
 * the corpus character's own. */
static void composite_guide(const b1u_synth *s, const uint8_t *guide, const float *gsubj, uint8_t *gout, float *sout,
                            float *wout) {
    const int w = s->W, h = s->H;
    const size_t n = (size_t)w * h;
    memcpy(gout, guide, n * 3);
    memcpy(sout, gsubj, sizeof(float) * n);
    memset(wout, 0, sizeof(float) * n);
    for (int gi = 0; gi < s->ngc; gi++) {
        int k = -1;
        for (int q = s->o.k - s->nsubj; q < s->o.k; q++)
            if (s->slot_gc[q] == gi) { k = q; break; }
        if (k < 0 || s->gc[gi].lost) continue;
        const scomp *g = &s->gc[gi];
        float bw = g->x1 - g->x0, bh = g->y1 - g->y0;
        float ex = 0.35f * fmaxf(bw, 0.5f * bh), ey = 0.2f * bh;
        int x0 = (int)fmaxf(0, g->x0 - ex), x1 = (int)fminf((float)w, g->x1 + ex);
        int y0 = (int)fmaxf(0, g->y0 - ey), y1 = (int)fminf((float)h, g->y1 + ey);
        for (int y = y0; y < y1; y++)
            for (int x = x0; x < x1; x++) {
                size_t i = (size_t)y * w + x;
                float m = s->al_map[k][i];
                if (m > 1.5f) continue; /* outside the aligned source */
                /* feather: 1 over the figure's box, falling to 0 at the expanded edge */
                float fx = x < g->x0 ? (x - x0) / fmaxf(1, g->x0 - x0) : x >= g->x1 ? (x1 - 1 - x) / fmaxf(1, x1 - g->x1) : 1;
                float fy = y < g->y0 ? (y - y0) / fmaxf(1, g->y0 - y0) : y >= g->y1 ? (y1 - 1 - y) / fmaxf(1, y1 - g->y1) : 1;
                float fw = fminf(fx, fy);
                fw = fw < 0 ? 0 : fw > 1 ? 1 : fw;
                fw = fw * fw * (3 - 2 * fw);
                float wgt = fmaxf(m > 1 ? 1 : m, fw);
                for (int c = 0; c < 3; c++)
                    gout[i * 3 + c] = (uint8_t)(guide[i * 3 + c] + (s->al_img[k][i * 3 + c] - guide[i * 3 + c]) * wgt + 0.5f);
                sout[i] = sout[i] * (1 - fw) + (m > 1 ? 1 : m) * fw;
                if (wgt > wout[i]) wout[i] = wgt;
            }
    }
}

/* a cut between two consecutive corpus frames: their shot descriptors are far apart */
#define SRC_CUT 0.45
/* the most a slot's character may change in one step (silhouette, place, size) and still be
 * the same character moving; past it the slot holds its frame */
#define SLOT_TRACK 1.2
static int src_cut(const b1u_synth *s, int a, int b) {
    const float *u = s->desc + (size_t)a * DESC_N, *v = s->desc + (size_t)b * DESC_N;
    double d = 0;
    for (int q = 0; q < DESC_N; q++) d += (double)(u[q] - v[q]) * (u[q] - v[q]);
    if (getenv("B1U_SYNTH_DEBUG")) fprintf(stderr, "    cut? frames %d-%d distance %.4f\n", a, b, d);
    return d > SRC_CUT;
}

/* continuing a shot: B1U's figures have moved; find them again and re-place the corpus
 * characters on them (finest level only) */
static void follow_figures(b1u_synth *s, const uint8_t *guide, const float *gsubj) {
    if (!s->nsubj) return;
    scomp gc4[4];
    int ng = components(gsubj, guide, s->W, s->H, s->o.chroma, 0.003f, -1, gc4, 4);
    ng = group_figures(gc4, ng, gsubj, s->W, s->H);
    if (ng > MAXGC) ng = MAXGC;
    /* match each known figure to the nearest found one */
    for (int i = 0; i < s->ngc; i++) {
        float cx = 0.5f * (s->gc[i].x0 + s->gc[i].x1), cy = 0.5f * (s->gc[i].y0 + s->gc[i].y1), best = 1e30f;
        int bj = -1;
        for (int j = 0; j < ng; j++) {
            float dx = 0.5f * (gc4[j].x0 + gc4[j].x1) - cx, dy = 0.5f * (gc4[j].y0 + gc4[j].y1) - cy;
            if (dx * dx + dy * dy < best) { best = dx * dx + dy * dy; bj = j; }
        }
        /* a figure that is gone, or only "found" implausibly far away, is lost: its corpus
         * character is not composited (no ghost) until the figure is found again */
        float reach = 1.5f * fmaxf(s->gc[i].y1 - s->gc[i].y0, s->gc[i].x1 - s->gc[i].x0);
        if (bj < 0 || best > reach * reach) {
            s->gc[i].lost = 1;
            continue;
        }
        /* move and rescale the box smoothly (snap when the figure is found again); keep the
         * silhouette and colour of the shot */
        float a = s->gc[i].lost ? 1.0f : 0.6f;
        s->gc[i].lost = 0;
        s->gc[i].x0 += (gc4[bj].x0 - s->gc[i].x0) * a;
        s->gc[i].x1 += (gc4[bj].x1 - s->gc[i].x1) * a;
        s->gc[i].y0 += (gc4[bj].y0 - s->gc[i].y0) * a;
        s->gc[i].y1 += (gc4[bj].y1 - s->gc[i].y1) * a;
    }
    /* the corpus characters keep moving as they were drawn: each slot steps through the
     * following frames of its own clip at the corpus's sampling rate (ping-pong at the clip's
     * ends), tracking its character by silhouette and box */
    int step = (int)floorf((s->t_now - s->t_shot) / s->every + 1e-4f);
    for (int k = s->o.k - s->nsubj; k < s->o.k; k++) {
        const scomp *c0 = &s->cand[s->slot_cand0[k]];
        int f0 = c0->frame, src = s->src[f0], lo = f0, hi = f0;
        /* within its own shot of the clip: a cut in the source (the whole frame's layout
         * changes at once) ends the span, so the character never jumps to another shot */
        while (lo > 0 && s->src[lo - 1] == src && !src_cut(s, lo - 1, lo)) lo--;
        while (hi + 1 < s->N && s->src[hi + 1] == src && !src_cut(s, hi, hi + 1)) hi++;
        int span = hi - lo, target = f0;
        if (span > 0) {
            int ph = (f0 - lo + step) % (2 * span);
            if (ph < 0) ph += 2 * span;
            target = lo + (ph <= span ? ph : 2 * span - ph);
        }
        const scomp *cur = &s->cand[s->slot_cand[k]];
        if (cur->frame == target) continue;
        double best = 1e30;
        int bc = -1;
        for (int c = 0; c < s->ncand; c++) {
            const scomp *cd = &s->cand[c];
            if (cd->frame != target) continue;
            float dx = 0.5f * (cd->x0 + cd->x1 - cur->x0 - cur->x1), dy = 0.5f * (cd->y0 + cd->y1 - cur->y0 - cur->y1);
            double d = 2.0 * (1.0 - sil_iou(cd, cur)) + (dx * dx + dy * dy) / (double)(s->ch * s->ch) * 8.0 +
                       fabs(log((cd->y1 - cd->y0 + 1) / (cur->y1 - cur->y0 + 1)));
            if (d < best) { best = d; bc = c; }
        }
        if (bc >= 0 && best < SLOT_TRACK) {
            s->slot_cand[k] = bc;
            s->chosen[k] = target;
        }
    }
    align_slots(s);
    for (int k = s->o.k - s->nsubj; k < s->o.k; k++) {
        write_slot(s, k, s->al_img[k], s->al_map[k], s->nlv - 1, NULL);
        scale_slot(s, s->nlv - 1, k);
    }
}

/* the guide at one level, in the corpus's tonal language: luminance matched in mean and
 * spread, colour moved halfway (the shot's own light comes back in the final grade) */
static void load_guide(b1u_synth *s, int l, const uint8_t *guide, const float *gsubj, const float *cwgt, const float *gwmap,
                       int shot) {
    slevel *L = &s->lv[l];
    const sgeo *g = &L->g;
    const size_t n = (size_t)g->W * g->H;
    uint8_t *img = b1u_xmalloc(n * 3);
    float *gf = b1u_xmalloc(sizeof(float) * 3 * n);
    down_rgb(guide, s->W, s->H, s->nlv - 1 - l, img, g->W, g->H);
    features(img, g->W, g->H, s->o.chroma, gf);
    lowpass(gf, g->W, g->H, L->blur);
    double sum[3] = {0}, sq[3] = {0};
    for (size_t i = 0; i < n; i++)
        for (int c = 0; c < 3; c++) {
            sum[c] += gf[i * 3 + c];
            sq[c] += (double)gf[i * 3 + c] * gf[i * 3 + c];
        }
    float gm[3], gk[3], tm[3];
    for (int c = 0; c < 3; c++) {
        double m = sum[c] / (double)n, sd = sqrt(fmax(1e-8, sq[c] / (double)n - m * m));
        double r = L->es[c] / sd;
        if (c == 0) r = r < 0.33 ? 0.33 : r > 3.0 ? 3.0 : r;
        else r = r < 0.7 ? 0.7 : r > 1.5 ? 1.5 : r;
        gm[c] = (float)m;
        gk[c] = (float)r;
        tm[c] = c == 0 ? L->em[c] : (float)(0.5 * (m + L->em[c]));
    }
    const float sw = sqrtf(s->o.structure);
    float *cw = NULL;
    if (cwgt) {
        cw = b1u_xmalloc(sizeof(float) * n);
        down_map(cwgt, s->W, s->H, s->nlv - 1 - l, cw, g->W, g->H);
    }
    for (int y = 0; y < g->Hp; y++) {
        int sy = y < g->H ? y : g->H - 1;
        size_t row = (size_t)y * g->W;
        for (int x = 0; x < g->W; x++) {
            size_t i = (size_t)sy * g->W + x;
            for (int c = 0; c < 3; c++) {
                float tv = (gf[i * 3 + c] - gm[c]) * gk[c] + tm[c];
                /* composited corpus material is already in the corpus's language */
                if (cw) tv += (gf[i * 3 + c] - tv) * cw[i];
                L->f->planes[PL_FEA + c][row + x] = tv * sw;
                L->f->planes[PL_COL + c][row + x] = img[i * 3 + c] * (1.0f / 255.0f);
                if (shot && l == 0) L->f->planes[PL_OUT + c][row + x] = img[i * 3 + c] * (1.0f / 255.0f);
                else if (!shot && cw && cw[i] > 0) {
                    /* the character has moved to its next drawn pose: that is the target now */
                    float *po = &L->f->planes[PL_OUT + c][row + x];
                    *po += (img[i * 3 + c] * (1.0f / 255.0f) - *po) * cw[i];
                }
            }
        }
    }
    float *sm = b1u_xmalloc(sizeof(float) * n);
    if (s->o.energy > 0) {
        energy(img, g->W, g->H, L->blur, sm);
        double a = 0, q = 0;
        for (size_t i = 0; i < n; i++) {
            a += sm[i];
            q += (double)sm[i] * sm[i];
        }
        double m = a / n, sd = sqrt(fmax(1e-10, q / n - m * m));
        const float ew = sqrtf(s->o.energy);
        for (int y = 0; y < g->Hp; y++) {
            int sy = y < g->H ? y : g->H - 1;
            for (int x = 0; x < g->W; x++)
                L->f->planes[PL_ENE][(size_t)y * g->W + x] = (float)((sm[(size_t)sy * g->W + x] - m) / sd) * ew;
        }
    }
    down_map(gsubj, s->W, s->H, s->nlv - 1 - l, sm, g->W, g->H);
    for (int y = 0; y < g->Hp; y++) {
        int sy = y < g->H ? y : g->H - 1;
        memcpy(L->f->planes[PL_SUBJ] + (size_t)y * g->W, sm + (size_t)sy * g->W, sizeof(float) * g->W);
    }
    if (gwmap) down_map(gwmap, s->W, s->H, s->nlv - 1 - l, sm, g->W, g->H);
    for (int y = 0; y < g->Hp; y++) {
        int sy = y < g->H ? y : g->H - 1;
        float *row = L->f->planes[PL_GW] + (size_t)y * g->W;
        if (gwmap) memcpy(row, sm + (size_t)sy * g->W, sizeof(float) * g->W);
        else
            for (int x = 0; x < g->W; x++) row[x] = 1.0f;
    }
    /* preferred slot: the first slot aligned to the figure whose box holds the atom */
    const float scl = (float)g->W / (float)s->W;
    for (int y = 0; y < g->Hp; y++)
        for (int x = 0; x < g->W; x++) {
            float pref = -1.0f, bestd = 1e30f;
            for (int k = s->o.k - s->nsubj; k < s->o.k; k++) {
                const scomp *gc = &s->gc[s->slot_gc[k]];
                if (gc->lost) continue;
                float cx = 0.5f * (gc->x0 + gc->x1) * scl, cy = 0.5f * (gc->y0 + gc->y1) * scl;
                float hw = 0.5f * (gc->x1 - gc->x0) * scl + 2, hh = 0.5f * (gc->y1 - gc->y0) * scl + 2;
                float dx = fabsf(x + 0.5f - cx) / hw, dy = fabsf(y + 0.5f - cy) / hh;
                float d = dx > dy ? dx : dy;
                if (d < 1.0f && d < bestd) { bestd = d; pref = (float)k; }
            }
            L->f->planes[PL_PREF][(size_t)y * g->W + x] = pref;
        }
    free(sm);
    free(img);
    free(gf);
    free(cw);
}

/* carry a level's field and pixels up to the next finer level */
static void upsample_level(b1u_synth *s, int l) {
    slevel *A = &s->lv[l], *B = &s->lv[l + 1];
    const sgeo *ga = &A->g, *gb = &B->g;
    for (int y = 0; y < gb->Hp; y++) {
        int cy0 = y / 2 < ga->H ? y / 2 : ga->H - 1;
        for (int x = 0; x < gb->W; x++) {
            int cx0 = x / 2 < ga->W ? x / 2 : ga->W - 1;
            size_t ia = (size_t)cy0 * ga->W + cx0, ib = (size_t)y * gb->W + x;
            float k = A->f->planes[PL_NA][ia];
            float nx = A->f->planes[PL_NA + 1][ia] * 2 + (float)(x & 1);
            float ny = A->f->planes[PL_NA + 2][ia] * 2 + (float)(y & 1);
            nx = nx < MARGIN ? MARGIN : nx > gb->W - 1 - MARGIN ? (float)(gb->W - 1 - MARGIN) : nx;
            ny = ny < MARGIN ? MARGIN : ny > gb->H - 1 - MARGIN ? (float)(gb->H - 1 - MARGIN) : ny;
            B->f->planes[PL_NA][ib] = k;
            B->f->planes[PL_NA + 1][ib] = nx;
            B->f->planes[PL_NA + 2][ib] = ny;
            /* pixels: bilinear from the coarse vote, the texture target for the first round */
            float fx = (x + 0.5f) * 0.5f - 0.5f, fy = (y + 0.5f) * 0.5f - 0.5f;
            int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
            float ax = fx - x0, ay = fy - y0;
            int x1 = x0 + 1, y1 = y0 + 1;
            x0 = x0 < 0 ? 0 : x0 >= ga->W ? ga->W - 1 : x0;
            x1 = x1 < 0 ? 0 : x1 >= ga->W ? ga->W - 1 : x1;
            y0 = y0 < 0 ? 0 : y0 >= ga->H ? ga->H - 1 : y0;
            y1 = y1 < 0 ? 0 : y1 >= ga->H ? ga->H - 1 : y1;
            for (int c = 0; c < 3; c++) {
                const float *P = A->f->planes[PL_OUT + c];
                float v = (P[(size_t)y0 * ga->W + x0] * (1 - ax) + P[(size_t)y0 * ga->W + x1] * ax) * (1 - ay) +
                          (P[(size_t)y1 * ga->W + x0] * (1 - ax) + P[(size_t)y1 * ga->W + x1] * ax) * ay;
                B->f->planes[PL_OUT + c][ib] = v;
            }
        }
    }
}

/* B1U_SYNTH_DEBUG=prefix: write what the synthesiser saw and did at the finest level:
 * prefix-slots.png (each stacked corpus band, its subject map beside it), prefix-guide.png
 * (guide colour | guide subject), prefix-field.png (which corpus band each atom copies from,
 * and where: hue = band, brightness = source position) */
static void debug_dump(const b1u_synth *s, const char *prefix) {
    const slevel *F = &s->lv[s->nlv - 1];
    const sgeo *g = &F->g;
    const int W = g->W, H = g->H;
    b1u_buf pb;
    char fn[1024];
    uint8_t *im = b1u_xcalloc((size_t)W * 2 * H * (g->K + 1), 3);
    for (int k = -1; k < g->K; k++)
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                size_t src = ((size_t)(k + 1) * g->Hp + y) * W + x;
                size_t o = ((size_t)((k + 1) * H + y) * (W * 2) + x) * 3;
                for (int c = 0; c < 3; c++) {
                    float v = F->f->planes[(k < 0 ? PL_COL : PL_COL) + c][src];
                    im[o + c] = (uint8_t)(fminf(fmaxf(v, 0), 1) * 255.0f);
                }
                float m = F->f->planes[PL_SUBJ][src];
                uint8_t mv = (uint8_t)(fminf(fmaxf(m, 0), 1) * 255.0f);
                size_t o2 = o + (size_t)W * 3;
                im[o2] = mv;
                im[o2 + 1] = m > 1.5f ? 0 : mv;
                im[o2 + 2] = m > 1.5f ? 0 : mv; /* outside an aligned source: red */
                if (m > 1.5f) im[o2] = 160;
            }
    b1u_buf_init(&pb);
    b1u_png_encode(im, W * 2, H * (g->K + 1), 3, 1, NULL, 0, &pb);
    snprintf(fn, sizeof fn, "%s-slots.png", prefix);
    b1u_write_file(fn, pb.data, pb.len);
    b1u_buf_free(&pb);
    free(im);
    im = b1u_xcalloc((size_t)W * H, 3);
    static const float pal[16][3] = {{1, .3f, .3f}, {.3f, 1, .3f}, {.3f, .5f, 1}, {1, 1, .3f}, {1, .3f, 1}, {.3f, 1, 1},
                                     {1, .6f, .2f}, {.6f, .3f, 1}, {.5f, .5f, .5f}, {1, 1, 1}, {.2f, .6f, .2f}, {.6f, .2f, .2f},
                                     {.2f, .2f, .6f}, {.6f, .6f, .2f}, {.6f, .2f, .6f}, {.2f, .6f, .6f}};
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            size_t i = (size_t)y * W + x;
            int k = (int)F->f->planes[PL_NA][i];
            k = k < 0 ? 0 : k > 15 ? 15 : k;
            float br = 0.35f + 0.65f * (0.5f * F->f->planes[PL_NA + 1][i] / W + 0.5f * F->f->planes[PL_NA + 2][i] / H);
            for (int c = 0; c < 3; c++) im[i * 3 + c] = (uint8_t)(pal[k][c] * br * 255.0f);
        }
    b1u_buf_init(&pb);
    b1u_png_encode(im, W, H, 3, 1, NULL, 0, &pb);
    snprintf(fn, sizeof fn, "%s-field.png", prefix);
    b1u_write_file(fn, pb.data, pb.len);
    b1u_buf_free(&pb);
    free(im);
}

int b1u_synth_frame(b1u_synth *s, const uint8_t *guide, const float *subject, int w, int h, uint8_t *out, int cont,
                    char *err, size_t errn) {
    double t0 = b1u_now_ms();
    if (build(s, w, h, err, errn)) return -1;
    const size_t n = (size_t)w * h;
    int shot = !(cont && s->have_field), recut = 0;
    /* a cut in the guide (B1U's camera jumped) starts a new shot */
    {
        float th[64 * 36];
        for (int y = 0; y < 36; y++)
            for (int x = 0; x < 64; x++) {
                const uint8_t *p = guide + ((size_t)(y * h / 36) * w + (size_t)(x * w / 64)) * 3;
                th[y * 64 + x] = (0.299f * p[0] + 0.587f * p[1] + 0.114f * p[2]) / 255.0f;
            }
        if (!shot && s->have_thumb) {
            double d = 0;
            for (int i = 0; i < 64 * 36; i++) d += fabsf(th[i] - s->gthumb[i]);
            if (d / (64 * 36) > s->o.cut) shot = recut = 1;
        }
        memcpy(s->gthumb, th, sizeof th);
        s->have_thumb = 1;
        if (shot && !recut) s->t_shot = s->t_now;
    }
    float *gsubj = b1u_xmalloc(sizeof(float) * n);
    if (subject) memcpy(gsubj, subject, sizeof(float) * n);
    else subject_map(guide, w, h, gsubj);
    float *gf = b1u_xmalloc(sizeof(float) * 3 * n);
    features(guide, w, h, s->o.chroma, gf);
    uint8_t *gcomp = NULL;
    float *cwgt = NULL; /* where the guide already is corpus material (composited characters) */
    float *gwmap = NULL; /* per-atom guide weight (NULL: 1 everywhere) */
    if (shot) {
        float gd[DESC_N];
        descriptor(gf, w, h, gd);
        scomp gc4[4];
        int ng = components(gsubj, guide, w, h, s->o.chroma, 0.003f, -1, gc4, 4);
        ng = group_figures(gc4, ng, gsubj, w, h);
        if (ng > MAXGC) ng = MAXGC;
        if (recut) {
            /* a cut inside the same video: the same place, seen anew. Keep the world bands
             * and the plate; pick the characters again for the new framing (a close-up wants
             * a close-up drawing, not a magnified small one). */
            int keep[MAXK], nk = s->o.k - s->nsubj;
            memcpy(keep, s->chosen, sizeof keep);
            s->ngc = ng;
            memcpy(s->gc, gc4, sizeof(scomp) * (size_t)s->ngc);
            choose(s, gd);
            for (int k = 0; k < s->o.k - s->nsubj && k < nk; k++) s->chosen[k] = keep[k];
            stack_corpus(s);
            s->pox = s->poy = 0;
        } else {
            s->ngc = ng;
            memcpy(s->gc, gc4, sizeof(scomp) * (size_t)s->ngc);
            choose(s, gd);
            stack_corpus(s);
            /* auto (-1): a plate when the shot has characters, none for pure scenery */
            s->plate_w = s->o.plate >= 0 ? s->o.plate : (s->nsubj ? 0.8f : 0.0f);
            if (s->plate_w > 0) make_plate(s);
        }
    } else {
        follow_figures(s, guide, gsubj);
        if (s->plate_w > 0 && s->plate && s->prev_guide) {
            int dx, dy;
            image_shift(s->prev_guide, guide, w, h, &dx, &dy);
            s->pox += (float)dx;
            s->poy += (float)dy;
        }
    }
    if (s->plate_w > 0) {
        if (!s->prev_guide) s->prev_guide = b1u_xmalloc(n * 3);
        memcpy(s->prev_guide, guide, n * 3);
    }
    if (s->nsubj || (s->plate_w > 0 && s->plate)) {
        /* the guide asks for the corpus characters themselves */
        gcomp = b1u_xmalloc(n * 3);
        float *sc2 = b1u_xmalloc(sizeof(float) * n);
        cwgt = b1u_xmalloc(sizeof(float) * n);
        composite_guide(s, guide, gsubj, gcomp, sc2, cwgt);
        if (s->plate_w > 0 && s->plate) {
            /* the plate goes under the characters: composite again over the plated guide */
            float *w2 = b1u_xcalloc(n, sizeof(float));
            uint8_t *pg = b1u_xmalloc(n * 3);
            memcpy(pg, guide, n * 3);
            float *hole = b1u_xcalloc(n, sizeof(float));
            plate_under(s, pg, w2, hole);
            composite_guide(s, pg, gsubj, gcomp, sc2, cwgt);
            /* guide weight: plate holes not covered by a composited character are filled from
             * the corpus by coherence rather than steered by B1U's flat geometry */
            gwmap = b1u_xmalloc(sizeof(float) * n);
            for (size_t i = 0; i < n; i++) gwmap[i] = 1.0f - 0.85f * hole[i] * (1.0f - cwgt[i]);
            free(hole);
            for (size_t i = 0; i < n; i++) cwgt[i] = fmaxf(cwgt[i], w2[i]);
            free(pg);
            free(w2);
        }
        memcpy(gsubj, sc2, sizeof(float) * n);
        free(sc2);
        guide = gcomp;
        features(guide, w, h, s->o.chroma, gf);
    }
    uint64_t ops = 0;
    int first = shot ? 0 : s->nlv - 1;
    for (int l = first; l < s->nlv; l++) {
        slevel *L = &s->lv[l];
        load_guide(s, l, guide, gsubj, cwgt, gwmap, shot);
        L->f->uniforms[B1U_U_FRAME] = (float)(shot ? 0 : s->last_frame + 1);
        L->f->uniforms[U_SUBJ_SLOT] = s->nsubj ? (float)(s->o.k - s->nsubj) : 1e6f;
        L->f->uniforms[B1U_U_WIDTH] = (float)L->g.W;
        L->f->uniforms[B1U_U_HEIGHT] = (float)L->g.H;
        const b1u_program *p = (!shot && l == s->nlv - 1) ? &L->p_cont : &L->p_main;
        if (b1u_fabric_run(L->f, p, err, errn)) {
            free(gsubj);
            free(gf);
            free(gcomp);
            free(cwgt);
            free(gwmap);
            return -1;
        }
        ops += L->f->stat_lane_ops;
        if (l + 1 < s->nlv) upsample_level(s, l);
    }
    free(gsubj);
    s->st.lane_ops = ops;
    /* read the output region of the finest level */
    const slevel *F = &s->lv[s->nlv - 1];
    double esum = 0;
    long coh = 0;
    const float *E = F->f->planes[PL_ERR];
    const float *NK = F->f->planes[PL_NA], *NX = F->f->planes[PL_NA + 1], *NY = F->f->planes[PL_NA + 2];
    /* grade: the corpus pixels keep their drawing, the shot takes the guide's light. Per
     * channel in the opponent space the match uses, mean and spread move toward the guide's. */
    double om[3] = {0}, os[3] = {0}, gm[3] = {0}, gs[3] = {0};
    const float ch = s->o.chroma;
    for (size_t i = 0; i < n; i++) {
        float r = F->f->planes[PL_OUT][i], g = F->f->planes[PL_OUT + 1][i], bb = F->f->planes[PL_OUT + 2][i];
        float o3[3] = {0.299f * r + 0.587f * g + 0.114f * bb, ch * (r - g), ch * (0.5f * (r + g) - bb)};
        for (int c = 0; c < 3; c++) {
            om[c] += o3[c];
            os[c] += (double)o3[c] * o3[c];
            gm[c] += gf[i * 3 + c];
            gs[c] += (double)gf[i * 3 + c] * gf[i * 3 + c];
        }
    }
    float ga[3], gb[3]; /* o' = o * ga + gb */
    for (int c = 0; c < 3; c++) {
        double mo = om[c] / n, so = sqrt(fmax(1e-8, os[c] / n - mo * mo));
        double mg = gm[c] / n, sg = sqrt(fmax(1e-8, gs[c] / n - mg * mg));
        double st = so + (sg - so) * s->o.grade, mt = mo + (mg - mo) * s->o.grade;
        double a = st / so;
        a = a < 0.5 ? 0.5 : a > 2.0 ? 2.0 : a;
        ga[c] = (float)a;
        gb[c] = (float)(mt - mo * a);
    }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            size_t i = (size_t)y * w + x;
            float r = F->f->planes[PL_OUT][i], g = F->f->planes[PL_OUT + 1][i], bb = F->f->planes[PL_OUT + 2][i];
            float L = (0.299f * r + 0.587f * g + 0.114f * bb) * ga[0] + gb[0];
            float A = (ch * (r - g) * ga[1] + gb[1]) / ch, B = (ch * (0.5f * (r + g) - bb) * ga[2] + gb[2]) / ch;
            float gg = L - 0.356f * A + 0.114f * B;
            float rgb[3] = {gg + A, gg, gg + 0.5f * A - B};
            for (int c = 0; c < 3; c++) {
                float v = rgb[c] * 255.0f + 0.5f;
                out[i * 3 + c] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
            }
            esum += E[i];
            if (x + 1 < w && NK[i] == NK[i + 1] && NX[i] + 1 == NX[i + 1] && NY[i] == NY[i + 1]) coh++;
        }
    s->have_field = 1;
    s->st.k = s->o.k;
    for (int k = 0; k < s->o.k; k++) s->st.chosen[k] = s->chosen[k];
    s->st.mean_err = esum / (double)n;
    s->st.coherence = (double)coh / (double)n;
    /* the same, only where the output has drawn detail (luminance gradient above the frame's
     * median): in smooth regions any source looks alike, so fragmentation there is invisible */
    {
        float *gr = b1u_xmalloc(sizeof(float) * n);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                size_t i = (size_t)y * w + x;
                int xr = x + 1 < w ? x + 1 : x, yd = y + 1 < h ? y + 1 : y;
#define LU(j) (0.299f * out[(j) * 3] + 0.587f * out[(j) * 3 + 1] + 0.114f * out[(j) * 3 + 2])
                gr[i] = fabsf(LU((size_t)y * w + xr) - LU(i)) + fabsf(LU((size_t)yd * w + x) - LU(i));
#undef LU
            }
        /* median of the gradients (they span 0..510 in 8-bit steps) */
        uint32_t hist[512] = {0};
        for (size_t i = 0; i < n; i++) hist[(int)fminf(gr[i], 511.0f)]++;
        size_t acc = 0;
        int mbin = 0;
        while (mbin < 511 && (acc += hist[mbin]) < n / 2) mbin++;
        long nd = 0, cd = 0;
        for (int y = 0; y < h; y++)
            for (int x = 0; x + 1 < w; x++) {
                size_t i = (size_t)y * w + x;
                if (gr[i] <= (float)mbin) continue;
                nd++;
                cd += NK[i] == NK[i + 1] && NX[i] + 1 == NX[i + 1] && NY[i] == NY[i + 1];
            }
        s->st.coherence_detail = nd ? (double)cd / (double)nd : 0.0;
        free(gr);
    }
    s->st.levels = s->nlv;
    s->st.nsubj = s->nsubj;
    s->st.ms = b1u_now_ms() - t0;
    free(gf);
    free(gcomp);
    free(cwgt);
    free(gwmap);
    const char *dbg = getenv("B1U_SYNTH_DEBUG");
    if (dbg && *dbg) debug_dump(s, dbg);
    return 0;
}

int b1u_synth_post(void *user, uint8_t *rgb, const float *subject, int w, int h, float t, int frame, char *err, size_t errn) {
    b1u_synth *s = user;
    int cont = s->have_field && frame == s->last_frame + 1;
    b1u_synth_set_time(s, t);
    if (!cont) s->t_shot = t;
    int rc = b1u_synth_frame(s, rgb, subject, w, h, rgb, cont, err, errn);
    s->last_frame = frame;
    return rc;
}

void b1u_synth_get_stats(const b1u_synth *s, b1u_synth_stats *st) { *st = s->st; }

void b1u_synth_set_time(b1u_synth *s, float t) { s->t_now = t; }

b1u_synth *b1u_synth_share(const b1u_synth *proto) {
    b1u_synth *s = b1u_xmalloc(sizeof *s);
    *s = *proto;
    s->shared = 1;
    s->built = 0;
    memset(s->al_img, 0, sizeof s->al_img);
    memset(s->al_map, 0, sizeof s->al_map);
    s->plate = NULL;
    s->plate_subj = NULL;
    s->prev_guide = NULL;
    s->have_field = 0;
    s->last_frame = -2;
    memset(s->lv, 0, sizeof s->lv);
    memset(&s->st, 0, sizeof s->st);
    s->tscene = b1u_xmalloc(sizeof(float) * (size_t)s->N);
    s->tsubj = b1u_xmalloc(sizeof(float) * (size_t)s->N);
    memcpy(s->tscene, proto->tscene, sizeof(float) * (size_t)s->N);
    memcpy(s->tsubj, proto->tsubj, sizeof(float) * (size_t)s->N);
    return s;
}

void b1u_synth_set_seed(b1u_synth *s, uint64_t seed) {
    if (s->o.seed == seed) return;
    s->o.seed = seed;
    unbuild(s); /* the programs and fabrics carry the seed */
}

void b1u_synth_free_void(void *s) { b1u_synth_free(s); }

void b1u_synth_free(b1u_synth *s) {
    if (!s) return;
    unbuild(s);
    if (s->shared) {
        free(s->tscene);
        free(s->tsubj);
        free(s);
        return;
    }
    free(s->subj);
    free(s->cand);
    free(s->src);
    free(s->tscene);
    free(s->tsubj);
    for (int i = 0; i < s->nsrc; i++) free(s->tags[i]);
    free(s->tags);
    free(s->frames);
    free(s->desc);
    free(s);
}

void b1u_synth_subject_map(const uint8_t *frames, const int *src, int n, int i, int w, int h, float *out) {
    subject_map_seq(frames, src, n, i, w, h, out);
}

/* ================================================================== captions */

/* normalised caption token: lowercase letters, a plural s dropped */
static int next_token(const char **p, char *tok, size_t n) {
    const char *q = *p;
    while (*q && !isalpha((unsigned char)*q)) q++;
    if (!*q) { *p = q; return 0; }
    size_t k = 0;
    while (*q && (isalpha((unsigned char)*q) || *q == '-')) {
        if (k + 1 < n && *q != '-') tok[k++] = (char)tolower((unsigned char)*q);
        q++;
    }
    tok[k] = 0;
    if (k > 3 && tok[k - 1] == 's' && tok[k - 2] != 's') tok[k - 1] = 0;
    *p = q;
    return 1;
}

static int caption_has(const char *caption, const char *tok) {
    char t[64];
    const char *p = caption;
    while (next_token(&p, t, sizeof t))
        if (!strcmp(t, tok)) return 1;
    return 0;
}

/* how much a prompt word speaks about the world (scene) and about a character (subject), by
 * B1U's own lexicon; unknown words lean to the character, mood and size words to neither */
static void word_class(const char *tok, float *wscene, float *wsubj) {
    const b1u_lex *l = b1u_lex_find(tok);
    if (!l) {
        char t2[66];
        snprintf(t2, sizeof t2, "%ss", tok);
        l = b1u_lex_find(t2);
    }
    *wscene = *wsubj = 0;
    if (!l) { *wscene = 0.25f; *wsubj = 0.5f; return; }
    switch (l->cat) {
    case L_PERSON: case L_TRAIT: case L_FIGHT: case L_ACTION: *wsubj = 1; break;
    case L_COLOR: *wsubj = 1; *wscene = 0.25f; break;
    case L_COMP: case L_TER: case L_WORLD: case L_SKY: case L_WATER: case L_WX: case L_FOG: case L_CLOUD: case L_SNOW:
    case L_SPACE: case L_SHAPE: case L_MAT: case L_PAINT: *wscene = 1; break;
    default: break;
    }
}

void b1u_synth_set_prompt(b1u_synth *s, const char *prompt) {
    for (int i = 0; i < s->N; i++) s->tscene[i] = s->tsubj[i] = 0;
    if (!prompt || !s->nsrc) return;
    char tok[64];
    const char *p = prompt;
    char seen[64][64];
    int ns = 0;
    while (next_token(&p, tok, sizeof tok)) {
        if (strlen(tok) < 3) continue;
        int dup = 0;
        for (int j = 0; j < ns; j++) dup |= !strcmp(seen[j], tok);
        if (dup || ns >= 64) continue;
        strcpy(seen[ns++], tok);
        const b1u_lex *l = b1u_lex_find(tok);
        if (l && l->cat == L_STOP) continue;
        float ws, wj;
        word_class(tok, &ws, &wj);
        if (ws <= 0 && wj <= 0) continue;
        for (int i = 0; i < s->N; i++) {
            int si = s->src[i];
            if (si < 0 || si >= s->nsrc || !s->tags[si] || !caption_has(s->tags[si], tok)) continue;
            s->tsubj[i] += wj;
            s->tscene[i] += ws;
        }
    }
}

/* ================================================================== learning */

static const char *ext_of(const char *p) {
    const char *d = strrchr(p, '.');
    return d ? d + 1 : "";
}

static int ieq(const char *a, const char *b) {
    for (; *a && *b; a++, b++)
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    return *a == *b;
}

static const char *base_of(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

/* single-quote a path for /bin/sh */
static void shq(const char *in, char *out, size_t n) {
    size_t o = 0;
    if (o + 1 < n) out[o++] = '\'';
    for (; *in && o + 5 < n; in++) {
        if (*in == '\'') {
            memcpy(out + o, "'\\''", 4);
            o += 4;
        } else out[o++] = *in;
    }
    if (o + 1 < n) out[o++] = '\'';
    out[o] = 0;
}

typedef struct {
    uint8_t *px;
    int32_t *src;
    int n, cap;
    size_t fsz;
} fbuf;

static int near_dup(const fbuf *fb, const uint8_t *img, int from) {
    if (fb->n <= from) return 0;
    const uint8_t *prev = fb->px + (size_t)(fb->n - 1) * fb->fsz;
    double d = 0;
    size_t cnt = 0;
    for (size_t i = 0; i < fb->fsz; i += 97, cnt++) d += abs((int)img[i] - (int)prev[i]);
    return d / (double)(cnt ? cnt : 1) < 2.5;
}

/* append a frame; -1 when memory runs out (the buffer stays valid with what it had) */
static int push(fbuf *fb, const uint8_t *img, int file, int ms) {
    if (fb->n == fb->cap) {
        int cap = fb->cap ? fb->cap * 2 : 64;
        uint8_t *px = realloc(fb->px, fb->fsz * (size_t)cap);
        if (!px) return -1;
        fb->px = px;
        int32_t *sr = realloc(fb->src, sizeof(int32_t) * 2 * (size_t)cap);
        if (!sr) return -1;
        fb->src = sr;
        fb->cap = cap;
    }
    memcpy(fb->px + (size_t)fb->n * fb->fsz, img, fb->fsz);
    fb->src[fb->n * 2] = file;
    fb->src[fb->n * 2 + 1] = ms;
    fb->n++;
    return 0;
}

int b1u_corpus_learn(const char *const *paths, const char *const *tags, int npaths, int w, int h, float every,
                     int max_frames, b1u_tpack *out, char *err, size_t errn) {
    if (w < 16 || h < 16 || w > 4096 || h > 4096) {
        snprintf(err, errn, "learn: bad corpus size %dx%d", w, h);
        return -1;
    }
    if (every <= 0) every = 0.5f;
    if (max_frames <= 0) max_frames = 100000;
    fbuf fb = {0};
    fb.fsz = (size_t)w * h * 3;
    uint8_t *img = b1u_xmalloc(fb.fsz);
    b1u_buf names;
    b1u_buf_init(&names);
    for (int fi = 0; fi < npaths && fb.n < max_frames; fi++) {
        const char *p = paths[fi];
        const char *e = ext_of(p);
        int from = fb.n;
        if (ieq(e, "png")) {
            size_t len;
            uint8_t *data = b1u_read_file(p, &len);
            if (!data) {
                snprintf(err, errn, "learn: cannot read %s", p);
                goto fail;
            }
            uint8_t *rgba = NULL;
            int iw, ih;
            int rc = b1u_png_decode(data, len, &rgba, &iw, &ih);
            free(data);
            if (rc) {
                snprintf(err, errn, "learn: cannot decode PNG %s", p);
                goto fail;
            }
            cover_resize(rgba, iw, ih, 4, img, w, h);
            free(rgba);
            if (push(&fb, img, fi, 0)) {
                snprintf(err, errn, "learn: out of memory after %d frames", fb.n);
                goto fail;
            }
        } else {
            int still = ieq(e, "jpg") || ieq(e, "jpeg") || ieq(e, "webp") || ieq(e, "bmp");
            char q[4200], cmd[4600];
            shq(p, q, sizeof q);
            if (still)
                snprintf(cmd, sizeof cmd,
                         "ffmpeg -nostdin -v error -i %s -frames:v 1 -vf \"scale=%d:%d:force_original_aspect_ratio=increase:flags=bicubic,crop=%d:%d\" -f rawvideo -pix_fmt rgb24 -",
                         q, w, h, w, h);
            else
                snprintf(cmd, sizeof cmd,
                         "ffmpeg -nostdin -v error -i %s -vf \"fps=%.6g,scale=%d:%d:force_original_aspect_ratio=increase:flags=bicubic,crop=%d:%d\" -f rawvideo -pix_fmt rgb24 -",
                         q, 1.0 / every, w, h, w, h);
            FILE *pp = popen(cmd, "r");
            if (!pp) {
                snprintf(err, errn, "learn: cannot start ffmpeg for %s", p);
                goto fail;
            }
            int idx = 0, got = 0;
            while (fread(img, 1, fb.fsz, pp) == fb.fsz) {
                got++;
                if (fb.n < max_frames && !near_dup(&fb, img, from) && push(&fb, img, fi, (int)lrint(idx * every * 1000.0))) {
                    pclose(pp);
                    snprintf(err, errn, "learn: out of memory after %d frames", fb.n);
                    goto fail;
                }
                idx++;
            }
            int st = pclose(pp);
            if (!got) {
                snprintf(err, errn, "learn: no frames decoded from %s (ffmpeg status %d)", p, st);
                goto fail;
            }
        }
        b1u_buf_printf(&names, "%s%s", fi ? "," : "", base_of(p));
    }
    if (fb.n == 0) {
        snprintf(err, errn, "learn: no frames");
        goto fail;
    }
    {
        uint32_t sh[4] = {(uint32_t)fb.n, (uint32_t)h, (uint32_t)w, 3};
        b1u_tensor *t = b1u_tpack_add(out, "frames", B1U_DT_U8, 4, sh);
        t->qscale = 1.0f / 255.0f;
        t->qzero = 0.0f;
        memcpy(t->data, fb.px, fb.fsz * (size_t)fb.n);
        snprintf(t->meta, sizeof t->meta, "layout=NHWC\ncolor=sRGB8\n");
        uint32_t s2[2] = {(uint32_t)fb.n, 2};
        b1u_tensor *ts = b1u_tpack_add(out, "source", B1U_DT_I32, 2, s2);
        memcpy(ts->data, fb.src, sizeof(int32_t) * 2 * (size_t)fb.n);
        snprintf(ts->meta, sizeof ts->meta, "columns=file,ms\n");
        char tmp[64];
        b1u_tpack_meta(out, "generator", "b1u learn");
        b1u_tpack_meta(out, "kind", "corpus");
        b1u_buf_u8(&names, 0);
        b1u_tpack_meta(out, "sources", (const char *)names.data);
        snprintf(tmp, sizeof tmp, "%dx%d", w, h);
        b1u_tpack_meta(out, "size", tmp);
        snprintf(tmp, sizeof tmp, "%.6g", (double)every);
        b1u_tpack_meta(out, "every_sec", tmp);
        snprintf(tmp, sizeof tmp, "%d", fb.n);
        b1u_tpack_meta(out, "frames", tmp);
        for (int i = 0; i < npaths; i++)
            if (tags && tags[i] && tags[i][0]) {
                char key[32];
                snprintf(key, sizeof key, "tags.%d", i);
                b1u_tpack_meta(out, key, tags[i]);
            }
        /* drawn-subject maps: where each frame's inked characters and creatures are */
        uint32_t s3[3] = {(uint32_t)fb.n, (uint32_t)h, (uint32_t)w};
        b1u_tensor *tm = b1u_tpack_add(out, "subject", B1U_DT_U8, 3, s3);
        tm->qscale = 1.0f / 255.0f;
        tm->qzero = 0.0f;
        snprintf(tm->meta, sizeof tm->meta, "layout=NHW\nmeaning=0 scenery .. 1 drawn subject (ink + motion + colour model)\n");
        float *sm = b1u_xmalloc(sizeof(float) * (size_t)w * h);
        int *srcs = b1u_xmalloc(sizeof(int) * (size_t)fb.n);
        for (int i = 0; i < fb.n; i++) srcs[i] = fb.src[i * 2];
        for (int i = 0; i < fb.n; i++) {
            subject_map_seq(fb.px, srcs, fb.n, i, w, h, sm);
            for (size_t j = 0; j < (size_t)w * h; j++) ((uint8_t *)tm->data)[(size_t)i * w * h + j] = (uint8_t)(sm[j] * 255.0f + 0.5f);
        }
        free(srcs);
        free(sm);
    }
    free(img);
    free(fb.px);
    free(fb.src);
    b1u_buf_free(&names);
    return 0;
fail:
    free(img);
    free(fb.px);
    free(fb.src);
    b1u_buf_free(&names);
    return -1;
}
