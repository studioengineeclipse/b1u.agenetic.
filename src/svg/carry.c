/*
 * B1U carry (include/b1u/carry.h): the picture part-way between two keys, put together as cels are.
 *
 * The network's motion (b1u/flow.h) is worked out on the keys at half the size they come in, once for
 * half-way between them (see). As it is it cannot carry a drawing: it draws the lines of both keys
 * together, squeezing them, and swings by a pixel or two across every line. So it is worked over:
 * - what is the same in both keys, and said to move by a pixel or two, holds still (still_rows);
 * - it is calmed (calm): each place takes the mean of the motion round it, weighed by nearness, by how
 *   alike the motion is, so that a border between two moving parts stays, and by how much is drawn
 *   there, since lines know where they go and flat colour does not;
 * - it is made even (even): a thing goes straight from where it is in the first key to where it is in
 *   the second, and is a share t of the way at time t;
 * - where it bends the lines of the key, and near that where the keys do not agree, the drawing goes
 *   stiffly with what is round it and of the same thing (settle);
 * - flat colour goes with the lines nearest to it (spread). These two take turns, three times over.
 * Both keys are then carried by it, and where they differ each place is given to one of them
 * (choose): to the nearer key, unless the drawing is less torn with the other. Torn means that two
 * places side by side in the picture show what is not side by side in the key. A least cut weighs
 * that, the steps between the two keys, and what lies outside a key's frame against each other. (The
 * network has a word of its own on which key shows a thing; followed, it cuts lines to dashes.) Half-way
 * neither key is nearer: a place may go to either, and the picture is made of the one and of the other.
 * Where the drawing is torn or bent all the same, the network is asked in another way too (ASKS), and
 * the better answer is taken: the less torn and bent, and the one by which the two keys agree more.
 * Where the shot's other drawings show what of the picture is a painted ground that stands still
 * (b1u_carry_seen), only the cels over it are carried.
 *
 * Deterministic: + - * / and sqrt, fixed orders, and a cut that does not depend on how it is found.
 */
#include "b1u/carry.h"
#include "../core/cut.h"
#include "../core/rows.h"
#include "b1u/core.h"
#include "nt.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef float v4 __attribute__((vector_size(16)));

enum {
    CELL = 4,    /* a cell's side, in places (pixels of the small pictures) */
    REACH = 12,  /* how far calming looks, in places, and settling, in cells */
    SOFT = 18,   /* how far the border between the keys is softened where they agree */
    TIMES = 2,   /* calmings, one after the other */
    TWICE = 2,   /* one calming goes over it twice, the second time with the motion found by the first */
    ROUNDS = 3,  /* of settling */
    WALK = 16,   /* how many cells one may pass from one cell to another of the same thing */
    OUTER = 16,  /* so far outside a key's frame, in places, the key is of no use at all */
    RIM = 16,    /* so near to the picture's edge, in places, tears count less */
    FAR = 12,    /* how far along a line, in places, to look for wide bends */
    MOSTSTEPS = 8
};
#define FAINT 2.0f /* so much agreement round a place (of about 200) makes its shift half its neighbours' */
#define EMPTY 1.5f  /* a cell in which less is drawn than this (of 16) is flat colour */
#define PLAIN 0.4f   /* what runs one way less than this is no line, or the end of one */
#define GROUND 0.33f /* flat areas that are so much of the largest are the ground, as it is */

typedef struct {
    int n;
    b1u_flow_step s[MOSTSTEPS];
} way;

/* Coarse steps find big moves, fine ones put lines on lines. The coarse ones gone over twice come closest to what animators
 * drew; the other way starts less coarse. */
static const way LONG_WAY = {8, {{0, 32}, {1, 16}, {2, 8}, {1, 16}, {2, 8}, {3, 4}, {4, 2}, {4, 1}}}, SHORT_WAY = {5, {{0, 16}, {1, 8}, {2, 4}, {3, 2}, {4, 1}}};
/* the two that are asked: of the keys as they are; and where the still ground is known, first of their cels alone */
static const struct {
    const way *way;
    int alone;
} ASKS[2][2] = {{{&LONG_WAY, 0}, {&SHORT_WAY, 0}}, {{&LONG_WAY, 1}, {&LONG_WAY, 0}}};
#define CEL_FROM 0.06f /* where cels are told from the ground: colours that differ by this much begin to be two, and by CEL_SPAN more they are */
#define CEL_SPAN 0.08f
#define CEL_SURE 0.2f  /* what flat colour says that lies still and is there in nearly all drawings, against what is drawn */
#define CEL_FLAT 0.01f /* what flat colour says that is said to move: little, since near a cel that is said of the ground too */
#define CEL_RARE 0.05f /* and what a colour says that next to no other drawing has there */
#define CEL_TINT 0.2f /* and a colour that is found in the ground only, or in the cels only */
#define CEL_FEW 50.0f /* so few places of a colour say little */
#define CEL_CUT 8.0f   /* the price of parting two places that look the same; a step of CEL_STEP between them halves it */
#define CEL_STEP 0.02f
#define UNIT 1000.0f   /* what the cuts reckon in: whole thousandths */
#define LITTLE 4e-5 /* an answer that tears and bends less than this, to a place of the picture, will do */
#define APART 0.1   /* how much it counts that the cels of the two keys, carried, differ in a place, against its being torn */

/* the weights of the choice */
typedef struct {
    float from, span;    /* a colour step counts from here, and fully this much above it */
    float near;          /* for the key further away, a third of the way from one to the other and before; half-way next to nothing */
    float outside;       /* for a place outside a key's frame */
    float seam;          /* a cut between two places, on top of the steps it makes */
    float tear;          /* tears, against cuts */
    float jump;          /* motion that differs by more than this between neighbours can tear */
    float bend;          /* bent lines, against tears, where the ways are compared */
    float limit;         /* a line bent or drawn out by this share half keeps its motion */
    float anew;          /* what the keys do not agree on, against what they do, in the motion of what is round it */
    float alike, any;    /* there, motions that differ by this many pixels count a quarter to one another: as it is, and where it is bent */
    float fold;          /* what is squeezed or drawn out by this share from one place to the next half counts as drawn */
    float beside;        /* so many times the bent share of what is drawn round a place is how much it is doubted */
    float apart;         /* what the ground lies between counts so much to one another */
    float turn;          /* wide bends, against sharp ones, where lines are to keep their shape */
    float curl;          /* and against tears, where the ways are compared */
    float rim;           /* tears close to the picture's edge, against others: there things come in and go out */
} weights;
#ifndef CARRY_K
static const weights K = {.07f, .25f, .1f, 6, .04f, 1, 1, .1f, .1f, .3f, 6, 16, .7f, 3, .03f, 1.5f, 4, .1f};
#endif

/* what one way of asking makes of the two keys */
typedef struct {
    float *flow;       /* four planes: to the first key, to the second */
    v4 *lay[2];        /* the keys carried */
    float *torn[2][2]; /* of each, between a place and the one to its right, and the one below */
    float *diff;       /* how far they differ, 0 to 1 */
    uint8_t *far;      /* which places the farther key is given */
    uint8_t *still[2]; /* where each key, carried, would show the ground: there the ground of the place itself is shown */
    long nfar;
    int near;          /* the nearer key: the picture is made of it, but for those places */
    double cost;       /* how torn it is, and how bent */
    double apart;      /* how far the cels of the two keys, carried, are from being one and the same drawing */
} view;

struct b1u_carry {
    int W, H, w, h, threads;
    const uint8_t *big[2];
    v4 *small[2];
    const b1u_flow_net *net;
    b1u_flow_pair *pair, *alone; /* the keys as they are, and their cels alone; that is NULL while the ground is not known */
    float *desk[ROWS_MOST];
    float *pad[5], *sure, *tmp[6];
    int taps, off[(2 * REACH + 1) * (2 * REACH + 1)]; /* what calming and settling look at: where, and its weight for the one and the other */
    int8_t tx[(2 * REACH + 1) * (2 * REACH + 1)], ty[(2 * REACH + 1) * (2 * REACH + 1)];
    float tap[(2 * REACH + 1) * (2 * REACH + 1)], wide[(2 * REACH + 1) * (2 * REACH + 1)], soft[SOFT + 1];
    view v[2];
    spot *g;
    int *list, *queue, *loose;
    uint8_t *same, *ground;
    float *share, *agree, *cells, *kept;
    float *half[2]; /* the motion half-way, as found in each of the two ways, and how far that is: 1 as the network says, 2 worked over */
    int found[2];
    float *cel[2]; /* of each key, 1 where it shows a cel and 0 where it shows the still ground; NULL when that is not known */
    uint8_t *clear; /* 1: the first key shows the ground there and at the eight places round it; 2: the second does */
};

static void share(const b1u_carry *c, rows_fn fn, void *ctx, int n) { rows_share(c->threads, c->desk, fn, ctx, n); }

static float clamp(float x, float a, float b) { return x < a ? a : x > b ? b : x; }
static float step(v4 a, v4 b) { /* the largest difference of the three colours */
    v4 d = a - b;
    float r = d[0] < 0 ? -d[0] : d[0], g = d[1] < 0 ? -d[1] : d[1], u = d[2] < 0 ? -d[2] : d[2];
    r = r > g ? r : g;
    return r > u ? r : u;
}
static float counts(float x) { return clamp((x - K.from) / K.span, 0, 1); }

/* how far outside a key's frame it shows what is at a place, 0 to 1. A little way outside, what is at the edge goes on. */
static float outside(const b1u_carry *c, const float *flow, int k, int x, int y) {
    size_t n = (size_t)c->w * (size_t)c->h, p = (size_t)y * (size_t)c->w + (size_t)x;
    float X = (float)x + flow[n * (size_t)(2 * k) + p], Y = (float)y + flow[n * (size_t)(2 * k + 1) + p];
    float u = X < (float)c->w - 1 - X ? X : (float)c->w - 1 - X, o = Y < (float)c->h - 1 - Y ? Y : (float)c->h - 1 - Y;
    return clamp((-1.5f - (u < o ? u : o)) / OUTER, 0, 1);
}

/* the picture between its pixels; at its edge where (x, y) is outside */
static v4 look(const v4 *p, int w, int h, float x, float y) {
    x = clamp(x, 0, (float)(w - 1)), y = clamp(y, 0, (float)(h - 1));
    int x0 = (int)x, y0 = (int)y, r = x0 < w - 1, d = y0 < h - 1 ? w : 0;
    float fx = x - (float)x0, fy = y - (float)y0;
    p += (size_t)y0 * (size_t)w + (size_t)x0;
    return (p[0] * (1 - fx) + p[r] * fx) * (1 - fy) + (p[d] * (1 - fx) + p[d + r] * fx) * fy;
}

/* two planes between their pixels */
static void look2(const float *p, const float *q, int w, int h, float x, float y, float *to) {
    x = clamp(x, 0, (float)(w - 1)), y = clamp(y, 0, (float)(h - 1));
    int x0 = (int)x, y0 = (int)y, r = x0 < w - 1, d = y0 < h - 1 ? w : 0;
    float fx = x - (float)x0, fy = y - (float)y0;
    size_t i = (size_t)y0 * (size_t)w + (size_t)x0;
    p += i, q += i;
    to[0] = (p[0] * (1 - fx) + p[r] * fx) * (1 - fy) + (p[d] * (1 - fx) + p[d + r] * fx) * fy;
    to[1] = (q[0] * (1 - fx) + q[r] * fx) * (1 - fy) + (q[d] * (1 - fx) + q[d + r] * fx) * fy;
}

static float look1(const float *p, int w, int h, float x, float y) {
    x = clamp(x, 0, (float)(w - 1)), y = clamp(y, 0, (float)(h - 1));
    int x0 = (int)x, y0 = (int)y, r = x0 < w - 1, d = y0 < h - 1 ? w : 0;
    float fx = x - (float)x0, fy = y - (float)y0;
    p += (size_t)y0 * (size_t)w + (size_t)x0;
    return (p[0] * (1 - fx) + p[r] * fx) * (1 - fy) + (p[d] * (1 - fx) + p[d + r] * fx) * fy;
}

/* the key that shows the still ground at a place, clear of every cel, the nearer one if both do; -1 when neither does */
static int bare(const b1u_carry *c, int near, size_t p) { return c->clear[p] >> near & 1 ? near : c->clear[p] >> !near & 1 ? !near : -1; }

/* ---------------------------------------------------------------- the pictures at half the size */

typedef struct {
    b1u_carry *c;
    uint8_t *px[2];
} half_job;

static void half_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    const half_job *J = ctx;
    const b1u_carry *c = J->c;
    for (int k = 0; k < 2; k++)
        for (int y = lo; y < hi; y++) {
            const uint8_t *p = c->big[k] + 8 * (size_t)y * (size_t)c->W, *q = p + 4 * (size_t)c->W;
            uint8_t *to = J->px[k] + 4 * (size_t)y * (size_t)c->w;
            v4 *v = c->small[k] + (size_t)y * (size_t)c->w;
            for (int x = 0; x < c->w; x++, p += 8, q += 8, to += 4) {
                for (int i = 0; i < 3; i++) {
                    int s = 0;
                    for (int j = 0; j < 2; j++) s += p[4 * j + i] * p[4 * j + 3] + 255 * (255 - p[4 * j + 3]) + q[4 * j + i] * q[4 * j + 3] + 255 * (255 - q[4 * j + 3]);
                    to[i] = (uint8_t)((s + 510) / 1020), v[x][i] = (float)to[i] / 255.0f;
                }
                to[3] = 255, v[x][3] = 0;
            }
        }
}

/* ---------------------------------------------------------------- the motion, calmed */

typedef struct {
    b1u_carry *c;
    view *v;
    int k; /* the key */
    const float *r0, *r1;
    float *o0, *o1, is2;
} job;

static void lay_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    const job *J = ctx;
    const b1u_carry *c = J->c;
    size_t n = (size_t)c->w * (size_t)c->h;
    const float *f0 = J->v->flow + n * (size_t)(2 * J->k), *f1 = f0 + n;
    for (int y = lo; y < hi; y++)
        for (int x = 0; x < c->w; x++) {
            size_t p = (size_t)y * (size_t)c->w + (size_t)x;
            float X = (float)x + f0[p], Y = (float)y + f1[p];
            int g = c->cel[0] && look1(c->cel[J->k], c->w, c->h, X, Y) < 0.5f ? bare(c, J->v->near, p) : -1;
            J->v->still[J->k][p] = g >= 0;
            J->v->lay[J->k][p] = g >= 0 ? c->small[g][p] : look(c->small[J->k], c->w, c->h, X, Y);
        }
}

/* how much is drawn at a place: the largest step to its neighbours */
static void sure_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    const job *J = ctx;
    const b1u_carry *c = J->c;
    int w = c->w, h = c->h;
    for (int y = lo; y < hi; y++) {
        const v4 *l = J->v->lay[J->k] + (size_t)y * (size_t)w;
        float *s = c->sure + (size_t)y * (size_t)w;
        for (int x = 0; x < w; x++) {
            float a = x + 1 < w ? step(l[x], l[x + 1]) : 0, b = y + 1 < h ? step(l[x], l[x + w]) : 0, d;
            a = a > b ? a : b;
            if (x) { /* the place to the left, to its right and below */
                d = step(l[x - 1], l[x]), a = d > a ? d : a;
                if (y + 1 < h) d = step(l[x - 1], l[x - 1 + w]), a = d > a ? d : a;
            }
            if (y) {
                d = step(l[x - w], l[x]), a = d > a ? d : a;
                if (x + 1 < w) d = step(l[x - w], l[x - w + 1]), a = d > a ? d : a;
            }
            s[x] = (a > 0.5f ? 0.5f : a) * 2 + 0.02f;
        }
        if (!c->cel[0]) continue;
        const uint8_t *g = J->v->still[J->k] + (size_t)y * (size_t)w; /* the still ground has no say in how the cels before it move */
        for (int x = 0; x < w; x++)
            if (g[x]) s[x] = 0.02f;
    }
}

/* what is the same in both keys, five places by five, and is said to move by a pixel or two, stays */
static void still_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    const job *J = ctx;
    const b1u_carry *c = J->c;
    int w = c->w, h = c->h;
    size_t n = (size_t)w * (size_t)h;
    float *f = J->v->flow;
    for (int y = lo; y < hi; y++)
        for (int x = 0; x < w; x++) {
            size_t p = (size_t)y * (size_t)w + (size_t)x;
            if (!c->same[p]) continue;
            for (int k = 0; k < 2; k++) {
                float *a = f + 2 * n * (size_t)k + p, *b = a + n, m = *a * *a + *b * *b, q = clamp((m - 4) / 5, 0, 1);
                *a *= q, *b *= q;
            }
        }
}

/* c->same: where the keys are the same */
static void same_rows(void *ctx, int lo, int hi, float *desk) {
    const b1u_carry *c = ctx;
    int w = c->w, h = c->h;
    for (int y = lo; y < hi; y++) {
        memset(desk, 0, sizeof(float) * (size_t)(w + 4));
        for (int j = y < 2 ? 0 : y - 2; j <= y + 2 && j < h; j++) {
            const v4 *a = c->small[0] + (size_t)j * (size_t)w, *b = c->small[1] + (size_t)j * (size_t)w;
            for (int x = 0; x < w; x++) {
                float s = step(a[x], b[x]);
                if (s > desk[x + 2]) desk[x + 2] = s;
            }
        }
        uint8_t *to = c->same + (size_t)y * (size_t)w;
        for (int x = 0; x < w; x++) {
            float s = desk[x];
            for (int i = 1; i < 5; i++) s = desk[x + i] > s ? desk[x + i] : s;
            to[x] = s < 0.04f;
        }
    }
}

typedef struct {
    const float *a;
    float *p;
    int w, h;
} pad_job;

/* a plane with its rim repeated REACH times round it */
static void pad_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    const pad_job *J = ctx;
    for (int y = lo; y < hi; y++) {
        int yy = y < REACH ? 0 : y - REACH >= J->h ? J->h - 1 : y - REACH;
        const float *s = J->a + (size_t)yy * (size_t)J->w;
        float *d = J->p + (size_t)y * (size_t)(J->w + 2 * REACH);
        for (int x = 0; x < REACH; x++) d[x] = s[0], d[REACH + J->w + x] = s[J->w - 1];
        memcpy(d + REACH, s, sizeof(float) * (size_t)J->w);
    }
}

static void calm_rows(void *ctx, int lo, int hi, float *desk) {
    const job *J = ctx;
    const b1u_carry *c = J->c;
    int w = c->w;
    for (int y = lo; y < hi; y++)
        for (int x = 0; x < w; x += LANES) {
            size_t p = (size_t)y * (size_t)w + (size_t)x, at = (size_t)(y + REACH) * (size_t)(w + 2 * REACH) + (size_t)(REACH + x);
            const float *f0 = c->pad[0] + at, *f1 = c->pad[1] + at, *s = c->pad[2] + at;
            vf r0 = *(const vf *)(J->r0 + p), r1 = *(const vf *)(J->r1 + p), n0 = {0}, n1 = {0}, d = {0};
            for (int i = 0; i < c->taps; i++) {
                vf u = *(const vf *)(f0 + c->off[i]), v = *(const vf *)(f1 + c->off[i]), a = u - r0, b = v - r1;
                vf q = 1 / (1 + (a * a + b * b) * J->is2), k = *(const vf *)(s + c->off[i]) * c->tap[i] * q * q;
                n0 += k * u, n1 += k * v, d += k;
            }
            *(vf *)desk = n0 / d, *(vf *)(desk + LANES) = n1 / d;
            size_t m = sizeof(float) * (size_t)(w - x < LANES ? w - x : LANES);
            memcpy(J->o0 + p, desk, m), memcpy(J->o1 + p, desk + LANES, m);
        }
}

/* the motion to key k, calmed, and the key carried by it */
static void calm(b1u_carry *c, view *v, int k) {
    static const float LIKE[TWICE] = {3, 1.5f}; /* motions that differ by this many pixels count a quarter */
    size_t n = (size_t)c->w * (size_t)c->h;
    job J = {.c = c, .v = v, .k = k};
    float *f = v->flow + n * (size_t)(2 * k);
    share(c, lay_rows, &J, c->h);
    for (int i = 0; i < TIMES; i++) {
        share(c, sure_rows, &J, c->h);
        const float *from[3] = {f, f + n, c->sure};
        for (int j = 0; j < 3; j++) {
            pad_job p = {from[j], c->pad[j], c->w, c->h};
            share(c, pad_rows, &p, c->h + 2 * REACH);
        }
        for (int j = 0; j < TWICE; j++) {
            J.r0 = j ? c->tmp[0] : f, J.r1 = j ? c->tmp[1] : f + n, J.is2 = 1 / (LIKE[j] * LIKE[j]);
            J.o0 = j == TWICE - 1 ? f : c->tmp[0], J.o1 = j == TWICE - 1 ? f + n : c->tmp[1];
            share(c, calm_rows, &J, c->h);
        }
        share(c, lay_rows, &J, c->h);
    }
}

/* ---------------------------------------------------------------- tears, and where the keys differ */

/* tears: the step between what is next to a place and what is next to it in the key, where the motion jumps */
static void torn_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    const job *J = ctx;
    const b1u_carry *c = J->c;
    int w = c->w, h = c->h, k = J->k;
    size_t n = (size_t)w * (size_t)h;
    const float *f0 = J->v->flow + n * (size_t)(2 * k), *f1 = f0 + n;
    const v4 *l = J->v->lay[k], *s = c->small[k];
    const uint8_t *g = J->v->still[k];
    for (int y = lo; y < hi; y++)
        for (int x = 0; x < w; x++) {
            size_t p = (size_t)y * (size_t)w + (size_t)x;
            for (int d = 0; d < 2; d++) {
                int dx = !d, dy = d, in = d ? y + 1 < h : x + 1 < w;
                size_t q = d ? p + (size_t)w : p + 1;
                float t = 0;
                if (in && (g[p] || g[q])) { /* a cel next to the ground is torn if it goes on there, in the key */
                    size_t a = g[p] ? q : p, b = g[p] ? p : q;
                    float e = g[p] ? -1 : 1, X = (float)(a == q ? x + dx : x) + f0[a] + e * (float)dx, Y = (float)(a == q ? y + dy : y) + f1[a] + e * (float)dy;
                    if (!(g[p] && g[q]) && look1(c->cel[k], w, h, X, Y) >= 0.5f) t = step(l[b], look(s, w, h, X, Y));
                } else if (in) {
                    float a = f0[q] - f0[p], b = f1[q] - f1[p];
                    if (a > K.jump || a < -K.jump || b > K.jump || b < -K.jump)
                        t = 0.5f * (step(l[q], look(s, w, h, (float)(x + dx) + f0[p], (float)(y + dy) + f1[p])) + step(l[p], look(s, w, h, (float)x + f0[q], (float)y + f1[q])));
                }
                J->v->torn[k][d][p] = counts(t);
            }
        }
}

/* how far the two carried keys differ, the largest of the nine places round each */
static void diff_rows(void *ctx, int lo, int hi, float *desk) {
    const job *J = ctx;
    const b1u_carry *c = J->c;
    int w = c->w, h = c->h;
    for (int y = lo; y < hi; y++) {
        float *d = J->v->diff + (size_t)y * (size_t)w;
        memset(desk, 0, sizeof(float) * (size_t)(w + 2));
        for (int j = y ? y - 1 : 0; j <= y + 1 && j < h; j++) {
            const v4 *a = J->v->lay[0] + (size_t)j * (size_t)w, *b = J->v->lay[1] + (size_t)j * (size_t)w;
            for (int x = 0; x < w; x++) {
                float s = step(a[x], b[x]);
                if (s > desk[x + 1]) desk[x + 1] = s;
            }
        }
        for (int x = 0; x < w; x++) {
            float s = desk[x] > desk[x + 1] ? desk[x] : desk[x + 1];
            d[x] = counts(s > desk[x + 2] ? s : desk[x + 2]);
        }
    }
}

/* ---------------------------------------------------------------- lines keep their shape */

/* Where the keys show the same thing, the network knows how it moves. Where a thing was drawn anew, or shows in
 * one key only, it guesses, and a guess may bend or notch a line that runs smoothly in the key. What tells is the
 * motion along the lines: how much it draws a line out, and how much it turns one stretch of it against the next.
 * What is bent so goes with what is round it as one stiff piece, turned and moved; what is not stays as it is.
 * Worked out on cells of CELL x CELL places, and ROUNDS times over, since what is mended carries what is next to it. */

/* how far the map (a b; c d) is from a turn: by how much it stretches or squeezes along one way or the other */
static float strain(float a, float b, float c, float d) {
    float p = (a + d) / 2, q = (c - b) / 2, r = (a - d) / 2, s = (b + c) / 2, turn = sqrtf(p * p + q * q) - 1;
    return (turn < 0 ? -turn : turn) + sqrtf(r * r + s * s);
}

/* c->sure, less what is not there. Where the motion of one thing passes into that of another, the key is folded or
 * drawn out. And where a thing hides something in the nearer key that is in sight at that moment, the key shows the
 * thing a second time: there the farther key was given the place (v->far) */
static void real_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    const job *J = ctx;
    const b1u_carry *c = J->c;
    int w = c->w, h = c->h;
    const uint8_t *hid = J->k == J->v->near ? J->v->far : NULL;
    const float *f = J->v->flow + (size_t)w * (size_t)h * (size_t)(2 * J->k), *g = f + (size_t)w * (size_t)h;
    for (int y = lo; y < hi; y++)
        for (int x = 0; x < w; x++) {
            size_t p = (size_t)y * (size_t)w + (size_t)x, l = x < 2 ? 0 : 2, r = x + 2 < w ? 2 : 0, u = y < 2 ? 0 : 2 * (size_t)w, d = y + 2 < h ? 2 * (size_t)w : 0;
            float wx = 1.0f / (float)(l + r), wy = (float)w / (float)(u + d);
            float e = strain(1 + (f[p + r] - f[p - l]) * wx, (f[p + d] - f[p - u]) * wy, (g[p + r] - g[p - l]) * wx, 1 + (g[p + d] - g[p - u]) * wy) / K.fold;
            e *= e, c->sure[p] = hid && hid[p] ? 0.02f : 0.02f + (c->sure[p] - 0.02f) / (1 + e * e);
        }
}

/* the way the line through each place runs: across it the colour changes, and not along it. c->tmp[1] and [2]: a step
 * along it; c->tmp[3]: how much it does run one way, little where lines meet, and 0 where nothing is drawn */
static void runs_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    const job *J = ctx;
    const b1u_carry *c = J->c;
    int w = c->w, h = c->h;
    const v4 *l = J->v->lay[J->k];
    for (int y = lo; y < hi; y++)
        for (int x = 0; x < w; x++) {
            size_t p = (size_t)y * (size_t)w + (size_t)x;
            c->tmp[3][p] = 0;
            if (c->sure[p] < 0.06f) continue;
            float xx = 0, xy = 0, yy = 0;
            for (int j = -1; j <= 1; j++)
                for (int i = -1; i <= 1; i++) {
                    int px = x + i < 1 ? 1 : x + i > w - 2 ? w - 2 : x + i, py = y + j < 1 ? 1 : y + j > h - 2 ? h - 2 : y + j;
                    const v4 *q = l + (size_t)py * (size_t)w + (size_t)px;
                    v4 a = q[1] - q[-1], b = q[w] - q[-w], aa = a * a, ab = a * b, bb = b * b;
                    xx += aa[0] + aa[1] + aa[2], xy += ab[0] + ab[1] + ab[2], yy += bb[0] + bb[1] + bb[2];
                }
            float d = xx - yy, o = 2 * xy, r = sqrtf(d * d + o * o), all = xx + yy;
            if (all < 1e-4f || r <= 0) continue;
            float s = sqrtf((1 - d / r) / 2);
            c->tmp[1][p] = o < 0 ? s : -s, c->tmp[2][p] = sqrtf((1 + d / r) / 2), c->tmp[3][p] = r / all;
        }
}

/* from (x, y) along the line, FAR places or to its end; returns how far it came */
static int walk(const b1u_carry *c, float x, float y, float dx, float dy, float *to) {
    int w = c->w, h = c->h, n = 0;
    for (; n < FAR; n += 2) {
        float u = x + 2 * dx, v = y + 2 * dy;
        if (u < 0 || v < 0 || u > (float)(w - 1) || v > (float)(h - 1)) break;
        size_t p = (size_t)(v + 0.5f) * (size_t)w + (size_t)(u + 0.5f);
        float a = c->tmp[1][p], b = c->tmp[2][p], e = a * dx + b * dy;
        if (c->tmp[3][p] < PLAIN || (e < 0 ? -e : e) < 0.5f) break;
        x = u, y = v, dx = e < 0 ? -a : a, dy = e < 0 ? -b : b;
    }
    to[0] = x, to[1] = y;
    return n;
}

/* how much the line through each place is bent out of shape. c->tmp[0]: sharply, or drawn out; c->tmp[4]: in a wide bend */
static void bent_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    enum { ALONG = 3 }; /* how far along the line to look for sharp bends, both ways */
    const job *J = ctx;
    const b1u_carry *c = J->c;
    int w = c->w, h = c->h;
    size_t n = (size_t)w * (size_t)h;
    const float *f = J->v->flow + n * (size_t)(2 * J->k), *g = f + n;
    float *to = c->tmp[0], *wide = c->tmp[4];
    for (int y = lo; y < hi; y++)
        for (int x = 0; x < w; x++) {
            size_t p = (size_t)y * (size_t)w + (size_t)x;
            float tx = c->tmp[1][p], ty = c->tmp[2][p], on = c->tmp[3][p], a[2], b[2], P[2], Q[2];
            to[p] = wide[p] = 0;
            if (on <= 0) continue;
            look2(f, g, w, h, (float)x + ALONG * tx, (float)y + ALONG * ty, a), look2(f, g, w, h, (float)x - ALONG * tx, (float)y - ALONG * ty, b);
            float u0 = tx + (a[0] - b[0]) / (2 * ALONG), u1 = ty + (a[1] - b[1]) / (2 * ALONG), e = sqrtf(u0 * u0 + u1 * u1) - 1;
            float v0 = (a[0] + b[0] - 2 * f[p]) / ALONG, v1 = (a[1] + b[1] - 2 * g[p]) / ALONG;
            to[p] = on * ((e < 0 ? -e : e) + sqrtf(v0 * v0 + v1 * v1));
            /* how much the line turns from one stretch of it to the next, against how much it does in the key */
            if (on < PLAIN || walk(c, (float)x, (float)y, tx, ty, P) < FAR / 2 || walk(c, (float)x, (float)y, -tx, -ty, Q) < FAR / 2) continue;
            look2(f, g, w, h, P[0], P[1], a), look2(f, g, w, h, Q[0], Q[1], b);
            float a0 = P[0] - (float)x, a1 = P[1] - (float)y, b0 = (float)x - Q[0], b1 = (float)y - Q[1];
            float A0 = a0 + a[0] - f[p], A1 = a1 + a[1] - g[p], B0 = b0 + f[p] - b[0], B1 = b1 + g[p] - b[1];
            float r = a0 * b0 + a1 * b1, i = a1 * b0 - a0 * b1, R = A0 * B0 + A1 * B1, I = A1 * B0 - A0 * B1; /* the two turns */
            float re = r * R + i * I, im = i * R - r * I, m = sqrtf(re * re + im * im);
            wide[p] = m <= 0 || re <= 0 ? 1 : (im < 0 ? -im : im) / m;
        }
}

/* what is noted of the cells, a sheet of numbers for each */
enum {
    DRAWN,            /* how much is drawn there */
    AGREED,           /* how much of it the keys agree on */
    BENT,             /* how bent it is */
    SOUND,            /* 1 where it is not, 0 where it is */
    TRUST,            /* how much its own motion is kept, 0 to 1 */
    LINES,            /* how much is drawn there, be it real or not */
    OWN,              /* its own motion (two sheets) */
    KNOWN = OWN + 2,  /* the same, what the keys agree on counting more */
    SAY = KNOWN + 2,  /* how much say it has in the motion of others */
    GO,               /* the stiff motion */
    SHEETS = GO + 2
};

typedef struct {
    b1u_carry *c;
    view *v;
    int k, cw, ch, wide; /* cells side by side, one above the other, and from one row to the next in memory: REACH empty ones lie all round */
    float *at[SHEETS];
    uint8_t *ground; /* laid out as the sheets are: 1 for the cells of the ground, and outside */
} cell_job;

static void lines_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    const cell_job *J = ctx;
    const b1u_carry *c = J->c;
    for (int Y = lo; Y < hi; Y++)
        for (int X = 0; X < J->cw; X++) {
            float n = 0;
            for (int y = Y * CELL; y < (Y + 1) * CELL && y < c->h; y++)
                for (int x = X * CELL; x < (X + 1) * CELL && x < c->w; x++) n += c->sure[(size_t)y * (size_t)c->w + (size_t)x];
            J->at[LINES][(size_t)Y * (size_t)J->wide + (size_t)X] = n;
        }
}

/* The ground is the largest of the areas in which nothing is drawn, and those not much smaller. A line and what is
 * inside it are of one thing, and so are lines that run into each other; what only the ground lies between is not. */
static void find_ground(const cell_job *J) {
    static const int DX[4] = {1, -1, 0, 0}, DY[4] = {0, 0, 1, -1};
    int n = J->cw * J->ch, *name = J->c->list, *todo = name + n, *size = J->c->queue, areas = 0, most = 0; /* name: the area a cell is of */
    for (int i = 0; i < n; i++) name[i] = J->at[LINES][(size_t)(i / J->cw) * (size_t)J->wide + (size_t)(i % J->cw)] < EMPTY ? -1 : -2;
    for (int i = 0; i < n; i++) {
        if (name[i] != -1) continue;
        int k = 0;
        todo[k++] = i, name[i] = areas;
        for (int j = 0; j < k; j++)
            for (int d = 0; d < 4; d++) {
                int x = todo[j] % J->cw + DX[d], y = todo[j] / J->cw + DY[d], q = y * J->cw + x;
                if (x >= 0 && y >= 0 && x < J->cw && y < J->ch && name[q] == -1) name[q] = areas, todo[k++] = q;
            }
        size[areas++] = k, most = k > most ? k : most;
    }
    memset(J->ground - REACH * J->wide - REACH, 1, (size_t)J->wide * (size_t)(J->ch + 2 * REACH));
    for (int i = 0; i < n; i++) J->ground[(size_t)(i / J->cw) * (size_t)J->wide + (size_t)(i % J->cw)] = name[i] >= 0 && (float)size[name[i]] >= GROUND * (float)most;
}

/* For LANES cells from (X, Y) on, a row for each tap: 1 where the cell there is of the same thing, as far as can be
 * told: where one gets to it, near by, without crossing the ground. Else K.apart. Returns which of them do not lie in
 * the ground themselves, a bit for each. */
static uint32_t joined(const cell_job *J, int X, int Y, float *to) {
    enum { SIDE = 2 * REACH + 1 };
    const b1u_carry *c = J->c;
    uint32_t in[SIDE], got[LANES][SIDE];
    uint32_t any = 0;
    int none[LANES];
    for (int l = 0; l < LANES; l++) {
        const uint8_t *g = J->ground + (size_t)Y * (size_t)J->wide + (size_t)(X + l);
        none[l] = X + l >= J->cw;
        for (int j = -1; j <= 1 && !none[l]; j++) /* next to a line, it is as good as on it */
            if (!g[j * J->wide - 1] || !g[j * J->wide] || !g[j * J->wide + 1]) break;
            else none[l] = j == 1;
        if (none[l]) continue;
        any |= 1u << l;
        for (int j = 0; j < SIDE; j++) {
            const uint8_t *r = g + (j - REACH) * J->wide - REACH;
            uint32_t m = 0;
            for (int i = 0; i < SIDE; i++) m |= (uint32_t)!r[i] << i;
            in[j] = m, got[l][j] = j >= REACH - 1 && j <= REACH + 1 ? m & 7u << (REACH - 1) : 0;
        }
        for (int n = 1, more = 1; more && n < WALK; n++) {
            uint32_t up = 0;
            more = 0;
            for (int j = 0; j < SIDE; j++) {
                uint32_t me = got[l][j], q = me | up | (j + 1 < SIDE ? got[l][j + 1] : 0);
                q = (q | q << 1 | q >> 1) & in[j];
                more |= q != me, up = me, got[l][j] = q;
            }
        }
    }
    for (int i = 0; i < c->taps && any; i++)
        for (int l = 0; l < LANES; l++) to[i * LANES + l] = none[l] || got[l][c->ty[i] + REACH] >> (c->tx[i] + REACH) & 1 ? 1 : K.apart;
    return any;
}

static void cells_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    const cell_job *J = ctx;
    const b1u_carry *c = J->c;
    int w = c->w, h = c->h;
    const float *f = J->v->flow + (size_t)w * (size_t)h * (size_t)(2 * J->k), *g = f + (size_t)w * (size_t)h, *bent = c->tmp[0], *wide = c->tmp[4];
    for (int Y = lo; Y < hi; Y++)
        for (int X = 0; X < J->cw; X++) {
            float n = 0, a = 0, b = 0, m = 0, o0 = 0, o1 = 0, k0 = 0, k1 = 0;
            for (int y = Y * CELL; y < (Y + 1) * CELL && y < h; y++)
                for (int x = X * CELL; x < (X + 1) * CELL && x < w; x++) {
                    size_t p = (size_t)y * (size_t)w + (size_t)x;
                    float s = c->sure[p], u = s * (1 - J->v->diff[p]), k = u + K.anew * (s - u);
                    n += s, a += u, b += (s - 0.02f) * (bent[p] > K.turn * wide[p] ? bent[p] : K.turn * wide[p]), m += k;
                    o0 += s * f[p], o1 += s * g[p], k0 += k * f[p], k1 += k * g[p];
                }
            size_t q = (size_t)Y * (size_t)J->wide + (size_t)X;
            J->at[DRAWN][q] = n, J->at[AGREED][q] = a, J->at[BENT][q] = b, J->at[SAY][q] = m;
            J->at[OWN][q] = o0 / n, J->at[OWN + 1][q] = o1 / n, J->at[KNOWN][q] = k0 / m, J->at[KNOWN + 1][q] = k1 / m;
        }
}

/* what is made of the nine cells round each: whether it is bent, how far the keys agree (left in TRUST), and what say it has */
static void sound_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    const cell_job *J = ctx;
    for (int Y = lo; Y < hi; Y++)
        for (int X = 0; X < J->cw; X++) {
            size_t q = (size_t)Y * (size_t)J->wide + (size_t)X;
            float n = 0, a = 0, m = 0, b = 0;
            for (int y = -1; y <= 1; y++)
                for (int x = -1; x <= 1; x++) {
                    size_t p = q + (size_t)(y * J->wide + x);
                    float k = (float)(!x + !y + 1);
                    n += J->at[DRAWN][p], a += J->at[AGREED][p], m += k * J->at[DRAWN][p], b += k * J->at[BENT][p];
                }
            a /= n, a *= a, b /= m * K.limit, b *= b, b = 1 / (1 + b * b);
            J->at[SOUND][q] = b, J->at[TRUST][q] = a, J->at[SAY][q] *= b * (a > K.anew ? a : K.anew);
        }
}

/* What is bent does not keep its motion. Nor, near it, does what the keys do not agree on: the stretch between two
 * bends is not bent, but it is as wrong as they are. They go with the stiff motion that fits the cells round each
 * best: those of the same thing, and of these those that go its way above all. */
static void stiff_rows(void *ctx, int lo, int hi, float *desk) {
    const cell_job *J = ctx;
    const b1u_carry *c = J->c;
    float *join = desk + LANES;
    for (int Y = lo; Y < hi; Y++)
        for (int X = 0; X < J->cw; X += LANES) {
            size_t p = (size_t)Y * (size_t)J->wide + (size_t)X, m = sizeof(float) * (size_t)(J->cw - X < LANES ? J->cw - X : LANES);
            const float *known0 = J->at[KNOWN] + p, *known1 = J->at[KNOWN + 1] + p, *say = J->at[SAY] + p, *sound = J->at[SOUND] + p, *drawn = J->at[DRAWN] + p;
            vf own0 = *(const vf *)(J->at[OWN] + p), own1 = *(const vf *)(J->at[OWN + 1] + p), g0 = own0, g1 = own1, all = {0}, bad = {0};
            const uint32_t some = joined(J, X, Y, join); /* the rest is flat colour and keeps what it has: see spread */
            if (!some) {
                memcpy(J->at[GO] + p, &g0, m), memcpy(J->at[GO + 1] + p, &g1, m);
                continue;
            }
            for (int i = 0; i < c->taps; i++) {
                int o = c->ty[i] * J->wide + c->tx[i];
                vf d = *(const vf *)(drawn + o) * c->wide[i] * *(const vf *)(join + i * LANES);
                all += d, bad += d * (1 - *(const vf *)(sound + o));
            }
            *(vf *)desk = bad * K.beside / all;
            for (int i = 0; i < LANES && X + i < J->cw; i++) {
                float u = desk[i] < 1 ? desk[i] : 1, *t = J->at[TRUST] + p + i;
                if (some >> i & 1) *t = sound[i] * (1 - u * (1 - *t));
            }
            vf is2 = 1 / (K.alike * K.alike + (K.any * K.any - K.alike * K.alike) * (1 - *(const vf *)sound));
            for (int again = 0; again < 2; again++) {
                vf n = {0}, m0 = own0, m1 = own1, p0 = {0}, p1 = {0}, pp = {0}, dot = {0}, cross = {0};
                n += 1;
                for (int i = 0; i < c->taps; i++) {
                    int o = c->ty[i] * J->wide + c->tx[i];
                    float d0 = (float)(c->tx[i] * CELL), d1 = (float)(c->ty[i] * CELL), dd = d0 * d0 + d1 * d1;
                    vf v0 = *(const vf *)(known0 + o), v1 = *(const vf *)(known1 + o), a = v0 - g0, b = v1 - g1, l = 1 / (1 + (a * a + b * b) * is2);
                    vf g = *(const vf *)(say + o) * c->wide[i] * *(const vf *)(join + i * LANES) * l * l, gv0 = g * v0, gv1 = g * v1;
                    n += g, m0 += gv0, m1 += gv1, p0 += g * d0, p1 += g * d1, pp += g * dd;
                    dot += gv0 * d0 + gv1 * d1, cross += gv1 * d0 - gv0 * d1;
                }
                m0 /= n, m1 /= n, p0 /= n, p1 /= n;
                pp -= n * (p0 * p0 + p1 * p1), dot -= n * (p0 * m0 + p1 * m1), cross -= n * (p0 * m1 - p1 * m0);
                dot += pp + 400; /* a few places do not turn a thing */
                vf rr = dot * dot + cross * cross, r = {0};
                for (int i = 0; i < LANES; i++) r[i] = sqrtf(rr[i]);
                vf co = dot / r, si = cross / r;
                g0 = m0 + p0 - (co * p0 - si * p1), g1 = m1 + p1 - (si * p0 + co * p1);
            }
            for (int i = 0; i < LANES; i++)
                if (!(some >> i & 1)) g0[i] = own0[i], g1[i] = own1[i];
            memcpy(J->at[GO] + p, &g0, m), memcpy(J->at[GO + 1] + p, &g1, m);
        }
}

/* each place's own motion as far as it is trusted, the stiff one for the rest */
static void settle_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    const cell_job *J = ctx;
    const b1u_carry *c = J->c;
    int w = c->w;
    size_t n = (size_t)w * (size_t)c->h;
    float *f = J->v->flow + n * (size_t)(2 * J->k);
    for (int y = lo; y < hi; y++) {
        float v = clamp(((float)y + 0.5f) / CELL - 0.5f, 0, (float)(J->ch - 1));
        int y0 = (int)v, dy = y0 < J->ch - 1 ? J->wide : 0;
        float fy = v - (float)y0;
        for (int x = 0; x < w; x++) {
            float u = clamp(((float)x + 0.5f) / CELL - 0.5f, 0, (float)(J->cw - 1)), z[3];
            int x0 = (int)u, dx = x0 < J->cw - 1;
            float fx = u - (float)x0;
            for (int i = 0; i < 3; i++) {
                const float *q = J->at[i ? GO + i - 1 : TRUST] + (size_t)y0 * (size_t)J->wide + (size_t)x0;
                z[i] = (q[0] * (1 - fx) + q[dx] * fx) * (1 - fy) + (q[dy] * (1 - fx) + q[dy + dx] * fx) * fy;
            }
            float *a = f + (size_t)y * (size_t)w + (size_t)x, *b = a + n, e0 = *a - z[1], e1 = *b - z[2], t = z[0];
            t /= t + (1 - t) * (1 + (e0 * e0 + e1 * e1) / 4) + 1e-6f; /* less where it goes far off */
            *a = z[1] + e0 * t, *b = z[2] + e1 * t;
        }
    }
}

/* the motion to key k where it bends lines. v->lay, v->diff and v->far are those of the motion as it is. */
static void settle(b1u_carry *c, view *v, int k) {
    cell_job J = {.c = c, .v = v, .k = k, .cw = (c->w + CELL - 1) / CELL, .ch = (c->h + CELL - 1) / CELL};
    job S = {.c = c, .v = v, .k = k};
    J.wide = J.cw + 2 * REACH;
    for (int i = 0; i < SHEETS; i++) J.at[i] = c->cells + (size_t)i * (size_t)J.wide * (size_t)(J.ch + 2 * REACH) + (size_t)REACH * (size_t)J.wide + REACH;
    J.ground = c->ground + (size_t)REACH * (size_t)J.wide + REACH;
    share(c, sure_rows, &S, c->h), share(c, lines_rows, &J, J.ch);
    find_ground(&J);
    share(c, real_rows, &S, c->h), share(c, runs_rows, &S, c->h), share(c, bent_rows, &S, c->h);
    share(c, cells_rows, &J, J.ch), share(c, sound_rows, &J, J.ch), share(c, stiff_rows, &J, J.ch);
    share(c, settle_rows, &J, c->h);
}

/* ---------------------------------------------------------------- flat colour goes with the lines */

/* Flat colour does not show where it goes, and what the network says of it is a guess, which may pull a
 * bit of the next line in, or fray the edge of one. So only what is drawn has a say, more where the keys
 * agree on it, and flat colour goes with the lines nearest to it: the motion is averaged by twos, up to
 * the whole picture, and each place takes from the coarser means as much as it does not know itself. */
static void spread(b1u_carry *c, view *v, int k) {
    int W[16], H[16], top = 0;
    size_t at[16], n = (size_t)c->w * (size_t)c->h;
    float *a = v->flow + n * (size_t)(2 * k), *b = a + n, *m0 = c->tmp[0], *m1 = c->tmp[1], *u = c->tmp[2], *own = c->tmp[3];
    job S = {.c = c, .v = v, .k = k};
    share(c, sure_rows, &S, c->h), share(c, real_rows, &S, c->h);
    for (size_t p = 0; p < n; p++) {
        float g = 1 - v->diff[p], q = (c->sure[p] - 0.02f) * (0.03f + 0.97f * g * g) + 1e-6f;
        own[p] = q > 1 ? 1 : q;
    }
    W[0] = c->w, H[0] = c->h, at[0] = 0;
    for (size_t end = 0; W[top] > 1 || H[top] > 1; top++) {
        int w = W[top], h = H[top], x2 = (w + 1) / 2, y2 = (h + 1) / 2;
        const float *f0 = top ? m0 + at[top] : a, *f1 = top ? m1 + at[top] : b, *q = top ? u + at[top] : own;
        W[top + 1] = x2, H[top + 1] = y2, at[top + 1] = end;
        for (int y = 0; y < y2; y++)
            for (int x = 0; x < x2; x++) {
                float s = 0, s0 = 0, s1 = 0;
                for (int j = 2 * y; j < 2 * y + 2 && j < h; j++)
                    for (int i = 2 * x; i < 2 * x + 2 && i < w; i++) {
                        size_t p = (size_t)j * (size_t)w + (size_t)i;
                        s += q[p], s0 += q[p] * f0[p], s1 += q[p] * f1[p];
                    }
                size_t to = end + (size_t)y * (size_t)x2 + (size_t)x;
                m0[to] = s0 / s, m1[to] = s1 / s, u[to] = s > 1 ? 1 : s;
            }
        end += (size_t)x2 * (size_t)y2;
    }
    while (top--) {
        int w = W[top], h = H[top], cw = W[top + 1], ch = H[top + 1];
        float *f0 = top ? m0 + at[top] : a, *f1 = top ? m1 + at[top] : b;
        const float *q = top ? u + at[top] : own;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                size_t p = (size_t)y * (size_t)w + (size_t)x;
                float g[2];
                look2(m0 + at[top + 1], m1 + at[top + 1], cw, ch, ((float)x - 0.5f) / 2, ((float)y - 0.5f) / 2, g);
                f0[p] = f0[p] * q[p] + g[0] * (1 - q[p]), f1[p] = f1[p] * q[p] + g[1] * (1 - q[p]);
            }
    }
}

/* ---------------------------------------------------------------- the motion, made even */

/* The network says where a place at time s is in each key, but not that a thing goes from the one to the
 * other straight and evenly: still parts drift a little and come back, and close to a key it falls
 * behind. So each place of time s is put where it belongs at time t: a share t of the way from where it is
 * in the first key to where it is in the second. That takes both ends, so where the keys do not agree
 * (one of them cannot show the thing) the shift is what the places round it have that go the same way to
 * the key in question; each key has its own. */

typedef struct {
    b1u_carry *c;
    view *v;
    int k;
    float s, t, g; /* the shift of what goes evenly at the speed that its own key shows: g times the way to it */
    float *o0, *o1;
} even_job;

/* the shift, less what is to be expected, and how much it can be trusted */
static void shift_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    const even_job *J = ctx;
    const b1u_carry *c = J->c;
    int w = c->w, h = c->h;
    size_t n = (size_t)w * (size_t)h;
    const float *f = J->v->flow, *own = f + n * (size_t)(2 * J->k);
    for (int y = lo; y < hi; y++)
        for (int x = 0; x < w; x++) {
            size_t p = (size_t)y * (size_t)w + (size_t)x;
            float sure = 1 - J->v->diff[p];
            for (int k = 0; k < 2; k++) {
                float X = (float)x + f[2 * n * (size_t)k + p], Y = (float)y + f[(2 * (size_t)k + 1) * n + p];
                if (X < -1.5f || Y < -1.5f || X > (float)w + 0.5f || Y > (float)h + 0.5f) sure = 0;
            }
            c->tmp[0][p] = (1 - J->t) * f[p] + J->t * f[2 * n + p] - J->g * own[p];
            c->tmp[1][p] = (1 - J->t) * f[n + p] + J->t * f[3 * n + p] - J->g * own[n + p];
            c->sure[p] = sure;
        }
}

/* the mean of it round each place, where the way to the key is alike */
static void gather_rows(void *ctx, int lo, int hi, float *desk) {
    const even_job *J = ctx;
    const b1u_carry *c = J->c;
    int w = c->w;
    size_t n = (size_t)w * (size_t)c->h;
    const float *own = J->v->flow + n * (size_t)(2 * J->k), is2 = 1 / (1.5f * 1.5f);
    for (int y = lo; y < hi; y++)
        for (int x = 0; x < w; x += LANES) {
            size_t p = (size_t)y * (size_t)w + (size_t)x, at = (size_t)(y + REACH) * (size_t)(w + 2 * REACH) + (size_t)(REACH + x);
            const float *q[5];
            for (int i = 0; i < 5; i++) q[i] = c->pad[i] + at;
            vf r0 = *(const vf *)(own + p), r1 = *(const vf *)(own + n + p), n0 = {0}, n1 = {0}, d = {0};
            for (int i = 0; i < c->taps; i++) {
                int o = c->off[i];
                vf a = *(const vf *)(q[3] + o) - r0, b = *(const vf *)(q[4] + o) - r1, l = 1 / (1 + (a * a + b * b) * is2), k = *(const vf *)(q[2] + o) * c->tap[i] * l * l;
                n0 += k * *(const vf *)(q[0] + o), n1 += k * *(const vf *)(q[1] + o), d += k;
            }
            d += FAINT;
            *(vf *)desk = n0 / d + J->g * r0, *(vf *)(desk + LANES) = n1 / d + J->g * r1;
            size_t m = sizeof(float) * (size_t)(w - x < LANES ? w - x : LANES);
            memcpy(c->tmp[0] + p, desk, m), memcpy(c->tmp[1] + p, desk + LANES, m);
        }
}

/* what is shifted to each place, and the way from there to the key */
static void even_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    const even_job *J = ctx;
    const b1u_carry *c = J->c;
    int w = c->w, h = c->h;
    size_t n = (size_t)w * (size_t)h;
    const float *own = J->v->flow + n * (size_t)(2 * J->k);
    for (int y = lo; y < hi; y++)
        for (int x = 0; x < w; x++) {
            size_t p = (size_t)y * (size_t)w + (size_t)x;
            float a = 0, b = 0, v[2];
            for (int i = 0; i < 6; i++) look2(c->tmp[0], c->tmp[1], w, h, (float)x + a, (float)y + b, v), a = -v[0], b = -v[1];
            look2(own, own + n, w, h, (float)x + a, (float)y + b, v);
            J->o0[p] = a + v[0], J->o1[p] = b + v[1];
        }
}

/* the motion found for time s, made that of time t */
static void even(b1u_carry *c, view *v, float s, float t) {
    size_t n = (size_t)c->w * (size_t)c->h;
    even_job J = {.c = c, .v = v, .s = s, .t = t};
    job D = {.c = c, .v = v};
    share(c, diff_rows, &D, c->h);
    for (int k = 0; k < 2; k++) {
        const float *own = v->flow + n * (size_t)(2 * k), *from[5] = {c->tmp[0], c->tmp[1], c->sure, own, own + n};
        J.k = k, J.g = k ? (t - s) / (1 - s) : 1 - t / s;
        share(c, shift_rows, &J, c->h);
        for (int j = 0; j < 5; j++) {
            pad_job p = {from[j], c->pad[j], c->w, c->h};
            share(c, pad_rows, &p, c->h + 2 * REACH);
        }
        share(c, gather_rows, &J, c->h);
        J.o0 = c->tmp[2 + 2 * k], J.o1 = c->tmp[3 + 2 * k];
        share(c, even_rows, &J, c->h);
    }
    for (int k = 0; k < 4; k++) memcpy(v->flow + n * (size_t)k, c->tmp[2 + k], sizeof(float) * n);
}

/* ---------------------------------------------------------------- which key where */

/* how much the lines that show, of the one key and the other, are bent out of shape: by more than a little */
static double bends(b1u_carry *c, view *v) {
    size_t n = (size_t)c->w * (size_t)c->h;
    double sharp = 0, wide = 0;
    for (int i = 0; i < 2; i++) {
        int k = i ? !v->near : v->near;
        job S = {.c = c, .v = v, .k = k};
        if (i && !v->nfar) break;
        share(c, sure_rows, &S, c->h), share(c, real_rows, &S, c->h);
        for (size_t p = 0; p < n && i; p++) if (!v->far[p]) c->sure[p] = 0.02f;
        share(c, runs_rows, &S, c->h), share(c, bent_rows, &S, c->h);
        for (size_t p = 0; p < n; p++) {
            float e = c->tmp[0][p] - 0.1f, o = c->tmp[4][p] - 0.15f;
            if (e > 0) sharp += c->sure[p] * (e > 0.5f ? 1 : 2 * e);
            if (o > 0) wide += c->sure[p] * o;
        }
    }
    return sharp * (double)K.bend + wide * (double)K.curl;
}

static void choose(b1u_carry *c, view *v, float t) {
    int w = c->w, h = c->h, near = v->near;
    size_t n = (size_t)w * (size_t)h;
    spot *g = c->g;
    const float *d = v->diff, lean = K.near * clamp(6 * (t < 0.5f ? 0.5f - t : t - 0.5f), 0.05f, 1);
    double cost = 0;
    memset(g, 0, sizeof *g * n);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            size_t p = (size_t)y * (size_t)w + (size_t)x;
            if (d[p] <= 0) continue;
            float mine[2]; /* what it costs to show each key here */
            for (int k = 0; k < 2; k++) {
                float o = v->still[k][p] ? 0 : outside(c, v->flow, k, x, y);
                mine[k] = (k != near ? lean : 0) + K.outside * o * o;
            }
            g[p].e += (int)((mine[near] - mine[!near]) * d[p] * UNIT); /* the source's side is the farther key's */
            for (int i = 0; i < 2; i++) {
                size_t q = i ? p + (size_t)w : p + 1;
                if ((i ? y + 1 >= h : x + 1 >= w) || d[q] <= 0) continue;
                /* both of the nearer key, both of the farther, or one of each */
                float nn = 2 * K.tear * v->torn[near][i][p], ff = 2 * K.tear * v->torn[!near][i][p], nf = d[p] + d[q] + K.seam;
                float least = nn < ff ? nn : ff;
                nn -= least, ff -= least;
                if (nn > 2 * nf) nn = 2 * nf;
                if (ff > 2 * nf) ff = 2 * nf;
                int a = (int)(nn * UNIT), b = (int)(ff * UNIT), s = (int)(nf * UNIT);
                /* a + (s - a) [p far] + (b - s) [q far] + (2 s - a - b) [p near][q far] */
                g[p].e -= s - a, g[q].e -= b - s, g[q].cap[i ? 3 : 2] += 2 * s - a - b;
            }
        }
    /* patch by patch */
    for (size_t p = 0; p < n; p++) g[p].level = d[p] > 0 ? -2 : -3;
    memset(v->far, 0, n), v->nfar = 0;
    const int off[4] = {1, w, -1, -w};
    for (size_t p = 0; p < n; p++) {
        if (g[p].level != -2) continue;
        int m = 0, any = 0;
        c->list[m++] = (int)p, g[p].level = -1;
        for (int i = 0; i < m; i++) {
            int q = c->list[i], x = q % w, y = q / w;
            any |= g[q].e > 0;
            for (int k = 0; k < 4; k++)
                if ((k == 0 ? x + 1 < w : k == 1 ? y + 1 < h : k == 2 ? x > 0 : y > 0) && g[q + off[k]].level == -2) g[q + off[k]].level = -1, c->list[m++] = q + off[k];
        }
        if (any && t >= 0 && t <= 1) cut(g, w, c->list, m, c->queue, c->loose);
        for (int i = 0; i < m; i++) {
            spot *a = g + c->list[i];
            v->far[c->list[i]] = a->level >= 0, v->nfar += a->level >= 0, a->level = -1;
        }
    }
    /* how torn it is as it stands */
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            size_t p = (size_t)y * (size_t)w + (size_t)x;
            if (d[p] <= 0) continue;
            for (int i = 0; i < 2; i++) {
                size_t q = i ? p + (size_t)w : p + 1;
                if ((i ? y + 1 >= h : x + 1 >= w) || d[q] <= 0) continue;
                float e = v->far[p] != v->far[q] ? d[p] + d[q] + K.seam : 2 * K.tear * v->torn[v->far[p] ? !near : near][i][p];
                cost += x < RIM || y < RIM || x >= w - RIM || y >= h - RIM ? e * K.rim : e;
            }
        }
    v->cost = cost;
}

/* ---------------------------------------------------------------- the picture at full size */

typedef struct {
    b1u_carry *c;
    const view *v;
    int down;
    const float *from;
    float *to;
    uint8_t *out;
} paint_job;

/* a blur along rows or down columns */
static void soft_rows(void *ctx, int lo, int hi, float *desk) {
    const paint_job *J = ctx;
    const b1u_carry *c = J->c;
    int w = c->w, h = c->h;
    for (int y = lo; y < hi; y++) {
        float *to = J->to + (size_t)y * (size_t)w;
        if (J->down) {
            const float *s = J->from + (size_t)y * (size_t)w;
            for (int x = 0; x < w; x++) to[x] = s[x] * c->soft[0];
            for (int k = 1; k <= SOFT; k++) {
                const float *a = J->from + (size_t)(y - k < 0 ? 0 : y - k) * (size_t)w, *b = J->from + (size_t)(y + k >= h ? h - 1 : y + k) * (size_t)w;
                for (int x = 0; x < w; x++) to[x] += (a[x] + b[x]) * c->soft[k];
            }
            continue;
        }
        const float *s = J->from + (size_t)y * (size_t)w;
        for (int x = 0; x < SOFT; x++) desk[x] = s[0], desk[SOFT + w + x] = s[w - 1];
        memcpy(desk + SOFT, s, sizeof(float) * (size_t)w);
        for (int x = 0; x < w; x++) to[x] = s[x] * c->soft[0];
        for (int k = 1; k <= SOFT; k++)
            for (int x = 0; x < w; x++) to[x] += (desk[SOFT + x - k] + desk[SOFT + x + k]) * c->soft[k];
    }
}

/* the cubic through four values (Catmull and Rom's), a quarter of the way or any */
static void cubic(float t, float *k) {
    k[0] = ((-0.5f * t + 1) * t - 0.5f) * t, k[1] = (1.5f * t - 2.5f) * t * t + 1;
    k[2] = ((-1.5f * t + 2) * t + 0.5f) * t, k[3] = (0.5f * t - 0.5f) * t * t;
}

/* a pixel of a key, over white */
static v4 full(const uint8_t *q) {
    v4 u = {(float)q[0], (float)q[1], (float)q[2], (float)q[3]};
    if (q[3] == 255) return u;
    float a = u[3] / 255.0f;
    return u * a + 255.0f * (1 - a);
}

/* the key between its pixels, by cubics */
static v4 look4(const uint8_t *p, int W, int H, float x, float y) {
    x = clamp(x, 0, (float)(W - 1)), y = clamp(y, 0, (float)(H - 1));
    int x0 = (int)x, y0 = (int)y;
    float kx[4], ky[4];
    cubic(x - (float)x0, kx), cubic(y - (float)y0, ky);
    v4 s = {0};
    for (int j = 0; j < 4; j++) {
        int Y = y0 - 1 + j;
        const uint8_t *r = p + 4 * (size_t)W * (size_t)(Y < 0 ? 0 : Y >= H ? H - 1 : Y);
        v4 t = {0};
        for (int i = 0; i < 4; i++) {
            int X = x0 - 1 + i;
            t += full(r + 4 * (size_t)(X < 0 ? 0 : X >= W ? W - 1 : X)) * kx[i];
        }
        s += t * ky[j];
    }
    return s;
}

static void paint_rows(void *ctx, int lo, int hi, float *desk) {
    const paint_job *J = ctx;
    const b1u_carry *c = J->c;
    int w = c->w, h = c->h, W = c->W;
    size_t n = (size_t)w * (size_t)h;
    float quarter[4], most[4];
    cubic(0.25f, quarter), cubic(0.75f, most);
    for (int Y = lo; Y < hi; Y++) {
        int y = Y >> 1, y0 = Y & 1 ? y : y - 1; /* the small rows above and below: a quarter past one, or three quarters */
        const float *k = Y & 1 ? quarter : most;
        float fy = Y & 1 ? 0.25f : 0.75f;
        enum { P = 6 }; /* four planes of motion, the farther key's share, where the keys differ */
        float *row[P];
        for (int i = 0; i < P; i++) {
            float *r = row[i] = desk + (size_t)i * (size_t)(w + 8) + 4;
            const float *s = i < 4 ? J->v->flow + n * (size_t)i : i == 4 ? c->share : c->agree;
            const float *a[4];
            for (int j = 0; j < 4; j++) {
                int yy = y0 - 1 + j;
                a[j] = s + (size_t)(yy < 0 ? 0 : yy >= h ? h - 1 : yy) * (size_t)w;
            }
            if (i < 4)
                for (int x = 0; x < w; x++) r[x] = a[0][x] * k[0] + a[1][x] * k[1] + a[2][x] * k[2] + a[3][x] * k[3];
            else
                for (int x = 0; x < w; x++) r[x] = a[1][x] * (1 - fy) + a[2][x] * fy;
            r[-1] = r[-2] = r[0], r[w] = r[w + 1] = r[w - 1];
        }
        uint8_t *to = J->out + 4 * (size_t)Y * (size_t)W;
        for (int X = 0; X < W; X++, to += 4) {
            int x = X >> 1, x0 = X & 1 ? x : x - 1;
            const float *q = X & 1 ? quarter : most;
            float fx = X & 1 ? 0.25f : 0.75f, s = row[4][x0] * (1 - fx) + row[4][x0 + 1] * fx, on = row[5][x0] * (1 - fx) + row[5][x0 + 1] * fx;
            if (on > 0.5f) s = clamp((s - 0.5f) * 4 + 0.5f, 0, 1);
            v4 v = {0};
            for (int i = 0; i < 2; i++) {
                float part = i ? s : 1 - s;
                if (part <= 0.002f) continue;
                if (part >= 0.998f) part = 1;
                int key = i ? !J->v->near : J->v->near;
                const float *f0 = row[2 * key] + x0 - 1, *f1 = row[2 * key + 1] + x0 - 1;
                float dx = f0[0] * q[0] + f0[1] * q[1] + f0[2] * q[2] + f0[3] * q[3], dy = f1[0] * q[0] + f1[1] * q[1] + f1[2] * q[2] + f1[3] * q[3];
                float in = 1; /* how much of a cel is there; the rest is ground */
                int g = -1;
                if (c->cel[0] && (g = bare(c, J->v->near, (size_t)y * (size_t)w + (size_t)x)) >= 0)
                    in = clamp(2 * look1(c->cel[key], w, h, ((float)X - 0.5f) / 2 + dx, ((float)Y - 0.5f) / 2 + dy), 0, 1);
                v4 u = {0};
                if (in > 0) u = look4(c->big[key], W, c->H, (float)X + 2 * dx, (float)Y + 2 * dy) * in;
                if (in < 1) u += full(c->big[g] + 4 * ((size_t)Y * (size_t)W + (size_t)X)) * (1 - in);
                if (part == 1) {
                    v = u;
                    break;
                }
                v += u * part;
            }
            for (int i = 0; i < 3; i++) to[i] = (uint8_t)(clamp(v[i], 0, 255) + 0.5f);
            to[3] = 255;
        }
    }
}

static void paint(b1u_carry *c, const view *v, uint8_t *out) {
    size_t n = (size_t)c->w * (size_t)c->h;
    paint_job J = {.c = c, .v = v, .out = out};
    memset(c->share, 0, sizeof(float) * n), memset(c->agree, 0, sizeof(float) * n);
    if (v->nfar) { /* where the keys agree, the share of the farther one falls off softly from the places it was given */
        float *x = c->tmp[0], *o = c->tmp[1], *t = c->tmp[2];
        for (size_t p = 0; p < n; p++) x[p] = v->far[p], o[p] = v->diff[p] > 0;
        for (int i = 0; i < 2; i++) {
            float *a = i ? o : x;
            J.from = a, J.to = t, J.down = 0;
            share(c, soft_rows, &J, c->h);
            J.from = t, J.to = i ? c->agree : c->share, J.down = 1;
            share(c, soft_rows, &J, c->h);
        }
        for (size_t p = 0; p < n; p++) c->share[p] = o[p] > 0 ? x[p] : c->share[p] / (c->agree[p] + 0.001f), c->agree[p] = o[p];
    }
    share(c, paint_rows, &J, c->H);
}

/* ---------------------------------------------------------------- a pair */

static void *room(size_t n) {
    void *p = NULL;
    return posix_memalign(&p, 64, n ? n : 64) ? NULL : p;
}

static int view_make(view *v, size_t n) {
    v->flow = room(sizeof(float) * (4 * n + LANES)), v->diff = room(sizeof(float) * n), v->far = room(n);
    int bad = !v->flow || !v->diff || !v->far;
    for (int k = 0; k < 2; k++) {
        v->still[k] = room(n), bad |= !v->still[k];
        v->lay[k] = room(sizeof(v4) * n), bad |= !v->lay[k];
        for (int d = 0; d < 2; d++) v->torn[k][d] = room(sizeof(float) * n), bad |= !v->torn[k][d];
    }
    return bad;
}

b1u_carry *b1u_carry_start(const b1u_flow_net *m, const uint8_t *a, const uint8_t *b, int w, int h, int threads) {
    if (w < 16 || h < 16 || w & 1 || h & 1 || w > 1 << 14 || h > 1 << 14) return NULL;
    b1u_carry *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    if (threads <= 0) threads = b1u_cpu_count();
    c->W = w, c->H = h, c->w = w / 2, c->h = h / 2, c->threads = threads < ROWS_MOST ? threads : ROWS_MOST;
    c->big[0] = a, c->big[1] = b;
    size_t n = (size_t)c->w * (size_t)c->h, np = (size_t)(c->w + 2 * REACH) * (size_t)(c->h + 2 * REACH);
    int bad = 0;
    for (int k = 0; k < 2; k++) c->small[k] = room(sizeof(v4) * n), bad |= !c->small[k], bad |= view_make(&c->v[k], n);
    for (int k = 0; k < 5; k++) c->pad[k] = room(sizeof(float) * (np + LANES)), bad |= !c->pad[k];
    for (int k = 0; k < 6; k++) c->tmp[k] = room(sizeof(float) * (n + LANES)), bad |= !c->tmp[k];
    for (int k = 0; k < c->threads; k++) c->desk[k] = room(sizeof(float) * (6 * (size_t)(c->w + 64) + (1 + (2 * REACH + 1) * (2 * REACH + 1)) * LANES)), bad |= !c->desk[k];
    c->sure = room(sizeof(float) * n), c->g = room(sizeof(spot) * n), c->list = room(sizeof(int) * n), c->queue = room(sizeof(int) * n), c->loose = room(sizeof(int) * n), c->same = room(n);
    c->share = room(sizeof(float) * n), c->agree = room(sizeof(float) * n), c->kept = room(4 * sizeof(float) * n);
    for (int k = 0; k < 2; k++) c->half[k] = room(4 * sizeof(float) * n), bad |= !c->half[k];
    size_t sheet = (size_t)((c->w + CELL - 1) / CELL + 2 * REACH) * (size_t)((c->h + CELL - 1) / CELL + 2 * REACH), nc = sheet * SHEETS + LANES;
    c->cells = room(sizeof(float) * nc), c->ground = room(sheet);
    if (c->cells) memset(c->cells, 0, sizeof(float) * nc);
    uint8_t *px = room(8 * n);
    bad |= !c->sure || !c->g || !c->list || !c->queue || !c->loose || !c->same || !c->share || !c->agree || !c->kept || !c->cells || !c->ground || !px;
    if (!bad) {
        half_job J = {c, {px, px + 4 * n}};
        share(c, half_rows, &J, c->h);
        share(c, same_rows, c, c->h);
        c->net = m, c->pair = b1u_flow_start(m, px, px + 4 * n, c->w, c->h, c->threads);
        bad = !c->pair;
    }
    free(px);
    for (int y = -REACH; y <= REACH; y++)
        for (int x = -REACH; x <= REACH; x++)
            if (x * x + y * y <= REACH * REACH) {
                int i = c->taps++;
                c->tx[i] = (int8_t)x, c->ty[i] = (int8_t)y, c->off[i] = y * (c->w + 2 * REACH) + x;
                c->tap[i] = (float)nt_exp(-(double)(x * x + y * y) / (0.5 * REACH * REACH)), c->wide[i] = (float)nt_exp(-(double)(x * x + y * y) / (2 * 5.0 * 5.0));
            }
    double sum = 0;
    for (int k = 0; k <= SOFT; k++) sum += (k ? 2 : 1) * nt_exp(-(double)(k * k) / (2.0 * SOFT * SOFT / 9));
    for (int k = 0; k <= SOFT; k++) c->soft[k] = (float)(nt_exp(-(double)(k * k) / (2.0 * SOFT * SOFT / 9)) / sum);
    if (!bad) return c;
    b1u_carry_end(c);
    return NULL;
}

/* ---------------------------------------------------------------- the still ground */

/* A painted ground stands still while the cels go over it. But the motion the network finds passes softly from the one
 * to the other, so close to a cel a carried key would bend the ground. So each key is parted into its cels and its ground,
 * by what is drawn:
 * - what both keys show at one place is still;
 * - what the motion takes from one key to the other, across itself, is a cel (along itself says nothing: a window bar slides
 *   along itself unseen);
 * - what the other key does not show at all is hidden there. If other drawings of the shot have it in the same place it is
 *   ground, which now and then is covered; if none has, it is of something that moves.
 * Flat colour goes by the motion the network sees in it, and by whether other drawings have it there, and is of one piece
 * as far as it goes: a least cut along the steps of the drawing. Where a carried key would then show ground, the ground of
 * the place itself is shown. */

enum { TINTS = 32 };

typedef struct {
    b1u_carry *c;
    int k;
    const uint8_t *seen; /* how many of the shot's other drawings show the same as key k (255: all) */
    int others;
    uint8_t *both; /* where the two keys look the same */
    float *stay, *go; /* what speaks for the ground, and for a cel */
} part_job;

typedef int32_t i4 __attribute__((vector_size(16)));
static v4 least(v4 a, v4 b) {
    i4 m = (i4)(a < b);
    return (v4)(((i4)a & m) | ((i4)b & ~m));
}
static v4 largest(v4 a, v4 b) {
    i4 m = (i4)(a > b);
    return (v4)(((i4)a & m) | ((i4)b & ~m));
}

/* the least and the most of each colour in the nine places round one */
static void range9(const v4 *p, int w, int h, int x, int y, v4 *lo, v4 *hi) {
    *lo = *hi = p[(size_t)y * (size_t)w + (size_t)x];
    for (int j = y ? y - 1 : 0; j <= y + 1 && j < h; j++)
        for (int i = x ? x - 1 : 0; i <= x + 1 && i < w; i++) {
            v4 q = p[(size_t)j * (size_t)w + (size_t)i];
            *lo = least(q, *lo), *hi = largest(q, *hi);
        }
}

/* J->both, place by place; a step of the drawing may lie a place beside */
static void both_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    const part_job *J = ctx;
    const b1u_carry *c = J->c;
    const v4 *a = c->small[0], *b = c->small[1];
    static const v4 none = {0};
    for (int y = lo; y < hi; y++)
        for (int x = 0; x < c->w; x++) {
            size_t p = (size_t)y * (size_t)c->w + (size_t)x;
            v4 al, ah, bl, bh;
            range9(a, c->w, c->h, x, y, &al, &ah), range9(b, c->w, c->h, x, y, &bl, &bh);
            J->both[p] = step(largest(largest(a[p] - bh, bl - a[p]), largest(b[p] - ah, al - b[p])), none) < CEL_FROM; /* (none of the four counts below nought) */
        }
}

/* how far a share of the other drawings makes ground of what they have in common: two of them at least */
static float often(uint8_t seen, int others) { return seen * others < 383 ? 0 : clamp(((float)seen / 255.0f - 0.12f) * 8, 0, 1); }

static void part_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    const part_job *J = ctx;
    const b1u_carry *c = J->c;
    int w = c->w, h = c->h, k = J->k;
    size_t n = (size_t)w * (size_t)h;
    const v4 *a = c->small[k];
    const float *f = c->v[0].flow + 2 * n * (size_t)k, *g = f + n, *of = c->v[0].flow + 2 * n * (size_t)!k, *og = of + n;
    for (int y = lo; y < hi; y++)
        for (int x = 0; x < w; x++) {
            size_t p = (size_t)y * (size_t)w + (size_t)x;
            v4 al, ah;
            range9(a, w, h, x, y, &al, &ah);
            float drawn = clamp((step(ah, al) - CEL_FROM) / CEL_SPAN, 0, 1), other = !J->both[p];
            /* where it is half-way, and how it moves */
            float X = 0, Y = 0, d[2];
            for (int i = 0; i < 6; i++) look2(f, g, w, h, (float)x + X, (float)y + Y, d), X = -d[0], Y = -d[1];
            float word = clamp(2 * sqrtf(d[0] * d[0] + d[1] * d[1]) - 1, 0, 2) / 2, seen = (float)J->seen[p] / 255.0f;
            float stay = (1 - other) * (1 - word) * CEL_SURE * clamp((seen - 0.7f) * 5, 0.05f, 1), go = CEL_FLAT * word + other * CEL_RARE * clamp((0.15f - seen) * 10, 0, 1);
            if (drawn > 0) {
                float xx = 0, xy = 0, yy = 0, e[2], moves = 0;
                int least = 255, same = 1; /* of the nine places round it: the flat colour beside a line is common, but not the line */
                for (int j = y ? y - 1 : 0; j <= y + 1 && j < h; j++)
                    for (int i = x ? x - 1 : 0; i <= x + 1 && i < w; i++) {
                        size_t q = (size_t)j * (size_t)w + (size_t)i;
                        least = J->seen[q] < least ? J->seen[q] : least, same &= J->both[q];
                    }
                look2(of, og, w, h, (float)x + X, (float)y + Y, e);
                e[0] -= d[0], e[1] -= d[1];
                for (int j = -1; j <= 1; j++)
                    for (int i = -1; i <= 1; i++) {
                        int px = x + i < 1 ? 1 : x + i > w - 2 ? w - 2 : x + i, py = y + j < 1 ? 1 : y + j > h - 2 ? h - 2 : y + j;
                        const v4 *q = a + (size_t)py * (size_t)w + (size_t)px;
                        v4 u = q[1] - q[-1], v = q[w] - q[-w], uu = u * u, uv = u * v, vv = v * v;
                        xx += uu[0] + uu[1] + uu[2], xy += uv[0] + uv[1] + uv[2], yy += vv[0] + vv[1] + vv[2];
                    }
                /* so far across itself: the mean over the steps round it */
                float all = xx + yy, over = all > 1e-6f ? sqrtf((e[0] * e[0] * xx + 2 * e[0] * e[1] * xy + e[1] * e[1] * yy) / all) : 0;
                if (over > 1.5f) moves = clamp((over - 1.5f) / 1.5f, 0, 1) * (1 - clamp(look1(c->v[0].diff, w, h, (float)x + X, (float)y + Y) * 4 - 0.5f, 0, 1));
                stay += drawn * (1 - moves) * (same ? 1 : often((uint8_t)least, J->others)), go += drawn * other * (1 - often(J->seen[p], J->others));
            }
            J->stay[p] = stay, J->go[p] = go;
        }
}

/* a colour's place among TINTS steps of red, of green and of blue */
static size_t tint(v4 q) {
    size_t t = 0;
    for (int i = 0; i < 3; i++) t = t * TINTS + (size_t)(clamp(q[i], 0, 1) * (float)(TINTS - 1) + 0.5f);
    return t;
}

/* counts of colours, each with those a step beside it */
static void tints_widen(int *t, int *room) {
    for (size_t by = 1; by < TINTS * TINTS * TINTS; by *= TINTS) {
        memcpy(room, t, sizeof *t * TINTS * TINTS * TINTS);
        for (size_t i = 0; i < TINTS * TINTS * TINTS; i++) {
            size_t at = i / by % TINTS;
            t[i] = room[i] + (at ? room[i - by] : 0) + (at < TINTS - 1 ? room[i + by] : 0);
        }
    }
}

/* parts key k by what speaks for the ground and for a cel, along the steps of the drawing. A step that stands still is no
 * outline of a thing that moves: what is on both sides of it is the ground. */
static void part(b1u_carry *c, int k, const float *stay, const float *go, float *cel) {
    int w = c->w, h = c->h;
    size_t n = (size_t)w * (size_t)h;
    const v4 *s = c->small[k];
    spot *q = c->g;
    memset(q, 0, sizeof *q * n);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            size_t p = (size_t)y * (size_t)w + (size_t)x;
            q[p].e = (int)((stay[p] - go[p]) * UNIT);
            for (int i = 0; i < 2; i++) {
                if (i ? y + 1 >= h : x + 1 >= w) continue;
                size_t o = i ? p + (size_t)w : p + 1;
                float t = step(s[p], s[o]) / CEL_STEP, a = stay[p] - go[p], b = stay[o] - go[o], still = clamp(a > b ? a : b, 0, 1);
                q[p].cap[i] = q[o].cap[i + 2] = (int)(CEL_CUT * (still + (1 - still) / (1 + t * t)) * UNIT);
            }
        }
    for (size_t p = 0; p < n; p++) c->list[p] = (int)p;
    cut(q, w, c->list, (int)n, c->queue, c->loose);
    for (size_t p = 0; p < n; p++) cel[p] = q[p].level < 0;
}

/* The motion is asked for again, of the cels alone: the ground is painted over in both keys, all in one colour. What stands
 * still behind a thing holds on to it, as the network sees it, and the more so the more is drawn there. */
static int cels_alone(b1u_carry *c) {
    size_t n = (size_t)c->w * (size_t)c->h, m = 0;
    double sum[3] = {0};
    for (int k = 0; k < 2; k++)
        for (size_t p = 0; p < n; p++)
            if (c->cel[k][p] < 0.5f) {
                m++;
                for (int i = 0; i < 3; i++) sum[i] += (double)c->small[k][p][i];
            }
    if (!m) return 0;
    uint8_t *px = room(8 * n);
    if (!px) return -1;
    for (int k = 0; k < 2; k++)
        for (size_t p = 0; p < n; p++) {
            uint8_t *to = px + 4 * (n * (size_t)k + p);
            for (int i = 0; i < 3; i++) to[i] = (uint8_t)(255 * (c->cel[k][p] < 0.5f ? (float)(sum[i] / (double)m) : c->small[k][p][i]) + 0.5f);
            to[3] = 255;
        }
    b1u_flow_pair *pair = b1u_flow_start(c->net, px, px + 4 * n, c->w, c->h, c->threads);
    free(px);
    b1u_flow_end(c->alone), c->alone = pair;
    return pair ? 0 : -1;
}

int b1u_carry_seen(b1u_carry *c, const uint8_t *a, const uint8_t *b, int others) {
    int w = c->w, h = c->h;
    size_t n = (size_t)w * (size_t)h;
    float *cel[2] = {room(sizeof(float) * n), room(sizeof(float) * n)};
    uint8_t *both = room(2 * n);
    int *of = calloc(3 * TINTS * TINTS * TINTS, sizeof *of); /* how many places of each colour are ground, and how many are cel */
    view *v = &c->v[0];
    if (!cel[0] || !cel[1] || !both || !of || b1u_flow_at(c->pair, 0.5f, LONG_WAY.s, LONG_WAY.n, v->flow, NULL)) {
        free(cel[0]), free(cel[1]), free(both), free(of);
        return -1;
    }
    for (int k = 0; k < 2; k++) free(c->cel[k]), c->cel[k] = NULL;
    memcpy(c->half[1], v->flow, 4 * sizeof(float) * n), c->found[0] = 0, c->found[1] = 1; /* it will be asked for again */
    job J = {.c = c, .v = v};
    v->near = 0;
    for (int k = 0; k < 2; k++) J.k = k, share(c, lay_rows, &J, h);
    share(c, diff_rows, &J, h);
    part_job S = {.c = c, .both = both};
    share(c, both_rows, &S, h), rows_full(both, both + n, w, h);
    for (int k = 0; k < 2; k++) {
        part_job P = {.c = c, .k = k, .seen = k ? b : a, .others = others, .both = both, .stay = c->tmp[2 * k], .go = c->tmp[2 * k + 1]};
        share(c, part_rows, &P, h), part(c, k, P.stay, P.go, cel[k]);
        for (size_t p = 0; p < n; p++)
            if (both[p] || fabsf(P.stay[p] - P.go[p]) > 0.5f) of[(cel[k][p] > 0.5f) * TINTS * TINTS * TINTS + (int)tint(c->small[k][p])]++;
    }
    /* flat colour that the other key does not have there goes by which of the two has more of it */
    for (int i = 0; i < 2; i++) tints_widen(of + i * TINTS * TINTS * TINTS, of + 2 * TINTS * TINTS * TINTS);
    for (int k = 0; k < 2; k++) {
        float *stay = c->tmp[2 * k], *go = c->tmp[2 * k + 1];
        for (size_t p = 0; p < n; p++) {
            if (both[p]) continue;
            size_t t = tint(c->small[k][p]);
            float g = (float)of[t], m = (float)of[TINTS * TINTS * TINTS + t], d = (g - m) / (g + m + CEL_FEW);
            if (d > 0) stay[p] += CEL_TINT * clamp(2 * d - 1, 0, 1) * often((k ? b : a)[p], others);
            else go[p] += CEL_TINT * clamp(-2 * d - 1, 0, 1);
        }
        part(c, k, stay, go, cel[k]);
    }
    memset(both, 0, n);
    for (int k = 0; k < 2; k++) { /* what lies clear of the cels, by whole rows of places first */
        uint8_t *row = both + n;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                const float *q = cel[k] + (size_t)y * (size_t)w + (size_t)x;
                row[(size_t)y * (size_t)w + (size_t)x] = q[0] < 0.5f && (!x || q[-1] < 0.5f) && (x + 1 >= w || q[1] < 0.5f);
            }
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                size_t p = (size_t)y * (size_t)w + (size_t)x;
                both[p] |= (uint8_t)((row[p] && (!y || row[p - (size_t)w]) && (y + 1 >= h || row[p + (size_t)w])) << k);
            }
    }
    for (int k = 0; k < 2; k++) c->cel[k] = cel[k];
    free(c->clear), c->clear = both, free(of);
    return cels_alone(c);
}

/* the keys carried by the motion as it is, and which shows where */
static void tell(b1u_carry *c, view *v, float t) {
    job J = {.c = c, .v = v};
    for (int k = 0; k < 2; k++) J.k = k, share(c, lay_rows, &J, c->h), share(c, torn_rows, &J, c->h);
    share(c, diff_rows, &J, c->h);
    choose(c, v, t);
}

/* The motion found in the i-th way, made that of time t. It is always asked for half-way, where neither key is far: the network
 * finds more of it there than for a time close to one key, and once is enough for all the drawings between the two. */
static int see(b1u_carry *c, view *v, int i, float t) {
    const way *how = ASKS[c->alone != NULL][i].way;
    size_t bytes = 4 * sizeof(float) * (size_t)c->w * (size_t)c->h;
    if (c->found[i]) memcpy(v->flow, c->half[i], bytes);
    else if (b1u_flow_at(ASKS[c->alone != NULL][i].alone ? c->alone : c->pair, 0.5f, how->s, how->n, v->flow, NULL)) return -1;
    job J = {.c = c, .v = v};
    v->near = 0;
    if (c->found[i] < 2) {
        share(c, still_rows, &J, c->h);
        for (int k = 0; k < 2; k++) calm(c, v, k);
        memcpy(c->half[i], v->flow, bytes), c->found[i] = 2;
    } else
        for (J.k = 0; J.k < 2; J.k++) share(c, lay_rows, &J, c->h); /* the keys carried half-way, by which it is timed */
    even(c, v, 0.5f, t);
    return 0;
}

/* what comes of it, the picture being made of key near */
static void make(b1u_carry *c, view *v, int near, float t) {
    v->near = near;
    for (int i = 0; i < 2 * ROUNDS; i++) {
        tell(c, v, t);
        for (int k = 0; k < 2; k++) (i & 1 ? spread : settle)(c, v, k);
    }
    tell(c, v, t);
    v->cost += bends(c, v), v->apart = 0;
    for (size_t p = 0, n = (size_t)c->w * (size_t)c->h; p < n; p++)
        if (!v->still[0][p] && !v->still[1][p]) v->apart += (double)v->diff[p];
}

/* What is held against it, in all. Where things really go, both keys show the same thing: that tells the better motion, and
 * a drawing nothing of which is torn may still be in the wrong place. */
static double against(const view *v) { return v->cost + APART * v->apart; }

int b1u_carry_at(b1u_carry *c, float t, uint8_t *out) {
    int best = 0, middle = t > 0.49f && t < 0.51f, made = 0; /* half-way both keys are as near, and each is tried */
    size_t n = (size_t)c->w * (size_t)c->h;
    for (int i = 0; i < 2; i++) {
        if (i && c->v[best].cost < LITTLE * (double)n) break;
        for (int k = 0; k <= middle; k++) {
            if (k && c->v[best].cost < LITTLE * (double)n) break;
            view *v = &c->v[made ? !best : 0];
            if (k) memcpy(v->flow, c->kept, 4 * sizeof(float) * n);
            else if (see(c, v, i, t)) return -1;
            if (middle && !k) memcpy(c->kept, v->flow, 4 * sizeof(float) * n);
            make(c, v, middle ? k : t > 0.5f, t);
            if (made++ && against(v) < against(&c->v[best])) best = !best;
        }
    }
    paint(c, &c->v[best], out);
    return 0;
}

void b1u_carry_end(b1u_carry *c) {
    if (!c) return;
    b1u_flow_end(c->pair), b1u_flow_end(c->alone);
    for (int k = 0; k < 2; k++) {
        view *v = &c->v[k];
        free(c->small[k]), free(v->flow), free(v->diff), free(v->far), free(v->lay[k]), free(v->lay[!k]), free(v->still[k]), free(v->still[!k]), free(c->cel[k]), free(c->half[k]);
        for (int i = 0; i < 2; i++)
            for (int d = 0; d < 2; d++) free(v->torn[i][d]);
    }
    for (int k = 0; k < 5; k++) free(c->pad[k]);
    for (int k = 0; k < 6; k++) free(c->tmp[k]);
    for (int k = 0; k < c->threads; k++) free(c->desk[k]);
    free(c->clear), free(c->sure), free(c->g), free(c->list), free(c->queue), free(c->loose), free(c->same), free(c->share), free(c->agree), free(c->kept), free(c->cells), free(c->ground), free(c);
}
