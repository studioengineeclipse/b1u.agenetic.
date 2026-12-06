/*
 * B1U semantic compiler: natural-language prompt -> scene IR.
 *
 * Deterministic: (prompt, seed) always produces the same scene. Words bind to concepts in
 * the lexicon; anything unbound is recorded in scene->unbound (provenance) and still
 * perturbs the seed, and unknown nouns become seeded sculptural forms.
 */
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "b1u/scene.h"
#include "lexicon.h"
#include "b1u/choreo.h"
#define B1U_SOLO_IDLE_MODE B1U_SOLO_IDLE

float b1u_terrain_height(const b1u_scene *s, const uint8_t *perm, float x, float z);

/* ------------------------------------------------------------------ helpers */

static void set3(float *d, float a, float b, float c) { d[0] = a; d[1] = b; d[2] = c; }
static void cp3(float *d, const float *s) { d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; }

static void hsv2rgb(float h, float s, float v, float *o) {
    h = h - floorf(h);
    float r = fabsf(h * 6 - 3) - 1, g = 2 - fabsf(h * 6 - 2), b = 2 - fabsf(h * 6 - 4);
    r = b1u_saturate(r); g = b1u_saturate(g); b = b1u_saturate(b);
    o[0] = v * (1 - s + s * r);
    o[1] = v * (1 - s + s * g);
    o[2] = v * (1 - s + s * b);
}

static int add_mat(b1u_scene *s, const float *alb, float rough, float metal, float emit, int pattern) {
    if (s->nmats >= B1U_MAX_MATS) return s->nmats - 1;
    b1u_material *m = &s->mats[s->nmats];
    memset(m, 0, sizeof *m);
    cp3(m->albedo, alb);
    for (int i = 0; i < 3; i++) m->albedo2[i] = alb[i] * 0.35f;
    m->rough = rough;
    m->metal = metal;
    m->emit = emit;
    m->pattern = pattern;
    m->pattern_scale = 1.0f;
    return s->nmats++;
}

static b1u_object *add_obj(b1u_scene *s, int shape, float x, float y, float z, float sx, float sy, float sz, int mat) {
    if (s->nobjs >= B1U_MAX_OBJS) return NULL;
    b1u_object *o = &s->objs[s->nobjs++];
    memset(o, 0, sizeof *o);
    o->shape = shape;
    set3(o->pos, x, y, z);
    set3(o->pivot, x, y, z);
    set3(o->size, sx, sy, sz);
    o->mat = mat;
    return o;
}

/* ------------------------------------------------------------------ presets */

static void sky_preset(b1u_scene *s, int sky) {
    s->sky = sky;
    s->stars = 0;
    s->moon = 0;
    switch (sky) {
    case B1U_SKY_SUNSET:
        set3(s->sky_zenith, 0.22f, 0.25f, 0.55f); set3(s->sky_horizon, 1.0f, 0.55f, 0.3f);
        set3(s->sun_color, 1.0f, 0.62f, 0.32f); set3(s->sun_dir, -0.55f, 0.12f, -0.82f);
        set3(s->ambient, 0.45f, 0.38f, 0.5f); s->sun_intensity = 2.6f; set3(s->fog_color, 0.85f, 0.55f, 0.45f);
        s->cloud_cover = 0.45f;
        break;
    case B1U_SKY_DAWN:
        set3(s->sky_zenith, 0.35f, 0.48f, 0.78f); set3(s->sky_horizon, 1.0f, 0.78f, 0.62f);
        set3(s->sun_color, 1.0f, 0.82f, 0.62f); set3(s->sun_dir, 0.6f, 0.18f, -0.78f);
        set3(s->ambient, 0.5f, 0.52f, 0.62f); s->sun_intensity = 2.6f; set3(s->fog_color, 0.92f, 0.8f, 0.75f);
        s->cloud_cover = 0.35f;
        break;
    case B1U_SKY_NIGHT:
        set3(s->sky_zenith, 0.01f, 0.02f, 0.07f); set3(s->sky_horizon, 0.07f, 0.1f, 0.2f);
        set3(s->sun_color, 0.55f, 0.62f, 0.85f); set3(s->sun_dir, 0.35f, 0.55f, -0.6f);
        set3(s->ambient, 0.07f, 0.09f, 0.16f); s->sun_intensity = 0.55f; set3(s->fog_color, 0.06f, 0.08f, 0.14f);
        s->stars = 1.0f; s->moon = 1.0f; s->cloud_cover = 0.12f;
        break;
    case B1U_SKY_SPACE:
        set3(s->sky_zenith, 0.0f, 0.0f, 0.01f); set3(s->sky_horizon, 0.25f, 0.1f, 0.45f);
        set3(s->sun_color, 1.0f, 0.95f, 0.9f); set3(s->sun_dir, 0.7f, 0.3f, -0.4f);
        set3(s->ambient, 0.04f, 0.04f, 0.07f); s->sun_intensity = 3.0f; set3(s->fog_color, 0.1f, 0.25f, 0.55f);
        s->stars = 1.6f; s->cloud_cover = 0;
        break;
    case B1U_SKY_OVERCAST:
        set3(s->sky_zenith, 0.55f, 0.58f, 0.62f); set3(s->sky_horizon, 0.78f, 0.8f, 0.82f);
        set3(s->sun_color, 0.85f, 0.86f, 0.9f); set3(s->sun_dir, 0.3f, 0.7f, -0.4f);
        set3(s->ambient, 0.62f, 0.64f, 0.7f); s->sun_intensity = 0.9f; set3(s->fog_color, 0.75f, 0.77f, 0.8f);
        s->cloud_cover = 0.95f;
        break;
    case B1U_SKY_STORM:
        set3(s->sky_zenith, 0.12f, 0.14f, 0.18f); set3(s->sky_horizon, 0.35f, 0.38f, 0.42f);
        set3(s->sun_color, 0.6f, 0.65f, 0.75f); set3(s->sun_dir, 0.2f, 0.65f, -0.5f);
        set3(s->ambient, 0.25f, 0.27f, 0.32f); s->sun_intensity = 0.8f; set3(s->fog_color, 0.3f, 0.32f, 0.36f);
        s->cloud_cover = 1.0f;
        break;
    case B1U_SKY_STUDIO:
        set3(s->sky_zenith, 0.82f, 0.82f, 0.84f); set3(s->sky_horizon, 0.95f, 0.94f, 0.92f);
        set3(s->sun_color, 1.0f, 0.98f, 0.95f); set3(s->sun_dir, 0.45f, 0.75f, 0.4f);
        set3(s->ambient, 0.7f, 0.7f, 0.74f); s->sun_intensity = 2.0f; set3(s->fog_color, 0.92f, 0.92f, 0.92f);
        s->cloud_cover = 0;
        break;
    default:
        set3(s->sky_zenith, 0.22f, 0.45f, 0.85f); set3(s->sky_horizon, 0.7f, 0.82f, 0.95f);
        set3(s->sun_color, 1.0f, 0.95f, 0.85f); set3(s->sun_dir, 0.45f, 0.62f, -0.55f);
        set3(s->ambient, 0.45f, 0.55f, 0.75f); s->sun_intensity = 2.7f; set3(s->fog_color, 0.72f, 0.82f, 0.95f);
        s->cloud_cover = 0.35f;
        break;
    }
}

static void style_preset(b1u_scene *s, int st) {
    s->style = st;
    s->outline = 0;
    s->cel_bands = 2;
    s->grain = 0.02f;
    s->vignette = 0.25f;
    s->saturation = 1.05f;
    s->contrast = 1.05f;
    s->exposure = 1.0f;
    s->bloom = 0.4f;
    s->pixel_size = 4;
    set3(s->ink_color, 0.08f, 0.07f, 0.1f);
    set3(s->paper_color, 0.95f, 0.92f, 0.85f);
    switch (st) {
    case B1U_STYLE_CEL: s->outline = 1.0f; s->cel_bands = 3; s->saturation = 1.15f; s->grain = 0.012f; s->bloom = 0.3f; break;
    case B1U_STYLE_FLAT: s->outline = 0.6f; s->cel_bands = 2; s->grain = 0; s->vignette = 0.1f; s->bloom = 0; break;
    case B1U_STYLE_INK: s->outline = 1.0f; s->grain = 0.03f; s->bloom = 0; set3(s->ink_color, 0.06f, 0.06f, 0.08f); break;
    case B1U_STYLE_PIXEL: s->outline = 0.8f; s->grain = 0; s->vignette = 0.1f; s->bloom = 0; s->pixel_size = 4; break;
    case B1U_STYLE_PAINT: s->outline = 0.5f; s->grain = 0.015f; s->saturation = 1.1f; s->bloom = 0.2f; break;
    case B1U_STYLE_NEON: s->outline = 1.0f; s->bloom = 1.4f; s->saturation = 1.3f; s->contrast = 1.15f; s->exposure = 0.9f; break;
    case B1U_STYLE_BLUEPRINT: s->outline = 1.0f; s->bloom = 0; s->grain = 0.01f; break;
    case B1U_STYLE_NOIR: s->outline = 0.25f; s->contrast = 1.35f; s->grain = 0.06f; s->vignette = 0.6f; s->bloom = 0.2f; break;
    case B1U_STYLE_PASTEL: s->outline = 0.5f; s->saturation = 0.85f; s->contrast = 0.9f; s->exposure = 1.15f; s->bloom = 0.3f;
        set3(s->ink_color, 0.35f, 0.3f, 0.4f); break;
    default: break;
    }
}

static void mat_preset(int m, const float *color, int have_color, float *alb, float *alb2, float *rough, float *metal,
                       float *emit, int *pattern, float *pscale) {
    float c[3];
    if (have_color) cp3(c, color); else set3(c, 0.75f, 0.75f, 0.75f);
    *rough = 0.5f; *metal = 0; *emit = 0; *pattern = B1U_PAT_SOLID; *pscale = 1.0f;
    cp3(alb, c);
    for (int i = 0; i < 3; i++) alb2[i] = c[i] * 0.35f;
    switch (m) {
    case M_GOLD: if (!have_color) set3(alb, 1.0f, 0.78f, 0.34f); *metal = 1; *rough = 0.25f; break;
    case M_SILVER: if (!have_color) set3(alb, 0.95f, 0.95f, 0.97f); *metal = 1; *rough = 0.2f; break;
    case M_CHROME: if (!have_color) set3(alb, 0.98f, 0.98f, 1.0f); *metal = 1; *rough = 0.04f; break;
    case M_COPPER: if (!have_color) set3(alb, 0.95f, 0.6f, 0.45f); *metal = 1; *rough = 0.3f; break;
    case M_BRONZE: if (!have_color) set3(alb, 0.8f, 0.55f, 0.3f); *metal = 1; *rough = 0.35f; break;
    case M_METAL: if (!have_color) set3(alb, 0.7f, 0.72f, 0.75f); *metal = 1; *rough = 0.35f; break;
    case M_GLASS: if (!have_color) set3(alb, 0.75f, 0.88f, 0.95f); *rough = 0.02f; *metal = 0.55f; break;
    case M_ICE: if (!have_color) set3(alb, 0.78f, 0.9f, 1.0f); *rough = 0.08f; *metal = 0.35f; *emit = 0.05f; break;
    case M_STONE: if (!have_color) set3(alb, 0.55f, 0.53f, 0.5f); *rough = 0.9f; *pattern = B1U_PAT_NOISE; *pscale = 2.0f;
        for (int i = 0; i < 3; i++) alb2[i] = alb[i] * 0.6f; break;
    case M_MARBLE: if (!have_color) set3(alb, 0.93f, 0.92f, 0.9f); *rough = 0.15f; *pattern = B1U_PAT_MARBLE; *pscale = 1.2f;
        set3(alb2, 0.35f, 0.35f, 0.38f); break;
    case M_WOOD: if (!have_color) set3(alb, 0.62f, 0.4f, 0.22f); *rough = 0.7f; *pattern = B1U_PAT_WOOD; *pscale = 2.5f;
        for (int i = 0; i < 3; i++) alb2[i] = alb[i] * 0.6f; break;
    case M_PLASTIC: *rough = 0.3f; break;
    case M_RUBBER: *rough = 0.95f; break;
    case M_CERAMIC: if (!have_color) set3(alb, 0.95f, 0.95f, 0.93f); *rough = 0.12f; break;
    case M_GLOW: *emit = 2.5f; *rough = 0.6f; break;
    case M_NEON: if (!have_color) set3(alb, 1.0f, 0.2f, 0.7f); *emit = 4.0f; *rough = 0.3f; break;
    case M_LAVA: if (!have_color) set3(alb, 1.0f, 0.35f, 0.05f); *emit = 3.0f; *rough = 0.9f; *pattern = B1U_PAT_NOISE;
        *pscale = 1.5f; set3(alb2, 0.12f, 0.04f, 0.02f); break;
    case M_CRYSTAL: if (!have_color) set3(alb, 0.7f, 0.55f, 0.95f); *rough = 0.05f; *metal = 0.4f; *emit = 0.25f; break;
    case M_CHECKER: *pattern = B1U_PAT_CHECKER; *pscale = 1.0f; if (!have_color) set3(alb, 0.95f, 0.95f, 0.95f);
        set3(alb2, 0.08f, 0.08f, 0.09f); *rough = 0.4f; break;
    case M_STRIPED: *pattern = B1U_PAT_STRIPES; *pscale = 2.0f; set3(alb2, 0.95f, 0.95f, 0.95f); break;
    case M_GRID: *pattern = B1U_PAT_GRID; *pscale = 1.0f; set3(alb2, 0.1f, 0.1f, 0.1f); break;
    case M_CONCRETE: if (!have_color) set3(alb, 0.6f, 0.6f, 0.58f); *rough = 0.95f; *pattern = B1U_PAT_NOISE; *pscale = 4.0f;
        for (int i = 0; i < 3; i++) alb2[i] = alb[i] * 0.8f; break;
    case M_VELVET: *rough = 1.0f; break;
    case M_PAPER: if (!have_color) set3(alb, 0.95f, 0.93f, 0.88f); *rough = 1.0f; break;
    case M_MATTE: *rough = 1.0f; break;
    case M_GLOSSY: *rough = 0.08f; break;
    case M_RUSTY: if (!have_color) set3(alb, 0.55f, 0.3f, 0.18f); *rough = 0.85f; *metal = 0.4f; *pattern = B1U_PAT_NOISE;
        *pscale = 3.0f; set3(alb2, 0.3f, 0.15f, 0.08f); break;
    case M_JADE: if (!have_color) set3(alb, 0.3f, 0.68f, 0.5f); *rough = 0.2f; *pattern = B1U_PAT_MARBLE; *pscale = 1.5f;
        set3(alb2, 0.6f, 0.85f, 0.7f); break;
    case M_PEARL: if (!have_color) set3(alb, 0.95f, 0.92f, 0.9f); *rough = 0.15f; *metal = 0.3f; break;
    default: break;
    }
}

void b1u_scene_default(b1u_scene *s, uint64_t seed) {
    memset(s, 0, sizeof *s);
    s->version = 1;
    s->seed = seed;
    s->mode = B1U_MODE_3D;
    sky_preset(s, B1U_SKY_DAY);
    style_preset(s, B1U_STYLE_SOFT);
    s->sun_size = 0.0015f;
    s->cloud_speed = 0.04f;
    s->terrain = B1U_TER_NONE;
    s->terrain_height = 2.0f;
    s->terrain_scale = 0.08f;
    s->water_level = 0.0f;
    set3(s->water_color, 0.05f, 0.25f, 0.35f);
    s->snow_line = 1000.0f;
    s->cam_motion = B1U_CAM_STATIC;
    s->fov = 50.0f;
    s->cam_speed = 1.0f;
    s->cam_height = 18.0f; /* elevation angle (degrees) */
    s->cam_dist = 1.0f;    /* framing multiplier */
    s->duration = 6.0f;
    s->fps = 30.0f;
    s->quality = 1;
    s->tempo = 112.0f;
    s->music_mode = 0;
    s->music_energy = 1;
    /* JMV defaults: cream / black / pastel accents */
    set3(s->motion.bg, 0.96f, 0.94f, 0.89f);
    set3(s->motion.ink, 0.09f, 0.09f, 0.11f);
    set3(s->motion.accent[0], 0.6f, 0.88f, 0.78f);
    set3(s->motion.accent[1], 0.76f, 0.69f, 0.95f);
    set3(s->motion.accent[2], 0.98f, 0.7f, 0.78f);
    set3(s->motion.accent[3], 1.0f, 0.78f, 0.62f);
    s->motion.naccent = 4;
    s->motion.family_mask = 0;
    s->motion.density = 0.55f;
    s->motion.energy = 0.6f;
    s->motion.depth25 = 0.6f;
    s->motion.grain = 0.035f;
    s->motion.text_free = 1;
}

/* ------------------------------------------------------------------ prompt parsing */

typedef struct {
    int kind;     /* shape id (<100) or composite id (>=100) */
    int count;
    float scale;
    int has_color, has_color2;
    float color[3], color2[3];
    int mat;      /* material preset or -1 */
    int anim;
    int unknown;   /* created from an unbound word */
    char word[32];
} group_t;

/* character traits named in a prompt; -1 = leave to the generator */
typedef struct {
    int body, hair, ears, horns, tail, fem, archetype, brow_set, pend_pattern;
    int robot;          /* a machine: "robot", "mecha", "android" */
    int weapon;         /* B1U_WPN_* in the hand: "with a sword", or a samurai's katana */
    float brow;
    int ngarm;
    struct { int type, pattern, has_color; float color[3]; } garm[B1U_MAX_GARM];
} char_hints;

typedef struct {
    group_t g[24];
    int ng;
    int arrange;
    float frame_mul;
    float elev;
    int elev_set;
    float speed;
    int moods[8];
    int nmoods;
    int leftover_color;
    float leftover[3];
    int leftover_mat;
    int leftover_anim;
    int fight;
    int dojo;
    int persons;
    int space;
    int snow;
    int water;
    int sky_set, ter_set, style_set, cam_set;
    int aurora;
    int families;
    int ncolors;
    int action;
    int paint;   /* -1 none, else B1U_PT_* */
    int paint_weak;     /* the interior came only from "school" (a "school uniform" can stand in a forest) */
    int school;         /* school words: the people wear school uniforms */
    int season, biome; /* world grammar hints, -1 unset */
    int trees;          /* a season word that names trees (cherry, sakura, maple) */
    int mtn, ter_kind;  /* mountains named; last non-mountain terrain word (0 none) */
    char_hints ch;      /* character traits named in the prompt (the first person) */
    char_hints ch2;     /* the second person's traits, in fights and pairs */
    int subj;           /* whom trait words describe: 0 the first person, 1 the second */
    int outfit_set[2];  /* a colour named for a person without a garment ("a girl in red") */
    float outfit[2][3];
    int last_person_tok;
} parse_t;

/* words now describe the second person ("... fights a man in navy"). A colour still pending
 * belongs to the first: "a girl in red fights ..." dresses her. */
static void next_subject(parse_t *P, int *pend_color, int *pend_color2, const float *pc) {
    if (P->subj) return;
    if (*pend_color) {
        P->outfit_set[0] = 1;
        memcpy(P->outfit[0], pc, sizeof P->outfit[0]);
        *pend_color = *pend_color2 = 0;
    }
    P->subj = 1;
}

static int noun_material(const char *w) {
    if (!strcmp(w, "marble")) return M_MARBLE;
    if (!strcmp(w, "stone") || !strcmp(w, "rock")) return M_STONE;
    if (!strcmp(w, "crystal")) return M_CRYSTAL;
    if (!strcmp(w, "pearl")) return M_PEARL;
    if (!strcmp(w, "brick")) return M_CONCRETE;
    return -1;
}

static int tokenize(const char *prompt, char toks[][32], int maxt) {
    int n = 0;
    const char *p = prompt;
    while (*p && n < maxt) {
        while (*p && !(isalnum((unsigned char)*p) || (*p == '.' && isdigit((unsigned char)p[1])))) p++;
        if (!*p) break;
        int k = 0;
        while (*p && (isalnum((unsigned char)*p) || *p == '\'' || (*p == '.' && isdigit((unsigned char)p[1]))) && k < 31) {
            if (*p != '\'') toks[n][k++] = (char)tolower((unsigned char)*p);
            p++;
        }
        toks[n][k] = 0;
        if (k) n++;
        while (*p && (isalnum((unsigned char)*p))) p++;
    }
    return n;
}

/* a lexicon entry for w; a numeral is described in *num, which the caller owns (it was one
 * static entry shared by all threads, so concurrent compiles could swap their counts) */
static const b1u_lex *lookup_word(const char *w, char *norm, size_t nn, b1u_lex *num) {
    const b1u_lex *e = b1u_lex_find(w);
    snprintf(norm, nn, "%s", w);
    if (e) return e;
    size_t l = strlen(w);
    char tmp[40];
    /* plurals */
    if (l > 3 && w[l - 1] == 's') {
        snprintf(tmp, sizeof tmp, "%.*s", (int)(l - 1), w);
        if ((e = b1u_lex_find(tmp))) { snprintf(norm, nn, "%s", tmp); return e; }
        if (l > 4 && w[l - 2] == 'e') {
            snprintf(tmp, sizeof tmp, "%.*s", (int)(l - 2), w);
            if ((e = b1u_lex_find(tmp))) { snprintf(norm, nn, "%s", tmp); return e; }
        }
        if (l > 4 && w[l - 3] == 'i' && w[l - 2] == 'e') {
            snprintf(tmp, sizeof tmp, "%.*sy", (int)(l - 3), w);
            if ((e = b1u_lex_find(tmp))) { snprintf(norm, nn, "%s", tmp); return e; }
        }
    }
    /* simple numerals */
    char *end;
    long v = strtol(w, &end, 10);
    if (*end == 0 && v > 0) {
        memset(num, 0, sizeof *num);
        num->w = "number";
        num->cat = L_NUM;
        num->a = v > 64 ? 64 : (int)v;
        return num;
    }
    return NULL;
}

static void append_word(char *dst, size_t n, const char *w) {
    size_t l = strlen(dst);
    if (l + strlen(w) + 2 >= n) return;
    if (l) strcat(dst, " ");
    strcat(dst, w);
}

static void parse_prompt(b1u_scene *s, parse_t *P, const char *prompt) {
    char toks[160][32];
    int nt = tokenize(prompt, toks, 160);
    int pend_count = 0, pend_color = 0, pend_color2 = 0, pend_mat = -1, pend_anim = 0;
    int last_color_tok = -10; /* the token of the last colour word: "a red robot" */
    float pc[3] = {0}, pc2[3] = {0}, pend_scale = 1.0f;
    int last_group = -1, since_group = 99;
    for (int i = 0; i < nt; i++) {
        const b1u_lex *e = NULL;
        b1u_lex num_e, num_nx; /* storage for a numeral word (this one, the next) */
        char norm[64];
        int used = 1;
        /* try trigram, then bigram with '-' joins */
        if (i + 2 < nt) {
            char tri[100];
            snprintf(tri, sizeof tri, "%s-%s-%s", toks[i], toks[i + 1], toks[i + 2]);
            if ((e = b1u_lex_find(tri))) { used = 3; snprintf(norm, sizeof norm, "%s", tri); }
        }
        if (!e && i + 1 < nt) {
            char bi[70];
            snprintf(bi, sizeof bi, "%s-%s", toks[i], toks[i + 1]);
            if ((e = b1u_lex_find(bi))) { used = 2; snprintf(norm, sizeof norm, "%s", bi); }
        }
        if (!e) e = lookup_word(toks[i], norm, sizeof norm, &num_e);
        /* noun used as a material adjective: "marble statue", "stone tower" */
        if (e && (e->cat == L_SHAPE || e->cat == L_COMP) && i + 1 < nt) {
            char n2[64];
            const b1u_lex *nx = lookup_word(toks[i + 1], n2, sizeof n2, &num_nx);
            int nm = noun_material(norm);
            if (nm >= 0 && nx && (nx->cat == L_SHAPE || nx->cat == L_COMP || nx->cat == L_PERSON)) {
                pend_mat = nm;
                append_word(s->bound, sizeof s->bound, norm);
                continue;
            }
        }
        i += used - 1;
        since_group++;
        if (!e) {
            /* unknown word: provenance + seed perturbation; a noun after modifiers becomes a form */
            append_word(s->unbound, sizeof s->unbound, toks[i]);
            s->seed = b1u_mix64(s->seed ^ b1u_hash_str(toks[i]));
            /* an unknown word directly before a known noun is a modifier ("sports car") */
            int before_noun = 0;
            if (i + 1 < nt) {
                char n2[64];
                const b1u_lex *nx = lookup_word(toks[i + 1], n2, sizeof n2, &num_nx);
                before_noun = nx && (nx->cat == L_SHAPE || nx->cat == L_COMP || nx->cat == L_PERSON);
            }
            int looks_noun = !before_noun && (pend_color || pend_mat >= 0 || pend_count || pend_scale != 1.0f);
            if (looks_noun && P->ng < 24) {
                group_t *g = &P->g[P->ng++];
                memset(g, 0, sizeof *g);
                g->kind = C_SCULPTURE;
                g->count = pend_count ? pend_count : 1;
                g->scale = pend_scale;
                g->has_color = pend_color;
                cp3(g->color, pc);
                g->has_color2 = pend_color2;
                cp3(g->color2, pc2);
                g->mat = pend_mat;
                g->anim = pend_anim;
                g->unknown = 1;
                snprintf(g->word, sizeof g->word, "%s", toks[i]);
                last_group = P->ng - 1;
                since_group = 0;
                pend_count = pend_color = pend_color2 = pend_anim = 0;
                pend_mat = -1;
                pend_scale = 1.0f;
            }
            continue;
        }
        if (e->cat != L_STOP && e->cat != L_ADJ) append_word(s->bound, sizeof s->bound, norm);
        if (e->cat == L_STOP && P->persons >= 1 && (!strcmp(norm, "against") || !strcmp(norm, "vs") || !strcmp(norm, "versus")))
            next_subject(P, &pend_color, &pend_color2, pc);
        switch (e->cat) {
        case L_COLOR:
            last_color_tok = i;
            if (pend_color) { pend_color2 = 1; set3(pc2, e->f0, e->f1, e->f2); }
            else { pend_color = 1; set3(pc, e->f0, e->f1, e->f2); }
            if (P->ncolors < 4) {
                set3(s->motion.accent[P->ncolors], e->f0, e->f1, e->f2);
                P->ncolors++;
                s->motion.naccent = P->ncolors;
            }
            break;
        case L_MAT: pend_mat = e->a; break;
        case L_NUM: pend_count = e->a; break;
        case L_SIZE: pend_scale *= e->f0; break;
        case L_ANIM:
            if (last_group >= 0 && since_group <= 2) P->g[last_group].anim |= e->a;
            else pend_anim |= e->a;
            P->leftover_anim |= e->a;
            break;
        case L_SHAPE:
        case L_COMP:
            if (e->a == C_ROBOT) {
                /* a robot is a character, drawn as a machine: it is counted, fights and talks as
                 * a person does ("a girl fights a robot", "a robot girl", "two robots") */
                int plural = pend_count >= 2 || (!pend_count && strcmp(norm, toks[i]) != 0);
                /* a colour just before the word is the robot's ("a girl and a red robot") */
                int own = pend_color && i - last_color_tok <= 1;
                if (own) pend_color = pend_color2 = 0;
                if (i - P->last_person_tok > 1) {
                    if (P->persons >= 1) next_subject(P, &pend_color, &pend_color2, pc);
                    P->persons += pend_count ? pend_count : plural ? 2 : 1;
                }
                P->last_person_tok = i;
                (P->subj ? &P->ch2 : &P->ch)->robot = 1;
                if (own) {
                    P->outfit_set[P->subj] = 1;
                    memcpy(P->outfit[P->subj], pc, sizeof P->outfit[0]);
                }
                if (plural) P->ch.robot = P->ch2.robot = 1;
                pend_count = 0;
                break;
            }
            if (last_group >= 0 && since_group == 1 && !pend_count && !pend_color &&
                (P->g[last_group].kind == e->a || !strcmp(norm, "gate") || !strcmp(norm, "tree") ||
                 !strcmp(norm, "building") || !strcmp(norm, "house") || !strcmp(norm, "tower"))) {
                /* head noun of a compound already bound ("torii gate", "pine tree") */
                since_group = 0;
                break;
            }
            if (P->ng < 24) {
                group_t *g = &P->g[P->ng++];
                memset(g, 0, sizeof *g);
                g->kind = e->cat == L_SHAPE ? e->a : e->a;
                g->count = pend_count ? pend_count : 1;
                if (!pend_count && strlen(toks[i]) > 3 && toks[i][strlen(toks[i]) - 1] == 's' && strcmp(norm, toks[i]) != 0)
                    g->count = e->cat == L_SHAPE ? 5 : 4; /* bare plural: "spheres", "mushrooms" */
                g->scale = pend_scale;
                g->has_color = pend_color;
                cp3(g->color, pc);
                g->has_color2 = pend_color2;
                cp3(g->color2, pc2);
                g->mat = pend_mat;
                g->anim = pend_anim;
                snprintf(g->word, sizeof g->word, "%s", norm);
                last_group = P->ng - 1;
                since_group = 0;
                if (e->a == C_MOON) { s->moon = 1.0f; }
            }
            pend_count = pend_color = pend_color2 = pend_anim = 0;
            pend_mat = -1;
            pend_scale = 1.0f;
            break;
        case L_SKY:
            sky_preset(s, e->a);
            P->sky_set = 1;
            if (e->f0 > 0) P->aurora = 1;
            if (!strcmp(norm, "stars") || !strcmp(norm, "starry")) s->stars = 1.4f;
            break;
        case L_SPACE: P->space = 1; break;
        case L_CLOUD: s->cloud_cover = e->f0; break;
        case L_TER:
            s->terrain = e->a;
            P->ter_set = 1;
            if (e->a == B1U_TER_MOUNTAINS) P->mtn = 1; else P->ter_kind = e->a;
            break;
        case L_WATER: P->water = e->a; break;
        case L_SNOW: P->snow = 1; break;
        case L_STYLE: {
            /* painting and drawing words choose a finish (real strokes over the render) */
            static const char *const oilw[] = {"painterly", "painting", "oil", "impressionist", "gouache", "impasto",
                                               "brushstrokes", "oil-painting"};
            static const char *const skw[] = {"sketch", "drawing", "sketched"};
            static const char *const grw[] = {"pencil", "graphite", "hatching"};
            static const char *const fiw[] = {"film", "35mm", "16mm", "celluloid", "film-grain", "filmic"};
            int fin = 0;
            for (size_t k = 0; k < sizeof oilw / sizeof *oilw; k++) if (!strcmp(norm, oilw[k])) fin = B1U_FINISH_OIL;
            for (size_t k = 0; k < sizeof skw / sizeof *skw; k++) if (!strcmp(norm, skw[k])) fin = B1U_FINISH_SKETCH;
            for (size_t k = 0; k < sizeof grw / sizeof *grw; k++) if (!strcmp(norm, grw[k])) fin = B1U_FINISH_GRAPHITE;
            for (size_t k = 0; k < sizeof fiw / sizeof *fiw; k++) if (!strcmp(norm, fiw[k])) fin = B1U_FINISH_FILM;
            if (fin) s->finish = fin;
            if (fin == B1U_FINISH_SKETCH || fin == B1U_FINISH_GRAPHITE) break; /* draw over a plainly shaded render */
            if (fin == B1U_FINISH_FILM && P->style_set) break;            /* film over the chosen look */
            style_preset(s, e->a);
            P->style_set = 1;
            break;
        }
        case L_CAM: s->cam_motion = e->a; P->cam_set = 1; break;
        case L_ARRANGE:
            if (e->a == 100) P->frame_mul = e->f0;
            else if (e->a == 101) { P->elev = e->f0; P->elev_set = 1; }
            else P->arrange = e->a;
            break;
        case L_WX: s->weather = e->a; s->weather_amount = 0.65f; break;
        case L_FOG: s->fog_density = fmaxf(s->fog_density, e->f0); break;
        case L_MOOD: if (P->nmoods < 8) P->moods[P->nmoods++] = e->a; break;
        case L_MOTION: break; /* scenes are animation: motion-design words no longer switch modes */
        case L_FAMILY: P->families |= e->a; break;
        case L_FIGHT:
            P->fight = 1;
            if (e->a == 1) P->dojo = 1;
            if (!strcmp(norm, "karate") || !strcmp(norm, "judo")) P->ch.archetype = P->ch2.archetype = 6;
            if (P->persons >= 1) next_subject(P, &pend_color, &pend_color2, pc); /* "a girl fights a man" */
            break;
        case L_PERSON: {
            /* adjacent person nouns name one person ("samurai girl", "ninja woman") */
            /* "two samurai", "two girls": the traits name both */
            int many = pend_count >= 2 || (used == 1 && strcmp(norm, toks[i]) != 0);
            if (i - P->last_person_tok > 1) {
                if (P->persons >= 1) next_subject(P, &pend_color, &pend_color2, pc); /* "a girl and a boy" */
                P->persons += pend_count ? pend_count : 1;
            }
            P->last_person_tok = i;
            pend_count = 0;
            char_hints *h = P->subj ? &P->ch2 : &P->ch;
            if (!strcmp(norm, "girl") || !strcmp(norm, "woman") || !strcmp(norm, "lady") || !strcmp(norm, "princess") ||
                !strcmp(norm, "witch") || !strcmp(norm, "swordswoman") || !strcmp(norm, "schoolgirl"))
                h->fem = 1;
            else if (!strcmp(norm, "boy") || !strcmp(norm, "man") || !strcmp(norm, "swordsman") || !strcmp(norm, "schoolboy")) h->fem = 0;
            if (!strcmp(norm, "schoolgirl") || !strcmp(norm, "schoolboy") || !strcmp(norm, "student") || !strcmp(norm, "students") ||
                !strcmp(norm, "classmate") || !strcmp(norm, "classmates"))
                P->school = 1;
            if ((!strcmp(norm, "students") || !strcmp(norm, "classmates")) && P->persons < 2) P->persons = 2;
            if (!strcmp(norm, "samurai")) h->archetype = 1;
            else if (!strcmp(norm, "ninja")) h->archetype = 2;
            else if (!strcmp(norm, "monk")) h->archetype = 3;
            else if (!strcmp(norm, "wizard") || !strcmp(norm, "mage") || !strcmp(norm, "witch")) h->archetype = 4;
            else if (!strcmp(norm, "knight") || !strcmp(norm, "warrior")) h->archetype = 5;
            /* the sword is part of who they are, unless the prompt arms them otherwise */
            if (!h->weapon) {
                if (!strcmp(norm, "samurai") || !strcmp(norm, "swordsman") || !strcmp(norm, "swordswoman")) h->weapon = B1U_WPN_KATANA;
                else if (!strcmp(norm, "knight")) h->weapon = B1U_WPN_SWORD;
            }
            if (many && !P->subj) {
                if (h->fem >= 0) P->ch2.fem = h->fem;
                if (h->archetype) P->ch2.archetype = h->archetype;
                if (h->weapon) P->ch2.weapon = h->weapon;
            }
            break;
        }
        case L_TRAIT: {
            char_hints *h = P->subj ? &P->ch2 : &P->ch;
            switch (e->a) {
            case 0: h->body = (int)e->f0; if (!strcmp(norm, "teddy")) h->ears = B1U_EARS_BEAR; break;
            case 1: h->hair = (int)e->f0; break;
            case 2: h->ears = (int)e->f0; if (e->f1 > 0) h->tail = 1; break;
            case 3: h->horns = 1; if (e->f1 > 0) h->tail = 1; break;
            case 4: h->tail = 1; break;
            case 5:
                if (!strcmp(norm, "uniform") || !strcmp(norm, "seifuku") || !strcmp(norm, "gakuran") || !strcmp(norm, "sailor"))
                    P->school = 1;
                if (h->ngarm < B1U_MAX_GARM) {
                    int gi = h->ngarm++;
                    h->garm[gi].type = (int)e->f0;
                    h->garm[gi].pattern = h->pend_pattern;
                    if (!h->garm[gi].pattern && pend_mat == M_STRIPED) h->garm[gi].pattern = B1U_CPAT_STRIPES;
                    if (!h->garm[gi].pattern && pend_mat == M_CHECKER) h->garm[gi].pattern = B1U_CPAT_CHECK;
                    if (pend_mat == M_STRIPED || pend_mat == M_CHECKER) pend_mat = -1;
                    h->pend_pattern = 0;
                    if (pend_color) {
                        h->garm[gi].has_color = 1;
                        set3(h->garm[gi].color, pc[0], pc[1], pc[2]);
                        pend_color = 0;
                        pend_color2 = 0;
                    }
                }
                break;
            case 6: h->pend_pattern = (int)e->f0; break;
            case 8: h->brow = e->f0; h->brow_set = 1; break;
            case 9: {
                /* a weapon in the person's hand ("a girl with a sword"); a plural arms both
                 * ("two samurai with swords"); a glowing sword is a blade of light */
                int w = (int)e->f0;
                if ((pend_mat == M_GLOW || pend_mat == M_NEON) && w != B1U_WPN_STAFF) {
                    w = B1U_WPN_BEAM;
                    pend_mat = -1;
                }
                h->weapon = w;
                /* "a sword fight" arms both; "a girl with a sword fights ..." arms her */
                const char *nx = i + 1 < nt ? toks[i + 1] : "";
                int w0 = i - used + 1;
                int held = (w0 >= 1 && !strcmp(toks[w0 - 1], "with")) || (w0 >= 2 && !strcmp(toks[w0 - 2], "with"));
                int duel = !held && (!strcmp(nx, "fight") || !strcmp(nx, "fighting") || !strcmp(nx, "duel") || !strcmp(nx, "battle"));
                if (duel || (used == 1 && (strcmp(norm, toks[i]) != 0 || !strcmp(norm, "knives") || !strcmp(norm, "staves"))))
                    P->ch.weapon = P->ch2.weapon = w;
                break;
            }
            }
            break;
        }
        case L_SPEED: P->speed = P->speed > 0 ? P->speed * e->f0 : e->f0; break;
        case L_QUALITY: s->quality = e->a; break;
        case L_VOICE: s->voice = 1; break;
        case L_PAINT:
            if (!strcmp(norm, "school")) {
                P->school = 1;
                if (P->paint < 0) P->paint_weak = 1;
            } else {
                P->paint_weak = 0;
            }
            P->paint = e->a;
            break;
        case L_WORLD:
            if (e->a == 0) {
                P->season = (int)e->f0;
                if (e->f1 > 0) P->trees = 1;
            } else if (e->f0 >= 0) P->biome = (int)e->f0;
            break;
        case L_ACTION:
            P->action = e->a;
            if (e->f0 > 0) P->persons += 1; /* "dancer", "runner" imply a person */
            break;
        default: break;
        }
    }
    {
        int known = 0;
        for (int g = 0; g < P->ng; g++) known += !P->g[g].unknown;
        if (known > 0 || P->fight || P->persons) {
            int k = 0;
            for (int g = 0; g < P->ng; g++)
                if (!P->g[g].unknown) P->g[k++] = P->g[g];
            P->ng = k;
        }
    }
    if (P->ch.pend_pattern && P->ch.ngarm) P->ch.garm[P->ch.ngarm - 1].pattern = P->ch.pend_pattern; /* "pants with koi" */
    if (P->ch2.pend_pattern && P->ch2.ngarm) P->ch2.garm[P->ch2.ngarm - 1].pattern = P->ch2.pend_pattern;
    if (pend_color && P->persons >= 1) { /* "... a man in navy": the colour dresses the person last named */
        P->outfit_set[P->subj] = 1;
        memcpy(P->outfit[P->subj], pc, sizeof P->outfit[0]);
    }
    /* clothes, species features or a body type imply someone wearing them */
    if (!P->fight && P->persons == 0 &&
        (P->ch.ngarm || P->ch.ears > 0 || P->ch.horns > 0 || P->ch.tail > 0 || P->ch.body >= 0 || P->ch.hair >= 0 || P->ch.archetype))
        P->persons = 1;
    /* school words dress the cast in school uniforms (unless a person is a samurai, ninja ...).
     * "school" alone is a place: an empty school hallway stays empty */
    if (P->school && (P->persons > 0 || P->fight)) {
        if (!P->ch.archetype) P->ch.archetype = 7;
        if (!P->ch2.archetype) P->ch2.archetype = 7;
    }
    if (pend_mat >= 0) P->leftover_mat = pend_mat + 1;
    if (pend_color) {
        cp3(P->leftover, pc);
        if (P->ng > 0) {
            /* trailing colour: paint uncoloured groups */
            for (int g = 0; g < P->ng; g++)
                if (!P->g[g].has_color) { P->g[g].has_color = 1; cp3(P->g[g].color, pc); }
        } else {
            P->leftover_color = 99; /* colour with no noun: tint the world */
        }
    }
    if (pend_mat >= 0)
        for (int g = 0; g < P->ng; g++)
            if (P->g[g].mat < 0) P->g[g].mat = pend_mat;
    if (pend_anim)
        for (int g = 0; g < P->ng; g++) P->g[g].anim |= pend_anim;
}

/* ------------------------------------------------------------------ composites */

typedef struct {
    float x, z, ground, scale;
} anchor_t;


static int group_material(b1u_scene *s, b1u_rng *r, const group_t *g, const float *fallback) {
    float alb[3], alb2[3], rough, metal, emit, psc;
    int pat;
    const float *c = g->has_color ? g->color : fallback;
    int m = g->mat >= 0 ? g->mat : M_PLASTIC;
    mat_preset(m, c, 1, alb, alb2, &rough, &metal, &emit, &pat, &psc);
    if (g->mat >= 0 && !g->has_color) mat_preset(m, c, 0, alb, alb2, &rough, &metal, &emit, &pat, &psc);
    if (g->mat < 0) rough = b1u_rng_range(r, 0.25f, 0.6f);
    if (g->has_color2) cp3(alb2, g->color2);
    int id = add_mat(s, alb, rough, metal, emit, pat);
    s->mats[id].pattern_scale = psc;
    cp3(s->mats[id].albedo2, alb2);
    return id;
}

static int simple_mat(b1u_scene *s, float r, float g, float b, float rough) {
    float c[3] = {r, g, b};
    return add_mat(s, c, rough, 0, 0, 0);
}

static void obj_anim(b1u_object *o, int anim, float phase, float speed) {
    if (!o) return;
    o->anim = anim;
    o->phase = phase;
    o->anim_speed = speed;
}

/* every composite is built around an anchor on the ground; returns its radius */
static float build_group(b1u_scene *s, b1u_rng *r, const group_t *g, anchor_t A, int idx, float speed) {
    float sc = A.scale;
    float x = A.x, z = A.z, y0 = A.ground;
    float ph = (float)idx * 0.7f + b1u_rng_range(r, 0, 6.28f);
    const float *pal = g->has_color ? g->color : NULL;
    float defcol[3];
    hsv2rgb(b1u_rng_range(r, 0, 1), b1u_rng_range(r, 0.45f, 0.75f), b1u_rng_range(r, 0.65f, 0.95f), defcol);
    if (!pal) pal = defcol;
    int start = s->nobjs;
    float rad = sc;
    int float_up = (g->anim & B1U_ANIM_BOB) ? 1 : 0;
    float lift = float_up ? 0.6f * sc : 0.0f;
    switch (g->kind) {
    case B1U_SH_SPHERE: case B1U_SH_BOX: case B1U_SH_TORUS: case B1U_SH_CYLINDER: case B1U_SH_CAPSULE:
    case B1U_SH_CONE: case B1U_SH_OCTA: case B1U_SH_PYRAMID: case B1U_SH_ROCK: case B1U_SH_HALFSPHERE: {
        int m = group_material(s, r, g, pal);
        float sx = sc, sy = sc, sz = sc, cy = y0 + sc + lift;
        if (g->kind == B1U_SH_TORUS) { sx = sc; sy = sc * 0.32f; cy = y0 + sc * 0.32f + lift + (float_up ? sc * 0.6f : 0); }
        if (g->kind == B1U_SH_CYLINDER) { sx = sc * 0.55f; sy = sc * 1.3f; cy = y0 + sy + lift; }
        if (g->kind == B1U_SH_CAPSULE) { sx = sc * 0.45f; sy = sc * 0.7f; cy = y0 + sx + sy + lift; }
        if (g->kind == B1U_SH_CONE || g->kind == B1U_SH_PYRAMID) { sx = sc * 1.1f; sy = sc * 0.9f; cy = y0 + sy + lift; }
        if (g->kind == B1U_SH_OCTA) { cy = y0 + sc + lift + (float_up ? 0.3f : 0); }
        if (g->kind == B1U_SH_HALFSPHERE) { cy = y0 + lift; }
        if (g->kind == B1U_SH_BOX) { sx = sy = sz = sc * 0.85f; cy = y0 + sy + lift; }
        b1u_object *o = add_obj(s, g->kind, x, cy, z, sx, sy, sz, m);
        if (o && g->kind == B1U_SH_BOX) { o->round = 0.04f * sc; o->rot[1] = b1u_rng_range(r, -0.6f, 0.6f); }
        if (o && g->kind == B1U_SH_TORUS && float_up) o->rot[0] = 1.2f;
        if (o && g->kind == B1U_SH_OCTA) { o->size[0] = sc; o->rot[1] = 0.4f; }
        break;
    }
    case C_TREE: case C_PINE: case C_PALM: {
        int trunk = simple_mat(s, 0.36f, 0.24f, 0.14f, 0.9f);
        float leaf[3];
        if (g->has_color) cp3(leaf, g->color);
        else if (s->sky == B1U_SKY_SUNSET && b1u_rng_unit(r) < 0.5) set3(leaf, 0.85f, 0.45f, 0.2f);
        else set3(leaf, 0.2f + b1u_rng_range(r, 0, 0.12f), 0.48f + b1u_rng_range(r, 0, 0.15f), 0.18f);
        if (s->weather == B1U_WX_PETALS && !g->has_color) set3(leaf, 1.0f, 0.72f, 0.82f);
        int lm = simple_mat(s, leaf[0], leaf[1], leaf[2], 0.85f);
        if (g->kind == C_PINE) {
            add_obj(s, B1U_SH_CYLINDER, x, y0 + 0.4f * sc, z, 0.12f * sc, 0.4f * sc, 0, trunk);
            for (int k = 0; k < 3; k++) {
                float w = (1.0f - 0.25f * k) * 0.9f * sc;
                b1u_object *o = add_obj(s, B1U_SH_CONE, x, y0 + (0.95f + 0.55f * k) * sc, z, w, 0.55f * sc, 0, lm);
                if (o) { o->smooth = 0; }
            }
            rad = 0.9f * sc;
        } else if (g->kind == C_PALM) {
            add_obj(s, B1U_SH_CAPSULE, x, y0 + 1.5f * sc, z, 0.1f * sc, 1.4f * sc, 0, trunk);
            for (int k = 0; k < 5; k++) {
                b1u_object *o = add_obj(s, B1U_SH_CAPSULE, x, y0 + 3.0f * sc, z, 0.07f * sc, 0.75f * sc, 0, lm);
                if (o) { o->rot[1] = k * 1.2566f; o->rot[2] = 1.15f; o->pivot[1] = y0 + 3.0f * sc; }
            }
            rad = 1.2f * sc;
        } else {
            add_obj(s, B1U_SH_CYLINDER, x, y0 + 0.6f * sc, z, 0.14f * sc, 0.6f * sc, 0, trunk);
            b1u_object *o = add_obj(s, B1U_SH_ROCK, x, y0 + 1.6f * sc, z, 0.85f * sc, 0, 0, lm);
            b1u_object *o2 = add_obj(s, B1U_SH_ROCK, x + 0.45f * sc, y0 + 1.35f * sc, z + 0.2f * sc, 0.55f * sc, 0, 0, lm);
            if (o2) { o2->smooth = 1; o2->round = 0.3f * sc; }
            (void)o;
            rad = 1.0f * sc;
        }
        if (g->anim & B1U_ANIM_SWAY)
            for (int k = start; k < s->nobjs; k++) { obj_anim(&s->objs[k], B1U_ANIM_SWAY, ph, speed); s->objs[k].pivot[1] = y0; s->objs[k].pivot[0] = x; s->objs[k].pivot[2] = z; }
        return rad;
    }
    case C_HOUSE: {
        int wall = group_material(s, r, g, (float[]){0.92f, 0.88f, 0.8f});
        int roof = simple_mat(s, 0.62f, 0.18f, 0.12f, 0.7f);
        int door = simple_mat(s, 0.3f, 0.2f, 0.12f, 0.8f);
        add_obj(s, B1U_SH_BOX, x, y0 + 0.6f * sc, z, 0.8f * sc, 0.6f * sc, 0.7f * sc, wall);
        b1u_object *o = add_obj(s, B1U_SH_PYRAMID, x, y0 + 1.55f * sc, z, 1.95f * sc, 0.35f * sc, 0, roof);
        (void)o;
        add_obj(s, B1U_SH_BOX, x, y0 + 0.3f * sc, z + 0.7f * sc, 0.15f * sc, 0.3f * sc, 0.03f * sc, door);
        add_obj(s, B1U_SH_BOX, x + 0.45f * sc, y0 + 1.6f * sc, z - 0.2f * sc, 0.1f * sc, 0.3f * sc, 0.1f * sc, wall);
        rad = 1.1f * sc;
        break;
    }
    case C_TOWER: {
        int m = group_material(s, r, g, (float[]){0.7f, 0.72f, 0.78f});
        if (s->sky == B1U_SKY_NIGHT || s->sky == B1U_SKY_SUNSET) {
            s->mats[m].pattern = B1U_PAT_WINDOWS;
            s->mats[m].pattern_scale = 1.0f;
            set3(s->mats[m].albedo2, 1.0f, 0.82f, 0.45f);
        }
        b1u_object *o = add_obj(s, B1U_SH_BOX, x, y0 + 2.5f * sc, z, 0.6f * sc, 2.5f * sc, 0.6f * sc, m);
        if (o) o->round = 0.02f;
        add_obj(s, B1U_SH_CONE, x, y0 + 5.4f * sc, z, 0.5f * sc, 0.4f * sc, 0, m);
        rad = 2.6f * sc;
        break;
    }
    case C_CITY: {
        int m = group_material(s, r, g, (float[]){0.55f, 0.6f, 0.68f});
        s->mats[m].pattern = B1U_PAT_WINDOWS;
        s->mats[m].pattern_scale = 1.0f;
        if (s->sky == B1U_SKY_NIGHT || s->sky == B1U_SKY_SUNSET || s->style == B1U_STYLE_NEON)
            set3(s->mats[m].albedo2, 1.0f, 0.8f, 0.45f);
        else {
            cp3(s->mats[m].albedo2, s->mats[m].albedo);
            for (int i = 0; i < 3; i++) s->mats[m].albedo2[i] *= 0.5f;
        }
        b1u_object *o = add_obj(s, B1U_SH_BOX, x, y0 + 2.2f * sc, z, 0.75f * sc, 2.2f * sc, 0.75f * sc, m);
        if (o) {
            o->rep_n[0] = 4; o->rep_n[1] = 4;
            o->rep_s[0] = 2.6f * sc; o->rep_s[1] = 2.6f * sc;
            o->vary = 1;
        }
        rad = 13.0f * sc;
        break;
    }
    case C_FOREST: {
        int trunk = simple_mat(s, 0.33f, 0.22f, 0.13f, 0.9f);
        float leaf[3];
        if (g->has_color) cp3(leaf, g->color); else set3(leaf, 0.18f, 0.42f, 0.17f);
        if (s->snow_line < -50.0f) set3(leaf, 0.85f, 0.9f, 0.95f);
        int lm = simple_mat(s, leaf[0], leaf[1], leaf[2], 0.9f);
        b1u_object *t1 = add_obj(s, B1U_SH_CYLINDER, x, y0 + 0.5f * sc, z, 0.1f * sc, 0.5f * sc, 0, trunk);
        b1u_object *t2 = add_obj(s, B1U_SH_CONE, x, y0 + 1.6f * sc, z, 0.8f * sc, 0.8f * sc, 0, lm);
        b1u_object *t3 = add_obj(s, B1U_SH_CONE, x, y0 + 2.4f * sc, z, 0.55f * sc, 0.55f * sc, 0, lm);
        b1u_object *ts[3] = {t1, t2, t3};
        for (int k = 0; k < 3; k++)
            if (ts[k]) {
                ts[k]->rep_n[0] = 6; ts[k]->rep_n[1] = 6;
                ts[k]->rep_s[0] = 2.3f * sc; ts[k]->rep_s[1] = 2.3f * sc;
            }
        rad = 14.0f * sc;
        break;
    }
    case C_SNOWMAN: {
        int sn = simple_mat(s, 0.96f, 0.97f, 1.0f, 0.7f);
        int dk = simple_mat(s, 0.05f, 0.05f, 0.06f, 0.5f);
        int nose = simple_mat(s, 1.0f, 0.5f, 0.1f, 0.5f);
        add_obj(s, B1U_SH_SPHERE, x, y0 + 0.6f * sc, z, 0.65f * sc, 0, 0, sn);
        b1u_object *o2 = add_obj(s, B1U_SH_SPHERE, x, y0 + 1.45f * sc, z, 0.45f * sc, 0, 0, sn);
        if (o2) { o2->smooth = 1; o2->round = 0.1f * sc; }
        b1u_object *o3 = add_obj(s, B1U_SH_SPHERE, x, y0 + 2.1f * sc, z, 0.32f * sc, 0, 0, sn);
        if (o3) { o3->smooth = 1; o3->round = 0.08f * sc; }
        add_obj(s, B1U_SH_SPHERE, x - 0.11f * sc, y0 + 2.2f * sc, z + 0.28f * sc, 0.045f * sc, 0, 0, dk);
        add_obj(s, B1U_SH_SPHERE, x + 0.11f * sc, y0 + 2.2f * sc, z + 0.28f * sc, 0.045f * sc, 0, 0, dk);
        b1u_object *n = add_obj(s, B1U_SH_CONE, x, y0 + 2.1f * sc, z + 0.45f * sc, 0.07f * sc, 0.16f * sc, 0, nose);
        if (n) n->rot[0] = 1.5708f;
        add_obj(s, B1U_SH_CYLINDER, x, y0 + 2.5f * sc, z, 0.3f * sc, 0.2f * sc, 0, dk);
        rad = 1.2f * sc;
        break;
    }
    case C_MUSHROOM: {
        int stem = simple_mat(s, 0.95f, 0.92f, 0.85f, 0.7f);
        float cap[3];
        if (g->has_color) cp3(cap, g->color); else set3(cap, 0.85f, 0.12f, 0.1f);
        int cm = add_mat(s, cap, 0.5f, 0, g->mat == M_GLOW ? 1.5f : 0, B1U_PAT_SOLID);
        add_obj(s, B1U_SH_CYLINDER, x, y0 + 0.5f * sc, z, 0.2f * sc, 0.5f * sc, 0, stem);
        add_obj(s, B1U_SH_HALFSPHERE, x, y0 + 0.95f * sc, z, 0.75f * sc, 0, 0, cm);
        rad = 0.8f * sc;
        break;
    }
    case C_PLANET: {
        int m = group_material(s, r, g, pal);
        s->mats[m].pattern = B1U_PAT_STRIPES;
        s->mats[m].pattern_scale = 0.6f;
        for (int i = 0; i < 3; i++) s->mats[m].albedo2[i] = s->mats[m].albedo[i] * 0.6f + 0.15f;
        float cy = y0 + 3.0f * sc;
        add_obj(s, B1U_SH_SPHERE, x, cy, z, 2.0f * sc, 0, 0, m);
        int rm = simple_mat(s, 0.85f, 0.78f, 0.62f, 0.6f);
        b1u_object *ring = add_obj(s, B1U_SH_TORUS, x, cy, z, 3.2f * sc, 0.08f * sc, 0, rm);
        if (ring) { ring->rot[0] = 0.35f; ring->rot[2] = 0.2f; ring->size[1] = 0.06f * sc; }
        rad = 3.4f * sc;
        if (!(g->anim)) obj_anim(&s->objs[start], B1U_ANIM_SPIN, 0, 0.3f);
        return rad;
    }
    case C_MOON: {
        int m = simple_mat(s, 0.82f, 0.82f, 0.8f, 0.95f);
        s->mats[m].pattern = B1U_PAT_NOISE;
        s->mats[m].pattern_scale = 1.4f;
        set3(s->mats[m].albedo2, 0.45f, 0.45f, 0.47f);
        add_obj(s, B1U_SH_SPHERE, x, y0 + 2.5f * sc, z, 1.6f * sc, 0, 0, m);
        rad = 1.8f * sc;
        break;
    }
    case C_ROBOT: {
        int m = group_material(s, r, g, (float[]){0.75f, 0.77f, 0.8f});
        if (g->mat < 0) { s->mats[m].metal = 0.8f; s->mats[m].rough = 0.3f; }
        int eye = add_mat(s, (float[]){0.2f, 0.9f, 1.0f}, 0.3f, 0, 3.0f, 0);
        int dk = simple_mat(s, 0.12f, 0.12f, 0.14f, 0.5f);
        b1u_object *b = add_obj(s, B1U_SH_BOX, x, y0 + 1.35f * sc, z, 0.45f * sc, 0.5f * sc, 0.3f * sc, m);
        if (b) b->round = 0.06f * sc;
        b1u_object *h = add_obj(s, B1U_SH_BOX, x, y0 + 2.15f * sc, z, 0.3f * sc, 0.24f * sc, 0.26f * sc, m);
        if (h) h->round = 0.06f * sc;
        add_obj(s, B1U_SH_BOX, x, y0 + 2.18f * sc, z + 0.25f * sc, 0.2f * sc, 0.05f * sc, 0.03f * sc, eye);
        add_obj(s, B1U_SH_CAPSULE, x - 0.6f * sc, y0 + 1.3f * sc, z, 0.11f * sc, 0.35f * sc, 0, dk);
        add_obj(s, B1U_SH_CAPSULE, x + 0.6f * sc, y0 + 1.3f * sc, z, 0.11f * sc, 0.35f * sc, 0, dk);
        add_obj(s, B1U_SH_CAPSULE, x - 0.22f * sc, y0 + 0.45f * sc, z, 0.13f * sc, 0.3f * sc, 0, dk);
        add_obj(s, B1U_SH_CAPSULE, x + 0.22f * sc, y0 + 0.45f * sc, z, 0.13f * sc, 0.3f * sc, 0, dk);
        add_obj(s, B1U_SH_CYLINDER, x, y0 + 2.5f * sc, z, 0.02f * sc, 0.15f * sc, 0, dk);
        add_obj(s, B1U_SH_SPHERE, x, y0 + 2.67f * sc, z, 0.05f * sc, 0, 0, eye);
        rad = 1.4f * sc;
        break;
    }
    case C_ARCH: case C_TORII: {
        int m;
        if (g->kind == C_TORII) m = add_mat(s, g->has_color ? g->color : (float[]){0.85f, 0.15f, 0.08f}, 0.6f, 0, 0, 0);
        else m = group_material(s, r, g, (float[]){0.75f, 0.72f, 0.68f});
        add_obj(s, B1U_SH_CYLINDER, x - 1.1f * sc, y0 + 1.5f * sc, z, 0.14f * sc, 1.5f * sc, 0, m);
        add_obj(s, B1U_SH_CYLINDER, x + 1.1f * sc, y0 + 1.5f * sc, z, 0.14f * sc, 1.5f * sc, 0, m);
        if (g->kind == C_TORII) {
            b1u_object *t = add_obj(s, B1U_SH_BOX, x, y0 + 3.1f * sc, z, 1.6f * sc, 0.1f * sc, 0.14f * sc, m);
            if (t) t->round = 0.03f * sc;
            add_obj(s, B1U_SH_BOX, x, y0 + 2.6f * sc, z, 1.3f * sc, 0.06f * sc, 0.1f * sc, m);
            int dk = simple_mat(s, 0.08f, 0.07f, 0.07f, 0.6f);
            add_obj(s, B1U_SH_BOX, x, y0 + 3.25f * sc, z, 1.7f * sc, 0.05f * sc, 0.17f * sc, dk);
        } else {
            b1u_object *a = add_obj(s, B1U_SH_TORUS, x, y0 + 3.0f * sc, z, 1.1f * sc, 0.16f * sc, 0, m);
            if (a) a->rot[0] = 1.5708f;
        }
        rad = 1.8f * sc;
        break;
    }
    case C_PILLARS: {
        int m = group_material(s, r, g, (float[]){0.88f, 0.86f, 0.8f});
        if (g->mat < 0) { s->mats[m].pattern = B1U_PAT_MARBLE; set3(s->mats[m].albedo2, 0.5f, 0.5f, 0.5f); s->mats[m].pattern_scale = 1.3f; }
        b1u_object *o = add_obj(s, B1U_SH_CYLINDER, x, y0 + 1.6f * sc, z, 0.28f * sc, 1.6f * sc, 0, m);
        if (o) { o->rep_n[0] = 3; o->rep_s[0] = 1.5f * sc; }
        b1u_object *cap = add_obj(s, B1U_SH_BOX, x, y0 + 3.3f * sc, z, 0.4f * sc, 0.1f * sc, 0.4f * sc, m);
        if (cap) { cap->rep_n[0] = 3; cap->rep_s[0] = 1.5f * sc; }
        rad = 5.0f * sc;
        break;
    }
    case C_CRYSTALS: {
        float base_col[3];
        if (g->has_color) cp3(base_col, g->color); else set3(base_col, 0.6f, 0.45f, 0.95f);
        int m = add_mat(s, base_col, 0.05f, 0.45f, g->mat == M_GLOW ? 1.5f : 0.35f, 0);
        int n = 5 + b1u_rng_int(r, 0, 3);
        for (int k = 0; k < n; k++) {
            float a = (float)k / n * 6.283f + b1u_rng_range(r, -0.3f, 0.3f);
            float d = k == 0 ? 0 : b1u_rng_range(r, 0.3f, 0.9f) * sc;
            float h = (k == 0 ? 1.5f : b1u_rng_range(r, 0.6f, 1.1f)) * sc;
            b1u_object *o = add_obj(s, B1U_SH_OCTA, x + cosf(a) * d, y0 + h * 0.6f, z + sinf(a) * d, 0.35f * sc * h / sc, 0, 0, m);
            if (o) { o->rot[0] = cosf(a) * 0.35f * (k > 0); o->rot[2] = sinf(a) * 0.35f * (k > 0); o->size[0] = 0.32f * h; }
        }
        rad = 1.2f * sc;
        break;
    }
    case C_ROCKS: {
        int m = group_material(s, r, g, (float[]){0.5f, 0.48f, 0.45f});
        if (g->mat < 0) { s->mats[m].rough = 0.95f; s->mats[m].pattern = B1U_PAT_NOISE; s->mats[m].pattern_scale = 2.0f; }
        int n = g->count > 1 ? 1 : 6;
        for (int k = 0; k < n; k++) {
            float a = b1u_rng_range(r, 0, 6.283f), d = b1u_rng_range(r, 0, 2.5f) * sc;
            float rr = b1u_rng_range(r, 0.3f, 0.8f) * sc;
            add_obj(s, B1U_SH_ROCK, x + cosf(a) * d, y0 + rr * 0.5f, z + sinf(a) * d, rr, 0, 0, m);
        }
        rad = 3.0f * sc;
        break;
    }
    case C_LANTERN: {
        float lc[3];
        if (g->has_color) cp3(lc, g->color); else set3(lc, 1.0f, 0.55f, 0.2f);
        int lm = add_mat(s, lc, 0.5f, 0, 2.2f, 0);
        int dk = simple_mat(s, 0.1f, 0.08f, 0.07f, 0.6f);
        b1u_object *o = add_obj(s, B1U_SH_CAPSULE, x, y0 + 1.2f * sc + lift, z, 0.28f * sc, 0.15f * sc, 0, lm);
        add_obj(s, B1U_SH_CYLINDER, x, y0 + 1.68f * sc + lift, z, 0.18f * sc, 0.04f * sc, 0, dk);
        (void)o;
        rad = 0.6f * sc;
        break;
    }
    case C_CAR: {
        int m = group_material(s, r, g, pal);
        if (g->mat < 0) { s->mats[m].rough = 0.15f; s->mats[m].metal = 0.3f; }
        int dk = simple_mat(s, 0.06f, 0.06f, 0.07f, 0.6f);
        int gl = add_mat(s, (float[]){0.2f, 0.3f, 0.4f}, 0.05f, 0.6f, 0, 0);
        b1u_object *b = add_obj(s, B1U_SH_BOX, x, y0 + 0.55f * sc, z, 1.0f * sc, 0.28f * sc, 0.48f * sc, m);
        if (b) b->round = 0.1f * sc;
        b1u_object *c = add_obj(s, B1U_SH_BOX, x - 0.1f * sc, y0 + 0.95f * sc, z, 0.55f * sc, 0.2f * sc, 0.42f * sc, gl);
        if (c) c->round = 0.12f * sc;
        for (int k = 0; k < 4; k++) {
            b1u_object *w = add_obj(s, B1U_SH_TORUS, x + (k < 2 ? -0.62f : 0.62f) * sc, y0 + 0.28f * sc,
                                    z + ((k & 1) ? 0.48f : -0.48f) * sc, 0.17f * sc, 0.1f * sc, 0, dk);
            if (w) w->rot[0] = 1.5708f;
        }
        rad = 1.2f * sc;
        break;
    }
    case C_BOAT: {
        int m = group_material(s, r, g, (float[]){0.85f, 0.85f, 0.82f});
        int sail = simple_mat(s, 0.97f, 0.96f, 0.93f, 0.8f);
        int wood = simple_mat(s, 0.45f, 0.3f, 0.18f, 0.8f);
        float wy = s->water ? s->water_level : y0;
        b1u_object *h = add_obj(s, B1U_SH_CAPSULE, x, wy + 0.15f * sc, z, 0.35f * sc, 0.9f * sc, 0, m);
        if (h) h->rot[2] = 1.5708f;
        add_obj(s, B1U_SH_CYLINDER, x, wy + 1.4f * sc, z, 0.035f * sc, 1.2f * sc, 0, wood);
        b1u_object *sl = add_obj(s, B1U_SH_PYRAMID, x + 0.35f * sc, wy + 1.4f * sc, z, 0.8f * sc, 1.0f * sc, 0, sail);
        if (sl) { sl->size[2] = 0.02f; }
        for (int k = start; k < s->nobjs; k++) { obj_anim(&s->objs[k], B1U_ANIM_BOB | B1U_ANIM_SWAY, ph, 0.6f); s->objs[k].anim_amp = 0.06f; s->objs[k].pivot[1] = wy; s->objs[k].pivot[0] = x; s->objs[k].pivot[2] = z; }
        return 1.3f * sc;
    }
    case C_PYRAMIDS: {
        int m = group_material(s, r, g, (float[]){0.86f, 0.72f, 0.5f});
        s->mats[m].rough = 0.95f;
        add_obj(s, B1U_SH_PYRAMID, x, y0 + 2.6f * sc, z, 5.2f * sc, 2.6f * sc, 0, m);
        add_obj(s, B1U_SH_PYRAMID, x + 6.0f * sc, y0 + 1.8f * sc, z - 4.0f * sc, 3.6f * sc, 1.8f * sc, 0, m);
        add_obj(s, B1U_SH_PYRAMID, x - 5.0f * sc, y0 + 1.3f * sc, z - 6.0f * sc, 2.6f * sc, 1.3f * sc, 0, m);
        rad = 8.0f * sc;
        break;
    }
    case C_PAGODA: {
        int wall = group_material(s, r, g, (float[]){0.75f, 0.2f, 0.12f});
        int roof = simple_mat(s, 0.18f, 0.2f, 0.22f, 0.6f);
        for (int k = 0; k < 4; k++) {
            float w = (1.0f - 0.18f * k) * sc, yy = y0 + k * 0.9f * sc;
            add_obj(s, B1U_SH_BOX, x, yy + 0.38f * sc, z, 0.55f * w, 0.38f * sc, 0.55f * w, wall);
            add_obj(s, B1U_SH_PYRAMID, x, yy + 0.88f * sc, z, 1.7f * w, 0.14f * sc, 0, roof);
        }
        add_obj(s, B1U_SH_CYLINDER, x, y0 + 4.0f * sc, z, 0.04f * sc, 0.5f * sc, 0, roof);
        rad = 2.2f * sc;
        break;
    }
    case C_MONOLITH: {
        int m = group_material(s, r, g, (float[]){0.06f, 0.06f, 0.07f});
        if (g->mat < 0) s->mats[m].rough = 0.15f;
        add_obj(s, B1U_SH_BOX, x, y0 + 2.2f * sc, z, 0.5f * sc, 2.2f * sc, 0.12f * sc, m);
        rad = 2.3f * sc;
        break;
    }
    case C_SPIRAL: {
        int m = group_material(s, r, g, pal);
        int m2 = add_mat(s, g->has_color2 ? g->color2 : (float[]){0.95f, 0.95f, 0.95f}, 0.3f, 0, 0, 0);
        int n = 14;
        for (int k = 0; k < n; k++) {
            float a = (float)k * 0.55f;
            add_obj(s, B1U_SH_SPHERE, x + cosf(a) * 0.8f * sc, y0 + 0.3f * sc + k * 0.28f * sc, z + sinf(a) * 0.8f * sc,
                    0.16f * sc, 0, 0, m);
            add_obj(s, B1U_SH_SPHERE, x - cosf(a) * 0.8f * sc, y0 + 0.3f * sc + k * 0.28f * sc, z - sinf(a) * 0.8f * sc,
                    0.16f * sc, 0, 0, m2);
        }
        for (int k = start; k < s->nobjs; k++) {
            s->objs[k].pivot[0] = x; s->objs[k].pivot[2] = z;
            obj_anim(&s->objs[k], g->anim ? g->anim : B1U_ANIM_SPIN, 0, speed * 0.8f);
        }
        return 2.2f * sc;
    }
    case C_FLOWER: {
        float pc[3];
        if (g->has_color) cp3(pc, g->color); else hsv2rgb(b1u_rng_range(r, 0.8f, 1.1f), 0.55f, 0.95f, pc);
        int pm = simple_mat(s, pc[0], pc[1], pc[2], 0.6f);
        int cm = simple_mat(s, 1.0f, 0.8f, 0.2f, 0.6f);
        int st = simple_mat(s, 0.25f, 0.55f, 0.2f, 0.8f);
        add_obj(s, B1U_SH_CYLINDER, x, y0 + 0.6f * sc, z, 0.04f * sc, 0.6f * sc, 0, st);
        for (int k = 0; k < 6; k++) {
            float a = k * 1.0472f;
            b1u_object *p = add_obj(s, B1U_SH_SPHERE, x + cosf(a) * 0.28f * sc, y0 + 1.25f * sc, z + sinf(a) * 0.28f * sc, 0.18f * sc, 0, 0, pm);
            (void)p;
        }
        add_obj(s, B1U_SH_SPHERE, x, y0 + 1.28f * sc, z, 0.14f * sc, 0, 0, cm);
        rad = 0.6f * sc;
        break;
    }
    case C_TABLE: {
        int m = group_material(s, r, g, (float[]){0.6f, 0.4f, 0.24f});
        if (g->mat < 0) { s->mats[m].pattern = B1U_PAT_WOOD; s->mats[m].pattern_scale = 2.5f; for (int i = 0; i < 3; i++) s->mats[m].albedo2[i] = s->mats[m].albedo[i] * 0.6f; }
        add_obj(s, B1U_SH_BOX, x, y0 + 0.92f * sc, z, 1.1f * sc, 0.05f * sc, 0.7f * sc, m);
        for (int k = 0; k < 4; k++)
            add_obj(s, B1U_SH_BOX, x + ((k & 1) ? 0.95f : -0.95f) * sc, y0 + 0.45f * sc, z + ((k & 2) ? 0.55f : -0.55f) * sc,
                    0.05f * sc, 0.45f * sc, 0.05f * sc, m);
        rad = 1.3f * sc;
        break;
    }
    case C_BRIDGE: {
        int m = group_material(s, r, g, (float[]){0.7f, 0.68f, 0.64f});
        b1u_object *a = add_obj(s, B1U_SH_TORUS, x, y0, z, 3.0f * sc, 0.25f * sc, 0, m);
        if (a) { a->rot[0] = 1.5708f; a->size[1] = 0.25f * sc; }
        add_obj(s, B1U_SH_BOX, x, y0 + 3.15f * sc, z, 3.4f * sc, 0.12f * sc, 0.7f * sc, m);
        rad = 3.5f * sc;
        break;
    }
    case C_WINDMILL: {
        int m = group_material(s, r, g, (float[]){0.9f, 0.88f, 0.82f});
        int bl = simple_mat(s, 0.5f, 0.35f, 0.22f, 0.8f);
        add_obj(s, B1U_SH_CONE, x, y0 + 1.8f * sc, z, 0.9f * sc, 1.8f * sc, 0, m);
        for (int k = 0; k < 4; k++) {
            b1u_object *b = add_obj(s, B1U_SH_BOX, x, y0 + 3.2f * sc, z + 0.75f * sc, 0.1f * sc, 1.25f * sc, 0.03f * sc, bl);
            if (b) {
                b->rot[2] = k * 1.5708f;
                set3(b->pivot, x, y0 + 3.2f * sc, z + 0.75f * sc);
                b->pos[1] = y0 + 3.2f * sc + 1.25f * sc;
            }
        }
        rad = 2.4f * sc;
        break;
    }
    case C_STAIRS: {
        int m = group_material(s, r, g, (float[]){0.85f, 0.84f, 0.82f});
        for (int k = 0; k < 8; k++)
            add_obj(s, B1U_SH_BOX, x, y0 + (k + 0.5f) * 0.25f * sc, z - k * 0.4f * sc, 1.0f * sc, (k + 0.5f) * 0.125f * sc + 0.0001f,
                    0.2f * sc, m);
        rad = 2.0f * sc;
        break;
    }
    case C_ROAD: {
        int asphalt = add_mat(s, (float[]){0.16f, 0.16f, 0.17f}, 0.85f, 0, 0, B1U_PAT_STRIPES);
        set3(s->mats[asphalt].albedo2, 0.16f, 0.16f, 0.17f);
        b1u_object *rd = add_obj(s, B1U_SH_BOX, x, y0 + 0.02f, z, 3.0f, 0.04f, 60.0f, asphalt);
        int paint = add_mat(s, (float[]){0.95f, 0.85f, 0.3f}, 0.6f, 0, 0, 0);
        b1u_object *ln = add_obj(s, B1U_SH_BOX, x, y0 + 0.045f, z, 0.08f, 0.02f, 0.9f, paint);
        if (ln) { ln->rep_n[1] = 30; ln->rep_s[1] = 3.0f; }
        (void)rd;
        return 3.0f;
    }
    case C_CASTLE: {
        int m = group_material(s, r, g, (float[]){0.72f, 0.7f, 0.66f});
        if (g->mat < 0) { s->mats[m].pattern = B1U_PAT_NOISE; s->mats[m].pattern_scale = 3.0f; for (int i = 0; i < 3; i++) s->mats[m].albedo2[i] = s->mats[m].albedo[i] * 0.75f; }
        int roof = simple_mat(s, 0.25f, 0.28f, 0.55f, 0.6f);
        add_obj(s, B1U_SH_BOX, x, y0 + 1.0f * sc, z, 2.2f * sc, 1.0f * sc, 0.25f * sc, m);
        for (int k = 0; k < 2; k++) {
            float tx = x + (k ? 2.3f : -2.3f) * sc;
            add_obj(s, B1U_SH_CYLINDER, tx, y0 + 1.6f * sc, z, 0.55f * sc, 1.6f * sc, 0, m);
            add_obj(s, B1U_SH_CONE, tx, y0 + 3.75f * sc, z, 0.7f * sc, 0.6f * sc, 0, roof);
        }
        add_obj(s, B1U_SH_BOX, x, y0 + 2.2f * sc, z - 1.4f * sc, 0.9f * sc, 2.2f * sc, 0.9f * sc, m);
        add_obj(s, B1U_SH_PYRAMID, x, y0 + 4.9f * sc, z - 1.4f * sc, 2.2f * sc, 0.5f * sc, 0, roof);
        rad = 3.4f * sc;
        break;
    }
    case C_LIGHTHOUSE: {
        int w = simple_mat(s, 0.95f, 0.95f, 0.93f, 0.6f);
        int rd = add_mat(s, g->has_color ? g->color : (float[]){0.85f, 0.12f, 0.1f}, 0.5f, 0, 0, B1U_PAT_STRIPES);
        set3(s->mats[rd].albedo2, 0.95f, 0.95f, 0.93f);
        s->mats[rd].pattern_scale = 0.8f;
        int lamp = add_mat(s, (float[]){1.0f, 0.9f, 0.6f}, 0.3f, 0, 4.0f, 0);
        add_obj(s, B1U_SH_CONE, x, y0 + 2.2f * sc, z, 0.75f * sc, 2.2f * sc, 0, rd);
        add_obj(s, B1U_SH_CYLINDER, x, y0 + 4.5f * sc, z, 0.32f * sc, 0.22f * sc, 0, lamp);
        add_obj(s, B1U_SH_CONE, x, y0 + 5.0f * sc, z, 0.45f * sc, 0.28f * sc, 0, w);
        rad = 2.5f * sc;
        break;
    }
    case C_SCULPTURE:
    default: {
        /* unknown concept: a seeded sculptural form (hash of the word picks primitives) */
        b1u_rng wr;
        b1u_rng_seed(&wr, b1u_hash_str(g->word) ^ s->seed);
        int m = group_material(s, &wr, g, pal);
        int n = 3 + b1u_rng_int(&wr, 0, 3);
        float cy = y0 + 1.1f * sc + lift;
        for (int k = 0; k < n; k++) {
            int shp = (int)(b1u_rng_next(&wr) % 7);
            static const int pick[7] = {B1U_SH_SPHERE, B1U_SH_BOX, B1U_SH_TORUS, B1U_SH_CAPSULE, B1U_SH_OCTA, B1U_SH_CYLINDER, B1U_SH_SPHERE};
            float ox = b1u_rng_range(&wr, -0.5f, 0.5f) * sc, oy = b1u_rng_range(&wr, -0.4f, 0.8f) * sc, oz = b1u_rng_range(&wr, -0.5f, 0.5f) * sc;
            float sz = b1u_rng_range(&wr, 0.3f, 0.65f) * sc;
            b1u_object *o = add_obj(s, pick[shp], x + ox, cy + oy, z + oz, sz, sz * (pick[shp] == B1U_SH_TORUS ? 0.3f : 1.0f), sz, m);
            if (o) {
                o->smooth = k > 0;
                o->round = 0.25f * sc;
                o->rot[0] = b1u_rng_range(&wr, -1, 1);
                o->rot[1] = b1u_rng_range(&wr, -1, 1);
                set3(o->pivot, x, cy, z);
            }
        }
        add_obj(s, B1U_SH_CYLINDER, x, y0 + 0.15f * sc, z, 0.7f * sc, 0.15f * sc, 0, simple_mat(s, 0.9f, 0.89f, 0.86f, 0.5f));
        rad = 1.3f * sc;
        if (g->anim) for (int k = start; k < s->nobjs - 1; k++) obj_anim(&s->objs[k], g->anim, ph, speed);
        return rad;
    }
    }
    if (g->anim)
        for (int k = start; k < s->nobjs; k++) {
            obj_anim(&s->objs[k], g->anim, ph, speed);
            if (g->anim & (B1U_ANIM_SPIN | B1U_ANIM_SWAY)) { s->objs[k].pivot[0] = x; s->objs[k].pivot[2] = z; s->objs[k].pivot[1] = y0; }
        }
    return rad;
}

/* ------------------------------------------------------------------ mood + layout */

static void apply_mood(b1u_scene *s, parse_t *P, int mood) {
    switch (mood) {
    case MOOD_CALM: s->cam_speed *= 0.6f; s->music_mode = 0; s->music_energy = 0; s->tempo = 84; break;
    case MOOD_DRAMATIC: s->contrast *= 1.15f; s->music_mode = 1; s->music_energy = 2; s->tempo = 128;
        if (!P->elev_set) { P->elev = 6; P->elev_set = 1; } break;
    case MOOD_DARK: s->exposure *= 0.72f; s->music_mode = 4; s->music_energy = 2; s->saturation *= 0.85f;
        if (!P->sky_set) sky_preset(s, B1U_SKY_STORM); break;
    case MOOD_CHEERFUL: s->saturation *= 1.18f; s->exposure *= 1.06f; s->music_mode = 0; s->music_energy = 2; s->tempo = 124; break;
    case MOOD_MYSTERIOUS: s->fog_density = fmaxf(s->fog_density, 0.03f); s->music_mode = 2; s->tempo = 92; break;
    case MOOD_DREAMY: s->bloom += 0.6f; s->saturation *= 0.9f; s->cam_speed *= 0.6f; s->music_mode = 3; s->tempo = 78;
        s->fog_density = fmaxf(s->fog_density, 0.012f); break;
    case MOOD_EERIE: s->fog_density = fmaxf(s->fog_density, 0.05f); set3(s->fog_color, 0.35f, 0.45f, 0.38f);
        s->saturation *= 0.7f; s->music_mode = 4; s->tempo = 70; break;
    case MOOD_EPIC: s->music_mode = 1; s->music_energy = 3; s->tempo = 132; if (!P->cam_set) s->cam_motion = B1U_CAM_CRANE;
        if (!P->elev_set) { P->elev = 5; P->elev_set = 1; } break;
    case MOOD_COZY: s->music_mode = 0; s->tempo = 90; for (int i = 0; i < 3; i++) s->ambient[i] *= 1.1f;
        s->sun_color[1] *= 0.92f; s->sun_color[2] *= 0.8f; break;
    case MOOD_LONELY: s->music_mode = 1; s->music_energy = 0; s->tempo = 72; s->saturation *= 0.8f;
        if (P->frame_mul <= 0) P->frame_mul = 1.6f; break;
    case MOOD_ENERGETIC: s->music_energy = 3; s->tempo = 140; s->cam_speed *= 1.6f; break;
    case MOOD_ROMANTIC: s->music_mode = 0; s->tempo = 88; s->bloom += 0.3f; break;
    default: break;
    }
}


static void layout(b1u_scene *s, parse_t *P) {
    b1u_rng r;
    b1u_rng_seed(&r, s->seed ^ 0x1A70UL);
    uint8_t perm[512];
    b1u_perm_build(perm, s->seed);
    float speed = P->speed > 0 ? P->speed : 1.0f;
    /* expand groups to instances */
    typedef struct { int g; float scale; float rad; } inst_t;
    inst_t inst[96];
    int ni = 0;
    /* environment composites (forest, city) become the surroundings, not row members */
    int nsubject = 0;
    for (int gi = 0; gi < P->ng; gi++)
        if (P->g[gi].kind != C_FOREST && P->g[gi].kind != C_CITY && P->g[gi].kind != C_ROAD) nsubject++;
    for (int gi = 0; gi < P->ng && nsubject > 0; gi++) {
        group_t *g = &P->g[gi];
        if (g->kind != C_FOREST && g->kind != C_CITY && g->kind != C_ROAD) continue;
        anchor_t A;
        A.x = 0;
        A.z = g->kind == C_FOREST ? -15.0f : (g->kind == C_ROAD ? 0.0f : -22.0f);
        A.ground = b1u_terrain_height(s, perm, A.x, A.z);
        A.scale = g->scale;
        build_group(s, &r, g, A, 99, speed);
        g->count = 0; /* consumed */
    }
    for (int gi = 0; gi < P->ng; gi++) {
        group_t *g = &P->g[gi];
        if (g->count == 0) continue;
        int big = g->kind == C_CITY || g->kind == C_FOREST || g->kind == C_PYRAMIDS || g->kind == C_PILLARS;
        int n = big ? 1 : g->count;
        if (n > 24) n = 24;
        for (int k = 0; k < n && ni < 96; k++) {
            float sc = g->scale * (n > 6 ? 0.6f : 1.0f) * b1u_rng_range(&r, 0.92f, 1.08f);
            inst[ni].g = gi;
            inst[ni].scale = sc;
            inst[ni].rad = sc * (big ? 6.0f : 1.4f);
            ni++;
        }
    }
    /* arrangement */
    int arr = P->arrange;
    if (arr == ARR_AUTO) arr = ni <= 4 ? ARR_ROW : (ni <= 12 ? ARR_CIRCLE : ARR_SCATTER);
    float total = 0;
    for (int i = 0; i < ni; i++) total += inst[i].rad * 2.0f + 0.4f;
    float cx = 0, maxr = 0.5f, maxy = 1.0f;
    float bbmin[3] = {1e9f, 1e9f, 1e9f}, bbmax[3] = {-1e9f, -1e9f, -1e9f};
    for (int i = 0; i < ni; i++) {
        float x = 0, z = 0;
        switch (arr) {
        case ARR_ROW: x = -total * 0.5f + cx + inst[i].rad + 0.2f; cx += inst[i].rad * 2.0f + 0.4f; z = b1u_rng_range(&r, -0.3f, 0.3f); break;
        case ARR_CIRCLE: {
            float rr = fmaxf(total / 6.283f, inst[i].rad * 1.6f);
            float a = (float)i / ni * 6.283f + 0.3f;
            x = cosf(a) * rr;
            z = sinf(a) * rr;
            break;
        }
        case ARR_GRID: {
            int side = (int)ceilf(sqrtf((float)ni));
            float sp = inst[i].rad * 2.4f;
            x = ((i % side) - (side - 1) * 0.5f) * sp;
            z = ((i / side) - (side - 1) * 0.5f) * sp;
            break;
        }
        case ARR_STACK: x = 0; z = 0; break;
        default: {
            float rr = sqrtf((float)ni) * 1.6f;
            for (int tries = 0; tries < 24; tries++) {
                x = b1u_rng_range(&r, -rr, rr);
                z = b1u_rng_range(&r, -rr, rr);
                int ok = 1;
                for (int k = 0; k < s->nobjs && ok; k++) {
                    float dx = s->objs[k].pos[0] - x, dz = s->objs[k].pos[2] - z;
                    if (dx * dx + dz * dz < (inst[i].rad * 1.2f) * (inst[i].rad * 1.2f)) ok = 0;
                }
                if (ok) break;
            }
            break;
        }
        }
        if (ni == 1) { x = 0; z = 0; }
        anchor_t A;
        A.x = x;
        A.z = z;
        A.ground = b1u_terrain_height(s, perm, x, z);
        if (s->water && A.ground < s->water_level && P->g[inst[i].g].kind != C_BOAT) A.ground = s->water_level - 0.2f;
        if (arr == ARR_STACK && i > 0) A.ground = maxy;
        A.scale = inst[i].scale;
        int o0 = s->nobjs;
        float rad = build_group(s, &r, &P->g[inst[i].g], A, i, speed);
        if (nsubject > 0 && (P->g[inst[i].g].kind == C_FOREST || P->g[inst[i].g].kind == C_CITY)) continue;
        for (int k = o0; k < s->nobjs; k++) {
            const b1u_object *o = &s->objs[k];
            float ext = fmaxf(o->size[0], fmaxf(o->size[1], o->size[2]));
            if (o->rep_n[0] > 0 || o->rep_n[1] > 0) ext = fmaxf(ext, fmaxf(o->rep_n[0] * o->rep_s[0], o->rep_n[1] * o->rep_s[1]));
            for (int a = 0; a < 3; a++) {
                bbmin[a] = fminf(bbmin[a], o->pos[a] - ext);
                bbmax[a] = fmaxf(bbmax[a], o->pos[a] + ext);
            }
            if (arr == ARR_STACK) maxy = fmaxf(maxy, o->pos[1] + o->size[1]);
        }
        maxr = fmaxf(maxr, sqrtf(x * x + z * z) + rad);
    }
    /* figures */
    if (s->nfigures > 0) {
        for (int a = 0; a < 3; a++) {
            bbmin[a] = fminf(bbmin[a], s->arena_center[a] - 2.0f);
            bbmax[a] = fmaxf(bbmax[a], s->arena_center[a] + 2.0f);
        }
        bbmin[1] = s->arena_center[1];
        bbmax[1] = s->arena_center[1] + 2.0f;
    }
    /* camera framing */
    float fov = s->fov;
    float elev = (P->elev_set ? P->elev : s->cam_height) * B1U_PI / 180.0f;
    float tgt[3], radius;
    if (bbmin[0] > bbmax[0]) {
        /* landscape: no objects */
        float h0 = b1u_terrain_height(s, perm, 0, 0);
        if (s->water) h0 = fmaxf(h0, s->water_level);
        set3(tgt, 0, h0 + (s->terrain == B1U_TER_MOUNTAINS ? s->terrain_height * 0.4f : 1.0f), 0);
        radius = s->terrain == B1U_TER_NONE ? 4.0f : 9.0f;
        if (!P->elev_set) elev = 8.0f * B1U_PI / 180.0f;
    } else {
        for (int a = 0; a < 3; a++) tgt[a] = (bbmin[a] + bbmax[a]) * 0.5f;
        float dx = bbmax[0] - bbmin[0], dy = bbmax[1] - bbmin[1], dz = bbmax[2] - bbmin[2];
        radius = 0.5f * sqrtf(dx * dx + dy * dy + dz * dz);
        radius = fmaxf(radius, 1.0f);
        tgt[1] = bbmin[1] + (bbmax[1] - bbmin[1]) * 0.42f;
    }
    float fm = P->frame_mul > 0 ? P->frame_mul : 1.0f;
    float d = radius / sinf(fov * 0.5f * B1U_PI / 180.0f) * 0.92f * fm;
    if (s->nfigures > 0) d = fmaxf(d, 4.5f);
    float yaw = b1u_rng_range(&r, -0.35f, 0.35f);
    set3(s->cam_target, tgt[0], tgt[1], tgt[2]);
    s->cam_pos[0] = tgt[0] + sinf(yaw) * cosf(elev) * d;
    s->cam_pos[1] = tgt[1] + sinf(elev) * d;
    s->cam_pos[2] = tgt[2] + cosf(yaw) * cosf(elev) * d;
    /* keep the camera above ground / water */
    float g = b1u_terrain_height(s, perm, s->cam_pos[0], s->cam_pos[2]);
    if (s->water) g = fmaxf(g, s->water_level);
    if (s->cam_pos[1] < g + 0.6f) s->cam_pos[1] = g + 0.6f;
    if (s->sky == B1U_SKY_SPACE) s->cam_pos[1] = tgt[1] + d * 0.15f;
}

/* ------------------------------------------------------------------ entry points */

/* ------------------------------------------------------------------ character generator
 * Fills a figure's genome from the traits the prompt named; everything left open is sampled
 * from the seed (proportions, hair, palette, garment cuts), so every seed is a new person. */
static void add_garm(b1u_figure_look *L, int type, const float *col, int pattern, float len, float flare, float sleeve) {
    if (L->ngarm >= B1U_MAX_GARM) return;
    b1u_garment *g = &L->garm[L->ngarm++];
    memset(g, 0, sizeof *g);
    g->type = (float)type;
    g->pattern = (float)pattern;
    cp3(g->color, col);
    for (int k = 0; k < 3; k++) g->color2[k] = col[k] * 0.55f;
    g->length = len;
    g->flare = flare;
    g->sleeve = sleeve;
}

static b1u_garment *find_garm(b1u_figure_look *L, int type) {
    for (int i = 0; i < L->ngarm; i++)
        if ((int)L->garm[i].type == type) return &L->garm[i];
    return NULL;
}

/* a robot: armour (the "jacket" and "pants" carry its main and secondary plate colours, the
 * jacket's second colour its trim), a dark frame where a person has skin, no hair, and eyes that
 * glow. Tall and broad unless the prompt says "girl" ("a robot girl": a slimmer android). */
static void gen_robot(b1u_figure_look *L, const char_hints *h, b1u_rng *r, int idx, int fight) {
    static const float schemes[5][3][3] = {
        {{0.90f, 0.90f, 0.92f}, {0.82f, 0.13f, 0.12f}, {0.16f, 0.25f, 0.58f}}, /* white, red trim, blue */
        {{0.44f, 0.47f, 0.52f}, {0.96f, 0.52f, 0.10f}, {0.22f, 0.23f, 0.27f}}, /* gunmetal, orange */
        {{0.42f, 0.48f, 0.33f}, {0.80f, 0.70f, 0.42f}, {0.25f, 0.28f, 0.21f}}, /* olive, tan */
        {{0.68f, 0.12f, 0.14f}, {0.16f, 0.15f, 0.18f}, {0.30f, 0.30f, 0.34f}}, /* crimson, black */
        {{0.30f, 0.28f, 0.46f}, {0.92f, 0.80f, 0.25f}, {0.17f, 0.17f, 0.25f}}, /* indigo, gold */
    };
    static const float glow[4][3] = {{0.35f, 0.95f, 1.0f}, {1.0f, 0.22f, 0.16f}, {0.45f, 1.0f, 0.45f}, {1.0f, 0.74f, 0.22f}};
    int fem = h->fem == 1;
    L->fem = fem ? 1 : 2;
    L->outfit = B1U_OUTFIT_ROBOT;
    L->body = h->body >= 0 ? h->body : B1U_BODY_ADULT;
    int chibi = L->body == B1U_BODY_CHIBI || L->body == B1U_BODY_PLUSH;
    L->head = chibi ? 1.5f : fem ? 1.0f : 0.92f;
    L->limb = chibi ? 1.2f : fem ? 1.0f : 1.22f;
    L->girth = chibi ? 1.1f : fem ? 0.95f : L->body == B1U_BODY_HEAVY ? 1.38f : 1.2f;
    L->height = chibi ? 1.1f : fem ? b1u_rng_range(r, 1.65f, 1.8f) : b1u_rng_range(r, 1.95f, 2.15f);
    L->hair_style = B1U_HAIR_BALD;
    L->ears = B1U_EARS_NONE;
    L->horns = h->horns > 0 ? 2 : 0;
    L->horn_len = 0.15f;
    L->eye_size = 1.0f;
    L->brow = h->brow_set ? h->brow : fight ? 0.8f : 0.2f;
    int sc = (int)(b1u_rng_next(r) % 5);
    if (fight && idx == 1 && sc == 0) sc = 3; /* the opponent in a fight leans to the darker schemes */
    /* eyes: an opponent glows red or amber, others any colour */
    int gi = (int)(b1u_rng_next(r) % 4);
    if (fight && idx == 1) gi = gi & 1 ? 1 : 3;
    else if (fem) gi = gi & 1 ? 0 : 2; /* an android girl's eyes glow cyan or green */
    cp3(L->eye_color, glow[gi]);
    set3(L->skin, 0.20f, 0.21f, 0.25f); /* the frame between the plates */
    cp3(L->hair, schemes[sc][1]);
    add_garm(L, B1U_GARM_PANTS, schemes[sc][2], 0, 0.9f, 0, 0);
    add_garm(L, B1U_GARM_JACKET, schemes[sc][0], 0, 0.1f, 0, 1.0f);
    cp3(L->garm[L->ngarm - 1].color2, schemes[sc][1]);
    /* a colour the prompt named for a garment colours the plates */
    for (int i = 0; i < h->ngarm; i++)
        if (h->garm[i].has_color) cp3(L->garm[1].color, h->garm[i].color);
    cp3(L->cloth, L->garm[1].color);
    cp3(L->cloth2, L->garm[0].color);
}

static void gen_character(b1u_figure_look *L, const char_hints *h, b1u_rng *r, int idx, int fight) {
    static const float hair_pal[9][3] = {{0.07f, 0.06f, 0.08f}, {0.22f, 0.13f, 0.08f}, {0.45f, 0.22f, 0.10f},
                                         {0.92f, 0.78f, 0.42f}, {0.88f, 0.88f, 0.92f}, {0.70f, 0.10f, 0.12f},
                                         {0.12f, 0.18f, 0.45f}, {0.95f, 0.62f, 0.75f}, {0.20f, 0.45f, 0.30f}};
    static const float skin_pal[5][3] = {{0.99f, 0.86f, 0.76f}, {0.96f, 0.78f, 0.64f}, {0.86f, 0.64f, 0.48f},
                                         {0.66f, 0.46f, 0.32f}, {0.46f, 0.30f, 0.21f}};
    float keep_h = L->height;
    memset(L, 0, sizeof *L);
    L->weapon = h->weapon;
    if (h->robot) {
        gen_robot(L, h, r, idx, fight);
        return;
    }
    int fem = h->fem >= 0 ? h->fem : (int)(b1u_rng_next(r) & 1);
    L->fem = fem ? 1 : 2;
    int body = h->body >= 0 ? h->body : (fight ? (b1u_rng_unit(r) < 0.25 ? B1U_BODY_HEAVY : B1U_BODY_ADULT)
                                                : (b1u_rng_unit(r) < 0.12 ? B1U_BODY_CHIBI : B1U_BODY_ADULT));
    L->body = body;
    /* anime proportions: a slightly large head */
    L->head = body == B1U_BODY_CHIBI ? 1.55f : body == B1U_BODY_PLUSH ? 1.7f : body == B1U_BODY_HEAVY ? 1.05f : b1u_rng_range(r, 1.15f, 1.28f);
    L->limb = body == B1U_BODY_PLUSH ? 1.7f : body == B1U_BODY_CHIBI ? 1.15f : body == B1U_BODY_HEAVY ? 1.3f : (fem ? 0.9f : 1.0f);
    L->girth = body == B1U_BODY_PLUSH ? 1.5f : body == B1U_BODY_HEAVY ? 1.3f : body == B1U_BODY_CHIBI ? 1.1f : (fem ? 0.9f : 1.0f);
    L->height = body == B1U_BODY_CHIBI ? 1.15f : body == B1U_BODY_PLUSH ? 0.95f : (keep_h > 0 ? keep_h : b1u_rng_range(r, 1.6f, 1.85f));
    /* hair */
    static const int fem_h[4] = {B1U_HAIR_LONG, B1U_HAIR_PONY, B1U_HAIR_BOB, B1U_HAIR_BUN};
    static const int masc_h[3] = {B1U_HAIR_SPIKY, B1U_HAIR_SHORT, B1U_HAIR_SPIKY};
    L->hair_style = h->hair >= 0 ? h->hair : fem ? fem_h[b1u_rng_next(r) % 4] : masc_h[b1u_rng_next(r) % 3];
    if (body == B1U_BODY_PLUSH && h->hair < 0) L->hair_style = B1U_HAIR_BALD;
    L->hair_len = L->hair_style == B1U_HAIR_LONG ? b1u_rng_range(r, 0.4f, 0.7f) : 0.32f;
    cp3(L->hair, hair_pal[b1u_rng_next(r) % 9]);
    cp3(L->skin, skin_pal[b1u_rng_next(r) % 5]);
    /* species */
    L->ears = h->ears >= 0 ? h->ears : (body == B1U_BODY_PLUSH ? B1U_EARS_BEAR : B1U_EARS_NONE);
    L->horns = h->horns > 0 ? 2 : 0;
    L->horn_len = b1u_rng_range(r, 0.1f, 0.2f);
    L->tail = h->tail > 0 ? b1u_rng_range(r, 0.55f, 0.9f) : 0.0f;
    if (body == B1U_BODY_PLUSH) {
        /* a toy: one soft fabric colour, darker inner ears */
        float hh = b1u_rng_range(r, 0, 1);
        hsv2rgb(hh, 0.35f, 0.85f, L->skin);
        if (b1u_rng_unit(r) < 0.5) set3(L->skin, 0.62f, 0.44f, 0.30f);
        cp3(L->hair, L->skin);
    }
    /* face */
    L->eye_size = body == B1U_BODY_CHIBI || body == B1U_BODY_PLUSH ? 1.6f : (h->brow_set && h->brow < 0 ? 1.45f : b1u_rng_range(r, 1.2f, 1.4f));
    L->brow = h->brow_set ? h->brow : (fight ? 0.7f : b1u_rng_range(r, -0.3f, 0.4f));
    hsv2rgb(b1u_rng_range(r, 0, 1), 0.7f, 0.75f, L->eye_color);
    /* outfit palette: a base hue, its complement, a dark accent */
    float bh = b1u_rng_range(r, 0, 1) + idx * 0.5f;
    float top[3], bot[3], acc[3], cape[3], white[3] = {0.94f, 0.93f, 0.90f}, dark[3] = {0.10f, 0.10f, 0.13f};
    hsv2rgb(bh, b1u_rng_range(r, 0.45f, 0.8f), b1u_rng_range(r, 0.5f, 0.85f), top);
    hsv2rgb(bh + 0.5f, b1u_rng_range(r, 0.25f, 0.6f), b1u_rng_range(r, 0.2f, 0.45f), bot);
    hsv2rgb(bh + 0.1f, 0.6f, 0.3f, acc);
    hsv2rgb(bh + 0.05f, 0.6f, 0.4f, cape);
    /* archetypes imply whole outfits */
    switch (h->archetype) {
    case 1: /* samurai: kimono top, hakama, sash */
        add_garm(L, B1U_GARM_SKIRT, bot, B1U_CPAT_STRIPES, 0.85f, 0.14f, 0);
        add_garm(L, B1U_GARM_ROBE, top, B1U_CPAT_SOLID, 0.3f, 0.02f, 0.95f);
        add_garm(L, B1U_GARM_BELT, dark, 0, 0, 0, 0);
        if (h->hair < 0) L->hair_style = B1U_HAIR_BUN;
        break;
    case 2: add_garm(L, B1U_GARM_PANTS, dark, 0, 0.85f, 0.01f, 0); add_garm(L, B1U_GARM_JACKET, dark, 0, 0.22f, 0.0f, 1.0f);
            add_garm(L, B1U_GARM_BELT, acc, 0, 0, 0, 0); add_garm(L, B1U_GARM_HOOD, dark, 0, 0, 0, 0); break;
    case 3: add_garm(L, B1U_GARM_ROBE, top, 0, 1.0f, 0.08f, 0.95f); add_garm(L, B1U_GARM_BELT, acc, 0, 0, 0, 0);
            if (h->hair < 0) L->hair_style = B1U_HAIR_BALD;
            break;
    case 4: add_garm(L, B1U_GARM_ROBE, top, B1U_CPAT_DOTS, 1.05f, 0.12f, 1.0f); add_garm(L, B1U_GARM_CAPE, cape, 0, 0.95f, 0, 0);
            add_garm(L, B1U_GARM_HOOD, cape, 0, 0, 0, 0); break;
    case 5: add_garm(L, B1U_GARM_PANTS, bot, 0, 0.82f, 0.01f, 0); add_garm(L, B1U_GARM_JACKET, top, 0, 0.32f, 0.02f, 0.75f);
            add_garm(L, B1U_GARM_BELT, dark, 0, 0, 0, 0); add_garm(L, B1U_GARM_CAPE, cape, 0, 0.8f, 0, 0); break;
    case 6: add_garm(L, B1U_GARM_PANTS, white, 0, 0.85f, 0.02f, 0); add_garm(L, B1U_GARM_JACKET, white, 0, 0.24f, 0.02f, 0.85f);
            add_garm(L, B1U_GARM_BELT, idx ? dark : acc, 0, 0, 0, 0); break;
    case 7: /* school uniform: a sailor suit (white blouse, navy collar, pleated skirt) or a gakuran */
        if (fem) {
            static const float navy[3] = {0.13f, 0.16f, 0.32f}, blouse[3] = {0.95f, 0.95f, 0.93f};
            add_garm(L, B1U_GARM_SKIRT, navy, 0, b1u_rng_range(r, 0.33f, 0.4f), b1u_rng_range(r, 0.07f, 0.1f), 0);
            add_garm(L, B1U_GARM_JACKET, blouse, 0, 0.04f, 0.0f, 1.0f);
            cp3(L->garm[L->ngarm - 1].color2, navy);
            L->outfit = B1U_OUTFIT_SAILOR;
            if (h->hair < 0 && L->hair_style == B1U_HAIR_BUN) L->hair_style = B1U_HAIR_LONG;
        } else {
            static const float black[3] = {0.12f, 0.12f, 0.18f};
            add_garm(L, B1U_GARM_PANTS, black, 0, 0.92f, 0.01f, 0);
            add_garm(L, B1U_GARM_JACKET, black, 0, 0.2f, 0.0f, 1.0f);
            L->outfit = B1U_OUTFIT_GAKURAN;
        }
        break;
    default: break;
    }
    /* garments the prompt named (colours and patterns bound to them) */
    for (int i = 0; i < h->ngarm; i++) {
        int ty = h->garm[i].type;
        b1u_garment *g = find_garm(L, ty);
        const float *col = h->garm[i].has_color ? h->garm[i].color
                         : (ty == B1U_GARM_PANTS || ty == B1U_GARM_SKIRT) ? bot : ty == B1U_GARM_BELT ? dark : ty == B1U_GARM_CAPE || ty == B1U_GARM_HOOD ? cape : top;
        if (!g) {
            float len = ty == B1U_GARM_ROBE ? b1u_rng_range(r, 0.75f, 1.05f) : ty == B1U_GARM_PANTS ? 0.85f
                      : ty == B1U_GARM_SKIRT ? b1u_rng_range(r, 0.35f, 0.8f) : ty == B1U_GARM_CAPE ? 0.85f : 0.24f;
            float flare = ty == B1U_GARM_ROBE ? 0.07f : ty == B1U_GARM_SKIRT ? b1u_rng_range(r, 0.05f, 0.12f) : ty == B1U_GARM_PANTS ? b1u_rng_range(r, 0.0f, 0.04f) : 0.02f;
            float sleeve = ty == B1U_GARM_ROBE ? 0.95f : b1u_rng_range(r, 0.55f, 1.0f);
            add_garm(L, ty, col, h->garm[i].pattern, len, flare, sleeve);
        } else {
            if (h->garm[i].has_color) cp3(g->color, col);
            if (h->garm[i].pattern) g->pattern = (float)h->garm[i].pattern;
        }
    }
    /* complete the outfit: a top and something on the legs */
    int has_top = find_garm(L, B1U_GARM_JACKET) || find_garm(L, B1U_GARM_ROBE);
    b1u_garment *rb = find_garm(L, B1U_GARM_ROBE);
    int has_bottom = find_garm(L, B1U_GARM_PANTS) || find_garm(L, B1U_GARM_SKIRT) || (rb && rb->length > 0.7f);
    if (body != B1U_BODY_PLUSH || L->ngarm) {
        if (!has_bottom) {
            if (fem && b1u_rng_unit(r) < 0.5) add_garm(L, B1U_GARM_SKIRT, bot, 0, b1u_rng_range(r, 0.35f, 0.6f), b1u_rng_range(r, 0.05f, 0.1f), 0);
            else add_garm(L, B1U_GARM_PANTS, bot, 0, 0.85f, b1u_rng_range(r, 0.0f, 0.03f), 0);
        }
        if (!has_top) {
            if (b1u_rng_unit(r) < 0.3) add_garm(L, B1U_GARM_ROBE, top, b1u_rng_unit(r) < 0.25 ? B1U_CPAT_WAVES : 0, b1u_rng_range(r, 0.3f, 1.0f), 0.05f, 0.95f);
            else add_garm(L, B1U_GARM_JACKET, top, 0, b1u_rng_range(r, 0.18f, 0.3f), 0.02f, b1u_rng_range(r, 0.45f, 1.0f));
        }
        if (!find_garm(L, B1U_GARM_BELT) && b1u_rng_unit(r) < 0.45 && h->archetype != 7) add_garm(L, B1U_GARM_BELT, acc, 0, 0, 0, 0);
    }
    /* inner to outer: legs, tops, belt, cape, hood */
    static const int order[B1U_GARM_COUNT] = {9, 2, 2, 0, 1, 3, 4, 5};
    for (int i = 1; i < L->ngarm; i++)
        for (int j = i; j > 0 && order[(int)L->garm[j - 1].type] > order[(int)L->garm[j].type]; j--) {
            b1u_garment tmp = L->garm[j];
            L->garm[j] = L->garm[j - 1];
            L->garm[j - 1] = tmp;
        }
    /* pattern secondaries: koi carries orange fish; stripes and waves a lighter band */
    for (int i = 0; i < L->ngarm; i++) {
        b1u_garment *g = &L->garm[i];
        if ((int)g->pattern == B1U_CPAT_KOI) set3(g->color2, 1.0f, 0.46f, 0.12f);
        else if (g->pattern > 0) for (int k = 0; k < 3; k++) g->color2[k] = 0.35f + g->color[k] * 0.65f;
    }
    /* legacy look fields (ink style spot colours etc.) */
    const b1u_garment *tg = find_garm(L, B1U_GARM_JACKET) ? find_garm(L, B1U_GARM_JACKET) : find_garm(L, B1U_GARM_ROBE);
    const b1u_garment *bg = find_garm(L, B1U_GARM_PANTS) ? find_garm(L, B1U_GARM_PANTS) : find_garm(L, B1U_GARM_SKIRT);
    cp3(L->cloth, tg ? tg->color : L->skin);
    cp3(L->cloth2, bg ? bg->color : L->cloth);
}

/* dress a character's outermost top (jacket or robe) in a colour */
static void dress_top(b1u_figure_look *L, const float *c) {
    for (int gi = L->ngarm - 1; gi >= 0; gi--) {
        b1u_garment *g = &L->garm[gi];
        if ((int)g->type != B1U_GARM_JACKET && (int)g->type != B1U_GARM_ROBE) continue;
        cp3(g->color, c);
        if (g->pattern > 0 && (int)g->pattern != B1U_CPAT_KOI)
            for (int k = 0; k < 3; k++) g->color2[k] = 0.35f + c[k] * 0.65f;
        cp3(L->cloth, c);
        return;
    }
}

int b1u_scene_from_prompt(b1u_scene *s, const char *prompt, uint64_t seed) {
    b1u_scene_default(s, seed);
    snprintf(s->prompt, sizeof s->prompt, "%s", prompt);
    s->seed = b1u_mix64(seed ^ b1u_hash_str(prompt));
    parse_t P;
    memset(&P, 0, sizeof P);
    P.paint = -1;
    P.season = P.biome = -1;
    P.ch.body = P.ch.hair = P.ch.ears = P.ch.horns = P.ch.tail = P.ch.fem = -1;
    P.ch2 = P.ch;
    P.last_person_tok = -10;
    parse_prompt(s, &P, prompt);
    b1u_rng r;
    b1u_rng_seed(&r, s->seed);

    if (s->mode == B1U_MODE_MOTION) {
        if (P.families) s->motion.family_mask = P.families;
        for (int i = 0; i < P.nmoods; i++) {
            if (P.moods[i] == MOOD_CALM || P.moods[i] == MOOD_DREAMY) { s->motion.energy = 0.3f; s->motion.density = 0.4f; s->tempo = 90; }
            if (P.moods[i] == MOOD_ENERGETIC || P.moods[i] == MOOD_EPIC || P.moods[i] == MOOD_DRAMATIC) { s->motion.energy = 0.95f; s->motion.density = 0.75f; s->tempo = 140; }
            if (P.moods[i] == MOOD_DARK) { set3(s->motion.bg, 0.09f, 0.09f, 0.1f); set3(s->motion.ink, 0.92f, 0.9f, 0.86f); }
        }
        if (s->style == B1U_STYLE_NOIR) { s->motion.naccent = 1; set3(s->motion.accent[0], 0.85f, 0.85f, 0.85f); }
        if (P.speed > 0) { s->motion.energy = b1u_clampf(s->motion.energy * P.speed, 0.1f, 1.0f); s->tempo *= P.speed > 1 ? 1.15f : 0.85f; }
        s->music_mode = (int)(b1u_rng_next(&r) % 4);
        if (s->tempo == 112.0f) s->tempo = 104.0f + (float)(b1u_rng_next(&r) % 29);
        s->music_energy = s->motion.energy > 0.7f ? 3 : (s->motion.energy > 0.45f ? 2 : 1);
        s->duration = 10.0f;
        s->fps = 30.0f;
        return 0;
    }
    /* ---- world grammar ----
     * Unless the prompt asks for specific objects, fighters, space or motion design, it
     * generates a whole painted world: biome, season, terrain features, water, structures and
     * light come from its words; everything it leaves open is composed from the seed. Words
     * B1U has no model for no longer become sculptures: they perturb the seed of a world. */
    {
        int has_forest = P.trees, has_ruins = 0, has_path = 0, has_flowers = 0;
        for (int gi = 0; gi < P.ng; gi++) {
            const group_t *g = &P.g[gi];
            int k = g->kind;
            if (g->unknown) continue;
            if (k == C_FOREST || k == C_TREE || k == C_PINE) has_forest = 1;
            else if (k == C_PILLARS || k == C_TORII || k == C_ROCKS || k == B1U_SH_ROCK) has_ruins = 1;
            else if (k == C_ROAD) has_path = 1;
            else if (k == C_FLOWER || k == C_MUSHROOM) has_flowers = 1;
        }
        /* Every prompt is an animated, painted scene: an interior when its words name one, else
         * the outdoor world. People are drawn characters inside it; a fight or two people named
         * gives a cast of two, animated by the fight choreography. */
        int want = P.paint >= 0 ? P.paint : B1U_PT_FOREST;
        /* "a girl in a school uniform standing in a forest": the school is her uniform, the
         * place is the forest */
        if (want == B1U_PT_CORRIDOR && P.paint_weak && (has_forest || P.biome >= 0 || P.water || P.trees || P.season >= 0))
            want = B1U_PT_FOREST;
        if (P.space && !P.sky_set) { sky_preset(s, B1U_SKY_NIGHT); P.sky_set = 1; }
        {
            s->mode = B1U_MODE_PAINT;
            s->paint_tmpl = want;
            if (want == B1U_PT_CORRIDOR) {
                if (!P.sky_set) sky_preset(s, B1U_SKY_SUNSET);
            } else {
                b1u_rng w;
                b1u_rng_seed(&w, s->seed ^ 0x5EA50A57ULL);
                int open_words = P.ter_set && s->terrain != B1U_TER_NONE;
                /* biome */
                int biome = P.biome;
                if (biome < 0) {
                    if (P.water) biome = B1U_BIOME_SHORE;
                    else if (P.paint == B1U_PT_FOREST && !has_forest) biome = B1U_BIOME_GLADE;
                    else if (has_forest) biome = b1u_rng_unit(&w) < 0.6 ? B1U_BIOME_GLADE : B1U_BIOME_FOREST;
                    else if (open_words) {
                        if (P.ter_kind == B1U_TER_ISLANDS) biome = B1U_BIOME_SHORE;
                        else if (P.ter_kind) biome = B1U_BIOME_MEADOW;
                        else biome = b1u_rng_unit(&w) < 0.75 ? B1U_BIOME_MEADOW : B1U_BIOME_SHORE; /* mountains alone */
                    }
                    else {
                        double u = b1u_rng_unit(&w);
                        biome = u < 0.3 ? B1U_BIOME_GLADE : u < 0.5 ? B1U_BIOME_FOREST : u < 0.8 ? B1U_BIOME_MEADOW : B1U_BIOME_SHORE;
                    }
                }
                s->biome = biome;
                /* season */
                int season = P.season;
                if (season < 0) {
                    if (P.snow) season = B1U_SEASON_WINTER;
                    else {
                        double u = b1u_rng_unit(&w);
                        season = u < 0.42 ? B1U_SEASON_SUMMER : u < 0.64 ? B1U_SEASON_SPRING : u < 0.88 ? B1U_SEASON_AUTUMN : B1U_SEASON_WINTER;
                    }
                }
                s->season = season;
                /* features */
                int open = biome == B1U_BIOME_MEADOW || biome == B1U_BIOME_SHORE;
                int f = 0;
                if (has_path || b1u_rng_unit(&w) < 0.65) f |= B1U_WF_PATH;
                if (has_ruins || (!open && b1u_rng_unit(&w) < 0.35)) f |= B1U_WF_RUINS;
                if (P.mtn || (open && b1u_rng_unit(&w) < 0.65)) f |= B1U_WF_MOUNTAINS;
                if (biome == B1U_BIOME_SHORE) f |= B1U_WF_WATER;
                if (has_flowers || (season != B1U_SEASON_WINTER && b1u_rng_unit(&w) < 0.6)) f |= B1U_WF_FLOWERS;
                s->wfeat = f;
                s->density = b1u_rng_range(&w, 0.3f, 0.9f);
                if (!P.sky_set) {
                    double u = b1u_rng_unit(&w);
                    sky_preset(s, u < 0.45 ? B1U_SKY_DAY : u < 0.7 ? B1U_SKY_SUNSET : u < 0.8 ? B1U_SKY_DAWN : u < 0.9 ? B1U_SKY_NIGHT : B1U_SKY_OVERCAST);
                }
                s->terrain = B1U_TER_NONE;
                s->water = 0;
                /* a person in the world: a generated character standing or moving on the path */
                if (P.persons == 1 && !P.fight) {
                    s->nfigures = 1;
                    s->fig_mode = P.action ? P.action : B1U_SOLO_IDLE;
                    gen_character(&s->figs[0], &P.ch, &w, 0, 0);
                    if (P.outfit_set[0] && s->figs[0].outfit == B1U_OUTFIT_ROBOT) dress_top(&s->figs[0], P.outfit[0]); /* "a white robot" */
                    else if (P.leftover_color == 99 && !P.ch.ngarm && s->figs[0].ngarm) {
                        /* "a girl in red": the colour dresses her outermost top */
                        for (int gi = s->figs[0].ngarm - 1; gi >= 0; gi--)
                            if ((int)s->figs[0].garm[gi].type == B1U_GARM_JACKET || (int)s->figs[0].garm[gi].type == B1U_GARM_ROBE) {
                                cp3(s->figs[0].garm[gi].color, P.leftover);
                                break;
                            }
                    }
                }
            }
            /* the cast: two characters for a fight or a pair, each with the traits, garments and
             * colours the prompt gave that person; one in an interior. (A lone person outdoors
             * was placed with the world above.) */
            int cast = P.fight || P.persons >= 2 ? 2 : (P.persons == 1 && want == B1U_PT_CORRIDOR) ? 1 : 0;
            if (cast) {
                b1u_rng c;
                b1u_rng_seed(&c, s->seed ^ 0xCA57ULL);
                s->nfigures = cast;
                /* fig_mode 0 with two figures: the fight choreography */
                s->fig_mode = cast == 2 && P.fight ? 0 : (P.action ? P.action : B1U_SOLO_IDLE);
                int named = P.outfit_set[0] || P.outfit_set[1];
                for (int g = 0; g < P.ch.ngarm; g++) named |= P.ch.garm[g].has_color;
                for (int g = 0; g < P.ch2.ngarm; g++) named |= P.ch2.garm[g].has_color;
                for (int f = 0; f < cast; f++) {
                    gen_character(&s->figs[f], f ? &P.ch2 : &P.ch, &c, f, P.fight);
                    /* "a girl in red": her colour; "red and blue fighters": the colours in order */
                    const float *top = P.outfit_set[f] ? P.outfit[f] : (!named && f < P.ncolors) ? s->motion.accent[f] : NULL;
                    if (top) dress_top(&s->figs[f], top);
                }
            }
            if (P.frame_mul > 0) s->cam_dist = P.frame_mul; /* close-up / wide framing */
            s->duration = 8.0f;
            s->fps = 24.0f;
            s->music_mode = want == B1U_PT_CORRIDOR ? 3 : (s->season == B1U_SEASON_AUTUMN || s->season == B1U_SEASON_WINTER ? 1 : 0);
            s->music_energy = 0;
            s->tempo = 84.0f;
            if (cast == 2 && P.fight) {
                s->duration = 10.0f;
                s->music_mode = 1;
                s->music_energy = 3;
                s->tempo = 150.0f;
            }
            for (int i = 0; i < P.nmoods; i++)
                if (P.moods[i] == MOOD_ENERGETIC) s->music_energy = 2;
            if (P.speed > 0) s->cam_speed = P.speed;
            b1u_scene_finalize(s); /* as the .b1s reader does, so a scene round-trips exactly */
            return 0;
        }
    }
    /* space */
    if (P.space) {
        sky_preset(s, B1U_SKY_SPACE);
        P.sky_set = 1;
        s->terrain = B1U_TER_NONE;
        if (P.ng == 0) {
            group_t *g = &P.g[P.ng++];
            memset(g, 0, sizeof *g);
            g->kind = C_PLANET; g->count = 1; g->scale = 1.6f; g->mat = -1;
            hsv2rgb(b1u_rng_range(&r, 0, 1), 0.5f, 0.85f, g->color);
            g->has_color = 1;
            snprintf(g->word, sizeof g->word, "planet");
        }
    }
    if (P.aurora) { s->aurora = 1.0f; s->stars = fmaxf(s->stars, 1.0f); }
    /* a lone figure with an action (or no fight context) moves on its own */
    if (!P.fight && P.persons == 1) {
        s->nfigures = 1;
        s->fig_mode = P.action ? P.action : B1U_SOLO_IDLE_MODE;
        if (!P.style_set) style_preset(s, B1U_STYLE_CEL);
        if (s->terrain == B1U_TER_NONE) s->terrain = B1U_TER_PLANE;
        set3(s->arena_center, 0, 0, 0);
        s->music_energy = s->fig_mode == 4 ? 3 : (s->fig_mode == 3 ? 2 : 1);
        if (s->fig_mode == 4) s->tempo = 118;
        b1u_figure_look *L = &s->figs[0];
        float skin_tones[4][3] = {{0.98f, 0.82f, 0.7f}, {0.88f, 0.68f, 0.52f}, {0.7f, 0.5f, 0.36f}, {0.95f, 0.76f, 0.62f}};
        memcpy(L->skin, skin_tones[b1u_rng_next(&r) % 4], sizeof L->skin);
        float h1 = b1u_rng_range(&r, 0, 1);
        hsv2rgb(h1, 0.6f, 0.8f, L->cloth);
        hsv2rgb(h1 + 0.5f, 0.3f, 0.3f, L->cloth2);
        float hc[4][3] = {{0.08f, 0.07f, 0.08f}, {0.95f, 0.92f, 0.85f}, {0.6f, 0.15f, 0.1f}, {0.15f, 0.2f, 0.45f}};
        memcpy(L->hair, hc[b1u_rng_next(&r) % 4], sizeof L->hair);
        L->height = b1u_rng_range(&r, 1.65f, 1.85f);
        if (P.leftover_color == 99) cp3(L->cloth, P.leftover);
        if (s->duration < 8) s->duration = 8;
    }
    /* fights */
    if (P.fight || P.persons >= 2) {
        s->nfigures = 2;
        s->fig_mode = 0;
        if (!P.style_set) style_preset(s, B1U_STYLE_CEL);
        if (s->terrain == B1U_TER_NONE) s->terrain = B1U_TER_PLANE;
        if (!P.sky_set) sky_preset(s, (b1u_rng_next(&r) & 1) ? B1U_SKY_SUNSET : B1U_SKY_DAY);
        set3(s->arena_center, 0, 0, 0);
        s->music_energy = 3;
        s->tempo = 150;
        s->music_mode = 1;
        s->duration = 10.0f;
        s->fps = 30.0f;
        for (int f = 0; f < 2; f++) {
            b1u_figure_look *L = &s->figs[f];
            gen_character(L, &P.ch, &r, f, 1);
            float skin_tones[4][3] = {{0.98f, 0.82f, 0.7f}, {0.88f, 0.68f, 0.52f}, {0.7f, 0.5f, 0.36f}, {0.95f, 0.76f, 0.62f}};
            cp3(L->skin, skin_tones[b1u_rng_next(&r) % 4]);
            float h1 = b1u_rng_range(&r, 0, 1) + f * 0.5f;
            hsv2rgb(h1, 0.65f, 0.75f, L->cloth);
            hsv2rgb(h1 + 0.08f, 0.35f, 0.25f, L->cloth2);
            float hc[4][3] = {{0.08f, 0.07f, 0.08f}, {0.95f, 0.92f, 0.85f}, {0.6f, 0.15f, 0.1f}, {0.15f, 0.2f, 0.45f}};
            cp3(L->hair, hc[b1u_rng_next(&r) % 4]);
            L->height = b1u_rng_range(&r, 1.68f, 1.85f);
        }
        if (P.leftover_color == 99 && P.ng == 0) cp3(s->figs[0].cloth, P.leftover);
        /* colours named in a fight prompt dress the fighters, in order ("red and blue
         * fighters"); an ink duel without colours is printed in vermilion and indigo */
        int ncol = P.ncolors < 2 ? P.ncolors : 2;
        if (ncol == 0 && s->style == B1U_STYLE_INK) {
            set3(s->figs[0].cloth, 0.80f, 0.16f, 0.12f);
            set3(s->figs[1].cloth, 0.14f, 0.24f, 0.62f);
            ncol = 2;
        } else {
            for (int f = 0; f < ncol; f++) cp3(s->figs[f].cloth, s->motion.accent[f]);
        }
        for (int f = 0; f < ncol; f++)
            for (int k = 0; k < 3; k++) s->figs[f].cloth2[k] = s->figs[f].cloth[k] * 0.45f;
        /* a brush duel happens on a near-flat ground: wash hills read as noise */
        if (s->style == B1U_STYLE_INK) {
            if (s->terrain_height > 0.3f) s->terrain_height = 0.3f;
            /* the far ground dissolves into the paper well before the march horizon */
            if (s->fog_density < 0.05f) s->fog_density = 0.05f;
            cp3(s->fog_color, s->sky_horizon);
        }
        if (P.dojo && P.ng == 0) {
            /* dojo: wooden floor + pillars */
            float wood[3] = {0.62f, 0.45f, 0.28f};
            int fm = add_mat(s, wood, 0.55f, 0, 0, B1U_PAT_WOOD);
            s->mats[fm].pattern_scale = 1.5f;
            for (int i = 0; i < 3; i++) s->mats[fm].albedo2[i] = wood[i] * 0.7f;
            s->terrain = B1U_TER_PLANE;
            s->terrain_mat = fm;
            int pm = add_mat(s, (float[]){0.35f, 0.12f, 0.08f}, 0.6f, 0, 0, 0);
            b1u_object *o = add_obj(s, B1U_SH_CYLINDER, -6.0f, 2.0f, -5.0f, 0.25f, 2.0f, 0, pm);
            if (o) { o->rep_n[0] = 3; o->rep_s[0] = 4.0f; }
        }
    }
    /* water */
    if (P.water) {
        s->water = 1;
        if (P.water == 1 && !P.ter_set) { s->terrain = B1U_TER_ISLANDS; s->terrain_height = 1.5f; }
        if (s->terrain == B1U_TER_NONE) s->terrain = B1U_TER_HILLS;
        s->water_level = s->terrain == B1U_TER_HILLS ? 0.35f : 0.0f;
        if (s->sky == B1U_SKY_SUNSET) set3(s->water_color, 0.12f, 0.12f, 0.2f);
        if (s->sky == B1U_SKY_NIGHT) set3(s->water_color, 0.02f, 0.04f, 0.08f);
    }
    if (s->terrain == B1U_TER_MOUNTAINS) { s->terrain_height = 9.0f; s->terrain_scale = 0.045f; s->snow_line = 4.5f; }
    if (s->terrain == B1U_TER_DUNES) { s->terrain_height = 1.6f; s->terrain_scale = 0.07f; if (!P.sky_set && (b1u_rng_next(&r) & 1)) sky_preset(s, B1U_SKY_SUNSET); }
    if (s->terrain == B1U_TER_HILLS) { s->terrain_height = s->water ? 1.6f : 2.2f; s->terrain_scale = 0.06f; }
    if (P.snow) { s->snow_line = -100.0f; if (s->weather == B1U_WX_NONE) { s->weather = B1U_WX_SNOW; s->weather_amount = 0.5f; } }
    /* terrain material */
    if (s->terrain != B1U_TER_NONE && s->terrain_mat == 0 && s->nmats == 0) {
        float base[3];
        switch (s->terrain) {
        case B1U_TER_DUNES: set3(base, 0.88f, 0.7f, 0.45f); break;
        case B1U_TER_MOUNTAINS: set3(base, 0.32f, 0.42f, 0.24f); break;
        case B1U_TER_ISLANDS: set3(base, 0.42f, 0.58f, 0.28f); break;
        case B1U_TER_PLANE: if (s->sky == B1U_SKY_STUDIO) set3(base, 0.9f, 0.89f, 0.87f); else set3(base, 0.45f, 0.55f, 0.32f); break;
        default: set3(base, 0.38f, 0.56f, 0.24f); break;
        }
        if (P.snow) set3(base, 0.92f, 0.94f, 0.98f);
        /* a colour with no noun tints the world, unless figures already wear it */
        if (P.leftover_color == 99 && P.ng == 0 && !s->nfigures) cp3(base, P.leftover);
        s->terrain_mat = add_mat(s, base, 0.9f, 0, 0, 0);
    }
    /* empty prompt / nothing bound: choose a composition from the seed */
    if (P.ng == 0 && s->terrain == B1U_TER_NONE && !s->nfigures && !P.water && s->sky != B1U_SKY_SPACE) {
        int pick = (int)(b1u_rng_next(&r) % 3);
        if (pick == 0) {
            sky_preset(s, B1U_SKY_STUDIO);
            s->terrain = B1U_TER_PLANE;
            s->terrain_mat = add_mat(s, (float[]){0.9f, 0.89f, 0.87f}, 0.6f, 0, 0, 0);
            group_t *g = &P.g[P.ng++];
            memset(g, 0, sizeof *g);
            g->kind = C_SCULPTURE; g->count = 1; g->scale = 1.2f; g->mat = -1;
            snprintf(g->word, sizeof g->word, "%s", s->unbound[0] ? s->unbound : "form");
        } else {
            s->terrain = pick == 1 ? B1U_TER_HILLS : B1U_TER_MOUNTAINS;
            if (s->terrain == B1U_TER_MOUNTAINS) { s->terrain_height = 9.0f; s->terrain_scale = 0.045f; s->snow_line = 4.5f; }
            else { s->terrain_height = 2.2f; s->terrain_scale = 0.06f; }
            s->terrain_mat = add_mat(s, (float[]){0.36f, 0.52f, 0.24f}, 0.9f, 0, 0, 0);
        }
    }
    if (s->terrain == B1U_TER_PLANE && !s->nfigures && s->sky != B1U_SKY_STUDIO && P.ng > 0 && !P.ter_set) {
        /* objects on a soft studio-like ground unless a landscape was requested */
    }
    int outdoor = 0;
    for (int gi = 0; gi < P.ng; gi++) {
        int k = P.g[gi].kind;
        if (k == C_FOREST || k == C_CITY || k == C_TREE || k == C_PINE || k == C_PALM || k == C_HOUSE || k == C_CASTLE ||
            k == C_LIGHTHOUSE || k == C_TORII || k == C_PAGODA || k == C_WINDMILL || k == C_PYRAMIDS || k == C_BRIDGE ||
            k == C_FLOWER || k == C_MUSHROOM || k == C_SNOWMAN || k == C_ROCKS || k == C_BOAT || k == C_CAR || k == C_ROAD)
            outdoor = 1;
    }
    if (outdoor && s->terrain == B1U_TER_NONE && s->sky != B1U_SKY_SPACE) {
        s->terrain = B1U_TER_HILLS;
        s->terrain_height = 0.8f;
        s->terrain_scale = 0.05f;
        float base[3] = {0.36f, 0.52f, 0.24f};
        if (P.snow) set3(base, 0.92f, 0.94f, 0.98f);
        if (s->sky == B1U_SKY_SUNSET) set3(base, 0.45f, 0.48f, 0.25f);
        s->terrain_mat = add_mat(s, base, 0.9f, 0, 0, 0);
    }
    if (P.ng > 0 && s->terrain == B1U_TER_NONE && s->sky != B1U_SKY_SPACE) {
        s->terrain = B1U_TER_PLANE;
        float base[3];
        if (s->sky == B1U_SKY_DAY && !P.sky_set) { sky_preset(s, B1U_SKY_STUDIO); }
        if (s->sky == B1U_SKY_STUDIO) set3(base, 0.88f, 0.87f, 0.85f); else set3(base, 0.42f, 0.5f, 0.32f);
        if (P.leftover_color == 99) cp3(base, P.leftover);
        s->terrain_mat = add_mat(s, base, 0.7f, 0, 0, 0);
    }
    if (P.action == 4 && !s->nfigures)
        for (int gi = 0; gi < P.ng; gi++) P.g[gi].anim |= B1U_ANIM_SWAY | B1U_ANIM_BOUNCE;
    for (int i = 0; i < P.nmoods; i++) apply_mood(s, &P, P.moods[i]);
    if (P.speed > 0) { s->cam_speed *= P.speed; s->tempo *= P.speed > 1 ? 1.15f : 0.9f; }
    if (s->sky == B1U_SKY_STORM && s->weather == B1U_WX_NONE && b1u_rng_unit(&r) < 0.6) { s->weather = B1U_WX_RAIN; s->weather_amount = 0.7f; }
    if (s->fog_density <= 0 && s->terrain != B1U_TER_NONE && s->terrain != B1U_TER_PLANE) s->fog_density = 0.008f;
    if (s->fog_density <= 0 && s->terrain == B1U_TER_PLANE && s->sky != B1U_SKY_STUDIO) s->fog_density = 0.006f;
    if (s->style == B1U_STYLE_NEON && !P.sky_set) { sky_preset(s, B1U_SKY_NIGHT); s->stars = 0.5f; }
    if (!P.cam_set && s->cam_motion == B1U_CAM_STATIC) {
        /* gentle default motion so every clip is alive */
        s->cam_motion = (s->terrain == B1U_TER_MOUNTAINS || s->terrain == B1U_TER_DUNES || P.water == 1) && P.ng == 0
                            ? B1U_CAM_FLY : B1U_CAM_ORBIT;
        if (s->cam_motion == B1U_CAM_ORBIT) s->cam_speed *= 0.5f;
    }
    layout(s, &P);
    return 0;
}

void b1u_scene_finalize(b1u_scene *s) {
    if (s->nmats == 0) add_mat(s, (float[]){0.75f, 0.75f, 0.75f}, 0.5f, 0, 0, 0);
    if (s->fps <= 0) s->fps = 30;
    if (s->duration <= 0) s->duration = 6;
}
