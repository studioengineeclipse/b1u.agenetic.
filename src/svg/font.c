/*
 * B1U fonts: sfnt files read from scratch (see font.h).
 *
 * Every read goes through bounds-checked accessors, so a damaged or hostile file yields
 * zeros, never a read outside its bytes. Outlines: TrueType quadratic contours (with the
 * implied on-curve midpoints) become cubics; CFF Type 2 charstrings run on a small
 * interpreter (subroutines, hint masks, flex), CID-keyed fonts included. The font
 * directories are scanned once, in sorted order, so the same files give the same choice.
 */
#include "font.h"

#include <dirent.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

/* ------------------------------------------------------------------ bytes */

typedef struct {
    const uint8_t *d;
    uint64_t n;
} blob;

static unsigned u8at(const blob *b, uint64_t o) { return o < b->n ? b->d[o] : 0; }
static unsigned u16at(const blob *b, uint64_t o) { return o + 2 <= b->n ? (unsigned)(b->d[o] << 8 | b->d[o + 1]) : 0; }
static int s16at(const blob *b, uint64_t o) { return (int16_t)u16at(b, o); }
static uint32_t u32at(const blob *b, uint64_t o) {
    return o + 4 <= b->n ? (uint32_t)b->d[o] << 24 | (uint32_t)b->d[o + 1] << 16 | (uint32_t)b->d[o + 2] << 8 | b->d[o + 3] : 0;
}
static float f2dot14(const blob *b, uint64_t o) { return (float)s16at(b, o) / 16384.0f; }

static int find_table(const blob *b, uint64_t dir, const char *tag, uint64_t *off, uint64_t *len) {
    unsigned nt = u16at(b, dir + 4);
    for (unsigned i = 0; i < nt; i++) {
        uint64_t r = dir + 12 + 16ull * i;
        if (r + 16 > b->n) break;
        if (!memcmp(b->d + r, tag, 4)) {
            uint64_t o = u32at(b, r + 8), l = u32at(b, r + 12);
            if (o + l > b->n) l = o < b->n ? b->n - o : 0;
            *off = o;
            *len = l;
            return l > 0;
        }
    }
    return 0;
}

static void mat_mul6(const float a[6], const float b[6], float r[6]) { /* a, then b */
    float t[6];
    t[0] = b[0] * a[0] + b[2] * a[1];
    t[1] = b[1] * a[0] + b[3] * a[1];
    t[2] = b[0] * a[2] + b[2] * a[3];
    t[3] = b[1] * a[2] + b[3] * a[3];
    t[4] = b[0] * a[4] + b[2] * a[5] + b[4];
    t[5] = b[1] * a[4] + b[3] * a[5] + b[5];
    memcpy(r, t, sizeof t);
}

/* ------------------------------------------------------------------ faces */

typedef struct {
    uint32_t count, offsize;
    uint64_t offs, data; /* the offset array; the byte before the first object */
} cffidx;

struct b1u_face {
    blob b;  /* the whole file */
    blob cb; /* the CFF table */
    char family[64];
    uint64_t dir, head, hhea, hmtx, maxp, loca, glyf, cmap, kern, gpos, gsub, os2, post;
    uint64_t hmtx_len, loca_len, glyf_len, kern_len;
    int upem, loca_long, nglyph, nhm, is_cff;
    uint64_t cmap_sub;
    int cmap_fmt, cmap_sym;
    /* CFF */
    cffidx cs, gsubr;
    int gbias, nfd;
    cffidx *lsubr;
    int *lbias;
    uint64_t fdsel;
    float cff_scale;
    /* layout lookups: PairPos and LigatureSubst subtables, in lookup order */
    uint64_t *kst;
    int *klook, nkst;
    uint64_t *lst;
    int *llook, nlst;
    b1u_face_info info;
};

/* ------------------------------------------------------------------ cmap */

static void cmap_init(b1u_face *f) {
    const blob *b = &f->b;
    unsigned n = u16at(b, f->cmap + 2);
    int best = 0;
    for (unsigned i = 0; i < n && i < 256; i++) {
        uint64_t r = f->cmap + 4 + 8ull * i;
        unsigned pl = u16at(b, r), en = u16at(b, r + 2);
        uint64_t sub = f->cmap + u32at(b, r + 4);
        unsigned fmt = u16at(b, sub);
        int sc = 0;
        if (fmt == 12 && ((pl == 3 && en == 10) || pl == 0)) sc = 6;
        else if (fmt == 4 && ((pl == 3 && en == 1) || pl == 0)) sc = 4;
        else if (fmt == 4 && pl == 3 && en == 0) sc = 2;
        else if ((fmt == 0 || fmt == 6) && pl == 1 && en == 0) sc = 1;
        else if (fmt == 6 && pl == 3 && en == 1) sc = 3;
        if (sc > best) {
            best = sc;
            f->cmap_sub = sub;
            f->cmap_fmt = (int)fmt;
            f->cmap_sym = pl == 3 && en == 0;
        }
    }
    if (!best) f->cmap_fmt = -1;
}

static int cmap_raw(const b1u_face *f, uint32_t cp) {
    const blob *b = &f->b;
    uint64_t s = f->cmap_sub;
    switch (f->cmap_fmt) {
    case 0:
        return cp < 256 ? (int)u8at(b, s + 6 + cp) : 0;
    case 6: {
        unsigned first = u16at(b, s + 6), cnt = u16at(b, s + 8);
        return cp >= first && cp < first + cnt ? (int)u16at(b, s + 10 + 2ull * (cp - first)) : 0;
    }
    case 4: {
        if (cp > 0xFFFF) return 0;
        unsigned segx2 = u16at(b, s + 6), nseg = segx2 / 2;
        uint64_t ends = s + 14, starts = ends + segx2 + 2, deltas = starts + segx2, ros = deltas + segx2;
        unsigned lo = 0, hi = nseg;
        while (lo < hi) { /* the first segment ending at or after cp */
            unsigned mid = (lo + hi) / 2;
            if (u16at(b, ends + 2ull * mid) < cp) lo = mid + 1;
            else hi = mid;
        }
        if (lo >= nseg) return 0;
        unsigned st = u16at(b, starts + 2ull * lo);
        if (st > cp) return 0;
        unsigned delta = u16at(b, deltas + 2ull * lo), ro = u16at(b, ros + 2ull * lo);
        if (!ro) return (int)((cp + delta) & 0xFFFF);
        unsigned g = u16at(b, ros + 2ull * lo + ro + 2ull * (cp - st));
        return g ? (int)((g + delta) & 0xFFFF) : 0;
    }
    case 12: {
        uint32_t ng = u32at(b, s + 12), lo = 0, hi = ng;
        if (ng > (b->n - (s < b->n ? s : b->n)) / 12) return 0;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            uint64_t g = s + 16 + 12ull * mid;
            if (u32at(b, g + 4) < cp) lo = mid + 1;
            else hi = mid;
        }
        if (lo >= ng) return 0;
        uint64_t g = s + 16 + 12ull * lo;
        uint32_t st = u32at(b, g);
        if (st > cp) return 0;
        return (int)(u32at(b, g + 8) + (cp - st));
    }
    }
    return 0;
}

int b1u_face_glyph(const b1u_face *f, uint32_t cp) {
    if (!f) return 0;
    int g = cmap_raw(f, cp);
    if (!g && f->cmap_sym && cp < 0x100) g = cmap_raw(f, cp | 0xF000);
    return g > 0 && g < f->nglyph ? g : 0;
}

float b1u_face_advance(const b1u_face *f, int gid) {
    if (!f || f->nhm <= 0) return 0;
    int i = gid < f->nhm ? gid : f->nhm - 1;
    return (float)u16at(&f->b, f->hmtx + 4ull * (unsigned)i);
}

/* ------------------------------------------------------------------ TrueType outlines */

typedef struct {
    const b1u_pathsink *k;
    float cx, cy;
} pen;

static void tt_quad(pen *P, float qx, float qy, float x, float y) {
    P->k->cubic(P->k->ctx, P->cx + (qx - P->cx) * (2.0f / 3.0f), P->cy + (qy - P->cy) * (2.0f / 3.0f), x + (qx - x) * (2.0f / 3.0f),
                y + (qy - y) * (2.0f / 3.0f), x, y);
    P->cx = x;
    P->cy = y;
}

static int glyf_draw(const b1u_face *f, int gid, const float m[6], const b1u_pathsink *k, int depth);

static int glyf_simple(const b1u_face *f, uint64_t g, int nc, const float m[6], const b1u_pathsink *k) {
    const blob *b = &f->b;
    uint64_t ends = g + 10, p = ends + 2ull * (unsigned)nc;
    unsigned npts = u16at(b, ends + 2ull * (unsigned)(nc - 1)) + 1;
    p += 2 + u16at(b, p); /* past the instructions */
    if (p >= b->n) return -1;
    uint8_t *fl = malloc(npts);
    float *xy = malloc(sizeof(float) * 2 * npts);
    if (!fl || !xy) {
        free(fl);
        free(xy);
        return -1;
    }
    for (unsigned i = 0; i < npts;) {
        unsigned c = u8at(b, p++);
        fl[i++] = (uint8_t)c;
        if (c & 8) {
            unsigned rep = u8at(b, p++);
            while (rep-- && i < npts) fl[i++] = (uint8_t)c;
        }
    }
    for (int axis = 0; axis < 2; axis++) {
        int v = 0;
        unsigned sh = axis ? 4 : 2, same = axis ? 32 : 16;
        for (unsigned i = 0; i < npts; i++) {
            if (fl[i] & sh) {
                int d = (int)u8at(b, p++);
                v += (fl[i] & same) ? d : -d;
            } else if (!(fl[i] & same)) {
                v += s16at(b, p);
                p += 2;
            }
            xy[2 * i + axis] = (float)v;
        }
    }
    for (unsigned i = 0; i < npts; i++) { /* into the caller's space */
        float x = xy[2 * i], y = xy[2 * i + 1];
        xy[2 * i] = m[0] * x + m[2] * y + m[4];
        xy[2 * i + 1] = m[1] * x + m[3] * y + m[5];
    }
    pen P = {k, 0, 0};
    unsigned s = 0;
    for (int c = 0; c < nc; c++) {
        unsigned e = u16at(b, ends + 2ull * (unsigned)c);
        if (e >= npts || e < s) break;
        unsigned n = e - s + 1;
        if (n < 2) {
            s = e + 1;
            continue;
        }
        int fo = -1;
        for (unsigned i = 0; i < n; i++)
            if (fl[s + i] & 1) {
                fo = (int)i;
                break;
            }
        float sx, sy;
        unsigned first;
        if (fo >= 0) {
            sx = xy[2 * (s + fo)];
            sy = xy[2 * (s + fo) + 1];
            first = (unsigned)fo + 1;
        } else { /* every point off the curve: start between the first two */
            sx = (xy[2 * s] + xy[2 * s + 2]) * 0.5f;
            sy = (xy[2 * s + 1] + xy[2 * s + 3]) * 0.5f;
            first = 1;
        }
        k->move(k->ctx, sx, sy);
        P.cx = sx;
        P.cy = sy;
        int haveq = 0;
        float qx = 0, qy = 0;
        /* the points after the start, around to it again */
        unsigned count = fo >= 0 ? n : n + 1;
        for (unsigned j = 0; j < count; j++) {
            float x, y;
            int on;
            if (j == count - 1) {
                x = sx;
                y = sy;
                on = 1;
            } else {
                unsigned i = s + (first + j) % n;
                x = xy[2 * i];
                y = xy[2 * i + 1];
                on = fl[i] & 1;
            }
            if (on) {
                if (haveq) tt_quad(&P, qx, qy, x, y);
                else {
                    k->line(k->ctx, x, y);
                    P.cx = x;
                    P.cy = y;
                }
                haveq = 0;
            } else {
                if (haveq) tt_quad(&P, qx, qy, (qx + x) * 0.5f, (qy + y) * 0.5f);
                qx = x;
                qy = y;
                haveq = 1;
            }
        }
        k->close(k->ctx);
        s = e + 1;
    }
    free(fl);
    free(xy);
    return 0;
}

static int glyf_draw(const b1u_face *f, int gid, const float m[6], const b1u_pathsink *k, int depth) {
    const blob *b = &f->b;
    if (depth > 8 || gid < 0 || gid >= f->nglyph) return -1;
    uint64_t a, z;
    if (f->loca_long) {
        a = u32at(b, f->loca + 4ull * (unsigned)gid);
        z = u32at(b, f->loca + 4ull * (unsigned)gid + 4);
    } else {
        a = 2ull * u16at(b, f->loca + 2ull * (unsigned)gid);
        z = 2ull * u16at(b, f->loca + 2ull * (unsigned)gid + 2);
    }
    if (z <= a) return 0; /* no outline (a space) */
    if (z > f->glyf_len) return -1;
    uint64_t g = f->glyf + a;
    int nc = s16at(b, g);
    if (nc > 0) return glyf_simple(f, g, nc, m, k);
    if (nc == 0) return 0;
    uint64_t p = g + 10, end = f->glyf + z;
    unsigned flags;
    int parts = 0;
    do {
        if (p + 4 > end || ++parts > 256) return -1;
        flags = u16at(b, p);
        int cg = (int)u16at(b, p + 2);
        p += 4;
        float dx = 0, dy = 0;
        if (flags & 1) {
            if (flags & 2) {
                dx = (float)s16at(b, p);
                dy = (float)s16at(b, p + 2);
            }
            p += 4;
        } else {
            if (flags & 2) {
                dx = (float)(int8_t)u8at(b, p);
                dy = (float)(int8_t)u8at(b, p + 1);
            }
            p += 2;
        }
        float cm[6] = {1, 0, 0, 1, 0, 0};
        if (flags & 8) {
            cm[0] = cm[3] = f2dot14(b, p);
            p += 2;
        } else if (flags & 0x40) {
            cm[0] = f2dot14(b, p);
            cm[3] = f2dot14(b, p + 2);
            p += 4;
        } else if (flags & 0x80) {
            cm[0] = f2dot14(b, p);
            cm[1] = f2dot14(b, p + 2);
            cm[2] = f2dot14(b, p + 4);
            cm[3] = f2dot14(b, p + 6);
            p += 8;
        }
        if (flags & 0x800) { /* the offset is scaled too */
            cm[4] = cm[0] * dx + cm[2] * dy;
            cm[5] = cm[1] * dx + cm[3] * dy;
        } else {
            cm[4] = dx;
            cm[5] = dy;
        }
        float r[6];
        mat_mul6(cm, m, r);
        glyf_draw(f, cg, r, k, depth + 1);
    } while (flags & 0x20);
    return 0;
}

/* ------------------------------------------------------------------ CFF */

static uint32_t idx_off(const blob *b, const cffidx *ix, uint32_t i) {
    uint64_t p = ix->offs + (uint64_t)i * ix->offsize;
    uint32_t v = 0;
    for (unsigned k = 0; k < ix->offsize; k++) v = v << 8 | u8at(b, p + k);
    return v;
}

static uint64_t idx_read(const blob *b, uint64_t at, cffidx *ix) {
    memset(ix, 0, sizeof *ix);
    ix->count = u16at(b, at);
    if (!ix->count) return at + 2;
    ix->offsize = u8at(b, at + 2);
    if (ix->offsize < 1 || ix->offsize > 4 || at + 3 > b->n) {
        ix->count = 0;
        return b->n;
    }
    ix->offs = at + 3;
    ix->data = ix->offs + (uint64_t)(ix->count + 1) * ix->offsize - 1;
    return ix->data + idx_off(b, ix, ix->count);
}

static int idx_get(const blob *b, const cffidx *ix, uint32_t i, uint64_t *s, uint64_t *e) {
    if (i >= ix->count) return 0;
    uint32_t a = idx_off(b, ix, i), z = idx_off(b, ix, i + 1);
    if (a < 1 || z < a) return 0;
    *s = ix->data + a;
    *e = ix->data + z;
    return *e <= b->n;
}

static int subr_bias(uint32_t n) { return n < 1240 ? 107 : n < 33900 ? 1131 : 32768; }

static uint64_t dpos(double v) { return v >= 0 && v < 4e9 ? (uint64_t)v : (uint64_t)1 << 40; }

/* the operands of operator op (12 x is 1200 + x) in the DICT from s to e: their count, -1 if absent */
static int dict_get(const blob *b, uint64_t s, uint64_t e, int op, double *out, int max) {
    double st[48];
    int n = 0;
    while (s < e && s < b->n) {
        unsigned b0 = u8at(b, s);
        double v;
        if (b0 <= 21) {
            int o = (int)b0;
            s++;
            if (b0 == 12) o = 1200 + (int)u8at(b, s++);
            if (o == op) {
                for (int i = 0; i < n && i < max; i++) out[i] = st[i];
                return n;
            }
            n = 0;
            continue;
        }
        if (b0 == 28) {
            v = (int16_t)u16at(b, s + 1);
            s += 3;
        } else if (b0 == 29) {
            v = (int32_t)u32at(b, s + 1);
            s += 5;
        } else if (b0 == 30) { /* a real, in nibbles */
            char buf[40];
            int k = 0, done = 0;
            s++;
            while (!done && s < e) {
                unsigned by = u8at(b, s++);
                for (int h = 0; h < 2 && !done; h++) {
                    unsigned nb = h ? by & 15 : by >> 4;
                    if (k > 32) continue;
                    if (nb <= 9) buf[k++] = (char)('0' + nb);
                    else if (nb == 10) buf[k++] = '.';
                    else if (nb == 11) buf[k++] = 'E';
                    else if (nb == 12) {
                        buf[k++] = 'E';
                        buf[k++] = '-';
                    } else if (nb == 14) buf[k++] = '-';
                    else if (nb == 15) done = 1;
                }
            }
            buf[k] = 0;
            v = strtod(buf, NULL);
        } else if (b0 >= 32 && b0 <= 246) {
            v = (int)b0 - 139;
            s++;
        } else if (b0 >= 247 && b0 <= 250) {
            v = ((int)b0 - 247) * 256 + (int)u8at(b, s + 1) + 108;
            s += 2;
        } else if (b0 >= 251 && b0 <= 254) {
            v = -((int)b0 - 251) * 256 - (int)u8at(b, s + 1) - 108;
            s += 2;
        } else {
            s++;
            continue;
        }
        if (n < 48) st[n++] = v;
    }
    return -1;
}

static void private_subrs(const blob *b, uint64_t ds, uint64_t de, cffidx *out, int *bias) {
    double v[2], sv[1];
    memset(out, 0, sizeof *out);
    if (dict_get(b, ds, de, 18, v, 2) == 2) {
        uint64_t ps = dpos(v[1]), pe = ps + dpos(v[0]);
        if (dict_get(b, ps, pe, 19, sv, 1) == 1) idx_read(b, ps + dpos(sv[0]), out);
    }
    *bias = subr_bias(out->count);
}

static int cff_init(b1u_face *f) {
    const blob *b = &f->cb;
    cffidx names, top, strs;
    uint64_t p = idx_read(b, u8at(b, 2), &names);
    p = idx_read(b, p, &top);
    p = idx_read(b, p, &strs);
    idx_read(b, p, &f->gsubr);
    f->gbias = subr_bias(f->gsubr.count);
    uint64_t ts, te;
    if (!idx_get(b, &top, 0, &ts, &te)) return -1;
    double v[6];
    if (dict_get(b, ts, te, 17, v, 1) != 1) return -1;
    idx_read(b, dpos(v[0]), &f->cs);
    if (!f->cs.count) return -1;
    f->cff_scale = 1;
    if (dict_get(b, ts, te, 1207, v, 6) == 6 && v[0] > 0 && v[0] < 1) f->cff_scale = (float)(v[0] * f->upem);
    if (dict_get(b, ts, te, 1230, v, 3) >= 0) { /* CID-keyed: a Private DICT per font DICT */
        double fa[1], fs[1];
        if (dict_get(b, ts, te, 1236, fa, 1) != 1 || dict_get(b, ts, te, 1237, fs, 1) != 1) return -1;
        cffidx fda;
        idx_read(b, dpos(fa[0]), &fda);
        f->nfd = fda.count > 256 ? 256 : (int)fda.count;
        f->fdsel = dpos(fs[0]);
    } else
        f->nfd = 1;
    if (f->nfd < 1) return -1;
    f->lsubr = calloc((size_t)f->nfd, sizeof(cffidx));
    f->lbias = calloc((size_t)f->nfd, sizeof(int));
    if (!f->lsubr || !f->lbias) return -1;
    if (f->fdsel) {
        cffidx fda;
        double fa[1];
        dict_get(b, ts, te, 1236, fa, 1);
        idx_read(b, dpos(fa[0]), &fda);
        for (int i = 0; i < f->nfd; i++) {
            uint64_t s, e;
            if (idx_get(b, &fda, (uint32_t)i, &s, &e)) private_subrs(b, s, e, &f->lsubr[i], &f->lbias[i]);
        }
    } else
        private_subrs(b, ts, te, &f->lsubr[0], &f->lbias[0]);
    return 0;
}

static int fd_of(const b1u_face *f, int gid) {
    if (f->nfd <= 1 || !f->fdsel) return 0;
    const blob *b = &f->cb;
    unsigned fmt = u8at(b, f->fdsel), fd = 0;
    if (fmt == 0) fd = u8at(b, f->fdsel + 1 + (unsigned)gid);
    else if (fmt == 3) {
        unsigned nr = u16at(b, f->fdsel + 1), lo = 0, hi = nr;
        while (lo < hi) { /* the last range starting at or before gid */
            unsigned mid = (lo + hi) / 2;
            if (u16at(b, f->fdsel + 3 + 3ull * mid) <= (unsigned)gid) lo = mid + 1;
            else hi = mid;
        }
        if (lo > 0) fd = u8at(b, f->fdsel + 3 + 3ull * (lo - 1) + 2);
    }
    return (int)fd < f->nfd ? (int)fd : 0;
}

typedef struct {
    const b1u_face *f;
    const b1u_pathsink *k;
    float sc, x, y;
    int open, nstems, have_width, done, ops;
    float st[48];
    int sp;
    const cffidx *lsub;
    int lbias;
} t2;

static void t2_move(t2 *c, float dx, float dy) {
    if (c->open) c->k->close(c->k->ctx);
    c->x += dx;
    c->y += dy;
    c->k->move(c->k->ctx, c->x * c->sc, c->y * c->sc);
    c->open = 1;
}

static void t2_line(t2 *c, float dx, float dy) {
    if (!c->open) t2_move(c, 0, 0);
    c->x += dx;
    c->y += dy;
    c->k->line(c->k->ctx, c->x * c->sc, c->y * c->sc);
}

static void t2_curve(t2 *c, float a, float b, float d, float e, float g, float h) {
    if (!c->open) t2_move(c, 0, 0);
    float x1 = c->x + a, y1 = c->y + b, x2 = x1 + d, y2 = y1 + e;
    c->x = x2 + g;
    c->y = y2 + h;
    c->k->cubic(c->k->ctx, x1 * c->sc, y1 * c->sc, x2 * c->sc, y2 * c->sc, c->x * c->sc, c->y * c->sc);
}

static void t2_width(t2 *c, int extra) {
    if (!c->have_width && extra) {
        memmove(c->st, c->st + 1, sizeof(float) * (size_t)(c->sp - 1));
        c->sp--;
    }
    c->have_width = 1;
}

static int t2_run(t2 *c, uint64_t s, uint64_t e, int depth) {
    const blob *b = &c->f->cb;
    if (depth > 10) return -1;
    float *st = c->st;
    while (s < e && !c->done) {
        if (++c->ops > 200000) return -1;
        unsigned b0 = u8at(b, s++);
        if (b0 >= 32 || b0 == 28) {
            float v;
            if (b0 == 28) {
                v = (float)(int16_t)u16at(b, s);
                s += 2;
            } else if (b0 <= 246) v = (float)((int)b0 - 139);
            else if (b0 <= 250) v = (float)(((int)b0 - 247) * 256 + (int)u8at(b, s++) + 108);
            else if (b0 <= 254) v = (float)(-((int)b0 - 251) * 256 - (int)u8at(b, s++) - 108);
            else {
                v = (float)(int32_t)u32at(b, s) / 65536.0f;
                s += 4;
            }
            if (c->sp < 48) st[c->sp++] = v;
            continue;
        }
        int i = 0, sp = c->sp;
        switch (b0) {
        case 1: case 3: case 18: case 23: /* stems */
            t2_width(c, sp & 1);
            c->nstems += c->sp / 2;
            break;
        case 19: case 20: /* hintmask, cntrmask: implied vstems, then the mask bytes */
            t2_width(c, sp & 1);
            c->nstems += c->sp / 2;
            s += (uint64_t)(c->nstems + 7) / 8;
            break;
        case 21:
            t2_width(c, sp > 2);
            if (c->sp >= 2) t2_move(c, st[c->sp - 2], st[c->sp - 1]);
            break;
        case 22:
            t2_width(c, sp > 1);
            if (c->sp >= 1) t2_move(c, st[c->sp - 1], 0);
            break;
        case 4:
            t2_width(c, sp > 1);
            if (c->sp >= 1) t2_move(c, 0, st[c->sp - 1]);
            break;
        case 5:
            for (; i + 1 < sp; i += 2) t2_line(c, st[i], st[i + 1]);
            break;
        case 6: case 7: {
            int h = b0 == 6;
            for (; i < sp; i++, h = !h) t2_line(c, h ? st[i] : 0, h ? 0 : st[i]);
            break;
        }
        case 8:
            for (; i + 5 < sp; i += 6) t2_curve(c, st[i], st[i + 1], st[i + 2], st[i + 3], st[i + 4], st[i + 5]);
            break;
        case 24: /* rcurveline */
            for (; i + 5 < sp - 2; i += 6) t2_curve(c, st[i], st[i + 1], st[i + 2], st[i + 3], st[i + 4], st[i + 5]);
            if (i + 1 < sp) t2_line(c, st[i], st[i + 1]);
            break;
        case 25: /* rlinecurve */
            for (; i + 1 < sp - 6; i += 2) t2_line(c, st[i], st[i + 1]);
            if (i + 5 < sp) t2_curve(c, st[i], st[i + 1], st[i + 2], st[i + 3], st[i + 4], st[i + 5]);
            break;
        case 26: { /* vvcurveto */
            float d1 = 0;
            if (sp & 1) d1 = st[i++];
            for (; i + 3 < sp; i += 4, d1 = 0) t2_curve(c, d1, st[i], st[i + 1], st[i + 2], 0, st[i + 3]);
            break;
        }
        case 27: { /* hhcurveto */
            float d1 = 0;
            if (sp & 1) d1 = st[i++];
            for (; i + 3 < sp; i += 4, d1 = 0) t2_curve(c, st[i], d1, st[i + 1], st[i + 2], st[i + 3], 0);
            break;
        }
        case 30: case 31: { /* vhcurveto, hvcurveto */
            int h = b0 == 31;
            for (; i + 3 < sp; i += 4, h = !h) {
                float last = sp - i == 5 ? st[i + 4] : 0;
                if (h) t2_curve(c, st[i], 0, st[i + 1], st[i + 2], last, st[i + 3]);
                else t2_curve(c, 0, st[i], st[i + 1], st[i + 2], st[i + 3], last);
            }
            break;
        }
        case 10: case 29: { /* callsubr, callgsubr */
            if (sp < 1) return -1;
            const cffidx *ix = b0 == 10 ? c->lsub : &c->f->gsubr;
            int bias = b0 == 10 ? c->lbias : c->f->gbias;
            int n = (int)st[--c->sp] + bias;
            uint64_t ss, se;
            if (!ix || n < 0 || !idx_get(b, ix, (uint32_t)n, &ss, &se)) return -1;
            if (t2_run(c, ss, se, depth + 1)) return -1;
            continue; /* the stack carries on */
        }
        case 11:
            return 0;
        case 14:
            t2_width(c, sp == 1 || sp == 5);
            if (c->open) c->k->close(c->k->ctx);
            c->open = 0;
            c->done = 1;
            return 0;
        case 12: {
            unsigned b1 = u8at(b, s++);
            switch (b1) {
            case 35:
                if (sp >= 12) {
                    t2_curve(c, st[0], st[1], st[2], st[3], st[4], st[5]);
                    t2_curve(c, st[6], st[7], st[8], st[9], st[10], st[11]);
                }
                break;
            case 34:
                if (sp >= 7) {
                    t2_curve(c, st[0], 0, st[1], st[2], st[3], 0);
                    t2_curve(c, st[4], 0, st[5], -st[2], st[6], 0);
                }
                break;
            case 36:
                if (sp >= 9) {
                    t2_curve(c, st[0], st[1], st[2], st[3], st[4], 0);
                    t2_curve(c, st[5], 0, st[6], st[7], st[8], -(st[1] + st[3] + st[7]));
                }
                break;
            case 37:
                if (sp >= 11) {
                    float dx = st[0] + st[2] + st[4] + st[6] + st[8], dy = st[1] + st[3] + st[5] + st[7] + st[9];
                    float x6 = fabsf(dx) > fabsf(dy) ? st[10] : -dx, y6 = fabsf(dx) > fabsf(dy) ? -dy : st[10];
                    t2_curve(c, st[0], st[1], st[2], st[3], st[4], st[5]);
                    t2_curve(c, st[6], st[7], st[8], st[9], x6, y6);
                }
                break;
            case 9: if (sp >= 1) st[sp - 1] = fabsf(st[sp - 1]); continue;
            case 10: if (sp >= 2) { st[sp - 2] += st[sp - 1]; c->sp--; } continue;
            case 11: if (sp >= 2) { st[sp - 2] -= st[sp - 1]; c->sp--; } continue;
            case 12: if (sp >= 2) { st[sp - 2] = st[sp - 1] != 0 ? st[sp - 2] / st[sp - 1] : 0; c->sp--; } continue;
            case 14: if (sp >= 1) st[sp - 1] = -st[sp - 1]; continue;
            case 18: if (sp >= 1) c->sp--; continue;
            case 24: if (sp >= 2) { st[sp - 2] *= st[sp - 1]; c->sp--; } continue;
            case 26: if (sp >= 1) st[sp - 1] = sqrtf(fabsf(st[sp - 1])); continue;
            case 27: if (sp >= 1 && sp < 48) { st[sp] = st[sp - 1]; c->sp++; } continue;
            case 28: if (sp >= 2) { float t = st[sp - 1]; st[sp - 1] = st[sp - 2]; st[sp - 2] = t; } continue;
            default: break;
            }
            break;
        }
        default:
            break;
        }
        c->sp = 0;
    }
    return 0;
}

static int cff_draw(const b1u_face *f, int gid, const b1u_pathsink *k) {
    uint64_t s, e;
    if (!idx_get(&f->cb, &f->cs, (uint32_t)gid, &s, &e)) return -1;
    t2 c;
    memset(&c, 0, sizeof c);
    c.f = f;
    c.k = k;
    c.sc = f->cff_scale;
    int fd = fd_of(f, gid);
    c.lsub = &f->lsubr[fd];
    c.lbias = f->lbias[fd];
    int r = t2_run(&c, s, e, 0);
    if (c.open) k->close(k->ctx);
    return r;
}

int b1u_face_outline(const b1u_face *f, int gid, const b1u_pathsink *sink) {
    if (!f || gid < 0 || gid >= f->nglyph) return -1;
    if (f->is_cff) return cff_draw(f, gid, sink);
    static const float I[6] = {1, 0, 0, 1, 0, 0};
    return glyf_draw(f, gid, I, sink, 0);
}

/* ------------------------------------------------------------------ OpenType layout */

static int coverage(const blob *b, uint64_t c, int g) {
    unsigned fmt = u16at(b, c), n = u16at(b, c + 2), lo = 0, hi = n;
    if (fmt == 1) {
        while (lo < hi) {
            unsigned mid = (lo + hi) / 2, v = u16at(b, c + 4 + 2ull * mid);
            if (v == (unsigned)g) return (int)mid;
            if (v < (unsigned)g) lo = mid + 1;
            else hi = mid;
        }
    } else if (fmt == 2) {
        while (lo < hi) {
            unsigned mid = (lo + hi) / 2;
            uint64_t r = c + 4 + 6ull * mid;
            unsigned st = u16at(b, r), en = u16at(b, r + 2);
            if ((unsigned)g < st) hi = mid;
            else if ((unsigned)g > en) lo = mid + 1;
            else return (int)(u16at(b, r + 4) + (unsigned)g - st);
        }
    }
    return -1;
}

static unsigned classdef(const blob *b, uint64_t c, int g) {
    unsigned fmt = u16at(b, c);
    if (fmt == 1) {
        unsigned st = u16at(b, c + 2), n = u16at(b, c + 4);
        return (unsigned)g >= st && (unsigned)g < st + n ? u16at(b, c + 6 + 2ull * ((unsigned)g - st)) : 0;
    }
    if (fmt == 2) {
        unsigned n = u16at(b, c + 2), lo = 0, hi = n;
        while (lo < hi) {
            unsigned mid = (lo + hi) / 2;
            uint64_t r = c + 4 + 6ull * mid;
            unsigned st = u16at(b, r), en = u16at(b, r + 2);
            if ((unsigned)g < st) hi = mid;
            else if ((unsigned)g > en) lo = mid + 1;
            else return u16at(b, r + 4);
        }
    }
    return 0;
}

/* the subtables of lookups of the given type for features in the DFLT and latn scripts'
 * default language systems (any script's when neither exists), in lookup order */
static int layout_subtables(const blob *b, uint64_t t, const char *const *feats, int nf, unsigned type, unsigned ext, uint64_t **out, int **lk) {
    uint64_t sl = t + u16at(b, t + 4), fl = t + u16at(b, t + 6), ll = t + u16at(b, t + 8);
    unsigned ns = u16at(b, sl), nfeat = u16at(b, fl), nlk = u16at(b, ll);
    unsigned char *want = calloc(nlk ? nlk : 1, 1);
    if (!want) return 0;
    for (int pass = 0; pass < 2; pass++) {
        int any = 0;
        for (unsigned i = 0; i < ns; i++) {
            uint64_t r = sl + 2 + 6ull * i;
            if (r + 6 > b->n) break;
            int named = !memcmp(b->d + r, "DFLT", 4) || !memcmp(b->d + r, "latn", 4);
            if (pass == 0 && !named) continue;
            uint64_t sc = sl + u16at(b, r + 4);
            unsigned dl = u16at(b, sc);
            if (!dl) continue;
            any = 1;
            uint64_t ls = sc + dl;
            unsigned req = u16at(b, ls + 2), nfi = u16at(b, ls + 4);
            for (unsigned j = 0; j <= nfi; j++) {
                unsigned fi = j < nfi ? u16at(b, ls + 6 + 2ull * j) : req;
                if (fi >= nfeat) continue;
                uint64_t fr = fl + 2 + 6ull * fi;
                if (fr + 6 > b->n) continue;
                int hit = 0;
                for (int q = 0; q < nf; q++)
                    if (!memcmp(b->d + fr, feats[q], 4)) hit = 1;
                if (!hit) continue;
                uint64_t ft = fl + u16at(b, fr + 4);
                unsigned nl = u16at(b, ft + 2);
                for (unsigned q = 0; q < nl; q++) {
                    unsigned li = u16at(b, ft + 4 + 2ull * q);
                    if (li < nlk) want[li] = 1;
                }
            }
        }
        if (any) break;
    }
    int n = 0, cap = 0;
    *out = NULL;
    *lk = NULL;
    for (unsigned li = 0; li < nlk; li++) {
        if (!want[li]) continue;
        uint64_t L = ll + u16at(b, ll + 2 + 2ull * li);
        unsigned lt = u16at(b, L), nsub = u16at(b, L + 4);
        for (unsigned q = 0; q < nsub && q < 1024; q++) {
            uint64_t st = L + u16at(b, L + 6 + 2ull * q);
            unsigned ty = lt;
            if (lt == ext && u16at(b, st) == 1) {
                ty = u16at(b, st + 2);
                st += u32at(b, st + 4);
            }
            if (ty != type || st >= b->n) continue;
            if (n == cap) {
                cap = cap ? cap * 2 : 16;
                uint64_t *o = realloc(*out, sizeof(uint64_t) * (size_t)cap);
                int *l = o ? realloc(*lk, sizeof(int) * (size_t)cap) : NULL;
                if (o) *out = o;
                if (l) *lk = l;
                if (!o || !l) {
                    free(want);
                    return n;
                }
            }
            (*out)[n] = st;
            (*lk)[n] = (int)li;
            n++;
        }
    }
    free(want);
    return n;
}

static int vsize(unsigned vf) {
    int n = 0;
    for (unsigned b = vf & 0xFF; b; b >>= 1) n += b & 1;
    return 2 * n;
}

static int xadv(const blob *b, uint64_t v, unsigned vf) {
    if (!(vf & 4)) return 0;
    return s16at(b, v + ((vf & 1) ? 2 : 0) + ((vf & 2) ? 2 : 0));
}

/* one PairPos subtable: 1 if it applies to (l, r), with the left glyph's advance change */
static int pairpos(const blob *b, uint64_t st, int l, int r, int *dv) {
    unsigned fmt = u16at(b, st), vf1 = u16at(b, st + 4), vf2 = u16at(b, st + 6);
    int ci = coverage(b, st + u16at(b, st + 2), l);
    if (ci < 0) return 0;
    int s1 = vsize(vf1), s2 = vsize(vf2);
    if (fmt == 1) {
        if ((unsigned)ci >= u16at(b, st + 8)) return 0;
        uint64_t ps = st + u16at(b, st + 10 + 2ull * (unsigned)ci);
        unsigned n = u16at(b, ps), lo = 0, hi = n, rs = 2 + (unsigned)(s1 + s2);
        while (lo < hi) {
            unsigned mid = (lo + hi) / 2;
            uint64_t rec = ps + 2 + (uint64_t)mid * rs;
            unsigned g = u16at(b, rec);
            if (g == (unsigned)r) {
                *dv = xadv(b, rec + 2, vf1);
                return 1;
            }
            if (g < (unsigned)r) lo = mid + 1;
            else hi = mid;
        }
        return 0;
    }
    if (fmt == 2) {
        unsigned c1 = classdef(b, st + u16at(b, st + 8), l), c2 = classdef(b, st + u16at(b, st + 10), r);
        unsigned n1 = u16at(b, st + 12), n2 = u16at(b, st + 14);
        if (c1 >= n1 || c2 >= n2) return 0;
        *dv = xadv(b, st + 16 + ((uint64_t)c1 * n2 + c2) * (unsigned)(s1 + s2), vf1);
        return 1;
    }
    return 0;
}

float b1u_face_kern(const b1u_face *f, int l, int r) {
    if (!f || l <= 0 || r <= 0) return 0;
    const blob *b = &f->b;
    if (f->nkst) {
        int sum = 0, done = -1;
        for (int i = 0; i < f->nkst; i++) {
            if (f->klook[i] == done) continue; /* the lookup's first matching subtable wins */
            int dv = 0;
            if (pairpos(b, f->kst[i], l, r, &dv)) {
                sum += dv;
                done = f->klook[i];
            }
        }
        return (float)sum;
    }
    if (f->kern && u16at(b, f->kern) == 0) { /* the old table, format 0 */
        unsigned nt = u16at(b, f->kern + 2);
        uint64_t sub = f->kern + 4;
        int sum = 0;
        uint32_t key = (uint32_t)l << 16 | (uint32_t)r;
        for (unsigned t = 0; t < nt && t < 64; t++) {
            unsigned len = u16at(b, sub + 2), cov = u16at(b, sub + 4);
            if ((cov >> 8) == 0 && (cov & 1) && !(cov & 6)) {
                unsigned np = u16at(b, sub + 6), lo = 0, hi = np;
                while (lo < hi) {
                    unsigned mid = (lo + hi) / 2;
                    uint64_t pr = sub + 14 + 6ull * mid;
                    uint32_t k = u32at(b, pr);
                    if (k == key) {
                        sum += s16at(b, pr + 4);
                        break;
                    }
                    if (k < key) lo = mid + 1;
                    else hi = mid;
                }
            }
            if (len < 6) break;
            sub += len;
        }
        return (float)sum;
    }
    return 0;
}

static int liga_sub(const blob *b, uint64_t st, const int *g, int n, int *used) {
    if (u16at(b, st) != 1) return -1;
    int ci = coverage(b, st + u16at(b, st + 2), g[0]);
    if (ci < 0 || (unsigned)ci >= u16at(b, st + 4)) return -1;
    uint64_t set = st + u16at(b, st + 6 + 2ull * (unsigned)ci);
    unsigned nl = u16at(b, set);
    for (unsigned k = 0; k < nl; k++) {
        uint64_t lig = set + u16at(b, set + 2 + 2ull * k);
        unsigned lg = u16at(b, lig), cc = u16at(b, lig + 2);
        if (cc < 2 || (int)cc > n) continue;
        unsigned j = 1;
        while (j < cc && u16at(b, lig + 4 + 2ull * (j - 1)) == (unsigned)g[j]) j++;
        if (j == cc) {
            *used = (int)cc;
            return (int)lg;
        }
    }
    return -1;
}

int b1u_face_ligate(const b1u_face *f, int *g, int *span, int n) {
    if (!f || !f->nlst) return n;
    int i0 = 0;
    while (i0 < f->nlst) { /* each lookup over the whole run, in order */
        int lk = f->llook[i0], i1 = i0;
        while (i1 < f->nlst && f->llook[i1] == lk) i1++;
        int w = 0;
        for (int r = 0; r < n;) {
            int used = 0, lg = -1;
            for (int q = i0; q < i1 && lg < 0; q++) lg = liga_sub(&f->b, f->lst[q], g + r, n - r, &used);
            if (lg > 0 && lg < f->nglyph) {
                int sp = 0;
                for (int j = 0; j < used; j++) sp += span[r + j];
                g[w] = lg;
                span[w++] = sp;
                r += used;
            } else {
                g[w] = g[r];
                span[w++] = span[r];
                r++;
            }
        }
        n = w;
        i0 = i1;
    }
    return n;
}

/* ------------------------------------------------------------------ face setup */

typedef struct {
    float x0, y0, x1, y1;
} bbsink;
static void bb_pt(void *c, float x, float y) {
    bbsink *s = c;
    if (x < s->x0) s->x0 = x;
    if (y < s->y0) s->y0 = y;
    if (x > s->x1) s->x1 = x;
    if (y > s->y1) s->y1 = y;
}
static void bb_cubic(void *c, float a, float b, float d, float e, float x, float y) {
    bb_pt(c, a, b);
    bb_pt(c, d, e);
    bb_pt(c, x, y);
}
static void bb_close(void *c) { (void)c; }

static float glyph_top(const b1u_face *f, uint32_t cp) {
    int g = b1u_face_glyph(f, cp);
    if (!g) return 0;
    bbsink s = {1e30f, 1e30f, -1e30f, -1e30f};
    b1u_pathsink k = {&s, bb_pt, bb_pt, bb_cubic, bb_close};
    if (b1u_face_outline(f, g, &k) || s.y1 < s.y0) return 0;
    return s.y1;
}

static void face_free(b1u_face *f) {
    if (!f) return;
    free(f->lsubr);
    free(f->lbias);
    free(f->kst);
    free(f->klook);
    free(f->lst);
    free(f->llook);
    free(f);
}

/* a face of the file in memory (index: its place in a collection) */
static b1u_face *face_open(const uint8_t *d, uint64_t n, int index) {
    b1u_face *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    f->b.d = d;
    f->b.n = n;
    const blob *b = &f->b;
    uint64_t dir = 0;
    if (n >= 12 && !memcmp(d, "ttcf", 4)) {
        if ((unsigned)index >= u32at(b, 8)) goto bad;
        dir = u32at(b, 12 + 4ull * (unsigned)index);
    }
    f->dir = dir;
    uint64_t len, cffo, cffl;
    if (!find_table(b, dir, "head", &f->head, &len) || !find_table(b, dir, "hhea", &f->hhea, &len) ||
        !find_table(b, dir, "hmtx", &f->hmtx, &f->hmtx_len) || !find_table(b, dir, "maxp", &f->maxp, &len) ||
        !find_table(b, dir, "cmap", &f->cmap, &len))
        goto bad;
    f->upem = (int)u16at(b, f->head + 18);
    if (f->upem < 16 || f->upem > 16384) f->upem = 1000;
    f->nglyph = (int)u16at(b, f->maxp + 4);
    f->nhm = (int)u16at(b, f->hhea + 34);
    if ((uint64_t)f->nhm * 4 > f->hmtx_len) f->nhm = (int)(f->hmtx_len / 4);
    if (find_table(b, dir, "CFF ", &cffo, &cffl)) {
        f->is_cff = 1;
        f->cb.d = d + cffo;
        f->cb.n = cffl;
        if (cff_init(f)) goto bad;
        if ((int)f->cs.count < f->nglyph) f->nglyph = (int)f->cs.count;
    } else {
        if (!find_table(b, dir, "loca", &f->loca, &f->loca_len) || !find_table(b, dir, "glyf", &f->glyf, &f->glyf_len)) goto bad;
        f->loca_long = s16at(b, f->head + 50) != 0;
        uint64_t need = (uint64_t)(f->nglyph + 1) * (f->loca_long ? 4 : 2);
        if (need > f->loca_len) f->nglyph = (int)(f->loca_len / (f->loca_long ? 4 : 2)) - 1;
    }
    if (f->nglyph <= 0 || f->nhm <= 0) goto bad;
    cmap_init(f);
    find_table(b, dir, "kern", &f->kern, &f->kern_len);
    find_table(b, dir, "GPOS", &f->gpos, &len);
    find_table(b, dir, "GSUB", &f->gsub, &len);
    find_table(b, dir, "OS/2", &f->os2, &len);
    find_table(b, dir, "post", &f->post, &len);
    static const char *const kf[] = {"kern"}, *const lf[] = {"liga", "clig", "rlig"};
    if (f->gpos) f->nkst = layout_subtables(b, f->gpos, kf, 1, 2, 9, &f->kst, &f->klook);
    if (f->gsub) f->nlst = layout_subtables(b, f->gsub, lf, 3, 4, 7, &f->lst, &f->llook);
    if (f->gpos && !f->nkst) f->kern = 0; /* a GPOS table without kerning means none */
    b1u_face_info *I = &f->info;
    I->upem = (float)f->upem;
    I->asc = (float)s16at(b, f->hhea + 4);
    I->desc = (float)-s16at(b, f->hhea + 6);
    if (I->asc == 0 && I->desc == 0 && f->os2) {
        I->asc = (float)s16at(b, f->os2 + 68);
        I->desc = (float)-s16at(b, f->os2 + 70);
        if (I->asc == 0 && I->desc == 0) {
            I->asc = (float)u16at(b, f->os2 + 74);
            I->desc = (float)u16at(b, f->os2 + 76);
        }
    }
    if (I->asc == 0 && I->desc == 0) {
        I->asc = 0.8f * (float)f->upem;
        I->desc = 0.2f * (float)f->upem;
    }
    I->weight = 400;
    if (f->os2) {
        unsigned w = u16at(b, f->os2 + 4), ver = u16at(b, f->os2);
        if (w > 0 && w < 10) w *= 100;
        if (w >= 1 && w <= 1000) I->weight = (int)w;
        unsigned fs = u16at(b, f->os2 + 62);
        I->italic = (fs & 1) || (fs & 0x200);
        I->st_thick = (float)s16at(b, f->os2 + 26);
        I->st_pos = (float)s16at(b, f->os2 + 28);
        if (ver >= 2) {
            I->xh = (float)s16at(b, f->os2 + 86);
            I->caph = (float)s16at(b, f->os2 + 88);
        }
    } else
        I->italic = (u16at(b, f->head + 44) & 2) != 0;
    if (I->xh <= 0) I->xh = glyph_top(f, 'x');
    if (I->xh <= 0) I->xh = 0.5f * (float)f->upem;
    if (I->caph <= 0) I->caph = glyph_top(f, 'H');
    if (I->caph <= 0) I->caph = 0.7f * (float)f->upem;
    if (f->post) {
        I->ul_pos = (float)s16at(b, f->post + 8);
        I->ul_thick = (float)s16at(b, f->post + 10);
    }
    if (I->ul_thick <= 0) {
        I->ul_thick = (float)f->upem / 14.0f;
        I->ul_pos = -(float)f->upem / 10.0f;
    }
    if (I->st_thick <= 0) I->st_thick = I->ul_thick;
    if (I->st_pos <= 0) I->st_pos = I->xh * 0.5f + I->st_thick * 0.5f;
    return f;
bad:
    face_free(f);
    return NULL;
}

void b1u_face_info_get(const b1u_face *f, b1u_face_info *info) {
    if (f) *info = f->info;
    else memset(info, 0, sizeof *info);
}

const char *b1u_face_family(const b1u_face *f) { return f ? f->family : ""; }

/* ------------------------------------------------------------------ the font list */

#define MAX_NAMES 6
typedef struct {
    int file;  /* index into files */
    int index; /* in a collection */
    int nnames;
    char names[MAX_NAMES][64]; /* family names, ASCII letters lowered */
    char family[64];
    int weight, italic, width;
    uint8_t cover[128]; /* which 256-character blocks of U+0000..U+3FFFF the cmap maps */
    b1u_face *face;
    int failed;
} fent;

typedef struct {
    char *path;
    uint8_t *data;
    uint64_t n;
    int failed;
} ffile;

static fent *db;
static int ndb, capdb;
static ffile *files;
static int nfiles, capfiles;
static pthread_once_t db_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t db_mu = PTHREAD_MUTEX_INITIALIZER;

static void lower_ascii(char *s) {
    for (; *s; s++)
        if (*s >= 'A' && *s <= 'Z') *s = (char)(*s - 'A' + 'a');
}

static void utf8_put(char *out, size_t cap, size_t *k, uint32_t c) {
    char t[4];
    int n;
    if (c < 0x80) t[0] = (char)c, n = 1;
    else if (c < 0x800) t[0] = (char)(0xC0 | c >> 6), t[1] = (char)(0x80 | (c & 63)), n = 2;
    else if (c < 0x10000) t[0] = (char)(0xE0 | c >> 12), t[1] = (char)(0x80 | ((c >> 6) & 63)), t[2] = (char)(0x80 | (c & 63)), n = 3;
    else t[0] = (char)(0xF0 | c >> 18), t[1] = (char)(0x80 | ((c >> 12) & 63)), t[2] = (char)(0x80 | ((c >> 6) & 63)), t[3] = (char)(0x80 | (c & 63)), n = 4;
    if (*k + (size_t)n >= cap) return;
    memcpy(out + *k, t, (size_t)n);
    *k += (size_t)n;
}

/* the family names (IDs 16 and 1) of a name table in b at t */
static void read_names(const blob *b, uint64_t t, fent *e) {
    unsigned cnt = u16at(b, t + 2);
    uint64_t strs = t + u16at(b, t + 4);
    int best = -1;
    for (int pass = 0; pass < 2; pass++) {
        unsigned want = pass ? 1 : 16;
        for (unsigned i = 0; i < cnt && i < 2048; i++) {
            uint64_t r = t + 6 + 12ull * i;
            unsigned pl = u16at(b, r), en = u16at(b, r + 2), lang = u16at(b, r + 4), id = u16at(b, r + 6), len = u16at(b, r + 8);
            uint64_t o = strs + u16at(b, r + 10);
            if (id != want) continue;
            char s[64];
            size_t k = 0;
            if (pl == 0 || (pl == 3 && (en == 1 || en == 10 || en == 0))) {
                for (unsigned j = 0; j + 1 < len; j += 2) {
                    uint32_t c = u16at(b, o + j);
                    if (c >= 0xD800 && c < 0xDC00 && j + 3 < len) {
                        uint32_t lo = u16at(b, o + j + 2);
                        c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                        j += 2;
                    }
                    utf8_put(s, sizeof s, &k, c);
                }
            } else if (pl == 1 && en == 0) {
                for (unsigned j = 0; j < len; j++) {
                    unsigned c = u8at(b, o + j);
                    if (c < 0x80) utf8_put(s, sizeof s, &k, c);
                }
            } else
                continue;
            s[k] = 0;
            if (!k) continue;
            int score = (pl == 3 && lang == 0x409 ? 4 : pl == 3 ? 2 : 1) + (want == 16 ? 8 : 0);
            if (score > best) {
                best = score;
                memcpy(e->family, s, k + 1);
            }
            lower_ascii(s);
            int dup = 0;
            for (int q = 0; q < e->nnames; q++)
                if (!strcmp(e->names[q], s)) dup = 1;
            if (!dup && e->nnames < MAX_NAMES) memcpy(e->names[e->nnames++], s, k + 1);
        }
    }
}

static void cover_range(fent *e, uint32_t a, uint32_t z) {
    if (a > z || a > 0x3FFFF) return;
    if (z > 0x3FFFF) z = 0x3FFFF;
    for (uint32_t b = a >> 8; b <= z >> 8; b++) e->cover[b >> 3] |= (uint8_t)(1u << (b & 7));
}

/* the blocks a cmap table (in b at 0) maps, from its best subtable */
static void read_cover(const blob *b, fent *e) {
    b1u_face f;
    memset(&f, 0, sizeof f);
    f.b = *b;
    f.cmap = 0;
    cmap_init(&f);
    uint64_t s = f.cmap_sub;
    if (f.cmap_fmt == 4) {
        unsigned nseg = u16at(b, s + 6) / 2;
        for (unsigned i = 0; i < nseg; i++) {
            unsigned en = u16at(b, s + 14 + 2ull * i), st = u16at(b, s + 16 + 2ull * nseg + 2ull * i);
            if (st == 0xFFFF) continue;
            if (f.cmap_sym && st >= 0xF000 && en <= 0xF0FF) cover_range(e, st - 0xF000, en - 0xF000);
            cover_range(e, st, en);
        }
    } else if (f.cmap_fmt == 12) {
        uint32_t ng = u32at(b, s + 12);
        for (uint32_t i = 0; i < ng && s + 16 + 12ull * i + 12 <= b->n; i++) cover_range(e, u32at(b, s + 16 + 12ull * i), u32at(b, s + 20 + 12ull * i));
    } else if (f.cmap_fmt == 0 || f.cmap_fmt == 6)
        cover_range(e, 0, 0xFF);
}

static int read_at(FILE *fp, uint64_t off, void *buf, size_t n) {
    if (fseek(fp, (long)off, SEEK_SET)) return -1;
    return fread(buf, 1, n, fp) == n ? 0 : -1;
}

/* a table of the face whose directory is at dir, read into memory */
static uint8_t *read_table(FILE *fp, const blob *dirb, const char *tag, uint64_t *n) {
    unsigned nt = u16at(dirb, 4);
    for (unsigned i = 0; i < nt; i++) {
        uint64_t r = 12 + 16ull * i;
        if (r + 16 > dirb->n) break;
        if (!memcmp(dirb->d + r, tag, 4)) {
            uint64_t o = u32at(dirb, r + 8), l = u32at(dirb, r + 12);
            if (l == 0 || l > (64u << 20)) return NULL;
            uint8_t *d = malloc(l);
            if (!d || read_at(fp, o, d, l)) {
                free(d);
                return NULL;
            }
            *n = l;
            return d;
        }
    }
    return NULL;
}

static int has_table(const blob *dirb, const char *tag) {
    unsigned nt = u16at(dirb, 4);
    for (unsigned i = 0; i < nt; i++) {
        uint64_t r = 12 + 16ull * i;
        if (r + 16 > dirb->n) break;
        if (!memcmp(dirb->d + r, tag, 4)) return 1;
    }
    return 0;
}

static void scan_file(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    uint8_t h[12];
    uint32_t offs[64];
    int nf = 1;
    offs[0] = 0;
    if (read_at(fp, 0, h, 12)) goto done;
    if (!memcmp(h, "ttcf", 4)) {
        blob hb = {h, 12};
        uint32_t c = u32at(&hb, 8);
        nf = c > 64 ? 64 : (int)c;
        uint8_t ob[256];
        if (nf < 1 || read_at(fp, 12, ob, 4u * (unsigned)nf)) goto done;
        blob obb = {ob, 4u * (unsigned)nf};
        for (int i = 0; i < nf; i++) offs[i] = u32at(&obb, 4ull * (unsigned)i);
    } else if (memcmp(h, "\0\1\0\0", 4) && memcmp(h, "OTTO", 4) && memcmp(h, "true", 4))
        goto done;
    int fileidx = -1;
    for (int i = 0; i < nf; i++) {
        uint8_t dh[12];
        if (read_at(fp, offs[i], dh, 12)) continue;
        blob dhb = {dh, 12};
        unsigned nt = u16at(&dhb, 4);
        if (nt == 0 || nt > 512) continue;
        size_t dn = 12 + 16u * nt;
        uint8_t *dd = malloc(dn);
        if (!dd || read_at(fp, offs[i], dd, dn)) {
            free(dd);
            continue;
        }
        blob dirb = {dd, dn};
        int outlines = has_table(&dirb, "CFF ") || (has_table(&dirb, "glyf") && has_table(&dirb, "loca"));
        if (!outlines || !has_table(&dirb, "cmap") || !has_table(&dirb, "hmtx")) {
            free(dd);
            continue;
        }
        fent e;
        memset(&e, 0, sizeof e);
        e.weight = 400;
        e.width = 5;
        uint64_t n;
        uint8_t *t = read_table(fp, &dirb, "name", &n);
        if (t) {
            blob tb = {t, n};
            read_names(&tb, 0, &e);
            free(t);
        }
        t = read_table(fp, &dirb, "OS/2", &n);
        if (t) {
            blob tb = {t, n};
            unsigned w = u16at(&tb, 4), wd = u16at(&tb, 6), fs = u16at(&tb, 62);
            if (w > 0 && w < 10) w *= 100;
            if (w >= 1 && w <= 1000) e.weight = (int)w;
            if (wd >= 1 && wd <= 9) e.width = (int)wd;
            e.italic = (fs & 1) || (fs & 0x200);
            free(t);
        } else if ((t = read_table(fp, &dirb, "head", &n))) {
            blob tb = {t, n};
            e.italic = (u16at(&tb, 44) & 2) != 0;
            free(t);
        }
        t = read_table(fp, &dirb, "cmap", &n);
        if (t) {
            blob tb = {t, n};
            read_cover(&tb, &e);
            free(t);
        }
        free(dd);
        if (!e.nnames) continue;
        if (fileidx < 0) {
            if (nfiles == capfiles) {
                int nc = capfiles ? capfiles * 2 : 64;
                ffile *q = realloc(files, sizeof(ffile) * (size_t)nc);
                if (!q) break;
                files = q;
                capfiles = nc;
            }
            files[nfiles].path = strdup(path);
            files[nfiles].data = NULL;
            files[nfiles].n = 0;
            files[nfiles].failed = !files[nfiles].path;
            fileidx = nfiles++;
        }
        if (ndb == capdb) {
            int nc = capdb ? capdb * 2 : 128;
            fent *q = realloc(db, sizeof(fent) * (size_t)nc);
            if (!q) break;
            db = q;
            capdb = nc;
        }
        e.file = fileidx;
        e.index = memcmp(h, "ttcf", 4) ? 0 : i;
        db[ndb++] = e;
    }
done:
    fclose(fp);
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static int font_ext(const char *n) {
    size_t L = strlen(n);
    if (L < 5 || n[L - 4] != '.') return 0;
    const char *x = n + L - 3;
    return !strcasecmp(x, "ttf") || !strcasecmp(x, "otf") || !strcasecmp(x, "ttc") || !strcasecmp(x, "otc");
}

static void scan_dir(const char *dir, int depth) {
    if (depth > 8 || ndb > 20000) return;
    DIR *d = opendir(dir);
    if (!d) return;
    char **names = NULL;
    int n = 0, cap = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.') continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 64;
            char **q = realloc(names, sizeof(char *) * (size_t)cap);
            if (!q) break;
            names = q;
        }
        names[n] = strdup(de->d_name);
        if (names[n]) n++;
    }
    closedir(d);
    if (n > 1) qsort(names, (size_t)n, sizeof(char *), cmp_str); /* the same files, the same order */
    for (int i = 0; i < n; i++) {
        size_t L = strlen(dir) + strlen(names[i]) + 2;
        char *p = malloc(L);
        if (p) {
            snprintf(p, L, "%s/%s", dir, names[i]);
            struct stat sb;
            if (!stat(p, &sb)) {
                if (S_ISDIR(sb.st_mode)) scan_dir(p, depth + 1);
                else if (S_ISREG(sb.st_mode) && font_ext(names[i])) scan_file(p);
            }
            free(p);
        }
        free(names[i]);
    }
    free(names);
}

static void scan_list(const char *list) {
    while (list && *list) {
        const char *c = strchr(list, ':');
        size_t L = c ? (size_t)(c - list) : strlen(list);
        if (L > 0 && L < 1024) {
            char d[1024];
            memcpy(d, list, L);
            d[L] = 0;
            scan_dir(d, 0);
        }
        list = c ? c + 1 : NULL;
    }
}

static void db_init(void) {
    /* $B1U_FONT_PATH first (directories, colon-separated); then, unless
     * $B1U_FONT_SYSTEM is 0, the system's and the user's font directories */
    scan_list(getenv("B1U_FONT_PATH"));
    const char *sys = getenv("B1U_FONT_SYSTEM");
    if (sys && !strcmp(sys, "0")) return;
    scan_list("/usr/share/fonts:/usr/local/share/fonts:/System/Library/Fonts:/Library/Fonts");
    const char *home = getenv("HOME"), *xdg = getenv("XDG_DATA_HOME");
    char p[1024];
    if (xdg && *xdg) {
        snprintf(p, sizeof p, "%s/fonts", xdg);
        scan_dir(p, 0);
    }
    if (home && *home) {
        if (!xdg || !*xdg) {
            snprintf(p, sizeof p, "%s/.local/share/fonts", home);
            scan_dir(p, 0);
        }
        snprintf(p, sizeof p, "%s/.fonts", home);
        scan_dir(p, 0);
        snprintf(p, sizeof p, "%s/Library/Fonts", home);
        scan_dir(p, 0);
    }
}

int b1u_font_count(void) {
    pthread_once(&db_once, db_init);
    return ndb;
}

/* the face of entry i, read on first use (call with db_mu held) */
static b1u_face *ent_face(int i) {
    fent *e = &db[i];
    if (e->face || e->failed) return e->face;
    ffile *F = &files[e->file];
    if (!F->data && !F->failed) {
        F->failed = 1;
        FILE *fp = fopen(F->path, "rb");
        if (fp) {
            if (!fseek(fp, 0, SEEK_END)) {
                long L = ftell(fp);
                if (L > 12 && L < (256L << 20) && !fseek(fp, 0, SEEK_SET)) {
                    F->data = malloc((size_t)L);
                    if (F->data && fread(F->data, 1, (size_t)L, fp) == (size_t)L) {
                        F->n = (uint64_t)L;
                        F->failed = 0;
                    } else {
                        free(F->data);
                        F->data = NULL;
                    }
                }
            }
            fclose(fp);
        }
    }
    if (F->data) e->face = face_open(F->data, F->n, e->index);
    if (e->face) snprintf(e->face->family, sizeof e->face->family, "%s", e->family);
    else e->failed = 1;
    return e->face;
}

/* ------------------------------------------------------------------ matching */

/* CSS font-weight matching: lower is better */
static int weight_cost(int want, int have) {
    if (have == want) return 0;
    if (want >= 400 && want <= 500) {
        if (have > want && have <= 500) return 1 + have - want;
        if (have < want) return 1000 + want - have;
        return 2000 + have - want;
    }
    if (want < 400) return have < want ? 1 + want - have : 1000 + have - want;
    return have > want ? 1 + have - want : 1000 + want - have;
}

/* the best entry named fam (lowered), or -1 */
static int match_family(const char *fam, int weight, int italic) {
    int best = -1;
    long bc = 0;
    for (int i = 0; i < ndb; i++) {
        const fent *e = &db[i];
        int hit = 0;
        for (int q = 0; q < e->nnames && !hit; q++) hit = !strcmp(e->names[q], fam);
        if (!hit || e->failed) continue;
        long c = (long)abs(e->width - 5) * 1000000L + (e->italic != italic) * 100000L + weight_cost(weight, e->weight);
        if (best < 0 || c < bc) {
            best = i;
            bc = c;
        }
    }
    return best;
}

/* substitutes: a metric-compatible face first where one exists, then faces of the same kind */
#define SANS "liberation sans", "arimo", "arial", "helvetica", "dejavu sans", "noto sans", "freesans", "nimbus sans", "verdana", "open sans", "roboto", "inter"
#define SERIF "liberation serif", "tinos", "times new roman", "times", "dejavu serif", "noto serif", "freeserif", "nimbus roman", "georgia"
#define MONO "dejavu sans mono", "liberation mono", "cousine", "courier new", "noto sans mono", "freemono", "nimbus mono ps", "menlo", "consolas"
#define CJK "noto sans cjk sc", "noto sans sc", "source han sans sc", "source han sans cn", "wenquanyi zen hei", "wenquanyi micro hei", \
            "droid sans fallback", "pingfang sc", "microsoft yahei", "simhei", "noto sans cjk jp", "ipagothic", "takaogothic"
#define CJKSERIF "noto serif cjk sc", "noto serif sc", "source han serif sc", "ar pl uming cn", "simsun", "songti sc", CJK
typedef struct {
    const char *name;
    int generic; /* a CSS generic family: never a face's own name */
    const char *subs[24];
} alias;
static const alias aliases[] = {
    {"arial", 0, {"liberation sans", "arimo", SANS}},
    {"helvetica", 0, {"liberation sans", "arimo", "nimbus sans", SANS}},
    {"helvetica neue", 0, {"liberation sans", "arimo", SANS}},
    {"times new roman", 0, {"liberation serif", "tinos", SERIF}},
    {"times", 0, {"liberation serif", "tinos", "nimbus roman", SERIF}},
    {"courier new", 0, {"liberation mono", "cousine", MONO}},
    {"courier", 0, {"liberation mono", "cousine", "nimbus mono ps", MONO}},
    {"calibri", 0, {"carlito", SANS}},
    {"cambria", 0, {"caladea", SERIF}},
    {"georgia", 0, {"gelasio", SERIF}},
    {"verdana", 0, {"dejavu sans", SANS}},
    {"tahoma", 0, {"dejavu sans", SANS}},
    {"impact", 0, {"oswald", "anton", SANS}},
    {"segoe ui", 0, {SANS}},
    {"trebuchet ms", 0, {SANS}},
    {"comic sans ms", 0, {"comic neue", SANS}},
    {"palatino", 0, {"tex gyre pagella", SERIF}},
    {"palatino linotype", 0, {"tex gyre pagella", SERIF}},
    {"garamond", 0, {"eb garamond", SERIF}},
    {"book antiqua", 0, {"tex gyre pagella", SERIF}},
    {"consolas", 0, {MONO}},
    {"monaco", 0, {MONO}},
    {"lucida console", 0, {MONO}},
    {"simhei", 0, {CJK}},
    {"microsoft yahei", 0, {CJK}},
    {"pingfang sc", 0, {CJK}},
    {"heiti sc", 0, {CJK}},
    {"stheiti", 0, {CJK}},
    {"hiragino sans gb", 0, {CJK}},
    {"simsun", 0, {CJKSERIF}},
    {"nsimsun", 0, {CJKSERIF}},
    {"songti sc", 0, {CJKSERIF}},
    {"stsong", 0, {CJKSERIF}},
    {"kaiti", 0, {CJKSERIF}},
    {"fangsong", 0, {CJKSERIF}},
    {"ms gothic", 0, {"ipagothic", "noto sans cjk jp", CJK}},
    {"meiryo", 0, {"ipagothic", "noto sans cjk jp", CJK}},
    {"sans-serif", 1, {SANS}},
    {"serif", 1, {SERIF}},
    {"monospace", 1, {MONO}},
    {"cursive", 1, {SANS}},
    {"fantasy", 1, {SANS}},
    {"system-ui", 1, {SANS}},
    {"ui-sans-serif", 1, {SANS}},
    {"ui-serif", 1, {SERIF}},
    {"ui-monospace", 1, {MONO}},
    {"ui-rounded", 1, {SANS}},
    {"math", 1, {SERIF}},
    {"emoji", 1, {SANS}},
};
/* where characters the chosen faces lack are looked for: the first face found of each group */
static const char *const fallback[][24] = {{SANS}, {CJK}, {"dejavu sans"}, {"freeserif"}, {"noto sans symbols"}, {"noto sans symbols2"}, {"symbola"}};

/* synthetic bold as Chromium on Linux applies it: a face named directly when the request is
 * more than 200 heavier; a substitute (as fontconfig supplies one) also when the request is
 * bold and the face no heavier than medium */
static void chain_add(b1u_font_chain *c, int e, int weight, int italic, int substitute) {
    if (e < 0 || c->n >= B1U_FONT_CHAIN) return;
    for (int i = 0; i < c->n; i++)
        if (c->ent[i] == e) return;
    c->ent[c->n] = e;
    c->fake_bold[c->n] = weight > db[e].weight + 200 || (substitute && weight >= 700 && db[e].weight <= 500);
    c->fake_italic[c->n] = italic && !db[e].italic;
    c->n++;
}

/* one family name: itself, else its substitutes (the first found) */
static void chain_family(b1u_font_chain *c, const char *fam, int weight, int italic) {
    int generic = 0;
    for (size_t a = 0; a < sizeof aliases / sizeof aliases[0]; a++)
        if (!strcmp(aliases[a].name, fam)) generic = aliases[a].generic;
    if (!generic) {
        int e = match_family(fam, weight, italic);
        if (e >= 0) {
            chain_add(c, e, weight, italic, 0);
            return;
        }
    }
    for (size_t a = 0; a < sizeof aliases / sizeof aliases[0]; a++) {
        if (strcmp(aliases[a].name, fam)) continue;
        for (int q = 0; q < 24 && aliases[a].subs[q]; q++) {
            int e = match_family(aliases[a].subs[q], weight, italic);
            if (e >= 0) {
                chain_add(c, e, weight, italic, 1);
                return;
            }
        }
    }
}

int b1u_font_select(const char *families, int weight, int italic, b1u_font_chain *out) {
    pthread_once(&db_once, db_init);
    memset(out, 0, sizeof *out);
    if (!ndb) return 0;
    pthread_mutex_lock(&db_mu);
    if (weight < 1) weight = 400;
    if (weight > 1000) weight = 1000;
    italic = italic != 0;
    const char *p = families ? families : "";
    while (*p) { /* the families as written, in order */
        while (*p == ' ' || *p == ',' || *p == '\t' || *p == '\n' || *p == '\r') p++;
        if (!*p) break;
        char fam[64];
        size_t k = 0;
        if (*p == '"' || *p == '\'') {
            char q = *p++;
            while (*p && *p != q) {
                if (k < 63) fam[k++] = *p;
                p++;
            }
            if (*p) p++;
            while (*p && *p != ',') p++;
        } else {
            while (*p && *p != ',') {
                if (k < 63) fam[k++] = *p;
                p++;
            }
            while (k > 0 && (fam[k - 1] == ' ' || fam[k - 1] == '\t' || fam[k - 1] == '\n' || fam[k - 1] == '\r')) k--;
            /* collapse inner runs of white space */
            size_t w = 0;
            for (size_t i = 0; i < k; i++)
                if (!(fam[i] == ' ' || fam[i] == '\t' || fam[i] == '\n') || (w > 0 && fam[w - 1] != ' ')) fam[w++] = (fam[i] == '\t' || fam[i] == '\n') ? ' ' : fam[i];
            k = w;
        }
        fam[k] = 0;
        lower_ascii(fam);
        if (k) chain_family(out, fam, weight, italic);
    }
    chain_family(out, "serif", weight, italic); /* the default, as in browsers */
    for (size_t i = 0; i < sizeof fallback / sizeof fallback[0]; i++)
        for (int q = 0; q < 24 && fallback[i][q]; q++) {
            int e = match_family(fallback[i][q], weight, italic);
            if (e >= 0) {
                chain_add(out, e, weight, italic, 1);
                break;
            }
        }
    if (!out->n) chain_add(out, 0, weight, italic, 1); /* whatever there is */
    pthread_mutex_unlock(&db_mu);
    return out->n;
}

const b1u_face *b1u_font_face(const b1u_font_chain *c, int i) {
    if (!c || i < 0 || i >= c->n) return NULL;
    pthread_mutex_lock(&db_mu);
    const b1u_face *f = ent_face(c->ent[i]);
    pthread_mutex_unlock(&db_mu);
    return f;
}

int b1u_font_find(b1u_font_chain *c, uint32_t cp, int *gid, int weight, int italic) {
    *gid = 0;
    for (int i = 0; i < c->n; i++) {
        const b1u_face *f = b1u_font_face(c, i);
        int g = b1u_face_glyph(f, cp);
        if (g) {
            *gid = g;
            return i;
        }
    }
    if (cp > 0x3FFFF || c->n >= B1U_FONT_CHAIN) return -1;
    /* the last resort: any face whose map covers the character's block, the closest in
     * style first (as fontconfig finds a fallback), added to the chain */
    pthread_mutex_lock(&db_mu);
    int best = -1, bg = 0;
    long bc = 0;
    for (int i = 0; i < ndb; i++) {
        fent *e = &db[i];
        if (!(e->cover[cp >> 11] & (1u << ((cp >> 8) & 7))) || e->failed) continue;
        /* bitmap-style faces (Unifont) only when nothing else has the character */
        long cost = (long)(strncasecmp(e->family, "unifont", 7) == 0) * 100000000L + (long)abs(e->width - 5) * 1000000L +
                    (e->italic != (italic != 0)) * 100000L + weight_cost(weight, e->weight);
        if (best >= 0 && cost >= bc) continue;
        const b1u_face *f = ent_face(i);
        int g = f ? b1u_face_glyph(f, cp) : 0;
        if (!g) continue;
        best = i;
        bg = g;
        bc = cost;
    }
    if (best >= 0) chain_add(c, best, weight, italic, 1);
    pthread_mutex_unlock(&db_mu);
    if (best < 0) return -1;
    for (int i = 0; i < c->n; i++)
        if (c->ent[i] == best) {
            *gid = bg;
            return i;
        }
    return -1;
}
