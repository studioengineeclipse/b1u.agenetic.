/*
 * In-betweens by carrying (carried.h).
 */
#include "carried.h"
#include "../core/rows.h"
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

typedef struct {
    int W, H, inked;
    double z;
    uint8_t **px;
    carried *f;
} trace_job;

/* the drawing of a picture, with its note */
static void trace_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    const trace_job *J = ctx;
    for (int i = lo; i < hi; i++) {
        b1u_ntrace_opts o;
        b1u_ntrace_defaults(&o);
        o.enlarge = 0, o.threads = 1, o.mode = J->inked ? B1U_NTRACE_INK : B1U_NTRACE_LINE, o.zoom = (float)J->z;
        uint8_t *px = J->px[i], *small = NULL;
        int w = J->W, h = J->H, g = J->inked ? 1 : (int)(J->z + 0.5);
        if (g > 1) { /* line art is traced at its own size */
            w = J->W / g, h = J->H / g;
            small = malloc(4 * (size_t)w * (size_t)h);
            if (!small) continue;
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++)
                    for (int c = 0; c < 4; c++) {
                        int s = 0;
                        for (int j = 0; j < g; j++)
                            for (int k = 0; k < g; k++) s += px[4 * ((size_t)(y * g + j) * (size_t)J->W + (size_t)(x * g + k)) + (size_t)c];
                        small[4 * ((size_t)y * (size_t)w + (size_t)x) + (size_t)c] = (uint8_t)((s + g * g / 2) / (g * g));
                    }
            px = small;
        }
        size_t len = 0;
        char *t = b1u_ntrace(px, w, h, &o, &len, NULL);
        free(small);
        if (!t) continue;
        const char *line = strchr(t, '\n');
        size_t at = line ? (size_t)(line - t) + 1 : 0, nn = strlen(J->f[i].note), n = len + nn + 16;
        char *s = malloc(n);
        if (s) {
            memcpy(s, t, at);
            int k = nn ? snprintf(s + at, n - at, "<!-- %s -->\n", J->f[i].note) : 0;
            memcpy(s + at + k, t + at, len - at);
            J->f[i].svg = s, J->f[i].len = len + (size_t)k, s[J->f[i].len] = 0;
        }
        free(t);
    }
}

int carried_go(const b1u_flow_net *m, const char *a, size_t na, const char *b, size_t nb, int inked, int size, carried *f, int n, int threads,
               char *err, size_t errn) {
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
        if (!k) {
            b1u_svg_info in;
            b1u_svg_stats(s, &in);
            double w = in.viewbox[2], h = in.viewbox[3];
            if (!(w > 0 && h > 0)) {
                snprintf(err, errn, "the drawing has no size");
                b1u_svg_free(s);
                goto done;
            }
            J.z = zoom_for(w, h, inked, size > 0 ? size : LARGE), J.W = 2 * (int)ceil(w * J.z / 2 - 1e-4), J.H = 2 * (int)ceil(h * J.z / 2 - 1e-4);
        }
        float mat[6];
        key[k] = calloc(4 * (size_t)J.W, (size_t)J.H);
        if (key[k]) b1u_svg_fit(s, J.W, J.H, 0, mat), b1u_svg_render_rgba(s, key[k], J.W, J.H, mat, 1);
        b1u_svg_free(s);
        if (!key[k]) goto done;
    }
    c = b1u_carry_start(m, key[0], key[1], J.W, J.H, threads);
    if (!c) goto done;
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
