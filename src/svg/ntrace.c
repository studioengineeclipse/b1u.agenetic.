/*
 * B1U native tracer: pictures into SVG with no model (docs/VECTOR.md).
 *
 * For cel-shaded frames and film stills. The picture is cleaned of compression noise with an
 * edge-keeping filter, cut into colour regions (Felzenszwalb-Huttenlocher graph segmentation,
 * then speckles and near colours merged by the Ward cost: the squared error a merge adds), and
 * every region's outline is traced along the pixel cracks, smoothed with its corners kept, and
 * fitted with cubic Beziers (Schneider's method). Regions are stacked largest first, each filled
 * over its holes and grown two pixels under the regions drawn after it, so no seam or gap shows
 * between neighbours.
 *
 * For line art (pencil keys, inked drawings), a clean-up: the lines are the dark ridges a line
 * detector finds at the drawing's own line width, so the grain of pencil shading is left out;
 * they are thinned to centre lines and drawn once each as round-capped strokes, with the width
 * and colour of the ink they cover, over flat regions of the shading cut from the picture with
 * its lines taken out.
 *
 * Deterministic: only + - * / and sqrt (no libm powers or exponentials), sorts with fixed
 * tie-breaks, no threads; the same picture gives the same SVG bytes on every machine.
 */
#include "nt.h"

#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- colour */

/* a^(1/n) for a in [0, 1]: Newton from above, monotone, so it stops on its own */
static double root_n(double a, int n) {
    if (a <= 0) return 0;
    double y = 1;
    for (int i = 0; i < 200; i++) {
        double yp = 1;
        for (int k = 0; k < n - 1; k++) yp *= y;
        double ny = ((n - 1) * y + a / yp) / n;
        if (!(ny < y)) break;
        y = ny;
    }
    return y;
}

void labtab_init(labtab *T) {
    for (int i = 0; i < 256; i++) {
        double c = i / 255.0, v;
        if (c <= 0.04045) v = c / 12.92;
        else {
            double x = (c + 0.055) / 1.055;
            v = x * x * root_n(x * x, 5); /* x^2.4 = x^2 (x^2)^(1/5) */
        }
        T->lin[i] = (float)v;
    }
    for (int i = 0; i <= LAB_N + 1; i++) {
        double t = (double)i / LAB_N;
        T->f[i] = (float)(t > 0.008856 ? root_n(t > 1 ? 1 : t, 3) : 7.787 * t + 16.0 / 116.0);
    }
}

static float lab_f(const labtab *T, float t) {
    if (t <= 0) return 16.0f / 116.0f;
    float x = t * LAB_N;
    if (x >= LAB_N) return T->f[LAB_N];
    int i = (int)x;
    float fr = x - (float)i;
    return T->f[i] + (T->f[i + 1] - T->f[i]) * fr;
}

void to_lab(const labtab *T, int r, int g, int b, float *out) {
    float R = T->lin[r], G = T->lin[g], B = T->lin[b];
    float X = (0.4124564f * R + 0.3575761f * G + 0.1804375f * B) / 0.95047f;
    float Y = 0.2126729f * R + 0.7151522f * G + 0.0721750f * B;
    float Z = (0.0193339f * R + 0.1191920f * G + 0.9503041f * B) / 1.08883f;
    float fx = lab_f(T, X), fy = lab_f(T, Y), fz = lab_f(T, Z);
    out[0] = 116.0f * fy - 16.0f;
    out[1] = 500.0f * (fx - fy);
    out[2] = 200.0f * (fy - fz);
}

float d2lab(const float *p, const float *q) {
    float a = p[0] - q[0], b = p[1] - q[1], c = p[2] - q[2];
    return a * a + b * b + c * c;
}

/* ---------------------------------------------------------------- denoise */

/* drawn lines: pixels darker in L* by more than `depth` than the brightest pixel within three
 * steps on BOTH sides along some direction (across, down, or a diagonal). Ink lines up to about
 * three pixels wide qualify; the rim of a dark area does not (one side stays dark). */
static void dark_lines(const float *lab, int w, int h, float depth, uint8_t *ln) {
    static const int DX[4] = {1, 0, 1, 1}, DY[4] = {0, 1, 1, -1};
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            size_t i = (size_t)y * w + x;
            float L = lab[3 * i], best = 0;
            for (int d = 0; d < 4; d++) {
                float a = -1, b = -1;
                for (int k = 1; k <= 3; k++) {
                    int xa = x - k * DX[d], ya = y - k * DY[d], xb = x + k * DX[d], yb = y + k * DY[d];
                    if (xa >= 0 && ya >= 0 && xa < w && ya < h && lab[3 * ((size_t)ya * w + xa)] > a) a = lab[3 * ((size_t)ya * w + xa)];
                    if (xb >= 0 && yb >= 0 && xb < w && yb < h && lab[3 * ((size_t)yb * w + xb)] > b) b = lab[3 * ((size_t)yb * w + xb)];
                }
                if (a < 0 || b < 0) continue;
                float r = (a < b ? a : b) - L;
                if (r > best) best = r;
            }
            ln[i] = best > depth;
        }
    /* a one-pixel line on a slant touches only at corners: bridge each diagonal step with the
     * darker of its two corner pixels, so the line is one 4-connected region */
    for (int y = 0; y + 1 < h; y++)
        for (int x = 0; x < w; x++) {
            size_t i = (size_t)y * w + x;
            if (!ln[i]) continue;
            for (int s = -1; s <= 1; s += 2) {
                int xx = x + s;
                if (xx < 0 || xx >= w) continue;
                size_t j = i + (size_t)w + (size_t)s, a = i + (size_t)s, b = i + (size_t)w; /* diagonal, side, below */
                if (!ln[j] || ln[a] || ln[b]) continue;
                ln[lab[3 * a] <= lab[3 * b] ? a : b] = 2;
            }
        }
    for (size_t i = 0; i < (size_t)w * h; i++)
        if (ln[i]) ln[i] = 1;
}

/* one pass of a 5x5 bilateral filter with a binomial space kernel and a biweight range kernel
 * (Tukey: pixels further than sr in L*a*b* get no weight, so edges stay sharp). Line pixels
 * and the rest are smoothed apart: a line is cleaned along itself, never washed into paper. */
void bilateral(const float *in, float *out, int w, int h, float sr, const uint8_t *ln) {
    static const float ws[5] = {1, 4, 6, 4, 1};
    float inv = 1.0f / (sr * sr);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const float *c = in + 3 * ((size_t)y * w + x);
            uint8_t lc = ln[(size_t)y * w + x];
            float s = 0, a0 = 0, a1 = 0, a2 = 0;
            for (int dy = -2; dy <= 2; dy++) {
                int yy = y + dy;
                if (yy < 0 || yy >= h) continue;
                for (int dx = -2; dx <= 2; dx++) {
                    int xx = x + dx;
                    if (xx < 0 || xx >= w || ln[(size_t)yy * w + xx] != lc) continue;
                    const float *q = in + 3 * ((size_t)yy * w + xx);
                    float d = d2lab(c, q) * inv;
                    if (d >= 1) continue;
                    float t = 1 - d, wt = ws[dy + 2] * ws[dx + 2] * t * t;
                    s += wt;
                    a0 += wt * q[0];
                    a1 += wt * q[1];
                    a2 += wt * q[2];
                }
            }
            float *o = out + 3 * ((size_t)y * w + x);
            o[0] = a0 / s;
            o[1] = a1 / s;
            o[2] = a2 / s;
        }
}

/* ---------------------------------------------------------------- segmentation */

static int uf_find(int *p, int x) {
    while (p[x] != x) {
        p[x] = p[p[x]];
        x = p[x];
    }
    return x;
}

/* quasi-flat zones: neighbours joined in order of their L*a*b* distance (1/16 quantized,
 * stable counting sort) while the joined zone's range stays within `range` in each of L*, a*
 * and b*, so smooth shading splits into bands instead of chaining into one region. lbl gets
 * each pixel's root. */
int flat_zones(const float *lab, int w, int h, float range, const uint8_t *ln, int *lbl) {
    size_t np = (size_t)w * h, ne = 0;
    uint32_t *edge = malloc(sizeof(uint32_t) * 2 * np), *sorted = malloc(sizeof(uint32_t) * 2 * np);
    uint16_t *key = malloc(sizeof(uint16_t) * 2 * np);
    uint32_t *cnt = calloc(65537, sizeof(uint32_t));
    int *par = malloc(sizeof(int) * np);
    float *mn = malloc(sizeof(float) * 3 * np), *mx = malloc(sizeof(float) * 3 * np);
    if (!edge || !sorted || !key || !cnt || !par || !mn || !mx) {
        free(edge), free(sorted), free(key), free(cnt), free(par), free(mn), free(mx);
        return -1;
    }
    for (size_t i = 0; i < np; i++) {
        int x = (int)(i % (size_t)w), y = (int)(i / (size_t)w);
        for (int d = 0; d < 2; d++) {
            if (d == 0 && x + 1 >= w) continue;
            if (d == 1 && y + 1 >= h) continue;
            size_t j = d ? i + (size_t)w : i + 1;
            float q = sqrtf(d2lab(lab + 3 * i, lab + 3 * j)) * 16.0f + 0.5f;
            uint16_t kq = q >= 65535.0f ? 65535 : (uint16_t)q;
            edge[ne] = (uint32_t)(2 * i + (size_t)d);
            key[ne++] = kq;
            cnt[kq + 1]++;
        }
    }
    for (int i = 0; i < 65536; i++) cnt[i + 1] += cnt[i];
    for (size_t e = 0; e < ne; e++) sorted[cnt[key[e]]++] = edge[e];
    for (size_t i = 0; i < np; i++) {
        par[i] = (int)i;
        for (int c = 0; c < 3; c++) mn[3 * i + c] = mx[3 * i + c] = lab[3 * i + c];
    }
    for (size_t s = 0; s < ne; s++) {
        uint32_t e = sorted[s];
        size_t i = e >> 1, j = (e & 1) ? i + (size_t)w : i + 1;
        if (ln[i] != ln[j]) continue; /* lines and the rest never share a zone */
        int a = uf_find(par, (int)i), b = uf_find(par, (int)j);
        if (a == b) continue;
        int ok = 1;
        float nmn[3], nmx[3];
        for (int c = 0; c < 3 && ok; c++) {
            nmn[c] = mn[3 * a + c] < mn[3 * b + c] ? mn[3 * a + c] : mn[3 * b + c];
            nmx[c] = mx[3 * a + c] > mx[3 * b + c] ? mx[3 * a + c] : mx[3 * b + c];
            if (nmx[c] - nmn[c] > range) ok = 0;
        }
        if (!ok) continue;
        if (a > b) {
            int t = a;
            a = b;
            b = t;
        }
        par[b] = a;
        for (int c = 0; c < 3; c++) mn[3 * a + c] = nmn[c], mx[3 * a + c] = nmx[c];
    }
    for (size_t i = 0; i < np; i++) lbl[i] = uf_find(par, (int)i);
    free(edge), free(sorted), free(key), free(cnt), free(par), free(mn), free(mx);
    return 0;
}

/* ---------------------------------------------------------------- region graph */

typedef struct {
    int id, len;
} nbr;

/* a region's moments: pixel count, sums of x, y, xx, xy, yy, and per L*a*b* channel the sums
 * of c, cx, cy, cc. Enough to fit c = c0 + bx + gy by least squares and know its error. */
typedef struct {
    double n, sx, sy, sxx, sxy, syy;
    double s[3], sc[3][3];
} moments;

typedef struct {
    moments m;
    double sse; /* squared error of the region's own model */
    int alive, ver, line;
    nbr *nb;
    int nn, cap;
} region;

static void mom_add(moments *a, const moments *b) {
    a->n += b->n, a->sx += b->sx, a->sy += b->sy, a->sxx += b->sxx, a->sxy += b->sxy, a->syy += b->syy;
    for (int c = 0; c < 3; c++) {
        a->s[c] += b->s[c];
        for (int k = 0; k < 3; k++) a->sc[c][k] += b->sc[c][k];
    }
}

static void mom_pixel(moments *a, double x, double y, const float *c) {
    a->n += 1, a->sx += x, a->sy += y, a->sxx += x * x, a->sxy += x * y, a->syy += y * y;
    for (int k = 0; k < 3; k++) {
        a->s[k] += c[k];
        a->sc[k][0] += c[k] * x;
        a->sc[k][1] += c[k] * y;
        a->sc[k][2] += (double)c[k] * c[k];
    }
}

/* the least-squares shading of a region: per channel the slopes (b, g) along x and y about the
 * region's mean; 0 when the region is too small or too thin for a plane */
static int mom_plane(const moments *m, double nlin, double bg[3][2]) {
    double n = m->n;
    memset(bg, 0, sizeof(double) * 6);
    if (n < nlin) return 0;
    double suu = m->sxx - m->sx * m->sx / n + 1e-6 * n, suv = m->sxy - m->sx * m->sy / n, svv = m->syy - m->sy * m->sy / n + 1e-6 * n;
    double det = suu * svv - suv * suv;
    if (!(det > 1e-6 * n * n)) return 0;
    for (int c = 0; c < 3; c++) {
        double scu = m->sc[c][0] - m->s[c] * m->sx / n, scv = m->sc[c][1] - m->s[c] * m->sy / n;
        bg[c][0] = (scu * svv - scv * suv) / det;
        bg[c][1] = (suu * scv - suv * scu) / det;
    }
    return 1;
}

/* the squared error left by the region's model: a plane per channel when it has nlin pixels,
 * else its mean colour */
static double mom_sse(const moments *m, double nlin) {
    double n = m->n, bg[3][2], tot = 0;
    int lin = mom_plane(m, nlin, bg);
    for (int c = 0; c < 3; c++) {
        double scc = m->sc[c][2] - m->s[c] * m->s[c] / n;
        if (lin) {
            double scu = m->sc[c][0] - m->s[c] * m->sx / n, scv = m->sc[c][1] - m->s[c] * m->sy / n;
            scc -= bg[c][0] * scu + bg[c][1] * scv;
        }
        tot += scc > 0 ? scc : 0;
    }
    return tot;
}

static void nb_add(region *r, int id, int len) {
    for (int i = 0; i < r->nn; i++)
        if (r->nb[i].id == id) {
            r->nb[i].len += len;
            return;
        }
    if (r->nn == r->cap) {
        r->cap = r->cap ? r->cap * 2 : 8;
        r->nb = realloc(r->nb, sizeof(nbr) * (size_t)r->cap);
    }
    r->nb[r->nn].id = id;
    r->nb[r->nn++].len = len;
}

static void nb_del(region *r, int id) {
    for (int i = 0; i < r->nn; i++)
        if (r->nb[i].id == id) {
            memmove(r->nb + i, r->nb + i + 1, sizeof(nbr) * (size_t)(r->nn - i - 1));
            r->nn--;
            return;
        }
}

static float reg_d2(const region *a, const region *b) {
    float p[3], q[3];
    for (int c = 0; c < 3; c++) {
        p[c] = (float)(a->m.s[c] / a->m.n);
        q[c] = (float)(b->m.s[c] / b->m.n);
    }
    return d2lab(p, q);
}

/* b into a (the larger survives; ties keep the lower id); returns the survivor */
static int reg_merge(region *R, int *par, int a, int b, double nlin) {
    if (R[a].m.n < R[b].m.n || (R[a].m.n == R[b].m.n && a > b)) {
        int t = a;
        a = b;
        b = t;
    }
    region *A = &R[a], *B = &R[b];
    mom_add(&A->m, &B->m);
    A->sse = mom_sse(&A->m, nlin);
    for (int i = 0; i < B->nn; i++) {
        int c = B->nb[i].id, len = B->nb[i].len;
        if (c == a) continue;
        nb_del(&R[c], b);
        nb_add(&R[c], a, len);
        nb_add(A, c, len);
    }
    nb_del(A, b);
    free(B->nb);
    B->nb = NULL;
    B->nn = B->cap = 0;
    B->alive = 0;
    par[b] = a;
    A->ver++;
    B->ver++;
    return a;
}

typedef struct {
    double cost;
    int a, b, va, vb;
} hent;

static int hent_less(const hent *x, const hent *y) {
    if (x->cost != y->cost) return x->cost < y->cost;
    if (x->a != y->a) return x->a < y->a;
    return x->b < y->b;
}

typedef struct {
    hent *e;
    int n, cap;
} heap;

static void heap_push(heap *H, hent v) {
    if (H->n == H->cap) {
        H->cap = H->cap ? H->cap * 2 : 1024;
        H->e = realloc(H->e, sizeof(hent) * (size_t)H->cap);
    }
    int i = H->n++;
    while (i > 0) {
        int p = (i - 1) / 2;
        if (!hent_less(&v, &H->e[p])) break;
        H->e[i] = H->e[p];
        i = p;
    }
    H->e[i] = v;
}

static hent heap_pop(heap *H) {
    hent top = H->e[0], v = H->e[--H->n];
    int i = 0;
    for (;;) {
        int l = 2 * i + 1, r = l + 1, m = i;
        const hent *best = &v;
        if (l < H->n && hent_less(&H->e[l], best)) m = l, best = &H->e[l];
        if (r < H->n && hent_less(&H->e[r], best)) m = r;
        if (m == i) break;
        H->e[i] = H->e[m];
        i = m;
    }
    if (H->n) H->e[i] = v;
    return top;
}

/* the squared error a merge adds (Ward's cost, with planes for regions big enough to carry
 * shading) */
static double merge_cost(const region *a, const region *b, double nlin) {
    moments u = a->m;
    mom_add(&u, &b->m);
    return mom_sse(&u, nlin) - a->sse - b->sse;
}

static void push_pair(heap *H, region *R, int a, int b, float dmax2, double nlin) {
    if (R[a].line != R[b].line) return; /* a line never melts into a colour region */
    /* far-apart colours stay apart unless both regions are big enough to shade */
    if ((R[a].m.n < nlin || R[b].m.n < nlin) && reg_d2(&R[a], &R[b]) > dmax2) return;
    hent e;
    e.cost = merge_cost(&R[a], &R[b], nlin);
    e.a = a < b ? a : b;
    e.b = a < b ? b : a;
    e.va = R[e.a].ver;
    e.vb = R[e.b].ver;
    heap_push(H, e);
}

static int cmp_u64(const void *x, const void *y) {
    uint64_t a = *(const uint64_t *)x, b = *(const uint64_t *)y;
    return a < b ? -1 : a > b;
}

typedef struct {
    int n;
    double d;
    int id;
} small_ent;

static int cmp_small(const void *x, const void *y) {
    const small_ent *a = x, *b = y;
    if (a->n != b->n) return a->n < b->n ? -1 : 1;
    return a->id < b->id ? -1 : a->id > b->id;
}

/* merge the over-segmentation: speckles into their nearest-coloured neighbour, then pairs by
 * the Ward cost while it stays under ward_max (and their colours under dmax apart). lbl is
 * rewritten to compact region ids 0..n-1 in raster order; returns n. */
int merge_regions(const float *lab, const uint8_t *ln, int w, int h, int *lbl, int min_area, int min_line, double ward_max, float dmax,
                         double nlin) {
    size_t np = (size_t)w * h;
    int *id = malloc(sizeof(int) * np);
    int nr = 0;
    for (size_t i = 0; i < np; i++) id[i] = -1;
    int *cmp = malloc(sizeof(int) * np);
    for (size_t i = 0; i < np; i++) {
        int r = lbl[i];
        if (id[r] < 0) id[r] = nr++;
        cmp[i] = id[r];
    }
    region *R = calloc((size_t)nr, sizeof(region));
    int *par = malloc(sizeof(int) * (size_t)nr);
    for (int r = 0; r < nr; r++) {
        par[r] = r;
        R[r].alive = 1;
    }
    for (size_t i = 0; i < np; i++) {
        mom_pixel(&R[cmp[i]].m, (double)(i % (size_t)w), (double)(i / (size_t)w), lab + 3 * i);
        R[cmp[i]].line = ln[i];
    }
    for (int r = 0; r < nr; r++) R[r].sse = mom_sse(&R[r].m, nlin);
    /* adjacency with shared boundary lengths */
    size_t na = 0, acap = 1024;
    uint64_t *adj = malloc(sizeof(uint64_t) * acap);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            size_t i = (size_t)y * w + x;
            for (int d = 0; d < 2; d++) {
                if (d == 0 && x + 1 >= w) continue;
                if (d == 1 && y + 1 >= h) continue;
                int a = cmp[i], b = cmp[d ? i + (size_t)w : i + 1];
                if (a == b) continue;
                if (na == acap) adj = realloc(adj, sizeof(uint64_t) * (acap *= 2));
                adj[na++] = a < b ? ((uint64_t)a << 32 | (uint32_t)b) : ((uint64_t)b << 32 | (uint32_t)a);
            }
        }
    qsort(adj, na, sizeof(uint64_t), cmp_u64);
    for (size_t i = 0; i < na;) {
        size_t j = i;
        while (j < na && adj[j] == adj[i]) j++;
        int a = (int)(adj[i] >> 32), b = (int)(adj[i] & 0xffffffffu), len = (int)(j - i);
        nb_add(&R[a], b, len);
        nb_add(&R[b], a, len);
        i = j;
    }
    free(adj);
    /* speckles */
    small_ent *sm = malloc(sizeof(small_ent) * (size_t)nr);
    for (;;) {
        int ns = 0;
        for (int r = 0; r < nr; r++)
            if (R[r].alive && R[r].m.n < (R[r].line ? min_line : min_area) && R[r].nn) sm[ns].n = (int)R[r].m.n, sm[ns].d = 0, sm[ns++].id = r;
        if (!ns) break;
        qsort(sm, (size_t)ns, sizeof(small_ent), cmp_small);
        for (int k = 0; k < ns; k++) {
            int r = sm[k].id;
            if (!R[r].alive || R[r].m.n >= (R[r].line ? min_line : min_area) || !R[r].nn) continue;
            /* the nearest colour among neighbours of its own kind (line or not), else any */
            int best = -1, bsame = 0;
            float bd = 0;
            for (int i = 0; i < R[r].nn; i++) {
                int c = R[r].nb[i].id, same = R[c].line == R[r].line;
                float d = reg_d2(&R[r], &R[c]);
                if (best < 0 || same > bsame || (same == bsame && (d < bd || (d == bd && c < best)))) best = c, bd = d, bsame = same;
            }
            reg_merge(R, par, r, best, nlin);
        }
    }
    free(sm);
    /* Ward */
    heap H = {0};
    float dmax2 = dmax * dmax;
    for (int a = 0; a < nr; a++)
        if (R[a].alive)
            for (int i = 0; i < R[a].nn; i++)
                if (R[a].nb[i].id > a) push_pair(&H, R, a, R[a].nb[i].id, dmax2, nlin);
    while (H.n) {
        hent e = heap_pop(&H);
        if (!R[e.a].alive || !R[e.b].alive || R[e.a].ver != e.va || R[e.b].ver != e.vb) continue;
        if (e.cost > ward_max) break;
        int s = reg_merge(R, par, e.a, e.b, nlin);
        for (int i = 0; i < R[s].nn; i++) push_pair(&H, R, s, R[s].nb[i].id, dmax2, nlin);
    }
    free(H.e);
    /* compact ids in raster order */
    int *fin = malloc(sizeof(int) * (size_t)nr), nf = 0;
    for (int r = 0; r < nr; r++) fin[r] = -1;
    for (size_t i = 0; i < np; i++) {
        int r = uf_find(par, cmp[i]);
        if (fin[r] < 0) fin[r] = nf++;
        lbl[i] = fin[r];
    }
    for (int r = 0; r < nr; r++) free(R[r].nb);
    free(R), free(par), free(fin), free(id), free(cmp);
    return nf;
}

/* ---------------------------------------------------------------- outlines */

/* the outer crack outline of a 4-connected mask (mw x mh, one empty pixel of padding all
 * round), clockwise on screen, from the top-left corner of the first pixel in raster order.
 * Vertices go to v (one per unit step), offset by (ox, oy). */
void trace_outline(const uint8_t *m, int mw, int mh, int ox, int oy, ptv *v) {
    int sx = -1, sy = -1;
    for (int y = 0; y < mh && sx < 0; y++)
        for (int x = 0; x < mw; x++)
            if (m[(size_t)y * mw + x]) {
                sx = x, sy = y;
                break;
            }
    v->n = 0;
    if (sx < 0) return;
    static const int DX[4] = {1, 0, -1, 0}, DY[4] = {0, 1, 0, -1};
    /* the pixel ahead-left and ahead-right of a vertex, per direction (E S W N) */
    static const int ALX[4] = {0, 0, -1, -1}, ALY[4] = {-1, 0, 0, -1};
    static const int ARX[4] = {0, -1, -1, 0}, ARY[4] = {0, 0, -1, -1};
    int vx = sx, vy = sy, d = 0;
    do {
        pv_push(v, vx + ox, vy + oy);
        vx += DX[d], vy += DY[d];
        int ax = vx + ALX[d], ay = vy + ALY[d], bx = vx + ARX[d], by = vy + ARY[d];
        int fa = ax >= 0 && ay >= 0 && ax < mw && ay < mh && m[(size_t)ay * mw + ax];
        int fb = bx >= 0 && by >= 0 && bx < mw && by < mh && m[(size_t)by * mw + bx];
        if (!fb) d = (d + 1) & 3;
        else if (fa) d = (d + 3) & 3;
    } while (!(vx == sx && vy == sy && d == 0));
}

/* the outline from crack vertices to Beziers. Inside the picture each crack step gives its
 * midpoint; a run along the picture's edge keeps its exact vertices (where it meets the edge,
 * and the picture's corners) pinned, so the outline hugs the frame. Corners where the outline
 * turns hard at a three-step scale; binomial smoothing between pinned points; Schneider fits
 * within tol pixels; nearly straight curves become lines. */
static int on_edge(pt a, pt b, int W, int H) {
    return (a.x == b.x && (a.x == 0 || a.x == W)) || (a.y == b.y && (a.y == 0 || a.y == H));
}

void fit_outline(const ptv *v, int W, int H, int passes, double tol, bezv *out) {
    int n = v->n;
    out->n = 0;
    if (n < 4) return;
    int cap = 2 * n + 4;
    pt *q = malloc(sizeof(pt) * (size_t)cap);
    uint8_t *pin = calloc((size_t)cap, 1);
    int nq = 0;
    for (int i = 0; i < n; i++) {
        pt a = v->p[i], b = v->p[(i + 1) % n];
        if (!on_edge(a, b, W, H)) {
            q[nq] = P((a.x + b.x) / 2, (a.y + b.y) / 2);
            pin[nq++] = 0;
            continue;
        }
        pt pa = v->p[(i - 1 + n) % n], nb = v->p[(i + 2) % n];
        int prev_edge = on_edge(pa, a, W, H), next_edge = on_edge(b, nb, W, H);
        if (!prev_edge) q[nq] = a, pin[nq++] = 1; /* the outline meets the frame */
        if (!next_edge) q[nq] = b, pin[nq++] = 1; /* and leaves it */
        else if ((b.x - a.x) != (nb.x - b.x) || (b.y - a.y) != (nb.y - b.y)) q[nq] = b, pin[nq++] = 1; /* a corner of the frame */
    }
    fit_points(q, pin, nq, 1, passes, tol, out);
    free(q), free(pin);
}

/* ---------------------------------------------------------------- line art */

typedef struct {
    int *p;
    int n, cap;
} ivec;

static void iv_push(ivec *v, int x) {
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 64;
        v->p = realloc(v->p, sizeof(int) * (size_t)v->cap);
    }
    v->p[v->n++] = x;
}

/* the paper's level under each pixel: the brightest L* within r, then a box mean over r */
static void paper_level(const float *lab, int w, int h, int r, float *bg, float *tmp) {
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            float m = -1;
            for (int k = -r; k <= r; k++) {
                int xx = x + k;
                if (xx >= 0 && xx < w && lab[3 * ((size_t)y * w + xx)] > m) m = lab[3 * ((size_t)y * w + xx)];
            }
            tmp[(size_t)y * w + x] = m;
        }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            float m = -1;
            for (int k = -r; k <= r; k++) {
                int yy = y + k;
                if (yy >= 0 && yy < h && tmp[(size_t)yy * w + x] > m) m = tmp[(size_t)yy * w + x];
            }
            bg[(size_t)y * w + x] = m;
        }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            float s = 0;
            int c = 0;
            for (int k = -r; k <= r; k++) {
                int xx = x + k;
                if (xx >= 0 && xx < w) s += bg[(size_t)y * w + xx], c++;
            }
            tmp[(size_t)y * w + x] = s / (float)c;
        }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            float s = 0;
            int c = 0;
            for (int k = -r; k <= r; k++) {
                int yy = y + k;
                if (yy >= 0 && yy < h) s += tmp[(size_t)yy * w + x], c++;
            }
            bg[(size_t)y * w + x] = s / (float)c;
        }
}

/* Zhang-Suen thinning, then a raster sweep that drops every remaining pixel whose removal keeps
 * its neighbours 8-connected (Yokoi's connectivity number 1) and is not an end: one-pixel lines */
static void thin(uint8_t *m, int w, int h) {
    size_t np = (size_t)w * h;
    uint8_t *del = calloc(np, 1);
    for (int changed = 1; changed;) {
        changed = 0;
        for (int sub = 0; sub < 2; sub++) {
            memset(del, 0, np);
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    if (!m[(size_t)y * w + x]) continue;
                    int v[8], b = 0, a = 0;
                    for (int k = 0; k < 8; k++) b += v[k] = sk_at(m, w, h, x + NX[k], y + NY[k]);
                    if (b < 2 || b > 6) continue;
                    for (int k = 0; k < 8; k++) a += !v[k] && v[(k + 1) & 7];
                    if (a != 1) continue;
                    /* v: 0 N(P2) 1 NE 2 E(P4) 3 SE 4 S(P6) 5 SW 6 W(P8) 7 NW */
                    if (!sub && ((v[0] && v[2] && v[4]) || (v[2] && v[4] && v[6]))) continue;
                    if (sub && ((v[0] && v[2] && v[6]) || (v[0] && v[4] && v[6]))) continue;
                    del[(size_t)y * w + x] = 1;
                }
            for (size_t i = 0; i < np; i++)
                if (del[i]) m[i] = 0, changed = 1;
        }
    }
    free(del);
    for (int changed = 1; changed;) {
        changed = 0;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                if (!m[(size_t)y * w + x]) continue;
                int v[9], b = 0;
                /* Yokoi order: E NE N NW W SW S SE */
                static const int YX[8] = {1, 1, 0, -1, -1, -1, 0, 1}, YY[8] = {0, -1, -1, -1, 0, 1, 1, 1};
                for (int k = 0; k < 8; k++) b += v[k] = sk_at(m, w, h, x + YX[k], y + YY[k]);
                v[8] = v[0];
                if (b < 2) continue;
                int n8 = 0;
                for (int k = 0; k < 8; k += 2) n8 += (1 - v[k]) - (1 - v[k]) * (1 - v[k + 1]) * (1 - v[(k + 2) & 7]);
                if (n8 != 1) continue;
                m[(size_t)y * w + x] = 0;
                changed = 1;
            }
    }
}

int sk_deg(const uint8_t *sk, int w, int h, int x, int y) {
    int d = 0;
    for (int k = 0; k < 8; k++) d += sk_at(sk, w, h, x + NX[k], y + NY[k]);
    return d;
}

/* the skeleton's strokes: runs of two-neighbour pixels between ends and junctions, and closed
 * loops. Each stroke is a list of pixel indices; a closed one is flagged in cl. */
static int sk_strokes(const uint8_t *sk, int w, int h, ivec **out, uint8_t **cl) {
    size_t np = (size_t)w * h;
    uint8_t *deg = calloc(np, 1), *vis = calloc(np, 1);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            if (sk[(size_t)y * w + x]) deg[(size_t)y * w + x] = (uint8_t)sk_deg(sk, w, h, x, y);
    int ns = 0, cap = 64;
    ivec *S = calloc((size_t)cap, sizeof(ivec));
    uint8_t *C = calloc((size_t)cap, 1);
    for (int pass = 0; pass < 2; pass++)
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                size_t i = (size_t)y * w + x;
                if (!sk[i]) continue;
                if (pass == 0 && deg[i] == 2) continue; /* first from the ends and junctions */
                if (pass == 1 && (deg[i] != 2 || vis[i])) continue; /* then the loops left */
                for (int k = 0; k < 8; k++) {
                    int xx = x + NX[k], yy = y + NY[k];
                    if (!sk_at(sk, w, h, xx, yy)) continue;
                    size_t j = (size_t)yy * w + xx;
                    if (ns == cap) {
                        S = realloc(S, sizeof(ivec) * (size_t)(cap * 2));
                        C = realloc(C, (size_t)(cap * 2));
                        memset(S + cap, 0, sizeof(ivec) * (size_t)cap);
                        memset(C + cap, 0, (size_t)cap);
                        cap *= 2;
                    }
                    if (deg[j] != 2) {
                        /* two nodes side by side: a stroke only when one of them is an end */
                        if (pass == 0 && (deg[i] == 1 || deg[j] == 1) && j > i) {
                            iv_push(&S[ns], (int)i);
                            iv_push(&S[ns++], (int)j);
                        }
                        continue;
                    }
                    if (vis[j]) continue;
                    ivec *v = &S[ns];
                    iv_push(v, (int)i);
                    if (pass == 1) vis[i] = 1;
                    size_t prev = i, cur = j;
                    for (;;) {
                        iv_push(v, (int)cur);
                        if (deg[cur] != 2) break;
                        if (vis[cur]) {
                            if (cur == i) C[ns] = 1;
                            break;
                        }
                        vis[cur] = 1;
                        int cx = (int)(cur % (size_t)w), cy = (int)(cur / (size_t)w);
                        size_t nx = cur;
                        for (int q = 0; q < 8; q++) {
                            int ax = cx + NX[q], ay = cy + NY[q];
                            if (!sk_at(sk, w, h, ax, ay)) continue;
                            size_t a = (size_t)ay * w + ax;
                            if (a != prev) {
                                nx = a;
                                break;
                            }
                        }
                        if (nx == cur) break;
                        prev = cur, cur = nx;
                    }
                    ns++;
                    if (pass == 1) break; /* a loop is traced once, from its first pixel */
                }
            }
    free(deg), free(vis);
    *out = S;
    *cl = C;
    return ns;
}

static double stroke_len(const ivec *v, int w) {
    double l = 0;
    for (int k = 1; k < v->n; k++) {
        int a = v->p[k - 1], b = v->p[k];
        int dx = a % w - b % w, dy = a / w - b / w;
        l += dx && dy ? 1.41421356 : 1.0;
    }
    return l;
}

/* ---------------------------------------------------------------- line art: the lines apart from the shading */

/* e^x by range reduction and a series, the same on every machine (the line detector's weights) */
double nt_exp(double x) {
    if (x < -700) return 0;
    if (x > 700) x = 700;
    double kf = floor(x * 1.4426950408889634 + 0.5);
    double r = (x - kf * 6.93147180369123816490e-01) - kf * 1.90821492927058770002e-10;
    double term = 1, sum = 1;
    for (int k = 1; k <= 16; k++) {
        term *= r / k;
        sum += term;
    }
    return ldexp(sum, (int)kf);
}

/* cos and sin of k * 15 degrees, k = 0..11: the line detector's twelve directions */
static const double C15[12] = {1, 0.96592582628906829, 0.86602540378443865, 0.70710678118654752, 0.5, 0.25881904510252076,
                               0, -0.25881904510252076, -0.5, -0.70710678118654752, -0.86602540378443865, -0.96592582628906829};
static const double S15[12] = {0, 0.25881904510252076, 0.5, 0.70710678118654752, 0.86602540378443865, 0.96592582628906829,
                               1, 0.96592582628906829, 0.86602540378443865, 0.70710678118654752, 0.5, 0.25881904510252076};

typedef struct {
    int dx, dy;
    float k;
} tap;

/* the line detector's taps across direction (c, s): minus the second derivative of a Gaussian of
 * scale su across the line times a Gaussian of 3 su along it, cut where that falls below a
 * thousandth of its peak, then made zero-mean (flat ground answers 0) with its positive lobe
 * summing to one (a line as wide as the lobe answers with its own darkness) */
static int ridge_taps(double su, double c, double s, int rad, tap *tp, double *kd) {
    double sv = 3 * su;
    int n = 0;
    for (int dy = -rad; dy <= rad; dy++)
        for (int dx = -rad; dx <= rad; dx++) {
            double u = dx * c + dy * s, v = dy * c - dx * s;
            double e = u * u / (2 * su * su) + v * v / (2 * sv * sv);
            if (e > 6.9) continue;
            kd[n] = (1 / (su * su) - u * u / (su * su * su * su)) * nt_exp(-e);
            tp[n].dx = dx, tp[n].dy = dy;
            n++;
        }
    double mean = 0, pos = 0;
    for (int i = 0; i < n; i++) mean += kd[i];
    mean /= n;
    for (int i = 0; i < n; i++) {
        kd[i] -= mean;
        if (kd[i] > 0) pos += kd[i];
    }
    for (int i = 0; i < n; i++) tp[i].k = (float)(kd[i] / pos);
    return n;
}

/* dark ridges: per pixel of D (darkness below the paper) the best answer of the line detector
 * at scale su over its twelve directions, never below 0. A line keeps its darkness along the
 * detector; the grain of pencil shading has no direction and averages away. Each direction's
 * taps are added in a fixed order, a band of rows at a time. */
static void ridge_map(const float *D, int w, int h, double su, float *R) {
    int rad = (int)(3.72 * 3 * su) + 1, pw = w + 2 * rad, ph = h + 2 * rad, nk = (2 * rad + 1) * (2 * rad + 1);
    enum { BAND = 16 };
    float *Dp = malloc(sizeof(float) * (size_t)pw * ph), *acc = malloc(sizeof(float) * (size_t)w * BAND);
    tap *tp = malloc(sizeof(tap) * (size_t)nk);
    double *kd = malloc(sizeof(double) * (size_t)nk);
    for (int y = 0; y < ph; y++) {
        int sy = y - rad < 0 ? 0 : y - rad >= h ? h - 1 : y - rad;
        for (int x = 0; x < pw; x++) {
            int sx = x - rad < 0 ? 0 : x - rad >= w ? w - 1 : x - rad;
            Dp[(size_t)y * pw + x] = D[(size_t)sy * w + sx];
        }
    }
    for (size_t i = 0; i < (size_t)w * h; i++) R[i] = 0;
    for (int t = 0; t < 12; t++) {
        int n = ridge_taps(su, C15[t], S15[t], rad, tp, kd);
        for (int y0 = 0; y0 < h; y0 += BAND) {
            int y1 = y0 + BAND < h ? y0 + BAND : h;
            memset(acc, 0, sizeof(float) * (size_t)w * (size_t)(y1 - y0));
            for (int k = 0; k < n; k++) {
                float kk = tp[k].k;
                for (int y = y0; y < y1; y++) {
                    const float *src = Dp + (size_t)(y + rad + tp[k].dy) * pw + rad + tp[k].dx;
                    float *a = acc + (size_t)(y - y0) * w;
                    for (int x = 0; x < w; x++) a[x] += kk * src[x];
                }
            }
            for (int y = y0; y < y1; y++) {
                float *r = R + (size_t)y * w;
                const float *a = acc + (size_t)(y - y0) * w;
                for (int x = 0; x < w; x++)
                    if (a[x] > r[x]) r[x] = a[x];
            }
        }
    }
    free(Dp), free(acc), free(tp), free(kd);
}

/* wide lines: the detector runs on the picture shrunk by 2, 4 or 8 (block means) at a scale
 * shrunk alike, and its answer is spread back bilinearly */
static void ridges(const float *D, int w, int h, double su, float *R) {
    int f = 1;
    while (su / f > 1.6 && f < 8) f *= 2;
    if (f == 1) {
        ridge_map(D, w, h, su, R);
        return;
    }
    int ws = (w + f - 1) / f, hs = (h + f - 1) / f;
    float *Ds = calloc((size_t)ws * hs, sizeof(float)), *Rs = malloc(sizeof(float) * (size_t)ws * hs);
    int *cn = calloc((size_t)ws * hs, sizeof(int));
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            size_t j = (size_t)(y / f) * ws + (size_t)(x / f);
            Ds[j] += D[(size_t)y * w + x];
            cn[j]++;
        }
    for (size_t j = 0; j < (size_t)ws * hs; j++) Ds[j] /= (float)cn[j];
    ridge_map(Ds, ws, hs, su / f, Rs);
    for (int y = 0; y < h; y++) {
        double fy = (y + 0.5) / f - 0.5, ty;
        int y0 = (int)floor(fy);
        ty = fy - y0;
        if (y0 < 0) y0 = 0, ty = 0;
        if (y0 >= hs - 1) y0 = hs - 1, ty = 0;
        int y1 = y0 + 1 < hs ? y0 + 1 : y0;
        for (int x = 0; x < w; x++) {
            double fx = (x + 0.5) / f - 0.5, tx;
            int x0 = (int)floor(fx);
            tx = fx - x0;
            if (x0 < 0) x0 = 0, tx = 0;
            if (x0 >= ws - 1) x0 = ws - 1, tx = 0;
            int x1 = x0 + 1 < ws ? x0 + 1 : x0;
            double a = Rs[(size_t)y0 * ws + x0] * (1 - tx) + Rs[(size_t)y0 * ws + x1] * tx;
            double b = Rs[(size_t)y1 * ws + x0] * (1 - tx) + Rs[(size_t)y1 * ws + x1] * tx;
            R[(size_t)y * w + x] = (float)(a * (1 - ty) + b * ty);
        }
    }
    free(Ds), free(Rs), free(cn);
}

/* the drawing's usual line width: over the pixels at least half as dark as its dark ink (the
 * 99th percentile of darkness), the median of the shorter of the across and down runs of such
 * pixels through each, so a line's width at half its darkness */
static double line_width(const float *D, int w, int h) {
    size_t np = (size_t)w * h;
    int *hist = calloc(1025, sizeof(int));
    for (size_t i = 0; i < np; i++) {
        int b = (int)(D[i] * 8);
        hist[b < 0 ? 0 : b > 1024 ? 1024 : b]++;
    }
    size_t acc = 0, want = np - np / 100;
    int b99 = 0;
    for (b99 = 0; b99 < 1024; b99++) {
        acc += (size_t)hist[b99];
        if (acc >= want) break;
    }
    float t = (float)b99 / 16; /* half of the 99th percentile */
    if (t < 8) t = 8;
    uint16_t *hr = calloc(np, sizeof(uint16_t));
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w;) {
            if (!(D[(size_t)y * w + x] > t)) {
                x++;
                continue;
            }
            int e = x;
            while (e < w && D[(size_t)y * w + e] > t) e++;
            for (int k = x; k < e; k++) hr[(size_t)y * w + k] = (uint16_t)(e - x > 65535 ? 65535 : e - x);
            x = e;
        }
    memset(hist, 0, sizeof(int) * 1025);
    size_t cnt = 0;
    for (int x = 0; x < w; x++)
        for (int y = 0; y < h;) {
            if (!(D[(size_t)y * w + x] > t)) {
                y++;
                continue;
            }
            int e = y;
            while (e < h && D[(size_t)e * w + x] > t) e++;
            for (int k = y; k < e; k++) {
                int m = e - y < hr[(size_t)k * w + x] ? e - y : hr[(size_t)k * w + x];
                hist[m > 64 ? 64 : m]++;
                cnt++;
            }
            y = e;
        }
    double wd = 2;
    if (cnt) {
        size_t half = (cnt + 1) / 2;
        acc = 0;
        for (int m = 0; m <= 64; m++) {
            acc += (size_t)hist[m];
            if (acc >= half) {
                wd = m;
                break;
            }
        }
    }
    free(hist), free(hr);
    return wd;
}

/* the shading under the lines (colour pencil, tone, painted areas). The picture with its lines
 * taken out: each pixel under a line takes the mean of its neighbours filled before it, working
 * in from the line's edges; that is blurred over the grain of the pencil and cut into flat
 * regions as colour mode cuts a cel. The largest region touching the frame within a small colour
 * difference of the paper is the paper; every other region is filled under the lines, largest
 * first, each over its holes and two pixels under the regions drawn after it, at the mean colour
 * of its pixels off the lines. Returns the number of regions drawn. */
typedef struct {
    long filled;
    int first, id;
} tent;

static int cmp_tent(const void *x, const void *y) {
    const tent *a = x, *b = y;
    if (a->filled != b->filled) return a->filled > b->filled ? -1 : 1;
    return a->first < b->first ? -1 : a->first > b->first;
}

static int tone_paths(const uint8_t *rgb, const float *lab, int w, int h, const uint8_t *ex, const float *paper, double su, float det, int passes,
                      double tol, sbuf *out) {
    size_t np = (size_t)w * h;
    float *lf = malloc(sizeof(float) * 3 * np), *sm = malloc(sizeof(float) * 3 * np);
    int *layer = malloc(sizeof(int) * np), *q = malloc(sizeof(int) * np), *q2 = malloc(sizeof(int) * np), *lbl = malloc(sizeof(int) * np);
    uint8_t *zero = calloc(np, 1);
    int drawn = 0;
    size_t nq = 0;
    for (size_t i = 0; i < np; i++) {
        layer[i] = ex[i] ? -1 : 0;
        for (int c = 0; c < 3; c++) lf[3 * i + c] = lab[3 * i + c];
    }
    /* in from the edges of the lines, a layer at a time */
    for (size_t i = 0; i < np; i++) {
        if (layer[i] >= 0) continue;
        int x = (int)(i % (size_t)w), y = (int)(i / (size_t)w), near = 0;
        for (int k = 0; k < 8 && !near; k++) {
            int xx = x + NX[k], yy = y + NY[k];
            near = xx >= 0 && yy >= 0 && xx < w && yy < h && layer[(size_t)yy * w + xx] == 0;
        }
        if (near) q[nq++] = (int)i, layer[i] = -2;
    }
    for (int L = 1; nq; L++) {
        size_t nq2 = 0;
        for (size_t k = 0; k < nq; k++) {
            int i = q[k], x = i % w, y = i / w, n = 0;
            float s[3] = {0, 0, 0};
            for (int d = 0; d < 8; d++) {
                int xx = x + NX[d], yy = y + NY[d];
                if (xx < 0 || yy < 0 || xx >= w || yy >= h) continue;
                size_t j = (size_t)yy * w + xx;
                if (layer[j] >= 0 && layer[j] < L) {
                    for (int c = 0; c < 3; c++) s[c] += lf[3 * j + c];
                    n++;
                }
            }
            for (int c = 0; c < 3; c++) lf[3 * (size_t)i + c] = s[c] / (float)n;
        }
        for (size_t k = 0; k < nq; k++) layer[q[k]] = L;
        for (size_t k = 0; k < nq; k++) {
            int i = q[k], x = i % w, y = i / w;
            for (int d = 0; d < 8; d++) {
                int xx = x + NX[d], yy = y + NY[d];
                if (xx < 0 || yy < 0 || xx >= w || yy >= h) continue;
                size_t j = (size_t)yy * w + xx;
                if (layer[j] == -1) layer[j] = -2, q2[nq2++] = (int)j;
            }
        }
        int *t = q;
        q = q2, q2 = t;
        nq = nq2;
    }
    int any = 0;
    for (size_t i = 0; i < np && !any; i++) any = layer[i] >= 0;
    if (!any) goto done; /* all line: no ground to see */
    /* over the grain: two box means, each 2 su (at least 2) pixels out */
    {
        int r = (int)(2 * su + 0.5);
        if (r < 2) r = 2;
        float *a = lf, *b = sm;
        for (int pass = 0; pass < 4; pass++) { /* across, down, across, down */
            int across = !(pass & 1);
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    float s[3] = {0, 0, 0};
                    int n = 0;
                    for (int k = -r; k <= r; k++) {
                        int xx = across ? x + k : x, yy = across ? y : y + k;
                        if (xx < 0 || yy < 0 || xx >= w || yy >= h) continue;
                        const float *p = a + 3 * ((size_t)yy * w + xx);
                        s[0] += p[0], s[1] += p[1], s[2] += p[2];
                        n++;
                    }
                    float *o = b + 3 * ((size_t)y * w + x);
                    o[0] = s[0] / (float)n, o[1] = s[1] / (float)n, o[2] = s[2] / (float)n;
                }
            float *t = a;
            a = b, b = t;
        }
        /* four passes: the result is back in lf; keep it in sm */
        memcpy(sm, a, sizeof(float) * 3 * np);
    }
    double area = (double)np, f = (1.6 - det) * (1.6 - det) / 1.21;
    int min_area = (int)(area / 8000.0 + 12);
    if (flat_zones(sm, w, h, 3.0f, zero, lbl)) goto done;
    int nreg = merge_regions(sm, zero, w, h, lbl, min_area, min_area, area / 200.0 * f, 22.0f, 24);
    if (nreg <= 1) goto done;
    /* region facts: size, box, the frame touched, mean L*a*b* (blurred), colour off the lines */
    typedef struct {
        long n, filled, noff;
        int x0, y0, x1, y1, first, edge, bg, rank;
        double lab[3], rgb[3], all[3];
    } treg;
    treg *R = calloc((size_t)nreg, sizeof(treg));
    for (int r = 0; r < nreg; r++) R[r].x0 = w, R[r].y0 = h, R[r].x1 = -1, R[r].y1 = -1, R[r].first = -1;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            size_t i = (size_t)y * w + x;
            treg *g = &R[lbl[i]];
            if (g->first < 0) g->first = (int)i;
            g->n++;
            if (x < g->x0) g->x0 = x;
            if (x > g->x1) g->x1 = x;
            if (y < g->y0) g->y0 = y;
            if (y > g->y1) g->y1 = y;
            if (x == 0 || y == 0 || x == w - 1 || y == h - 1) g->edge = 1;
            for (int c = 0; c < 3; c++) g->lab[c] += sm[3 * i + c], g->all[c] += rgb[3 * i + c];
            if (!ex[i]) {
                g->noff++;
                for (int c = 0; c < 3; c++) g->rgb[c] += rgb[3 * i + c];
            }
        }
    /* the paper: regions on the frame near its colour, and the ones of its colour that border them */
    uint8_t *pl = calloc((size_t)nreg, 1);
    for (int r = 0; r < nreg; r++) {
        treg *g = &R[r];
        for (int c = 0; c < 3; c++) {
            g->lab[c] /= (double)g->n;
            g->rgb[c] = g->noff ? g->rgb[c] / (double)g->noff : g->all[c] / (double)g->n;
        }
        double d0 = g->lab[0] - paper[0], d1 = g->lab[1] - paper[1], d2 = g->lab[2] - paper[2];
        double e2 = d0 * d0 + d1 * d1 + d2 * d2;
        pl[r] = e2 < 3.0 * 3.0; /* paper, wherever it is */
        g->bg = e2 < 6.0 * 6.0 && g->edge;
    }
    for (int changed = 1; changed;) {
        changed = 0;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                size_t i = (size_t)y * w + x;
                int a = lbl[i];
                for (int d = 0; d < 2; d++) {
                    if ((d == 0 && x + 1 >= w) || (d == 1 && y + 1 >= h)) continue;
                    int b = lbl[d ? i + (size_t)w : i + 1];
                    if (a == b || R[a].bg == R[b].bg) continue;
                    int o = R[a].bg ? b : a;
                    if (pl[o]) R[o].bg = 1, changed = 1;
                }
            }
    }
    free(pl);
    const int G = 2;
    int bw = w + 2 * G + 2, bh = h + 2 * G + 2;
    uint8_t *m = malloc((size_t)bw * bh), *m2 = malloc((size_t)bw * bh);
    int *stack = malloc(sizeof(int) * (size_t)bw * bh + 16);
    for (int r = 0; r < nreg; r++) {
        treg *g = &R[r];
        int mw = g->x1 - g->x0 + 3, mh = g->y1 - g->y0 + 3;
        memset(m, 0, (size_t)mw * mh);
        for (int y = g->y0; y <= g->y1; y++)
            for (int x = g->x0; x <= g->x1; x++)
                if (lbl[(size_t)y * w + x] == r) m[(size_t)(y - g->y0 + 1) * mw + (x - g->x0 + 1)] = 1;
        g->filled = g->n + fill_holes(m, mw, mh, stack, 1);
    }
    /* drawing order: largest (with its holes) first, then the first pixel */
    int *ord = malloc(sizeof(int) * (size_t)nreg), no = 0;
    tent *te = malloc(sizeof(tent) * (size_t)nreg);
    for (int r = 0; r < nreg; r++)
        if (!R[r].bg) te[no].filled = R[r].filled, te[no].first = R[r].first, te[no++].id = r;
    qsort(te, (size_t)no, sizeof(tent), cmp_tent);
    for (int i = 0; i < no; i++) ord[i] = te[i].id, R[ord[i]].rank = i;
    free(te);
    for (int r = 0; r < nreg; r++)
        if (R[r].bg) R[r].rank = -1;
    ptv v = {0};
    bezv bv = {0};
    for (int oi = 0; oi < no; oi++) {
        int r = ord[oi];
        treg *g = &R[r];
        int X0 = g->x0 - G, Y0 = g->y0 - G, X1 = g->x1 + G, Y1 = g->y1 + G;
        if (X0 < 0) X0 = 0;
        if (Y0 < 0) Y0 = 0;
        if (X1 > w - 1) X1 = w - 1;
        if (Y1 > h - 1) Y1 = h - 1;
        int mw = X1 - X0 + 3, mh = Y1 - Y0 + 3;
        memset(m, 0, (size_t)mw * mh);
        for (int y = Y0; y <= Y1; y++)
            for (int x = X0; x <= X1; x++)
                if (lbl[(size_t)y * w + x] == r) m[(size_t)(y - Y0 + 1) * mw + (x - X0 + 1)] = 1;
        for (int step = 0; step < G; step++) {
            memcpy(m2, m, (size_t)mw * mh);
            for (int y = Y0; y <= Y1; y++)
                for (int x = X0; x <= X1; x++) {
                    size_t li = (size_t)(y - Y0 + 1) * mw + (x - X0 + 1);
                    if (m[li]) continue;
                    if (R[lbl[(size_t)y * w + x]].rank <= g->rank) continue; /* under later regions only */
                    if (m[li - 1] || m[li + 1] || m[li - (size_t)mw] || m[li + (size_t)mw]) m2[li] = 1;
                }
            memcpy(m, m2, (size_t)mw * mh);
        }
        fill_holes(m, mw, mh, stack, 1);
        trace_outline(m, mw, mh, X0 - 1, Y0 - 1, &v);
        if (v.n < 4) continue;
        fit_outline(&v, w, h, passes, tol, &bv);
        if (!bv.n) continue;
        sb_str(out, "<path fill=\"");
        put_hex(out, g->rgb);
        sb_str(out, "\" d=\"M");
        sb_num(out, bv.b[0].p[0].x);
        sb_str(out, " ");
        sb_num(out, bv.b[0].p[0].y);
        char last = 'M';
        for (int b = 0; b < bv.n; b++) {
            bez *z = &bv.b[b];
            if (z->line) {
                if (b == bv.n - 1) break; /* Z closes it */
                sb_str(out, last != 'L' ? "L" : " ");
                last = 'L';
                sb_num(out, z->p[3].x);
                sb_str(out, " ");
                sb_num(out, z->p[3].y);
            } else {
                sb_str(out, last != 'C' ? "C" : " ");
                last = 'C';
                for (int c = 1; c < 4; c++) {
                    if (c > 1) sb_str(out, " ");
                    sb_num(out, z->p[c].x);
                    sb_str(out, " ");
                    sb_num(out, z->p[c].y);
                }
            }
        }
        sb_str(out, "Z\"/>\n");
        drawn++;
    }
    free(v.p), free(bv.b), free(m), free(m2), free(stack), free(ord), free(R);
done:
    free(lf), free(sm), free(layer), free(q), free(q2), free(lbl), free(zero);
    return drawn;
}

typedef struct {
    float d;
    int p;
} dkent;

/* darkest first; ties by pixel */
static int cmp_dkent(const void *x, const void *y) {
    const dkent *a = x, *b = y;
    if (a->d != b->d) return a->d > b->d ? -1 : 1;
    return a->p < b->p ? -1 : a->p > b->p;
}

/* line art (pencil keys, inked drawings, manga pages), cleaned up as an in-betweener traces a
 * key. The lines are the dark ridges a line detector finds at the drawing's own line width (the
 * strong ones seed, fainter ones that touch them join), so the grain of pencil shading is left
 * out; they are thinned to centre lines, cut into strokes at ends and junctions (short spurs
 * pruned), and each stroke is drawn once as a round-capped curve with the width and colour of
 * the ink it covers. The shading under them is cut into flat tone regions (tone_paths). */
static char *trace_lines(const uint8_t *rgb, const float *lab, int w, int h, const b1u_ntrace_opts *o, b1u_ntrace_stats *st, size_t *len) {
    size_t np = (size_t)w * h;
    float *bg = malloc(sizeof(float) * np), *tmp = malloc(sizeof(float) * np), *Dk = malloc(sizeof(float) * np), *Rg = malloc(sizeof(float) * np);
    uint8_t *ink = calloc(np, 1), *sk = malloc(np), *ex = malloc(np);
    int *q = malloc(sizeof(int) * np), *own = malloc(sizeof(int) * np);
    paper_level(lab, w, h, 6, bg, tmp);
    float det = o->detail < 0 ? 0 : o->detail > 1 ? 1 : o->detail;
    float lo = 10 - 5 * det, rh = 18 - 10 * det, rl = 8 - 4 * det;
    for (size_t i = 0; i < np; i++) Dk[i] = bg[i] > lab[3 * i] ? bg[i] - lab[3 * i] : 0;
    double lw = line_width(Dk, w, h), su = lw / 2;
    if (su < 0.8) su = 0.8;
    if (su > 12) su = 12;
    ridges(Dk, w, h, su, Rg);
    /* the lines: hysteresis on the ridges (strong ones seed, faint ones that touch them join),
     * where the ink is darker than the paper */
    int qn = 0;
    for (size_t i = 0; i < np; i++)
        if (Rg[i] > rh && Dk[i] > lo) ink[i] = 1, q[qn++] = (int)i;
    for (int qi = 0; qi < qn; qi++) {
        int i = q[qi], x = i % w, y = i / w;
        for (int k = 0; k < 8; k++) {
            int xx = x + NX[k], yy = y + NY[k];
            if (xx < 0 || yy < 0 || xx >= w || yy >= h) continue;
            size_t j = (size_t)yy * w + xx;
            if (ink[j] || !(Rg[j] > rl && Dk[j] > lo * 0.5f)) continue;
            ink[j] = 1;
            q[qn++] = (int)j;
        }
    }
    /* pinholes inside thick marks are ink; specks of fewer than 5 pixels are not */
    {
        int *lab4 = own;
        for (size_t i = 0; i < np; i++) lab4[i] = -1;
        for (size_t s0 = 0; s0 < np; s0++) {
            if (lab4[s0] >= 0) continue;
            int val = ink[s0], n = 0, edge = 0;
            q[n++] = (int)s0;
            lab4[s0] = (int)s0;
            for (int qi = 0; qi < n; qi++) {
                int i = q[qi], x = i % w, y = i / w;
                if (x == 0 || y == 0 || x == w - 1 || y == h - 1) edge = 1;
                for (int k = 0; k < 8; k++) {
                    if (!val && (k & 1)) continue; /* paper 4-connected, ink 8-connected */
                    int xx = x + NX[k], yy = y + NY[k];
                    if (xx < 0 || yy < 0 || xx >= w || yy >= h) continue;
                    size_t j = (size_t)yy * w + xx;
                    if (lab4[j] >= 0 || ink[j] != val) continue;
                    lab4[j] = (int)s0;
                    q[n++] = (int)j;
                }
            }
            if ((!val && !edge && n <= 4) || (val && n < 5))
                for (int qi = 0; qi < n; qi++) ink[q[qi]] = (uint8_t)!val;
        }
    }
    memcpy(sk, ink, np);
    thin(sk, w, h);
    /* prune spurs: an end-to-junction stroke shorter than the ink is wide there */
    ivec *S = NULL;
    uint8_t *cl = NULL;
    int ns = 0;
    for (int round = 0; round < 3; round++) {
        ns = sk_strokes(sk, w, h, &S, &cl);
        int cut = 0;
        for (int k = 0; k < ns; k++) {
            ivec *v = &S[k];
            if (v->n < 2 || cl[k]) continue;
            int a = v->p[0], b = v->p[v->n - 1];
            int da = sk_deg(sk, w, h, a % w, a / w), db = sk_deg(sk, w, h, b % w, b / w);
            double l = stroke_len(v, w);
            if ((da == 1) != (db == 1) && l < 4.5) {
                for (int i = 0; i < v->n; i++) {
                    int p = v->p[i];
                    if (sk_deg(sk, w, h, p % w, p / w) < 3) sk[p] = 0;
                }
                cut = 1;
            } else if (da == 1 && db == 1 && l < 2.5) {
                for (int i = 0; i < v->n; i++) sk[v->p[i]] = 0;
                cut = 1;
            }
        }
        if (!cut || round == 2) break;
        for (int k = 0; k < ns; k++) free(S[k].p);
        free(S), free(cl);
        thin(sk, w, h);
    }
    /* the ink a line covers: its own pixels and the ones beside them darker than the paper */
    memcpy(ex, ink, np);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            size_t i = (size_t)y * w + x;
            if (ex[i] || !(Dk[i] > lo)) continue;
            for (int k = 0; k < 8; k++) {
                int xx = x + NX[k], yy = y + NY[k];
                if (xx >= 0 && yy >= 0 && xx < w && yy < h && ex[(size_t)yy * w + xx] == 1) {
                    ink[i] = 1;
                    break;
                }
            }
        }
    /* every ink pixel to its nearest centre-line pixel (breadth first through the ink); each
     * centre-line pixel keeps the darkness it owns, where that darkness is centred, and its
     * darkest pixel (the line's core there) */
    double *ocx = calloc(np, sizeof(double)), *ocy = calloc(np, sizeof(double)), *omass = calloc(np, sizeof(double));
    int *ocnt = calloc(np, sizeof(int)), *odark = malloc(sizeof(int) * np);
    qn = 0;
    for (size_t i = 0; i < np; i++) {
        own[i] = -1, odark[i] = -1;
        if (sk[i]) own[i] = (int)i, q[qn++] = (int)i;
    }
    for (int qi = 0; qi < qn; qi++) {
        int i = q[qi], x = i % w, y = i / w;
        for (int k = 0; k < 8; k++) {
            int xx = x + NX[k], yy = y + NY[k];
            if (xx < 0 || yy < 0 || xx >= w || yy >= h) continue;
            size_t j = (size_t)yy * w + xx;
            if (!ink[j] || own[j] >= 0) continue;
            own[j] = own[i];
            q[qn++] = (int)j;
        }
    }
    double paper[3] = {0, 0, 0}, pn = 0;
    for (size_t i = 0; i < np; i++) {
        if (own[i] >= 0) {
            int o = own[i];
            double d = Dk[i];
            ocnt[o]++;
            omass[o] += d;
            ocx[o] += d * (double)(i % (size_t)w);
            ocy[o] += d * (double)(i / (size_t)w);
            if (odark[o] < 0 || Dk[i] > Dk[odark[o]]) odark[o] = (int)i;
        } else if (!ink[i] && Dk[i] < lo) {
            for (int c = 0; c < 3; c++) paper[c] += rgb[3 * i + c];
            pn++;
        }
    }
    for (int c = 0; c < 3; c++) paper[c] = pn > 0 ? paper[c] / pn : 255;
    double tol = o->tolerance > 0.05f ? o->tolerance : 0.05;
    int passes = (int)(o->smooth + 0.5f), nstroke = 0, segs = 0, ntone = 0;
    /* the shading: under the lines and the ink beside them, grown a pixel or two */
    sbuf tb = {0};
    {
        int r1 = (int)(su + 1.5);
        uint8_t *pv = malloc(np);
        memcpy(ex, ink, np);
        for (int pass = 0; pass < r1; pass++) {
            memcpy(pv, ex, np);
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    size_t i = (size_t)y * w + x;
                    if (pv[i]) continue;
                    for (int k = 0; k < 8; k++) {
                        int xx = x + NX[k], yy = y + NY[k];
                        if (xx >= 0 && yy >= 0 && xx < w && yy < h && pv[(size_t)yy * w + xx]) {
                            ex[i] = 1;
                            break;
                        }
                    }
                }
        }
        free(pv);
        float pl[3] = {0, 0, 0};
        labtab *T = malloc(sizeof(labtab));
        labtab_init(T);
        to_lab(T, (int)(paper[0] + 0.5), (int)(paper[1] + 0.5), (int)(paper[2] + 0.5), pl);
        free(T);
        ntone = tone_paths(rgb, lab, w, h, ex, pl, su, det, passes, tol, &tb);
    }
    sbuf sb = {0};
    sb_printf(&sb, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"%d\" height=\"%d\" viewBox=\"0 0 %d %d\">\n", w, h, w, h);
    sb_printf(&sb, "<!-- traced by the B1U native tracer (no model): line art, %d strokes over %d tone regions -->\n", ns, ntone);
    sb_str(&sb, "<rect width=\"100%\" height=\"100%\" fill=\"");
    put_hex(&sb, paper);
    sb_str(&sb, "\"/>\n");
    if (tb.n) sb_put(&sb, tb.p, tb.n);
    free(tb.p);
    sb_str(&sb, "<g fill=\"none\" stroke-linecap=\"round\" stroke-linejoin=\"round\">\n");
    bezv bv = {0};
    int pcap = 0, dcap = 0;
    pt *pts = NULL;
    uint8_t *pin = NULL;
    dkent *dk = NULL;
    for (int k = 0; k < ns; k++) {
        ivec *v = &S[k];
        if (v->n < 2) continue;
        /* the ink a stroke covers (its pixels' darkness below the paper) drawn at the colour of
         * its core (the darkest pixel across it, step by step: the darker half of those steps,
         * as a clean line keeps one weight where the pencil pressed harder and softer), as wide
         * as keeps that ink: dark core, same weight on the page */
        double cnt = 0, mass = 0, core = 0, col[3] = {0, 0, 0};
        int nc = v->n - (cl[k] ? 1 : 0);
        if (nc > dcap) {
            dcap = nc;
            dk = realloc(dk, sizeof(dkent) * (size_t)dcap);
        }
        for (int i = 0; i < nc; i++) {
            int p = v->p[i], dp = odark[p] >= 0 ? odark[p] : p;
            cnt += ocnt[p];
            mass += omass[p];
            dk[i].d = Dk[dp], dk[i].p = dp;
        }
        if (cnt <= 0) continue;
        qsort(dk, (size_t)nc, sizeof(dkent), cmp_dkent);
        int nh = (nc + 1) / 2;
        for (int i = 0; i < nh; i++) {
            core += dk[i].d;
            for (int c = 0; c < 3; c++) col[c] += rgb[3 * (size_t)dk[i].p + c];
        }
        for (int c = 0; c < 3; c++) col[c] /= nh;
        core /= nh;
        double l = stroke_len(v, w), wd = cnt / (l + 1);
        if (core > 1) {
            double wm = mass / (core * (l + 1));
            if (wm < wd) wd = wm;
        }
        if (wd < 0.6) wd = 0.6;
        int nq = v->n - (cl[k] ? 1 : 0);
        if (nq > pcap) {
            pcap = nq;
            pts = realloc(pts, sizeof(pt) * (size_t)pcap);
            pin = realloc(pin, (size_t)pcap);
        }
        /* each step at the centre of the darkness it owns: the line's middle, not the thinned
         * mask's, which can sit a pixel to one side. Within two steps of a junction the ink
         * owned is shared out between the lines that meet there, so those steps keep their own
         * pixel's centre. */
        for (int i = 0; i < nq; i++) {
            int p = v->p[i], nearj = 0;
            for (int d = -2; d <= 2 && !nearj; d++) {
                int j = i + d;
                if (cl[k]) j = (j + nq) % nq;
                else if (j < 0 || j >= nq) continue;
                int pj = v->p[j];
                nearj = sk_deg(sk, w, h, pj % w, pj / w) >= 3;
            }
            pts[i] = omass[p] > 0 && !nearj ? P(ocx[p] / omass[p] + 0.5, ocy[p] / omass[p] + 0.5) : P(p % w + 0.5, p / w + 0.5);
            pin[i] = 0;
        }
        if (nq == 1) continue;
        fit_points(pts, pin, nq, cl[k], passes, tol, &bv);
        if (!bv.n) continue;
        sb_str(&sb, "<path stroke=\"");
        put_hex(&sb, col);
        sb_str(&sb, "\" stroke-width=\"");
        sb_num(&sb, wd);
        sb_str(&sb, "\" d=\"M");
        sb_num(&sb, bv.b[0].p[0].x);
        sb_str(&sb, " ");
        sb_num(&sb, bv.b[0].p[0].y);
        char last = 'M';
        for (int b = 0; b < bv.n; b++) {
            bez *z = &bv.b[b];
            if (z->line) {
                if (cl[k] && b == bv.n - 1) break;
                sb_str(&sb, last != 'L' ? "L" : " ");
                last = 'L';
                sb_num(&sb, z->p[3].x);
                sb_str(&sb, " ");
                sb_num(&sb, z->p[3].y);
            } else {
                sb_str(&sb, last != 'C' ? "C" : " ");
                last = 'C';
                for (int c = 1; c < 4; c++) {
                    if (c > 1) sb_str(&sb, " ");
                    sb_num(&sb, z->p[c].x);
                    sb_str(&sb, " ");
                    sb_num(&sb, z->p[c].y);
                }
            }
            segs++;
        }
        if (cl[k]) sb_str(&sb, "Z");
        sb_str(&sb, "\"/>\n");
        nstroke++;
    }
    sb_str(&sb, "</g>\n</svg>\n");
    if (st) {
        st->mode = 2;
        st->regions = ntone;
        st->paths = nstroke + ntone;
        st->segments = segs;
    }
    for (int k = 0; k < ns; k++) free(S[k].p);
    free(S), free(cl), free(pts), free(pin), free(bv.b), free(dk);
    free(bg), free(tmp), free(Dk), free(Rg), free(ink), free(sk), free(ex), free(q), free(own), free(ocx), free(ocy), free(omass), free(ocnt),
        free(odark);
    if (len) *len = sb.n;
    return sb.p;
}

/* is it line art? mostly paper (near the local paper level and nearly grey), with the ink
 * a small share of the picture */
static int looks_like_line_art(const float *lab, int w, int h) {
    size_t np = (size_t)w * h, paper = 0, grey = 0;
    float *bg = malloc(sizeof(float) * np), *tmp = malloc(sizeof(float) * np);
    paper_level(lab, w, h, 6, bg, tmp);
    for (size_t i = 0; i < np; i++) {
        float c2 = lab[3 * i + 1] * lab[3 * i + 1] + lab[3 * i + 2] * lab[3 * i + 2];
        if (c2 < 12 * 12) grey++;
        if (bg[i] - lab[3 * i] < 6 && lab[3 * i] > 70) paper++;
    }
    free(bg), free(tmp);
    return paper > np * 0.80 && grey > np * 0.85;
}

/* ---------------------------------------------------------------- the tracer */

typedef struct {
    int n, x0, y0, x1, y1, first;
    moments all, in; /* sRGB moments of every pixel, and of the pixels inside (not on an edge) */
    long filled;
    int rank;
} rinfo;

static int cmp_dbl(const void *x, const void *y) {
    double a = *(const double *)x, b = *(const double *)y;
    return a < b ? -1 : a > b;
}

/* how far along (gx, gy) from (mx, my) region r shows a colour of its own, and between which values (lo, hi: r, g, b) */
static void seen_extent(const rinfo *q, const uint8_t *rgb, const int *lbl, const uint8_t *none, int w, int r, area_paint *p) {
    int n = 0;
    for (int y = q->y0; y <= q->y1; y++)
        for (int x = q->x0; x <= q->x1; x++) {
            size_t i = (size_t)y * w + x;
            if (lbl[i] != r || none[i]) continue;
            double t = p->gx * (x - p->mx) + p->gy * (y - p->my);
            if (!n || t < p->t0) p->t0 = t;
            if (!n || t > p->t1) p->t1 = t;
            for (int c = 0; c < 3; c++) {
                if (!n || rgb[3 * i + c] < p->lo[c]) p->lo[c] = rgb[3 * i + c];
                if (!n || rgb[3 * i + c] > p->hi[c]) p->hi[c] = rgb[3 * i + c];
            }
            n = 1;
        }
}

/* a region's paint: its mean colour, or a linear gradient along the main direction of its
 * shading when the plane fitted to its sRGB pixels changes by more than a few levels across
 * it. SVG interpolates gradients in sRGB, so the straight line in sRGB is drawn as fitted.
 * X0..Y1: the box it is drawn in. With none, the shading runs no further than the pixels (rgb)
 * it was seen on, nor past their colours. */
static void find_paint(area_paint *p, const rinfo *q, int X0, int Y0, int X1, int Y1, double nlin, const uint8_t *rgb, const int *lbl, const uint8_t *none, int w, int r) {
    const moments *m = q->in.n >= 12 ? &q->in : &q->all;
    double n = m->n, bg[3][2];
    memset(p, 0, sizeof *p);
    for (int c = 0; c < 3; c++) p->mean[c] = m->s[c] / n, p->hi[c] = 255;
    if (!mom_plane(m, nlin, bg)) return;
    /* the main direction of the shading: the top eigenvector of G'G */
    double A = 0, B = 0, C = 0, gx, gy;
    for (int c = 0; c < 3; c++) A += bg[c][0] * bg[c][0], B += bg[c][0] * bg[c][1], C += bg[c][1] * bg[c][1];
    double hm = (A - C) / 2, disc = sqrt(hm * hm + B * B), lam = (A + C) / 2 + disc;
    if (A >= C) gx = lam - C, gy = B;
    else gx = B, gy = lam - A;
    double l = sqrt(gx * gx + gy * gy);
    if (!(l > 0)) return;
    gx /= l, gy /= l;
    /* refit each channel's slope along that direction */
    double mx = m->sx / n, my = m->sy / n;
    double suu = m->sxx - m->sx * mx, suv = m->sxy - m->sx * my, svv = m->syy - m->sy * my;
    double vt = gx * gx * suu + 2 * gx * gy * suv + gy * gy * svv;
    double ch = 0;
    if (!(vt > 0)) return;
    p->gx = gx, p->gy = gy, p->mx = mx, p->my = my;
    for (int c = 0; c < 3; c++) {
        double scu = m->sc[c][0] - m->s[c] * mx, scv = m->sc[c][1] - m->s[c] * my;
        p->sl[c] = (gx * scu + gy * scv) / vt;
    }
    /* the extent along it, over the drawn box */
    double cx[4] = {X0, X1 + 1, X0, X1 + 1}, cy[4] = {Y0, Y0, Y1 + 1, Y1 + 1};
    for (int c = 0; c < 4; c++) {
        double t = gx * (cx[c] - mx) + gy * (cy[c] - my);
        if (!c || t < p->t0) p->t0 = t;
        if (!c || t > p->t1) p->t1 = t;
    }
    if (none) seen_extent(q, rgb, lbl, none, w, r, p);
    /* the change across the region's own pixels (its spread along g) */
    double sd = sqrt(vt / n);
    for (int c = 0; c < 3; c++) {
        double d = fabs(p->sl[c]) * 4 * sd;
        if (d > ch) ch = d;
    }
    p->lin = ch >= 3 && p->t1 > p->t0;
}

/* writes the gradient element (if any), k units to a pixel, and the fill attribute's value into fill[]. Returns how many. */
static int put_paint(sbuf *sb, const area_paint *p, double k, int gid, char *fill, size_t fn) {
    if (!p->lin) {
        sbuf c = {0};
        put_hex(&c, p->mean);
        snprintf(fill, fn, "%s", c.p);
        free(c.p);
        return 0;
    }
    /* stops at the ends, and where a channel reaches 0 or 255 between them */
    double ts[16];
    int nt = 0;
    ts[nt++] = p->t0;
    ts[nt++] = p->t1;
    for (int c = 0; c < 3; c++)
        if (p->sl[c] != 0)
            for (int e = 0; e < 2; e++) {
                double t = ((e ? 255.0 : 0.0) - p->mean[c]) / p->sl[c];
                if (t > p->t0 && t < p->t1) ts[nt++] = t;
            }
    qsort(ts, (size_t)nt, sizeof(double), cmp_dbl);
    sb_printf(sb, "<linearGradient id=\"g%d\" gradientUnits=\"userSpaceOnUse\" x1=\"", gid);
    sb_num(sb, (p->mx + p->gx * p->t0) * k);
    sb_str(sb, "\" y1=\"");
    sb_num(sb, (p->my + p->gy * p->t0) * k);
    sb_str(sb, "\" x2=\"");
    sb_num(sb, (p->mx + p->gx * p->t1) * k);
    sb_str(sb, "\" y2=\"");
    sb_num(sb, (p->my + p->gy * p->t1) * k);
    sb_str(sb, "\">");
    double prev = -1;
    for (int e = 0; e < nt; e++) {
        double off = (ts[e] - p->t0) / (p->t1 - p->t0);
        off = floor(off * 10000 + 0.5) / 10000;
        if (off <= prev) continue;
        prev = off;
        double col[3];
        for (int c = 0; c < 3; c++) {
            col[c] = p->mean[c] + p->sl[c] * ts[e];
            col[c] = col[c] < p->lo[c] ? p->lo[c] : col[c] > p->hi[c] ? p->hi[c] : col[c];
        }
        sb_printf(sb, "<stop offset=\"%.4g\" stop-color=\"", off);
        put_hex(sb, col);
        sb_str(sb, "\"/>");
    }
    sb_str(sb, "</linearGradient>\n");
    snprintf(fill, fn, "url(#g%d)", gid);
    return 1;
}

typedef struct {
    long filled;
    int first, id;
} oent;

/* drawing order: the largest filled area first, then the first pixel in raster order */
static int cmp_order(const void *x, const void *y) {
    const oent *a = x, *b = y;
    if (a->filled != b->filled) return a->filled > b->filled ? -1 : 1;
    return a->first < b->first ? -1 : a->first > b->first;
}

void b1u_ntrace_defaults(b1u_ntrace_opts *o) {
    memset(o, 0, sizeof *o);
    o->mode = 0;
    o->detail = 0.5f;
    o->tolerance = 0.6f;
    o->smooth = 4;
    o->zoom = 1;
    o->enlarge = 1;
    o->soft = 1;
}

/* fill the holes of mask m (mw x mh, padded): the empty pixels 8-connected to the padding are
 * outside, every other one is set to v. Returns the count set. stack holds mw*mh ints. */
long fill_holes(uint8_t *m, int mw, int mh, int *stack, uint8_t v) {
    size_t np = (size_t)mw * mh;
    /* mark outside with 255 */
    int sp = 0;
    m[0] = 255;
    stack[sp++] = 0;
    while (sp) {
        int i = stack[--sp], x = i % mw, y = i / mw;
        for (int dy = -1; dy <= 1; dy++)
            for (int dx = -1; dx <= 1; dx++) {
                int xx = x + dx, yy = y + dy;
                if ((!dx && !dy) || xx < 0 || yy < 0 || xx >= mw || yy >= mh) continue;
                int j = yy * mw + xx;
                if (m[j]) continue;
                m[j] = 255;
                stack[sp++] = j;
            }
    }
    long cnt = 0;
    for (size_t i = 0; i < np; i++) {
        if (m[i] == 255) m[i] = 0;
        else if (!m[i]) {
            m[i] = v;
            cnt++;
        }
    }
    return cnt;
}

void put_move(sbuf *sb, pt p, double k) { sb_str(sb, "M"), sb_num(sb, p.x * k), sb_str(sb, " "), sb_num(sb, p.y * k); }

void put_run(sbuf *sb, const bezv *bv, double k, int to_close, int *segs) {
    char last = 'M';
    for (int b = 0; b < bv->n; b++) {
        const bez *z = &bv->b[b];
        if (z->line && to_close && b == bv->n - 1) break;
        char op = z->line ? 'L' : 'C';
        sb_str(sb, last == op ? " " : z->line ? "L" : "C");
        last = op;
        for (int c = z->line ? 3 : 1; c < 4; c++) {
            if (!z->line && c > 1) sb_str(sb, " ");
            sb_num(sb, z->p[c].x * k), sb_str(sb, " "), sb_num(sb, z->p[c].y * k);
        }
        if (segs) ++*segs;
    }
}

int put_outlines(sbuf *sb, uint8_t *m, int mw, int mh, int x0, int y0, int W, int H, int passes, double tol, double k, int *segs) {
    int n = 0, any = 0;
    ptv v = {0};
    bezv bv = {0};
    for (int i = 0; i < mw * mh; i++) any |= m[i] == 2;
    uint8_t *one = any ? malloc((size_t)mw * mh) : NULL;
    int *list = any ? malloc(sizeof(int) * (size_t)mw * mh) : NULL;
    for (int at = -1; at < mw * mh; at++) { /* round all of it, then round each hole */
        if (at >= 0 && (!any || m[at] != 2)) continue;
        if (at >= 0) {
            int a = 0, b = 0;
            memset(one, 0, (size_t)mw * mh);
            one[at] = 1, m[at] = 3, list[b++] = at;
            while (a < b) {
                int i = list[a++];
                const int to[4] = {i - 1, i + 1, i - mw, i + mw};
                for (int q = 0; q < 4; q++)
                    if (m[to[q]] == 2) one[to[q]] = 1, m[to[q]] = 3, list[b++] = to[q];
            }
        }
        trace_outline(at < 0 ? m : one, mw, mh, x0, y0, &v);
        if (v.n < 4) continue;
        fit_outline(&v, W, H, passes, tol, &bv);
        if (!bv.n) continue;
        put_move(sb, bv.b[0].p[0], k), put_run(sb, &bv, k, 1, segs), sb_str(sb, "Z");
        n++;
    }
    free(v.p), free(bv.b), free(one), free(list);
    return n;
}

enum { UNDER = 2 }; /* a region is drawn so many pixels under those after it */

/* what an outline is traced with */
typedef struct {
    const int *lbl;
    int w, h;
    const regions_opts *o;
    const rinfo *ri;
    const region_facts *f;
    uint8_t *in; /* 1 for the regions it goes round */
    uint8_t *m, *m2;
    int *stack;
} outliner;

/* the box of a region with the pixels it is grown by */
static void drawn_box(const rinfo *q, int w, int h, int *b) {
    b[0] = q->x0 - UNDER < 0 ? 0 : q->x0 - UNDER, b[1] = q->y0 - UNDER < 0 ? 0 : q->y0 - UNDER;
    b[2] = q->x1 + UNDER > w - 1 ? w - 1 : q->x1 + UNDER, b[3] = q->y1 + UNDER > h - 1 ? h - 1 : q->y1 + UNDER;
}

/* fill the holes of m, of which others are drawn over (their places are 1 then); where something is not, and what lies under
 * all of it is to be seen, the hole stays one: 2 */
static void fill_drawn(const outliner *K, uint8_t *m, int mw, int mh, int X0, int Y0) {
    fill_holes(m, mw, mh, K->stack, K->o->open ? 4 : 1);
    for (int i = 0; i < mw * mh && K->o->open; i++) {
        if (m[i] != 4) continue;
        int a = 0, b = 0, open = 0;
        m[i] = 5, K->stack[b++] = i;
        while (a < b) {
            int j = K->stack[a++], l = K->lbl[(size_t)(Y0 + j / mw - 1) * K->w + (size_t)(X0 + j % mw - 1)];
            const int to[4] = {j - 1, j + 1, j - mw, j + mw};
            open |= l < 0 || !K->f[l].drawn;
            for (int q = 0; q < 4; q++)
                if (m[to[q]] == 4) m[to[q]] = 5, K->stack[b++] = to[q];
        }
        for (int j = 0; j < b; j++) m[K->stack[j]] = open ? 2 : 1;
    }
}

/* the outline of the regions that are in, within the box b (grown already), under those that are drawn after `rank`, as path
 * data. Returns how many outlines: 0, there is none; more than one, it has holes. */
static int outline(outliner *K, const int *b, int rank, sbuf *d, int *segs) {
    int w = K->w, X0 = b[0], Y0 = b[1], X1 = b[2], Y1 = b[3], mw = X1 - X0 + 3, mh = Y1 - Y0 + 3;
    uint8_t *m = K->m, *m2 = K->m2;
    memset(m, 0, (size_t)mw * mh);
    for (int y = Y0; y <= Y1; y++)
        for (int x = X0; x <= X1; x++) {
            int l = K->lbl[(size_t)y * w + x];
            if (l >= 0 && K->in[l]) m[(size_t)(y - Y0 + 1) * mw + (x - X0 + 1)] = 1;
        }
    /* grow under the regions drawn later, a pixel per step through 4-neighbours */
    for (int step = 0; step < UNDER; step++) {
        memcpy(m2, m, (size_t)mw * mh);
        for (int y = Y0; y <= Y1; y++)
            for (int x = X0; x <= X1; x++) {
                size_t li = (size_t)(y - Y0 + 1) * mw + (x - X0 + 1);
                if (m[li]) continue;
                int l = K->lbl[(size_t)y * w + x];
                if (l < 0 || K->ri[l].rank <= rank) continue;
                if (m[li - 1] || m[li + 1] || m[li - (size_t)mw] || m[li + (size_t)mw]) m2[li] = 1;
            }
        memcpy(m, m2, (size_t)mw * mh);
    }
    fill_drawn(K, m, mw, mh, X0, Y0);
    return put_outlines(d, m, mw, mh, X0 - 1, Y0 - 1, w, K->h, K->o->passes, K->o->tol, K->o->k, segs);
}

/* region r as a path; its paint is written before it unless fill says what it is. Returns the paths. */
static int put_region(sbuf *sb, outliner *K, const area_paint *p, int r, const char *fill, int *segs, int *gid) {
    int b[4];
    char own[32];
    sbuf d = {0};
    drawn_box(&K->ri[r], K->w, K->h, b);
    K->in[r] = 1;
    int n = outline(K, b, K->ri[r].rank, &d, segs);
    K->in[r] = 0;
    if (n) {
        if (!fill) *gid += put_paint(sb, p, K->o->k, *gid, own, sizeof own);
        sb_printf(sb, "<path fill=\"%s\"%s d=\"", fill ? fill : own, n > 1 ? " fill-rule=\"evenodd\"" : ""), sb_put(sb, d.p, d.n), sb_str(sb, "\"/>\n");
    }
    free(d.p);
    return n > 0;
}

/* a group of regions with soft borders (src/svg/soft.c), and the same regions as they are, not shown */
static int put_group(sbuf *sb, outliner *K, const soft_in *in, const soft_group *g, int *segs, int *gid) {
    int b[4] = {K->w, K->h, -1, -1}, last = 0, paths = 0;
    char(*fill)[32] = malloc(32 * (size_t)g->n);
    sbuf d = {0};
    for (int i = 0; i < g->n; i++) {
        int r = g->p[i].r, a[4];
        drawn_box(&K->ri[r], K->w, K->h, a);
        for (int c = 0; c < 2; c++) b[c] = a[c] < b[c] ? a[c] : b[c], b[c + 2] = a[c + 2] > b[c + 2] ? a[c + 2] : b[c + 2];
        K->in[r] = 1, last = K->ri[r].rank > last ? K->ri[r].rank : last;
        *gid += put_paint(sb, &in->f[r].p, K->o->k, *gid, fill[i], 32);
    }
    int n = outline(K, b, last, &d, segs);
    for (int i = 0; i < g->n; i++) K->in[g->p[i].r] = 0;
    if (n) put_soft(sb, in, g, (const char(*)[32])fill, d.p, n > 1, &K->o->soft[0], &K->o->soft[1]);
    flat_from(sb);
    for (int i = 0; i < g->n; i++) paths += put_region(sb, K, NULL, g->p[i].r, fill[i], segs, gid);
    sb_str(sb, "</g>\n");
    free(d.p), free(fill);
    return paths;
}

int put_regions(sbuf *sb, const uint8_t *rgb, const int *lbl, int nreg, int w, int h, const regions_opts *o, int *segs, int *gid) {
    /* region facts */
    rinfo *ri = calloc((size_t)nreg + 1, sizeof(rinfo));
    for (int r = 0; r < nreg; r++) ri[r].x0 = w, ri[r].y0 = h, ri[r].x1 = -1, ri[r].y1 = -1, ri[r].first = -1;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            size_t i = (size_t)y * w + x;
            if (lbl[i] < 0) continue;
            rinfo *r = &ri[lbl[i]];
            if (r->first < 0) r->first = (int)i;
            r->n++;
            if (x < r->x0) r->x0 = x;
            if (x > r->x1) r->x1 = x;
            if (y < r->y0) r->y0 = y;
            if (y > r->y1) r->y1 = y;
            if (o->none && o->none[i]) continue;
            float cf[3] = {rgb[3 * i], rgb[3 * i + 1], rgb[3 * i + 2]};
            mom_pixel(&r->all, x, y, cf);
            int in = x > 0 && y > 0 && x + 1 < w && y + 1 < h && lbl[i - 1] == lbl[i] && lbl[i + 1] == lbl[i] && lbl[i - (size_t)w] == lbl[i] &&
                     lbl[i + (size_t)w] == lbl[i];
            if (in) mom_pixel(&r->in, x, y, cf);
        }
    /* filled areas */
    int bw = w + 2 * UNDER + 2, bh = h + 2 * UNDER + 2, paths = 0;
    outliner K = {.lbl = lbl, .w = w, .h = h, .o = o, .ri = ri, .in = calloc((size_t)nreg + 1, 1), .m = malloc((size_t)bw * bh), .m2 = malloc((size_t)bw * bh)};
    K.stack = malloc(sizeof(int) * (size_t)bw * bh + 16);
    region_facts *f = calloc((size_t)nreg + 1, sizeof(region_facts));
    K.f = f;
    for (int r = 0; r < nreg; r++) {
        rinfo *q = &ri[r];
        int mw = q->x1 - q->x0 + 3, mh = q->y1 - q->y0 + 3, b[4];
        if (q->n < 1) continue;
        memset(K.m, 0, (size_t)mw * mh);
        for (int y = q->y0; y <= q->y1; y++)
            for (int x = q->x0; x <= q->x1; x++)
                if (lbl[(size_t)y * w + x] == r) K.m[(size_t)(y - q->y0 + 1) * mw + (x - q->x0 + 1)] = 1;
        q->filled = q->n + fill_holes(K.m, mw, mh, K.stack, 1);
        f[r] = (region_facts){.x0 = q->x0, .y0 = q->y0, .x1 = q->x1, .y1 = q->y1, .first = q->first, .filled = q->filled, .drawn = q->all.n >= 1 && !(o->skip && o->skip[r])};
        if (!f[r].drawn) continue;
        drawn_box(q, w, h, b);
        find_paint(&f[r].p, q, b[0], b[1], b[2], b[3], o->nlin, rgb, lbl, o->none, w, r);
    }
    /* the regions between which the picture has no edge */
    soft_in in = {.rgb = rgb, .none = o->none, .lbl = lbl, .w = w, .h = h, .n = nreg, .f = f, .c = o->unit, .k = o->k, .tol = o->tol, .passes = o->passes};
    soft_group *g = NULL;
    int ng = o->soft && o->none ? soft_groups(&in, &g) : 0, no = 0, rank = 0;
    /* the order: largest first, a group as large as what it covers */
    oent *oe = malloc(sizeof(oent) * (size_t)(nreg + 1));
    uint8_t *grouped = calloc((size_t)nreg + 1, 1);
    for (int j = 0; j < ng; j++) {
        soft_group *q = &g[j];
        int mw = q->x1 - q->x0 + 3, mh = q->y1 - q->y0 + 3, n = 0, first = w * h;
        for (int i = 0; i < q->n; i++) {
            const rinfo *p = &ri[q->p[i].r];
            K.in[q->p[i].r] = grouped[q->p[i].r] = 1, n += p->n, first = p->first < first ? p->first : first;
        }
        memset(K.m, 0, (size_t)mw * mh);
        for (int y = q->y0; y <= q->y1; y++)
            for (int x = q->x0; x <= q->x1; x++)
                if (lbl[(size_t)y * w + x] >= 0 && K.in[lbl[(size_t)y * w + x]]) K.m[(size_t)(y - q->y0 + 1) * mw + (x - q->x0 + 1)] = 1;
        for (int i = 0; i < q->n; i++) K.in[q->p[i].r] = 0;
        oe[no++] = (oent){n + fill_holes(K.m, mw, mh, K.stack, 1), first, nreg + j};
    }
    for (int r = 0; r < nreg; r++)
        if (!grouped[r]) oe[no++] = (oent){ri[r].filled, ri[r].first, r};
    qsort(oe, (size_t)no, sizeof(oent), cmp_order);
    for (int i = 0; i < no; i++) {
        if (oe[i].id < nreg) ri[oe[i].id].rank = rank++;
        else
            for (int j = 0; j < g[oe[i].id - nreg].n; j++) ri[g[oe[i].id - nreg].p[j].r].rank = rank++;
    }
    /* trace and fit, in that order */
    for (int i = 0; i < no; i++) {
        int r = oe[i].id;
        if (r >= nreg) paths += put_group(sb, &K, &in, &g[r - nreg], segs, gid);
        else if (f[r].drawn) paths += put_region(sb, &K, &f[r].p, r, NULL, segs, gid);
    }
    soft_free(g, ng);
    free(K.in), free(K.m), free(K.m2), free(K.stack), free(oe), free(grouped), free(f), free(ri);
    return paths;
}

char *b1u_ntrace(const uint8_t *rgba, int w, int h, const b1u_ntrace_opts *opt, size_t *len, b1u_ntrace_stats *st) {
    b1u_ntrace_opts o;
    if (opt) o = *opt;
    else b1u_ntrace_defaults(&o);
    if (st) memset(st, 0, sizeof *st);
    if (len) *len = 0;
    if (w <= 0 || h <= 0 || (size_t)w * h > (size_t)1 << 28) return NULL;
    size_t np = (size_t)w * h;
    labtab *T = malloc(sizeof(labtab));
    float *lab = malloc(sizeof(float) * 3 * np), *tmp = malloc(sizeof(float) * 3 * np);
    uint8_t *rgb = malloc(3 * np);
    int *lbl = malloc(sizeof(int) * np);
    if (!T || !lab || !tmp || !rgb || !lbl) {
        free(T), free(lab), free(tmp), free(rgb), free(lbl);
        return NULL;
    }
    labtab_init(T);
    /* over white where transparent */
    for (size_t i = 0; i < np; i++) {
        int a = rgba[4 * i + 3];
        for (int c = 0; c < 3; c++) rgb[3 * i + c] = (uint8_t)((rgba[4 * i + c] * a + 255 * (255 - a) + 127) / 255);
        to_lab(T, rgb[3 * i], rgb[3 * i + 1], rgb[3 * i + 2], lab + 3 * i);
    }
    int mode = o.mode;
    if (mode == 0) mode = looks_like_line_art(lab, w, h) ? 2 : 1;
    if (mode == B1U_NTRACE_INK) {
        free(lab), free(tmp), free(lbl);
        char *r = trace_ink(T, rgb, w, h, &o, st, len);
        free(T), free(rgb);
        return r;
    }
    if (mode == 2) {
        char *r = trace_lines(rgb, lab, w, h, &o, st, len);
        free(T), free(lab), free(tmp), free(rgb), free(lbl);
        return r;
    }
    /* clean */
    uint8_t *ln = malloc(np);
    dark_lines(lab, w, h, 8.0f, ln);
    bilateral(lab, tmp, w, h, 14.0f, ln);
    bilateral(tmp, lab, w, h, 10.0f, ln);
    /* cut: zones, then speckles and the Ward merge; detail 0.5 allows a merge to add about
     * area/200 squared L*a*b* units of error, detail 0 about twice that, detail 1 a third */
    float det = o.detail < 0 ? 0 : o.detail > 1 ? 1 : o.detail;
    double area = (double)np, f = (1.6 - det) * (1.6 - det) / 1.21;
    int min_area = (int)(area / 20000.0 * (1.6 - det) + 6), min_line = 6;
    double ward_max = area / 200.0 * f, nlin = 24;
    flat_zones(lab, w, h, 4.0f, ln, lbl);
    int nreg = merge_regions(lab, ln, w, h, lbl, min_area, min_line, ward_max, 22.0f, nlin);
    /* out */
    sbuf sb = {0};
    sb_printf(&sb, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"%d\" height=\"%d\" viewBox=\"0 0 %d %d\">\n", w, h, w, h);
    sb_printf(&sb, "<!-- traced by the B1U native tracer (no model): %d colour regions, stacked largest first -->\n", nreg);
    regions_opts ro = {.k = 1, .tol = o.tolerance > 0.05f ? o.tolerance : 0.05, .nlin = nlin, .passes = (int)(o.smooth + 0.5f)};
    int segs = 0, ngrad = 0, paths = put_regions(&sb, rgb, lbl, nreg, w, h, &ro, &segs, &ngrad);
    sb_str(&sb, "</svg>\n");
    if (st) {
        st->mode = 1;
        st->regions = nreg;
        st->paths = paths;
        st->segments = segs;
        st->gradients = ngrad;
    }
    free(T), free(lab), free(tmp), free(rgb), free(lbl), free(ln);
    if (len) *len = sb.n;
    return sb.p;
}
