#define _POSIX_C_SOURCE 200809L
#include "b1u/fabric.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ op table */

const b1u_opinfo b1u_ops[B1U_OP_COUNT] = {
#define B1U_OP_INFO(sym, name, kd, ka, kb, kc) {name, kd, ka, kb, kc},
    B1U_OPS(B1U_OP_INFO)
#undef B1U_OP_INFO
};

int b1u_op_lookup(const char *name) {
    for (int i = 0; i < B1U_OP_COUNT; i++)
        if (strcmp(b1u_ops[i].name, name) == 0) return i;
    return -1;
}

static const char *uniform_names[B1U_U_P0] = {
    "time", "frame", "w", "h", "seed", "aspect", "beat", "bar", "kick", "snare", "hat", "energy",
    "dur", "progress", "fps", "section", "camx", "camy", "camz", "tgtx", "tgty", "tgtz", "fov", "roll",
    "sunx", "suny", "sunz", "in0", "in1", "in2", "in3", "shake"};

const char *b1u_uniform_name(int idx) {
    if (idx >= 0 && idx < B1U_U_P0) return uniform_names[idx];
    return NULL;
}

int b1u_uniform_lookup(const char *name) {
    for (int i = 0; i < B1U_U_P0; i++)
        if (strcmp(uniform_names[i], name) == 0) return i;
    if ((name[0] == 'p' || name[0] == 'u') && name[1] >= '0' && name[1] <= '9') {
        char *end;
        long v = strtol(name + 1, &end, 10);
        if (*end) return -1;
        long idx = name[0] == 'p' ? v + B1U_U_P0 : v;
        if (idx >= 0 && idx < B1U_NUNIFORM) return (int)idx;
    }
    return -1;
}

/* ------------------------------------------------------------------ program */

void b1u_program_init(b1u_program *p) {
    memset(p, 0, sizeof *p);
    p->nplanes = 8;
}

void b1u_program_free(b1u_program *p) {
    free(p->code);
    free(p->consts);
    for (int i = 0; i < p->nmeta; i++) {
        free(p->meta_k[i]);
        free(p->meta_v[i]);
    }
    free(p->meta_k);
    free(p->meta_v);
    memset(p, 0, sizeof *p);
}

int b1u_program_emit(b1u_program *p, int op, int dst, int a, int b, int c) {
    if (p->ncode == p->capcode) {
        p->capcode = p->capcode ? p->capcode * 2 : 256;
        p->code = b1u_xrealloc(p->code, sizeof(b1u_ins) * (size_t)p->capcode);
    }
    b1u_ins *in = &p->code[p->ncode];
    in->op = (uint8_t)op;
    in->dst = (uint8_t)dst;
    in->a = (uint16_t)a;
    in->b = (uint16_t)b;
    in->c = (uint16_t)c;
    return p->ncode++;
}

int b1u_program_const(b1u_program *p, float v) {
    for (int i = 0; i < p->nconst; i++)
        if (memcmp(&p->consts[i], &v, sizeof v) == 0) return B1U_SLOT_CONST + i;
    if (B1U_SLOT_CONST + p->nconst > B1U_MAX_SLOT) return -1;
    if (p->nconst == p->capconst) {
        p->capconst = p->capconst ? p->capconst * 2 : 64;
        p->consts = b1u_xrealloc(p->consts, sizeof(float) * (size_t)p->capconst);
    }
    p->consts[p->nconst] = v;
    return B1U_SLOT_CONST + p->nconst++;
}

void b1u_program_meta(b1u_program *p, const char *k, const char *v) {
    for (int i = 0; i < p->nmeta; i++)
        if (strcmp(p->meta_k[i], k) == 0) {
            free(p->meta_v[i]);
            p->meta_v[i] = b1u_strdup(v);
            return;
        }
    p->meta_k = b1u_xrealloc(p->meta_k, sizeof(char *) * (size_t)(p->nmeta + 1));
    p->meta_v = b1u_xrealloc(p->meta_v, sizeof(char *) * (size_t)(p->nmeta + 1));
    p->meta_k[p->nmeta] = b1u_strdup(k);
    p->meta_v[p->nmeta] = b1u_strdup(v);
    p->nmeta++;
}

const char *b1u_program_get_meta(const b1u_program *p, const char *k) {
    for (int i = 0; i < p->nmeta; i++)
        if (strcmp(p->meta_k[i], k) == 0) return p->meta_v[i];
    return NULL;
}

static void encode_code(const b1u_program *p, b1u_buf *b) {
    for (int i = 0; i < p->ncode; i++) {
        const b1u_ins *in = &p->code[i];
        b1u_buf_u8(b, in->op);
        b1u_buf_u8(b, in->dst);
        b1u_buf_u16le(b, in->a);
        b1u_buf_u16le(b, in->b);
        b1u_buf_u16le(b, in->c);
    }
}

void b1u_program_digest(const b1u_program *p, uint8_t out[32]) {
    b1u_buf b;
    b1u_buf_init(&b);
    b1u_buf_u64le(&b, p->seed);
    b1u_buf_u32le(&b, (uint32_t)p->nplanes);
    encode_code(p, &b);
    for (int i = 0; i < p->nconst; i++) b1u_buf_f32le(&b, p->consts[i]);
    b1u_sha256_oneshot(b.data, b.len, out);
    b1u_buf_free(&b);
}

#define B1X_MAGIC "B1UX"
#define B1X_VERSION 1

int b1u_program_save(const b1u_program *p, b1u_buf *out) {
    uint8_t dg[32];
    b1u_program_digest(p, dg);
    b1u_buf_put(out, B1X_MAGIC, 4);
    b1u_buf_u16le(out, B1X_VERSION);
    b1u_buf_u16le(out, 0);
    b1u_buf_u64le(out, p->seed);
    b1u_buf_u32le(out, (uint32_t)p->ncode);
    b1u_buf_u32le(out, (uint32_t)p->nconst);
    b1u_buf_u32le(out, (uint32_t)p->nmeta);
    b1u_buf_u32le(out, (uint32_t)p->nplanes);
    b1u_buf_put(out, dg, 32);
    encode_code(p, out);
    for (int i = 0; i < p->nconst; i++) b1u_buf_f32le(out, p->consts[i]);
    for (int i = 0; i < p->nmeta; i++) {
        size_t kl = strlen(p->meta_k[i]), vl = strlen(p->meta_v[i]);
        b1u_buf_u16le(out, (uint16_t)kl);
        b1u_buf_put(out, p->meta_k[i], kl);
        b1u_buf_u32le(out, (uint32_t)vl);
        b1u_buf_put(out, p->meta_v[i], vl);
    }
    return 0;
}

static uint16_t rd16(const uint8_t *d) { return (uint16_t)(d[0] | (d[1] << 8)); }
static uint32_t rd32(const uint8_t *d) { return (uint32_t)d[0] | ((uint32_t)d[1] << 8) | ((uint32_t)d[2] << 16) | ((uint32_t)d[3] << 24); }

int b1u_program_load(b1u_program *p, const uint8_t *d, size_t n, char *err, size_t errn) {
    b1u_program_init(p);
    if (n < 60 || memcmp(d, B1X_MAGIC, 4) != 0) {
        snprintf(err, errn, "not a B1UX binary");
        return -1;
    }
    if (rd16(d + 4) != B1X_VERSION) {
        snprintf(err, errn, "unsupported B1UX version %u", rd16(d + 4));
        return -1;
    }
    p->seed = (uint64_t)rd32(d + 8) | ((uint64_t)rd32(d + 12) << 32);
    uint32_t ncode = rd32(d + 16), nconst = rd32(d + 20), nmeta = rd32(d + 24);
    p->nplanes = (int)rd32(d + 28);
    const uint8_t *dg = d + 32;
    size_t off = 64;
    if (ncode > 1000000 || nconst > 65536 || nmeta > 4096 || off + (size_t)ncode * 8 + (size_t)nconst * 4 > n) {
        snprintf(err, errn, "truncated or oversized B1UX binary");
        return -1;
    }
    for (uint32_t i = 0; i < ncode; i++, off += 8)
        b1u_program_emit(p, d[off], d[off + 1], rd16(d + off + 2), rd16(d + off + 4), rd16(d + off + 6));
    p->consts = b1u_xmalloc(sizeof(float) * (nconst ? nconst : 1));
    p->capconst = (int)(nconst ? nconst : 1);
    for (uint32_t i = 0; i < nconst; i++, off += 4) {
        uint32_t u = rd32(d + off);
        memcpy(&p->consts[i], &u, 4);
    }
    p->nconst = (int)nconst;
    for (uint32_t i = 0; i < nmeta; i++) {
        if (off + 2 > n) goto trunc;
        uint16_t kl = rd16(d + off);
        off += 2;
        if (off + kl + 4 > n) goto trunc;
        char *k = b1u_xmalloc((size_t)kl + 1);
        memcpy(k, d + off, kl);
        k[kl] = 0;
        off += kl;
        uint32_t vl = rd32(d + off);
        off += 4;
        if (off + vl > n) { free(k); goto trunc; }
        char *v = b1u_xmalloc((size_t)vl + 1);
        memcpy(v, d + off, vl);
        v[vl] = 0;
        off += vl;
        b1u_program_meta(p, k, v);
        free(k);
        free(v);
    }
    uint8_t chk[32];
    b1u_program_digest(p, chk);
    if (memcmp(chk, dg, 32) != 0) {
        snprintf(err, errn, "digest mismatch: binary content does not match its SHA-256 header");
        b1u_program_free(p);
        return -1;
    }
    return 0;
trunc:
    snprintf(err, errn, "truncated metadata");
    b1u_program_free(p);
    return -1;
}

/* ------------------------------------------------------------------ verifier */

static int field_val(const b1u_ins *in, int f) {
    switch (f) {
    case 0: return in->dst;
    case 1: return in->a;
    case 2: return in->b;
    default: return in->c;
    }
}

int b1u_verify(const b1u_program *p, int fabric_planes, char *err, size_t errn) {
    if (p->ncode == 0) {
        snprintf(err, errn, "empty program");
        return -1;
    }
    int *seg = b1u_xcalloc((size_t)p->ncode, sizeof(int));
    int s = 0;
    for (int i = 0; i < p->ncode; i++) {
        seg[i] = s;
        if (p->code[i].op == B1U_OP_BARRIER) s++;
    }
    int nseg = s + 1;
    uint64_t *written = b1u_xcalloc((size_t)nseg, sizeof(uint64_t));
    uint64_t *nread = b1u_xcalloc((size_t)nseg, sizeof(uint64_t));
    int rc = 0;
    int maxplane = fabric_planes > 0 ? fabric_planes : B1U_MAX_PLANES;
    for (int i = 0; i < p->ncode && rc == 0; i++) {
        const b1u_ins *in = &p->code[i];
        if (in->op >= B1U_OP_COUNT) {
            snprintf(err, errn, "@%d: invalid opcode %u", i, in->op);
            rc = -1;
            break;
        }
        const b1u_opinfo *oi = &b1u_ops[in->op];
        uint8_t kinds[4] = {oi->kd, oi->ka, oi->kb, oi->kc};
        for (int f = 0; f < 4 && rc == 0; f++) {
            int v = field_val(in, f);
            switch (kinds[f]) {
            case K_DREG:
                if (v >= B1U_NREG || (in->op == B1U_OP_VORO && v + 4 >= B1U_NREG)) {
                    snprintf(err, errn, "@%d %s: register r%d out of range", i, oi->name, v);
                    rc = -1;
                }
                break;
            case K_SLOT:
                if (v >= B1U_SLOT_CONST && v - B1U_SLOT_CONST >= p->nconst) {
                    snprintf(err, errn, "@%d %s: constant slot %d out of range", i, oi->name, v);
                    rc = -1;
                }
                break;
            case K_PLANE:
                if (v >= maxplane) { snprintf(err, errn, "@%d %s: plane %d out of range (fabric has %d)", i, oi->name, v, maxplane); rc = -1; }
                break;
            case K_LABEL:
                if (v >= p->ncode) { snprintf(err, errn, "@%d %s: jump target %d out of range", i, oi->name, v); rc = -1; }
                else if (seg[v] != seg[i]) { snprintf(err, errn, "@%d %s: control flow crosses a BARRIER", i, oi->name); rc = -1; }
                break;
            case K_KREG:
                if (v >= B1U_NK) { snprintf(err, errn, "@%d %s: k%d out of range", i, oi->name, v); rc = -1; }
                break;
            default: break;
            }
        }
        if (in->op == B1U_OP_STP) written[seg[i]] |= 1ULL << in->dst;
        if (in->op == B1U_OP_LDN || in->op == B1U_OP_GATHER || in->op == B1U_OP_SAMPLE) nread[seg[i]] |= 1ULL << in->a;
    }
    for (int k = 0; k < nseg && rc == 0; k++) {
        uint64_t h = written[k] & nread[k];
        if (h) {
            int pl = 0;
            while (!(h & 1)) { h >>= 1; pl++; }
            snprintf(err, errn, "pass %d: plane %d is both written and neighbour-read (race); split with BARRIER", k, pl);
            rc = -1;
        }
    }
    free(seg);
    free(written);
    free(nread);
    return rc;
}

/* ------------------------------------------------------------------ noise */

void b1u_perm_build(uint8_t perm[512], uint64_t seed) {
    b1u_rng r;
    b1u_rng_seed(&r, seed ^ 0xB1E5EEDULL);
    uint8_t p[256];
    for (int i = 0; i < 256; i++) p[i] = (uint8_t)i;
    for (int i = 255; i > 0; i--) {
        int j = (int)(b1u_rng_next(&r) % (uint64_t)(i + 1));
        uint8_t t = p[i];
        p[i] = p[j];
        p[j] = t;
    }
    for (int i = 0; i < 512; i++) perm[i] = p[i & 255];
}

static inline float fadef(float t) { return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f); }
static inline float lerpf(float a, float b, float t) { return a + (b - a) * t; }

static inline float grad2(int h, float x, float y) {
    switch (h & 7) {
    case 0: return x + y;
    case 1: return -x + y;
    case 2: return x - y;
    case 3: return -x - y;
    case 4: return x;
    case 5: return -x;
    case 6: return y;
    default: return -y;
    }
}

static inline float grad3(int h, float x, float y, float z) {
    int hh = h & 15;
    float u = hh < 8 ? x : y;
    float v = hh < 4 ? y : (hh == 12 || hh == 14 ? x : z);
    return ((hh & 1) ? -u : u) + ((hh & 2) ? -v : v);
}

float b1u_noise2(const uint8_t *perm, float x, float y) {
    float fx = floorf(x), fy = floorf(y);
    int X = (int)fx & 255, Y = (int)fy & 255;
    x -= fx;
    y -= fy;
    float u = fadef(x), v = fadef(y);
    int a = perm[X] + Y, b = perm[X + 1] + Y;
    float r = lerpf(lerpf(grad2(perm[a], x, y), grad2(perm[b], x - 1, y), u),
                    lerpf(grad2(perm[a + 1], x, y - 1), grad2(perm[b + 1], x - 1, y - 1), u), v);
    return r * 0.7071f;
}

float b1u_noise3(const uint8_t *perm, float x, float y, float z) {
    float fx = floorf(x), fy = floorf(y), fz = floorf(z);
    int X = (int)fx & 255, Y = (int)fy & 255, Z = (int)fz & 255;
    x -= fx;
    y -= fy;
    z -= fz;
    float u = fadef(x), v = fadef(y), w = fadef(z);
    int A = perm[X] + Y, AA = perm[A] + Z, AB = perm[A + 1] + Z;
    int B = perm[X + 1] + Y, BA = perm[B] + Z, BB = perm[B + 1] + Z;
    return lerpf(lerpf(lerpf(grad3(perm[AA], x, y, z), grad3(perm[BA], x - 1, y, z), u),
                       lerpf(grad3(perm[AB], x, y - 1, z), grad3(perm[BB], x - 1, y - 1, z), u), v),
                 lerpf(lerpf(grad3(perm[AA + 1], x, y, z - 1), grad3(perm[BA + 1], x - 1, y, z - 1), u),
                       lerpf(grad3(perm[AB + 1], x, y - 1, z - 1), grad3(perm[BB + 1], x - 1, y - 1, z - 1), u), v),
                 w);
}

/* fBm with a fractional octave count (smooth LOD). Partial sums are NOT renormalised, so
 * dropping far-away octaves removes detail without changing the large-scale shape. */
float b1u_fbm2f(const uint8_t *perm, float x, float y, float octf) {
    if (octf < 1.0f) octf = 1.0f;
    if (octf > 10.0f) octf = 10.0f;
    int oct = (int)octf;
    float frac = octf - (float)oct;
    float sum = 0, amp = 0.5f;
    for (int i = 0; i < oct; i++) {
        sum += amp * b1u_noise2(perm, x, y);
        float nx = 0.8f * x - 0.6f * y, ny = 0.6f * x + 0.8f * y;
        x = nx * 2.02f + 17.13f;
        y = ny * 2.02f + 9.71f;
        amp *= 0.5f;
    }
    if (frac > 0.0f) sum += frac * amp * b1u_noise2(perm, x, y);
    return sum;
}

float b1u_fbm2(const uint8_t *perm, float x, float y, int oct) { return b1u_fbm2f(perm, x, y, (float)oct); }

float b1u_fbm3(const uint8_t *perm, float x, float y, float z, int oct) {
    if (oct < 1) oct = 1;
    if (oct > 10) oct = 10;
    float sum = 0, amp = 0.5f;
    for (int i = 0; i < oct; i++) {
        sum += amp * b1u_noise3(perm, x, y, z);
        x = x * 2.03f + 11.7f;
        y = y * 2.03f + 3.1f;
        z = z * 2.03f + 7.9f;
        amp *= 0.5f;
    }
    return sum;
}

/* float -> cell index; NaN and coordinates beyond int32 map to cell 0 (a C cast would be
 * undefined there, and could differ between scalar and vector code) */
static inline int32_t cellf(float v) { return fabsf(v) < 2.0e9f ? (int32_t)floorf(v) : 0; }

static inline uint32_t hcell(uint32_t seed, int32_t x, int32_t y, int32_t z) {
    uint32_t h = seed ^ 0x9E3779B9U;
    h = b1u_hash_u32(h ^ (uint32_t)x);
    h = b1u_hash_u32(h ^ (uint32_t)y * 0x85EBCA6BU);
    h = b1u_hash_u32(h ^ (uint32_t)z * 0xC2B2AE35U);
    return h;
}

float b1u_hash2f(uint32_t seed, float x, float y) {
    return (float)(hcell(seed, cellf(x), cellf(y), 0) >> 8) * (1.0f / 16777216.0f);
}

float b1u_hash3f(uint32_t seed, float x, float y, float z) {
    return (float)(hcell(seed, cellf(x), cellf(y), cellf(z)) >> 8) * (1.0f / 16777216.0f);
}

void b1u_voro2(uint32_t seed, float x, float y, float jitter, float out[5]) {
    /* cells are addressed as int32: keep non-finite or enormous coordinates in range */
    if (!(fabsf(x) < 1e9f)) x = 0.0f;
    if (!(fabsf(y) < 1e9f)) y = 0.0f;
    float fx = floorf(x), fy = floorf(y);
    float b1 = 64.0f, b2 = 64.0f, bid = 0.0f, bdx = 0.0f, bdy = 0.0f;
    for (int j = -1; j <= 1; j++)
        for (int i = -1; i <= 1; i++) {
            uint32_t h = hcell(seed, (int32_t)fx + i, (int32_t)fy + j, 11);
            float ox = 0.5f + ((float)(h & 0xFFFF) / 65535.0f - 0.5f) * jitter;
            float oy = 0.5f + ((float)(h >> 16) / 65535.0f - 0.5f) * jitter;
            float dx = fx + (float)i + ox - x, dy = fy + (float)j + oy - y;
            float d = dx * dx + dy * dy;
            if (d < b1) {
                b2 = b1;
                b1 = d;
                bid = (float)(b1u_hash_u32(h ^ 0x51ED27u) >> 8) * (1.0f / 16777216.0f);
                bdx = dx;
                bdy = dy;
            } else if (d < b2) {
                b2 = d;
            }
        }
    out[0] = sqrtf(b1);
    out[1] = sqrtf(b2) - out[0];
    out[2] = bid;
    out[3] = bdx;
    out[4] = bdy;
}

float b1u_worley2(uint32_t seed, float x, float y) {
    float fx = floorf(x), fy = floorf(y);
    float best = 8.0f;
    for (int j = -1; j <= 1; j++)
        for (int i = -1; i <= 1; i++) {
            uint32_t h = hcell(seed, (int32_t)fx + i, (int32_t)fy + j, 7);
            float px = fx + i + (float)(h & 0xFFFF) / 65535.0f;
            float py = fy + j + (float)(h >> 16) / 65535.0f;
            float dx = px - x, dy = py - y;
            float d = dx * dx + dy * dy;
            if (d < best) best = d;
        }
    return sqrtf(best);
}

/* ------------------------------------------------------------------ executor */

typedef struct {
    float r[B1U_NREG][B1U_LANES] __attribute__((aligned(64)));
    float splat[3][B1U_LANES] __attribute__((aligned(64)));
    int pidx[B1U_LANES];
    int lx[B1U_LANES], ly[B1U_LANES];
    uint8_t valid[B1U_LANES];
    uint8_t uni[B1U_NREG];
    uint64_t *prof; /* per-pc vector-op counters when profiling */
    int k[B1U_NK];
    int cs[B1U_CALLDEPTH];
    int csp;
    uint64_t lane_ops, scalar_ops, tile_instr, skipped;
} exec_ctx;

typedef struct {
    b1u_fabric *f;
    const b1u_program *p;
    const float *sc; /* scalars: uniforms then constants */
    int seg_start;
    int pass;
    atomic_int failed;
    pthread_mutex_t err_mu;
    char err[256];
} run_state;

#define SV(s) (sc[(s)-B1U_SLOT_UNIFORM])
#define FOR_LANES for (int i = 0; i < B1U_LANES; i++)

/*
 * Uniformity tracking (scalarisation): every register carries a flag saying whether all
 * 256 lanes hold the same value. Ops whose operands are all uniform (constants, uniforms,
 * or uniform registers) execute once instead of 256 times; only lane 0 is stored. This is
 * an exact optimisation — results are bit-identical to full-lane execution.
 */
#define ISU(s) ((s) >= B1U_SLOT_UNIFORM || c->uni[s])
#define UV(s) ((s) >= B1U_SLOT_UNIFORM ? SV(s) : R[s][0])
#define SETU(d, v) do { float v__ = (v); R[d][0] = v__; c->uni[d] = 1; c->scalar_ops++; } while (0)
#define SETV(d) do { c->uni[d] = 0; c->lane_ops += B1U_LANES; } while (0)

#define BIN(EXPR)                                                                    \
    do {                                                                             \
        const int au = ISU(in->a), bu = ISU(in->b);                                  \
        float *D = R[in->dst];                                                       \
        if (au && bu) {                                                              \
            const float x = UV(in->a), y = UV(in->b);                                \
            SETU(in->dst, (EXPR));                                                   \
        } else if (!au && !bu) {                                                     \
            const float *A = R[in->a], *B = R[in->b];                                \
            FOR_LANES { float x = A[i], y = B[i]; D[i] = (EXPR); }                  \
            SETV(in->dst);                                                           \
        } else if (!au) {                                                            \
            const float *A = R[in->a];                                               \
            const float y = UV(in->b);                                               \
            FOR_LANES { float x = A[i]; D[i] = (EXPR); }                            \
            SETV(in->dst);                                                           \
        } else {                                                                     \
            const float x = UV(in->a);                                               \
            const float *B = R[in->b];                                               \
            FOR_LANES { float y = B[i]; D[i] = (EXPR); }                            \
            SETV(in->dst);                                                           \
        }                                                                            \
    } while (0)

#define UN(EXPR)                                                                     \
    do {                                                                             \
        float *D = R[in->dst];                                                       \
        if (ISU(in->a)) {                                                            \
            const float x = UV(in->a);                                               \
            SETU(in->dst, (EXPR));                                                   \
        } else {                                                                     \
            const float *A = R[in->a];                                               \
            FOR_LANES { float x = A[i]; D[i] = (EXPR); }                            \
            SETV(in->dst);                                                           \
        }                                                                            \
    } while (0)

/* vector view of any operand: uniform registers / scalars are splatted into scratch */
static inline const float *vec_opnd(exec_ctx *c, const float *sc, int slot, int which) {
    if (slot < B1U_SLOT_UNIFORM && !c->uni[slot]) return c->r[slot];
    float v = slot < B1U_SLOT_UNIFORM ? c->r[slot][0] : SV(slot);
    float *s = c->splat[which];
    FOR_LANES s[i] = v;
    return s;
}

#define TRI(EXPR)                                                                    \
    do {                                                                             \
        if (ISU(in->a) && ISU(in->b) && ISU(in->c)) {                                \
            const float x = UV(in->a), y = UV(in->b), z = UV(in->c);                 \
            SETU(in->dst, (EXPR));                                                   \
        } else {                                                                     \
            const float *A = vec_opnd(c, sc, in->a, 0);                              \
            const float *B = vec_opnd(c, sc, in->b, 1);                              \
            const float *C = vec_opnd(c, sc, in->c, 2);                              \
            float *D = R[in->dst];                                                   \
            FOR_LANES { float x = A[i], y = B[i], z = C[i]; D[i] = (EXPR); }        \
            SETV(in->dst);                                                           \
        }                                                                            \
    } while (0)

static inline float f_sstep(float e0, float e1, float x) {
    float d = e1 - e0;
    float t = d != 0.0f ? (x - e0) / d : (x >= e1 ? 1.0f : 0.0f);
    t = t < 0 ? 0 : (t > 1 ? 1 : t);
    return t * t * (3.0f - 2.0f * t);
}

static inline float f_sign(float x) { return x > 0 ? 1.0f : (x < 0 ? -1.0f : 0.0f); }

static int set_err(run_state *rs, const char *msg, int pc) {
    pthread_mutex_lock(&rs->err_mu);
    if (!atomic_load(&rs->failed)) {
        snprintf(rs->err, sizeof rs->err, "@%d: %s", pc, msg);
        atomic_store(&rs->failed, 1);
    }
    pthread_mutex_unlock(&rs->err_mu);
    return -1;
}

static inline float sample_plane(const float *P, int W, int H, float u, float v) {
    float x = u * (float)W - 0.5f, y = v * (float)H - 0.5f;
    float fx = floorf(x), fy = floorf(y);
    float ax = x - fx, ay = y - fy;
    int x0 = (int)fx, y0 = (int)fy, x1 = x0 + 1, y1 = y0 + 1;
    x0 = x0 < 0 ? 0 : (x0 >= W ? W - 1 : x0);
    x1 = x1 < 0 ? 0 : (x1 >= W ? W - 1 : x1);
    y0 = y0 < 0 ? 0 : (y0 >= H ? H - 1 : y0);
    y1 = y1 < 0 ? 0 : (y1 >= H ? H - 1 : y1);
    float a = P[y0 * W + x0], b = P[y0 * W + x1], cc = P[y1 * W + x0], d = P[y1 * W + x1];
    float top = a + (b - a) * ax, bot = cc + (d - cc) * ax;
    return top + (bot - top) * ay;
}

#define TILE_BUDGET 50000000ULL

/* debugging switches from the environment (B1U_POISON, B1U_PROFILE), read once for the
 * process: worker threads used to cache them lazily in shared statics (a data race) */
typedef struct {
    int poison, profile;
} env_flags_t;
static env_flags_t g_env;
static pthread_once_t g_env_once = PTHREAD_ONCE_INIT;
static void env_read(void) {
    g_env.poison = getenv("B1U_POISON") != NULL;
    g_env.profile = getenv("B1U_PROFILE") != NULL;
}
static env_flags_t env_flags(void) {
    pthread_once(&g_env_once, env_read);
    return g_env;
}

static int exec_tile(run_state *rs, exec_ctx *c, int tile) {
    b1u_fabric *f = rs->f;
    const b1u_program *p = rs->p;
    const float *sc = rs->sc;
    const int W = f->w, H = f->h;
    const int tx = (tile % f->tiles_x) * B1U_TILE_W, ty = (tile / f->tiles_x) * B1U_TILE_H;
    FOR_LANES {
        int x = tx + (i % B1U_TILE_W), y = ty + (i / B1U_TILE_W);
        c->valid[i] = (x < W && y < H);
        if (x >= W) x = W - 1;
        if (y >= H) y = H - 1;
        c->lx[i] = x;
        c->ly[i] = y;
        c->pidx[i] = y * W + x;
    }
    float(*R)[B1U_LANES] = c->r;
    /* ISA guarantee: every register reads 0 at the start of a pass on every tile, so output
     * never depends on which tile a worker processed before (determinism across thread
     * counts). With uniformity tracking that is just "uniform 0". B1U_POISON=1 fills with
     * NaN instead to expose read-before-write bugs. */
    {
        if (env_flags().poison) {
            float nanv = nanf("");
            for (int r = 0; r < B1U_NREG; r++) FOR_LANES R[r][i] = nanv;
            memset(c->uni, 0, sizeof c->uni);
        } else {
            for (int r = 0; r < B1U_NREG; r++) R[r][0] = 0.0f;
            memset(c->uni, 1, sizeof c->uni);
        }
    }
    memset(c->k, 0, sizeof c->k);
    c->csp = 0;
    int pc = rs->seg_start;
    uint64_t budget = 0;
    const uint32_t hseed = (uint32_t)(f->seed ^ (f->seed >> 32));
    const uint8_t *perm = f->perm;
    /* the traced atom's lane, if it lives in this tile */
    b1u_trace *tr = f->trace;
    int tl = -1;
    if (tr && tr->x >= 0 && tr->y >= 0 && tr->x < W && tr->y < H &&
        tile == (tr->y / B1U_TILE_H) * f->tiles_x + tr->x / B1U_TILE_W)
        tl = (tr->y % B1U_TILE_H) * B1U_TILE_W + tr->x % B1U_TILE_W;
    b1u_trace_rec trec;
#define TLV(s) ((s) >= B1U_SLOT_UNIFORM ? SV(s) : (c->uni[s] ? R[s][0] : R[s][tl]))
    for (;;) {
        if (pc >= p->ncode) return 0;
        if (++budget > TILE_BUDGET) return set_err(rs, "instruction budget exceeded (runaway loop?)", pc);
        const b1u_ins *in = &p->code[pc];
        c->tile_instr++;
        if (c->prof) c->prof[pc]++;
        int next = pc + 1;
        if (tl >= 0) {
            const b1u_opinfo *oi = &b1u_ops[in->op < B1U_OP_COUNT ? in->op : 0];
            memset(&trec, 0, sizeof trec);
            trec.pc = pc;
            trec.op = in->op;
            trec.dst = in->dst;
            trec.a = in->a;
            trec.b = in->b;
            trec.c = in->c;
            trec.pass = (uint8_t)rs->pass;
            if (oi->ka == K_SLOT) trec.va = TLV(in->a);
            if (oi->kb == K_SLOT) trec.vb = TLV(in->b);
            if (oi->kc == K_SLOT) trec.vc = TLV(in->c);
        }
        switch (in->op) {
        case B1U_OP_NOP: break;
        case B1U_OP_HALT:
        case B1U_OP_BARRIER: return 0;
        case B1U_OP_MOV: UN(x); break;
        case B1U_OP_ATTR: {
            float *D = R[in->dst];
            const float fw = (float)W, fh = (float)H;
            switch (in->a) {
            case B1U_ATTR_X: FOR_LANES D[i] = (float)(tx + i % B1U_TILE_W) + 0.5f; break;
            case B1U_ATTR_Y: FOR_LANES D[i] = (float)(ty + i / B1U_TILE_W) + 0.5f; break;
            case B1U_ATTR_U: FOR_LANES D[i] = ((float)(tx + i % B1U_TILE_W) + 0.5f) / fw; break;
            case B1U_ATTR_V: FOR_LANES D[i] = ((float)(ty + i / B1U_TILE_W) + 0.5f) / fh; break;
            case B1U_ATTR_INDEX: FOR_LANES D[i] = (float)c->pidx[i]; break;
            case B1U_ATTR_SX: FOR_LANES D[i] = (2.0f * ((float)(tx + i % B1U_TILE_W) + 0.5f) - fw) / fh; break;
            case B1U_ATTR_SY: FOR_LANES D[i] = (fh - 2.0f * ((float)(ty + i / B1U_TILE_W) + 0.5f)) / fh; break;
            case B1U_ATTR_LANE: FOR_LANES D[i] = (float)i; break;
            default: return set_err(rs, "unknown ATTR index", pc);
            }
            SETV(in->dst);
            break;
        }
        case B1U_OP_ADD: BIN(x + y); break;
        case B1U_OP_SUB: BIN(x - y); break;
        case B1U_OP_MUL: BIN(x * y); break;
        case B1U_OP_DIV: BIN(x / y); break;
        case B1U_OP_MIN: BIN(x < y ? x : y); break;
        case B1U_OP_MAX: BIN(x > y ? x : y); break;
        case B1U_OP_POW: BIN(powf(x > 0.0f ? x : 0.0f, y)); break;
        case B1U_OP_ATAN2: BIN(atan2f(x, y)); break;
        case B1U_OP_MOD: BIN(x - y * floorf(x / y)); break;
        case B1U_OP_STEP: BIN(y < x ? 0.0f : 1.0f); break;
        case B1U_OP_LT: BIN(x < y ? 1.0f : 0.0f); break;
        case B1U_OP_LE: BIN(x <= y ? 1.0f : 0.0f); break;
        case B1U_OP_GT: BIN(x > y ? 1.0f : 0.0f); break;
        case B1U_OP_GE: BIN(x >= y ? 1.0f : 0.0f); break;
        case B1U_OP_EQ: BIN(x == y ? 1.0f : 0.0f); break;
        case B1U_OP_NE: BIN(x != y ? 1.0f : 0.0f); break;
        case B1U_OP_AND: BIN((x > 0.0f && y > 0.0f) ? 1.0f : 0.0f); break;
        case B1U_OP_OR: BIN((x > 0.0f || y > 0.0f) ? 1.0f : 0.0f); break;
        case B1U_OP_LEN2: BIN(sqrtf(x * x + y * y)); break;
        case B1U_OP_MAD: TRI(x * y + z); break;
        case B1U_OP_CLAMP: TRI(fminf(fmaxf(x, y), z)); break;
        case B1U_OP_MIX: TRI(x + (y - x) * z); break;
        case B1U_OP_SSTEP: TRI(f_sstep(x, y, z)); break;
        case B1U_OP_SEL: TRI(x > 0.0f ? y : z); break;
        case B1U_OP_LEN3: TRI(sqrtf(x * x + y * y + z * z)); break;
        case B1U_OP_ABS: UN(fabsf(x)); break;
        case B1U_OP_NEG: UN(-x); break;
        case B1U_OP_FLOOR: UN(floorf(x)); break;
        case B1U_OP_CEIL: UN(ceilf(x)); break;
        case B1U_OP_FRACT: UN(x - floorf(x)); break;
        case B1U_OP_ROUND: UN(floorf(x + 0.5f)); break;
        case B1U_OP_SQRT: UN(sqrtf(x > 0.0f ? x : 0.0f)); break;
        case B1U_OP_RSQ: UN(x > 1e-20f ? 1.0f / sqrtf(x) : 1e10f); break;
        case B1U_OP_RCP: UN(1.0f / x); break;
        case B1U_OP_SIN: UN(sinf(x)); break;
        case B1U_OP_COS: UN(cosf(x)); break;
        case B1U_OP_TAN: UN(tanf(x)); break;
        case B1U_OP_EXP: UN(expf(x)); break;
        case B1U_OP_LOG: UN(logf(x > 1e-30f ? x : 1e-30f)); break;
        case B1U_OP_SIGN: UN(f_sign(x)); break;
        case B1U_OP_SAT: UN(x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x)); break;
        case B1U_OP_NOT: UN(x > 0.0f ? 0.0f : 1.0f); break;
        case B1U_OP_NOISE2: BIN(b1u_noise2(perm, x, y)); break;
        case B1U_OP_HASH2: BIN(b1u_hash2f(hseed, x, y)); break;
        case B1U_OP_WORLEY2: BIN(b1u_worley2(hseed, x, y)); break;
        case B1U_OP_NOISE3: TRI(b1u_noise3(perm, x, y, z)); break;
        case B1U_OP_HASH3: TRI(b1u_hash3f(hseed, x, y, z)); break;
        case B1U_OP_FBM2: {
            /* octave operand may be a per-lane register (distance-based LOD) */
            if (ISU(in->c)) {
                const float oct = UV(in->c);
                BIN(b1u_fbm2f(perm, x, y, oct));
            } else {
                const float *A = vec_opnd(c, sc, in->a, 0);
                const float *B = vec_opnd(c, sc, in->b, 1);
                const float *O = R[in->c];
                float *D = R[in->dst];
                FOR_LANES D[i] = b1u_fbm2f(perm, A[i], B[i], O[i]);
                SETV(in->dst);
            }
            break;
        }
        case B1U_OP_FBM3: TRI(b1u_fbm3(perm, x, y, z, 5)); break;
        case B1U_OP_VORO: {
            /* writes 5 consecutive registers: F1, F2-F1, id, dx, dy */
            const int d0 = in->dst;
            if (ISU(in->a) && ISU(in->b) && ISU(in->c)) {
                float o[5];
                b1u_voro2(hseed, UV(in->a), UV(in->b), UV(in->c), o);
                for (int k = 0; k < 5; k++) SETU(d0 + k, o[k]);
            } else {
                const float *X = vec_opnd(c, sc, in->a, 0);
                const float *Y = vec_opnd(c, sc, in->b, 1);
                const float *J = vec_opnd(c, sc, in->c, 2);
                float *D0 = R[d0], *D1 = R[d0 + 1], *D2 = R[d0 + 2], *D3 = R[d0 + 3], *D4 = R[d0 + 4];
                FOR_LANES {
                    float o[5];
                    b1u_voro2(hseed, X[i], Y[i], J[i], o);
                    D0[i] = o[0]; D1[i] = o[1]; D2[i] = o[2]; D3[i] = o[3]; D4[i] = o[4];
                }
                for (int k = 0; k < 5; k++) SETV(d0 + k);
            }
            break;
        }
        case B1U_OP_LDP: {
            const float *P = f->planes[in->a];
            float *D = R[in->dst];
            FOR_LANES D[i] = P[c->pidx[i]];
            SETV(in->dst);
            break;
        }
        case B1U_OP_STP: {
            float *P = f->planes[in->dst];
            if (!ISU(in->a)) {
                const float *A = R[in->a];
                FOR_LANES if (c->valid[i]) P[c->pidx[i]] = A[i];
            } else {
                float v = UV(in->a);
                FOR_LANES if (c->valid[i]) P[c->pidx[i]] = v;
            }
            c->lane_ops += B1U_LANES;
            break;
        }
        case B1U_OP_LDN: {
            const float *P = f->planes[in->a];
            int dx = (int16_t)in->b, dy = (int16_t)in->c;
            float *D = R[in->dst];
            FOR_LANES {
                int x = c->lx[i] + dx, y = c->ly[i] + dy;
                x = x < 0 ? 0 : (x >= W ? W - 1 : x);
                y = y < 0 ? 0 : (y >= H ? H - 1 : y);
                D[i] = P[y * W + x];
            }
            SETV(in->dst);
            break;
        }
        case B1U_OP_GATHER: {
            const float *P = f->planes[in->a];
            const int N = W * H;
            if (ISU(in->b)) {
                int k = (int)floorf(UV(in->b));
                k = k < 0 ? 0 : (k >= N ? N - 1 : k);
                SETU(in->dst, P[k]);
            } else {
                const float *I = R[in->b];
                float *D = R[in->dst];
                FOR_LANES {
                    int k = (int)floorf(I[i]);
                    k = k < 0 ? 0 : (k >= N ? N - 1 : k);
                    D[i] = P[k];
                }
                SETV(in->dst);
            }
            break;
        }
        case B1U_OP_SAMPLE: {
            const float *P = f->planes[in->a];
            if (ISU(in->b) && ISU(in->c)) {
                SETU(in->dst, sample_plane(P, W, H, UV(in->b), UV(in->c)));
            } else {
                const float *U = vec_opnd(c, sc, in->b, 0);
                const float *V = vec_opnd(c, sc, in->c, 1);
                float *D = R[in->dst];
                FOR_LANES D[i] = sample_plane(P, W, H, U[i], V[i]);
                SETV(in->dst);
            }
            break;
        }
        case B1U_OP_JMP: next = in->a; break;
        case B1U_OP_JANY:
        case B1U_OP_JNONE: {
            int any = 0;
            if (!ISU(in->a)) {
                const float *A = R[in->a];
                FOR_LANES if (c->valid[i] && A[i] > 0.0f) { any = 1; break; }
            } else {
                any = UV(in->a) > 0.0f;
            }
            if ((in->op == B1U_OP_JANY) == (any != 0)) {
                next = in->b;
                if (in->op == B1U_OP_JNONE) c->skipped++;
            }
            break;
        }
        case B1U_OP_KSET: c->k[in->dst] = in->a; break;
        case B1U_OP_LOOP:
            if (--c->k[in->dst] > 0) next = in->a;
            break;
        case B1U_OP_CALL:
            if (c->csp >= B1U_CALLDEPTH) return set_err(rs, "call stack overflow", pc);
            c->cs[c->csp++] = pc + 1;
            next = in->a;
            break;
        case B1U_OP_RET:
            if (c->csp <= 0) return set_err(rs, "RET with empty call stack", pc);
            next = c->cs[--c->csp];
            break;
        default: return set_err(rs, "invalid opcode", pc);
        }
        if (tl >= 0) {
            const b1u_opinfo *oi = &b1u_ops[in->op];
            if (oi->kd == K_DREG) {
                trec.vd = TLV(in->dst);
                trec.uniform = c->uni[in->dst];
            } else if (oi->kd == K_PLANE) {
                trec.vd = f->planes[in->dst][c->pidx[tl]];
            }
            trec.next = next;
            if (tr->n < tr->cap) tr->rec[tr->n++] = trec;
            else tr->dropped++;
        }
        pc = next;
    }
#undef TLV
}

/* ------------------------------------------------------------------ thread pool */

struct b1u_pool {
    int nworkers;
    pthread_t *th;
    pthread_mutex_t mu;
    pthread_cond_t cv_work, cv_done;
    int generation, active, quit;
    run_state *rs;
    int ntiles;
    atomic_int next_tile;
    exec_ctx **ctx; /* nworkers + 1 (main thread) */
};

typedef struct { b1u_pool *pool; int id; } worker_arg;

static void run_tiles(b1u_pool *pl, int id) {
    exec_ctx *c = pl->ctx[id];
    for (;;) {
        int t = atomic_fetch_add(&pl->next_tile, 1);
        if (t >= pl->ntiles || atomic_load(&pl->rs->failed)) break;
        if (exec_tile(pl->rs, c, t) != 0) break;
    }
}

static void *worker_main(void *arg) {
    worker_arg *wa = (worker_arg *)arg;
    b1u_pool *pl = wa->pool;
    int id = wa->id;
    free(wa);
    int seen = 0;
    for (;;) {
        pthread_mutex_lock(&pl->mu);
        while (pl->generation == seen && !pl->quit) pthread_cond_wait(&pl->cv_work, &pl->mu);
        if (pl->quit) {
            pthread_mutex_unlock(&pl->mu);
            return NULL;
        }
        seen = pl->generation;
        pthread_mutex_unlock(&pl->mu);
        run_tiles(pl, id);
        pthread_mutex_lock(&pl->mu);
        if (--pl->active == 0) pthread_cond_signal(&pl->cv_done);
        pthread_mutex_unlock(&pl->mu);
    }
}

static b1u_pool *pool_new(int nthreads) {
    b1u_pool *pl = b1u_xcalloc(1, sizeof *pl);
    pl->nworkers = nthreads > 1 ? nthreads - 1 : 0;
    pthread_mutex_init(&pl->mu, NULL);
    pthread_cond_init(&pl->cv_work, NULL);
    pthread_cond_init(&pl->cv_done, NULL);
    pl->ctx = b1u_xcalloc((size_t)pl->nworkers + 1, sizeof(exec_ctx *));
    for (int i = 0; i <= pl->nworkers; i++) {
        void *mem = NULL;
        if (posix_memalign(&mem, 64, sizeof(exec_ctx)) != 0) abort();
        memset(mem, 0, sizeof(exec_ctx));
        pl->ctx[i] = mem;
    }
    pl->th = b1u_xcalloc((size_t)(pl->nworkers ? pl->nworkers : 1), sizeof(pthread_t));
    for (int i = 0; i < pl->nworkers; i++) {
        worker_arg *wa = b1u_xmalloc(sizeof *wa);
        wa->pool = pl;
        wa->id = i + 1;
        pthread_create(&pl->th[i], NULL, worker_main, wa);
    }
    return pl;
}

static void pool_free(b1u_pool *pl) {
    pthread_mutex_lock(&pl->mu);
    pl->quit = 1;
    pthread_cond_broadcast(&pl->cv_work);
    pthread_mutex_unlock(&pl->mu);
    for (int i = 0; i < pl->nworkers; i++) pthread_join(pl->th[i], NULL);
    for (int i = 0; i <= pl->nworkers; i++) free(pl->ctx[i]);
    free(pl->ctx);
    free(pl->th);
    pthread_mutex_destroy(&pl->mu);
    pthread_cond_destroy(&pl->cv_work);
    pthread_cond_destroy(&pl->cv_done);
    free(pl);
}

static void pool_run(b1u_pool *pl, run_state *rs, int ntiles) {
    pl->rs = rs;
    pl->ntiles = ntiles;
    atomic_store(&pl->next_tile, 0);
    pthread_mutex_lock(&pl->mu);
    pl->active = pl->nworkers;
    pl->generation++;
    pthread_cond_broadcast(&pl->cv_work);
    pthread_mutex_unlock(&pl->mu);
    run_tiles(pl, 0);
    pthread_mutex_lock(&pl->mu);
    while (pl->active > 0) pthread_cond_wait(&pl->cv_done, &pl->mu);
    pthread_mutex_unlock(&pl->mu);
}

/* ------------------------------------------------------------------ fabric API */

b1u_fabric *b1u_fabric_new(int w, int h, int nplanes, int nthreads) {
    if (w < 1 || h < 1 || nplanes < 1 || nplanes > B1U_MAX_PLANES) return NULL;
    b1u_fabric *f = b1u_xcalloc(1, sizeof *f);
    f->w = w;
    f->h = h;
    f->nplanes = nplanes;
    f->tiles_x = (w + B1U_TILE_W - 1) / B1U_TILE_W;
    f->tiles_y = (h + B1U_TILE_H - 1) / B1U_TILE_H;
    for (int i = 0; i < nplanes; i++) f->planes[i] = b1u_xcalloc((size_t)w * (size_t)h, sizeof(float));
    if (nthreads <= 0) nthreads = b1u_cpu_count();
    f->nthreads = nthreads;
    f->pool = pool_new(nthreads);
    b1u_fabric_set_seed(f, 0);
    f->uniforms[B1U_U_WIDTH] = (float)w;
    f->uniforms[B1U_U_HEIGHT] = (float)h;
    f->uniforms[B1U_U_ASPECT] = (float)w / (float)h;
    f->uniforms[B1U_U_FOV] = 1.0f;
    return f;
}

void b1u_fabric_free(b1u_fabric *f) {
    if (!f) return;
    pool_free(f->pool);
    for (int i = 0; i < f->nplanes; i++) free(f->planes[i]);
    free(f);
}

void b1u_fabric_set_seed(b1u_fabric *f, uint64_t seed) {
    f->seed = seed;
    b1u_perm_build(f->perm, seed);
    f->uniforms[B1U_U_SEED] = (float)(seed % 100003ULL);
}

void b1u_fabric_clear(b1u_fabric *f) {
    for (int i = 0; i < f->nplanes; i++) memset(f->planes[i], 0, sizeof(float) * (size_t)f->w * (size_t)f->h);
}

void b1u_fabric_set_uniform(b1u_fabric *f, int idx, float v) {
    if (idx >= 0 && idx < B1U_NUNIFORM) f->uniforms[idx] = v;
}

int b1u_fabric_run(b1u_fabric *f, const b1u_program *p, char *err, size_t errn) {
    char verr[256];
    if (b1u_verify(p, f->nplanes, verr, sizeof verr) != 0) {
        snprintf(err, errn, "verify: %s", verr);
        return -1;
    }
    double t0 = b1u_now_ms();
    size_t nsc = (size_t)B1U_NUNIFORM + (size_t)p->nconst;
    float *sc = b1u_xmalloc(sizeof(float) * nsc);
    memcpy(sc, f->uniforms, sizeof(float) * B1U_NUNIFORM);
    if (p->nconst) memcpy(sc + B1U_NUNIFORM, p->consts, sizeof(float) * (size_t)p->nconst);

    run_state rs;
    memset(&rs, 0, sizeof rs);
    rs.f = f;
    rs.p = p;
    rs.sc = sc;
    atomic_init(&rs.failed, 0);
    pthread_mutex_init(&rs.err_mu, NULL);

    b1u_pool *pl = f->pool;
    int profiling = env_flags().profile;
    for (int i = 0; i <= pl->nworkers; i++) {
        pl->ctx[i]->lane_ops = pl->ctx[i]->scalar_ops = pl->ctx[i]->tile_instr = pl->ctx[i]->skipped = 0;
        pl->ctx[i]->prof = profiling ? b1u_xcalloc((size_t)p->ncode, sizeof(uint64_t)) : NULL;
    }
    int ntiles = f->tiles_x * f->tiles_y;
    int seg_start = 0;
    for (int pc = 0; pc <= p->ncode; pc++) {
        if (pc == p->ncode || p->code[pc].op == B1U_OP_BARRIER) {
            if (pc > seg_start) {
                rs.seg_start = seg_start;
                pool_run(pl, &rs, ntiles);
                rs.pass++;
                if (atomic_load(&rs.failed)) break;
            }
            seg_start = pc + 1;
        }
    }
    f->stat_lane_ops = f->stat_tile_instr = f->stat_tiles_skipped_branch = f->stat_scalar_ops = 0;
    for (int i = 0; i <= pl->nworkers; i++) {
        f->stat_lane_ops += pl->ctx[i]->lane_ops;
        f->stat_scalar_ops += pl->ctx[i]->scalar_ops;
        f->stat_tile_instr += pl->ctx[i]->tile_instr;
        f->stat_tiles_skipped_branch += pl->ctx[i]->skipped;
    }
    f->stat_ms = b1u_now_ms() - t0;
    if (profiling) {
        /* aggregate per-pc execution counts and report the hottest instructions */
        uint64_t *tot = b1u_xcalloc((size_t)p->ncode, sizeof(uint64_t));
        for (int i = 0; i <= pl->nworkers; i++) {
            for (int k = 0; k < p->ncode; k++) tot[k] += pl->ctx[i]->prof[k];
            free(pl->ctx[i]->prof);
            pl->ctx[i]->prof = NULL;
        }
        uint64_t all = 0;
        for (int k = 0; k < p->ncode; k++) all += tot[k];
        fprintf(stderr, "B1U profile: %d instructions, %llu tile-instructions executed, %.1f ms\n", p->ncode,
                (unsigned long long)all, f->stat_ms);
        /* coarse histogram over 32 program regions */
        int nb = 32, span = (p->ncode + nb - 1) / nb;
        for (int bkt = 0; bkt < nb; bkt++) {
            uint64_t sum = 0;
            for (int k = bkt * span; k < (bkt + 1) * span && k < p->ncode; k++) sum += tot[k];
            if (sum * 100 >= all) fprintf(stderr, "  pc %5d-%5d: %5.1f%%\n", bkt * span, (bkt + 1) * span - 1, 100.0 * (double)sum / (double)all);
        }
        for (int t = 0; t < 12; t++) {
            int best = -1;
            for (int k = 0; k < p->ncode; k++)
                if (tot[k] && (best < 0 || tot[k] > tot[best])) best = k;
            if (best < 0) break;
            fprintf(stderr, "  hot pc %5d %-7s x%llu\n", best, b1u_ops[p->code[best].op].name, (unsigned long long)tot[best]);
            tot[best] = 0;
        }
        free(tot);
    }
    int rc = 0;
    if (atomic_load(&rs.failed)) {
        snprintf(err, errn, "run: %s", rs.err);
        rc = -1;
    }
    pthread_mutex_destroy(&rs.err_mu);
    free(sc);
    return rc;
}

static const uint8_t bayer4[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};

void b1u_fabric_read_rgb8(const b1u_fabric *f, uint8_t *rgb, uint32_t frame) {
    (void)frame;
    const int W = f->w, H = f->h;
    const float *P[3] = {f->planes[0], f->planes[1], f->planes[2]};
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            float d = ((float)bayer4[(y & 3) * 4 + (x & 3)] + 0.5f) / 16.0f;
            for (int ch = 0; ch < 3; ch++) {
                float v = P[ch][y * W + x];
                if (!(v == v)) v = 0.0f; /* NaN guard */
                float q = v * 255.0f + d;
                int iv = (int)q;
                rgb[(y * W + x) * 3 + ch] = (uint8_t)(iv < 0 ? 0 : (iv > 255 ? 255 : iv));
            }
        }
}

void b1u_fabric_read_plane(const b1u_fabric *f, int plane, float *dst) {
    if (plane < 0 || plane >= f->nplanes) return;
    memcpy(dst, f->planes[plane], sizeof(float) * (size_t)f->w * (size_t)f->h);
}

void b1u_fabric_write_plane(b1u_fabric *f, int plane, const float *src) {
    if (plane < 0 || plane >= f->nplanes) return;
    memcpy(f->planes[plane], src, sizeof(float) * (size_t)f->w * (size_t)f->h);
}

/* ------------------------------------------------------------------ program builder */

void b1u_pb_init(b1u_pb *b, b1u_program *p) {
    memset(b, 0, sizeof *b);
    b->p = p;
}

void b1u_pb_free(b1u_pb *b) {
    free(b->label_pos);
    free(b->fix);
    b->label_pos = NULL;
    b->fix = NULL;
}

static void pb_fail(b1u_pb *b, const char *msg) {
    if (!b->error) {
        b->error = 1;
        snprintf(b->errmsg, sizeof b->errmsg, "%s", msg);
    }
}

int b1u_pb_regs(b1u_pb *b, int n) {
    for (int i = 0; i + n <= B1U_NREG; i++) {
        uint64_t m = (n >= 64 ? ~0ULL : ((1ULL << n) - 1)) << i;
        if (!(b->regs_used & m)) {
            b->regs_used |= m;
            if (i + n - 1 > b->hiwater) b->hiwater = i + n - 1;
            return i;
        }
    }
    pb_fail(b, "no block of consecutive registers available");
    return 0;
}

int b1u_pb_reg(b1u_pb *b) {
    for (int i = 0; i < B1U_NREG; i++)
        if (!(b->regs_used & (1ULL << i))) {
            b->regs_used |= 1ULL << i;
            if (i > b->hiwater) b->hiwater = i;
            return i;
        }
    {
        char m[96];
        snprintf(m, sizeof m, "register file exhausted (64 registers) at instruction %d", b->p->ncode);
        pb_fail(b, m);
    }
    return 0;
}

void b1u_pb_free_reg(b1u_pb *b, int slot) {
    if (slot >= 0 && slot < B1U_NREG) b->regs_used &= ~(1ULL << slot);
}

void b1u_pb_keep(b1u_pb *b, int slot) {
    if (slot >= 0 && slot < B1U_NREG) b->regs_used |= 1ULL << slot;
}

int b1u_pb_k(b1u_pb *b) {
    for (int i = 0; i < B1U_NK; i++)
        if (!(b->kused & (1u << i))) {
            b->kused |= (uint16_t)(1u << i);
            return i;
        }
    pb_fail(b, "k-register file exhausted");
    return 0;
}

void b1u_pb_free_k(b1u_pb *b, int k) {
    if (k >= 0 && k < B1U_NK) b->kused &= (uint16_t)~(1u << k);
}

int b1u_pb_c(b1u_pb *b, float v) {
    int s = b1u_program_const(b->p, v);
    if (s < 0) {
        pb_fail(b, "constant pool exhausted");
        return B1U_SLOT_UNIFORM;
    }
    return s;
}

int b1u_pb_u(int uniform) { return B1U_SLOT_UNIFORM + uniform; }

int b1u_pb_label(b1u_pb *b) {
    if (b->nlabels == b->caplabels) {
        b->caplabels = b->caplabels ? b->caplabels * 2 : 32;
        b->label_pos = b1u_xrealloc(b->label_pos, sizeof(int) * (size_t)b->caplabels);
    }
    b->label_pos[b->nlabels] = -1;
    return b->nlabels++;
}

void b1u_pb_place(b1u_pb *b, int label) {
    if (label >= 0 && label < b->nlabels) b->label_pos[label] = b->p->ncode;
}

void b1u_pb_op(b1u_pb *b, int op, int dst, int a, int bb, int c) { b1u_program_emit(b->p, op, dst, a, bb, c); }

static void add_fix(b1u_pb *b, int pc, int field, int label) {
    if (b->nfix == b->capfix) {
        b->capfix = b->capfix ? b->capfix * 2 : 32;
        b->fix = b1u_xrealloc(b->fix, sizeof(*b->fix) * (size_t)b->capfix);
    }
    b->fix[b->nfix].pc = pc;
    b->fix[b->nfix].field = field;
    b->fix[b->nfix].label = label;
    b->nfix++;
}

void b1u_pb_jmp(b1u_pb *b, int op, int cond_slot, int label) {
    if (op == B1U_OP_JANY || op == B1U_OP_JNONE) {
        int pc = b1u_program_emit(b->p, op, 0, cond_slot, 0, 0);
        add_fix(b, pc, 2, label);
    } else {
        int pc = b1u_program_emit(b->p, op, 0, 0, 0, 0);
        add_fix(b, pc, 1, label);
    }
}

void b1u_pb_loop(b1u_pb *b, int k, int label) {
    int pc = b1u_program_emit(b->p, B1U_OP_LOOP, k, 0, 0, 0);
    add_fix(b, pc, 1, label);
}

int b1u_pb_finish(b1u_pb *b) {
    for (int i = 0; i < b->nfix; i++) {
        int pos = b->label_pos[b->fix[i].label];
        if (pos < 0) {
            pb_fail(b, "unplaced label");
            break;
        }
        b1u_ins *in = &b->p->code[b->fix[i].pc];
        if (b->fix[i].field == 1) in->a = (uint16_t)pos;
        else in->b = (uint16_t)pos;
    }
    if (b->p->ncode > 65535) pb_fail(b, "program exceeds 65535 instructions");
    return b->error ? -1 : 0;
}

int b1u_e1(b1u_pb *b, int op, int a) {
    int r = b1u_pb_reg(b);
    b1u_pb_op(b, op, r, a, 0, 0);
    return r;
}

int b1u_e2(b1u_pb *b, int op, int a, int c2) {
    int r = b1u_pb_reg(b);
    b1u_pb_op(b, op, r, a, c2, 0);
    return r;
}

int b1u_e3(b1u_pb *b, int op, int a, int c2, int c3) {
    int r = b1u_pb_reg(b);
    b1u_pb_op(b, op, r, a, c2, c3);
    return r;
}
