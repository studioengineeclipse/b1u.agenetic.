/*
 * B1U tensors and sealed tensor packs. See include/b1u/tensor.h.
 *
 * .b1w layout (all integers little-endian):
 *   "B1UW" u16 version(1) u16 flags(0) u32 count u32 meta_len meta[meta_len]
 *   count x tensor:
 *     u16 name_len name[name_len] u8 dtype u8 rank u16 0 u32 shape[rank]
 *     f32 qscale f32 qzero u16 meta_len meta[meta_len] u64 nbytes payload[nbytes]
 *   "SEAL" sha256[32]   (digest of every byte before "SEAL")
 */
#include "b1u/tensor.h"

#include <stdlib.h>
#include <string.h>

static const size_t DT_SIZE[B1U_DT_COUNT] = {4, 2, 1, 4};
static const char *const DT_NAME[B1U_DT_COUNT] = {"f32", "f16", "u8", "i32"};

size_t b1u_dtype_size(int dt) { return dt >= 0 && dt < B1U_DT_COUNT ? DT_SIZE[dt] : 0; }
const char *b1u_dtype_name(int dt) { return dt >= 0 && dt < B1U_DT_COUNT ? DT_NAME[dt] : "?"; }
int b1u_dtype_parse(const char *s) {
    for (int i = 0; i < B1U_DT_COUNT; i++)
        if (!strcmp(s, DT_NAME[i])) return i;
    return -1;
}

/* ------------------------------------------------------------------ IEEE helpers */

uint32_t b1u_f32_bits(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}
float b1u_bits_f32(uint32_t u) {
    float f;
    memcpy(&f, &u, 4);
    return f;
}

uint16_t b1u_f32_to_f16(float f) {
    uint32_t x = b1u_f32_bits(f);
    uint32_t sign = (x >> 16) & 0x8000u;
    uint32_t exp = (x >> 23) & 0xFFu;
    uint32_t man = x & 0x7FFFFFu;
    if (exp == 0xFF) {                      /* inf / NaN (NaN stays quiet and non-zero) */
        if (man) return (uint16_t)(sign | 0x7E00u | (man >> 13));
        return (uint16_t)(sign | 0x7C00u);
    }
    int e = (int)exp - 127 + 15;
    if (e >= 31) return (uint16_t)(sign | 0x7C00u);
    if (e <= 0) {
        if (e < -10) return (uint16_t)sign; /* below half the smallest subnormal */
        man |= 0x800000u;
        int shift = 14 - e;
        uint32_t h = man >> shift;
        uint32_t rem = man & ((1u << shift) - 1u), mid = 1u << (shift - 1);
        if (rem > mid || (rem == mid && (h & 1u))) h++; /* may carry into the normal range */
        return (uint16_t)(sign | h);
    }
    uint32_t h = sign | ((uint32_t)e << 10) | (man >> 13);
    uint32_t rem = man & 0x1FFFu;
    if (rem > 0x1000u || (rem == 0x1000u && (h & 1u))) h++; /* carry may reach inf: correct */
    return (uint16_t)h;
}

float b1u_f16_to_f32(uint16_t h) {
    uint32_t sign = ((uint32_t)h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t man = h & 0x3FFu;
    uint32_t u;
    if (exp == 0) {
        if (!man) {
            u = sign;
        } else {
            int e = 1;
            while (!(man & 0x400u)) { man <<= 1; e--; }
            man &= 0x3FFu;
            u = sign | ((uint32_t)(e + 112) << 23) | (man << 13);
        }
    } else if (exp == 31) {
        u = sign | 0x7F800000u | (man << 13);
    } else {
        u = sign | ((exp + 112) << 23) | (man << 13);
    }
    return b1u_bits_f32(u);
}

static int64_t ordered(float f) {
    uint32_t u = b1u_f32_bits(f);
    return (u & 0x80000000u) ? -(int64_t)(u & 0x7FFFFFFFu) : (int64_t)u;
}

int64_t b1u_ulp_distance(float a, float b) {
    if (a != a || b != b) return INT64_MAX;
    int64_t d = ordered(a) - ordered(b);
    return d < 0 ? -d : d;
}

/* ------------------------------------------------------------------ tensors */

size_t b1u_tensor_numel(const b1u_tensor *t) {
    size_t n = 1;
    for (int i = 0; i < t->rank; i++) n *= t->shape[i];
    return n;
}
size_t b1u_tensor_nbytes(const b1u_tensor *t) { return b1u_tensor_numel(t) * b1u_dtype_size(t->dtype); }

int b1u_tensor_init(b1u_tensor *t, const char *name, int dtype, int rank, const uint32_t *shape) {
    memset(t, 0, sizeof *t);
    if (dtype < 0 || dtype >= B1U_DT_COUNT || rank < 0 || rank > B1U_TENSOR_MAXRANK) return -1;
    snprintf(t->name, sizeof t->name, "%s", name ? name : "");
    t->dtype = dtype;
    t->rank = rank;
    for (int i = 0; i < rank; i++) t->shape[i] = shape[i];
    t->qscale = 1.0f;
    size_t nb = b1u_tensor_nbytes(t);
    t->data = b1u_xcalloc(nb ? nb : 1, 1);
    return 0;
}

void b1u_tensor_free(b1u_tensor *t) {
    free(t->data);
    t->data = NULL;
}

float b1u_tensor_get(const b1u_tensor *t, size_t i) {
    switch (t->dtype) {
    case B1U_DT_F32: return ((const float *)t->data)[i];
    case B1U_DT_F16: return b1u_f16_to_f32(((const uint16_t *)t->data)[i]);
    case B1U_DT_U8: return t->qzero + (float)((const uint8_t *)t->data)[i] * t->qscale;
    case B1U_DT_I32: return (float)((const int32_t *)t->data)[i];
    }
    return 0.0f;
}

void b1u_tensor_set(b1u_tensor *t, size_t i, float v) {
    switch (t->dtype) {
    case B1U_DT_F32: ((float *)t->data)[i] = v; break;
    case B1U_DT_F16: ((uint16_t *)t->data)[i] = b1u_f32_to_f16(v); break;
    case B1U_DT_U8: {
        float q = t->qscale != 0.0f ? (v - t->qzero) / t->qscale : 0.0f;
        q = q != q ? 0.0f : q;
        long r = lrintf(b1u_clampf(q, 0.0f, 255.0f));
        ((uint8_t *)t->data)[i] = (uint8_t)r;
        break;
    }
    case B1U_DT_I32: {
        double d = v != v ? 0.0 : (double)v;
        d = d > 2147483647.0 ? 2147483647.0 : (d < -2147483648.0 ? -2147483648.0 : d);
        ((int32_t *)t->data)[i] = (int32_t)llrint(d);
        break;
    }
    }
}

void b1u_tensor_shape_str(const b1u_tensor *t, char *out, size_t n) {
    size_t o = 0;
    o += (size_t)snprintf(out + o, n - o, "[");
    for (int i = 0; i < t->rank && o < n; i++) o += (size_t)snprintf(out + o, n - o, "%s%u", i ? "," : "", t->shape[i]);
    if (o < n) snprintf(out + o, n - o, "]");
}

int b1u_tensor_convert(const b1u_tensor *src, b1u_tensor *dst, int dtype) {
    if (b1u_tensor_init(dst, src->name, dtype, src->rank, src->shape)) return -1;
    memcpy(dst->meta, src->meta, sizeof dst->meta);
    size_t n = b1u_tensor_numel(src);
    if (dtype == B1U_DT_U8) {
        float lo = INFINITY, hi = -INFINITY;
        for (size_t i = 0; i < n; i++) {
            float v = b1u_tensor_get(src, i);
            if (!isfinite(v)) continue;
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
        if (lo > hi) lo = hi = 0.0f;
        dst->qzero = lo;
        dst->qscale = hi > lo ? (hi - lo) / 255.0f : 1.0f;
    }
    for (size_t i = 0; i < n; i++) b1u_tensor_set(dst, i, b1u_tensor_get(src, i));
    return 0;
}

static void put_payload(b1u_buf *o, const b1u_tensor *t) {
    size_t n = b1u_tensor_numel(t);
    switch (t->dtype) {
    case B1U_DT_F32:
        for (size_t i = 0; i < n; i++) b1u_buf_u32le(o, b1u_f32_bits(((const float *)t->data)[i]));
        break;
    case B1U_DT_F16:
        for (size_t i = 0; i < n; i++) b1u_buf_u16le(o, ((const uint16_t *)t->data)[i]);
        break;
    case B1U_DT_U8: b1u_buf_put(o, t->data, n); break;
    case B1U_DT_I32:
        for (size_t i = 0; i < n; i++) b1u_buf_u32le(o, (uint32_t)((const int32_t *)t->data)[i]);
        break;
    }
}

void b1u_tensor_digest(const b1u_tensor *t, uint8_t out[32]) {
    b1u_buf o;
    b1u_buf_init(&o);
    put_payload(&o, t);
    b1u_sha256_oneshot(o.data, o.len, out);
    b1u_buf_free(&o);
}

void b1u_tensor_stats(const b1u_tensor *t, b1u_tstats *st) {
    memset(st, 0, sizeof *st);
    size_t n = b1u_tensor_numel(t);
    st->n = n;
    double lo = INFINITY, hi = -INFINITY, sum = 0, sum2 = 0;
    size_t fin = 0;
    for (size_t i = 0; i < n; i++) {
        float v = b1u_tensor_get(t, i);
        if (v != v) { st->nan++; continue; }
        if (isinf(v)) { st->inf++; continue; }
        if (v == 0.0f) st->zero++;
        fin++;
        sum += v;
        sum2 += (double)v * v;
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    if (!fin) return;
    st->min = lo;
    st->max = hi;
    st->mean = sum / (double)fin;
    double var = sum2 / (double)fin - st->mean * st->mean;
    st->std = var > 0 ? sqrt(var) : 0.0;
    double span = hi - lo;
    for (size_t i = 0; i < n; i++) {
        float v = b1u_tensor_get(t, i);
        if (!isfinite(v)) continue;
        int b = span > 0 ? (int)((v - lo) / span * 32.0) : 0;
        if (b > 31) b = 31;
        if (b < 0) b = 0;
        st->hist[b]++;
    }
}

int b1u_tensor_diff(const b1u_tensor *a, const b1u_tensor *b, b1u_tdiff *d) {
    memset(d, 0, sizeof *d);
    size_t n = b1u_tensor_numel(a);
    if (n != b1u_tensor_numel(b)) return -1;
    d->n = n;
    double s2 = 0;
    for (size_t i = 0; i < n; i++) {
        float x = b1u_tensor_get(a, i), y = b1u_tensor_get(b, i);
        if (b1u_f32_bits(x) != b1u_f32_bits(y)) d->ndiff++;
        int64_t u = b1u_ulp_distance(x, y);
        if (u > d->max_ulp) d->max_ulp = u;
        double e = fabs((double)x - (double)y);
        if (e != e) e = INFINITY;
        if (e > d->max_abs) { d->max_abs = e; d->worst = i; }
        if (isfinite(e)) s2 += e * e;
    }
    d->rms = n ? sqrt(s2 / (double)n) : 0.0;
    return 0;
}

/* ------------------------------------------------------------------ packs */

void b1u_tpack_init(b1u_tpack *p) { memset(p, 0, sizeof *p); }

void b1u_tpack_free(b1u_tpack *p) {
    for (int i = 0; i < p->n; i++) b1u_tensor_free(&p->t[i]);
    free(p->t);
    memset(p, 0, sizeof *p);
}

b1u_tensor *b1u_tpack_add(b1u_tpack *p, const char *name, int dtype, int rank, const uint32_t *shape) {
    if (p->n == p->cap) {
        p->cap = p->cap ? p->cap * 2 : 16;
        p->t = b1u_xrealloc(p->t, (size_t)p->cap * sizeof *p->t);
    }
    b1u_tensor *t = &p->t[p->n];
    if (b1u_tensor_init(t, name, dtype, rank, shape)) return NULL;
    p->n++;
    return t;
}

b1u_tensor *b1u_tpack_add_f32(b1u_tpack *p, const char *name, const float *v, int n) {
    uint32_t sh[1] = {(uint32_t)n};
    b1u_tensor *t = b1u_tpack_add(p, name, B1U_DT_F32, 1, sh);
    if (t) memcpy(t->data, v, (size_t)n * sizeof(float));
    return t;
}

const b1u_tensor *b1u_tpack_find(const b1u_tpack *p, const char *name) {
    for (int i = 0; i < p->n; i++)
        if (!strcmp(p->t[i].name, name)) return &p->t[i];
    return NULL;
}

void b1u_tpack_meta(b1u_tpack *p, const char *key, const char *value) {
    size_t l = strlen(p->meta);
    char line[1024];
    int k = snprintf(line, sizeof line, "%s=", key);
    for (const char *s = value; *s && k < (int)sizeof line - 2; s++) line[k++] = *s == '\n' ? ' ' : *s;
    line[k++] = '\n';
    line[k] = 0;
    if (l + (size_t)k < sizeof p->meta) memcpy(p->meta + l, line, (size_t)k + 1);
}

const char *b1u_meta_get(const char *meta, const char *key, char *out, size_t n) {
    size_t kl = strlen(key);
    for (const char *s = meta; s && *s;) {
        const char *e = strchr(s, '\n');
        size_t ll = e ? (size_t)(e - s) : strlen(s);
        if (ll > kl && !strncmp(s, key, kl) && s[kl] == '=') {
            size_t vl = ll - kl - 1;
            if (vl >= n) vl = n - 1;
            memcpy(out, s + kl + 1, vl);
            out[vl] = 0;
            return out;
        }
        s = e ? e + 1 : NULL;
    }
    return NULL;
}

int b1u_tpack_write(const b1u_tpack *p, b1u_buf *o) {
    size_t start = o->len;
    b1u_buf_put(o, "B1UW", 4);
    b1u_buf_u16le(o, 1);
    b1u_buf_u16le(o, 0);
    b1u_buf_u32le(o, (uint32_t)p->n);
    size_t ml = strlen(p->meta);
    b1u_buf_u32le(o, (uint32_t)ml);
    b1u_buf_put(o, p->meta, ml);
    for (int i = 0; i < p->n; i++) {
        const b1u_tensor *t = &p->t[i];
        size_t nl = strlen(t->name);
        b1u_buf_u16le(o, (uint16_t)nl);
        b1u_buf_put(o, t->name, nl);
        b1u_buf_u8(o, (uint8_t)t->dtype);
        b1u_buf_u8(o, (uint8_t)t->rank);
        b1u_buf_u16le(o, 0);
        for (int k = 0; k < t->rank; k++) b1u_buf_u32le(o, t->shape[k]);
        b1u_buf_f32le(o, t->qscale);
        b1u_buf_f32le(o, t->qzero);
        size_t tl = strlen(t->meta);
        b1u_buf_u16le(o, (uint16_t)tl);
        b1u_buf_put(o, t->meta, tl);
        b1u_buf_u64le(o, (uint64_t)b1u_tensor_nbytes(t));
        put_payload(o, t);
    }
    uint8_t d[32];
    b1u_sha256_oneshot(o->data + start, o->len - start, d);
    b1u_buf_put(o, "SEAL", 4);
    b1u_buf_put(o, d, 32);
    return 0;
}

typedef struct { const uint8_t *p; size_t n, at; int bad; } rd_t;
static int need(rd_t *r, size_t k) {
    if (r->bad || r->n - r->at < k) { r->bad = 1; return 0; }
    return 1;
}
static uint32_t rd_u(rd_t *r, int bytes) {
    if (!need(r, (size_t)bytes)) return 0;
    uint32_t v = 0;
    for (int i = 0; i < bytes; i++) v |= (uint32_t)r->p[r->at + i] << (8 * i);
    r->at += (size_t)bytes;
    return v;
}
static uint64_t rd_u64(rd_t *r) {
    uint64_t lo = rd_u(r, 4), hi = rd_u(r, 4);
    return lo | (hi << 32);
}

int b1u_tpack_read(b1u_tpack *p, const uint8_t *data, size_t n, char *err, size_t errn) {
    b1u_tpack_init(p);
    if (n < 4 + 12 + 36 || memcmp(data, "B1UW", 4)) { snprintf(err, errn, "not a B1U tensor pack"); return -1; }
    if (memcmp(data + n - 36, "SEAL", 4)) { snprintf(err, errn, "pack seal missing (truncated?)"); return -1; }
    uint8_t d[32];
    b1u_sha256_oneshot(data, n - 36, d);
    if (memcmp(d, data + n - 32, 32)) { snprintf(err, errn, "pack seal mismatch: contents were modified"); return -1; }
    rd_t r = {data, n - 36, 4, 0};
    uint32_t ver = rd_u(&r, 2);
    rd_u(&r, 2);
    if (ver != 1) { snprintf(err, errn, "unsupported pack version %u", ver); return -1; }
    uint32_t count = rd_u(&r, 4);
    uint32_t ml = rd_u(&r, 4);
    if (!need(&r, ml) || ml >= sizeof p->meta) { snprintf(err, errn, "bad pack metadata"); return -1; }
    memcpy(p->meta, r.p + r.at, ml);
    p->meta[ml] = 0;
    r.at += ml;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t nl = rd_u(&r, 2);
        char name[64] = {0};
        if (!need(&r, nl) || nl >= sizeof name) break;
        memcpy(name, r.p + r.at, nl);
        r.at += nl;
        int dt = (int)rd_u(&r, 1), rank = (int)rd_u(&r, 1);
        rd_u(&r, 2);
        if (dt >= B1U_DT_COUNT || rank > B1U_TENSOR_MAXRANK) { r.bad = 1; break; }
        uint32_t shape[B1U_TENSOR_MAXRANK] = {0};
        uint64_t numel = 1;
        for (int k = 0; k < rank; k++) {
            shape[k] = rd_u(&r, 4);
            numel *= shape[k];
            if (numel > ((uint64_t)1 << 32)) r.bad = 1;
        }
        float qs = b1u_bits_f32(rd_u(&r, 4)), qz = b1u_bits_f32(rd_u(&r, 4));
        uint32_t tl = rd_u(&r, 2);
        char tmeta[256] = {0};
        if (!need(&r, tl) || tl >= sizeof tmeta) { r.bad = 1; break; }
        memcpy(tmeta, r.p + r.at, tl);
        r.at += tl;
        uint64_t nb = rd_u64(&r);
        if (r.bad || nb != numel * b1u_dtype_size(dt) || !need(&r, (size_t)nb)) { r.bad = 1; break; }
        b1u_tensor *t = b1u_tpack_add(p, name, dt, rank, shape);
        t->qscale = qs;
        t->qzero = qz;
        memcpy(t->meta, tmeta, tl + 1);
        const uint8_t *q = r.p + r.at;
        size_t ne = (size_t)numel;
        switch (dt) {
        case B1U_DT_F32:
        case B1U_DT_I32:
            for (size_t k = 0; k < ne; k++) {
                uint32_t u = (uint32_t)q[4 * k] | (uint32_t)q[4 * k + 1] << 8 | (uint32_t)q[4 * k + 2] << 16 | (uint32_t)q[4 * k + 3] << 24;
                ((uint32_t *)t->data)[k] = u;
            }
            break;
        case B1U_DT_F16:
            for (size_t k = 0; k < ne; k++) ((uint16_t *)t->data)[k] = (uint16_t)(q[2 * k] | q[2 * k + 1] << 8);
            break;
        case B1U_DT_U8: memcpy(t->data, q, ne); break;
        }
        r.at += (size_t)nb;
    }
    if (r.bad || p->n != (int)count || r.at != r.n) {
        snprintf(err, errn, "malformed tensor pack");
        b1u_tpack_free(p);
        return -1;
    }
    return 0;
}

int b1u_tpack_save(const b1u_tpack *p, const char *path) {
    b1u_buf o;
    b1u_buf_init(&o);
    b1u_tpack_write(p, &o);
    int rc = b1u_write_file(path, o.data, o.len);
    b1u_buf_free(&o);
    return rc;
}

int b1u_tpack_load(b1u_tpack *p, const char *path, char *err, size_t errn) {
    size_t n = 0;
    uint8_t *d = b1u_read_file(path, &n);
    if (!d) { snprintf(err, errn, "cannot read %s", path); b1u_tpack_init(p); return -1; }
    int rc = b1u_tpack_read(p, d, n, err, errn);
    free(d);
    return rc;
}
