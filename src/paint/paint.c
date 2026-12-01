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

typedef struct {
    float sky_top[3], sky_hor[3], sun[3], amb[3], shadow[3], haze[3];
    float leaf_dark[3], leaf_mid[3], leaf_hi[3], leaf_far[3];
    float grass_dark[3], grass_mid[3], grass_hi[3];
    float stone[3], stone_dark[3], moss[3], bark[3], bark_dark[3], soil[3];
    float flowers[4][3];
    float hi_tint[3], lo_tint[3];
    float exposure;
    int night;
} palette;

/* corridor template parameters (named corr.* in the registry) */
typedef struct {
    float sun[3], ambient[3], bounce[3], sun_slope[2];
    float wall[3], wainscot[3], window_wall[3], floor_a[3], floor_b[3], door[3], curtain[3];
    float sky_hor[3], sky_top[3], tree[3], tree_rim[3];
    float shaft[4], haze[4], motes, gloss;
} cparams;

/* post-pass grading parameters (post.*), shared by every template */
typedef struct {
    float bloom, saturation, grain, halftone, vignette, fringe;
} postp;

typedef struct {
    const b1u_scene *s;
    b1u_pb *b;
    palette pal;
    cparams cp;
    postp pp;
    ptrunk tr[12];
    int ntr;
    pbox bx[12];
    int nbx;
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
    s3(p->sky_top, 0.30f, 0.62f, 0.95f); s3(p->sky_hor, 0.78f, 0.93f, 0.98f);
    s3(p->sun, 1.0f, 0.96f, 0.80f); s3(p->amb, 0.42f, 0.62f, 0.66f); s3(p->shadow, 0.16f, 0.32f, 0.40f);
    s3(p->haze, 0.55f, 0.84f, 0.80f);
    s3(p->leaf_dark, 0.03f, 0.20f, 0.16f); s3(p->leaf_mid, 0.16f, 0.48f, 0.30f); s3(p->leaf_hi, 0.66f, 0.88f, 0.36f);
    s3(p->leaf_far, 0.40f, 0.70f, 0.64f);
    s3(p->grass_dark, 0.10f, 0.30f, 0.14f); s3(p->grass_mid, 0.34f, 0.62f, 0.22f); s3(p->grass_hi, 0.78f, 0.92f, 0.44f);
    s3(p->stone, 0.84f, 0.82f, 0.72f); s3(p->stone_dark, 0.46f, 0.46f, 0.40f); s3(p->moss, 0.40f, 0.58f, 0.18f);
    s3(p->bark, 0.50f, 0.40f, 0.30f); s3(p->bark_dark, 0.16f, 0.13f, 0.11f); s3(p->soil, 0.28f, 0.24f, 0.17f);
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
        float zl = b1u_rng_range(&r, 4.2f, 5.6f);
        P->tr[P->ntr++] = (ptrunk){path_center(P, zl) - b1u_rng_range(&r, 2.6f, 3.2f), zl, b1u_rng_range(&r, 0.42f, 0.55f), 30, 1};
    }
    if (biome == B1U_BIOME_GLADE || biome == B1U_BIOME_FOREST) {
        float zr = b1u_rng_range(&r, 5.0f, 7.0f);
        P->tr[P->ntr++] = (ptrunk){path_center(P, zr) + b1u_rng_range(&r, 3.0f, 3.8f), zr, b1u_rng_range(&r, 0.48f, 0.62f), 30, b1u_rng_int(&r, 0, 1)};
    }
    int nmid = biome == B1U_BIOME_MEADOW ? 0 : (int)(3.0f + dens * 8.0f); /* meadows: no bare poles */
    if (nmid > 10) nmid = 10;
    for (int i = 0; i < nmid; i++) {
        float z = b1u_rng_range(&r, 9.0f, zmax);
        float side = (i & 1) ? 1.0f : -1.0f;
        float x = path_center(P, z) + side * b1u_rng_range(&r, 2.6f, 8.0f);
        P->tr[P->ntr++] = (ptrunk){x, z, b1u_rng_range(&r, 0.16f, 0.34f), 30, b1u_rng_int(&r, 0, 3) == 0};
    }
    /* ruins: low walls along the path, a shrine stone, scattered slabs */
    P->nbx = 0;
    if (!(sc->wfeat & B1U_WF_RUINS)) goto light;
    float z0 = b1u_rng_range(&r, 6.5f, 8.0f);
    float pc = path_center(P, z0 + 2);
    P->bx[P->nbx++] = (pbox){pc - 3.7f, pc - 2.9f, 0, b1u_rng_range(&r, 0.65f, 0.85f), z0, z0 + 3.6f, 1};
    P->bx[P->nbx++] = (pbox){pc - 3.5f, pc - 2.95f, 0, 0.45f, z0 + 4.0f, z0 + 5.0f, 1};
    float z1 = b1u_rng_range(&r, 8.5f, 10.5f);
    pc = path_center(P, z1 + 2);
    P->bx[P->nbx++] = (pbox){pc + 2.4f, pc + 3.1f, 0, b1u_rng_range(&r, 0.6f, 0.75f), z1, z1 + 4.2f, 1};
    float zs = b1u_rng_range(&r, 17.0f, 21.0f);
    pc = path_center(P, zs) + b1u_rng_range(&r, -0.4f, 0.6f);
    P->bx[P->nbx++] = (pbox){pc - 0.22f, pc + 0.22f, 0, 1.45f, zs - 0.2f, zs + 0.2f, 0};      /* shrine pillar */
    P->bx[P->nbx++] = (pbox){pc - 0.32f, pc + 0.32f, 1.45f, 1.62f, zs - 0.3f, zs + 0.3f, 1}; /* cap */
    P->bx[P->nbx++] = (pbox){pc - 0.5f, pc + 0.5f, 0, 0.12f, zs - 0.5f, zs + 0.5f, 1};       /* plinth */
    for (int i = 0; i < 3; i++) {
        float z = b1u_rng_range(&r, 11.0f, 16.0f);
        float x = path_center(P, z) + ((i & 1) ? 1.0f : -1.0f) * b1u_rng_range(&r, 1.6f, 2.4f);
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
    int inpath = cg3(b, OP_(SSTEP), C(1.35f), C(1.05f), off);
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
        int stone = cg3(b, OP_(SSTEP), C(0.03f), C(0.075f), sv + 1);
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
        V3 gap = v3mix(b, K3(b, pl->soil), K3(b, pl->grass_dark), C(0.55f));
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
    cg_op(b, OP_(MAD), streak, streak, C(0.35f), C(0.9f));
    V3 c = K3(b, pl->bark);
    c = v3scale(b, c, streak);
    V3 dk = K3(b, pl->bark_dark);
    cg_op(b, OP_(MIX), c.x, c.x, dk.x, fiss); cg_op(b, OP_(MIX), c.y, c.y, dk.y, fiss); cg_op(b, OP_(MIX), c.z, c.z, dk.z, fiss);
    /* moss: lower trunk, side facing away from the sun */
    int m = cg3(b, OP_(FBM2), su, fv, C(4.0f));
    int low = cg3(b, OP_(SSTEP), C(3.5f), C(0.3f), p.y);
    cg_op(b, OP_(MAD), m, low, C(0.45f), m);
    int away = cg2(b, OP_(MUL), n.x, C(-P->L[0]));
    cg_op(b, OP_(MAD), away, n.z, C(-P->L[2]), away);
    cg_op(b, OP_(MAD), m, away, C(0.25f), m);
    int mossy = cg3(b, OP_(SSTEP), C(0.18f), C(0.38f), m);
    V3 mo = K3(b, pl->moss);
    cg_op(b, OP_(MIX), c.x, c.x, mo.x, mossy); cg_op(b, OP_(MIX), c.y, c.y, mo.y, mossy); cg_op(b, OP_(MIX), c.z, c.z, mo.z, mossy);
    FREE(ang, lod, fu, fv, rid, fiss, su, svv, streak, m, low, away, mossy);
    if (t->ivy) {
        int iu = cg2(b, OP_(MUL), u, C(0.9f)), iv = cg2(b, OP_(MUL), p.y, C(0.35f));
        int im = cg3(b, OP_(FBM2), iu, iv, C(3.0f));
        int hmask = cg3(b, OP_(SSTEP), C(6.0f), C(2.0f), p.y);
        cg_op(b, OP_(MAD), im, hmask, C(0.35f), im);
        int ivy = cg3(b, OP_(SSTEP), C(0.12f), C(0.26f), im);
        int lv = b1u_pb_regs(b, 5);
        int lu = cg2(b, OP_(MUL), u, C(11.0f)), lvv = cg2(b, OP_(MUL), p.y, C(11.0f));
        voro(b, lv, lu, lvv, 0.9f);
        int leaf = cg3(b, OP_(SSTEP), C(0.45f), C(0.32f), lv);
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

/* weathered masonry for ruins (face coordinates u, v) */
static V3 masonry_tex(pctx *P, int u, int v, int top, int ytop, int py, int dist, int moss) {
    b1u_pb *b = P->b;
    const palette *pl = &P->pal;
    int lod = cg3(b, OP_(SSTEP), C(28.0f), C(4.0f), dist);
    int sv = b1u_pb_regs(b, 5);
    int su = cg2(b, OP_(MUL), u, C(2.6f)), svv = cg2(b, OP_(MUL), v, C(3.8f));
    voro(b, sv, su, svv, 0.55f);
    int body = cg3(b, OP_(SSTEP), C(0.025f), C(0.07f), sv + 1);
    int bev = cg3(b, OP_(SSTEP), C(0.02f), C(0.25f), sv + 1);
    int tint = cg3(b, OP_(MAD), sv + 2, C(0.3f), C(0.66f));
    cg_op(b, OP_(MAD), tint, bev, C(0.2f), tint);
    V3 c = K3(b, pl->stone);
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
    int cu = cg3(b, OP_(MAD), sv + 2, C(9.0f), su);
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
        int m2 = cg3(b, OP_(SSTEP), C(-0.1f), C(0.25f), mv);
        cg_op(b, OP_(MAX), m2, m2, top, 0);
        cgi2(b, OP_(MUL), m, m2);
        int mvs = cg1(b, OP_(SAT), mv);
        V3 mo = v3mix(b, K3(b, pl->moss), K3(b, pl->grass_hi), mvs);
        cg_f(b, mvs);
        cg_op(b, OP_(MIX), c.x, c.x, mo.x, m); cg_op(b, OP_(MIX), c.y, c.y, mo.y, m); cg_op(b, OP_(MIX), c.z, c.z, mo.z, m);
        v3free(b, mo);
        FREE(mv, drip, m, m2);
    }
    FREE(lod, su, svv, body, bev, tint, gu, gv, grit, mortar, cu, ck, crack);
    free_voro(b, sv);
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
    default: { /* side masses framing the view */
        int ax = cg2(b, OP_(SUB), X, cg_u(B1U_U_CAMX));
        cg_op(b, OP_(ABS), ax, ax, 0, 0);
        reg = cg3(b, OP_(MAD), ax, C(0.22f), C(L->bias));
        cg_op(b, OP_(MAD), reg, Y, C(0.12f), reg);
        /* crowns sit above the trunks: thin out toward the ground */
        int low = cg3(b, OP_(SSTEP), C(3.4f), C(1.2f), Y);
        cg_op(b, OP_(MAD), reg, low, C(-1.6f), reg);
        FREE(ax, low);
        break;
    }
    }
    cgi2(b, OP_(ADD), macro, reg);
    cg_f(b, reg);
    /* tier 1: clumps — rounded balls of foliage lit with a sphere normal */
    float s0 = L->scale / 3.2f;
    int v0 = b1u_pb_regs(b, 5);
    int cx = cg2(b, OP_(MUL), X, C(s0)), cy = cg2(b, OP_(MUL), Y, C(s0 * 1.1f));
    cg_op(b, OP_(MAD), cx, wx, C(1.1f), cx);
    cg_op(b, OP_(MAD), cy, wx, C(-0.7f), cy);
    voro(b, v0, cx, cy, 1.0f);
    FREE(cx, cy);
    int r0 = cg3(b, OP_(MAD), v0 + 2, C(0.2f), C(0.5f));
    int in0 = cg3(b, OP_(SSTEP), r0, cg2(b, OP_(SUB), r0, C(0.04f)), v0);
    /* tier 2: clusters — smaller balls; behind the clumps they read as shadowed depth */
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
    int leaf = cg3(b, OP_(SSTEP), C(0.55f), C(0.3f), v2);
    /* coverage: mass + clump/cluster bulges + leaf fringe */
    int a = cg3(b, OP_(MAD), in0, C(0.42f), macro);
    cg_op(b, OP_(MAD), a, in1, C(0.2f), a);
    cg_op(b, OP_(MAD), a, leaf, C(0.1f), a);
    float th = 0.62f + L->dens;
    cg_op(b, OP_(SSTEP), a, C(th), C(th + 0.035f), a);
    /* depth test against opaque geometry */
    int gdep = cg1(b, OP_(LDP), 7);
    int front = cg2(b, OP_(LT), zd, gdep);
    cgi2(b, OP_(MUL), a, front);
    FREE(gdep, front);
    /* sphere normals (vector from the feature point to the atom, divided by the radius) */
    const float Lx = 0.45f, Ly = 0.62f, Lz = 0.64f;
    int n0x = cg2(b, OP_(DIV), v0 + 3, r0), n0y = cg2(b, OP_(DIV), v0 + 4, r0);
    cg_op(b, OP_(NEG), n0x, n0x, 0, 0);
    cg_op(b, OP_(NEG), n0y, n0y, 0, 0);
    int n1x = cg2(b, OP_(DIV), v1 + 3, r1), n1y = cg2(b, OP_(DIV), v1 + 4, r1);
    cg_op(b, OP_(NEG), n1x, n1x, 0, 0);
    cg_op(b, OP_(NEG), n1y, n1y, 0, 0);
    /* clump normal perturbed by cluster bumps inside clumps */
    int nx = cg3(b, OP_(MAD), n1x, C(0.45f), n0x), ny = cg3(b, OP_(MAD), n1y, C(0.45f), n0y);
    cg_op(b, OP_(SEL), nx, in0, nx, n1x);
    cg_op(b, OP_(SEL), ny, in0, ny, n1y);
    int nn = cg2(b, OP_(LEN2), nx, ny);
    cg_op(b, OP_(MIN), nn, nn, C(0.999f), 0);
    int nz = cg2(b, OP_(MUL), nn, nn);
    cg_op(b, OP_(SUB), nz, C(1.0f), nz, 0);
    cg_op(b, OP_(SQRT), nz, nz, 0, 0);
    int l0 = cg2(b, OP_(MUL), nx, C(Lx));
    cg_op(b, OP_(MAD), l0, ny, C(Ly), l0);
    cg_op(b, OP_(MAD), l0, nz, C(Lz), l0);
    FREE(n0x, n0y, n1x, n1y, nx, ny, nn, nz);
    /* outside clumps = recessed foliage: darker */
    int rec = cg2(b, OP_(SUB), C(1.0f), in0);
    cg_op(b, OP_(MAD), l0, rec, C(-0.32f), l0);
    /* gaps between clusters inside recessed areas are the darkest */
    int hole = cg2(b, OP_(SUB), C(1.0f), in1);
    cgi2(b, OP_(MUL), hole, rec);
    cg_op(b, OP_(MAD), l0, hole, C(-0.3f), l0);
    FREE(rec, hole);
    /* deep inside a mass is darker (self-shadowing) */
    int deep = cg3(b, OP_(SSTEP), C(th + 0.2f), C(th + 1.0f), macro);
    cg_op(b, OP_(MAD), l0, deep, C(-0.28f), l0);
    FREE(deep, macro, r0, r1);
    /* backlight glow near the sun */
    int gx = cg2(b, OP_(SUB), P->sx, cg_u(PU_SUNSX)), gy = cg2(b, OP_(SUB), P->sy, cg_u(PU_SUNSY));
    int gd = cg2(b, OP_(LEN2), gx, gy);
    int glow = cg3(b, OP_(SSTEP), C(1.2f), C(0.15f), gd);
    cg_op(b, OP_(MAD), l0, glow, C(0.25f), l0);
    FREE(gx, gy, gd, glow);
    cg_op(b, OP_(SAT), l0, l0, 0, 0);
    /* painterly quantisation into three tones with soft steps */
    int q1 = cg3(b, OP_(SSTEP), C(0.22f), C(0.28f), l0);
    int q2 = cg3(b, OP_(SSTEP), C(0.62f), C(0.68f), l0);
    int tone = cg2(b, OP_(MUL), q1, C(0.5f));
    cg_op(b, OP_(MAD), tone, q2, C(0.5f), tone);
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
    int rim = cg3(b, OP_(SSTEP), C(0.08f), C(0.0f), cg2(b, OP_(SUB), cg3(b, OP_(MAD), v0 + 2, C(0.2f), C(0.5f)), v0));
    cgi2(b, OP_(MUL), rim, in0);
    cg_op(b, OP_(MAD), tone, rim, C(-0.15f), tone);
    cg_op(b, OP_(SAT), tone, tone, 0, 0);
    FREE(sp, gap, leaf, lit_side, rim, in0, in1);
    if (L->region != 2) { free_voro(b, v1); free_voro(b, v2); }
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
    if (L->region == 2) {
        V3 d = v3scale(b, c, C(0.7f));
        v3into(b, c, d);
        /* blossoms on the foreground bushes */
        int isf = cg2(b, OP_(LT), v1 + 2, C(0.16f));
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
    SCOPE_END
}

/* foreground grass in screen space: clumped, curved, varied blades in three parallax rows */
static void fg_grass(pctx *P) {
    b1u_pb *b = P->b;
    const palette *pl = &P->pal;
    for (int row = 0; row < 3; row++) {
        SCOPE_BEGIN
        float sc = 26.0f - row * 6.0f, base = -1.02f + row * 0.03f, hmax = 0.16f + row * 0.07f;
        int x = cg2(b, OP_(MUL), P->sx, C(sc));
        cg_op(b, OP_(MAD), x, cg_u(B1U_U_CAMX), C(-sc * 0.25f * (row + 1)), x);
        cg_op(b, OP_(ADD), x, x, C(row * 17.3f), 0);
        int cell = cg1(b, OP_(FLOOR), x);
        int fu = cg2(b, OP_(SUB), x, cell);
        int h = cg2(b, OP_(HASH2), cell, C(row * 3.0f + 1.0f));
        int clumpn = cg2(b, OP_(MUL), cell, C(0.13f));
        int cl = cg2(b, OP_(NOISE2), clumpn, C(row * 7.0f));
        cg_op(b, OP_(MAD), h, cl, C(0.9f), h);
        int present = cg2(b, OP_(GT), h, C(0.35f - row * 0.1f));
        int lean = cg2(b, OP_(HASH2), C(row * 5.0f + 2.0f), cell);
        cg_op(b, OP_(MAD), lean, lean, C(1.6f), C(-0.8f));
        int sway = cg3(b, OP_(MAD), cell, C(0.7f), cg_u(PU_WIND));
        cg_op(b, OP_(SIN), sway, sway, 0, 0);
        cg_op(b, OP_(MAD), lean, sway, C(0.25f), lean);
        int v = cg2(b, OP_(SUB), P->sy, C(base));
        int ht = cg3(b, OP_(MAD), h, C(hmax), C(hmax * 0.15f));
        int vn = cg2(b, OP_(DIV), v, ht);
        /* curvature: lateral offset grows with the square of the height */
        int curve = cg2(b, OP_(MUL), vn, vn);
        int ctr = cg3(b, OP_(MAD), lean, curve, C(0.5f));
        int du = cg2(b, OP_(SUB), fu, ctr);
        cg_op(b, OP_(ABS), du, du, 0, 0);
        int w = cg2(b, OP_(SUB), C(1.0f), vn);
        cgi2(b, OP_(MUL), w, C(0.32f));
        int in = cg3(b, OP_(SSTEP), w, cg2(b, OP_(MUL), w, C(0.5f)), du);
        int inv = cg2(b, OP_(GT), vn, C(0.0f));
        int top = cg2(b, OP_(LT), vn, C(1.0f));
        cgi2(b, OP_(MUL), in, inv);
        cgi2(b, OP_(MUL), in, top);
        cgi2(b, OP_(MUL), in, present);
        /* colour: dark root -> mid -> sunlit tip, per-blade variation */
        int tc = cg2(b, OP_(MUL), vn, C(0.85f));
        int var = cg2(b, OP_(HASH2), cell, C(77.0f + row));
        cg_op(b, OP_(MAD), tc, var, C(0.25f), tc);
        V3 c = ramp3(b, pl->grass_dark, pl->grass_mid, pl->grass_hi, tc);
        V3 dk = v3scale(b, c, C(0.42f + 0.2f * row));
        acc_over(b, in, dk);
        int occ = cg1(b, OP_(LDP), 13);
        cg_op(b, OP_(MAX), occ, occ, in, 0);
        cg_op(b, OP_(STP), 13, occ, 0, 0);
        SCOPE_END
    }
}

/* ------------------------------------------------------------------ forest program */

/* ------------------------------------------------------------------ characters in the world */

/*
 * Generated characters, compiled from their genome into one distance field and ray-marched
 * inside the painted world. Body: tapered limbs smooth-blended into a torso, a head with a
 * chin, fists, feet. Garments: hard-edged shells around the body parts they cover (jacket,
 * kimono robe with wide sleeves, trousers, skirt / hakama, belt with knot and tails, a cape
 * flattened behind the back, a hood). Hair styles, ears, horns and tails from the genome.
 * Each limb group is culled per tile against host-computed bounding spheres. Shading: cel
 * bands under the world's sun and canopy dapple, rim light, inked silhouette and contours,
 * the face drawn on the head, garment patterns (koi, stripes, checks, dots, seigaiha).
 */
typedef struct {
    pctx *P;
    int f;           /* figure index */
    V3 p;            /* sample point */
    int d, m;        /* running distance and material (local id: 0 skin, 1 hair, 2+g garment) */
    int want_n;
    V3 n;            /* normal of the winning part (only when want_n) */
    float hs, G, Lm, Hd;
} fsdf;

static V3 fjoint(int f, int j) { return v3u(B1U_R3_FIG + (f * B1U_FIG_JOINTS + j) * 3); }
static V3 fpt(int f, int k) { return v3u(B1U_R3_FIGPTS + f * B1U_R3_FIGPTS_SZ + k * 3); }

/* tapered capsule between A and B (radii ra -> rb); q receives the offset from the axis */
static int f_cone(b1u_pb *b, V3 p, V3 A, V3 B, float ra, float rb, V3 *q_out) {
    V3 pa = v3sub(b, p, A), ba = v3sub(b, B, A);
    int h = v3dot(b, pa, ba), bb = v3dot(b, ba, ba);
    cg_op(b, OP_(MAX), bb, bb, C(1e-6f), 0);
    cgi2(b, OP_(DIV), h, bb);
    cg_op(b, OP_(SAT), h, h, 0, 0);
    cg_op(b, OP_(NEG), bb, h, 0, 0);
    V3 q = v3mad(b, ba, bb, pa);
    int d = v3len(b, q);
    cg_op(b, OP_(MIX), bb, C(ra), C(rb), h);
    cgi2(b, OP_(SUB), d, bb);
    v3free(b, pa); v3free(b, ba);
    FREE(h, bb);
    if (q_out) *q_out = q; else v3free(b, q);
    return d;
}

/* fold part (d, material, q direction) into the accumulator; k > 0 blends smoothly */
static void f_add(fsdf *S, int d, float mat, V3 q, int has_q, float k) {
    b1u_pb *b = S->P->b;
    int lt = cg2(b, OP_(LT), d, S->d);
    cg_op(b, OP_(SEL), S->m, lt, C(mat), S->m);
    if (S->want_n && has_q) {
        cg_op(b, OP_(SEL), S->n.x, lt, q.x, S->n.x);
        cg_op(b, OP_(SEL), S->n.y, lt, q.y, S->n.y);
        cg_op(b, OP_(SEL), S->n.z, lt, q.z, S->n.z);
    }
    if (k > 0) {
        /* polynomial smooth min */
        int h = cg2(b, OP_(SUB), d, S->d);
        cg_op(b, OP_(MAD), h, h, C(-0.5f / k), C(0.5f));
        cg_op(b, OP_(SAT), h, h, 0, 0);
        int mm = cg3(b, OP_(MIX), S->d, d, h);
        int om = cg2(b, OP_(SUB), C(1.0f), h);
        cgi2(b, OP_(MUL), om, h);
        cg_op(b, OP_(MAD), S->d, om, C(-k), mm);
        FREE(h, mm, om);
    } else {
        cg_op(b, OP_(MIN), S->d, S->d, d, 0);
    }
    cg_f(b, lt);
}

static void f_cone_add(fsdf *S, V3 A, V3 B, float ra, float rb, float mat, float k) {
    b1u_pb *b = S->P->b;
    SCOPE_BEGIN
    V3 q;
    int d = f_cone(b, S->p, A, B, ra * S->hs, rb * S->hs, S->want_n ? &q : NULL);
    f_add(S, d, mat, q, S->want_n, k);
    SCOPE_END
}

static void f_sphere_add(fsdf *S, V3 C0, float r, float mat, float k) {
    b1u_pb *b = S->P->b;
    SCOPE_BEGIN
    V3 q = v3sub(b, S->p, C0);
    int d = v3len(b, q);
    cgi2(b, OP_(SUB), d, C(r * S->hs));
    f_add(S, d, mat, q, 1, k);
    SCOPE_END
}

/* local coordinates of p in a frame (side, up, face) around origin O */
static void f_local(b1u_pb *b, V3 p, V3 O, int f, int up_frame, int *lx, int *ly, int *lz) {
    V3 q = v3sub(b, p, O);
    V3 sd = fpt(f, B1U_FF_SIDE), fc = fpt(f, B1U_FF_FACE), up = fpt(f, up_frame);
    *lx = v3dot(b, q, sd);
    *ly = v3dot(b, q, up);
    *lz = v3dot(b, q, fc);
    v3free(b, q);
}

static int garm_index(const b1u_figure_look *L, int type) {
    for (int g = 0; g < L->ngarm; g++)
        if ((int)L->garm[g].type == type) return g;
    return -1;
}

/* begin a culled group: returns the skip label (tiles where no lane is near the group) */
static int f_group_begin(fsdf *S, int g) {
    b1u_pb *b = S->P->b;
    DBG("fig-group");
    V3 Cg = v3u(B1U_R3_FIGEXTRA + (S->f * 5 + g) * 4);
    int r = cg_u(B1U_R3_FIGEXTRA + (S->f * 5 + g) * 4 + 3);
    V3 q = v3sub(b, S->p, Cg);
    int d = v3len(b, q);
    cgi2(b, OP_(SUB), d, r);
    cg_op(b, OP_(LT), d, d, S->d, 0);
    int lab = b1u_pb_label(b);
    b1u_pb_jmp(b, OP_(JNONE), d, lab);
    v3free(b, q);
    cg_f(b, d);
    return lab;
}

static void f_hair(fsdf *S, const b1u_figure_look *L) {
    b1u_pb *b = S->P->b;
    int f = S->f;
    float Hd = S->Hd, hs = S->hs;
    if (L->hair_style == B1U_HAIR_BALD) return;
    SCOPE_BEGIN
    int lx, ly, lz;
    f_local(b, S->p, fjoint(f, 3), f, B1U_FF_HEADUP, &lx, &ly, &lz);
    V3 q = v3sub(b, S->p, fpt(f, B1U_FP_HAIR));
    int d = v3len(b, q);
    float cap = (L->hair_style == B1U_HAIR_SHORT ? 0.108f : L->hair_style == B1U_HAIR_BOB ? 0.118f : 0.113f) * Hd * hs;
    cgi2(b, OP_(SUB), d, C(cap));
    if (L->hair_style == B1U_HAIR_SPIKY) {
        /* spikes radiating from the crown, swept back */
        int az = cg2(b, OP_(ATAN2), lx, cg1(b, OP_(NEG), lz));
        cg_op(b, OP_(MAD), az, az, C(7.0f), cg2(b, OP_(MUL), ly, C(28.0f / hs)));
        cg_op(b, OP_(SIN), az, az, 0, 0);
        cg_op(b, OP_(MAX), az, az, C(0.0f), 0);
        cgi2(b, OP_(MUL), az, az);
        int w = cg3(b, OP_(SSTEP), C(-0.03f * hs), C(0.07f * hs), cg3(b, OP_(MAD), lz, C(-0.4f), ly));
        cgi2(b, OP_(MUL), az, w);
        cg_op(b, OP_(MAD), d, az, C(-0.045f * Hd * hs), d);
        cgi2(b, OP_(MUL), d, C(0.6f));
    }
    /* the face stays clear: remove the front-low region, with a jagged fringe line */
    {
        int fr = cg2(b, OP_(MUL), lx, C(60.0f / (Hd * hs)));
        cg_op(b, OP_(SIN), fr, fr, 0, 0);
        cg_op(b, OP_(MAD), fr, fr, C(0.012f * Hd * hs), C(0.032f * Hd * hs));
        int fl = cg2(b, OP_(SUB), fr, ly); /* > 0 below the fringe */
        int ff = cg2(b, OP_(SUB), lz, C(0.02f * Hd * hs));
        cgi2(b, OP_(MIN), fl, ff);
        cgi2(b, OP_(MAX), d, fl);
        FREE(fr, fl, ff);
        if (L->hair_style == B1U_HAIR_BOB) {
            int cut = cg2(b, OP_(SUB), C(-0.085f * Hd * hs), ly);
            cgi2(b, OP_(MAX), d, cut);
            cg_f(b, cut);
        } else if (L->hair_style != B1U_HAIR_LONG) {
            int cut = cg2(b, OP_(SUB), C(-0.045f * Hd * hs), ly);
            cg_op(b, OP_(MAD), cut, lz, C(-0.6f), cut); /* lower at the back of the head */
            cgi2(b, OP_(MAX), d, cut);
            cg_f(b, cut);
        }
    }
    f_add(S, d, 1.0f, q, 1, 0.0f);
    SCOPE_END
    /* extras by style */
    if (L->hair_style == B1U_HAIR_LONG) {
        SCOPE_BEGIN
        V3 H = fjoint(f, 3), fc = fpt(f, B1U_FF_FACE), bu = fpt(f, B1U_FF_BODYUP);
        V3 A = {cg3(b, OP_(MAD), fc.x, C(-0.05f * Hd * hs), H.x), cg3(b, OP_(MAD), fc.y, C(-0.05f * Hd * hs), H.y),
                cg3(b, OP_(MAD), fc.z, C(-0.05f * Hd * hs), H.z)};
        V3 B = {cg3(b, OP_(MAD), bu.x, C(-L->hair_len * hs), A.x), cg3(b, OP_(MAD), bu.y, C(-L->hair_len * hs), A.y),
                cg3(b, OP_(MAD), bu.z, C(-L->hair_len * hs), A.z)};
        cg_op(b, OP_(MAD), B.x, fc.x, C(-0.05f * hs), B.x);
        cg_op(b, OP_(MAD), B.z, fc.z, C(-0.05f * hs), B.z);
        f_cone_add(S, A, B, 0.1f * Hd, 0.075f * Hd, 1.0f, 0.03f * hs);
        SCOPE_END
    } else if (L->hair_style == B1U_HAIR_PONY) {
        SCOPE_BEGIN
        V3 Hh = fpt(f, B1U_FP_HAIR), fc = fpt(f, B1U_FF_FACE), bu = fpt(f, B1U_FF_BODYUP);
        V3 T = {cg3(b, OP_(MAD), fc.x, C(-0.115f * Hd * hs), Hh.x), cg3(b, OP_(MAD), fc.y, C(-0.115f * Hd * hs), Hh.y),
                cg3(b, OP_(MAD), fc.z, C(-0.115f * Hd * hs), Hh.z)};
        f_sphere_add(S, T, 0.032f * Hd, 1.0f, 0.0f);
        V3 E = {cg3(b, OP_(MAD), bu.x, C(-L->hair_len * hs), T.x), cg3(b, OP_(MAD), bu.y, C(-L->hair_len * hs), T.y),
                cg3(b, OP_(MAD), bu.z, C(-L->hair_len * hs), T.z)};
        cg_op(b, OP_(MAD), E.x, fc.x, C(-0.08f * hs), E.x);
        cg_op(b, OP_(MAD), E.z, fc.z, C(-0.08f * hs), E.z);
        f_cone_add(S, T, E, 0.045f * Hd, 0.016f * Hd, 1.0f, 0.02f * hs);
        SCOPE_END
    } else if (L->hair_style == B1U_HAIR_BUN) {
        SCOPE_BEGIN
        V3 Hh = fpt(f, B1U_FP_HAIR), fc = fpt(f, B1U_FF_FACE), hu = fpt(f, B1U_FF_HEADUP);
        V3 T = {cg3(b, OP_(MAD), fc.x, C(-0.05f * Hd * hs), Hh.x), cg3(b, OP_(MAD), fc.y, C(-0.05f * Hd * hs), Hh.y),
                cg3(b, OP_(MAD), fc.z, C(-0.05f * Hd * hs), Hh.z)};
        cg_op(b, OP_(MAD), T.x, hu.x, C(0.095f * Hd * hs), T.x);
        cg_op(b, OP_(MAD), T.y, hu.y, C(0.095f * Hd * hs), T.y);
        cg_op(b, OP_(MAD), T.z, hu.z, C(0.095f * Hd * hs), T.z);
        f_sphere_add(S, T, 0.05f * Hd, 1.0f, 0.015f * hs);
        SCOPE_END
    }
}

/* the whole character distance field at S->p */
static void f_map(fsdf *S) {
    b1u_pb *b = S->P->b;
    const b1u_figure_look *L = &S->P->s->figs[S->f];
    int f = S->f;
    float G = S->G, Lm = S->Lm, Hd = S->Hd, hs = S->hs, sk = 0.035f * hs;
    cg_op(b, OP_(MOV), S->d, C(1e3f), 0, 0);
    cg_op(b, OP_(MOV), S->m, C(0.0f), 0, 0);
    if (S->want_n) {
        cg_op(b, OP_(MOV), S->n.x, C(0.0f), 0, 0);
        cg_op(b, OP_(MOV), S->n.y, C(1.0f), 0, 0);
        cg_op(b, OP_(MOV), S->n.z, C(0.0f), 0, 0);
    }
    int gj = garm_index(L, B1U_GARM_JACKET), gr = garm_index(L, B1U_GARM_ROBE), gp = garm_index(L, B1U_GARM_PANTS);
    int gs = garm_index(L, B1U_GARM_SKIRT), gb = garm_index(L, B1U_GARM_BELT), gc = garm_index(L, B1U_GARM_CAPE);
    int gh = garm_index(L, B1U_GARM_HOOD);
    int top = gr >= 0 ? gr : gj;
    /* ---- torso group: body core, head, hair, torso garments, belt, cape, hood, ears, horns, tail */
    {
        int lab = f_group_begin(S, 0);
        f_cone_add(S, fjoint(f, 0), fjoint(f, 1), 0.112f * G, 0.13f * G, 0, 0);
        f_cone_add(S, fjoint(f, 4), fjoint(f, 7), 0.058f * G, 0.058f * G, 0, sk);
        f_cone_add(S, fjoint(f, 10), fjoint(f, 13), 0.085f * G, 0.085f * G, 0, sk);
        f_cone_add(S, fjoint(f, 2), fjoint(f, 3), 0.045f, 0.042f, 0, sk);
        f_sphere_add(S, fjoint(f, 3), 0.1f * Hd, 0, sk * 0.6f);
        f_cone_add(S, fjoint(f, 3), fpt(f, B1U_FP_CHIN), 0.088f * Hd, 0.048f * Hd, 0, 0.03f * hs);
        if (top >= 0) {
            const b1u_garment *T = &L->garm[top];
            float mt = 2.0f + top;
            if (gr >= 0) f_cone_add(S, fjoint(f, 1), fpt(f, B1U_FP_ROBEHEM), 0.145f * G + 0.012f, 0.15f * G + 0.03f + T->flare, mt, 0);
            else f_cone_add(S, fpt(f, B1U_FP_HEM), fjoint(f, 1), 0.135f * G + 0.012f, 0.148f * G + 0.012f, mt, 0);
            f_cone_add(S, fjoint(f, 4), fjoint(f, 7), 0.074f * G, 0.074f * G, mt, 0.02f * hs);
        }
        if (gs >= 0) {
            const b1u_garment *T = &L->garm[gs];
            f_cone_add(S, fpt(f, B1U_FP_BELT), fpt(f, B1U_FP_SKIRTHEM), 0.135f * G, 0.135f * G + T->flare, 2.0f + gs, 0);
        }
        if (gb >= 0) {
            SCOPE_BEGIN
            int lx, ly, lz;
            f_local(b, S->p, fpt(f, B1U_FP_BELT), f, B1U_FF_BODYUP, &lx, &ly, &lz);
            int rad = cg2(b, OP_(LEN2), lx, lz);
            int d = cg1(b, OP_(ABS), ly);
            cgi2(b, OP_(SUB), d, C(0.026f * hs));
            cgi2(b, OP_(SUB), rad, C((0.152f * G + 0.03f) * hs));
            cgi2(b, OP_(MAX), d, rad);
            V3 q = {lx, cg1(b, OP_(MOV), C(0.0f)), lz};
            f_add(S, d, 2.0f + gb, q, 0, 0);
            SCOPE_END
            f_sphere_add(S, fpt(f, B1U_FP_KNOT), 0.03f, 2.0f + gb, 0);
            f_cone_add(S, fpt(f, B1U_FP_KNOT), fpt(f, B1U_FP_TAILL), 0.02f, 0.016f, 2.0f + gb, 0);
            f_cone_add(S, fpt(f, B1U_FP_KNOT), fpt(f, B1U_FP_TAILR), 0.02f, 0.016f, 2.0f + gb, 0);
        }
        if (gc >= 0) {
            /* cape: a tapered cone squashed along the facing axis into a sheet */
            SCOPE_BEGIN
            V3 A = fpt(f, B1U_FP_CAPETOP), fc = fpt(f, B1U_FF_FACE);
            V3 q0 = v3sub(b, S->p, A);
            int along = v3dot(b, q0, fc);
            V3 ps = {cg3(b, OP_(MAD), fc.x, cg2(b, OP_(MUL), along, C(3.0f)), S->p.x),
                     cg3(b, OP_(MAD), fc.y, cg2(b, OP_(MUL), along, C(3.0f)), S->p.y),
                     cg3(b, OP_(MAD), fc.z, cg2(b, OP_(MUL), along, C(3.0f)), S->p.z)};
            V3 q;
            int d = f_cone(b, ps, A, fpt(f, B1U_FP_CAPEBOT), 0.17f * G * hs, 0.27f * G * hs, &q);
            cgi2(b, OP_(MUL), d, C(0.25f));
            f_add(S, d, 2.0f + gc, q, 1, 0);
            SCOPE_END
        }
        if (gh >= 0) {
            SCOPE_BEGIN
            int lx, ly, lz;
            f_local(b, S->p, fjoint(f, 3), f, B1U_FF_HEADUP, &lx, &ly, &lz);
            V3 q = v3sub(b, S->p, fpt(f, B1U_FP_HAIR));
            int d = v3len(b, q);
            cgi2(b, OP_(SUB), d, C(0.138f * Hd * hs));
            int open = cg2(b, OP_(SUB), C(0.035f * Hd * hs), lz); /* the face opening */
            int o2 = cg2(b, OP_(ADD), ly, C(0.06f * Hd * hs));
            cgi2(b, OP_(MAX), open, cg1(b, OP_(NEG), o2));
            cgi2(b, OP_(MAX), d, open);
            f_add(S, d, 2.0f + gh, q, 1, 0);
            SCOPE_END
        } else {
            f_hair(S, L);
        }
        if (L->ears != B1U_EARS_NONE) {
            float em = L->ears == B1U_EARS_ELF ? 0.0f : 1.0f;
            if (L->ears == B1U_EARS_BEAR) {
                f_sphere_add(S, fpt(f, B1U_FP_EARBL), 0.036f * Hd, em, 0.01f * hs);
                f_sphere_add(S, fpt(f, B1U_FP_EARBR), 0.036f * Hd, em, 0.01f * hs);
            } else {
                float r0 = L->ears == B1U_EARS_ELF ? 0.02f : 0.032f;
                f_cone_add(S, fpt(f, B1U_FP_EARBL), fpt(f, B1U_FP_EARTL), r0 * Hd, 0.003f, em, 0.01f * hs);
                f_cone_add(S, fpt(f, B1U_FP_EARBR), fpt(f, B1U_FP_EARTR), r0 * Hd, 0.003f, em, 0.01f * hs);
            }
        }
        if (L->horns) {
            f_cone_add(S, fpt(f, B1U_FP_HORNBL), fpt(f, B1U_FP_HORNTL), 0.026f * Hd, 0.004f, 1.0f, 0.008f * hs);
            f_cone_add(S, fpt(f, B1U_FP_HORNBR), fpt(f, B1U_FP_HORNTR), 0.026f * Hd, 0.004f, 1.0f, 0.008f * hs);
        }
        if (L->tail > 0) {
            f_cone_add(S, fpt(f, B1U_FP_TAIL0), fpt(f, B1U_FP_TAIL1), 0.04f, 0.05f, 1.0f, 0.02f * hs);
            f_cone_add(S, fpt(f, B1U_FP_TAIL1), fpt(f, B1U_FP_TAIL2), 0.05f, 0.045f, 1.0f, 0.02f * hs);
            f_cone_add(S, fpt(f, B1U_FP_TAIL2), fpt(f, B1U_FP_TAIL3), 0.045f, 0.012f, 1.0f, 0.02f * hs);
        }
        b1u_pb_place(b, lab);
    }
    /* ---- arms: upper arm, forearm, fist; sleeves */
    for (int side = 0; side < 2; side++) {
        int lab = f_group_begin(S, side ? 2 : 1);
        int sh = side ? 7 : 4, el = side ? 8 : 5, ha = side ? 9 : 6;
        f_cone_add(S, fjoint(f, sh), fjoint(f, el), 0.048f * Lm, 0.04f * Lm, 0, sk);
        f_cone_add(S, fjoint(f, el), fjoint(f, ha), 0.04f * Lm, 0.031f * Lm, 0, sk);
        f_cone_add(S, fjoint(f, ha), fpt(f, side ? B1U_FP_FISTR : B1U_FP_FISTL), 0.033f * Lm, 0.043f * Lm, 0, 0.015f * hs);
        if (top >= 0) {
            const b1u_garment *T = &L->garm[top];
            float mt = 2.0f + top;
            int slv = side ? B1U_FP_SLVR : B1U_FP_SLVL;
            float flare = gr >= 0 ? 0.05f + T->flare * 0.5f : T->flare;
            if (T->sleeve > 0.5f) {
                f_cone_add(S, fjoint(f, sh), fjoint(f, el), 0.062f * Lm, 0.054f * Lm, mt, 0);
                f_cone_add(S, fjoint(f, el), fpt(f, slv), 0.054f * Lm, 0.056f * Lm + flare, mt, 0.012f * hs);
            } else if (T->sleeve > 0.05f) {
                f_cone_add(S, fjoint(f, sh), fpt(f, slv), 0.062f * Lm, 0.058f * Lm + flare, mt, 0);
            }
        }
        b1u_pb_place(b, lab);
    }
    /* ---- legs: thigh, shin, foot; trousers */
    for (int side = 0; side < 2; side++) {
        int lab = f_group_begin(S, side ? 4 : 3);
        int hp = side ? 13 : 10, kn = side ? 14 : 11;
        int heel = side ? B1U_FP_HEELR : B1U_FP_HEELL, toe = side ? B1U_FP_TOER : B1U_FP_TOEL;
        f_cone_add(S, fjoint(f, hp), fjoint(f, kn), 0.072f * Lm, 0.054f * Lm, 0, sk);
        f_cone_add(S, fjoint(f, kn), fpt(f, heel), 0.054f * Lm, 0.04f * Lm, 0, sk);
        f_cone_add(S, fpt(f, heel), fpt(f, toe), 0.042f * Lm, 0.03f * Lm, 0, 0.02f * hs);
        if (gp >= 0) {
            const b1u_garment *T = &L->garm[gp];
            int hem = side ? B1U_FP_PHEMR : B1U_FP_PHEML;
            f_cone_add(S, fjoint(f, hp), fjoint(f, kn), 0.084f * Lm + 0.01f, 0.068f * Lm + 0.012f, 2.0f + gp, 0);
            f_cone_add(S, fjoint(f, kn), fpt(f, hem), 0.068f * Lm + 0.012f, 0.068f * Lm + 0.014f + T->flare, 2.0f + gp, 0.01f * hs);
        }
        b1u_pb_place(b, lab);
    }
}

/* garment pattern value (0 base colour, 1 secondary, 2 white) at body-local (u, v) */
static int f_pattern(b1u_pb *b, int pat, int u, int v) {
    switch (pat) {
    case B1U_CPAT_STRIPES: {
        int x = cg2(b, OP_(MUL), v, C(11.0f));
        cg_op(b, OP_(FRACT), x, x, 0, 0);
        cg_op(b, OP_(SSTEP), x, C(0.45f), C(0.55f), x);
        return x;
    }
    case B1U_CPAT_CHECK: {
        int x = cg2(b, OP_(MUL), u, C(9.0f)), y = cg2(b, OP_(MUL), v, C(9.0f));
        cg_op(b, OP_(FLOOR), x, x, 0, 0);
        cg_op(b, OP_(FLOOR), y, y, 0, 0);
        cgi2(b, OP_(ADD), x, y);
        cgi2(b, OP_(MUL), x, C(0.5f));
        cg_op(b, OP_(FRACT), x, x, 0, 0);
        cgi2(b, OP_(MUL), x, C(2.0f));
        cg_f(b, y);
        return x;
    }
    case B1U_CPAT_DOTS: {
        int x = cg2(b, OP_(MUL), u, C(14.0f)), y = cg2(b, OP_(MUL), v, C(14.0f));
        cg_op(b, OP_(FRACT), x, x, 0, 0);
        cg_op(b, OP_(FRACT), y, y, 0, 0);
        cgi2(b, OP_(SUB), x, C(0.5f));
        cgi2(b, OP_(SUB), y, C(0.5f));
        cg_op(b, OP_(LEN2), x, x, y, 0);
        cg_op(b, OP_(SSTEP), x, C(0.24f), C(0.2f), x);
        cg_f(b, y);
        return x;
    }
    case B1U_CPAT_WAVES: { /* seigaiha: overlapping concentric arcs */
        int x = cg2(b, OP_(MUL), u, C(9.0f)), y = cg2(b, OP_(MUL), v, C(18.0f));
        int row = cg1(b, OP_(FLOOR), y);
        cg_op(b, OP_(MUL), row, row, C(0.5f), 0);
        cgi2(b, OP_(ADD), x, row);
        cg_op(b, OP_(FRACT), x, x, 0, 0);
        cg_op(b, OP_(FRACT), y, y, 0, 0);
        cgi2(b, OP_(SUB), x, C(0.5f));
        cg_op(b, OP_(LEN2), x, x, y, 0);
        cgi2(b, OP_(MUL), x, C(3.0f));
        cg_op(b, OP_(FRACT), x, x, 0, 0);
        cg_op(b, OP_(SSTEP), x, C(0.55f), C(0.65f), x);
        FREE(y, row);
        return x;
    }
    case B1U_CPAT_KOI: { /* koi swimming across the cloth: orange bodies with white patches */
        int x = cg2(b, OP_(MUL), u, C(6.5f)), y = cg2(b, OP_(MUL), v, C(6.5f));
        int cx = cg1(b, OP_(FLOOR), x), cy = cg1(b, OP_(FLOOR), y);
        int h = cg2(b, OP_(HASH2), cx, cy);
        int a = cg2(b, OP_(MUL), h, C(6.2831f));
        cg_op(b, OP_(FRACT), x, x, 0, 0);
        cg_op(b, OP_(FRACT), y, y, 0, 0);
        cgi2(b, OP_(SUB), x, C(0.5f));
        cgi2(b, OP_(SUB), y, C(0.5f));
        int ca = cg1(b, OP_(COS), a), sa = cg1(b, OP_(SIN), a);
        int fx = cg2(b, OP_(MUL), x, ca);
        cg_op(b, OP_(MAD), fx, y, sa, fx);
        int fy = cg2(b, OP_(MUL), y, ca);
        cg_op(b, OP_(MAD), fy, x, cg1(b, OP_(NEG), sa), fy);
        /* body ellipse + forked tail behind it */
        int e = cg2(b, OP_(MUL), fx, C(1.0f / 0.3f));
        cgi2(b, OP_(MUL), e, e);
        int e2 = cg2(b, OP_(MUL), fy, C(1.0f / 0.11f));
        cg_op(b, OP_(MAD), e, e2, e2, e);
        int body = cg3(b, OP_(SSTEP), C(1.0f), C(0.8f), e);
        cg_op(b, OP_(ADD), e2, fx, C(0.33f), 0);
        int tl = cg1(b, OP_(ABS), fy);
        cg_op(b, OP_(MAD), tl, e2, C(-0.9f), tl);
        cg_op(b, OP_(SSTEP), tl, C(0.02f), C(0.0f), tl);
        cgi2(b, OP_(MUL), tl, cg3(b, OP_(SSTEP), C(0.12f), C(0.1f), cg1(b, OP_(ABS), e2)));
        cgi2(b, OP_(MAX), body, tl);
        cgi2(b, OP_(MUL), body, cg2(b, OP_(GT), h, C(0.35f)));
        /* white patches on the fish */
        int wp = cg2(b, OP_(NOISE2), cg2(b, OP_(MUL), fx, C(12.0f)), cg3(b, OP_(MAD), fy, C(12.0f), cg2(b, OP_(MUL), h, C(50.0f))));
        cg_op(b, OP_(SSTEP), wp, C(0.05f), C(0.15f), wp);
        cg_op(b, OP_(MAD), body, wp, body, body); /* 1 orange, 2 white */
        FREE(x, y, cx, cy, h, a, ca, sa, fx, fy, e, e2, tl, wp);
        return body;
    }
    default: return cg1(b, OP_(MOV), C(0.0f));
    }
}

/* render every figure into the accumulator, depth-tested against plane 7 */
static void gen_figures_paint(pctx *P) {
    b1u_pb *b = P->b;
    const b1u_scene *sc = P->s;
    for (int f = 0; f < sc->nfigures && f < 2; f++) {
        const b1u_figure_look *L = &sc->figs[f];
        SCOPE_BEGIN
        DBG("fig-start");
        float hs = L->height > 0 ? L->height / 1.75f : 1.0f;
        /* normalised ray */
        int rl = v3len(b, P->rd);
        cg_op(b, OP_(RCP), rl, rl, 0, 0);
        V3 rd = v3scale(b, P->rd, rl);
        cg_f(b, rl);
        /* whole-figure bounding sphere */
        V3 Cb = fpt(f, B1U_FF_BOUND);
        int R = cg_u(B1U_R3_FIGPTS + f * B1U_R3_FIGPTS_SZ + B1U_FF_BRAD * 3);
        V3 oc = v3sub(b, P->ro, Cb);
        int bq = v3dot(b, oc, rd);
        int cc = v3dot(b, oc, oc);
        cg_op(b, OP_(MAD), cc, R, cg1(b, OP_(NEG), R), cc);
        int disc = cg2(b, OP_(MUL), bq, bq);
        cgi2(b, OP_(SUB), disc, cc);
        v3free(b, oc);
        int inb = cg2(b, OP_(GT), disc, C(0.0f));
        int skipf = b1u_pb_label(b);
        b1u_pb_jmp(b, OP_(JNONE), inb, skipf);
        cg_op(b, OP_(MAX), disc, disc, C(0.0f), 0);
        cg_op(b, OP_(SQRT), disc, disc, 0, 0);
        int t = cg2(b, OP_(SUB), cg1(b, OP_(NEG), bq), disc);
        int t1 = cg2(b, OP_(SUB), disc, bq);
        cg_op(b, OP_(MAX), t, t, C(0.05f), 0);
        FREE(bq, cc, disc);
        /* sphere trace */
        fsdf S;
        memset(&S, 0, sizeof S);
        S.P = P;
        S.f = f;
        S.hs = hs;
        S.G = L->girth > 0 ? L->girth : 1.0f;
        S.Lm = L->limb > 0 ? L->limb : 1.0f;
        S.Hd = L->head > 0 ? L->head : 1.0f;
        S.p = v3r(b);
        S.d = cg_r(b);
        S.m = cg_r(b);
        int hit = cg1(b, OP_(MOV), C(0.0f)), done = cg_r(b);
        cg_op(b, OP_(SEL), done, inb, C(0.0f), C(1.0f));
        int mind = cg1(b, OP_(MOV), C(1e3f)), tmin = cg1(b, OP_(MOV), C(0.0f));
        int k = b1u_pb_k(b);
        int top = b1u_pb_label(b), out = b1u_pb_label(b);
        cg_op(b, OP_(KSET), k, 44, 0, 0);
        b1u_pb_place(b, top);
        {
            SCOPE_BEGIN
            cg_op(b, OP_(MAD), S.p.x, rd.x, t, P->ro.x);
            cg_op(b, OP_(MAD), S.p.y, rd.y, t, P->ro.y);
            cg_op(b, OP_(MAD), S.p.z, rd.z, t, P->ro.z);
            S.want_n = 0;
            f_map(&S);
            /* outline: the closest pass of rays that miss, measured in pixels at that depth */
            int dp = cg2(b, OP_(DIV), S.d, t);
            int closer = cg2(b, OP_(LT), dp, mind);
            int nd = cg1(b, OP_(NOT), done);
            cgi2(b, OP_(MUL), closer, nd);
            cg_op(b, OP_(SEL), mind, closer, dp, mind);
            cg_op(b, OP_(SEL), tmin, closer, t, tmin);
            int eps = cg2(b, OP_(MUL), t, C(0.0015f));
            int h = cg2(b, OP_(LT), S.d, eps);
            cgi2(b, OP_(MUL), h, nd);
            cgi2(b, OP_(MAX), hit, h);
            int far = cg2(b, OP_(GT), t, t1);
            cgi2(b, OP_(MAX), done, h);
            cgi2(b, OP_(MAX), done, far);
            cg_op(b, OP_(NOT), nd, done, 0, 0);
            int stp = cg2(b, OP_(MUL), S.d, C(0.85f));
            cg_op(b, OP_(MAD), t, stp, nd, t);
            b1u_pb_jmp(b, OP_(JNONE), nd, out);
            SCOPE_END
        }
        b1u_pb_loop(b, k, top);
        b1u_pb_place(b, out);
        b1u_pb_free_k(b, k);
        /* visibility against the world's depth, and the ink outline */
        int zc = cg2(b, OP_(MUL), t, rd.z);
        int zs = cg1(b, OP_(LDP), 7);
        int vis = cg2(b, OP_(LT), zc, zs);
        cgi2(b, OP_(MUL), vis, hit);
        int ol;
        {
            int pix = cg2(b, OP_(MUL), cg_u(B1U_U_HEIGHT), cg_u(PU_FOCAL));
            cg_op(b, OP_(DIV), pix, C(2.6f), pix, 0);
            int p4 = cg2(b, OP_(MUL), pix, C(0.4f));
            ol = cg3(b, OP_(SSTEP), pix, p4, mind);
            cg_op(b, OP_(MUL), p4, tmin, rd.z, 0);
            cg_op(b, OP_(LT), p4, p4, zs, 0);
            cgi2(b, OP_(MUL), ol, p4);
            cg_op(b, OP_(NOT), p4, hit, 0, 0);
            cgi2(b, OP_(MUL), ol, p4);
            FREE(pix, p4);
        }
        FREE(done, t1, inb, mind, tmin);
        int any = cg2(b, OP_(MAX), vis, ol);
        int skips = b1u_pb_label(b);
        b1u_pb_jmp(b, OP_(JNONE), any, skips);
        {
            SCOPE_BEGIN
            /* final evaluation with normals and material */
            cg_op(b, OP_(MAD), S.p.x, rd.x, t, P->ro.x);
            cg_op(b, OP_(MAD), S.p.y, rd.y, t, P->ro.y);
            cg_op(b, OP_(MAD), S.p.z, rd.z, t, P->ro.z);
            S.want_n = 1;
            S.n = v3r(b);
            DBG("fig-final");
            f_map(&S);
            /* guarded normalise: lanes that missed carry a zero normal and must stay finite */
            V3 nn;
            {
                int l = v3len(b, S.n);
                cg_op(b, OP_(MAX), l, l, C(1e-6f), 0);
                cg_op(b, OP_(RCP), l, l, 0, 0);
                nn = v3scale(b, S.n, l);
                cg_f(b, l);
            }
            v3free(b, S.n);
            /* albedo by material */
            V3 alb = v3mov(b, K3(b, L->skin));
            {
                int e = cg2(b, OP_(EQ), S.m, C(1.0f));
                cg_op(b, OP_(SEL), alb.x, e, C(L->hair[0]), alb.x);
                cg_op(b, OP_(SEL), alb.y, e, C(L->hair[1]), alb.y);
                cg_op(b, OP_(SEL), alb.z, e, C(L->hair[2]), alb.z);
                cg_f(b, e);
            }
            for (int g = 0; g < L->ngarm; g++) {
                const b1u_garment *Gm = &L->garm[g];
                SCOPE_BEGIN
                int e = cg2(b, OP_(EQ), S.m, C(2.0f + g));
                int skg = b1u_pb_label(b);
                b1u_pb_jmp(b, OP_(JNONE), e, skg);
                V3 gc = v3mov(b, K3(b, Gm->color));
                if ((int)Gm->pattern != B1U_CPAT_SOLID) {
                    int lx, ly, lz;
                    f_local(b, S.p, fjoint(f, 0), f, B1U_FF_BODYUP, &lx, &ly, &lz);
                    /* wrap around the body: angle around the body axis as u */
                    int u = cg2(b, OP_(ATAN2), lx, lz);
                    cgi2(b, OP_(MUL), u, C(0.16f));
                    int pv = f_pattern(b, (int)Gm->pattern, u, cg2(b, OP_(MUL), ly, C(1.0f / hs)));
                    int p1 = cg3(b, OP_(SSTEP), C(0.0f), C(1.0f), pv);
                    cg_op(b, OP_(MIX), gc.x, gc.x, C(Gm->color2[0]), p1);
                    cg_op(b, OP_(MIX), gc.y, gc.y, C(Gm->color2[1]), p1);
                    cg_op(b, OP_(MIX), gc.z, gc.z, C(Gm->color2[2]), p1);
                    int p2 = cg3(b, OP_(SSTEP), C(1.0f), C(2.0f), pv);
                    cg_op(b, OP_(MIX), gc.x, gc.x, C(0.97f), p2);
                    cg_op(b, OP_(MIX), gc.y, gc.y, C(0.96f), p2);
                    cg_op(b, OP_(MIX), gc.z, gc.z, C(0.92f), p2);
                }
                /* cloth folds: creases where ridged noise crosses zero */
                {
                    int fn = cg3(b, OP_(NOISE3), cg2(b, OP_(MUL), S.p.x, C(16.0f / hs)), cg2(b, OP_(MUL), S.p.y, C(6.0f / hs)),
                                 cg2(b, OP_(MUL), S.p.z, C(16.0f / hs)));
                    cg_op(b, OP_(ABS), fn, fn, 0, 0);
                    cg_op(b, OP_(SSTEP), fn, C(0.05f), C(0.0f), fn);
                    cg_op(b, OP_(MAD), fn, fn, C(-0.3f), C(1.0f));
                    cgi2(b, OP_(MUL), gc.x, fn);
                    cgi2(b, OP_(MUL), gc.y, fn);
                    cgi2(b, OP_(MUL), gc.z, fn);
                }
                cg_op(b, OP_(SEL), alb.x, e, gc.x, alb.x);
                cg_op(b, OP_(SEL), alb.y, e, gc.y, alb.y);
                cg_op(b, OP_(SEL), alb.z, e, gc.z, alb.z);
                b1u_pb_place(b, skg);
                SCOPE_END
            }
            /* the face: eyes with iris and highlight, brows, mouth (skin near the head front) */
            {
                SCOPE_BEGIN
                int e = cg2(b, OP_(EQ), S.m, C(0.0f));
                int lx, ly, lz;
                f_local(b, S.p, fjoint(f, 3), f, B1U_FF_HEADUP, &lx, &ly, &lz);
                float Hs = S.Hd * hs, es = L->eye_size > 0 ? L->eye_size : 1.0f;
                int front = cg2(b, OP_(GT), lz, C(0.045f * Hs));
                cgi2(b, OP_(MUL), e, front);
                int skf = b1u_pb_label(b);
                b1u_pb_jmp(b, OP_(JNONE), e, skf);
                int ax = cg1(b, OP_(ABS), lx);
                int ex = cg2(b, OP_(SUB), ax, C(0.036f * Hs));
                int ey = cg2(b, OP_(ADD), ly, C(0.006f * Hs)); /* anime eyes sit a little low */
                int ee = cg2(b, OP_(MUL), ex, C(1.0f / (0.017f * Hs * es)));
                cgi2(b, OP_(MUL), ee, ee);
                int t2 = cg2(b, OP_(MUL), ey, C(1.0f / (0.024f * Hs * es)));
                cg_op(b, OP_(MAD), ee, t2, t2, ee);
                int eye = cg3(b, OP_(SSTEP), C(1.0f), C(0.85f), ee);
                cgi2(b, OP_(MUL), eye, e);
                int iris = cg3(b, OP_(SSTEP), C(0.55f), C(0.4f), ee);
                int hl = cg2(b, OP_(ADD), ex, C(0.006f * Hs * es));
                int hy = cg2(b, OP_(SUB), ey, C(0.009f * Hs * es));
                cg_op(b, OP_(LEN2), hl, hl, hy, 0);
                cg_op(b, OP_(SSTEP), hl, C(0.0065f * Hs * es), C(0.004f * Hs * es), hl);
                V3 ec = v3mix(b, v3c(b, 0.08f, 0.06f, 0.10f), K3(b, L->eye_color), iris);
                /* lash line across the top of the eye */
                int lash = cg2(b, OP_(GT), ey, C(0.0f));
                cgi2(b, OP_(MUL), lash, cg3(b, OP_(SSTEP), C(0.45f), C(0.9f), ee));
                cg_op(b, OP_(MIX), ec.x, ec.x, C(0.05f), lash);
                cg_op(b, OP_(MIX), ec.y, ec.y, C(0.04f), lash);
                cg_op(b, OP_(MIX), ec.z, ec.z, C(0.06f), lash);
                cg_op(b, OP_(MIX), ec.x, ec.x, C(1.0f), hl);
                cg_op(b, OP_(MIX), ec.y, ec.y, C(1.0f), hl);
                cg_op(b, OP_(MIX), ec.z, ec.z, C(1.0f), hl);
                cg_op(b, OP_(MIX), alb.x, alb.x, ec.x, eye);
                cg_op(b, OP_(MIX), alb.y, alb.y, ec.y, eye);
                cg_op(b, OP_(MIX), alb.z, alb.z, ec.z, eye);
                /* brows: angled up-out when gentle, down-in when fierce */
                int by = cg2(b, OP_(SUB), ax, C(0.034f * Hs));
                cg_op(b, OP_(MUL), by, by, C(0.25f + 0.25f * L->brow), 0);
                cg_op(b, OP_(ADD), by, by, C(0.04f * Hs * (0.8f + 0.2f * es)), 0);
                cg_op(b, OP_(SUB), by, ly, by, 0);
                cg_op(b, OP_(ABS), by, by, 0, 0);
                int brow = cg3(b, OP_(SSTEP), C(0.0048f * Hs), C(0.003f * Hs), by);
                cgi2(b, OP_(MUL), brow, cg3(b, OP_(SSTEP), C(0.06f * Hs), C(0.052f * Hs), ax));
                cgi2(b, OP_(MUL), brow, cg3(b, OP_(SSTEP), C(0.012f * Hs), C(0.018f * Hs), ax));
                cgi2(b, OP_(MUL), brow, e);
                /* mouth: a short line under the nose */
                int my = cg2(b, OP_(ADD), ly, C(0.05f * Hs));
                cg_op(b, OP_(ABS), my, my, 0, 0);
                int mouth = cg3(b, OP_(SSTEP), C(0.0035f * Hs), C(0.002f * Hs), my);
                cgi2(b, OP_(MUL), mouth, cg3(b, OP_(SSTEP), C(0.016f * Hs), C(0.011f * Hs), ax));
                cgi2(b, OP_(MUL), mouth, e);
                cgi2(b, OP_(MAX), brow, mouth);
                V3 dk = v3c(b, L->hair[0] * 0.5f, L->hair[1] * 0.45f, L->hair[2] * 0.5f);
                cg_op(b, OP_(MIX), alb.x, alb.x, dk.x, brow);
                cg_op(b, OP_(MIX), alb.y, alb.y, dk.y, brow);
                cg_op(b, OP_(MIX), alb.z, alb.z, dk.z, brow);
                /* blush */
                int bx = cg2(b, OP_(SUB), ax, C(0.045f * Hs));
                int byy = cg2(b, OP_(ADD), ly, C(0.022f * Hs));
                cg_op(b, OP_(LEN2), bx, bx, byy, 0);
                cg_op(b, OP_(SSTEP), bx, C(0.016f * Hs), C(0.004f * Hs), bx);
                cgi2(b, OP_(MUL), bx, e);
                cgi2(b, OP_(MUL), bx, C(0.25f));
                cg_op(b, OP_(MIX), alb.x, alb.x, C(1.0f), bx);
                cg_op(b, OP_(MIX), alb.y, alb.y, C(0.55f), bx);
                cg_op(b, OP_(MIX), alb.z, alb.z, C(0.55f), bx);
                b1u_pb_place(b, skf);
                SCOPE_END
            }
            /* light: the world's sun through the canopy, cel bands, cool fill, warm rim */
            const palette *pl = &P->pal;
            int ndl = cg2(b, OP_(MUL), nn.x, C(P->L[0]));
            cg_op(b, OP_(MAD), ndl, nn.y, C(P->L[1]), ndl);
            cg_op(b, OP_(MAD), ndl, nn.z, C(P->L[2]), ndl);
            int lit = cg3(b, OP_(SSTEP), C(-0.02f), C(0.1f), ndl);
            int dl = dapple(P, S.p);
            cgi2(b, OP_(MUL), lit, dl);
            int nv = cg2(b, OP_(MUL), nn.x, rd.x);
            cg_op(b, OP_(MAD), nv, nn.y, rd.y, nv);
            cg_op(b, OP_(MAD), nv, nn.z, rd.z, nv);
            cg_op(b, OP_(ABS), nv, nv, 0, 0);
            int rim = cg2(b, OP_(SUB), C(1.0f), nv);
            cg_op(b, OP_(POW), rim, rim, C(3.0f), 0);
            cgi2(b, OP_(MUL), rim, C(0.45f));
            cgi2(b, OP_(MUL), rim, cg3(b, OP_(MAD), dl, C(0.7f), C(0.3f)));
            V3 lc = v3mix(b, K3(b, pl->shadow), K3(b, pl->sun), lit);
            cg_op(b, OP_(MAD), lc.x, C(pl->amb[0] * 0.35f), C(1.0f), lc.x);
            cg_op(b, OP_(MAD), lc.y, C(pl->amb[1] * 0.35f), C(1.0f), lc.y);
            cg_op(b, OP_(MAD), lc.z, C(pl->amb[2] * 0.35f), C(1.0f), lc.z);
            V3 col = v3mul(b, alb, lc);
            cg_op(b, OP_(MAD), col.x, rim, C(pl->hi_tint[0]), col.x);
            cg_op(b, OP_(MAD), col.y, rim, C(pl->hi_tint[1]), col.y);
            cg_op(b, OP_(MAD), col.z, rim, C(pl->hi_tint[2]), col.z);
            /* inked contours at grazing angles inside the silhouette */
            int cont = cg3(b, OP_(SSTEP), C(0.22f), C(0.1f), nv);
            cgi2(b, OP_(MUL), cont, C(0.85f));
            cg_op(b, OP_(MAX), cont, cont, ol, 0);
            V3 ink = v3c(b, 0.08f, 0.06f, 0.09f);
            cg_op(b, OP_(MIX), col.x, col.x, ink.x, cont);
            cg_op(b, OP_(MIX), col.y, col.y, ink.y, cont);
            cg_op(b, OP_(MIX), col.z, col.z, ink.z, cont);
            /* a little of the world's haze at distance */
            int hz = cg2(b, OP_(MUL), zc, C(-0.012f));
            cg_op(b, OP_(EXP), hz, hz, 0, 0);
            cg_op(b, OP_(SUB), hz, C(1.0f), hz, 0);
            cg_op(b, OP_(MIX), col.x, col.x, C(pl->haze[0]), hz);
            cg_op(b, OP_(MIX), col.y, col.y, C(pl->haze[1]), hz);
            cg_op(b, OP_(MIX), col.z, col.z, C(pl->haze[2]), hz);
            /* outline-only pixels are pure ink */
            int oo = cg2(b, OP_(GT), ol, vis);
            cg_op(b, OP_(SEL), col.x, oo, ink.x, col.x);
            cg_op(b, OP_(SEL), col.y, oo, ink.y, col.y);
            cg_op(b, OP_(SEL), col.z, oo, ink.z, col.z);
            acc_over(b, any, col);
            cg_op(b, OP_(SEL), zs, vis, zc, zs);
            cg_op(b, OP_(STP), 7, zs, 0, 0);
            SCOPE_END
        }
        b1u_pb_place(b, skips);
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
        cgi2(b, OP_(AND), ok, above);
        cgi2(b, OP_(AND), ok, front);
        cgi2(b, OP_(AND), ok, closer);
        cg_op(b, OP_(SEL), tb, ok, th, tb);
        cg_op(b, OP_(SEL), id, ok, C((float)(1 + i)), id);
        FREE(ox, oz, a, hb, c, disc, ac, ok, th, yh, above, front, closer);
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
        cg_op(b, OP_(SEL), tb, ok, tn, tb);
        cg_op(b, OP_(SEL), id, ok, C((float)(100 + i)), id);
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
            V3 alb = bark_tex(P, p, n, T, dist);
            int light = dapple(P, p);
            int ao = cg3(b, OP_(SSTEP), C(-0.2f), C(1.6f), p.y);
            cg_op(b, OP_(MAD), ao, ao, C(0.5f), C(0.5f));
            V3 c = shade(P, alb, n, light, ao);
            /* rim light on the sun-facing edge */
            int rim = cg2(b, OP_(MUL), n.x, P->rd.z);
            cg_op(b, OP_(MUL), rim, rim, C(P->L[0] > 0 ? 1.0f : -1.0f), 0);
            cg_op(b, OP_(SSTEP), rim, C(0.75f), C(0.98f), rim);
            cgi2(b, OP_(MUL), rim, light);
            cgi2(b, OP_(MUL), rim, C(0.35f));
            V3 rc = K3(b, pl->hi_tint);
            cg_op(b, OP_(MIX), c.x, c.x, rc.x, rim); cg_op(b, OP_(MIX), c.y, c.y, rc.y, rim); cg_op(b, OP_(MIX), c.z, c.z, rc.z, rim);
            V3 sel = v3sel(b, is, c, G);
            v3into(b, G, sel);
            v3free(b, n); v3free(b, alb); v3free(b, c);
            FREE(light, ao, rim);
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
            V3 alb = masonry_tex(P, u, v, yf, cg_c(b, B->y1), p.y, dist, B->moss);
            int light = dapple(P, p);
            int ao = cg3(b, OP_(SSTEP), C(-0.05f), C(0.5f), p.y);
            cg_op(b, OP_(MAD), ao, ao, C(0.45f), C(0.55f));
            V3 c = shade(P, alb, n, light, ao);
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
    /* ---- generated characters, depth-composited into the world ---- */
    gen_figures_paint(P);
    /* ---- far forest wall ---- */
    /* far wall: a tall forest edge, or a low distant treeline when the world opens up */
    const int open_world = P->s->biome == B1U_BIOME_MEADOW || P->s->biome == B1U_BIOME_SHORE || (P->s->wfeat & B1U_WF_MOUNTAINS);
    leafspec far = {46.0f, 1.3f, 0.5f, 1, open_world ? 1.8f : 10.0f, 0.0f};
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
    leafspec mid = {28.0f, 2.0f, 0.28f, 3, -3.4f + db, 0.0f};
    if (biome == B1U_BIOME_GLADE || biome == B1U_BIOME_FOREST) leaf_layer(P, &mid);

    DBG("midcanopy");
    /* ---- side masses and overhead canopy framing the clearing ---- */
    leafspec side2 = {16.0f, 2.6f, 0.16f, 3, -2.1f + db, 0.05f};
    if (biome == B1U_BIOME_GLADE || biome == B1U_BIOME_FOREST) leaf_layer(P, &side2);
    leafspec side = {9.5f, 3.0f, 0.04f, 3, -1.7f + db * 0.6f - (biome == B1U_BIOME_SHORE ? 0.6f : 0.0f), 0.08f};
    if (biome != B1U_BIOME_MEADOW) leaf_layer(P, &side);
    leafspec canopy = {6.5f, 3.4f, 0.0f, 0, 4.9f, 0.0f};
    if (biome != B1U_BIOME_MEADOW) leaf_layer(P, &canopy);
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
        cgi2(b, OP_(MUL), rays, C(pl->night ? 0.18f : 0.42f));
        V3 lc = K3(b, pl->hi_tint);
        acc_add(b, lc, rays);
        cg_op(b, OP_(STP), 12, rays, 0, 0);
        FREE(dx, dy, d, ang, na, rays, na2, r2, fall, down, occ, vis, glow);
    }
    /* ---- foreground bushes with blossoms, grass blades ---- */
    leafspec fg = {2.2f, 4.6f, 0.0f, 2, -2.1f, 0.0f};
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
 * on its own parallax plane. The floor is polished boards reflecting the hall (one bounce).
 */
#define CW 2.1f
#define CH 3.0f
#define BAY 3.2f    /* window bay / ceiling beam period */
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
    int open = rect(b, zl, y, 0.22f, BAY - 0.22f, 0.9f, 2.62f, aa);
    /* distance to the nearest frame member: opening border, meeting rail, transom bar */
    int d0 = cg2(b, OP_(SUB), zl, C(0.22f));
    int d1 = cg2(b, OP_(SUB), C(BAY - 0.22f), zl);
    cgi2(b, OP_(MIN), d0, d1);
    cg_op(b, OP_(SUB), d1, y, C(0.9f), 0);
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
static void outside_view(pctx *P, V3 p, V3 rd, V3 o, int lite) {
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
    c_addk(b, o, 1.0f, 0.66f, 0.40f, halo);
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
        free_voro(b, v);
        FREE(w, el);
        V3 tcol = v3mov(b, K3(b, P->cp.tree));
        c_mul(b, tcol, tone);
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
    {
        int pos = cg_r(b);
        int ts[4] = {tf, tc, tl, tr};
        for (int k = 0; k < 4; k++) {
            cg_op(b, OP_(GT), pos, ts[k], C(0.0f), 0);
            cg_op(b, OP_(SEL), ts[k], pos, ts[k], C(1e9f));
        }
        cg_f(b, pos);
    }
    int t = cg2(b, OP_(MIN), tf, tc);
    cgi2(b, OP_(MIN), t, tl);
    cgi2(b, OP_(MIN), t, tr);
    int isf = cg2(b, OP_(EQ), t, tf), isc = cg2(b, OP_(EQ), t, tc), isl = cg2(b, OP_(EQ), t, tl), isr = cg2(b, OP_(EQ), t, tr);
    FREE(tf, tc, tl, tr);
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
        int tube = rect(b, ax, zb, -1.0f, 0.075f, -1.0f, 0.57f, aa);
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
            outside_view(P, p, rd, o, is_reflection);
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
            int m = cg2(b, OP_(ADD), C(0.88f), aa);
            cg_op(b, OP_(SSTEP), m, m, C(0.88f), p.y);
            c_mix(b, c, P->cp.wainscot[0] * 1.03f, P->cp.wainscot[1] * 1.03f, P->cp.wainscot[2] * 1.03f, m);
            cg_f(b, m);
            m = band(b, p.y, 0.84f, 0.92f, aa);
            c_mix(b, c, 0.88f, 0.86f, 0.82f, m);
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
    FREE(sv, bnc, ndl, ao, isc, isl, isr);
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
            int tm = cg2(b, OP_(MIN), t, C(16.0f));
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
            cg_op(b, OP_(MAD), j, j, C(0.10f), C(0.95f));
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
        cg_op(b, OP_(MAD), dot, dot, C(-pp->halftone), C(1.0f));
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
        PS("corr.motes", &c->motes, 1);
    } else {
        PS("pal.sky_top", p->sky_top, 3); PS("pal.sky_horizon", p->sky_hor, 3); PS("pal.sun", p->sun, 3);
        PS("pal.ambient", p->amb, 3); PS("pal.shadow", p->shadow, 3); PS("pal.haze", p->haze, 3);
        PS("pal.leaf_dark", p->leaf_dark, 3); PS("pal.leaf_mid", p->leaf_mid, 3); PS("pal.leaf_hi", p->leaf_hi, 3);
        PS("pal.leaf_far", p->leaf_far, 3); PS("pal.grass_dark", p->grass_dark, 3); PS("pal.grass_mid", p->grass_mid, 3);
        PS("pal.grass_hi", p->grass_hi, 3); PS("pal.stone", p->stone, 3); PS("pal.stone_dark", p->stone_dark, 3);
        PS("pal.moss", p->moss, 3); PS("pal.bark", p->bark, 3); PS("pal.bark_dark", p->bark_dark, 3);
        PS("pal.soil", p->soil, 3); PS("pal.flower0", p->flowers[0], 3); PS("pal.flower1", p->flowers[1], 3);
        PS("pal.flower2", p->flowers[2], 3); PS("pal.flower3", p->flowers[3], 3);
    }
    PS("post.exposure", &p->exposure, 1); PS("post.hi_tint", p->hi_tint, 3); PS("post.lo_tint", p->lo_tint, 3);
    PS("post.bloom", &q->bloom, 1); PS("post.saturation", &q->saturation, 1); PS("post.grain", &q->grain, 1);
    PS("post.halftone", &q->halftone, 1); PS("post.vignette", &q->vignette, 1); PS("post.fringe", &q->fringe, 1);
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
    P->pp = (postp){0.06f, 1.12f, 0.045f, 0.07f, 0.55f, 0.0025f};
    if (s->paint_tmpl == B1U_PT_CORRIDOR) {
        P->pal.exposure = 1.05f;
        s3(P->pal.hi_tint, 1.0f, 0.86f, 0.80f);
        s3(P->pal.lo_tint, 0.20f, 0.18f, 0.42f);
        P->pp.bloom = 0.04f;
        cparams *c = &P->cp;
        s3(c->sun, 2.1f, 1.12f, 0.52f);
        c->sun_slope[0] = 0.27f;
        c->sun_slope[1] = 0.58f;
        s3(c->ambient, 0.27f, 0.27f, 0.47f);
        s3(c->bounce, 0.26f, 0.156f, 0.109f);
        s3(c->wall, 0.80f, 0.77f, 0.72f);
        s3(c->wainscot, 0.54f, 0.58f, 0.64f);
        s3(c->window_wall, 0.78f, 0.74f, 0.70f);
        s3(c->floor_a, 0.48f, 0.31f, 0.20f);
        s3(c->floor_b, 0.68f, 0.47f, 0.30f);
        s3(c->door, 0.50f, 0.35f, 0.25f);
        s3(c->curtain, 0.97f, 0.91f, 0.80f);
        s3(c->sky_hor, 1.0f, 0.56f, 0.36f);
        s3(c->sky_top, 0.46f, 0.42f, 0.80f);
        s3(c->tree, 0.06f, 0.09f, 0.12f);
        s3(c->tree_rim, 0.95f, 0.52f, 0.30f);
        c->shaft[0] = 1.0f; c->shaft[1] = 0.54f; c->shaft[2] = 0.26f; c->shaft[3] = 0.045f;
        c->haze[0] = 0.98f; c->haze[1] = 0.70f; c->haze[2] = 0.60f; c->haze[3] = 0.024f;
        c->motes = 0.9f;
        c->gloss = 1.0f;
    }
    pspec sp[MAX_SPECS];
    int n = param_specs(P, sp);
    for (int i = 0; i < n; i++) {
        const b1u_param *o = b1u_scene_param_find(s, sp[i].name);
        if (!o) continue;
        for (int k = 0; k < sp[i].n && k < o->n; k++) sp[i].v[k] = o->v[k];
    }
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
    out->nplanes = 14;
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
    b1u_pb_op(&pb, OP_(BARRIER), 0, 0, 0, 0);
    pb.regs_used = 0;
    gen_post(&P, 1);
    b1u_pb_op(&pb, OP_(HALT), 0, 0, 0, 0);
    int rc = b1u_pb_finish(&pb);
    if (rc) snprintf(err, errn, "compile_paint: %s", pb.errmsg);
    b1u_pb_free(&pb);
    b1u_program_meta(out, "compiler", "b1u-paint/1");
    b1u_program_meta(out, "prompt", s->prompt);
    b1u_program_meta(out, "template", s->paint_tmpl == B1U_PT_CORRIDOR ? "corridor" : "forest");
    return rc;
}

void b1u_animate_paint(const b1u_scene *s, b1u_fabric *f, float t, int frame) {
    float *U = f->uniforms;
    U[B1U_U_TIME] = t;
    U[B1U_U_FRAME] = (float)frame;
    float spd = s->cam_speed > 0 ? s->cam_speed : 1.0f;
    if (s->paint_tmpl == B1U_PT_CORRIDOR) {
        /* slow push down the hall */
        U[B1U_U_CAMX] = 0.35f + 0.05f * sinf(t * 0.3f);
        U[B1U_U_CAMY] = 1.45f;
        U[B1U_U_CAMZ] = 0.5f + 0.35f * t * spd;
        U[PU_FOCAL] = 1.05f;
        U[PU_HZ] = -0.02f;
    } else {
        /* slow dolly along the path with a breathing sway */
        U[B1U_U_CAMX] = 0.15f * sinf(t * 0.21f);
        U[B1U_U_CAMY] = 1.45f + 0.03f * sinf(t * 0.5f);
        U[B1U_U_CAMZ] = 0.0f + 0.22f * t * spd;
        U[PU_FOCAL] = 1.2f;
        U[PU_HZ] = -0.16f;
        if (s->nfigures > 0) {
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
                b1u_pose_at(s->fig_mode > 0 ? s->fig_mode : B1U_SOLO_IDLE, t, s->tempo, s->seed + f, root, heading, J);
                float hs = s->figs[f].height > 0 ? s->figs[f].height / 1.75f : 1.0f;
                for (int j = 0; j < 16; j++) {
                    float *o = &U[B1U_R3_FIG + (f * B1U_FIG_JOINTS + j) * 3];
                    o[0] = root[0] + (J[j][0] - root[0]) * hs;
                    o[1] = J[j][1] * hs;
                    o[2] = root[2] + (J[j][2] - root[2]) * hs;
                }
            }
            b1u_fig_build(s, U, t);
        }
    }
    U[PU_WIND] = t * 0.9f;
    U[PU_SUNSX] = s->sky == B1U_SKY_SUNSET || s->sky == B1U_SKY_DAWN ? -0.6f : 0.12f;
    U[PU_SUNSY] = s->sky == B1U_SKY_SUNSET || s->sky == B1U_SKY_DAWN ? 0.25f : 0.95f;
    U[PU_FLICK] = sinf(t * 2.3f) * sinf(t * 1.7f + 1.0f);
}
