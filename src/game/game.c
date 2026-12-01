#include "b1u/game.h"
#include "b1u/scene.h"

#include <stdlib.h>
#include <string.h>

#define LANES 1          /* rep_n: lanes -1, 0, +1 */
#define LANE_W 1.6f
#define ROW_S 6.0f
#define ROWS 400
#define OBST_Z0 0.0f
#define GEM_Z0 3.0f
#define DYN_PLAYER 600   /* p-bank offset for the player position */

struct b1u_game {
    b1u_scene scene;
    b1u_program prog;
    b1u_fabric *f;
    int w, h;
    float t, x, tx, y, vy, z, speed;
    int lane, alive, score, gems, deaths, frame;
    float dead_timer;
    int autopilot;
    uint8_t keys[8];
    uint8_t got[2 * ROWS + 1];
    int obst_mat, gem_mat;
    float obst_density, gem_density;
};

static int present(const b1u_game *g, int mat, float density, int idx, int idz) {
    uint64_t sd = g->scene.seed;
    uint32_t hs = (uint32_t)(sd ^ (sd >> 32));
    float h = b1u_hash2f(hs, (float)idx + (7.31f + (float)mat), (float)idz);
    return h < density;
}

static int row_of(float z, float z0) {
    float r = roundf((z - z0) / ROW_S);
    if (r < -ROWS) r = -ROWS;
    if (r > ROWS) r = ROWS;
    return (int)r;
}

static void build_scene(b1u_game *g, uint64_t seed) {
    b1u_scene *s = &g->scene;
    b1u_scene_from_prompt(s, "neon night track", seed);
    s->nobjs = 0;
    s->nmats = 0;
    s->nfigures = 0;
    s->water = 0;
    s->weather = B1U_WX_NONE;
    s->terrain = B1U_TER_PLANE;
    s->fog_density = 0.018f;
    s->cam_motion = B1U_CAM_STATIC;
    s->quality = 0;
    s->outline = 0.9f;
    s->bloom = 1.0f;
    /* track */
    b1u_material *m = &s->mats[s->nmats++];
    memset(m, 0, sizeof *m);
    m->albedo[0] = 0.12f; m->albedo[1] = 0.1f; m->albedo[2] = 0.2f;
    m->albedo2[0] = 0.25f; m->albedo2[1] = 0.85f; m->albedo2[2] = 0.95f;
    m->rough = 0.35f;
    m->pattern = B1U_PAT_GRID;
    m->pattern_scale = 1.0f / LANE_W;
    s->terrain_mat = 0;
    /* obstacles */
    g->obst_mat = s->nmats;
    m = &s->mats[s->nmats++];
    memset(m, 0, sizeof *m);
    m->albedo[0] = 1.0f; m->albedo[1] = 0.25f; m->albedo[2] = 0.45f;
    m->albedo2[0] = 1.0f; m->albedo2[1] = 0.25f; m->albedo2[2] = 0.45f;
    m->rough = 0.3f;
    m->emit = 0.6f;
    /* gems */
    g->gem_mat = s->nmats;
    m = &s->mats[s->nmats++];
    memset(m, 0, sizeof *m);
    m->albedo[0] = 1.0f; m->albedo[1] = 0.85f; m->albedo[2] = 0.3f;
    m->albedo2[0] = 1.0f; m->albedo2[1] = 0.85f; m->albedo2[2] = 0.3f;
    m->rough = 0.1f;
    m->metal = 0.6f;
    m->emit = 1.2f;
    /* player */
    int pm = s->nmats;
    m = &s->mats[s->nmats++];
    memset(m, 0, sizeof *m);
    m->albedo[0] = 0.4f; m->albedo[1] = 1.0f; m->albedo[2] = 0.9f;
    m->albedo2[0] = 0.4f; m->albedo2[1] = 1.0f; m->albedo2[2] = 0.9f;
    m->rough = 0.15f;
    m->emit = 1.4f;
    g->obst_density = 0.34f;
    g->gem_density = 0.3f;
    b1u_object *o = &s->objs[s->nobjs++];
    memset(o, 0, sizeof *o);
    o->shape = B1U_SH_BOX;
    o->pos[0] = 0; o->pos[1] = 0.55f; o->pos[2] = OBST_Z0;
    memcpy(o->pivot, o->pos, sizeof o->pivot);
    o->size[0] = 0.55f; o->size[1] = 0.55f; o->size[2] = 0.55f;
    o->round = 0.06f;
    o->mat = g->obst_mat;
    o->rep_n[0] = LANES; o->rep_s[0] = LANE_W;
    o->rep_n[1] = ROWS; o->rep_s[1] = ROW_S;
    o->sparse = 1;
    o->density = g->obst_density;
    o = &s->objs[s->nobjs++];
    memset(o, 0, sizeof *o);
    o->shape = B1U_SH_OCTA;
    o->pos[0] = 0; o->pos[1] = 0.75f; o->pos[2] = GEM_Z0;
    memcpy(o->pivot, o->pos, sizeof o->pivot);
    o->size[0] = 0.28f;
    o->mat = g->gem_mat;
    o->rep_n[0] = LANES; o->rep_s[0] = LANE_W;
    o->rep_n[1] = ROWS; o->rep_s[1] = ROW_S;
    o->sparse = 1;
    o->density = g->gem_density;
    o->anim = B1U_ANIM_BOB;
    o->anim_amp = 0.12f;
    o = &s->objs[s->nobjs++];
    memset(o, 0, sizeof *o);
    o->shape = B1U_SH_SPHERE;
    o->size[0] = 0.42f;
    o->mat = pm;
    o->dyn = DYN_PLAYER;
}

static void reset_run(b1u_game *g) {
    g->t = 0;
    g->x = g->tx = 0;
    g->lane = 0;
    g->y = 0.42f;
    g->vy = 0;
    g->speed = 9.0f;
    g->alive = 1;
    g->score = 0;
    g->gems = 0;
    g->dead_timer = 0;
    memset(g->got, 0, sizeof g->got);
    /* start in a stretch where the next rows of the centre lane are clear */
    float z = -ROWS * ROW_S * 0.5f;
    for (int tries = 0; tries < 200; tries++, z += ROW_S) {
        int ok = 1;
        for (int k = 0; k < 4; k++)
            if (present(g, g->obst_mat, g->obst_density, 0, row_of(z + k * ROW_S + 3.0f, OBST_Z0))) ok = 0;
        if (ok) break;
    }
    g->z = z;
}

b1u_game *b1u_game_new(uint64_t seed, int w, int h, int threads, char *err, size_t errn) {
    b1u_game *g = b1u_xcalloc(1, sizeof *g);
    g->w = w;
    g->h = h;
    build_scene(g, seed);
    if (b1u_compile_3d(&g->scene, &g->prog, err, errn)) {
        free(g);
        return NULL;
    }
    g->f = b1u_fabric_new(w, h, B1U_3D_PLANES, threads);
    b1u_fabric_set_seed(g->f, g->scene.seed);
    reset_run(g);
    return g;
}

void b1u_game_free(b1u_game *g) {
    if (!g) return;
    b1u_fabric_free(g->f);
    b1u_program_free(&g->prog);
    free(g);
}

int b1u_game_width(const b1u_game *g) { return g->w; }
int b1u_game_height(const b1u_game *g) { return g->h; }

void b1u_game_autopilot(b1u_game *g, int on) { g->autopilot = on; }

void b1u_game_key(b1u_game *g, int key, int down) {
    if (key < 0 || key >= 8) return;
    int was = g->keys[key];
    g->keys[key] = (uint8_t)(down != 0);
    if (!down || was) return;
    if (!g->alive) {
        if (g->dead_timer > 0.6f || key == B1U_KEY_RESTART) reset_run(g);
        return;
    }
    if (key == B1U_KEY_LEFT && g->lane > -1) g->lane--;
    if (key == B1U_KEY_RIGHT && g->lane < 1) g->lane++;
    if (key == B1U_KEY_JUMP && g->y <= 0.43f) g->vy = 7.2f;
    if (key == B1U_KEY_RESTART) reset_run(g);
}

static void autopilot(b1u_game *g) {
    /* look ahead for the next obstacle row and steer to a free lane, jump if none */
    float zf = g->z + 0.9f;
    int r0 = row_of(zf + ROW_S * 0.5f, OBST_Z0);
    float zr = OBST_Z0 + r0 * ROW_S;
    if (zr < zf) { r0++; zr += ROW_S; }
    float dist = zr - g->z;
    if (dist > 9.0f) return;
    int blocked[3];
    for (int l = -1; l <= 1; l++) blocked[l + 1] = present(g, g->obst_mat, g->obst_density, l, r0);
    if (!blocked[g->lane + 1]) return;
    int best = -2, bestd = 9;
    for (int l = -1; l <= 1; l++)
        if (!blocked[l + 1] && abs(l - g->lane) < bestd) { best = l; bestd = abs(l - g->lane); }
    if (best != -2 && (bestd == 1 || dist > 4.0f)) {
        int key = best < g->lane ? B1U_KEY_LEFT : B1U_KEY_RIGHT;
        b1u_game_key(g, key, 1);
        b1u_game_key(g, key, 0);
    } else if (dist < 3.2f) {
        b1u_game_key(g, B1U_KEY_JUMP, 1);
        b1u_game_key(g, B1U_KEY_JUMP, 0);
    }
}

void b1u_game_step(b1u_game *g, float dt) {
    if (dt > 0.1f) dt = 0.1f;
    if (!g->alive) {
        g->dead_timer += dt;
        if (g->autopilot && g->dead_timer > 1.0f) reset_run(g);
        return;
    }
    if (g->autopilot) autopilot(g);
    g->t += dt;
    g->speed = fminf(9.0f + 0.25f * g->t, 22.0f);
    g->z += g->speed * dt;
    g->tx = g->lane * LANE_W;
    g->x += (g->tx - g->x) * (1.0f - expf(-14.0f * dt));
    g->vy -= 20.0f * dt;
    g->y += g->vy * dt;
    if (g->y < 0.42f) { g->y = 0.42f; g->vy = 0; }
    g->score = (int)(g->z - (-ROWS * ROW_S * 0.5f)) / 2 + g->gems * 50;
    /* collisions against the same hashed field the atom program renders */
    int lane_here = (int)roundf(g->x / LANE_W);
    if (lane_here < -1) lane_here = -1;
    if (lane_here > 1) lane_here = 1;
    int r = row_of(g->z, OBST_Z0);
    float oz = OBST_Z0 + r * ROW_S, ox = lane_here * LANE_W;
    if (present(g, g->obst_mat, g->obst_density, lane_here, r) && fabsf(g->z - oz) < 0.55f + 0.38f &&
        fabsf(g->x - ox) < 0.55f + 0.3f && g->y - 0.42f < 1.1f - 0.05f) {
        g->alive = 0;
        g->deaths++;
        g->dead_timer = 0;
    }
    int rg = row_of(g->z, GEM_Z0);
    float gz = GEM_Z0 + rg * ROW_S;
    int slot = rg + ROWS;
    if (slot >= 0 && slot <= 2 * ROWS && present(g, g->gem_mat, g->gem_density, lane_here, rg) && fabsf(g->z - gz) < 0.6f &&
        fabsf(g->x - lane_here * LANE_W) < 0.6f && !(g->got[slot] & (1 << (lane_here + 1)))) {
        g->got[slot] |= (uint8_t)(1 << (lane_here + 1));
        g->gems++;
    }
}

/* 3x5 digit font for the score readout */
static const uint16_t digits[10] = {0x7B6F, 0x2C97, 0x73E7, 0x73CF, 0x5BC9, 0x79CF, 0x79EF, 0x7249, 0x7BEF, 0x7BCF};

static void draw_number(uint8_t *rgb, int w, int h, int x0, int y0, int scale, int value, const uint8_t col[3]) {
    char buf[16];
    snprintf(buf, sizeof buf, "%d", value);
    for (int c = 0; buf[c]; c++) {
        uint16_t gph = digits[buf[c] - '0'];
        for (int yy = 0; yy < 5; yy++)
            for (int xx = 0; xx < 3; xx++) {
                if (!((gph >> (14 - (yy * 3 + xx))) & 1)) continue;
                for (int sy = 0; sy < scale; sy++)
                    for (int sx = 0; sx < scale; sx++) {
                        int px = x0 + (c * 4 + xx) * scale + sx, py = y0 + yy * scale + sy;
                        if (px < 0 || py < 0 || px >= w || py >= h) continue;
                        memcpy(rgb + ((size_t)py * w + px) * 3, col, 3);
                    }
            }
    }
}

int b1u_game_render(b1u_game *g, uint8_t *rgb, char *err, size_t errn) {
    b1u_scene *s = &g->scene;
    s->cam_pos[0] = g->x * 0.55f;
    s->cam_pos[1] = 2.3f + (g->y - 0.42f) * 0.3f;
    s->cam_pos[2] = g->z - 5.2f;
    s->cam_target[0] = g->x * 0.8f;
    s->cam_target[1] = 0.9f;
    s->cam_target[2] = g->z + 6.0f;
    s->shake = g->alive ? 0.0f : 0.05f * expf(-g->dead_timer * 4.0f);
    b1u_animate_3d(s, g->f, g->t + g->dead_timer, g->frame);
    float *U = g->f->uniforms;
    U[B1U_U_P0 + DYN_PLAYER] = g->x;
    U[B1U_U_P0 + DYN_PLAYER + 1] = g->y;
    U[B1U_U_P0 + DYN_PLAYER + 2] = g->z;
    if (b1u_fabric_run(g->f, &g->prog, err, errn)) return -1;
    b1u_fabric_read_rgb8(g->f, rgb, (uint32_t)g->frame);
    int scale = g->h / 90 > 1 ? g->h / 90 : 2;
    static const uint8_t white[3] = {245, 245, 250}, gold[3] = {255, 215, 90};
    draw_number(rgb, g->w, g->h, scale * 3, scale * 3, scale, g->score, white);
    draw_number(rgb, g->w, g->h, g->w - scale * 16, scale * 3, scale, g->gems, gold);
    if (!g->alive) {
        /* red frame pulse on crash */
        int bw = scale * 2;
        for (int y = 0; y < g->h; y++)
            for (int x = 0; x < g->w; x++)
                if (x < bw || y < bw || x >= g->w - bw || y >= g->h - bw) {
                    uint8_t *p = rgb + ((size_t)y * g->w + x) * 3;
                    p[0] = 255; p[1] = 40; p[2] = 70;
                }
    }
    g->frame++;
    return 0;
}

void b1u_game_status_get(const b1u_game *g, b1u_game_status *st) {
    st->t = g->t;
    st->x = g->x;
    st->y = g->y;
    st->z = g->z;
    st->speed = g->speed;
    st->score = g->score;
    st->gems = g->gems;
    st->alive = g->alive;
    st->deaths = g->deaths;
    st->frame = g->frame;
}
