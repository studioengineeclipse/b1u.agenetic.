/*
 * B1U enlarger (include/b1u/enlarge.h): runs realesr-animevideov3, Real-ESRGAN's small network for
 * anime video. An SRVGGNetCompact: a 3x3 convolution from the picture's 3 channels to 64, sixteen
 * from 64 to 64, each followed by a leaky slope of its own per channel (PReLU), and one from 64 to
 * 48, which are the sixteen places of a 4x4 block for each of red, green and blue. Added to the
 * picture's own pixel, repeated, they are the enlarged picture.
 *
 * The convolutions are Winograd's F(4x4, 3x3): 6x6 pieces of the planes, transformed, are multiplied
 * by the transformed kernels place by place, and transformed back they give 4x4 outputs with a
 * quarter of the multiplications. As many pieces go at a time, side by side in a row, as the
 * processor has floats in a register. The planes are kept with each row cut into four, by column
 * mod 4, so that a column of neighbouring pieces is a run of floats and nothing has to be shuffled.
 *
 * Deterministic: every output is one sum in a fixed order, whatever the number of pieces and of
 * outputs worked at a time and the number of threads; only + and * on floats.
 */
#include "b1u/enlarge.h"
#include "b1u/core.h"
#include "b1u/tensor.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#if defined(__AVX512F__)
enum { LANES = 16 }; /* pieces at a time */
#elif defined(__AVX__)
enum { LANES = 8 };
#else
enum { LANES = 4 };
#endif

enum {
    NB = 8, /* outputs at a time */
    BINS = 36,
    FEAT = 64,
    LAYERS = 18,
    RIM = 10,   /* pixels the picture is mirrored out by on each side */
    BAND = 320, /* rows worked at a time, so that a large picture needs no more memory than a wide one */
    LAP = 20    /* and rows on either side that they depend on (one a layer, to a whole piece) */
};

/* a register of floats, at any address */
typedef float vf __attribute__((vector_size(4 * LANES), aligned(4), may_alias));
typedef int32_t vi __attribute__((vector_size(4 * LANES), aligned(4), may_alias));

typedef struct {
    int nin, nout;
    float *w;     /* the transformed kernels: per place (36), per NB outputs, per input, those outputs' */
    float *bias;
    float *slope; /* NULL after the last */
} layer;

struct b1u_enlarger {
    layer l[LAYERS];
    char meta[2048];
};

static void *alloc64(size_t n) {
    void *p = NULL;
    return posix_memalign(&p, 64, n ? n : 64) ? NULL : p;
}

/* ---------------------------------------------------------------- the network */

/* k (3x3) as G k G' */
static void kernel_in(const float *k, double *out) {
    static const double G[6][3] = {{1.0 / 4, 0, 0},           {-1.0 / 6, -1.0 / 6, -1.0 / 6}, {-1.0 / 6, 1.0 / 6, -1.0 / 6},
                                   {1.0 / 24, 1.0 / 12, 1.0 / 6}, {1.0 / 24, -1.0 / 12, 1.0 / 6}, {0, 0, 1}};
    double t[6][3];
    for (int r = 0; r < 6; r++)
        for (int c = 0; c < 3; c++) t[r][c] = G[r][0] * k[c] + G[r][1] * k[3 + c] + G[r][2] * k[6 + c];
    for (int r = 0; r < 6; r++)
        for (int c = 0; c < 6; c++) out[6 * r + c] = t[r][0] * G[c][0] + t[r][1] * G[c][1] + t[r][2] * G[c][2];
}

static const b1u_tensor *want(const b1u_tpack *p, const char *kind, int l, int rank, const int *shape, char *err, size_t errn) {
    char name[64];
    snprintf(name, sizeof name, "%s%02d", kind, l);
    const b1u_tensor *t = b1u_tpack_find(p, name);
    int ok = t && t->rank == rank && (t->dtype == B1U_DT_F16 || t->dtype == B1U_DT_F32);
    for (int k = 0; ok && k < rank; k++) ok = t->shape[k] == (uint32_t)shape[k];
    if (!ok) snprintf(err, errn, "not an enlarging network: %s %s", name, t ? "is not of the size it should be" : "is missing");
    return ok ? t : NULL;
}

static int layer_load(layer *L, const b1u_tpack *p, int l, char *err, size_t errn) {
    int nin = l ? FEAT : 3, nout = l + 1 < LAYERS ? FEAT : 3 * B1U_ENLARGE_SCALE * B1U_ENLARGE_SCALE;
    int s4[4] = {nout, nin, 3, 3}, s1[1] = {nout};
    const b1u_tensor *k = want(p, "conv", l, 4, s4, err, errn), *b = k ? want(p, "bias", l, 1, s1, err, errn) : NULL;
    const b1u_tensor *a = b && l + 1 < LAYERS ? want(p, "slope", l, 1, s1, err, errn) : NULL;
    if (!k || !b || (l + 1 < LAYERS && !a)) return -1;
    L->nin = nin, L->nout = nout;
    L->w = alloc64(sizeof(float) * BINS * (size_t)nin * (size_t)nout);
    L->bias = alloc64(sizeof(float) * (size_t)nout);
    L->slope = a ? alloc64(sizeof(float) * (size_t)nout) : NULL;
    if (!L->w || !L->bias || (a && !L->slope)) {
        snprintf(err, errn, "out of memory");
        return -1;
    }
    for (int o = 0; o < nout; o++) {
        L->bias[o] = b1u_tensor_get(b, (size_t)o);
        if (a) L->slope[o] = b1u_tensor_get(a, (size_t)o);
        for (int i = 0; i < nin; i++) {
            float q[9];
            double g[BINS];
            for (int z = 0; z < 9; z++) q[z] = b1u_tensor_get(k, ((size_t)o * nin + i) * 9 + z);
            kernel_in(q, g);
            for (int z = 0; z < BINS; z++) L->w[(((size_t)z * (nout / NB) + o / NB) * nin + i) * NB + o % NB] = (float)g[z];
        }
    }
    return 0;
}

/* the pack in the program (enlarge_pack.c) */
extern const uint8_t b1u_enlarge_pack[], b1u_enlarge_pack_end[];
extern const int b1u_enlarge_packed;

b1u_enlarger *b1u_enlarger_open(const char *path, char *err, size_t errn) {
    char scrap[8];
    if (!err) err = scrap, errn = sizeof scrap;
    b1u_tpack p;
    if (!path && !b1u_enlarge_packed) {
        snprintf(err, errn, "this build has no enlarging network in it: give one as a .b1w pack");
        return NULL;
    }
    if (path ? b1u_tpack_load(&p, path, err, errn) : b1u_tpack_read(&p, b1u_enlarge_pack, (size_t)(b1u_enlarge_pack_end - b1u_enlarge_pack), err, errn)) {
        b1u_tpack_free(&p);
        return NULL;
    }
    b1u_enlarger *m = calloc(1, sizeof *m);
    int bad = !m;
    if (bad) snprintf(err, errn, "out of memory");
    for (int l = 0; l < LAYERS && !bad; l++) bad = layer_load(&m->l[l], &p, l, err, errn) != 0;
    if (!bad) snprintf(m->meta, sizeof m->meta, "%s", p.meta);
    b1u_tpack_free(&p);
    if (!bad) return m;
    b1u_enlarger_close(m);
    return NULL;
}

void b1u_enlarger_close(b1u_enlarger *m) {
    for (int l = 0; m && l < LAYERS; l++) free(m->l[l].w), free(m->l[l].bias), free(m->l[l].slope);
    free(m);
}

const char *b1u_enlarger_about(const b1u_enlarger *m, const char *key, char *out, size_t n) {
    if (n && !b1u_meta_get(m->meta, key, out, n)) out[0] = 0;
    return out;
}

/* ---------------------------------------------------------------- the planes */

/* channels of h rows of 4 tw columns inside a rim of zeros. Column 4 t + c of row y is at
 * [y + 1][c][t + 1] of its channel. */
typedef struct {
    float *p;
    size_t row, chan; /* floats to the next row and the next channel; row / 4 to the next c */
} planes;

typedef struct {
    const layer *L;
    planes in, out;
    int tw, lo, hi; /* the pieces of a row; the rows of pieces this thread works */
} job;

/* sums over the inputs for one place of the pieces: z[o] = sum of w[o][i] v[i] */
static void multiply(const float *restrict w, const float *restrict v, float *restrict z, int nin, int nout) {
    for (int o = 0; o < nout; o += NB, z += NB * LANES) {
        const float *x = v;
        vf a0 = {0}, a1 = {0}, a2 = {0}, a3 = {0}, a4 = {0}, a5 = {0}, a6 = {0}, a7 = {0};
        for (int i = 0; i < nin; i++, x += LANES, w += NB) {
            vf q = *(const vf *)x;
            a0 += w[0] * q, a1 += w[1] * q, a2 += w[2] * q, a3 += w[3] * q;
            a4 += w[4] * q, a5 += w[5] * q, a6 += w[6] * q, a7 += w[7] * q;
        }
        vf *r = (vf *)z;
        r[0] = a0, r[1] = a1, r[2] = a2, r[3] = a3, r[4] = a4, r[5] = a5, r[6] = a6, r[7] = a7;
    }
}

/* six values to six (B'), and six to four (A'); step: how far apart they are */
#define IN6(d, s, e, t)                                                                                                                       \
    do {                                                                                                                                      \
        vf p_ = (d)[4 * (s)] - 4.0f * (d)[2 * (s)], q_ = (d)[3 * (s)] - 4.0f * (d)[1 * (s)];                                                   \
        vf u_ = (d)[4 * (s)] - (d)[2 * (s)], v_ = 2.0f * ((d)[3 * (s)] - (d)[1 * (s)]);                                                        \
        (e)[0] = 4.0f * (d)[0] - 5.0f * (d)[2 * (s)] + (d)[4 * (s)];                                                                           \
        (e)[1 * (t)] = p_ + q_, (e)[2 * (t)] = p_ - q_, (e)[3 * (t)] = u_ + v_, (e)[4 * (t)] = u_ - v_;                                        \
        (e)[5 * (t)] = 4.0f * (d)[1 * (s)] - 5.0f * (d)[3 * (s)] + (d)[5 * (s)];                                                               \
    } while (0)

#define OUT4(d, s, e, t)                                                                                                                      \
    do {                                                                                                                                      \
        vf p_ = (d)[1 * (s)] + (d)[2 * (s)], q_ = (d)[1 * (s)] - (d)[2 * (s)];                                                                 \
        vf u_ = (d)[3 * (s)] + (d)[4 * (s)], v_ = (d)[3 * (s)] - (d)[4 * (s)];                                                                 \
        (e)[0] = (d)[0] + p_ + u_, (e)[1 * (t)] = q_ + 2.0f * v_, (e)[2 * (t)] = p_ + 4.0f * u_, (e)[3 * (t)] = q_ + 8.0f * v_ + (d)[5 * (s)]; \
    } while (0)

static void *rows_main(void *arg) {
    const job *J = arg;
    const layer *L = J->L;
    int nin = L->nin, nout = L->nout;
    size_t cs = J->in.row / 4, cd = J->out.row / 4;
    float *v = alloc64(sizeof(float) * BINS * FEAT * LANES), *z = alloc64(sizeof(float) * BINS * FEAT * LANES);
    if (!v || !z) {
        free(v), free(z);
        return (void *)1;
    }
    for (int ty = J->lo; ty < J->hi; ty++)
        for (int t0 = 0; t0 < J->tw; t0 += LANES) {
            for (int i = 0; i < nin; i++) {
                const float *s = J->in.p + J->in.chan * (size_t)i + J->in.row * (size_t)(4 * ty) + (size_t)t0 + 1; /* row 4 ty - 1 */
                vf d[36], e[36];
                for (int r = 0; r < 6; r++, s += J->in.row) {
                    vf *q = d + 6 * r;
                    q[0] = *(const vf *)(s + 3 * cs - 1);
                    q[1] = *(const vf *)s, q[2] = *(const vf *)(s + cs), q[3] = *(const vf *)(s + 2 * cs), q[4] = *(const vf *)(s + 3 * cs);
                    q[5] = *(const vf *)(s + 1);
                    IN6(q, 1, e + 6 * r, 1);
                }
                for (int c = 0; c < 6; c++) {
                    vf f[6];
                    IN6(e + c, 6, f, 1);
                    for (int r = 0; r < 6; r++) *(vf *)(v + ((size_t)(6 * r + c) * (size_t)nin + (size_t)i) * LANES) = f[r];
                }
            }
            for (int b = 0; b < BINS; b++)
                multiply(L->w + (size_t)b * (size_t)nin * (size_t)nout, v + (size_t)b * (size_t)nin * LANES, z + (size_t)b * (size_t)nout * LANES, nin, nout);
            int past = t0 + LANES - J->tw; /* pieces beyond the last: nothing */
            for (int o = 0; o < nout; o++) {
                float *s = J->out.p + J->out.chan * (size_t)o + J->out.row * (size_t)(4 * ty + 1) + (size_t)t0 + 1;
                vf e[24], f[16];
                for (int c = 0; c < 6; c++) {
                    vf d[6];
                    for (int r = 0; r < 6; r++) d[r] = *(const vf *)(z + ((size_t)(6 * r + c) * (size_t)nout + (size_t)o) * LANES);
                    OUT4(d, 1, e + c, 6);
                }
                float bias = L->bias[o], slope = L->slope ? L->slope[o] : 1;
                for (int r = 0; r < 4; r++, s += J->out.row) {
                    OUT4(e + 6 * r, 1, f + 4 * r, 1);
                    for (int c = 0; c < 4; c++) {
                        vf x = f[4 * r + c] + bias;
                        if (L->slope) {
                            vi neg = x < 0.0f;
                            x = (vf)((neg & (vi)(x * slope)) | (~neg & (vi)x));
                        }
                        *(vf *)(s + (size_t)c * cd) = x;
                        for (int k = LANES - past; k < LANES; k++) s[(size_t)c * cd + (size_t)k] = 0;
                    }
                }
            }
        }
    free(v), free(z);
    return NULL;
}

/* one layer over th rows of pieces, shared out among the threads */
static int layer_run(const layer *L, planes in, planes out, int tw, int th, int threads) {
    enum { MAXT = 64 };
    job J[MAXT];
    pthread_t id[MAXT];
    int on[MAXT] = {0}, bad = 0;
    if (threads > MAXT) threads = MAXT;
    if (threads > th) threads = th;
    if (threads < 1) threads = 1;
    for (int i = 0; i < threads; i++) {
        J[i].L = L, J[i].in = in, J[i].out = out, J[i].tw = tw;
        J[i].lo = (int)((long)th * i / threads), J[i].hi = (int)((long)th * (i + 1) / threads);
        on[i] = i > 0 && !pthread_create(&id[i], NULL, rows_main, &J[i]);
    }
    for (int i = 0; i < threads; i++)
        if (!on[i]) bad |= rows_main(&J[i]) != NULL;
    for (int i = 1; i < threads; i++)
        if (on[i]) {
            void *r = NULL;
            pthread_join(id[i], &r);
            bad |= r != NULL;
        }
    return bad;
}

/* place i of a side of n pixels, mirrored at its ends */
static int mirror(int i, int n) {
    if (n == 1) return 0;
    int p = 2 * (n - 1);
    i %= p;
    if (i < 0) i += p;
    return i < n ? i : p - i;
}

int b1u_enlarge(const b1u_enlarger *m, const uint8_t *rgba, int w, int h, int threads, uint8_t **out) {
    const int S = B1U_ENLARGE_SCALE;
    *out = NULL;
    if (w < 1 || h < 1 || (size_t)w * (size_t)h > (size_t)1 << 26) return -1;
    if (threads <= 0) threads = b1u_cpu_count();
    int tw = (w + 2 * RIM + 3) / 4, H = (h + 2 * RIM + 3) / 4 * 4, nb = (H + BAND - 1) / BAND, bh = (H / nb + 3) / 4 * 4;
    int most = nb > 1 ? bh + 2 * LAP : H;
    planes A, B;
    A.row = 4 * (((size_t)tw + 2 + LANES + 15) / 16 * 16);
    A.chan = A.row * (size_t)(most + 2) + 16;
    B = A;
    A.p = alloc64(sizeof(float) * A.chan * FEAT), B.p = alloc64(sizeof(float) * B.chan * FEAT);
    uint8_t *px = malloc((size_t)w * (size_t)h * 3), *res = malloc((size_t)w * (size_t)h * 4 * (size_t)(S * S));
    int bad = !A.p || !B.p || !px || !res;
    if (!bad) {
        memset(A.p, 0, sizeof(float) * A.chan * FEAT), memset(B.p, 0, sizeof(float) * B.chan * FEAT);
        for (size_t i = 0; i < (size_t)w * (size_t)h; i++) {
            int a = rgba[4 * i + 3];
            for (int c = 0; c < 3; c++) px[3 * i + c] = (uint8_t)((rgba[4 * i + c] * a + 255 * (255 - a) + 127) / 255);
        }
    }
    for (int b0 = 0; b0 < H && !bad; b0 += bh) {
        int b1 = b0 + bh < H ? b0 + bh : H, y0 = b0 > LAP ? b0 - LAP : 0, y1 = b1 + LAP < H ? b1 + LAP : H, n = y1 - y0;
        planes in = A, to = B;
        for (int c = 0; c < FEAT; c++) { /* the rim under the last row */
            memset(A.p + A.chan * (size_t)c + A.row * (size_t)(n + 1), 0, sizeof(float) * A.row);
            memset(B.p + B.chan * (size_t)c + B.row * (size_t)(n + 1), 0, sizeof(float) * B.row);
        }
        for (int y = 0; y < n; y++) {
            const uint8_t *s = px + 3 * (size_t)w * (size_t)mirror(y0 + y - RIM, h);
            for (int c = 0; c < 3; c++) {
                float *d = in.p + in.chan * (size_t)c + in.row * (size_t)(y + 1);
                for (int x = 0; x < 4 * tw; x++) d[(size_t)(x & 3) * (in.row / 4) + (size_t)(x >> 2) + 1] = s[3 * mirror(x - RIM, w) + c] / 255.0f;
                for (int k = 0; k < 4; k++) memset(d + (size_t)k * (in.row / 4) + tw + 1, 0, sizeof(float) * (in.row / 4 - (size_t)tw - 1));
            }
        }
        for (int l = 0; l < LAYERS && !bad; l++) {
            bad = layer_run(&m->l[l], in, to, tw, n / 4, threads);
            planes t = in;
            in = to, to = t;
        }
        for (int y = b0 > RIM ? b0 - RIM : 0; y < b1 - RIM && y < h && !bad; y++)
            for (int k = 0; k < S; k++) {
                uint8_t *d = res + 4 * (size_t)S * (size_t)w * (size_t)(S * y + k);
                for (int x = 0; x < w; x++)
                    for (int j = 0; j < S; j++, d += 4) {
                        int xx = x + RIM;
                        for (int c = 0; c < 3; c++) {
                            float q = in.p[in.chan * (size_t)((c * S + k) * S + j) + in.row * (size_t)(y + RIM - y0 + 1) + (size_t)(xx & 3) * (in.row / 4) + (size_t)(xx >> 2) + 1];
                            q = (q + px[3 * ((size_t)y * (size_t)w + (size_t)x) + (size_t)c] / 255.0f) * 255.0f + 0.5f;
                            d[c] = q < 0 ? 0 : q >= 255 ? 255 : (uint8_t)q;
                        }
                        d[3] = 255;
                    }
            }
    }
    free(A.p), free(B.p), free(px);
    if (bad) {
        free(res);
        return -1;
    }
    *out = res;
    return 0;
}
