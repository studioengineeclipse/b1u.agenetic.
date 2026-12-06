/* Host-side per-frame animation for 3D scenes: camera paths, sun, music phase, figures. */
#include "b1u/choreo.h"
#include "b1u/scene.h"

#include <string.h>

float b1u_terrain_height(const b1u_scene *s, const uint8_t *perm, float x, float z);

/* exact mirror of gen_terrain_height(detail = 1) so objects sit on the rendered ground */
float b1u_terrain_height(const b1u_scene *s, const uint8_t *perm, float x, float z) {
    float sc = s->terrain_scale > 0 ? s->terrain_scale : 0.08f;
    float X = x * sc, Z = z * sc;
    switch (s->terrain) {
    case B1U_TER_NONE:
    case B1U_TER_PLANE: return 0.0f;
    case B1U_TER_MOUNTAINS: {
        float n0 = b1u_fbm2(perm, X, Z, 7);
        float n = fabsf(n0);
        float r = fmaxf(1.0f - 2.2f * n, 0.0f);
        r *= r;
        float rad = sqrtf(x * x + z * z);
        float fall = b1u_smoothstep(4.0f, 28.0f, rad);
        float lo = n0 * 0.15f;
        return (lo + (r - lo) * fall) * s->terrain_height;
    }
    case B1U_TER_DUNES: {
        float n = b1u_fbm2(perm, X, Z, 7);
        float w = X * 2.2f + n * 3.0f + Z * 0.7f;
        float sn = sinf(w) * 0.5f + 0.5f;
        sn *= sn;
        return (n * 0.5f + sn) * s->terrain_height;
    }
    case B1U_TER_ISLANDS: return b1u_fbm2(perm, X, Z, 7) * s->terrain_height * 2.0f - s->terrain_height * 0.15f;
    default: return b1u_fbm2(perm, X, Z, 7) * s->terrain_height;
    }
}

static void norm3(float *v);

/* Character build: from the 16 joints already in the uniforms, derive each figure's body
 * frames and the points its clothes and features hang from (fists, toes, heels, sleeve and
 * trouser hems, jacket hem, belt, knot and tails, hair mass, chin), then bounding spheres
 * per limb group that enclose all of it. Shared by fights and solo figures. */
void b1u_fig_build(const b1u_scene *s, float *U, float t) {
    static const int groups[5][6] = {{0, 1, 2, 3, 4, 7}, {4, 5, 6, -1, -1, -1}, {7, 8, 9, -1, -1, -1},
                                     {10, 11, 12, -1, -1, -1}, {13, 14, 15, -1, -1, -1}};
    static const int gpts[5][20] = {{B1U_FP_HEM, B1U_FP_BELT, B1U_FP_TAILL, B1U_FP_TAILR, B1U_FP_KNOT, B1U_FP_HAIR, B1U_FP_CHIN,
                                     B1U_FP_ROBEHEM, B1U_FP_SKIRTHEM, B1U_FP_CAPETOP, B1U_FP_CAPEBOT, B1U_FP_EARTL, B1U_FP_EARTR,
                                     B1U_FP_HORNTL, B1U_FP_HORNTR, B1U_FP_TAIL1, B1U_FP_TAIL2, B1U_FP_TAIL3, -1},
                                   {B1U_FP_FISTL, B1U_FP_SLVL, -1}, {B1U_FP_FISTR, B1U_FP_SLVR, -1},
                                   {B1U_FP_TOEL, B1U_FP_PHEML, B1U_FP_HEELL, -1}, {B1U_FP_TOER, B1U_FP_PHEMR, B1U_FP_HEELR, -1}};
    static const float thick[5] = {0.27f, 0.12f, 0.12f, 0.14f, 0.14f};
    for (int fg = 0; fg < s->nfigures && fg < 2; fg++) {
        float hs = s->figs[fg].height > 0 ? s->figs[fg].height / 1.75f : 1.0f;
        float J[16][3];
        for (int j = 0; j < 16; j++)
            for (int a = 0; a < 3; a++) J[j][a] = U[B1U_R3_FIG + (fg * B1U_FIG_JOINTS + j) * 3 + a];
        float *O = &U[B1U_R3_FIGPTS + fg * B1U_R3_FIGPTS_SZ];
#define SETP(k, x, y, z) (O[(k) * 3] = (x), O[(k) * 3 + 1] = (y), O[(k) * 3 + 2] = (z))
        /* facing: perpendicular to the shoulders, toward the opponent / where the knees bend */
        float sv[3] = {J[7][0] - J[4][0], 0, J[7][2] - J[4][2]};
        float f[3] = {sv[2], 0, -sv[0]};
        if (f[0] * f[0] + f[2] * f[2] < 1e-8f) { f[0] = 0; f[2] = 1; }
        norm3(f);
        float cue = 0;
        for (int l = 0; l < 2; l++) {
            int hp = l ? 13 : 10, kn = l ? 14 : 11, ft = l ? 15 : 12;
            cue += (J[kn][0] - 0.5f * (J[hp][0] + J[ft][0])) * f[0] + (J[kn][2] - 0.5f * (J[hp][2] + J[ft][2])) * f[2];
        }
        if (s->nfigures == 2 && s->fig_mode == 0) { /* fighters face each other */
            int op = 1 - fg;
            float dx = U[B1U_R3_FIG + (op * B1U_FIG_JOINTS) * 3] - J[0][0], dz = U[B1U_R3_FIG + (op * B1U_FIG_JOINTS) * 3 + 2] - J[0][2];
            cue = dx * f[0] + dz * f[2];
        }
        if (cue < 0) { f[0] = -f[0]; f[2] = -f[2]; }
        float side[3] = {f[2], 0, -f[0]};
        float hu[3] = {J[3][0] - J[2][0], J[3][1] - J[2][1], J[3][2] - J[2][2]};
        norm3(hu);
        float bu[3] = {J[1][0] - J[0][0], J[1][1] - J[0][1], J[1][2] - J[0][2]};
        norm3(bu);
        /* fists: knuckles beyond the wrist along the forearm */
        for (int l = 0; l < 2; l++) {
            int el = l ? 8 : 5, ha = l ? 9 : 6;
            float d[3] = {J[ha][0] - J[el][0], J[ha][1] - J[el][1], J[ha][2] - J[el][2]};
            norm3(d);
            SETP(l ? B1U_FP_FISTR : B1U_FP_FISTL, J[ha][0] + d[0] * 0.07f * hs, J[ha][1] + d[1] * 0.07f * hs, J[ha][2] + d[2] * 0.07f * hs);
            /* sleeve end follows the outermost top's sleeve length */
            float sl = 0.8f;
            const b1u_figure_look *Lk = &s->figs[fg];
            for (int g = 0; g < Lk->ngarm && g < B1U_MAX_GARM; g++)
                if ((int)Lk->garm[g].type == B1U_GARM_JACKET || (int)Lk->garm[g].type == B1U_GARM_ROBE) sl = Lk->garm[g].sleeve;
            int sh = l ? 7 : 4;
            float a0[3], a1[3], u2;
            if (sl <= 0.5f) { u2 = sl * 2.0f; for (int a = 0; a < 3; a++) { a0[a] = J[sh][a]; a1[a] = J[el][a]; } }
            else { u2 = (sl - 0.5f) * 1.7f; for (int a = 0; a < 3; a++) { a0[a] = J[el][a]; a1[a] = J[ha][a]; } }
            SETP(l ? B1U_FP_SLVR : B1U_FP_SLVL, a0[0] + (a1[0] - a0[0]) * u2, a0[1] + (a1[1] - a0[1]) * u2, a0[2] + (a1[2] - a0[2]) * u2);
        }
        /* the held weapon, in the right fist. With both hands on the grip (a fight's guard and
         * cuts) the blade runs from the left hand through the right; held in one hand it leans
         * forward from the forearm, so a lowered sword points ahead of the feet. The edge
         * faces the forearm's side of the blade, and a katana bows toward it. */
        {
            const int wp = s->figs[fg].weapon;
            const float *fr = &O[B1U_FP_FISTR * 3];
            float d[3] = {J[9][0] - J[8][0], J[9][1] - J[8][1], J[9][2] - J[8][2]};
            norm3(d);
            float w1[3] = {d[0] + f[0], d[1], d[2] + f[2]}, w2[3] = {J[9][0] - J[6][0], J[9][1] - J[6][1], J[9][2] - J[6][2]};
            float hd = sqrtf(w2[0] * w2[0] + w2[1] * w2[1] + w2[2] * w2[2]) / hs;
            norm3(w1);
            norm3(w2);
            float two = b1u_smoothstep(0.0f, 1.0f, (0.34f - hd) / 0.1f);
            if (wp == B1U_WPN_SPEAR || wp == B1U_WPN_STAFF) two = b1u_smoothstep(0.0f, 1.0f, (0.62f - hd) / 0.14f);
            if (wp == B1U_WPN_DAGGER || !(s->nfigures == 2 && s->fig_mode == 0)) two = 0; /* both hands only in a fight's guard */
            float w[3] = {w1[0] + (w2[0] - w1[0]) * two, w1[1] + (w2[1] - w1[1]) * two, w1[2] + (w2[2] - w1[2]) * two};
            norm3(w);
            float dw = d[0] * w[0] + d[1] * w[1] + d[2] * w[2];
            float e[3] = {d[0] - w[0] * dw, d[1] - w[1] * dw, d[2] - w[2] * dw};
            if (e[0] * e[0] + e[1] * e[1] + e[2] * e[2] < 1e-6f) { e[0] = 0; e[1] = -1; e[2] = 0; }
            norm3(e);
            /* grip below the fist, guard above it, blade length, bow */
            float gb = 0, gg = 0, bl = 0, bm = 0.5f, bow = 0;
            switch (wp) {
            case B1U_WPN_KATANA: gb = 0.19f; gg = 0.06f; bl = 0.72f; bow = 0.022f; break;
            case B1U_WPN_SWORD: gb = 0.12f; gg = 0.06f; bl = 0.8f; break;
            case B1U_WPN_DAGGER: gb = 0.06f; gg = 0.05f; bl = 0.26f; break;
            case B1U_WPN_SPEAR: gb = 1.0f; gg = 0.78f; bl = 0.3f; bm = 0.3f; break;
            case B1U_WPN_STAFF: gb = 0.9f; gg = 0.7f; bl = 0.0f; break;
            case B1U_WPN_BEAM: gb = 0.14f; gg = 0.07f; bl = 0.95f; break;
            default: break;
            }
            gb *= hs, gg *= hs, bl *= hs, bow *= hs;
            SETP(B1U_FP_WPNB, fr[0] - w[0] * gb, fr[1] - w[1] * gb, fr[2] - w[2] * gb);
            float g3[3] = {fr[0] + w[0] * gg, fr[1] + w[1] * gg, fr[2] + w[2] * gg};
            SETP(B1U_FP_WPNG, g3[0], g3[1], g3[2]);
            SETP(B1U_FP_WPNM, g3[0] + w[0] * bl * bm + e[0] * bow, g3[1] + w[1] * bl * bm + e[1] * bow, g3[2] + w[2] * bl * bm + e[2] * bow);
            SETP(B1U_FP_WPNT, g3[0] + w[0] * bl, g3[1] + w[1] * bl, g3[2] + w[2] * bl);
        }
        /* feet: heel and toe around the ground joint; trouser hems above the ankle */
        for (int l = 0; l < 2; l++) {
            int kn = l ? 14 : 11, ft = l ? 15 : 12;
            SETP(l ? B1U_FP_TOER : B1U_FP_TOEL, J[ft][0] + f[0] * 0.13f * hs, J[ft][1] + 0.035f * hs, J[ft][2] + f[2] * 0.13f * hs);
            SETP(l ? B1U_FP_HEELR : B1U_FP_HEELL, J[ft][0] - f[0] * 0.035f * hs, J[ft][1] + 0.05f * hs, J[ft][2] - f[2] * 0.035f * hs);
            float pl = 0.8f;
            for (int g = 0; g < s->figs[fg].ngarm && g < B1U_MAX_GARM; g++)
                if ((int)s->figs[fg].garm[g].type == B1U_GARM_PANTS) pl = s->figs[fg].garm[g].length;
            SETP(l ? B1U_FP_PHEMR : B1U_FP_PHEML, J[kn][0] + (J[ft][0] - J[kn][0]) * pl, J[kn][1] + (J[ft][1] - J[kn][1]) * pl,
                 J[kn][2] + (J[ft][2] - J[kn][2]) * pl);
        }
        /* jacket hem below the hips, belt, knot in front, two tails swinging a little */
        SETP(B1U_FP_HEM, J[0][0] - bu[0] * 0.2f * hs, J[0][1] - bu[1] * 0.2f * hs, J[0][2] - bu[2] * 0.2f * hs);
        float bc[3] = {J[0][0] + bu[0] * 0.03f * hs, J[0][1] + bu[1] * 0.03f * hs, J[0][2] + bu[2] * 0.03f * hs};
        SETP(B1U_FP_BELT, bc[0], bc[1], bc[2]);
        float kn3[3] = {bc[0] + f[0] * 0.14f * hs, bc[1], bc[2] + f[2] * 0.14f * hs};
        SETP(B1U_FP_KNOT, kn3[0], kn3[1], kn3[2]);
        float sw = 0.03f * sinf(t * 7.0f + fg * 2.0f);
        for (int l = 0; l < 2; l++) {
            float sd = (l ? 1.0f : -1.0f) * 0.04f * hs;
            SETP(l ? B1U_FP_TAILR : B1U_FP_TAILL, kn3[0] + side[0] * sd + f[0] * (0.05f + sw) * hs, kn3[1] - 0.2f * hs,
                 kn3[2] + side[2] * sd + f[2] * (0.05f + sw) * hs);
        }
        /* hair mass sits up and back on the skull; chin forward and down */
        SETP(B1U_FP_HAIR, J[3][0] + hu[0] * 0.022f * hs - f[0] * 0.022f * hs, J[3][1] + hu[1] * 0.022f * hs,
             J[3][2] + hu[2] * 0.022f * hs - f[2] * 0.022f * hs);
        SETP(B1U_FP_CHIN, J[3][0] - hu[0] * 0.075f * hs + f[0] * 0.04f * hs, J[3][1] - hu[1] * 0.075f * hs,
             J[3][2] - hu[2] * 0.075f * hs + f[2] * 0.04f * hs);
        /* genome attachments: robe and skirt hems, cape, ears, horns, tail */
        {
            const b1u_figure_look *Lk = &s->figs[fg];
            float rl = 0.9f, kl = 0.55f, cl = 0.75f;
            for (int g = 0; g < Lk->ngarm && g < B1U_MAX_GARM; g++) {
                int ty = (int)Lk->garm[g].type;
                if (ty == B1U_GARM_ROBE) rl = Lk->garm[g].length;
                if (ty == B1U_GARM_SKIRT) kl = Lk->garm[g].length;
                if (ty == B1U_GARM_CAPE) cl = Lk->garm[g].length;
            }
            SETP(B1U_FP_ROBEHEM, J[0][0] - bu[0] * rl * hs, J[0][1] - bu[1] * rl * hs, J[0][2] - bu[2] * rl * hs);
            SETP(B1U_FP_SKIRTHEM, J[0][0] - bu[0] * kl * hs, J[0][1] - bu[1] * kl * hs, J[0][2] - bu[2] * kl * hs);
            SETP(B1U_FP_CAPETOP, J[1][0] - f[0] * 0.11f * hs + bu[0] * 0.05f * hs, J[1][1] + bu[1] * 0.05f * hs,
                 J[1][2] - f[2] * 0.11f * hs + bu[2] * 0.05f * hs);
            float cs = 0.05f * sinf(t * 1.6f + fg); /* the cape lifts a little in the air */
            SETP(B1U_FP_CAPEBOT, J[0][0] - f[0] * (0.26f + cs) * hs - bu[0] * cl * hs, J[0][1] - bu[1] * cl * hs,
                 J[0][2] - f[2] * (0.26f + cs) * hs - bu[2] * cl * hs);
            float hd = (Lk->head > 0 ? Lk->head : 1.0f) * hs;
            for (int l = 0; l < 2; l++) {
                float sg = l ? 1.0f : -1.0f, b0[3], t0[3];
                for (int a = 0; a < 3; a++) {
                    if (Lk->ears == B1U_EARS_ELF) {
                        b0[a] = J[3][a] + side[a] * sg * 0.095f * hd + hu[a] * 0.01f * hd;
                        t0[a] = b0[a] + side[a] * sg * 0.08f * hd + hu[a] * 0.05f * hd - f[a] * 0.03f * hd;
                    } else if (Lk->ears == B1U_EARS_BEAR) {
                        b0[a] = J[3][a] + hu[a] * 0.085f * hd + side[a] * sg * 0.07f * hd;
                        t0[a] = b0[a] + hu[a] * 0.005f * hd;
                    } else { /* cat / fox */
                        b0[a] = J[3][a] + hu[a] * 0.075f * hd + side[a] * sg * 0.055f * hd;
                        t0[a] = b0[a] + hu[a] * 0.08f * hd + side[a] * sg * 0.022f * hd - f[a] * 0.01f * hd;
                    }
                }
                SETP(l ? B1U_FP_EARBR : B1U_FP_EARBL, b0[0], b0[1], b0[2]);
                SETP(l ? B1U_FP_EARTR : B1U_FP_EARTL, t0[0], t0[1], t0[2]);
                float hl2 = Lk->horn_len > 0 ? Lk->horn_len * hs : 0.12f * hs;
                for (int a = 0; a < 3; a++) {
                    b0[a] = J[3][a] + hu[a] * 0.085f * hd + side[a] * sg * 0.045f * hd + f[a] * 0.03f * hd;
                    t0[a] = b0[a] + hu[a] * hl2 * 0.75f + side[a] * sg * hl2 * 0.3f - f[a] * hl2 * 0.4f;
                }
                SETP(l ? B1U_FP_HORNBR : B1U_FP_HORNBL, b0[0], b0[1], b0[2]);
                SETP(l ? B1U_FP_HORNTR : B1U_FP_HORNTL, t0[0], t0[1], t0[2]);
            }
            float tl = Lk->tail > 0 ? Lk->tail * hs : 0.6f * hs;
            for (int k = 0; k < 4; k++) {
                float u2 = (float)k / 3.0f;
                float sw = 0.12f * u2 * sinf(t * 2.3f + fg * 1.7f + u2 * 2.0f);
                float back = 0.10f * hs + tl * u2 * 0.75f, up = -0.05f * hs + tl * (u2 * u2 * 0.55f - u2 * 0.15f);
                SETP(B1U_FP_TAIL0 + k, J[0][0] - f[0] * back + side[0] * sw * tl, J[0][1] + up, J[0][2] - f[2] * back + side[2] * sw * tl);
            }
        }
        SETP(B1U_FF_FACE, f[0], f[1], f[2]);
        {
            /* the face: with the body, except in a conversation, where each turns its head to
             * the other (a lone speaker turns a little toward the camera, its listener) */
            float hf[3] = {f[0], 0, f[2]};
            if (s->fig_mode == B1U_SOLO_TALK) {
                float tx, tz;
                if (s->nfigures == 2) {
                    const float *oh = &U[B1U_R3_FIG + ((1 - fg) * B1U_FIG_JOINTS + 3) * 3];
                    tx = oh[0] - J[3][0];
                    tz = oh[2] - J[3][2];
                } else {
                    tx = 0;
                    tz = -1;
                }
                float a0 = atan2f(f[2], f[0]), d = atan2f(tz, tx) - a0;
                while (d > B1U_PI) d -= 2 * B1U_PI;
                while (d < -B1U_PI) d += 2 * B1U_PI;
                float w = s->nfigures == 2 ? 0.75f : 0.4f;
                d = b1u_clampf(d * w, -1.0f, 1.0f);
                hf[0] = cosf(a0 + d);
                hf[2] = sinf(a0 + d);
            }
            SETP(B1U_FF_HEADFACE, hf[0], 0, hf[2]);
        }
        SETP(B1U_FF_SIDE, side[0], side[1], side[2]);
        SETP(B1U_FF_HEADUP, hu[0], hu[1], hu[2]);
        SETP(B1U_FF_BODYUP, bu[0], bu[1], bu[2]);
#undef SETP
        /* limb-group bounding spheres enclosing joints, derived points and thickness */
        for (int g = 0; g < 5; g++) {
            float pts[32][3];
            int np = 0;
            for (int k = 0; k < 6 && groups[g][k] >= 0; k++, np++)
                for (int a = 0; a < 3; a++) pts[np][a] = J[groups[g][k]][a];
            for (int k = 0; k < 20 && gpts[g][k] >= 0; k++, np++)
                for (int a = 0; a < 3; a++) pts[np][a] = O[gpts[g][k] * 3 + a];
            float lo[3] = {1e9f, 1e9f, 1e9f}, hi[3] = {-1e9f, -1e9f, -1e9f}, c[3], rad = 0;
            for (int k = 0; k < np; k++)
                for (int a = 0; a < 3; a++) {
                    lo[a] = fminf(lo[a], pts[k][a]);
                    hi[a] = fmaxf(hi[a], pts[k][a]);
                }
            for (int a = 0; a < 3; a++) c[a] = 0.5f * (lo[a] + hi[a]);
            for (int k = 0; k < np; k++) {
                float d2 = 0;
                for (int a = 0; a < 3; a++) d2 += (pts[k][a] - c[a]) * (pts[k][a] - c[a]);
                rad = fmaxf(rad, sqrtf(d2));
            }
            int base = B1U_R3_FIGEXTRA + (fg * 5 + g) * 4;
            U[base] = c[0];
            U[base + 1] = c[1];
            U[base + 2] = c[2];
            U[base + 3] = rad + thick[g] * hs + 0.02f;
        }
        /* whole-figure bound around the pelvis enclosing every group sphere */
        float br = 0;
        for (int g = 0; g < 5; g++) {
            const float *G = &U[B1U_R3_FIGEXTRA + (fg * 5 + g) * 4];
            float d = sqrtf((G[0] - J[0][0]) * (G[0] - J[0][0]) + (G[1] - J[0][1]) * (G[1] - J[0][1]) + (G[2] - J[0][2]) * (G[2] - J[0][2]));
            br = fmaxf(br, d + G[3]);
        }
        O[B1U_FF_BOUND * 3 + 0] = J[0][0];
        O[B1U_FF_BOUND * 3 + 1] = J[0][1];
        O[B1U_FF_BOUND * 3 + 2] = J[0][2];
        O[B1U_FF_BRAD * 3] = br;
    }
}

static void norm3(float *v) {
    float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l < 1e-9f) return;
    v[0] /= l;
    v[1] /= l;
    v[2] /= l;
}

static float hn(const uint8_t *perm, float t, float k) { return b1u_noise2(perm, t, k); }

void b1u_animate_3d(const b1u_scene *s, b1u_fabric *f, float t, int frame) {
    float *U = f->uniforms;
    float dur = s->duration > 0 ? s->duration : 10.0f;
    U[B1U_U_TIME] = t;
    U[B1U_U_FRAME] = (float)frame;
    U[B1U_U_DUR] = dur;
    U[B1U_U_PROGRESS] = t / dur;
    U[B1U_U_FPS] = s->fps;
    float bpm = s->tempo > 0 ? s->tempo : 120.0f;
    float beats = t * bpm / 60.0f;
    U[B1U_U_BEAT] = beats - floorf(beats);
    U[B1U_U_BAR] = beats / 4.0f - floorf(beats / 4.0f);
    U[B1U_U_KICK] = expf(-U[B1U_U_BEAT] * 7.0f);
    float sd[3] = {s->sun_dir[0], s->sun_dir[1], s->sun_dir[2]};
    norm3(sd);
    U[B1U_U_SUNX] = sd[0];
    U[B1U_U_SUNY] = sd[1];
    U[B1U_U_SUNZ] = sd[2];

    float cam[3], tgt[3];
    memcpy(cam, s->cam_pos, sizeof cam);
    memcpy(tgt, s->cam_target, sizeof tgt);
    float spd = s->cam_speed > 0 ? s->cam_speed : 1.0f;
    float dist = s->cam_dist > 0 ? s->cam_dist : 8.0f;
    float shake = s->shake;
    int nfx = 0;
    float trw[B1U_R3_NTRAIL][B1U_R3_TRAILPTS][3], trs[B1U_R3_NTRAIL];
    int ntrail = 0;
    for (int k = 0; k < B1U_R3_NTRAIL; k++) U[B1U_R3_TRAIL + k * B1U_R3_TRAILSZ + B1U_R3_TRAILPTS * 2] = 0.0f;
    float fxp[B1U_R3_NFX][3], fxa[B1U_R3_NFX], fxk[B1U_R3_NFX];
    for (int k = 0; k < B1U_R3_NFX; k++) U[B1U_R3_IMPACT + k * 4 + 2] = 9.0f; /* no active impact */
    if (s->nfigures == 1 && s->fig_mode > 0) {
        float J[16][3], root[3], hd;
        b1u_solo_pose(s->fig_mode, t, s->tempo, s->seed, s->arena_center, J, root, &hd);
        float hs = s->figs[0].height > 0 ? s->figs[0].height / 1.75f : 1.0f;
        for (int j = 0; j < 16; j++) {
            int base = B1U_R3_FIG + j * 3;
            U[base + 0] = root[0] + (J[j][0] - root[0]) * hs;
            U[base + 1] = J[j][1] * hs + s->arena_center[1];
            U[base + 2] = root[2] + (J[j][2] - root[2]) * hs;
        }
        b1u_fig_build(s, U, t);
        /* camera: a slow arc that keeps the moving figure framed, slightly lagging */
        float lag = s->fig_mode == B1U_SOLO_RUN ? 0.25f : 0.5f;
        float J2[16][3], root2[3], hd2;
        b1u_solo_pose(s->fig_mode, t - lag, s->tempo, s->seed, s->arena_center, J2, root2, &hd2);
        float yaw = hd2 + B1U_PI * 0.5f + 0.5f + 0.3f * sinf(t * 0.21f);
        float cd = s->fig_mode == B1U_SOLO_RUN ? 4.6f : 3.4f;
        cam[0] = root2[0] + cosf(yaw) * cd;
        cam[2] = root2[2] + sinf(yaw) * cd;
        cam[1] = s->arena_center[1] + 1.35f + 0.2f * sinf(t * 0.3f);
        tgt[0] = root[0];
        tgt[1] = s->arena_center[1] + 1.05f * hs;
        tgt[2] = root[2];
    } else if (s->nfigures > 0) {
        b1u_choreo ch;
        b1u_choreo_plan(&ch, s->seed, dur, s->music_energy / 3.0f, s->arena_center);
        float J[2][16][3], cen[3], ax, pd;
        b1u_choreo_pose(&ch, t, J, cen, &ax, &pd);
        for (int fg = 0; fg < s->nfigures && fg < 2; fg++) {
            float hs = s->figs[fg].height > 0 ? s->figs[fg].height / 1.75f : 1.0f;
            for (int j = 0; j < 16; j++) {
                int base = B1U_R3_FIG + (fg * B1U_FIG_JOINTS + j) * 3;
                /* scale around the figure's ground point */
                float gx = J[fg][0][0], gz = J[fg][0][2];
                U[base + 0] = gx + (J[fg][j][0] - gx) * hs;
                U[base + 1] = J[fg][j][1] * hs + s->arena_center[1];
                U[base + 2] = gz + (J[fg][j][2] - gz) * hs;
            }
        }
        b1u_fig_build(s, U, t);
        /* fight camera: follows the pair perpendicular to their axis, lagging slightly */
        float th_l;
        {
            float J2[2][16][3], c2[3], pd2;
            b1u_choreo_pose(&ch, t - 0.35f, J2, c2, &th_l, &pd2);
            cen[0] = 0.65f * cen[0] + 0.35f * c2[0];
            cen[2] = 0.65f * cen[2] + 0.35f * c2[2];
        }
        float yaw = th_l + B1U_PI * 0.5f + 0.42f * sinf(t * 0.23f + (float)(s->seed % 7)) + 0.15f * sinf(t * 0.61f);
        float cd = 2.75f + 0.55f * sinf(t * 0.17f + 1.0f) + 0.3f * pd;
        float ch_h = 1.15f + 0.35f * sinf(t * 0.29f + 2.0f);
        if (s->cam_motion == B1U_CAM_CRANE) ch_h += 1.2f;
        cam[0] = cen[0] + cosf(yaw) * cd;
        cam[2] = cen[2] + sinf(yaw) * cd;
        cam[1] = cen[1] + ch_h + s->arena_center[1];
        tgt[0] = cen[0];
        tgt[1] = cen[1] + 1.0f + s->arena_center[1];
        tgt[2] = cen[2];
        /* impact shake from landed hits */
        for (int i = 0; i < ch.ncontact; i++) {
            float dt = t - ch.contact[i].t;
            if (dt < 0 || dt > 0.5f) continue;
            float k = ch.contact[i].kind == B1U_CONTACT_HIT ? 0.06f : (ch.contact[i].kind == B1U_CONTACT_BLOCKED ? 0.02f : 0.0f);
            shake += k * expf(-dt * 10.0f) * 8.0f;
        }
        /* strike smears: hands and feet over the last 0.15 s, in world space */
        {
            static const int eff[4] = {9, 6, 15, 12}; /* right hand, left hand, right foot, left foot */
            float Jh[B1U_R3_TRAILPTS][2][16][3];
            for (int k = 0; k < B1U_R3_TRAILPTS; k++) {
                float cc[3], aa, pp;
                b1u_choreo_pose(&ch, t - (float)k * 0.03f, Jh[k], cc, &aa, &pp);
            }
            for (int fg = 0; fg < 2; fg++) {
                float hs = s->figs[fg].height > 0 ? s->figs[fg].height / 1.75f : 1.0f;
                for (int e = 0; e < 4; e++) {
                    for (int k = 0; k < B1U_R3_TRAILPTS; k++) {
                        float gx = Jh[k][fg][0][0], gz = Jh[k][fg][0][2];
                        const float *J0 = Jh[k][fg][eff[e]];
                        trw[fg * 4 + e][k][0] = gx + (J0[0] - gx) * hs;
                        trw[fg * 4 + e][k][1] = J0[1] * hs + s->arena_center[1];
                        trw[fg * 4 + e][k][2] = gz + (J0[2] - gz) * hs;
                    }
                    const float *a = trw[fg * 4 + e][0], *b = trw[fg * 4 + e][B1U_R3_TRAILPTS - 1];
                    float d = sqrtf((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
                    float speed = d / (0.03f * (B1U_R3_TRAILPTS - 1));
                    trs[fg * 4 + e] = b1u_smoothstep(2.6f, 6.0f, speed);
                }
            }
            ntrail = B1U_R3_NTRAIL;
        }
        /* impact effects: the contact point lies between the defender's chest and the attacker */
        for (int i = ch.ncontact - 1; i >= 0 && nfx < B1U_R3_NFX; i--) {
            float dt = t - ch.contact[i].t;
            if (dt < 0 || dt > 0.32f || ch.contact[i].kind == B1U_CONTACT_MISS) continue;
            float Jc[2][16][3], cc[3], aa, pp;
            b1u_choreo_pose(&ch, ch.contact[i].t, Jc, cc, &aa, &pp);
            int def = 1 - ch.contact[i].attacker;
            float hs = s->figs[def].height > 0 ? s->figs[def].height / 1.75f : 1.0f;
            fxp[nfx][0] = 0.7f * Jc[def][1][0] + 0.3f * Jc[1 - def][1][0];
            fxp[nfx][2] = 0.7f * Jc[def][1][2] + 0.3f * Jc[1 - def][1][2];
            fxp[nfx][1] = (ch.contact[i].action == B1U_ACT_LOWKICK || ch.contact[i].action == B1U_ACT_SWEEP ? 0.55f : 1.3f) * hs +
                          s->arena_center[1];
            fxa[nfx] = dt;
            fxk[nfx] = (float)ch.contact[i].kind;
            nfx++;
        }
    } else {
        switch (s->cam_motion) {
        case B1U_CAM_ORBIT: {
            float a = t * 0.25f * spd + atan2f(cam[2] - tgt[2], cam[0] - tgt[0]);
            float r = sqrtf((cam[0] - tgt[0]) * (cam[0] - tgt[0]) + (cam[2] - tgt[2]) * (cam[2] - tgt[2]));
            cam[0] = tgt[0] + cosf(a) * r;
            cam[2] = tgt[2] + sinf(a) * r;
            break;
        }
        case B1U_CAM_DOLLY: {
            float k = b1u_smoothstep(0, 1, t / dur) * 0.45f * spd;
            for (int i = 0; i < 3; i++) cam[i] = cam[i] + (tgt[i] - cam[i]) * k;
            break;
        }
        case B1U_CAM_PAN: {
            float a = (t / dur - 0.5f) * 0.7f * spd;
            float dx = tgt[0] - cam[0], dz = tgt[2] - cam[2];
            tgt[0] = cam[0] + dx * cosf(a) - dz * sinf(a);
            tgt[2] = cam[2] + dx * sinf(a) + dz * cosf(a);
            break;
        }
        case B1U_CAM_CRANE: {
            float k = b1u_smoothstep(0, 1, t / dur);
            cam[1] = cam[1] * 0.35f + k * cam[1] * 1.3f + 0.3f;
            break;
        }
        case B1U_CAM_FLY: {
            float fwd[3] = {tgt[0] - cam[0], 0, tgt[2] - cam[2]};
            norm3(fwd);
            float d = t * 3.2f * spd;
            cam[0] += fwd[0] * d;
            cam[2] += fwd[2] * d;
            tgt[0] += fwd[0] * d;
            tgt[2] += fwd[2] * d;
            if (s->terrain != B1U_TER_NONE) {
                float g = b1u_terrain_height(s, f->perm, cam[0], cam[2]);
                float g2 = b1u_terrain_height(s, f->perm, cam[0] + fwd[0] * 6, cam[2] + fwd[2] * 6);
                float base = fmaxf(fmaxf(g, g2), s->water ? s->water_level : -1e9f);
                float minh = base + 2.5f;
                if (cam[1] < minh) {
                    tgt[1] += minh - cam[1];
                    cam[1] = minh;
                }
            }
            cam[0] += sinf(t * 0.4f) * 0.8f;
            break;
        }
        case B1U_CAM_HANDHELD: shake += 0.03f; break;
        default: break;
        }
        (void)dist;
    }
    if (shake > 0) {
        cam[0] += hn(f->perm, t * 2.1f, 1.3f) * shake;
        cam[1] += hn(f->perm, t * 2.3f, 7.1f) * shake;
        tgt[0] += hn(f->perm, t * 1.7f, 3.3f) * shake * 0.6f;
        tgt[1] += hn(f->perm, t * 1.9f, 9.7f) * shake * 0.6f;
    }
    U[B1U_U_CAMX] = cam[0];
    U[B1U_U_CAMY] = cam[1];
    U[B1U_U_CAMZ] = cam[2];
    U[B1U_U_TGTX] = tgt[0];
    U[B1U_U_TGTY] = tgt[1];
    U[B1U_U_TGTZ] = tgt[2];
    float fw[3] = {tgt[0] - cam[0], tgt[1] - cam[1], tgt[2] - cam[2]};
    norm3(fw);
    float up[3] = {0, 1, 0};
    float rt[3] = {fw[1] * up[2] - fw[2] * up[1], fw[2] * up[0] - fw[0] * up[2], fw[0] * up[1] - fw[1] * up[0]};
    norm3(rt);
    float uu[3] = {rt[1] * fw[2] - rt[2] * fw[1], rt[2] * fw[0] - rt[0] * fw[2], rt[0] * fw[1] - rt[1] * fw[0]};
    U[B1U_R3_RX] = rt[0];
    U[B1U_R3_RY] = rt[1];
    U[B1U_R3_RZ] = rt[2];
    U[B1U_R3_UX] = uu[0];
    U[B1U_R3_UY] = uu[1];
    U[B1U_R3_UZ] = uu[2];
    U[B1U_R3_FX] = fw[0];
    U[B1U_R3_FY] = fw[1];
    U[B1U_R3_FZ] = fw[2];
    float fov = s->fov > 0 ? s->fov : 50.0f;
    U[B1U_U_FOV] = fov;
    U[B1U_R3_FL] = 1.0f / tanf(fov * B1U_PI / 360.0f);
    /* project active impact points to the same screen coordinates the atoms use (sx, sy) */
    for (int k = 0; k < nfx; k++) {
        float v[3] = {fxp[k][0] - cam[0], fxp[k][1] - cam[1], fxp[k][2] - cam[2]};
        float zf = v[0] * fw[0] + v[1] * fw[1] + v[2] * fw[2];
        if (zf < 0.2f) continue;
        float fl = U[B1U_R3_FL];
        U[B1U_R3_IMPACT + k * 4 + 0] = fl * (v[0] * rt[0] + v[1] * rt[1] + v[2] * rt[2]) / zf;
        U[B1U_R3_IMPACT + k * 4 + 1] = fl * (v[0] * uu[0] + v[1] * uu[1] + v[2] * uu[2]) / zf;
        U[B1U_R3_IMPACT + k * 4 + 2] = fxa[k];
        U[B1U_R3_IMPACT + k * 4 + 3] = fxk[k];
    }
    /* project the strike trails the same way */
    for (int i = 0; i < ntrail; i++) {
        float *T = &U[B1U_R3_TRAIL + i * B1U_R3_TRAILSZ];
        float st = trs[i], zmin = 1e9f;
        for (int k = 0; k < B1U_R3_TRAILPTS; k++) {
            float v[3] = {trw[i][k][0] - cam[0], trw[i][k][1] - cam[1], trw[i][k][2] - cam[2]};
            float zf = v[0] * fw[0] + v[1] * fw[1] + v[2] * fw[2];
            if (zf < 0.3f) { st = 0; zf = 0.3f; }
            zmin = fminf(zmin, zf);
            float fl = U[B1U_R3_FL];
            T[k * 2 + 0] = fl * (v[0] * rt[0] + v[1] * rt[1] + v[2] * rt[2]) / zf;
            T[k * 2 + 1] = fl * (v[0] * uu[0] + v[1] * uu[1] + v[2] * uu[2]) / zf;
        }
        T[B1U_R3_TRAILPTS * 2] = st;
        T[B1U_R3_TRAILPTS * 2 + 1] = U[B1U_R3_FL] * 0.1f / zmin; /* smear half-width in screen units */
    }
}
