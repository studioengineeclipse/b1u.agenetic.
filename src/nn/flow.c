/*
 * B1U flow (include/b1u/flow.h): runs RIFE 4.25's IFNet. A small encoder gives each picture four
 * planes of features. Then five blocks, each a small residual network, refine a guess of the motion
 * from coarse to fine: a block sees both pictures (and features) carried by the motion found so
 * far, the time, the last share and eight planes of notes from the block before, all shrunk by its
 * scale, and gives a correction to the motion, a new share and new notes. The caller chooses the steps.
 *
 * Every convolution works a register of neighbouring places at a time over eight outputs: each output
 * is one sum in a fixed order, whatever the width of the registers and the number of threads; only
 * + - * / on floats.
 */
#include "b1u/flow.h"
#include "b1u/core.h"
#include "b1u/tensor.h"
#include "../core/rows.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    NB = 8,     /* outputs at a time */
    SIDE = 16,  /* floats of nothing on either side of a row: what lies outside the picture, and room to write past it */
    BLOCKS = 5,
    RES = 8,    /* residual convolutions of a block */
    FEAT = 4,   /* features of a picture */
    OUT = 13,   /* a block's planes: 4 of motion, the share, 8 of notes */
    STATE = 16, /* the same for each pixel, side by side, and 3 unused */
    MOST = 32   /* the most a step's picture is shrunk by; a block halves it twice more */
};
static const int WIDE[BLOCKS] = {192, 128, 96, 64, 32};
#define SLOPE 0.2f

typedef float v8 __attribute__((vector_size(32), aligned(4), may_alias));
typedef float v16 __attribute__((vector_size(64), aligned(4), may_alias));

typedef struct {
    int nin, nout, sets; /* sets: 1, or 4 for a transposed one, whose outputs in even and odd rows and columns take other weights */
    int n;               /* inputs of an output: nin x 9, or nin x 4 */
    float *w;            /* per set, per NB outputs, per input, those outputs' */
    float *bias;
} conv;

struct b1u_flow_net {
    conv e[4]; /* the encoder: 3 to 16 at half size, 16, 16, and back up to FEAT */
    struct {
        conv in[2], res[RES], out;
    } b[BLOCKS];
    char meta[2048];
};

static void *alloc64(size_t n) {
    void *p = NULL;
    return posix_memalign(&p, 64, n ? n : 64) ? NULL : p;
}

/* ---------------------------------------------------------------- the network */

static const b1u_tensor *want(const b1u_tpack *p, const char *name, int rank, const int *shape, char *err, size_t errn) {
    const b1u_tensor *t = b1u_tpack_find(p, name);
    int ok = t && t->rank == rank && (t->dtype == B1U_DT_F16 || t->dtype == B1U_DT_F32);
    for (int k = 0; ok && k < rank; k++) ok = t->shape[k] == (uint32_t)shape[k];
    if (!ok) snprintf(err, errn, "not a flow network: %s %s", name, t ? "is not of the size it should be" : "is missing");
    return ok ? t : NULL;
}

/* name.w and name.b (and name.k, by which a residual convolution's outputs are multiplied): 3x3
 * weights as outputs x inputs x 3 x 3, those of a transposed one as inputs x outputs x 4 x 4 */
static int conv_load(conv *L, const b1u_tpack *p, const char *name, int nin, int nout, int up, int gain, char *err, size_t errn) {
    char s[64];
    int sw[4] = {up ? nin : nout, up ? nout : nin, up ? 4 : 3, up ? 4 : 3}, sb[1] = {nout}, wide = (nout + NB - 1) / NB * NB;
    snprintf(s, sizeof s, "%s.w", name);
    const b1u_tensor *w = want(p, s, 4, sw, err, errn);
    snprintf(s, sizeof s, "%s.b", name);
    const b1u_tensor *b = w ? want(p, s, 1, sb, err, errn) : NULL, *k = NULL;
    snprintf(s, sizeof s, "%s.k", name);
    if (b && gain) k = want(p, s, 1, sb, err, errn);
    if (!w || !b || (gain && !k)) return -1;
    L->nin = nin, L->nout = nout, L->sets = up ? 4 : 1, L->n = nin * (up ? 4 : 9);
    size_t set = (size_t)L->n * (size_t)wide;
    L->w = alloc64(sizeof(float) * set * (size_t)L->sets), L->bias = alloc64(sizeof(float) * (size_t)wide);
    if (!L->w || !L->bias) {
        snprintf(err, errn, "out of memory");
        return -1;
    }
    memset(L->w, 0, sizeof(float) * set * (size_t)L->sets), memset(L->bias, 0, sizeof(float) * (size_t)wide);
    for (int o = 0; o < nout; o++) {
        float g = k ? b1u_tensor_get(k, (size_t)o) : 1;
        L->bias[o] = b1u_tensor_get(b, (size_t)o) * g;
        for (int i = 0; i < nin; i++)
            for (int z = 0; z < 4 * L->sets; z++) {
                if (!up && z) break;
                if (!up)
                    for (int q = 0; q < 9; q++)
                        L->w[((size_t)(o / NB) * L->n + (size_t)i * 9 + q) * NB + o % NB] = b1u_tensor_get(w, ((size_t)o * nin + i) * 9 + q) * g;
                else {
                    /* the place in the weights of input row 0 or 1 (z & 2) and column 0 or 1 (z & 1), as seen
                     * from an even or odd row (py) and column (px): see up_rows */
                    int py = z >> 3 & 1, px = z >> 2 & 1, ky = z & 2 ? (py ? 0 : 3) : (py ? 2 : 1), kx = z & 1 ? (px ? 0 : 3) : (px ? 2 : 1);
                    L->w[set * (size_t)(z >> 2) + ((size_t)(o / NB) * L->n + (size_t)i * 4 + (z & 3)) * NB + o % NB] = b1u_tensor_get(w, ((size_t)i * nout + o) * 16 + ky * 4 + kx);
                }
            }
    }
    return 0;
}

/* the pack in the program (flow_pack.c) */
extern const uint8_t b1u_flow_pack[], b1u_flow_pack_end[];
extern const int b1u_flow_packed;

b1u_flow_net *b1u_flow_open(const char *path, char *err, size_t errn) {
    char scrap[8], s[32];
    if (!err) err = scrap, errn = sizeof scrap;
    b1u_tpack p;
    if (!path && !b1u_flow_packed) {
        snprintf(err, errn, "this build has no flow network in it: give one as a .b1w pack");
        return NULL;
    }
    if (path ? b1u_tpack_load(&p, path, err, errn) : b1u_tpack_read(&p, b1u_flow_pack, (size_t)(b1u_flow_pack_end - b1u_flow_pack), err, errn)) {
        b1u_tpack_free(&p);
        return NULL;
    }
    b1u_flow_net *m = calloc(1, sizeof *m);
    int bad = !m;
    if (bad) snprintf(err, errn, "out of memory");
    for (int k = 0; k < 4 && !bad; k++) {
        snprintf(s, sizeof s, "enc%d", k);
        bad = conv_load(&m->e[k], &p, s, k ? 16 : 3, k < 3 ? 16 : FEAT, k == 3, 0, err, errn) != 0;
    }
    for (int i = 0; i < BLOCKS && !bad; i++) {
        int c = WIDE[i];
        for (int k = 0; k < 2 && !bad; k++) {
            snprintf(s, sizeof s, "b%d.in%d", i, k);
            bad = conv_load(&m->b[i].in[k], &p, s, k ? c / 2 : i ? 28 : 15, k ? c : c / 2, 0, 0, err, errn) != 0;
        }
        for (int k = 0; k < RES && !bad; k++) {
            snprintf(s, sizeof s, "b%d.res%d", i, k);
            bad = conv_load(&m->b[i].res[k], &p, s, c, c, 0, 1, err, errn) != 0;
        }
        snprintf(s, sizeof s, "b%d.out", i);
        if (!bad) bad = conv_load(&m->b[i].out, &p, s, c, 4 * OUT, 1, 0, err, errn) != 0;
    }
    if (!bad) snprintf(m->meta, sizeof m->meta, "%s", p.meta);
    b1u_tpack_free(&p);
    if (!bad) return m;
    b1u_flow_close(m);
    return NULL;
}

void b1u_flow_close(b1u_flow_net *m) {
    if (!m) return;
    for (int k = 0; k < 4; k++) free(m->e[k].w), free(m->e[k].bias);
    for (int i = 0; i < BLOCKS; i++) {
        for (int k = 0; k < 2; k++) free(m->b[i].in[k].w), free(m->b[i].in[k].bias);
        for (int k = 0; k < RES; k++) free(m->b[i].res[k].w), free(m->b[i].res[k].bias);
        free(m->b[i].out.w), free(m->b[i].out.bias);
    }
    free(m);
}

const char *b1u_flow_about(const b1u_flow_net *m, const char *key, char *out, size_t n) {
    if (n && !b1u_meta_get(m->meta, key, out, n)) out[0] = 0;
    return out;
}

/* ---------------------------------------------------------------- planes, and work shared out by rows */

/* c planes of h x w floats, each row between two SIDEs of nothing */
typedef struct {
    float *p;
    int c, h, w;
    size_t row, plane, cap;
} vol;

static float *at(const vol *v, int c, int y) { return v->p + v->plane * (size_t)c + v->row * (size_t)y + SIDE; }

/* room in v for planes of this size, all nothing; what v had is given up */
static int vol_set(vol *v, int c, int h, int w) {
    v->c = c, v->h = h, v->w = w, v->row = ((size_t)w + 15) / 16 * 16 + 2 * SIDE, v->plane = v->row * (size_t)h;
    size_t n = v->plane * (size_t)c;
    if (n > v->cap) {
        free(v->p);
        v->p = alloc64(sizeof(float) * n), v->cap = v->p ? n : 0;
        if (!v->p) return -1;
    }
    memset(v->p, 0, sizeof(float) * n);
    return 0;
}

struct b1u_flow_pair {
    const b1u_flow_net *m;
    int w, h, W, H, threads; /* the pictures, and the size they are filled out to */
    float *a, *b;            /* H x W x 8: a picture's red, green, blue and features, side by side */
    float *st;               /* H x W x STATE: the motion, the share, the notes */
    vol in, half, x[2], res; /* a block's input, after its first convolution, the pair it goes back and forth in, its answer */
    float *desk[ROWS_MOST];       /* what a thread writes on */
    size_t desk_n;           /* floats of it */
};

/* fn over rows 0 to n, shared out among the pair's threads */
static void share(const b1u_flow_pair *P, rows_fn fn, void *ctx, int n) { rows_share(P->threads, P->desk, fn, ctx, n); }

/* ---------------------------------------------------------------- convolutions */

/* NB sums over n inputs: z[o] = sum of w[i][o] v[i] */
static void multiply(const float *restrict w, const float *restrict v, float *restrict z, int n) {
    vf a0 = {0}, a1 = {0}, a2 = {0}, a3 = {0}, a4 = {0}, a5 = {0}, a6 = {0}, a7 = {0};
    for (int i = 0; i < n; i++, v += LANES, w += NB) {
        vf q = *(const vf *)v;
        a0 += w[0] * q, a1 += w[1] * q, a2 += w[2] * q, a3 += w[3] * q;
        a4 += w[4] * q, a5 += w[5] * q, a6 += w[6] * q, a7 += w[7] * q;
    }
    vf *r = (vf *)z;
    r[0] = a0, r[1] = a1, r[2] = a2, r[3] = a3, r[4] = a4, r[5] = a5, r[6] = a6, r[7] = a7;
}

typedef struct {
    const conv *L;
    const vol *in, *out;
    int step; /* 1, or 2: every other row and column */
    int skip; /* the input is added to the output */
} cjob;

/* a thread's desk for a convolution: where its inputs are, a register of each, the outputs, and rows of its own */
typedef struct {
    const float **src;
    float *v, *z, *row;
} desk;

enum { ADDR = (sizeof(const float *) + sizeof(float) - 1) / sizeof(float) }; /* floats that an address takes the room of */

static desk desk_lay(float *p, int n, int nout) {
    desk d;
    d.src = (const float **)(void *)p, p += ((size_t)n * ADDR + 15) / 16 * 16;
    d.v = p, p += (size_t)n * LANES;
    d.z = p, p += (size_t)(nout + NB) * LANES;
    d.row = p;
    return d;
}

static size_t desk_size(int n, int nout, int rows, int w) {
    return (size_t)n * (ADDR + LANES) + (size_t)(nout + NB) * LANES + 64 + (size_t)rows * ((size_t)w + 16 + 2 * SIDE);
}

/* the outputs at places x on, from the inputs at src + x */
static void places(const conv *L, int set, const desk *d, int x) {
    int n = L->n;
    for (int t = 0; t < n; t++) ((vf *)d->v)[t] = *(const vf *)(d->src[t] + x);
    const float *w = L->w + (size_t)set * (size_t)n * (size_t)((L->nout + NB - 1) / NB * NB);
    for (int o = 0; o < L->nout; o += NB) multiply(w + (size_t)o * (size_t)n, d->v, d->z + (size_t)o * LANES, n);
}

static float NOTHING[(1 << 13) + 4 * SIDE]; /* a row outside the picture: never written */

/* 3x3 convolutions, followed by the leaky slope */
static void conv_rows(void *ctx, int lo, int hi, float *p) {
    const cjob *J = ctx;
    const conv *L = J->L;
    const vol *I = J->in, *O = J->out;
    desk d = desk_lay(p, L->n, L->nout);
    size_t own = ((size_t)O->w + 15) / 16 * 16 + 2 * SIDE;
    if (J->step == 2) memset(d.row, 0, sizeof(float) * own * (size_t)L->nin * 6);
    for (int y = lo; y < hi; y++) {
        for (int i = 0; i < L->nin; i++)
            for (int k = 0; k < 3; k++) {
                int yy = y * J->step + k - 1, out = yy < 0 || yy >= I->h;
                const float *r = out ? NOTHING + SIDE : at(I, i, yy), **s = d.src + (i * 3 + k) * 3;
                if (J->step == 1) {
                    s[0] = r - 1, s[1] = r, s[2] = r + 1;
                    continue;
                }
                float *ev = d.row + own * (size_t)(6 * i + 2 * k) + SIDE, *od = ev + own;
                for (int x = 0; x < O->w; x++) ev[x] = r[2 * x], od[x] = r[2 * x + 1];
                s[0] = od - 1, s[1] = ev, s[2] = od;
            }
        for (int x = 0; x < O->w; x += LANES) {
            places(L, 0, &d, x);
            for (int o = 0; o < L->nout; o++) {
                vf r = ((vf *)d.z)[o] + L->bias[o];
                if (J->skip) r += *(const vf *)(at(I, o, y) + x);
                vi neg = r < 0.0f;
                *(vf *)(at(O, o, y) + x) = (vf)((neg & (vi)(r * SLOPE)) | (~neg & (vi)r));
            }
        }
        for (int o = 0; o < L->nout; o++)
            for (int x = O->w; x % LANES; x++) at(O, o, y)[x] = 0;
    }
}

/* 4x4 transposed convolutions, twice as large: an output in an even row takes the input rows half its
 * number and the one before, in an odd row that and the one after, and columns alike. In a block
 * every four planes then become one, twice as large again (its pixels shuffled in). */
static void up_rows(void *ctx, int lo, int hi, float *p) {
    const cjob *J = ctx;
    const conv *L = J->L;
    const vol *I = J->in, *O = J->out;
    desk d = desk_lay(p, L->n, L->nout);
    size_t own = ((size_t)I->w + 15) / 16 * 16 + 2 * SIDE;
    for (int y = lo; y < hi; y++) {
        int py = y & 1, m = y >> 1;
        for (int px = 0; px < 2; px++) {
            for (int i = 0; i < L->nin; i++)
                for (int k = 0; k < 2; k++) {
                    int yy = k ? (py ? m + 1 : m - 1) : m;
                    const float *r = yy < 0 || yy >= I->h ? NOTHING + SIDE : at(I, i, yy), **s = d.src + i * 4 + 2 * k;
                    s[0] = r, s[1] = px ? r + 1 : r - 1;
                }
            for (int x = 0; x < I->w; x += LANES) {
                places(L, 2 * py + px, &d, x);
                for (int o = 0; o < L->nout; o++) *(vf *)(d.row + own * (size_t)(2 * o + px) + SIDE + x) = ((vf *)d.z)[o] + L->bias[o];
            }
        }
#define ROW(o, px) (d.row + own * (size_t)(2 * (o) + (px)) + SIDE)
        if (J->skip) /* shuffled */
            for (int c = 0; c < O->c; c++)
                for (int k = 0; k < 2; k++) {
                    const float *a = ROW(4 * c + 2 * k, 0), *b = ROW(4 * c + 2 * k + 1, 0), *e = ROW(4 * c + 2 * k, 1), *f = ROW(4 * c + 2 * k + 1, 1);
                    float *r = at(O, c, 2 * y + k);
                    for (int x = 0; x < I->w; x++) r[4 * x] = a[x], r[4 * x + 1] = b[x], r[4 * x + 2] = e[x], r[4 * x + 3] = f[x];
                }
        else
            for (int c = 0; c < O->c; c++) {
                const float *a = ROW(c, 0), *b = ROW(c, 1);
                float *r = at(O, c, y);
                for (int x = 0; x < I->w; x++) r[2 * x] = a[x], r[2 * x + 1] = b[x];
            }
#undef ROW
    }
}

/* ---------------------------------------------------------------- the steps */

/* adds the eight values side by side at (x, y) of H x W, between pixels, at the edge where it is outside */
static void add(v8 *to, const float *p, int W, int H, float x, float y) {
    x = x > 0 ? x < W - 1 ? x : (float)(W - 1) : 0, y = y > 0 ? y < H - 1 ? y : (float)(H - 1) : 0;
    int x0 = (int)x, y0 = (int)y, dx = x0 < W - 1 ? 8 : 0;
    float fx = x - (float)x0, fy = y - (float)y0;
    const float *q = p + ((size_t)y0 * (size_t)W + (size_t)x0) * 8, *r = y0 < H - 1 ? q + (size_t)W * 8 : q;
    v8 t = *(const v8 *)q * (1 - fx) + *(const v8 *)(q + dx) * fx, u = *(const v8 *)r * (1 - fx) + *(const v8 *)(r + dx) * fx;
    *to += t * (1 - fy) + u * fy;
}

typedef struct {
    const b1u_flow_pair *P;
    int s, first; /* the step's scale; nothing is known yet */
    float t;
} sjob;

/* a block's input at 1/s of the size: both pictures carried by the motion so far, the time, the share,
 * the notes and the motion. A small pixel is the mean of the four in the middle of its square. */
static void see_rows(void *ctx, int lo, int hi, float *d) {
    (void)d;
    const sjob *J = ctx;
    const b1u_flow_pair *P = J->P;
    const vol *I = &P->in;
    int s = J->s, n = s > 1 ? 2 : 1, W = P->W, H = P->H, c0 = s > 1 ? s / 2 - 1 : 0;
    float part = 1.0f / (float)(n * n), is = 1.0f / (float)s;
    for (int y = lo; y < hi; y++) {
        float *to[32];
        for (int c = 0; c < I->c; c++) to[c] = at(I, c, y);
        for (int x = 0; x < I->w; x++) {
            v8 a = {0}, b = {0};
            v16 st = {0};
            for (int j = 0; j < n; j++)
                for (int i = 0; i < n; i++) {
                    int yy = y * s + c0 + j, xx = x * s + c0 + i;
                    size_t k = (size_t)yy * (size_t)W + (size_t)xx;
                    if (J->first) {
                        a += *(const v8 *)(P->a + 8 * k), b += *(const v8 *)(P->b + 8 * k);
                        continue;
                    }
                    const float *q = P->st + STATE * k;
                    add(&a, P->a, W, H, (float)xx + q[0], (float)yy + q[1]), add(&b, P->b, W, H, (float)xx + q[2], (float)yy + q[3]);
                    st += *(const v16 *)q;
                }
            a *= part, b *= part, st *= part;
            for (int c = 0; c < 3; c++) to[c][x] = a[c], to[3 + c][x] = b[c];
            for (int c = 0; c < FEAT; c++) to[6 + c][x] = a[3 + c], to[10 + c][x] = b[3 + c];
            to[14][x] = J->t;
            if (J->first) continue;
            for (int c = 0; c < 9; c++) to[15 + c][x] = st[4 + c];
            for (int c = 0; c < 4; c++) to[24 + c][x] = st[c] * is;
        }
    }
}

/* the block's answer, at full size again, taken in: the motion added to, the rest replaced */
static void take_rows(void *ctx, int lo, int hi, float *d) {
    const sjob *J = ctx;
    const b1u_flow_pair *P = J->P;
    const vol *R = &P->res;
    int s = J->s, W = P->W;
    float *e = d, is = 1.0f / (float)s; /* a small row, its planes side by side */
    memset(e, 0, sizeof(float) * STATE * (size_t)R->w);
    for (int y = lo; y < hi; y++) {
        float v = ((float)y + 0.5f) * is - 0.5f;
        if (v < 0) v = 0;
        int y0 = (int)v, y1 = y0 < R->h - 1 ? y0 + 1 : y0;
        float fy = v - (float)y0;
        for (int c = 0; c < OUT; c++) {
            const float *q = at(R, c, y0), *r = at(R, c, y1);
            float g = c < 4 ? (float)s : 1;
            for (int x = 0; x < R->w; x++) e[STATE * x + c] = (q[x] * (1 - fy) + r[x] * fy) * g;
        }
        float *st = P->st + (size_t)y * (size_t)W * STATE;
        for (int x = 0; x < W; x++, st += STATE) {
            float u = ((float)x + 0.5f) * is - 0.5f;
            if (u < 0) u = 0;
            int x0 = (int)u, x1 = x0 < R->w - 1 ? x0 + 1 : x0;
            float fx = u - (float)x0;
            v16 q = *(const v16 *)(e + STATE * x0) * (1 - fx) + *(const v16 *)(e + STATE * x1) * fx;
            if (!J->first) q[0] += st[0], q[1] += st[1], q[2] += st[2], q[3] += st[3];
            *(v16 *)st = q;
        }
    }
}

static int conv_go(const b1u_flow_pair *P, const conv *L, const vol *in, vol *out, int step, int skip) {
    if (vol_set(out, L->nout, in->h / step, in->w / step)) return -1;
    cjob J = {L, in, out, step, skip};
    share(P, conv_rows, &J, out->h);
    return 0;
}

static int step_go(b1u_flow_pair *P, int i, int s, float t, int first) {
    sjob S = {P, s, first, t};
    if (vol_set(&P->in, first ? 15 : 28, P->H / s, P->W / s)) return -1;
    share(P, see_rows, &S, P->in.h);
    if (conv_go(P, &P->m->b[i].in[0], &P->in, &P->half, 2, 0) || conv_go(P, &P->m->b[i].in[1], &P->half, &P->x[0], 2, 0)) return -1;
    for (int k = 0; k < RES; k++)
        if (conv_go(P, &P->m->b[i].res[k], &P->x[k & 1], &P->x[~k & 1], 1, 1)) return -1;
    if (vol_set(&P->res, OUT, P->in.h, P->in.w)) return -1;
    cjob J = {&P->m->b[i].out, &P->x[RES & 1], &P->res, 1, 1};
    share(P, up_rows, &J, P->in.h / 2);
    share(P, take_rows, &S, P->H);
    return 0;
}

static int steps_go(b1u_flow_pair *P, float t, const b1u_flow_step *s, int n) {
    if (n < 1 || s[0].block != 0) return -1;
    for (int k = 0; k < n; k++)
        if (s[k].block < 0 || s[k].block >= BLOCKS || (k && !s[k].block) || s[k].scale < 1 || s[k].scale > MOST || (s[k].scale & (s[k].scale - 1))) return -1;
    for (int k = 0; k < n; k++)
        if (step_go(P, s[k].block, s[k].scale, t, k == 0)) return -1;
    return 0;
}

/* ---------------------------------------------------------------- pictures in, motion out */

typedef struct {
    const b1u_flow_pair *P;
    const uint8_t *px;
    float *to;
    vol *v;
} pjob;

/* the picture in planes, filled out with its last row and column */
static void px_rows(void *ctx, int lo, int hi, float *d) {
    (void)d;
    const pjob *J = ctx;
    int w = J->P->w, h = J->P->h;
    for (int y = lo; y < hi; y++) {
        const uint8_t *s = J->px + 4 * (size_t)w * (size_t)(y < h ? y : h - 1);
        for (int x = 0; x < J->P->W; x++) {
            const uint8_t *q = s + 4 * (x < w ? x : w - 1);
            int a = q[3];
            for (int c = 0; c < 3; c++) at(J->v, c, y)[x] = (float)((q[c] * a + 255 * (255 - a) + 127) / 255) / 255.0f;
        }
    }
}

static void mix_rows(void *ctx, int lo, int hi, float *d) {
    (void)d;
    const pjob *J = ctx;
    const b1u_flow_pair *P = J->P;
    for (int y = lo; y < hi; y++) {
        float *to = J->to + (size_t)y * (size_t)P->W * 8;
        const float *p[3 + FEAT];
        for (int c = 0; c < 3; c++) p[c] = at(J->v, c, y);
        for (int c = 0; c < FEAT; c++) p[3 + c] = at(&P->res, c, y);
        for (int x = 0; x < P->W; x++, to += 8) {
            for (int c = 0; c < 3 + FEAT; c++) to[c] = p[c][x];
            to[7] = 0;
        }
    }
}

static int picture(b1u_flow_pair *P, const uint8_t *px, float *to) {
    if (vol_set(&P->in, 3, P->H, P->W)) return -1;
    pjob J = {P, px, to, &P->in};
    share(P, px_rows, &J, P->H);
    if (conv_go(P, &P->m->e[0], &P->in, &P->half, 2, 0) || conv_go(P, &P->m->e[1], &P->half, &P->x[0], 1, 0) || conv_go(P, &P->m->e[2], &P->x[0], &P->x[1], 1, 0)) return -1;
    if (vol_set(&P->res, FEAT, P->H, P->W)) return -1;
    cjob U = {&P->m->e[3], &P->x[1], &P->res, 1, 0};
    share(P, up_rows, &U, P->H);
    share(P, mix_rows, &J, P->H);
    return 0;
}

b1u_flow_pair *b1u_flow_start(const b1u_flow_net *m, const uint8_t *a, const uint8_t *b, int w, int h, int threads) {
    if (w < 1 || h < 1 || w > 1 << 13 || h > 1 << 13 || (size_t)w * (size_t)h > (size_t)1 << 24) return NULL;
    b1u_flow_pair *P = calloc(1, sizeof *P);
    if (!P) return NULL;
    if (threads <= 0) threads = b1u_cpu_count();
    P->m = m, P->w = w, P->h = h, P->threads = threads < ROWS_MOST ? threads : ROWS_MOST;
    P->W = (w + 4 * MOST - 1) / (4 * MOST) * (4 * MOST), P->H = (h + 4 * MOST - 1) / (4 * MOST) * (4 * MOST);
    size_t n = (size_t)P->W * (size_t)P->H;
    P->a = alloc64(sizeof(float) * 8 * n), P->b = alloc64(sizeof(float) * 8 * n), P->st = alloc64(sizeof(float) * STATE * n);
    int bad = !P->a || !P->b || !P->st;
    /* the most any row of work takes: the inputs of the widest convolution, its rows cut in two, a small row of STATE */
    P->desk_n = desk_size(9 * WIDE[0], WIDE[0], 6 * WIDE[0] / 2, P->W / 2) + STATE * (size_t)P->W;
    for (int i = 0; i < P->threads && !bad; i++) bad = !(P->desk[i] = alloc64(sizeof(float) * P->desk_n));
    if (!bad) bad = picture(P, a, P->a) || picture(P, b, P->b);
    if (!bad) return P;
    b1u_flow_end(P);
    return NULL;
}

void b1u_flow_end(b1u_flow_pair *P) {
    if (!P) return;
    free(P->a), free(P->b), free(P->st);
    free(P->in.p), free(P->half.p), free(P->x[0].p), free(P->x[1].p), free(P->res.p);
    for (int i = 0; i < P->threads; i++) free(P->desk[i]);
    free(P);
}

/* 1 / (1 + e^-x), of + - * / alone */
static float sigmoid(float x) {
    if (x > 30) return 1;
    if (x < -30) return 0;
    double v = -(double)x / 0.69314718055994530942;
    int k = (int)(v < 0 ? v - 0.5 : v + 0.5);
    double r = -(double)x - k * 0.69314718055994530942, e = 1;
    for (int i = 11; i > 0; i--) e = 1 + e * r / i;
    for (; k > 0; k--) e *= 2;
    for (; k < 0; k++) e *= 0.5;
    return (float)(1 / (1 + e));
}

typedef struct {
    const b1u_flow_pair *P;
    float *flow, *part;
} ojob;

static void out_rows(void *ctx, int lo, int hi, float *d) {
    (void)d;
    const ojob *J = ctx;
    const b1u_flow_pair *P = J->P;
    size_t n = (size_t)P->w * (size_t)P->h;
    for (int y = lo; y < hi; y++) {
        const float *q = P->st + STATE * (size_t)y * (size_t)P->W;
        size_t k = (size_t)y * (size_t)P->w;
        for (int x = 0; x < P->w; x++, k++, q += STATE) {
            for (int c = 0; c < 4; c++) J->flow[n * (size_t)c + k] = q[c];
            if (J->part) J->part[k] = sigmoid(q[4]);
        }
    }
}

int b1u_flow_at(b1u_flow_pair *P, float t, const b1u_flow_step *steps, int n, float *flow, float *part) {
    if (steps_go(P, t, steps, n)) return -1;
    ojob J = {P, flow, part};
    share(P, out_rows, &J, P->h);
    return 0;
}
