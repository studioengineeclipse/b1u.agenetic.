/*
 * B1U PAINT — dense 2.5D analytic painter.
 *
 * Every atom shoots one exact ray against analytic primitives (ground plane, vertical
 * cylinders, axis-aligned boxes, interior planes), so all texture sits in correct
 * perspective, then spends its budget on procedural micro-detail: multi-scale leaf
 * clusters, bark fissures, moss, ivy, masonry, path stones with mortar and cracks,
 * grass blades, flower clusters, dappled light through the canopy, cast shadows, haze,
 * god rays, floating pollen, floor reflections (interiors). A neighbour-reading post pass
 * adds bloom, chromatic fringe, screen-tone halftone, grain, grading and letterbox.
 *
 * Pass 1 writes: planes 4-6 colour, 7 depth, 9 luminance, 13 foreground occlusion.
 * Pass 2 writes: planes 0-2 display colour.
 */
#include "b1u/scene.h"
#include "b1u/choreo.h"
#include "../render/cg.h"

#include <stdlib.h>
#include <string.h>

/* paint uniforms */
enum { PU_FOCAL = B1U_U_P0, PU_HZ, PU_WIND, PU_SUNSX, PU_SUNSY, PU_FLICK };

typedef struct { float x, z, r, h; int ivy; } ptrunk;
typedef struct { float x0, x1, y0, y1, z0, z1; int moss; } pbox;
/* a straight limb: base point, unit axis, length, radius; the trunk it grows from */
typedef struct { float c[3], a[3], len, r; int tr; } plimb;

typedef struct {
    float sky_top[3], sky_hor[3], sun[3], amb[3], shadow[3], haze[3];
    float leaf_dark[3], leaf_mid[3], leaf_hi[3], leaf_far[3];
    float grass_dark[3], grass_mid[3], grass_hi[3];
    float stone[3], stone_dark[3], moss[3], bark[3], bark_dark[3], soil[3];
    float flowers[4][3];
    float hi_tint[3], lo_tint[3];
    float exposure;
    float leaf_light; /* shifts foliage toward its lit tones (0 = as modelled) */
    int night;
} palette;

/* corridor template parameters (named corr.* in the registry) */
typedef struct {
    float sun[3], ambient[3], bounce[3], sun_slope[2];
    float wall[3], wainscot[3], window_wall[3], floor_a[3], floor_b[3], door[3], curtain[3];
    float sky_hor[3], sky_top[3], tree[3], tree_rim[3];
    float shaft[4], haze[4], motes, gloss, floor_tile, tile[3];
    float left_glass; /* 1 = the left wall is glazed too (an open walkway's shaded side) */
} cparams;

/* post-pass grading parameters (post.*), shared by every template */
typedef struct {
    float bloom, saturation, grain, halftone, vignette, fringe;
    float letterbox; /* 1 = black bars top and bottom (off by default: the references have none) */
} postp;

typedef struct {
    const b1u_scene *s;
    b1u_pb *b;
    palette pal;
    cparams cp;
    postp pp;
    ptrunk tr[12];
    int ntr;
    plimb lb[24];
    int nlb;
    pbox bx[28];
    int nbx;
    pbox wl[8];        /* each low wall's whole outline (its blocks are in bx) */
    int nwl;
    float L[3];        /* direction to the sun (world) */
    float path_phase;
    uint64_t seed;
    /* ray registers */
    int sx, sy;
    V3 rd;
    V3 ro;
} pctx;

#define C(v) cg_c(b, (v))
#define DBG(name) do { if (getenv("B1U_DEBUG_REGS")) fprintf(stderr, "paint %-14s pc %5d live %2d\n", name, b->p->ncode, __builtin_popcountll(b->regs_used)); } while (0)
/* self-contained code blocks release every temporary (including inline ones) on exit */
#define SCOPE_BEGIN uint64_t scope_save__ = b->regs_used;
#define SCOPE_END b->regs_used = scope_save__;
#define FREE(...) do { int _r[] = {__VA_ARGS__}; for (size_t _i = 0; _i < sizeof _r / sizeof _r[0]; _i++) cg_f(b, _r[_i]); } while (0)

static V3 K3(b1u_pb *b, const float *c) { return v3c(b, c[0], c[1], c[2]); }
static void s3(float *d, float r, float g, float bb) { d[0] = r; d[1] = g; d[2] = bb; }

/* ------------------------------------------------------------------ palettes */

static void make_palette(palette *p, const b1u_scene *s, uint64_t seed) {
    memset(p, 0, sizeof *p);
    p->exposure = 1.0f;
    int sky = s->sky;
    /* day: anime summer forest — teal shadows, warm light, saturated greens */
    s3(p->sky_top, 0.397f, 0.820f, 1.000f); s3(p->sky_hor, 0.897f, 1.000f, 1.000f);
    s3(p->sun, 1.000f, 1.000f, 0.989f); s3(p->amb, 0.258f, 0.381f, 0.405f); s3(p->shadow, 0.136f, 0.272f, 0.391f);
    s3(p->haze, 0.618f, 0.922f, 0.967f);
    s3(p->leaf_dark, 0.061f, 0.335f, 0.365f); s3(p->leaf_mid, 0.209f, 0.459f, 0.316f); s3(p->leaf_hi, 0.513f, 0.684f, 0.326f);
    s3(p->leaf_far, 0.450f, 0.700f, 0.590f);
    s3(p->grass_dark, 0.100f, 0.300f, 0.200f); s3(p->grass_mid, 0.497f, 0.793f, 0.614f); s3(p->grass_hi, 0.780f, 0.920f, 0.440f);
    s3(p->stone, 1.016f, 0.943f, 0.778f); s3(p->stone_dark, 0.46f, 0.46f, 0.40f); s3(p->moss, 0.40f, 0.58f, 0.18f);
    s3(p->bark, 0.58f, 0.44f, 0.30f); s3(p->bark_dark, 0.17f, 0.12f, 0.09f); s3(p->soil, 0.28f, 0.24f, 0.17f);
    s3(p->flowers[0], 1.0f, 0.45f, 0.55f); s3(p->flowers[1], 0.98f, 0.62f, 0.78f);
    s3(p->flowers[2], 0.95f, 0.95f, 0.88f); s3(p->flowers[3], 0.62f, 0.48f, 0.92f);
    s3(p->hi_tint, 1.0f, 0.97f, 0.88f); s3(p->lo_tint, 0.10f, 0.30f, 0.36f);
    if (sky == B1U_SKY_SUNSET || sky == B1U_SKY_DAWN) {
        s3(p->sky_top, 0.36f, 0.40f, 0.72f); s3(p->sky_hor, 1.0f, 0.74f, 0.52f);
        s3(p->sun, 1.0f, 0.70f, 0.42f); s3(p->amb, 0.48f, 0.40f, 0.58f); s3(p->shadow, 0.26f, 0.20f, 0.40f);
        s3(p->haze, 0.98f, 0.70f, 0.56f);
        s3(p->leaf_hi, 0.95f, 0.72f, 0.32f); s3(p->leaf_far, 0.70f, 0.52f, 0.58f); s3(p->grass_hi, 0.98f, 0.78f, 0.42f);
        s3(p->hi_tint, 1.0f, 0.86f, 0.70f); s3(p->lo_tint, 0.26f, 0.16f, 0.38f);
    } else if (sky == B1U_SKY_NIGHT) {
        s3(p->sky_top, 0.02f, 0.04f, 0.12f); s3(p->sky_hor, 0.10f, 0.16f, 0.30f);
        s3(p->sun, 0.55f, 0.66f, 0.95f); s3(p->amb, 0.10f, 0.16f, 0.30f); s3(p->shadow, 0.04f, 0.06f, 0.16f);
        s3(p->haze, 0.14f, 0.22f, 0.40f);
        s3(p->leaf_dark, 0.01f, 0.04f, 0.07f); s3(p->leaf_mid, 0.05f, 0.14f, 0.18f); s3(p->leaf_hi, 0.30f, 0.48f, 0.62f);
        s3(p->leaf_far, 0.10f, 0.18f, 0.30f);
        s3(p->grass_dark, 0.02f, 0.06f, 0.08f); s3(p->grass_mid, 0.07f, 0.16f, 0.20f); s3(p->grass_hi, 0.38f, 0.55f, 0.70f);
        s3(p->stone, 0.40f, 0.46f, 0.58f); s3(p->moss, 0.10f, 0.22f, 0.24f);
        s3(p->hi_tint, 0.80f, 0.90f, 1.0f); s3(p->lo_tint, 0.02f, 0.05f, 0.14f);
        p->night = 1;
    } else if (sky == B1U_SKY_OVERCAST || sky == B1U_SKY_STORM) {
        s3(p->sun, 0.80f, 0.84f, 0.86f); s3(p->amb, 0.55f, 0.62f, 0.64f); s3(p->sky_top, 0.55f, 0.60f, 0.64f);
        s3(p->sky_hor, 0.78f, 0.80f, 0.80f);
    }
    /* the clear-day foliage was fitted a shade toward its darker tones, with the colours above;
     * the other skies keep their own modelling */
    if (sky != B1U_SKY_SUNSET && sky != B1U_SKY_DAWN && sky != B1U_SKY_NIGHT && sky != B1U_SKY_OVERCAST && sky != B1U_SKY_STORM)
        p->leaf_light = -0.06f;
    /* seasons recolour the vegetation and the ground (dimmed and cooled at night) */
    float sk[3] = {1.0f, 1.0f, 1.0f};
    if (p->night) s3(sk, 0.32f, 0.40f, 0.58f);
#define SEAS(f, r, g, bb) s3(p->f, (r) * sk[0], (g) * sk[1], (bb) * sk[2])
    switch (s->season) {
    case B1U_SEASON_SPRING: /* cherry blossom */
        SEAS(leaf_dark, 0.50f, 0.25f, 0.40f); SEAS(leaf_mid, 0.93f, 0.57f, 0.72f); SEAS(leaf_hi, 1.0f, 0.86f, 0.92f);
        SEAS(leaf_far, 0.86f, 0.66f, 0.80f); SEAS(grass_hi, 0.86f, 0.95f, 0.52f);
        SEAS(flowers[0], 1.0f, 0.70f, 0.82f); SEAS(flowers[1], 1.0f, 0.92f, 0.96f);
        break;
    case B1U_SEASON_AUTUMN:
        SEAS(leaf_dark, 0.36f, 0.11f, 0.06f); SEAS(leaf_mid, 0.86f, 0.36f, 0.10f); SEAS(leaf_hi, 1.0f, 0.74f, 0.24f);
        SEAS(leaf_far, 0.80f, 0.48f, 0.32f); SEAS(grass_dark, 0.30f, 0.21f, 0.10f); SEAS(grass_mid, 0.62f, 0.50f, 0.22f);
        SEAS(grass_hi, 0.90f, 0.74f, 0.36f); SEAS(moss, 0.56f, 0.46f, 0.18f);
        SEAS(flowers[0], 0.95f, 0.30f, 0.12f); SEAS(flowers[1], 1.0f, 0.62f, 0.15f);
        break;
    case B1U_SEASON_WINTER: /* frost on the canopy, snow on the ground */
        SEAS(leaf_dark, 0.40f, 0.48f, 0.62f); SEAS(leaf_mid, 0.80f, 0.86f, 0.95f); SEAS(leaf_hi, 1.0f, 1.0f, 1.0f);
        SEAS(leaf_far, 0.76f, 0.82f, 0.92f); SEAS(grass_dark, 0.60f, 0.66f, 0.80f); SEAS(grass_mid, 0.86f, 0.90f, 0.97f);
        SEAS(grass_hi, 1.0f, 1.0f, 1.0f); SEAS(soil, 0.76f, 0.80f, 0.90f); SEAS(moss, 0.82f, 0.86f, 0.94f);
        SEAS(bark, 0.40f, 0.36f, 0.36f);
        /* snow light: whiter sun, blue skylight in every shadow */
        for (int k = 0; k < 3; k++) {
            p->sun[k] = p->sun[k] * 0.5f + 0.5f * (p->night ? 0.6f : 1.0f);
            p->amb[k] = p->amb[k] * 0.4f + 0.6f * (k == 2 ? 0.95f : (k == 1 ? 0.72f : 0.6f)) * (p->night ? 0.35f : 1.0f);
            p->shadow[k] = p->shadow[k] * 0.5f + 0.5f * (k == 2 ? 0.7f : 0.42f) * (p->night ? 0.35f : 1.0f);
        }
        break;
    default: break;
    }
#undef SEAS
    (void)seed;
}

/* ------------------------------------------------------------------ composition helpers */

/* planes 4-6 accumulate colour: acc = mix(acc, c, a) */
static void acc_over(b1u_pb *b, int a, V3 c) {
    int r = cg1(b, OP_(LDP), 4), g = cg1(b, OP_(LDP), 5), bl = cg1(b, OP_(LDP), 6);
    cg_op(b, OP_(MIX), r, r, c.x, a);
    cg_op(b, OP_(MIX), g, g, c.y, a);
    cg_op(b, OP_(MIX), bl, bl, c.z, a);
    cg_op(b, OP_(STP), 4, r, 0, 0);
    cg_op(b, OP_(STP), 5, g, 0, 0);
    cg_op(b, OP_(STP), 6, bl, 0, 0);
    FREE(r, g, bl);
}

static void acc_add(b1u_pb *b, V3 c, int k) {
    int planes[3] = {4, 5, 6}, ch[3] = {c.x, c.y, c.z};
    for (int i = 0; i < 3; i++) {
        int v = cg1(b, OP_(LDP), planes[i]);
        cg_op(b, OP_(MAD), v, ch[i], k, v);
        cg_op(b, OP_(STP), planes[i], v, 0, 0);
        cg_f(b, v);
    }
}

/* colour ramp: dark -> mid -> hi over t in [0,1] */
static V3 ramp3(b1u_pb *b, const float *d, const float *m, const float *h, int t) {
    int t1 = cg2(b, OP_(MUL), t, C(2.0f));
    cg_op(b, OP_(SAT), t1, t1, 0, 0);
    int t2 = cg2(b, OP_(MUL), t, C(2.0f));
    cg_op(b, OP_(SUB), t2, t2, C(1.0f), 0);
    cg_op(b, OP_(SAT), t2, t2, 0, 0);
    V3 a = v3mix(b, K3(b, d), K3(b, m), t1);
    V3 r = v3mix(b, a, K3(b, h), t2);
    v3free(b, a);
    FREE(t1, t2);
    return r;
}

static void voro(b1u_pb *b, int out, int x, int y, float jitter) { cg_op(b, OP_(VORO), out, x, y, C(jitter)); }
static void free_voro(b1u_pb *b, int v) { for (int i = 0; i < 5; i++) cg_f(b, v + i); }

/* ------------------------------------------------------------------ world generation (forest) */

static float path_center(const pctx *P, float z) { return 0.55f * sinf(z * 0.09f + P->path_phase) + 0.25f * sinf(z * 0.23f + 1.3f); }

/* a low ruined wall: a row of cut blocks of uneven height with narrow joints, a block missing
 * here and there (fallen beside the wall), so its top is broken, not a ruled box edge */
static void ruin_wall(pctx *P, b1u_rng *r, float x0, float x1, float h, float za, float zb) {
    if (P->nwl < 8) P->wl[P->nwl++] = (pbox){x0, x1, 0, h, za, zb, 1};
    float z = za;
    int k = 0;
    while (z < zb - 0.25f && P->nbx < 24) {
        float len = b1u_rng_range(r, 0.9f, 1.7f);
        if (z + len > zb || zb - (z + len) < 0.4f) len = zb - z;
        float hh = h * b1u_rng_range(r, 0.7f, 1.06f), dx = b1u_rng_range(r, -0.05f, 0.05f);
        if (k > 0 && len > 0.8f && b1u_rng_int(r, 0, 3) == 0) {
            /* a gap where a block fell: the block lies tipped at the wall's foot, path side */
            float side = x0 < 0 ? 1.0f : -1.0f, fx = side > 0 ? x1 + 0.1f : x0 - 0.1f, fw = b1u_rng_range(r, 0.3f, 0.45f);
            P->bx[P->nbx++] = (pbox){fminf(fx, fx + side * fw * 1.6f), fmaxf(fx, fx + side * fw * 1.6f), 0, fw * 0.75f, z + 0.1f, z + 0.1f + fw * 1.3f, 1};
            z += len * 0.7f;
            k++;
            continue;
        }
        P->bx[P->nbx++] = (pbox){x0 + dx, x1 + dx, 0, hh, z, z + len, 1};
        z += len + b1u_rng_range(r, 0.04f, 0.10f);
        k++;
    }
}

static void build_forest(pctx *P) {
    b1u_rng r;
    b1u_rng_seed(&r, P->seed ^ 0xF0E57ULL);
    P->path_phase = b1u_rng_range(&r, 0, 6.28f);
    P->ntr = 0;
    const b1u_scene *sc = P->s;
    float dens = sc->density > 0 ? sc->density : 0.5f;
    int biome = sc->biome;
    float zmax = (sc->wfeat & B1U_WF_WATER) ? 6.5f : 34.0f; /* trees stay on the near shore */
    /* framing trunks: forests and glades are framed, meadows open, shores half framed */
    if (biome != B1U_BIOME_MEADOW) {
        float zl = b1u_rng_range(&r, 6.5f, 8.0f);
        P->tr[P->ntr++] = (ptrunk){path_center(P, zl) - b1u_rng_range(&r, 3.6f, 4.4f), zl, b1u_rng_range(&r, 0.45f, 0.58f), 30, 1};
    }
    if (biome == B1U_BIOME_GLADE || biome == B1U_BIOME_FOREST) {
        float zr = b1u_rng_range(&r, 4.0f, 5.0f);
        P->tr[P->ntr++] = (ptrunk){path_center(P, zr) + b1u_rng_range(&r, 3.4f, 4.0f), zr, b1u_rng_range(&r, 0.48f, 0.62f), 30, b1u_rng_int(&r, 0, 1)};
    }
    int nmid = biome == B1U_BIOME_MEADOW ? 0 : (int)(3.0f + dens * 8.0f); /* meadows: no bare poles */
    if (nmid > 10) nmid = 10;
    for (int i = 0; i < nmid; i++) {
        float z = b1u_rng_range(&r, 9.0f, zmax);
        float side = (i & 1) ? 1.0f : -1.0f;
        float x = path_center(P, z) + side * b1u_rng_range(&r, 2.6f, 8.0f);
        P->tr[P->ntr++] = (ptrunk){x, z, b1u_rng_range(&r, 0.16f, 0.34f), 30, b1u_rng_int(&r, 0, 3) == 0};
    }
    /* forks: a near trunk splits into two spreading limbs (each throwing a thinner branch),
     * a farther one into two limbs; they climb into the canopy and vanish behind its leaves */
    P->nlb = 0;
    for (int i = 0; i < P->ntr; i++) {
        ptrunk *T = &P->tr[i];
        /* a far trunk ends inside its crown (no forks this far out) */
        if (T->z > 24.0f) { T->h = b1u_rng_range(&r, 5.5f, 8.0f); continue; }
        int nearT = T->r > 0.4f;
        /* a far tree forks low and its limbs end inside its own crown */
        T->h = nearT ? b1u_rng_range(&r, 6.5f, 8.0f) : b1u_rng_range(&r, 3.8f, 4.8f);
        /* the limbs lean apart, the pair turned at random about the trunk */
        float az = b1u_rng_range(&r, 0, 6.2832f);
        for (int k = 0; k < 2 && P->nlb < 24; k++) {
            float tilt = b1u_rng_range(&r, 0.32f, 0.6f), phi = az + (float)k * 3.1416f + b1u_rng_range(&r, -0.5f, 0.5f);
            float ax = sinf(tilt) * cosf(phi), ay = cosf(tilt), azz = sinf(tilt) * sinf(phi);
            /* a far tree's limbs are slender: a thick stick out of a crown reads as a post */
            float lr = T->r * (k ? 0.58f : 0.68f) * (nearT ? 1.0f : 0.6f), len = (nearT ? 7.5f : 3.0f) * b1u_rng_range(&r, 0.8f, 1.15f);
            int li = P->nlb;
            P->lb[P->nlb++] = (plimb){{T->x, T->h - T->r * 1.2f, T->z}, {ax, ay, azz}, len, lr, i};
            if (!nearT || P->nlb >= 24) continue;
            /* a thinner branch leaving the limb partway up, flatter and to the other side */
            const plimb *Lm = &P->lb[li];
            float s0 = len * b1u_rng_range(&r, 0.3f, 0.5f), t2 = b1u_rng_range(&r, 0.85f, 1.15f), p2 = phi + b1u_rng_range(&r, 1.2f, 2.0f) * (k ? 1.0f : -1.0f);
            float bx = sinf(t2) * cosf(p2), by = cosf(t2), bz = sinf(t2) * sinf(p2);
            P->lb[P->nlb++] = (plimb){{Lm->c[0] + ax * s0, Lm->c[1] + ay * s0, Lm->c[2] + azz * s0}, {bx, by, bz},
                                      len * b1u_rng_range(&r, 0.45f, 0.6f), lr * 0.5f, i};
        }
    }
    /* ruins: low walls along the path, a shrine stone, scattered slabs */
    P->nbx = 0;
    P->nwl = 0;
    if (!(sc->wfeat & B1U_WF_RUINS)) goto light;
    float z0 = b1u_rng_range(&r, 4.6f, 5.6f);
    float pc = path_center(P, z0 + 2);
    ruin_wall(P, &r, pc - 3.15f, pc - 2.25f, b1u_rng_range(&r, 0.8f, 1.0f), z0, z0 + 4.4f);
    ruin_wall(P, &r, pc - 3.05f, pc - 2.3f, b1u_rng_range(&r, 0.45f, 0.6f), z0 + 4.8f, z0 + 6.4f);
    float z1 = b1u_rng_range(&r, 6.2f, 7.4f);
    pc = path_center(P, z1 + 2);
    ruin_wall(P, &r, pc + 2.25f, pc + 3.1f, b1u_rng_range(&r, 0.75f, 0.9f), z1, z1 + 4.0f);
    float zs = b1u_rng_range(&r, 17.0f, 21.0f);
    pc = path_center(P, zs) + b1u_rng_range(&r, -0.4f, 0.6f);
    P->bx[P->nbx++] = (pbox){pc - 0.22f, pc + 0.22f, 0, 1.45f, zs - 0.2f, zs + 0.2f, 0};      /* shrine pillar */
    P->bx[P->nbx++] = (pbox){pc - 0.32f, pc + 0.32f, 1.45f, 1.62f, zs - 0.3f, zs + 0.3f, 1}; /* cap */
    P->bx[P->nbx++] = (pbox){pc - 0.5f, pc + 0.5f, 0, 0.12f, zs - 0.5f, zs + 0.5f, 1};       /* plinth */
    for (int i = 0; i < 3; i++) {
        float z = b1u_rng_range(&r, 12.0f, 17.0f);
        float x = path_center(P, z) + ((i & 1) ? 1.0f : -1.0f) * b1u_rng_range(&r, 2.0f, 2.7f);
        float w = b1u_rng_range(&r, 0.25f, 0.5f);
        P->bx[P->nbx++] = (pbox){x - w, x + w, 0, b1u_rng_range(&r, 0.15f, 0.35f), z - w * 0.8f, z + w * 0.8f, 1};
    }
light:;
    float L[3] = {0.35f, 0.82f, 0.45f};
    if (P->s->sky == B1U_SKY_SUNSET || P->s->sky == B1U_SKY_DAWN) { L[0] = -0.55f; L[1] = 0.35f; L[2] = 0.76f; }
    float l = sqrtf(L[0] * L[0] + L[1] * L[1] + L[2] * L[2]);
    for (int i = 0; i < 3; i++) P->L[i] = L[i] / l;
}

/* ------------------------------------------------------------------ surface textures */

/* dappled light through the canopy: project along the sun to canopy height */
static int dapple(pctx *P, V3 p) {
    b1u_pb *b = P->b;
    if (P->s->biome == B1U_BIOME_MEADOW) return cg1(b, OP_(MOV), C(1.0f)); /* open sky: full sun */
    float hc = 9.0f;
    int k = cg2(b, OP_(SUB), C(hc), p.y);
    cgi2(b, OP_(MUL), k, C(1.0f / P->L[1]));
    int qx = cg3(b, OP_(MAD), k, C(P->L[0]), p.x), qz = cg3(b, OP_(MAD), k, C(P->L[2]), p.z);
    cg_f(b, k);
    /* a broad sunlit clearing around the path ahead, broken into leaf-shaped dapples at its edge */
    float cz = 13.0f;
    int ddx = cg2(b, OP_(SUB), qx, C(path_center(P, cz))), ddz = cg2(b, OP_(SUB), qz, C(cz));
    cgi2(b, OP_(MUL), ddx, C(1.3f));
    int dist = cg2(b, OP_(LEN2), ddx, ddz);
    int n1 = cg2(b, OP_(MUL), qx, C(0.22f)), n2 = cg2(b, OP_(MUL), qz, C(0.22f));
    int warp = cg3(b, OP_(FBM2), n1, n2, C(3.0f));
    cg_op(b, OP_(MAD), dist, warp, C(4.5f), dist);
    int clearing = cg3(b, OP_(SSTEP), C(8.5f), C(5.0f), dist);
    int v = b1u_pb_regs(b, 5);
    int wx = cg3(b, OP_(MAD), cg_u(PU_WIND), C(0.05f), qx);
    int ux = cg2(b, OP_(MUL), wx, C(0.85f)), uz = cg2(b, OP_(MUL), qz, C(0.85f));
    voro(b, v, ux, uz, 1.0f);
    int spot = cg3(b, OP_(SSTEP), C(0.40f), C(0.24f), v);
    free_voro(b, v);
    int light = cg2(b, OP_(MUL), spot, C(0.75f));
    cg_op(b, OP_(MAX), light, light, clearing, 0);
    /* small flicker of leaves moving */
    cg_op(b, OP_(MAD), light, cg_u(PU_FLICK), C(0.04f), light);
    cg_op(b, OP_(SAT), light, light, 0, 0);
    FREE(qx, qz, ddx, ddz, dist, n1, n2, warp, clearing, wx, ux, uz, spot);
    return light;
}

/* cast shadows of trunks on the ground (XZ test along the sun direction) */
static void trunk_shadows(pctx *P, V3 p, int light, int ao) {
    b1u_pb *b = P->b;
    float lx = -P->L[0], lz = -P->L[2];
    float ll = sqrtf(lx * lx + lz * lz);
    lx /= ll;
    lz /= ll;
    for (int i = 0; i < P->ntr; i++) {
        const ptrunk *t = &P->tr[i];
        SCOPE_BEGIN
        int rx = cg2(b, OP_(SUB), p.x, C(t->x)), rz = cg2(b, OP_(SUB), p.z, C(t->z));
        int along = cg2(b, OP_(MUL), rx, C(lx));
        cg_op(b, OP_(MAD), along, rz, C(lz), along);
        int perp = cg2(b, OP_(MUL), rx, C(lz));
        int t2 = cg2(b, OP_(MUL), rz, C(lx));
        cgi2(b, OP_(SUB), perp, t2);
        cg_op(b, OP_(ABS), perp, perp, 0, 0);
        /* penumbra widens with distance from the trunk */
        int pen = cg3(b, OP_(MAD), along, C(0.02f), C(t->r));
        int sh = cg3(b, OP_(SSTEP), pen, cg2(b, OP_(MUL), pen, C(0.6f)), perp);
        int ahead = cg2(b, OP_(GT), along, C(0.0f));
        cgi2(b, OP_(MUL), sh, ahead);
        cg_op(b, OP_(MAD), sh, sh, C(-0.85f), C(1.0f));
        cgi2(b, OP_(MUL), light, sh);
        /* contact occlusion around the root */
        int d = cg2(b, OP_(LEN2), rx, rz);
        int a = cg3(b, OP_(SSTEP), C(t->r), C(t->r * 3.0f), d);
        cg_op(b, OP_(MAD), a, a, C(0.45f), C(0.55f));
        cgi2(b, OP_(MUL), ao, a);
        FREE(rx, rz, along, perp, t2, pen, sh, ahead, d, a);
        SCOPE_END
    }
}

/* ground albedo: grass blades, flowers, meandering stone path with mortar, cracks, moss */
static V3 ground_tex(pctx *P, V3 p, int dist) {
    b1u_pb *b = P->b;
    const palette *pl = &P->pal;
    /* LOD: micro detail fades out where cells become sub-pixel */
    int lod = cg3(b, OP_(SSTEP), C(26.0f), C(5.0f), dist);
    /* --- grass --- */
    int mx = cg2(b, OP_(MUL), p.x, C(0.16f)), mz = cg2(b, OP_(MUL), p.z, C(0.16f));
    int macro = cg3(b, OP_(FBM2), mx, mz, C(4.0f));
    cg_op(b, OP_(MAD), macro, macro, C(1.4f), C(0.55f));
    cg_op(b, OP_(SAT), macro, macro, 0, 0);
    V3 g = ramp3(b, pl->grass_dark, pl->grass_mid, pl->grass_hi, macro);
    int v = b1u_pb_regs(b, 5);
    int bx = cg2(b, OP_(MUL), p.x, C(16.0f)), bz = cg2(b, OP_(MUL), p.z, C(4.5f));
    voro(b, v, bx, bz, 1.0f);
    /* blade streaks: dark cell borders, per-blade brightness */
    int blade = cg3(b, OP_(SSTEP), C(0.0f), C(0.22f), v + 1);
    int bright = cg3(b, OP_(MAD), v + 2, C(0.45f), C(0.78f));
    int bl = cg3(b, OP_(MIX), C(1.0f), bright, lod);
    cgi2(b, OP_(MUL), g.x, bl); cgi2(b, OP_(MUL), g.y, bl); cgi2(b, OP_(MUL), g.z, bl);
    int dk = cg2(b, OP_(SUB), C(1.0f), blade);
    cgi2(b, OP_(MUL), dk, lod);
    cgi2(b, OP_(MUL), dk, C(0.45f));
    V3 gd = K3(b, pl->grass_dark);
    cg_op(b, OP_(MIX), g.x, g.x, gd.x, dk); cg_op(b, OP_(MIX), g.y, g.y, gd.y, dk); cg_op(b, OP_(MIX), g.z, g.z, gd.z, dk);
    FREE(bx, bz, blade, bright, bl, dk, mx, mz, macro);
    free_voro(b, v);
    /* --- flower clusters (hydrangea-like: a cluster cell full of small petals) --- */
    if (P->s->wfeat & B1U_WF_FLOWERS) {
        SCOPE_BEGIN
        int fv = b1u_pb_regs(b, 5);
        int fx = cg2(b, OP_(MUL), p.x, C(1.6f)), fz = cg2(b, OP_(MUL), p.z, C(1.6f));
        voro(b, fv, fx, fz, 0.9f);
        int isf = cg2(b, OP_(LT), fv + 2, C(0.16f));
        int core = cg3(b, OP_(SSTEP), C(0.30f), C(0.16f), fv);
        cgi2(b, OP_(MUL), core, isf);
        int pv = b1u_pb_regs(b, 5);
        int px2 = cg2(b, OP_(MUL), p.x, C(26.0f)), pz2 = cg2(b, OP_(MUL), p.z, C(26.0f));
        voro(b, pv, px2, pz2, 1.0f);
        int petal = cg3(b, OP_(SSTEP), C(0.0f), C(0.18f), pv + 1);
        int pshade = cg3(b, OP_(SSTEP), C(0.5f), C(0.1f), pv);
        int sel = cg2(b, OP_(MUL), fv + 2, C(25.0f));
        cg_op(b, OP_(FLOOR), sel, sel, 0, 0);
        cg_op(b, OP_(MOD), sel, sel, C(4.0f), 0);
        V3 fc = K3(b, pl->flowers[0]);
        fc = v3mov(b, fc);
        for (int k = 1; k < 4; k++) {
            int e = cg2(b, OP_(EQ), sel, C((float)k));
            cg_op(b, OP_(SEL), fc.x, e, C(pl->flowers[k][0]), fc.x);
            cg_op(b, OP_(SEL), fc.y, e, C(pl->flowers[k][1]), fc.y);
            cg_op(b, OP_(SEL), fc.z, e, C(pl->flowers[k][2]), fc.z);
            cg_f(b, e);
        }
        int sh = cg3(b, OP_(MAD), pshade, C(0.35f), C(0.65f));
        cgi2(b, OP_(MUL), fc.x, sh); cgi2(b, OP_(MUL), fc.y, sh); cgi2(b, OP_(MUL), fc.z, sh);
        cgi2(b, OP_(MUL), core, petal);
        int fl = cg3(b, OP_(SSTEP), C(40.0f), C(10.0f), dist);
        cgi2(b, OP_(MUL), core, fl);
        cg_op(b, OP_(MIX), g.x, g.x, fc.x, core); cg_op(b, OP_(MIX), g.y, g.y, fc.y, core); cg_op(b, OP_(MIX), g.z, g.z, fc.z, core);
        v3free(b, fc);
        FREE(fx, fz, isf, core, px2, pz2, petal, pshade, sel, sh, fl);
        free_voro(b, fv);
        free_voro(b, pv);
        SCOPE_END
    }
    /* --- stone path --- */
    int pc = cg2(b, OP_(MUL), p.z, C(0.09f));
    cg_op(b, OP_(ADD), pc, pc, C(P->path_phase), 0);
    cg_op(b, OP_(SIN), pc, pc, 0, 0);
    cgi2(b, OP_(MUL), pc, C(0.55f));
    int pc2 = cg2(b, OP_(MUL), p.z, C(0.23f));
    cg_op(b, OP_(ADD), pc2, pc2, C(1.3f), 0);
    cg_op(b, OP_(SIN), pc2, pc2, 0, 0);
    cg_op(b, OP_(MAD), pc, pc2, C(0.25f), pc);
    int off = cg2(b, OP_(SUB), p.x, pc);
    cg_op(b, OP_(ABS), off, off, 0, 0);
    int ex = cg2(b, OP_(MUL), p.x, C(0.9f)), ez = cg2(b, OP_(MUL), p.z, C(0.9f));
    int edge = cg3(b, OP_(FBM2), ex, ez, C(3.0f));
    cg_op(b, OP_(MAD), off, edge, C(0.55f), off);
    int inpath = cg3(b, OP_(SSTEP), C(1.9f), C(1.6f), off); /* a broad paved way, ~3.5 m */
    if (!(P->s->wfeat & B1U_WF_PATH)) cg_op(b, OP_(MOV), inpath, C(0.0f), 0, 0);
    FREE(pc, pc2, off, ex, ez, edge);
    int skip = b1u_pb_label(b);
    b1u_pb_jmp(b, OP_(JNONE), inpath, skip);
    {
        SCOPE_BEGIN
        int sv = b1u_pb_regs(b, 5);
        int sxp = cg2(b, OP_(MUL), p.x, C(1.9f)), szp = cg2(b, OP_(MUL), p.z, C(1.9f));
        voro(b, sv, sxp, szp, 0.8f);
        /* stone body with bevel, per-stone tint, micro grit, cracks, moss */
        /* joints a hand wide, grown over with grass, not inked lines */
        int stone = cg3(b, OP_(SSTEP), C(0.05f), C(0.11f), sv + 1);
        int bevel = cg3(b, OP_(SSTEP), C(0.03f), C(0.22f), sv + 1);
        int tint = cg3(b, OP_(MAD), sv + 2, C(0.28f), C(0.74f));
        cg_op(b, OP_(MAD), tint, bevel, C(0.18f), tint);
        V3 sc = K3(b, pl->stone);
        sc = v3scale(b, sc, tint);
        int gx = cg2(b, OP_(MUL), p.x, C(11.0f)), gz = cg2(b, OP_(MUL), p.z, C(11.0f));
        int grit = cg2(b, OP_(NOISE2), gx, gz);
        cgi2(b, OP_(MUL), grit, lod);
        cg_op(b, OP_(MAD), grit, grit, C(0.12f), C(1.0f));
        cgi2(b, OP_(MUL), sc.x, grit); cgi2(b, OP_(MUL), sc.y, grit); cgi2(b, OP_(MUL), sc.z, grit);
        int cx = cg3(b, OP_(MAD), sv + 2, C(13.0f), sxp);
        int crk = cg2(b, OP_(NOISE2), cx, szp);
        cg_op(b, OP_(ABS), crk, crk, 0, 0);
        int crack = cg3(b, OP_(SSTEP), C(0.035f), C(0.0f), crk);
        cgi2(b, OP_(MUL), crack, lod);
        V3 sd = K3(b, pl->stone_dark);
        cg_op(b, OP_(MIX), sc.x, sc.x, sd.x, crack); cg_op(b, OP_(MIX), sc.y, sc.y, sd.y, crack); cg_op(b, OP_(MIX), sc.z, sc.z, sd.z, crack);
        int mm = cg3(b, OP_(FBM2), gz, gx, C(3.0f));
        int mossy = cg3(b, OP_(SSTEP), C(0.12f), C(0.32f), mm);
        cgi2(b, OP_(MUL), mossy, C(0.7f));
        V3 mo = K3(b, pl->moss);
        cg_op(b, OP_(MIX), sc.x, sc.x, mo.x, mossy); cg_op(b, OP_(MIX), sc.y, sc.y, mo.y, mossy); cg_op(b, OP_(MIX), sc.z, sc.z, mo.z, mossy);
        /* mortar gaps: soil with grass tufts */
        V3 gap = v3mix(b, K3(b, pl->grass_dark), K3(b, pl->grass_mid), C(0.6f));
        V3 pathc = v3mix(b, gap, sc, stone);
        int amt = cg1(b, OP_(MOV), inpath);
        V3 ng = v3mix(b, g, pathc, amt);
        v3into(b, g, ng);
        v3free(b, sc); v3free(b, gap); v3free(b, pathc);
        FREE(sxp, szp, stone, bevel, tint, gx, gz, grit, cx, crk, crack, mm, mossy, amt);
        free_voro(b, sv);
        SCOPE_END
    }
    b1u_pb_place(b, skip);
    FREE(inpath, lod);
    return g;
}

/* bark: vertical fissures, colour streaks, moss on the shaded/lower side, optional ivy */
static V3 bark_tex(pctx *P, V3 p, V3 n, const ptrunk *t, int dist) {
    b1u_pb *b = P->b;
    const palette *pl = &P->pal;
    int ang = cg2(b, OP_(ATAN2), n.z, n.x);
    int u = cg2(b, OP_(MUL), ang, C(t->r));
    int lod = cg3(b, OP_(SSTEP), C(30.0f), C(4.0f), dist);
    int fu = cg2(b, OP_(MUL), u, C(7.0f)), fv = cg2(b, OP_(MUL), p.y, C(0.8f));
    int rid = cg2(b, OP_(NOISE2), fu, fv);
    cg_op(b, OP_(ABS), rid, rid, 0, 0);
    int fiss = cg3(b, OP_(SSTEP), C(0.10f), C(0.0f), rid);
    cgi2(b, OP_(MUL), fiss, lod);
    int su = cg2(b, OP_(MUL), u, C(2.2f)), svv = cg2(b, OP_(MUL), p.y, C(0.35f));
    int streak = cg2(b, OP_(NOISE2), su, svv);
    cg_op(b, OP_(MAD), streak, streak, C(0.6f), C(0.92f));
    /* painted bark: long vertical plates, light between dark furrows */
    {
        int pu = cg2(b, OP_(MUL), u, C(16.0f)), pv = cg2(b, OP_(MUL), p.y, C(0.5f));
        int pl2 = cg2(b, OP_(NOISE2), pu, pv);
        cg_op(b, OP_(SSTEP), pl2, C(-0.1f), C(0.3f), pl2);
        cg_op(b, OP_(MAD), pl2, pl2, C(0.3f), C(0.82f));
        cgi2(b, OP_(MUL), streak, pl2);
        FREE(pu, pv, pl2);
    }
    V3 c = K3(b, pl->bark);
    c = v3scale(b, c, streak);
    V3 dk = K3(b, pl->bark_dark);
    cg_op(b, OP_(MIX), c.x, c.x, dk.x, fiss); cg_op(b, OP_(MIX), c.y, c.y, dk.y, fiss); cg_op(b, OP_(MIX), c.z, c.z, dk.z, fiss);
    /* moss: climbing streaks up the lower trunk, thickest on the side away from the sun */
    int m = cg3(b, OP_(FBM2), cg2(b, OP_(MUL), u, C(3.5f)), cg2(b, OP_(MUL), p.y, C(0.28f)), C(4.0f));
    int low = cg3(b, OP_(SSTEP), C(3.5f), C(0.3f), p.y);
    cg_op(b, OP_(MAD), m, low, C(0.4f), m);
    int away = cg2(b, OP_(MUL), n.x, C(-P->L[0]));
    cg_op(b, OP_(MAD), away, n.z, C(-P->L[2]), away);
    cg_op(b, OP_(MAD), m, away, C(0.2f), m);
    int mossy = cg3(b, OP_(SSTEP), C(0.3f), C(0.46f), m);
    cgi2(b, OP_(MUL), mossy, C(0.85f));
    /* trunk moss is a darker, cooler green than the moss on sunlit stone */
    V3 mo = v3mix(b, K3(b, pl->moss), K3(b, pl->leaf_dark), C(0.35f));
    cg_op(b, OP_(MIX), c.x, c.x, mo.x, mossy); cg_op(b, OP_(MIX), c.y, c.y, mo.y, mossy); cg_op(b, OP_(MIX), c.z, c.z, mo.z, mossy);
    FREE(ang, lod, fu, fv, rid, fiss, su, svv, streak, m, low, away, mossy);
    if (t->ivy) {
        int iu = cg2(b, OP_(MUL), u, C(0.9f)), iv = cg2(b, OP_(MUL), p.y, C(0.35f));
        int im = cg3(b, OP_(FBM2), iu, iv, C(3.0f));
        int hmask = cg3(b, OP_(SSTEP), C(6.0f), C(2.0f), p.y);
        cg_op(b, OP_(MAD), im, hmask, C(0.35f), im);
        int ivy = cg3(b, OP_(SSTEP), C(0.2f), C(0.34f), im);
        int lv = b1u_pb_regs(b, 5);
        int lu = cg2(b, OP_(MUL), u, C(7.5f)), lvv = cg2(b, OP_(MUL), p.y, C(7.5f));
        voro(b, lv, lu, lvv, 0.9f);
        /* an ivy mass is dark between its leaves, so it reads as foliage, not as dots */
        {
            V3 ld = K3(b, pl->leaf_dark);
            int k = cg2(b, OP_(MUL), ivy, C(0.85f));
            cg_op(b, OP_(MIX), c.x, c.x, ld.x, k); cg_op(b, OP_(MIX), c.y, c.y, ld.y, k); cg_op(b, OP_(MIX), c.z, c.z, ld.z, k);
            cg_f(b, k);
        }
        int leaf = cg3(b, OP_(SSTEP), C(0.5f), C(0.3f), lv);
        cgi2(b, OP_(MUL), ivy, leaf);
        int lit = cg2(b, OP_(MUL), lv + 3, C(-2.0f));
        cg_op(b, OP_(MAD), lit, lv + 2, C(0.4f), lit);
        cg_op(b, OP_(ADD), lit, lit, C(0.45f), 0);
        cg_op(b, OP_(SAT), lit, lit, 0, 0);
        V3 lc = ramp3(b, pl->leaf_dark, pl->leaf_mid, pl->leaf_hi, lit);
        cg_op(b, OP_(MIX), c.x, c.x, lc.x, ivy); cg_op(b, OP_(MIX), c.y, c.y, lc.y, ivy); cg_op(b, OP_(MIX), c.z, c.z, lc.z, ivy);
        v3free(b, lc);
        FREE(iu, iv, im, hmask, ivy, lu, lvv, leaf, lit);
        free_voro(b, lv);
    }
    cg_f(b, u);
    return c;
}

/* a trunk or limb surface: bark, dappled sun, the painter's form light, a rim on the sun side */
static V3 shade(pctx *P, V3 alb, V3 n, int light, int ao);
static V3 bark_shade(pctx *P, V3 p, V3 n, const ptrunk *T, int dist) {
    b1u_pb *b = P->b;
    const palette *pl = &P->pal;
    V3 alb = bark_tex(P, p, n, T, dist);
    int light = dapple(P, p);
    int ao = cg3(b, OP_(SSTEP), C(-0.2f), C(1.6f), p.y);
    cg_op(b, OP_(MAD), ao, ao, C(0.5f), C(0.5f));
    V3 c = shade(P, alb, n, light, ao);
    /* the painter's form light: the trunk turns toward the sun's side and catches the light
     * there in dappled patches (the far side stays in shadow), with green bounce from below */
    {
        int f = cg2(b, OP_(MUL), n.x, C(P->L[0] > 0 ? 0.62f : -0.62f));
        cg_op(b, OP_(MAD), f, n.z, C(-0.78f), f);
        cg_op(b, OP_(SSTEP), f, C(0.05f), C(0.5f), f);
        int dl = cg3(b, OP_(MAD), light, C(0.7f), C(0.3f));
        cgi2(b, OP_(MUL), f, dl);
        cgi2(b, OP_(MUL), f, C(0.7f));
        V3 lit = v3mul(b, alb, K3(b, pl->sun));
        cg_op(b, OP_(MIX), c.x, c.x, cg2(b, OP_(MUL), lit.x, C(1.1f)), f);
        cg_op(b, OP_(MIX), c.y, c.y, cg2(b, OP_(MUL), lit.y, C(1.1f)), f);
        cg_op(b, OP_(MIX), c.z, c.z, cg2(b, OP_(MUL), lit.z, C(1.1f)), f);
        int bnc = cg3(b, OP_(SSTEP), C(1.5f), C(0.0f), p.y);
        cgi2(b, OP_(MUL), bnc, C(0.12f));
        cg_op(b, OP_(MAD), c.x, bnc, C(pl->grass_mid[0]), c.x);
        cg_op(b, OP_(MAD), c.y, bnc, C(pl->grass_mid[1]), c.y);
        cg_op(b, OP_(MAD), c.z, bnc, C(pl->grass_mid[2]), c.z);
        v3free(b, lit);
        FREE(f, dl, bnc);
    }
    /* rim light on the sun-facing edge */
    int rim = cg2(b, OP_(MUL), n.x, P->rd.z);
    cg_op(b, OP_(MUL), rim, rim, C(P->L[0] > 0 ? 1.0f : -1.0f), 0);
    cg_op(b, OP_(SSTEP), rim, C(0.75f), C(0.98f), rim);
    cgi2(b, OP_(MUL), rim, light);
    cgi2(b, OP_(MUL), rim, C(0.35f));
    V3 rc = K3(b, pl->hi_tint);
    cg_op(b, OP_(MIX), c.x, c.x, rc.x, rim); cg_op(b, OP_(MIX), c.y, c.y, rc.y, rim); cg_op(b, OP_(MIX), c.z, c.z, rc.z, rim);
    v3free(b, alb);
    FREE(light, ao, rim);
    return c;
}

/* weathered masonry for ruins (face coordinates u, v) */
static V3 masonry_tex(pctx *P, int u, int v, int top, int ytop, int py, int dist, int moss) {
    b1u_pb *b = P->b;
    const palette *pl = &P->pal;
    int lod = cg3(b, OP_(SSTEP), C(28.0f), C(4.0f), dist);
    int su = cg2(b, OP_(MUL), u, C(2.6f)), svv = cg2(b, OP_(MUL), v, C(3.8f));
    /* cut blocks laid in staggered courses (0.31 m high, ~0.66 m long); the joints wander a
     * little, as hand-cut stone does */
    int body, bev, hb, fv;
    {
        int wob = cg2(b, OP_(NOISE2), cg2(b, OP_(MUL), u, C(3.1f)), cg2(b, OP_(MUL), v, C(3.1f)));
        int uu = cg3(b, OP_(MAD), wob, C(0.05f), u);
        int rv = cg2(b, OP_(MUL), v, C(1.0f / 0.31f));
        int row = cg1(b, OP_(FLOOR), rv);
        fv = cg2(b, OP_(SUB), rv, row);
        int par = cg2(b, OP_(MUL), row, C(0.5f));
        cg_op(b, OP_(FRACT), par, par, 0, 0);
        int hr = cg2(b, OP_(HASH2), row, C(3.0f));
        int ru = cg3(b, OP_(MAD), uu, C(1.0f / 0.66f), par);
        cg_op(b, OP_(MAD), ru, hr, C(0.4f), ru);
        int col = cg1(b, OP_(FLOOR), ru);
        int fu = cg2(b, OP_(SUB), ru, col);
        int ex = cg2(b, OP_(SUB), C(1.0f), fu);
        cgi2(b, OP_(MIN), ex, fu);
        cgi2(b, OP_(MUL), ex, C(0.66f));
        int ey = cg2(b, OP_(SUB), C(1.0f), fv);
        cgi2(b, OP_(MIN), ey, fv);
        cgi2(b, OP_(MUL), ey, C(0.31f));
        int e = cg2(b, OP_(MIN), ex, ey);
        body = cg3(b, OP_(SSTEP), C(0.012f), C(0.04f), e);
        bev = cg3(b, OP_(SSTEP), C(0.01f), C(0.09f), e);
        hb = cg2(b, OP_(HASH2), col, cg2(b, OP_(ADD), row, C(17.0f)));
        FREE(wob, uu, rv, row, par, hr, ru, col, fu, ex, ey, e);
    }
    int tint = cg3(b, OP_(MAD), hb, C(0.3f), C(0.66f));
    cg_op(b, OP_(MAD), tint, bev, C(0.2f), tint);
    /* each block's upper arris is worn round and catches the light */
    {
        int arr = cg3(b, OP_(SSTEP), C(0.72f), C(0.95f), fv);
        cgi2(b, OP_(MUL), arr, body);
        cg_op(b, OP_(MAD), tint, arr, C(0.12f), tint);
        cg_f(b, arr);
    }
    /* standing masonry is more weathered than the paving: a greyer stone */
    V3 c = v3mix(b, K3(b, pl->stone), K3(b, pl->stone_dark), C(0.25f));
    c = v3scale(b, c, tint);
    int gu = cg2(b, OP_(MUL), u, C(14.0f)), gv = cg2(b, OP_(MUL), v, C(14.0f));
    int grit = cg2(b, OP_(NOISE2), gu, gv);
    cgi2(b, OP_(MUL), grit, lod);
    cg_op(b, OP_(MAD), grit, grit, C(0.14f), C(1.0f));
    cgi2(b, OP_(MUL), c.x, grit); cgi2(b, OP_(MUL), c.y, grit); cgi2(b, OP_(MUL), c.z, grit);
    V3 sd = K3(b, pl->stone_dark);
    int mortar = cg2(b, OP_(SUB), C(1.0f), body);
    cgi2(b, OP_(MUL), mortar, C(0.8f));
    cg_op(b, OP_(MIX), c.x, c.x, sd.x, mortar); cg_op(b, OP_(MIX), c.y, c.y, sd.y, mortar); cg_op(b, OP_(MIX), c.z, c.z, sd.z, mortar);
    /* cracks */
    int cu = cg3(b, OP_(MAD), hb, C(9.0f), su);
    int ck = cg2(b, OP_(NOISE2), cu, svv);
    cg_op(b, OP_(ABS), ck, ck, 0, 0);
    int crack = cg3(b, OP_(SSTEP), C(0.03f), C(0.0f), ck);
    cgi2(b, OP_(MUL), crack, lod);
    cg_op(b, OP_(MIX), c.x, c.x, sd.x, crack); cg_op(b, OP_(MIX), c.y, c.y, sd.y, crack); cg_op(b, OP_(MIX), c.z, c.z, sd.z, crack);
    if (moss) {
        /* moss caps the top and drips down the faces */
        int mv = cg3(b, OP_(FBM2), gu, gv, C(3.0f));
        int drip = cg2(b, OP_(SUB), ytop, py);
        cg_op(b, OP_(MAD), drip, mv, C(0.35f), drip);
        int m = cg3(b, OP_(SSTEP), C(0.22f), C(0.05f), drip);
        cgi2(b, OP_(MAX), m, top);
        /* in patches, on the top as on the faces: a solid green lid reads as a planter */
        int m2 = cg3(b, OP_(SSTEP), C(-0.12f), C(0.22f), mv);
        cg_op(b, OP_(MAD), m2, top, C(0.25f), m2);
        cg_op(b, OP_(SAT), m2, m2, 0, 0);
        cgi2(b, OP_(MUL), m, m2);
        int mvs = cg1(b, OP_(SAT), mv);
        V3 mo = v3mix(b, K3(b, pl->moss), K3(b, pl->grass_hi), mvs);
        cg_f(b, mvs);
        cg_op(b, OP_(MIX), c.x, c.x, mo.x, m); cg_op(b, OP_(MIX), c.y, c.y, mo.y, m); cg_op(b, OP_(MIX), c.z, c.z, mo.z, m);
        v3free(b, mo);
        FREE(mv, drip, m, m2);
    }
    FREE(lod, su, svv, body, bev, hb, fv, tint, gu, gv, grit, mortar, cu, ck, crack);
    return c;
}

/* lighting for opaque surfaces: painterly two-tone with coloured shadows */
static V3 shade(pctx *P, V3 alb, V3 n, int light, int ao) {
    b1u_pb *b = P->b;
    const palette *pl = &P->pal;
    int ndl = cg2(b, OP_(MUL), n.x, C(P->L[0]));
    cg_op(b, OP_(MAD), ndl, n.y, C(P->L[1]), ndl);
    cg_op(b, OP_(MAD), ndl, n.z, C(P->L[2]), ndl);
    /* soft terminator, then sun visibility */
    cg_op(b, OP_(SSTEP), ndl, C(-0.05f), C(0.35f), ndl);
    cgi2(b, OP_(MUL), ndl, light);
    int hemi = cg3(b, OP_(MAD), n.y, C(0.25f), C(0.75f));
    cgi2(b, OP_(MUL), hemi, ao);
    /* shadow colour pulls toward the palette's shadow tint (anime coloured shadows) */
    V3 sh = v3mul(b, alb, K3(b, pl->amb));
    V3 sh2 = v3mix(b, sh, K3(b, pl->shadow), C(0.35f));
    V3 shs = v3scale(b, sh2, hemi);
    V3 lit = v3mul(b, alb, K3(b, pl->sun));
    V3 lit2 = v3scale(b, lit, C(1.25f));
    V3 r = v3mix(b, shs, lit2, ndl);
    v3free(b, sh); v3free(b, sh2); v3free(b, shs); v3free(b, lit); v3free(b, lit2);
    FREE(ndl, hemi);
    return r;
}

/* ------------------------------------------------------------------ foliage billboards */

typedef struct {
    float z;          /* world depth of the layer plane */
    float scale;      /* mid leaf-cluster frequency (per metre) */
    float haze;       /* atmospheric mix */
    int region;       /* 0 canopy top, 1 far wall, 2 foreground bushes, 3 side masses */
    float bias;       /* region placement (world units on the layer plane) */
    float dens;       /* coverage threshold offset (higher = sparser) */
} leafspec;

/* a block that belongs to one of the low walls (the wall's outline stands for it) */
static int in_wall(const pctx *P, const pbox *B) {
    for (int w = 0; w < P->nwl; w++) {
        const pbox *W = &P->wl[w];
        if (B->z0 >= W->z0 - 0.01f && B->z1 <= W->z1 + 0.01f && B->x0 >= W->x0 - 0.1f && B->x1 <= W->x1 + 0.1f) return 1;
    }
    return 0;
}

/* three-tier foliage: clumps lit as rounded volumes -> clusters -> leaf speckles, quantised
 * into painterly tones; depth-tested against the opaque geometry (plane 7) */
static void leaf_layer(pctx *P, const leafspec *L) {
    b1u_pb *b = P->b;
    const palette *pl = &P->pal;
    SCOPE_BEGIN
    int t = cg2(b, OP_(SUB), C(L->z), P->ro.z);
    int zd = cg1(b, OP_(MOV), t); /* layer distance along z */
    cgi2(b, OP_(DIV), t, P->rd.z);
    int X = cg3(b, OP_(MAD), P->rd.x, t, P->ro.x), Y = cg3(b, OP_(MAD), P->rd.y, t, P->ro.y);
    cg_f(b, t);
    /* wind sway, stronger higher up and at the edges of masses */
    int sw = cg3(b, OP_(MAD), Y, C(0.35f), cg_u(PU_WIND));
    cg_op(b, OP_(SIN), sw, sw, 0, 0);
    int swa = cg3(b, OP_(MAD), Y, C(0.012f), C(0.02f));
    cg_op(b, OP_(MAD), X, sw, swa, X);
    FREE(sw, swa);
    /* macro mass placement */
    int mx = cg2(b, OP_(MUL), X, C(0.13f)), my = cg2(b, OP_(MUL), Y, C(0.16f));
    cg_op(b, OP_(ADD), mx, mx, C(L->z * 1.7f), 0);
    int macro = cg3(b, OP_(FBM2), mx, my, C(4.0f));
    cgi2(b, OP_(MUL), macro, C(2.3f));
    /* mass light: the masses are lit as wholes, not puff by puff. Where the field thins
     * upward or toward the sun the mass turns its face to the light (sunlit crowns); where it
     * thickens that way it is the underside or the far flank (cool shadow). */
    int mlight;
    {
        const float dd = 0.18f, sx = P->L[0] >= 0 ? 1.0f : -1.0f;
        int myu = cg2(b, OP_(ADD), my, C(dd));
        int mu = cg3(b, OP_(FBM2), mx, myu, C(4.0f));
        int mxs = cg2(b, OP_(ADD), mx, C(dd * sx));
        int ms = cg3(b, OP_(FBM2), mxs, my, C(4.0f));
        cg_op(b, OP_(MAD), mu, mu, C(2.3f), cg2(b, OP_(MUL), macro, C(-1.0f)));
        cg_op(b, OP_(MAD), ms, ms, C(2.3f), cg2(b, OP_(MUL), macro, C(-1.0f)));
        mlight = cg2(b, OP_(MUL), mu, C(0.8f));
        cg_op(b, OP_(MAD), mlight, ms, C(0.5f), mlight);
        cg_op(b, OP_(SSTEP), mlight, C(0.22f), C(-0.22f), mlight);
        FREE(myu, mu, mxs, ms);
    }
    /* low-frequency warp field breaks the clump lattice into organic arrangements */
    int wx = cg2(b, OP_(NOISE2), my, mx);
    FREE(mx, my);
    int reg;
    switch (L->region) {
    case 0: /* canopy hanging from the top of frame */
        reg = cg2(b, OP_(SUB), Y, C(L->bias));
        cgi2(b, OP_(MUL), reg, C(0.42f));
        break;
    case 1: { /* far forest wall below a ragged treeline */
        int tl = cg2(b, OP_(MUL), X, C(0.07f));
        int n = cg2(b, OP_(NOISE2), tl, C(3.7f));
        int top = cg3(b, OP_(MAD), n, C(5.0f), C(L->bias));
        reg = cg2(b, OP_(SUB), top, Y);
        cgi2(b, OP_(MUL), reg, C(0.25f));
        FREE(tl, n, top);
        break;
    }
    case 2: { /* foreground bushes in the low corners */
        int ax = cg2(b, OP_(SUB), X, cg_u(B1U_U_CAMX));
        cg_op(b, OP_(ABS), ax, ax, 0, 0);
        reg = cg3(b, OP_(MAD), ax, C(0.9f), C(L->bias));
        cg_op(b, OP_(MAD), reg, Y, C(-1.6f), reg);
        FREE(ax);
        break;
    }
    case 4: { /* undergrowth: leafy bushes and ferns standing on the ground beside the path */
        int nx = cg2(b, OP_(MUL), X, C(0.45f));
        int top = cg2(b, OP_(NOISE2), nx, C(L->z * 1.37f));
        int t2 = cg2(b, OP_(NOISE2), cg2(b, OP_(MUL), nx, C(3.1f)), C(L->z * 0.71f));
        cg_op(b, OP_(MAD), top, t2, C(0.45f), top);
        cg_op(b, OP_(MAD), top, top, C(1.7f), C(L->bias));
        cg_f(b, t2);
        reg = cg2(b, OP_(SUB), top, Y);
        cgi2(b, OP_(MUL), reg, C(1.4f));
        /* the path stays clear */
        int px = cg2(b, OP_(SUB), X, C(path_center(P, L->z)));
        cg_op(b, OP_(ABS), px, px, 0, 0);
        int off = cg3(b, OP_(SSTEP), C(1.7f), C(2.6f), px);
        cg_op(b, OP_(SUB), off, off, C(1.0f), 0);
        cg_op(b, OP_(MAD), reg, off, C(3.0f), reg);
        FREE(nx, top, px, off);
        /* in front of a ruin the growth stays low, tufts at the foot of the stones, so the
         * masonry reads above it */
        for (int i = 0; i < P->nwl + P->nbx; i++) {
            const pbox *B = i < P->nwl ? &P->wl[i] : &P->bx[i - P->nwl];
            if (i >= P->nwl && B->y1 >= 0.3f && in_wall(P, B)) continue; /* one of a wall's blocks */
            if (B->z0 <= L->z || B->y1 < 0.3f) continue;
            SCOPE_BEGIN
            /* the box's near face, seen through the camera on this layer's plane */
            int k = cg2(b, OP_(SUB), C(L->z), P->ro.z);
            int kd = cg2(b, OP_(SUB), C(B->z0), P->ro.z);
            cg_op(b, OP_(MAX), kd, kd, C(0.3f), 0);
            cgi2(b, OP_(DIV), k, kd);
            int ex = cg2(b, OP_(SUB), C(0.5f * (B->x0 + B->x1)), P->ro.x);
            cg_op(b, OP_(MAD), ex, ex, k, P->ro.x);
            cg_op(b, OP_(SUB), ex, X, ex, 0);
            cg_op(b, OP_(ABS), ex, ex, 0, 0);
            int hw = cg2(b, OP_(MUL), k, C(0.5f * (B->x1 - B->x0) + 0.4f));
            int in = cg3(b, OP_(SSTEP), hw, cg2(b, OP_(MUL), hw, C(0.7f)), ex);
            /* the cap: a third of the wall's height, as the camera sees it */
            int cap = cg2(b, OP_(SUB), C(B->y1 * 0.3f), P->ro.y);
            cg_op(b, OP_(MAD), cap, cap, k, P->ro.y);
            cg_op(b, OP_(SUB), cap, cap, Y, 0);
            cgi2(b, OP_(MUL), cap, C(1.4f));
            cg_op(b, OP_(MIN), cap, cap, reg, 0);
            cg_op(b, OP_(MIX), reg, reg, cap, in);
            SCOPE_END
        }
        break;
    }
    default: { /* side masses framing the view */
        int ax = cg2(b, OP_(SUB), X, cg_u(B1U_U_CAMX));
        cg_op(b, OP_(ABS), ax, ax, 0, 0);
        reg = cg3(b, OP_(MAD), ax, C(0.22f), C(L->bias));
        cg_op(b, OP_(MAD), reg, Y, C(0.12f), reg);
        /* crowns sit above the trunks: thin out toward the ground */
        int low = cg3(b, OP_(SSTEP), C(3.4f), C(1.2f), Y);
        cg_op(b, OP_(MAD), reg, low, C(-1.6f), reg);
        FREE(ax, low);
        /* each tree at this layer's depth carries its own crown: the side masses recede and
         * the canopy becomes trees, each crown placed over its trunk as the camera sees it */
        float zlo = L->z < 12.0f ? 0.0f : L->z < 20.0f ? 12.5f : 22.0f, zhi = L->z < 12.0f ? 12.5f : L->z < 20.0f ? 22.0f : 1e9f;
        int ncr = 0;
        for (int i = 0; i < P->ntr; i++) if (P->tr[i].z >= zlo && P->tr[i].z < zhi) ncr++;
        if (ncr) {
            cgi2(b, OP_(SUB), reg, C(L->z < 12.0f ? 2.2f : 1.5f));
            for (int i = 0; i < P->ntr; i++) {
                const ptrunk *T = &P->tr[i];
                if (T->z < zlo || T->z >= zhi) continue;
                SCOPE_BEGIN
                b1u_rng cr;
                b1u_rng_seed(&cr, P->seed ^ (0xC20ULL + (uint64_t)i * 977ULL));
                float yc = 3.2f + T->r * 8.0f + b1u_rng_range(&cr, -0.4f, 0.8f);
                float rx = 2.2f + T->r * 5.0f + b1u_rng_range(&cr, -0.3f, 0.6f), ry = rx * b1u_rng_range(&cr, 0.62f, 0.8f);
                float ox = b1u_rng_range(&cr, -0.6f, 0.6f);
                /* the layer plane sees the crown through the camera: scale about the eye */
                int k = cg2(b, OP_(SUB), C(L->z), P->ro.z);
                int kd = cg2(b, OP_(SUB), C(T->z), P->ro.z);
                cg_op(b, OP_(MAX), kd, kd, C(0.3f), 0);
                cgi2(b, OP_(DIV), k, kd);
                int ex = cg2(b, OP_(SUB), C(T->x + ox), P->ro.x);
                cg_op(b, OP_(MAD), ex, ex, k, P->ro.x);
                cg_op(b, OP_(SUB), ex, X, ex, 0);
                int ey = cg2(b, OP_(SUB), C(yc), P->ro.y);
                cg_op(b, OP_(MAD), ey, ey, k, P->ro.y);
                cg_op(b, OP_(SUB), ey, Y, ey, 0);
                cgi2(b, OP_(DIV), ex, cg2(b, OP_(MUL), k, C(rx)));
                cgi2(b, OP_(DIV), ey, cg2(b, OP_(MUL), k, C(ry)));
                int e = cg2(b, OP_(MUL), ex, ex);
                cg_op(b, OP_(MAD), e, ey, ey, e);
                cg_op(b, OP_(SUB), e, C(1.0f), e, 0);
                cgi2(b, OP_(MUL), e, C(1.6f));
                cgi2(b, OP_(MAX), reg, e);
                SCOPE_END
            }
        }
        break;
    }
    }
    cgi2(b, OP_(ADD), macro, reg);
    cg_f(b, reg);
    /* tiles where this layer cannot reach the coverage threshold skip it (macro is the
     * strongest term; the puffs and leaves add at most 0.76) */
    int skipl = b1u_pb_label(b);
    {
        int may = cg2(b, OP_(GT), macro, C(0.66f + L->dens - 0.8f));
        b1u_pb_jmp(b, OP_(JNONE), may, skipl);
        cg_f(b, may);
    }
    /* tier 1: clumps. Painted foliage reads as overlapping scales of leaf clusters, not a grid
     * of equal balls: two offset sheets of lobed puffs of varied size, the upper sheet drawn
     * over the lower one and shading it just beneath each of its puffs. */
    float s0 = L->scale / 3.2f;
    int v0 = b1u_pb_regs(b, 5);
    int cx = cg2(b, OP_(MUL), X, C(s0)), cy = cg2(b, OP_(MUL), Y, C(s0 * 1.1f));
    cg_op(b, OP_(MAD), cx, wx, C(1.1f), cx);
    cg_op(b, OP_(MAD), cy, wx, C(-0.7f), cy);
    voro(b, v0, cx, cy, 1.0f);
    /* a puff's radius varies with its cell; its rim is lobed like a cluster of leaves */
    int r0 = cg3(b, OP_(MAD), v0 + 2, C(0.18f), C(0.34f));
    int d0 = cg1(b, OP_(MOV), v0);
    {
        int an = cg2(b, OP_(ATAN2), v0 + 4, v0 + 3);
        cg_op(b, OP_(MUL), an, an, C(7.0f), 0);
        cg_op(b, OP_(MAD), an, v0 + 2, C(43.0f), an);
        cg_op(b, OP_(SIN), an, an, 0, 0);
        cg_op(b, OP_(MAD), d0, an, C(0.045f), d0);
        cg_f(b, an);
    }
    /* the rim breaks into leaves: fine noise along it (no straight cell edges) */
    {
        int fx = cg2(b, OP_(MUL), cx, C(9.0f)), fy = cg2(b, OP_(MUL), cy, C(9.0f));
        int fn = cg2(b, OP_(NOISE2), fx, fy);
        cg_op(b, OP_(MAD), d0, fn, C(0.09f), d0);
        FREE(fx, fy, fn);
    }
    int in0 = cg3(b, OP_(SSTEP), r0, cg2(b, OP_(SUB), r0, C(0.04f)), d0);
    /* the upper sheet: finer, offset, its own cells */
    int inB, nBx, nBy, shB;
    {
        int vb = b1u_pb_regs(b, 5);
        int bx = cg3(b, OP_(MAD), cx, C(1.17f), C(0.5f)), by = cg3(b, OP_(MAD), cy, C(1.17f), C(17.37f));
        voro(b, vb, bx, by, 1.0f);
        int rb = cg3(b, OP_(MAD), vb + 2, C(0.16f), C(0.3f));
        int db = cg1(b, OP_(MOV), vb);
        int an = cg2(b, OP_(ATAN2), vb + 4, vb + 3);
        cg_op(b, OP_(MUL), an, an, C(8.0f), 0);
        cg_op(b, OP_(MAD), an, vb + 2, C(37.0f), an);
        cg_op(b, OP_(SIN), an, an, 0, 0);
        cg_op(b, OP_(MAD), db, an, C(0.04f), db);
        cg_f(b, an);
        {
            int fx = cg2(b, OP_(MUL), bx, C(9.0f)), fy = cg2(b, OP_(MUL), by, C(9.0f));
            int fn = cg2(b, OP_(NOISE2), fy, fx);
            cg_op(b, OP_(MAD), db, fn, C(0.09f), db);
            FREE(fx, fy, fn);
        }
        /* only some of the upper puffs exist: the sheet is broken, so the lower one shows */
        int keep = cg3(b, OP_(SSTEP), C(0.38f), C(0.3f), cg1(b, OP_(FRACT), cg2(b, OP_(MUL), vb + 2, C(7.31f))));
        inB = cg3(b, OP_(SSTEP), rb, cg2(b, OP_(SUB), rb, C(0.04f)), db);
        cgi2(b, OP_(MUL), inB, keep);
        nBx = cg2(b, OP_(DIV), vb + 3, rb);
        nBy = cg2(b, OP_(DIV), vb + 4, rb);
        cg_op(b, OP_(NEG), nBx, nBx, 0, 0);
        cg_op(b, OP_(NEG), nBy, nBy, 0, 0);
        /* its shadow: the puff moved down the light */
        int sy2 = cg2(b, OP_(ADD), vb + 4, cg2(b, OP_(MUL), rb, C(0.55f)));
        shB = cg2(b, OP_(LEN2), vb + 3, sy2);
        cg_op(b, OP_(SSTEP), shB, cg2(b, OP_(ADD), rb, C(0.02f)), cg2(b, OP_(SUB), rb, C(0.12f)), shB);
        cgi2(b, OP_(MUL), shB, keep);
        FREE(rb, db, keep, sy2, bx, by);
        free_voro(b, vb);
    }
    FREE(cx, cy);
    /* tier 2: clusters — smaller bumps inside the puffs */
    int v1 = b1u_pb_regs(b, 5);
    int lx = cg2(b, OP_(MUL), X, C(L->scale)), ly = cg2(b, OP_(MUL), Y, C(L->scale));
    cg_op(b, OP_(MAD), lx, wx, C(1.7f), lx);
    voro(b, v1, lx, ly, 1.0f);
    int r1 = cg3(b, OP_(MAD), v1 + 2, C(0.16f), C(0.5f));
    int in1 = cg3(b, OP_(SSTEP), r1, cg2(b, OP_(SUB), r1, C(0.08f)), v1);
    /* tier 3: leaves */
    int v2 = b1u_pb_regs(b, 5);
    int sx2 = cg2(b, OP_(MUL), lx, C(2.7f)), sy2 = cg2(b, OP_(MUL), ly, C(2.7f));
    cg_op(b, OP_(ADD), sx2, sx2, C(5.3f), 0);
    voro(b, v2, sx2, sy2, 1.0f);
    FREE(lx, ly, sx2, sy2);
    /* each fine cell holds one pointed leaf, a lens turned its own way, so a mass's edge
     * breaks into leaves, not into round dots */
    int leaf;
    {
        int an = cg2(b, OP_(MUL), v2 + 2, C(6.2832f));
        int ca = cg1(b, OP_(COS), an), sa = cg1(b, OP_(SIN), an);
        int lu = cg2(b, OP_(MUL), v2 + 3, ca);
        cg_op(b, OP_(MAD), lu, v2 + 4, sa, lu);
        int lw = cg2(b, OP_(MUL), v2 + 4, ca);
        cg_op(b, OP_(MUL), sa, v2 + 3, sa, 0);
        cgi2(b, OP_(SUB), lw, sa);
        cg_op(b, OP_(ABS), lw, lw, 0, 0);
        cgi2(b, OP_(MUL), lu, C(1.0f / 0.62f));
        cgi2(b, OP_(MUL), lu, lu);
        cg_op(b, OP_(SUB), lu, C(1.0f), lu, 0);
        cg_op(b, OP_(MAD), lw, lu, C(-0.27f), lw);
        leaf = cg3(b, OP_(SSTEP), C(0.04f), C(-0.04f), lw);
        FREE(an, ca, sa, lu, lw);
    }
    /* coverage: mass + puffs + cluster bulges + a leafy fringe */
    int inC = cg2(b, OP_(MAX), in0, inB);
    int a = cg3(b, OP_(MAD), inC, C(0.42f), macro);
    cg_op(b, OP_(MAD), a, in1, C(0.16f), a);
    cg_op(b, OP_(MAD), a, leaf, C(0.18f), a);
    float th = 0.66f + L->dens;
    cg_op(b, OP_(SSTEP), a, C(th), C(th + 0.03f), a);
    /* depth test against opaque geometry */
    int gdep = cg1(b, OP_(LDP), 7);
    int front = cg2(b, OP_(LT), zd, gdep);
    cgi2(b, OP_(MUL), a, front);
    FREE(gdep, front);
    /* puff normals (vector from the feature point to the atom, over the radius), the upper
     * sheet's where it lies, cluster bumps on top */
    const float Lx = 0.45f, Ly = 0.62f, Lz = 0.64f;
    int n0x = cg2(b, OP_(DIV), v0 + 3, r0), n0y = cg2(b, OP_(DIV), v0 + 4, r0);
    cg_op(b, OP_(NEG), n0x, n0x, 0, 0);
    cg_op(b, OP_(NEG), n0y, n0y, 0, 0);
    int ub = cg2(b, OP_(GT), inB, C(0.5f));
    cg_op(b, OP_(SEL), n0x, ub, nBx, n0x);
    cg_op(b, OP_(SEL), n0y, ub, nBy, n0y);
    int n1x = cg2(b, OP_(DIV), v1 + 3, r1), n1y = cg2(b, OP_(DIV), v1 + 4, r1);
    cg_op(b, OP_(NEG), n1x, n1x, 0, 0);
    cg_op(b, OP_(NEG), n1y, n1y, 0, 0);
    int nx = cg3(b, OP_(MAD), n1x, C(0.3f), n0x), ny = cg3(b, OP_(MAD), n1y, C(0.3f), n0y);
    cg_op(b, OP_(SEL), nx, inC, nx, n1x);
    cg_op(b, OP_(SEL), ny, inC, ny, n1y);
    int nn = cg2(b, OP_(LEN2), nx, ny);
    cg_op(b, OP_(MIN), nn, nn, C(0.999f), 0);
    int nz = cg2(b, OP_(MUL), nn, nn);
    cg_op(b, OP_(SUB), nz, C(1.0f), nz, 0);
    cg_op(b, OP_(SQRT), nz, nz, 0, 0);
    int l0 = cg2(b, OP_(MUL), nx, C(Lx));
    cg_op(b, OP_(MAD), l0, ny, C(Ly), l0);
    cg_op(b, OP_(MAD), l0, nz, C(Lz), l0);
    /* the upper sheet shades the lower just beneath its puffs */
    int shd = cg2(b, OP_(SUB), C(1.0f), ub);
    cgi2(b, OP_(MUL), shd, shB);
    cg_op(b, OP_(MAD), l0, shd, C(-0.38f), l0);
    /* the light/shadow edge is leafy, not a clean arc */
    int lj = cg2(b, OP_(SUB), C(0.5f), v2);
    cg_op(b, OP_(MAD), l0, lj, C(0.3f), l0);
    FREE(n0x, n0y, n1x, n1y, nx, ny, nn, nz, nBx, nBy, shB, ub, shd, lj, d0);
    /* outside clumps = recessed foliage: darker */
    int rec = cg2(b, OP_(SUB), C(1.0f), inC);
    cg_op(b, OP_(MAD), l0, rec, C(-0.32f), l0);
    /* gaps between clusters inside recessed areas are the darkest */
    int hole = cg2(b, OP_(SUB), C(1.0f), in1);
    cgi2(b, OP_(MUL), hole, rec);
    cg_op(b, OP_(MAD), l0, hole, C(-0.18f), l0);
    FREE(rec, hole);
    /* deep inside a mass is darker (self-shadowing) */
    int deep = cg3(b, OP_(SSTEP), C(th + 0.2f), C(th + 1.0f), macro);
    cg_op(b, OP_(MAD), l0, deep, C(-0.28f), l0);
    /* the mass's own light: sunlit crowns, cool undersides */
    cg_op(b, OP_(SUB), mlight, mlight, C(0.5f), 0);
    cg_op(b, OP_(MAD), l0, mlight, C(0.55f), l0);
    cg_f(b, mlight);
    FREE(deep, macro, r0, r1);
    /* backlight glow near the sun */
    int gx = cg2(b, OP_(SUB), P->sx, cg_u(PU_SUNSX)), gy = cg2(b, OP_(SUB), P->sy, cg_u(PU_SUNSY));
    int gd = cg2(b, OP_(LEN2), gx, gy);
    int glow = cg3(b, OP_(SSTEP), C(1.2f), C(0.15f), gd);
    cg_op(b, OP_(MAD), l0, glow, C(0.25f), l0);
    FREE(gx, gy, gd, glow);
    if (pl->leaf_light != 0.0f) cgi2(b, OP_(ADD), l0, C(pl->leaf_light));
    cg_op(b, OP_(SAT), l0, l0, 0, 0);
    /* painterly quantisation into three tones with soft steps */
    int q1 = cg3(b, OP_(SSTEP), C(0.2f), C(0.3f), l0);
    int q2 = cg3(b, OP_(SSTEP), C(0.58f), C(0.7f), l0);
    int tone = cg2(b, OP_(MUL), q1, C(0.5f));
    cg_op(b, OP_(MAD), tone, q2, C(0.5f), tone);
    /* the painter's tones are not flat: each keeps some of the form's gradient */
    cg_op(b, OP_(MIX), tone, tone, l0, C(0.3f));
    FREE(q1, q2);
    /* leaf speckles: small lit leaves on the bright side, dark gaps in shadow */
    int sp = cg2(b, OP_(MUL), v2 + 4, C(-1.0f));
    cg_op(b, OP_(SSTEP), sp, C(0.05f), C(0.25f), sp);
    cgi2(b, OP_(MUL), sp, leaf);
    int lit_side = cg3(b, OP_(SSTEP), C(0.35f), C(0.6f), l0);
    cgi2(b, OP_(MUL), sp, lit_side);
    cg_op(b, OP_(MAD), tone, sp, C(0.2f), tone);
    int gap = cg3(b, OP_(SSTEP), C(0.05f), C(0.0f), v2 + 1);
    cgi2(b, OP_(MUL), gap, in0);
    cg_op(b, OP_(MAD), tone, gap, C(-0.1f), tone);
    /* clump rim: thin darker contour where a clump overlaps what is behind it */
    int rim = cg1(b, OP_(MOV), C(0.0f)); /* painted foliage is not outlined */
    cg_op(b, OP_(SAT), tone, tone, 0, 0);
    FREE(sp, gap, leaf, lit_side, rim, in0, in1, inB, inC);
    if (L->region != 2 && L->region != 4) { free_voro(b, v1); free_voro(b, v2); }
    V3 c = ramp3(b, pl->leaf_dark, pl->leaf_mid, pl->leaf_hi, tone);
    cg_f(b, tone);
    /* per-clump hue variety */
    int hv = cg3(b, OP_(MAD), v0 + 2, C(0.16f), C(0.92f));
    cg_op(b, OP_(MAD), hv, wx, C(0.18f), hv);
    cgi2(b, OP_(MUL), c.x, hv);
    int bluev = cg3(b, OP_(MAD), wx, C(-0.06f), C(0.0f));
    cg_op(b, OP_(MAD), c.z, v0 + 2, C(0.05f), c.z);
    cgi2(b, OP_(ADD), c.z, bluev);
    FREE(hv, bluev, wx);
    free_voro(b, v0);
    if (L->region == 1) {
        V3 f = v3mix(b, c, K3(b, pl->leaf_far), C(0.5f));
        v3into(b, c, f);
    }
    if (L->haze > 0) {
        V3 h = v3mix(b, c, K3(b, pl->haze), C(L->haze));
        v3into(b, c, h);
    }
    if (L->region == 2 || L->region == 4) {
        if (L->region == 2) {
            V3 d = v3scale(b, c, C(0.7f));
            v3into(b, c, d);
        }
        /* blossoms on the foreground bushes */
        int isf = cg2(b, OP_(LT), v1 + 2, C(L->region == 4 ? 0.05f : 0.16f));
        int fb = cg3(b, OP_(SSTEP), C(0.5f), C(0.3f), v1);
        cgi2(b, OP_(MUL), isf, fb);
        int petal = cg3(b, OP_(SSTEP), C(0.0f), C(0.2f), v2 + 1);
        int ps = cg3(b, OP_(MAD), petal, C(0.35f), C(0.55f));
        cg_op(b, OP_(MAD), ps, l0, C(0.35f), ps);
        int pick = cg2(b, OP_(MUL), v1 + 2, C(12.0f));
        cg_op(b, OP_(FLOOR), pick, pick, 0, 0);
        cg_op(b, OP_(MOD), pick, pick, C(2.0f), 0);
        V3 fc0 = v3mix(b, K3(b, pl->flowers[0]), K3(b, pl->flowers[1]), pick);
        V3 fc = v3scale(b, fc0, ps);
        cg_op(b, OP_(MIX), c.x, c.x, fc.x, isf); cg_op(b, OP_(MIX), c.y, c.y, fc.y, isf); cg_op(b, OP_(MIX), c.z, c.z, fc.z, isf);
        int occ = cg1(b, OP_(LDP), 13);
        cg_op(b, OP_(MAX), occ, occ, a, 0);
        cg_op(b, OP_(STP), 13, occ, 0, 0);
    }
    if (L->region == 0 || L->region == 3) {
        int occ = cg1(b, OP_(LDP), 13);
        int a2 = cg2(b, OP_(MUL), a, C(0.7f));
        cg_op(b, OP_(MAX), occ, occ, a2, 0);
        cg_op(b, OP_(STP), 13, occ, 0, 0);
    }
    acc_over(b, a, c);
    /* leaves are in front: record their depth so later layers/post see it */
    int d7 = cg1(b, OP_(LDP), 7);
    cg_op(b, OP_(SEL), d7, cg2(b, OP_(GT), a, C(0.5f)), zd, d7);
    cg_op(b, OP_(STP), 7, d7, 0, 0);
    b1u_pb_place(b, skipl);
    SCOPE_END
}

/* foreground grass in screen space: clumped, curved, varied blades in three parallax rows */
static void fg_grass(pctx *P) {
    b1u_pb *b = P->b;
    const palette *pl = &P->pal;
    /* thin blades in clumps, as a painter flicks them in: of uneven height, curving, most in
     * the shade of the trees with a few catching the light; few stand on the paved way */
    int onpath = cg1(b, OP_(MOV), C(0.0f));
    for (int row = 0; row < 4; row++) {
        SCOPE_BEGIN
        float sc = 30.0f - row * 6.0f, base = -1.02f + row * 0.025f, hmax = 0.14f + row * 0.06f;
        if (P->s->wfeat & B1U_WF_PATH) {
            /* where the blade's foot meets the ground, and how far that is from the way */
            int ry = cg2(b, OP_(SUB), C(base), cg_u(PU_HZ));
            int down = cg2(b, OP_(LT), ry, C(-1e-3f));
            cg_op(b, OP_(MIN), ry, ry, C(-1e-3f), 0);
            int t = cg2(b, OP_(DIV), P->ro.y, ry);
            cg_op(b, OP_(NEG), t, t, 0, 0);
            int gx = cg3(b, OP_(MAD), P->sx, t, P->ro.x);
            int gz = cg3(b, OP_(MAD), cg_u(PU_FOCAL), t, P->ro.z);
            int pc = cg3(b, OP_(MAD), gz, C(0.09f), C(P->path_phase));
            cg_op(b, OP_(SIN), pc, pc, 0, 0);
            cgi2(b, OP_(MUL), pc, C(0.55f));
            int pc2 = cg3(b, OP_(MAD), gz, C(0.23f), C(1.3f));
            cg_op(b, OP_(SIN), pc2, pc2, 0, 0);
            cg_op(b, OP_(MAD), pc, pc2, C(0.25f), pc);
            cg_op(b, OP_(SUB), pc, gx, pc, 0);
            cg_op(b, OP_(ABS), pc, pc, 0, 0);
            cg_op(b, OP_(SSTEP), onpath, C(1.9f), C(1.2f), pc);
            cgi2(b, OP_(MUL), onpath, down);
            FREE(ry, down, t, gx, gz, pc, pc2);
        }
        int x = cg2(b, OP_(MUL), P->sx, C(sc));
        cg_op(b, OP_(MAD), x, cg_u(B1U_U_CAMX), C(-sc * 0.25f * (row + 1)), x);
        cg_op(b, OP_(ADD), x, x, C(row * 17.3f), 0);
        int cell = cg1(b, OP_(FLOOR), x);
        int fu = cg2(b, OP_(SUB), x, cell);
        int h = cg2(b, OP_(HASH2), cell, C(row * 3.0f + 1.0f));
        int clumpn = cg2(b, OP_(MUL), cell, C(0.11f));
        int cl = cg2(b, OP_(NOISE2), clumpn, C(row * 7.0f));
        cg_op(b, OP_(MAD), h, cl, C(1.1f), h);
        int thr = cg3(b, OP_(MAD), onpath, C(0.7f), C(0.42f - row * 0.08f));
        int present = cg2(b, OP_(GT), h, thr);
        int lean = cg2(b, OP_(HASH2), C(row * 5.0f + 2.0f), cell);
        cg_op(b, OP_(MAD), lean, lean, C(0.74f), C(-0.37f));
        int sway = cg3(b, OP_(MAD), cell, C(0.7f), cg_u(PU_WIND));
        cg_op(b, OP_(SIN), sway, sway, 0, 0);
        cg_op(b, OP_(MAD), lean, sway, C(0.08f), lean);
        int hv = cg2(b, OP_(HASH2), cell, C(row * 11.0f + 5.0f));
        int ht = cg3(b, OP_(MAD), hv, C(hmax * 0.9f), C(hmax * 0.35f));
        int v = cg2(b, OP_(SUB), P->sy, C(base));
        int vn = cg2(b, OP_(DIV), v, ht);
        /* curvature: lateral offset grows with the square of the height */
        int curve = cg2(b, OP_(MUL), vn, vn);
        int ctr = cg3(b, OP_(MAD), lean, curve, C(0.5f));
        int du = cg2(b, OP_(SUB), fu, ctr);
        cg_op(b, OP_(ABS), du, du, 0, 0);
        int w = cg2(b, OP_(SUB), C(1.0f), vn);
        /* a blade is never drawn under about a pixel wide at its foot: on a small frame a
         * painter lays fewer, bolder strokes rather than hairlines that vanish */
        int wmin = cg2(b, OP_(DIV), C(1.6f * sc), cg_u(B1U_U_HEIGHT));
        cg_op(b, OP_(MAX), wmin, wmin, C(0.12f), 0);
        cgi2(b, OP_(MUL), w, wmin);
        cg_f(b, wmin);
        /* edges a pixel soft, whatever the blade's scale */
        int px = cg2(b, OP_(DIV), C(1.4f * sc), cg_u(B1U_U_HEIGHT));
        int in = cg3(b, OP_(SSTEP), cg2(b, OP_(ADD), w, px), cg2(b, OP_(SUB), w, px), du);
        int inv = cg2(b, OP_(GT), vn, C(0.0f));
        int top = cg2(b, OP_(LT), vn, C(1.0f));
        cgi2(b, OP_(MUL), in, inv);
        cgi2(b, OP_(MUL), in, top);
        cgi2(b, OP_(MUL), in, present);
        /* colour: dark root -> mid -> tip; one blade in four catches the sun */
        int tc = cg2(b, OP_(MUL), vn, C(0.85f));
        int var = cg2(b, OP_(HASH2), cell, C(77.0f + row));
        cg_op(b, OP_(MAD), tc, var, C(0.25f), tc);
        V3 c = ramp3(b, pl->grass_dark, pl->grass_mid, pl->grass_hi, tc);
        int lit = cg2(b, OP_(GT), var, C(0.75f));
        int k = cg3(b, OP_(MAD), lit, C(0.5f), C(0.4f + 0.12f * row));
        V3 dk = v3scale(b, c, k);
        acc_over(b, in, dk);
        int occ = cg1(b, OP_(LDP), 13);
        cg_op(b, OP_(MAX), occ, occ, in, 0);
        cg_op(b, OP_(STP), 13, occ, 0, 0);
        SCOPE_END
    }
    cg_f(b, onpath);
}

/* ------------------------------------------------------------------ forest program */

/* ------------------------------------------------------------------ characters, drawn */

/*
 * Characters are drawn, not modelled: the host projects the pose to the screen, and every atom
 * paints the illustration directly in screen space, back to front, the way an animator lays
 * a cel. Each part is a tapered stroke shape filled with flat colour, a cel shadow band on the
 * side away from the sun, hatching in the shadow, and an inked outline whose weight follows
 * the figure's scale. Hair is drawn as tapered locks (fringe, spikes, falling strands) with a
 * highlight ring; the face is drawn with anime conventions (lash line, iris gradient, pupil,
 * two highlights, brows, nose tick, mouth); clothes are silhouettes with fold strokes.
 */
typedef struct {
    pctx *P;
    int f;
    int x, y;      /* pixel in screen units */
    V3 out;        /* colour being painted (in place) */
    int cov;       /* coverage of the character */
    int k;         /* screen units per metre at the figure */
    int aa, lw;    /* antialias width, ink width */
    float L2[2];   /* light direction on screen */
    int ub;        /* the figure's uniform block (scale, depth, turn, box) */
    int mask;      /* register: what may still be painted (the far limb behind the body), or -1 */
    float metal;   /* 1: shapes are painted metal (a robot's plates): a deeper shadow core and a
                    * hard specular streak on the lit side */
} fdr;

static int d2x(int f, int i) { return cg_u(B1U_R3_FIG2D + f * B1U_FIG2D_SZ + i * 2); }
static int d2y(int f, int i) { return cg_u(B1U_R3_FIG2D + f * B1U_FIG2D_SZ + i * 2 + 1); }
#define DJ(j) (j)
#define DP(k) (16 + (k))

/* tapered stroke between two screen points given in registers, radii in metres; returns the
 * distance, and the offset from the stroke's axis (for the cel shadow) in qx, qy */
static int dseg2(fdr *D, int ax, int ay, int bx_, int by_, float ra, float rb, int *qx, int *qy) {
    b1u_pb *b = D->P->b;
    int pax = cg2(b, OP_(SUB), D->x, ax), pay = cg2(b, OP_(SUB), D->y, ay);
    int bax = cg2(b, OP_(SUB), bx_, ax), bay = cg2(b, OP_(SUB), by_, ay);
    int h = cg2(b, OP_(MUL), pax, bax);
    cg_op(b, OP_(MAD), h, pay, bay, h);
    int l2 = cg2(b, OP_(MUL), bax, bax);
    cg_op(b, OP_(MAD), l2, bay, bay, l2);
    cg_op(b, OP_(MAX), l2, l2, C(1e-9f), 0);
    cgi2(b, OP_(DIV), h, l2);
    cg_op(b, OP_(SAT), h, h, 0, 0);
    cg_op(b, OP_(MUL), l2, bax, h, 0);
    cgi2(b, OP_(SUB), pax, l2);
    cg_op(b, OP_(MUL), l2, bay, h, 0);
    cgi2(b, OP_(SUB), pay, l2);
    int d = cg2(b, OP_(LEN2), pax, pay);
    cg_op(b, OP_(MIX), l2, C(ra), C(rb), h);
    cgi2(b, OP_(MUL), l2, D->k);
    cgi2(b, OP_(SUB), d, l2);
    FREE(bax, bay, h, l2);
    if (qx) { *qx = pax; *qy = pay; } else FREE(pax, pay);
    return d;
}

/* tapered stroke from point a to point b (indices) */
static int dseg(fdr *D, int a, int bb, float ra, float rb, int *qx, int *qy) {
    int f = D->f;
    return dseg2(D, d2x(f, a), d2y(f, a), d2x(f, bb), d2y(f, bb), ra, rb, qx, qy);
}

/* smooth union in place: a = smin(a, b), blend radius kk metres */
static void dsmin(fdr *D, int a, int bb, float kk) {
    b1u_pb *b = D->P->b;
    int k = cg2(b, OP_(MUL), D->k, C(kk));
    int h = cg2(b, OP_(SUB), a, bb);
    cg_op(b, OP_(ABS), h, h, 0, 0);
    cg_op(b, OP_(SUB), h, k, h, 0);
    cg_op(b, OP_(MAX), h, h, C(0.0f), 0);
    cgi2(b, OP_(DIV), h, k);
    cgi2(b, OP_(MUL), h, h);
    cgi2(b, OP_(MUL), h, k);
    cgi2(b, OP_(MIN), a, bb);
    cg_op(b, OP_(MAD), a, h, C(-0.25f), a);
    FREE(k, h);
}

/* a flat-ended panel from point a to point bb whose half-width runs wa -> wb metres (skirts,
 * back hair); returns the distance, and u (0 at a .. 1 at bb) and v (across, in half-widths) */
static int dpanel(fdr *D, int a, int bb, float wa, float wb, int *uo, int *vo) {
    b1u_pb *b = D->P->b;
    int f = D->f;
    int px = cg2(b, OP_(SUB), D->x, d2x(f, a)), py = cg2(b, OP_(SUB), D->y, d2y(f, a));
    int ex = cg2(b, OP_(SUB), d2x(f, bb), d2x(f, a)), ey = cg2(b, OP_(SUB), d2y(f, bb), d2y(f, a));
    int l = cg2(b, OP_(LEN2), ex, ey);
    cg_op(b, OP_(MAX), l, l, C(1e-5f), 0);
    cgi2(b, OP_(DIV), ex, l);
    cgi2(b, OP_(DIV), ey, l);
    int u = cg2(b, OP_(MUL), px, ex);
    cg_op(b, OP_(MAD), u, py, ey, u);   /* along, screen units */
    int v = cg2(b, OP_(MUL), px, ey);
    cg_op(b, OP_(MAD), v, py, cg1(b, OP_(NEG), ex), v); /* across, screen units */
    FREE(px, py, ex, ey);
    cgi2(b, OP_(DIV), u, l);
    int w = cg3(b, OP_(MIX), C(wa), C(wb), cg1(b, OP_(SAT), u));
    cgi2(b, OP_(MUL), w, D->k);
    int d = cg1(b, OP_(ABS), v);
    cgi2(b, OP_(SUB), d, w);
    int e = cg2(b, OP_(SUB), u, C(0.5f));
    cg_op(b, OP_(ABS), e, e, 0, 0);
    cgi2(b, OP_(SUB), e, C(0.5f));
    cgi2(b, OP_(MUL), e, l);
    cgi2(b, OP_(MAX), d, e);
    cgi2(b, OP_(DIV), v, w);
    FREE(l, w, e);
    if (uo) *uo = u; else cg_f(b, u);
    if (vo) *vo = v; else cg_f(b, v);
    return d;
}

/* paint a flat colour over the figure where m (0..1) */
static void dpaint(fdr *D, int m, float r, float g, float bl) {
    b1u_pb *b = D->P->b;
    int mm = m;
    if (D->mask >= 0) mm = cg2(b, OP_(MUL), m, D->mask);
    cg_op(b, OP_(MIX), D->out.x, D->out.x, C(r), mm);
    cg_op(b, OP_(MIX), D->out.y, D->out.y, C(g), mm);
    cg_op(b, OP_(MIX), D->out.z, D->out.z, C(bl), mm);
    if (mm != m) cg_f(b, mm);
}

/* disc around point a */
static int ddisc(fdr *D, int a, float r, float ox, float oy, int *qx, int *qy) {
    b1u_pb *b = D->P->b;
    int f = D->f;
    int x = cg2(b, OP_(SUB), D->x, d2x(f, a)), y = cg2(b, OP_(SUB), D->y, d2y(f, a));
    if (ox != 0) cg_op(b, OP_(MAD), x, D->k, C(-ox), x);
    if (oy != 0) cg_op(b, OP_(MAD), y, D->k, C(-oy), y);
    int d = cg2(b, OP_(LEN2), x, y);
    int rr = cg2(b, OP_(MUL), D->k, C(r));
    cgi2(b, OP_(SUB), d, rr);
    cg_f(b, rr);
    if (qx) { *qx = x; *qy = y; } else FREE(x, y);
    return d;
}

/* lay one shape: flat fill, cel shadow on the side away from the light (offset q, radius r),
 * hatching in the shadow, inked outline */
static void dlay(fdr *D, int d, const float *col, int qx, int qy, float rad, float shadow_k) {
    b1u_pb *b = D->P->b;
    SCOPE_BEGIN
    int in = cg2(b, OP_(SUB), C(0.0f), d);
    cgi2(b, OP_(DIV), in, D->aa);
    cg_op(b, OP_(MAD), in, in, C(0.5f), C(0.5f));
    cg_op(b, OP_(SAT), in, in, 0, 0);
    if (D->mask >= 0) cgi2(b, OP_(MUL), in, D->mask);
    V3 c = v3mov(b, K3(b, col));
    if (qx >= 0) {
        SCOPE_BEGIN
        /* shadow band: offset along the light, relative to the local radius */
        int s = cg2(b, OP_(MUL), qx, C(D->L2[0]));
        cg_op(b, OP_(MAD), s, qy, C(D->L2[1]), s);
        int rr = cg2(b, OP_(MUL), D->k, C(rad));
        cgi2(b, OP_(DIV), s, rr);
        /* cel: one hard-edged shadow tone, cooled toward violet as anime shadows are */
        int sh = cg3(b, OP_(SSTEP), C(-0.08f), C(-0.14f), s);
        cgi2(b, OP_(MUL), sh, C(shadow_k));
        cg_op(b, OP_(MIX), c.x, c.x, cg2(b, OP_(MUL), c.x, C(0.70f)), sh);
        cg_op(b, OP_(MIX), c.y, c.y, cg2(b, OP_(MUL), c.y, C(0.63f)), sh);
        cg_op(b, OP_(MIX), c.z, c.z, cg2(b, OP_(MUL), c.z, C(0.84f)), sh);
        float lum = 0.3f * col[0] + 0.59f * col[1] + 0.11f * col[2];
        if (D->metal > 0 && shadow_k > 0) {
            /* painted metal: the shadow deepens toward the far edge, and a hard bright streak
             * runs along the lit side, as mecha are cel-painted */
            SCOPE_BEGIN
            int s2 = cg3(b, OP_(SSTEP), C(-0.3f), C(-0.36f), s);
            cgi2(b, OP_(MUL), s2, C(0.55f * shadow_k));
            cg_op(b, OP_(MIX), c.x, c.x, cg2(b, OP_(MUL), c.x, C(0.62f)), s2);
            cg_op(b, OP_(MIX), c.y, c.y, cg2(b, OP_(MUL), c.y, C(0.6f)), s2);
            cg_op(b, OP_(MIX), c.z, c.z, cg2(b, OP_(MUL), c.z, C(0.7f)), s2);
            int hl = cg3(b, OP_(SSTEP), C(0.11f), C(0.14f), s);
            cgi2(b, OP_(MUL), hl, cg3(b, OP_(SSTEP), C(0.29f), C(0.25f), s));
            cgi2(b, OP_(MUL), hl, C(0.8f * D->metal * shadow_k));
            cg_op(b, OP_(MIX), c.x, c.x, C(fminf(col[0] * 1.25f + 0.3f, 1.0f)), hl);
            cg_op(b, OP_(MIX), c.y, c.y, C(fminf(col[1] * 1.25f + 0.3f, 1.0f)), hl);
            cg_op(b, OP_(MIX), c.z, c.z, C(fminf(col[2] * 1.25f + 0.32f, 1.0f)), hl);
            SCOPE_END
        } else if (lum < 0.22f && shadow_k > 0) {
            /* a dark cloth (a black uniform, dark hair) shows its form by a lit band, cooled */
            int hl = cg3(b, OP_(SSTEP), C(0.3f), C(0.36f), s);
            cgi2(b, OP_(MUL), hl, C(0.55f * shadow_k));
            cg_op(b, OP_(MIX), c.x, c.x, C(col[0] * 1.7f + 0.07f), hl);
            cg_op(b, OP_(MIX), c.y, c.y, C(col[1] * 1.7f + 0.08f), hl);
            cg_op(b, OP_(MIX), c.z, c.z, C(col[2] * 1.7f + 0.12f), hl);
        }
        SCOPE_END
    }
    cg_op(b, OP_(MIX), D->out.x, D->out.x, c.x, in);
    cg_op(b, OP_(MIX), D->out.y, D->out.y, c.y, in);
    cg_op(b, OP_(MIX), D->out.z, D->out.z, c.z, in);
    v3free(b, c);
    cgi2(b, OP_(MAX), D->cov, in);
    /* ink outline, pressure varying along the contour */
    {
    SCOPE_BEGIN
    int ad = cg1(b, OP_(ABS), d);
    int pr = cg2(b, OP_(NOISE2), cg2(b, OP_(DIV), D->x, cg2(b, OP_(MUL), D->aa, C(14.0f))), cg2(b, OP_(DIV), D->y, cg2(b, OP_(MUL), D->aa, C(14.0f))));
    cg_op(b, OP_(MAD), pr, pr, C(0.6f), C(1.0f));
    cgi2(b, OP_(MUL), pr, D->lw);
    int e = cg2(b, OP_(ADD), pr, D->aa);
    int ln = cg3(b, OP_(SSTEP), e, pr, ad);
    if (D->mask >= 0) cgi2(b, OP_(MUL), ln, D->mask);
    cg_op(b, OP_(MIX), D->out.x, D->out.x, C(0.10f), ln);
    cg_op(b, OP_(MIX), D->out.y, D->out.y, C(0.08f), ln);
    cg_op(b, OP_(MIX), D->out.z, D->out.z, C(0.12f), ln);
    cgi2(b, OP_(MAX), D->cov, ln);
    SCOPE_END
    }
    SCOPE_END
}

/* a stroke shape: dseg + dlay */
static void dstroke(fdr *D, int a, int bb, float ra, float rb, const float *col, float sk) {
    b1u_pb *b = D->P->b;
    SCOPE_BEGIN
    int qx, qy;
    int d = dseg(D, a, bb, ra, rb, &qx, &qy);
    dlay(D, d, col, qx, qy, ra > rb ? ra : rb, sk);
    SCOPE_END
}

/* an ink-only line (folds, collars): a thin stroke without fill */
static void dline(fdr *D, int a, int bb, float w) {
    b1u_pb *b = D->P->b;
    SCOPE_BEGIN
    int d = dseg(D, a, bb, 0, 0, NULL, NULL);
    int ww = cg2(b, OP_(MUL), D->lw, C(w));
    int e = cg2(b, OP_(ADD), ww, D->aa);
    int ln = cg3(b, OP_(SSTEP), e, ww, d);
    cg_op(b, OP_(MIX), D->out.x, D->out.x, C(0.10f), ln);
    cg_op(b, OP_(MIX), D->out.y, D->out.y, C(0.08f), ln);
    cg_op(b, OP_(MIX), D->out.z, D->out.z, C(0.12f), ln);
    SCOPE_END
}

/* a tapered lock of hair from the crown region: offsets in head radii relative to point a */
static inline void dlock(fdr *D, int a, float R, float x0, float y0, float x1, float y1, float w, const float *col) {
    b1u_pb *b = D->P->b;
    int f = D->f;
    SCOPE_BEGIN
    int ax = cg3(b, OP_(MAD), D->k, C(x0 * R), d2x(f, a)), ay = cg3(b, OP_(MAD), D->k, C(y0 * R), d2y(f, a));
    int bx = cg3(b, OP_(MAD), D->k, C(x1 * R), d2x(f, a)), by = cg3(b, OP_(MAD), D->k, C(y1 * R), d2y(f, a));
    int pax = cg2(b, OP_(SUB), D->x, ax), pay = cg2(b, OP_(SUB), D->y, ay);
    cgi2(b, OP_(SUB), bx, ax);
    cgi2(b, OP_(SUB), by, ay);
    int h = cg2(b, OP_(MUL), pax, bx);
    cg_op(b, OP_(MAD), h, pay, by, h);
    int l2 = cg2(b, OP_(MUL), bx, bx);
    cg_op(b, OP_(MAD), l2, by, by, l2);
    cg_op(b, OP_(MAX), l2, l2, C(1e-9f), 0);
    cgi2(b, OP_(DIV), h, l2);
    cg_op(b, OP_(SAT), h, h, 0, 0);
    cg_op(b, OP_(MAD), pax, bx, cg1(b, OP_(NEG), h), pax);
    cg_op(b, OP_(MAD), pay, by, cg1(b, OP_(NEG), h), pay);
    int d = cg2(b, OP_(LEN2), pax, pay);
    /* lock profile: full at the root, a sharp tip */
    int wr = cg2(b, OP_(SUB), C(1.0f), h);
    cg_op(b, OP_(SQRT), wr, wr, 0, 0);
    cgi2(b, OP_(MUL), wr, D->k);
    cgi2(b, OP_(MUL), wr, C(w * R));
    cgi2(b, OP_(SUB), d, wr);
    dlay(D, d, col, pax, pay, w * R, 0.8f);
    SCOPE_END
}

/* coverage (0..1) of a shape from its screen distance: the same soft edge dlay lays */
static int dcov(fdr *D, int d) {
    b1u_pb *b = D->P->b;
    int in = cg2(b, OP_(DIV), d, D->aa);
    cg_op(b, OP_(MAD), in, in, C(-0.5f), C(0.5f));
    cg_op(b, OP_(SAT), in, in, 0, 0);
    return in;
}

/* soft inside test in local units: 1 where v < 0, over about a pixel (px: a pixel in local units) */
static int dins(fdr *D, int v, int px) {
    b1u_pb *b = D->P->b;
    int m = cg2(b, OP_(DIV), v, px);
    cg_op(b, OP_(MAD), m, m, C(-0.6f), C(0.5f));
    cg_op(b, OP_(SAT), m, m, 0, 0);
    return m;
}

/* a local frame on the figure: origin at point o, "up" from point a toward o, in units of sc
 * screen units; returns lx (right) and ly (up) */
static void dframe_g(fdr *D, int o, int a, int sc, float grav, int *lx, int *ly);
static void dframe(fdr *D, int o, int a, int sc, int *lx, int *ly) { dframe_g(D, o, a, sc, 0.0f, lx, ly); }

/* the same, with "up" swung by grav (0..1) toward the screen's up: for what hangs, as hair */
static void dframe_g(fdr *D, int o, int a, int sc, float grav, int *lx, int *ly) {
    b1u_pb *b = D->P->b;
    int f = D->f;
    int ux = cg2(b, OP_(SUB), d2x(f, o), d2x(f, a)), uy = cg2(b, OP_(SUB), d2y(f, o), d2y(f, a));
    int l = cg2(b, OP_(LEN2), ux, uy);
    if (grav > 0) {
        cg_op(b, OP_(MAX), l, l, C(1e-6f), 0);
        cgi2(b, OP_(DIV), ux, l);
        cgi2(b, OP_(DIV), uy, l);
        cgi2(b, OP_(MUL), ux, C(1.0f - grav));
        cg_op(b, OP_(MAD), uy, uy, C(1.0f - grav), C(grav));
        cg_op(b, OP_(LEN2), l, ux, uy, 0);
    }
    cg_op(b, OP_(MAX), l, l, C(1e-6f), 0);
    cgi2(b, OP_(MUL), l, sc);
    cgi2(b, OP_(DIV), ux, l);
    cgi2(b, OP_(DIV), uy, l);
    int px = cg2(b, OP_(SUB), D->x, d2x(f, o)), py = cg2(b, OP_(SUB), D->y, d2y(f, o));
    int nux = cg1(b, OP_(NEG), ux);
    int X = cg2(b, OP_(MUL), px, uy);
    cg_op(b, OP_(MAD), X, py, nux, X);
    int Y = cg2(b, OP_(MUL), px, ux);
    cg_op(b, OP_(MAD), Y, py, uy, Y);
    FREE(ux, uy, l, px, py, nux);
    *lx = X;
    *ly = Y;
}

/* a lock (or limb) in local units from (x0,y0) to (x1,y1), half-width w0 at the root running
 * to w1 at the end; returns the distance in local units */
static int llock(fdr *D, int lx, int ly, float x0, float y0, float x1, float y1, float w0, float w1) {
    b1u_pb *b = D->P->b;
    float bx = x1 - x0, by = y1 - y0, bb = bx * bx + by * by;
    if (bb < 1e-9f) bb = 1e-9f;
    int px = cg2(b, OP_(SUB), lx, C(x0)), py = cg2(b, OP_(SUB), ly, C(y0));
    int h = cg2(b, OP_(MUL), px, C(bx / bb));
    cg_op(b, OP_(MAD), h, py, C(by / bb), h);
    cg_op(b, OP_(SAT), h, h, 0, 0);
    cg_op(b, OP_(MAD), px, h, C(-bx), px);
    cg_op(b, OP_(MAD), py, h, C(-by), py);
    int d = cg2(b, OP_(LEN2), px, py);
    cg_op(b, OP_(MIX), h, C(w0), C(w1), h);
    cgi2(b, OP_(SUB), d, h);
    FREE(px, py, h);
    return d;
}

/* smooth union in local units: a = smin(a, bb), blend kk */
static void lsmin(fdr *D, int a, int bb, float kk) {
    b1u_pb *b = D->P->b;
    int h = cg2(b, OP_(SUB), a, bb);
    cg_op(b, OP_(ABS), h, h, 0, 0);
    cg_op(b, OP_(SUB), h, C(kk), h, 0);
    cg_op(b, OP_(MAX), h, h, C(0.0f), 0);
    cgi2(b, OP_(MUL), h, h);
    cgi2(b, OP_(MIN), a, bb);
    cg_op(b, OP_(MAD), a, h, C(-0.25f / kk), a);
    cg_f(b, h);
}

/* a register point between two figure points: p = a + t (bb - a) */
static void dlerp(fdr *D, int a, int bb, float t, int *px, int *py) {
    b1u_pb *b = D->P->b;
    int f = D->f;
    *px = cg3(b, OP_(MIX), d2x(f, a), d2x(f, bb), C(t));
    *py = cg3(b, OP_(MIX), d2y(f, a), d2y(f, bb), C(t));
}

/* world depth of a joint (the camera looks along +z) */
static int djz(fdr *D, int j) { return cg_u(B1U_R3_FIG + (D->f * B1U_FIG_JOINTS + j) * 3 + 2); }

/* the figure's look, resolved once: build, outfit and the palette lit by the world */
typedef struct {
    const b1u_figure_look *L;
    int fem, outfit, fight, talk;
    float G, Lm, Hd, hs, R;
    float skin[3], skin_sh[3], hair[3], top[3], top2[3], bot[3], belt[3], cape[3], hood[3], shoe[3], sock[3], scarf[3];
    float lash[3], brow[3], lightk[3];
    int gj, gr, gp, gs, gb, gc, gh, has_top;
    float sleeve, flare_s, flare_p, flare_r;
} fsty;

/* the fringe's lower edge (head units) at hx: pointed locks fanning out from the crown; w is 0
 * in a lock's middle and 1 at the notch between two locks */
static int dbangs(fdr *D, const fsty *S, int hx, int hy, int turn, int *wo) {
    b1u_pb *b = D->P->b;
    int st = S->L->hair_style;
    float n = st == B1U_HAIR_SPIKY ? 1.7f : st == B1U_HAIR_SHORT ? 2.0f : st == B1U_HAIR_BOB ? 3.2f : 2.4f;
    float gap = st == B1U_HAIR_BOB ? 0.2f : 0.5f, dep = st == B1U_HAIR_BOB ? 0.16f : st == B1U_HAIR_SPIKY ? 0.5f : 0.44f;
    float ph = 0.5f + 0.37f * (float)(S->L->hair_style) + 0.13f * (float)D->f;
    int s = cg2(b, OP_(MUL), turn, C(-0.25f));
    cgi2(b, OP_(ADD), s, hx);
    int fan = cg3(b, OP_(MAD), hy, C(-0.4f), C(1.3f));
    cgi2(b, OP_(MUL), s, fan);
    cg_op(b, OP_(MAD), s, s, C(n), C(ph));
    int cell = cg1(b, OP_(FLOOR), s);
    int w = cg2(b, OP_(SUB), s, cell);
    cgi2(b, OP_(SUB), w, C(0.5f));
    cg_op(b, OP_(ABS), w, w, 0, 0);
    cgi2(b, OP_(MUL), w, C(2.0f));
    int dv = cg2(b, OP_(HASH2), cell, C(31.0f + D->f));
    cg_op(b, OP_(MAD), dv, dv, C(0.4f), C(0.75f));
    /* the middle locks are the longest */
    int mid = cg2(b, OP_(MUL), hx, hx);
    cg_op(b, OP_(MAD), mid, mid, C(-0.3f), C(1.0f));
    cgi2(b, OP_(MUL), dv, mid);
    /* convex sides, sharp tips */
    int t = cg2(b, OP_(SUB), C(1.0f), w);
    cg_op(b, OP_(MAX), t, t, C(0.0f), 0);
    cg_op(b, OP_(POW), t, t, C(0.7f), 0);
    cgi2(b, OP_(MUL), t, dv);
    int bnd = cg3(b, OP_(MAD), t, C(-dep), C(gap));
    FREE(s, fan, cell, dv, mid, t);
    *wo = w;
    return bnd;
}

/* resolve the figure's look: build, outfit, the palette lit by the world */
static void fig_style(fsty *S, const pctx *P, const b1u_figure_look *L, const b1u_scene *sc) {
    memset(S, 0, sizeof *S);
    S->L = L;
    S->outfit = L->outfit;
    S->fight = sc->nfigures == 2 && sc->fig_mode == 0;
    S->talk = sc->fig_mode == B1U_SOLO_TALK;
    const palette *pl = &P->pal;
    for (int i = 0; i < 3; i++) S->lightk[i] = 0.55f + 0.45f * pl->sun[i];
    S->gj = S->gr = S->gp = S->gs = S->gb = S->gc = S->gh = -1;
    S->sleeve = 0.8f;
    for (int g = 0; g < L->ngarm; g++) {
        int ty = (int)L->garm[g].type;
        float cc[3], c2[3];
        for (int i = 0; i < 3; i++) {
            cc[i] = L->garm[g].color[i] * S->lightk[i];
            c2[i] = L->garm[g].color2[i] * S->lightk[i];
        }
        if (ty == B1U_GARM_JACKET || ty == B1U_GARM_ROBE) {
            if (ty == B1U_GARM_JACKET) S->gj = g; else S->gr = g;
            memcpy(S->top, cc, sizeof cc);
            memcpy(S->top2, c2, sizeof c2);
            S->sleeve = L->garm[g].sleeve;
        }
        if (ty == B1U_GARM_PANTS) { S->gp = g; memcpy(S->bot, cc, sizeof cc); }
        if (ty == B1U_GARM_SKIRT) { S->gs = g; memcpy(S->bot, cc, sizeof cc); }
        if (ty == B1U_GARM_BELT) { S->gb = g; memcpy(S->belt, cc, sizeof cc); }
        if (ty == B1U_GARM_CAPE) { S->gc = g; memcpy(S->cape, cc, sizeof cc); }
        if (ty == B1U_GARM_HOOD) { S->gh = g; memcpy(S->hood, cc, sizeof cc); }
    }
    S->has_top = S->gj >= 0 || S->gr >= 0;
    /* build: from the genome, or (scenes written before it was recorded) read from the outfit */
    int st = L->hair_style;
    S->fem = L->fem == 1 || (L->fem == 0 && (S->gs >= 0 || st == B1U_HAIR_LONG || st == B1U_HAIR_PONY || st == B1U_HAIR_BOB));
    float hs = L->height > 0 ? L->height / 1.75f : 1.0f;
    S->hs = hs;
    S->G = (L->girth > 0 ? L->girth : 1.0f) * hs;
    S->Lm = (L->limb > 0 ? L->limb : 1.0f) * hs;
    S->Hd = L->head > 0 ? L->head : 1.0f;
    S->R = 0.105f * S->Hd * hs;
    S->flare_s = S->gs >= 0 ? L->garm[S->gs].flare * hs : 0.0f;
    S->flare_p = S->gp >= 0 ? L->garm[S->gp].flare : 0.0f;
    S->flare_r = S->gr >= 0 ? L->garm[S->gr].flare * hs : 0.0f;
    const int school = S->outfit == B1U_OUTFIT_SAILOR || S->outfit == B1U_OUTFIT_GAKURAN;
    for (int i = 0; i < 3; i++) {
        float k = S->lightk[i];
        S->skin[i] = L->skin[i] * k;
        S->hair[i] = L->hair[i] * k;
        S->shoe[i] = (school ? (i == 0 ? 0.27f : i == 1 ? 0.16f : 0.11f) : 0.17f) * k;
        S->sock[i] = (i == 2 ? 0.2f : 0.12f) * k;
        S->scarf[i] = (i == 0 ? 0.82f : i == 1 ? 0.14f : 0.17f) * k;
        S->lash[i] = (i == 0 ? 0.09f : i == 1 ? 0.06f : 0.08f) + 0.12f * L->hair[i];
        S->brow[i] = L->hair[i] * 0.55f * k;
        if (!S->has_top) S->top2[i] = S->skin[i];
    }
    S->skin_sh[0] = S->skin[0] * 0.88f;
    S->skin_sh[1] = S->skin[1] * 0.72f;
    S->skin_sh[2] = S->skin[2] * 0.74f;
}

static void fig_fall(fdr *D, const fsty *S, int over);

/* ---- behind the body: cape, tail, and the hair that falls behind the shoulders ---- */
static void fig_back(fdr *D, const fsty *S) {
    const b1u_figure_look *L = S->L;
    if (S->gc >= 0) dstroke(D, DP(B1U_FP_CAPETOP), DP(B1U_FP_CAPEBOT), 0.17f * S->G, 0.3f * S->G, S->cape, 1.0f);
    if (L->tail > 0) {
        dstroke(D, DP(B1U_FP_TAIL0), DP(B1U_FP_TAIL1), 0.04f, 0.055f, S->hair, 0.8f);
        dstroke(D, DP(B1U_FP_TAIL1), DP(B1U_FP_TAIL2), 0.055f, 0.05f, S->hair, 0.8f);
        dstroke(D, DP(B1U_FP_TAIL2), DP(B1U_FP_TAIL3), 0.05f, 0.012f, S->hair, 0.8f);
    }
    fig_fall(D, S, 0);
}

/* the hair's fall below the head (long, bob or tail). It is laid behind the body, and laid
 * again over the back by fig_fall_over when the face turns away */
static int has_fall(const fsty *S) {
    int st = S->L->hair_style;
    return S->gh < 0 && (st == B1U_HAIR_LONG || st == B1U_HAIR_BOB || st == B1U_HAIR_PONY);
}

static void fig_fall(fdr *D, const fsty *S, int over) {
    b1u_pb *b = D->P->b;
    const b1u_figure_look *L = S->L;
    int st = L->hair_style;
    if (!has_fall(S)) return;
    SCOPE_BEGIN
    int Rk = cg2(b, OP_(MUL), D->k, C(S->R));
    int hx, hy;
    /* it hangs: its axis is the head's, swung most of the way toward straight down, so a
     * bowed head's hair falls toward the ground and not out along the back */
    dframe_g(D, DJ(3), DJ(2), Rk, 0.7f, &hx, &hy);
    int turn = cg_u(D->ub + 2);
    float back[3];
    /* behind the body it is in the body's shade; over the back, in the head's own light */
    for (int i = 0; i < 3; i++) back[i] = S->hair[i] * (over ? 0.95f : 0.8f);
    int d;
    if (st == B1U_HAIR_PONY) {
        /* a high tail: out from the back of the crown, falling in a curve; it swings to the
         * side of the head away from where the character faces */
        int tx = cg3(b, OP_(MAD), turn, C(1.3f), hx);
        d = llock(D, tx, hy, 0.35f, 0.85f, 1.05f, 0.35f, 0.3f, 0.36f);
        int d2 = llock(D, tx, hy, 1.05f, 0.35f, 1.0f, -1.9f, 0.4f, 0.02f);
        lsmin(D, d, d2, 0.3f);
        cg_f(b, d2);
        cg_f(b, tx);
    } else {
        /* the fall: from the crown down past the shoulders, a little wider as it falls, the
         * ends cut in points */
        float len = st == B1U_HAIR_LONG ? 1.0f + L->hair_len / S->R : 1.05f;
        float wid = st == B1U_HAIR_LONG ? 1.1f : 1.14f, tip = st == B1U_HAIR_LONG ? 0.45f : 0.12f;
        int ax = cg1(b, OP_(ABS), hx);
        int sp = cg2(b, OP_(SUB), C(0.1f), hy);
        cg_op(b, OP_(MAX), sp, sp, C(0.0f), 0);
        cg_op(b, OP_(MAD), sp, sp, C(st == B1U_HAIR_LONG ? -0.06f : -0.03f), C(-wid));
        d = cg2(b, OP_(ADD), ax, sp);
        int s = cg3(b, OP_(MAD), hx, C(1.7f), C(0.5f));
        cg_op(b, OP_(FRACT), s, s, 0, 0);
        cgi2(b, OP_(SUB), s, C(0.5f));
        cg_op(b, OP_(ABS), s, s, 0, 0);
        int end = cg3(b, OP_(MAD), s, C(2.0f * tip), C(-len)); /* lowest in a lock's middle */
        cgi2(b, OP_(SUB), end, hy);
        cgi2(b, OP_(MAX), d, end);
        int top = cg2(b, OP_(SUB), hy, C(0.3f));
        cgi2(b, OP_(MAX), d, top);
        int cap = cg2(b, OP_(SUB), hy, C(0.14f));
        cg_op(b, OP_(LEN2), cap, hx, cap, 0);
        cgi2(b, OP_(SUB), cap, C(1.14f));
        cgi2(b, OP_(MIN), d, cap);
        FREE(ax, sp, s, end, top, cap);
    }
    cgi2(b, OP_(MUL), d, Rk);
    int qx = cg2(b, OP_(MUL), hx, Rk), qy = cg2(b, OP_(MUL), hy, Rk);
    dlay(D, d, back, qx, qy, S->R * 4.0f, 0.9f);
    /* strands: darker partings rising from the notches between the ends */
    if (st != B1U_HAIR_PONY) {
        int s = cg3(b, OP_(MAD), hx, C(1.7f), C(0.0f));
        cg_op(b, OP_(FRACT), s, s, 0, 0);
        cgi2(b, OP_(SUB), s, C(0.5f));
        cg_op(b, OP_(ABS), s, s, 0, 0);
        int ln = cg3(b, OP_(SSTEP), C(0.035f), C(0.015f), s);
        cgi2(b, OP_(MUL), ln, cg3(b, OP_(SSTEP), C(-0.4f), C(-1.2f), hy));
        cgi2(b, OP_(MUL), ln, dcov(D, d));
        cgi2(b, OP_(MUL), ln, C(0.6f));
        dpaint(D, ln, back[0] * 0.55f, back[1] * 0.55f, back[2] * 0.6f);
    }
    SCOPE_END
}

/* seen from behind, the fall lies over the back: lay it again over the torso, as much as the
 * face is turned away (none when it faces us, so a front view is unchanged) */
static void fig_fall_over(fdr *D, const fsty *S) {
    b1u_pb *b = D->P->b;
    if (!has_fall(S)) return;
    SCOPE_BEGIN
    int bk = cg3(b, OP_(SSTEP), C(0.15f), C(0.5f), cg_u(D->ub + 8)); /* 1 - the head's fv */
    int on = cg2(b, OP_(GT), bk, C(0.004f));
    int skip = b1u_pb_label(b);
    b1u_pb_jmp(b, OP_(JNONE), on, skip);
    cg_f(b, on);
    int m0 = D->mask;
    if (m0 >= 0) cgi2(b, OP_(MUL), bk, m0);
    D->mask = bk;
    fig_fall(D, S, 1);
    D->mask = m0;
    b1u_pb_place(b, skip);
    SCOPE_END
}

/* ---- legs: thigh and calf in one shape, socks, trousers, shoes; the far leg goes behind ---- */
static void fig_legs(fdr *D, const fsty *S) {
    b1u_pb *b = D->P->b;
    int f = D->f;
    SCOPE_BEGIN
    float Lm = S->Lm;
    int legcov = cg1(b, OP_(MOV), C(0.0f));
    int zf = cg2(b, OP_(SUB), djz(D, 14), djz(D, 11));
    cg_op(b, OP_(SSTEP), zf, C(0.0f), C(0.06f), zf); /* 1: the right leg is behind the left */
    for (int side = 0; side < 2; side++) {
        int hp = side ? 13 : 10, kn = side ? 14 : 11, an = side ? 15 : 12;
        int heel = DP(side ? B1U_FP_HEELR : B1U_FP_HEELL), toe = DP(side ? B1U_FP_TOER : B1U_FP_TOEL);
        int hem = DP(side ? B1U_FP_PHEMR : B1U_FP_PHEML);
        SCOPE_BEGIN
        if (side) {
            D->mask = cg2(b, OP_(MUL), zf, legcov);
            cg_op(b, OP_(MAD), D->mask, D->mask, C(-1.0f), C(1.0f));
        }
        float rt = (S->fem ? 0.074f : 0.07f) * Lm, rk = 0.046f * Lm, rc = (S->fem ? 0.05f : 0.052f) * Lm, ra = 0.03f * Lm;
        int qx, qy, qx2, qy2, d2;
        int dl;
        {
            int cx, cy;
            dlerp(D, DJ(kn), DJ(an), 0.3f, &cx, &cy);
            dl = dseg(D, DJ(hp), DJ(kn), rt, rk, &qx, &qy);
            d2 = dseg2(D, d2x(f, DJ(kn)), d2y(f, DJ(kn)), cx, cy, rk, rc, &qx2, &qy2);
            int d3 = dseg2(D, cx, cy, d2x(f, DJ(an)), d2y(f, DJ(an)), rc, ra, NULL, NULL);
            cgi2(b, OP_(MIN), d2, d3);
            int lt = cg2(b, OP_(LT), d2, dl);
            cg_op(b, OP_(SEL), qx, lt, qx2, qx);
            cg_op(b, OP_(SEL), qy, lt, qy2, qy);
            dsmin(D, dl, d2, 0.03f);
            FREE(cx, cy, d3, lt);
        }
        if (S->gp >= 0) {
            /* trousers: straight, a little loose, breaking over the shoe */
            SCOPE_BEGIN
            float pw = 0.02f, fl = S->flare_p;
            int p1 = dseg(D, DJ(hp), DJ(kn), rt + pw, rk + pw + 0.004f, NULL, NULL);
            int p2 = dseg(D, DJ(kn), hem, rk + pw + 0.004f, rk + pw + 0.008f + fl, NULL, NULL);
            cgi2(b, OP_(MIN), p1, p2);
            cg_f(b, p2);
            dlay(D, p1, S->bot, qx, qy, 0.09f * Lm, 1.0f);
            dline(D, DJ(kn), hem, 0.5f); /* crease */
            cgi2(b, OP_(MIN), dl, p1);
            SCOPE_END
        } else {
            dlay(D, dl, S->skin, qx, qy, 0.09f * Lm, 0.9f);
            if (S->outfit == B1U_OUTFIT_SAILOR) {
                /* knee socks: the calf below a line just under the knee */
                SCOPE_BEGIN
                int tx, ty;
                dlerp(D, DJ(kn), DJ(an), 0.12f, &tx, &ty);
                int ex = cg2(b, OP_(SUB), d2x(f, DJ(an)), d2x(f, DJ(kn))), ey = cg2(b, OP_(SUB), d2y(f, DJ(an)), d2y(f, DJ(kn)));
                int el = cg2(b, OP_(LEN2), ex, ey);
                cg_op(b, OP_(MAX), el, el, C(1e-6f), 0);
                int pr = cg2(b, OP_(SUB), D->x, tx);
                cgi2(b, OP_(MUL), pr, ex);
                cg_op(b, OP_(SUB), ex, D->y, ty, 0);
                cg_op(b, OP_(MAD), pr, ex, ey, pr);
                cgi2(b, OP_(DIV), pr, el);
                cg_op(b, OP_(NEG), pr, pr, 0, 0);
                FREE(tx, ty, ex, ey, el);
                cgi2(b, OP_(MAX), pr, d2);
                dlay(D, pr, S->sock, qx2, qy2, 0.07f * Lm, 1.0f);
                SCOPE_END
            }
        }
        FREE(qx, qy, qx2, qy2, d2);
        /* shoes: heel to toe, sitting on the ground */
        {
            SCOPE_BEGIN
            int sk = cg2(b, OP_(MUL), D->k, C(0.042f * Lm));
            int hy_ = cg2(b, OP_(SUB), d2y(f, heel), sk);
            int ty_ = cg2(b, OP_(SUB), d2y(f, toe), sk);
            cg_f(b, sk);
            int sx, sy;
            int ds = dseg2(D, d2x(f, heel), hy_, d2x(f, toe), ty_, 0.042f * Lm, 0.032f * Lm, &sx, &sy);
            FREE(hy_, ty_);
            dlay(D, ds, S->shoe, sx, sy, 0.05f * Lm, 0.6f);
            cgi2(b, OP_(MIN), dl, ds);
            SCOPE_END
        }
        if (!side) {
            int c = dcov(D, dl);
            cgi2(b, OP_(MAX), legcov, c);
        }
        SCOPE_END
        D->mask = -1;
    }
    SCOPE_END
}

/* ---- the skirt: pleats fanning from the waist, alternate pleats in shadow, a zigzag hem ---- */
static void fig_skirt(fdr *D, const fsty *S) {
    b1u_pb *b = D->P->b;
    int f = D->f;
    if (S->gs < 0) return;
    SCOPE_BEGIN
    const int pleated = S->outfit == B1U_OUTFIT_SAILOR || (int)S->L->garm[S->gs].pattern != 0 || S->L->garm[S->gs].length < 0.6f;
    int ax, ay;
    dlerp(D, DJ(0), DJ(1), 0.22f, &ax, &ay);
    int ex = cg2(b, OP_(SUB), d2x(f, DP(B1U_FP_SKIRTHEM)), ax), ey = cg2(b, OP_(SUB), d2y(f, DP(B1U_FP_SKIRTHEM)), ay);
    int l = cg2(b, OP_(LEN2), ex, ey);
    cg_op(b, OP_(MAX), l, l, C(1e-5f), 0);
    cgi2(b, OP_(DIV), ex, l);
    cgi2(b, OP_(DIV), ey, l);
    int px = cg2(b, OP_(SUB), D->x, ax), py = cg2(b, OP_(SUB), D->y, ay);
    FREE(ax, ay);
    int u = cg2(b, OP_(MUL), px, ex);
    cg_op(b, OP_(MAD), u, py, ey, u);
    int v = cg2(b, OP_(MUL), px, ey);
    cg_op(b, OP_(NEG), ex, ex, 0, 0);
    cg_op(b, OP_(MAD), v, py, ex, v);
    FREE(px, py);
    cgi2(b, OP_(DIV), u, l); /* 0 at the waist .. 1 at the hem */
    float wa = (S->fem ? 0.135f : 0.145f) * S->G, wb = 0.16f * S->G + S->flare_s + 0.03f;
    int w = cg1(b, OP_(SAT), u);
    {
        /* an A-line: the flare grows fastest below the hips */
        int bel = cg2(b, OP_(MUL), w, w);
        cg_op(b, OP_(MIX), w, C(wa), C(wb), w);
        cg_op(b, OP_(MAD), w, bel, C(0.02f), w);
        cgi2(b, OP_(MUL), w, D->k);
        cg_f(b, bel);
    }
    int d = cg1(b, OP_(ABS), v);
    cgi2(b, OP_(SUB), d, w);
    int s = cg2(b, OP_(DIV), v, w);
    cgi2(b, OP_(MUL), s, C(pleated ? 5.0f : 2.0f));
    int pw = cg1(b, OP_(FRACT), s);
    cgi2(b, OP_(SUB), pw, C(0.5f));
    cg_op(b, OP_(ABS), pw, pw, 0, 0);
    cgi2(b, OP_(MUL), pw, C(2.0f)); /* 1 at a fold */
    {
        int hm = cg2(b, OP_(SUB), u, C(1.0f));
        cgi2(b, OP_(MUL), hm, l);
        int zz = cg2(b, OP_(SUB), C(1.0f), pw);
        cgi2(b, OP_(MUL), zz, D->k);
        cg_op(b, OP_(MAD), hm, zz, C(pleated ? -0.022f : -0.008f), hm);
        cgi2(b, OP_(MAX), d, hm);
        cg_op(b, OP_(MUL), hm, u, l, 0);
        cg_op(b, OP_(NEG), hm, hm, 0, 0);
        cgi2(b, OP_(MAX), d, hm);
        FREE(hm, zz, l);
    }
    {
        SCOPE_BEGIN
        int qx = cg2(b, OP_(MUL), v, ey), qy = cg2(b, OP_(MUL), v, ex);
        dlay(D, d, S->bot, qx, qy, (wa + wb) * 1.2f, 1.0f);
        SCOPE_END
    }
    FREE(v, ex, ey);
    int in = dcov(D, d);
    if (pleated) {
        /* every other pleat turns its face away from the light */
        int odd = cg2(b, OP_(MUL), s, C(0.5f));
        cg_op(b, OP_(FRACT), odd, odd, 0, 0);
        cg_op(b, OP_(SSTEP), odd, C(0.46f), C(0.54f), odd);
        cgi2(b, OP_(MUL), odd, in);
        cgi2(b, OP_(MUL), odd, C(0.55f));
        dpaint(D, odd, S->bot[0] * 0.72f, S->bot[1] * 0.7f, S->bot[2] * 0.82f);
        FREE(odd);
    }
    /* fold lines: drawn a fixed ink width, stitched flat near the waist */
    {
        int dp = cg2(b, OP_(SUB), C(1.0f), pw);
        cgi2(b, OP_(MUL), dp, w);
        cgi2(b, OP_(MUL), dp, C(pleated ? 0.1f : 0.25f));
        int e = cg2(b, OP_(MUL), D->lw, C(0.45f));
        int e2 = cg2(b, OP_(ADD), e, D->aa);
        int ln = cg3(b, OP_(SSTEP), e2, e, dp);
        cgi2(b, OP_(MUL), ln, cg3(b, OP_(SSTEP), C(0.08f), C(0.4f), u));
        cgi2(b, OP_(MUL), ln, in);
        cgi2(b, OP_(MUL), ln, C(0.85f));
        dpaint(D, ln, 0.1f, 0.08f, 0.12f);
        FREE(dp, e, e2, ln);
    }
    SCOPE_END
}

/* ---- the torso: chest, waist and hips in one shape, dressed in the top (or skin), down to the
 * top's hem; returns the torso's coverage (the far arm goes behind it) ---- */
static int fig_torso(fdr *D, const fsty *S) {
    b1u_pb *b = D->P->b;
    int f = D->f;
    int tc = cg1(b, OP_(MOV), C(0.0f));
    SCOPE_BEGIN
    float G = S->G;
    float rc = (S->fem ? 0.108f : 0.125f) * G, rw = (S->fem ? 0.084f : 0.112f) * G, rh = (S->fem ? 0.112f : 0.11f) * G;
    float rs = (S->fem ? 0.04f : 0.054f) * G;
    if (S->outfit == B1U_OUTFIT_GAKURAN || (S->gj >= 0 && !S->fem)) rw = rc * 0.93f; /* a jacket hangs straight */
    int cx, cy, wx, wy, slx, sly, srx, sry;
    dlerp(D, DJ(1), DJ(2), 0.1f, &cx, &cy);
    dlerp(D, DJ(0), DJ(1), 0.42f, &wx, &wy);
    /* the shoulders: narrow and sloped on a girl, square on a boy */
    dlerp(D, DJ(1), DJ(4), S->fem ? 0.74f : 0.86f, &slx, &sly);
    dlerp(D, DJ(1), DJ(7), S->fem ? 0.74f : 0.86f, &srx, &sry);
    int d = dseg2(D, cx, cy, wx, wy, rc, rw, NULL, NULL);
    int d2 = dseg2(D, slx, sly, srx, sry, rs, rs, NULL, NULL);
    dsmin(D, d, d2, 0.06f);
    cg_f(b, d2);
    d2 = dseg2(D, wx, wy, d2x(f, DJ(0)), d2y(f, DJ(0)), rw, rh, NULL, NULL);
    dsmin(D, d, d2, 0.06f);
    cg_f(b, d2);
    /* the hem: how far below the pelvis the top reaches */
    float hem = S->outfit == B1U_OUTFIT_SAILOR ? 0.035f : S->gr >= 0 ? -1.0f : S->gj >= 0 ? 0.2f : -0.05f;
    if (S->gr >= 0) {
        int pd = dpanel(D, DJ(0), DP(B1U_FP_ROBEHEM), rh, rh + S->flare_r, NULL, NULL);
        cgi2(b, OP_(MIN), d, pd);
        cg_f(b, pd);
    } else if (hem > 0) {
        int hx, hy;
        dlerp(D, DJ(0), DJ(1), -hem / 0.42f, &hx, &hy);
        int pd = dseg2(D, d2x(f, DJ(0)), d2y(f, DJ(0)), hx, hy, rh, rh + 0.01f, NULL, NULL);
        cgi2(b, OP_(MIN), d, pd);
        /* cut the hem straight across */
        int ux = cg2(b, OP_(SUB), d2x(f, DJ(0)), hx), uy = cg2(b, OP_(SUB), d2y(f, DJ(0)), hy);
        int ul = cg2(b, OP_(LEN2), ux, uy);
        cg_op(b, OP_(MAX), ul, ul, C(1e-6f), 0);
        int e = cg2(b, OP_(SUB), D->x, hx);
        cgi2(b, OP_(MUL), e, ux);
        int e2 = cg2(b, OP_(SUB), D->y, hy);
        cg_op(b, OP_(MAD), e, e2, uy, e);
        cgi2(b, OP_(DIV), e, ul);
        cg_op(b, OP_(NEG), e, e, 0, 0);
        cgi2(b, OP_(MAX), d, e);
        FREE(hx, hy, pd, ux, uy, ul, e, e2);
    }
    int qx, qy;
    int dq = dseg(D, DJ(2), DJ(0), 0, 0, &qx, &qy);
    cg_f(b, dq);
    dlay(D, d, S->has_top ? S->top : S->skin, qx, qy, rc * 2.2f, 1.0f);
    int cv = dcov(D, d);
    cg_op(b, OP_(MOV), tc, cv, 0, 0);
    if (S->gr >= 0) dline(D, DP(B1U_FP_BELT), DP(B1U_FP_ROBEHEM), 0.5f);
    SCOPE_END
    return tc;
}

/* ---- the outfit's front: a sailor collar and scarf, a gakuran's standing collar and buttons,
 * or the crossed lapels of a gi / kimono; then the belt ---- */
static void fig_outfit(fdr *D, const fsty *S, int tcov) {
    b1u_pb *b = D->P->b;
    int f = D->f;
    if (!S->has_top) return;
    SCOPE_BEGIN
    int tv, ty;
    dframe(D, DJ(2), DJ(0), D->k, &tv, &ty); /* metres: right, and up from the neck */
    int tu = cg1(b, OP_(NEG), ty);
    cg_f(b, ty);
    int turn = cg_u(B1U_R3_FIGPTS + f * B1U_R3_FIGPTS_SZ + B1U_FF_FACE * 3); /* the body's turn */
    /* the front turns with the body: its middle slides toward the facing side and narrows */
    cg_op(b, OP_(MAD), tv, turn, C(-0.06f), tv);
    int nar = cg1(b, OP_(ABS), turn);
    cg_op(b, OP_(MAD), nar, nar, C(-0.3f), C(1.0f));
    cgi2(b, OP_(DIV), tv, nar);
    int fz = cg_u(B1U_R3_FIGPTS + f * B1U_R3_FIGPTS_SZ + B1U_FF_FACE * 3 + 2);
    int fv = cg3(b, OP_(SSTEP), C(0.45f), C(0.1f), fz); /* 1: we see the front */
    int front = cg2(b, OP_(MUL), tcov, fv);
    int atv = cg1(b, OP_(ABS), tv);
    int pxm = cg2(b, OP_(DIV), D->aa, D->k); /* a pixel in metres */
    int lwm = cg2(b, OP_(DIV), D->lw, D->k);
    if (S->outfit == B1U_OUTFIT_SAILOR) {
        SCOPE_BEGIN
        /* the collar: a band between two V lines from the shoulders to the scarf */
        int ci = cg3(b, OP_(MAD), tu, C(0.42f), atv);
        cgi2(b, OP_(SUB), ci, C(0.075f));
        int co = cg3(b, OP_(MAD), tu, C(0.6f), atv);
        cgi2(b, OP_(SUB), co, C(0.165f));
        int nci = cg1(b, OP_(NEG), ci);
        int band = dins(D, nci, pxm);
        cgi2(b, OP_(MUL), band, dins(D, co, pxm));
        cgi2(b, OP_(MUL), band, front);
        /* inside the V, skin down to the dickey */
        int vin = dins(D, ci, pxm);
        cgi2(b, OP_(MUL), vin, dins(D, cg2(b, OP_(SUB), tu, C(0.085f)), pxm));
        cgi2(b, OP_(MUL), vin, front);
        dpaint(D, vin, S->skin_sh[0], S->skin_sh[1], S->skin_sh[2]);
        dpaint(D, band, S->top2[0], S->top2[1], S->top2[2]);
        /* the white stripe along the collar's edge */
        int st = cg2(b, OP_(ADD), co, C(0.017f));
        cg_op(b, OP_(ABS), st, st, 0, 0);
        cgi2(b, OP_(SUB), st, C(0.0045f));
        int sm = dins(D, st, pxm);
        cgi2(b, OP_(MUL), sm, band);
        dpaint(D, sm, 0.95f * S->lightk[0], 0.95f * S->lightk[1], 0.95f * S->lightk[2]);
        /* ink along both edges of the collar */
        int i1 = cg1(b, OP_(ABS), ci);
        cgi2(b, OP_(SUB), i1, lwm);
        int m1 = dins(D, i1, pxm);
        cgi2(b, OP_(MUL), m1, dins(D, co, pxm));
        int i2 = cg1(b, OP_(ABS), co);
        cgi2(b, OP_(SUB), i2, lwm);
        int m2 = dins(D, i2, pxm);
        cgi2(b, OP_(MUL), m2, dins(D, nci, pxm));
        cgi2(b, OP_(MAX), m1, m2);
        cgi2(b, OP_(MUL), m1, front);
        dpaint(D, m1, 0.1f, 0.08f, 0.12f);
        /* seen from behind: the square flap over the shoulders */
        int back = cg2(b, OP_(SUB), C(1.0f), fv);
        cgi2(b, OP_(MUL), back, tcov);
        int fl = cg2(b, OP_(SUB), atv, C(0.17f));
        int fl2 = cg2(b, OP_(SUB), tu, C(0.21f));
        cgi2(b, OP_(MAX), fl, fl2);
        int fm = dins(D, fl, pxm);
        cgi2(b, OP_(MUL), fm, back);
        dpaint(D, fm, S->top2[0], S->top2[1], S->top2[2]);
        cg_op(b, OP_(ADD), fl2, fl, C(0.016f), 0);
        cg_op(b, OP_(ABS), fl2, fl2, 0, 0);
        cgi2(b, OP_(SUB), fl2, C(0.0045f));
        int fs = dins(D, fl2, pxm);
        cgi2(b, OP_(MUL), fs, back);
        dpaint(D, fs, 0.95f * S->lightk[0], 0.95f * S->lightk[1], 0.95f * S->lightk[2]);
        SCOPE_END
    }
    if (S->outfit == B1U_OUTFIT_SAILOR) {
        /* the scarf: a bow at the bottom of the V, two tails hanging */
        SCOPE_BEGIN
        int dy = cg2(b, OP_(SUB), tu, C(0.19f));
        int lx = cg2(b, OP_(SUB), atv, C(0.032f));
        cgi2(b, OP_(MUL), lx, C(0.8f));
        int bow = cg2(b, OP_(LEN2), lx, dy);
        cgi2(b, OP_(SUB), bow, C(0.022f));
        int kn = cg2(b, OP_(LEN2), tv, dy);
        cgi2(b, OP_(SUB), kn, C(0.012f));
        cgi2(b, OP_(MIN), bow, kn);
        int tl = cg3(b, OP_(MAD), dy, C(-0.16f), atv);
        cgi2(b, OP_(SUB), tl, C(0.006f));
        cg_op(b, OP_(ABS), tl, tl, 0, 0);
        int tw = cg3(b, OP_(MAD), dy, C(-0.07f), C(0.012f));
        cgi2(b, OP_(SUB), tl, tw);
        int t1 = cg2(b, OP_(SUB), dy, C(0.13f));
        cgi2(b, OP_(MAX), tl, t1);
        cg_op(b, OP_(NEG), t1, dy, 0, 0);
        cgi2(b, OP_(MAX), tl, t1);
        cgi2(b, OP_(MIN), bow, tl);
        cgi2(b, OP_(MUL), bow, D->k);
        D->mask = fv;
        int qx = cg2(b, OP_(MUL), tv, D->k), qy = cg2(b, OP_(MUL), dy, D->k);
        cg_op(b, OP_(NEG), qy, qy, 0, 0);
        dlay(D, bow, S->scarf, qx, qy, 0.12f, 0.9f);
        D->mask = -1;
        SCOPE_END
    } else if (S->outfit == B1U_OUTFIT_GAKURAN) {
        SCOPE_BEGIN
        /* the standing collar, white liner showing at its top edge */
        {
            SCOPE_BEGIN
            int cb = cg2(b, OP_(SUB), atv, C(0.058f));
            int cy2 = cg2(b, OP_(ADD), tu, C(0.006f));
            cg_op(b, OP_(ABS), cy2, cy2, 0, 0);
            cgi2(b, OP_(SUB), cy2, C(0.034f));
            cgi2(b, OP_(MAX), cb, cy2);
            cgi2(b, OP_(MUL), cb, D->k);
            cg_f(b, cy2);
            float colc[3];
            for (int i = 0; i < 3; i++) colc[i] = S->top[i] * 0.9f;
            dlay(D, cb, colc, -1, -1, 0.2f, 0.0f);
            SCOPE_END
        }
        {
            SCOPE_BEGIN
            int wl = cg2(b, OP_(ADD), tu, C(0.036f));
            cg_op(b, OP_(ABS), wl, wl, 0, 0);
            cgi2(b, OP_(SUB), wl, C(0.004f));
            int wm = dins(D, wl, pxm);
            cg_op(b, OP_(SUB), wl, atv, C(0.05f), 0);
            int w2 = dins(D, wl, pxm);
            cgi2(b, OP_(MUL), wm, w2);
            cgi2(b, OP_(MUL), wm, fv);
            dpaint(D, wm, 0.95f, 0.95f, 0.95f);
            SCOPE_END
        }
        {
            /* the opening down the front */
            SCOPE_BEGIN
            int op = cg2(b, OP_(SUB), atv, lwm);
            int om = dins(D, op, pxm);
            cg_op(b, OP_(SSTEP), op, C(0.025f), C(0.035f), tu);
            cgi2(b, OP_(MUL), om, op);
            cgi2(b, OP_(MUL), om, front);
            cgi2(b, OP_(MUL), om, C(0.8f));
            dpaint(D, om, 0.03f, 0.03f, 0.05f);
            SCOPE_END
        }
        /* five brass buttons */
        int by = cg2(b, OP_(SUB), tu, C(0.07f));
        cgi2(b, OP_(MUL), by, C(1.0f / 0.075f));
        cg_op(b, OP_(ROUND), by, by, 0, 0);
        cg_op(b, OP_(CLAMP), by, by, C(0.0f), C(4.0f));
        cg_op(b, OP_(MAD), by, by, C(-0.075f), tu);
        cgi2(b, OP_(SUB), by, C(0.07f));
        int bd = cg2(b, OP_(LEN2), tv, by);
        cgi2(b, OP_(SUB), bd, C(0.011f));
        cgi2(b, OP_(MUL), bd, D->k);
        static const float brass[3] = {0.9f, 0.72f, 0.3f};
        D->mask = front;
        int bx = cg2(b, OP_(MUL), tv, D->k), byk = cg2(b, OP_(MUL), by, D->k);
        cg_op(b, OP_(NEG), byk, byk, 0, 0);
        dlay(D, bd, brass, bx, byk, 0.02f, 0.9f);
        D->mask = -1;
        SCOPE_END
    } else {
        SCOPE_BEGIN
        /* a wrapped front: the lapels make a V, the outer lapel crosses to the side */
        int ve = cg3(b, OP_(MAD), tu, C(0.33f), atv);
        cgi2(b, OP_(SUB), ve, C(0.06f));
        int vin = dins(D, ve, pxm);
        cgi2(b, OP_(MUL), vin, dins(D, cg2(b, OP_(SUB), tu, C(0.18f)), pxm));
        cgi2(b, OP_(MUL), vin, front);
        float under[3];
        for (int i = 0; i < 3; i++) under[i] = S->gr >= 0 ? 0.92f * S->lightk[i] : S->skin_sh[i];
        dpaint(D, vin, under[0], under[1], under[2]);
        /* the lapel band */
        int lb = cg2(b, OP_(SUB), ve, C(0.026f));
        int lm = dins(D, lb, pxm);
        cgi2(b, OP_(MUL), lm, dins(D, cg1(b, OP_(NEG), ve), pxm));
        cgi2(b, OP_(MUL), lm, front);
        dpaint(D, lm, S->top2[0], S->top2[1], S->top2[2]);
        int i1 = cg1(b, OP_(ABS), ve);
        cgi2(b, OP_(SUB), i1, lwm);
        int m1 = dins(D, i1, pxm);
        cgi2(b, OP_(MUL), m1, dins(D, cg2(b, OP_(SUB), tu, C(0.19f)), pxm));
        cgi2(b, OP_(MUL), m1, front);
        dpaint(D, m1, 0.1f, 0.08f, 0.12f);
        /* the crossing edge from the V's foot to the side */
        int cr = cg2(b, OP_(SUB), tu, C(0.18f));
        cg_op(b, OP_(MAD), cr, cr, C(0.36f), tv);
        cg_op(b, OP_(ABS), cr, cr, 0, 0);
        cgi2(b, OP_(SUB), cr, lwm);
        int cm = dins(D, cr, pxm);
        cgi2(b, OP_(MUL), cm, cg3(b, OP_(SSTEP), C(0.17f), C(0.19f), tu));
        cgi2(b, OP_(MUL), cm, front);
        dpaint(D, cm, 0.1f, 0.08f, 0.12f);
        SCOPE_END
    }
    /* belt or sash: a band across the torso at the waist, the knot and its tails */
    if (S->gb >= 0) {
        SCOPE_BEGIN
        int bx, by;
        dframe(D, DP(B1U_FP_BELT), DJ(0), D->k, &bx, &by);
        int bd = cg1(b, OP_(ABS), by);
        cgi2(b, OP_(SUB), bd, C(0.03f));
        int bm = dins(D, bd, pxm);
        cgi2(b, OP_(MUL), bm, tcov);
        dpaint(D, bm, S->belt[0], S->belt[1], S->belt[2]);
        cg_op(b, OP_(ABS), bd, bd, 0, 0);
        cgi2(b, OP_(SUB), bd, lwm);
        int em = dins(D, bd, pxm);
        cgi2(b, OP_(MUL), em, tcov);
        dpaint(D, em, 0.1f, 0.08f, 0.12f);
        SCOPE_END
        dstroke(D, DP(B1U_FP_KNOT), DP(B1U_FP_TAILL), 0.02f, 0.014f, S->belt, 0.7f);
        dstroke(D, DP(B1U_FP_KNOT), DP(B1U_FP_TAILR), 0.02f, 0.014f, S->belt, 0.7f);
    }
    SCOPE_END
}

/* ---- arms: the bare arm and hand, the sleeve over it, cuffs; the far arm goes behind the body ---- */
static void fig_weapon(fdr *D, const fsty *S);

/* the held weapon goes in before the arms, so the hands close over its grip; held in the far
 * hand it is hidden where the body is in front of it */
static void arms_weapon(fdr *D, const fsty *S, int zf, int tcov) {
    if (S->L->weapon <= B1U_WPN_NONE) return;
    b1u_pb *b = D->P->b;
    D->mask = cg2(b, OP_(MUL), zf, tcov);
    cg_op(b, OP_(MAD), D->mask, D->mask, C(-1.0f), C(1.0f));
    fig_weapon(D, S);
    cg_f(b, D->mask);
    D->mask = -1;
}

static void fig_arms(fdr *D, const fsty *S, int tcov) {
    b1u_pb *b = D->P->b;
    int f = D->f;
    SCOPE_BEGIN
    float Lm = S->Lm;
    int zf = cg2(b, OP_(SUB), djz(D, 7), djz(D, 4));
    cg_op(b, OP_(SSTEP), zf, C(0.0f), C(0.05f), zf); /* 1: the right arm is behind */
    arms_weapon(D, S, zf, tcov);
    for (int side = 0; side < 2; side++) {
        int sh = side ? 7 : 4, el = side ? 8 : 5, ha = side ? 9 : 6;
        int slv = DP(side ? B1U_FP_SLVR : B1U_FP_SLVL), fist = DP(side ? B1U_FP_FISTR : B1U_FP_FISTL);
        SCOPE_BEGIN
        int far = side ? cg1(b, OP_(MOV), zf) : cg2(b, OP_(SUB), C(1.0f), zf);
        D->mask = cg2(b, OP_(MUL), far, tcov);
        cg_op(b, OP_(MAD), D->mask, D->mask, C(-1.0f), C(1.0f));
        float ru = (S->fem ? 0.034f : 0.042f) * Lm, re = (S->fem ? 0.026f : 0.033f) * Lm, rw = (S->fem ? 0.019f : 0.025f) * Lm;
        /* the arm hangs from inside the skeleton's shoulder: a girl's shoulders are narrow */
        int rx, ry, fx, fy;
        dlerp(D, DJ(1), DJ(sh), S->fem ? 0.84f : 0.95f, &rx, &ry);
        dlerp(D, DJ(el), DJ(ha), 0.3f, &fx, &fy); /* the forearm's swell, just below the elbow */
        {
            SCOPE_BEGIN
            int qx, qy;
            int d = dseg2(D, rx, ry, d2x(f, DJ(el)), d2y(f, DJ(el)), ru, re, &qx, &qy);
            int d2 = dseg2(D, d2x(f, DJ(el)), d2y(f, DJ(el)), fx, fy, re, re * 1.15f, NULL, NULL);
            dsmin(D, d, d2, 0.012f);
            cg_f(b, d2);
            d2 = dseg2(D, fx, fy, d2x(f, DJ(ha)), d2y(f, DJ(ha)), re * 1.15f, rw, NULL, NULL);
            dsmin(D, d, d2, 0.012f);
            int d3 = dseg(D, DJ(ha), fist, rw * 1.05f, rw * 1.25f, NULL, NULL); /* the hand */
            dsmin(D, d, d3, 0.01f);
            dlay(D, d, S->skin, qx, qy, ru * 2.5f, 0.9f);
            SCOPE_END
        }
        if (S->has_top && S->sleeve > 0.05f) {
            SCOPE_BEGIN
            float loose = 0.012f, wide = S->gr >= 0 ? 0.04f + S->flare_r * 0.5f : 0.0f;
            int qx, qy;
            int d;
            if (S->sleeve <= 0.5f) {
                d = dseg2(D, rx, ry, d2x(f, slv), d2y(f, slv), ru + loose, ru + loose + 0.004f, &qx, &qy);
            } else {
                d = dseg2(D, rx, ry, d2x(f, DJ(el)), d2y(f, DJ(el)), ru + loose, re + loose, &qx, &qy);
                int d2 = dseg(D, DJ(el), slv, re * 1.1f + loose, re + loose * 1.1f + wide * S->hs, NULL, NULL);
                dsmin(D, d, d2, 0.012f);
            }
            dlay(D, d, S->top, qx, qy, ru * 2.5f, 1.0f);
            /* the cuff: a band at the sleeve's end */
            if (S->sleeve > 0.5f && (S->outfit == B1U_OUTFIT_SAILOR || S->outfit == B1U_OUTFIT_GAKURAN)) {
                int c0x, c0y;
                dlerp(D, slv, DJ(el), 0.22f, &c0x, &c0y);
                int dc = dseg2(D, c0x, c0y, d2x(f, slv), d2y(f, slv), re + loose * 0.95f, re + loose * 0.95f, NULL, NULL);
                if (S->outfit == B1U_OUTFIT_SAILOR) {
                    dlay(D, dc, S->top2, -1, -1, 0.1f, 0.0f);
                    /* two white lines round the cuff */
                    int ax = cg2(b, OP_(SUB), d2x(f, slv), d2x(f, DJ(el))), ay = cg2(b, OP_(SUB), d2y(f, slv), d2y(f, DJ(el)));
                    int al = cg2(b, OP_(LEN2), ax, ay);
                    cg_op(b, OP_(MAX), al, al, C(1e-6f), 0);
                    cgi2(b, OP_(DIV), ax, al);
                    cgi2(b, OP_(DIV), ay, al);
                    int pr = cg2(b, OP_(SUB), D->x, d2x(f, slv));
                    cgi2(b, OP_(MUL), pr, ax);
                    int pr2 = cg2(b, OP_(SUB), D->y, d2y(f, slv));
                    cg_op(b, OP_(MAD), pr, pr2, ay, pr);
                    cgi2(b, OP_(DIV), pr, D->k); /* metres along the arm from the cuff's end (< 0 inside) */
                    int ln = cg2(b, OP_(ADD), pr, C(0.03f));
                    cg_op(b, OP_(ABS), ln, ln, 0, 0);
                    cgi2(b, OP_(SUB), ln, C(0.008f));
                    cg_op(b, OP_(ABS), ln, ln, 0, 0);
                    cgi2(b, OP_(SUB), ln, C(0.0035f));
                    int pxm = cg2(b, OP_(DIV), D->aa, D->k);
                    int lm = dins(D, ln, pxm);
                    cgi2(b, OP_(MUL), lm, dcov(D, dc));
                    dpaint(D, lm, 0.95f * S->lightk[0], 0.95f * S->lightk[1], 0.95f * S->lightk[2]);
                    FREE(ax, ay, al, pr, pr2, ln, pxm, lm);
                } else {
                    dlay(D, dc, S->top, -1, -1, 0.1f, 0.0f);
                }
                FREE(c0x, c0y, dc);
            }
            SCOPE_END
        }
        SCOPE_END
        D->mask = -1;
    }
    SCOPE_END
}

/* ---- the neck, in the head's shadow ---- */
static void fig_neck(fdr *D, const fsty *S) {
    b1u_pb *b = D->P->b;
    SCOPE_BEGIN
    int bx, by;
    dlerp(D, DJ(2), DJ(1), 0.5f, &bx, &by);
    float r = (S->fem ? 0.027f : 0.033f) * S->hs;
    int d = dseg2(D, d2x(D->f, DJ(3)), d2y(D->f, DJ(3)), bx, by, r, r * 1.08f, NULL, NULL);
    dlay(D, d, S->skin_sh, -1, -1, r, 0.0f);
    SCOPE_END
}

/* the face's outline in head units: a round cranium and straight jaw lines tangent to it,
 * meeting at a pointed chin that slides toward the side the head turns to */
static int dface(fdr *D, const fsty *S, int hx, int hy, int turn) {
    b1u_pb *b = D->P->b;
    const float c = 0.12f, r = S->fem ? 0.95f : 0.97f, a = S->fem ? -1.13f : -1.1f;
    const float Dd = c - a, sa = r / Dd, ca = sqrtf(1.0f - sa * sa), ty = a + (Dd * Dd - r * r) / Dd;
    int cr = cg2(b, OP_(SUB), hy, C(c));
    cg_op(b, OP_(LEN2), cr, hx, cr, 0);
    cgi2(b, OP_(SUB), cr, C(r));
    int sl = cg1(b, OP_(NEG), hy);
    cg_op(b, OP_(SAT), sl, sl, 0, 0);
    cgi2(b, OP_(MUL), sl, turn);
    cg_op(b, OP_(MAD), sl, sl, C(-0.18f), hx);
    cg_op(b, OP_(ABS), sl, sl, 0, 0);
    int jw = cg2(b, OP_(SUB), hy, C(a + 0.04f));
    cg_op(b, OP_(MUL), jw, jw, C(-sa), 0);
    cg_op(b, OP_(MAD), jw, sl, C(ca), jw);
    cgi2(b, OP_(SUB), jw, C(0.03f)); /* a touch of roundness at the chin */
    int tp = cg2(b, OP_(SUB), C(ty), hy);
    cg_op(b, OP_(NEG), tp, tp, 0, 0); /* hy - ty: only below the tangent points */
    cgi2(b, OP_(MAX), jw, tp);
    cgi2(b, OP_(MIN), cr, jw);
    if (!S->fem) {
        cg_op(b, OP_(ADD), tp, hy, C(-a - 0.06f), 0);
        cg_op(b, OP_(NEG), tp, tp, 0, 0);
        cgi2(b, OP_(MAX), cr, tp); /* a squarer chin */
    }
    FREE(sl, jw, tp);
    return cr;
}

/* ---- the head: face, eyes, brows, nose, mouth, blush, then the hair over it ---- */
/* one part line on the back of the head, in head units: from the crown (x0,y0) bowing through
 * (x1,y1) to a notch between two lock tips (x2,y2), fine at the crown and widest at the bow;
 * painted with coverage m (head units: pxh is a pixel) */
static void dstrand(fdr *D, int lx, int ly, const float p[6], int m, int pxh, const float col[3], float a) {
    b1u_pb *b = D->P->b;
    SCOPE_BEGIN
    int d = llock(D, lx, ly, p[0], p[1], p[2], p[3], 0.006f, 0.032f);
    int d2 = llock(D, lx, ly, p[2], p[3], p[4], p[5], 0.032f, 0.008f);
    cgi2(b, OP_(MIN), d, d2);
    int s = dins(D, d, pxh);
    cgi2(b, OP_(MUL), s, m);
    cgi2(b, OP_(MUL), s, C(a));
    dpaint(D, s, col[0], col[1], col[2]);
    SCOPE_END
}

static void fig_head(fdr *D, const fsty *S) {
    b1u_pb *b = D->P->b;
    int f = D->f;
    const b1u_figure_look *L = S->L;
    const int st = L->hair_style, hooded = S->gh >= 0;
    SCOPE_BEGIN
    int Rk = cg2(b, OP_(MUL), D->k, C(S->R));
    /* only tiles near the head run the head */
    int near = cg2(b, OP_(SUB), D->x, d2x(f, DJ(3)));
    int ny = cg2(b, OP_(SUB), D->y, d2y(f, DJ(3)));
    cg_op(b, OP_(LEN2), near, near, ny, 0);
    cg_op(b, OP_(MUL), ny, Rk, C(2.4f), 0);
    cg_op(b, OP_(LT), near, near, ny, 0);
    int skiph = b1u_pb_label(b);
    b1u_pb_jmp(b, OP_(JNONE), near, skiph);
    FREE(near, ny);
    int hx, hy;
    dframe(D, DJ(3), DJ(2), Rk, &hx, &hy);
    int turn = cg_u(D->ub + 2);
    int fz = cg_u(D->ub + 8); /* the face, which may turn from the body */
    int fv = cg3(b, OP_(SSTEP), C(0.5f), C(0.15f), fz); /* 1: the face is toward us */
    int pxh = cg2(b, OP_(DIV), D->aa, Rk);              /* a pixel in head units */
    int qx = cg2(b, OP_(MUL), hx, Rk), qy = cg2(b, OP_(MUL), hy, Rk);
    float eo = (L->eye_size > 0 ? L->eye_size : 1.3f) / 1.3f;
    /* ears (short hair shows them), behind the face's outline */
    if (!hooded && (st == B1U_HAIR_SHORT || st == B1U_HAIR_SPIKY || st == B1U_HAIR_BALD) && L->ears != B1U_EARS_ELF) {
        for (int e = 0; e < 2; e++) {
            SCOPE_BEGIN
            float sg = e ? 1.0f : -1.0f;
            int ex = cg3(b, OP_(MAD), turn, C(-0.25f), C(sg * 0.9f));
            cg_op(b, OP_(SUB), ex, hx, ex, 0);
            cgi2(b, OP_(MUL), ex, C(1.0f / 0.13f));
            int ey = cg2(b, OP_(ADD), hy, C(0.27f));
            cgi2(b, OP_(MUL), ey, C(1.0f / 0.2f));
            int d = cg2(b, OP_(LEN2), ex, ey);
            cg_op(b, OP_(MAD), d, d, C(0.13f), C(-0.13f));
            cgi2(b, OP_(MUL), d, Rk);
            dlay(D, d, S->skin, qx, qy, S->R, 0.8f);
            SCOPE_END
        }
    }
    if (L->ears == B1U_EARS_ELF) {
        dstroke(D, DP(B1U_FP_EARBL), DP(B1U_FP_EARTL), 0.022f * S->Hd, 0.002f, S->skin, 0.6f);
        dstroke(D, DP(B1U_FP_EARBR), DP(B1U_FP_EARTR), 0.022f * S->Hd, 0.002f, S->skin, 0.6f);
    }
    /* the face, its cel shadow, and the shadow the fringe casts on the forehead */
    int fd = dface(D, S, hx, hy, turn);
    int bw;
    int bnd = dbangs(D, S, hx, hy, turn, &bw);
    {
        SCOPE_BEGIN
        int d = cg2(b, OP_(MUL), fd, Rk);
        dlay(D, d, S->skin, qx, qy, S->R * 6.0f, 0.8f);
        if (!hooded && st != B1U_HAIR_BALD) {
            int hsd = cg2(b, OP_(SUB), bnd, C(0.13f));
            cg_op(b, OP_(SUB), hsd, hsd, hy, 0);
            int m = dins(D, hsd, pxh);
            cgi2(b, OP_(MUL), m, dcov(D, d));
            cgi2(b, OP_(MUL), m, fv);
            dpaint(D, m, S->skin_sh[0], S->skin_sh[1], S->skin_sh[2]);
        }
        SCOPE_END
    }
    /* ---- eyes ---- */
    for (int e = 0; e < 2; e++) {
        SCOPE_BEGIN
        float sg = e ? 1.0f : -1.0f;
        /* the eye slides with the turn; the far eye further and narrower */
        int ecx = cg3(b, OP_(MAD), turn, C(0.3f + 0.05f * sg), C(sg * 0.36f));
        int wsc = cg3(b, OP_(MAD), turn, C(-0.4f * sg), C(1.0f));
        cg_op(b, OP_(CLAMP), wsc, wsc, C(0.45f), C(1.15f));
        int u = cg2(b, OP_(SUB), hx, ecx);
        cgi2(b, OP_(DIV), u, cg2(b, OP_(MUL), wsc, C(0.2f * eo)));
        int v = cg2(b, OP_(ADD), hy, C(0.16f));
        cgi2(b, OP_(MUL), v, C(1.0f / (0.25f * eo)));
        int uo = cg2(b, OP_(MUL), u, C(sg)); /* + toward the outer corner */
        int pe = cg2(b, OP_(MUL), pxh, C(1.0f / (0.25f * eo)));
        /* lids: a flatter upper arc that drops to the outer corner, a rounder lower arc */
        int uo2 = cg2(b, OP_(MUL), uo, uo);
        int vt = cg3(b, OP_(MAD), uo2, C(-0.32f), C(0.8f));
        cg_op(b, OP_(MAD), vt, uo, C(-0.06f), vt);
        int vb = cg3(b, OP_(MAD), uo2, C(0.42f), C(-0.78f));
        /* a blink every few seconds */
        int bt = cg3(b, OP_(MAD), cg_u(B1U_U_TIME), C(1.0f / 3.4f), C(0.37f * f + 0.11f));
        cg_op(b, OP_(FRACT), bt, bt, 0, 0);
        cgi2(b, OP_(SUB), bt, C(0.03f));
        cg_op(b, OP_(ABS), bt, bt, 0, 0);
        cg_op(b, OP_(SSTEP), bt, C(0.03f), C(0.012f), bt);
        int vc = cg2(b, OP_(ADD), vb, C(0.07f));
        cg_op(b, OP_(MIX), vt, vt, vc, bt);
        /* the open eye: white, iris, pupil, highlights */
        {
            SCOPE_BEGIN
            int in = cg2(b, OP_(SUB), v, vt);
            int i2 = cg2(b, OP_(SUB), vb, v);
            cgi2(b, OP_(MAX), in, i2);
            cg_op(b, OP_(ABS), i2, u, 0, 0);
            cgi2(b, OP_(SUB), i2, C(1.0f));
            cgi2(b, OP_(MAX), in, i2);
            int eye = dins(D, in, pe);
            cgi2(b, OP_(MUL), eye, fv);
            FREE(in, i2);
            /* iris: dark at the top under the lid, bright below, a dark rim, the pupil */
            int ir = cg2(b, OP_(MUL), u, C(1.0f / 0.6f));
            int iv = cg2(b, OP_(ADD), v, C(0.05f));
            cgi2(b, OP_(MUL), iv, C(1.0f / 0.82f));
            cg_op(b, OP_(LEN2), ir, ir, iv, 0);
            cg_op(b, OP_(SUB), iv, ir, C(1.0f), 0);
            int pe2 = cg2(b, OP_(MUL), pe, C(1.6f));
            int iris = dins(D, iv, pe2);
            FREE(iv, pe2);
            const float *ec = L->eye_color;
            int grd = cg3(b, OP_(SSTEP), C(0.55f), C(-0.6f), v);
            V3 ic;
            ic.x = cg3(b, OP_(MIX), C(ec[0] * 0.22f), C(fminf(ec[0] * 1.25f + 0.12f, 1.0f)), grd);
            ic.y = cg3(b, OP_(MIX), C(ec[1] * 0.22f), C(fminf(ec[1] * 1.25f + 0.12f, 1.0f)), grd);
            ic.z = cg3(b, OP_(MIX), C(ec[2] * 0.26f), C(fminf(ec[2] * 1.25f + 0.14f, 1.0f)), grd);
            cg_op(b, OP_(SSTEP), grd, C(0.72f), C(1.0f), ir); /* the rim */
            cgi2(b, OP_(MUL), grd, C(0.75f));
            cg_op(b, OP_(MIX), ic.x, ic.x, C(ec[0] * 0.18f), grd);
            cg_op(b, OP_(MIX), ic.y, ic.y, C(ec[1] * 0.18f), grd);
            cg_op(b, OP_(MIX), ic.z, ic.z, C(ec[2] * 0.22f), grd);
            int pu = cg2(b, OP_(MUL), u, C(1.0f / 0.25f));
            int pv = cg2(b, OP_(ADD), v, C(0.02f));
            cgi2(b, OP_(MUL), pv, C(1.0f / 0.38f));
            cg_op(b, OP_(LEN2), pu, pu, pv, 0);
            cgi2(b, OP_(SUB), pu, C(1.0f));
            cg_op(b, OP_(MUL), pv, pe, C(3.0f), 0);
            cg_op(b, OP_(MOV), grd, pu, 0, 0);
            FREE(pu);
            int pup = dins(D, grd, pv);
            FREE(pv, grd);
            cg_op(b, OP_(MIX), ic.x, ic.x, C(ec[0] * 0.08f + 0.02f), pup);
            cg_op(b, OP_(MIX), ic.y, ic.y, C(ec[1] * 0.08f + 0.01f), pup);
            cg_op(b, OP_(MIX), ic.z, ic.z, C(ec[2] * 0.1f + 0.03f), pup);
            FREE(pup, ir);
            /* the lid's shadow over the white and the top of the iris */
            int lid = cg2(b, OP_(SUB), vt, C(0.42f));
            int l2 = cg2(b, OP_(SUB), vt, C(0.06f));
            cg_op(b, OP_(SSTEP), lid, lid, l2, v);
            FREE(l2);
            V3 ew = v3mov(b, v3c(b, 0.99f, 0.98f, 1.0f));
            cg_op(b, OP_(MIX), ew.x, ew.x, C(0.76f), lid);
            cg_op(b, OP_(MIX), ew.y, ew.y, C(0.79f), lid);
            cg_op(b, OP_(MIX), ew.z, ew.z, C(0.92f), lid);
            cg_op(b, OP_(MAD), lid, lid, C(-0.4f), C(1.0f));
            cgi2(b, OP_(MUL), ic.x, lid);
            cgi2(b, OP_(MUL), ic.y, lid);
            cgi2(b, OP_(MUL), ic.z, lid);
            FREE(lid);
            cg_op(b, OP_(MIX), ew.x, ew.x, ic.x, iris);
            cg_op(b, OP_(MIX), ew.y, ew.y, ic.y, iris);
            cg_op(b, OP_(MIX), ew.z, ew.z, ic.z, iris);
            v3free(b, ic);
            /* two highlights, on the light's side in both eyes */
            int h1 = cg2(b, OP_(ADD), u, C(0.3f));
            int h1y = cg2(b, OP_(SUB), v, C(0.3f));
            cg_op(b, OP_(LEN2), h1, h1, h1y, 0);
            cgi2(b, OP_(SUB), h1, C(0.21f));
            int hl = dins(D, h1, pe);
            cg_op(b, OP_(SUB), h1, u, C(0.3f), 0);
            cg_op(b, OP_(ADD), h1y, v, C(0.42f), 0);
            cg_op(b, OP_(LEN2), h1, h1, h1y, 0);
            cgi2(b, OP_(SUB), h1, C(0.09f));
            int hl2 = dins(D, h1, pe);
            cgi2(b, OP_(MAX), hl, hl2);
            cgi2(b, OP_(MUL), hl, iris);
            FREE(h1, h1y, hl2, iris);
            cg_op(b, OP_(MIX), ew.x, ew.x, C(1.0f), hl);
            cg_op(b, OP_(MIX), ew.y, ew.y, C(1.0f), hl);
            cg_op(b, OP_(MIX), ew.z, ew.z, C(1.0f), hl);
            cg_op(b, OP_(MIX), D->out.x, D->out.x, ew.x, eye);
            cg_op(b, OP_(MIX), D->out.y, D->out.y, ew.y, eye);
            cg_op(b, OP_(MIX), D->out.z, D->out.z, ew.z, eye);
            SCOPE_END
        }
        /* the upper lash line: heavy, thickest at the outer corner, running past it in a flick */
        {
        SCOPE_BEGIN
        int dv = cg2(b, OP_(SUB), v, vt);
        int th = cg1(b, OP_(SAT), uo);
        cg_op(b, OP_(MAD), th, th, C(0.12f), C(0.16f));
        int lsh = dins(D, cg1(b, OP_(NEG), dv), pe);
        cgi2(b, OP_(MUL), lsh, dins(D, cg2(b, OP_(SUB), dv, th), pe));
        cgi2(b, OP_(MUL), lsh, dins(D, cg2(b, OP_(SUB), uo, C(1.17f)), pe));
        cgi2(b, OP_(MUL), lsh, dins(D, cg2(b, OP_(SUB), C(-1.02f), uo), pe));
        cgi2(b, OP_(MUL), lsh, fv);
        dpaint(D, lsh, S->lash[0], S->lash[1], S->lash[2]);
        SCOPE_END
        }
        {
        SCOPE_BEGIN
        /* the lower lash: a short fine line toward the outer corner */
        int lo = cg2(b, OP_(SUB), v, vb);
        cgi2(b, OP_(ADD), lo, C(0.02f));
        cg_op(b, OP_(ABS), lo, lo, 0, 0);
        cgi2(b, OP_(SUB), lo, C(0.03f));
        int lom = dins(D, lo, pe);
        cgi2(b, OP_(MUL), lom, cg3(b, OP_(SSTEP), C(-0.15f), C(0.35f), uo));
        cgi2(b, OP_(MUL), lom, dins(D, cg2(b, OP_(SUB), uo, C(0.97f)), pe));
        cgi2(b, OP_(MUL), lom, cg2(b, OP_(SUB), C(1.0f), bt));
        cgi2(b, OP_(MUL), lom, cg2(b, OP_(MUL), fv, C(0.8f)));
        dpaint(D, lom, S->lash[0], S->lash[1], S->lash[2]);
        SCOPE_END
        }
        {
        SCOPE_BEGIN
        /* the fold of the upper lid */
        int cr = cg2(b, OP_(SUB), v, vt);
        cgi2(b, OP_(SUB), cr, C(0.42f));
        cg_op(b, OP_(ABS), cr, cr, 0, 0);
        cgi2(b, OP_(SUB), cr, C(0.022f));
        int crm = dins(D, cr, pe);
        cgi2(b, OP_(MUL), crm, cg3(b, OP_(SSTEP), C(-0.55f), C(-0.25f), uo));
        cgi2(b, OP_(MUL), crm, cg3(b, OP_(SSTEP), C(0.95f), C(0.7f), uo));
        cgi2(b, OP_(MUL), crm, cg2(b, OP_(MUL), fv, C(0.65f)));
        dpaint(D, crm, S->skin[0] * 0.55f, S->skin[1] * 0.42f, S->skin[2] * 0.42f);
        SCOPE_END
        }
        SCOPE_END
    }
    /* ---- nose, mouth, blush ---- */
    {
        SCOPE_BEGIN
        /* the nose: a small shade on the side away from the light */
        int nx = cg3(b, OP_(MAD), turn, C(-0.42f), hx);
        cgi2(b, OP_(SUB), nx, C(D->L2[0] > 0 ? -0.035f : 0.035f));
        cgi2(b, OP_(MUL), nx, C(1.7f));
        int ny2 = cg2(b, OP_(ADD), hy, C(0.46f));
        cg_op(b, OP_(LEN2), nx, nx, ny2, 0);
        cgi2(b, OP_(SUB), nx, C(0.045f));
        int nm = dins(D, nx, pxh);
        cgi2(b, OP_(MUL), nm, cg2(b, OP_(MUL), fv, C(0.9f)));
        dpaint(D, nm, S->skin[0] * 0.6f, S->skin[1] * 0.44f, S->skin[2] * 0.44f);
        /* the mouth: a small curve, or open and shouting in a fight */
        int mx = cg3(b, OP_(MAD), turn, C(-0.28f), hx);
        int my = cg2(b, OP_(ADD), hy, C(0.72f));
        if (S->fight) {
            int ex = cg2(b, OP_(MUL), mx, C(1.0f / 0.1f));
            int ey = cg2(b, OP_(ADD), my, C(0.02f));
            cgi2(b, OP_(MUL), ey, C(1.0f / 0.075f));
            int md = cg2(b, OP_(LEN2), ex, ey);
            cgi2(b, OP_(SUB), md, C(1.0f));
            cgi2(b, OP_(MUL), md, C(0.075f));
            int mm = dins(D, md, pxh);
            cgi2(b, OP_(MUL), mm, fv);
            dpaint(D, mm, 0.36f, 0.1f, 0.13f);
            int tg = cg2(b, OP_(ADD), ey, C(0.55f));
            cg_op(b, OP_(LEN2), tg, ex, tg, 0);
            cgi2(b, OP_(SUB), tg, C(0.6f));
            cgi2(b, OP_(MUL), tg, C(0.075f));
            int tm = dins(D, tg, pxh);
            cgi2(b, OP_(MUL), tm, mm);
            dpaint(D, tm, 0.85f, 0.42f, 0.42f);
            cg_op(b, OP_(ABS), md, md, 0, 0);
            cgi2(b, OP_(SUB), md, C(0.012f));
            int om = dins(D, md, pxh);
            cgi2(b, OP_(MUL), om, fv);
            dpaint(D, om, 0.18f, 0.07f, 0.09f);
        } else if (S->talk) {
            /* speaking: the mouth opens with each syllable the host sets (0 .. 1), a soft
             * rounded opening, its top flatter than its bottom, with the tongue low in it; between
             * syllables it closes back to the line of a smile */
            int mo = cg_u(D->ub + 3);
            int op = cg2(b, OP_(MUL), mo, C(5.0f));
            cg_op(b, OP_(SAT), op, op, 0, 0);
            {
                SCOPE_BEGIN
                int cv = cg2(b, OP_(MUL), mx, mx);
                cg_op(b, OP_(MAD), cv, cv, C(-1.6f), my);
                cg_op(b, OP_(ABS), cv, cv, 0, 0);
                cgi2(b, OP_(SUB), cv, C(0.014f));
                int mm = dins(D, cv, pxh);
                cgi2(b, OP_(MUL), mm, dins(D, cg2(b, OP_(SUB), cg1(b, OP_(ABS), mx), C(0.1f)), pxh));
                cgi2(b, OP_(MUL), mm, cg2(b, OP_(MUL), fv, C(0.85f)));
                cgi2(b, OP_(MUL), mm, cg2(b, OP_(SUB), C(1.0f), op));
                dpaint(D, mm, 0.38f, 0.16f, 0.17f);
                SCOPE_END
            }
            {
                SCOPE_BEGIN
                int hh = cg3(b, OP_(MAD), mo, C(0.07f), C(0.012f)); /* half-height */
                int cy = cg3(b, OP_(MAD), mo, C(0.035f), my);         /* opens downward */
                int ex = cg2(b, OP_(MUL), mx, C(1.0f / 0.085f));
                int ey = cg2(b, OP_(DIV), cy, hh);
                /* flatter above the middle: the top lip is a straighter line */
                int up = cg3(b, OP_(SSTEP), C(0.0f), C(0.6f), ey);
                cg_op(b, OP_(MAD), up, up, C(0.7f), C(1.0f));
                cgi2(b, OP_(MUL), ey, up);
                int md = cg2(b, OP_(LEN2), ex, ey);
                cgi2(b, OP_(SUB), md, C(1.0f));
                cgi2(b, OP_(MUL), md, hh);
                int mm = dins(D, md, pxh);
                cgi2(b, OP_(MUL), mm, fv);
                cgi2(b, OP_(MUL), mm, op);
                dpaint(D, mm, 0.42f, 0.12f, 0.15f);
                /* the tongue: the lower part of the opening */
                int tg = cg2(b, OP_(SUB), ey, C(0.75f));
                cg_op(b, OP_(LEN2), tg, cg2(b, OP_(MUL), ex, C(0.8f)), tg, 0);
                cgi2(b, OP_(SUB), tg, C(0.62f));
                cgi2(b, OP_(MUL), tg, hh);
                int tm = dins(D, tg, pxh);
                cgi2(b, OP_(MUL), tm, mm);
                dpaint(D, tm, 0.88f, 0.45f, 0.45f);
                /* the lip line around it */
                cg_op(b, OP_(ABS), md, md, 0, 0);
                cgi2(b, OP_(SUB), md, C(0.011f));
                int om = dins(D, md, pxh);
                cgi2(b, OP_(MUL), om, fv);
                cgi2(b, OP_(MUL), om, op);
                dpaint(D, om, 0.22f, 0.08f, 0.1f);
                SCOPE_END
            }
        } else {
            int cv = cg2(b, OP_(MUL), mx, mx);
            cg_op(b, OP_(MAD), cv, cv, C(-1.6f), my); /* corners lifted: a slight smile */
            cg_op(b, OP_(ABS), cv, cv, 0, 0);
            cgi2(b, OP_(SUB), cv, C(0.014f));
            int mm = dins(D, cv, pxh);
            cgi2(b, OP_(MUL), mm, dins(D, cg2(b, OP_(SUB), cg1(b, OP_(ABS), mx), C(0.1f)), pxh));
            cgi2(b, OP_(MUL), mm, cg2(b, OP_(MUL), fv, C(0.85f)));
            dpaint(D, mm, 0.38f, 0.16f, 0.17f);
        }
        /* blush, with the fine hatching anime lays over it */
        for (int e = 0; e < 2; e++) {
            SCOPE_BEGIN
            float sg = e ? 1.0f : -1.0f;
            int bx = cg3(b, OP_(MAD), turn, C(-0.3f), hx);
            cgi2(b, OP_(SUB), bx, C(sg * 0.5f));
            int by = cg2(b, OP_(ADD), hy, C(0.43f));
            int ex = cg2(b, OP_(MUL), bx, C(1.0f / 0.19f)), ey = cg2(b, OP_(MUL), by, C(1.0f / 0.08f));
            cg_op(b, OP_(LEN2), ex, ex, ey, 0);
            int bm = cg3(b, OP_(SSTEP), C(1.0f), C(0.2f), ex);
            cgi2(b, OP_(MUL), bm, cg2(b, OP_(MUL), fv, C(S->fem ? 0.32f : 0.18f)));
            dpaint(D, bm, 1.0f, 0.55f, 0.55f);
            if (S->fem) {
                int hh = cg3(b, OP_(MAD), by, C(0.7f), bx);
                cgi2(b, OP_(MUL), hh, C(14.0f));
                cg_op(b, OP_(FRACT), hh, hh, 0, 0);
                int hm = cg3(b, OP_(SSTEP), C(0.22f), C(0.1f), hh);
                cgi2(b, OP_(MUL), hm, cg3(b, OP_(SSTEP), C(0.8f), C(0.4f), ex));
                cgi2(b, OP_(MUL), hm, cg2(b, OP_(MUL), fv, C(0.4f)));
                dpaint(D, hm, 0.9f, 0.4f, 0.42f);
            }
            SCOPE_END
        }
        SCOPE_END
    }
    /* ---- hair (or the hood) over the head ---- */
    if (hooded) {
        SCOPE_BEGIN
        int d = cg2(b, OP_(SUB), hy, C(0.08f));
        cg_op(b, OP_(LEN2), d, hx, d, 0);
        cgi2(b, OP_(SUB), d, C(1.3f));
        int nk = llock(D, hx, hy, 0.0f, 0.0f, 0.0f, -1.6f, 1.15f, 1.0f);
        cgi2(b, OP_(MIN), d, nk);
        int wx = cg2(b, OP_(MUL), hx, C(1.0f / 0.82f));
        int wy = cg2(b, OP_(ADD), hy, C(0.2f));
        cgi2(b, OP_(MUL), wy, C(1.0f / 0.98f));
        cg_op(b, OP_(LEN2), wx, wx, wy, 0);
        cg_op(b, OP_(MAD), wx, wx, C(-0.85f), C(0.85f));
        cg_op(b, OP_(MIX), wx, C(-5.0f), wx, fv); /* no face opening seen from behind */
        cgi2(b, OP_(MAX), d, wx);
        cgi2(b, OP_(MUL), d, Rk);
        dlay(D, d, S->hood, qx, qy, S->R * 3.0f, 1.0f);
        SCOPE_END
    } else if (st != B1U_HAIR_BALD) {
        const int fem_locks = st == B1U_HAIR_LONG || st == B1U_HAIR_BOB || st == B1U_HAIR_PONY || st == B1U_HAIR_BUN;
        /* side locks framing the face */
        if (fem_locks) {
            for (int e = 0; e < 2; e++) {
                SCOPE_BEGIN
                float sg = e ? 1.0f : -1.0f, lo = st == B1U_HAIR_BOB ? -0.95f : -1.12f;
                int d = llock(D, hx, hy, sg * 0.8f, 0.35f, sg * 0.8f, lo, 0.2f, 0.03f);
                int d2 = llock(D, hx, hy, sg * 0.86f, 0.3f, sg * 0.98f, lo + 0.12f, 0.16f, 0.02f);
                lsmin(D, d, d2, 0.06f);
                cgi2(b, OP_(MUL), d, Rk);
                dlay(D, d, S->hair, qx, qy, S->R * 2.5f, 0.9f);
                SCOPE_END
            }
        }
        if (st == B1U_HAIR_BUN) {
            SCOPE_BEGIN
            int d = cg2(b, OP_(SUB), hy, C(1.08f));
            cg_op(b, OP_(LEN2), d, hx, d, 0);
            cgi2(b, OP_(SUB), d, C(0.42f));
            cgi2(b, OP_(MUL), d, Rk);
            dlay(D, d, S->hair, qx, qy, S->R * 2.0f, 0.9f);
            SCOPE_END
        }
        SCOPE_BEGIN
        /* the cap: over the cranium, down past the face only where the fringe falls */
        float capr = st == B1U_HAIR_SHORT ? 1.06f : st == B1U_HAIR_SPIKY ? 1.04f : st == B1U_HAIR_BOB ? 1.14f : 1.1f;
        int cap = cg2(b, OP_(SUB), hy, C(0.14f));
        cg_op(b, OP_(LEN2), cap, hx, cap, 0);
        cgi2(b, OP_(SUB), cap, C(capr));
        int d = cg2(b, OP_(SUB), bnd, hy); /* < 0 above the fringe's edge */
        {
            int nf = cg1(b, OP_(NEG), fd);
            cgi2(b, OP_(MIN), d, nf);
            cgi2(b, OP_(MAX), d, cap);
            float low = fem_locks ? (st == B1U_HAIR_BOB ? -1.0f : -0.75f) : -0.3f;
            cg_op(b, OP_(SUB), nf, C(low), hy, 0);
            cgi2(b, OP_(MAX), d, nf);
            /* seen from behind, the hair covers the whole head */
            cg_op(b, OP_(SUB), nf, C(-0.7f), hy, 0);
            cgi2(b, OP_(MAX), nf, fd);
            cgi2(b, OP_(MIN), nf, cap);
            cg_op(b, OP_(MIX), d, nf, d, fv);
            FREE(nf, cap);
        }
        if (st == B1U_HAIR_SPIKY || st == B1U_HAIR_SHORT) {
            /* spikes out of the crown, joined to the cap in one silhouette */
            static const float sp[9][4] = {{-0.55f, 0.75f, -1.25f, 1.18f}, {-0.28f, 0.9f, -0.72f, 1.66f}, {0.02f, 1.0f, -0.02f, 1.82f},
                                           {0.3f, 0.9f, 0.6f, 1.7f},      {0.55f, 0.75f, 1.18f, 1.36f},  {0.75f, 0.45f, 1.42f, 0.72f},
                                           {-0.75f, 0.45f, -1.44f, 0.6f}, {-0.85f, 0.05f, -1.3f, -0.28f}, {0.85f, 0.05f, 1.3f, -0.3f}};
            static const float sh_[3][4] = {{-0.35f, 0.95f, -0.5f, 1.32f}, {0.08f, 1.0f, 0.14f, 1.38f}, {0.45f, 0.9f, 0.72f, 1.24f}};
            int n = st == B1U_HAIR_SPIKY ? 9 : 3;
            for (int i = 0; i < n; i++) {
                const float *q = st == B1U_HAIR_SPIKY ? sp[i] : sh_[i];
                int s = llock(D, hx, hy, q[0], q[1], q[2], q[3], st == B1U_HAIR_SPIKY ? 0.3f : 0.22f, 0.0f);
                cgi2(b, OP_(MIN), d, s);
                cg_f(b, s);
            }
        }
        {
            SCOPE_BEGIN
            int dk = cg2(b, OP_(MUL), d, Rk);
            int hq = cg2(b, OP_(SUB), hy, C(0.14f));
            cgi2(b, OP_(MUL), hq, Rk);
            dlay(D, dk, S->hair, qx, hq, S->R * 2.6f, 0.9f);
            SCOPE_END
        }
        int inh = dins(D, d, pxh);
        /* partings: fine lines rising from the notches between the fringe's locks */
        {
            int pl = cg3(b, OP_(SSTEP), C(0.86f), C(0.97f), bw);
            int up = cg2(b, OP_(SUB), hy, bnd);
            cgi2(b, OP_(MUL), pl, cg3(b, OP_(SSTEP), C(0.38f), C(0.08f), up));
            cgi2(b, OP_(MUL), pl, cg3(b, OP_(SSTEP), C(0.0f), C(0.03f), up));
            cgi2(b, OP_(MUL), pl, inh);
            cgi2(b, OP_(MUL), pl, cg2(b, OP_(MUL), fv, C(0.8f)));
            dpaint(D, pl, 0.1f, 0.08f, 0.12f);
            FREE(pl, up);
        }
        /* the ring of light across the crown, cut in a zigzag */
        {
            int rr = cg2(b, OP_(SUB), hy, C(0.14f));
            cg_op(b, OP_(LEN2), rr, hx, rr, 0);
            cgi2(b, OP_(MUL), rr, C(1.0f / capr));
            int zg = cg2(b, OP_(MUL), hx, C(7.0f));
            cg_op(b, OP_(FRACT), zg, zg, 0, 0);
            cgi2(b, OP_(SUB), zg, C(0.5f));
            cg_op(b, OP_(ABS), zg, zg, 0, 0);
            cg_op(b, OP_(MAD), rr, zg, C(-0.09f), rr);
            cgi2(b, OP_(SUB), rr, C(0.66f));
            cg_op(b, OP_(ABS), rr, rr, 0, 0);
            cgi2(b, OP_(SUB), rr, C(0.045f));
            int hl = dins(D, rr, pxh);
            cgi2(b, OP_(MUL), hl, cg3(b, OP_(SSTEP), C(0.25f), C(0.5f), hy));
            cgi2(b, OP_(MUL), hl, cg3(b, OP_(SSTEP), C(0.85f), C(0.55f), cg1(b, OP_(ABS), hx)));
            /* broken into strokes, and only where the light falls */
            cg_op(b, OP_(MUL), zg, hx, C(2.3f), 0);
            cg_op(b, OP_(FRACT), zg, zg, 0, 0);
            cgi2(b, OP_(MUL), hl, cg3(b, OP_(SSTEP), C(0.82f), C(0.7f), zg));
            cg_op(b, OP_(MUL), zg, hx, C(D->L2[0] >= 0 ? 1.0f : -1.0f), 0);
            cgi2(b, OP_(MUL), hl, cg3(b, OP_(SSTEP), C(-0.45f), C(-0.1f), zg));
            cgi2(b, OP_(MUL), hl, inh);
            cgi2(b, OP_(MUL), hl, C(0.75f));
            dpaint(D, hl, 0.3f * S->lightk[0] + 0.7f * S->hair[0] * 1.1f + 0.08f, 0.3f * S->lightk[1] + 0.7f * S->hair[1] * 1.1f + 0.08f,
                   0.3f * S->lightk[2] + 0.7f * S->hair[2] * 1.1f + 0.1f);
        }
        /* seen from behind, the hair is all that shows: locks part from the crown's whorl and
         * fall to pointed tips over the darker hair beneath, so the back of the head reads as
         * hair and not as a plain ball (pale hair most of all) */
        {
            SCOPE_BEGIN
            int bk = cg2(b, OP_(SUB), C(1.0f), fv);
            {
                /* inside the hair, clear of its ink line */
                int er = cg3(b, OP_(MAD), pxh, C(1.5f), d);
                cgi2(b, OP_(ADD), er, C(1.6f * 0.0065f / S->R));
                cgi2(b, OP_(MUL), bk, dins(D, er, pxh));
                cg_f(b, er);
            }
            /* the back's middle slides against the face's turn */
            int lx = cg3(b, OP_(MAD), turn, C(0.25f), hx);
            float lum = 0.3f * L->hair[0] + 0.59f * L->hair[1] + 0.11f * L->hair[2];
            float sh[3], ln[3];
            for (int i = 0; i < 3; i++) {
                static const float cool[3] = {0.66f, 0.62f, 0.8f}, ink[3] = {0.46f, 0.42f, 0.62f};
                sh[i] = S->hair[i] * cool[i];
                /* dark hair parts in lit strands, as a dark cloth shows its form; the rest in shadow lines */
                ln[i] = lum < 0.22f ? fminf(S->hair[i] * 1.7f + (i == 2 ? 0.12f : 0.07f), 1.0f) : S->hair[i] * ink[i];
            }
            /* the hair beneath: its top edge dips at each lock's tip and rises between locks,
             * curving up the sides of the skull */
            {
                SCOPE_BEGIN
                float kk = st == B1U_HAIR_SPIKY ? 1.6f : 2.0f;
                int z = cg3(b, OP_(MAD), lx, C(kk), C(0.5f));
                cg_op(b, OP_(FRACT), z, z, 0, 0);
                cgi2(b, OP_(SUB), z, C(0.5f));
                cg_op(b, OP_(ABS), z, z, 0, 0);
                int e = cg2(b, OP_(MUL), lx, lx);
                cg_op(b, OP_(MAD), e, e, C(0.25f), C(-0.55f));
                cg_op(b, OP_(MAD), e, z, C(0.5f), e);
                cg_op(b, OP_(SUB), e, hy, e, 0);
                int m = dins(D, e, pxh);
                cgi2(b, OP_(MUL), m, bk);
                cgi2(b, OP_(MUL), m, C(0.85f));
                dpaint(D, m, sh[0], sh[1], sh[2]);
                SCOPE_END
            }
            /* part lines from the whorl, bowing outward, each ending in a notch between tips */
            static const float pl[4][6] = {{-0.04f, 0.66f, -0.17f, 0.2f, -0.25f, -0.28f},
                                           {0.04f, 0.66f, 0.17f, 0.2f, 0.25f, -0.28f},
                                           {-0.12f, 0.7f, -0.54f, 0.34f, -0.75f, -0.16f},
                                           {0.12f, 0.7f, 0.54f, 0.34f, 0.75f, -0.16f}};
            for (int i = 0; i < 4; i++) dstrand(D, lx, hy, pl[i], bk, pxh, ln, lum < 0.22f ? 0.55f : 0.85f);
            SCOPE_END
        }
        cg_f(b, d);
        SCOPE_END
    }
    /* ---- brows, over the fringe as anime draws them ---- */
    for (int e = 0; e < 2; e++) {
        SCOPE_BEGIN
        float sg = e ? 1.0f : -1.0f;
        int bcx = cg3(b, OP_(MAD), turn, C(0.3f + 0.05f * sg), C(sg * 0.37f));
        int wsc = cg3(b, OP_(MAD), turn, C(-0.4f * sg), C(1.0f));
        cg_op(b, OP_(CLAMP), wsc, wsc, C(0.45f), C(1.15f));
        int bu = cg2(b, OP_(SUB), hx, bcx);
        cgi2(b, OP_(DIV), bu, cg2(b, OP_(MUL), wsc, C(0.24f * eo)));
        int buo = cg2(b, OP_(MUL), bu, C(sg));
        int yc = cg2(b, OP_(MUL), bu, bu);
        cg_op(b, OP_(MAD), yc, yc, C(-0.05f), C(0.38f));
        cg_op(b, OP_(MAD), yc, buo, C(0.08f * L->brow), yc); /* fierce: the inner ends drop */
        cg_op(b, OP_(SUB), yc, hy, yc, 0);
        cg_op(b, OP_(ABS), yc, yc, 0, 0);
        int th = cg3(b, OP_(MAD), buo, C(-0.012f), C(S->fem ? 0.024f : 0.034f));
        cgi2(b, OP_(SUB), yc, th);
        int bm = dins(D, yc, pxh);
        int ex = cg1(b, OP_(ABS), bu);
        cgi2(b, OP_(SUB), ex, C(1.0f));
        cgi2(b, OP_(MUL), ex, C(0.24f * eo));
        cgi2(b, OP_(MUL), bm, dins(D, ex, pxh));
        cgi2(b, OP_(MUL), bm, cg2(b, OP_(MUL), fv, C(0.85f)));
        dpaint(D, bm, S->brow[0], S->brow[1], S->brow[2]);
        SCOPE_END
    }
    b1u_pb_place(b, skiph);
    SCOPE_END
}

/* ======================= robots: armour plates over a dark frame ======================== */

/* a band across the segment a -> b at fraction t (half-width hw metres), inside coverage inm:
 * filled with col (or only its two ink edges when col is NULL) - panel lines and trim */
static void dband(fdr *D, int ax, int ay, int bx_, int by_, float t, float hw, int inm, const float *col) {
    b1u_pb *b = D->P->b;
    SCOPE_BEGIN
    int ex = cg2(b, OP_(SUB), bx_, ax), ey = cg2(b, OP_(SUB), by_, ay);
    int l = cg2(b, OP_(LEN2), ex, ey);
    cg_op(b, OP_(MAX), l, l, C(1e-6f), 0);
    cgi2(b, OP_(DIV), ex, l);
    cgi2(b, OP_(DIV), ey, l);
    int u = cg2(b, OP_(SUB), D->x, ax);
    cgi2(b, OP_(MUL), u, ex);
    int v = cg2(b, OP_(SUB), D->y, ay);
    cg_op(b, OP_(MAD), u, v, ey, u);       /* along, screen units */
    cg_op(b, OP_(MUL), v, l, C(t), 0);
    cgi2(b, OP_(SUB), u, v);
    cg_op(b, OP_(ABS), u, u, 0, 0);        /* screen units from the band's middle */
    cg_op(b, OP_(MUL), v, D->k, C(hw), 0);
    cgi2(b, OP_(SUB), u, v);               /* < 0 inside the band */
    if (col) {
        int m = dins(D, u, D->aa);
        cgi2(b, OP_(MUL), m, inm);
        dpaint(D, m, col[0], col[1], col[2]);
        cg_f(b, m);
    }
    cg_op(b, OP_(ABS), u, u, 0, 0);
    int w = cg2(b, OP_(MUL), D->lw, C(0.5f));
    int e = cg2(b, OP_(ADD), w, D->aa);
    int ln = cg3(b, OP_(SSTEP), e, w, u);
    cgi2(b, OP_(MUL), ln, inm);
    cgi2(b, OP_(MUL), ln, C(0.85f));
    dpaint(D, ln, 0.10f, 0.08f, 0.12f);
    SCOPE_END
}

/* an ink seam from a to b (register points), only inside coverage inm */
static void dseam(fdr *D, int ax, int ay, int bx_, int by_, float w, int inm) {
    b1u_pb *b = D->P->b;
    SCOPE_BEGIN
    int d = dseg2(D, ax, ay, bx_, by_, 0, 0, NULL, NULL);
    int ww = cg2(b, OP_(MUL), D->lw, C(w));
    int e = cg2(b, OP_(ADD), ww, D->aa);
    int ln = cg3(b, OP_(SSTEP), e, ww, d);
    cgi2(b, OP_(MUL), ln, inm);
    dpaint(D, ln, 0.10f, 0.08f, 0.12f);
    SCOPE_END
}

/* a glowing light (eye, core): a bright core shading to its colour, and a soft halo over what
 * is already painted; d is the light's distance (screen units), r its radius (metres) */
static void dglow(fdr *D, int d, float r, const float *g, float gain) {
    b1u_pb *b = D->P->b;
    SCOPE_BEGIN
    int hc = cg2(b, OP_(MUL), D->k, C(r));
    cg_op(b, OP_(DIV), hc, d, hc, 0);       /* < 0 inside, in radii */
    /* the halo: falls off over two radii outside */
    {
        int h = cg3(b, OP_(SSTEP), C(2.2f), C(0.0f), hc);
        cgi2(b, OP_(MUL), h, h);
        cgi2(b, OP_(MUL), h, C(0.45f * gain));
        if (D->mask >= 0) cgi2(b, OP_(MUL), h, D->mask);
        cg_op(b, OP_(MIX), D->out.x, D->out.x, C(g[0]), h);
        cg_op(b, OP_(MIX), D->out.y, D->out.y, C(g[1]), h);
        cg_op(b, OP_(MIX), D->out.z, D->out.z, C(g[2]), h);
        cg_f(b, h);
    }
    /* the light: a bright core shading to its colour */
    int core = cg3(b, OP_(SSTEP), C(-0.2f), C(-0.7f), hc);
    cg_f(b, hc);
    int in = dcov(D, d);
    cgi2(b, OP_(MUL), in, C(fminf(gain, 1.0f)));
    if (D->mask >= 0) cgi2(b, OP_(MUL), in, D->mask);
    for (int i = 0; i < 3; i++) {
        int c = cg3(b, OP_(MIX), C(g[i]), C(fminf(0.75f + g[i] * 0.3f, 1.0f)), core);
        int o = i == 0 ? D->out.x : i == 1 ? D->out.y : D->out.z;
        cg_op(b, OP_(MIX), o, o, c, in);
        cg_f(b, c);
    }
    SCOPE_END
}

/* ---- the held weapon (B1U_WPN_*), from the points the host puts in the right fist: the grip
 * (a katana's dark cord wrap with its diamonds, a sword's leather, a pole's wooden shaft),
 * the blade in painted steel (a katana bowed through its middle point, a sword with a fuller,
 * a leaf-shaped spearhead) or of light, and the guard over the blade's root ---- */
static void fig_weapon(fdr *D, const fsty *S) {
    b1u_pb *b = D->P->b;
    const int wp = S->L->weapon;
    if (wp <= B1U_WPN_NONE || wp >= B1U_WPN_COUNT) return;
    const int f = D->f;
    const int WB = DP(B1U_FP_WPNB), WG = DP(B1U_FP_WPNG), WM = DP(B1U_FP_WPNM), WT = DP(B1U_FP_WPNT);
    const float hs = S->hs;
    const int pole = wp == B1U_WPN_SPEAR || wp == B1U_WPN_STAFF;
    float steel[3], grip[3], fit[3], dark[3], glow[3];
    static const float c_steel[3] = {0.80f, 0.84f, 0.90f}, c_wrap[3] = {0.13f, 0.12f, 0.21f}, c_leather[3] = {0.36f, 0.22f, 0.14f},
                       c_wood[3] = {0.55f, 0.36f, 0.20f}, c_hilt[3] = {0.55f, 0.57f, 0.62f}, c_brass[3] = {0.80f, 0.64f, 0.30f},
                       c_iron[3] = {0.18f, 0.16f, 0.19f};
    const float *gsrc = pole ? c_wood : wp == B1U_WPN_SWORD ? c_leather : wp == B1U_WPN_BEAM ? c_hilt : c_wrap;
    const float *fsrc = wp == B1U_WPN_SWORD || wp == B1U_WPN_DAGGER ? c_brass : c_iron;
    for (int i = 0; i < 3; i++) {
        steel[i] = c_steel[i] * S->lightk[i];
        grip[i] = gsrc[i] * S->lightk[i];
        fit[i] = fsrc[i] * S->lightk[i];
        dark[i] = c_iron[i] * S->lightk[i];
    }
    /* a blade of light: a robot's in the colour of its eyes; a hero's blue, the opponent's red */
    if (S->outfit == B1U_OUTFIT_ROBOT) memcpy(glow, S->L->eye_color, sizeof glow);
    else if (S->fight && f == 1) { glow[0] = 1.0f; glow[1] = 0.28f; glow[2] = 0.22f; }
    else { glow[0] = 0.42f; glow[1] = 0.86f; glow[2] = 1.0f; }
    const float metal0 = D->metal;
    SCOPE_BEGIN
    /* the blade's direction on screen (guard to tip, or along the shaft), for the guard */
    int ex = cg2(b, OP_(SUB), d2x(f, pole ? WG : WT), d2x(f, WB)), ey = cg2(b, OP_(SUB), d2y(f, pole ? WG : WT), d2y(f, WB));
    {
        int l = cg2(b, OP_(LEN2), ex, ey);
        cg_op(b, OP_(MAX), l, l, C(1e-6f), 0);
        cgi2(b, OP_(DIV), ex, l);
        cgi2(b, OP_(DIV), ey, l);
        cg_f(b, l);
    }
    /* ---- the grip, or the shaft ---- */
    {
        SCOPE_BEGIN
        float rg = (pole ? 0.017f : wp == B1U_WPN_DAGGER ? 0.012f : 0.0155f) * hs;
        int u, v;
        int d = dpanel(D, WB, WG, rg, rg, &u, &v);
        int dr = dseg(D, WB, WG, rg, rg, NULL, NULL); /* rounded ends */
        cgi2(b, OP_(MAX), d, dr);
        cg_f(b, dr);
        /* the shadow side: the offset across the grip, as a screen vector (dpanel's v runs
         * along (ey, -ex)) */
        int qx = cg2(b, OP_(MUL), v, ey);
        int qy = cg2(b, OP_(MUL), v, ex);
        cg_op(b, OP_(NEG), qy, qy, 0, 0);
        int rk = cg2(b, OP_(MUL), D->k, C(rg));
        cgi2(b, OP_(MUL), qx, rk);
        cgi2(b, OP_(MUL), qy, rk);
        cg_f(b, rk);
        D->metal = wp == B1U_WPN_BEAM ? 1.0f : 0.0f;
        dlay(D, d, grip, qx, qy, rg, 0.9f);
        if (wp == B1U_WPN_KATANA || wp == B1U_WPN_DAGGER) {
            /* the cord wrap: pale diamonds of ray skin between the crossings */
            SCOPE_BEGIN
            int t = cg2(b, OP_(MUL), u, C(wp == B1U_WPN_KATANA ? 7.0f : 3.0f));
            cg_op(b, OP_(FRACT), t, t, 0, 0);
            cgi2(b, OP_(SUB), t, C(0.5f));
            cg_op(b, OP_(ABS), t, t, 0, 0);
            int av = cg1(b, OP_(ABS), v);
            cg_op(b, OP_(MAD), t, t, C(2.0f), av);
            cgi2(b, OP_(SUB), t, C(0.62f)); /* < 0 inside a diamond */
            int px = cg2(b, OP_(DIV), D->aa, cg2(b, OP_(MUL), D->k, C(rg)));
            int m = dins(D, t, px);
            cgi2(b, OP_(MUL), m, dcov(D, d));
            cgi2(b, OP_(MUL), m, C(0.85f));
            dpaint(D, m, 0.86f * S->lightk[0], 0.83f * S->lightk[1], 0.76f * S->lightk[2]);
            SCOPE_END
        }
        if (wp == B1U_WPN_STAFF) {
            /* iron caps on both ends */
            int ax, ay;
            dlerp(D, WB, WG, 0.035f, &ax, &ay);
            int cv = dcov(D, d);
            dband(D, d2x(f, WB), d2y(f, WB), ax, ay, 0.0f, 0.06f * hs, cv, dark);
            dband(D, ax, ay, d2x(f, WG), d2y(f, WG), 1.0f + 0.036f, 0.06f * hs, cv, dark);
            FREE(ax, ay, cv);
        }
        SCOPE_END
    }
    /* ---- the blade ---- */
    if (wp != B1U_WPN_STAFF) {
        SCOPE_BEGIN
        D->metal = 1.0f;
        int qx, qy, d;
        if (wp == B1U_WPN_SPEAR) {
            /* a leaf: widest a third of the way up, to a point */
            d = dseg(D, WG, WM, 0.007f * hs, 0.026f * hs, &qx, &qy);
            int d2 = dseg(D, WM, WT, 0.026f * hs, 0.001f * hs, NULL, NULL);
            dsmin(D, d, d2, 0.006f * hs);
            cg_f(b, d2);
        } else {
            /* drawn a little broad, as anime draws blades, so the steel reads inside its ink */
            float r0 = (wp == B1U_WPN_SWORD ? 0.026f : wp == B1U_WPN_DAGGER ? 0.018f : wp == B1U_WPN_BEAM ? 0.019f : 0.02f) * hs;
            float r1 = r0 * (wp == B1U_WPN_SWORD ? 0.8f : 0.86f), kp = wp == B1U_WPN_BEAM ? 0.96f : wp == B1U_WPN_KATANA ? 0.9f : 0.82f;
            int kx, ky;
            dlerp(D, WM, WT, kp * 2.0f - 1.0f, &kx, &ky); /* where the point begins (the middle point is half way) */
            d = dseg2(D, d2x(f, WG), d2y(f, WG), d2x(f, WM), d2y(f, WM), r0, (r0 + r1) * 0.5f, &qx, &qy);
            int d2 = dseg2(D, d2x(f, WM), d2y(f, WM), kx, ky, (r0 + r1) * 0.5f, r1, NULL, NULL);
            cgi2(b, OP_(MIN), d, d2);
            cg_f(b, d2);
            d2 = dseg2(D, kx, ky, d2x(f, WT), d2y(f, WT), r1, wp == B1U_WPN_BEAM ? r1 * 0.8f : 0.001f * hs, NULL, NULL);
            cgi2(b, OP_(MIN), d, d2);
            FREE(d2, kx, ky);
        }
        if (wp == B1U_WPN_BEAM) {
            /* the light: a white core, its colour at the edge, a halo over the world */
            dglow(D, d, 0.017f * hs, glow, 1.25f);
            SCOPE_BEGIN
            int hc = cg2(b, OP_(MUL), D->k, C(0.017f * hs));
            cg_op(b, OP_(DIV), hc, d, hc, 0);
            int h = cg3(b, OP_(SSTEP), C(2.2f), C(0.0f), hc);
            cgi2(b, OP_(MUL), h, h);
            cgi2(b, OP_(MUL), h, C(0.56f));
            cgi2(b, OP_(MAX), h, dcov(D, d));
            if (D->mask >= 0) cgi2(b, OP_(MUL), h, D->mask);
            cgi2(b, OP_(MAX), D->cov, h);
            SCOPE_END
        } else {
            /* a finer ink line than the body's */
            int lw0 = D->lw;
            D->lw = cg2(b, OP_(MUL), lw0, C(0.6f));
            dlay(D, d, steel, qx, qy, (wp == B1U_WPN_SWORD ? 0.026f : 0.02f) * hs, 1.0f);
            cg_f(b, D->lw);
            D->lw = lw0;
            if (wp == B1U_WPN_SWORD) {
                /* the fuller: a groove down the middle of the blade */
                int ax, ay;
                dlerp(D, WG, WT, 0.04f, &ax, &ay);
                int bx_, by_;
                dlerp(D, WG, WT, 0.7f, &bx_, &by_);
                int cv = dcov(D, d);
                cgi2(b, OP_(MUL), cv, C(0.7f));
                dseam(D, ax, ay, bx_, by_, 0.35f, cv);
                FREE(ax, ay, bx_, by_, cv);
            }
        }
        SCOPE_END
    }
    /* ---- the guard over the blade's root: a katana's round tsuba, a sword's cross, a
     * spear's socket; the beam's emitter ---- */
    {
        SCOPE_BEGIN
        float half = (wp == B1U_WPN_SWORD ? 0.1f : wp == B1U_WPN_KATANA ? 0.036f : wp == B1U_WPN_DAGGER ? 0.04f
                      : wp == B1U_WPN_BEAM ? 0.021f : 0.019f) * hs;
        float th = (wp == B1U_WPN_KATANA ? 0.009f : wp == B1U_WPN_SWORD ? 0.012f : 0.008f) * hs;
        if (wp == B1U_WPN_STAFF) { half = 0; th = 0; }
        if (half > 0) {
            int px = cg2(b, OP_(MUL), ey, cg2(b, OP_(MUL), D->k, C(-half)));
            int py = cg2(b, OP_(MUL), ex, cg2(b, OP_(MUL), D->k, C(half)));
            int ax = cg2(b, OP_(SUB), d2x(f, WG), px), ay = cg2(b, OP_(SUB), d2y(f, WG), py);
            int bx_ = cg2(b, OP_(ADD), d2x(f, WG), px), by_ = cg2(b, OP_(ADD), d2y(f, WG), py);
            int qx, qy;
            int d = dseg2(D, ax, ay, bx_, by_, th, th, &qx, &qy);
            D->metal = 1.0f;
            dlay(D, d, wp == B1U_WPN_BEAM ? dark : fit, qx, qy, th * 2.0f, 0.9f);
            FREE(px, py, ax, ay, bx_, by_, d);
        }
        if (wp == B1U_WPN_SWORD) {
            /* the pommel */
            int qx, qy;
            int d = ddisc(D, WB, 0.02f * hs, 0, 0, &qx, &qy);
            dlay(D, d, fit, qx, qy, 0.02f * hs, 0.9f);
        }
        SCOPE_END
    }
    FREE(ex, ey);
    SCOPE_END
    D->metal = metal0;
}

/* the robot's palette: plates (main, trim, secondary), the frame, the light of its eyes */
typedef struct { float main[3], trim[3], sec[3], frame[3], dark[3], glow[3]; } rsty;

static void rob_style(rsty *R, const fsty *S) {
    for (int i = 0; i < 3; i++) {
        R->main[i] = S->top[i];
        R->trim[i] = S->top2[i];
        R->sec[i] = S->bot[i];
        R->frame[i] = S->skin[i];
        R->dark[i] = S->skin[i] * 0.6f;
        R->glow[i] = S->L->eye_color[i];
    }
}

/* legs: a dark frame, plated thighs, knee guards, shins that flare toward the ankle, boots */
static void rob_legs(fdr *D, const fsty *S, const rsty *R) {
    b1u_pb *b = D->P->b;
    int f = D->f;
    SCOPE_BEGIN
    float Lm = S->Lm;
    int legcov = cg1(b, OP_(MOV), C(0.0f));
    int zf = cg2(b, OP_(SUB), djz(D, 14), djz(D, 11));
    cg_op(b, OP_(SSTEP), zf, C(0.0f), C(0.06f), zf);
    for (int side = 0; side < 2; side++) {
        int hp = side ? 13 : 10, kn = side ? 14 : 11, an = side ? 15 : 12;
        int heel = DP(side ? B1U_FP_HEELR : B1U_FP_HEELL), toe = DP(side ? B1U_FP_TOER : B1U_FP_TOEL);
        SCOPE_BEGIN
        if (side) {
            D->mask = cg2(b, OP_(MUL), zf, legcov);
            cg_op(b, OP_(MAD), D->mask, D->mask, C(-1.0f), C(1.0f));
        }
        int all = cg1(b, OP_(MOV), C(1e6f));
        {   /* the frame */
            SCOPE_BEGIN
            int qx, qy;
            int d = dseg(D, DJ(hp), DJ(kn), 0.05f * Lm, 0.044f * Lm, &qx, &qy);
            int d2 = dseg(D, DJ(kn), DJ(an), 0.044f * Lm, 0.04f * Lm, NULL, NULL);
            cgi2(b, OP_(MIN), d, d2);
            dlay(D, d, R->frame, qx, qy, 0.11f * Lm, 1.0f);
            cgi2(b, OP_(MIN), all, d);
            SCOPE_END
        }
        {   /* the thigh plate */
            SCOPE_BEGIN
            int ax, ay, bx_, by_, qx, qy;
            dlerp(D, DJ(hp), DJ(kn), 0.12f, &ax, &ay);
            dlerp(D, DJ(hp), DJ(kn), 0.8f, &bx_, &by_);
            int d = dseg2(D, ax, ay, bx_, by_, 0.078f * Lm, 0.064f * Lm, &qx, &qy);
            dlay(D, d, R->sec, qx, qy, 0.17f * Lm, 1.0f);
            int in = dcov(D, d);
            dband(D, ax, ay, bx_, by_, 0.55f, 0.0f, in, NULL);
            cgi2(b, OP_(MIN), all, d);
            SCOPE_END
        }
        {   /* the shin: wider toward the ankle, a seam down its front and a cut across */
            SCOPE_BEGIN
            int mx, my, qx, qy;
            dlerp(D, DJ(kn), DJ(an), 0.72f, &mx, &my);
            int d = dseg2(D, d2x(f, DJ(kn)), d2y(f, DJ(kn)), mx, my, 0.06f * Lm, 0.082f * Lm, &qx, &qy);
            int d2 = dseg2(D, mx, my, d2x(f, DJ(an)), d2y(f, DJ(an)), 0.082f * Lm, 0.066f * Lm, NULL, NULL);
            dsmin(D, d, d2, 0.02f);
            dlay(D, d, R->main, qx, qy, 0.18f * Lm, 1.0f);
            int in = dcov(D, d);
            dband(D, d2x(f, DJ(kn)), d2y(f, DJ(kn)), d2x(f, DJ(an)), d2y(f, DJ(an)), 0.42f, 0.0f, in, NULL);
            dband(D, d2x(f, DJ(kn)), d2y(f, DJ(kn)), d2x(f, DJ(an)), d2y(f, DJ(an)), 0.86f, 0.018f * Lm, in, R->trim);
            cgi2(b, OP_(MIN), all, d);
            SCOPE_END
        }
        {   /* the knee guard */
            SCOPE_BEGIN
            int qx, qy;
            int d = ddisc(D, DJ(kn), 0.058f * Lm, 0, 0, &qx, &qy);
            dlay(D, d, R->trim, qx, qy, 0.13f * Lm, 1.0f);
            cgi2(b, OP_(MIN), all, d);
            SCOPE_END
        }
        {   /* the boot, on the ground */
            SCOPE_BEGIN
            int sk = cg2(b, OP_(MUL), D->k, C(0.05f * Lm));
            int hy_ = cg2(b, OP_(SUB), d2y(f, heel), sk);
            int ty_ = cg2(b, OP_(SUB), d2y(f, toe), sk);
            int sx, sy;
            int ds = dseg2(D, d2x(f, heel), hy_, d2x(f, toe), ty_, 0.058f * Lm, 0.044f * Lm, &sx, &sy);
            dlay(D, ds, R->sec, sx, sy, 0.13f * Lm, 1.0f);
            int in = dcov(D, ds);
            dband(D, d2x(f, heel), hy_, d2x(f, toe), ty_, 0.55f, 0.0f, in, NULL);
            cgi2(b, OP_(MIN), all, ds);
            SCOPE_END
        }
        if (!side) {
            int c = dcov(D, all);
            cgi2(b, OP_(MAX), legcov, c);
        }
        SCOPE_END
        D->mask = -1;
    }
    SCOPE_END
}

/* the neck: a thick ribbed column */
static void rob_neck(fdr *D, const fsty *S, const rsty *R) {
    b1u_pb *b = D->P->b;
    int f = D->f;
    SCOPE_BEGIN
    int bx_, by_;
    dlerp(D, DJ(2), DJ(1), 0.6f, &bx_, &by_);
    float r = 0.062f * S->hs;
    int qx, qy;
    int d = dseg2(D, d2x(f, DJ(3)), d2y(f, DJ(3)), bx_, by_, r * 0.9f, r * 1.1f, &qx, &qy);
    dlay(D, d, R->frame, qx, qy, r * 2.2f, 1.0f);
    int in = dcov(D, d);
    dband(D, d2x(f, DJ(3)), d2y(f, DJ(3)), bx_, by_, 0.62f, 0.0f, in, NULL);
    dband(D, d2x(f, DJ(3)), d2y(f, DJ(3)), bx_, by_, 0.76f, 0.0f, in, NULL);
    dband(D, d2x(f, DJ(3)), d2y(f, DJ(3)), bx_, by_, 0.9f, 0.0f, in, NULL);
    SCOPE_END
}

/* the body: hip armour, a ribbed waist, a broad chest plate with a shoulder yoke, a seam down
 * the middle and a glowing core; returns the coverage (the far arm goes behind it) */
static int rob_torso(fdr *D, const fsty *S, const rsty *R) {
    b1u_pb *b = D->P->b;
    int f = D->f;
    int tc = cg1(b, OP_(MOV), C(0.0f));
    SCOPE_BEGIN
    float G = S->G;
    int cx, cy, lx, ly, wx, wy;
    dlerp(D, DJ(0), DJ(1), 0.92f, &cx, &cy); /* the plate's top sits under the yoke: the neck shows */
    dlerp(D, DJ(0), DJ(1), 0.58f, &lx, &ly);
    dlerp(D, DJ(0), DJ(1), 0.1f, &wx, &wy);
    int all = cg1(b, OP_(MOV), C(1e6f));
    {   /* the waist: dark ribs */
        SCOPE_BEGIN
        int qx, qy;
        int d = dseg2(D, wx, wy, lx, ly, 0.08f * G, 0.088f * G, &qx, &qy);
        dlay(D, d, R->frame, qx, qy, 0.2f * G, 1.0f);
        int in = dcov(D, d);
        dband(D, wx, wy, lx, ly, 0.4f, 0.0f, in, NULL);
        dband(D, wx, wy, lx, ly, 0.7f, 0.0f, in, NULL);
        cgi2(b, OP_(MIN), all, d);
        SCOPE_END
    }
    FREE(wx, wy);
    {   /* hip armour: a belt across the hips and a plate below the pelvis */
        SCOPE_BEGIN
        int qx, qy, px, py;
        int d = dseg(D, DJ(10), DJ(13), 0.082f * G, 0.082f * G, &qx, &qy);
        dlerp(D, DJ(1), DJ(0), 1.2f, &px, &py);
        int d2 = dseg2(D, d2x(f, DJ(0)), d2y(f, DJ(0)), px, py, 0.07f * G, 0.045f * G, NULL, NULL);
        dsmin(D, d, d2, 0.02f);
        dlay(D, d, R->sec, qx, qy, 0.2f * G, 1.0f);
        int in = dcov(D, d2);
        dlay(D, d2, R->trim, qx, qy, 0.2f * G, 1.0f);
        cgi2(b, OP_(MIN), all, d);
        cg_f(b, in);
        SCOPE_END
    }
    {   /* the chest plate and the shoulder yoke */
        SCOPE_BEGIN
        int slx, sly, srx, sry, qx, qy;
        dlerp(D, DJ(1), DJ(4), 0.9f, &slx, &sly);
        dlerp(D, DJ(1), DJ(7), 0.9f, &srx, &sry);
        int d = dseg2(D, cx, cy, lx, ly, 0.15f * G, 0.105f * G, &qx, &qy);
        int d2 = dseg2(D, slx, sly, srx, sry, 0.065f * G, 0.065f * G, NULL, NULL);
        dsmin(D, d, d2, 0.04f);
        FREE(d2, slx, sly, srx, sry);
        dlay(D, d, R->main, qx, qy, 0.33f * G, 1.0f);
        int in = dcov(D, d);
        /* a collar of trim over the yoke, the seam down the middle, a cut under the chest */
        dband(D, cx, cy, lx, ly, 0.08f, 0.02f * G, in, R->trim);
        dseam(D, cx, cy, lx, ly, 0.45f, in);
        dband(D, cx, cy, lx, ly, 0.78f, 0.0f, in, NULL);
        cgi2(b, OP_(MIN), all, d);
        {   /* two vents on the upper chest, each with two slits */
            SCOPE_BEGIN
            int sc = cg2(b, OP_(MUL), D->k, C(0.1f * G));
            int vx, vy;
            dframe(D, DJ(1), DJ(0), sc, &vx, &vy);
            cg_op(b, OP_(ABS), vx, vx, 0, 0);
            cgi2(b, OP_(SUB), vx, C(0.88f));
            cg_op(b, OP_(ABS), vx, vx, 0, 0);
            cgi2(b, OP_(SUB), vx, C(0.36f));
            cgi2(b, OP_(SUB), vy, C(0.05f));
            int ay_ = cg1(b, OP_(ABS), vy);
            cgi2(b, OP_(SUB), ay_, C(0.2f));
            int vd = cg2(b, OP_(MAX), vx, ay_);    /* a box, in units of 0.1 G */
            cgi2(b, OP_(MUL), vd, sc);
            int m = dcov(D, vd);
            cgi2(b, OP_(MUL), m, in);
            dpaint(D, m, R->trim[0], R->trim[1], R->trim[2]);
            /* its ink edge and the slits */
            int e = cg1(b, OP_(ABS), vd);
            int w = cg2(b, OP_(MUL), D->lw, C(0.5f));
            int ln = cg3(b, OP_(SSTEP), cg2(b, OP_(ADD), w, D->aa), w, e);
            cg_op(b, OP_(ABS), ay_, vy, 0, 0);
            cgi2(b, OP_(SUB), ay_, C(0.08f));
            cg_op(b, OP_(ABS), ay_, ay_, 0, 0);
            cgi2(b, OP_(MUL), ay_, sc);
            int sl = cg3(b, OP_(SSTEP), cg2(b, OP_(ADD), w, D->aa), w, ay_);
            cgi2(b, OP_(MUL), sl, m);
            cgi2(b, OP_(MAX), ln, sl);
            cgi2(b, OP_(MUL), ln, in);
            cgi2(b, OP_(MUL), ln, C(0.85f));
            dpaint(D, ln, 0.10f, 0.08f, 0.12f);
            SCOPE_END
        }
        /* the core light, in the middle of the chest */
        int ox, oy;
        dlerp(D, DJ(1), DJ(0), 0.24f, &ox, &oy);
        FREE(qx, qy, in);
        int dr = dseg2(D, ox, oy, ox, oy, 0.045f * G, 0.045f * G, NULL, NULL);
        dlay(D, dr, R->dark, -1, -1, 0.1f, 0.0f);
        cg_op(b, OP_(MAD), dr, D->k, C(0.015f * G), dr); /* the light, a little inside the ring */
        dglow(D, dr, 0.03f * G, R->glow, 0.8f);
        SCOPE_END
    }
    int cv = dcov(D, all);
    cg_op(b, OP_(MOV), tc, cv, 0, 0);
    SCOPE_END
    return tc;
}

/* arms: a frame, a plated upper arm, a heavy gauntlet with a trim cuff, a blocky fist, and a
 * big shoulder guard over it all */
static void rob_arms(fdr *D, const fsty *S, const rsty *R, int tcov) {
    b1u_pb *b = D->P->b;
    int f = D->f;
    SCOPE_BEGIN
    float Lm = S->Lm, G = S->G;
    int zf = cg2(b, OP_(SUB), djz(D, 7), djz(D, 4));
    cg_op(b, OP_(SSTEP), zf, C(0.0f), C(0.05f), zf);
    D->metal = 0.0f;
    arms_weapon(D, S, zf, tcov);
    D->metal = 1.0f;
    for (int side = 0; side < 2; side++) {
        int sh = side ? 7 : 4, el = side ? 8 : 5, ha = side ? 9 : 6;
        int fist = DP(side ? B1U_FP_FISTR : B1U_FP_FISTL);
        SCOPE_BEGIN
        int far = side ? cg1(b, OP_(MOV), zf) : cg2(b, OP_(SUB), C(1.0f), zf);
        D->mask = cg2(b, OP_(MUL), far, tcov);
        cg_op(b, OP_(MAD), D->mask, D->mask, C(-1.0f), C(1.0f));
        int rx, ry;
        dlerp(D, DJ(1), DJ(sh), 0.95f, &rx, &ry);
        {   /* the frame */
            SCOPE_BEGIN
            int qx, qy;
            int d = dseg2(D, rx, ry, d2x(f, DJ(el)), d2y(f, DJ(el)), 0.042f * Lm, 0.04f * Lm, &qx, &qy);
            int d2 = dseg(D, DJ(el), DJ(ha), 0.04f * Lm, 0.034f * Lm, NULL, NULL);
            cgi2(b, OP_(MIN), d, d2);
            dlay(D, d, R->frame, qx, qy, 0.1f * Lm, 1.0f);
            SCOPE_END
        }
        {   /* the upper-arm plate */
            SCOPE_BEGIN
            int ax, ay, bx_, by_, qx, qy;
            dlerp(D, DJ(sh), DJ(el), 0.2f, &ax, &ay);
            dlerp(D, DJ(sh), DJ(el), 0.8f, &bx_, &by_);
            int d = dseg2(D, ax, ay, bx_, by_, 0.055f * Lm, 0.05f * Lm, &qx, &qy);
            dlay(D, d, R->sec, qx, qy, 0.12f * Lm, 1.0f);
            SCOPE_END
        }
        {   /* the elbow joint */
            SCOPE_BEGIN
            int qx, qy;
            int d = ddisc(D, DJ(el), 0.045f * Lm, 0, 0, &qx, &qy);
            dlay(D, d, R->dark, qx, qy, 0.1f * Lm, 1.0f);
            SCOPE_END
        }
        {   /* the gauntlet */
            SCOPE_BEGIN
            int ax, ay, bx_, by_, qx, qy;
            dlerp(D, DJ(el), DJ(ha), 0.12f, &ax, &ay);
            dlerp(D, DJ(el), DJ(ha), 0.92f, &bx_, &by_);
            int d = dseg2(D, ax, ay, bx_, by_, 0.056f * Lm, 0.07f * Lm, &qx, &qy);
            dlay(D, d, R->main, qx, qy, 0.15f * Lm, 1.0f);
            int in = dcov(D, d);
            dband(D, ax, ay, bx_, by_, 0.86f, 0.022f * Lm, in, R->trim);
            dband(D, ax, ay, bx_, by_, 0.4f, 0.0f, in, NULL);
            SCOPE_END
        }
        {   /* the fist */
            SCOPE_BEGIN
            int qx, qy;
            int d = dseg(D, DJ(ha), fist, 0.04f * Lm, 0.05f * Lm, &qx, &qy);
            dlay(D, d, R->frame, qx, qy, 0.11f * Lm, 1.0f);
            int in = dcov(D, d);
            dband(D, d2x(f, DJ(ha)), d2y(f, DJ(ha)), d2x(f, fist), d2y(f, fist), 0.75f, 0.0f, in, NULL);
            SCOPE_END
        }
        {   /* the shoulder guard: a broad rounded plate over the joint, edged in trim */
            SCOPE_BEGIN
            int ax, ay, bx_, by_, qx, qy;
            dlerp(D, DJ(1), DJ(sh), 0.82f, &ax, &ay);
            dlerp(D, DJ(sh), DJ(el), 0.3f, &bx_, &by_);
            int d = dseg2(D, ax, ay, bx_, by_, 0.105f * G, 0.088f * G, &qx, &qy);
            dlay(D, d, R->main, qx, qy, 0.23f * G, 1.0f);
            int in = dcov(D, d);
            dband(D, ax, ay, bx_, by_, 0.95f, 0.03f * G, in, R->trim);
            dband(D, ax, ay, bx_, by_, 0.45f, 0.0f, in, NULL);
            SCOPE_END
        }
        SCOPE_END
        D->mask = -1;
    }
    SCOPE_END
}

/* the head: a rounded helmet, side sensor pods, a V-shaped crest, and on the face a dark visor
 * with two glowing eyes over a grilled face plate. No hair, no skin. The eyes brighten as the
 * robot speaks. */
static void rob_head(fdr *D, const fsty *S, const rsty *R) {
    b1u_pb *b = D->P->b;
    int f = D->f;
    const b1u_figure_look *L = S->L;
    SCOPE_BEGIN
    int Rk = cg2(b, OP_(MUL), D->k, C(S->R));
    int near = cg2(b, OP_(SUB), D->x, d2x(f, DJ(3)));
    int ny = cg2(b, OP_(SUB), D->y, d2y(f, DJ(3)));
    cg_op(b, OP_(LEN2), near, near, ny, 0);
    cg_op(b, OP_(MUL), ny, Rk, C(2.6f), 0);
    cg_op(b, OP_(LT), near, near, ny, 0);
    int skiph = b1u_pb_label(b);
    b1u_pb_jmp(b, OP_(JNONE), near, skiph);
    FREE(near, ny);
    int hx, hy;
    dframe(D, DJ(3), DJ(2), Rk, &hx, &hy);
    int turn = cg_u(D->ub + 2);
    int fz = cg_u(D->ub + 8);
    int fv = cg3(b, OP_(SSTEP), C(0.5f), C(0.15f), fz); /* 1: the face is toward us */
    int qx = cg2(b, OP_(MUL), hx, Rk), qy = cg2(b, OP_(MUL), hy, Rk);
    int fc = cg2(b, OP_(MUL), turn, C(0.3f));            /* the face's middle slides with the turn */
    const int fem = S->fem;
    if (fem) {
        /* an android girl: two long plates fall from the back of the head as hair would,
         * swinging to the side away from where she faces */
        SCOPE_BEGIN
        int tx = cg3(b, OP_(MAD), turn, C(0.3f), hx);
        int d = llock(D, tx, hy, -0.55f, 0.35f, -0.9f, -1.75f, 0.27f, 0.07f);
        int d2 = llock(D, tx, hy, 0.55f, 0.35f, 0.9f, -1.75f, 0.27f, 0.07f);
        cgi2(b, OP_(MIN), d, d2);
        cgi2(b, OP_(MUL), d, Rk);
        dlay(D, d, R->trim, qx, qy, S->R * 1.6f, 1.0f);
        SCOPE_END
    }
    /* side sensor pods (headphone-like on an android girl), behind the helmet's edge */
    for (int e = 0; e < 2; e++) {
        SCOPE_BEGIN
        float sg = e ? 1.0f : -1.0f, pr = fem ? 0.27f : 0.21f;
        int ex = cg3(b, OP_(MAD), turn, C(-0.25f), C(sg * (fem ? 0.84f : 0.8f)));
        cg_op(b, OP_(SUB), ex, hx, ex, 0);
        int ey = cg2(b, OP_(ADD), hy, C(fem ? 0.05f : 0.12f));
        int d = cg2(b, OP_(LEN2), ex, ey);
        cgi2(b, OP_(SUB), d, C(pr));
        cgi2(b, OP_(MUL), d, Rk);
        dlay(D, d, fem ? R->trim : R->dark, qx, qy, S->R * 1.2f, 1.0f);
        cg_op(b, OP_(LEN2), d, ex, ey, 0);
        cgi2(b, OP_(SUB), d, C(pr * 0.5f));
        cgi2(b, OP_(MUL), d, Rk);
        dlay(D, d, fem ? R->main : R->trim, -1, -1, S->R, 0.0f);
        SCOPE_END
    }
    /* the helmet: a domed crown over a squared jaw (a rounder, smaller jaw on a girl) */
    int hd;
    {
        hd = cg2(b, OP_(SUB), hy, C(0.15f));
        cg_op(b, OP_(LEN2), hd, hx, hd, 0);
        cgi2(b, OP_(SUB), hd, C(fem ? 0.84f : 0.8f));
        const float jy = -0.38f, jw = fem ? 0.42f : 0.56f, jh = 0.4f, jr = fem ? 0.3f : 0.18f;
        int py = cg2(b, OP_(SUB), hy, C(jy));
        int tp = cg2(b, OP_(MUL), py, C(-2.0f));
        cg_op(b, OP_(SAT), tp, tp, 0, 0);
        cg_op(b, OP_(MAD), tp, tp, C(-0.14f), C(jw)); /* the jaw narrows to the chin */
        int px = cg1(b, OP_(ABS), hx);
        cgi2(b, OP_(SUB), px, tp);
        cg_op(b, OP_(ABS), py, py, 0, 0);
        cgi2(b, OP_(SUB), py, C(jh));
        int mx = cg2(b, OP_(MAX), px, py);
        cg_op(b, OP_(MIN), mx, mx, C(0.0f), 0);
        cg_op(b, OP_(MAX), px, px, C(0.0f), 0);
        cg_op(b, OP_(MAX), py, py, C(0.0f), 0);
        int jd = cg2(b, OP_(LEN2), px, py);
        cgi2(b, OP_(ADD), jd, mx);
        cgi2(b, OP_(SUB), jd, C(jr));
        FREE(px, py, tp, mx);
        lsmin(D, hd, jd, 0.18f);
        cg_f(b, jd);
        SCOPE_BEGIN
        int d = cg2(b, OP_(MUL), hd, Rk);
        dlay(D, d, R->main, qx, qy, S->R * 2.4f, 1.0f);
        SCOPE_END
    }
    int pxh = cg2(b, OP_(DIV), D->aa, Rk);  /* a pixel in head units */
    int hin = dins(D, hd, pxh);              /* inside the helmet */
    cg_f(b, hd);
    /* the face, where it is toward us: the face plate with its grille, the visor, the eyes */
    {
        SCOPE_BEGIN
        int u = cg2(b, OP_(SUB), hx, fc);
        int au = cg1(b, OP_(ABS), u);
        /* the face plate: below the visor, narrowing to the chin (an android girl's face is
         * the helmet's own smooth surface, with a small mouth seam) */
        if (!fem) {
            SCOPE_BEGIN
            int w = cg3(b, OP_(MAD), hy, C(fem ? 0.3f : 0.22f), C(fem ? 0.42f : 0.56f));
            int d = cg2(b, OP_(SUB), au, w);
            int t = cg2(b, OP_(ADD), hy, C(0.2f));
            cgi2(b, OP_(MAX), d, t);
            int bt = cg2(b, OP_(SUB), C(fem ? -0.7f : -0.86f), hy);
            cgi2(b, OP_(MAX), d, bt);
            cgi2(b, OP_(MUL), d, Rk);
            D->mask = cg2(b, OP_(MUL), fv, hin);
            dlay(D, d, R->sec, qx, qy, S->R * 2.0f, 1.0f);
            /* the grille: three slots (an android girl's face plate is smooth) */
            if (!fem) {
                int g = cg3(b, OP_(MAD), hy, C(6.0f), C(0.1f));
                cg_op(b, OP_(FRACT), g, g, 0, 0);
                cgi2(b, OP_(SUB), g, C(0.5f));
                cg_op(b, OP_(ABS), g, g, 0, 0);
                int gm = cg3(b, OP_(SSTEP), C(0.16f), C(0.1f), g);
                cgi2(b, OP_(MUL), gm, dins(D, cg2(b, OP_(SUB), au, C(0.26f)), pxh));
                cgi2(b, OP_(MUL), gm, cg3(b, OP_(SSTEP), C(-0.34f), C(-0.4f), hy));
                cgi2(b, OP_(MUL), gm, cg3(b, OP_(SSTEP), C(-0.8f), C(-0.74f), hy));
                cgi2(b, OP_(MUL), gm, dcov(D, d));
                dpaint(D, gm, R->dark[0] * 0.6f, R->dark[1] * 0.6f, R->dark[2] * 0.6f);
            }
            cg_f(b, D->mask);
            D->mask = -1;
            SCOPE_END
        }
        /* the visor: a dark glass band that sweeps up toward the sides */
        int vd;
        {
            int top = cg3(b, OP_(MAD), au, C(0.16f), C(0.2f));
            cg_op(b, OP_(SUB), top, hy, top, 0);
            int bot = cg3(b, OP_(MAD), au, C(0.14f), C(-0.2f));
            cg_op(b, OP_(SUB), bot, bot, hy, 0);
            vd = cg2(b, OP_(MAX), top, bot);
            int sd = cg2(b, OP_(SUB), au, C(0.66f));
            cgi2(b, OP_(MAX), vd, sd);
            FREE(top, bot, sd);
        }
        {
            SCOPE_BEGIN
            static const float glass[3] = {0.05f, 0.06f, 0.09f};
            int d = cg2(b, OP_(MUL), vd, Rk);
            D->mask = cg2(b, OP_(MUL), fv, hin);
            dlay(D, d, glass, -1, -1, S->R, 0.0f);
            /* a sheen across the glass */
            int sh = cg2(b, OP_(SUB), hy, cg3(b, OP_(MAD), au, C(0.16f), C(0.13f)));
            cg_op(b, OP_(ABS), sh, sh, 0, 0);
            int sm = cg3(b, OP_(SSTEP), C(0.035f), C(0.015f), sh);
            cgi2(b, OP_(MUL), sm, dcov(D, d));
            cgi2(b, OP_(MUL), sm, C(0.35f));
            dpaint(D, sm, 0.55f, 0.6f, 0.7f);
            cg_f(b, D->mask);
            D->mask = -1;
            SCOPE_END
        }
        /* seams: a ridge up the forehead, the brow over the visor, the cheek guards */
        {
            SCOPE_BEGIN
            int lwh = cg2(b, OP_(DIV), D->lw, Rk);
            cgi2(b, OP_(MUL), lwh, C(0.45f));
            int m = cg1(b, OP_(MOV), C(0.0f));
            for (int k = 0; k < (fem ? 2 : 5); k++) {
                static const float sm[5][4] = {{-0.66f, 0.33f, -0.46f, -0.82f}, {0.66f, 0.33f, 0.46f, -0.82f},
                                               {-0.68f, 0.34f, 0.0f, 0.24f}, {0.68f, 0.34f, 0.0f, 0.24f},
                                               {0.0f, 0.38f, 0.0f, 0.92f}};
                static const float sf[2][4] = {{-0.6f, -0.2f, -0.4f, -0.72f}, {-0.1f, -0.58f, 0.1f, -0.58f}};
                const float *q = fem ? sf[k] : sm[k];
                int d = llock(D, u, hy, q[0], q[1], q[2], q[3], 0.0f, 0.0f);
                cgi2(b, OP_(SUB), d, lwh);
                int mm = dins(D, d, pxh);
                cgi2(b, OP_(MAX), m, mm);
                FREE(d, mm);
            }
            cgi2(b, OP_(MUL), m, hin);
            cgi2(b, OP_(MUL), m, fv);
            cgi2(b, OP_(MUL), m, C(0.85f));
            dpaint(D, m, 0.10f, 0.08f, 0.12f);
            SCOPE_END
        }
        /* the eyes: two angled slits in the visor; fierce eyes slope down to the middle */
        for (int e = 0; e < 2; e++) {
            SCOPE_BEGIN
            float sg = e ? 1.0f : -1.0f;
            int ex = cg3(b, OP_(MAD), turn, C(0.3f + 0.05f * sg), C(sg * 0.3f));
            cg_op(b, OP_(SUB), ex, hx, ex, 0);
            float br = fem ? 0.0f : L->brow, ew = fem ? 0.15f : 0.17f, eh = fem ? 0.085f : 0.055f;
            /* + toward the outer end: fierce eyes slope down toward the middle */
            int ey = cg2(b, OP_(MUL), ex, C(-0.18f * br * sg));
            cgi2(b, OP_(ADD), ey, C(0.02f));
            cg_op(b, OP_(SUB), ey, hy, ey, 0);
            int wsc = cg3(b, OP_(MAD), turn, C(-0.4f * sg), C(1.0f));
            cg_op(b, OP_(CLAMP), wsc, wsc, C(0.45f), C(1.15f));
            cgi2(b, OP_(MUL), wsc, C(ew));
            cgi2(b, OP_(DIV), ex, wsc);
            cg_f(b, wsc);
            cgi2(b, OP_(MUL), ey, C(1.0f / eh));
            int d = cg2(b, OP_(LEN2), ex, ey);
            FREE(ex, ey);
            cgi2(b, OP_(SUB), d, C(1.0f));
            cgi2(b, OP_(MUL), d, C(eh));
            cgi2(b, OP_(MUL), d, Rk);
            /* speaking brightens them */
            D->mask = cg3(b, OP_(MAD), cg_u(D->ub + 3), C(0.5f), C(0.7f));
            cg_op(b, OP_(SAT), D->mask, D->mask, 0, 0);
            cgi2(b, OP_(MUL), D->mask, fv);
            {
                int vm = dins(D, vd, pxh);
                cgi2(b, OP_(MUL), D->mask, vm);
                cg_f(b, vm);
            }
            dglow(D, d, eh * S->R, R->glow, 1.0f);
            cg_f(b, D->mask);
            D->mask = -1;
            SCOPE_END
        }
        SCOPE_END
    }
    FREE(fc, hin, pxh, fv);
    if (fem) {
        /* an android girl's fringe: a plate over the crown whose lower edge is cut in pointed
         * locks, in the colour of the plates that fall behind */
        SCOPE_BEGIN
        int u = cg2(b, OP_(MUL), turn, C(0.3f));
        cg_op(b, OP_(SUB), u, hx, u, 0);
        int w = cg3(b, OP_(MAD), u, C(1.9f), C(0.5f));
        cg_op(b, OP_(FRACT), w, w, 0, 0);
        cgi2(b, OP_(SUB), w, C(0.5f));
        cg_op(b, OP_(ABS), w, w, 0, 0);
        cgi2(b, OP_(MUL), w, C(2.0f));           /* 0 in a lock's middle, 1 at the notch */
        /* convex sides and a sharp tip, as a drawn fringe's locks */
        cg_op(b, OP_(SUB), w, C(1.0f), w, 0);
        cg_op(b, OP_(MAX), w, w, C(0.0f), 0);
        cg_op(b, OP_(POW), w, w, C(0.7f), 0);
        int au = cg1(b, OP_(ABS), u);
        int edge = cg3(b, OP_(MAD), w, C(-0.3f), C(0.38f));
        cg_op(b, OP_(MAD), edge, au, C(-0.25f), edge); /* longer locks at the sides */
        cg_op(b, OP_(SUB), edge, edge, hy, 0);    /* < 0 above the edge */
        int cr = cg2(b, OP_(SUB), hy, C(0.17f));
        cg_op(b, OP_(LEN2), cr, hx, cr, 0);
        cgi2(b, OP_(SUB), cr, C(0.88f));
        cgi2(b, OP_(MAX), edge, cr);
        cgi2(b, OP_(MUL), edge, Rk);
        dlay(D, edge, R->trim, qx, qy, S->R * 1.6f, 1.0f);
        SCOPE_END
    } else {
        /* the crest: a V of two blades rising from the brow, with a gem at their root */
        SCOPE_BEGIN
        int cx = cg2(b, OP_(MUL), turn, C(0.24f));
        cg_op(b, OP_(SUB), cx, hx, cx, 0);
        int d = llock(D, cx, hy, 0.0f, 0.6f, -0.85f, 1.42f, 0.11f, 0.015f);
        int d2 = llock(D, cx, hy, 0.0f, 0.6f, 0.85f, 1.42f, 0.11f, 0.015f);
        cgi2(b, OP_(MIN), d, d2);
        cg_f(b, d2);
        cgi2(b, OP_(MUL), d, Rk);
        static const float gold[3] = {0.95f, 0.78f, 0.22f};
        float cc[3];
        for (int i = 0; i < 3; i++) cc[i] = gold[i] * S->lightk[i];
        dlay(D, d, cc, qx, qy, S->R * 2.0f, 1.0f);
        int g = cg2(b, OP_(SUB), hy, C(0.58f));
        cg_op(b, OP_(LEN2), g, cx, g, 0);
        cgi2(b, OP_(SUB), g, C(0.11f));
        cgi2(b, OP_(MUL), g, Rk);
        dlay(D, g, R->trim, qx, qy, S->R, 1.0f);
        SCOPE_END
    }
    b1u_pb_place(b, skiph);
    SCOPE_END
}

/* a whole robot, back to front */
static void fig_robot(fdr *D, const fsty *S) {
    b1u_pb *b = D->P->b;
    rsty R;
    rob_style(&R, S);
    D->metal = 1.0f;
    rob_legs(D, S, &R);
    rob_neck(D, S, &R);
    int tcov = rob_torso(D, S, &R);
    rob_arms(D, S, &R, tcov);
    cg_f(b, tcov);
    rob_head(D, S, &R);
    D->metal = 0.0f;
}

static int blade_held(int w);

/* A cut's slash, as anime draws one: a white crescent along the path the blade's tip swept,
 * broad behind the blade and running out to a point, edged in pale blue, over everything.
 * Only while the blade moves fast (the trail's strength); tiles it does not reach skip it. */
static void gen_slash(pctx *P, int f) {
    b1u_pb *b = P->b;
    const int tb = B1U_R3_TRAIL + f * B1U_R3_TRAILSZ;
    SCOPE_BEGIN
    P->sx = cg1(b, OP_(ATTR), B1U_ATTR_SX);
    P->sy = cg1(b, OP_(ATTR), B1U_ATTR_SY);
    int st = cg_u(tb + 12), wd = cg_u(tb + 13);
    int on = cg2(b, OP_(GT), st, C(0.02f));
    int skip = b1u_pb_label(b);
    b1u_pb_jmp(b, OP_(JNONE), on, skip);
    int d = cg1(b, OP_(MOV), C(1e9f)), fade = cg1(b, OP_(MOV), C(0.0f));
    const int n = B1U_R3_TRAILPTS;
    for (int k = 0; k + 1 < n; k++) {
        SCOPE_BEGIN
        int ax = cg_u(tb + k * 2), ay = cg_u(tb + k * 2 + 1), bx_ = cg_u(tb + k * 2 + 2), by_ = cg_u(tb + k * 2 + 3);
        int pax = cg2(b, OP_(SUB), P->sx, ax), pay = cg2(b, OP_(SUB), P->sy, ay);
        int ex = cg2(b, OP_(SUB), bx_, ax), ey = cg2(b, OP_(SUB), by_, ay);
        int h = cg2(b, OP_(MUL), pax, ex);
        cg_op(b, OP_(MAD), h, pay, ey, h);
        int l2 = cg2(b, OP_(MUL), ex, ex);
        cg_op(b, OP_(MAD), l2, ey, ey, l2);
        cg_op(b, OP_(MAX), l2, l2, C(1e-9f), 0);
        cgi2(b, OP_(DIV), h, l2);
        cg_op(b, OP_(SAT), h, h, 0, 0);
        cg_op(b, OP_(MAD), pax, ex, cg1(b, OP_(NEG), h), pax);
        cg_op(b, OP_(MAD), pay, ey, cg1(b, OP_(NEG), h), pay);
        int dk = cg2(b, OP_(LEN2), pax, pay);
        /* along the path, 0 at the blade .. 1 at the oldest point: the crescent thins to a point */
        int u = cg3(b, OP_(MAD), h, C(1.0f / (n - 1)), C((float)k / (n - 1)));
        int r = cg2(b, OP_(SUB), C(1.0f), u);
        cg_op(b, OP_(POW), r, r, C(0.6f), 0);
        cgi2(b, OP_(MUL), r, wd);
        cgi2(b, OP_(SUB), dk, r);
        int closer = cg2(b, OP_(LT), dk, d);
        cg_op(b, OP_(SEL), fade, closer, u, fade);
        cgi2(b, OP_(MIN), d, dk);
        SCOPE_END
    }
    int aa = cg2(b, OP_(DIV), C(2.2f), cg_u(B1U_U_HEIGHT));
    /* the body: white, fading toward the tail */
    int in = cg2(b, OP_(DIV), d, aa);
    cg_op(b, OP_(MAD), in, in, C(-0.5f), C(0.5f));
    cg_op(b, OP_(SAT), in, in, 0, 0);
    int a = cg3(b, OP_(MAD), fade, C(-0.5f), C(1.0f));
    cgi2(b, OP_(MUL), a, st);
    /* a soft pale-blue glow around it */
    int g = cg2(b, OP_(DIV), d, cg2(b, OP_(MUL), wd, C(1.6f)));
    cg_op(b, OP_(SSTEP), g, C(1.0f), C(0.0f), g);
    cgi2(b, OP_(MUL), g, g);
    cgi2(b, OP_(MUL), g, C(0.45f));
    cgi2(b, OP_(MUL), g, a);
    V3 gc = {cg1(b, OP_(MOV), C(0.62f)), cg1(b, OP_(MOV), C(0.84f)), cg1(b, OP_(MOV), C(1.0f))};
    acc_over(b, g, gc);
    cgi2(b, OP_(MUL), in, a);
    cgi2(b, OP_(MUL), in, C(0.92f));
    V3 wc = {cg1(b, OP_(MOV), C(0.97f)), cg1(b, OP_(MOV), C(0.99f)), cg1(b, OP_(MOV), C(1.0f))};
    acc_over(b, in, wc);
    b1u_pb_place(b, skip);
    SCOPE_END
}

static void gen_figures_drawn(pctx *P) {
    b1u_pb *b = P->b;
    const b1u_scene *sc = P->s;
    /* subject mask (plane 16): every atom clears it, figures raise it where they are seen */
    cg_op(b, OP_(STP), B1U_PL_SUBJECT, C(0.0f), 0, 0);
    for (int f = 0; f < sc->nfigures && f < 2; f++) {
        const b1u_figure_look *L = &sc->figs[f];
        SCOPE_BEGIN
        const int base = B1U_R3_FIG2D + f * B1U_FIG2D_SZ + B1U_FIG2D_NPT * 2;
        /* screen bounding box: tiles outside it skip the whole figure */
        int inb = cg2(b, OP_(GT), P->sx, cg_u(base + 4));
        cgi2(b, OP_(MUL), inb, cg2(b, OP_(LT), P->sx, cg_u(base + 5)));
        cgi2(b, OP_(MUL), inb, cg2(b, OP_(GT), P->sy, cg_u(base + 6)));
        cgi2(b, OP_(MUL), inb, cg2(b, OP_(LT), P->sy, cg_u(base + 7)));
        int skipf = b1u_pb_label(b);
        b1u_pb_jmp(b, OP_(JNONE), inb, skipf);
        fdr D;
        memset(&D, 0, sizeof D);
        D.P = P;
        D.f = f;
        D.x = P->sx;
        D.y = P->sy;
        D.k = cg_u(base + 0);
        D.ub = base;
        D.mask = -1;
        D.aa = cg2(b, OP_(DIV), C(2.2f), cg_u(B1U_U_HEIGHT));
        /* ink: heavier on nearer figures, but held within a pixel's range as a cel's line is */
        D.lw = cg2(b, OP_(MUL), D.k, C(0.0065f));
        cg_op(b, OP_(CLAMP), D.lw, D.lw, cg2(b, OP_(MUL), D.aa, C(0.6f)), cg2(b, OP_(MUL), D.aa, C(1.15f)));
        float lx = P->L[0], ly = P->L[1], ll = sqrtf(lx * lx + ly * ly);
        D.L2[0] = ll > 1e-3f ? lx / ll : 0.6f;
        D.L2[1] = ll > 1e-3f ? ly / ll : 0.8f;
        D.out = (V3){cg1(b, OP_(LDP), 4), cg1(b, OP_(LDP), 5), cg1(b, OP_(LDP), 6)};
        D.cov = cg1(b, OP_(MOV), C(0.0f));
        fsty Sty;
        fig_style(&Sty, P, L, sc);
        const float *hair = Sty.hair;
        const float Hd = Sty.Hd, hs = Sty.hs;
        if (Sty.outfit == B1U_OUTFIT_ROBOT) {
            fig_robot(&D, &Sty);
        } else {
            fig_back(&D, &Sty);
            fig_legs(&D, &Sty);
            fig_skirt(&D, &Sty);
            fig_neck(&D, &Sty);
            int tcov = fig_torso(&D, &Sty);
            fig_outfit(&D, &Sty, tcov);
            fig_fall_over(&D, &Sty);
            fig_arms(&D, &Sty, tcov);
            cg_f(b, tcov);
            fig_head(&D, &Sty);
        }
        /* ---- ears and horns on top ---- */
        if (L->ears == B1U_EARS_CAT) {
            dstroke(&D, DP(B1U_FP_EARBL), DP(B1U_FP_EARTL), 0.034f * Hd, 0.002f, hair, 0.7f);
            dstroke(&D, DP(B1U_FP_EARBR), DP(B1U_FP_EARTR), 0.034f * Hd, 0.002f, hair, 0.7f);
        } else if (L->ears == B1U_EARS_BEAR) {
            for (int e = 0; e < 2; e++) {
                SCOPE_BEGIN
                int qx, qy;
                int d = ddisc(&D, DP(e ? B1U_FP_EARBR : B1U_FP_EARBL), 0.038f * Hd * hs, 0, 0, &qx, &qy);
                dlay(&D, d, hair, qx, qy, 0.038f * Hd * hs, 0.7f);
                SCOPE_END
            }
        }
        if (L->horns) {
            static const float bone[3] = {0.88f, 0.82f, 0.70f};
            dstroke(&D, DP(B1U_FP_HORNBL), DP(B1U_FP_HORNTL), 0.026f * Hd, 0.003f, bone, 0.8f);
            dstroke(&D, DP(B1U_FP_HORNBR), DP(B1U_FP_HORNTR), 0.026f * Hd, 0.003f, bone, 0.8f);
        }
        /* ---- into the world: depth-tested against what is already there ---- */
        int zc = cg_u(base + 1), zs = cg1(b, OP_(LDP), 7);
        int vis = cg2(b, OP_(LT), zc, zs);
        cgi2(b, OP_(MUL), vis, D.cov);
        {
            /* a soft contact shadow on the ground under the figure (the ground point below the
             * pelvis, so it stays down when the feet leave the floor), where the scene there is
             * not much nearer than the figure */
            SCOPE_BEGIN
            int gx = cg2(b, OP_(SUB), D.x, d2x(f, DJ(0)));
            int gy = cg3(b, OP_(MAD), D.k, cg_u(B1U_R3_FIG + f * B1U_FIG_JOINTS * 3 + 1), cg2(b, OP_(SUB), D.y, d2y(f, DJ(0))));
            cgi2(b, OP_(DIV), gx, cg2(b, OP_(MUL), D.k, C(0.3f * Sty.hs)));
            cgi2(b, OP_(DIV), gy, cg2(b, OP_(MUL), D.k, C(0.085f * Sty.hs)));
            cg_op(b, OP_(LEN2), gx, gx, gy, 0);
            cg_op(b, OP_(SSTEP), gx, C(1.0f), C(0.2f), gx);
            cg_op(b, OP_(SUB), gy, zc, C(0.8f), 0);
            cg_op(b, OP_(GT), gy, zs, gy, 0);
            cgi2(b, OP_(MUL), gx, gy);
            cg_op(b, OP_(SUB), gy, C(1.0f), vis, 0);
            cgi2(b, OP_(MUL), gx, gy);
            cgi2(b, OP_(MUL), gx, C(0.42f));
            V3 sc3 = {cg1(b, OP_(LDP), 4), cg1(b, OP_(LDP), 5), cg1(b, OP_(LDP), 6)};
            cgi2(b, OP_(MUL), sc3.x, C(0.5f));
            cgi2(b, OP_(MUL), sc3.y, C(0.5f));
            cgi2(b, OP_(MUL), sc3.z, C(0.62f));
            acc_over(b, gx, sc3);
            SCOPE_END
        }
        acc_over(b, vis, D.out);
        int sm = cg1(b, OP_(LDP), B1U_PL_SUBJECT);
        cgi2(b, OP_(MAX), sm, vis);
        cg_op(b, OP_(STP), B1U_PL_SUBJECT, sm, 0, 0);
        int vz = cg2(b, OP_(GT), vis, C(0.5f));
        cg_op(b, OP_(SEL), zs, vz, zc, zs);
        cg_op(b, OP_(STP), 7, zs, 0, 0);
        b1u_pb_place(b, skipf);
        SCOPE_END
    }
}

/* sky along direction rd: gradient, painted clouds and, with the mountains feature, two
 * ranges of ridged peaks (lit and shadowed faces, snowcaps, aerial haze, brush striation) */
static V3 sky_color(pctx *P, V3 rd) {
    b1u_pb *b = P->b;
    const palette *pl = &P->pal;
    int y = cg2(b, OP_(MUL), rd.y, C(0.9f));
    cg_op(b, OP_(SAT), y, y, 0, 0);
    cg_op(b, OP_(SQRT), y, y, 0, 0);
    V3 sky = v3mix(b, K3(b, pl->sky_hor), K3(b, pl->sky_top), y);
    cg_f(b, y);
    {
        SCOPE_BEGIN
        int dn = cg2(b, OP_(ADD), rd.y, C(0.35f));
        cg_op(b, OP_(MAX), dn, dn, C(0.05f), 0); /* below the cloud deck's vanishing line: no division by ~0 */
        int cu = cg2(b, OP_(DIV), rd.x, dn);
        int cv = cg2(b, OP_(DIV), C(1.0f), dn);
        cg_op(b, OP_(MAD), cu, cg_u(PU_WIND), C(0.02f), cu);
        int cl = cg3(b, OP_(FBM2), cu, cv, C(6.0f));
        int cov = cg3(b, OP_(SSTEP), C(0.02f), C(0.25f), cl);
        cgi2(b, OP_(MUL), cov, cg3(b, OP_(SSTEP), C(-0.05f), C(0.05f), rd.y));
        int lit = cg3(b, OP_(SSTEP), C(-0.1f), C(0.45f), cl);
        V3 cc = v3mix(b, K3(b, pl->sky_hor), K3(b, pl->hi_tint), lit);
        cg_op(b, OP_(MIX), sky.x, sky.x, cc.x, cov);
        cg_op(b, OP_(MIX), sky.y, sky.y, cc.y, cov);
        cg_op(b, OP_(MIX), sky.z, sky.z, cc.z, cov);
        SCOPE_END
    }
    if (P->s->wfeat & B1U_WF_MOUNTAINS) {
        SCOPE_BEGIN
        int hl = cg2(b, OP_(LEN2), rd.x, rd.z);
        int az = cg2(b, OP_(DIV), rd.x, rd.z);
        int el = cg2(b, OP_(DIV), rd.y, hl);
        float sd = (float)(P->seed % 89);
        for (int k = 0; k < 2; k++) {
            SCOPE_BEGIN
            float fq = k ? 2.2f : 1.1f, amp = k ? 0.12f : 0.21f, base = k ? -0.01f : 0.0f;
            /* silhouette: ridged fbm (sharp crests); faces lit from a smooth 2-octave slope so
             * whole flanks catch or lose the light instead of flickering per column */
            int ax = cg3(b, OP_(MAD), az, C(fq), C(sd + 17.0f * k));
            int r0 = cg3(b, OP_(FBM2), ax, C(3.7f * k + 0.5f), C(5.0f));
            cg_op(b, OP_(ABS), r0, r0, 0, 0);
            cg_op(b, OP_(MAD), r0, r0, C(-2.0f), C(1.0f));
            cg_op(b, OP_(MAD), r0, r0, C(amp), C(base));
            int inm = cg2(b, OP_(SUB), r0, el);
            int m = cg3(b, OP_(SSTEP), C(0.0f), C(0.003f), inm);
            int lit;
            {
                /* slant: going down from the crest the lookup drifts sideways, so the
                 * light/shadow boundary runs diagonally like a ridgeline, not a column */
                int axs = cg2(b, OP_(SUB), r0, el);
                cg_op(b, OP_(MAD), axs, axs, C(fq * 3.2f), ax);
                int sa = cg3(b, OP_(FBM2), axs, C(3.7f * k + 0.5f), C(2.0f));
                int ax2 = cg2(b, OP_(ADD), axs, C(0.06f));
                cg_f(b, axs);
                int sb = cg3(b, OP_(FBM2), ax2, C(3.7f * k + 0.5f), C(2.0f));
                cg_op(b, OP_(ABS), sa, sa, 0, 0);
                cg_op(b, OP_(ABS), sb, sb, 0, 0);
                lit = cg2(b, OP_(SUB), sa, sb); /* ridged: crest where |n| is smallest */
                cg_op(b, OP_(SSTEP), lit, C(-0.012f), C(0.012f), lit);
                FREE(sa, ax2, sb);
            }
            /* gullies: thin creases running down the flanks */
            {
                int gx = cg2(b, OP_(SUB), r0, el);
                cg_op(b, OP_(MAD), gx, gx, C(fq * 9.0f), cg2(b, OP_(MUL), ax, C(6.0f)));
                int gn = cg2(b, OP_(NOISE2), gx, C(1.7f + k));
                cg_op(b, OP_(ABS), gn, gn, 0, 0);
                cg_op(b, OP_(SSTEP), gn, C(0.05f), C(0.0f), gn);
                cgi2(b, OP_(MUL), gn, C(0.35f));
                cg_op(b, OP_(MAD), lit, gn, C(-1.0f), lit);
                cg_op(b, OP_(SAT), lit, lit, 0, 0);
                FREE(gx, gn);
            }
            /* toward the base the slopes fade into the valley haze */
            int depth = cg2(b, OP_(SUB), r0, el);
            cg_op(b, OP_(SSTEP), depth, C(0.0f), C(amp * 0.9f), depth);
            V3 mc = v3mix(b, K3(b, pl->stone), K3(b, pl->shadow), cg2(b, OP_(SUB), C(1.0f), lit));
            /* snow above the tree line of the tall peaks */
            int snow = cg2(b, OP_(SUB), el, C(base + amp * 0.62f));
            cg_op(b, OP_(SSTEP), snow, C(0.0f), C(0.004f), snow);
            int lsnow = cg3(b, OP_(MIX), C(0.55f), C(1.0f), lit);
            cg_op(b, OP_(MIX), mc.x, mc.x, cg2(b, OP_(MUL), lsnow, C(pl->hi_tint[0])), snow);
            cg_op(b, OP_(MIX), mc.y, mc.y, cg2(b, OP_(MUL), lsnow, C(pl->hi_tint[1])), snow);
            cg_op(b, OP_(MIX), mc.z, mc.z, cg2(b, OP_(MUL), lsnow, C(pl->hi_tint[2])), snow);
            /* brush striation down the slopes */
            int st = cg2(b, OP_(NOISE2), cg2(b, OP_(MUL), az, C(38.0f)), cg2(b, OP_(MUL), el, C(14.0f)));
            cg_op(b, OP_(MAD), st, st, C(0.07f), C(1.0f));
            cgi2(b, OP_(MUL), mc.x, st);
            cgi2(b, OP_(MUL), mc.y, st);
            cgi2(b, OP_(MUL), mc.z, st);
            /* aerial perspective: the far range dissolves into the horizon, and so do the bases */
            int hz = cg3(b, OP_(MAD), depth, C(0.25f), C(k ? 0.40f : 0.58f));
            cg_op(b, OP_(MIX), mc.x, mc.x, C(pl->sky_hor[0]), hz);
            cg_op(b, OP_(MIX), mc.y, mc.y, C(pl->sky_hor[1]), hz);
            cg_op(b, OP_(MIX), mc.z, mc.z, C(pl->sky_hor[2]), hz);
            cg_op(b, OP_(MIX), sky.x, sky.x, mc.x, m);
            cg_op(b, OP_(MIX), sky.y, sky.y, mc.y, m);
            cg_op(b, OP_(MIX), sky.z, sky.z, mc.z, m);
            SCOPE_END
        }
        SCOPE_END
    }
    return sky;
}

/* a ruin stone as a distance field: its block with the arrises worn round, the faces eroded
 * in broad shallow hollows and pitted finely (weathered stone, not a cut box). A stone on the
 * ground runs on below it, so its foot is buried, not rounded off. */
#define STONE_A1 0.05f  /* broad erosion, metres */
#define STONE_A2 0.012f /* pitting */
static int stone_sdf(pctx *P, const pbox *B, int px, int py, int pz) {
    b1u_pb *b = P->b;
    float y0 = B->y0 <= 0.001f ? -0.3f : B->y0;
    float cx = 0.5f * (B->x0 + B->x1), cy = 0.5f * (y0 + B->y1), cz = 0.5f * (B->z0 + B->z1);
    float hx = 0.5f * (B->x1 - B->x0), hy = 0.5f * (B->y1 - y0), hz = 0.5f * (B->z1 - B->z0);
    float rr = fminf(0.09f, 0.35f * fminf(hx, fminf(hy, hz)));
    int qx = cg2(b, OP_(SUB), px, C(cx)), qy = cg2(b, OP_(SUB), py, C(cy)), qz = cg2(b, OP_(SUB), pz, C(cz));
    cg_op(b, OP_(ABS), qx, qx, 0, 0); cg_op(b, OP_(ABS), qy, qy, 0, 0); cg_op(b, OP_(ABS), qz, qz, 0, 0);
    cgi2(b, OP_(SUB), qx, C(hx - rr)); cgi2(b, OP_(SUB), qy, C(hy - rr)); cgi2(b, OP_(SUB), qz, C(hz - rr));
    int in = cg2(b, OP_(MAX), qy, qz);
    cgi2(b, OP_(MAX), in, qx);
    cgi2(b, OP_(MIN), in, C(0.0f));
    cgi2(b, OP_(MAX), qx, C(0.0f)); cgi2(b, OP_(MAX), qy, C(0.0f)); cgi2(b, OP_(MAX), qz, C(0.0f));
    int d = cg3(b, OP_(LEN3), qx, qy, qz);
    cgi2(b, OP_(ADD), d, in);
    cgi2(b, OP_(SUB), d, C(rr));
    /* erosion only eats in (noise3 lies within about +-0.7), so the stone stays inside its box */
    cg_op(b, OP_(MUL), qx, px, C(1.9f), 0); cg_op(b, OP_(MUL), qy, py, C(1.9f), 0); cg_op(b, OP_(MUL), qz, pz, C(1.9f), 0);
    int n = cg3(b, OP_(NOISE3), qx, qy, qz);
    cg_op(b, OP_(ADD), n, n, C(0.7f), 0);
    cg_op(b, OP_(MAD), d, n, C(STONE_A1), d);
    cgi2(b, OP_(MUL), qx, C(3.3f)); cgi2(b, OP_(MUL), qy, C(3.3f)); cgi2(b, OP_(MUL), qz, C(3.3f));
    cg_op(b, OP_(NOISE3), n, qx, qy, qz);
    cg_op(b, OP_(ADD), n, n, C(0.7f), 0);
    cg_op(b, OP_(MAD), d, n, C(STONE_A2), d);
    FREE(qx, qy, qz, in, n);
    return d;
}

static void gen_forest(pctx *P) {
    b1u_pb *b = P->b;
    const palette *pl = &P->pal;
    /* ray */
    P->sx = cg1(b, OP_(ATTR), B1U_ATTR_SX);
    P->sy = cg1(b, OP_(ATTR), B1U_ATTR_SY);
    P->rd.x = cg1(b, OP_(MOV), P->sx);
    P->rd.y = cg2(b, OP_(SUB), P->sy, cg_u(PU_HZ));
    P->rd.z = cg1(b, OP_(MOV), cg_u(PU_FOCAL));
    P->ro = v3u(B1U_U_CAMX);
    cg_op(b, OP_(STP), 13, C(0.0f), 0, 0);
    /* ---- sky: gradient, painted clouds, mountain ranges ---- */
    {
        SCOPE_BEGIN
        V3 sky = sky_color(P, P->rd);
        acc_over(b, C(1.0f), sky);
        SCOPE_END
    }
    DBG("sky");
    /* ---- opaque analytic geometry: ground, trunks, ruins ---- */
    int tb = cg1(b, OP_(MOV), C(1e9f));
    int id = cg1(b, OP_(MOV), C(-1.0f));
    {
        int neg = cg2(b, OP_(LT), P->rd.y, C(-1e-4f));
        int tg = cg2(b, OP_(DIV), P->ro.y, P->rd.y);
        cg_op(b, OP_(NEG), tg, tg, 0, 0);
        cg_op(b, OP_(SEL), tb, neg, tg, tb);
        cg_op(b, OP_(SEL), id, neg, C(0.0f), id);
        FREE(neg, tg);
    }
    for (int i = 0; i < P->ntr; i++) {
        const ptrunk *T = &P->tr[i];
        SCOPE_BEGIN
        int ox = cg2(b, OP_(SUB), P->ro.x, C(T->x)), oz = cg2(b, OP_(SUB), P->ro.z, C(T->z));
        int a = cg2(b, OP_(MUL), P->rd.x, P->rd.x);
        cg_op(b, OP_(MAD), a, P->rd.z, P->rd.z, a);
        int hb = cg2(b, OP_(MUL), P->rd.x, ox);
        cg_op(b, OP_(MAD), hb, P->rd.z, oz, hb);
        int c = cg2(b, OP_(MUL), ox, ox);
        cg_op(b, OP_(MAD), c, oz, oz, c);
        cg_op(b, OP_(SUB), c, c, C(T->r * T->r), 0);
        int disc = cg2(b, OP_(MUL), hb, hb);
        int ac = cg2(b, OP_(MUL), a, c);
        cgi2(b, OP_(SUB), disc, ac);
        int ok = cg2(b, OP_(GT), disc, C(0.0f));
        cg_op(b, OP_(SQRT), disc, disc, 0, 0);
        int th = cg2(b, OP_(ADD), hb, disc);
        cg_op(b, OP_(NEG), th, th, 0, 0);
        cgi2(b, OP_(DIV), th, a);
        int yh = cg3(b, OP_(MAD), P->rd.y, th, P->ro.y);
        int above = cg2(b, OP_(GE), yh, C(0.0f));
        int front = cg2(b, OP_(GT), th, C(0.0f));
        int closer = cg2(b, OP_(LT), th, tb);
        cgi2(b, OP_(AND), above, cg2(b, OP_(LE), yh, C(T->h)));
        cgi2(b, OP_(AND), ok, above);
        cgi2(b, OP_(AND), ok, front);
        cgi2(b, OP_(AND), ok, closer);
        cg_op(b, OP_(SEL), tb, ok, th, tb);
        cg_op(b, OP_(SEL), id, ok, C((float)(1 + i)), id);
        FREE(ox, oz, a, hb, c, disc, ac, ok, th, yh, above, front, closer);
        SCOPE_END
    }
    /* limbs: ray against a cylinder about an oblique axis, kept within the limb's length */
    for (int i = 0; i < P->nlb; i++) {
        const plimb *Lm = &P->lb[i];
        SCOPE_BEGIN
        const float *A = Lm->a;
        int ox = cg2(b, OP_(SUB), P->ro.x, C(Lm->c[0])), oy = cg2(b, OP_(SUB), P->ro.y, C(Lm->c[1])), oz = cg2(b, OP_(SUB), P->ro.z, C(Lm->c[2]));
        int da = cg2(b, OP_(MUL), P->rd.x, C(A[0]));
        cg_op(b, OP_(MAD), da, P->rd.y, C(A[1]), da);
        cg_op(b, OP_(MAD), da, P->rd.z, C(A[2]), da);
        int oa = cg2(b, OP_(MUL), ox, C(A[0]));
        cg_op(b, OP_(MAD), oa, oy, C(A[1]), oa);
        cg_op(b, OP_(MAD), oa, oz, C(A[2]), oa);
        /* components across the axis */
        int dx = cg2(b, OP_(MUL), da, C(-A[0])), dy = cg2(b, OP_(MUL), da, C(-A[1])), dz = cg2(b, OP_(MUL), da, C(-A[2]));
        cgi2(b, OP_(ADD), dx, P->rd.x); cgi2(b, OP_(ADD), dy, P->rd.y); cgi2(b, OP_(ADD), dz, P->rd.z);
        int px = cg2(b, OP_(MUL), oa, C(-A[0])), py = cg2(b, OP_(MUL), oa, C(-A[1])), pz = cg2(b, OP_(MUL), oa, C(-A[2]));
        cgi2(b, OP_(ADD), px, ox); cgi2(b, OP_(ADD), py, oy); cgi2(b, OP_(ADD), pz, oz);
        int qa = cg2(b, OP_(MUL), dx, dx);
        cg_op(b, OP_(MAD), qa, dy, dy, qa);
        cg_op(b, OP_(MAD), qa, dz, dz, qa);
        int qb = cg2(b, OP_(MUL), dx, px);
        cg_op(b, OP_(MAD), qb, dy, py, qb);
        cg_op(b, OP_(MAD), qb, dz, pz, qb);
        int qc = cg2(b, OP_(MUL), px, px);
        cg_op(b, OP_(MAD), qc, py, py, qc);
        cg_op(b, OP_(MAD), qc, pz, pz, qc);
        cgi2(b, OP_(SUB), qc, C(Lm->r * Lm->r));
        int disc = cg2(b, OP_(MUL), qb, qb);
        cg_op(b, OP_(MUL), qc, qc, qa, 0);
        cgi2(b, OP_(SUB), disc, qc);
        int ok = cg2(b, OP_(GT), disc, C(0.0f));
        cg_op(b, OP_(MAX), disc, disc, C(0.0f), 0);
        cg_op(b, OP_(SQRT), disc, disc, 0, 0);
        int th = cg2(b, OP_(ADD), qb, disc);
        cg_op(b, OP_(NEG), th, th, 0, 0);
        cg_op(b, OP_(MAX), qa, qa, C(1e-6f), 0);
        cgi2(b, OP_(DIV), th, qa);
        int sa = cg3(b, OP_(MAD), da, th, oa); /* position along the limb */
        cgi2(b, OP_(AND), ok, cg2(b, OP_(GE), sa, C(0.0f)));
        cgi2(b, OP_(AND), ok, cg2(b, OP_(LE), sa, C(Lm->len)));
        cgi2(b, OP_(AND), ok, cg2(b, OP_(GT), th, C(0.0f)));
        cgi2(b, OP_(AND), ok, cg2(b, OP_(LT), th, tb));
        cg_op(b, OP_(SEL), tb, ok, th, tb);
        cg_op(b, OP_(SEL), id, ok, C((float)(200 + i)), id);
        SCOPE_END
    }
    for (int i = 0; i < P->nbx; i++) {
        const pbox *B = &P->bx[i];
        SCOPE_BEGIN
        int tn = cg1(b, OP_(MOV), C(-1e9f)), tf = cg1(b, OP_(MOV), C(1e9f));
        float lo[3] = {B->x0, B->y0, B->z0}, hi[3] = {B->x1, B->y1, B->z1};
        int o[3] = {P->ro.x, P->ro.y, P->ro.z}, d[3] = {P->rd.x, P->rd.y, P->rd.z};
        for (int ax = 0; ax < 3; ax++) {
            int inv = cg1(b, OP_(RCP), d[ax]);
            int t1 = cg2(b, OP_(SUB), C(lo[ax]), o[ax]);
            cgi2(b, OP_(MUL), t1, inv);
            int t2 = cg2(b, OP_(SUB), C(hi[ax]), o[ax]);
            cgi2(b, OP_(MUL), t2, inv);
            int mn = cg2(b, OP_(MIN), t1, t2), mxv = cg2(b, OP_(MAX), t1, t2);
            cgi2(b, OP_(MAX), tn, mn);
            cgi2(b, OP_(MIN), tf, mxv);
            FREE(inv, t1, t2, mn, mxv);
        }
        int ok = cg2(b, OP_(LT), tn, tf);
        int front = cg2(b, OP_(GT), tn, C(0.0f));
        int closer = cg2(b, OP_(LT), tn, tb);
        cgi2(b, OP_(AND), ok, front);
        cgi2(b, OP_(AND), ok, closer);
        /* inside the block's box, march to the weathered stone; a ray that only grazes a
         * worn edge passes on to whatever lies behind */
        int sk = b1u_pb_label(b);
        b1u_pb_jmp(b, OP_(JNONE), ok, sk);
        {
            int il = cg3(b, OP_(LEN3), P->rd.x, P->rd.y, P->rd.z);
            cg_op(b, OP_(RCP), il, il, 0, 0);
            int t = cg1(b, OP_(MOV), tn);
            int dd = cg1(b, OP_(MOV), C(1.0f));
            for (int k = 0; k < 14; k++) {
                SCOPE_BEGIN
                V3 q = v3mad(b, P->rd, t, P->ro);
                int dk = stone_sdf(P, B, q.x, q.y, q.z);
                cg_op(b, OP_(MOV), dd, dk, 0, 0);
                cgi2(b, OP_(MUL), dk, il);
                cg_op(b, OP_(MAD), t, dk, C(0.9f), t);
                SCOPE_END
            }
            int got = cg2(b, OP_(LT), dd, C(0.012f));
            cgi2(b, OP_(AND), ok, got);
            cgi2(b, OP_(AND), ok, cg2(b, OP_(LT), t, tf));
            cgi2(b, OP_(AND), ok, cg2(b, OP_(LT), t, tb));
            cg_op(b, OP_(SEL), tb, ok, t, tb);
            cg_op(b, OP_(SEL), id, ok, C((float)(100 + i)), id);
            FREE(il, t, dd, got);
        }
        b1u_pb_place(b, sk);
        FREE(tn, tf, ok, front, closer);
        SCOPE_END
    }
    DBG("hits");
    int hit = cg2(b, OP_(LT), tb, C(1e8f));
    /* depth plane (world z distance) for haze and post */
    int dist = cg1(b, OP_(MOV), C(400.0f));
    {
        int zz = cg2(b, OP_(MUL), P->rd.z, tb);
        cg_op(b, OP_(SEL), dist, hit, zz, dist);
        cg_f(b, zz);
    }
    cg_op(b, OP_(STP), 7, dist, 0, 0);
    int skipg = b1u_pb_label(b);
    b1u_pb_jmp(b, OP_(JNONE), hit, skipg);
    {
        V3 p = v3mad(b, P->rd, tb, P->ro);
        V3 G = v3c(b, 0, 0, 0);
        G = v3mov(b, G);
    DBG("pre-ground");
        /* ground */
        {
            SCOPE_BEGIN
            int isg = cg2(b, OP_(EQ), id, C(0.0f));
            int sk = b1u_pb_label(b);
            b1u_pb_jmp(b, OP_(JNONE), isg, sk);
            V3 alb = ground_tex(P, p, dist);
            int light = dapple(P, p);
            int ao = cg1(b, OP_(MOV), C(1.0f));
            trunk_shadows(P, p, light, ao);
            /* contact darkening at the base of ruins */
            for (int i = 0; i < P->nbx; i++) {
                const pbox *B = &P->bx[i];
                if (B->y0 > 0.01f) continue;
                SCOPE_BEGIN
                int qx = cg2(b, OP_(SUB), p.x, C(0.5f * (B->x0 + B->x1))), qz = cg2(b, OP_(SUB), p.z, C(0.5f * (B->z0 + B->z1)));
                cg_op(b, OP_(ABS), qx, qx, 0, 0);
                cg_op(b, OP_(ABS), qz, qz, 0, 0);
                cgi2(b, OP_(SUB), qx, C(0.5f * (B->x1 - B->x0)));
                cgi2(b, OP_(SUB), qz, C(0.5f * (B->z1 - B->z0)));
                int m = cg2(b, OP_(MAX), qx, qz);
                int a = cg3(b, OP_(SSTEP), C(0.0f), C(0.45f), m);
                cg_op(b, OP_(MAD), a, a, C(0.5f), C(0.5f));
                cgi2(b, OP_(MUL), ao, a);
                FREE(qx, qz, m, a);
                SCOPE_END
            }
            V3 n = v3c(b, 0, 1, 0);
            V3 c = shade(P, alb, n, light, ao);
            v3free(b, alb);
            if (P->s->wfeat & B1U_WF_WATER) {
                /* lake beyond a wavering shoreline: the sky (and its mountains) mirrored with
                 * ripples and Fresnel, a wet sand band at the edge */
                SCOPE_BEGIN
                int wm = cg2(b, OP_(NOISE2), cg2(b, OP_(MUL), p.x, C(0.11f)), C(4.2f));
                cg_op(b, OP_(MAD), wm, wm, C(-3.0f), C(-8.5f));
                cgi2(b, OP_(ADD), wm, p.z); /* signed distance past the shoreline */
                {
                    SCOPE_BEGIN
                    int sand = cg3(b, OP_(SSTEP), C(-1.6f), C(-0.2f), wm);
                    int wet = cg3(b, OP_(SSTEP), C(-0.6f), C(0.0f), wm);
                    cg_op(b, OP_(MAD), wet, wet, C(-0.35f), C(1.0f));
                    V3 sc3 = {cg2(b, OP_(MUL), wet, C(0.80f)), cg2(b, OP_(MUL), wet, C(0.72f)), cg2(b, OP_(MUL), wet, C(0.56f))};
                    cg_f(b, wet);
                    V3 sl = shade(P, sc3, n, light, ao);
                    cg_op(b, OP_(MIX), c.x, c.x, sl.x, sand);
                    cg_op(b, OP_(MIX), c.y, c.y, sl.y, sand);
                    cg_op(b, OP_(MIX), c.z, c.z, sl.z, sand);
                    SCOPE_END
                }
                int water = cg3(b, OP_(SSTEP), C(0.0f), C(0.12f), wm);
                int skw = b1u_pb_label(b);
                b1u_pb_jmp(b, OP_(JNONE), water, skw);
                {
                    SCOPE_BEGIN
                    int rx = cg2(b, OP_(MUL), p.x, C(2.2f)), rz = cg3(b, OP_(MAD), cg_u(B1U_U_TIME), C(0.4f), cg2(b, OP_(MUL), p.z, C(0.7f)));
                    int rip = cg2(b, OP_(NOISE2), rx, rz);
                    V3 rr = {cg3(b, OP_(MAD), rip, C(0.05f), P->rd.x), cg1(b, OP_(NEG), P->rd.y), cg1(b, OP_(MOV), P->rd.z)};
                    cg_op(b, OP_(MAD), rr.y, rip, C(0.012f), rr.y);
                    V3 refl = sky_color(P, rr);
                    int fr = cg3(b, OP_(LEN3), P->rd.x, P->rd.y, P->rd.z);
                    cg_op(b, OP_(DIV), fr, cg1(b, OP_(NEG), P->rd.y), fr, 0);
                    cg_op(b, OP_(SUB), fr, C(1.0f), fr, 0);
                    cg_op(b, OP_(POW), fr, fr, C(3.0f), 0);
                    cg_op(b, OP_(MAD), fr, fr, C(0.6f), C(0.35f));
                    V3 deep = v3mov(b, v3c(b, pl->shadow[0] * 0.6f, pl->shadow[1] * 0.75f, pl->shadow[2] * 0.8f));
                    cg_op(b, OP_(MIX), deep.x, deep.x, refl.x, fr);
                    cg_op(b, OP_(MIX), deep.y, deep.y, refl.y, fr);
                    cg_op(b, OP_(MIX), deep.z, deep.z, refl.z, fr);
                    /* glints on ripple crests in the light */
                    int gl = cg3(b, OP_(SSTEP), C(0.42f), C(0.55f), rip);
                    cgi2(b, OP_(MUL), gl, C(0.35f));
                    cg_op(b, OP_(MAD), deep.x, gl, C(pl->hi_tint[0]), deep.x);
                    cg_op(b, OP_(MAD), deep.y, gl, C(pl->hi_tint[1]), deep.y);
                    cg_op(b, OP_(MAD), deep.z, gl, C(pl->hi_tint[2]), deep.z);
                    cg_op(b, OP_(MIX), c.x, c.x, deep.x, water);
                    cg_op(b, OP_(MIX), c.y, c.y, deep.y, water);
                    cg_op(b, OP_(MIX), c.z, c.z, deep.z, water);
                    SCOPE_END
                }
                b1u_pb_place(b, skw);
                SCOPE_END
            }
            V3 sel = v3sel(b, isg, c, G);
            v3into(b, G, sel);
            v3free(b, c);
            FREE(light, ao);
            b1u_pb_place(b, sk);
            cg_f(b, isg);
            SCOPE_END
        }
    DBG("trunks");
        /* trunks */
        for (int i = 0; i < P->ntr; i++) {
            const ptrunk *T = &P->tr[i];
            SCOPE_BEGIN
            int is = cg2(b, OP_(EQ), id, C((float)(1 + i)));
            int sk = b1u_pb_label(b);
            b1u_pb_jmp(b, OP_(JNONE), is, sk);
            V3 n = {cg2(b, OP_(SUB), p.x, C(T->x)), cg1(b, OP_(MOV), C(0.0f)), cg2(b, OP_(SUB), p.z, C(T->z))};
            cgi2(b, OP_(MUL), n.x, C(1.0f / T->r));
            cgi2(b, OP_(MUL), n.z, C(1.0f / T->r));
            V3 c = bark_shade(P, p, n, T, dist);
            V3 sel = v3sel(b, is, c, G);
            v3into(b, G, sel);
            v3free(b, n); v3free(b, c);
            b1u_pb_place(b, sk);
            cg_f(b, is);
            SCOPE_END
        }
    DBG("limbs");
        /* limbs: the same bark about their own axis */
        for (int i = 0; i < P->nlb; i++) {
            const plimb *Lm = &P->lb[i];
            SCOPE_BEGIN
            int is = cg2(b, OP_(EQ), id, C((float)(200 + i)));
            int sk = b1u_pb_label(b);
            b1u_pb_jmp(b, OP_(JNONE), is, sk);
            V3 q = {cg2(b, OP_(SUB), p.x, C(Lm->c[0])), cg2(b, OP_(SUB), p.y, C(Lm->c[1])), cg2(b, OP_(SUB), p.z, C(Lm->c[2]))};
            int sa = cg2(b, OP_(MUL), q.x, C(Lm->a[0]));
            cg_op(b, OP_(MAD), sa, q.y, C(Lm->a[1]), sa);
            cg_op(b, OP_(MAD), sa, q.z, C(Lm->a[2]), sa);
            cg_op(b, OP_(MAD), q.x, sa, C(-Lm->a[0]), q.x);
            cg_op(b, OP_(MAD), q.y, sa, C(-Lm->a[1]), q.y);
            cg_op(b, OP_(MAD), q.z, sa, C(-Lm->a[2]), q.z);
            cgi2(b, OP_(MUL), q.x, C(1.0f / Lm->r)); cgi2(b, OP_(MUL), q.y, C(1.0f / Lm->r)); cgi2(b, OP_(MUL), q.z, C(1.0f / Lm->r));
            ptrunk lt = P->tr[Lm->tr];
            lt.r = Lm->r;
            lt.ivy = 0;
            V3 c = bark_shade(P, p, q, &lt, dist);
            V3 sel = v3sel(b, is, c, G);
            v3into(b, G, sel);
            v3free(b, q); v3free(b, c);
            cg_f(b, sa);
            b1u_pb_place(b, sk);
            cg_f(b, is);
            SCOPE_END
        }
    DBG("ruins");
        /* ruins */
        for (int i = 0; i < P->nbx; i++) {
            const pbox *B = &P->bx[i];
            SCOPE_BEGIN
            int is = cg2(b, OP_(EQ), id, C((float)(100 + i)));
            int sk = b1u_pb_label(b);
            b1u_pb_jmp(b, OP_(JNONE), is, sk);
            float cxm = 0.5f * (B->x0 + B->x1), cym = 0.5f * (B->y0 + B->y1), czm = 0.5f * (B->z0 + B->z1);
            float hx = 0.5f * (B->x1 - B->x0), hy = 0.5f * (B->y1 - B->y0), hz = 0.5f * (B->z1 - B->z0);
            /* face classification: the axis with the largest normalised offset wins */
            V3 n;
            int yf, u, v;
            {
                int ax = cg2(b, OP_(SUB), p.x, C(cxm)), ay = cg2(b, OP_(SUB), p.y, C(cym)), az = cg2(b, OP_(SUB), p.z, C(czm));
                cgi2(b, OP_(MUL), ax, C(1.0f / hx));
                cgi2(b, OP_(MUL), ay, C(1.0f / hy));
                cgi2(b, OP_(MUL), az, C(1.0f / hz));
                int aax = cg1(b, OP_(ABS), ax), aay = cg1(b, OP_(ABS), ay), aaz = cg1(b, OP_(ABS), az);
                int xf = cg2(b, OP_(GT), aax, aay);
                int tmp = cg2(b, OP_(GT), aax, aaz);
                cgi2(b, OP_(AND), xf, tmp);
                yf = cg2(b, OP_(GT), aay, aaz);
                cg_op(b, OP_(GE), tmp, aay, aax, 0);
                cgi2(b, OP_(AND), yf, tmp);
                int zf = cg2(b, OP_(OR), xf, yf);
                cg_op(b, OP_(NOT), zf, zf, 0, 0);
                cg_op(b, OP_(SIGN), ax, ax, 0, 0);
                cg_op(b, OP_(SIGN), ay, ay, 0, 0);
                cg_op(b, OP_(SIGN), az, az, 0, 0);
                n.x = cg2(b, OP_(MUL), xf, ax);
                n.y = cg2(b, OP_(MUL), yf, ay);
                n.z = cg2(b, OP_(MUL), zf, az);
                /* face coordinates: side faces use (along, height), the top uses (x, z) */
                u = cg3(b, OP_(SEL), xf, p.z, p.x);
                v = cg3(b, OP_(SEL), yf, p.z, p.y);
                FREE(ax, ay, az, aax, aay, aaz, xf, tmp, zf);
            }
            /* light the stone by its worn surface: the field's gradient, by four samples */
            {
                static const float E[4][3] = {{1, -1, -1}, {-1, -1, 1}, {-1, 1, -1}, {1, 1, 1}};
                V3 g = v3c(b, 0, 0, 0);
                g = v3mov(b, g);
                for (int k = 0; k < 4; k++) {
                    SCOPE_BEGIN
                    int qx = cg2(b, OP_(ADD), p.x, C(E[k][0] * 0.012f));
                    int qy = cg2(b, OP_(ADD), p.y, C(E[k][1] * 0.012f));
                    int qz = cg2(b, OP_(ADD), p.z, C(E[k][2] * 0.012f));
                    int dk = stone_sdf(P, B, qx, qy, qz);
                    cg_op(b, OP_(MAD), g.x, dk, C(E[k][0]), g.x);
                    cg_op(b, OP_(MAD), g.y, dk, C(E[k][1]), g.y);
                    cg_op(b, OP_(MAD), g.z, dk, C(E[k][2]), g.z);
                    SCOPE_END
                }
                V3 gn = v3norm(b, g);
                v3free(b, g);
                v3free(b, n);
                n = gn;
                /* the top is wherever the worn surface faces up, rounding over the arrises */
                cg_op(b, OP_(SSTEP), yf, C(0.45f), C(0.85f), n.y);
            }
            V3 alb = masonry_tex(P, u, v, yf, cg_c(b, B->y1), p.y, dist, B->moss);
            int light = dapple(P, p);
            int ao = cg3(b, OP_(SSTEP), C(-0.05f), C(0.5f), p.y);
            cg_op(b, OP_(MAD), ao, ao, C(0.45f), C(0.55f));
            V3 c = shade(P, alb, n, light, ao);
            /* the faces turned from the sun are filled by light bounced off the sunlit paving
             * and the sky, so they read as grey stone in shadow, not as black */
            {
                int f = cg1(b, OP_(ABS), n.y);
                cg_op(b, OP_(SUB), f, C(1.0f), f, 0);
                int hgt = cg3(b, OP_(SSTEP), C(1.4f), C(0.0f), p.y);
                cg_op(b, OP_(MAD), hgt, hgt, C(0.5f), C(0.5f));
                cgi2(b, OP_(MUL), f, hgt);
                cgi2(b, OP_(MUL), f, C(0.12f));
                cg_op(b, OP_(MAD), c.x, f, cg2(b, OP_(MUL), alb.x, C(pl->hi_tint[0] * 0.9f + pl->amb[0] * 0.6f)), c.x);
                cg_op(b, OP_(MAD), c.y, f, cg2(b, OP_(MUL), alb.y, C(pl->hi_tint[1] * 0.9f + pl->amb[1] * 0.6f)), c.y);
                cg_op(b, OP_(MAD), c.z, f, cg2(b, OP_(MUL), alb.z, C(pl->hi_tint[2] * 0.9f + pl->amb[2] * 0.6f)), c.z);
                FREE(f, hgt);
            }
            V3 sel = v3sel(b, is, c, G);
            v3into(b, G, sel);
            v3free(b, n); v3free(b, alb); v3free(b, c);
            FREE(yf, u, v, light, ao);
            b1u_pb_place(b, sk);
            cg_f(b, is);
            SCOPE_END
        }
        /* aerial perspective */
        {
            int hz = cg2(b, OP_(MUL), dist, C(-0.035f));
            cg_op(b, OP_(EXP), hz, hz, 0, 0);
            cg_op(b, OP_(SUB), hz, C(1.0f), hz, 0);
            cgi2(b, OP_(MUL), hz, C(0.85f));
            V3 hc = K3(b, pl->haze);
            cg_op(b, OP_(MIX), G.x, G.x, hc.x, hz); cg_op(b, OP_(MIX), G.y, G.y, hc.y, hz); cg_op(b, OP_(MIX), G.z, G.z, hc.z, hz);
            cg_f(b, hz);
        }
        acc_over(b, hit, G);
        v3free(b, G);
        v3free(b, p);
    }
    b1u_pb_place(b, skipg);
    FREE(tb, id, hit, dist);

    DBG("geom-end");
    /* ---- generated characters, drawn into the world ---- */
    gen_figures_drawn(P);
    /* ---- far forest wall ---- */
    /* far wall: a tall forest edge, or a low distant treeline when the world opens up */
    const int open_world = P->s->biome == B1U_BIOME_MEADOW || P->s->biome == B1U_BIOME_SHORE || (P->s->wfeat & B1U_WF_MOUNTAINS);
    /* a forest's far wall rises well into the frame: sunlit crowns in haze fill the end of the
     * way, with sky only through its ragged top */
    leafspec far = {46.0f, 1.3f, 0.5f, 1, open_world ? 1.8f : 17.0f, 0.0f};
    leaf_layer(P, &far);
    DBG("far");
    /* distant thin trunks inside the wall (a tall forest edge only) */
    if (!open_world) {
        int t = cg2(b, OP_(SUB), C(42.0f), P->ro.z);
        cgi2(b, OP_(DIV), t, P->rd.z);
        int X = cg3(b, OP_(MAD), P->rd.x, t, P->ro.x), Y = cg3(b, OP_(MAD), P->rd.y, t, P->ro.y);
        int cx = cg2(b, OP_(MUL), X, C(0.22f));
        int id = cg1(b, OP_(FLOOR), cx);
        int f = cg2(b, OP_(SUB), cx, id);
        int h = cg2(b, OP_(HASH2), id, C(9.0f));
        int ctr = cg3(b, OP_(MAD), h, C(0.6f), C(0.2f));
        int d = cg2(b, OP_(SUB), f, ctr);
        cg_op(b, OP_(ABS), d, d, 0, 0);
        int tr = cg3(b, OP_(SSTEP), C(0.05f), C(0.03f), d);
        int below = cg3(b, OP_(SSTEP), C(far.bias), C(far.bias * 0.6f), Y);
        cgi2(b, OP_(MUL), tr, below);
        int gd7 = cg1(b, OP_(LDP), 7);
        int fr7 = cg2(b, OP_(GT), gd7, C(40.0f));
        cgi2(b, OP_(MUL), tr, fr7);
        FREE(gd7, fr7);
        cgi2(b, OP_(MUL), tr, C(0.7f));
        V3 tc = v3mix(b, K3(b, pl->bark), K3(b, pl->haze), C(0.62f));
        acc_over(b, tr, tc);
        v3free(b, tc);
        FREE(t, X, Y, cx, id, f, h, ctr, d, tr, below);
    }
    /* ---- mid canopy masses (behind the near geometry) ---- */
    const int biome = P->s->biome;
    const float db = biome == B1U_BIOME_FOREST ? 0.9f : 0.0f; /* denser forest walls */
    leafspec mid = {28.0f, 2.0f, 0.42f, 3, -3.4f + db, 0.0f};
    if (biome == B1U_BIOME_GLADE || biome == B1U_BIOME_FOREST) leaf_layer(P, &mid);

    DBG("midcanopy");
    /* ---- side masses and overhead canopy framing the clearing ---- */
    leafspec side2 = {16.0f, 2.6f, 0.26f, 3, -2.1f + db, 0.05f};
    if (biome == B1U_BIOME_GLADE || biome == B1U_BIOME_FOREST) leaf_layer(P, &side2);
    leafspec side = {9.5f, 3.0f, 0.04f, 3, -1.7f + db * 0.6f - (biome == B1U_BIOME_SHORE ? 0.6f : 0.0f), 0.08f};
    if (biome != B1U_BIOME_MEADOW) leaf_layer(P, &side);
    leafspec canopy = {6.5f, 3.4f, 0.0f, 0, 4.3f, 0.0f};
    if (biome != B1U_BIOME_MEADOW) leaf_layer(P, &canopy);
    /* undergrowth: bushes, ferns and flowers beside the path, far to near */
    if (biome == B1U_BIOME_GLADE || biome == B1U_BIOME_FOREST) {
        leafspec ug2 = {15.0f, 4.2f, 0.2f, 4, 0.75f, 0.02f};
        leaf_layer(P, &ug2);
        leafspec ug1 = {10.0f, 4.6f, 0.08f, 4, 0.85f, 0.0f};
        leaf_layer(P, &ug1);
        leafspec ug0 = {6.0f, 5.2f, 0.0f, 4, 0.8f, 0.0f};
        leaf_layer(P, &ug0);
    }
    /* ---- god rays through the canopy gap ---- */
    {
        int dx = cg2(b, OP_(SUB), P->sx, cg_u(PU_SUNSX)), dy = cg2(b, OP_(SUB), P->sy, cg_u(PU_SUNSY));
        int d = cg2(b, OP_(LEN2), dx, dy);
        int ang = cg2(b, OP_(ATAN2), dx, cg1(b, OP_(NEG), dy));
        int na = cg3(b, OP_(MAD), ang, C(7.0f), cg2(b, OP_(MUL), cg_u(PU_WIND), C(0.03f)));
        int rays = cg2(b, OP_(NOISE2), na, C(1.7f));
        int na2 = cg2(b, OP_(MUL), ang, C(19.0f));
        int r2 = cg2(b, OP_(NOISE2), na2, C(4.1f));
        cg_op(b, OP_(MAD), rays, r2, C(0.5f), rays);
        cg_op(b, OP_(SSTEP), rays, C(0.0f), C(0.55f), rays);
        int fall = cg2(b, OP_(MUL), d, C(-1.1f));
        cg_op(b, OP_(EXP), fall, fall, 0, 0);
        int down = cg3(b, OP_(SSTEP), C(0.2f), C(-0.4f), dy);
        cgi2(b, OP_(MUL), rays, fall);
        cgi2(b, OP_(MUL), rays, down);
        int occ = cg1(b, OP_(LDP), 13);
        int vis = cg2(b, OP_(SUB), C(1.0f), occ);
        cgi2(b, OP_(MUL), rays, vis);
        int glow = cg2(b, OP_(MUL), d, C(-3.2f));
        cg_op(b, OP_(EXP), glow, glow, 0, 0);
        cg_op(b, OP_(MAD), rays, glow, C(0.6f), rays);
        cgi2(b, OP_(MUL), rays, C(pl->night ? 0.18f : 0.34f));
        V3 lc = K3(b, pl->hi_tint);
        acc_add(b, lc, rays);
        cg_op(b, OP_(STP), 12, rays, 0, 0);
        FREE(dx, dy, d, ang, na, rays, na2, r2, fall, down, occ, vis, glow);
    }
    /* ---- foreground bushes with blossoms, grass blades ---- */
    leafspec fg = {2.2f, 4.6f, 0.0f, 2, -1.55f, 0.0f};
    leaf_layer(P, &fg);
    fg_grass(P);
    /* ---- pollen / dust motes (fireflies at night) drifting through the light ---- */
    {
        int px = cg3(b, OP_(MAD), P->sx, C(16.0f), cg2(b, OP_(MUL), cg_u(PU_WIND), C(0.12f)));
        int py = cg3(b, OP_(MAD), P->sy, C(16.0f), cg2(b, OP_(MUL), cg_u(B1U_U_TIME), C(-0.08f)));
        int cxr = cg1(b, OP_(FLOOR), px), cyr = cg1(b, OP_(FLOOR), py);
        int h = cg2(b, OP_(HASH2), cxr, cyr), h2 = cg2(b, OP_(HASH2), cyr, cxr);
        int fx = cg2(b, OP_(SUB), px, cxr), fy = cg2(b, OP_(SUB), py, cyr);
        cg_op(b, OP_(SUB), fx, fx, h, 0);
        cg_op(b, OP_(SUB), fy, fy, h2, 0);
        int dd = cg2(b, OP_(LEN2), fx, fy);
        int dot = cg3(b, OP_(SSTEP), C(0.07f), C(0.0f), dd);
        int keep = cg2(b, OP_(HASH2), cxr, cg2(b, OP_(ADD), cyr, C(31.0f)));
        cg_op(b, OP_(SSTEP), keep, C(0.82f), C(0.9f), keep);
        cgi2(b, OP_(MUL), dot, keep);
        int tw = cg3(b, OP_(MAD), cg_u(B1U_U_TIME), C(3.0f), cg2(b, OP_(MUL), h, C(40.0f)));
        cg_op(b, OP_(SIN), tw, tw, 0, 0);
        cg_op(b, OP_(MAD), tw, tw, C(0.4f), C(0.6f));
        cgi2(b, OP_(MUL), dot, tw);
        int shaft = cg1(b, OP_(LDP), 12);
        cg_op(b, OP_(MAD), shaft, shaft, C(3.0f), C(pl->night ? 0.8f : 0.15f));
        cg_op(b, OP_(SAT), shaft, shaft, 0, 0);
        cgi2(b, OP_(MUL), dot, shaft);
        V3 mc = pl->night ? v3c(b, 0.75f, 1.0f, 0.45f) : K3(b, pl->hi_tint);
        acc_add(b, mc, dot);
        FREE(px, py, cxr, cyr, h, h2, fx, fy, dd, dot, keep, tw, shaft);
    }
    /* ---- falling seasonal particles: cherry petals, turning leaves, snow (two depths) ---- */
    if (P->s->season != B1U_SEASON_SUMMER) {
        const int season = P->s->season;
        for (int L2 = 0; L2 < 2; L2++) {
            SCOPE_BEGIN
            float scale = L2 ? 21.0f : 9.0f, fall = season == B1U_SEASON_WINTER ? 0.10f : 0.16f;
            float drift = season == B1U_SEASON_WINTER ? 0.03f : 0.09f;
            int px = cg3(b, OP_(MAD), P->sx, C(scale), cg2(b, OP_(MUL), cg_u(B1U_U_TIME), C(drift * scale)));
            int py = cg3(b, OP_(MAD), P->sy, C(scale), cg2(b, OP_(MUL), cg_u(B1U_U_TIME), C(fall * scale)));
            /* each column of cells sways sideways as it falls */
            int cxr = cg1(b, OP_(FLOOR), px);
            int sw = cg3(b, OP_(MAD), cg_u(B1U_U_TIME), C(1.3f), cg2(b, OP_(MUL), cxr, C(2.1f)));
            cg_op(b, OP_(SIN), sw, sw, 0, 0);
            cg_op(b, OP_(MAD), px, sw, C(0.25f), px);
            cg_op(b, OP_(FLOOR), cxr, px, 0, 0);
            int cyr = cg1(b, OP_(FLOOR), py);
            int h = cg3(b, OP_(HASH3), cxr, cyr, C(41.0f + L2));
            int keep = cg2(b, OP_(GT), h, C(season == B1U_SEASON_WINTER ? 0.55f : 0.78f));
            int fx = cg2(b, OP_(SUB), px, cxr), fy = cg2(b, OP_(SUB), py, cyr);
            cg_op(b, OP_(SUB), fx, fx, C(0.5f), 0);
            cg_op(b, OP_(SUB), fy, fy, C(0.5f), 0);
            /* tumbling: rotate, and squash one axis with the spin (a petal turning edge-on) */
            int ang = cg3(b, OP_(MAD), cg_u(B1U_U_TIME), C(2.4f), cg2(b, OP_(MUL), h, C(40.0f)));
            int ca = cg1(b, OP_(COS), ang), sa = cg1(b, OP_(SIN), ang);
            int lx = cg2(b, OP_(MUL), fx, ca);
            cg_op(b, OP_(MAD), lx, fy, sa, lx);
            int ly = cg2(b, OP_(MUL), fy, ca);
            cg_op(b, OP_(MAD), ly, fx, cg1(b, OP_(NEG), sa), ly);
            float rx = season == B1U_SEASON_WINTER ? 0.12f : 0.2f, ry = season == B1U_SEASON_WINTER ? 0.12f : 0.11f;
            int sq = cg3(b, OP_(MAD), cg1(b, OP_(SIN), cg2(b, OP_(MUL), ang, C(0.7f))), C(0.45f), C(0.6f));
            cg_op(b, OP_(ABS), sq, sq, 0, 0);
            cg_op(b, OP_(MAX), sq, sq, C(0.15f), 0);
            cgi2(b, OP_(DIV), lx, C(rx));
            cg_op(b, OP_(DIV), ly, ly, cg2(b, OP_(MUL), sq, C(ry)), 0);
            int d = cg2(b, OP_(MUL), lx, lx);
            cg_op(b, OP_(MAD), d, ly, ly, d);
            int a = cg3(b, OP_(SSTEP), C(1.0f), C(0.6f), d);
            cgi2(b, OP_(MUL), a, keep);
            cgi2(b, OP_(MUL), a, C(L2 ? 0.75f : 0.95f));
            V3 pc;
            if (season == B1U_SEASON_SPRING) pc = v3mix(b, v3c(b, 1.0f, 0.70f, 0.82f), v3c(b, 1.0f, 0.93f, 0.96f), h);
            else if (season == B1U_SEASON_AUTUMN) pc = v3mix(b, v3c(b, 0.88f, 0.26f, 0.08f), v3c(b, 1.0f, 0.70f, 0.18f), h);
            else pc = v3mix(b, v3c(b, 0.86f, 0.90f, 1.0f), v3c(b, 1.0f, 1.0f, 1.0f), h);
            /* the lit side of each flake */
            int sh = cg3(b, OP_(MAD), ly, C(0.12f), C(0.94f));
            cgi2(b, OP_(MUL), pc.x, sh);
            cgi2(b, OP_(MUL), pc.y, sh);
            cgi2(b, OP_(MUL), pc.z, sh);
            if (P->pal.night) {
                cgi2(b, OP_(MUL), pc.x, C(0.45f));
                cgi2(b, OP_(MUL), pc.y, C(0.5f));
                cgi2(b, OP_(MUL), pc.z, C(0.7f));
            }
            acc_over(b, a, pc);
            SCOPE_END
        }
    }
    /* luminance for bloom */
    {
        int r = cg1(b, OP_(LDP), 4), g = cg1(b, OP_(LDP), 5), bb = cg1(b, OP_(LDP), 6);
        int l = cg2(b, OP_(MUL), r, C(0.3f));
        cg_op(b, OP_(MAD), l, g, C(0.59f), l);
        cg_op(b, OP_(MAD), l, bb, C(0.11f), l);
        cg_op(b, OP_(STP), 9, l, 0, 0);
        FREE(r, g, bb, l);
    }
}

/* ------------------------------------------------------------------ corridor (interior) */

/*
 * School corridor in late sun. x in [-CW, CW], y in [0, CH], the hall runs along +z.
 * The right wall (x = +CW) is a row of window bays facing the low sun; the left wall is the
 * classroom side (sliding doors with glazed panels, frosted windows, notice boards with
 * pinned papers, transoms, a hydrant box with its red lamp). Every shaded point traces
 * back toward the sun through the window wall, so frames, meeting rails and swaying
 * curtains print exact light patches (with penumbra growing away from the glass) on the
 * floor and the classroom wall. The same test integrated along the view ray gives the
 * volumetric shafts and the dust that floats in them. Through the glass: sky, clouds,
 * distant blocks with lit windows, utility poles and wires, backlit tree canopies — each
 * on its own parallax plane. The floor is glossy tiles (or waxed boards) reflecting the hall
 * (one bounce).
 */
#define CW 2.1f
#define CH 3.45f
#define BAY 3.2f    /* window bay / ceiling beam period */
#define ZEND 21.5f  /* the end wall of the hall */
#define FLOOR_MIRROR 0.3f /* how much of the floor's reflection is a true mirror (else lighten) */
#define WIN_LO 0.5f /* the window bays come down low; a handrail crosses them */
#define SUNDY (P->cp.sun_slope[0]) /* toward the sun: dy per unit +x */
#define SUNDZ (P->cp.sun_slope[1]) /* toward the sun: dz per unit +x */

/* anti-aliased band: 1 inside [lo, hi], edges softened over aa (register) */
static int band(b1u_pb *b, int x, float lo, float hi, int aa) {
    int e = cg2(b, OP_(SUB), C(lo), aa);
    int m = cg3(b, OP_(SSTEP), e, C(lo), x);
    cg_op(b, OP_(ADD), e, C(hi), aa, 0);
    int k = cg3(b, OP_(SSTEP), e, C(hi), x);
    cgi2(b, OP_(MUL), m, k);
    FREE(e, k);
    return m;
}
static int rect(b1u_pb *b, int x, int y, float x0, float x1, float y0, float y1, int aa) {
    int m = band(b, x, x0, x1, aa), k = band(b, y, y0, y1, aa);
    cgi2(b, OP_(MUL), m, k);
    cg_f(b, k);
    return m;
}
/* in-place colour helpers (safe inside skippable blocks) */
static void c_set(b1u_pb *b, V3 d, float r, float g, float bl) {
    cg_op(b, OP_(MOV), d.x, C(r), 0, 0);
    cg_op(b, OP_(MOV), d.y, C(g), 0, 0);
    cg_op(b, OP_(MOV), d.z, C(bl), 0, 0);
}
static void c_mix(b1u_pb *b, V3 d, float r, float g, float bl, int t) {
    cg_op(b, OP_(MIX), d.x, d.x, C(r), t);
    cg_op(b, OP_(MIX), d.y, d.y, C(g), t);
    cg_op(b, OP_(MIX), d.z, d.z, C(bl), t);
}
static void c_mixv(b1u_pb *b, V3 d, V3 s, int t) {
    cg_op(b, OP_(MIX), d.x, d.x, s.x, t);
    cg_op(b, OP_(MIX), d.y, d.y, s.y, t);
    cg_op(b, OP_(MIX), d.z, d.z, s.z, t);
}
static void c_mul(b1u_pb *b, V3 d, int k) { cgi2(b, OP_(MUL), d.x, k); cgi2(b, OP_(MUL), d.y, k); cgi2(b, OP_(MUL), d.z, k); }
static void c_addk(b1u_pb *b, V3 d, float r, float g, float bl, int k) {
    cg_op(b, OP_(MAD), d.x, k, C(r), d.x);
    cg_op(b, OP_(MAD), d.y, k, C(g), d.y);
    cg_op(b, OP_(MAD), d.z, k, C(bl), d.z);
}
static void c_sel(b1u_pb *b, V3 d, int m, V3 s) {
    cg_op(b, OP_(SEL), d.x, m, s.x, d.x);
    cg_op(b, OP_(SEL), d.y, m, s.y, d.y);
    cg_op(b, OP_(SEL), d.z, m, s.z, d.z);
}

/* right-wall window bays at wall coordinates (z, y). Returns light transmission: glass,
 * minus frame members, minus curtains (which pass a little). Optional separate masks. */
static int win_tx(pctx *P, int z, int y, int aa, int *glass_o, int *frame_o, int *curt_o) {
    b1u_pb *b = P->b;
    int zl = cg2(b, OP_(MUL), z, C(1.0f / BAY));
    int bay = cg1(b, OP_(FLOOR), zl);
    cg_op(b, OP_(FRACT), zl, zl, 0, 0);
    cgi2(b, OP_(MUL), zl, C(BAY));
    int open = rect(b, zl, y, 0.22f, BAY - 0.22f, WIN_LO, 2.62f, aa);
    /* distance to the nearest frame member: opening border, meeting rail, transom bar */
    int d0 = cg2(b, OP_(SUB), zl, C(0.22f));
    int d1 = cg2(b, OP_(SUB), C(BAY - 0.22f), zl);
    cgi2(b, OP_(MIN), d0, d1);
    cg_op(b, OP_(SUB), d1, y, C(WIN_LO), 0);
    cgi2(b, OP_(MIN), d0, d1);
    cg_op(b, OP_(SUB), d1, C(2.62f), y, 0);
    cgi2(b, OP_(MIN), d0, d1);
    cg_op(b, OP_(SUB), d1, zl, C(BAY * 0.5f), 0);
    cg_op(b, OP_(ABS), d1, d1, 0, 0);
    cg_op(b, OP_(SUB), d1, d1, C(0.012f), 0);
    cgi2(b, OP_(MIN), d0, d1);
    cg_op(b, OP_(SUB), d1, y, C(2.12f), 0);
    cg_op(b, OP_(ABS), d1, d1, 0, 0);
    cgi2(b, OP_(MIN), d0, d1);
    /* the handrail across the low glass (a frame member, so it shades the floor too) */
    cg_op(b, OP_(SUB), d1, y, C(0.89f), 0);
    cg_op(b, OP_(ABS), d1, d1, 0, 0);
    cg_op(b, OP_(SUB), d1, d1, C(0.004f), 0);
    cgi2(b, OP_(MIN), d0, d1);
    cg_op(b, OP_(ADD), d1, C(0.034f), aa, 0);
    int fr = cg3(b, OP_(SSTEP), d1, C(0.034f), d0);
    cgi2(b, OP_(MUL), fr, open);
    /* curtains gathered at both sides of each bay, the hems swaying in the draught */
    int sw = cg3(b, OP_(MAD), bay, C(2.3f), cg_u(PU_WIND));
    cgi2(b, OP_(MUL), sw, C(1.4f));
    cg_op(b, OP_(SIN), sw, sw, 0, 0);
    int hang = cg2(b, OP_(SUB), C(2.7f), y);
    cgi2(b, OP_(MUL), sw, hang);
    int cwl = cg3(b, OP_(MAD), sw, C(0.05f), C(0.30f));
    int cwr = cg3(b, OP_(MAD), sw, C(-0.05f), C(0.30f));
    cg_op(b, OP_(SUB), d0, zl, C(0.22f), 0);
    cg_op(b, OP_(ADD), d1, cwl, aa, 0);
    int cu = cg3(b, OP_(SSTEP), d1, cwl, d0);
    cg_op(b, OP_(SUB), d0, C(BAY - 0.22f), zl, 0);
    cg_op(b, OP_(ADD), d1, cwr, aa, 0);
    int cr = cg3(b, OP_(SSTEP), d1, cwr, d0);
    cgi2(b, OP_(MAX), cu, cr);
    cgi2(b, OP_(MUL), cu, open);
    int nf = cg2(b, OP_(SUB), C(1.0f), fr);
    cgi2(b, OP_(MUL), cu, nf);
    int glass = cg2(b, OP_(SUB), C(1.0f), cu);
    cgi2(b, OP_(MUL), glass, nf);
    cgi2(b, OP_(MUL), glass, open);
    int tx = cg3(b, OP_(MAD), cu, C(0.22f), glass);
    FREE(zl, bay, d0, d1, sw, hang, cwl, cwr, cr, nf, open);
    if (glass_o) *glass_o = glass; else cg_f(b, glass);
    if (frame_o) *frame_o = fr; else cg_f(b, fr);
    if (curt_o) *curt_o = cu; else cg_f(b, cu);
    return tx;
}

/* sunlight reaching an interior point through the window wall; the footprint softens with
 * distance from the glass (penumbra of the sun's disc) */
static int sun_vis(pctx *P, V3 p, int aa) {
    b1u_pb *b = P->b;
    int k = cg2(b, OP_(SUB), C(CW), p.x);
    int wz = cg3(b, OP_(MAD), k, C(SUNDZ), p.z);
    int wy = cg3(b, OP_(MAD), k, C(SUNDY), p.y);
    int pa = cg3(b, OP_(MAD), k, C(0.010f), aa);
    int tx = win_tx(P, wz, wy, pa, NULL, NULL, NULL);
    FREE(k, wz, wy, pa);
    return tx;
}

/* the view through the glass from wall point p along rd (rd.x > 0), into o (in place) */
/* shade = 1: the view out of the hall's other side, away from the sun: no sun in the sky,
 * and the trees are lit from in front instead of seen against the glow */
static void outside_view(pctx *P, V3 p, V3 rd, V3 o, int lite, int shade) {
    b1u_pb *b = P->b;
    SCOPE_BEGIN
    int irx = cg2(b, OP_(MAX), rd.x, C(0.03f));
    cg_op(b, OP_(RCP), irx, irx, 0, 0);
    int dz = cg2(b, OP_(MUL), rd.z, irx), dy = cg2(b, OP_(MUL), rd.y, irx);
    cg_f(b, irx);
    /* sky: hot horizon to lavender zenith, broad halo toward the sun */
    int e = cg2(b, OP_(LEN2), C(1.0f), dz);
    cg_op(b, OP_(DIV), e, dy, e, 0);
    int st = cg3(b, OP_(SSTEP), C(-0.04f), C(0.8f), e);
    c_set(b, o, P->cp.sky_hor[0], P->cp.sky_hor[1], P->cp.sky_hor[2]);
    c_mix(b, o, P->cp.sky_top[0], P->cp.sky_top[1], P->cp.sky_top[2], st);
    int gz = cg2(b, OP_(SUB), dz, C(SUNDZ)), gy = cg2(b, OP_(SUB), dy, C(SUNDY));
    int gd = cg2(b, OP_(LEN2), gz, gy);
    int halo = cg2(b, OP_(MUL), gd, C(-1.8f));
    cg_op(b, OP_(EXP), halo, halo, 0, 0);
    cgi2(b, OP_(MUL), halo, C(0.7f));
    int disc = cg3(b, OP_(SSTEP), C(0.07f), C(0.05f), gd);
    cg_op(b, OP_(MAD), halo, disc, C(1.6f), halo);
    if (!shade) c_addk(b, o, 1.0f, 0.66f, 0.40f, halo);
    FREE(gz, gy, gd, disc, halo);
    /* stratus streaks, pink-lit undersides */
    if (!lite) {
        int cx = cg3(b, OP_(MAD), cg_u(PU_WIND), C(0.004f), dz);
        cgi2(b, OP_(MUL), cx, C(0.8f));
        int cy = cg2(b, OP_(MUL), dy, C(7.0f));
        int cl = cg3(b, OP_(FBM2), cx, cy, C(4.0f));
        int cm = cg3(b, OP_(SSTEP), C(0.02f), C(0.32f), cl);
        cgi2(b, OP_(MUL), cm, cg3(b, OP_(SSTEP), C(0.03f), C(0.2f), e));
        cgi2(b, OP_(MUL), cm, C(0.85f));
        int lit = cg3(b, OP_(SSTEP), C(0.30f), C(0.05f), cl);
        V3 cc = v3mix(b, v3c(b, 0.62f, 0.46f, 0.74f), v3c(b, 1.0f, 0.70f, 0.60f), lit);
        c_mixv(b, o, cc, cm);
        v3free(b, cc);
        FREE(cx, cy, cl, cm, lit);
    }
    /* distant blocks 55 m out (the hall floor is 7 m above the ground) */
    {
        SCOPE_BEGIN
        int BZ = cg3(b, OP_(MAD), dz, C(55.0f), p.z);
        int BY = cg3(b, OP_(MAD), dy, C(55.0f), p.y);
        cgi2(b, OP_(ADD), BY, C(7.0f));
        int bm = cg2(b, OP_(MUL), BZ, C(1.0f / 6.5f));
        cg_op(b, OP_(FLOOR), bm, bm, 0, 0);
        cg_op(b, OP_(HASH2), bm, bm, C(7.0f), 0);
        cg_op(b, OP_(MAD), bm, bm, C(15.0f), C(3.0f));
        int e2 = cg2(b, OP_(ADD), bm, C(0.25f));
        cg_op(b, OP_(SSTEP), bm, e2, bm, BY);
        cg_f(b, e2);
        int wx = cg2(b, OP_(MUL), BZ, C(1.0f / 1.3f)), wy = cg2(b, OP_(MUL), BY, C(1.0f / 1.8f));
        FREE(BZ, BY);
        int on = cg2(b, OP_(HASH2), wx, wy);
        cg_op(b, OP_(GT), on, on, C(0.8f), 0);
        cg_op(b, OP_(FRACT), wx, wx, 0, 0);
        cg_op(b, OP_(FRACT), wy, wy, 0, 0);
        int win = cg3(b, OP_(SSTEP), C(0.3f), C(0.36f), wx);
        cg_op(b, OP_(SSTEP), wx, C(0.7f), C(0.64f), wx);
        cgi2(b, OP_(MUL), win, wx);
        cg_op(b, OP_(SSTEP), wx, C(0.3f), C(0.38f), wy);
        cgi2(b, OP_(MUL), win, wx);
        cg_op(b, OP_(SSTEP), wx, C(0.72f), C(0.64f), wy);
        cgi2(b, OP_(MUL), win, wx);
        FREE(wx, wy);
        V3 bc = v3mov(b, v3c(b, 0.42f, 0.34f, 0.56f));
        cgi2(b, OP_(MUL), on, win);
        c_mix(b, bc, 1.15f, 0.86f, 0.55f, on);
        cg_op(b, OP_(SUB), win, win, on, 0);
        cgi2(b, OP_(MUL), win, C(0.25f));
        c_mix(b, bc, 0.30f, 0.26f, 0.44f, win);
        cgi2(b, OP_(MUL), bm, C(0.92f));
        c_mixv(b, o, bc, bm);
        SCOPE_END
    }
    /* utility poles and sagging wires, 14 m out */
    if (!lite) {
        int QZ = cg3(b, OP_(MAD), dz, C(14.0f), p.z);
        int QY = cg3(b, OP_(MAD), dy, C(14.0f), p.y);
        cgi2(b, OP_(ADD), QY, C(7.0f));
        int pz = cg2(b, OP_(MUL), QZ, C(1.0f / 26.0f));
        cg_op(b, OP_(FRACT), pz, pz, 0, 0);
        cg_op(b, OP_(MAD), pz, pz, C(26.0f), C(-13.0f));
        int ap = cg1(b, OP_(ABS), pz);
        int pole = cg3(b, OP_(SSTEP), C(0.2f), C(0.12f), ap);
        cgi2(b, OP_(MUL), pole, cg3(b, OP_(SSTEP), C(10.6f), C(10.5f), QY));
        int arm = cg2(b, OP_(MUL), cg3(b, OP_(SSTEP), C(0.95f), C(0.9f), ap),
                      cg2(b, OP_(MUL), cg3(b, OP_(SSTEP), C(9.55f), C(9.6f), QY), cg3(b, OP_(SSTEP), C(9.8f), C(9.75f), QY)));
        cgi2(b, OP_(MAX), pole, arm);
        /* catenary: wire height drops 1.2 m at mid-span */
        int s = cg2(b, OP_(MUL), pz, C(1.0f / 13.0f));
        cgi2(b, OP_(MUL), s, s);
        int wyv = cg3(b, OP_(MAD), s, C(1.2f), C(8.45f));
        int dd = cg2(b, OP_(SUB), QY, wyv);
        cg_op(b, OP_(ABS), dd, dd, 0, 0);
        int w1 = cg3(b, OP_(SSTEP), C(0.08f), C(0.02f), dd);
        cg_op(b, OP_(SUB), dd, QY, wyv, 0);
        cgi2(b, OP_(ADD), dd, C(0.45f));
        cg_op(b, OP_(ABS), dd, dd, 0, 0);
        int w2 = cg3(b, OP_(SSTEP), C(0.08f), C(0.02f), dd);
        cgi2(b, OP_(MAX), w1, w2);
        cgi2(b, OP_(MUL), w1, C(0.8f));
        cgi2(b, OP_(MAX), pole, w1);
        c_mix(b, o, 0.17f, 0.13f, 0.25f, pole);
        FREE(QZ, QY, pz, ap, pole, arm, s, wyv, dd, w1, w2);
    }
    /* backlit tree canopies 10 m out: small rounded leaf clumps, dark against the glow,
     * each clump rimmed on its sun side near the crown edge */
    {
        SCOPE_BEGIN
        int TZ = cg3(b, OP_(MAD), dz, C(10.0f), p.z);
        int TY = cg3(b, OP_(MAD), dy, C(10.0f), p.y);
        cgi2(b, OP_(ADD), TY, C(7.0f));
        int v = b1u_pb_regs(b, 5);
        {
            int vx = cg2(b, OP_(MUL), TZ, C(2.1f)), vy = cg2(b, OP_(MUL), TY, C(2.1f));
            voro(b, v, vx, vy, 0.9f);
            FREE(vx, vy);
        }
        /* leaves: a fine cell field (frays the crown edge, breaks up each clump) */
        int vf = b1u_pb_regs(b, 5);
        {
            int vx = cg2(b, OP_(MUL), TZ, C(8.5f)), vy = cg2(b, OP_(MUL), TY, C(8.5f));
            voro(b, vf, vx, vy, 0.95f);
            FREE(vx, vy);
        }
        int tc = cg2(b, OP_(MUL), TZ, C(1.0f / 7.0f));
        cg_f(b, TZ);
        int ts = cg1(b, OP_(FLOOR), tc);
        cg_op(b, OP_(HASH2), ts, ts, C(11.0f), 0);
        cg_op(b, OP_(MAD), ts, ts, C(0.5f), C(0.75f));
        cg_op(b, OP_(FRACT), tc, tc, 0, 0);
        cg_op(b, OP_(MAD), tc, tc, C(7.0f), C(-3.5f));
        /* ellipse crown with a clump-scalloped edge */
        int el = cg2(b, OP_(MUL), ts, C(3.3f));
        cg_op(b, OP_(DIV), el, tc, el, 0);
        int ey = cg3(b, OP_(MAD), ts, C(1.6f), C(6.0f));
        cg_op(b, OP_(SUB), ey, TY, ey, 0);
        int k = cg2(b, OP_(MUL), ts, C(2.3f));
        cgi2(b, OP_(DIV), ey, k);
        cgi2(b, OP_(MUL), el, el);
        cg_op(b, OP_(MAD), el, ey, ey, el);
        cg_op(b, OP_(SQRT), el, el, 0, 0);
        cg_op(b, OP_(MAD), el, v, C(0.42f), el);
        cgi2(b, OP_(SUB), el, C(0.12f));
        /* the leaf field frays the crown edge into sprays, so it reads as foliage against
         * the glow rather than as a heap of stones */
        cg_op(b, OP_(MAD), el, vf, C(0.34f), el);
        cgi2(b, OP_(SUB), el, C(0.1f));
        /* trunk below the crown */
        cg_op(b, OP_(ABS), k, tc, 0, 0);
        cg_op(b, OP_(SSTEP), k, C(0.2f), C(0.13f), k);
        cg_op(b, OP_(SSTEP), ey, C(6.2f), C(5.8f), TY);
        cgi2(b, OP_(MUL), k, ey);
        int crown = cg3(b, OP_(SSTEP), C(1.03f), C(0.97f), el);
        cgi2(b, OP_(MAX), crown, k);
        FREE(TY, tc, ts, ey, k);
        /* clump normal from the cell offset; rim where it faces the sun (+z, up) */
        int rim = cg2(b, OP_(MUL), v + 3, C(-0.8f));
        cg_op(b, OP_(MAD), rim, v + 4, C(-0.6f), rim);
        int w = cg2(b, OP_(MAX), v, C(0.02f));
        cgi2(b, OP_(DIV), rim, w);
        cg_op(b, OP_(SSTEP), rim, C(0.35f), C(0.85f), rim);
        cg_op(b, OP_(SSTEP), w, C(0.22f), C(0.5f), v);
        cgi2(b, OP_(MUL), rim, w);
        cg_op(b, OP_(SSTEP), w, C(0.6f), C(0.97f), el);
        cg_op(b, OP_(MAD), w, w, C(0.85f), C(0.15f));
        cgi2(b, OP_(MUL), rim, w);
        int tone = cg3(b, OP_(MAD), v + 2, C(0.3f), C(0.7f));
        cg_op(b, OP_(SSTEP), w, C(0.0f), C(0.035f), v + 1); /* hairline between clumps */
        cg_op(b, OP_(MAD), w, w, C(0.3f), C(0.7f));
        cgi2(b, OP_(MUL), tone, w);
        cg_op(b, OP_(SSTEP), w, C(0.55f), C(0.05f), v); /* rounded: clump centres a touch lighter */
        cg_op(b, OP_(MAD), w, w, C(0.3f), C(0.8f));
        cgi2(b, OP_(MUL), tone, w);
        /* each leaf spray its own value, a dark crease between sprays */
        cg_op(b, OP_(MAD), w, vf + 2, C(0.35f), C(0.8f));
        cgi2(b, OP_(MUL), tone, w);
        cg_op(b, OP_(SSTEP), w, C(0.0f), C(0.05f), vf + 1);
        cg_op(b, OP_(MAD), w, w, C(0.25f), C(0.75f));
        cgi2(b, OP_(MUL), tone, w);
        /* sprays on the sun side of a clump catch the rim too */
        cg_op(b, OP_(SSTEP), w, C(0.5f), C(0.1f), vf);
        cgi2(b, OP_(MUL), rim, cg3(b, OP_(MAD), w, C(0.4f), C(0.6f)));
        free_voro(b, vf);
        free_voro(b, v);
        FREE(w, el);
        V3 tcol = v3mov(b, shade ? v3c(b, 0.16f, 0.36f, 0.30f) : K3(b, P->cp.tree));
        c_mul(b, tcol, tone);
        if (shade)
            c_mix(b, tcol, 0.52f, 0.66f, 0.36f, rim);
        else
            c_mix(b, tcol, P->cp.tree_rim[0], P->cp.tree_rim[1], P->cp.tree_rim[2], rim);
        c_mixv(b, o, tcol, crown);
        SCOPE_END
    }
    /* glass: dust film and the diagonal sheen of anime windows */
    if (!lite) {
        int n = cg3(b, OP_(FBM2), cg2(b, OP_(MUL), p.z, C(1.7f)), cg2(b, OP_(MUL), p.y, C(1.7f)), C(3.0f));
        int k = cg3(b, OP_(MAD), n, C(0.16f), C(0.93f));
        c_mul(b, o, k);
        int s = cg3(b, OP_(MAD), p.y, C(0.8f), p.z);
        cgi2(b, OP_(MUL), s, C(0.32f));
        cg_op(b, OP_(FRACT), s, s, 0, 0);
        int aa = C(0.012f);
        int sh = band(b, s, 0.10f, 0.17f, aa);
        int sh2 = band(b, s, 0.21f, 0.225f, aa);
        cg_op(b, OP_(MAD), sh, sh2, C(0.6f), sh);
        cgi2(b, OP_(MUL), sh, C(0.13f));
        c_addk(b, o, 1.0f, 0.95f, 0.95f, sh);
        FREE(n, k, s, sh, sh2);
    }
    SCOPE_END
}

static void gen_corridor_shade(pctx *P, V3 ro, V3 rd, V3 out, int depth_out, int is_reflection);

static void gen_corridor(pctx *P) {
    b1u_pb *b = P->b;
    P->sx = cg1(b, OP_(ATTR), B1U_ATTR_SX);
    P->sy = cg1(b, OP_(ATTR), B1U_ATTR_SY);
    V3 rd = {cg1(b, OP_(MOV), P->sx), cg2(b, OP_(SUB), P->sy, cg_u(PU_HZ)), cg1(b, OP_(MOV), cg_u(PU_FOCAL))};
    FREE(P->sx, P->sy);
    V3 ro = v3u(B1U_U_CAMX);
    V3 col = v3r(b);
    int depth = cg_r(b);
    gen_corridor_shade(P, ro, rd, col, depth, 0);
    cg_op(b, OP_(STP), 4, col.x, 0, 0);
    cg_op(b, OP_(STP), 5, col.y, 0, 0);
    cg_op(b, OP_(STP), 6, col.z, 0, 0);
    cg_op(b, OP_(STP), 7, depth, 0, 0);
    cg_op(b, OP_(STP), 13, C(0.0f), 0, 0);
    if (P->s->nfigures > 0) {
        /* the cast, drawn into the hall, depth-tested against it */
        P->sx = cg1(b, OP_(ATTR), B1U_ATTR_SX);
        P->sy = cg1(b, OP_(ATTR), B1U_ATTR_SY);
        gen_figures_drawn(P);
        FREE(P->sx, P->sy);
        cg_op(b, OP_(LDP), col.x, 4, 0, 0);
        cg_op(b, OP_(LDP), col.y, 5, 0, 0);
        cg_op(b, OP_(LDP), col.z, 6, 0, 0);
    }
    int l = cg2(b, OP_(MUL), col.x, C(0.3f));
    cg_op(b, OP_(MAD), l, col.y, C(0.59f), l);
    cg_op(b, OP_(MAD), l, col.z, C(0.11f), l);
    cg_op(b, OP_(STP), 9, l, 0, 0);
    cg_op(b, OP_(STP), 12, C(0.0f), 0, 0);
    v3free(b, col); v3free(b, rd);
    FREE(depth, l);
}

static void gen_corridor_shade(pctx *P, V3 ro, V3 rd, V3 out, int depth_out, int is_reflection) {
    b1u_pb *b = P->b;
    DBG("c-start");
    /* nearest of floor, ceiling, left wall, right wall */
    int tf = cg2(b, OP_(DIV), ro.y, rd.y);
    cg_op(b, OP_(NEG), tf, tf, 0, 0);
    int tc = cg2(b, OP_(SUB), C(CH), ro.y);
    cgi2(b, OP_(DIV), tc, rd.y);
    int tl = cg2(b, OP_(SUB), C(-CW), ro.x);
    cgi2(b, OP_(DIV), tl, rd.x);
    int tr = cg2(b, OP_(SUB), C(CW), ro.x);
    cgi2(b, OP_(DIV), tr, rd.x);
    int te = cg2(b, OP_(SUB), C(ZEND), ro.z);
    cgi2(b, OP_(DIV), te, rd.z);
    {
        int pos = cg_r(b);
        int ts[5] = {tf, tc, tl, tr, te};
        for (int k = 0; k < 5; k++) {
            cg_op(b, OP_(GT), pos, ts[k], C(0.0f), 0);
            cg_op(b, OP_(SEL), ts[k], pos, ts[k], C(1e9f));
        }
        cg_f(b, pos);
    }
    int t = cg2(b, OP_(MIN), tf, tc);
    cgi2(b, OP_(MIN), t, tl);
    cgi2(b, OP_(MIN), t, tr);
    cgi2(b, OP_(MIN), t, te);
    int isf = cg2(b, OP_(EQ), t, tf), isc = cg2(b, OP_(EQ), t, tc), isl = cg2(b, OP_(EQ), t, tl), isr = cg2(b, OP_(EQ), t, tr);
    int ise = cg2(b, OP_(EQ), t, te);
    FREE(tf, tc, tl, tr, te);
    V3 p = v3mad(b, rd, t, ro);
    int dist = cg2(b, OP_(MUL), t, rd.z);
    cg_op(b, OP_(MOV), depth_out, dist, 0, 0);
    /* world size of one pixel at the hit (AA width); reflections are softer */
    int aa = cg2(b, OP_(MUL), cg_u(B1U_U_HEIGHT), cg_u(PU_FOCAL));
    cg_op(b, OP_(RCP), aa, aa, 0, 0);
    cgi2(b, OP_(MUL), aa, dist);
    cgi2(b, OP_(MUL), aa, C(is_reflection ? 5.0f : 2.0f));
    cg_op(b, OP_(MAX), aa, aa, C(0.0015f), 0);
    /* shared surface record, filled in place by whichever block owns the hit */
    V3 alb = v3mov(b, v3c(b, 0, 0, 0));
    V3 emis = v3mov(b, v3c(b, 0, 0, 0));
    int ndl = cg1(b, OP_(MOV), C(0.0f));
    int ao = cg1(b, OP_(MOV), C(1.0f));
    int gloss = cg1(b, OP_(MOV), C(0.0f));
    DBG("c-floor");
    /* --- floor: large glossy vinyl tiles, square grid, near-mirror finish --- */
    if (P->cp.floor_tile >= 0.5f) {
        SCOPE_BEGIN
        int sk = b1u_pb_label(b);
        b1u_pb_jmp(b, OP_(JNONE), isf, sk);
        const float TS = 0.70f; /* tile edge, metres: six across the hall */
        int gx = cg3(b, OP_(MAD), p.x, C(1.0f / TS), C(CW / TS));
        int gz = cg2(b, OP_(MUL), p.z, C(1.0f / TS));
        int ix = cg1(b, OP_(FLOOR), gx), iz = cg1(b, OP_(FLOOR), gz);
        cg_op(b, OP_(FRACT), gx, gx, 0, 0);
        cg_op(b, OP_(FRACT), gz, gz, 0, 0);
        int dx = cg2(b, OP_(SUB), C(1.0f), gx);
        cgi2(b, OP_(MIN), dx, gx);
        int dz = cg2(b, OP_(SUB), C(1.0f), gz);
        cgi2(b, OP_(MIN), dz, gz);
        cgi2(b, OP_(MIN), dx, dz);
        cgi2(b, OP_(MUL), dx, C(TS)); /* metres to the nearest joint */
        int ge = cg2(b, OP_(ADD), aa, C(0.004f));
        int gap = cg3(b, OP_(SSTEP), ge, C(0.002f), dx);
        cgi2(b, OP_(MUL), gap, cg3(b, OP_(SSTEP), C(0.05f), C(0.01f), aa));
        /* each tile its own faint shade; slow scuffs and a sheen of wear down the middle */
        int tone = cg2(b, OP_(HASH2), ix, iz);
        cg_op(b, OP_(MAD), tone, tone, C(0.10f), C(0.95f));
        int n2 = cg3(b, OP_(FBM2), cg2(b, OP_(MUL), p.x, C(2.5f)), cg2(b, OP_(MUL), p.z, C(0.9f)), C(3.0f));
        cg_op(b, OP_(MAD), tone, n2, C(0.08f), tone);
        cg_op(b, OP_(MAD), tone, gap, C(-0.45f), tone);
        V3 c = v3mov(b, K3(b, P->cp.tile));
        c_mul(b, c, tone);
        c_sel(b, alb, isf, c);
        v3free(b, c);
        int ax = cg1(b, OP_(ABS), p.x);
        int gl = cg3(b, OP_(MAD), n2, C(0.12f), C(0.9f));
        cg_op(b, OP_(MAD), gl, gap, C(-0.7f), gl);
        cg_op(b, OP_(SEL), gloss, isf, gl, gloss);
        cg_op(b, OP_(SEL), ndl, isf, C(0.62f), ndl);
        int a = cg2(b, OP_(SUB), C(CW), ax);
        cg_op(b, OP_(SSTEP), a, C(0.0f), C(0.45f), a);
        cg_op(b, OP_(MAD), a, a, C(0.45f), C(0.55f));
        cg_op(b, OP_(SEL), ao, isf, a, ao);
        FREE(gx, gz, ix, iz, dx, dz, ge, gap, tone, n2, ax, gl, a);
        b1u_pb_place(b, sk);
        SCOPE_END
    } else
    /* --- floor: polished boards along the hall, staggered butt joints --- */
    {
        SCOPE_BEGIN
        int sk = b1u_pb_label(b);
        b1u_pb_jmp(b, OP_(JNONE), isf, sk);
        int bx = cg3(b, OP_(MAD), p.x, C(1.0f / 0.15f), C(CW / 0.15f));
        int row = cg1(b, OP_(FLOOR), bx);
        int fx = cg1(b, OP_(FRACT), bx);
        int bz = cg2(b, OP_(HASH2), row, C(1.0f));
        cg_op(b, OP_(MAD), bz, bz, C(2.4f), p.z);
        cgi2(b, OP_(MUL), bz, C(1.0f / 2.4f));
        int seg = cg1(b, OP_(FLOOR), bz);
        cg_op(b, OP_(FRACT), bz, bz, 0, 0);
        int g = cg2(b, OP_(SUB), C(1.0f), fx);
        cgi2(b, OP_(MIN), g, fx);
        cgi2(b, OP_(MUL), g, C(0.15f));
        int gz = cg2(b, OP_(SUB), C(1.0f), bz);
        cgi2(b, OP_(MIN), gz, bz);
        cgi2(b, OP_(MUL), gz, C(2.4f));
        cgi2(b, OP_(MIN), g, gz);
        int ge = cg2(b, OP_(ADD), aa, C(0.003f));
        int gap = cg3(b, OP_(SSTEP), ge, C(0.002f), g);
        cgi2(b, OP_(MUL), gap, cg3(b, OP_(SSTEP), C(0.03f), C(0.006f), aa));
        int tone = cg2(b, OP_(HASH2), row, seg);
        V3 c = v3mov(b, K3(b, P->cp.floor_a));
        c_mix(b, c, P->cp.floor_b[0], P->cp.floor_b[1], P->cp.floor_b[2], tone);
        /* grain: fine streaks along the boards + slow figure */
        int n1 = cg2(b, OP_(NOISE2), cg2(b, OP_(MUL), p.x, C(48.0f)), cg2(b, OP_(MUL), p.z, C(1.4f)));
        int n2 = cg3(b, OP_(FBM2), cg2(b, OP_(MUL), p.x, C(7.0f)), cg2(b, OP_(MUL), p.z, C(0.45f)), C(3.0f));
        int lod = cg3(b, OP_(SSTEP), C(0.02f), C(0.004f), aa);
        cgi2(b, OP_(MUL), n1, lod);
        int k = cg3(b, OP_(MAD), n1, C(0.22f), C(1.0f));
        cg_op(b, OP_(MAD), k, n2, C(0.25f), k);
        cg_op(b, OP_(MAD), k, gap, C(-0.6f), k);
        c_mul(b, c, k);
        c_sel(b, alb, isf, c);
        v3free(b, c);
        /* wax: glossier down the worn middle, scuffed toward the walls */
        int ax = cg1(b, OP_(ABS), p.x);
        int wear = cg3(b, OP_(SSTEP), C(1.9f), C(0.4f), ax);
        int sc = cg3(b, OP_(FBM2), cg2(b, OP_(MUL), p.x, C(3.0f)), cg2(b, OP_(MUL), p.z, C(0.8f)), C(3.0f));
        int gl = cg3(b, OP_(MAD), wear, C(0.35f), C(0.55f));
        cg_op(b, OP_(MAD), gl, sc, C(0.35f), gl);
        cg_op(b, OP_(MAD), gl, gap, C(-0.5f), gl);
        cg_op(b, OP_(SEL), gloss, isf, gl, gloss);
        cg_op(b, OP_(SEL), ndl, isf, C(0.62f), ndl);
        int a = cg2(b, OP_(SUB), C(CW), ax);
        cg_op(b, OP_(SSTEP), a, C(0.0f), C(0.55f), a);
        cg_op(b, OP_(MAD), a, a, C(0.5f), C(0.5f));
        cg_op(b, OP_(SEL), ao, isf, a, ao);
        FREE(bx, row, fx, bz, seg, g, gz, ge, gap, tone, n1, n2, lod, k, ax, wear, sc, gl, a);
        b1u_pb_place(b, sk);
        SCOPE_END
    }
    DBG("c-ceil");
    /* --- ceiling: acoustic tiles, beams over the pillars, fluorescent fittings --- */
    {
        SCOPE_BEGIN
        int sk = b1u_pb_label(b);
        b1u_pb_jmp(b, OP_(JNONE), isc, sk);
        V3 c = v3mov(b, v3c(b, 0.80f, 0.80f, 0.82f));
        int ax = cg1(b, OP_(ABS), p.x);
        /* tile grid */
        int gx = cg2(b, OP_(MUL), p.x, C(1.0f / 0.6f)), gz = cg2(b, OP_(MUL), p.z, C(1.0f / 0.6f));
        cg_op(b, OP_(FRACT), gx, gx, 0, 0);
        cg_op(b, OP_(FRACT), gz, gz, 0, 0);
        cg_op(b, OP_(SUB), gx, gx, C(0.5f), 0); cg_op(b, OP_(ABS), gx, gx, 0, 0);
        cg_op(b, OP_(SUB), gz, gz, C(0.5f), 0); cg_op(b, OP_(ABS), gz, gz, 0, 0);
        cgi2(b, OP_(MAX), gx, gz);
        cg_op(b, OP_(MAD), gx, gx, C(-0.6f), C(0.3f)); /* distance to a grid line, metres */
        int ge = cg2(b, OP_(ADD), aa, C(0.005f));
        int line = cg3(b, OP_(SSTEP), ge, C(0.003f), gx);
        cgi2(b, OP_(MUL), line, cg3(b, OP_(SSTEP), C(0.04f), C(0.01f), aa));
        cg_op(b, OP_(MAD), line, line, C(-0.2f), C(1.0f));
        c_mul(b, c, line);
        /* beams */
        int zb = cg2(b, OP_(MUL), p.z, C(1.0f / BAY));
        cg_op(b, OP_(FRACT), zb, zb, 0, 0);
        int db = cg2(b, OP_(SUB), C(1.0f), zb);
        cgi2(b, OP_(MIN), db, zb);
        cgi2(b, OP_(MUL), db, C(BAY));
        int beam = cg3(b, OP_(SSTEP), cg2(b, OP_(ADD), aa, C(0.2f)), C(0.2f), db);
        c_mix(b, c, 0.66f, 0.66f, 0.72f, beam);
        int bedge = band(b, db, 0.19f, 0.215f, aa);
        cgi2(b, OP_(MUL), bedge, C(0.5f));
        c_mix(b, c, 0.40f, 0.40f, 0.50f, bedge);
        /* fluorescent fitting at each bay centre */
        cg_op(b, OP_(SUB), zb, zb, C(0.5f), 0);
        cg_op(b, OP_(ABS), zb, zb, 0, 0);
        cgi2(b, OP_(MUL), zb, C(BAY));
        int house = rect(b, ax, zb, -1.0f, 0.15f, -1.0f, 0.62f, aa);
        int tube;
        if (is_reflection) {
            /* seen in the polished floor a fitting is a soft glow drawn out along the hall,
             * not a sharp dash (a row of sharp dashes reads as road markings) */
            tube = cg3(b, OP_(SSTEP), C(0.4f), C(0.04f), ax);
            int tz = cg3(b, OP_(SSTEP), C(1.5f), C(0.25f), zb);
            cgi2(b, OP_(MUL), tube, tz);
            cgi2(b, OP_(MUL), tube, C(0.55f));
            cg_f(b, tz);
        } else
            tube = rect(b, ax, zb, -1.0f, 0.075f, -1.0f, 0.57f, aa);
        c_mix(b, c, 0.62f, 0.64f, 0.70f, house);
        c_mix(b, c, 0.0f, 0.0f, 0.0f, tube);
        c_sel(b, alb, isc, c);
        v3free(b, c);
        V3 e = v3mov(b, v3c(b, 0, 0, 0));
        c_addk(b, e, 1.35f, 1.40f, 1.55f, tube);
        c_sel(b, emis, isc, e);
        v3free(b, e);
        int a = cg2(b, OP_(SUB), C(CW), ax);
        cg_op(b, OP_(SSTEP), a, C(0.0f), C(0.6f), a);
        cg_op(b, OP_(MAD), a, a, C(0.4f), C(0.6f));
        cg_op(b, OP_(SEL), ao, isc, a, ao);
        FREE(ax, gx, gz, ge, line, zb, db, beam, bedge, house, tube, a);
        b1u_pb_place(b, sk);
        SCOPE_END
    }
    DBG("c-left");
    if (P->cp.left_glass >= 0.5f) {
        /* --- left wall, glazed: bays of glass in dark frames down to a low dark panel,
         * a handrail across them; through the glass the shaded side of the school, its
         * trees lit from in front --- */
        SCOPE_BEGIN
        int sk = b1u_pb_label(b);
        b1u_pb_jmp(b, OP_(JNONE), isl, sk);
        int y = p.y;
        int zl = cg3(b, OP_(MAD), p.z, C(1.0f / BAY), C(0.5f));
        cg_op(b, OP_(FRACT), zl, zl, 0, 0);
        cgi2(b, OP_(MUL), zl, C(BAY));
        int open = rect(b, zl, y, 0.10f, BAY - 0.10f, 0.32f, 2.35f, aa);
        int d0 = cg2(b, OP_(SUB), zl, C(0.10f));
        int d1 = cg2(b, OP_(SUB), C(BAY - 0.10f), zl);
        cgi2(b, OP_(MIN), d0, d1);
        cg_op(b, OP_(SUB), d1, y, C(0.32f), 0);
        cgi2(b, OP_(MIN), d0, d1);
        cg_op(b, OP_(SUB), d1, C(2.35f), y, 0);
        cgi2(b, OP_(MIN), d0, d1);
        cg_op(b, OP_(SUB), d1, zl, C(BAY * 0.5f), 0); /* the mullion between two doors */
        cg_op(b, OP_(ABS), d1, d1, 0, 0);
        cgi2(b, OP_(SUB), d1, C(0.01f));
        cgi2(b, OP_(MIN), d0, d1);
        cg_op(b, OP_(SUB), d1, y, C(2.02f), 0); /* transom */
        cg_op(b, OP_(ABS), d1, d1, 0, 0);
        cgi2(b, OP_(MIN), d0, d1);
        cg_op(b, OP_(ADD), d1, C(0.035f), aa, 0);
        int fr = cg3(b, OP_(SSTEP), d1, C(0.035f), d0);
        cgi2(b, OP_(MUL), fr, open);
        int rail = band(b, y, 0.87f, 0.91f, aa);
        cgi2(b, OP_(MUL), rail, open);
        cg_op(b, OP_(MAX), d1, fr, rail, 0);
        int glass = cg2(b, OP_(SUB), open, d1);
        cg_op(b, OP_(MAX), glass, glass, C(0.0f), 0);
        FREE(d0, d1, zl, rail);
        /* (registers are short around the view out: open and the rail are recomputed below) */
        /* emission first: the view out */
        {
            SCOPE_BEGIN
            V3 o = v3r(b);
            c_set(b, o, 0, 0, 0);
            int sk2 = b1u_pb_label(b);
            b1u_pb_jmp(b, OP_(JNONE), glass, sk2);
            V3 rm = {cg1(b, OP_(NEG), rd.x), rd.y, rd.z};
            outside_view(P, p, rm, o, is_reflection, 1);
            cg_f(b, rm.x);
            b1u_pb_place(b, sk2);
            /* the shaded side's sky is the east's: blue, the sunset only a blush on it */
            cgi2(b, OP_(MUL), o.x, C(0.85f * 0.55f));
            cgi2(b, OP_(MUL), o.y, C(0.85f * 0.74f));
            cgi2(b, OP_(MUL), o.z, C(0.85f * 1.05f));
            c_mul(b, o, glass);
            c_sel(b, emis, isl, o);
            SCOPE_END
        }
        /* plaster above; below the glass a dark low panel on a thin warm skirting; dark
         * frames, a warm handrail */
        V3 c = v3mov(b, K3(b, P->cp.wall));
        int m = band(b, y, -1.0f, 0.32f, aa);
        c_mix(b, c, P->cp.wainscot[0] * 0.45f, P->cp.wainscot[1] * 0.45f, P->cp.wainscot[2] * 0.5f, m);
        cg_f(b, m);
        m = band(b, y, -1.0f, 0.07f, aa);
        c_mix(b, c, 0.55f, 0.30f, 0.22f, m);
        cg_f(b, m);
        c_mix(b, c, 0.14f, 0.16f, 0.27f, fr);
        rail = band(b, y, 0.87f, 0.91f, aa);
        cgi2(b, OP_(MUL), rail, open);
        c_mix(b, c, 0.66f, 0.40f, 0.28f, rail);
        int ng = cg2(b, OP_(SUB), C(1.0f), glass);
        c_mul(b, c, ng);
        c_sel(b, alb, isl, c);
        v3free(b, c);
        cg_op(b, OP_(SEL), ndl, isl, C(0.86f), ndl);
        int a = cg3(b, OP_(SSTEP), C(0.0f), C(0.4f), y);
        cg_op(b, OP_(MAD), a, a, C(0.45f), C(0.55f));
        cg_op(b, OP_(SEL), ao, isl, a, ao);
        FREE(open, fr, rail, glass, ng, a);
        b1u_pb_place(b, sk);
        SCOPE_END
    } else
    /* --- left wall: the classroom side --- */
    {
        SCOPE_BEGIN
        int sk = b1u_pb_label(b);
        b1u_pb_jmp(b, OP_(JNONE), isl, sk);
        int mu = cg2(b, OP_(MUL), p.z, C(1.0f / 8.0f));
        int mid = cg1(b, OP_(FLOOR), mu);
        cg_op(b, OP_(FRACT), mu, mu, 0, 0);
        cgi2(b, OP_(MUL), mu, C(8.0f));
        int y = p.y;
        /* plaster with a fine mottled tooth */
        V3 c = v3mov(b, K3(b, P->cp.wall));
        int m;
        {
            int nx = cg2(b, OP_(MUL), p.z, C(2.5f)), ny = cg2(b, OP_(MUL), y, C(2.5f));
            m = cg3(b, OP_(FBM2), nx, ny, C(4.0f));
            cg_op(b, OP_(MAD), m, m, C(0.10f), C(1.0f));
            c_mul(b, c, m);
            FREE(nx, ny);
        }
        /* wainscot, chair rail, skirting */
        {
            int e = cg2(b, OP_(ADD), C(0.95f), aa);
            cg_op(b, OP_(SSTEP), m, e, C(0.95f), y);
            cg_f(b, e);
        }
        c_mix(b, c, P->cp.wainscot[0], P->cp.wainscot[1], P->cp.wainscot[2], m);
        cg_f(b, m);
        m = band(b, y, 0.93f, 0.99f, aa);
        c_mix(b, c, 0.40f, 0.42f, 0.50f, m);
        cg_f(b, m);
        m = band(b, y, -1.0f, 0.1f, aa);
        c_mix(b, c, 0.20f, 0.20f, 0.27f, m);
        cg_f(b, m);
        /* transom lights over the doors and windows */
        m = rect(b, mu, y, 0.3f, 7.7f, 2.32f, 2.82f, aa);
        {
            int f = cg2(b, OP_(MUL), mu, C(1.0f / 0.95f));
            cg_op(b, OP_(FRACT), f, f, 0, 0);
            int fl = band(b, f, 0.04f, 0.96f, cg2(b, OP_(MUL), aa, C(1.0f / 0.95f)));
            int gm = cg2(b, OP_(MUL), m, fl);
            c_mix(b, c, 0.52f, 0.52f, 0.58f, m);
            c_mix(b, c, 0.20f, 0.20f, 0.32f, gm);
            FREE(f, fl, gm);
        }
        cg_f(b, m);
        /* two sliding doors per classroom, glazed upper panel, recessed pull */
        {
            SCOPE_BEGIN
            int dl = cg2(b, OP_(SUB), mu, C(0.5f));
            {
                int dr = cg2(b, OP_(SUB), mu, C(6.6f));
                int inr = cg2(b, OP_(LT), dr, C(0.0f));
                cg_op(b, OP_(SEL), dl, inr, dl, dr); /* local x within the nearer door */
                FREE(dr, inr);
            }
            int m1 = rect(b, dl, y, 0.0f, 0.9f, -1.0f, 1.92f, aa);
            c_mix(b, c, P->cp.door[0], P->cp.door[1], P->cp.door[2], m1);
            int m2 = rect(b, dl, y, 0.05f, 0.85f, 0.06f, 1.86f, aa);
            cgi2(b, OP_(SUB), m1, m2);
            c_mix(b, c, 0.32f, 0.23f, 0.18f, m1);
            FREE(m1, m2);
            int pane = rect(b, dl, y, 0.14f, 0.76f, 1.15f, 1.72f, aa);
            c_mix(b, c, 0.15f, 0.14f, 0.24f, pane);
            int pv = cg2(b, OP_(MUL), y, C(2.2f));
            cg_op(b, OP_(MAD), pv, dl, C(1.3f), pv);
            cg_op(b, OP_(FRACT), pv, pv, 0, 0);
            int glint = cg3(b, OP_(SSTEP), C(0.62f), C(0.66f), pv);
            cg_op(b, OP_(SSTEP), pv, C(0.8f), C(0.76f), pv);
            cgi2(b, OP_(MUL), glint, pv);
            cgi2(b, OP_(MUL), glint, pane);
            cgi2(b, OP_(MUL), glint, C(0.5f));
            c_mix(b, c, 0.55f, 0.50f, 0.62f, glint);
            FREE(pane, pv, glint);
            int pull = rect(b, dl, y, 0.74f, 0.81f, 0.86f, 1.06f, aa);
            c_mix(b, c, 0.18f, 0.14f, 0.12f, pull);
            FREE(pull, dl);
            /* class plate above the front door, a row of glyph blocks */
            int plate = rect(b, mu, y, 0.62f, 1.28f, 2.0f, 2.18f, aa);
            c_mix(b, c, 0.93f, 0.93f, 0.90f, plate);
            cg_f(b, plate);
            if (!is_reflection) {
                int tx = cg2(b, OP_(MUL), mu, C(14.0f));
                int th = cg2(b, OP_(HASH2), tx, mid);
                cg_op(b, OP_(GT), th, th, C(0.3f), 0);
                cg_op(b, OP_(FRACT), tx, tx, 0, 0);
                int ga = cg2(b, OP_(MUL), aa, C(14.0f));
                int glyph = rect(b, tx, y, 0.15f, 0.8f, 2.05f, 2.13f, ga);
                cgi2(b, OP_(MUL), glyph, th);
                FREE(tx, th, ga);
                int span = band(b, mu, 0.7f, 1.2f, aa);
                cgi2(b, OP_(MUL), glyph, span);
                cgi2(b, OP_(MUL), glyph, C(0.8f));
                c_mix(b, c, 0.12f, 0.12f, 0.16f, glyph);
                FREE(glyph, span);
            }
            SCOPE_END
        }
        /* between the doors: frosted windows, or a notice board with pinned papers */
        {
            SCOPE_BEGIN
            int nb = cg2(b, OP_(HASH2), mid, C(21.0f));
            cg_op(b, OP_(LT), nb, nb, C(0.45f), 0);
            int wn = rect(b, mu, y, 1.95f, 6.05f, 1.05f, 1.98f, aa);
            int nbm = cg2(b, OP_(MUL), wn, nb);
            cg_op(b, OP_(SUB), wn, wn, nbm, 0);
            cg_f(b, nb);
            /* windows: four panes, milky glass catching a soft gradient */
            {
                SCOPE_BEGIN
                int f = cg3(b, OP_(MAD), mu, C(1.0f / 1.025f), C(-1.95f / 1.025f));
                cg_op(b, OP_(FRACT), f, f, 0, 0);
                int fl = band(b, f, 0.035f, 0.965f, cg2(b, OP_(MUL), aa, C(1.0f / 1.025f)));
                int gy = band(b, y, 1.09f, 1.94f, aa);
                cgi2(b, OP_(MUL), fl, gy);
                int frost = cg3(b, OP_(MAD), y, C(0.12f), C(1.03f));
                V3 gc = v3mov(b, v3c(b, 0.60f, 0.60f, 0.70f));
                c_mul(b, gc, frost);
                c_mix(b, c, 0.60f, 0.61f, 0.66f, wn);
                cgi2(b, OP_(MUL), fl, wn);
                c_mixv(b, c, gc, fl);
                SCOPE_END
            }
            /* notice board: frame, cork */
            c_mix(b, c, 0.46f, 0.34f, 0.25f, nbm);
            int cork = rect(b, mu, y, 2.25f, 5.75f, 1.08f, 1.94f, aa);
            cgi2(b, OP_(MUL), cork, nbm);
            {
                SCOPE_BEGIN
                int cn = cg2(b, OP_(NOISE2), cg2(b, OP_(MUL), p.z, C(60.0f)), cg2(b, OP_(MUL), y, C(60.0f)));
                cg_op(b, OP_(MAD), cn, cn, C(0.08f), C(1.0f));
                V3 cc = v3mov(b, v3c(b, 0.66f, 0.48f, 0.31f));
                c_mul(b, cc, cn);
                c_mixv(b, c, cc, cork);
                SCOPE_END
            }
            /* papers in a loose grid: tints, ragged text lines, a red pin */
            if (!is_reflection) {
                SCOPE_BEGIN
                int px = cg2(b, OP_(MUL), mu, C(1.0f / 0.39f)), py = cg2(b, OP_(MUL), y, C(1.0f / 0.43f));
                int ph = cg3(b, OP_(HASH3), px, py, mid);
                int ph2 = cg3(b, OP_(HASH3), py, px, C(5.0f));
                cg_op(b, OP_(FRACT), px, px, 0, 0);
                cg_op(b, OP_(FRACT), py, py, 0, 0);
                int pe = cg2(b, OP_(MUL), aa, C(1.0f / 0.4f));
                int pyb = cg3(b, OP_(MAD), ph2, C(-0.12f), py);
                cgi2(b, OP_(SUB), pyb, C(0.06f));
                FREE(py);
                int paper = band(b, px, 0.08f, 0.9f, pe);
                int m2 = band(b, pyb, 0.05f, 0.88f, pe);
                cgi2(b, OP_(MUL), paper, m2);
                int on = cg2(b, OP_(GT), ph, C(0.28f));
                cgi2(b, OP_(MUL), on, cork);
                cgi2(b, OP_(MUL), paper, on);
                {
                    SCOPE_BEGIN
                    V3 pc = v3mov(b, v3c(b, 0.94f, 0.93f, 0.89f));
                    int tint = cg2(b, OP_(GT), ph2, C(0.62f));
                    int t1 = cg2(b, OP_(LT), ph, C(0.6f));
                    cgi2(b, OP_(MUL), t1, tint);
                    c_mix(b, pc, 0.98f, 0.80f, 0.78f, t1);
                    cg_op(b, OP_(GT), t1, ph, C(0.8f), 0);
                    cgi2(b, OP_(MUL), t1, tint);
                    c_mix(b, pc, 0.80f, 0.88f, 0.98f, t1);
                    c_mixv(b, c, pc, paper);
                    SCOPE_END
                }
                {
                    SCOPE_BEGIN
                    int ly = cg2(b, OP_(MUL), pyb, C(22.0f));
                    int lend = cg1(b, OP_(FLOOR), ly);
                    cg_op(b, OP_(HASH2), lend, lend, ph, 0);
                    cg_op(b, OP_(MAD), lend, lend, C(0.5f), C(0.32f));
                    cg_op(b, OP_(FRACT), ly, ly, 0, 0);
                    int txt = band(b, ly, 0.3f, 0.62f, cg2(b, OP_(MUL), aa, C(22.0f / 0.43f)));
                    int e = cg2(b, OP_(ADD), lend, C(0.02f));
                    cg_op(b, OP_(SSTEP), e, e, lend, px);
                    cgi2(b, OP_(MUL), txt, e);
                    cg_f(b, e);
                    e = band(b, px, 0.16f, 0.9f, pe);
                    cgi2(b, OP_(MUL), txt, e);
                    cg_f(b, e);
                    e = band(b, pyb, 0.12f, 0.62f, pe);
                    cgi2(b, OP_(MUL), txt, e);
                    cg_op(b, OP_(SSTEP), e, C(0.012f), C(0.004f), aa);
                    cgi2(b, OP_(MUL), txt, e);
                    cgi2(b, OP_(MUL), txt, paper);
                    cgi2(b, OP_(MUL), txt, C(0.55f));
                    c_mix(b, c, 0.25f, 0.25f, 0.32f, txt);
                    SCOPE_END
                }
                {
                    SCOPE_BEGIN
                    int pinx = cg2(b, OP_(SUB), px, C(0.49f)), piny = cg2(b, OP_(SUB), pyb, C(0.8f));
                    int pin = cg2(b, OP_(LEN2), pinx, piny);
                    cg_op(b, OP_(SSTEP), pin, C(0.06f), C(0.035f), pin);
                    cgi2(b, OP_(MUL), pin, on);
                    c_mix(b, c, 0.85f, 0.15f, 0.18f, pin);
                    SCOPE_END
                }
                SCOPE_END
            }
            SCOPE_END
        }
        /* hydrant cabinet with its red lamp in some classroom spans */
        {
            int hb = cg2(b, OP_(HASH2), mid, C(33.0f));
            cg_op(b, OP_(LT), hb, hb, C(0.5f), 0);
            int box = rect(b, mu, y, 1.5f, 1.85f, 0.25f, 0.98f, aa);
            cgi2(b, OP_(MUL), box, hb);
            int inner = rect(b, mu, y, 1.53f, 1.82f, 0.28f, 0.95f, aa);
            c_mix(b, c, 0.55f, 0.10f, 0.11f, box);
            int lip = cg2(b, OP_(SUB), box, cg2(b, OP_(MUL), inner, hb));
            c_mix(b, c, 0.30f, 0.06f, 0.08f, lip);
            int lx = cg2(b, OP_(SUB), mu, C(1.675f)), ly = cg2(b, OP_(SUB), y, C(1.22f));
            int lr = cg2(b, OP_(LEN2), lx, ly);
            int lamp = cg3(b, OP_(SSTEP), cg2(b, OP_(ADD), aa, C(0.065f)), C(0.065f), lr);
            cgi2(b, OP_(MUL), lamp, hb);
            int glow = cg2(b, OP_(MUL), lr, C(-14.0f));
            cg_op(b, OP_(EXP), glow, glow, 0, 0);
            cgi2(b, OP_(MUL), glow, hb);
            c_mix(b, c, 0.9f, 0.2f, 0.2f, lamp);
            V3 e = v3mov(b, v3c(b, 0, 0, 0));
            c_addk(b, e, 2.6f, 0.30f, 0.22f, lamp);
            c_addk(b, e, 0.5f, 0.05f, 0.05f, glow);
            c_sel(b, emis, isl, e);
            v3free(b, e);
            FREE(hb, box, inner, lip, lx, ly, lr, lamp, glow);
        }
        /* grime gathers near the floor */
        int gr = cg3(b, OP_(SSTEP), C(0.0f), C(0.5f), y);
        cg_op(b, OP_(MAD), gr, gr, C(0.18f), C(0.82f));
        c_mul(b, c, gr);
        c_sel(b, alb, isl, c);
        v3free(b, c);
        cg_op(b, OP_(SEL), ndl, isl, C(0.86f), ndl);
        int a = cg3(b, OP_(SSTEP), C(0.0f), C(0.4f), y);
        cg_op(b, OP_(MAD), a, a, C(0.45f), C(0.55f));
        int a2 = cg2(b, OP_(SUB), C(CH), y);
        cg_op(b, OP_(SSTEP), a2, C(0.0f), C(0.4f), a2);
        cg_op(b, OP_(MAD), a2, a2, C(0.25f), C(0.75f));
        cgi2(b, OP_(MUL), a, a2);
        cg_op(b, OP_(SEL), ao, isl, a, ao);
        FREE(mu, mid, gr, a, a2);
        b1u_pb_place(b, sk);
        SCOPE_END
    }
    DBG("c-right");
    /* --- right wall: window bays to the low sun, curtains, sill, pillars --- */
    {
        SCOPE_BEGIN
        int sk = b1u_pb_label(b);
        b1u_pb_jmp(b, OP_(JNONE), isr, sk);
        int glass, frame, curt;
        int tx = win_tx(P, p.z, p.y, aa, &glass, &frame, &curt);
        cg_f(b, tx);
        /* emission first: the outside through the glass */
        {
            SCOPE_BEGIN
            V3 o = v3r(b);
            c_set(b, o, 0, 0, 0);
            int sk2 = b1u_pb_label(b);
            b1u_pb_jmp(b, OP_(JNONE), glass, sk2);
            outside_view(P, p, rd, o, is_reflection, 0);
            b1u_pb_place(b, sk2);
            c_mul(b, o, glass);
            c_sel(b, emis, isr, o);
            SCOPE_END
        }
        V3 c = v3mov(b, K3(b, P->cp.window_wall));
        {
            SCOPE_BEGIN
            int n = cg3(b, OP_(FBM2), cg2(b, OP_(MUL), p.z, C(2.5f)), cg2(b, OP_(MUL), p.y, C(2.5f)), C(4.0f));
            cg_op(b, OP_(MAD), n, n, C(0.10f), C(1.0f));
            c_mul(b, c, n);
            /* the low wall under the glass faces away from the sun: deep blue shadow */
            int m = cg2(b, OP_(ADD), C(WIN_LO), aa);
            cg_op(b, OP_(SSTEP), m, m, C(WIN_LO), p.y);
            c_mix(b, c, P->cp.wainscot[0] * 0.45f, P->cp.wainscot[1] * 0.45f, P->cp.wainscot[2] * 0.5f, m);
            cg_f(b, m);
            m = band(b, p.y, -1.0f, 0.1f, aa);
            c_mix(b, c, 0.20f, 0.20f, 0.27f, m);
            SCOPE_END
        }
        c_mix(b, c, 0.66f, 0.68f, 0.75f, frame);
        cg_f(b, frame);
        /* curtains: pleated, translucent, glowing with the sun behind them */
        {
            SCOPE_BEGIN
            int zl = cg2(b, OP_(MUL), p.z, C(1.0f / BAY));
            cg_op(b, OP_(FRACT), zl, zl, 0, 0);
            int wob = cg3(b, OP_(MAD), p.y, C(1.3f), cg_u(PU_WIND));
            cg_op(b, OP_(SIN), wob, wob, 0, 0);
            cgi2(b, OP_(MUL), wob, C(0.9f));
            cg_op(b, OP_(MAD), zl, zl, C(BAY * 46.0f), wob);
            cg_op(b, OP_(SIN), zl, zl, 0, 0);
            cg_op(b, OP_(MAD), zl, zl, C(0.22f), C(0.78f)); /* pleat shading */
            V3 cc = v3mov(b, K3(b, P->cp.curtain));
            c_mul(b, cc, zl);
            c_mixv(b, c, cc, curt);
            v3free(b, cc);
            int cg = cg2(b, OP_(MUL), curt, zl);
            cg_op(b, OP_(SSTEP), wob, C(0.7f), C(2.2f), p.y);
            cgi2(b, OP_(MUL), cg, wob);
            cg_op(b, OP_(MUL), wob, curt, C(0.25f), 0);
            cg_op(b, OP_(MAD), cg, cg, C(0.35f), wob);
            cgi2(b, OP_(MUL), cg, isr);
            c_addk(b, emis, 1.0f, 0.62f, 0.40f, cg);
            SCOPE_END
        }
        int nglass = cg2(b, OP_(SUB), C(1.0f), glass);
        c_mul(b, c, nglass);
        c_sel(b, alb, isr, c);
        v3free(b, c);
        cg_op(b, OP_(SEL), ndl, isr, C(0.0f), ndl);
        int a = cg3(b, OP_(SSTEP), C(0.0f), C(0.4f), p.y);
        cg_op(b, OP_(MAD), a, a, C(0.45f), C(0.55f));
        cg_op(b, OP_(SEL), ao, isr, a, ao);
        FREE(glass, curt, nglass, a);
        b1u_pb_place(b, sk);
        SCOPE_END
    }
    DBG("c-end");
    /* --- the end of the hall: a wall with a tall window full of the evening's light --- */
    {
        SCOPE_BEGIN
        int sk = b1u_pb_label(b);
        b1u_pb_jmp(b, OP_(JNONE), ise, sk);
        V3 c = v3mov(b, K3(b, P->cp.wall));
        int ax = cg1(b, OP_(ABS), p.x);
        int win = rect(b, ax, p.y, -1.0f, 1.55f, 0.35f, 2.65f, aa);
        /* glazed double doors between glass side panels: mullions every 0.775 m, a transom
         * and the doors' push rail; members broad enough to read twenty metres off */
        int mx = cg2(b, OP_(MUL), ax, C(1.0f / 0.775f));
        cg_op(b, OP_(FRACT), mx, mx, 0, 0);
        int dm = cg2(b, OP_(SUB), C(1.0f), mx);
        cgi2(b, OP_(MIN), dm, mx);
        cgi2(b, OP_(MUL), dm, C(0.775f));
        int bar = cg3(b, OP_(SSTEP), cg2(b, OP_(ADD), aa, C(0.05f)), C(0.05f), dm);
        int ty = cg2(b, OP_(SUB), p.y, C(2.05f));
        cg_op(b, OP_(ABS), ty, ty, 0, 0);
        int tb = cg3(b, OP_(SSTEP), cg2(b, OP_(ADD), aa, C(0.045f)), C(0.045f), ty);
        cgi2(b, OP_(MAX), bar, tb);
        cg_op(b, OP_(SUB), ty, p.y, C(1.0f), 0);
        cg_op(b, OP_(ABS), ty, ty, 0, 0);
        cg_op(b, OP_(SSTEP), tb, cg2(b, OP_(ADD), aa, C(0.035f)), C(0.035f), ty);
        cgi2(b, OP_(MAX), bar, tb);
        int fr = cg2(b, OP_(MUL), win, bar);
        int glass = cg2(b, OP_(SUB), win, fr);
        c_mix(b, c, 0.30f, 0.30f, 0.36f, fr);
        c_mix(b, c, 0.0f, 0.0f, 0.0f, glass);
        c_sel(b, alb, ise, c);
        v3free(b, c);
        /* the glass glows, brighter toward the top where the sky is, but not to white: the
         * doors stay readable against it */
        int up = cg3(b, OP_(SSTEP), C(0.35f), C(2.65f), p.y);
        cg_op(b, OP_(MAD), up, up, C(0.35f), C(0.85f));
        cgi2(b, OP_(MUL), glass, up);
        V3 e = v3mov(b, v3c(b, 0, 0, 0));
        c_addk(b, e, 0.72f, 0.68f, 0.76f, glass);
        c_sel(b, emis, ise, e);
        v3free(b, e);
        FREE(ax, win, mx, dm, bar, ty, tb, fr, glass, up);
        b1u_pb_place(b, sk);
        SCOPE_END
    }
    DBG("c-light");
    /* --- lighting: cool fill + warm bounce off the sunlit floor + sun through the bays --- */
    int sv = sun_vis(P, p, aa);
    cgi2(b, OP_(MUL), sv, ndl);
    int bnc = cg3(b, OP_(SSTEP), C(2.6f), C(0.0f), p.y);
    cg_op(b, OP_(MAD), bnc, isc, C(0.5f), bnc);
    cgi2(b, OP_(MUL), bnc, cg3(b, OP_(SSTEP), C(-2.6f), C(1.5f), p.x));
    cg_op(b, OP_(MUL), bnc, bnc, cg1(b, OP_(NOT), isf), 0);
    const cparams *cp = &P->cp;
    V3 lt = {cg2(b, OP_(MUL), ao, C(cp->ambient[0])), cg2(b, OP_(MUL), ao, C(cp->ambient[1])), cg2(b, OP_(MUL), ao, C(cp->ambient[2]))};
    c_addk(b, lt, cp->bounce[0], cp->bounce[1], cp->bounce[2], bnc);
    c_addk(b, lt, cp->sun[0], cp->sun[1], cp->sun[2], sv);
    V3 c = v3mul(b, alb, lt);
    cgi2(b, OP_(ADD), c.x, emis.x);
    cgi2(b, OP_(ADD), c.y, emis.y);
    cgi2(b, OP_(ADD), c.z, emis.z);
    v3free(b, lt); v3free(b, alb); v3free(b, emis);
    FREE(sv, bnc, ndl, ao, isc, isl, isr, ise);
    /* far haze: the end of the hall dissolves into warm glare */
    {
        int hz = cg2(b, OP_(MUL), dist, C(-P->cp.haze[3]));
        cg_op(b, OP_(EXP), hz, hz, 0, 0);
        cg_op(b, OP_(SUB), hz, C(1.0f), hz, 0);
        c_mix(b, c, P->cp.haze[0], P->cp.haze[1], P->cp.haze[2], hz);
        cg_f(b, hz);
    }
    if (!is_reflection) {
        DBG("c-shafts");
        /* volumetric shafts: integrate window transmission along the view ray */
        int px = cg1(b, OP_(ATTR), B1U_ATTR_X), py = cg1(b, OP_(ATTR), B1U_ATTR_Y);
        int jit = cg3(b, OP_(HASH3), px, py, cg_u(B1U_U_FRAME));
        FREE(px, py);
        {
            SCOPE_BEGIN
            const int N = 14;
            /* the beams near the windows, not summed down the whole hall: looking along it
             * they would pile up into a white glare where the reference shows the far doors */
            int tm = cg2(b, OP_(MIN), t, C(9.0f));
            int dt = cg2(b, OP_(MUL), tm, C(1.0f / N));
            int acc = cg1(b, OP_(MOV), C(0.0f));
            int s = cg_r(b);
            V3 q = v3r(b);
            int k = cg_r(b), wz = cg_r(b), wy = cg_r(b);
            int sa = C(0.03f);
            for (int i = 0; i < N; i++) {
                cg_op(b, OP_(ADD), s, jit, C((float)i), 0);
                cgi2(b, OP_(MUL), s, dt);
                cg_op(b, OP_(MAD), q.x, rd.x, s, ro.x);
                cg_op(b, OP_(MAD), q.y, rd.y, s, ro.y);
                cg_op(b, OP_(MAD), q.z, rd.z, s, ro.z);
                cg_op(b, OP_(SUB), k, C(CW), q.x, 0);
                cg_op(b, OP_(MAD), wz, k, C(SUNDZ), q.z);
                cg_op(b, OP_(MAD), wy, k, C(SUNDY), q.y);
                int a = win_tx(P, wz, wy, sa, NULL, NULL, NULL);
                cgi2(b, OP_(ADD), acc, a);
                cg_f(b, a);
            }
            int rl = cg3(b, OP_(LEN3), rd.x, rd.y, rd.z);
            cgi2(b, OP_(MUL), acc, dt);
            cgi2(b, OP_(MUL), acc, rl);
            cgi2(b, OP_(MUL), acc, C(P->cp.shaft[3]));
            c_addk(b, c, P->cp.shaft[0], P->cp.shaft[1], P->cp.shaft[2], acc);
            SCOPE_END
        }
        {
            SCOPE_BEGIN
            /* dust motes on four depth slices, lit only inside the shafts */
            const float sl[4] = {1.4f, 2.2f, 3.3f, 4.9f};
            for (int i = 0; i < 4; i++) {
                SCOPE_BEGIN
                int sp = cg2(b, OP_(DIV), C(sl[i]), rd.z);
                int vis = cg2(b, OP_(LT), sp, t);
                V3 qq = v3mad(b, rd, sp, ro);
                int dr = cg2(b, OP_(MUL), cg_u(B1U_U_TIME), C(0.05f + 0.013f * i));
                cg_op(b, OP_(SIN), dr, dr, 0, 0);
                cg_op(b, OP_(MAD), qq.y, dr, C(0.12f), qq.y);
                int up = cg2(b, OP_(MUL), cg_u(B1U_U_TIME), C(0.02f));
                cgi2(b, OP_(ADD), qq.x, up);
                int cx = cg3(b, OP_(MAD), qq.x, C(1.0f / 0.075f), C(17.0f * i));
                int cy = cg2(b, OP_(MUL), qq.y, C(1.0f / 0.075f));
                int h = cg2(b, OP_(HASH2), cx, cy);
                int h2 = cg2(b, OP_(HASH2), cy, cx);
                cg_op(b, OP_(FRACT), cx, cx, 0, 0);
                cg_op(b, OP_(FRACT), cy, cy, 0, 0);
                cg_op(b, OP_(SUB), cx, cx, cg3(b, OP_(MAD), h2, C(0.4f), C(0.3f)), 0);
                cg_op(b, OP_(SUB), cy, cy, cg3(b, OP_(MAD), h, C(0.4f), C(0.3f)), 0);
                int mote = cg2(b, OP_(LEN2), cx, cy);
                cg_op(b, OP_(SSTEP), mote, C(0.2f), C(0.04f), mote);
                cg_op(b, OP_(GT), h, h, C(0.955f), 0);
                cgi2(b, OP_(MUL), mote, h);
                cgi2(b, OP_(MUL), mote, vis);
                FREE(cx, cy, h, h2, vis, dr, up, sp);
                int lv = sun_vis(P, qq, C(0.01f));
                cgi2(b, OP_(MUL), mote, lv);
                cgi2(b, OP_(MUL), mote, C(P->cp.motes));
                c_addk(b, c, 1.0f, 0.82f, 0.58f, mote);
                SCOPE_END
            }
            SCOPE_END
        }
        cg_f(b, jit);
    }
    FREE(t, dist, aa);
    if (!is_reflection) {
        DBG("c-refl");
        /* polished boards: reflect the hall itself (one bounce), Fresnel x wax gloss, the
         * reflected ray jittered vertically for the soft smear of a waxed floor. The colour
         * so far is spilled to its planes so the bounce gets the whole register file. */
        int fr = cg2(b, OP_(DIV), cg1(b, OP_(NEG), rd.y), cg3(b, OP_(LEN3), rd.x, rd.y, rd.z));
        cg_op(b, OP_(SUB), fr, C(1.0f), fr, 0);
        cg_op(b, OP_(POW), fr, fr, C(4.0f), 0);
        /* vinyl tiles mirror the hall even looking straight down; wax only at grazing angles */
        if (P->cp.floor_tile >= 0.5f)
            cg_op(b, OP_(MAD), fr, fr, C(0.5f), C(0.34f));
        else
            cg_op(b, OP_(MAD), fr, fr, C(0.6f), C(0.10f));
        cgi2(b, OP_(MUL), fr, gloss);
        cgi2(b, OP_(MUL), fr, C(P->cp.gloss));
        cg_op(b, OP_(SAT), fr, fr, 0, 0);
        cgi2(b, OP_(MUL), fr, isf);
        cg_op(b, OP_(STP), 4, c.x, 0, 0);
        cg_op(b, OP_(STP), 5, c.y, 0, 0);
        cg_op(b, OP_(STP), 6, c.z, 0, 0);
        v3free(b, c);
        {
            int px = cg1(b, OP_(ATTR), B1U_ATTR_X), py = cg1(b, OP_(ATTR), B1U_ATTR_Y);
            int j = cg2(b, OP_(HASH2), px, py);
            /* waxed boards smear the reflection; vinyl tiles mirror it almost sharp */
            float jw = P->cp.floor_tile >= 0.5f ? 0.03f : 0.10f;
            cg_op(b, OP_(MAD), j, j, C(jw), C(1.0f - jw * 0.5f));
            cg_op(b, OP_(MAX), p.y, p.y, C(0.001f), 0);
            cg_op(b, OP_(NEG), rd.y, rd.y, 0, 0);
            cgi2(b, OP_(MUL), rd.y, j);
            FREE(px, py, j);
        }
        c_set(b, out, 0, 0, 0);
        int skr = b1u_pb_label(b);
        b1u_pb_jmp(b, OP_(JNONE), isf, skr);
        FREE(isf);
        gen_corridor_shade(P, p, rd, out, gloss, 1);
        b1u_pb_place(b, skr);
        c = (V3){cg1(b, OP_(LDP), 4), cg1(b, OP_(LDP), 5), cg1(b, OP_(LDP), 6)};
        /* painted the way hall floors are painted: what is brighter than the floor shows in
         * it (the windows, the lights), what is darker only shades it a little */
        cg_op(b, OP_(MAX), rd.x, c.x, out.x, 0);
        cg_op(b, OP_(MIX), out.x, rd.x, out.x, C(FLOOR_MIRROR));
        cg_op(b, OP_(MAX), rd.x, c.y, out.y, 0);
        cg_op(b, OP_(MIX), out.y, rd.x, out.y, C(FLOOR_MIRROR));
        cg_op(b, OP_(MAX), rd.x, c.z, out.z, 0);
        cg_op(b, OP_(MIX), out.z, rd.x, out.z, C(FLOOR_MIRROR));
        c_mixv(b, c, out, fr);
        cg_f(b, fr);
        v3set(b, out, c);
        v3free(b, c); v3free(b, p);
        cg_f(b, gloss);
        return;
    }
    v3set(b, out, c);
    v3free(b, c); v3free(b, p);
    FREE(isf, gloss);
}

/* ------------------------------------------------------------------ post pass */

static void gen_post(pctx *P, int letterbox) {
    b1u_pb *b = P->b;
    const palette *pl = &P->pal;
    int u = cg1(b, OP_(ATTR), B1U_ATTR_U), v = cg1(b, OP_(ATTR), B1U_ATTR_V);
    /* chromatic fringe grows toward the frame edge */
    int du = cg2(b, OP_(SUB), u, C(0.5f)), dv = cg2(b, OP_(SUB), v, C(0.5f));
    const postp *pp = &P->pp;
    int ur = cg3(b, OP_(MAD), du, C(1.0f + pp->fringe), C(0.5f)), vr = cg3(b, OP_(MAD), dv, C(1.0f + pp->fringe), C(0.5f));
    int ub = cg3(b, OP_(MAD), du, C(1.0f - pp->fringe), C(0.5f)), vb = cg3(b, OP_(MAD), dv, C(1.0f - pp->fringe), C(0.5f));
    V3 c = {cg3(b, OP_(SAMPLE), 4, ur, vr), cg1(b, OP_(LDP), 5), cg3(b, OP_(SAMPLE), 6, ub, vb)};
    FREE(ur, vr, ub, vb);
    /* bloom: bright neighbours at three radii */
    {
        V3 acc = v3mov(b, v3c(b, 0, 0, 0));
        const int taps[12][2] = {{3, 0}, {-3, 0}, {0, 3}, {0, -3}, {6, 6}, {-6, 6}, {6, -6}, {-6, -6}, {12, 0}, {-12, 0}, {0, 12}, {0, -12}};
        for (int i = 0; i < 12; i++) {
            int l = cg_r(b);
            cg_op(b, OP_(LDN), l, 9, taps[i][0] & 0xFFFF, taps[i][1] & 0xFFFF);
            int w = cg3(b, OP_(SSTEP), C(0.78f), C(1.25f), l);
            int planes[3] = {4, 5, 6}, ch[3] = {acc.x, acc.y, acc.z};
            for (int k = 0; k < 3; k++) {
                int s = cg_r(b);
                cg_op(b, OP_(LDN), s, planes[k], taps[i][0] & 0xFFFF, taps[i][1] & 0xFFFF);
                cg_op(b, OP_(MAD), ch[k], s, w, ch[k]);
                cg_f(b, s);
            }
            FREE(l, w);
        }
        int k = C(pp->bloom);
        cg_op(b, OP_(MAD), c.x, acc.x, k, c.x);
        cg_op(b, OP_(MAD), c.y, acc.y, k, c.y);
        cg_op(b, OP_(MAD), c.z, acc.z, k, c.z);
        v3free(b, acc);
    }
    /* grading: soft shoulder, split toning (cool shadows, warm highlights), saturation */
    int lum = cg2(b, OP_(MUL), c.x, C(0.3f));
    cg_op(b, OP_(MAD), lum, c.y, C(0.59f), lum);
    cg_op(b, OP_(MAD), lum, c.z, C(0.11f), lum);
    {
        int ch[3] = {c.x, c.y, c.z};
        for (int k = 0; k < 3; k++) {
            int x = ch[k];
            /* x / (1 + 0.35 x) shoulder, renormalised */
            int d = cg3(b, OP_(MAD), x, C(0.35f), C(1.0f));
            cg_op(b, OP_(DIV), x, x, d, 0);
            cg_op(b, OP_(MUL), x, x, C(1.3f * pl->exposure), 0);
            cg_f(b, d);
        }
        int sh = cg3(b, OP_(SSTEP), C(0.45f), C(0.0f), lum);
        int hi = cg3(b, OP_(SSTEP), C(0.55f), C(1.1f), lum);
        cgi2(b, OP_(MUL), sh, C(0.18f));
        cgi2(b, OP_(MUL), hi, C(0.12f));
        cg_op(b, OP_(MIX), c.x, c.x, C(pl->lo_tint[0] + 0.05f), sh);
        cg_op(b, OP_(MIX), c.y, c.y, C(pl->lo_tint[1] + 0.05f), sh);
        cg_op(b, OP_(MIX), c.z, c.z, C(pl->lo_tint[2] + 0.05f), sh);
        cg_op(b, OP_(MIX), c.x, c.x, C(pl->hi_tint[0]), hi);
        cg_op(b, OP_(MIX), c.y, c.y, C(pl->hi_tint[1]), hi);
        cg_op(b, OP_(MIX), c.z, c.z, C(pl->hi_tint[2]), hi);
        int l2 = cg2(b, OP_(MUL), c.x, C(0.3f));
        cg_op(b, OP_(MAD), l2, c.y, C(0.59f), l2);
        cg_op(b, OP_(MAD), l2, c.z, C(0.11f), l2);
        int sat = C(pp->saturation);
        cg_op(b, OP_(MIX), c.x, l2, c.x, sat);
        cg_op(b, OP_(MIX), c.y, l2, c.y, sat);
        cg_op(b, OP_(MIX), c.z, l2, c.z, sat);
        FREE(sh, hi, l2);
    }
    /* screen-tone halftone (rotated dot grid, ~3.2 px period) — the print texture of the refs */
    {
        int px = cg1(b, OP_(ATTR), B1U_ATTR_X), py = cg1(b, OP_(ATTR), B1U_ATTR_Y);
        int rx = cg2(b, OP_(ADD), px, py), ry = cg2(b, OP_(SUB), px, py);
        cgi2(b, OP_(MUL), rx, C(0.7071f / 3.2f));
        cgi2(b, OP_(MUL), ry, C(0.7071f / 3.2f));
        cg_op(b, OP_(FRACT), rx, rx, 0, 0);
        cg_op(b, OP_(FRACT), ry, ry, 0, 0);
        cg_op(b, OP_(SUB), rx, rx, C(0.5f), 0);
        cg_op(b, OP_(SUB), ry, ry, C(0.5f), 0);
        int d = cg2(b, OP_(LEN2), rx, ry);
        int inv = cg2(b, OP_(SUB), C(1.0f), lum);
        cg_op(b, OP_(SAT), inv, inv, 0, 0);
        int rad = cg1(b, OP_(SQRT), inv);
        cgi2(b, OP_(MUL), rad, C(0.42f));
        int dot = cg3(b, OP_(SSTEP), rad, cg2(b, OP_(SUB), rad, C(0.12f)), d);
        /* the screen is at the output's pixel scale (as the references' is). In a small frame a
         * pixel-scale screen is no longer fine texture but a coarse pattern over the picture, and
         * a synthesiser matching patches of it matches the screen, not the scene: it fades out
         * below ~480 lines and is gone at 240 */
        int hs = cg3(b, OP_(SSTEP), C(240.0f), C(480.0f), cg_u(B1U_U_HEIGHT));
        cgi2(b, OP_(MUL), hs, C(-pp->halftone));
        if (P->s->nfigures > 0) {
            /* the characters are clean cels: the screen tone is the background's print texture */
            int sm = cg1(b, OP_(LDP), B1U_PL_SUBJECT);
            cg_op(b, OP_(MAD), sm, sm, C(-0.9f), C(1.0f));
            cgi2(b, OP_(MUL), hs, sm);
            cg_f(b, sm);
        }
        cg_op(b, OP_(MAD), dot, dot, hs, C(1.0f));
        cg_f(b, hs);
        cgi2(b, OP_(MUL), c.x, dot); cgi2(b, OP_(MUL), c.y, dot); cgi2(b, OP_(MUL), c.z, dot);
        /* paper / film grain */
        int g = cg3(b, OP_(HASH3), px, py, cg_u(B1U_U_FRAME));
        cg_op(b, OP_(MAD), g, g, C(pp->grain), C(-0.5f * pp->grain));
        int pg = cg3(b, OP_(FBM2), cg2(b, OP_(MUL), px, C(0.35f)), cg2(b, OP_(MUL), py, C(0.35f)), C(2.0f));
        cg_op(b, OP_(MAD), g, pg, C(0.035f), g);
        cgi2(b, OP_(ADD), c.x, g); cgi2(b, OP_(ADD), c.y, g); cgi2(b, OP_(ADD), c.z, g);
        FREE(rx, ry, d, inv, rad, dot, g, pg);
        /* letterbox */
        if (letterbox) {
            int top = cg2(b, OP_(LT), v, C(0.03f));
            int bot = cg2(b, OP_(GT), v, C(0.985f));
            cgi2(b, OP_(OR), top, bot);
            int k = cg1(b, OP_(NOT), top);
            cgi2(b, OP_(MUL), c.x, k); cgi2(b, OP_(MUL), c.y, k); cgi2(b, OP_(MUL), c.z, k);
            FREE(top, bot, k);
        }
        FREE(px, py);
    }
    /* vignette */
    int r2 = cg2(b, OP_(MUL), du, du);
    cg_op(b, OP_(MAD), r2, dv, dv, r2);
    int vg = cg3(b, OP_(MAD), r2, C(-pp->vignette), C(1.0f));
    cgi2(b, OP_(MUL), c.x, vg); cgi2(b, OP_(MUL), c.y, vg); cgi2(b, OP_(MUL), c.z, vg);
    cg_op(b, OP_(SAT), c.x, c.x, 0, 0);
    cg_op(b, OP_(SAT), c.y, c.y, 0, 0);
    cg_op(b, OP_(SAT), c.z, c.z, 0, 0);
    cg_op(b, OP_(STP), 0, c.x, 0, 0);
    cg_op(b, OP_(STP), 1, c.y, 0, 0);
    cg_op(b, OP_(STP), 2, c.z, 0, 0);
    v3free(b, c);
    FREE(u, v, du, dv, lum, r2, vg);
}

/* ------------------------------------------------------------------ entry points */

/* ------------------------------------------------------------------ parameter registry */

typedef struct { const char *name; int n; float *v; } pspec;

/* every tunable number of the template, by stable name; order is the export order */
static int param_specs(pctx *P, pspec *o) {
    int k = 0;
    palette *p = &P->pal;
    cparams *c = &P->cp;
    postp *q = &P->pp;
#define PS(nm, ptr, cnt) (o[k].name = (nm), o[k].v = (ptr), o[k].n = (cnt), k++)
    if (P->s->paint_tmpl == B1U_PT_CORRIDOR) {
        PS("corr.sun", c->sun, 3); PS("corr.sun_slope", c->sun_slope, 2); PS("corr.ambient", c->ambient, 3);
        PS("corr.bounce", c->bounce, 3); PS("corr.wall", c->wall, 3); PS("corr.wainscot", c->wainscot, 3);
        PS("corr.window_wall", c->window_wall, 3); PS("corr.floor_a", c->floor_a, 3); PS("corr.floor_b", c->floor_b, 3);
        PS("corr.floor_gloss", &c->gloss, 1); PS("corr.door", c->door, 3); PS("corr.curtain", c->curtain, 3);
        PS("corr.sky_horizon", c->sky_hor, 3); PS("corr.sky_zenith", c->sky_top, 3); PS("corr.tree", c->tree, 3);
        PS("corr.tree_rim", c->tree_rim, 3); PS("corr.shaft", c->shaft, 4); PS("corr.haze", c->haze, 4);
        PS("corr.motes", &c->motes, 1); PS("corr.floor_tile", &c->floor_tile, 1); PS("corr.tile", c->tile, 3);
        PS("corr.left_glass", &c->left_glass, 1);
    } else {
        PS("pal.sky_top", p->sky_top, 3); PS("pal.sky_horizon", p->sky_hor, 3); PS("pal.sun", p->sun, 3);
        PS("pal.ambient", p->amb, 3); PS("pal.shadow", p->shadow, 3); PS("pal.haze", p->haze, 3);
        PS("pal.leaf_dark", p->leaf_dark, 3); PS("pal.leaf_mid", p->leaf_mid, 3); PS("pal.leaf_hi", p->leaf_hi, 3);
        PS("pal.leaf_far", p->leaf_far, 3); PS("pal.grass_dark", p->grass_dark, 3); PS("pal.grass_mid", p->grass_mid, 3);
        PS("pal.grass_hi", p->grass_hi, 3); PS("pal.stone", p->stone, 3); PS("pal.stone_dark", p->stone_dark, 3);
        PS("pal.moss", p->moss, 3); PS("pal.bark", p->bark, 3); PS("pal.bark_dark", p->bark_dark, 3);
        PS("pal.soil", p->soil, 3); PS("pal.flower0", p->flowers[0], 3); PS("pal.flower1", p->flowers[1], 3);
        PS("pal.flower2", p->flowers[2], 3); PS("pal.flower3", p->flowers[3], 3); PS("pal.leaf_light", &p->leaf_light, 1);
    }
    PS("post.exposure", &p->exposure, 1); PS("post.hi_tint", p->hi_tint, 3); PS("post.lo_tint", p->lo_tint, 3);
    PS("post.bloom", &q->bloom, 1); PS("post.saturation", &q->saturation, 1); PS("post.grain", &q->grain, 1);
    PS("post.halftone", &q->halftone, 1); PS("post.vignette", &q->vignette, 1); PS("post.fringe", &q->fringe, 1);
    PS("post.letterbox", &q->letterbox, 1);
#undef PS
    return k;
}
#define MAX_SPECS 64

/* template defaults, then the scene's named overrides */
static void paint_setup(pctx *P, const b1u_scene *s) {
    memset(P, 0, sizeof *P);
    P->s = s;
    P->seed = s->seed;
    make_palette(&P->pal, s, s->seed);
    P->pp = (postp){0.06f, 1.12f, 0.045f, 0.07f, 0.55f, 0.0025f, 0.0f};
    if (s->paint_tmpl == B1U_PT_CORRIDOR) {
        P->pal.exposure = 1.3650f;
        s3(P->pal.hi_tint, 1.000f, 0.860f, 0.800f);
        s3(P->pal.lo_tint, 0.100f, 0.180f, 0.520f);
        P->pp.bloom = 0.04f;
        cparams *c = &P->cp;
        s3(c->sun, 1.100f, 0.585f, 0.323f);
        c->sun_slope[0] = 0.27f;
        c->sun_slope[1] = 0.58f;
        s3(c->ambient, 0.070f, 0.270f, 0.670f);
        s3(c->bounce, 0.178f, 0.133f, 0.186f);
        s3(c->wall, 0.783f, 0.735f, 0.669f);
        s3(c->wainscot, 0.417f, 0.493f, 0.587f);
        s3(c->window_wall, 2.074f, 1.968f, 1.863f);
        s3(c->floor_a, 0.480f, 0.310f, 0.260f);
        s3(c->floor_b, 0.680f, 0.470f, 0.360f);
        s3(c->door, 0.500f, 0.350f, 0.250f);
        s3(c->curtain, 0.97f, 0.91f, 0.80f);
        s3(c->sky_hor, 0.672f, 0.405f, 0.481f);
        s3(c->sky_top, 0.460f, 0.420f, 0.800f);
        s3(c->tree, 0.050f, 0.090f, 0.230f);
        s3(c->tree_rim, 0.950f, 0.520f, 0.300f);
        c->shaft[0] = 0.807f; c->shaft[1] = 0.459f; c->shaft[2] = 0.264f; c->shaft[3] = 0.0450f;
        c->haze[0] = 0.866f; c->haze[1] = 0.684f; c->haze[2] = 0.677f; c->haze[3] = 0.0240f;
        c->motes = 0.9f;
        c->gloss = 1.690f;
        /* glossy vinyl tiles (1) or waxed boards (0) */
        c->floor_tile = 1.0f;
        c->left_glass = 1.0f;
        s3(c->tile, 0.346f, 0.451f, 0.629f);
        /* the corridor's finish, fitted to a painted reference (docs/EVAL.md, likeness) */
        P->pp.grain = 0.0585f;
        P->pp.halftone = 0.338f;
        P->pp.vignette = 0.9295f;
        P->pp.saturation = 0.8400f;
    } else if (P->pal.night == 0 && s->sky != B1U_SKY_SUNSET && s->sky != B1U_SKY_DAWN) {
        /* the day forest's finish, fitted to a painted reference (docs/EVAL.md, likeness) */
        P->pp.saturation = 1.4560f;
        P->pp.vignette = 1.2084f;
        /* the reference's screen-tone print texture (static per pixel; the grain, which moves
         * every frame, is left at the shared default so clips do not flicker). Fitted; it still
         * leaves less fine texture than the reference has (docs/EVAL.md) */
        P->pp.halftone = 0.338f;
        P->pp.bloom = 0.0780f;
    }
    pspec sp[MAX_SPECS];
    int n = param_specs(P, sp);
    for (int i = 0; i < n; i++) {
        const b1u_param *o = b1u_scene_param_find(s, sp[i].name);
        if (!o) continue;
        for (int k = 0; k < sp[i].n && k < o->n; k++) sp[i].v[k] = o->v[k];
    }
}

int b1u_paint_letterbox(const b1u_scene *s) {
    const b1u_param *o = b1u_scene_param_find(s, "post.letterbox");
    return o && o->n > 0 && o->v[0] > 0.5f;
}

int b1u_paint_params(const b1u_scene *s, b1u_param *out, int max) {
    pctx *P = b1u_xmalloc(sizeof *P);
    paint_setup(P, s);
    pspec sp[MAX_SPECS];
    int n = param_specs(P, sp), k = 0;
    for (int i = 0; i < n && k < max; i++, k++) {
        memset(&out[k], 0, sizeof out[k]);
        snprintf(out[k].name, sizeof out[k].name, "%s", sp[i].name);
        out[k].n = sp[i].n;
        for (int j = 0; j < sp[i].n; j++) out[k].v[j] = sp[i].v[j];
    }
    free(P);
    return k;
}

int b1u_paint_param_known(const b1u_scene *s, const char *name) {
    pctx *P = b1u_xmalloc(sizeof *P);
    paint_setup(P, s);
    pspec sp[MAX_SPECS];
    int n = param_specs(P, sp), r = 0;
    for (int i = 0; i < n; i++)
        if (!strcmp(sp[i].name, name)) r = sp[i].n;
    free(P);
    return r;
}

int b1u_compile_paint(const b1u_scene *s, b1u_program *out, char *err, size_t errn) {
    b1u_program_init(out);
    out->seed = s->seed;
    out->nplanes = s->paint_tmpl == B1U_PT_CORRIDOR && s->nfigures == 0 ? 14 : B1U_ENGINE_PLANES;
    b1u_pb pb;
    b1u_pb_init(&pb, out);
    pctx *Pp = b1u_xmalloc(sizeof *Pp);
    pctx P_;
    paint_setup(Pp, s);
    P_ = *Pp;
    free(Pp);
    pctx P = P_;
    P.b = &pb;
    if (s->paint_tmpl == B1U_PT_CORRIDOR) {
        gen_corridor(&P);
    } else {
        build_forest(&P);
        gen_forest(&P);
    }
    /* a fight's slashes go over the finished scene (the layers painted after the characters
     * would otherwise cover them where the world behind is far) */
    if (s->nfigures == 2 && s->fig_mode == 0)
        for (int f = 0; f < 2; f++)
            if (blade_held(s->figs[f].weapon)) {
                pb.regs_used = 0;
                gen_slash(&P, f);
            }
    b1u_pb_op(&pb, OP_(BARRIER), 0, 0, 0, 0);
    pb.regs_used = 0;
    gen_post(&P, P.pp.letterbox > 0.5f);
    b1u_pb_op(&pb, OP_(HALT), 0, 0, 0, 0);
    int rc = b1u_pb_finish(&pb);
    if (rc) snprintf(err, errn, "compile_paint: %s", pb.errmsg);
    b1u_pb_free(&pb);
    b1u_program_meta(out, "compiler", "b1u-paint/1");
    b1u_program_meta(out, "prompt", s->prompt);
    b1u_program_meta(out, "template", s->paint_tmpl == B1U_PT_CORRIDOR ? "corridor" : "forest");
    return rc;
}

/* project every joint and attachment point with the frame's camera for the drawn pass, and
 * record each figure's scale, depth, head turn and screen box */
static void project_figures(const b1u_scene *s, float *U) {
    float cx = U[B1U_U_CAMX], cy = U[B1U_U_CAMY], cz = U[B1U_U_CAMZ], fo = U[PU_FOCAL], hz = U[PU_HZ];
    for (int f = 0; f < s->nfigures && f < 2; f++) {
        float *O = &U[B1U_R3_FIG2D + f * B1U_FIG2D_SZ];
        float lo[2] = {1e9f, 1e9f}, hi[2] = {-1e9f, -1e9f};
        for (int i = 0; i < B1U_FIG2D_NPT; i++) {
            const float *w = i < 16 ? &U[B1U_R3_FIG + (f * B1U_FIG_JOINTS + i) * 3]
                                    : &U[B1U_R3_FIGPTS + f * B1U_R3_FIGPTS_SZ + (i - 16) * 3];
            float z = w[2] - cz;
            if (z < 0.2f) z = 0.2f;
            O[i * 2] = fo * (w[0] - cx) / z;
            O[i * 2 + 1] = fo * (w[1] - cy) / z + hz;
            for (int a = 0; a < 2; a++) {
                lo[a] = fminf(lo[a], O[i * 2 + a]);
                hi[a] = fmaxf(hi[a], O[i * 2 + a]);
            }
        }
        float zp = U[B1U_R3_FIG + (f * B1U_FIG_JOINTS) * 3 + 2] - cz;
        if (zp < 0.2f) zp = 0.2f;
        float k = fo / zp, m = 0.4f * k;
        float *X = &O[B1U_FIG2D_NPT * 2];
        X[0] = k;
        X[1] = zp;
        X[2] = U[B1U_R3_FIGPTS + f * B1U_R3_FIGPTS_SZ + B1U_FF_HEADFACE * 3]; /* head turn */
        X[3] = s->fig_mode == B1U_SOLO_TALK ? b1u_talk_mouth(s->seed, f, s->nfigures, U[B1U_U_TIME]) : 0.0f;
        X[4] = lo[0] - m;
        X[5] = hi[0] + m;
        X[6] = lo[1] - m;
        X[7] = hi[1] + m;
        X[8] = U[B1U_R3_FIGPTS + f * B1U_R3_FIGPTS_SZ + B1U_FF_HEADFACE * 3 + 2]; /* the face toward us (< 0) */
        X[9] = 0;
    }
}

/* A fight, staged for the painted camera: the choreography's exchange, turned so the pair
 * is seen from the side at three-quarters (the way anime frames a fight), centred at
 * (cx, 0, cz) - the camera follows the pair - and scaled to each character's height. */
static void stage_fight(const b1u_scene *s, float *U, float t, float cx, float cz) {
    b1u_choreo ch; /* planned as the audio plans it, so every contact sound lands on its hit */
    b1u_choreo_plan(&ch, s->seed, s->duration > 0 ? s->duration : 10.0f, s->music_energy / 3.0f, s->arena_center);
    for (int f = 0; f < 2; f++) ch.armed[f] = s->figs[f].weapon; /* the painter draws what they hold */
    float J[2][16][3], cen[3], th, pd;
    b1u_choreo_pose(&ch, t, J, cen, &th, &pd);
    float a = -th + 0.45f + 0.12f * sinf(t * 0.23f);
    float ca = cosf(a), sa = sinf(a);
    for (int f = 0; f < 2; f++) {
        float hs = s->figs[f].height > 0 ? s->figs[f].height / 1.75f : 1.0f;
        float gx = J[f][0][0], gz = J[f][0][2];
        for (int j = 0; j < 16; j++) {
            /* scale about the figure's ground point, then turn the pair about its centre */
            float x = gx + (J[f][j][0] - gx) * hs - cen[0], z = gz + (J[f][j][2] - gz) * hs - cen[2];
            float *o = &U[B1U_R3_FIG + (f * B1U_FIG_JOINTS + j) * 3];
            o[0] = cx + x * ca - z * sa;
            o[1] = J[f][j][1] * hs;
            o[2] = cz + x * sa + z * ca;
        }
    }
}

static int blade_held(int w) { return w > B1U_WPN_NONE && w != B1U_WPN_STAFF && w < B1U_WPN_COUNT; }

/* The slash: where each armed fighter's blade tip has been over the last eighth of a second,
 * on the screen of this frame's camera, and how fast it went (B1U_R3_TRAIL: 6 points from now
 * back, strength, width). The pair is staged at each earlier time about the same centre. */
static void slash_trails(const b1u_scene *s, float *U, float t, float cx, float cz) {
    for (int f = 0; f < 2; f++) U[B1U_R3_TRAIL + f * B1U_R3_TRAILSZ + 12] = 0;
    if (!(blade_held(s->figs[0].weapon) || blade_held(s->figs[1].weapon))) return;
    /* only a cut's swing leaves a slash (not its wind-up or its return): the trail starts no
     * earlier than the swing, and fades through the follow-through */
    float ts[2] = {t, t}, gain[2] = {0, 0}, et0[2] = {0, 0}, edur[2] = {1, 1};
    {
        b1u_choreo ch;
        b1u_choreo_plan(&ch, s->seed, s->duration > 0 ? s->duration : 10.0f, s->music_energy / 3.0f, s->arena_center);
        for (int i = 0; i < ch.nev; i++) {
            const b1u_cevent *e = &ch.ev[i];
            int cut = e->type <= B1U_ACT_UPPER || e->type == B1U_ACT_ELBOW;
            if (!cut || e->who > 1 || t < e->t0 || t > e->t0 + e->dur) continue;
            float s0 = e->t0 + 0.28f * e->dur, s1 = e->t0 + 0.58f * e->dur;
            if (t <= s0) continue;
            float g = 1.0f - b1u_smoothstep(s1, s1 + 0.14f * e->dur, t);
            if (e->type == B1U_ACT_JAB) g *= 0.6f; /* a thrust: a short straight streak */
            if (g > gain[e->who]) { gain[e->who] = g; ts[e->who] = s0; et0[e->who] = e->t0; edur[e->who] = e->dur; }
        }
    }
    float Uk[B1U_NUNIFORM], tip[2][B1U_R3_TRAILPTS][3];
    for (int f = 0; f < 2; f++) {
        if (!blade_held(s->figs[f].weapon) || gain[f] <= 0) continue;
        /* the whole swing so far, sampled evenly along its eased progress (the choreography's
         * cubic ease-in-out), so the points spread evenly along the arc */
        float xn = b1u_clampf(((t - et0[f]) / edur[f] - 0.28f) / 0.3f, 0.0f, 1.0f);
        float yn = xn < 0.5f ? 4 * xn * xn * xn : 1 - powf(-2 * xn + 2, 3) / 2;
        for (int k = 0; k < B1U_R3_TRAILPTS; k++) {
            float y = yn * (1.0f - (float)k / (B1U_R3_TRAILPTS - 1));
            float x = y < 0.5f ? cbrtf(y / 4) : 1 - cbrtf(2 * (1 - y)) / 2;
            float tk = k == 0 ? t : fmaxf(et0[f] + edur[f] * (0.28f + 0.3f * x), ts[f]);
            memcpy(Uk, U, sizeof Uk);
            stage_fight(s, Uk, tk, cx, cz);
            b1u_fig_build(s, Uk, tk);
            memcpy(tip[f][k], &Uk[B1U_R3_FIGPTS + f * B1U_R3_FIGPTS_SZ + B1U_FP_WPNT * 3], sizeof tip[f][k]);
        }
    }
    float ccx = U[B1U_U_CAMX], ccy = U[B1U_U_CAMY], ccz = U[B1U_U_CAMZ], fo = U[PU_FOCAL], hz = U[PU_HZ];
    for (int f = 0; f < 2; f++) {
        if (!blade_held(s->figs[f].weapon) || gain[f] <= 0) continue;
        float *T = &U[B1U_R3_TRAIL + f * B1U_R3_TRAILSZ], path = 0;
        for (int k = 0; k < B1U_R3_TRAILPTS; k++) {
            float z = tip[f][k][2] - ccz;
            if (z < 0.2f) z = 0.2f;
            T[k * 2] = fo * (tip[f][k][0] - ccx) / z;
            T[k * 2 + 1] = fo * (tip[f][k][1] - ccy) / z + hz;
            if (k) {
                float dx = tip[f][k][0] - tip[f][k - 1][0], dy = tip[f][k][1] - tip[f][k - 1][1], dz = tip[f][k][2] - tip[f][k - 1][2];
                path += sqrtf(dx * dx + dy * dy + dz * dz);
            }
        }
        float hs = s->figs[f].height > 0 ? s->figs[f].height / 1.75f : 1.0f;
        /* a slash as long as the swing has gone, fully drawn once it is 40 cm long */
        T[12] = gain[f] * b1u_smoothstep(0.05f, 0.4f, path);
        T[13] = U[B1U_R3_FIG2D + f * B1U_FIG2D_SZ + B1U_FIG2D_NPT * 2] * 0.05f * hs;
    }
}

/* A close shot ("close-up", "portrait"): the camera comes to the first character so the
 * frame holds the head and shoulders (close-up) or the figure from the waist up. Called after
 * the cast is posed; the template's own camera is kept for wide shots. */
static void frame_close(const b1u_scene *s, float *U, float t) {
    float cd = s->cam_dist;
    if (!(cd > 0 && cd < 0.9f) || s->nfigures < 1 || (s->nfigures == 2 && s->fig_mode == 0)) return;
    const float *H = &U[B1U_R3_FIG + 3 * 3], *N = &U[B1U_R3_FIG + 2 * 3];
    float span = cd <= 0.6f ? 0.56f : 0.95f; /* metres of the figure the frame's height holds */
    float fo = 1.7f;
    float z = span * 0.5f * fo;
    U[PU_FOCAL] = fo;
    U[PU_HZ] = 0.0f;
    /* eye level, the head a little above the middle of the frame, a slow breathing drift */
    U[B1U_U_CAMX] = H[0] + 0.04f * sinf(t * 0.4f);
    /* room over the hair: spiky and tied-up hair stands well above the head joint */
    U[B1U_U_CAMY] = H[1] + 0.17f - span * 0.36f + 0.01f * sinf(t * 0.5f);
    (void)N;
    U[B1U_U_CAMZ] = H[2] - z;
}

void b1u_animate_paint(const b1u_scene *s, b1u_fabric *f, float t, int frame) {
    float *U = f->uniforms;
    U[B1U_U_TIME] = t;
    U[B1U_U_FRAME] = (float)frame;
    float spd = s->cam_speed > 0 ? s->cam_speed : 1.0f;
    const int fight = s->nfigures == 2 && s->fig_mode == 0;
    float hall_fz = 0;
    if (s->paint_tmpl == B1U_PT_CORRIDOR) {
        /* slow push down the hall */
        U[B1U_U_CAMX] = -0.43f + 0.05f * sinf(t * 0.3f);
        U[B1U_U_CAMY] = 0.75f;
        U[B1U_U_CAMZ] = 0.5f + 0.35f * t * spd;
        /* a normal lens, as the hall's painters frame it: the walls do not crowd the frame
         * and the end of the hall is large enough to read */
        U[PU_FOCAL] = 1.55f;
        U[PU_HZ] = 0.02f;
        if (s->nfigures > 0) {
            /* the cast in the hall: a fight across it, or characters standing in it */
            U[B1U_U_CAMY] = 1.15f;
            U[B1U_U_CAMZ] = 0.5f + 0.12f * t * spd;
            U[PU_FOCAL] = 1.35f;
            if (fight) {
                stage_fight(s, U, t, 0.2f, U[B1U_U_CAMZ] + 2.6f);
                hall_fz = U[B1U_U_CAMZ] + 2.6f;
            } else {
                for (int fg = 0; fg < s->nfigures && fg < 2; fg++) {
                    float root[3] = {fg ? 0.85f : -0.1f, 0, U[B1U_U_CAMZ] + 2.8f + fg * 0.9f}, J[16][3];
                    if (s->fig_mode == B1U_SOLO_TALK)
                        b1u_pose_talk(t, s->seed, fg, s->nfigures, root, -1.5708f + 0.5f - fg * 1.0f, J);
                    else
                        b1u_pose_at(s->fig_mode > 0 ? s->fig_mode : B1U_SOLO_IDLE, t, s->tempo, s->seed + fg, root,
                                    -1.5708f + 0.5f - fg * 1.0f, J);
                    float hs = s->figs[fg].height > 0 ? s->figs[fg].height / 1.75f : 1.0f;
                    for (int j = 0; j < 16; j++) {
                        float *o = &U[B1U_R3_FIG + (fg * B1U_FIG_JOINTS + j) * 3];
                        o[0] = root[0] + (J[j][0] - root[0]) * hs;
                        o[1] = J[j][1] * hs;
                        o[2] = root[2] + (J[j][2] - root[2]) * hs;
                    }
                }
            }
            frame_close(s, U, t);
            b1u_fig_build(s, U, t);
            project_figures(s, U);
            if (fight) slash_trails(s, U, t, 0.2f, hall_fz);
        }
    } else {
        /* slow dolly along the path with a breathing sway */
        U[B1U_U_CAMX] = 0.15f * sinf(t * 0.21f);
        U[B1U_U_CAMY] = 1.45f + 0.03f * sinf(t * 0.5f);
        U[B1U_U_CAMZ] = 0.0f + 0.22f * t * spd;
        /* a normal lens (about 80 degrees across), as background painters frame a path:
         * the trees stand at the edges and the far end of the way is large enough to read */
        U[PU_FOCAL] = 1.8f;
        U[PU_HZ] = -0.16f;
        if (fight) {
            /* the fight on the path: a medium-wide shot that tracks the pair */
            b1u_rng r;
            b1u_rng_seed(&r, s->seed ^ 0xF0E57ULL);
            float phase = b1u_rng_range(&r, 0, 6.28f);
            U[B1U_U_CAMZ] = 0.15f * t * spd;
            float z = U[B1U_U_CAMZ] + 2.1f;
            float x = 0.55f * sinf(z * 0.09f + phase) + 0.25f * sinf(z * 0.23f + 1.3f) + 0.15f;
            U[B1U_U_CAMX] = x + 0.12f * sinf(t * 0.31f);
            U[B1U_U_CAMY] = 1.05f + 0.03f * sinf(t * 0.5f);
            U[PU_FOCAL] = 1.45f;
            U[PU_HZ] = -0.02f;
            stage_fight(s, U, t, x, z);
            b1u_fig_build(s, U, t);
            project_figures(s, U);
            slash_trails(s, U, t, x, z);
        } else if (s->nfigures > 0) {
            /* characters on the path: standing three-quarter to the camera, or walking toward
             * it while the camera tracks back */
            b1u_rng r;
            b1u_rng_seed(&r, s->seed ^ 0xF0E57ULL);
            float phase = b1u_rng_range(&r, 0, 6.28f);
            int moving = s->fig_mode == B1U_SOLO_WALK || s->fig_mode == B1U_SOLO_RUN;
            float v = s->fig_mode == B1U_SOLO_RUN ? 2.6f : 0.9f;
            if (moving) U[B1U_U_CAMZ] = 3.0f - v * t * spd;
            /* portrait lens: longer focal length, camera near eye level */
            U[B1U_U_CAMY] = 1.3f + 0.03f * sinf(t * 0.5f);
            U[PU_FOCAL] = 1.65f;
            U[PU_HZ] = -0.02f;
            for (int f = 0; f < s->nfigures && f < 2; f++) {
                float z = U[B1U_U_CAMZ] + (moving ? 3.2f : 3.0f) + f * 1.2f;
                float x = 0.55f * sinf(z * 0.09f + phase) + 0.25f * sinf(z * 0.23f + 1.3f) + (f ? 0.7f : 0.15f);
                float root[3] = {x, 0, z}, J[16][3];
                /* forward is (cos h, 0, sin h): -pi/2 faces the camera, turned a little to three-quarter */
                float heading = moving ? -1.5708f : -1.5708f + 0.5f - f * 1.0f;
                if (s->fig_mode == B1U_SOLO_TALK)
                    b1u_pose_talk(t, s->seed, f, s->nfigures, root, heading, J);
                else
                    b1u_pose_at(s->fig_mode > 0 ? s->fig_mode : B1U_SOLO_IDLE, t, s->tempo, s->seed + f, root, heading, J);
                float hs = s->figs[f].height > 0 ? s->figs[f].height / 1.75f : 1.0f;
                for (int j = 0; j < 16; j++) {
                    float *o = &U[B1U_R3_FIG + (f * B1U_FIG_JOINTS + j) * 3];
                    o[0] = root[0] + (J[j][0] - root[0]) * hs;
                    o[1] = J[j][1] * hs;
                    o[2] = root[2] + (J[j][2] - root[2]) * hs;
                }
            }
            frame_close(s, U, t);
            b1u_fig_build(s, U, t);
            project_figures(s, U);
        }
    }
    U[PU_WIND] = t * 0.9f;
    /* the day sun stands high and to the right, just out of frame: soft shafts slant in from
     * the upper right instead of a starburst over the middle of the way */
    U[PU_SUNSX] = s->sky == B1U_SKY_SUNSET || s->sky == B1U_SKY_DAWN ? -0.6f : 0.95f;
    U[PU_SUNSY] = s->sky == B1U_SKY_SUNSET || s->sky == B1U_SKY_DAWN ? 0.25f : 1.15f;
    U[PU_FLICK] = sinf(t * 2.3f) * sinf(t * 1.7f + 1.0f);
}
