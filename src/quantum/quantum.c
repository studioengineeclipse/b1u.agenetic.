/*
 * B1U quantum: exact state-vector simulation executed on the Atom Fabric.
 *
 * Atom i holds amplitude <i|psi> (re in plane A0, im in plane A1). A gate on target qubit t
 * compiles to an atom program: every atom computes its partner index i XOR 2^t, GATHERs the
 * partner amplitude, applies the 2x2 unitary (with any number of control qubits) and writes
 * to the opposite plane pair (ping-pong, so no read/write race inside a pass).
 */
#include "b1u/quantum.h"
#include "b1u/fabric.h"
#include "../render/cg.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

struct b1u_qsim {
    int n;
    long N;
    b1u_fabric *f;
    int cur; /* 0: amplitudes in planes 0/1, 1: in planes 2/3 */
    b1u_rng rng;
    long gates;
    uint64_t seed;
};

typedef struct { float re, im; } cpx;

b1u_qsim *b1u_qsim_new(int n, uint64_t seed, int threads) {
    if (n < 1 || n > B1U_Q_MAX_QUBITS) return NULL;
    b1u_qsim *q = b1u_xcalloc(1, sizeof *q);
    q->n = n;
    q->N = 1L << n;
    int w = q->N <= 2048 ? (int)q->N : 2048;
    int h = (int)(q->N / w);
    q->f = b1u_fabric_new(w, h, 5, threads);
    q->seed = seed;
    b1u_fabric_set_seed(q->f, seed);
    b1u_rng_seed(&q->rng, seed ^ 0x9B17ULL);
    q->f->planes[0][0] = 1.0f; /* |00..0> */
    return q;
}

void b1u_qsim_free(b1u_qsim *q) {
    if (!q) return;
    b1u_fabric_free(q->f);
    free(q);
}

int b1u_qsim_nqubits(const b1u_qsim *q) { return q->n; }
long b1u_qsim_gate_count(const b1u_qsim *q) { return q->gates; }

/* bit k of the atom index as a 0/1 register */
static int idx_bit(b1u_pb *b, int idx, int k) {
    int r = cg2(b, OP_(MUL), idx, cg_c(b, 1.0f / (float)(1L << k)));
    cg_op(b, OP_(FLOOR), r, r, 0, 0);
    cg_op(b, OP_(MOD), r, r, cg_c(b, 2.0f), 0);
    return r;
}

static int apply_u(b1u_qsim *q, int target, uint32_t ctrl_mask, cpx u00, cpx u01, cpx u10, cpx u11, char *err, size_t errn) {
    b1u_program p;
    b1u_program_init(&p);
    p.nplanes = 5;
    p.seed = q->seed;
    b1u_pb pb;
    b1u_pb_init(&pb, &p);
    b1u_pb *b = &pb;
    int sre = q->cur ? 2 : 0, sim = sre + 1, dre = q->cur ? 0 : 2, dim = dre + 1;
    int idx = cg1(b, OP_(ATTR), B1U_ATTR_INDEX);
    int bit = idx_bit(b, idx, target);
    /* partner = idx + 2^t * (1 - 2 bit) */
    int sgn = cg3(b, OP_(MAD), bit, cg_c(b, -2.0f), cg_c(b, 1.0f));
    int partner = cg3(b, OP_(MAD), sgn, cg_c(b, (float)(1L << target)), idx);
    int are = cg1(b, OP_(LDP), sre), aim = cg1(b, OP_(LDP), sim);
    int bre = cg_r(b), bim = cg_r(b);
    cg_op(b, OP_(GATHER), bre, sre, partner, 0);
    cg_op(b, OP_(GATHER), bim, sim, partner, 0);
    /* own coefficient: bit ? u11 : u00 ; partner coefficient: bit ? u10 : u01 */
    int cor = cg3(b, OP_(SEL), bit, cg_c(b, u11.re), cg_c(b, u00.re));
    int coi = cg3(b, OP_(SEL), bit, cg_c(b, u11.im), cg_c(b, u00.im));
    int cpr = cg3(b, OP_(SEL), bit, cg_c(b, u10.re), cg_c(b, u01.re));
    int cpi = cg3(b, OP_(SEL), bit, cg_c(b, u10.im), cg_c(b, u01.im));
    /* new = co*a + cp*b (complex) */
    int nre = cg2(b, OP_(MUL), cor, are);
    int t = cg2(b, OP_(MUL), coi, aim);
    cgi2(b, OP_(SUB), nre, t);
    cg_op(b, OP_(MAD), nre, cpr, bre, nre);
    cg_op(b, OP_(MUL), t, cpi, bim, 0);
    cgi2(b, OP_(SUB), nre, t);
    int nim = cg2(b, OP_(MUL), cor, aim);
    cg_op(b, OP_(MAD), nim, coi, are, nim);
    cg_op(b, OP_(MAD), nim, cpr, bim, nim);
    cg_op(b, OP_(MAD), nim, cpi, bre, nim);
    if (ctrl_mask) {
        int ok = cg1(b, OP_(MOV), cg_c(b, 1.0f));
        for (int c = 0; c < q->n; c++)
            if (ctrl_mask & (1u << c)) {
                int cb = idx_bit(b, idx, c);
                cgi2(b, OP_(MUL), ok, cb);
                cg_f(b, cb);
            }
        cg_op(b, OP_(SEL), nre, ok, nre, are);
        cg_op(b, OP_(SEL), nim, ok, nim, aim);
    }
    cg_op(b, OP_(STP), dre, nre, 0, 0);
    cg_op(b, OP_(STP), dim, nim, 0, 0);
    cg_op(b, OP_(HALT), 0, 0, 0, 0);
    int rc = b1u_pb_finish(b);
    b1u_pb_free(b);
    if (rc == 0) rc = b1u_fabric_run(q->f, &p, err, errn);
    else snprintf(err, errn, "quantum codegen failed");
    b1u_program_free(&p);
    if (rc == 0) {
        q->cur ^= 1;
        q->gates++;
    }
    return rc;
}

static cpx C(float re, float im) { cpx c = {re, im}; return c; }

static int is_base_gate(const char *g) {
    static const char *const base[] = {"i", "id", "x", "y", "z", "h", "s", "sdg", "t", "tdg", "sx", "rx", "ry", "rz",
                                       "p", "phase", "u1", "u", "u3"};
    for (size_t i = 0; i < sizeof base / sizeof base[0]; i++)
        if (!strcmp(base[i], g)) return 1;
    return 0;
}

int b1u_qsim_gate(b1u_qsim *q, const char *name, const int *qs, int nq, const float *pr, int np, char *err, size_t errn) {
    for (int i = 0; i < nq; i++)
        if (qs[i] < 0 || qs[i] >= q->n) {
            snprintf(err, errn, "%s: qubit %d out of range (register has %d)", name, qs[i], q->n);
            return -1;
        }
    for (int i = 0; i < nq; i++)
        for (int j = i + 1; j < nq; j++)
            if (qs[i] == qs[j]) {
                snprintf(err, errn, "%s: repeated qubit %d", name, qs[i]);
                return -1;
            }
    const float s2 = 0.70710678118f;
    float th = np > 0 ? pr[0] : 0, ph = np > 1 ? pr[1] : 0, la = np > 2 ? pr[2] : 0;
    int target = nq ? qs[nq - 1] : 0;
    uint32_t ctrl = 0;
    if (!strcmp(name, "swap")) {
        if (nq != 2) { snprintf(err, errn, "swap needs 2 qubits"); return -1; }
        int a[2] = {qs[0], qs[1]}, b2[2] = {qs[1], qs[0]};
        if (b1u_qsim_gate(q, "cx", a, 2, NULL, 0, err, errn)) return -1;
        if (b1u_qsim_gate(q, "cx", b2, 2, NULL, 0, err, errn)) return -1;
        return b1u_qsim_gate(q, "cx", a, 2, NULL, 0, err, errn);
    }
    /* controlled forms: leading 'c's are controls (cx, ccx, crz, cp, ...), mcx/mcz take all-but-last */
    int ncontrols = 0;
    const char *g = name;
    if (!strcmp(name, "cnot")) { g = "x"; ncontrols = 1; }
    else if (!strcmp(name, "toffoli")) { g = "x"; ncontrols = 2; }
    else if (!strcmp(name, "mcz") || !strcmp(name, "mcx")) {
        if (nq < 1) { snprintf(err, errn, "%s needs qubits", name); return -1; }
        g = name + 2;
        ncontrols = nq - 1;
    } else {
        while (!is_base_gate(g) && g[0] == 'c' && g[1]) { g++; ncontrols++; }
    }
    if (!is_base_gate(g)) {
        snprintf(err, errn, "unknown gate '%s'", name);
        return -1;
    }
    if (ncontrols != nq - 1) {
        snprintf(err, errn, "%s: expected %d qubit operand(s), got %d", name, ncontrols + 1, nq);
        return -1;
    }
    for (int i = 0; i < ncontrols; i++) ctrl |= 1u << qs[i];
    cpx u00 = C(1, 0), u01 = C(0, 0), u10 = C(0, 0), u11 = C(1, 0);
    if (!strcmp(g, "i") || !strcmp(g, "id")) {
    } else if (!strcmp(g, "x")) { u00 = C(0, 0); u01 = C(1, 0); u10 = C(1, 0); u11 = C(0, 0); }
    else if (!strcmp(g, "y")) { u00 = C(0, 0); u01 = C(0, -1); u10 = C(0, 1); u11 = C(0, 0); }
    else if (!strcmp(g, "z")) { u11 = C(-1, 0); }
    else if (!strcmp(g, "h")) { u00 = C(s2, 0); u01 = C(s2, 0); u10 = C(s2, 0); u11 = C(-s2, 0); }
    else if (!strcmp(g, "s")) { u11 = C(0, 1); }
    else if (!strcmp(g, "sdg")) { u11 = C(0, -1); }
    else if (!strcmp(g, "t")) { u11 = C(s2, s2); }
    else if (!strcmp(g, "tdg")) { u11 = C(s2, -s2); }
    else if (!strcmp(g, "sx")) { u00 = C(0.5f, 0.5f); u01 = C(0.5f, -0.5f); u10 = C(0.5f, -0.5f); u11 = C(0.5f, 0.5f); }
    else if (!strcmp(g, "rx")) { float c = cosf(th / 2), s = sinf(th / 2); u00 = C(c, 0); u01 = C(0, -s); u10 = C(0, -s); u11 = C(c, 0); }
    else if (!strcmp(g, "ry")) { float c = cosf(th / 2), s = sinf(th / 2); u00 = C(c, 0); u01 = C(-s, 0); u10 = C(s, 0); u11 = C(c, 0); }
    else if (!strcmp(g, "rz")) { u00 = C(cosf(-th / 2), sinf(-th / 2)); u11 = C(cosf(th / 2), sinf(th / 2)); }
    else if (!strcmp(g, "p") || !strcmp(g, "phase") || !strcmp(g, "u1")) { u11 = C(cosf(th), sinf(th)); }
    else if (!strcmp(g, "u") || !strcmp(g, "u3")) {
        float c = cosf(th / 2), s = sinf(th / 2);
        u00 = C(c, 0);
        u01 = C(-cosf(la) * s, -sinf(la) * s);
        u10 = C(cosf(ph) * s, sinf(ph) * s);
        u11 = C(cosf(ph + la) * c, sinf(ph + la) * c);
    } else {
        snprintf(err, errn, "unknown gate '%s'", name);
        return -1;
    }
    return apply_u(q, target, ctrl, u00, u01, u10, u11, err, errn);
}

static const float *cur_re(const b1u_qsim *q) { return q->f->planes[q->cur ? 2 : 0]; }
static const float *cur_im(const b1u_qsim *q) { return q->f->planes[q->cur ? 3 : 1]; }

int b1u_qsim_probabilities(b1u_qsim *q, double *probs) {
    const float *re = cur_re(q), *im = cur_im(q);
    for (long i = 0; i < q->N; i++) probs[i] = (double)re[i] * re[i] + (double)im[i] * im[i];
    return 0;
}

double b1u_qsim_norm(b1u_qsim *q) {
    const float *re = cur_re(q), *im = cur_im(q);
    double s = 0;
    for (long i = 0; i < q->N; i++) s += (double)re[i] * re[i] + (double)im[i] * im[i];
    return s;
}

int b1u_qsim_measure_all(b1u_qsim *q, int shots, uint32_t *counts) {
    double *p = malloc(sizeof(double) * (size_t)q->N);
    b1u_qsim_probabilities(q, p);
    double tot = 0;
    for (long i = 0; i < q->N; i++) {
        tot += p[i];
        p[i] = tot;
    }
    memset(counts, 0, sizeof(uint32_t) * (size_t)q->N);
    for (int s = 0; s < shots; s++) {
        double x = b1u_rng_unit(&q->rng) * tot;
        long lo = 0, hi = q->N - 1;
        while (lo < hi) {
            long mid = (lo + hi) / 2;
            if (p[mid] < x) lo = mid + 1; else hi = mid;
        }
        counts[lo]++;
    }
    free(p);
    return 0;
}

int b1u_qsim_measure_qubit(b1u_qsim *q, int k, int *result) {
    if (k < 0 || k >= q->n) return -1;
    float *re = q->f->planes[q->cur ? 2 : 0], *im = q->f->planes[q->cur ? 3 : 1];
    double p1 = 0;
    for (long i = 0; i < q->N; i++)
        if ((i >> k) & 1) p1 += (double)re[i] * re[i] + (double)im[i] * im[i];
    double norm = b1u_qsim_norm(q);
    int r = b1u_rng_unit(&q->rng) * norm < p1 ? 1 : 0;
    double keep = r ? p1 : norm - p1;
    float sc = keep > 0 ? (float)(1.0 / sqrt(keep)) : 0.0f;
    for (long i = 0; i < q->N; i++) {
        if ((((i >> k) & 1) != r)) { re[i] = 0; im[i] = 0; }
        else { re[i] *= sc; im[i] *= sc; }
    }
    *result = r;
    return 0;
}

/* ------------------------------------------------------------------ .b1q interpreter */

static int run_gate(b1u_qsim *q, const char *g, const int *qs, int nq, const float *pr, int np, char *err, size_t errn) {
    return b1u_qsim_gate(q, g, qs, nq, pr, np, err, errn);
}

static int macro_qft(b1u_qsim *q, int n, int inverse, char *err, size_t errn) {
    if (!inverse) {
        for (int j = n - 1; j >= 0; j--) {
            int a[1] = {j};
            if (run_gate(q, "h", a, 1, NULL, 0, err, errn)) return -1;
            for (int k = j - 1; k >= 0; k--) {
                int c[2] = {k, j};
                float th = B1U_PI / (float)(1 << (j - k));
                if (run_gate(q, "cp", c, 2, &th, 1, err, errn)) return -1;
            }
        }
        for (int i = 0; i < n / 2; i++) {
            int s[2] = {i, n - 1 - i};
            if (run_gate(q, "swap", s, 2, NULL, 0, err, errn)) return -1;
        }
    } else {
        for (int i = 0; i < n / 2; i++) {
            int s[2] = {i, n - 1 - i};
            if (run_gate(q, "swap", s, 2, NULL, 0, err, errn)) return -1;
        }
        for (int j = 0; j < n; j++) {
            for (int k = 0; k < j; k++) {
                int c[2] = {k, j};
                float th = -B1U_PI / (float)(1 << (j - k));
                if (run_gate(q, "cp", c, 2, &th, 1, err, errn)) return -1;
            }
            int a[1] = {j};
            if (run_gate(q, "h", a, 1, NULL, 0, err, errn)) return -1;
        }
    }
    return 0;
}

static int macro_mcz_all(b1u_qsim *q, int n, char *err, size_t errn) {
    int qs[B1U_Q_MAX_QUBITS];
    for (int i = 0; i < n; i++) qs[i] = i;
    return run_gate(q, "mcz", qs, n, NULL, 0, err, errn);
}

static int macro_grover(b1u_qsim *q, int n, long marked, int iters, char *err, size_t errn) {
    for (int i = 0; i < n; i++) {
        int a[1] = {i};
        if (run_gate(q, "h", a, 1, NULL, 0, err, errn)) return -1;
    }
    if (iters <= 0) iters = (int)floor(B1U_PI / 4.0 * sqrt((double)(1L << n)));
    for (int it = 0; it < iters; it++) {
        for (int i = 0; i < n; i++)
            if (!((marked >> i) & 1)) { int a[1] = {i}; if (run_gate(q, "x", a, 1, NULL, 0, err, errn)) return -1; }
        if (macro_mcz_all(q, n, err, errn)) return -1;
        for (int i = 0; i < n; i++)
            if (!((marked >> i) & 1)) { int a[1] = {i}; if (run_gate(q, "x", a, 1, NULL, 0, err, errn)) return -1; }
        for (int i = 0; i < n; i++) { int a[1] = {i}; if (run_gate(q, "h", a, 1, NULL, 0, err, errn)) return -1; }
        for (int i = 0; i < n; i++) { int a[1] = {i}; if (run_gate(q, "x", a, 1, NULL, 0, err, errn)) return -1; }
        if (macro_mcz_all(q, n, err, errn)) return -1;
        for (int i = 0; i < n; i++) { int a[1] = {i}; if (run_gate(q, "x", a, 1, NULL, 0, err, errn)) return -1; }
        for (int i = 0; i < n; i++) { int a[1] = {i}; if (run_gate(q, "h", a, 1, NULL, 0, err, errn)) return -1; }
    }
    return 0;
}

static void bits_str(long v, int n, char *o) {
    for (int i = 0; i < n; i++) o[i] = ((v >> (n - 1 - i)) & 1) ? '1' : '0';
    o[n] = 0;
}

static float parse_param(const char *s, int *ok) {
    /* supports numbers, "pi", "pi/4", "-pi/2", "2*pi/3" */
    char buf[64];
    snprintf(buf, sizeof buf, "%s", s);
    float sign = 1;
    char *p = buf;
    if (*p == '-') { sign = -1; p++; }
    float num = 1, den = 1;
    char *slash = strchr(p, '/');
    if (slash) { *slash = 0; den = strtof(slash + 1, NULL); if (den == 0) den = 1; }
    char *star = strchr(p, '*');
    char *pi = strstr(p, "pi");
    *ok = 1;
    if (pi) {
        if (star) { *star = 0; num = strtof(p, NULL); }
        else if (pi != p) { *pi = 0; num = strtof(p, NULL); }
        return sign * num * B1U_PI / den;
    }
    char *end;
    float v = strtof(p, &end);
    if (end == p) *ok = 0;
    return sign * v / den;
}

int b1u_quantum_run(const char *src, uint64_t seed, int threads, b1u_buf *rep, int json, char *err, size_t errn) {
    b1u_qsim *q = NULL;
    char *text = b1u_strdup(src);
    char *save = NULL;
    int lineno = 0, rc = 0, shots = 0;
    int measured[64], mres[64], nmeas = 0;
    double t0 = b1u_now_ms();
    for (char *line = strtok_r(text, "\n", &save); line && rc == 0; line = strtok_r(NULL, "\n", &save)) {
        lineno++;
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char *s = line;
        while (isspace((unsigned char)*s)) s++;
        if (!*s) continue;
        for (char *c = s; *c; c++) if (*c == ',' || *c == ';') *c = ' ';
        char name[32];
        int k = 0;
        while (*s && !isspace((unsigned char)*s) && *s != '(' && k < 31) name[k++] = (char)tolower((unsigned char)*s++);
        name[k] = 0;
        float params[4];
        int np = 0;
        if (*s == '(') {
            s++;
            char *close = strchr(s, ')');
            if (!close) { snprintf(err, errn, "line %d: missing ')'", lineno); rc = -1; break; }
            *close = 0;
            char *ps = NULL;
            for (char *tok = strtok_r(s, " \t", &ps); tok && np < 4; tok = strtok_r(NULL, " \t", &ps)) {
                int ok;
                params[np++] = parse_param(tok, &ok);
                if (!ok) { snprintf(err, errn, "line %d: bad parameter '%s'", lineno, tok); rc = -1; }
            }
            s = close + 1;
        }
        if (rc) break;
        int args[32], na = 0;
        char kv_key[32] = {0};
        long kv_val = -1;
        char *as = NULL;
        for (char *tok = strtok_r(s, " \t", &as); tok && na < 32; tok = strtok_r(NULL, " \t", &as)) {
            char *eq = strchr(tok, '=');
            if (eq) {
                *eq = 0;
                snprintf(kv_key, sizeof kv_key, "%s", tok);
                kv_val = strtol(eq + 1, NULL, 0);
                continue;
            }
            char *end;
            long v = strtol(tok, &end, 0);
            if (*end) { snprintf(err, errn, "line %d: bad operand '%s'", lineno, tok); rc = -1; break; }
            args[na++] = (int)v;
        }
        if (rc) break;
        if (!strcmp(name, "qubits") || !strcmp(name, "qreg")) {
            if (q) { snprintf(err, errn, "line %d: register already declared", lineno); rc = -1; break; }
            if (na != 1 || args[0] < 1 || args[0] > B1U_Q_MAX_QUBITS) {
                snprintf(err, errn, "line %d: qubits must be 1..%d", lineno, B1U_Q_MAX_QUBITS);
                rc = -1;
                break;
            }
            q = b1u_qsim_new(args[0], seed, threads);
            continue;
        }
        if (!q) { snprintf(err, errn, "line %d: declare 'qubits N' first", lineno); rc = -1; break; }
        if (!strcmp(name, "barrier")) continue;
        if (!strcmp(name, "shots")) { shots = na ? args[0] : 1024; continue; }
        if (!strcmp(name, "measure")) {
            for (int i = 0; i < na && nmeas < 64; i++) {
                int r;
                if (b1u_qsim_measure_qubit(q, args[i], &r)) { snprintf(err, errn, "line %d: bad qubit", lineno); rc = -1; break; }
                measured[nmeas] = args[i];
                mres[nmeas++] = r;
            }
            continue;
        }
        if (!strcmp(name, "qft") || !strcmp(name, "iqft")) {
            int n = na ? args[0] : q->n;
            if (n > q->n) n = q->n;
            rc = macro_qft(q, n, name[0] == 'i', err, errn);
            continue;
        }
        if (!strcmp(name, "grover")) {
            long marked = !strcmp(kv_key, "marked") ? kv_val : (na > 0 ? args[0] : 0);
            rc = macro_grover(q, q->n, marked, 0, err, errn);
            continue;
        }
        if (!strcmp(name, "ghz") || !strcmp(name, "bell")) {
            int n = !strcmp(name, "bell") ? 2 : (na ? args[0] : q->n);
            int a0[1] = {0};
            rc = run_gate(q, "h", a0, 1, NULL, 0, err, errn);
            for (int i = 1; i < n && rc == 0; i++) {
                int c[2] = {i - 1, i};
                rc = run_gate(q, "cx", c, 2, NULL, 0, err, errn);
            }
            continue;
        }
        char e2[200];
        if (run_gate(q, name, args, na, params, np, e2, sizeof e2)) {
            snprintf(err, errn, "line %d: %s", lineno, e2);
            rc = -1;
        }
    }
    free(text);
    if (rc == 0 && !q) { snprintf(err, errn, "no 'qubits N' declaration"); rc = -1; }
    if (rc != 0) { b1u_qsim_free(q); return rc; }
    double ms = b1u_now_ms() - t0;
    double *p = malloc(sizeof(double) * (size_t)q->N);
    b1u_qsim_probabilities(q, p);
    double norm = b1u_qsim_norm(q);
    uint32_t *counts = NULL;
    if (shots > 0) {
        counts = malloc(sizeof(uint32_t) * (size_t)q->N);
        b1u_qsim_measure_all(q, shots, counts);
    }
    /* top states */
    int top = q->N < 16 ? (int)q->N : 16;
    long *order = malloc(sizeof(long) * (size_t)top);
    char *taken = calloc((size_t)q->N, 1);
    for (int t = 0; t < top; t++) {
        long best = -1;
        for (long i = 0; i < q->N; i++)
            if (!taken[i] && (best < 0 || p[i] > p[best])) best = i;
        order[t] = best;
        taken[best] = 1;
    }
    char bits[64];
    if (json) {
        b1u_buf_printf(rep, "{\"engine\":\"b1u-quantum-fabric\",\"qubits\":%d,\"amplitudes\":%ld,\"gates\":%ld,\"norm\":%.9f,\"ms\":%.3f,\"seed\":%llu,",
                       q->n, q->N, q->gates, norm, ms, (unsigned long long)seed);
        b1u_buf_str(rep, "\"top\":[");
        for (int t = 0; t < top; t++) {
            bits_str(order[t], q->n, bits);
            b1u_buf_printf(rep, "%s{\"state\":\"%s\",\"index\":%ld,\"p\":%.9f}", t ? "," : "", bits, order[t], p[order[t]]);
        }
        b1u_buf_str(rep, "],\"measured\":[");
        for (int i = 0; i < nmeas; i++) b1u_buf_printf(rep, "%s{\"qubit\":%d,\"result\":%d}", i ? "," : "", measured[i], mres[i]);
        b1u_buf_str(rep, "]");
        if (counts) {
            b1u_buf_printf(rep, ",\"shots\":%d,\"counts\":{", shots);
            int first = 1;
            for (long i = 0; i < q->N; i++)
                if (counts[i]) {
                    bits_str(i, q->n, bits);
                    b1u_buf_printf(rep, "%s\"%s\":%u", first ? "" : ",", bits, counts[i]);
                    first = 0;
                }
            b1u_buf_str(rep, "}");
        }
        b1u_buf_str(rep, "}\n");
    } else {
        b1u_buf_printf(rep, "B1U quantum fabric: %d qubits, %ld amplitudes on %dx%d atoms, %ld gates, %.2f ms\n", q->n, q->N,
                       q->f->w, q->f->h, q->gates, ms);
        b1u_buf_printf(rep, "norm <psi|psi> = %.9f  (unitarity check: |1 - norm| = %.2e)\n", norm, fabs(1.0 - norm));
        for (int i = 0; i < nmeas; i++) b1u_buf_printf(rep, "measure q%d -> %d\n", measured[i], mres[i]);
        b1u_buf_str(rep, "most probable basis states (|q_{n-1}..q_0>):\n");
        for (int t = 0; t < top; t++) {
            if (p[order[t]] < 1e-7) break;
            bits_str(order[t], q->n, bits);
            int bar = (int)(p[order[t]] * 40 + 0.5);
            b1u_buf_printf(rep, "  |%s>  p=%.6f  ", bits, p[order[t]]);
            for (int k2 = 0; k2 < bar; k2++) b1u_buf_u8(rep, '#');
            b1u_buf_u8(rep, '\n');
        }
        if (counts) {
            b1u_buf_printf(rep, "%d shots:\n", shots);
            for (int t = 0; t < top; t++) {
                bits_str(order[t], q->n, bits);
                if (counts[order[t]]) b1u_buf_printf(rep, "  %s : %u\n", bits, counts[order[t]]);
            }
        }
    }
    free(order);
    free(taken);
    free(p);
    free(counts);
    b1u_qsim_free(q);
    return 0;
}
