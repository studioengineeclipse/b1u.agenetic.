/*
 * In-betweens by carrying (carried.h).
 */
#include "carried.h"
#include "alike.h"
#include "b1u/carry.h"
#include "b1u/core.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { LARGE = 2656 }; /* about how wide (or high) the keys are drawn: what the motion network and the tracer do best with */

/* pixels to a unit of a w x h drawing, with an even number of pixels each way: whole ones, or for a large ink drawing halves */
static double zoom_for(double w, double h, int inked, double large) {
    double side = w > h ? w : h, best = 0, off = 1e30;
    for (int k = 1; k <= 64; k++) {
        double z = 0.5 * k, W = w * z, H = h * z, d = fabs(side * z - large);
        if ((k & 1 && (z > 2 || !inked)) || W < 32 || H < 32 || d >= off) continue;
        if (fabs(W / 2 - floor(W / 2 + 0.5)) > 1e-4 || fabs(H / 2 - floor(H / 2 + 0.5)) > 1e-4) continue;
        best = z, off = d;
    }
    return best > 0 && (off <= 0.5 * large || !inked) ? best : large / side;
}

char *carried_trace(const uint8_t *px, int W, int H, double z, int inked, const char *note, int threads, size_t *len) {
    b1u_ntrace_opts o;
    b1u_ntrace_defaults(&o);
    o.enlarge = 0, o.threads = threads, o.mode = inked ? B1U_NTRACE_INK : B1U_NTRACE_LINE, o.zoom = (float)z;
    uint8_t *small = NULL;
    int w = W, h = H, g = inked ? 1 : (int)(z + 0.5);
    if (g > 1) { /* line art is traced at its own size */
        w = W / g, h = H / g;
        small = malloc(4 * (size_t)w * (size_t)h);
        if (!small) return NULL;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                for (int c = 0; c < 4; c++) {
                    int s = 0;
                    for (int j = 0; j < g; j++)
                        for (int k = 0; k < g; k++) s += px[4 * ((size_t)(y * g + j) * (size_t)W + (size_t)(x * g + k)) + (size_t)c];
                    small[4 * ((size_t)y * (size_t)w + (size_t)x) + (size_t)c] = (uint8_t)((s + g * g / 2) / (g * g));
                }
        px = small;
    }
    size_t tn = 0;
    char *t = b1u_ntrace(px, w, h, &o, &tn, NULL);
    free(small);
    if (!t) return NULL;
    const char *line = strchr(t, '\n');
    size_t at = line ? (size_t)(line - t) + 1 : 0, nn = strlen(note), n = tn + nn + 16;
    char *s = malloc(n);
    if (s) {
        memcpy(s, t, at);
        int k = nn ? snprintf(s + at, n - at, "<!-- %s -->\n", note) : 0;
        memcpy(s + at + k, t + at, tn - at);
        *len = tn + (size_t)k, s[*len] = 0;
    }
    free(t);
    return s;
}

typedef struct {
    int W, H, inked;
    double z;
    uint8_t **px;
    carried *f;
} trace_job;

static void trace_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    const trace_job *J = ctx;
    for (int i = lo; i < hi; i++) J->f[i].svg = carried_trace(J->px[i], J->W, J->H, J->z, J->inked, J->f[i].note, 1, &J->f[i].len);
}

double carried_size(const b1u_svg *s, int inked, int size, int *W, int *H) {
    b1u_svg_info in;
    b1u_svg_stats(s, &in);
    double w = in.viewbox[2], h = in.viewbox[3], z;
    if (!(w > 0 && h > 0)) return 0;
    z = zoom_for(w, h, inked, size > 0 ? size : LARGE), *W = 2 * (int)ceil(w * z / 2 - 1e-4), *H = 2 * (int)ceil(h * z / 2 - 1e-4);
    return z;
}

/* ---- the other drawings of the shot */

enum { ASIDE = 16 }; /* so many keys on either side are looked at: longer ago, the ground may have been another */

int carried_shot_open(carried_shot *s, const char *const *text, const size_t *len, int n, int inked, int size) {
    char err[200];
    int W = 0, H = 0;
    *s = (carried_shot){.text = text, .len = len, .n = n};
    if (n < 3) return 0;
    b1u_svg *first = b1u_svg_parse(text[0], len[0], err, sizeof err);
    if (first && carried_size(first, inked, size, &W, &H) > 0) s->px = calloc((size_t)n, sizeof *s->px);
    b1u_svg_free(first);
    s->w = W / 2, s->h = H / 2;
    return s->px != NULL;
}

void carried_shot_close(carried_shot *s) {
    for (int i = 0; s->px && i < s->n; i++) free(s->px[i]);
    free(s->px), s->px = NULL;
}

uint8_t *carried_small(const char *svg, size_t len, int w, int h) {
    char err[200];
    float mat[6];
    size_t n = (size_t)w * (size_t)h;
    b1u_svg *g = b1u_svg_parse(svg, len, err, sizeof err);
    uint8_t *p = g ? calloc(4, n) : NULL, *q = p ? malloc(3 * n) : NULL;
    if (q) {
        b1u_svg_fit(g, w, h, 0, mat), b1u_svg_render_rgba(g, p, w, h, mat, 1);
        for (size_t c = 0; c < 3; c++)
            for (size_t j = 0; j < n; j++) q[c * n + j] = (uint8_t)((p[4 * j + c] * p[4 * j + 3] + 255 * (255 - p[4 * j + 3]) + 127) / 255);
    }
    free(p), b1u_svg_free(g);
    return q;
}

typedef struct {
    carried_shot *s;
    int from, to, k; /* the drawings looked at, and the first of the two */
    uint8_t *out[2];
} seen_job;

static void small_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    const seen_job *J = ctx;
    carried_shot *s = J->s;
    for (int i = J->from + lo; i < J->from + hi; i++)
        if (!s->px[i]) s->px[i] = carried_small(s->text[i], s->len[i], s->w, s->h);
}

/* how many of the others look as each of the two does */
static void seen_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    const seen_job *J = ctx;
    const carried_shot *s = J->s;
    int w = s->w, h = s->h, others = J->to - J->from;
    size_t n = (size_t)w * (size_t)h;
    uint8_t *ok = malloc(n), *sum = malloc(n), *room = malloc(ALIKE_ROOM(w, h));
    for (int side = lo; side < hi; side++) {
        memset(J->out[side], 0, n);
        if (!ok || !sum || !room) continue;
        memset(sum, 0, n);
        for (int j = J->from; j <= J->to; j++) {
            if (j == J->k + side) continue;
            rows_alike(s->px[J->k + side], s->px[j], w, h, 1, ok, room);
            for (size_t p = 0; p < n; p++) sum[p] = (uint8_t)(sum[p] + ok[p]);
        }
        for (size_t p = 0; p < n; p++) J->out[side][p] = (uint8_t)((sum[p] * 255 + others / 2) / others);
    }
    free(ok), free(sum), free(room);
}

/* tells the carrying which places of keys k and k + 1 other drawings have as well */
static int shot_seen(carried_shot *s, int k, b1u_carry *c, int threads) {
    seen_job J = {.s = s, .k = k, .from = k + 1 < ASIDE ? 0 : k + 1 - ASIDE, .to = k + ASIDE < s->n ? k + ASIDE : s->n - 1};
    size_t n = (size_t)s->w * (size_t)s->h;
    int bad = 0;
    for (int i = 0; i < s->n; i++)
        if (i < J.from || i > J.to) free(s->px[i]), s->px[i] = NULL;
    rows_share(threads, NULL, small_rows, &J, J.to - J.from + 1);
    for (int i = J.from; i <= J.to; i++) bad |= !s->px[i];
    for (int i = 0; i < 2; i++) J.out[i] = bad ? NULL : malloc(n), bad |= !J.out[i];
    if (!bad) rows_share(threads, NULL, seen_rows, &J, 2), bad = b1u_carry_seen(c, J.out[0], J.out[1], J.to - J.from);
    free(J.out[0]), free(J.out[1]);
    return bad ? -1 : 0;
}

int carried_go(const b1u_flow_net *m, const char *a, size_t na, const char *b, size_t nb, int inked, int size, carried_shot *shot, int k0, carried *f, int n,
               int threads, char *err, size_t errn) {
    const char *text[2] = {a, b};
    size_t tn[2] = {na, nb};
    uint8_t *key[2] = {NULL, NULL}, *px[ROWS_MOST] = {NULL};
    b1u_carry *c = NULL;
    trace_job J = {.inked = inked, .px = px};
    int rc = -1;
    if (threads <= 0) threads = b1u_cpu_count();
    if (threads > ROWS_MOST) threads = ROWS_MOST;
    for (int i = 0; i < n; i++) f[i].svg = NULL, f[i].len = 0;
    for (int k = 0; k < 2; k++) {
        b1u_svg *s = b1u_svg_parse(text[k], tn[k], err, errn);
        if (!s) goto done;
        if (!k && (J.z = carried_size(s, inked, size, &J.W, &J.H)) <= 0) {
            snprintf(err, errn, "the drawing has no size");
            b1u_svg_free(s);
            goto done;
        }
        float mat[6];
        key[k] = calloc(4 * (size_t)J.W, (size_t)J.H);
        if (key[k]) b1u_svg_fit(s, J.W, J.H, 0, mat), b1u_svg_render_rgba(s, key[k], J.W, J.H, mat, 1);
        b1u_svg_free(s);
        if (!key[k]) goto done;
    }
    c = b1u_carry_start(m, key[0], key[1], J.W, J.H, threads);
    if (!c || (shot && shot->px && 2 * shot->w == J.W && 2 * shot->h == J.H && shot_seen(shot, k0, c, threads))) goto done;
    int most = threads < n ? threads : n;
    for (int i = 0; i < most; i++)
        if (!(px[i] = malloc(4 * (size_t)J.W * (size_t)J.H))) goto done;
    for (int i = 0; i < n; i += most) {
        int k = n - i < most ? n - i : most;
        for (int j = 0; j < k; j++)
            if (b1u_carry_at(c, f[i + j].u, px[j])) goto done;
        J.f = f + i;
        rows_share(threads, NULL, trace_rows, &J, k);
        for (int j = 0; j < k; j++)
            if (!f[i + j].svg) goto done;
    }
    rc = 0;
done:
    if (rc) {
        if (err && errn && !err[0]) snprintf(err, errn, "out of memory");
        for (int i = 0; i < n; i++) free(f[i].svg), f[i].svg = NULL;
    }
    b1u_carry_end(c);
    free(key[0]), free(key[1]);
    for (int i = 0; i < threads; i++) free(px[i]);
    return rc;
}
