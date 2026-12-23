/*
 * Soft shading in traced drawings (docs/VECTOR.md).
 *
 * The tracer cuts a picture into areas, each of one colour or one gradient. A wall that goes slowly from light to dark comes
 * out as bands that way, with contours where the painter drew none. So the borders between areas are measured in the picture,
 * and those that are soft there are drawn soft:
 * 1. Where two areas meet, clear of the ink, the step between their paints over the slope of the picture there tells how far
 *    the change is spread (seams_of).
 * 2. Areas that meet softly are a group: the borders that show most first, and never across one that is an edge (groups_of).
 * 3. A group is drawn as one thing, cut out along its outline: the largest of its areas all over, and the others on it, each
 *    blurred as much as its borders are (lay). They reach beyond the outline, and under those that lie on them, so they fade
 *    only where they meet.
 * 4. That is kept if it comes nearer to the picture than the flat areas do.
 * The flat areas stay in the drawing, not shown, for whoever has to tell one from the other (soft_off).
 * Deterministic: only + - * / and sqrt, and nt_exp; one thread.
 */
#include "nt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* lengths are in the drawing's units, steps of colour in levels of 255 */
#define SOFT 1.0     /* a border whose change is spread (sigma) as far as this or farther is soft: drawn edges come out at 0.4 to 0.8 */
#define HARD 0.9     /* a place of one where it is spread less than this is an edge */
#define EDGE 4.0     /* what steps by less than this, on the average, is no edge */
#define MUCH 24.0    /* step times length of the edges two areas in a group may have between them at most, or a quarter of their soft border's */
#define LEAST 0.9    /* what is less soft than this is drawn with an edge */
#define SPREAD 2.5066 /* the square root of 2 pi: a step over its greatest slope is so many sigmas */
#define REST 2.2     /* so many sigmas from its border an area is all there, or nearly */
#define STEP 1.0     /* a wrong step from a pixel to the next counts as much as so many units of a colour that is off by it */

enum { ROUNDS = 8 }; /* so often a group is laid at most, until none of its parts is worse for being soft */

/* the change of colour at one place between two regions, and along the whole border between them */
typedef struct {
    int a, b, at;
    float s, g; /* the step between their paints, and how much the picture changes per pixel in that direction */
} place;

typedef struct {
    int a, b, n;
    double s, s2, sg, hard; /* sums of s, s * s, s * g, and of s where there is an edge */
} seam;

static int cmp_place(const void *x, const void *y) {
    const place *p = x, *q = y;
    if (p->a != q->a) return p->a < q->a ? -1 : 1;
    if (p->b != q->b) return p->b < q->b ? -1 : 1;
    return p->at < q->at ? -1 : p->at > q->at;
}

/* those with the most to be seen first */
static int cmp_seam(const void *x, const void *y) {
    const seam *p = x, *q = y;
    if (p->s != q->s) return p->s > q->s ? -1 : 1;
    if (p->a != q->a) return p->a < q->a ? -1 : 1;
    return p->b < q->b ? -1 : p->b > q->b;
}

void paint_at(const area_paint *p, double x, double y, double *c) {
    double t = p->lin ? p->gx * (x - p->mx) + p->gy * (y - p->my) : 0;
    if (p->lin) t = t < p->t0 ? p->t0 : t > p->t1 ? p->t1 : t;
    for (int k = 0; k < 3; k++) {
        double v = p->mean[k] + (p->lin ? p->sl[k] * t : 0);
        c[k] = v < p->lo[k] ? p->lo[k] : v > p->hi[k] ? p->hi[k] : v;
    }
}

/* how much the picture changes to a pixel from (x0, y0) to (x1, y1), held to its edges, in the direction u */
static double slope(const soft_in *in, int x0, int y0, int x1, int y1, const double *u) {
    x0 = x0 < 0 ? 0 : x0, y0 = y0 < 0 ? 0 : y0, x1 = x1 >= in->w ? in->w - 1 : x1, y1 = y1 >= in->h ? in->h - 1 : y1;
    const uint8_t *p = in->rgb + 3 * ((size_t)y0 * (size_t)in->w + (size_t)x0), *q = in->rgb + 3 * ((size_t)y1 * (size_t)in->w + (size_t)x1);
    int l = x1 - x0 + y1 - y0;
    return l > 0 ? ((q[0] - p[0]) * u[0] + (q[1] - p[1]) * u[1] + (q[2] - p[2]) * u[2]) / l : 0;
}

/* the borders between the regions that have a colour, sorted by the two */
static int seams_of(const soft_in *in, seam **out) {
    int w = in->w, h = in->h, R = (int)(in->c + 0.5), n = 0, cap = 0, ns = 0;
    place *v = NULL;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            for (int d = 0; d < 2; d++) {
                int X = x + !d, Y = y + d, i = y * w + x, j = Y * w + X;
                if (X >= w || Y >= h || in->lbl[i] == in->lbl[j] || in->lbl[i] < 0 || in->lbl[j] < 0 || in->none[i] || in->none[j]) continue;
                int a = in->lbl[i], b = in->lbl[j];
                if (!in->f[a].drawn || !in->f[b].drawn) continue;
                double p[3], q[3], s = 0;
                paint_at(&in->f[a].p, (x + X) / 2.0, (y + Y) / 2.0, p), paint_at(&in->f[b].p, (x + X) / 2.0, (y + Y) / 2.0, q);
                for (int k = 0; k < 3; k++) q[k] -= p[k], s += q[k] * q[k];
                s = sqrt(s);
                for (int k = 0; k < 3; k++) q[k] /= s > 1e-6 ? s : 1e-6;
                double gx = d ? slope(in, x - R, y, x + R, y, q) : slope(in, x - R + 1, y, X + R - 1, y, q);
                double gy = d ? slope(in, x, y - R + 1, x, Y + R - 1, q) : slope(in, x, y - R, x, y + R, q);
                if (n == cap) v = realloc(v, sizeof(place) * (size_t)(cap = cap ? 2 * cap : 4096));
                v[n++] = (place){a < b ? a : b, a < b ? b : a, 2 * i + d, (float)s, (float)sqrt(gx * gx + gy * gy)};
            }
    if (n) qsort(v, (size_t)n, sizeof(place), cmp_place);
    seam *S = malloc(sizeof(seam) * (size_t)(n + 1));
    for (int i = 0; i < n; i++) {
        if (!i || v[i].a != v[i - 1].a || v[i].b != v[i - 1].b) S[ns++] = (seam){.a = v[i].a, .b = v[i].b};
        seam *q = &S[ns - 1];
        double s = v[i].s, g = v[i].g;
        q->n++, q->s += s, q->s2 += s * s, q->sg += s * g;
        if (s < HARD * in->c * SPREAD * g) q->hard += s;
    }
    free(v);
    *out = S;
    return ns;
}

/* how far the change along a border is spread, in pixels: a long way where the picture hardly changes at all */
static double spread(double s2, double sg) { return s2 / (SPREAD * (sg > 1e-3 * s2 ? sg : 1e-3 * s2 + 1e-9)); }

static int root(int *up, int i) {
    while (up[i] != i) i = up[i] = up[up[i]];
    return i;
}

/* up: per region the first region of its group */
static void groups_of(const soft_in *in, seam *S, int ns, int *up) {
    qsort(S, (size_t)ns, sizeof(seam), cmp_seam);
    uint8_t *edge = malloc((size_t)ns + 1);
    for (int i = 0; i < in->n; i++) up[i] = i;
    for (int i = 0; i < ns; i++) edge[i] = !(spread(S[i].s2, S[i].sg) >= SOFT * in->c && S[i].hard < 0.4 * S[i].s);
    for (int i = 0; i < ns; i++) {
        if (edge[i]) continue;
        int a = root(up, S[i].a), b = root(up, S[i].b);
        double bad = 0;
        if (a == b) continue;
        for (int j = 0; j < ns; j++) {
            if (!edge[j] || S[j].s < EDGE * S[j].n || S[j].n < 2 * in->c) continue;
            int p = root(up, S[j].a), q = root(up, S[j].b);
            if ((p == a && q == b) || (p == b && q == a)) bad += S[j].s;
        }
        if (bad > MUCH * in->c && bad > 0.25 * S[i].s) continue;
        up[a > b ? a : b] = a < b ? a : b;
    }
    free(edge);
}

/* drawing order: the largest filled area first, then the first pixel in raster order */
typedef struct {
    long filled;
    int first, r;
} member;

static int cmp_member(const void *x, const void *y) {
    const member *a = x, *b = y;
    if (a->filled != b->filled) return a->filled > b->filled ? -1 : 1;
    return a->first < b->first ? -1 : a->first > b->first;
}

/* the sheet a group is laid on: the box of its regions and some more all round, which may reach out of the picture */
typedef struct {
    int x0, y0, w, h;
    uint8_t *has; /* 1: a pixel of the group's; 2: one whose colour is its own */
    int *part;    /* which of its parts is nearest */
    float *far;   /* and how far that is: 0 in the group */
    float *c;     /* the colours so far */
    float *flat;  /* the colours of the regions as they are, less the picture's */
} bench;

/* Part k of a group as it has to be drawn, 1 in m (w x h, its corner at x0, y0, with an empty rim): where it is the nearest
 * part, as far out as it blurs from, and under the parts drawn later, as far in as it takes for the two of them. Its holes are
 * filled, but for those in which earlier parts lie: 2. first_x, first_y: a pixel of its region. */
static void part_mask(const bench *B, const soft_group *G, int k, int first_x, int first_y, uint8_t *m, int x0, int y0, int w, int h) {
    size_t n = (size_t)w * (size_t)h;
    double reach = 3 * G->p[k].by + 2;
    float *d2 = malloc(sizeof(float) * n);
    int *list = malloc(sizeof(int) * n);
#define AT(X, Y) ((size_t)((Y) + y0 - B->y0) * (size_t)B->w + (size_t)((X) + x0 - B->x0))
#define ON(X, Y) ((X) + x0 >= B->x0 && (Y) + y0 >= B->y0 && (X) + x0 < B->x0 + B->w && (Y) + y0 < B->y0 + B->h)
    memset(m, 0, n);
    for (int y = 1; y + 1 < h; y++)
        for (int x = 1; x + 1 < w; x++)
            if (ON(x, y)) m[(size_t)y * (size_t)w + (size_t)x] = B->part[AT(x, y)] == k && B->far[AT(x, y)] <= reach;
    distances(m, 0, w, h, d2);
    for (int y = 1; y + 1 < h; y++)
        for (int x = 1; x + 1 < w; x++) {
            size_t i = (size_t)y * (size_t)w + (size_t)x;
            if (m[i] || !ON(x, y) || B->part[AT(x, y)] <= k || B->far[AT(x, y)] > reach) continue;
            double by = G->p[B->part[AT(x, y)]].by, deep = REST * (by > G->p[k].by ? by : G->p[k].by) + 2;
            m[i] = d2[i] <= deep * deep;
        }
    /* what hangs together with the region itself: 2 */
    int a = 0, b = 0, s = (first_y - y0) * w + first_x - x0;
    m[s] = 2, list[b++] = s;
    while (a < b) {
        int i = list[a++];
        const int to[4] = {i - 1, i + 1, i - w, i + w};
        for (int j = 0; j < 4; j++)
            if (m[to[j]] == 1) m[to[j]] = 2, list[b++] = to[j];
    }
    for (size_t i = 0; i < n; i++) m[i] = m[i] == 2;
    /* its holes: filled, unless an earlier part shows there */
    a = b = 0, m[0] = 3, list[b++] = 0;
    while (a < b) {
        int x = list[a] % w, y = list[a] / w;
        a++;
        for (int j = 0; j < 8; j++) {
            int X = x + NX[j], Y = y + NY[j];
            if (X >= 0 && Y >= 0 && X < w && Y < h && !m[Y * w + X]) m[Y * w + X] = 3, list[b++] = Y * w + X;
        }
    }
    for (int i = 0; i < w * h; i++) {
        if (m[i]) continue;
        int keep = 0;
        a = b = 0, m[i] = 4, list[b++] = i;
        while (a < b) {
            int j = list[a++];
            const int to[4] = {j - 1, j + 1, j - w, j + w};
            keep |= ON(j % w, j / w) && B->part[AT(j % w, j / w)] < k && B->far[AT(j % w, j / w)] <= reach;
            for (int q = 0; q < 4; q++)
                if (!m[to[q]]) m[to[q]] = 4, list[b++] = to[q];
        }
        for (int j = 0; j < b; j++) m[list[j]] = keep ? 5 : 1;
    }
#undef AT
#undef ON
    for (size_t i = 0; i < n; i++) m[i] = m[i] == 1 ? 1 : m[i] == 5 ? 2 : 0;
    free(d2), free(list);
}

/* how soft each part of a group is, by its borders with the earlier ones, and what is tried when that is too much for it: half
 * as wide as it is itself, and an edge; at: per region its place in the group, or -1 */
static void how_soft(const soft_in *in, soft_group *G, const int *at, const seam *S, int ns) {
    double *sum = calloc(2 * (size_t)G->n, sizeof(double));
    for (int i = 0; i < ns; i++) {
        int a = at[S[i].a], b = at[S[i].b], k = a > b ? a : b;
        if (a >= 0 && b >= 0) sum[2 * k] += S[i].s2, sum[2 * k + 1] += S[i].sg;
    }
    for (int k = 1; k < G->n; k++) {
        const region_facts *f = &in->f[G->p[k].r];
        double by = sum[2 * k] > 0 ? spread(sum[2 * k], sum[2 * k + 1]) : 0, wide = 0;
        if (by < LEAST * in->c) continue;
        int w = f->x1 - f->x0 + 1, h = f->y1 - f->y0 + 1;
        uint8_t *m = malloc((size_t)w * (size_t)h);
        float *d2 = malloc(sizeof(float) * (size_t)w * (size_t)h);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) m[y * w + x] = in->lbl[(size_t)(y + f->y0) * (size_t)in->w + (size_t)(x + f->x0)] == G->p[k].r;
        distances(m, 1, w, h, d2);
        for (int i = 0; i < w * h; i++)
            if (m[i] && d2[i] < 1e11f && d2[i] > wide) wide = d2[i];
        free(m), free(d2);
        wide = 0.5 * sqrt(wide) + 0.35 * in->c;
        G->p[k].by = by, G->p[k].less = wide < 0.8 * by && wide >= LEAST * in->c ? wide : 0;
    }
    free(sum);
}

/* the sheet for a group: its regions and, all round them, which is nearest */
static void bench_make(bench *B, const soft_in *in, const soft_group *G, const int *at) {
    double most = 0;
    for (int k = 0; k < G->n; k++) most = G->p[k].by > most ? G->p[k].by : most;
    int pad = (int)(3 * most) + 4;
    *B = (bench){.x0 = G->x0 - pad, .y0 = G->y0 - pad, .w = G->x1 - G->x0 + 1 + 2 * pad, .h = G->y1 - G->y0 + 1 + 2 * pad};
    size_t n = (size_t)B->w * (size_t)B->h;
    int *near = malloc(sizeof(int) * n);
    B->has = calloc(n, 1), B->part = malloc(sizeof(int) * n), B->far = malloc(sizeof(float) * n), B->c = malloc(sizeof(float) * 3 * n);
    B->flat = calloc(3 * n, sizeof(float));
    for (int y = G->y0; y <= G->y1; y++)
        for (int x = G->x0; x <= G->x1; x++) {
            size_t i = (size_t)(y - B->y0) * (size_t)B->w + (size_t)(x - B->x0), j = (size_t)y * (size_t)in->w + (size_t)x;
            int l = in->lbl[j];
            if (l < 0 || at[l] < 0) continue;
            double q[3];
            B->has[i] = in->none[j] ? 1 : 2, B->part[i] = at[l], paint_at(&in->f[l].p, x, y, q);
            for (int k = 0; k < 3; k++) B->flat[3 * i + (size_t)k] = (float)q[k] - in->rgb[3 * j + (size_t)k];
        }
    nearest(B->has, B->w, B->h, near);
    for (size_t i = 0; i < n; i++) {
        double dx = (double)(i % (size_t)B->w) - near[i] % B->w, dy = (double)(i / (size_t)B->w) - near[i] / B->w;
        B->far[i] = (float)sqrt(dx * dx + dy * dy);
        if (!B->has[i]) B->part[i] = B->part[near[i]];
    }
    free(near);
}

static void bench_free(bench *B) { free(B->has), free(B->part), free(B->far), free(B->c), free(B->flat); }

/* the first part's colour all over the sheet */
static void lay_first(bench *B, const soft_in *in, const soft_group *G) {
    for (int y = 0; y < B->h; y++)
        for (int x = 0; x < B->w; x++) {
            double q[3];
            size_t i = (size_t)y * (size_t)B->w + (size_t)x;
            if (!B->has[i]) continue;
            paint_at(&in->f[G->p[0].r].p, x + B->x0, y + B->y0, q);
            for (int k = 0; k < 3; k++) B->c[3 * i + (size_t)k] = (float)q[k];
        }
}

/* part k on it, as soft as it is; its outline is left in the part. soft: gets the places where it is there in part only, as many as are returned. */
static int lay_part(bench *B, const soft_in *in, soft_group *G, int k, int **soft) {
    soft_part *p = &G->p[k];
    const region_facts *f = &in->f[p->r];
    double most = 0;
    for (int i = k; i < G->n; i++) most = G->p[i].by > most ? G->p[i].by : most;
    /* as far out of its box as it may have to reach, and an empty rim */
    int more = (int)(3 * p->by + 2) + (int)(REST * most + 2) + 3, x0 = f->x0 - more, y0 = f->y0 - more;
    int w = f->x1 + more + 1 - x0, h = f->y1 + more + 1 - y0, seen = 0, n = 0, cap = 0;
    size_t N = (size_t)w * (size_t)h;
    uint8_t *m = malloc(N);
    float *a = malloc(sizeof(float) * N), *tmp = malloc(sizeof(float) * N);
    sbuf d = {0};
    *soft = NULL;
    part_mask(B, G, k, f->first % in->w, f->first / in->w, m, x0, y0, w, h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            size_t i = (size_t)y * (size_t)w + (size_t)x;
            a[i] = m[i] == 1;
            if (!m[i]) continue;
            if (!seen) p->x0 = p->x1 = x + x0, p->y0 = p->y1 = y + y0;
            seen = 1;
            p->x0 = x + x0 < p->x0 ? x + x0 : p->x0, p->x1 = x + x0 > p->x1 ? x + x0 : p->x1, p->y1 = y + y0;
        }
    free(p->d), p->holes = put_outlines(&d, m, w, h, x0, y0, in->w, in->h, in->passes, in->tol + 0.25 * p->by, in->k, NULL) > 1, p->d = d.p;
    if (p->by > 0) blur(a, w, h, p->by, tmp);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int X = x + x0 - B->x0, Y = y + y0 - B->y0, at = Y * B->w + X;
            float t = a[(size_t)y * (size_t)w + (size_t)x];
            if (X < 0 || Y < 0 || X >= B->w || Y >= B->h || !(t > 0) || !B->has[at]) continue;
            double q[3];
            float *to = B->c + 3 * (size_t)at;
            paint_at(&f->p, x + x0, y + y0, q);
            for (int j = 0; j < 3; j++) to[j] += ((float)q[j] - to[j]) * t;
            if (t < 0.03f || t > 0.97f || B->has[at] < 2) continue;
            if (n == cap) *soft = realloc(*soft, sizeof(int) * (size_t)(cap = cap ? 2 * cap : 1024));
            (*soft)[n++] = at;
        }
    free(m), free(a), free(tmp);
    return n;
}

/* Per place of the group how much nearer to the picture what is laid is than the regions as they are: in its colour, and in
 * how that changes from there to the next places, which is what a contour is seen by. Returns the sum. */
static double nearer(const bench *B, const soft_in *in, float *won) {
    size_t n = (size_t)B->w * (size_t)B->h;
    float *off = calloc(3 * n, sizeof(float)), step = (float)(STEP * in->c);
    double sum = 0;
    for (size_t i = 0; i < n; i++) {
        size_t j = (i / (size_t)B->w + (size_t)B->y0) * (size_t)in->w + i % (size_t)B->w + (size_t)B->x0;
        for (size_t k = 0; k < 3 && B->has[i] == 2; k++) off[3 * i + k] = B->c[3 * i + k] - in->rgb[3 * j + k];
    }
    for (size_t i = 0; i < n; i++) {
        const float *f = B->flat + 3 * i, *g = off + 3 * i;
        won[i] = 0;
        if (B->has[i] < 2) continue;
        for (size_t k = 0; k < 3; k++) won[i] += fabsf(f[k]) - fabsf(g[k]);
        for (int d = 0; d < 2; d++) { /* the next one in the row, and in the column: there is one, the sheet has a rim */
            size_t to = d ? (size_t)B->w : 1;
            for (size_t k = 0; k < 3 && B->has[i + to] == 2; k++) won[i] += step * (fabsf(f[3 * to + k] - f[k]) - fabsf(g[3 * to + k] - g[k]));
        }
        sum += won[i];
    }
    free(off);
    return sum;
}

/* The parts of a group laid over one another, each as soft as its borders are; their outlines are left in them. A part round
 * which the picture is not met better that way than by an edge (a small thing would melt) is made less soft, or gets one, and
 * all are laid again. Returns 1 when some are soft in the end, and the whole is nearer to the picture than the regions as they are. */
static int lay(const soft_in *in, soft_group *G, const int *at, const seam *S, int ns) {
    G->x0 = in->w, G->y0 = in->h, G->x1 = G->y1 = -1;
    for (int k = 0; k < G->n; k++) {
        const region_facts *f = &in->f[G->p[k].r];
        G->x0 = f->x0 < G->x0 ? f->x0 : G->x0, G->y0 = f->y0 < G->y0 ? f->y0 : G->y0, G->x1 = f->x1 > G->x1 ? f->x1 : G->x1, G->y1 = f->y1 > G->y1 ? f->y1 : G->y1;
    }
    how_soft(in, G, at, S, ns);
    int **soft = calloc((size_t)G->n, sizeof *soft), *n = calloc((size_t)G->n, sizeof *n), any = 1, worse = 1;
    double gain = 0;
    for (int round = 0; round < ROUNDS && any && worse; round++) {
        bench B;
        bench_make(&B, in, G, at), lay_first(&B, in, G);
        for (int k = 1; k < G->n; k++) n[k] = lay_part(&B, in, G, k, &soft[k]);
        float *won = malloc(sizeof(float) * (size_t)B.w * (size_t)B.h);
        gain = nearer(&B, in, won), any = worse = 0;
        for (int k = 1; k < G->n; k++) {
            double by = 0;
            for (int i = 0; i < n[k]; i++) by += won[soft[k][i]];
            if (G->p[k].by > 0 && !(by > 0) && round + 1 < ROUNDS) G->p[k].by = G->p[k].less, G->p[k].less = 0, worse = 1;
            any |= G->p[k].by > 0;
            free(soft[k]), soft[k] = NULL;
        }
        free(won), bench_free(&B);
    }
    free(soft), free(n);
    return any && gain > 0;
}

void soft_free(soft_group *g, int n) {
    for (int i = 0; g && i < n; i++) {
        for (int k = 0; k < g[i].n; k++) free(g[i].p[k].d);
        free(g[i].p);
    }
    free(g);
}

int soft_groups(const soft_in *in, soft_group **out) {
    seam *S = NULL;
    int ns = seams_of(in, &S), ng = 0, *up = malloc(sizeof(int) * (size_t)(in->n + 1)), *at = malloc(sizeof(int) * (size_t)(in->n + 1));
    int *head = calloc((size_t)in->n + 1, sizeof(int));
    member *v = malloc(sizeof(member) * (size_t)(in->n + 1));
    groups_of(in, S, ns, up);
    for (int r = 0; r < in->n; r++) head[root(up, r)]++, at[r] = -1;
    soft_group *g = calloc((size_t)in->n / 2 + 1, sizeof *g);
    for (int t = 0; t < in->n; t++) {
        int m = 0;
        if (head[t] < 2) continue;
        for (int r = t; r < in->n; r++)
            if (root(up, r) == t) v[m++] = (member){in->f[r].filled, in->f[r].first, r};
        qsort(v, (size_t)m, sizeof(member), cmp_member);
        soft_group *q = &g[ng];
        q->n = m, q->p = calloc((size_t)m, sizeof(soft_part));
        for (int k = 0; k < m; k++) q->p[k].r = v[k].r, at[v[k].r] = k;
        if (lay(in, q, at, S, ns)) ng++;
        else {
            for (int k = 0; k < m; k++) free(q->p[k].d);
            free(q->p), memset(q, 0, sizeof *q);
        }
        for (int k = 0; k < m; k++) at[v[k].r] = -1;
    }
    free(S), free(up), free(at), free(head), free(v);
    *out = g;
    return ng;
}

/* ---------------------------------------------------------------- out */

static void put_box(sbuf *sb, double x0, double y0, double x1, double y1, double k) {
    sb_str(sb, " x=\""), sb_num(sb, x0 * k), sb_str(sb, "\" y=\""), sb_num(sb, y0 * k);
    sb_str(sb, "\" width=\""), sb_num(sb, (x1 - x0) * k), sb_str(sb, "\" height=\""), sb_num(sb, (y1 - y0) * k), sb_str(sb, "\"");
}

static const char SOFT_AT[] = "<g class=\"soft\">\n", SOFT_TO[] = "</g>\n</g>\n", FLAT_AT[] = "<g class=\"flat\" display=\"none\">\n", FLAT_ON[] = "<g class=\"flat\">\n";

void put_soft(sbuf *sb, const soft_in *in, const soft_group *g, const char (*fill)[32], const char *outline, int holes, int *groups, int *blurs) {
    double k = in->k;
    int first = *blurs;
    ++*groups;
    sb_str(sb, SOFT_AT), sb_printf(sb, "<clipPath id=\"soft-%d\"><path%s d=\"%s\"/></clipPath>\n", *groups, holes ? " clip-rule=\"evenodd\"" : "", outline);
    for (int i = 1; i < g->n; i++) {
        const soft_part *p = &g->p[i];
        double m = 3 * p->by + 2; /* what is seen of it, and what blurs into that */
        if (!(p->by > 0)) continue;
        double x0 = p->x0 - m, y0 = p->y0 - m, x1 = p->x1 + 1 + m, y1 = p->y1 + 1 + m;
        x0 = x0 < g->x0 - m ? g->x0 - m : x0, y0 = y0 < g->y0 - m ? g->y0 - m : y0, x1 = x1 > g->x1 + 1 + m ? g->x1 + 1 + m : x1, y1 = y1 > g->y1 + 1 + m ? g->y1 + 1 + m : y1;
        sb_printf(sb, "<filter id=\"blur-%d\" filterUnits=\"userSpaceOnUse\"", ++*blurs), put_box(sb, x0, y0, x1, y1, k);
        sb_str(sb, " color-interpolation-filters=\"sRGB\"><feGaussianBlur stdDeviation=\""), sb_num(sb, p->by * k), sb_str(sb, "\"/></filter>\n");
    }
    sb_printf(sb, "<g clip-path=\"url(#soft-%d)\">\n<rect", *groups), put_box(sb, g->x0 - 2, g->y0 - 2, g->x1 + 3, g->y1 + 3, k);
    sb_printf(sb, " fill=\"%s\"/>\n", fill[0]);
    for (int i = 1; i < g->n; i++) {
        const soft_part *p = &g->p[i];
        if (!p->d) continue;
        sb_printf(sb, "<path fill=\"%s\"", fill[i]);
        if (p->by > 0) sb_printf(sb, " filter=\"url(#blur-%d)\"", ++first);
        sb_str(sb, p->holes ? " fill-rule=\"evenodd\" d=\"" : " d=\""), sb_str(sb, p->d), sb_str(sb, "\"/>\n");
    }
    sb_str(sb, SOFT_TO);
}

void flat_from(sbuf *sb) { sb_str(sb, FLAT_AT); }

char *soft_off(const char *t, size_t n, size_t *len) {
    sbuf sb = {0};
    const char *end = t + n, *p = t, *s;
    if (!strstr(t, SOFT_AT)) return NULL;
    while ((s = strstr(p, SOFT_AT)) != NULL) {
        const char *e = strstr(s, SOFT_TO);
        if (!e) break;
        sb_put(&sb, p, (size_t)(s - p));
        p = e + strlen(SOFT_TO);
        if (strncmp(p, FLAT_AT, strlen(FLAT_AT))) continue;
        sb_str(&sb, FLAT_ON), p += strlen(FLAT_AT);
    }
    sb_put(&sb, p, (size_t)(end - p));
    *len = sb.n;
    return sb.p;
}
