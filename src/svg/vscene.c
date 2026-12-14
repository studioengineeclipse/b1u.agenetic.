/*
 * B1U vector scenes: SVG layers, keys, sway, camera parallax, sequences, export.
 * The format is described in include/b1u/vscene.h.
 */
#define _GNU_SOURCE
#include "b1u/vscene.h"
#include "b1u/b1u.h"

#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define VS_PI 3.14159265358979323846f

enum { P_X = 0, P_Y, P_SCALE, P_ROT, P_OPACITY, P_N };
static const char *prop_names[P_N] = {"x", "y", "scale", "rot", "opacity"};
enum { C_X = 0, C_Y, C_ZOOM, C_ROT, C_N };
static const char *cam_names[C_N] = {"x", "y", "zoom", "rot"};

typedef struct {
    float t, v;
} vkey;

typedef struct {
    vkey *k;
    int n, cap;
} vtrack;

enum { FIT_MEET = 0, FIT_SLICE, FIT_FILL };

typedef struct {
    char name[48];
    int fit, flip, loop;
    float base[P_N];
    vtrack tr[P_N];
    float depth, start, end, hold, fade;
    int fade_set;     /* fade= given on the layer line (a manifest's fade line then does not apply) */
    float sway_amp, sway_rate, sway_rot, sway_phase;
    int first, count; /* the layer's SVGs in v->svg (a sequence when count > 1) */
    float *times;     /* when each SVG of the layer starts */
    float span;       /* a sequence's length (for loop) */
} vlayer;

struct b1u_vscene {
    int w, h;
    float fps, duration;
    uint32_t bg;
    char audio[256];
    uint64_t seed;
    vlayer *L;
    int nl, capl;
    b1u_svg **svg;
    int nsvg, capsvg;
    vtrack cam[C_N];
};

static int vgrow(void **p, int *cap, int need, size_t sz) {
    if (need <= *cap) return 0;
    int nc = *cap ? *cap * 2 : 8;
    while (nc < need) nc *= 2;
    void *q = realloc(*p, (size_t)nc * sz);
    if (!q) return -1;
    *p = q;
    *cap = nc;
    return 0;
}

static int track_add(vtrack *t, float time, float v) {
    for (int i = 0; i < t->n; i++)
        if (t->k[i].t == time) {
            t->k[i].v = v;
            return 0;
        }
    if (vgrow((void **)&t->k, &t->cap, t->n + 1, sizeof(vkey))) return -1;
    int i = t->n++;
    while (i > 0 && t->k[i - 1].t > time) {
        t->k[i] = t->k[i - 1];
        i--;
    }
    t->k[i].t = time;
    t->k[i].v = v;
    return 0;
}

/* eased (smoothstep) between keys, flat after the last; before a first key later than
 * 0 the value eases from the base value at time 0 */
static float track_at(const vtrack *t, float time, float def) {
    if (!t->n) return def;
    if (time <= t->k[0].t) {
        if (t->k[0].t <= 0) return t->k[0].v;
        if (time <= 0) return def;
        float u = time / t->k[0].t;
        u = u * u * (3 - 2 * u);
        return def + (t->k[0].v - def) * u;
    }
    if (time >= t->k[t->n - 1].t) return t->k[t->n - 1].v;
    for (int i = 1; i < t->n; i++)
        if (time < t->k[i].t) {
            float a = t->k[i - 1].t, b = t->k[i].t, u = (time - a) / (b - a);
            u = u * u * (3 - 2 * u);
            return t->k[i - 1].v + (t->k[i].v - t->k[i - 1].v) * u;
        }
    return t->k[t->n - 1].v;
}

static float track_end(const vtrack *t) { return t->n ? t->k[t->n - 1].t : 0; }

/* ------------------------------------------------------------------ parsing */

typedef struct {
    char *tok[64];
    int n;
} vline;

/* split a line into words; "quoted strings" keep their spaces; a comment is # at the
 * start of the line, or # followed by a space (so #rrggbb colours are words) */
static void split(char *s, vline *L) {
    L->n = 0;
    char *p = s;
    while (*p && L->n < 64) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p || (*p == '#' && (L->n == 0 || !p[1] || isspace((unsigned char)p[1])))) break;
        if (*p == '"') {
            char *q = ++p;
            while (*p && *p != '"') p++;
            if (*p) *p++ = 0;
            L->tok[L->n++] = q;
            continue;
        }
        char *q = p;
        while (*p && !isspace((unsigned char)*p)) {
            if (*p == '=' && p[1] == '"') { /* key="quoted value" */
                char *w = p + 1, *r = p + 2;
                while (*r && *r != '"') *w++ = *r++;
                *w = 0;
                p = *r ? r + 1 : r;
                break;
            }
            p++;
        }
        if (*p) *p++ = 0;
        L->tok[L->n++] = q;
    }
}

static int parse_num(const char *s, float *out) {
    char *e;
    float v = strtof(s, &e);
    if (e == s) return 0;
    if (*e == 's' && !e[1]) e++;
    if (*e) return 0;
    *out = v;
    return 1;
}

static int parse_hex(const char *s, uint32_t *out) {
    if (*s == '#') s++;
    if (strlen(s) != 6) return 0;
    char *e;
    unsigned long v = strtoul(s, &e, 16);
    if (*e) return 0;
    *out = (uint32_t)v;
    return 1;
}

static vlayer *find_layer(b1u_vscene *v, const char *name) {
    for (int i = 0; i < v->nl; i++)
        if (!strcmp(v->L[i].name, name)) return &v->L[i];
    return NULL;
}

static int is_dir(const char *p) {
    struct stat st;
    return !stat(p, &st) && S_ISDIR(st.st_mode);
}

static int add_svg(b1u_vscene *v, const char *path, char *err, size_t errn) {
    char e2[200];
    b1u_svg *s = b1u_svg_load(path, e2, sizeof e2);
    if (!s) {
        snprintf(err, errn, "%s", e2);
        return -1;
    }
    if (vgrow((void **)&v->svg, &v->capsvg, v->nsvg + 1, sizeof(b1u_svg *))) {
        b1u_svg_free(s);
        snprintf(err, errn, "out of memory");
        return -1;
    }
    v->svg[v->nsvg++] = s;
    return 0;
}

static int cmp_cstr(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* a layer's SVGs: one file, or a directory (frames.txt with times and optionally a "fade s"
 * line, else every *.svg in name order, each shown for `hold` seconds) */
static int load_layer_svgs(b1u_vscene *v, vlayer *l, const char *path, char *err, size_t errn) {
    l->first = v->nsvg;
    l->count = 0;
    if (!is_dir(path)) {
        if (add_svg(v, path, err, errn)) return -1;
        l->count = 1;
        l->times = calloc(1, sizeof(float));
        return l->times ? 0 : -1;
    }
    char man[PATH_MAX + 16];
    snprintf(man, sizeof man, "%s/frames.txt", path);
    FILE *f = fopen(man, "r");
    int cap = 0;
    if (f) {
        char line[PATH_MAX + 64];
        while (fgets(line, sizeof line, f)) {
            float t;
            char name[PATH_MAX];
            if (!strncmp(line, "fade", 4) && (line[4] == ' ' || line[4] == '\t')) { /* how the drawings change: fade 0 cuts */
                if (sscanf(line + 4, "%f", &t) == 1 && t >= 0 && !l->fade_set) l->fade = t;
                continue;
            }
            if (line[0] == '#' || sscanf(line, "%f %4095s", &t, name) != 2) continue;
            char full[PATH_MAX * 2 + 2];
            snprintf(full, sizeof full, "%s/%s", path, name);
            if (add_svg(v, full, err, errn)) {
                fclose(f);
                return -1;
            }
            if (vgrow((void **)&l->times, &cap, l->count + 1, sizeof(float))) {
                fclose(f);
                return -1;
            }
            l->times[l->count++] = t;
        }
        fclose(f);
        if (l->count >= 2) l->span = l->times[l->count - 1] + (l->times[l->count - 1] - l->times[l->count - 2]);
        else if (l->count == 1) l->span = l->hold > 0 ? l->hold : 1;
    } else {
        DIR *d = opendir(path);
        if (!d) {
            snprintf(err, errn, "cannot open %s", path);
            return -1;
        }
        char **names = NULL;
        int nn = 0, nc = 0;
        struct dirent *de;
        while ((de = readdir(d))) {
            size_t L = strlen(de->d_name);
            if (L < 5 || strcasecmp(de->d_name + L - 4, ".svg")) continue;
            if (vgrow((void **)&names, &nc, nn + 1, sizeof(char *))) break;
            names[nn++] = strdup(de->d_name);
        }
        closedir(d);
        qsort(names, (size_t)nn, sizeof(char *), cmp_cstr);
        float hold = l->hold > 0 ? l->hold : 2.0f;
        int rc = 0;
        for (int i = 0; i < nn; i++) {
            char full[PATH_MAX * 2 + 2];
            snprintf(full, sizeof full, "%s/%s", path, names[i]);
            if (!rc && add_svg(v, full, err, errn)) rc = -1;
            if (!rc && vgrow((void **)&l->times, &cap, l->count + 1, sizeof(float))) rc = -1;
            if (!rc) l->times[l->count++] = hold * (float)i;
            free(names[i]);
        }
        free(names);
        if (rc) return -1;
        l->span = hold * (float)l->count;
    }
    if (!l->count) {
        snprintf(err, errn, "no SVGs in %s", path);
        return -1;
    }
    return 0;
}

static int set_layer_prop(vlayer *l, const char *k, const char *val, char *err, size_t errn) {
    float f;
    if (!strcmp(k, "fit")) {
        l->fit = !strcmp(val, "slice") ? FIT_SLICE : !strcmp(val, "fill") ? FIT_FILL : !strcmp(val, "meet") ? FIT_MEET : -1;
        if (l->fit < 0) {
            snprintf(err, errn, "fit=%s: use meet, slice or fill", val);
            return -1;
        }
        return 0;
    }
    if (!parse_num(val, &f)) {
        snprintf(err, errn, "%s=%s is not a number", k, val);
        return -1;
    }
    for (int p = 0; p < P_N; p++)
        if (!strcmp(k, prop_names[p])) {
            l->base[p] = f;
            return 0;
        }
    if (!strcmp(k, "depth")) l->depth = f;
    else if (!strcmp(k, "start")) l->start = f;
    else if (!strcmp(k, "end")) l->end = f;
    else if (!strcmp(k, "hold")) l->hold = f;
    else if (!strcmp(k, "fade")) l->fade = f, l->fade_set = 1;
    else if (!strcmp(k, "loop")) l->loop = f != 0;
    else if (!strcmp(k, "flip")) l->flip = f != 0;
    else {
        snprintf(err, errn, "unknown layer property %s", k);
        return -1;
    }
    return 0;
}

b1u_vscene *b1u_vscene_parse(const char *text, const char *base_dir, char *err, size_t errn) {
    if (err && errn) err[0] = 0;
    b1u_vscene *v = calloc(1, sizeof *v);
    if (!v) return NULL;
    v->w = 1280;
    v->h = 720;
    v->fps = 24;
    v->duration = -1;
    v->seed = 1;
    char *buf = strdup(text ? text : "");
    char *save = NULL, e2[256] = {0};
    int lineno = 0, rc = 0;
    for (char *ln = strtok_r(buf, "\n", &save); ln && !rc; ln = strtok_r(NULL, "\n", &save)) {
        lineno++;
        vline L;
        split(ln, &L);
        if (!L.n) continue;
        const char *c = L.tok[0];
        float f;
        if (!strcmp(c, "size") && L.n == 3) {
            v->w = atoi(L.tok[1]);
            v->h = atoi(L.tok[2]);
            if (v->w < 2 || v->h < 2 || v->w > 8192 || v->h > 8192) snprintf(e2, sizeof e2, "size %dx%d out of range", v->w, v->h), rc = -1;
        } else if (!strcmp(c, "fps") && L.n == 2 && parse_num(L.tok[1], &f) && f > 0 && f <= 240) {
            v->fps = f;
        } else if (!strcmp(c, "duration") && L.n == 2 && parse_num(L.tok[1], &f) && f > 0) {
            v->duration = f;
        } else if (!strcmp(c, "background") && L.n == 2) {
            if (!parse_hex(L.tok[1], &v->bg)) snprintf(e2, sizeof e2, "background expects #rrggbb"), rc = -1;
        } else if (!strcmp(c, "audio") && L.n >= 2) {
            snprintf(v->audio, sizeof v->audio, "%s", strcmp(L.tok[1], "none") ? L.tok[1] : "");
        } else if (!strcmp(c, "seed") && L.n == 2) {
            v->seed = strtoull(L.tok[1], NULL, 0);
        } else if (!strcmp(c, "layer") && L.n >= 3) {
            if (find_layer(v, L.tok[1])) {
                snprintf(e2, sizeof e2, "layer %s is defined twice", L.tok[1]);
                rc = -1;
                break;
            }
            if (vgrow((void **)&v->L, &v->capl, v->nl + 1, sizeof(vlayer))) {
                rc = -1;
                break;
            }
            vlayer *l = &v->L[v->nl];
            memset(l, 0, sizeof *l);
            snprintf(l->name, sizeof l->name, "%s", L.tok[1]);
            l->base[P_X] = l->base[P_Y] = 0.5f;
            l->base[P_SCALE] = l->base[P_OPACITY] = 1;
            l->depth = 1;
            l->end = -1;
            for (int i = 3; i < L.n && !rc; i++) {
                char *eq = strchr(L.tok[i], '=');
                if (!eq) {
                    snprintf(e2, sizeof e2, "expected name=value, got %s", L.tok[i]);
                    rc = -1;
                    break;
                }
                *eq = 0;
                rc = set_layer_prop(l, L.tok[i], eq + 1, e2, sizeof e2);
            }
            if (rc) break;
            char path[PATH_MAX];
            if (L.tok[2][0] == '/' || !base_dir || !*base_dir) snprintf(path, sizeof path, "%s", L.tok[2]);
            else snprintf(path, sizeof path, "%s/%s", base_dir, L.tok[2]);
            v->nl++;
            if (load_layer_svgs(v, l, path, e2, sizeof e2)) rc = -1;
        } else if (!strcmp(c, "key") && L.n >= 4) {
            vlayer *l = find_layer(v, L.tok[1]);
            if (!l || !parse_num(L.tok[2], &f)) {
                snprintf(e2, sizeof e2, l ? "key time %s is not a number" : "key for unknown layer %s", l ? L.tok[2] : L.tok[1]);
                rc = -1;
                break;
            }
            for (int i = 3; i < L.n && !rc; i++) {
                char *eq = strchr(L.tok[i], '=');
                float val;
                int p = -1;
                if (eq) {
                    *eq = 0;
                    for (int k = 0; k < P_N; k++)
                        if (!strcmp(L.tok[i], prop_names[k])) p = k;
                }
                if (p < 0 || !parse_num(eq + 1, &val)) {
                    snprintf(e2, sizeof e2, "key expects x= y= scale= rot= opacity=, got %s", L.tok[i]);
                    rc = -1;
                } else if (track_add(&l->tr[p], f, val)) {
                    rc = -1;
                }
            }
        } else if (!strcmp(c, "sway") && L.n >= 2) {
            vlayer *l = find_layer(v, L.tok[1]);
            if (!l) {
                snprintf(e2, sizeof e2, "sway for unknown layer %s", L.tok[1]);
                rc = -1;
                break;
            }
            l->sway_amp = 0.004f;
            l->sway_rate = 0.3f;
            for (int i = 2; i < L.n && !rc; i++) {
                char *eq = strchr(L.tok[i], '=');
                float val;
                if (!eq || !parse_num(eq + 1, &val)) {
                    snprintf(e2, sizeof e2, "sway expects amp= rate= rot= phase=, got %s", L.tok[i]);
                    rc = -1;
                    break;
                }
                *eq = 0;
                if (!strcmp(L.tok[i], "amp")) l->sway_amp = val;
                else if (!strcmp(L.tok[i], "rate")) l->sway_rate = val;
                else if (!strcmp(L.tok[i], "rot")) l->sway_rot = val;
                else if (!strcmp(L.tok[i], "phase")) l->sway_phase = val;
                else snprintf(e2, sizeof e2, "unknown sway property %s", L.tok[i]), rc = -1;
            }
        } else if (!strcmp(c, "camera") && L.n >= 3 && parse_num(L.tok[1], &f)) {
            for (int i = 2; i < L.n && !rc; i++) {
                char *eq = strchr(L.tok[i], '=');
                float val;
                int p = -1;
                if (eq) {
                    *eq = 0;
                    for (int k = 0; k < C_N; k++)
                        if (!strcmp(L.tok[i], cam_names[k])) p = k;
                }
                if (p < 0 || !parse_num(eq + 1, &val)) {
                    snprintf(e2, sizeof e2, "camera expects x= y= zoom= rot=, got %s", L.tok[i]);
                    rc = -1;
                } else if (track_add(&v->cam[p], f, val)) {
                    rc = -1;
                }
            }
        } else {
            snprintf(e2, sizeof e2, "cannot read \"%s\"", c);
            rc = -1;
        }
    }
    free(buf);
    if (!rc && !v->nl) snprintf(e2, sizeof e2, "the scene has no layers"), rc = -1;
    if (rc) {
        if (err) snprintf(err, errn, "scene line %d: %s", lineno, e2[0] ? e2 : "invalid");
        b1u_vscene_free(v);
        return NULL;
    }
    if (v->duration <= 0) { /* the last thing that moves, or 5 s */
        float d = 0;
        for (int c = 0; c < C_N; c++) d = fmaxf(d, track_end(&v->cam[c]));
        for (int i = 0; i < v->nl; i++) {
            const vlayer *l = &v->L[i];
            for (int p = 0; p < P_N; p++) d = fmaxf(d, track_end(&l->tr[p]));
            if (l->count > 1 && !l->loop) d = fmaxf(d, l->span);
            if (l->end > 0) d = fmaxf(d, l->end);
        }
        v->duration = d > 0 ? d : 5;
    }
    return v;
}

b1u_vscene *b1u_vscene_load(const char *path, char *err, size_t errn) {
    size_t n;
    uint8_t *d = b1u_read_file(path, &n);
    if (!d) {
        if (err) snprintf(err, errn, "cannot read %s", path);
        return NULL;
    }
    char *t = malloc(n + 1);
    memcpy(t, d, n);
    t[n] = 0;
    free(d);
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s", path);
    char *sl = strrchr(dir, '/');
    if (sl) *sl = 0;
    else snprintf(dir, sizeof dir, ".");
    b1u_vscene *v = b1u_vscene_parse(t, dir, err, errn);
    free(t);
    return v;
}

void b1u_vscene_free(b1u_vscene *v) {
    if (!v) return;
    for (int i = 0; i < v->nsvg; i++) b1u_svg_free(v->svg[i]);
    free(v->svg);
    for (int i = 0; i < v->nl; i++) {
        for (int p = 0; p < P_N; p++) free(v->L[i].tr[p].k);
        free(v->L[i].times);
    }
    free(v->L);
    for (int c = 0; c < C_N; c++) free(v->cam[c].k);
    free(v);
}

void b1u_vscene_stats(const b1u_vscene *v, b1u_vscene_info *info) {
    memset(info, 0, sizeof *info);
    if (!v) return;
    info->w = v->w;
    info->h = v->h;
    info->fps = v->fps;
    info->duration = v->duration;
    info->background = v->bg;
    info->layers = v->nl;
    info->svgs = v->nsvg;
    info->seed = v->seed;
    snprintf(info->audio, sizeof info->audio, "%s", v->audio);
    for (int i = 0; i < v->nsvg; i++) {
        b1u_svg_info si;
        b1u_svg_stats(v->svg[i], &si);
        info->shapes += si.shapes;
    }
}

/* ------------------------------------------------------------------ frames */

static void mat_set(float m[6], float a, float b, float c, float d, float e, float f) {
    m[0] = a;
    m[1] = b;
    m[2] = c;
    m[3] = d;
    m[4] = e;
    m[5] = f;
}

/* then: m = m followed by t */
static void then(float m[6], const float t[6]) { b1u_mat_mul(m, t, m); }

static void then_translate(float m[6], float x, float y) {
    float t[6];
    mat_set(t, 1, 0, 0, 1, x, y);
    then(m, t);
}

static void then_scale(float m[6], float sx, float sy) {
    float t[6];
    mat_set(t, sx, 0, 0, sy, 0, 0);
    then(m, t);
}

static void then_rotate(float m[6], float deg) {
    float r = deg * VS_PI / 180.0f, c = cosf(r), s = sinf(r), t[6];
    mat_set(t, c, s, -s, c, 0, 0);
    then(m, t);
}

/* which SVG of a layer shows at t, the next one and the cross-fade towards it */
static void pick(const vlayer *l, float t, int *a, int *b, float *mix) {
    *a = *b = l->first;
    *mix = 0;
    if (l->count <= 1) return;
    float lt = t - l->start;
    if (l->loop && l->span > 0) {
        lt = fmodf(lt, l->span);
        if (lt < 0) lt += l->span;
    }
    int i = 0;
    while (i + 1 < l->count && l->times[i + 1] <= lt) i++;
    *a = *b = l->first + i;
    int j = i + 1;
    float nt;
    if (j < l->count) nt = l->times[j];
    else if (l->loop) {
        j = 0;
        nt = l->span;
    } else return;
    if (l->fade > 0 && lt > nt - l->fade) {
        *b = l->first + j;
        *mix = (lt - (nt - l->fade)) / l->fade;
        if (*mix > 1) *mix = 1;
    }
}

/* the layer's matrix at t: fit into the frame, place, sway, then the camera by depth */
static void layer_matrix(const b1u_vscene *v, const vlayer *l, const b1u_svg *s, float t, int W, int H, float m[6], float *opacity) {
    float pr[P_N];
    for (int p = 0; p < P_N; p++) pr[p] = track_at(&l->tr[p], t, l->base[p]);
    float sw = 0, srot = 0;
    if (l->sway_amp != 0 || l->sway_rot != 0) {
        float ph = 2 * VS_PI * (l->sway_rate * t + l->sway_phase);
        sw = sinf(ph);
        srot = l->sway_rot * sinf(ph * 0.83f + 1.1f);
    }
    b1u_svg_info si;
    b1u_svg_stats(s, &si);
    float F[6];
    if (l->fit == FIT_FILL) {
        mat_set(F, (float)W / si.viewbox[2], 0, 0, (float)H / si.viewbox[3], 0, 0);
        F[4] = -si.viewbox[0] * F[0];
        F[5] = -si.viewbox[1] * F[3];
    } else {
        b1u_svg_fit(s, W, H, l->fit == FIT_SLICE, F);
    }
    memcpy(m, F, sizeof F);
    /* about the frame centre: flip, scale, rotate, then to (x, y) with the sway */
    then_translate(m, -0.5f * (float)W, -0.5f * (float)H);
    if (l->flip) then_scale(m, -1, 1);
    then_scale(m, pr[P_SCALE], pr[P_SCALE]);
    then_rotate(m, pr[P_ROT] + srot);
    then_translate(m, pr[P_X] * (float)W, pr[P_Y] * (float)H + l->sway_amp * (float)H * sw);
    /* the camera, scaled by depth: depth 1 moves with it, 0 stays put */
    float cz = track_at(&v->cam[C_ZOOM], t, 1), cx = track_at(&v->cam[C_X], t, 0), cy = track_at(&v->cam[C_Y], t, 0),
          cr = track_at(&v->cam[C_ROT], t, 0);
    float z = 1 + (cz - 1) * l->depth;
    if (z < 0.01f) z = 0.01f;
    then_translate(m, -0.5f * (float)W - cx * l->depth * (float)W, -0.5f * (float)H - cy * l->depth * (float)H);
    then_scale(m, z, z);
    then_rotate(m, -cr * l->depth);
    then_translate(m, 0.5f * (float)W, 0.5f * (float)H);
    *opacity = pr[P_OPACITY] < 0 ? 0 : pr[P_OPACITY] > 1 ? 1 : pr[P_OPACITY];
}

/* RGBA (straight alpha) over RGB with an opacity */
static void over_rgb(uint8_t *rgb, const uint8_t *rgba, size_t n, float op) {
    for (size_t i = 0; i < n; i++) {
        float a = (float)rgba[4 * i + 3] / 255.0f * op;
        if (a <= 0) continue;
        for (int c = 0; c < 3; c++) {
            float d = (float)rgb[3 * i + c], s = (float)rgba[4 * i + c];
            float r = d + (s - d) * a;
            rgb[3 * i + c] = (uint8_t)(r < 0 ? 0 : r > 255 ? 255 : (int)(r + 0.5f));
        }
    }
}

/* b = a (1 - mix) + b mix, premultiplied, in b */
static void mix_rgba(const uint8_t *a, uint8_t *b, size_t n, float mix) {
    for (size_t i = 0; i < n; i++) {
        float aa = a[4 * i + 3] / 255.0f, ba = b[4 * i + 3] / 255.0f, oa = aa * (1 - mix) + ba * mix;
        for (int c = 0; c < 3; c++) {
            float p = a[4 * i + c] * aa * (1 - mix) + b[4 * i + c] * ba * mix;
            float r = oa > 0 ? p / oa : 0;
            b[4 * i + c] = (uint8_t)(r > 255 ? 255 : (int)(r + 0.5f));
        }
        b[4 * i + 3] = (uint8_t)(oa * 255.0f + 0.5f);
    }
}

int b1u_vscene_render(const b1u_vscene *v, float t, uint8_t *rgb, int w, int h) {
    if (!v || !rgb || w < 1 || h < 1) return -1;
    size_t n = (size_t)w * (size_t)h;
    for (size_t i = 0; i < n; i++) {
        rgb[3 * i] = (uint8_t)(v->bg >> 16);
        rgb[3 * i + 1] = (uint8_t)(v->bg >> 8);
        rgb[3 * i + 2] = (uint8_t)v->bg;
    }
    uint8_t *la = NULL, *lb = NULL;
    int rc = 0;
    for (int i = 0; i < v->nl && !rc; i++) {
        const vlayer *l = &v->L[i];
        if (t < l->start || (l->end > 0 && t >= l->end)) continue;
        int a, b;
        float mix, op, m[6];
        pick(l, t, &a, &b, &mix);
        layer_matrix(v, l, v->svg[a], t, w, h, m, &op);
        if (op <= 0) continue;
        if (op >= 1 && mix <= 0) { /* straight onto the frame */
            rc = b1u_svg_render(v->svg[a], rgb, w, h, m, 1);
            continue;
        }
        if (!la) {
            la = malloc(n * 4);
            lb = malloc(n * 4);
            if (!la || !lb) {
                rc = -1;
                break;
            }
        }
        memset(la, 0, n * 4);
        rc = b1u_svg_render_rgba(v->svg[a], la, w, h, m, 1);
        if (mix > 0) {
            float mb[6], ob;
            layer_matrix(v, l, v->svg[b], t, w, h, mb, &ob);
            memset(lb, 0, n * 4);
            rc |= b1u_svg_render_rgba(v->svg[b], lb, w, h, mb, 1);
            mix_rgba(la, lb, n, mix);
            over_rgb(rgb, lb, n, op);
        } else {
            over_rgb(rgb, la, n, op);
        }
    }
    free(la);
    free(lb);
    return rc;
}

/* ------------------------------------------------------------------ export */

int b1u_vscene_export(const b1u_vscene *v, const char *path, int fmt, int w, int h, float fps, float duration, int with_audio,
                      b1u_vscene_progress cb, void *user, char *err, size_t errn) {
    if (!v || !path) return -1;
    if (w <= 0) w = v->w;
    if (h <= 0) h = v->h;
    if (fps <= 0) fps = v->fps;
    if (duration <= 0) duration = v->duration;
    if ((fmt == B1U_FMT_AVI || fmt == B1U_FMT_Y4M) && ((w & 1) || (h & 1))) { /* 4:2:0 wants even sizes */
        w &= ~1;
        h &= ~1;
    }
    int nframes = b1u_video_frames(duration, fps);
    uint8_t *rgb = malloc((size_t)w * h * 3);
    if (!rgb) return -1;
    b1u_audio au = {0};
    int has_audio = 0;
    if (with_audio && fmt == B1U_FMT_AVI && v->audio[0]) {
        b1u_scene *sc = calloc(1, sizeof *sc);
        if (sc) {
            b1u_scene_from_prompt(sc, v->audio, v->seed);
            b1u_scene_finalize(sc);
            if (b1u_audio_render(sc, duration, 44100, &au) == 0) has_audio = 1;
            free(sc);
        }
    }
    b1u_avi *avi = NULL;
    b1u_y4m *y4m = NULL;
    b1u_gif *gif = NULL;
    b1u_buf gifbuf;
    b1u_buf_init(&gifbuf);
    int rc = 0;
    if (fmt == B1U_FMT_AVI) {
        avi = b1u_avi_open(path, w, h, (int)(fps + 0.5f), has_audio ? au.rate : 0, has_audio ? au.channels : 0);
        if (!avi) snprintf(err, errn, "cannot open %s", path), rc = -1;
    } else if (fmt == B1U_FMT_Y4M) {
        y4m = b1u_y4m_open(path, w, h, (int)(fps + 0.5f));
        if (!y4m) snprintf(err, errn, "cannot open %s", path), rc = -1;
    } else if (fmt == B1U_FMT_GIF) {
        gif = b1u_gif_begin(&gifbuf, w, h, 1);
    }
    size_t audio_pos = 0;
    for (int fr = 0; fr < nframes && rc == 0; fr++) {
        float t = b1u_video_time(fr, fps);
        double t0 = b1u_now_ms();
        if (b1u_vscene_render(v, t, rgb, w, h)) {
            snprintf(err, errn, "frame %d did not render", fr);
            rc = -1;
            break;
        }
        if (avi) {
            b1u_buf j;
            b1u_buf_init(&j);
            b1u_jpeg_encode(rgb, w, h, 90, &j);
            b1u_avi_video(avi, j.data, j.len);
            b1u_buf_free(&j);
            if (has_audio) {
                size_t end = (size_t)((double)(fr + 1) / fps * au.rate);
                if (end > au.frames) end = au.frames;
                if (end > audio_pos) {
                    b1u_avi_audio(avi, au.pcm + audio_pos * (size_t)au.channels, end - audio_pos);
                    audio_pos = end;
                }
            }
        } else if (y4m) {
            b1u_y4m_frame(y4m, rgb);
        } else if (gif) {
            long e0 = lround(100.0 * fr / fps), e1 = lround(100.0 * (fr + 1) / fps);
            b1u_gif_frame(gif, rgb, (int)(e1 - e0 > 1 ? e1 - e0 : 1));
        } else {
            char fn[PATH_MAX + 16];
            snprintf(fn, sizeof fn, "%s_%05d.png", path, fr);
            b1u_buf png;
            b1u_buf_init(&png);
            b1u_png_encode(rgb, w, h, 3, 4, NULL, 0, &png);
            if (b1u_write_file(fn, png.data, png.len)) snprintf(err, errn, "cannot write %s", fn), rc = -1;
            b1u_buf_free(&png);
        }
        if (cb) cb(user, fr, nframes, b1u_now_ms() - t0);
    }
    if (avi) b1u_avi_close(avi);
    if (y4m) b1u_y4m_close(y4m);
    if (gif) {
        b1u_gif_end(gif);
        if (rc == 0 && b1u_write_file(path, gifbuf.data, gifbuf.len)) snprintf(err, errn, "cannot write %s", path), rc = -1;
    }
    b1u_buf_free(&gifbuf);
    if (has_audio) b1u_audio_free(&au);
    free(rgb);
    return rc;
}
