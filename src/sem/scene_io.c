/* .b1s — human-editable B1U scene text (reflection-table driven, lossless round trip). */
#include <ctype.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "b1u/scene.h"

enum { F_INT, F_FLOAT, F_U64, F_STR };

typedef struct {
    const char *name;
    int type;
    size_t off;
    int n;
    const char *const *names; /* optional enum names */
    int nnames;
} fdesc;

static const char *const style_names[] = {"soft", "cel", "flat", "ink", "pixel", "paint", "neon", "blueprint", "noir", "pastel"};
static const char *const sky_names[] = {"day", "sunset", "night", "space", "overcast", "dawn", "studio", "storm"};
static const char *const ter_names[] = {"none", "plane", "hills", "mountains", "dunes", "islands"};
static const char *const shape_names[] = {"sphere", "box", "torus", "cylinder", "capsule", "cone", "octa", "pyramid", "rock", "halfsphere"};
static const char *const pat_names[] = {"solid", "checker", "stripes", "marble", "wood", "grid", "noise", "windows"};
static const char *const cam_names[] = {"static", "orbit", "dolly", "pan", "crane", "fly", "handheld"};
static const char *const wx_names[] = {"none", "rain", "snow", "embers", "petals"};
static const char *const mode_names[] = {"3d", "motion", "paint"};
static const char *const finish_names[] = {"none", "oil", "sketch", "graphite", "film"};
static const char *const biome_names[] = {"glade", "forest", "meadow", "shore"};
static const char *const season_names[] = {"summer", "spring", "autumn", "winter"};
static const char *const wpn_names[] = {"none", "katana", "sword", "dagger", "spear", "staff", "beam"};

#define NN(a) a, (int)(sizeof a / sizeof a[0])
#define SF(field, type, n) {#field, type, offsetof(b1u_scene, field), n, NULL, 0}
#define SE(field, names) {#field, F_INT, offsetof(b1u_scene, field), 1, NN(names)}

static const fdesc scene_fields[] = {
    SF(seed, F_U64, 1), SF(prompt, F_STR, 512), SE(mode, mode_names), SE(style, style_names), SE(sky, sky_names),
    SF(sky_zenith, F_FLOAT, 3), SF(sky_horizon, F_FLOAT, 3), SF(sun_color, F_FLOAT, 3), SF(sun_dir, F_FLOAT, 3),
    SF(ambient, F_FLOAT, 3), SF(sun_size, F_FLOAT, 1), SF(sun_intensity, F_FLOAT, 1), SF(cloud_cover, F_FLOAT, 1),
    SF(cloud_speed, F_FLOAT, 1), SF(stars, F_FLOAT, 1), SF(aurora, F_FLOAT, 1), SF(moon, F_FLOAT, 1),
    SF(fog_density, F_FLOAT, 1), SF(fog_color, F_FLOAT, 3), SE(weather, wx_names), SF(weather_amount, F_FLOAT, 1),
    SE(terrain, ter_names), SF(terrain_height, F_FLOAT, 1), SF(terrain_scale, F_FLOAT, 1), SF(terrain_mat, F_INT, 1),
    SF(water, F_INT, 1), SF(water_level, F_FLOAT, 1), SF(water_color, F_FLOAT, 3), SF(snow_line, F_FLOAT, 1),
    SF(cel_bands, F_INT, 1), SF(outline, F_FLOAT, 1), SF(grain, F_FLOAT, 1), SF(vignette, F_FLOAT, 1),
    SF(saturation, F_FLOAT, 1), SF(contrast, F_FLOAT, 1), SF(exposure, F_FLOAT, 1), SF(bloom, F_FLOAT, 1),
    SF(pixel_size, F_INT, 1), SF(ink_color, F_FLOAT, 3), SF(paper_color, F_FLOAT, 3), SE(cam_motion, cam_names),
    SF(cam_pos, F_FLOAT, 3), SF(cam_target, F_FLOAT, 3), SF(fov, F_FLOAT, 1), SF(cam_speed, F_FLOAT, 1),
    SF(cam_dist, F_FLOAT, 1), SF(cam_height, F_FLOAT, 1), SF(shake, F_FLOAT, 1), SF(nfigures, F_INT, 1), SF(fig_mode, F_INT, 1),
    SF(arena_center, F_FLOAT, 3), SF(duration, F_FLOAT, 1), SF(fps, F_FLOAT, 1), SF(quality, F_INT, 1), SF(paint_tmpl, F_INT, 1), SE(finish, finish_names), SE(biome, biome_names), SE(season, season_names),
    SF(wfeat, F_INT, 1), SF(density, F_FLOAT, 1),
    SF(tempo, F_FLOAT, 1), SF(music_mode, F_INT, 1), SF(music_energy, F_INT, 1), SF(voice, F_INT, 1),
    SF(voice_text, F_STR, 128), SF(bound, F_STR, 1024), SF(unbound, F_STR, 512),
    {"motion.bg", F_FLOAT, offsetof(b1u_scene, motion.bg), 3, NULL, 0},
    {"motion.ink", F_FLOAT, offsetof(b1u_scene, motion.ink), 3, NULL, 0},
    {"motion.accent", F_FLOAT, offsetof(b1u_scene, motion.accent), 12, NULL, 0},
    {"motion.naccent", F_INT, offsetof(b1u_scene, motion.naccent), 1, NULL, 0},
    {"motion.family_mask", F_INT, offsetof(b1u_scene, motion.family_mask), 1, NULL, 0},
    {"motion.density", F_FLOAT, offsetof(b1u_scene, motion.density), 1, NULL, 0},
    {"motion.energy", F_FLOAT, offsetof(b1u_scene, motion.energy), 1, NULL, 0},
    {"motion.depth25", F_FLOAT, offsetof(b1u_scene, motion.depth25), 1, NULL, 0},
    {"motion.grain", F_FLOAT, offsetof(b1u_scene, motion.grain), 1, NULL, 0},
};

#define MF(field, type, n) {#field, type, offsetof(b1u_material, field), n, NULL, 0}
static const fdesc mat_fields[] = {
    MF(albedo, F_FLOAT, 3), MF(albedo2, F_FLOAT, 3), MF(rough, F_FLOAT, 1), MF(metal, F_FLOAT, 1),
    MF(emit, F_FLOAT, 1), MF(pattern_scale, F_FLOAT, 1), {"pattern", F_INT, offsetof(b1u_material, pattern), 1, NN(pat_names)},
};

#define OF(field, type, n) {#field, type, offsetof(b1u_object, field), n, NULL, 0}
static const fdesc obj_fields[] = {
    {"shape", F_INT, offsetof(b1u_object, shape), 1, NN(shape_names)}, OF(pos, F_FLOAT, 3), OF(size, F_FLOAT, 3),
    OF(rot, F_FLOAT, 3), OF(pivot, F_FLOAT, 3), OF(mat, F_INT, 1), OF(anim, F_INT, 1), OF(anim_speed, F_FLOAT, 1),
    OF(anim_amp, F_FLOAT, 1), OF(phase, F_FLOAT, 1), OF(rep_n, F_INT, 2), OF(rep_s, F_FLOAT, 2), OF(round, F_FLOAT, 1),
    OF(smooth, F_INT, 1), OF(vary, F_INT, 1), OF(sparse, F_INT, 1), OF(density, F_FLOAT, 1), OF(dyn, F_INT, 1),
};

#define GF(field, type, n) {#field, type, offsetof(b1u_figure_look, field), n, NULL, 0}
static const fdesc fig_fields[] = {GF(skin, F_FLOAT, 3), GF(cloth, F_FLOAT, 3), GF(cloth2, F_FLOAT, 3), GF(hair, F_FLOAT, 3),
                                   GF(height, F_FLOAT, 1), GF(body, F_INT, 1), GF(head, F_FLOAT, 1), GF(limb, F_FLOAT, 1),
                                   GF(girth, F_FLOAT, 1), GF(hair_style, F_INT, 1), GF(hair_len, F_FLOAT, 1), GF(ears, F_INT, 1),
                                   GF(horns, F_INT, 1), GF(horn_len, F_FLOAT, 1), GF(tail, F_FLOAT, 1), GF(eye_size, F_FLOAT, 1),
                                   GF(brow, F_FLOAT, 1), GF(eye_color, F_FLOAT, 3), GF(ngarm, F_INT, 1),
                                   GF(garm, F_FLOAT, B1U_MAX_GARM * B1U_GARM_FLOATS), GF(fem, F_INT, 1), GF(outfit, F_INT, 1),
                                   {"weapon", F_INT, offsetof(b1u_figure_look, weapon), 1, NN(wpn_names)}};

#define NF(a) ((int)(sizeof a / sizeof a[0]))

static void put_str(b1u_buf *o, const char *s) {
    b1u_buf_u8(o, '"');
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') b1u_buf_u8(o, '\\');
        if (*s == '\n') { b1u_buf_str(o, "\\n"); continue; }
        b1u_buf_u8(o, (uint8_t)*s);
    }
    b1u_buf_u8(o, '"');
}

static void write_value(b1u_buf *o, const void *base, const fdesc *f) {
    const char *p = (const char *)base + f->off;
    switch (f->type) {
    case F_INT:
        for (int i = 0; i < f->n; i++) {
            int v = ((const int *)p)[i];
            if (f->names && v >= 0 && v < f->nnames) b1u_buf_printf(o, "%s%s", i ? "," : "", f->names[v]);
            else b1u_buf_printf(o, "%s%d", i ? "," : "", v);
        }
        break;
    case F_FLOAT:
        for (int i = 0; i < f->n; i++) b1u_buf_printf(o, "%s%.9g", i ? "," : "", (double)((const float *)p)[i]);
        break;
    case F_U64: b1u_buf_printf(o, "%llu", (unsigned long long)*(const uint64_t *)p); break;
    case F_STR: put_str(o, p); break;
    }
}

void b1u_scene_write(const b1u_scene *s, b1u_buf *o) {
    b1u_buf_str(o, "b1u-scene 1\n");
    for (int i = 0; i < NF(scene_fields); i++) {
        b1u_buf_printf(o, "%s ", scene_fields[i].name);
        write_value(o, s, &scene_fields[i]);
        b1u_buf_u8(o, '\n');
    }
    for (int m = 0; m < s->nmats; m++) {
        b1u_buf_str(o, "mat");
        for (int i = 0; i < NF(mat_fields); i++) {
            b1u_buf_printf(o, " %s=", mat_fields[i].name);
            write_value(o, &s->mats[m], &mat_fields[i]);
        }
        b1u_buf_u8(o, '\n');
    }
    for (int k = 0; k < s->nobjs; k++) {
        b1u_buf_str(o, "obj");
        for (int i = 0; i < NF(obj_fields); i++) {
            b1u_buf_printf(o, " %s=", obj_fields[i].name);
            write_value(o, &s->objs[k], &obj_fields[i]);
        }
        b1u_buf_u8(o, '\n');
    }
    for (int k = 0; k < s->nparams; k++) {
        b1u_buf_printf(o, "param %s ", s->params[k].name);
        for (int i = 0; i < s->params[k].n; i++) b1u_buf_printf(o, "%s%.9g", i ? "," : "", (double)s->params[k].v[i]);
        b1u_buf_u8(o, '\n');
    }
    for (int f = 0; f < s->nfigures && f < B1U_MAX_FIGS; f++) {
        b1u_buf_str(o, "fig");
        for (int i = 0; i < NF(fig_fields); i++) {
            b1u_buf_printf(o, " %s=", fig_fields[i].name);
            write_value(o, &s->figs[f], &fig_fields[i]);
        }
        b1u_buf_u8(o, '\n');
    }
}

static int parse_value(void *base, const fdesc *f, const char *v, char *err, size_t errn) {
    char *p = (char *)base + f->off;
    if (f->type == F_STR) {
        const char *q = v;
        while (isspace((unsigned char)*q)) q++;
        size_t o = 0;
        if (*q == '"') {
            q++;
            while (*q && *q != '"' && o + 1 < (size_t)f->n) {
                if (*q == '\\' && q[1]) { q++; p[o++] = *q == 'n' ? '\n' : *q; q++; continue; }
                p[o++] = *q++;
            }
        } else {
            while (*q && !isspace((unsigned char)*q) && o + 1 < (size_t)f->n) p[o++] = *q++;
        }
        p[o] = 0;
        return 0;
    }
    if (f->type == F_U64) {
        *(uint64_t *)p = strtoull(v, NULL, 0);
        return 0;
    }
    const char *q = v;
    for (int i = 0; i < f->n; i++) {
        while (*q == ',' || isspace((unsigned char)*q)) q++;
        if (!*q) {
            snprintf(err, errn, "field %s expects %d value(s)", f->name, f->n);
            return -1;
        }
        char tok[64];
        int k = 0;
        while (*q && *q != ',' && !isspace((unsigned char)*q) && k < 63) tok[k++] = *q++;
        tok[k] = 0;
        if (f->type == F_INT) {
            int val = 0, found = 0;
            if (f->names)
                for (int nmi = 0; nmi < f->nnames; nmi++)
                    if (!strcmp(f->names[nmi], tok)) { val = nmi; found = 1; }
            if (!found) {
                char *end;
                long lv = strtol(tok, &end, 10);
                if (*end) {
                    snprintf(err, errn, "field %s: bad value '%s'", f->name, tok);
                    return -1;
                }
                val = (int)lv;
            }
            ((int *)p)[i] = val;
        } else {
            char *end;
            float fv = strtof(tok, &end);
            if (*end) {
                snprintf(err, errn, "field %s: bad number '%s'", f->name, tok);
                return -1;
            }
            ((float *)p)[i] = fv;
        }
    }
    return 0;
}

static const fdesc *find_field(const fdesc *t, int n, const char *name) {
    for (int i = 0; i < n; i++)
        if (!strcmp(t[i].name, name)) return &t[i];
    return NULL;
}

static int parse_kv_line(void *base, const fdesc *t, int nt, char *line, char *err, size_t errn) {
    char *p = line;
    while (*p) {
        while (isspace((unsigned char)*p)) p++;
        if (!*p) break;
        char *eq = strchr(p, '=');
        if (!eq) { snprintf(err, errn, "expected key=value near '%s'", p); return -1; }
        *eq = 0;
        const fdesc *f = find_field(t, nt, p);
        if (!f) { snprintf(err, errn, "unknown key '%s'", p); return -1; }
        char *v = eq + 1;
        char *end = v;
        if (*end == '"') {
            end++;
            while (*end && *end != '"') { if (*end == '\\' && end[1]) end++; end++; }
            if (*end) end++;
        } else {
            while (*end && !isspace((unsigned char)*end)) end++;
        }
        char save = *end;
        *end = 0;
        if (parse_value(base, f, v, err, errn)) return -1;
        *end = save;
        p = end;
    }
    return 0;
}

int b1u_scene_read(b1u_scene *s, const char *text, char *err, size_t errn) {
    b1u_scene_default(s, 0);
    s->nmats = 0;
    s->nobjs = 0;
    int nfig = 0;
    char *copy = b1u_strdup(text);
    char *save = NULL;
    int lineno = 0, rc = 0, header = 0;
    for (char *line = strtok_r(copy, "\n", &save); line && rc == 0; line = strtok_r(NULL, "\n", &save)) {
        lineno++;
        while (isspace((unsigned char)*line)) line++;
        if (!*line || *line == '#') continue;
        char key[64];
        int k = 0;
        while (line[k] && !isspace((unsigned char)line[k]) && k < 63) { key[k] = line[k]; k++; }
        key[k] = 0;
        char *rest = line + k;
        while (isspace((unsigned char)*rest)) rest++;
        char e2[200];
        if (!strcmp(key, "b1u-scene")) { header = 1; continue; }
        if (!strcmp(key, "mat")) {
            if (s->nmats >= B1U_MAX_MATS) { snprintf(err, errn, "line %d: too many materials", lineno); rc = -1; break; }
            memset(&s->mats[s->nmats], 0, sizeof s->mats[0]);
            s->mats[s->nmats].pattern_scale = 1;
            if (parse_kv_line(&s->mats[s->nmats], mat_fields, NF(mat_fields), rest, e2, sizeof e2)) {
                snprintf(err, errn, "line %d: %s", lineno, e2); rc = -1; break;
            }
            s->nmats++;
        } else if (!strcmp(key, "obj")) {
            if (s->nobjs >= B1U_MAX_OBJS) { snprintf(err, errn, "line %d: too many objects", lineno); rc = -1; break; }
            memset(&s->objs[s->nobjs], 0, sizeof s->objs[0]);
            if (parse_kv_line(&s->objs[s->nobjs], obj_fields, NF(obj_fields), rest, e2, sizeof e2)) {
                snprintf(err, errn, "line %d: %s", lineno, e2); rc = -1; break;
            }
            s->nobjs++;
        } else if (!strcmp(key, "param")) {
            char pname[40];
            int pk = 0;
            while (rest[pk] && !isspace((unsigned char)rest[pk]) && pk < 39) { pname[pk] = rest[pk]; pk++; }
            pname[pk] = 0;
            float v[4];
            int nv = 0;
            const char *q = rest + pk;
            while (*q && nv < 5) {
                while (*q == ',' || isspace((unsigned char)*q)) q++;
                if (!*q) break;
                char *end;
                float fv = strtof(q, &end);
                if (end == q || nv == 4) { nv = -1; break; }
                v[nv++] = fv;
                q = end;
            }
            if (!pname[0] || nv < 1) { snprintf(err, errn, "line %d: param expects a name and 1-4 numbers", lineno); rc = -1; break; }
            if (b1u_scene_param_set(s, pname, nv, v)) { snprintf(err, errn, "line %d: too many params", lineno); rc = -1; break; }
        } else if (!strcmp(key, "fig")) {
            if (nfig >= B1U_MAX_FIGS) { snprintf(err, errn, "line %d: too many figures", lineno); rc = -1; break; }
            if (parse_kv_line(&s->figs[nfig], fig_fields, NF(fig_fields), rest, e2, sizeof e2)) {
                snprintf(err, errn, "line %d: %s", lineno, e2); rc = -1; break;
            }
            nfig++;
        } else {
            const fdesc *f = find_field(scene_fields, NF(scene_fields), key);
            if (!f) { snprintf(err, errn, "line %d: unknown field '%s'", lineno, key); rc = -1; break; }
            if (parse_value(s, f, rest, e2, sizeof e2)) { snprintf(err, errn, "line %d: %s", lineno, e2); rc = -1; break; }
        }
    }
    free(copy);
    if (rc == 0 && !header) { snprintf(err, errn, "missing 'b1u-scene 1' header"); rc = -1; }
    if (rc == 0) {
        for (int i = 0; i < s->nobjs; i++)
            if (s->objs[i].mat < 0 || s->objs[i].mat >= (s->nmats ? s->nmats : 1)) s->objs[i].mat = 0;
        if (s->nfigures > B1U_MAX_FIGS) s->nfigures = B1U_MAX_FIGS;
        b1u_scene_finalize(s);
    }
    return rc;
}

int b1u_scene_param_set(b1u_scene *s, const char *name, int n, const float *v) {
    if (n < 1 || n > 4) return -1;
    b1u_param *p = (b1u_param *)b1u_scene_param_find(s, name);
    if (!p) {
        if (s->nparams >= B1U_MAX_PARAMS) return -1;
        p = &s->params[s->nparams++];
        memset(p, 0, sizeof *p);
        snprintf(p->name, sizeof p->name, "%s", name);
    }
    p->n = n;
    for (int i = 0; i < 4; i++) p->v[i] = i < n ? v[i] : 0.0f;
    return 0;
}

const b1u_param *b1u_scene_param_find(const b1u_scene *s, const char *name) {
    for (int i = 0; i < s->nparams; i++)
        if (!strcmp(s->params[i].name, name)) return &s->params[i];
    return NULL;
}
