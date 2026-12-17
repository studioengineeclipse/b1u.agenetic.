/*
 * SVG text out and cubic Bezier fitting, shared by the native tracer and the in-betweener
 * (see vgeom.h).
 */
#include "vgeom.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- text out */

void sb_grow(sbuf *b, size_t extra) {
    if (b->n + extra + 1 <= b->cap) return;
    size_t c = b->cap ? b->cap : 4096;
    while (c < b->n + extra + 1) c *= 2;
    b->p = realloc(b->p, c);
    b->cap = c;
}

void sb_put(sbuf *b, const char *s, size_t n) {
    sb_grow(b, n);
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}

void sb_printf(sbuf *b, const char *fmt, ...) {
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (k < 0) return;
    if ((size_t)k < sizeof tmp) {
        sb_put(b, tmp, (size_t)k);
        return;
    }
    sb_grow(b, (size_t)k);
    va_start(ap, fmt);
    vsnprintf(b->p + b->n, (size_t)k + 1, fmt, ap);
    va_end(ap);
    b->n += (size_t)k;
}

void sb_str(sbuf *b, const char *s) { sb_put(b, s, strlen(s)); }

/* a coordinate to two decimals, trailing zeros dropped: exact integer rounding, no locale */
void sb_num(sbuf *b, double v) {
    double r = floor(v * 100.0 + 0.5);
    long long q = (long long)r;
    char tmp[40];
    int k = 0;
    if (q < 0) {
        tmp[k++] = '-';
        q = -q;
    }
    long long ip = q / 100, fp = q % 100;
    k += snprintf(tmp + k, sizeof tmp - (size_t)k, "%lld", ip);
    if (fp) {
        tmp[k++] = '.';
        tmp[k++] = (char)('0' + fp / 10);
        if (fp % 10) tmp[k++] = (char)('0' + fp % 10);
    }
    if (k == 2 && tmp[0] == '-' && tmp[1] == '0') { /* "-0" */
        tmp[0] = '0';
        k = 1;
    }
    sb_put(b, tmp, (size_t)k);
}

/* a colour as #rrggbb, each channel rounded and clamped */
void put_hex(sbuf *b, const double *c) {
    int v[3];
    for (int k = 0; k < 3; k++) {
        double x = floor(c[k] + 0.5);
        v[k] = x < 0 ? 0 : x > 255 ? 255 : (int)x;
    }
    sb_printf(b, "#%02x%02x%02x", v[0], v[1], v[2]);
}

void pv_push(ptv *v, double x, double y) {
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 256;
        v->p = realloc(v->p, sizeof(pt) * (size_t)v->cap);
    }
    v->p[v->n].x = x;
    v->p[v->n++].y = y;
}

void bv_push(bezv *v, const pt *p, int line) {
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 64;
        v->b = realloc(v->b, sizeof(bez) * (size_t)v->cap);
    }
    for (int i = 0; i < 4; i++) v->b[v->n].p[i] = p[i];
    v->b[v->n++].line = line;
}


pt bez_at(const pt *b, double t) {
    double s = 1 - t;
    double b0 = s * s * s, b1 = 3 * t * s * s, b2 = 3 * t * t * s, b3 = t * t * t;
    return P(b[0].x * b0 + b[1].x * b1 + b[2].x * b2 + b[3].x * b3, b[0].y * b0 + b[1].y * b1 + b[2].y * b2 + b[3].y * b3);
}

static void gen_bezier(const pt *d, int first, int last, const double *u, pt t1, pt t2, pt *bz) {
    int n = last - first + 1;
    double c00 = 0, c01 = 0, c11 = 0, x0 = 0, x1 = 0;
    pt p0 = d[first], p3 = d[last];
    for (int i = 0; i < n; i++) {
        double t = u[i], s = 1 - t;
        double b0 = s * s * s, b1 = 3 * t * s * s, b2 = 3 * t * t * s, b3 = t * t * t;
        pt a0 = pmul(t1, b1), a1 = pmul(t2, b2);
        c00 += pdot(a0, a0);
        c01 += pdot(a0, a1);
        c11 += pdot(a1, a1);
        pt tmp = psub(d[first + i], padd(pmul(p0, b0 + b1), pmul(p3, b2 + b3)));
        x0 += pdot(a0, tmp);
        x1 += pdot(a1, tmp);
    }
    double det = c00 * c11 - c01 * c01;
    double al = det != 0 ? (x0 * c11 - x1 * c01) / det : 0, ar = det != 0 ? (c00 * x1 - c01 * x0) / det : 0;
    double seg = plen(psub(p3, p0)), eps = 1e-6 * seg;
    /* handles that reach so far along the chord that the curve goes back along it in the middle
     * (a hook where the line doubles back, or a loop) are no fit, as handles that point backward
     * are none: then the shorter handles below, and the span is split if they miss. The curve's
     * way along the chord moves as the quadratic with Bernstein coefficients a1, seg - a1 - a2,
     * a2 (a1, a2: how far the handles reach along it), which goes below zero when the middle one
     * is negative and its square exceeds a1 * a2 */
    double a1 = seg > 0 ? al * pdot(t1, psub(p3, p0)) / seg : 0, a2 = seg > 0 ? -ar * pdot(t2, psub(p3, p0)) / seg : 0, m = a1 + a2 - seg;
    int back = a1 > 0 && a2 > 0 && m > 0 && m * m > a1 * a2;
    if (al < eps || ar < eps || al > 2 * seg + 1 || ar > 2 * seg + 1 || back) al = ar = seg / 3;
    bz[0] = p0;
    bz[1] = padd(p0, pmul(t1, al));
    bz[2] = padd(p3, pmul(t2, ar));
    bz[3] = p3;
}

static double max_err(const pt *d, int first, int last, const pt *bz, const double *u, int *split) {
    double mx = 0;
    int n = last - first + 1;
    *split = first + n / 2;
    for (int i = 1; i < n - 1; i++) {
        pt q = bez_at(bz, u[i]);
        pt e = psub(q, d[first + i]);
        double dd = pdot(e, e);
        if (dd > mx) mx = dd, *split = first + i;
    }
    return mx;
}

static void reparam(const pt *d, int first, int last, double *u, const pt *bz) {
    int n = last - first + 1;
    pt q1[3], q2[2];
    for (int i = 0; i < 3; i++) q1[i] = pmul(psub(bz[i + 1], bz[i]), 3);
    for (int i = 0; i < 2; i++) q2[i] = pmul(psub(q1[i + 1], q1[i]), 2);
    for (int i = 0; i < n; i++) {
        double t = u[i], s = 1 - t;
        pt q = bez_at(bz, t);
        pt qd = P(q1[0].x * s * s + q1[1].x * 2 * s * t + q1[2].x * t * t, q1[0].y * s * s + q1[1].y * 2 * s * t + q1[2].y * t * t);
        pt qdd = P(q2[0].x * s + q2[1].x * t, q2[0].y * s + q2[1].y * t);
        pt e = psub(q, d[first + i]);
        double num = pdot(e, qd), den = pdot(qd, qd) + pdot(e, qdd);
        if (den != 0) {
            double nt = t - num / den;
            u[i] = nt < 0 ? 0 : nt > 1 ? 1 : nt;
        }
    }
}

static pt tangent_at(const pt *d, int first, int last, int i, int dir) {
    /* a tangent from up to three points along, pointing toward increasing (dir 1) or
     * decreasing (dir -1) index, kept inside [first, last] */
    int k = 3;
    if (dir > 0) {
        if (i + k > last) k = last - i;
        return pnorm(psub(d[i + k], d[i]));
    }
    if (i - k < first) k = i - first;
    return pnorm(psub(d[i - k], d[i]));
}

static void fit_cubic(const pt *d, int first, int last, pt t1, pt t2, double err2, bezv *out, double *u, int depth) {
    int n = last - first + 1;
    if (n <= 2 || depth > 40) {
        double dist = plen(psub(d[last], d[first])) / 3;
        pt bz[4] = {d[first], padd(d[first], pmul(t1, dist)), padd(d[last], pmul(t2, dist)), d[last]};
        bv_push(out, bz, 0);
        return;
    }
    u[0] = 0;
    for (int i = 1; i < n; i++) u[i] = u[i - 1] + plen(psub(d[first + i], d[first + i - 1]));
    double tot = u[n - 1];
    for (int i = 1; i < n; i++) u[i] = tot > 0 ? u[i] / tot : (double)i / (n - 1);
    pt bz[4];
    gen_bezier(d, first, last, u, t1, t2, bz);
    int split;
    double e = max_err(d, first, last, bz, u, &split);
    if (e < err2) {
        bv_push(out, bz, 0);
        return;
    }
    if (e < err2 * 16) {
        for (int it = 0; it < 6; it++) {
            reparam(d, first, last, u, bz);
            gen_bezier(d, first, last, u, t1, t2, bz);
            e = max_err(d, first, last, bz, u, &split);
            if (e < err2) {
                bv_push(out, bz, 0);
                return;
            }
        }
    }
    if (split <= first) split = first + 1;
    if (split >= last) split = last - 1;
    int k = 2;
    if (split - k < first) k = split - first;
    if (split + k > last) k = last - split;
    pt tc = pnorm(psub(d[split - k], d[split + k]));
    if (plen(tc) == 0) tc = pnorm(psub(d[split - 1], d[split + 1]));
    fit_cubic(d, first, split, t1, tc, err2, out, u, depth + 1);
    fit_cubic(d, split, last, pmul(tc, -1), t2, err2, out, u, depth + 1);
}

/* Beziers through a closed or open run of points. Pinned points (pin != 0) stay put and end
 * the spans; the free ones get corners where the run turns more than about 63 degrees at a
 * three-step scale, binomial smoothing between pins, and Schneider fits within tol pixels.
 * Nearly straight curves become lines. An open run pins its two ends. */
void fit_points(const pt *q, uint8_t *pin, int nq, int closed, int passes, double tol, bezv *out) {
    out->n = 0;
    if (nq < 2) return;
    if (!closed) pin[0] = pin[nq - 1] = 1;
    pt *s = malloc(sizeof(pt) * (size_t)nq), *t = malloc(sizeof(pt) * (size_t)nq);
    int k = nq >= 24 ? 3 : nq >= 12 ? 2 : 1;
    double *cs = malloc(sizeof(double) * (size_t)nq);
    for (int i = 0; i < nq; i++) {
        cs[i] = 1;
        if (!closed && (i - k < 0 || i + k >= nq)) continue;
        pt a = psub(q[i], q[(i - k + nq) % nq]), b = psub(q[(i + k) % nq], q[i]);
        double la = plen(a), lb = plen(b);
        if (la > 0 && lb > 0) cs[i] = pdot(a, b) / (la * lb);
    }
    for (int i = 0; i < nq; i++) {
        if (pin[i] || cs[i] > 0.45) continue; /* turns more than about 63 degrees */
        int best = 1;
        for (int j = -k; j <= k && best; j++) {
            int r = i + j;
            if (closed) r = (r + nq) % nq;
            else if (r < 0 || r >= nq) continue;
            if (j && (cs[r] < cs[i] || (cs[r] == cs[i] && r < i))) best = 0;
        }
        if (best) pin[i] = 2;
    }
    memcpy(s, q, sizeof(pt) * (size_t)nq);
    for (int it = 0; it < passes; it++) {
        for (int i = 0; i < nq; i++) {
            if (pin[i]) {
                t[i] = s[i];
                continue;
            }
            pt a = s[(i - 1 + nq) % nq], b = s[(i + 1) % nq];
            t[i] = P(s[i].x * 0.5 + (a.x + b.x) * 0.25, s[i].y * 0.5 + (a.y + b.y) * 0.25);
        }
        memcpy(s, t, sizeof(pt) * (size_t)nq);
    }
    int first_c = -1;
    for (int i = 0; i < nq && first_c < 0; i++)
        if (pin[i]) first_c = i;
    double err2 = tol * tol;
    double *u = malloc(sizeof(double) * (size_t)(nq + 2));
    pt *d = malloc(sizeof(pt) * (size_t)(nq + 2));
    if (first_c < 0) {
        /* a closed smooth loop */
        for (int i = 0; i < nq; i++) d[i] = s[i];
        d[nq] = s[0];
        pt t1 = pnorm(psub(s[1 % nq], s[nq - 1]));
        fit_cubic(d, 0, nq, t1, pmul(t1, -1), err2, out, u, 0);
    } else {
        int i = first_c;
        do {
            int dn = 0, j = (i + 1) % nq;
            d[dn++] = s[i];
            while (!pin[j]) {
                d[dn++] = s[j];
                j = (j + 1) % nq;
            }
            d[dn++] = s[j];
            if (dn == 2) {
                pt bz[4] = {d[0], d[0], d[1], d[1]};
                bv_push(out, bz, 1);
            } else {
                pt t1 = tangent_at(d, 0, dn - 1, 0, 1), t2 = tangent_at(d, 0, dn - 1, dn - 1, -1);
                fit_cubic(d, 0, dn - 1, t1, t2, err2, out, u, 0);
            }
            i = j;
        } while (i != first_c && (closed || i != nq - 1));
    }
    for (int b = 0; b < out->n; b++) {
        bez *z = &out->b[b];
        if (z->line) continue;
        pt c = psub(z->p[3], z->p[0]);
        double l = plen(c);
        if (l < 1e-9) continue;
        double d1 = fabs((z->p[1].x - z->p[0].x) * c.y - (z->p[1].y - z->p[0].y) * c.x) / l;
        double d2 = fabs((z->p[2].x - z->p[0].x) * c.y - (z->p[2].y - z->p[0].y) * c.x) / l;
        double t1 = pdot(psub(z->p[1], z->p[0]), c) / (l * l), t2 = pdot(psub(z->p[2], z->p[0]), c) / (l * l);
        if (d1 < 0.08 && d2 < 0.08 && t1 >= 0 && t1 <= 1 && t2 >= 0 && t2 <= 1) z->line = 1;
    }
    free(s), free(t), free(cs), free(u), free(d);
}
