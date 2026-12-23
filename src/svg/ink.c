/*
 * B1U ink tracer: drawn frames (inked line art, cel-painted anime) into SVG the way a clean-up
 * artist inks them (docs/VECTOR.md).
 *
 * The picture is worked on a grid that is about as fine for a small frame as for an HD one: a small
 * one is enlarged up to four times by the anime network of b1u/enlarge.h (or smoothly, without it),
 * so that a hair line a pixel and a half wide is six samples of clean black. Ink is what is darker than half way between a thin dark place and what
 * lies beside it, and what is as dark as the lines' own ink. Its thick parts are solid blacks. The
 * rest is thinned to centre lines and read as a net: arcs between the places where lines meet, end
 * or run into a solid. Spurs are cut, arcs that carry on into each other where lines cross are one
 * stroke, and every bit of ink goes to the stroke whose centre line is nearest through the ink.
 *
 * Out go, from the back: the colour areas, flat or shaded, which run on under the middle of the
 * lines so that no gap shows beside one; the solid blacks with what is drawn on them; and each
 * stroke, as its own ink's outline in its own colour. A stroke also carries its middle line
 * (data-mid) and its widths at even steps along it (data-width), for the in-betweener.
 *
 * Deterministic: only + - * / and sqrt, sorts with fixed tie-breaks; the same picture gives the
 * same SVG bytes on every machine and with any number of threads.
 */
#include "b1u/enlarge.h"
#include "nt.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* what is worked on: a fine grid of W x H samples. Lengths in it go by the drawing's own unit, a pixel
 * of a picture 576 wide, for the same drawing has lines three times as many pixels wide in HD. */
typedef struct {
    const labtab *T;
    int W, H;
    double s, u; /* samples to a pixel of the picture; to the unit */
    size_t n;
    uint8_t *F;   /* its colours, 3 to a sample */
    float *V;     /* lightness (L*), blurred by a third of a unit */
    float *E;     /* how much lighter than the ink's edge a sample is: under 0 in the ink */
    float *r;     /* how deep in the ink a sample lies: samples to the nearest that is none */
    uint8_t *m;   /* ink */
    uint8_t *sol; /* solid blacks */
    int *lab;     /* whose ink: -1 none, 0 the solids', i + 1 stroke i's */
    int *soft;    /* how many groups of areas with soft borders there are so far, and how many blurs in them; NULL: they are drawn as edges */
} sheet;

/* ---------------------------------------------------------------- the fine grid */

/* a plane to s times its size, bicubic (Catmull-Rom): sample k of the fine grid sits at
 * (k + 0.5) / s - 0.5 of the picture's pixels */
static void upsample(const float *a, int w, int h, int s, float *out) {
    int W = w * s, base[4];
    float wt[4][4];
    for (int p = 0; p < s; p++) {
        double f = (p + 0.5) / s - 0.5, t;
        base[p] = f < 0 ? -1 : 0;
        t = f - base[p];
        wt[p][0] = (float)(((-0.5 * t + 1) * t - 0.5) * t);
        wt[p][1] = (float)((1.5 * t - 2.5) * t * t + 1);
        wt[p][2] = (float)(((-1.5 * t + 2) * t + 0.5) * t);
        wt[p][3] = (float)((0.5 * t - 0.5) * t * t);
    }
    float *row = malloc(sizeof(float) * (size_t)W * h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            for (int p = 0; p < s; p++) {
                float v = 0;
                for (int k = 0; k < 4; k++) {
                    int xx = x + base[p] - 1 + k;
                    v += wt[p][k] * a[(size_t)y * w + (xx < 0 ? 0 : xx >= w ? w - 1 : xx)];
                }
                row[(size_t)y * W + x * s + p] = v;
            }
    for (int y = 0; y < h; y++)
        for (int p = 0; p < s; p++) {
            const float *q[4];
            for (int k = 0; k < 4; k++) {
                int yy = y + base[p] - 1 + k;
                q[k] = row + (size_t)(yy < 0 ? 0 : yy >= h ? h - 1 : yy) * W;
            }
            float *d = out + (size_t)(y * s + p) * W;
            for (int x = 0; x < W; x++) d[x] = wt[p][0] * q[0][x] + wt[p][1] * q[1][x] + wt[p][2] * q[2][x] + wt[p][3] * q[3][x];
        }
    free(row);
}

/* the picture on the grid: enlarged by the network, else smoothly; as it is; or, a large one, each
 * sample the mean of a square of it. Says whether by the network. */
static int enlarge_to(sheet *S, const uint8_t *rgb, int w, int h, const b1u_ntrace_opts *o) {
    int s = (int)S->s, W = S->W, H = S->H, Z = B1U_ENLARGE_SCALE;
    if (s <= 1) {
        int g = (int)(1 / S->s);
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                int n = 0, v[3] = {0, 0, 0};
                for (int yy = y * g; yy < y * g + g && yy < h; yy++)
                    for (int xx = x * g; xx < x * g + g && xx < w; xx++, n++)
                        for (int c = 0; c < 3; c++) v[c] += rgb[3 * ((size_t)yy * w + xx) + c];
                for (int c = 0; c < 3; c++) S->F[3 * ((size_t)y * W + x) + c] = (uint8_t)((v[c] + n / 2) / n);
            }
        return 0;
    }
    b1u_enlarger *net = o->enlarge ? b1u_enlarger_open(NULL, NULL, 0) : NULL;
    uint8_t *px = net ? malloc((size_t)w * h * 4) : NULL, *big = NULL;
    if (px) {
        for (size_t i = 0; i < (size_t)w * h; i++) px[4 * i] = rgb[3 * i], px[4 * i + 1] = rgb[3 * i + 1], px[4 * i + 2] = rgb[3 * i + 2], px[4 * i + 3] = 255;
        if (b1u_enlarge(net, px, w, h, o->threads, &big)) big = NULL;
    }
    free(px), b1u_enlarger_close(net);
    if (big) {
        int g = Z / s, a = g * g;
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
                for (int c = 0; c < 3; c++) {
                    int v = 0;
                    for (int dy = 0; dy < g; dy++)
                        for (int dx = 0; dx < g; dx++) v += big[4 * ((size_t)(y * g + dy) * (w * Z) + x * g + dx) + c];
                    S->F[3 * ((size_t)y * W + x) + c] = (uint8_t)((v + a / 2) / a);
                }
        free(big);
        return 1;
    }
    float *a = malloc(sizeof(float) * (size_t)w * h), *b = malloc(sizeof(float) * S->n);
    for (int c = 0; c < 3; c++) {
        for (size_t i = 0; i < (size_t)w * h; i++) a[i] = rgb[3 * i + c];
        upsample(a, w, h, s, b);
        for (size_t i = 0; i < S->n; i++) S->F[3 * i + c] = b[i] < 0 ? 0 : b[i] > 254.5f ? 255 : (uint8_t)(b[i] + 0.5f);
    }
    free(a), free(b);
    return 0;
}

/* Gaussian blur of scale sg samples, in place; edges repeat */
void blur(float *a, int W, int H, double sg, float *tmp) {
    int R = (int)(3 * sg + 0.999);
    if (R < 1) return;
    float *k = malloc(sizeof(float) * (size_t)(R + 1)), *pad = malloc(sizeof(float) * (size_t)(W + 2 * R));
    double sum = 0;
    for (int i = 0; i <= R; i++) sum += (i ? 2 : 1) * nt_exp(-0.5 * i * i / (sg * sg));
    for (int i = 0; i <= R; i++) k[i] = (float)(nt_exp(-0.5 * i * i / (sg * sg)) / sum);
    for (int y = 0; y < H; y++) {
        const float *src = a + (size_t)y * W;
        float *d = tmp + (size_t)y * W;
        for (int x = 0; x < R; x++) pad[x] = src[0], pad[W + R + x] = src[W - 1];
        memcpy(pad + R, src, sizeof(float) * (size_t)W);
        for (int x = 0; x < W; x++) d[x] = k[0] * pad[x + R];
        for (int i = 1; i <= R; i++)
            for (int x = 0; x < W; x++) d[x] += k[i] * (pad[x + R - i] + pad[x + R + i]);
    }
    for (int y = 0; y < H; y++) {
        float *d = a + (size_t)y * W;
        const float *c = tmp + (size_t)y * W;
        for (int x = 0; x < W; x++) d[x] = k[0] * c[x];
        for (int i = 1; i <= R; i++) {
            const float *u = tmp + (size_t)(y - i < 0 ? 0 : y - i) * W, *v = tmp + (size_t)(y + i >= H ? H - 1 : y + i) * W;
            for (int x = 0; x < W; x++) d[x] += k[i] * (u[x] + v[x]);
        }
    }
    free(k), free(pad);
}

/* the least (sign -1) or the greatest (sign 1) value within R samples across and down */
static void extreme(const float *a, int W, int H, int R, int sign, float *out, float *tmp) {
    float *pad = malloc(sizeof(float) * (size_t)(W + 2 * R)), g = (float)sign;
    for (int y = 0; y < H; y++) {
        const float *src = a + (size_t)y * W;
        float *d = tmp + (size_t)y * W;
        for (int x = 0; x < R; x++) pad[x] = g * src[0], pad[W + R + x] = g * src[W - 1];
        for (int x = 0; x < W; x++) pad[R + x] = d[x] = g * src[x];
        for (int i = 0; i <= 2 * R; i++) {
            const float *q = pad + i;
            for (int x = 0; x < W; x++) d[x] = q[x] > d[x] ? q[x] : d[x];
        }
    }
    for (int y = 0; y < H; y++) {
        float *d = out + (size_t)y * W;
        memcpy(d, tmp + (size_t)y * W, sizeof(float) * (size_t)W);
        for (int yy = y - R < 0 ? 0 : y - R; yy <= y + R && yy < H; yy++) {
            const float *q = tmp + (size_t)yy * W;
            for (int x = 0; x < W; x++) d[x] = q[x] > d[x] ? q[x] : d[x];
        }
        for (int x = 0; x < W; x++) d[x] *= g;
    }
    free(pad);
}

/* the parabola f[q] + (x - q)^2 onto the lower envelope of those before it (Felzenszwalb and
 * Huttenlocher): v, z: which are on it and from where each is the least; k: the last of them */
static int envelope(const double *f, int *v, double *z, int k, int q) {
    double s = -1e300;
    while (k >= 0) {
        int p = v[k];
        s = ((f[q] + (double)q * q) - (f[p] + (double)p * p)) / (2.0 * (q - p));
        if (s > z[k]) break;
        k--;
    }
    v[++k] = q, z[k] = k ? s : -1e300;
    return k;
}

/* squared distances (exact) to the nearest sample where m is not on */
void distances(const uint8_t *m, int on, int W, int H, float *d2) {
    const float FAR = 1e12f;
    double *f = malloc(sizeof(double) * (size_t)W), *z = malloc(sizeof(double) * (size_t)(W + 1));
    int *v = malloc(sizeof(int) * (size_t)W);
    for (int y = 0; y < H; y++) /* up and down first */
        for (int x = 0; x < W; x++) {
            size_t i = (size_t)y * W + x;
            d2[i] = (m[i] != 0) != on ? 0 : y ? d2[i - (size_t)W] + 1 : FAR;
        }
    for (int y = H - 2; y >= 0; y--)
        for (int x = 0; x < W; x++) {
            size_t i = (size_t)y * W + x;
            if (d2[i + (size_t)W] + 1 < d2[i]) d2[i] = d2[i + (size_t)W] + 1;
        }
    for (int y = 0; y < H; y++) {
        float *row = d2 + (size_t)y * W;
        int k = -1;
        for (int q = 0; q < W; q++)
            if (row[q] < 1e6f) f[q] = (double)row[q] * row[q], k = envelope(f, v, z, k, q);
        for (int q = 0, j = 0; q < W; q++) {
            while (j < k && z[j + 1] < q) j++;
            row[q] = k < 0 ? FAR : (float)((double)(q - v[j]) * (q - v[j]) + f[v[j]]);
        }
    }
    free(f), free(z), free(v);
}

/* for each sample the nearest one where has is on (exact; of two in a column the upper), or -1 */
void nearest(const uint8_t *has, int W, int H, int *at) {
    double *f = malloc(sizeof(double) * (size_t)W), *z = malloc(sizeof(double) * (size_t)(W + 1));
    int *v = malloc(sizeof(int) * (size_t)W), *ry = malloc(sizeof(int) * (size_t)W);
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            size_t i = (size_t)y * W + x;
            at[i] = has[i] ? y : y ? at[i - (size_t)W] : -1;
        }
    for (int y = H - 2; y >= 0; y--)
        for (int x = 0; x < W; x++) {
            size_t i = (size_t)y * W + x;
            int b = at[i + (size_t)W];
            if (b > y && (at[i] < 0 || b - y < y - at[i])) at[i] = b;
        }
    for (int y = 0; y < H; y++) {
        int *row = at + (size_t)y * W, k = -1;
        for (int q = 0; q < W; q++) {
            ry[q] = row[q];
            if (ry[q] >= 0) f[q] = (double)(y - ry[q]) * (y - ry[q]), k = envelope(f, v, z, k, q);
        }
        for (int q = 0, j = 0; q < W; q++) {
            while (j < k && z[j + 1] < q) j++;
            row[q] = k < 0 ? -1 : ry[v[j]] * W + v[j];
        }
    }
    free(f), free(z), free(v), free(ry);
}

/* ---------------------------------------------------------------- what is ink */

/* how light the drawing's ink is: a fifth of its thin lines' darkest places are darker (lo: the
 * darkest within a unit). A picture with next to no lines: its darkest fiftieth. */
static float ink_lightness(const sheet *S, const float *C, const float *lo, float cmin) {
    int hist[256] = {0}, all[256] = {0};
    size_t tot = 0, acc = 0;
    for (size_t i = 0; i < S->n; i++) {
        float V = S->V[i];
        int b = V < 0 ? 0 : V >= 102 ? 255 : (int)(V * 2.5f);
        all[b]++;
        if (C[i] - lo[i] > cmin && V <= lo[i]) hist[b]++, tot++;
    }
    const int *h = hist;
    double share = 0.2;
    if (tot < 60) h = all, tot = S->n, share = 0.02;
    for (int b = 0; b < 256; b++) {
        acc += (size_t)h[b];
        if ((double)acc >= share * (double)tot) return (float)((b + 0.5) / 2.5);
    }
    return 0;
}

/* The lightness under which a place is ink however wide it is: from 6 to 18 above the ink's, below
 * half the paper's, where the picture has least (the highest of those about as empty), so that no
 * shade of it lies on the edge. It is no more than 22, which keeps the dark places of a film frame
 * colours, but for a light ink with next to nothing above it: a drawing in grey or brown lines. */
static float black_level(const sheet *S, float ink, float paper) {
    int hist[128] = {0}, best = 0;
    for (size_t i = 0; i < S->n; i++)
        if (S->V[i] < 63.5f) hist[S->V[i] < 0 ? 0 : (int)(S->V[i] * 2)]++;
    for (int light = ink > 14; light >= 0; light--) {
        float hi = ink + 18 < 0.5f * paper ? ink + 18 : 0.5f * paper, lo = ink + 6;
        if (!light && hi > 22) hi = 22;
        if (lo > hi) lo = hi;
        if (lo < 4) lo = 4;
        if (hi < lo) hi = lo;
        int a = (int)(lo * 2), b = (int)(hi * 2);
        long bn = 0;
        for (int l = a; l <= b; l++) {
            long n = 0;
            for (int k = -3; k < 3; k++) n += hist[l + k];
            if (l == a || n <= bn + bn / 10 + (long)(S->n / 5000)) {
                best = l;
                if (l == a || n < bn) bn = n;
            }
        }
        if ((size_t)bn * 500 < S->n) break;
    }
    return (float)(best * 0.5);
}

/* drops the pieces of ink too small or too faint to be drawn, and the holes too small to show. C: the
 * lightness with its thin dark places filled, the paper beside a line */
static void clean(sheet *S, const float *C, double faint) {
    int W = S->W, H = S->H, *q = malloc(sizeof(int) * S->n);
    uint8_t *vis = calloc(S->n, 1), *m = S->m;
    for (int val = 1; val >= 0; val--)
        for (size_t s0 = 0; s0 < S->n; s0++) {
            if (vis[s0] == val + 1 || (m[s0] != 0) != val) continue;
            int n = 0, edge = 0;
            float dk = 0;
            q[n++] = (int)s0, vis[s0] = (uint8_t)(val + 1);
            for (int j = 0; j < n; j++) {
                int i = q[j], x = i % W, y = i / W;
                if (C[i] - S->V[i] > dk) dk = C[i] - S->V[i];
                if (x == 0 || y == 0 || x == W - 1 || y == H - 1) edge = 1;
                for (int k = 0; k < 8; k += 2 - val) {
                    int xx = x + NX[k], yy = y + NY[k];
                    if (xx < 0 || yy < 0 || xx >= W || yy >= H) continue;
                    size_t t = (size_t)yy * W + xx;
                    if (vis[t] == val + 1 || (m[t] != 0) != val) continue;
                    vis[t] = (uint8_t)(val + 1), q[n++] = (int)t;
                }
            }
            double a = (double)n / (S->u * S->u);
            if (val ? a < 0.9 || (dk < faint && a < 6) || (dk < 1.6 * faint && a < 2.5) : a < 0.5 && !edge)
                for (int j = 0; j < n; j++) m[q[j]] = (uint8_t)!val;
        }
    free(q), free(vis);
}

/* takes in what joins the ink and is darker than w there: e, the lightness under which a sample is ink,
 * is w from then on */
static void join_ink(sheet *S, const float *w, float *e, int *q) {
    const int W = S->W, H = S->H;
    int n = 0;
    for (size_t i = 0; i < S->n; i++)
        if (S->m[i]) q[n++] = (int)i;
    for (int j = 0; j < n; j++) {
        const int x = q[j] % W, y = q[j] / W;
        for (int k = 0; k < 8; k++) {
            const int xx = x + NX[k], yy = y + NY[k];
            if (xx < 0 || yy < 0 || xx >= W || yy >= H) continue;
            const size_t a = (size_t)yy * W + xx;
            if (S->m[a] || S->V[a] >= w[a]) continue;
            S->m[a] = 1, e[a] = w[a], q[n++] = (int)a;
        }
    }
}

/* An outline of something nearly as dark as the ink (black hair before a bright wall) stands out from
 * it by little, now more and now less than ink is asked to. So it is followed: from where it is ink on
 * along the thing's edge, for as long as it can be told from it at all. And where the thing itself is
 * no wider than a few lines and as dark as the outline that leads there (the tip of a lock), all of it
 * is ink. e: the lightness under which a sample is ink; C, hi: the lightness with its thin dark places
 * filled, and the lightest within R samples; ink: how light the ink is; cmin: by how much a thin dark
 * place is darker than what is beside it */
static void follow_ink(sheet *S, const float *C, const float *hi, float ink, float cmin, int R, float *e) {
    const float NONE = 1000, *V = S->V;
    const int W = S->W, H = S->H;
    float *lo = malloc(sizeof(float) * S->n), *w = malloc(sizeof(float) * S->n), *t = malloc(sizeof(float) * S->n), *D = malloc(sizeof(float) * S->n);
    int *q = malloc(sizeof(int) * S->n), n = 0;
    extreme(V, W, H, R, -1, lo, t);
    for (size_t i = 0; i < S->n; i++) { /* the middles of such outlines */
        const float off = C[i] - ink, low = C[i] - V[i];
        w[i] = 3 * V[i] <= 2 * lo[i] + C[i] && off > 0 && hi[i] - C[i] > 2 * off && low > 0.5f && low > 0.06f * off ? V[i] : NONE;
    }
    extreme(w, W, H, 2 * R, -1, D, t); /* (so far that a gap of up to four units closes) */
    for (size_t i = 0; i < S->n; i++) w[i] = D[i] < NONE ? 0.5f * (hi[i] + D[i]) : 0;
    join_ink(S, w, e, q);
    /* the tips: D, the lightness with what is up to about four units wide filled; w, how dark the
     * outline was that led to a sample; t, the places as dark as it */
    extreme(V, W, H, 2 * R, 1, w, t), extreme(w, W, H, 2 * R, -1, D, t);
    for (size_t i = 0; i < S->n; i++) {
        t[i] = NONE, w[i] = lo[i];
        if (S->m[i]) q[n++] = (int)i;
    }
    for (int j = 0; j < n; j++) {
        const int x = q[j] % W, y = q[j] / W;
        for (int k = 0; k < 8; k++) {
            const int xx = x + NX[k], yy = y + NY[k];
            if (xx < 0 || yy < 0 || xx >= W || yy >= H) continue;
            const size_t a = (size_t)yy * W + xx;
            if (S->m[a] || t[a] < NONE || V[a] > w[q[j]] + 2.5f || D[a] - V[a] <= cmin || D[a] - V[a] <= 2 * (V[a] - ink)) continue;
            t[a] = V[a], w[a] = w[q[j]], q[n++] = (int)a;
        }
    }
    for (size_t i = 0; i < S->n; i++)
        if (t[i] < NONE && !S->m[i]) S->m[i] = 1, e[i] = t[i] + 1;
    extreme(t, W, H, R, -1, D, w);
    for (size_t i = 0; i < S->n; i++) w[i] = D[i] < NONE ? 0.5f * (hi[i] + D[i]) : 0;
    join_ink(S, w, e, q);
    free(q), free(lo), free(w), free(t), free(D);
}

/* the ink: thin lines, what is darker than half way between a thin dark place's own darkest and
 * what is beside it, where those differ enough for the detail asked; and what is as dark as the
 * lines' ink, out to half way to the lightest within a unit of it */
static void find_ink(sheet *S, float det) {
    int W = S->W, H = S->H, R = (int)(S->u + 0.5), hist[256] = {0}, bp = 128;
    float *V = S->V, *C = malloc(sizeof(float) * S->n), *lo = malloc(sizeof(float) * S->n), *hi = malloc(sizeof(float) * S->n), *t = malloc(sizeof(float) * S->n);
    blur(V, W, H, 0.3 * S->u, t);
    /* the paper: the middle of the light half */
    size_t acc = 0, tot = 0;
    for (size_t i = 0; i < S->n; i++) hist[V[i] < 0 ? 0 : V[i] >= 102 ? 255 : (int)(V[i] * 2.5f)]++;
    for (int b = 128; b < 256; b++) tot += (size_t)hist[b];
    for (; bp < 255; bp++) {
        acc += (size_t)hist[bp];
        if (acc * 2 >= tot) break;
    }
    float paper = tot ? (float)((bp + 0.5) / 2.5) : 100, cmin = 20 - 14 * det;
    extreme(V, W, H, R, 1, hi, t), extreme(hi, W, H, R, -1, C, t);
    extreme(V, W, H, R, -1, lo, t);
    float ink = ink_lightness(S, C, lo, cmin), level = black_level(S, ink, paper);
    for (size_t i = 0; i < S->n; i++) {
        float e = level, a = 0.5f * (C[i] + lo[i]), b = 0.5f * (hi[i] + lo[i]);
        if (C[i] - lo[i] > cmin && a > e) e = a;
        if (lo[i] < level && b > e) e = b;
        t[i] = e, S->m[i] = V[i] < e;
    }
    follow_ink(S, C, hi, ink, cmin, R, t);
    for (size_t i = 0; i < S->n; i++) t[i] = V[i] - t[i];
    clean(S, C, 24 - 8 * det);
    for (size_t i = 0; i < S->n; i++)
        if (S->m[i] != (t[i] < 0)) t[i] = S->m[i] ? -1 : 1; /* what was dropped or filled */
    S->E = t;
    free(C), free(lo), free(hi);
}

/* ---------------------------------------------------------------- the lines as a net of arcs */

/* one-sample centre lines of the ink (Zhang-Suen, then Yokoi's sweep), the solids left whole while
 * it works, so a line that runs into one still reaches it */
static void thin_ink(const sheet *S, uint8_t *sk) {
    int W = S->W, H = S->H, n = 0, cap = 0;
    for (size_t i = 0; i < S->n; i++) sk[i] = S->m[i] != 0, cap += S->m[i] && !S->sol[i];
    int *q = malloc(sizeof(int) * (size_t)(cap + 1)), *del = malloc(sizeof(int) * (size_t)(cap + 1));
    for (size_t i = 0; i < S->n; i++)
        if (S->m[i] && !S->sol[i]) q[n++] = (int)i;
    for (int changed = 1; changed;) {
        changed = 0;
        for (int sub = 0; sub < 2; sub++) {
            int nd = 0, k = 0;
            for (int j = 0; j < n; j++) {
                int i = q[j], x = i % W, y = i / W, v[8], b = 0, a = 0;
                for (int t = 0; t < 8; t++) b += v[t] = sk_at(sk, W, H, x + NX[t], y + NY[t]);
                if (b < 2 || b > 6) continue;
                for (int t = 0; t < 8; t++) a += !v[t] && v[(t + 1) & 7];
                if (a != 1) continue;
                if (!sub && ((v[0] && v[2] && v[4]) || (v[2] && v[4] && v[6]))) continue;
                if (sub && ((v[0] && v[2] && v[6]) || (v[0] && v[4] && v[6]))) continue;
                del[nd++] = i;
            }
            if (!nd) continue;
            changed = 1;
            for (int j = 0; j < nd; j++) sk[del[j]] = 0;
            for (int j = 0; j < n; j++)
                if (sk[q[j]]) q[k++] = q[j];
            n = k;
        }
    }
    static const int YX[8] = {1, 1, 0, -1, -1, -1, 0, 1}, YY[8] = {0, -1, -1, -1, 0, 1, 1, 1};
    for (int changed = 1; changed;) {
        changed = 0;
        for (int j = 0; j < n; j++) {
            int i = q[j], x = i % W, y = i / W, v[9], b = 0, n8 = 0;
            if (!sk[i]) continue;
            for (int k = 0; k < 8; k++) b += v[k] = sk_at(sk, W, H, x + YX[k], y + YY[k]);
            v[8] = v[0];
            if (b < 2) continue;
            for (int k = 0; k < 8; k += 2) n8 += (1 - v[k]) - (1 - v[k]) * (1 - v[k + 1]) * (1 - v[(k + 2) & 7]);
            if (n8 != 1) continue;
            sk[i] = 0, changed = 1;
        }
    }
    for (size_t i = 0; i < S->n; i++)
        if (S->sol[i]) sk[i] = 0;
    free(q), free(del);
}

enum { FREE = 0, MEET, SOLID };

typedef struct {
    double x, y, r; /* its place and the ink's half width there, in samples */
    double g;       /* how far the places joined in it lie from its middle */
    int kind, dead, at; /* what it is; its nearest sample */
    int n, cap, *e; /* the ends of arcs here: 2 * arc + side */
} knot;

typedef struct {
    int k[2];       /* its knots, or -1 and -1 for a loop */
    int n, cap, *p; /* its samples from the first knot to the second, the knots' own left out */
    double len;
    int dead;
    int link[2];    /* the arc end each of its ends goes on into, or -1 */
} arc;

typedef struct {
    knot *k;
    int nk, kcap;
    arc *a;
    int na, acap;
    int W;
} net;

static int net_knot(net *G, double x, double y, double r, int kind, int at) {
    if (G->nk == G->kcap) {
        G->kcap = G->kcap ? G->kcap * 2 : 256;
        G->k = realloc(G->k, sizeof(knot) * (size_t)G->kcap);
    }
    knot *k = &G->k[G->nk];
    memset(k, 0, sizeof *k);
    k->x = x, k->y = y, k->r = r, k->kind = kind, k->at = at;
    return G->nk++;
}

static int net_arc(net *G) {
    if (G->na == G->acap) {
        G->acap = G->acap ? G->acap * 2 : 256;
        G->a = realloc(G->a, sizeof(arc) * (size_t)G->acap);
    }
    arc *a = &G->a[G->na];
    memset(a, 0, sizeof *a);
    a->k[0] = a->k[1] = a->link[0] = a->link[1] = -1;
    return G->na++;
}

static void arc_push(arc *a, int p) {
    if (a->n == a->cap) {
        a->cap = a->cap ? a->cap * 2 : 32;
        a->p = realloc(a->p, sizeof(int) * (size_t)a->cap);
    }
    a->p[a->n++] = p;
}

static void knot_add(knot *k, int e) {
    if (k->n == k->cap) {
        k->cap = k->cap ? k->cap * 2 : 4;
        k->e = realloc(k->e, sizeof(int) * (size_t)k->cap);
    }
    k->e[k->n++] = e;
}

static void knot_drop(knot *k, int e) {
    int n = 0;
    for (int i = 0; i < k->n; i++)
        if (k->e[i] != e) k->e[n++] = k->e[i];
    k->n = n;
}

static void net_free(net *G) {
    for (int i = 0; i < G->nk; i++) free(G->k[i].e);
    for (int i = 0; i < G->na; i++) free(G->a[i].p);
    free(G->k), free(G->a);
}

/* place j of an arc from its end e: 0 the knot there, then its samples, then the other knot */
static pt arc_place(const net *G, int e, int j) {
    const arc *a = &G->a[e >> 1];
    int sd = e & 1, q = sd ? a->n - j : j - 1;
    if (j == 0 || j > a->n) {
        const knot *k = &G->k[a->k[j ? !sd : sd]];
        return P(k->x, k->y);
    }
    return P(a->p[q] % G->W, a->p[q] / G->W);
}

/* an arc's length from knot to knot, a loop's all round */
static void arc_measure(net *G, int id) {
    arc *a = &G->a[id];
    double l = 0;
    if (a->k[0] < 0)
        for (int j = 0; j < a->n; j++) {
            int p = a->p[j], q = a->p[j + 1 < a->n ? j + 1 : 0];
            l += plen(P(p % G->W - q % G->W, p / G->W - q / G->W));
        }
    else
        for (int j = 0; j <= a->n; j++) l += plen(psub(arc_place(G, 2 * id, j + 1), arc_place(G, 2 * id, j)));
    a->len = l;
}

static void net_join(net *G, int id, int k0, int k1) {
    G->a[id].k[0] = k0, G->a[id].k[1] = k1;
    arc_measure(G, id);
    knot_add(&G->k[k0], 2 * id), knot_add(&G->k[k1], 2 * id + 1);
}

/* the net of a skeleton: knots where three or more ways meet, at free ends and where a line reaches
 * a solid; arcs of samples between them; and loops */
static void net_build(net *G, const sheet *S, const uint8_t *sk) {
    int W = S->W, H = S->H, *nid = malloc(sizeof(int) * S->n), *q = malloc(sizeof(int) * S->n);
    uint8_t *deg = calloc(S->n, 1), *vis = calloc(S->n, 1);
    memset(G, 0, sizeof *G);
    G->W = W;
    for (size_t i = 0; i < S->n; i++) {
        nid[i] = -1;
        if (sk[i]) deg[i] = (uint8_t)sk_deg(sk, W, H, (int)(i % (size_t)W), (int)(i / (size_t)W));
    }
    for (int pass = 0; pass < 2; pass++) /* where lines meet, then ends */
        for (size_t i = 0; i < S->n; i++) {
            if (!sk[i] || nid[i] >= 0 || (pass ? deg[i] > 1 : deg[i] < 3)) continue;
            int n = 0, id = G->nk, touch = 0, at = (int)i;
            double sx = 0, sy = 0, rm = 0, bd = 1e30;
            q[n++] = (int)i, nid[i] = id;
            for (int j = 0; j < n; j++) {
                int x = q[j] % W, y = q[j] / W;
                sx += x, sy += y;
                if (S->r[q[j]] > rm) rm = S->r[q[j]];
                for (int k = 0; k < 8; k++) {
                    int xx = x + NX[k], yy = y + NY[k];
                    if (xx < 0 || yy < 0 || xx >= W || yy >= H) continue;
                    size_t t = (size_t)yy * W + xx;
                    if (S->sol[t]) touch = 1;
                    if (!pass && sk[t] && nid[t] < 0 && deg[t] >= 3) nid[t] = id, q[n++] = (int)t;
                }
            }
            sx /= n, sy /= n;
            for (int j = 0; j < n; j++) {
                double dx = q[j] % W - sx, dy = q[j] / W - sy;
                if (dx * dx + dy * dy < bd) bd = dx * dx + dy * dy, at = q[j];
            }
            net_knot(G, sx, sy, rm, touch ? SOLID : pass ? FREE : MEET, at);
        }
    for (size_t i = 0; i < S->n; i++) {
        if (nid[i] < 0) continue;
        int x = (int)(i % (size_t)W), y = (int)(i / (size_t)W);
        for (int k = 0; k < 8; k++) {
            if (!sk_at(sk, W, H, x + NX[k], y + NY[k])) continue;
            int j = (y + NY[k]) * W + x + NX[k];
            if (nid[j] >= 0) { /* an end beside where lines meet, or a line of two samples */
                if (nid[j] != nid[i] && (size_t)j > i) net_join(G, net_arc(G), nid[i], nid[j]);
                continue;
            }
            if (vis[j]) continue;
            int id = net_arc(G), prev = (int)i, cur = j, end = -1;
            for (;;) {
                arc_push(&G->a[id], cur);
                vis[cur] = 1;
                int cx = cur % W, cy = cur / W, next = -1;
                for (int t = 0; t < 8 && end < 0; t++) {
                    if (!sk_at(sk, W, H, cx + NX[t], cy + NY[t])) continue;
                    int a = (cy + NY[t]) * W + cx + NX[t];
                    if (a == prev || (nid[a] == nid[i] && G->a[id].n < 3)) continue;
                    if (nid[a] >= 0) end = nid[a];
                    else if (!vis[a] && next < 0) next = a;
                }
                if (end >= 0 || next < 0) break;
                prev = cur, cur = next;
            }
            if (end < 0) { /* a way that only comes back to where it left, or stops */
                if (G->a[id].n < 3) {
                    G->a[id].n = 0, G->a[id].dead = 1;
                    continue;
                }
                int p = G->a[id].p[--G->a[id].n];
                end = net_knot(G, p % W, p / W, S->r[p], FREE, p);
            }
            net_join(G, id, nid[i], end);
        }
    }
    for (size_t i = 0; i < S->n; i++) { /* loops */
        if (!sk[i] || vis[i] || nid[i] >= 0) continue;
        int id = net_arc(G), prev = -1, cur = (int)i;
        while (cur >= 0) {
            arc_push(&G->a[id], cur);
            vis[cur] = 1;
            int cx = cur % W, cy = cur / W, next = -1;
            for (int t = 0; t < 8 && next < 0; t++) {
                if (!sk_at(sk, W, H, cx + NX[t], cy + NY[t])) continue;
                int a = (cy + NY[t]) * W + cx + NX[t];
                if (a != prev && !vis[a]) next = a;
            }
            prev = cur, cur = next;
        }
        arc_measure(G, id);
    }
    free(nid), free(q), free(deg), free(vis);
}

static void arc_reverse(net *G, int id) {
    arc *a = &G->a[id];
    for (int i = 0, j = a->n - 1; i < j; i++, j--) {
        int t = a->p[i];
        a->p[i] = a->p[j], a->p[j] = t;
    }
    int k0 = a->k[0], k1 = a->k[1];
    for (int s = 0; s < 2; s++) { /* its ends change sides in their knots too */
        if (s && k1 == k0) continue;
        knot *k = &G->k[s ? k1 : k0];
        for (int i = 0; i < k->n; i++)
            if (k->e[i] >> 1 == id) k->e[i] ^= 1;
    }
    a->k[0] = k1, a->k[1] = k0;
}

/* a knot where only two arcs meet is no knot: they are one */
static void net_dissolve(net *G, int id) {
    knot *k = &G->k[id];
    if (k->dead || k->kind != MEET || k->n != 2) return;
    int e0 = k->e[0], e1 = k->e[1], a0 = e0 >> 1, a1 = e1 >> 1;
    k->n = 0, k->dead = 1;
    if (a0 == a1) { /* a loop through it */
        arc_push(&G->a[a0], k->at);
        G->a[a0].k[0] = G->a[a0].k[1] = -1;
        arc_measure(G, a0);
        return;
    }
    if (!(e0 & 1)) arc_reverse(G, a0); /* the first ends here */
    if (e1 & 1) arc_reverse(G, a1);    /* and the second begins here */
    arc *p = &G->a[a0], *q = &G->a[a1];
    arc_push(p, k->at);
    for (int i = 0; i < q->n; i++) arc_push(p, q->p[i]);
    int far = p->k[1] = q->k[1];
    for (int i = 0; i < G->k[far].n; i++)
        if (G->k[far].e[i] == 2 * a1 + 1) G->k[far].e[i] = 2 * a0 + 1;
    q->dead = 1, q->n = 0, q->k[0] = q->k[1] = -1;
    arc_measure(G, a0);
}

/* what a knot is after arcs left it */
static void knot_settle(net *G, int id) {
    knot *k = &G->k[id];
    if (k->kind != MEET) k->dead |= k->kind == FREE && !k->n;
    else if (k->n == 2) net_dissolve(G, id);
    else if (k->n == 1) k->kind = FREE;
    else if (!k->n) k->dead = 1;
}

/* cut the spurs: an arc with a free end that sticks out of the ink of the line it stands on by less
 * than sm samples, or half that line's half width; the least first */
static void net_prune(net *G, double sm) {
    for (;;) {
        int best = -1;
        double bp = 1e30;
        for (int i = 0; i < G->na; i++) {
            const arc *a = &G->a[i];
            if (a->dead || a->k[0] < 0) continue;
            const knot *k0 = &G->k[a->k[0]], *k1 = &G->k[a->k[1]];
            if ((k0->kind == FREE) == (k1->kind == FREE)) continue;
            const knot *e = k0->kind == FREE ? k0 : k1, *k = e == k0 ? k1 : k0;
            double p = a->len + e->r - k->r, t = 0.5 * k->r > sm ? 0.5 * k->r : sm;
            if (k->kind == SOLID) p = a->len + e->r, t = sm;
            if (p < t && p < bp) bp = p, best = i;
        }
        if (best < 0) return;
        int k[2] = {G->a[best].k[0], G->a[best].k[1]};
        G->a[best].dead = 1;
        for (int s = 0; s < 2; s++) knot_drop(&G->k[k[s]], 2 * best + s), knot_settle(G, k[s]);
    }
}

/* knots a line's width apart are one place: where two lines cross, thinning leaves two knots and a
 * short arc between them */
static void net_merge(net *G) {
    for (;;) {
        int best = -1;
        double bl = 1e30;
        for (int i = 0; i < G->na; i++) {
            const arc *a = &G->a[i];
            if (a->dead || a->k[0] < 0 || a->k[0] == a->k[1]) continue;
            const knot *p = &G->k[a->k[0]], *q = &G->k[a->k[1]];
            if (p->kind != MEET || q->kind != MEET || a->len >= 0.9 * (p->r + q->r) || a->len >= bl) continue;
            double wp = p->n + 1, wq = q->n + 1, d = plen(P(p->x - q->x, p->y - q->y));
            double gp = p->g + d * wq / (wp + wq), gq = q->g + d * wp / (wp + wq);
            if ((gp > gq ? gp : gq) <= (p->r > q->r ? p->r : q->r)) bl = a->len, best = i;
        }
        if (best < 0) return;
        int ia = G->a[best].k[0], ib = G->a[best].k[1];
        knot *p = &G->k[ia], *q = &G->k[ib];
        G->a[best].dead = 1;
        knot_drop(p, 2 * best), knot_drop(q, 2 * best + 1);
        double wp = p->n + 1, wq = q->n + 1, d = plen(P(p->x - q->x, p->y - q->y));
        double gp = p->g + d * wq / (wp + wq), gq = q->g + d * wp / (wp + wq);
        p->g = gp > gq ? gp : gq;
        if (q->r > p->r) p->r = q->r;
        p->x = (p->x * wp + q->x * wq) / (wp + wq), p->y = (p->y * wp + q->y * wq) / (wp + wq);
        p->at = (int)(p->y + 0.5) * G->W + (int)(p->x + 0.5);
        for (int i = 0; i < q->n; i++) G->a[q->e[i] >> 1].k[q->e[i] & 1] = ia, knot_add(p, q->e[i]);
        q->n = 0, q->dead = 1;
        for (int i = 0; i < p->n; i++) arc_measure(G, p->e[i] >> 1);
        knot_settle(G, ia);
    }
}

/* ---- solids */

/* sample j of an arc from its end e, or the far knot's after the last */
static int arc_sample(const net *G, int e, int j) {
    const arc *a = &G->a[e >> 1];
    return j >= a->n ? G->k[a->k[!(e & 1)]].at : a->p[e & 1 ? a->n - 1 - j : j];
}

/* what belongs to the solids besides their hearts: the thick part of what leaves them, and what
 * leaves them and comes to a point, or is thick and short (a tuft of black hair, a strand). give: skeleton samples whose ink is
 * theirs. th: how thick a solid's heart is; u: samples to the unit */
static void net_solids(net *G, const float *r, double th, double u, uint8_t *give) {
    for (int again = 1; again;) {
        again = 0;
        for (int i = 0; i < G->na; i++)
            for (int sd = 0; sd < 2; sd++) {
                arc *a = &G->a[i];
                if (a->dead || a->k[0] < 0 || G->k[a->k[sd]].kind != SOLID) continue;
                int e = 2 * i + sd, far = a->k[!sd], n = 0;
                knot *f = &G->k[far], *k = &G->k[a->k[sd]];
                while (n < a->n && r[arc_sample(G, e, n)] >= 0.5 * th) n++;
                int all = n == a->n && (f->kind == SOLID || f->r >= 0.5 * th || a->n < 2);
                if (!all && f->kind == SOLID && a->len < 1.2 * th) all = 1; /* a neck between two of them */
                if (!all && f->kind == FREE) { /* a point */
                    int L = a->n - n, h = L / 3;
                    double r0 = n < a->n ? r[arc_sample(G, e, n)] : f->r, m0 = 0, m1 = 0;
                    for (int j = 0; j < h; j++) m0 += r[arc_sample(G, e, n + j)], m1 += r[arc_sample(G, e, a->n - 1 - j)];
                    if (L <= 3.5 * r0 + 1.5 * u || (L <= 12 * r0 && (m1 < 0.62 * m0 || r0 >= u))) all = 1;
                }
                if (!all && !n) continue;
                again = 1;
                give[k->at] = 1;
                if (all) {
                    for (int j = 0; j < a->n; j++) give[a->p[j]] = 1;
                    a->dead = 1;
                    knot_drop(k, e), knot_drop(f, e ^ 1);
                    if (f->kind != SOLID) give[f->at] = 1;
                    if (f->kind == FREE) f->dead = f->n == 0;
                    else f->kind = SOLID;
                } else { /* the arc begins after its thick part */
                    int p = arc_sample(G, e, n - 1);
                    for (int j = 0; j < n; j++) give[arc_sample(G, e, j)] = 1;
                    if (!sd) memmove(a->p, a->p + n, sizeof(int) * (size_t)(a->n - n));
                    a->n -= n;
                    knot_drop(k, e);
                    int id = net_knot(G, p % G->W, p / G->W, r[p], SOLID, p);
                    knot_add(&G->k[id], e);
                    a->k[sd] = id;
                    arc_measure(G, i);
                }
            }
    }
}

/* ---- where lines cross */

/* the place d samples along an arc from its end e */
static pt arc_at(const net *G, int e, double d) {
    pt p = arc_place(G, e, 0), q = p;
    double l = 0;
    for (int j = 1; j <= G->a[e >> 1].n + 1; j++) {
        q = arc_place(G, e, j);
        double st = plen(psub(q, p));
        if (l + st >= d) return st > 0 ? padd(p, pmul(psub(q, p), (d - l) / st)) : p;
        l += st, p = q;
    }
    return q;
}

/* the way an arc leaves its end e, over reach samples beyond the ink of what it meets there */
static pt arc_dir(const net *G, int e, double reach) {
    double L = G->a[e >> 1].len, d0 = G->k[G->a[e >> 1].k[e & 1]].r, d1 = d0 + reach < L ? d0 + reach : L;
    if (d0 > 0.4 * d1) d0 = 0.4 * d1;
    return pnorm(psub(arc_at(G, e, d1), arc_at(G, e, d0)));
}

/* which arcs go on into which where lines meet: the pair that turns least, while it turns by less
 * than about 40 degrees, then the next; the ends left over stop there */
static void net_link(net *G, double reach) {
    for (int i = 0; i < G->nk; i++) {
        knot *k = &G->k[i];
        if (k->dead || k->kind != MEET || k->n < 2) continue;
        pt d[32];
        int n = k->n > 32 ? 32 : k->n;
        for (int j = 0; j < n; j++) d[j] = arc_dir(G, k->e[j], reach);
        for (;;) {
            int bi = -1, bj = -1;
            double bc = 0.766;
            for (int a = 0; a < n; a++)
                for (int b = a + 1; b < n && G->a[k->e[a] >> 1].link[k->e[a] & 1] < 0; b++) {
                    double c = -pdot(d[a], d[b]);
                    if (c > bc && G->a[k->e[b] >> 1].link[k->e[b] & 1] < 0) bc = c, bi = a, bj = b;
                }
            if (bi < 0) break;
            int ea = k->e[bi], eb = k->e[bj];
            G->a[ea >> 1].link[ea & 1] = eb;
            G->a[eb >> 1].link[eb & 1] = ea;
        }
    }
}

/* ---------------------------------------------------------------- strokes */

typedef struct {
    pt *p;       /* its way, in samples */
    double *hw;  /* the ink's half width there, in samples */
    int *at;     /* the sample of the skeleton there, or -1 in a stretch laid across a meeting */
    int n, cap, closed;
    int kind[2]; /* what its two ends are */
} way;

static void way_push(way *w, double x, double y, double hw, int at) {
    if (w->n == w->cap) {
        w->cap = w->cap ? w->cap * 2 : 128;
        w->p = realloc(w->p, sizeof(pt) * (size_t)w->cap);
        w->hw = realloc(w->hw, sizeof(double) * (size_t)w->cap);
        w->at = realloc(w->at, sizeof(int) * (size_t)w->cap);
    }
    w->p[w->n] = P(x, y), w->hw[w->n] = hw, w->at[w->n++] = at;
}

/* on to a place, in steps of about a sample */
static void way_go(way *w, double x, double y, double hw, int at) {
    if (w->n) {
        pt a = w->p[w->n - 1];
        double h0 = w->hw[w->n - 1], l = plen(P(x - a.x, y - a.y));
        if (l < 1e-9) return;
        int m = (int)(l + 0.5);
        for (int i = 1; i < m; i++) {
            double t = (double)i / m;
            way_push(w, a.x + (x - a.x) * t, a.y + (y - a.y) * t, h0 + (hw - h0) * t, -1);
        }
    }
    way_push(w, x, y, hw, at);
}

/* where an end that stops at a meeting stops: on the line that goes on through it, along its own
 * way; else at the meeting's middle */
static pt end_place(const net *G, int e, double reach) {
    const knot *k = &G->k[G->a[e >> 1].k[e & 1]];
    pt best = P(k->x, k->y), d = arc_dir(G, e, reach), from = arc_at(G, e, k->r + 0.7 * k->g);
    double bt = -1;
    for (int i = 0; i < k->n; i++) {
        int f = k->e[i], g = G->a[f >> 1].link[f & 1];
        if (g < 0 || g < f) continue;
        pt u = arc_at(G, f, k->r + 0.7 * k->g), v = arc_at(G, g, k->r + 0.7 * k->g), s = psub(v, u);
        /* from - t d = u + w s */
        double den = d.x * s.y - d.y * s.x;
        if (fabs(den) < 1e-9) continue;
        pt o = psub(from, u);
        double t = (o.x * s.y - o.y * s.x) / den, w = (o.x * d.y - o.y * d.x) / den;
        if (t < 0 || t > 3 * (k->r + k->g) + 2 || w < -0.5 || w > 1.5) continue;
        if (bt < 0 || t < bt) bt = t, best = psub(from, pmul(d, t));
    }
    return best;
}

/* the end e of a way's last arc: a free end's own place, on to the line it stops on, or a little
 * into the solid it runs into. hw: how wide it is there, where that is not read off the ink. */
static void way_end(way *w, const net *G, const float *r, int e, double reach, double hw) {
    const knot *k = &G->k[G->a[e >> 1].k[e & 1]];
    if (k->kind == FREE) {
        way_go(w, k->x, k->y, r[k->at] - 0.5, k->at);
        return;
    }
    pt q = k->kind == MEET ? end_place(G, e, reach) : psub(P(k->x, k->y), pmul(arc_dir(G, e, reach), k->r + 2));
    way_go(w, q.x, q.y, hw, -1);
}

/* the ways of the net's strokes: arcs joined where they go on into each other. of: per arc, the way
 * it is in */
static int net_ways(net *G, const float *r, double reach, way **out, int *of) {
    int nw = 0, W = G->W;
    way *L = calloc((size_t)G->na + 1, sizeof(way));
    uint8_t *used = calloc((size_t)G->na + 1, 1);
    for (int pass = 0; pass < 2; pass++) /* from the ends, then the rings that go on into themselves */
        for (int i = 0; i < G->na; i++) {
            arc *a = &G->a[i];
            if (a->dead || used[i]) continue;
            way *w = &L[nw];
            if (a->k[0] < 0) { /* a loop of its own */
                used[i] = 1, of[i] = nw;
                for (int j = 0; j < a->n; j++) way_push(w, a->p[j] % W, a->p[j] / W, r[a->p[j]] - 0.5, a->p[j]);
                w->closed = 1;
                if (w->n >= 3) nw++;
                else w->n = 0;
                continue;
            }
            int s = pass || a->link[0] < 0 ? 0 : a->link[1] < 0 ? 1 : -1;
            if (s < 0) continue;
            int e = 2 * i + s; /* the end it is entered at */
            w->kind[0] = G->k[a->k[s]].kind;
            if (!pass) way_end(w, G, r, e, reach, -1);
            for (;;) {
                int id = e >> 1, sd = e & 1;
                arc *b = &G->a[id];
                const knot *ka = &G->k[b->k[sd]], *kb = &G->k[b->k[!sd]];
                double ra = ka->r + 0.7 * ka->g, rb = kb->r + 0.7 * kb->g;
                used[id] = 1, of[id] = nw;
                for (int j = 0; j < b->n; j++) { /* its samples clear of the meetings at its ends */
                    int p = b->p[sd ? b->n - 1 - j : j];
                    double x = p % W, y = p / W, hw = r[p] - 0.5;
                    if (ka->kind == MEET && (x - ka->x) * (x - ka->x) + (y - ka->y) * (y - ka->y) < ra * ra) continue;
                    if (kb->kind == MEET && (x - kb->x) * (x - kb->x) + (y - kb->y) * (y - kb->y) < rb * rb) continue;
                    if (w->n && w->hw[w->n - 1] < 0) w->hw[w->n - 1] = hw; /* as wide at a stopped end as beside it */
                    way_go(w, x, y, hw, p);
                }
                int f = b->link[!sd];
                if (f < 0) {
                    w->kind[1] = kb->kind;
                    way_end(w, G, r, 2 * id + !sd, reach, w->n ? w->hw[w->n - 1] : -1);
                    break;
                }
                if (used[f >> 1]) { /* round to where it began */
                    w->closed = 1;
                    break;
                }
                e = f;
            }
            for (int j = 0; j < w->n; j++)
                if (w->hw[j] < 0) w->hw[j] = 1;
            nw++;
        }
    free(used);
    *out = L;
    return nw;
}

/* whose each bit of ink is: that of the skeleton's sample nearest it through the ink */
static void share_ink(sheet *S, const net *G, const int *of, const uint8_t *give) {
    int W = S->W, H = S->H, *q = malloc(sizeof(int) * S->n), n = 0, *lab = S->lab;
    for (size_t i = 0; i < S->n; i++) lab[i] = -1;
    for (int i = 0; i < G->nk; i++) { /* a meeting is the line's that goes on through it, or the first's */
        const knot *k = &G->k[i];
        int b = -1;
        if (k->dead) continue;
        for (int j = 0; j < k->n; j++) {
            int f = k->e[j];
            if (b < 0 || (G->a[b >> 1].link[b & 1] < 0 && G->a[f >> 1].link[f & 1] >= 0)) b = f;
        }
        lab[k->at] = b < 0 ? 0 : of[b >> 1] + 1;
    }
    for (int i = 0; i < G->na; i++)
        for (int j = 0; j < G->a[i].n && !G->a[i].dead; j++) lab[G->a[i].p[j]] = of[i] + 1;
    for (size_t i = 0; i < S->n; i++) {
        if (give[i]) lab[i] = 0;
        if (lab[i] >= 0) q[n++] = (int)i;
        else if (S->sol[i]) lab[i] = 0;
    }
    for (int j = 0; j < n; j++) {
        int x = q[j] % W, y = q[j] / W;
        for (int k = 0; k < 8; k++) {
            int xx = x + NX[k], yy = y + NY[k];
            if (xx < 0 || yy < 0 || xx >= W || yy >= H) continue;
            size_t t = (size_t)yy * W + xx;
            if (S->m[t] && lab[t] < 0) lab[t] = lab[q[j]], q[n++] = (int)t;
        }
    }
    for (size_t i = 0; i < S->n; i++) {
        lab[i] = !S->m[i] ? -1 : S->sol[i] || lab[i] < 0 ? 0 : lab[i];
        if (!lab[i]) S->sol[i] = 1;
    }
    free(q);
}

/* ---- their middle lines and widths */

/* a plane between its samples, x and y in samples (a sample's middle at a whole number) */
static float plane_at(const float *a, int W, int H, double x, double y) {
    x = x < 0 ? 0 : x > W - 1 ? W - 1 : x, y = y < 0 ? 0 : y > H - 1 ? H - 1 : y;
    int x0 = (int)x, y0 = (int)y, x1 = x0 + 1 < W ? x0 + 1 : x0, y1 = y0 + 1 < H ? y0 + 1 : y0;
    float fx = (float)(x - x0), fy = (float)(y - y0);
    const float *p = a + (size_t)y0 * W, *q = a + (size_t)y1 * W;
    return (p[x0] * (1 - fx) + p[x1] * fx) * (1 - fy) + (q[x0] * (1 - fx) + q[x1] * fx) * fy;
}

/* how far from p along d the ink ends, or -1 where p is not in it or it goes on past far */
static double ink_end(const sheet *S, pt p, pt d, double far) {
    double last = plane_at(S->E, S->W, S->H, p.x, p.y), step = 0.5;
    if (last >= 0) return -1;
    for (double l = step; l <= far; l += step) {
        double v = plane_at(S->E, S->W, S->H, p.x + d.x * l, p.y + d.y * l);
        if (v >= 0) return l - step * v / (v - last);
        last = v;
    }
    return -1;
}

static void even(double *a, int n, int closed, int passes) {
    for (int it = 0; it < passes; it++) {
        double pv = a[closed ? n - 1 : 0], first = a[0];
        for (int j = 0; j < n; j++) {
            double nx = j + 1 < n ? a[j + 1] : closed ? first : a[j], cu = a[j];
            a[j] = 0.5 * cu + 0.25 * (pv + nx), pv = cu;
        }
    }
}

/* values known at some of n places, the rest filled in evenly between them; 0 when none is known */
static int fill_in(double *a, const uint8_t *ok, int n, int closed) {
    int first = -1, last = -1;
    for (int j = 0; j < n; j++) {
        if (!ok[j]) continue;
        if (first < 0) first = j;
        for (int i = last + 1; i < j && last >= 0; i++) a[i] = a[last] + (a[j] - a[last]) * (i - last) / (j - last);
        last = j;
    }
    if (first < 0) return 0;
    int gap = first + n - last;
    for (int i = 0; i < first; i++) a[i] = closed ? a[last] + (a[first] - a[last]) * (i + n - last) / gap : a[first];
    for (int i = last + 1; i < n; i++) a[i] = closed ? a[last] + (a[first] - a[last]) * (i - last) / gap : a[last];
    return 1;
}

/* the way a stroke runs at place j, over two places each way */
static pt way_dir(const way *w, int j) {
    int a = j - 2, b = j + 2, n = w->n;
    if (w->closed) a = (a + n) % n, b %= n;
    else a = a < 0 ? 0 : a, b = b > n - 1 ? n - 1 : b;
    return pnorm(psub(w->p[b], w->p[a]));
}

/* a free end that comes to a point goes on to the point. Returns the places it grew by. */
static int way_grow(way *w, const sheet *S, int e) {
    int n = w->n, j = e ? n - 1 : 0, i = e ? (n > 5 ? n - 5 : 0) : (n > 5 ? 4 : n - 1), id = w->at[j];
    if (w->kind[e] != FREE || id < 0) return 0;
    pt d = pnorm(psub(w->p[j], w->p[i])), at = w->p[j];
    double h = w->hw[j], l = ink_end(S, at, d, 4 * h + 2 * S->u);
    int m = l < 1.25 * h + 1 ? 0 : (int)(l / 2);
    for (int k = 1; k <= m; k++) way_push(w, at.x + d.x * l * k / m, at.y + d.y * l * k / m, h * (1 - (double)k / m), id);
    if (e || !m) return m;
    way t = {0}; /* before the first: put them there */
    for (int k = 0; k < w->n; k++) {
        int q = k < m ? w->n - 1 - k : k - m;
        way_push(&t, w->p[q].x, w->p[q].y, w->hw[q], w->at[q]);
    }
    free(w->p), free(w->hw), free(w->at);
    w->p = t.p, w->hw = t.hw, w->at = t.at, w->cap = t.cap;
    return m;
}

/* a stroke's middle line, evened and set half way between the ink's two edges, half its width there,
 * and its free ends out to where the ink ends; its places come out about two samples apart */
static void way_fit(way *w, const sheet *S) {
    int n = w->n, u = 0;
    for (int it = 0; it < 4; it++) { /* evens the staircase */
        pt pv = w->p[w->closed ? n - 1 : 0], first = w->p[0];
        for (int j = 0; j < n; j++) {
            pt nx = j + 1 < n ? w->p[j + 1] : w->closed ? first : w->p[j], cu = w->p[j];
            if (w->closed || (j && j + 1 < n)) w->p[j] = P(0.5 * cu.x + 0.25 * (pv.x + nx.x), 0.5 * cu.y + 0.25 * (pv.y + nx.y));
            pv = cu;
        }
    }
    for (int j = 0; j < n; j++)
        if (!(j & 1) || (j == n - 1 && !w->closed)) w->p[u] = w->p[j], w->hw[u] = w->hw[j], w->at[u++] = w->at[j];
    w->n = u;
    if (u < 3) return;
    int g0 = w->closed ? 0 : way_grow(w, S, 0), g1 = w->closed ? 0 : way_grow(w, S, 1);
    n = w->n;
    double *dl = malloc(sizeof(double) * 3 * (size_t)n), *dr = dl + n, *mv = dr + n;
    uint8_t *kl = malloc(2 * (size_t)n), *kr = kl + n;
    pt *q = malloc(sizeof(pt) * (size_t)n);
    for (int it = 0; it < 3; it++) {
        for (int j = 0; j < n; j++) {
            pt t = way_dir(w, j);
            q[j] = P(-t.y, t.x);
            double lim = 1.8 * w->hw[j] + 2;
            dl[j] = ink_end(S, w->p[j], q[j], lim), dr[j] = ink_end(S, w->p[j], pmul(q[j], -1), lim);
            kl[j] = dl[j] >= 0 && w->at[j] >= 0, kr[j] = dr[j] >= 0 && w->at[j] >= 0;
            if ((j < g0 || j >= n - g1) && (!kl[j] || !kr[j])) dl[j] = dr[j] = 0, kl[j] = kr[j] = 1; /* past the point */
        }
        if (!fill_in(dl, kl, n, w->closed) || !fill_in(dr, kr, n, w->closed)) break;
        for (int j = 0; j < n; j++) {
            double cap = 0.5 * w->hw[j] + 0.5, d = w->at[j] < 0 ? 0 : 0.5 * (dl[j] - dr[j]); /* across a meeting it keeps its way */
            mv[j] = d > cap ? cap : d < -cap ? -cap : d;
            w->hw[j] = 0.5 * (dl[j] + dr[j]);
        }
        even(mv, n, w->closed, 2);
        for (int j = 0; j < n; j++) w->p[j] = padd(w->p[j], pmul(q[j], mv[j]));
    }
    even(w->hw, n, w->closed, 2);
    for (int e = 0; e < 2 && !w->closed && n > 3; e++) { /* a blunt end: no longer than the ink */
        int j = e ? n - 1 : 0, i = e ? n - 3 : 2;
        if (w->kind[e] != FREE || (e ? g1 : g0)) continue;
        pt a = psub(w->p[j], w->p[i]), d = pnorm(a);
        double l = ink_end(S, w->p[j], d, 2 * w->hw[j]), b = w->hw[j] - l;
        if (l >= 0 && b > 0.3 && b < plen(a)) w->p[j] = psub(w->p[j], pmul(d, b));
    }
    free(dl), free(kl), free(q);
}

/* ---------------------------------------------------------------- out: ink */

/* the outlines of a mask's pieces (w x h samples, its corner at ox, oy of the grid), holes and all, as
 * one path's commands */
static void put_mask(sbuf *sb, const sheet *S, const uint8_t *m, int w, int h, int ox, int oy, int *segs) {
    size_t np = (size_t)w * h;
    double k = 1 / S->s, tol = 0.12 * S->u;
    uint8_t *left = malloc(np);
    int *q = malloc(sizeof(int) * np);
    ptv v = {0};
    bezv bv = {0};
    memcpy(left, m, np);
    for (size_t s0 = 0; s0 < np; s0++) {
        if (!left[s0]) continue;
        int n = 0, x0 = w, y0 = h, x1 = -1, y1 = -1;
        left[s0] = 0, q[n++] = (int)s0;
        for (int j = 0; j < n; j++) {
            int x = q[j] % w, y = q[j] / w;
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (y < y0) y0 = y;
            if (y > y1) y1 = y;
            for (int t = 0; t < 8; t += 2) {
                int xx = x + NX[t], yy = y + NY[t];
                if (xx < 0 || yy < 0 || xx >= w || yy >= h) continue;
                size_t a = (size_t)yy * w + xx;
                if (left[a]) left[a] = 0, q[n++] = (int)a;
            }
        }
        int mw = x1 - x0 + 3, mh = y1 - y0 + 3;
        size_t mn = (size_t)mw * mh;
        uint8_t *a = calloc(3 * mn, 1), *f = a + mn, *one = f + mn;
        int *st = malloc(sizeof(int) * mn);
        for (int j = 0; j < n; j++) a[(size_t)(q[j] / w - y0 + 1) * mw + (q[j] % w - x0 + 1)] = 1;
        trace_outline(a, mw, mh, ox + x0 - 1, oy + y0 - 1, &v);
        fit_outline(&v, S->W, S->H, 4, tol, &bv);
        if (bv.n) put_move(sb, bv.b[0].p[0], k), put_run(sb, &bv, k, 1, segs), sb_str(sb, "Z");
        memcpy(f, a, mn);
        for (size_t c0 = fill_holes(f, mw, mh, st, 2) > 0 ? 0 : mn; c0 < mn; c0++) { /* its holes, each by itself */
            if (f[c0] != 2) continue;
            int c = 0;
            st[c++] = (int)c0, f[c0] = 3;
            for (int j = 0; j < c; j++) {
                one[st[j]] = 1;
                for (int t = 0; t < 8; t += 2) {
                    int b = st[j] + NY[t] * mw + NX[t];
                    if (f[b] == 2) f[b] = 3, st[c++] = b;
                }
            }
            trace_outline(one, mw, mh, ox + x0 - 1, oy + y0 - 1, &v);
            fit_outline(&v, S->W, S->H, 4, tol, &bv);
            if (bv.n) put_move(sb, bv.b[0].p[0], k), put_run(sb, &bv, k, 1, segs), sb_str(sb, "Z");
            for (int j = 0; j < c; j++) one[st[j]] = 0;
        }
        free(a), free(st);
    }
    free(left), free(q), free(v.p), free(bv.b);
}

/* the ink of stroke i, with a rim of what it runs into, so that no seam shows between two; b: its box */
static void put_ink(sbuf *sb, const sheet *S, int i, const int *b, int *segs) {
    if (b[2] < b[0]) return;
    int W = S->W, H = S->H, rim = (int)(S->u * 0.75), x0 = b[0] - rim - 1, y0 = b[1] - rim - 1, bw = b[2] - b[0] + 2 * rim + 3, bh = b[3] - b[1] + 2 * rim + 3;
    uint8_t *a = calloc((size_t)bw * bh, 1);
    const int *lab = S->lab;
    for (int y = b[1]; y <= b[3]; y++)
        for (int x = b[0]; x <= b[2]; x++) {
            size_t t = (size_t)y * W + x;
            if (lab[t] != i + 1) continue;
            a[(size_t)(y - y0) * bw + (x - x0)] = 1;
            if (x > 0 && y > 0 && x < W - 1 && y < H - 1 && lab[t - 1] == i + 1 && lab[t + 1] == i + 1 && lab[t - (size_t)W] == i + 1 && lab[t + (size_t)W] == i + 1) continue;
            for (int dy = -rim; dy <= rim; dy++)
                for (int dx = -rim; dx <= rim; dx++) {
                    int xx = x + dx, yy = y + dy;
                    if (dx * dx + dy * dy > rim * rim + 1 || xx < 0 || yy < 0 || xx >= W || yy >= H) continue;
                    if (S->m[(size_t)yy * W + xx]) a[(size_t)(yy - y0) * bw + (xx - x0)] = 1;
                }
        }
    put_mask(sb, S, a, bw, bh, x0, y0, segs);
    free(a);
}

typedef struct {
    float l;
    int i;
} lent;

static int cmp_lent(const void *x, const void *y) {
    const lent *a = x, *b = y;
    if (a->l != b->l) return a->l < b->l ? -1 : 1;
    return a->i < b->i ? -1 : a->i > b->i;
}

/* a stroke's colour: that of the darkest third of its middle, where the pen left most ink. Returns
 * its lightness. */
static float way_colour(const sheet *S, const way *w, double *c) {
    lent *e = malloc(sizeof(lent) * (size_t)(w->n + 1));
    int n = 0;
    float l = 0;
    for (int all = 0; all < 2 && !n; all++) /* (where it is all in one meeting of lines, its places there) */
        for (int j = 0; j < w->n; j++) {
            int i = w->at[j];
            if ((i < 0 && !all) || (i >= 0 && j && i == w->at[j - 1])) continue; /* (a tip grown from a place is that place) */
            if (i < 0) i = (int)(w->p[j].y + 0.5) * S->W + (int)(w->p[j].x + 0.5);
            e[n].l = S->V[i], e[n++].i = i;
        }
    qsort(e, (size_t)n, sizeof(lent), cmp_lent);
    int k = (n + 2) / 3;
    c[0] = c[1] = c[2] = 0;
    for (int j = 0; j < k; j++) {
        for (int z = 0; z < 3; z++) c[z] += S->F[3 * (size_t)e[j].i + z];
        l += e[j].l;
    }
    for (int z = 0; z < 3; z++) c[z] /= k ? k : 1;
    free(e);
    return k ? l / (float)k : 0;
}

/* the middle line of a stroke and its widths at even steps along it, as attributes */
static void put_middle(sbuf *sb, const sheet *S, const way *w) {
    int n = w->n, nh;
    double k = 1 / S->s, L = 0, least = 0.16 * S->u / S->s;
    pt *p = malloc(sizeof(pt) * (size_t)(n + 4));
    uint8_t *pin = calloc((size_t)n + 4, 1);
    double *at = malloc(sizeof(double) * (size_t)(n + 1));
    bezv bv = {0};
    for (int j = 0; j < n; j++) p[j] = P(w->p[j].x + 0.5, w->p[j].y + 0.5);
    at[0] = 0;
    for (int j = 1; j < n + w->closed; j++) at[j] = L += plen(psub(w->p[j % n], w->p[j - 1]));
    fit_points(p, pin, n, w->closed, 1, 0.1 * S->u, &bv);
    if (bv.n && L > 0) {
        sb_str(sb, " data-mid=\""), put_move(sb, bv.b[0].p[0], k), put_run(sb, &bv, k, w->closed, NULL);
        sb_str(sb, w->closed ? "Z\" data-width=\"" : "\" data-width=\"");
        nh = 2 + (int)(L / (3 * S->u));
        if (nh > 400) nh = 400;
        for (int i = 0, j = 0; i < nh; i++) {
            double d = L * i / (nh - 1);
            while (j + 2 < n + w->closed && at[j + 1] < d) j++;
            double st = at[j + 1] - at[j], t = st > 0 ? (d - at[j]) / st : 0, h0 = w->hw[j], h1 = w->hw[(j + 1) % n];
            if (t > 1) t = 1;
            double hw = 2 * k * (h0 + (h1 - h0) * t);
            if (i) sb_str(sb, " ");
            sb_num(sb, hw < least ? least : hw);
        }
        sb_str(sb, "\"");
    }
    free(p), free(pin), free(at), free(bv.b);
}

/* the strokes, the lightest first */
static int put_strokes(sbuf *sb, const sheet *S, const way *wy, int nw, int *segs) {
    int *box = malloc(sizeof(int) * 4 * (size_t)(nw + 1)), done = 0;
    lent *so = malloc(sizeof(lent) * (size_t)(nw + 1));
    double *col = malloc(sizeof(double) * 3 * (size_t)(nw + 1)), k = 1 / S->s;
    for (int i = 0; i < nw; i++) {
        box[4 * i] = S->W, box[4 * i + 1] = S->H, box[4 * i + 2] = box[4 * i + 3] = -1;
        so[i].l = -way_colour(S, &wy[i], col + 3 * i), so[i].i = i;
    }
    for (size_t i = 0; i < S->n; i++) {
        if (S->lab[i] < 1) continue;
        int *b = box + 4 * (S->lab[i] - 1), x = (int)(i % (size_t)S->W), y = (int)(i / (size_t)S->W);
        if (x < b[0]) b[0] = x;
        if (y < b[1]) b[1] = y;
        if (x > b[2]) b[2] = x;
        if (y > b[3]) b[3] = y;
    }
    qsort(so, (size_t)nw, sizeof(lent), cmp_lent);
    for (int z = 0; z < nw; z++) {
        int i = so[z].i;
        const way *w = &wy[i];
        if (w->n < 1) continue;
        done++;
        if (w->n == 1) { /* a dot */
            sb_str(sb, "<circle cx=\""), sb_num(sb, (w->p[0].x + 0.5) * k), sb_str(sb, "\" cy=\""), sb_num(sb, (w->p[0].y + 0.5) * k);
            sb_str(sb, "\" r=\""), sb_num(sb, w->hw[0] * k), sb_str(sb, "\" fill=\""), put_hex(sb, col + 3 * i), sb_str(sb, "\"/>\n");
            continue;
        }
        sb_str(sb, "<path fill=\""), put_hex(sb, col + 3 * i), sb_str(sb, "\"");
        put_middle(sb, S, w);
        sb_str(sb, " fill-rule=\"evenodd\" d=\""), put_ink(sb, S, i, box + 4 * i, segs), sb_str(sb, "\"/>\n");
    }
    free(box), free(so), free(col);
    return done;
}

/* the solids, each piece in its own colour, which base gets (3 to a sample) */
static int put_solids(sbuf *sb, const sheet *S, uint8_t *base, int *segs) {
    int W = S->W, H = S->H, *q = malloc(sizeof(int) * S->n), pieces = 0;
    uint8_t *left = malloc(S->n), *one = calloc(S->n, 1);
    memcpy(left, S->sol, S->n);
    for (size_t s0 = 0; s0 < S->n; s0++) {
        if (!left[s0]) continue;
        int n = 0, x0 = W, y0 = H, x1 = -1, y1 = -1;
        double c[3] = {0, 0, 0}, e[3] = {0, 0, 0}, cn = 0;
        q[n++] = (int)s0, left[s0] = 0;
        for (int j = 0; j < n; j++) {
            int i = q[j], x = i % W, y = i / W, in = S->r[i] > 0.5 * S->u;
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (y < y0) y0 = y;
            if (y > y1) y1 = y;
            for (int z = 0; z < 3; z++) e[z] += S->F[3 * (size_t)i + z], c[z] += in ? S->F[3 * (size_t)i + z] : 0;
            cn += in;
            for (int t = 0; t < 8; t += 2) {
                int xx = x + NX[t], yy = y + NY[t];
                if (xx < 0 || yy < 0 || xx >= W || yy >= H) continue;
                size_t a = (size_t)yy * W + xx;
                if (left[a]) left[a] = 0, q[n++] = (int)a;
            }
        }
        for (int z = 0; z < 3; z++) c[z] = cn > 0 ? c[z] / cn : e[z] / n; /* clear of its soft rim */
        int bw = x1 - x0 + 1, bh = y1 - y0 + 1;
        for (int j = 0; j < n; j++) one[(size_t)(q[j] / W - y0) * bw + (q[j] % W - x0)] = 1;
        sb_str(sb, "<path fill=\""), put_hex(sb, c), sb_str(sb, "\" fill-rule=\"evenodd\" d=\"");
        put_mask(sb, S, one, bw, bh, x0, y0, segs);
        sb_str(sb, "\"/>\n");
        for (int j = 0; j < n; j++) {
            one[(size_t)(q[j] / W - y0) * bw + (q[j] % W - x0)] = 0;
            for (int z = 0; z < 3; z++) base[3 * (size_t)q[j] + z] = (uint8_t)(c[z] + 0.5);
        }
        pieces++;
    }
    free(left), free(one), free(q);
    return pieces;
}

/* ---------------------------------------------------------------- out: colour areas */

/* what of the picture shows its areas' own colours: what is clear of off by rim samples, and of a gap
 * too narrow for that its middle. d2: squared distances to off */
static void clear_of(const uint8_t *off, const float *d2, int W, int H, double rim, uint8_t *ok) {
    size_t np = (size_t)W * H;
    int *q = malloc(sizeof(int) * np);
    uint8_t *seen = malloc(np);
    for (size_t i = 0; i < np; i++) ok[i] = 0, seen[i] = off[i] != 0;
    for (size_t s0 = 0; s0 < np; s0++) {
        if (seen[s0]) continue;
        int n = 0;
        float mx = 0;
        q[n++] = (int)s0, seen[s0] = 1;
        for (int j = 0; j < n; j++) {
            int i = q[j], x = i % W, y = i / W;
            if (d2[i] > mx) mx = d2[i];
            for (int k = 0; k < 8; k += 2) {
                int xx = x + NX[k], yy = y + NY[k];
                if (xx < 0 || yy < 0 || xx >= W || yy >= H) continue;
                size_t t = (size_t)yy * W + xx;
                if (!seen[t]) seen[t] = 1, q[n++] = (int)t;
            }
        }
        double th = mx < rim * rim ? 0.5 * mx : rim * rim;
        for (int j = 0; j < n; j++) ok[q[j]] = d2[q[j]] >= th;
    }
    free(q), free(seen);
}

/* makes each piece of an area (its cells joined side by side) an area of its own, but for those of
 * fewer than least cells, which go. Returns how many there are. */
static int part(int *lbl, int w, int h, double least) {
    size_t np = (size_t)w * h;
    int *q = malloc(sizeof(int) * np), *to = malloc(sizeof(int) * np), nreg = 0;
    for (size_t i = 0; i < np; i++) to[i] = -2;
    for (size_t s0 = 0; s0 < np; s0++) {
        if (to[s0] != -2 || lbl[s0] < 0) continue;
        int n = 0, l = lbl[s0];
        q[n++] = (int)s0, to[s0] = nreg;
        for (int j = 0; j < n; j++) {
            int x = q[j] % w, y = q[j] / w;
            for (int k = 0; k < 8; k += 2) {
                int xx = x + NX[k], yy = y + NY[k];
                if (xx < 0 || yy < 0 || xx >= w || yy >= h) continue;
                size_t t = (size_t)yy * w + xx;
                if (to[t] == -2 && lbl[t] == l) to[t] = nreg, q[n++] = (int)t;
            }
        }
        if (n >= least) nreg++;
        else
            for (int j = 0; j < n; j++) to[q[j]] = -1;
    }
    for (size_t i = 0; i < np; i++) lbl[i] = to[i] < 0 ? -1 : to[i];
    free(q), free(to);
    return nreg;
}

/* The areas cut along the lines. The places clear of the ink that hang together are one part of the picture, as the
 * one who paints it sees it, and an area is of one part alone, whatever has its colour on a line's other side: that may be
 * something else, and go its own way (src/svg/inbetween.c). What is under the ink goes with the clear place nearest it (near:
 * itself where it is clear). Pieces of fewer than least cells go to what is beside them in their part. Returns how many
 * areas there are now, each in one piece; some may have nothing. */
static int cut_areas(int *lbl, const int *near, int w, int h, int nreg, int least) {
    enum { PART = -2, LITTLE = -3 };
    size_t np = (size_t)w * h, m = 0;
    int *to = malloc(sizeof(int) * np), *q = malloc(sizeof(int) * np), *q2 = malloc(sizeof(int) * np), *num = malloc(sizeof(int) * (np + 1)), n1 = 0;
    for (size_t i = 0; i < np; i++) to[i] = -1;
    for (size_t s0 = 0; s0 < np; s0++) {
        int n = 0, first = n1, most = n1, k2 = 0;
        if (near[s0] != (int)s0 || to[s0] != -1) continue;
        q[n++] = (int)s0, to[s0] = PART;
        for (int j = 0; j < n; j++)
            for (int k = 0; k < 8; k += 2) {
                int x = q[j] % w + NX[k], y = q[j] / w + NY[k], t = y * w + x;
                if (x >= 0 && y >= 0 && x < w && y < h && near[t] == t && to[t] == -1) to[t] = PART, q[n++] = t;
            }
        for (int i = 0; i < n; i++) { /* its pieces */
            int c = 0;
            if (to[q[i]] != PART) continue;
            q2[c++] = q[i], to[q[i]] = n1;
            for (int j = 0; j < c; j++)
                for (int k = 0; k < 8; k += 2) {
                    int x = q2[j] % w + NX[k], y = q2[j] / w + NY[k], t = y * w + x;
                    if (x >= 0 && y >= 0 && x < w && y < h && to[t] == PART && lbl[t] == lbl[q[i]]) to[t] = n1, q2[c++] = t;
                }
            num[n1] = c;
            if (c > num[most]) most = n1;
            n1++;
        }
        for (int i = 0; i < n; i++) /* the little ones, from what is beside them */
            if (num[to[q[i]]] < least && to[q[i]] != most) to[q[i]] = LITTLE;
            else q2[k2++] = q[i];
        for (int j = 0; j < k2 && n1 - first > 1; j++)
            for (int k = 0; k < 8; k += 2) {
                int x = q2[j] % w + NX[k], y = q2[j] / w + NY[k], t = y * w + x;
                if (x >= 0 && y >= 0 && x < w && y < h && to[t] == LITTLE) to[t] = to[q2[j]], q2[k2++] = t;
            }
    }
    /* under the ink: where that is beside its own area already; then what is left */
    for (int pass = 0; pass < 2; pass++) {
        m = 0;
        for (size_t i = 0; i < np; i++)
            if (to[i] >= 0) q[m++] = (int)i;
        for (size_t j = 0; j < m; j++)
            for (int k = 0; k < 8; k += 2) {
                int x = q[j] % w + NX[k], y = q[j] / w + NY[k], t = y * w + x;
                if (x >= 0 && y >= 0 && x < w && y < h && to[t] < 0 && (pass || to[near[t]] == to[q[j]])) to[t] = to[q[j]], q[m++] = t;
            }
    }
    for (size_t i = 0; i < np && n1; i++) lbl[i] = to[i];
    free(to), free(q), free(q2), free(num);
    return n1 ? n1 : nreg;
}

/* The colour areas of the picture where out is off. Where it is on, and in a rim round that, each
 * place takes the colour nearest it that is clear of it, so two areas that a line parts meet under
 * its middle. Worked on a grid half as fine. base NULL: the areas under the ink, over the whole sheet,
 * the largest of them its ground. base given: what is drawn on the solids, only where out is off, and
 * only the areas that differ from base, the solid's colour there (3 to a sample). */
static int put_areas(sbuf *sb, const sheet *S, const uint8_t *out, const uint8_t *base, float det, int *segs, int *ngrad) {
    int W = S->W, g = S->u >= 4 ? (int)(S->u / 2) : 1, w = (W + g - 1) / g, h = (S->H + g - 1) / g;
    double c = S->u / g; /* of its cells to the unit */
    size_t np = (size_t)w * h;
    uint8_t *ok = malloc(S->n), *none = calloc(np, 1), *rgb = malloc(3 * np), *ln = calloc(np, 1);
    float *d2 = malloc(sizeof(float) * S->n), *lab = malloc(sizeof(float) * 3 * np), *tmp = malloc(sizeof(float) * 3 * np);
    int *lbl = malloc(sizeof(int) * np), *near = malloc(sizeof(int) * np);
    distances(out, 0, W, S->H, d2);
    clear_of(out, d2, W, S->H, 0.6 * S->u, ok);
    free(d2);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int n = 0, a[3] = {0, 0, 0};
            size_t i = (size_t)y * w + x;
            for (int dy = 0; dy < g && y * g + dy < S->H; dy++)
                for (int dx = 0; dx < g && x * g + dx < W; dx++) {
                    size_t j = (size_t)(y * g + dy) * W + (x * g + dx);
                    if (!ok[j]) continue;
                    n++;
                    for (int z = 0; z < 3; z++) a[z] += S->F[3 * j + z];
                }
            ln[i] = n > 0;
            for (int z = 0; z < 3; z++) rgb[3 * i + z] = n ? (uint8_t)((a[z] + n / 2) / n) : 0;
        }
    nearest(ln, w, h, near);
    for (size_t i = 0; i < np; i++) {
        none[i] = !ln[i], ln[i] = 0;
        for (int z = 0; z < 3 && none[i]; z++) rgb[3 * i + z] = near[i] < 0 ? 255 : rgb[3 * (size_t)near[i] + z];
        to_lab(S->T, rgb[3 * i], rgb[3 * i + 1], rgb[3 * i + 2], lab + 3 * i);
    }
    bilateral(lab, tmp, w, h, 14.0f, ln);
    bilateral(tmp, lab, w, h, 10.0f, ln);
    double area = (double)np, f = (1.6 - det) * (1.6 - det) / 1.21;
    flat_zones(lab, w, h, 4.0f, ln, lbl);
    int top = 0, least = (int)(area / 20000.0 * (1.6 - det) + 6 * c), nreg = merge_regions(lab, ln, w, h, lbl, least, 6, area / 200.0 * f, 22.0f, 24);
    if (!base) nreg = cut_areas(lbl, near, w, h, nreg, least);
    if (base) { /* what of them is on the solids */
        for (size_t i = 0; i < np; i++) {
            size_t j = (i / (size_t)w * (size_t)g) * (size_t)W + i % (size_t)w * (size_t)g;
            for (int dy = 0; dy < g && j + (size_t)dy * W < S->n; dy++)
                for (int dx = 0; dx < g && j % (size_t)W + (size_t)dx < (size_t)W; dx++)
                    if (out[j + (size_t)dy * W + dx]) lbl[i] = -1;
        }
        nreg = part(lbl, w, h, c * c);
    }
    uint8_t *skip = calloc((size_t)nreg + 1, 1);
    double *a = calloc(7 * ((size_t)nreg + 1), sizeof(double)); /* per area its colour, base's there, and its size */
    for (size_t i = 0; i < np; i++) {
        size_t j = (i / (size_t)w * (size_t)g) * (size_t)W + i % (size_t)w * (size_t)g;
        double *q = a + 7 * lbl[i];
        if (none[i] || lbl[i] < 0) continue;
        for (int z = 0; z < 3; z++) q[z] += rgb[3 * i + z], q[3 + z] += base ? base[3 * j + z] : 0;
        q[6]++;
    }
    for (int r = 0; r < nreg; r++) {
        const double *q = a + 7 * r;
        float x[3], y[3];
        if (q[6] > a[7 * top + 6]) top = r;
        if (!base || q[6] < 1) {
            skip[r] = q[6] < 1;
            continue;
        }
        to_lab(S->T, (int)(q[0] / q[6] + 0.5), (int)(q[1] / q[6] + 0.5), (int)(q[2] / q[6] + 0.5), x);
        to_lab(S->T, (int)(q[3] / q[6] + 0.5), (int)(q[4] / q[6] + 0.5), (int)(q[5] / q[6] + 0.5), y);
        skip[r] = d2lab(x, y) < 16 * (1 + 8 * c * c / q[6]); /* the smaller, the more it must differ */
    }
    if (!base) {
        double ground[3];
        for (int z = 0; z < 3; z++) ground[z] = a[7 * top + 6] > 0 ? a[7 * top + z] / a[7 * top + 6] : 255;
        sb_str(sb, "<rect width=\"100%\" height=\"100%\" fill=\""), put_hex(sb, ground), sb_str(sb, "\"/>\n");
    }
    sb_str(sb, base ? "<g id=\"on-black\">\n" : "<g id=\"areas\">\n");
    regions_opts ro = {.none = none, .skip = skip, .k = g / S->s, .tol = 0.6 * c, .nlin = 24, .passes = 4, .open = base != NULL, .unit = c, .soft = S->soft};
    int n = put_regions(sb, rgb, lbl, nreg, w, h, &ro, segs, ngrad);
    sb_str(sb, "</g>\n");
    free(ok), free(none), free(rgb), free(ln), free(lab), free(tmp), free(lbl), free(near), free(skip), free(a);
    return n;
}

/* is anything drawn on the solids: is more than a hundredth of them clearly not of their colour? */
static int drawn_on(const sheet *S, const uint8_t *base) {
    size_t n = 0, off = 0;
    for (size_t i = 0; i < S->n; i++) {
        if (!S->sol[i] || S->r[i] <= 0.5 * S->u) continue;
        const uint8_t *a = S->F + 3 * i, *b = base + 3 * i;
        n++;
        if (abs(a[0] - b[0]) + abs(a[1] - b[1]) + abs(a[2] - b[2]) < 12) continue;
        float x[3], y[3];
        to_lab(S->T, a[0], a[1], a[2], x), to_lab(S->T, b[0], b[1], b[2], y);
        off += d2lab(x, y) > 25;
    }
    return off * 100 > n;
}

/* ---------------------------------------------------------------- the tracer */

char *trace_ink(const labtab *T, const uint8_t *rgb, int w, int h, const b1u_ntrace_opts *o, b1u_ntrace_stats *st, size_t *len) {
    const double MOST = 10 << 20; /* samples, about 60 bytes each */
    float det = o->detail < 0 ? 0 : o->detail > 1 ? 1 : o->detail;
    sheet S = {0};
    /* a unit of three to six samples, while the grid is no larger than that */
    double unit = (w < 2.4 * h ? w : 2.4 * h) / 576;
    S.T = T, S.s = B1U_ENLARGE_SCALE;
    if (unit < 1) unit = 1;
    while (S.s * unit >= 6 || (double)w * h * S.s * S.s > MOST) S.s /= 2;
    S.u = S.s * unit;
    int g = S.s < 1 ? (int)(1 / S.s) : 1;
    S.W = g > 1 ? (w + g - 1) / g : w * (int)S.s, S.H = g > 1 ? (h + g - 1) / g : h * (int)S.s, S.n = (size_t)S.W * S.H;
    S.F = malloc(3 * S.n), S.V = malloc(sizeof(float) * S.n), S.r = malloc(sizeof(float) * S.n);
    S.m = malloc(S.n), S.sol = calloc(S.n, 1), S.lab = malloc(sizeof(int) * S.n);
    int enlarged = enlarge_to(&S, rgb, w, h, o);
    for (size_t i = 0; i < S.n; i++) {
        float q[3];
        to_lab(T, S.F[3 * i], S.F[3 * i + 1], S.F[3 * i + 2], q);
        S.V[i] = q[0];
    }
    find_ink(&S, det);
    /* the solids: the hearts of what is thicker than three units a side, and all within that of them */
    double th = 3 * S.u;
    int any = 0;
    uint8_t *heart = malloc(S.n), *sk = malloc(S.n), *give = calloc(S.n, 1);
    float *d2 = S.r;
    distances(S.m, 1, S.W, S.H, d2);
    for (size_t i = 0; i < S.n; i++) S.r[i] = S.m[i] ? (float)sqrt(d2[i]) : 0, any |= heart[i] = S.r[i] > th;
    if (any) {
        d2 = malloc(sizeof(float) * S.n);
        distances(heart, 0, S.W, S.H, d2);
        for (size_t i = 0; i < S.n; i++) S.sol[i] = S.m[i] && d2[i] <= th * th;
        free(d2);
    }
    free(heart);
    /* the strokes */
    thin_ink(&S, sk);
    net G;
    net_build(&G, &S, sk);
    free(sk);
    net_prune(&G, 0.6 * S.u);
    net_merge(&G);
    net_solids(&G, S.r, th, S.u, give);
    net_link(&G, 2.5 * S.u);
    way *wy = NULL;
    int *of = malloc(sizeof(int) * (size_t)(G.na + 1)), nw = net_ways(&G, S.r, 2.5 * S.u, &wy, of);
    share_ink(&S, &G, of, give);
    free(of), free(give), net_free(&G);
    for (int i = 0; i < nw; i++) way_fit(&wy[i], &S);
    /* out, from the back */
    sbuf sb = {0};
    int segs = 0, ngrad = 0, blacks = 0, soft[2] = {0, 0};
    S.soft = o->soft ? soft : NULL;
    double zoom = o->zoom > 0 ? o->zoom : 1;
    S.s *= zoom; /* from here on it only turns samples into the drawing's units */
    sb_printf(&sb, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"%g\" height=\"%g\" viewBox=\"0 0 %g %g\">\n", w / zoom, h / zoom, w / zoom, h / zoom);
    sb_str(&sb, enlarged ? "<!-- traced by the B1U ink tracer, from the picture enlarged by realesr-animevideov3 (Real-ESRGAN) -->\n"
                         : "<!-- traced by the B1U ink tracer (no model) -->\n");
    int areas = put_areas(&sb, &S, S.m, NULL, det, &segs, &ngrad);
    any = 0;
    for (size_t i = 0; i < S.n; i++) any |= S.sol[i];
    if (any) {
        uint8_t *base = calloc(3, S.n);
        sb_str(&sb, "<g id=\"blacks\">\n");
        blacks = put_solids(&sb, &S, base, &segs);
        sb_str(&sb, "</g>\n");
        if (drawn_on(&S, base)) {
            for (size_t i = 0; i < S.n; i++) S.sol[i] = !S.sol[i];
            areas += put_areas(&sb, &S, S.sol, base, det, &segs, &ngrad);
        }
        free(base);
    }
    sb_str(&sb, "<g id=\"lines\">\n");
    int strokes = put_strokes(&sb, &S, wy, nw, &segs);
    sb_str(&sb, "</g>\n</svg>\n");
    if (st) {
        st->mode = B1U_NTRACE_INK, st->regions = areas, st->paths = areas + blacks + strokes, st->segments = segs, st->gradients = ngrad;
        st->strokes = strokes, st->blacks = blacks, st->enlarged = enlarged, st->soft = soft[1];
    }
    for (int i = 0; i < nw; i++) free(wy[i].p), free(wy[i].hw), free(wy[i].at);
    free(wy), free(S.F), free(S.V), free(S.E), free(S.r), free(S.m), free(S.sol), free(S.lab);
    if (len) *len = sb.n;
    return sb.p;
}
