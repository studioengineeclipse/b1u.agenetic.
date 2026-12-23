/*
 * B1U in-betweener: the drawings between key drawings, made as an animator's in-betweens are
 * (docs/VECTOR.md, "In-betweens").
 *
 * Pairing. The keys' lines are paired by element id, by drawing order when the two keys have
 * the same structure (one key made by editing a copy of the other), or else by geometry: the
 * first key's lines are registered onto the second's, and every sample is snapped to the line it
 * lands on, in runs that stay on one line. Registration: a similarity by trimmed ICP; then three
 * placements, each finished by a smooth displacement field refined coarse to fine (each point
 * drawn only to lines that run the same way): from each piece of line turned about its joint,
 * from the similarity alone, and from the similarity and a block matcher's flow (where each
 * region of the drawing went, coarse to fine, as optical flow finds it, so the eyes, nose and
 * mouth that slide across a turning head travel together). Then the moves of all the lines are
 * chosen together, a stretch of line at a time, from a grid of moves and those three: each should
 * come to lie on a line of the other key, and neighbours should move alike unless parting them
 * pays (a face that slides down inside a head whose outline holds still). A line (or tone) one key
 * has and the other does not is in the drawings of its key's half of the move, whole, as an
 * in-betweener draws it; the end of a paired line that only one key has grows or shrinks with the
 * move.
 *
 * Motion. Points every few units along the paired lines become the vertices of a graph: the
 * segments along each line, and links to the nearest vertices around. Between the keys every
 * link turns by its share of its own rotation and stretches by its share of its own change of
 * length, and the vertices are placed where those links fit best (least squares, as rigid as
 * possible). So a forearm that swings about the elbow keeps its length and its hand travels on
 * an arc, where averaging the two positions would shorten it. Each connected part's centre
 * follows the spiral of its similarity motion about the fixed point (a pendulum's pivot stays
 * put), and with three or more keys a circle spline through the keys' centres bends the path
 * through breakdowns. The samples between vertices ride on their segment in local coordinates
 * blended between the keys, so each key is met exactly.
 *
 * Timing. The spacing chart maps time to the share of the move: cushions out of and into the
 * keys (t^p / (t^p + (1-t)^p)), even spacing through breakdowns, an anticipation that backs off
 * before the first move, an overshoot that passes the last key and settles back.
 *
 * Deterministic: + - * / and sqrt (sines, arctangents and powers by series here), fixed orders
 * and tie-breaks, no threads; the same keys give the same SVG bytes on every machine.
 */
#include "b1u/core.h"
#include "b1u/svg.h"
#include "carried.h"
#include "vgeom.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define IB_PI 3.14159265358979323846

/* ---------------------------------------------------------------- math */

/* sine and cosine: x reduced to [-pi/4, pi/4] (Cody-Waite), then Taylor polynomials */
static void ib_sincos(double x, double *s, double *c) {
    double kf = floor(x * (2 / IB_PI) + 0.5);
    double r = (x - kf * 1.5707963267948966) - kf * 6.123233995736766e-17;
    double r2 = r * r;
    double sr = r * (1 + r2 * (-1.0 / 6 + r2 * (1.0 / 120 + r2 * (-1.0 / 5040 + r2 * (1.0 / 362880 + r2 * (-1.0 / 39916800 +
                r2 * (1.0 / 6227020800.0 + r2 * (-1.0 / 1307674368000.0))))))));
    double cr = 1 + r2 * (-0.5 + r2 * (1.0 / 24 + r2 * (-1.0 / 720 + r2 * (1.0 / 40320 + r2 * (-1.0 / 3628800 +
                r2 * (1.0 / 479001600 + r2 * (-1.0 / 87178291200.0)))))));
    long k = (long)kf;
    switch (k & 3) {
    case 0: *s = sr, *c = cr; break;
    case 1: *s = cr, *c = -sr; break;
    case 2: *s = -sr, *c = -cr; break;
    default: *s = -cr, *c = sr; break;
    }
}

/* arctangent of 0 <= x <= 1: above tan 15 degrees shifted by 30 degrees, then the series */
static double ib_atan01(double x) {
    double off = 0;
    if (x > 0.2679491924311227) {
        x = (x * 1.7320508075688772 - 1) / (1.7320508075688772 + x);
        off = IB_PI / 6;
    }
    double x2 = x * x, term = x, sum = x;
    for (int k = 1; k <= 16; k++) {
        term *= -x2;
        sum += term / (2 * k + 1);
    }
    return off + sum;
}

static double ib_atan2(double y, double x) {
    double ax = fabs(x), ay = fabs(y);
    if (ax == 0 && ay == 0) return 0;
    double a = ay <= ax ? ib_atan01(ay / ax) : IB_PI / 2 - ib_atan01(ax / ay);
    if (x < 0) a = IB_PI - a;
    return y < 0 ? -a : a;
}

static double ib_exp(double x) {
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

static double ib_log(double x) {
    if (x <= 0) return -1e300;
    int e;
    double m = frexp(x, &e);
    if (m < 0.7071067811865476) {
        m *= 2;
        e--;
    }
    double z = (m - 1) / (m + 1), z2 = z * z, term = z, sum = z;
    for (int k = 1; k <= 14; k++) {
        term *= z2;
        sum += term / (2 * k + 1);
    }
    return e * 0.6931471805599453 + 2 * sum;
}

static double ib_pow(double b, double p) { return b <= 0 ? 0 : b == 1 ? 1 : ib_exp(p * ib_log(b)); }

static double wrap_pi(double a) {
    while (a > IB_PI) a -= 2 * IB_PI;
    while (a <= -IB_PI) a += 2 * IB_PI;
    return a;
}

static double clampd(double v, double a, double b) { return v < a ? a : v > b ? b : v; }

static pt prot(pt a, double c, double s) { return P(a.x * c - a.y * s, a.x * s + a.y * c); }
static pt plerp(pt a, pt b, double t) { return P(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t); }
static pt punit(pt a) { return pmul(a, 1 / (sqrt(a.x * a.x + a.y * a.y) + 1e-12)); }
static double pcross(pt a, pt b) { return a.x * b.y - a.y * b.x; }
static double pd2(pt a, pt b) { return (a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y); }

static void *xgrow(void *p, int *cap, int need, size_t sz) {
    if (need <= *cap) return p;
    int c = *cap ? *cap : 16;
    while (c < need) c *= 2;
    void *q = realloc(p, (size_t)c * sz);
    if (!q) return NULL;
    *cap = c;
    return q;
}

/* ---------------------------------------------------------------- drawings */

typedef struct {
    pt *p;             /* the dense polyline; a closed subpath ends back on its first point */
    int n, cap;
    int closed;
    int shape;
    int nseg, segcap;
    int *seg;          /* nseg + 1 indices: segment s runs from p[seg[s]] to p[seg[s + 1]] (each
                        * segment's start is recorded before its points are added) */
    unsigned char *op; /* each segment's command: B1U_PATH_LINE or _CUBIC */
    double len;
} subp;

typedef struct {
    char *text;
    size_t textn;
    char *flat; /* the same without its soft shading; NULL when it has none */
    size_t flatn;
    b1u_svg_shape *sh;
    int nsh;
    subp *sp;
    int nsp, spcap;
    int *sp0; /* the subpaths of shape i are sp0[i] .. sp0[i + 1] - 1 */
    b1u_svg_info info;
    double diag;
    int bg;      /* a fill under everything that covers the canvas (the paper): kept still, or -1 */
    pt ink;      /* the centre of the lines (the paper left out) */
    unsigned char *kind; /* a key in ink, as the ink tracer draws it: what each shape is; NULL: another drawing */
} drawing;

/* the shapes of a key in ink: a colour area, a solid (or a dot), a line that knows its middle and its widths */
enum { K_AREA = 1, K_SOLID, K_LINE };

static void sub_point(subp *s, pt q) {
    pt *np = xgrow(s->p, &s->cap, s->n + 1, sizeof(pt));
    if (!np) return;
    s->p = np;
    s->p[s->n++] = q;
}

static void sub_seg(subp *s, int op) {
    int c = s->segcap;
    int *ns = xgrow(s->seg, &c, s->nseg + 2, sizeof(int));
    if (!ns) return;
    s->seg = ns;
    int c2 = s->segcap;
    unsigned char *no = xgrow(s->op, &c2, s->nseg + 2, 1);
    if (!no) return;
    s->op = no;
    s->segcap = c;
    s->seg[s->nseg] = s->n - 1;
    s->op[s->nseg] = (unsigned char)op;
    s->nseg++;
}

static void sub_finish(drawing *d, subp *s) {
    if (s->nseg > 0 && s->n >= 2) {
        s->seg[s->nseg] = s->n - 1;
        s->len = 0;
        for (int i = 1; i < s->n; i++) s->len += plen(psub(s->p[i], s->p[i - 1]));
        if (s->len > 1e-9) {
            subp *ns = xgrow(d->sp, &d->spcap, d->nsp + 1, sizeof(subp));
            if (ns) {
                d->sp = ns;
                d->sp[d->nsp++] = *s;
                memset(s, 0, sizeof *s);
                return;
            }
        }
    }
    free(s->p), free(s->seg), free(s->op);
    memset(s, 0, sizeof *s);
}

/* a shape's subpaths as dense polylines (cubics cut into pieces half a unit long or less) */
static void flatten_shape(drawing *d, int si) {
    const b1u_svg_shape *sh = &d->sh[si];
    subp cur;
    memset(&cur, 0, sizeof cur);
    pt start = P(0, 0), last = P(0, 0);
    int open = 0;
    for (int c = 0; c < sh->ncmd; c++) {
        const b1u_path_cmd *pc = &sh->cmd[c];
        if (pc->op == B1U_PATH_MOVE) {
            sub_finish(d, &cur);
            cur.shape = si;
            start = last = P(pc->p[0], pc->p[1]);
            sub_point(&cur, start);
            open = 1;
            continue;
        }
        if (pc->op == B1U_PATH_CLOSE) {
            if (open && cur.n >= 1) {
                if (pd2(last, start) > 1e-18) {
                    sub_seg(&cur, B1U_PATH_LINE);
                    sub_point(&cur, start);
                }
                cur.closed = 1;
                sub_finish(d, &cur);
            }
            open = 0;
            last = start;
            continue;
        }
        if (!open) { /* drawing on after a close starts from the closed subpath's start */
            sub_finish(d, &cur);
            cur.shape = si;
            sub_point(&cur, last);
            start = last;
            open = 1;
        }
        if (pc->op == B1U_PATH_LINE) {
            pt q = P(pc->p[0], pc->p[1]);
            sub_seg(&cur, B1U_PATH_LINE);
            sub_point(&cur, q);
            last = q;
        } else if (pc->op == B1U_PATH_CUBIC) {
            pt b[4] = {last, P(pc->p[0], pc->p[1]), P(pc->p[2], pc->p[3]), P(pc->p[4], pc->p[5])};
            double cl = plen(psub(b[1], b[0])) + plen(psub(b[2], b[1])) + plen(psub(b[3], b[2]));
            int k = (int)ceil(cl / 0.5);
            if (k < 1) k = 1;
            if (k > 2000) k = 2000;
            sub_seg(&cur, B1U_PATH_CUBIC);
            for (int j = 1; j <= k; j++) sub_point(&cur, j == k ? b[3] : bez_at(b, (double)j / k));
            last = b[3];
        }
    }
    sub_finish(d, &cur);
}

static void drawing_free(drawing *d) {
    if (!d) return;
    free(d->text), free(d->flat);
    b1u_svg_shapes_free(d->sh, d->nsh);
    for (int i = 0; i < d->nsp; i++) free(d->sp[i].p), free(d->sp[i].seg), free(d->sp[i].op);
    free(d->sp);
    free(d->sp0);
    free(d->kind);
    memset(d, 0, sizeof *d);
}

/* the drawing's shapes as polylines */
static int drawing_flatten(drawing *d) {
    for (int i = 0; i < d->nsp; i++) free(d->sp[i].p), free(d->sp[i].seg), free(d->sp[i].op);
    d->nsp = 0;
    if (!d->sp0 && !(d->sp0 = calloc((size_t)d->nsh + 1, sizeof(int)))) return -1;
    for (int i = 0; i < d->nsh; i++) {
        d->sp0[i] = d->nsp;
        flatten_shape(d, i);
    }
    d->sp0[d->nsh] = d->nsp;
    return 0;
}

/* the centre of its lines (of a key in ink: its lines and solids) */
static void drawing_centre(drawing *d) {
    double sx = 0, sy = 0, sw = 0;
    for (int i = 0; i < d->nsp; i++) {
        const subp *q = &d->sp[i];
        if (q->shape == d->bg || (d->kind && d->kind[q->shape] == K_AREA)) continue;
        for (int j = 1; j < q->n; j++) {
            double l = plen(psub(q->p[j], q->p[j - 1]));
            sx += (q->p[j].x + q->p[j - 1].x) * 0.5 * l;
            sy += (q->p[j].y + q->p[j - 1].y) * 0.5 * l;
            sw += l;
        }
    }
    const float *vb = d->info.viewbox;
    d->ink = sw > 0 ? P(sx / sw, sy / sw) : P(vb[0] + vb[2] / 2.0, vb[1] + vb[3] / 2.0);
}

/* how long the front of a group's name is that an in-between puts before the tracer's: under-, behind-, or over- and a tier (put_ink) */
static int layer_at(const char *l) {
    int n = 5;
    if (!strncmp(l, "under-", 6)) return 6;
    if (!strncmp(l, "behind-", 7)) return 7;
    if (strncmp(l, "over-", 5)) return 0;
    while (l[n] >= '0' && l[n] <= '9') n++;
    return l[n] == '-' ? n + 1 : 0;
}

/* what each shape of a drawing is, when it is one in ink: every shape but the paper a fill in one of the
 * ink tracer's layers. NULL when it is not */
static unsigned char *ink_kinds(const drawing *d) {
    unsigned char *k = calloc((size_t)d->nsh + 1, 1);
    int ink = 0;
    for (int i = 0; k && i < d->nsh; i++) {
        const b1u_svg_shape *s = &d->sh[i];
        if (i == d->bg) continue;
        const char *l = s->layer; /* (in a drawing between two keys, what lies behind comes first: put_ink) */
        l += layer_at(l);
        if (!strcmp(l, "areas") || !strcmp(l, "on-black")) k[i] = K_AREA;
        else if (!strcmp(l, "blacks")) k[i] = K_SOLID;
        else if (!strcmp(l, "lines")) k[i] = s->nmid && s->nwidth ? K_LINE : K_SOLID;
        if (!k[i] || s->stroke || !s->fill) {
            free(k);
            return NULL;
        }
        ink |= k[i] != K_AREA;
    }
    if (!ink) free(k), k = NULL;
    return k;
}

/* a key in ink made ready: each of its lines is its middle, as wide as it is on average, in place of its
 * outline (its widths stay with it) */
static int ink_lines(drawing *d) {
    for (int i = 0; i < d->nsh; i++) {
        b1u_svg_shape *s = &d->sh[i];
        if (d->kind[i] != K_LINE) continue;
        free(s->cmd);
        s->cmd = s->mid, s->ncmd = s->nmid, s->mid = NULL, s->nmid = 0;
        s->fill = 0, s->stroke = 1, s->cap = s->join = 1;
        memcpy(s->stroke_rgba, s->fill_rgba, sizeof s->stroke_rgba);
        double w = 0;
        for (int j = 0; j < s->nwidth; j++) w += s->width[j];
        s->stroke_width = (float)(w / s->nwidth);
    }
    if (drawing_flatten(d)) return -1;
    drawing_centre(d);
    return 0;
}

/* the keys of a move: in ink, all of them, or none taken as such */
static int keys_ready(drawing *d, int n) {
    int ink = 1;
    for (int i = 0; i < n; i++) ink &= d[i].kind != NULL;
    for (int i = 0; i < n; i++) {
        if (ink && ink_lines(&d[i])) return -1;
        if (!ink) free(d[i].kind), d[i].kind = NULL, drawing_centre(&d[i]);
    }
    return 0;
}

/* a key from SVG text (kept, so the key can be written back as it is) */
static int drawing_load(drawing *d, const char *text, size_t n, const char *name, char *err, size_t errn) {
    memset(d, 0, sizeof *d);
    d->bg = -1;
    d->text = malloc(n + 1);
    if (!d->text) return -1;
    memcpy(d->text, text, n);
    d->text[n] = 0;
    d->textn = n;
    /* soft shading (vgeom.h) is not in-betweened by lines: its areas are taken as they lie side by side */
    d->flat = soft_off(d->text, n, &d->flatn);
    b1u_svg *s = d->flat ? b1u_svg_parse(d->flat, d->flatn, err, errn) : b1u_svg_parse(d->text, n, err, errn);
    if (!s) return -1;
    b1u_svg_stats(s, &d->info);
    d->sh = b1u_svg_shapes(s, &d->nsh);
    b1u_svg_free(s);
    if (drawing_flatten(d)) return -1;
    double vw = d->info.viewbox[2], vh = d->info.viewbox[3];
    d->diag = sqrt(vw * vw + vh * vh);
    if (!(d->diag > 0)) {
        snprintf(err, errn, "%s: the drawing has no size", name);
        return -1;
    }
    /* the paper: the first shape, filled, closed, covering nearly all of the canvas */
    if (d->nsh > 0 && d->sh[0].fill && !d->sh[0].stroke && d->sp0[1] - d->sp0[0] == 1 && d->sp[0].closed) {
        double x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30;
        for (int i = 0; i < d->sp[0].n; i++) {
            pt q = d->sp[0].p[i];
            x0 = fmin(x0, q.x), y0 = fmin(y0, q.y), x1 = fmax(x1, q.x), y1 = fmax(y1, q.y);
        }
        double vx = d->info.viewbox[0], vy = d->info.viewbox[1];
        if (x0 <= vx + vw * 0.01 && y0 <= vy + vh * 0.01 && x1 >= vx + vw * 0.99 && y1 >= vy + vh * 0.99) d->bg = 0;
    }
    d->kind = ink_kinds(d);
    drawing_centre(d);
    return 0;
}

/* m points evenly spaced by arc length along q[0..n-1], from its first point to its last; for a
 * closed polyline (it ends back on its start) m points once round, the start not repeated */
static void resample(const pt *q, int n, int closed, int m, pt *out) {
    if (m <= 0) return;
    if (n < 2) {
        for (int i = 0; i < m; i++) out[i] = q[0];
        return;
    }
    double L = 0;
    for (int i = 1; i < n; i++) L += plen(psub(q[i], q[i - 1]));
    int segs = closed ? m : m - 1;
    int j = 0;
    double acc = 0;
    for (int i = 0; i < m; i++) {
        double target = segs > 0 ? L * i / segs : 0;
        double sl = plen(psub(q[j + 1], q[j]));
        while (j < n - 2 && acc + sl < target) {
            acc += sl;
            j++;
            sl = plen(psub(q[j + 1], q[j]));
        }
        double t = sl > 0 ? clampd((target - acc) / sl, 0, 1) : 0;
        out[i] = plerp(q[j], q[j + 1], t);
    }
    if (!closed && m >= 2) out[m - 1] = q[n - 1];
}

/* ---------------------------------------------------------------- tracks */

enum { TK_PAIR = 0, TK_APPEAR, TK_VANISH };

typedef struct {
    int kind;
    int closed;
    int n;
    pt *pa, *pb; /* the samples in the first key and in the second (for a line only one key has,
                  * where it would be in the other) */
    int sa, sb;  /* the shapes in the two keys, or -1 */
    int h0, t0;  /* a pair: samples before h0 and after t0 have no counterpart (they shrink away) */
    int *sk;     /* a pair the second key draws as strokes of more than one look (a brow heavy in part),
                  * or with a gap in it: the shape of each sample there, and ~shape in a gap, which is
                  * drawn in the first key's half alone; NULL where all of it has the look of sb */
    int lk;      /* a whole line drawn for one the other key's lid cuts: the shape of that one, whose
                  * look it has there, or -1 */
    /* where the samples ride: on the segment between vertices v0 and v1, at (al, be) along and
     * across it in each key (mode 0), or offset (al, be) from v0 (mode 1) */
    int *v0, *v1;
    unsigned char *mode;
    double *ala, *bea, *alb, *beb;
    /* a line only one key has rides the paired lines round it (mode 3): per sample, IB_K vertices
     * of the motion near it in that key and their weights */
    int *anc;
    double *aw;
    unsigned char lid; /* a pair of lids, paired along the eye: 1 an eye that shuts (the first key's
                        * open), 2 one that opens */
    unsigned char half; /* a pair of lids over an eye both keys show (half shut in one) and draw too
                         * differently to be drawn as one: each key's is in its own half of the move */
    unsigned char ring; /* a closed line of the first key paired along part of its length only:
                         * opened at its stretch without a partner (the samples after t0), drawn
                         * whole and closed in the first key's half */
    int eye;           /* a line of an eye that goes as one: which eye (1 on), or 0 */
    unsigned char *who; /* a line of an eye that looks aside under a lid that stays: per sample, 0 where both
                         * keys draw it, 1 where the first alone does, 2 where the second alone does: there
                         * the lid cuts it, where it is in each drawing (under_visible) */
    double *lim;        /* and how far under that lid it can be there in either key (two a sample), or IB_NOLID */
    int over;           /* the lid over that eye: the eye's number, or 0 */
    unsigned char *edge; /* and its samples on the lid's edge */
    int ord;           /* drawn where this shape of A is (a whole line drawn for the cut one of A), or -1 */
    unsigned char tone; /* a tone's outline, under the lines: they carry it, and it carries nothing */
    unsigned char hide; /* a pair that is not drawn: it only says how things move (gone once the motion is built) */
    double *wd;        /* a line in ink: how wide it is at each sample in the two keys (two a sample) */
    unsigned char rim; /* not a line: an outline of a solid of one key (rims_build), which lines and colours keep to */
    double *rv;        /* a line one key has: per sample, when a lid sweeping over it uncovers it
                        * (appearing) or covers it (going), or -2 where none does */
    int nrv;
    struct {
        int t, r0, r1; /* a piece of a line of B whose rest is paired: on each side of it, the track the
                        * rest is in (1 more than its number, 0: none) and which samples of that */
    } by[2];
} track;

enum { IB_K = 12 };

/* the class of a sample that pairs with nothing */
enum { IB_ALONE = 1 << 20 };

/* the partner of a sample where its line parts (part_runs) */
enum { IB_PART = -2 };

/* the bits (sset.bar) that keep an eye that looks aside under a lid that stays, and all else, each to its own */
enum { IB_EYE = 16, IB_REST = 32 };

/* how far under a lid something is that no lid is over */
static const double IB_NOLID = 1e300;

static void track_free(track *t) {
    free(t->pa), free(t->pb), free(t->v0), free(t->v1), free(t->mode), free(t->ala), free(t->bea), free(t->alb), free(t->beb);
    free(t->anc), free(t->aw), free(t->rv), free(t->sk), free(t->who), free(t->lim), free(t->edge), free(t->wd);
    memset(t, 0, sizeof *t);
}

typedef struct {
    track *t;
    int n, cap;
} trackv;

static track *tv_add(trackv *v) {
    track *nt = xgrow(v->t, &v->cap, v->n + 1, sizeof(track));
    if (!nt) return NULL;
    v->t = nt;
    track *t = &v->t[v->n++];
    memset(t, 0, sizeof *t);
    t->sa = t->sb = -1;
    t->ord = t->lk = -1;
    return t;
}

static int track_alloc(track *t, int n) {
    t->n = n;
    t->pa = calloc((size_t)n, sizeof(pt));
    t->pb = calloc((size_t)n, sizeof(pt));
    return t->pa && t->pb ? 0 : -1;
}

/* two shapes whose lines have one weight and shade (a line in ink has its widths sample by sample) */
static int same_look(const b1u_svg_shape *a, const b1u_svg_shape *b) {
    if (a->nwidth && b->nwidth) return 1;
    return a->stroke == b->stroke && a->stroke_width == b->stroke_width && !memcmp(a->stroke_rgba, b->stroke_rgba, sizeof a->stroke_rgba);
}

/* the look of a pair along it (sk), where the second key draws it as strokes of more than one look
 * (part of a brow heavy, the rest light) or leaves a gap in it: at[k] is that key's shape sample k
 * lies on, or -1, or IB_PART. Each sample gets the shape whose look it turns to, one that lies on
 * none that of the nearest on the line that does, and fewer than four in a row that of the longer
 * stretch beside them. A run that lies on none, between two that do, is the first key's alone
 * (~shape) where it is gap samples or more, or where the line parts (part_runs). Returns -1 when out
 * of memory. */
static int track_looks(track *t, const drawing *B, const int *at, int gap) {
    int n = t->n, any = 0, w = t->closed;
    if (t->sb < 0) return 0;
    for (int k = 0; k < n && !any; k++) any = at[k] < 0 ? w || (k > t->h0 && k < t->t0) : !same_look(&B->sh[at[k]], &B->sh[t->sb]);
    if (!any) return 0;
    int *sk = t->sk = malloc(sizeof(int) * (size_t)n);
    if (!sk) return -1;
    for (int k = 0; k < n; k++) {
        int a = -1;
        for (int d = 0; d < n && a < 0; d++) {
            int i = k - d, j = k + d;
            if (w) i = (i + n) % n, j %= n;
            if (i >= 0 && at[i] >= 0) a = at[i];
            else if (j < n && at[j] >= 0) a = at[j];
        }
        sk[k] = a < 0 || same_look(&B->sh[a], &B->sh[t->sb]) ? t->sb : a;
        for (int i = 0; i < k; i++)
            if (same_look(&B->sh[sk[i]], &B->sh[sk[k]])) {
                sk[k] = sk[i];
                break;
            }
    }
    for (;;) {
        int s0 = 0, best = -1, bl = 4, bb = 0;
        if (w)
            while (s0 < n && sk[s0] == sk[(s0 + n - 1) % n]) s0++;
        if (s0 == n) break;
        for (int k = 0, pl = 0; k < n;) {
            int l = 1, r = sk[(s0 + k) % n];
            while (k + l < n && sk[(s0 + k + l) % n] == r) l++;
            if (l < bl && l < n) {
                int nl = 0, f = k + l; /* the stretch after it */
                if (f < n || w)
                    while (nl < n && (w || f + nl < n) && sk[(s0 + f + nl) % n] == sk[(s0 + f) % n]) nl++;
                if (w && !k) pl = nl; /* round a ring both are beside it: either will do */
                best = s0 + k, bl = l, bb = nl > pl ? sk[(s0 + f) % n] : sk[(s0 + k + n - 1) % n];
            }
            pl = l, k += l;
        }
        if (best < 0) break;
        for (int i = 0; i < bl; i++) sk[(best + i) % n] = bb;
    }
    for (int s = 0; s < n && !(t->ring || (t->closed && t->sb >= 0 && B->sh[t->sb].fill)); s++) {
        int l = 0, part = 0;
        if (at[s] >= 0 || (w ? at[(s + n - 1) % n] < 0 : s <= t->h0 || at[s - 1] < 0)) continue;
        for (; l < n && (w || s + l < n) && at[(s + l) % n] < 0; l++) part |= at[(s + l) % n] == IB_PART;
        if ((l >= gap || part) && l < n && (w || s + l <= t->t0))
            for (int i = 0; i < l; i++) sk[(s + i) % n] = ~sk[(s + i) % n];
    }
    any = 0;
    for (int k = 1; k < n; k++) any |= sk[k] != sk[0];
    if (!any && sk[0] >= 0) t->sb = sk[0], free(t->sk), t->sk = NULL;
    return 0;
}

/* one subpath of each key as a pair: segment by segment when they are built of the same
 * commands, else by arc length, the second turned and shifted to fit the first best */
static int pair_subpaths(track *t, const subp *a, const subp *b, double step) {
    t->kind = TK_PAIR;
    t->closed = a->closed;
    t->sa = a->shape;
    t->sb = b->shape;
    int same = a->nseg == b->nseg && a->closed == b->closed;
    for (int s = 0; same && s < a->nseg; s++) same = a->op[s] == b->op[s];
    if (same) {
        int total = 0;
        int *k = malloc(sizeof(int) * (size_t)a->nseg);
        if (!k) return -1;
        for (int s = 0; s < a->nseg; s++) {
            double la = 0, lb = 0;
            for (int i = a->seg[s] + 1; i <= a->seg[s + 1]; i++) la += plen(psub(a->p[i], a->p[i - 1]));
            for (int i = b->seg[s] + 1; i <= b->seg[s + 1]; i++) lb += plen(psub(b->p[i], b->p[i - 1]));
            k[s] = (int)ceil(fmax(la, lb) / step);
            if (k[s] < 1) k[s] = 1;
            total += k[s];
        }
        int n = total + (a->closed ? 0 : 1);
        if (track_alloc(t, n)) {
            free(k);
            return -1;
        }
        pt *tmp = malloc(sizeof(pt) * (size_t)(total + 2));
        if (!tmp) {
            free(k);
            return -1;
        }
        int at = 0;
        for (int s = 0; s < a->nseg; s++) {
            resample(a->p + a->seg[s], a->seg[s + 1] - a->seg[s] + 1, 0, k[s] + 1, tmp);
            size_t ks = (size_t)(k[s] > 0 ? k[s] : 0);
            memcpy(t->pa + at, tmp, sizeof(pt) * ks);
            resample(b->p + b->seg[s], b->seg[s + 1] - b->seg[s] + 1, 0, k[s] + 1, tmp);
            memcpy(t->pb + at, tmp, sizeof(pt) * ks);
            at += k[s];
        }
        if (!a->closed) {
            t->pa[at] = a->p[a->n - 1];
            t->pb[at] = b->p[b->n - 1];
        }
        free(tmp);
        free(k);
    } else {
        int m = (int)ceil(fmax(a->len, b->len) / step) + (a->closed ? 0 : 1);
        if (m < (a->closed ? 3 : 2)) m = a->closed ? 3 : 2;
        if (track_alloc(t, m)) return -1;
        resample(a->p, a->n, a->closed, m, t->pa);
        resample(b->p, b->n, b->closed && a->closed, m, t->pb);
        if (!a->closed) {
            double keep = pd2(t->pa[0], t->pb[0]) + pd2(t->pa[m - 1], t->pb[m - 1]);
            double flip = pd2(t->pa[0], t->pb[m - 1]) + pd2(t->pa[m - 1], t->pb[0]);
            if (flip < keep)
                for (int i = 0; i < m / 2; i++) {
                    pt x = t->pb[i];
                    t->pb[i] = t->pb[m - 1 - i];
                    t->pb[m - 1 - i] = x;
                }
        } else {
            /* the turn and start that fit best, centres aside */
            pt ca = P(0, 0), cb = P(0, 0);
            for (int i = 0; i < m; i++) ca = padd(ca, t->pa[i]), cb = padd(cb, t->pb[i]);
            ca = pmul(ca, 1.0 / m), cb = pmul(cb, 1.0 / m);
            int stride = m > 96 ? m / 64 : 1;
            double best = 1e300;
            int bs = 0, bd = 1;
            for (int dir = 1; dir >= -1; dir -= 2)
                for (int s = 0; s < m; s++) {
                    double e = 0;
                    for (int i = 0; i < m && e < best; i += stride) {
                        int j = ((dir * i + s) % m + m) % m;
                        e += pd2(psub(t->pa[i], ca), psub(t->pb[j], cb));
                    }
                    if (e < best) best = e, bs = s, bd = dir;
                }
            pt *rb = malloc(sizeof(pt) * (size_t)m);
            if (!rb) return -1;
            for (int i = 0; i < m; i++) rb[i] = t->pb[((bd * i + bs) % m + m) % m];
            memcpy(t->pb, rb, sizeof(pt) * (size_t)m);
            free(rb);
        }
    }
    t->h0 = 0;
    t->t0 = t->n - 1;
    return 0;
}

/* ---------------------------------------------------------------- geometry: registration */

/* what is on the two sides of a line where a sample is, in keys in ink (sides_build): the colours there, a
 * bit for each of the few the two keys have between them that is near it, SIDE_SOLID a solid's, SIDE_ANY
 * when it is not known; 0: no matter. l is to the left of the way the samples run, r to the right. */
typedef struct {
    unsigned short l, r;
    unsigned char ink; /* and its ink: 1 dark, 2 light, both bits in between */
} sides;

enum { SIDE_SOLID = 1 << 15, SIDE_ANY = 65535, INK_ANY = 3 };
static const sides SIDES_ANY = {SIDE_ANY, SIDE_ANY, INK_ANY};

/* whether two samples can be of one line, by their sides: on one side at least it looks the same (what a
 * line borders on changes as things move, but not on both sides at once; the two edges of an arm have
 * their skin on the other side); and by their ink (a wall's pale lines are no figure's outlines). with: the two
 * run the same way */
static int sides_go(sides a, sides b, int with) { return (a.ink & b.ink) && (with ? (a.l & b.l) | (a.r & b.r) : (a.l & b.r) | (a.r & b.l)); }

/* samples every `step` units along a drawing's subpaths, with unit tangents */
typedef struct {
    pt *p, *t;
    int *sub; /* the subpath of each sample */
    int n;
    int *s0, *sn; /* per subpath: first sample and count (0 when left out) */
    unsigned char *closed;
    int *per; /* per subpath: the samples once round a ring (a closed line, or an open one that
               * ends within three samples of where it starts, as traced line art draws a
               * ring), else 0 */
    unsigned char *bar; /* a sample pairs with none of the other key's that shares a bit of it (lid_split) */
    sides *sd; /* keys in ink: what is on each sample's two sides; else NULL */
    unsigned short *cov; /* with sd: the colours in each cell, a sample spacing wide, and those round it (as in sides) */
    int *part;           /* with sd: the painted parts on each sample's left and right (parts), -1 none */
    const int *psize;    /* and how large each is */
    int cw, ch;
    double ccs; /* a cell's size (the first is at the frame's corner) */
    int nsub;
    double box[4]; /* the frame: left, top, right, bottom */
} sset;

static sides side_at(const sset *S, int i) { return S->sd ? S->sd[i] : SIDES_ANY; }

static void sset_free(sset *s) {
    free(s->p), free(s->t), free(s->sub), free(s->s0), free(s->sn), free(s->closed), free(s->per), free(s->bar), free(s->sd), free(s->cov), free(s->part);
    memset(s, 0, sizeof *s);
}

static int sset_build(sset *S, const drawing *d, const unsigned char *use, double step) {
    memset(S, 0, sizeof *S);
    for (int k = 0; k < 4; k++) S->box[k] = d->info.viewbox[k] + (k > 1 ? d->info.viewbox[k - 2] : 0);
    S->nsub = d->nsp;
    S->s0 = calloc((size_t)d->nsp + 1, sizeof(int));
    S->sn = calloc((size_t)d->nsp + 1, sizeof(int));
    S->closed = calloc((size_t)d->nsp + 1, 1);
    S->per = calloc((size_t)d->nsp + 1, sizeof(int));
    if (!S->s0 || !S->sn || !S->closed || !S->per) return -1;
    for (int i = 0; i < d->nsp; i++) S->closed[i] = (unsigned char)d->sp[i].closed;
    int total = 0;
    for (int i = 0; i < d->nsp; i++) {
        if (!use[i]) continue;
        const subp *q = &d->sp[i];
        int m = (int)ceil(q->len / step) + (q->closed ? 0 : 1);
        if (m < (q->closed ? 3 : 2)) m = q->closed ? 3 : 2;
        S->s0[i] = total;
        S->sn[i] = m;
        total += m;
    }
    S->p = malloc(sizeof(pt) * (size_t)(total + 1));
    S->t = malloc(sizeof(pt) * (size_t)(total + 1));
    S->sub = malloc(sizeof(int) * (size_t)(total + 1));
    S->bar = calloc((size_t)total + 1, 1);
    if (!S->p || !S->t || !S->sub || !S->bar) return -1;
    S->n = total;
    for (int i = 0; i < d->nsp; i++) {
        if (!S->sn[i]) continue;
        const subp *q = &d->sp[i];
        int m = S->sn[i], o = S->s0[i];
        resample(q->p, q->n, q->closed, m, S->p + o);
        for (int k = 0; k < m; k++) {
            int a = k - 1, b = k + 1;
            if (q->closed) a = (a + m) % m, b = b % m;
            else {
                if (a < 0) a = 0;
                if (b >= m) b = m - 1;
            }
            S->t[o + k] = pnorm(psub(S->p[o + b], S->p[o + a]));
            S->sub[o + k] = i;
        }
        if (q->closed) S->per[i] = m;
        else if (m >= 8 && pd2(S->p[o], S->p[o + m - 1]) <= 9 * step * step) S->per[i] = m - 1;
    }
    return 0;
}

/* points in a uniform grid of cells, for nearest-neighbour queries */
typedef struct {
    double x0, y0, cs;
    int gw, gh;
    int *start, *idx;
} grid;

static void grid_free(grid *g) {
    free(g->start), free(g->idx);
    memset(g, 0, sizeof *g);
}

static int grid_cell(const grid *g, double v, double o, int n) {
    double c = floor((v - o) / g->cs);
    return c < 0 ? 0 : c >= n ? n - 1 : (int)c;
}

static int grid_build(grid *g, const pt *p, int n, double cs) {
    memset(g, 0, sizeof *g);
    double x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30;
    for (int i = 0; i < n; i++) x0 = fmin(x0, p[i].x), y0 = fmin(y0, p[i].y), x1 = fmax(x1, p[i].x), y1 = fmax(y1, p[i].y);
    if (n == 0) x0 = y0 = x1 = y1 = 0;
    for (;;) {
        g->gw = (int)((x1 - x0) / cs) + 1;
        g->gh = (int)((y1 - y0) / cs) + 1;
        if ((double)g->gw * g->gh <= 4e6) break;
        cs *= 1.5;
    }
    g->x0 = x0, g->y0 = y0, g->cs = cs;
    g->start = calloc((size_t)g->gw * g->gh + 1, sizeof(int));
    g->idx = malloc(sizeof(int) * (size_t)(n + 1));
    if (!g->start || !g->idx) return -1;
    for (int i = 0; i < n; i++) g->start[grid_cell(g, p[i].y, y0, g->gh) * g->gw + grid_cell(g, p[i].x, x0, g->gw) + 1]++;
    for (int c = 0; c < g->gw * g->gh; c++) g->start[c + 1] += g->start[c];
    int *fill = malloc(sizeof(int) * (size_t)g->gw * g->gh);
    if (!fill) return -1;
    memcpy(fill, g->start, sizeof(int) * (size_t)g->gw * g->gh);
    for (int i = 0; i < n; i++) g->idx[fill[grid_cell(g, p[i].y, y0, g->gh) * g->gw + grid_cell(g, p[i].x, x0, g->gw)]++] = i;
    free(fill);
    return 0;
}

/* the nearest point within maxr whose tangent runs within acos(mincos) of t (either way), (cls !=
 * NULL) whose class is c, (bar != NULL) whose bar shares no bit with m and (sd != NULL) whose sides go
 * with qs; -1 when there is none. Ties go to the lower index. */
static int grid_nnb(const grid *g, const pt *p, const pt *tan, const int *cls, int c, const unsigned char *bar, unsigned char m, const sides *sd,
                    sides qs, pt q, pt t, double maxr, double mincos) {
    if (!g->gw) return -1;
    int cx = grid_cell(g, q.x, g->x0, g->gw), cy = grid_cell(g, q.y, g->y0, g->gh);
    int rmax = (int)ceil(maxr / g->cs) + 1;
    double best = maxr * maxr;
    int bi = -1;
    for (int r = 0; r <= rmax; r++) {
        if (r >= 2 && ((r - 1) * g->cs) * ((r - 1) * g->cs) > best) break;
        for (int yy = cy - r; yy <= cy + r; yy++) {
            if (yy < 0 || yy >= g->gh) continue;
            int ring = yy == cy - r || yy == cy + r;
            for (int xx = cx - r; xx <= cx + r; xx += ring ? 1 : 2 * r) {
                if (xx >= 0 && xx < g->gw) {
                    int cell = yy * g->gw + xx;
                    for (int k = g->start[cell]; k < g->start[cell + 1]; k++) {
                        int i = g->idx[k];
                        if ((cls && cls[i] != c) || (bar && (bar[i] & m))) continue;
                        double d = pd2(p[i], q);
                        if (d > best || (d == best && i > bi && bi >= 0)) continue;
                        if (tan) {
                            double along = pdot(tan[i], t);
                            if (fabs(along) < mincos || (sd && !sides_go(sd[i], qs, along > 0))) continue;
                        }
                        best = d, bi = i;
                    }
                }
                if (r == 0) break;
            }
        }
    }
    return bi;
}

static int grid_nn(const grid *g, const pt *p, const pt *tan, const int *cls, int c, pt q, pt t, double maxr, double mincos) {
    return grid_nnb(g, p, tan, cls, c, NULL, 0, NULL, SIDES_ANY, q, t, maxr, mincos);
}

/* the same of O's samples (g over them) for sample i of S, at q and running t: one that its sides go with */
static int grid_like(const grid *g, const sset *O, const int *cls, int c, const sset *S, int i, pt q, pt t, double maxr, double mincos) {
    return grid_nnb(g, O->p, O->t, cls, c, NULL, 0, O->sd, side_at(S, i), q, t, maxr, mincos);
}

/* the k nearest points to q (all of them when there are fewer), nearest first, ties to the lower
 * index: their indices in idx and squared distances in d2; returns how many */
static int grid_knn(const grid *g, const pt *p, pt q, int k, int *idx, double *d2) {
    if (!g->gw || k <= 0) return 0;
    int cx = grid_cell(g, q.x, g->x0, g->gw), cy = grid_cell(g, q.y, g->y0, g->gh);
    int rmax = g->gw > g->gh ? g->gw : g->gh, m = 0;
    for (int r = 0; r <= rmax; r++) {
        if (m == k && r >= 2 && ((r - 1) * g->cs) * ((r - 1) * g->cs) > d2[m - 1]) break;
        for (int yy = cy - r; yy <= cy + r; yy++) {
            if (yy < 0 || yy >= g->gh) continue;
            int ring = yy == cy - r || yy == cy + r;
            for (int xx = cx - r; xx <= cx + r; xx += ring ? 1 : 2 * r) {
                if (xx >= 0 && xx < g->gw) {
                    int cell = yy * g->gw + xx;
                    for (int c = g->start[cell]; c < g->start[cell + 1]; c++) {
                        int i = g->idx[c];
                        double d = pd2(p[i], q);
                        if (m == k && (d > d2[m - 1] || (d == d2[m - 1] && i > idx[m - 1]))) continue;
                        int z = m < k ? m++ : m - 1;
                        while (z > 0 && (d2[z - 1] > d || (d2[z - 1] == d && idx[z - 1] > i))) d2[z] = d2[z - 1], idx[z] = idx[z - 1], z--;
                        d2[z] = d, idx[z] = i;
                    }
                }
                if (r == 0) break;
            }
        }
    }
    return m;
}

/* complex similarity z -> l z + tau, as (lr, li) and (tx, ty) */
typedef struct {
    double lr, li, tx, ty;
} simil;

static pt sim_apply(const simil *s, pt a) { return P(s->lr * a.x - s->li * a.y + s->tx, s->li * a.x + s->lr * a.y + s->ty); }

/* the way back */
static simil sim_back(const simil *s) {
    double m = s->lr * s->lr + s->li * s->li;
    simil b = {s->lr / m, -s->li / m, 0, 0};
    pt t = sim_apply(&b, P(s->tx, s->ty));
    b.tx = -t.x, b.ty = -t.y;
    return b;
}

/* b, then a */
static simil sim_after(const simil *a, const simil *b) {
    pt t = sim_apply(a, P(b->tx, b->ty));
    return (simil){a->lr * b->lr - a->li * b->li, a->lr * b->li + a->li * b->lr, t.x, t.y};
}

/* the similarity that maps a to b best (weighted least squares), its scale kept in [lo, hi] */
static simil procrustes(const pt *a, const pt *b, const double *w, int n, double lo, double hi) {
    simil s = {1, 0, 0, 0};
    double sw = 0, ax = 0, ay = 0, bx = 0, by = 0;
    for (int i = 0; i < n; i++) {
        double wi = w ? w[i] : 1;
        sw += wi, ax += wi * a[i].x, ay += wi * a[i].y, bx += wi * b[i].x, by += wi * b[i].y;
    }
    if (sw <= 0) return s;
    ax /= sw, ay /= sw, bx /= sw, by /= sw;
    double nr = 0, ni = 0, den = 0;
    for (int i = 0; i < n; i++) {
        double wi = w ? w[i] : 1;
        double px = a[i].x - ax, py = a[i].y - ay, qx = b[i].x - bx, qy = b[i].y - by;
        nr += wi * (px * qx + py * qy);
        ni += wi * (px * qy - py * qx);
        den += wi * (px * px + py * py);
    }
    if (den > 1e-12) {
        s.lr = nr / den, s.li = ni / den;
        double m = sqrt(s.lr * s.lr + s.li * s.li);
        if (m < 1e-12) s.lr = 1, s.li = 0, m = 1;
        double k = m < lo ? lo / m : m > hi ? hi / m : 1;
        s.lr *= k, s.li *= k;
    }
    s.tx = bx - (s.lr * ax - s.li * ay);
    s.ty = by - (s.li * ax + s.lr * ay);
    return s;
}

/* residuals (rx, ry) with weights w at points x, blurred with a Gaussian of width sig over the
 * plane and read back at the points: the smooth part of a displacement field */
static int smooth_field(const pt *x, int n, const double *rx, const double *ry, const double *w, double sig, double *ox, double *oy) {
    double x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30;
    for (int i = 0; i < n; i++) x0 = fmin(x0, x[i].x), y0 = fmin(y0, x[i].y), x1 = fmax(x1, x[i].x), y1 = fmax(y1, x[i].y);
    double cs = sig / 2;
    int gw, gh;
    for (;;) {
        gw = (int)((x1 - x0) / cs) + 3;
        gh = (int)((y1 - y0) / cs) + 3;
        if ((double)gw * gh <= 2e6) break;
        cs *= 1.25;
    }
    x0 -= cs, y0 -= cs;
    size_t N = (size_t)gw * gh;
    double *G = calloc(N * 3, sizeof(double)), *T = calloc(N * 3, sizeof(double));
    if (!G || !T) {
        free(G), free(T);
        return -1;
    }
    for (int i = 0; i < n; i++) {
        if (w[i] <= 0) continue;
        double fx = (x[i].x - x0) / cs, fy = (x[i].y - y0) / cs;
        int ix = (int)floor(fx), iy = (int)floor(fy);
        double ax = fx - ix, ay = fy - iy;
        for (int k = 0; k < 4; k++) {
            int gx = ix + (k & 1), gy = iy + (k >> 1);
            if (gx < 0 || gy < 0 || gx >= gw || gy >= gh) continue;
            double wk = ((k & 1) ? ax : 1 - ax) * ((k >> 1) ? ay : 1 - ay) * w[i];
            size_t c = ((size_t)gy * gw + gx) * 3;
            G[c] += wk, G[c + 1] += wk * rx[i], G[c + 2] += wk * ry[i];
        }
    }
    double sc = sig / cs; /* the Gaussian's width in cells */
    int R = (int)ceil(3 * sc);
    double *K = malloc(sizeof(double) * (size_t)(2 * R + 1));
    if (!K) {
        free(G), free(T);
        return -1;
    }
    for (int k = -R; k <= R; k++) K[k + R] = ib_exp(-(double)k * k / (2 * sc * sc));
    for (int y = 0; y < gh; y++) /* rows */
        for (int xg = 0; xg < gw; xg++) {
            double a = 0, b = 0, c = 0;
            for (int k = -R; k <= R; k++) {
                int xx = xg + k;
                if (xx < 0 || xx >= gw) continue;
                size_t q = ((size_t)y * gw + xx) * 3;
                a += K[k + R] * G[q], b += K[k + R] * G[q + 1], c += K[k + R] * G[q + 2];
            }
            size_t o = ((size_t)y * gw + xg) * 3;
            T[o] = a, T[o + 1] = b, T[o + 2] = c;
        }
    for (int y = 0; y < gh; y++) /* columns */
        for (int xg = 0; xg < gw; xg++) {
            double a = 0, b = 0, c = 0;
            for (int k = -R; k <= R; k++) {
                int yy = y + k;
                if (yy < 0 || yy >= gh) continue;
                size_t q = ((size_t)yy * gw + xg) * 3;
                a += K[k + R] * T[q], b += K[k + R] * T[q + 1], c += K[k + R] * T[q + 2];
            }
            size_t o = ((size_t)y * gw + xg) * 3;
            G[o] = a, G[o + 1] = b, G[o + 2] = c;
        }
    for (int i = 0; i < n; i++) {
        double fx = (x[i].x - x0) / cs, fy = (x[i].y - y0) / cs;
        int ix = (int)floor(fx), iy = (int)floor(fy);
        double ax = fx - ix, ay = fy - iy, a = 0, b = 0, c = 0;
        for (int k = 0; k < 4; k++) {
            int gx = ix + (k & 1), gy = iy + (k >> 1);
            if (gx < 0 || gy < 0 || gx >= gw || gy >= gh) continue;
            double wk = ((k & 1) ? ax : 1 - ax) * ((k >> 1) ? ay : 1 - ay);
            size_t q = ((size_t)gy * gw + gx) * 3;
            a += wk * G[q], b += wk * G[q + 1], c += wk * G[q + 2];
        }
        ox[i] = a > 1e-12 ? b / a : 0;
        oy[i] = a > 1e-12 ? c / a : 0;
    }
    free(G), free(T), free(K);
    return 0;
}

static int cmp_dbl(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

/* pieces of A's lines for registration: runs of samples [s0, s0 + n), each moved by its own
 * similarity, tied to the pieces next to them along the line and to the nearest pieces of other
 * lines (at the point c where they come closest) */
typedef struct {
    int s0, n;
} rpiece;

typedef struct {
    int a, b;
    double w;
    pt c;
} redge;

static int cmp_redge(const void *x, const void *y) {
    const redge *p = x, *q = y;
    return p->a != q->a ? p->a - q->a : p->b != q->b ? p->b - q->b : (p->w > q->w ? -1 : p->w < q->w);
}

/* how well a similarity lays A on B, both ways (so shrinking A onto part of B does not pay):
 * the mean squared distance from each sample to the nearest of the other drawing, capped */
static double fit_score(const sset *A, const sset *B, const grid *gb, const simil *s, double cap, double step) {
    int n = A->n, sub = n > 4000 ? n / 2000 : 1;
    pt *q = calloc((size_t)n + 1, sizeof(pt));
    if (!q) return 1e300;
    for (int i = 0; i < n; i++) q[i] = sim_apply(s, A->p[i]);
    grid gq;
    if (grid_build(&gq, q, n, fmax(4 * step, cap / 4))) {
        grid_free(&gq);
        free(q);
        return 1e300;
    }
    double e = 0, c2 = cap * cap;
    int k = 0;
    for (int i = 0; i < n; i += sub, k++) {
        int j = grid_nn(gb, B->p, NULL, NULL, 0, q[i], P(0, 0), cap, 0);
        e += j < 0 ? c2 : pd2(q[i], B->p[j]);
    }
    double ea = k ? e / k : 0;
    int nb = B->n, subb = nb > 4000 ? nb / 2000 : 1;
    e = 0, k = 0;
    for (int j = 0; j < nb; j += subb, k++) {
        int i = grid_nn(&gq, q, NULL, NULL, 0, B->p[j], P(0, 0), cap, 0);
        e += i < 0 ? c2 : pd2(q[i], B->p[j]);
    }
    grid_free(&gq);
    free(q);
    return ea + (k ? e / k : 0);
}

/* how far piece pc of A lies from B's lines under T (whose tangents agree): the mean squared
 * distance of every other sample to the nearest, capped */
static double piece_cost(const sset *A, const sset *B, const grid *gb, const rpiece *pc, const simil *T, double cap) {
    double m = sqrt(T->lr * T->lr + T->li * T->li), e = 0;
    double cr = m > 0 ? T->lr / m : 1, ci = m > 0 ? T->li / m : 0;
    int k = 0;
    for (int i = pc->s0; i < pc->s0 + pc->n; i += 2, k++) {
        pt q = sim_apply(T, A->p[i]);
        int j = grid_like(gb, B, NULL, 0, A, i, q, prot(A->t[i], cr, ci), cap, 0.6);
        e += j < 0 ? cap * cap : pd2(q, B->p[j]);
    }
    return k ? e / k : cap * cap;
}

/* T then a turn by th about T(c) */
static simil turn_after(const simil *T, pt c, double th) {
    double sn, cs;
    ib_sincos(th, &sn, &cs);
    pt cc = sim_apply(T, c);
    simil r;
    r.lr = cs * T->lr - sn * T->li, r.li = sn * T->lr + cs * T->li;
    pt t = prot(P(T->tx - cc.x, T->ty - cc.y), cs, sn);
    r.tx = t.x + cc.x, r.ty = t.y + cc.y;
    return r;
}

/* the smooth field over a start y0 (each sample's turn in rot, to match tangents): the nearest
 * points of B, robustly weighted, smoothed at four shrinking scales (from the lv0-th), six rounds
 * each; y gets the start plus the field. With use, only the samples it marks have a say. rx..dd
 * are work arrays as long as A. */
static void refine_field(const sset *A, const sset *B, const grid *gb, double diag, double step, int lv0, const unsigned char *use, const pt *y0,
                         const pt *rot, pt *y, double *rx, double *ry, double *fx, double *fy, double *ox, double *oy, double *w, double *dd) {
    int n = A->n;
    for (int i = 0; i < n; i++) fx[i] = fy[i] = 0;
    static const double LEVEL[4] = {0.10, 0.05, 0.025, 0.0125};
    for (int lv = lv0; lv < 4; lv++) {
        double sig = fmax(diag * LEVEL[lv], 3 * step);
        for (int it = 0; it < 6; it++) {
            int k = 0;
            for (int i = 0; i < n; i++) {
                pt q = P(y0[i].x + fx[i], y0[i].y + fy[i]);
                pt t = prot(A->t[i], rot[i].x, rot[i].y);
                int j = use && !use[i] ? -1 : grid_like(gb, B, NULL, 0, A, i, q, t, 3 * sig, 0.5);
                if (j < 0) {
                    rx[i] = ry[i] = 0, w[i] = 0;
                    continue;
                }
                rx[i] = B->p[j].x - q.x, ry[i] = B->p[j].y - q.y;
                dd[k++] = sqrt(rx[i] * rx[i] + ry[i] * ry[i]);
                w[i] = 1;
            }
            if (k < 3) break;
            qsort(dd, (size_t)k, sizeof(double), cmp_dbl);
            double med = dd[k / 2] + step;
            for (int i = 0; i < n; i++)
                if (w[i] > 0) {
                    double e = sqrt(rx[i] * rx[i] + ry[i] * ry[i]) / fmax(2.5 * med, sig);
                    w[i] = 1 / (1 + e * e * e * e);
                }
            if (smooth_field(A->p, n, rx, ry, w, sig, ox, oy)) break;
            for (int i = 0; i < n; i++) fx[i] += ox[i], fy[i] += oy[i];
        }
    }
    for (int i = 0; i < n; i++) y[i] = P(y0[i].x + fx[i], y0[i].y + fy[i]);
}

/* a field of displacements on a grid of cells (cs) from (x0, y0), sampled bilinearly */
typedef struct {
    double x0, y0, cs;
    int w, h;
    pt *v;
} bfield;

static pt bfield_at(const bfield *f, pt p) {
    double fx = clampd((p.x - f->x0) / f->cs - 0.5, 0, f->w - 1.001), fy = clampd((p.y - f->y0) / f->cs - 0.5, 0, f->h - 1.001);
    int ix = (int)fx, iy = (int)fy;
    double tx = fx - ix, ty = fy - iy;
    const pt *r0 = f->v + (size_t)iy * f->w + ix, *r1 = r0 + f->w;
    return P((r0[0].x * (1 - tx) + r0[1].x * tx) * (1 - ty) + (r1[0].x * (1 - tx) + r1[1].x * tx) * ty,
             (r0[0].y * (1 - tx) + r0[1].y * tx) * (1 - ty) + (r1[0].y * (1 - tx) + r1[1].y * tx) * ty);
}

/* points splatted into an image of w x h cells (bilinearly), then blurred by a Gaussian of one
 * cell (edges held) */
static void splat_blur(const pt *p, int n, double x0, double y0, double cs, int w, int h, double *im, double *tmp) {
    for (int i = 0; i < w * h; i++) im[i] = 0;
    for (int i = 0; i < n; i++) {
        double fx = (p[i].x - x0) / cs - 0.5, fy = (p[i].y - y0) / cs - 0.5;
        double ffx = floor(fx), ffy = floor(fy), tx = fx - ffx, ty = fy - ffy;
        int ix = (int)ffx, iy = (int)ffy;
        for (int k = 0; k < 4; k++) {
            int xx = ix + (k & 1), yy = iy + (k >> 1);
            double wt = ((k & 1) ? tx : 1 - tx) * ((k >> 1) ? ty : 1 - ty);
            xx = xx < 0 ? 0 : xx >= w ? w - 1 : xx;
            yy = yy < 0 ? 0 : yy >= h ? h - 1 : yy;
            im[yy * w + xx] += wt;
        }
    }
    double k[9], ks = 0;
    for (int i = 0; i < 9; i++) k[i] = ib_exp(-0.5 * (i - 4) * (i - 4)), ks += k[i];
    for (int i = 0; i < 9; i++) k[i] /= ks;
    for (int yy = 0; yy < h; yy++)
        for (int xx = 0; xx < w; xx++) {
            double s = 0;
            for (int j = 0; j < 9; j++) {
                int x = xx + j - 4;
                s += k[j] * im[yy * w + (x < 0 ? 0 : x >= w ? w - 1 : x)];
            }
            tmp[yy * w + xx] = s;
        }
    for (int yy = 0; yy < h; yy++)
        for (int xx = 0; xx < w; xx++) {
            double s = 0;
            for (int j = 0; j < 9; j++) {
                int y = yy + j - 4;
                s += k[j] * tmp[(y < 0 ? 0 : y >= h ? h - 1 : y) * w + xx];
            }
            im[yy * w + xx] = s;
        }
}

/* the normalised correlation of A's block pa (its mean taken off, norm nA) with B's block about
 * cell (cx, cy); -2 where B's block is blank */
enum { BF_R = 4, BF_N = (2 * BF_R + 1) * (2 * BF_R + 1) };
static double block_ncc(const double *pa, double nA, const double *IB, int w, int h, int cx, int cy) {
    double sab = 0, sb = 0, sbb = 0;
    for (int q = 0; q < 2 * BF_R + 1; q++) {
        int y = cy + q - BF_R;
        if (y < 0 || y >= h) continue;
        for (int r = 0; r < 2 * BF_R + 1; r++) {
            int x = cx + r - BF_R;
            if (x < 0 || x >= w) continue;
            double v = IB[y * w + x];
            sab += pa[q * (2 * BF_R + 1) + r] * v, sb += v, sbb += v * v;
        }
    }
    double vb = sbb - sb * sb / BF_N;
    return vb < 1e-12 ? -2 : sab / (nA * sqrt(vb));
}

/* where each part of A went in B, found coarse to fine by matching blocks, as optical flow
 * finds motion in images: A's samples and B's splatted into images and blurred; each cell's
 * block of A (9 x 9 cells) matched to the place in B that looks most like it (normalised
 * correlation, less a little for straying from the nearest guess), to a fraction of a cell by
 * a parabola through the best and its neighbours; then a vector median over each cell's
 * neighbours and a smoothing weighted by how sure each match was. Cells of 4, 2 and 1 times
 * diag / 176; at the first level the guess is no motion, searched a tenth of the diagonal
 * round; at the finer ones a little round each of the coarser level's guesses for the cell and
 * its neighbours, and round no motion, so a line that holds still beside one that moves (hair
 * over a sliding eye) finds its own motion again. The face that slides across a turning head
 * is found by its eyes, nose and mouth together, where the nearest lines would hold it to the
 * hair round it. d gets each of A's samples' displacement. */
static int block_flow(const pt *ap, int na, const pt *bp, int nb, double diag, pt *d) {
    double x0 = 1e300, y0 = 1e300, x1 = -1e300, y1 = -1e300;
    for (int i = 0; i < na; i++) x0 = fmin(x0, ap[i].x), y0 = fmin(y0, ap[i].y), x1 = fmax(x1, ap[i].x), y1 = fmax(y1, ap[i].y);
    for (int i = 0; i < nb; i++) x0 = fmin(x0, bp[i].x), y0 = fmin(y0, bp[i].y), x1 = fmax(x1, bp[i].x), y1 = fmax(y1, bp[i].y);
    double cf = diag / 176;
    for (int i = 0; i < na; i++) d[i] = P(0, 0);
    if (!na || !nb || !(cf > 0)) return 0;
    x0 -= 2 * cf, y0 -= 2 * cf, x1 += 2 * cf, y1 += 2 * cf;
    int maxc = (int)((x1 - x0) / cf) + 2, maxr = (int)((y1 - y0) / cf) + 2;
    if ((double)maxc * maxr > 4e6) return 0; /* far too fine for its size: left to the nearest lines */
    size_t cap = (size_t)maxc * maxr + 1;
    int D = (int)ceil(0.16 * diag / cf) + 4, DW = 2 * D + 1; /* the largest displacement, in the finest cells */
    double *IA = malloc(sizeof(double) * cap), *IB = malloc(sizeof(double) * cap), *tmp = malloc(sizeof(double) * cap);
    double *conf = malloc(sizeof(double) * cap), *sc = malloc(sizeof(double) * (size_t)DW * DW);
    int *stamp = malloc(sizeof(int) * (size_t)DW * DW);
    pt *nw = malloc(sizeof(pt) * cap), *md = malloc(sizeof(pt) * cap), *pr = malloc(sizeof(pt) * cap);
    bfield prev = {0, 0, 0, 0, 0, NULL}, cur = {0, 0, 0, 0, 0, NULL};
    cur.v = malloc(sizeof(pt) * cap), prev.v = malloc(sizeof(pt) * cap);
    int rc = -1;
    if (!IA || !IB || !tmp || !conf || !sc || !stamp || !nw || !md || !pr || !cur.v || !prev.v) goto done;
    for (int i = 0; i < DW * DW; i++) stamp[i] = -1;
    int cellid = 0;
    for (int lv = 2; lv >= 0; lv--) {
        double cs = cf * (1 << lv);
        int w = (int)((x1 - x0) / cs) + 2, h = (int)((y1 - y0) / cs) + 2;
        int Dl = (D >> lv) + 2; /* the largest displacement in this level's cells */
        if (Dl > D) Dl = D;
        splat_blur(ap, na, x0, y0, cs, w, h, IA, tmp);
        splat_blur(bp, nb, x0, y0, cs, w, h, IB, tmp);
        int S = lv == 2 ? (int)ceil(0.10 * diag / cs) : 2;
        cur.x0 = x0, cur.y0 = y0, cur.cs = cs, cur.w = w, cur.h = h;
        for (int yy = 0; yy < h; yy++)
            for (int xx = 0; xx < w; xx++) pr[yy * w + xx] = lv == 2 ? P(0, 0) : bfield_at(&prev, P(x0 + (xx + 0.5) * cs, y0 + (yy + 0.5) * cs));
        for (int yy = 0; yy < h; yy++)
            for (int xx = 0; xx < w; xx++) {
                int c = yy * w + xx;
                nw[c] = pr[c], conf[c] = 0;
                double pa[BF_N], e = 0;
                for (int j = 0; j < 2 * BF_R + 1; j++)
                    for (int i = 0; i < 2 * BF_R + 1; i++) {
                        int y = yy + j - BF_R, x = xx + i - BF_R;
                        double v = x >= 0 && x < w && y >= 0 && y < h ? IA[y * w + x] : 0;
                        pa[j * (2 * BF_R + 1) + i] = v, e += v;
                    }
                if (e < 0.5) continue;
                double m = e / BF_N, nA = 0;
                for (int k = 0; k < BF_N; k++) pa[k] -= m, nA += pa[k] * pa[k];
                if (nA < 1e-12) continue;
                nA = sqrt(nA);
                /* the guesses, in cells: no motion, then the coarser level's for this cell and
                 * its neighbours */
                double gx[10], gy[10];
                int ng = 1;
                gx[0] = gy[0] = 0;
                if (lv < 2)
                    for (int j = -1; j <= 1; j++)
                        for (int i = -1; i <= 1; i++) {
                            int y = yy + j, x = xx + i;
                            if (x < 0 || x >= w || y < 0 || y >= h) continue;
                            gx[ng] = pr[y * w + x].x / cs, gy[ng] = pr[y * w + x].y / cs, ng++;
                        }
                cellid++;
                int bx = 0, by = 0, have = 0;
                double best = -1e300;
                for (int g = 0; g < ng; g++) {
                    int fx = (int)floor(gx[g] + 0.5), fy = (int)floor(gy[g] + 0.5);
                    for (int dy = fy - S; dy <= fy + S; dy++)
                        for (int dx = fx - S; dx <= fx + S; dx++) {
                            if (dx < -Dl || dx > Dl || dy < -Dl || dy > Dl) continue;
                            int k = (dy + D) * DW + (dx + D);
                            if (stamp[k] == cellid) continue;
                            stamp[k] = cellid;
                            double v = block_ncc(pa, nA, IB, w, h, xx + dx, yy + dy);
                            if (v > -1.5) {
                                double pen = 1e300;
                                for (int q = 0; q < ng; q++) pen = fmin(pen, (dx - gx[q]) * (dx - gx[q]) + (dy - gy[q]) * (dy - gy[q]));
                                v -= 0.01 * pen;
                            } else v = -1e300;
                            sc[k] = v;
                            if (v > best) best = v, bx = dx, by = dy, have = 1;
                        }
                }
                if (!have || best < -1e299) continue;
                /* to a fraction of a cell: the scores either side of the best (found if not yet) */
                double side[4];
                for (int z = 0; z < 4; z++) {
                    int dx = bx + (z == 0 ? -1 : z == 1 ? 1 : 0), dy = by + (z == 2 ? -1 : z == 3 ? 1 : 0);
                    side[z] = -1e300;
                    if (dx < -Dl || dx > Dl || dy < -Dl || dy > Dl) continue;
                    int k = (dy + D) * DW + (dx + D);
                    if (stamp[k] != cellid) {
                        stamp[k] = cellid;
                        double v = block_ncc(pa, nA, IB, w, h, xx + dx, yy + dy);
                        if (v > -1.5) {
                            double pen = 1e300;
                            for (int q = 0; q < ng; q++) pen = fmin(pen, (dx - gx[q]) * (dx - gx[q]) + (dy - gy[q]) * (dy - gy[q]));
                            v -= 0.01 * pen;
                        } else v = -1e300;
                        sc[k] = v;
                    }
                    side[z] = sc[k];
                }
                double ox = 0, oy = 0;
                if (side[0] > -1e299 && side[1] > -1e299) {
                    double d2 = side[0] - 2 * best + side[1];
                    if (d2 < 0) ox = clampd(0.5 * (side[0] - side[1]) / d2, -0.5, 0.5);
                }
                if (side[2] > -1e299 && side[3] > -1e299) {
                    double d2 = side[2] - 2 * best + side[3];
                    if (d2 < 0) oy = clampd(0.5 * (side[2] - side[3]) / d2, -0.5, 0.5);
                }
                nw[c] = P((bx + ox) * cs, (by + oy) * cs);
                conf[c] = fmax(best, 0) * fmin(e, 4);
            }
        /* the vector median of the sure neighbours (the one nearest the others, first on a tie) */
        for (int yy = 0; yy < h; yy++)
            for (int xx = 0; xx < w; xx++) {
                int c = yy * w + xx;
                md[c] = nw[c];
                pt v[9];
                int k = 0;
                for (int j = -1; j <= 1; j++)
                    for (int i = -1; i <= 1; i++) {
                        int y = yy + j, x = xx + i;
                        if (x >= 0 && x < w && y >= 0 && y < h && conf[y * w + x] > 0) v[k++] = nw[y * w + x];
                    }
                double bs = 1e300;
                for (int a = 0; a < k; a++) {
                    double s = 0;
                    for (int b = 0; b < k; b++) s += fabs(v[a].x - v[b].x) + fabs(v[a].y - v[b].y);
                    if (s < bs) bs = s, md[c] = v[a];
                }
            }
        /* smoothed three times, each cell's neighbours weighted by how sure they are; a cell with
         * nothing in its block takes its neighbours' */
        for (int it = 0; it < 3; it++) {
            for (int yy = 0; yy < h; yy++)
                for (int xx = 0; xx < w; xx++) {
                    double sx = 0, sy = 0, sw = 0;
                    for (int j = -1; j <= 1; j++)
                        for (int i = -1; i <= 1; i++) {
                            int y = yy + j, x = xx + i;
                            if (x < 0 || x >= w || y < 0 || y >= h) continue;
                            double wt = (conf[y * w + x] + 1e-4) * (i || j ? 0.5 : 1);
                            sx += wt * md[y * w + x].x, sy += wt * md[y * w + x].y, sw += wt;
                        }
                    int c = yy * w + xx;
                    pt a = P(sx / sw, sy / sw);
                    cur.v[c] = conf[c] > 0 ? P(0.5 * md[c].x + 0.5 * a.x, 0.5 * md[c].y + 0.5 * a.y) : a;
                }
            memcpy(md, cur.v, sizeof(pt) * (size_t)w * h);
        }
        bfield t = prev;
        prev = cur, cur = t;
    }
    for (int i = 0; i < na; i++) d[i] = bfield_at(&prev, ap[i]);
    rc = 0;
done:
    free(IA), free(IB), free(tmp), free(conf), free(sc), free(stamp), free(nw), free(md), free(pr), free(cur.v), free(prev.v);
    return rc;
}

/* ---- the lines' moves, chosen together
 *
 * A smooth field and the pieces' own fits take each line to what lies nearest, so where two
 * things side by side go different ways (a face that slides down inside a head whose outline
 * holds still, as it nods; a lock of hair over a brow) the lines of one are pulled onto the
 * other's. Here both drawings are cut into pieces of line, and the pieces' moves are chosen
 * together, for the least of
 *   - how far each piece, moved, lies from the other drawing's nearest line that runs its way
 *     (squared, a sample at a time, cut off: a line the other key has not costs so much and no
 *     more, wherever it goes), and
 *   - how differently two pieces that lie near each other, or follow on along a line, move where
 *     they meet (squared, cut off: things may part, and that costs so much and no more).
 * A piece may take any move on a grid round the whole drawing's, or go where one of the other
 * placements has it (a limb the pieces swung about its joint, what the blocks' flow or the smooth
 * field carried further than the grid reaches). The least cost is found by sequential
 * tree-reweighted message passing (V. Kolmogorov, 2006).
 *
 * It is solved from both drawings, each on its own. Then each once more from the other's answer,
 * and where the two answers differ, the one that costs both drawings less stands, a region at a
 * time (joint_choose). A line has a partner when it leads to a line that leads back to it. Then
 * twice more: what has a partner is taken, a line without one looks only among what is not, and
 * each drawing's lines hear where the other's that lead to them would have them go. */

/* two pieces that lie near each other or follow on along a line: how strongly they are tied, and
 * the sample of each where they come nearest */
typedef struct {
    int a, b, ia, ib;
    float w;
} jtie;

typedef struct {
    double d;
    int k, ia, ib;
} jnear;

static int cmp_jnear(const void *x, const void *y) {
    const jnear *p = x, *q = y;
    return p->d != q->d ? (p->d < q->d ? -1 : 1) : p->k - q->k;
}

static int cmp_jtie(const void *x, const void *y) {
    const jtie *p = x, *q = y;
    return p->a != q->a ? p->a - q->a : p->b != q->b ? p->b - q->b : p->w != q->w ? (p->w > q->w ? -1 : 1) : p->ia != q->ia ? p->ia - q->ia : p->ib - q->ib;
}

enum {
    JT_R = 16, /* the grid of moves: so many cells out each way */
    JT_NL = 2 * JT_R + 1,
    JT_GRID = JT_NL * JT_NL,
    JT_PANS = 3, /* the moves much of the drawing shares, at most (shared_moves) */
    JT_OWN = 4,  /* the moves of its own a piece has, at most (jside_things) */
    JT_WHOLE = 6, /* and those things make as a whole (thing_moves) */
    JT_ALL = JT_PANS + JT_WHOLE, /* those any piece may make */
    JT_PL = 3 + JT_OWN + JT_ALL, /* and the other placements, those among them */
    JT_L = JT_GRID + JT_PL,
    JT_WAYS = 12,  /* the ways a line can run, 15 degrees apart */
    JT_PAD = 15,   /* room round a grid while a message is made: rows before and after it, cells after each row */
    JT_ROW = JT_NL + JT_PAD,
    JT_NEAR = 6,   /* the pieces of other lines a piece is tied to */
    JT_ROUND = 48, /* and those round it that tell how it goes (jside_things) */
    JT_IN = 128,   /* the maps a sample looks in, at most (jmaps_for) */
    JT_KIND = 64,  /* what one costs more there on a line of the other kind, in 255ths of the cut's (jmaps) */
    JT_MOST = 3000 /* the pieces of a drawing, at most (some 45 kB of messages each) */
};

/* what the moves are measured by: a sample's step along its line and the line spacing; a cell of
 * the grid of moves; how far from a line a sample is on none; how far apart two moves are when
 * they are no nearer than any other two; and, for each sample, a sample's distance squared
 * weighing one: a tie's weight, and that of the move itself (a line that may slide along another
 * for nothing stays where it is) */
typedef struct {
    double step, h, st, cut, tear, tie, still;
} jset;

/* the moves much of the drawing shares, from the first key to the second (shared_moves), and where they take
 * each key's places in the drawing at hand (layers_at) */
typedef struct {
    simil s[JT_PANS], at[2][JT_PANS];
    int n;
} layers;

/* what a piece of line is the edge of, in keys in ink: the painted parts on its left and right (-1: none), and how
 * far it is each one's own. An outline is the edge of what it goes round, not of what is seen past it: of the side known
 * to cover the other (sides_owned), or else of the smaller of the two, and less of the other the larger that is */
typedef struct {
    int part[2];
    float own[2];
} jedge;

/* the maps of b's lines for keys in ink, by which way a line runs (twice JT_WAYS: the way back is
 * JT_WAYS on) and what is on its left as it does: for each such pair the squared distance from each cell
 * to the nearest, in 255ths of the cut's. A line's right is the left of its way back. The outline of a thing
 * (something else on its other side) and the lines drawn inside it are two kinds, each with maps of its own: one
 * can become the other, when what is behind turns out to have the same colour, but where there is one of its own
 * kind to go to, a line goes there. */
typedef struct {
    unsigned char *map;
    int slot[2][17]; /* where in map the colours' maps are, a bit's each, of outlines and of lines inside, and last (with
                      * the first) every line's; -1: none */
    int inks;        /* 2: each twice, the dark lines' and the pale ones' */
} jmaps;

/* and all there is to see in the other key's drawing, to look up how a piece would lie there: those maps and the colours in
 * each cell (cover_map), cs wide from x0, y0 */
typedef struct {
    jmaps M;
    unsigned short *cov;
    pt way[JT_WAYS];
    double x0, y0, cs;
    int w, h;
} jview;

/* one drawing's side of it */
typedef struct {
    const sset *S;
    const pt *p, *t;           /* its samples as the whole's move places them, and the way they run */
    const unsigned char *fill; /* each line: the outline of a fill, not a stroke */
    int *cls;                  /* the same for each sample */
    int np, npan;
    simil pan[JT_ALL];         /* the moves much of the drawing shares, or a thing makes as a whole: its last npan placements */
    jview see;                 /* (keys in ink) */
    int *nb, *nn;              /* and the pieces round each, JT_ROUND at most: which, how many, and how much each weighs */
    float *nw;
    simil *go;                 /* each piece's own moves, JT_OWN each: the placements from go0 on */
    int go0;
    float *like_all;           /* and how well each move any piece may make (its last placements) does (jside_like) */
    float *like_round;         /* how well each shift of the grid suits what is round each piece: how much of what of it can be seen
                                * there it lays on lines (keys in ink) */
    simil own;                 /* takes p back to where the samples are in their key */
    pt *q[JT_PL], *u[JT_PL];   /* the samples where each other placement has them, and the way they run there */
    unsigned short *in;        /* each piece: the placements that have it (a bit each) */
    int npc, ne;
    int *ps, *pn, *pid;        /* each piece's first sample and how many; each sample's piece */
    int *like;                 /* a sample whose move each sample takes: itself, but for a line too short to be a piece */
    jedge *edge;               /* what each is the edge of (keys in ink) */
    jtie *ed;
    int *e0, *el;              /* each piece's ties */
    pt *at;                    /* each end of each tie: how far each placement moves the place where the two meet */
    float *w;                  /* how strong each tie is, by both drawings (jside_loosen) */
    float *U, *V, *M;          /* what each move costs each piece: by the other drawing's lines, by those that lead to
                                * it; and what each piece tells the pieces it is tied to */
    int *lab;                  /* the move chosen */
    unsigned char *two;        /* the piece has a partner */
    pt *mv, *tv;               /* each sample's move, and the way it runs once moved */
    grid g;                    /* over p */
} jside;

static void jside_free(jside *a) {
    for (int z = 0; z < JT_PL; z++) free(a->q[z]), free(a->u[z]);
    free(a->cls), free(a->in), free(a->ps), free(a->pn), free(a->pid), free(a->like), free(a->ed), free(a->e0), free(a->el), free(a->at);
    free(a->w), free(a->U), free(a->V), free(a->M), free(a->lab), free(a->two), free(a->mv), free(a->tv), free(a->go), free(a->like_round), free(a->like_all), free(a->edge);
    free(a->see.M.map), free(a->see.cov), free(a->nb), free(a->nn), free(a->nw);
    grid_free(&a->g);
    memset(a, 0, sizeof *a);
}

/* the nearest of o's samples (at p, running t; g over them) for sample i of s, placed at q and running tq */
static int jside_near(const grid *g, const pt *p, const pt *t, const jside *o, const jside *s, int i, pt q, pt tq, double maxr) {
    return grid_nnb(g, p, t, o->cls, s->cls[i], NULL, 0, o->S->sd, side_at(s->S, i), q, tq, maxr, 0.8);
}

static jedge piece_edge(const sset *S, int s0, int n) {
    jedge r = {{-1, -1}, {0, 0}};
    int l = 0, o = 0;
    for (int e = 0; e < 2; e++) {
        int most = 0;
        for (int i = s0; i < s0 + n; i++) {
            int q = S->part[2 * i + e], c = 0;
            if (q < 0 || q == r.part[e]) continue;
            for (int j = i; j < s0 + n; j++) c += S->part[2 * j + e] == q;
            if (c > most) most = c, r.part[e] = q;
        }
        r.own[e] = r.part[e] >= 0;
    }
    for (int i = s0; i < s0 + n; i++) l += S->sd[i].r == 0, o += S->sd[i].l == 0;
    if (r.part[0] < 0 || r.part[1] < 0 || r.part[0] == r.part[1]) return r;
    if (2 * l > n || 2 * o > n) r.own[2 * l > n] = 0;
    else {
        double f = sqrt((double)S->psize[r.part[0]] / S->psize[r.part[1]]);
        r.own[0] = (float)fmin(1, 1 / f), r.own[1] = (float)fmin(1, f);
    }
    return r;
}

/* how far two pieces are of one thing: they are edges of one part, both of them its own (1), or only what is seen
 * past them is the same (0) */
static double same_thing(const jedge *a, const jedge *b) {
    double w = 0;
    for (int e = 0; e < 2; e++)
        for (int f = 0; f < 2; f++)
            if (a->part[e] >= 0 && a->part[e] == b->part[f]) w = fmax(w, a->own[e] * b->own[f]);
    return w;
}

/* the pieces (four line spacings long, a shorter line whole), and their ties: each to the
 * JT_NEAR pieces of other lines that come nearest (within five spacings, half as strongly as
 * along a line and less the further off), and to the next along its line. A fill's outline counts
 * half: its edge is where a tone happens to end. In keys in ink, two that are not of one thing (same_thing) are
 * tied a quarter as strongly, and along a line, where it goes from one thing's edge to another's, two fifths. */
static int jside_init(jside *a, const sset *S, const pt *p, const pt *t, const unsigned char *fill, const jset *J) {
    int n = S->n, rc = -1, cape = 0, len = (int)floor(4 * J->h / J->step + 0.5), lo = 1, tot;
    double rho = 5 * J->h;
    double *near = NULL;
    int *hit = NULL, *ni = NULL, *nj = NULL;
    unsigned char *rim = NULL;
    jnear *cand = NULL;
    memset(a, 0, sizeof *a);
    a->S = S, a->p = p, a->t = t, a->fill = fill;
    if (len < 1) len = 1;
    /* with too many lines, the shortest are no pieces of their own */
    for (;; lo += lo / 4 + 1) {
        tot = 0;
        for (int s = 0; s < S->nsub; s++)
            if (S->sn[s] >= lo) tot += S->sn[s] < len ? 1 : (int)floor((double)S->sn[s] / len + 0.5);
        if (tot <= JT_MOST) break;
    }
    a->cls = malloc(sizeof(int) * (size_t)(n + 1)), a->pid = malloc(sizeof(int) * (size_t)(n + 1));
    a->like = malloc(sizeof(int) * (size_t)(n + 1));
    a->ps = malloc(sizeof(int) * (size_t)(tot + 1)), a->pn = malloc(sizeof(int) * (size_t)(tot + 1));
    a->mv = calloc((size_t)n + 1, sizeof(pt)), a->tv = malloc(sizeof(pt) * (size_t)(n + 1));
    if (!a->cls || !a->pid || !a->like || !a->ps || !a->pn || !a->mv || !a->tv) goto done;
    for (int i = 0; i < n; i++) a->cls[i] = fill[S->sub[i]] != 0, a->pid[i] = -1, a->tv[i] = t[i];
    for (int s = 0; s < S->nsub; s++) {
        int cnt = S->sn[s], o = S->s0[s], c = cnt < len ? 1 : (int)floor((double)cnt / len + 0.5);
        if (!cnt || cnt < lo) continue;
        for (int k = 0; k < c; k++) {
            int b = o + (int)((long)cnt * k / c), z = o + (int)((long)cnt * (k + 1) / c);
            a->ps[a->npc] = b, a->pn[a->npc] = z - b;
            for (int i = b; i < z; i++) a->pid[i] = a->npc;
            a->npc++;
        }
    }
    int npc = a->npc;
    if (S->part && !(a->edge = malloc(sizeof(jedge) * (size_t)(npc + 1)))) goto done;
    for (int k = 0; k < npc && S->part; k++) a->edge[k] = piece_edge(S, a->ps[k], a->pn[k]);
    near = malloc(sizeof(double) * (size_t)(npc + 1)), hit = malloc(sizeof(int) * (size_t)(npc + 1));
    ni = malloc(sizeof(int) * (size_t)(npc + 1)), nj = malloc(sizeof(int) * (size_t)(npc + 1)), cand = malloc(sizeof(jnear) * (size_t)(npc + 1));
    if (!near || !hit || !ni || !nj || !cand || grid_build(&a->g, p, n, 4 * J->step)) goto done;
    for (int i = 0; i < n; i++) a->like[i] = i;
    if (lo > 1 && npc) {
        int *in = malloc(sizeof(int) * (size_t)(n + 1));
        if (!in) goto done;
        for (int i = 0; i < n; i++) in[i] = a->pid[i] >= 0;
        for (int i = 0; i < n; i++)
            if (!in[i]) a->like[i] = grid_nn(&a->g, p, NULL, in, 1, p[i], P(0, 0), rho, 0);
        free(in);
        for (int i = 0; i < n; i++)
            if (a->like[i] < 0) a->like[i] = i;
    }
    /* (the edge of the frame is no thing's: what comes in or goes out slides along it) */
    if (!(rim = calloc((size_t)npc + 1, 1))) goto done;
    for (int k = 0; k < npc && S->sd; k++)
        for (int e = 0; e < 4 && !rim[k]; e++) {
            int on = 0;
            for (int i = a->ps[k]; i < a->ps[k] + a->pn[k]; i++)
                on += fabs((e & 1 ? S->p[i].y : S->p[i].x) - S->box[e]) < 3 * J->step && fabs(e & 1 ? S->t[i].x : S->t[i].y) > 0.9;
            rim[k] = 10 * on >= 9 * a->pn[k];
        }
    int rr = (int)ceil(rho / a->g.cs);
    for (int k = 0; k < npc; k++) near[k] = 1e300;
    for (int k = 0; k < npc; k++) {
        int nh = 0, sk = S->sub[a->ps[k]];
        for (int i = a->ps[k]; i < a->ps[k] + a->pn[k]; i += 3) {
            int cx = grid_cell(&a->g, p[i].x, a->g.x0, a->g.gw), cy = grid_cell(&a->g, p[i].y, a->g.y0, a->g.gh);
            for (int yy = cy - rr > 0 ? cy - rr : 0; yy <= cy + rr && yy < a->g.gh; yy++)
                for (int xx = cx - rr > 0 ? cx - rr : 0; xx <= cx + rr && xx < a->g.gw; xx++)
                    for (int e = a->g.start[yy * a->g.gw + xx]; e < a->g.start[yy * a->g.gw + xx + 1]; e++) {
                        int j = a->g.idx[e], q = a->pid[j];
                        if (q < 0 || S->sub[j] == sk || rim[q] != rim[k]) continue;
                        double d = pd2(p[i], p[j]);
                        if (d > rho * rho) continue;
                        if (near[q] > 1e299) hit[nh++] = q;
                        if (d < near[q]) near[q] = d, ni[q] = i, nj[q] = j;
                    }
        }
        /* (as if so much further off as makes a tie so much weaker) */
        for (int z = 0; z < nh; z++) {
            int o = hit[z];
            double d = near[o], near4 = 4 * J->h * J->h;
            if (a->edge) d = (near4 + d) / (0.25 + 0.75 * same_thing(&a->edge[k], &a->edge[o])) - near4;
            cand[z] = (jnear){d, o, ni[o], nj[o]}, near[o] = 1e300;
        }
        qsort(cand, (size_t)nh, sizeof(jnear), cmp_jnear);
        int m = nh < JT_NEAR ? nh : JT_NEAR, next = k + 1 < npc && S->sub[a->ps[k + 1]] == sk;
        jtie *ne = xgrow(a->ed, &cape, a->ne + m + 1, sizeof(jtie));
        if (!ne) goto done;
        a->ed = ne;
        for (int z = 0; z < m + next; z++) {
            int al = z == m, o = al ? k + 1 : cand[z].k, i = al ? a->ps[k] + a->pn[k] - 1 : cand[z].ia, j = al ? a->ps[o] : cand[z].ib;
            double w = J->tie * (a->pn[k] < a->pn[o] ? a->pn[k] : a->pn[o]) * (al ? 1 : 0.5 / (1 + cand[z].d / (4 * J->h * J->h)));
            if (a->cls[i] || a->cls[j]) w *= 0.5;
            if (al && a->edge) w *= 0.4 + 0.6 * same_thing(&a->edge[k], &a->edge[o]);
            a->ed[a->ne++] = k < o ? (jtie){k, o, i, j, (float)w} : (jtie){o, k, j, i, (float)w};
        }
    }
    if (a->ne) qsort(a->ed, (size_t)a->ne, sizeof(jtie), cmp_jtie);
    {
        int k = 0;
        for (int i = 0; i < a->ne; i++)
            if (!k || a->ed[i].a != a->ed[k - 1].a || a->ed[i].b != a->ed[k - 1].b) a->ed[k++] = a->ed[i];
        a->ne = k;
    }
    a->e0 = calloc((size_t)npc + 2, sizeof(int)), a->el = malloc(sizeof(int) * (size_t)(2 * a->ne + 1));
    a->at = calloc((size_t)(2 * a->ne) * JT_PL + 1, sizeof(pt)), a->in = calloc((size_t)npc + 1, sizeof *a->in);
    a->U = malloc(sizeof(float) * ((size_t)npc * JT_L + 1)), a->V = calloc((size_t)npc * JT_L + 1, sizeof(float));
    a->M = calloc((size_t)(2 * a->ne) * JT_L + 1, sizeof(float));
    a->lab = malloc(sizeof(int) * (size_t)(npc + 1)), a->two = calloc((size_t)npc + 1, 1), a->w = malloc(sizeof(float) * ((size_t)a->ne + 1));
    if (!a->e0 || !a->el || !a->at || !a->in || !a->U || !a->V || !a->M || !a->lab || !a->two || !a->w) goto done;
    for (int i = 0; i < a->ne; i++) a->w[i] = a->ed[i].w;
    for (int i = 0; i < a->ne; i++) a->e0[a->ed[i].a + 1]++, a->e0[a->ed[i].b + 1]++;
    for (int k = 0; k < npc; k++) a->e0[k + 1] += a->e0[k];
    for (int k = 0; k < npc; k++) hit[k] = a->e0[k], a->lab[k] = JT_GRID / 2;
    for (int i = 0; i < a->ne; i++) a->el[hit[a->ed[i].a]++] = i, a->el[hit[a->ed[i].b]++] = i;
    rc = 0;
done:
    free(near), free(hit), free(ni), free(nj), free(cand), free(rim);
    return rc;
}

/* the way each sample of S runs once placed at y: along its line from the sample before to the
 * one after; t0's where there is neither */
static void placed_ways(const sset *S, const pt *y, const pt *t0, pt *t) {
    for (int i = 0; i < S->n; i++) {
        int a = i > 0 && S->sub[i - 1] == S->sub[i] ? i - 1 : i, b = i + 1 < S->n && S->sub[i + 1] == S->sub[i] ? i + 1 : i;
        pt d = psub(y[b], y[a]);
        double l = plen(d);
        t[i] = a == b || l < 1e-9 ? t0[i] : pmul(d, 1 / l);
    }
}

/* another placement of the first drawing's samples: at y */
static int jside_place(jside *a, const pt *y) {
    int n = a->S->n, z = a->np;
    a->q[z] = malloc(sizeof(pt) * (size_t)(n + 1)), a->u[z] = malloc(sizeof(pt) * (size_t)(n + 1));
    if (!a->q[z] || !a->u[z]) return -1;
    memcpy(a->q[z], y, sizeof(pt) * (size_t)n);
    placed_ways(a->S, y, a->t, a->u[z]);
    for (int k = 0; k < a->npc; k++) a->in[k] |= (unsigned short)(1 << z);
    a->np++;
    return 0;
}

/* another that takes them all by one similarity, a move much of the drawing shares: what goes with it has
 * not moved any more than what stays where it is (jside_data) */
static int jside_pan(jside *a, const simil *s) {
    int n = a->S->n, z = a->np;
    double m = sqrt(s->lr * s->lr + s->li * s->li);
    a->q[z] = malloc(sizeof(pt) * (size_t)(n + 1)), a->u[z] = malloc(sizeof(pt) * (size_t)(n + 1));
    if (!a->q[z] || !a->u[z]) return -1;
    for (int i = 0; i < n; i++) a->q[z][i] = sim_apply(s, a->p[i]), a->u[z][i] = prot(a->t[i], s->lr / m, s->li / m);
    for (int k = 0; k < a->npc; k++) a->in[k] |= (unsigned short)(1 << z);
    a->pan[a->npan++] = *s;
    a->np++;
    return 0;
}

/* and the same the other way: where each piece of b's comes from by a's last placement. Each
 * sample goes back as the nearest of a's placed ones does, and the piece as a whole by the turn
 * and move that take its samples there best; a piece less than half of which lies on what a
 * placed has none. */
static int jside_unplace(jside *b, const jside *a, const jset *J) {
    int nb = b->S->n, z = b->np, rc = -1, mx = 0;
    grid g;
    memset(&g, 0, sizeof g);
    for (int k = 0; k < b->npc; k++) mx = b->pn[k] > mx ? b->pn[k] : mx;
    pt *x = malloc(sizeof(pt) * (size_t)(mx + 1)), *y = malloc(sizeof(pt) * (size_t)(mx + 1));
    b->q[z] = malloc(sizeof(pt) * (size_t)(nb + 1)), b->u[z] = malloc(sizeof(pt) * (size_t)(nb + 1));
    if (!x || !y || !b->q[z] || !b->u[z] || grid_build(&g, a->q[z], a->S->n, 4 * J->step)) goto done;
    memcpy(b->q[z], b->p, sizeof(pt) * (size_t)nb), memcpy(b->u[z], b->t, sizeof(pt) * (size_t)nb);
    for (int k = 0; k < b->npc; k++) {
        int m = 0;
        for (int j = b->ps[k]; j < b->ps[k] + b->pn[k]; j++) {
            int i = jside_near(&g, a->q[z], a->u[z], a, b, j, b->p[j], b->t[j], J->cut);
            if (i < 0) continue;
            x[m] = b->p[j], y[m++] = padd(a->p[i], prot(psub(b->p[j], a->q[z][i]), pdot(a->u[z][i], a->t[i]), pcross(a->u[z][i], a->t[i])));
        }
        if (m < 3 || 2 * m < b->pn[k]) continue;
        simil c = procrustes(x, y, NULL, m, 1, 1);
        for (int j = b->ps[k]; j < b->ps[k] + b->pn[k]; j++) b->q[z][j] = sim_apply(&c, b->p[j]), b->u[z][j] = prot(b->t[j], c.lr, c.li);
        b->in[k] |= (unsigned short)(1 << z);
    }
    b->np++;
    rc = 0;
done:
    free(x), free(y);
    grid_free(&g);
    return rc;
}

/* how far each placement moves the place where two tied pieces meet, as each of the two goes */
static void jside_meet(jside *a) {
    for (int e = 0; e < a->ne; e++) {
        pt c = pmul(padd(a->p[a->ed[e].ia], a->p[a->ed[e].ib]), 0.5);
        for (int s = 0; s < 2; s++) {
            int i = s ? a->ed[e].ib : a->ed[e].ia;
            for (int z = 0; z < a->np; z++)
                a->at[(2 * e + s) * JT_PL + z] =
                    psub(padd(a->q[z][i], prot(psub(c, a->p[i]), pdot(a->t[i], a->u[z][i]), pcross(a->t[i], a->u[z][i]))), c);
        }
    }
}

/* the way a line runs, of the JT_WAYS */
static int jt_way(pt t, const pt *way) {
    int q = 0;
    for (int z = 1; z < JT_WAYS; z++)
        if (fabs(pdot(t, way[z])) > fabs(pdot(t, way[q]))) q = z;
    return q;
}

/* the colours a line with sides s is drawn inside of: those on both */
static int sides_within(sides s) { return s.l != SIDE_ANY && s.r != SIDE_ANY ? s.l & s.r : 0; }

static int jmaps_build(jmaps *M, const jside *a, const jside *b, const unsigned char *taken, const jset *J, const pt *way, double x0, double y0, int W, int H) {
    const sides *sd = b->S->sd;
    int nb = b->S->n, rr = (int)ceil(J->cut / J->step), wide = 2 * rr + 1, used[2] = {0, 0}, k = 0, some = 0;
    size_t cells = (size_t)W * H;
    for (int j = 0; j < nb; j++) some |= sd[j].ink != INK_ANY ? sd[j].ink : 0;
    for (int i = 0; i < a->S->n; i++) some |= a->S->sd[i].ink != INK_ANY ? a->S->sd[i].ink : 0;
    M->inks = some == 3 ? 2 : 1;
    for (int j = 0; j < nb; j++) used[0] |= (sd[j].l != SIDE_ANY ? sd[j].l : 0) | (sd[j].r != SIDE_ANY ? sd[j].r : 0), used[1] |= sides_within(sd[j]);
    for (int z = 0; z < 2; z++)
        for (int c = 0; c < 17; c++) M->slot[z][c] = (c == 16 && !z) || (used[z] >> c & 1) ? k++ : -1;
    unsigned char *spot = malloc((size_t)wide * wide);
    k *= M->inks;
    M->map = malloc(cells * 2 * JT_WAYS * (size_t)k);
    if (!M->map || !spot) {
        free(spot);
        return -1;
    }
    memset(M->map, 255, cells * 2 * JT_WAYS * (size_t)k);
    for (int j = 0; j < nb; j++) {
        if (taken && taken[j]) continue;
        double fx = (b->p[j].x - x0) / J->step, fy = (b->p[j].y - y0) / J->step, f = 255 * J->step * J->step / (J->cut * J->cut);
        int cx = (int)fx, cy = (int)fy;
        for (int y = 0; y < wide; y++)
            for (int x = 0; x < wide; x++) {
                double dx = cx - rr + x + 0.5 - fx, dy = cy - rr + y + 0.5 - fy, d = (dx * dx + dy * dy) * f;
                spot[y * wide + x] = d < 254.5 ? (unsigned char)(d + 0.5) : 255;
            }
        for (int q = 0; q < 2 * JT_WAYS; q++) {
            double along = q < JT_WAYS ? pdot(b->t[j], way[q]) : -pdot(b->t[j], way[q - JT_WAYS]);
            if (fabs(along) < 0.86602540378443864676) continue;
            int on = along > 0 ? sd[j].l : sd[j].r;
            for (int c = 0; c < 17 && on; c++) {
                if (c < 16 && !(on >> c & 1)) continue;
                const int slot = M->slot[c < 16 && (sides_within(sd[j]) >> c & 1)][c];
                for (int e = 0; e < M->inks && slot >= 0; e++) {
                    if (M->inks == 2 && !(sd[j].ink >> e & 1)) continue;
                    unsigned char *m = M->map + (((size_t)slot * M->inks + (size_t)e) * 2 * JT_WAYS + (size_t)q) * cells + (size_t)(cy - rr) * W + (cx - rr);
                    for (int y = 0; y < wide; y++, m += W) {
                        const unsigned char *restrict from = spot + y * wide;
                        unsigned char *restrict to = m;
                        for (int x = 0; x < wide; x++) to[x] = from[x] < to[x] ? from[x] : to[x];
                    }
                }
            }
        }
    }
    free(spot);
    return 0;
}

/* the maps a sample with sides s looks in when it runs the way t, JT_IN at most: those of its left's colours, and of its
 * right's the way back. First come those with lines of its own kind (how many: own); in the others it costs JT_KIND more. */
static int jmaps_for(const jmaps *M, sides s, pt t, const pt *way, size_t cells, const unsigned char **m, int *own) {
    const int within = sides_within(s);
    int q = jt_way(t, way), n = 0;
    if (pdot(t, way[q]) < 0) q += JT_WAYS;
    for (int z = 0; z < 2; z++) {
        const int kind = z ? !within : within != 0; /* 1: lines inside */
        for (int e = 0; e < 2; e++) {
            const int on = e ? s.r : s.l, w = e ? (q + JT_WAYS) % (2 * JT_WAYS) : q;
            for (int c = 0; c < 17; c++) {
                if (on == SIDE_ANY ? c < 16 || z : c == 16 || !((on & (within && !z ? within : on)) >> c & 1)) continue;
                const int slot = M->slot[c < 16 && kind][c];
                for (int k = 0; k < M->inks && slot >= 0; k++)
                    if (M->inks == 1 || (s.ink >> k & 1)) m[n++] = M->map + (((size_t)slot * M->inks + (size_t)k) * 2 * JT_WAYS + (size_t)w) * cells;
            }
        }
        if (!z) *own = n;
    }
    return n;
}

/* the least a sample costs in cell at of the maps m it looks in */
static unsigned char jmaps_least(const unsigned char **m, int n, int own, size_t at) {
    int least = 255;
    for (int e = 0; e < n; e++) {
        int v = m[e][at] + (e < own ? 0 : JT_KIND);
        if (v < least) least = v;
    }
    return (unsigned char)least;
}

/* and the same for w cells in a row */
static void jmaps_row(const unsigned char **m, int n, int own, size_t at, int w, unsigned char *restrict least) {
    memset(least, 255, (size_t)w);
    for (int e = 0; e < n; e++) {
        const unsigned char *restrict from = m[e] + at;
        const int more = e < own ? 0 : JT_KIND, most = 255 - more;
        for (int x = 0; x < w; x++) {
            unsigned char v = (unsigned char)((from[x] < most ? from[x] : most) + more);
            least[x] = v < least[x] ? v : least[x];
        }
    }
}

/* the colours of b's key (sset.cov) in the cells of a grid over its samples, cs wide from x0, y0 */
static unsigned short *cover_map(const jside *b, double x0, double y0, double cs, int W, int H) {
    const sset *S = b->S;
    unsigned short *cov = malloc(sizeof(unsigned short) * ((size_t)W * H + 1));
    for (int y = 0; cov && y < H; y++)
        for (int x = 0; x < W; x++) {
            pt o = sim_apply(&b->own, P(x0 + (x + 0.5) * cs, y0 + (y + 0.5) * cs));
            double u = floor((o.x - S->box[0]) / S->ccs), v = floor((o.y - S->box[1]) / S->ccs);
            cov[(size_t)y * W + x] = u >= 0 && v >= 0 && u < S->cw && v < S->ch ? S->cov[(size_t)v * S->cw + (size_t)u] : SIDE_ANY;
        }
    return cov;
}

/* the colours on both sides of sample i, SIDE_ANY when one is not known */
static int own_colours(const jside *a, int i) {
    sides s = a->S->sd[i];
    return s.l && s.r ? s.l | s.r : (s.l | s.r) & SIDE_SOLID ? SIDE_ANY : s.l | s.r;
}

/* the pieces round each (JT_ROUND at most; c: their middles), and how much each weighs: the nearest, going from one piece of
 * a thing to the next. What is of another thing (same_thing) counts as four times as far off, so that a thing's own come
 * first, however thin it is and whatever it is drawn over. None further than rho. */
static int jside_round(jside *a, const pt *c, double rho) {
    const int npc = a->npc;
    int *at = malloc(sizeof(int) * (size_t)(npc + 2)), *to = NULL, cap = 0, n = 0, rc = -1;
    float *len = NULL;
    double *d = malloc(sizeof(double) * (size_t)(npc + 1));
    int *open = malloc(sizeof(int) * (size_t)(npc + 1));
    if (!at || !d || !open) goto done;
    for (int k = 0; k < npc; k++) {
        at[k] = n;
        for (int o = 0; o < npc; o++) {
            double l = pd2(c[o], c[k]);
            if (o == k || l >= rho * rho) continue;
            if (n == cap) {
                cap = cap ? 2 * cap : 4096;
                int *nt = realloc(to, sizeof(int) * (size_t)cap);
                if (nt) to = nt;
                float *nl = realloc(len, sizeof(float) * (size_t)cap);
                if (nl) len = nl;
                if (!nt || !nl) goto done;
            }
            to[n] = o, len[n++] = (float)(sqrt(l) / (a->edge ? 0.25 + 0.75 * same_thing(&a->edge[k], &a->edge[o]) : 1));
        }
    }
    at[npc] = n;
    for (int k = 0; k < npc; k++) d[k] = 1e300;
    for (int k = 0; k < npc; k++) {
        int no = 1, nd = 0;
        open[0] = k, d[k] = 0;
        while (nd < JT_ROUND && no > nd) { /* open[0..nd) are done; the rest are reached */
            int b = nd;
            for (int z = nd + 1; z < no; z++)
                if (d[open[z]] < d[open[b]] || (d[open[z]] == d[open[b]] && open[z] < open[b])) b = z;
            int q = open[b];
            open[b] = open[nd], open[nd] = q;
            a->nb[k * JT_ROUND + nd] = q, a->nw[k * JT_ROUND + nd] = (float)(1 - d[q] * d[q] / (rho * rho)), nd++;
            for (int e = at[q]; e < at[q + 1]; e++) {
                double l = d[q] + len[e];
                if (l >= rho || l >= d[to[e]]) continue;
                if (d[to[e]] > 1e299) open[no++] = to[e];
                d[to[e]] = l;
            }
        }
        a->nn[k] = nd;
        for (int z = 0; z < no; z++) d[open[z]] = 1e300;
    }
    rc = 0;
done:
    free(at), free(to), free(len), free(d), free(open);
    return rc;
}

/* the moves of its own each piece has in keys in ink (JT_OWN at most), as further placements: those that lay it and the
 * lines round it on lines of b's the best, wherever that is, up to reach off and turned by up to 40 degrees. A thing that
 * goes further than the grid reaches (a hand that comes in, shoes lifted off the floor), or turns, moves as no
 * placement of the whole has it. Every shift is tried, two sample spacings apart: how close each piece lies to b's
 * lines when shifted, then for each piece the shifts that suit it and those near it (weighing less the further off). The
 * best few are fitted, as similarities, to the lines they lay it on. */
static int jside_things(jside *a, const jside *b, const jset *J, double reach) {
    enum { TURNS = 9, PEAKS = 6, SOME = 3, ROUND = JT_ROUND };
    typedef struct {
        float f;
        int turn, x, y;
    } peak;
    static const signed char tens[TURNS] = {0, -1, 1, -2, 2, -3, 3, -4, 4};
    int n = a->S->n, npc = a->npc, rc = -1;
    jset H = *J;
    H.step = 2 * J->step;
    double x0 = 1e300, y0 = 1e300, x1 = -1e300, y1 = -1e300, ext = J->cut + 2 * H.step, rho = 0.5 * reach, cs = H.step;
    for (int i = 0; i < n; i++) x0 = fmin(x0, a->p[i].x), y0 = fmin(y0, a->p[i].y), x1 = fmax(x1, a->p[i].x), y1 = fmax(y1, a->p[i].y);
    for (int j = 0; j < b->S->n; j++) x0 = fmin(x0, b->p[j].x), y0 = fmin(y0, b->p[j].y), x1 = fmax(x1, b->p[j].x), y1 = fmax(y1, b->p[j].y);
    x0 -= ext, y0 -= ext;
    int W = (int)((x1 + ext - x0) / cs) + 2, Hh = (int)((y1 + ext - y0) / cs) + 2, R = (int)ceil(reach / cs), N = 2 * R + 1;
    size_t cells = (size_t)W * Hh, shifts = (size_t)N * N;
    jview *v = &a->see;
    pt *way = v->way, *c = malloc(sizeof(pt) * (size_t)(npc + 1)), *px = malloc(sizeof(pt) * 2 * (size_t)(n + 1)), *py = px ? px + n + 1 : NULL;
    double *pw = malloc(sizeof(double) * (size_t)(n + 1));
    unsigned short *G = malloc(sizeof(unsigned short) * shifts * (size_t)(npc + 1));
    float *sum = malloc(sizeof(float) * shifts);
    peak *pk = calloc((size_t)npc * PEAKS + 1, sizeof(peak));
    int *nb = a->nb = malloc(sizeof(int) * (size_t)npc * ROUND + 1), *nn = a->nn = calloc((size_t)npc + 1, sizeof(int));
    float *nw = a->nw = malloc(sizeof(float) * (size_t)npc * ROUND + 1);
    unsigned short *cov = v->cov = b->S->cov ? cover_map(b, x0, y0, cs, W, Hh) : NULL, *hid = calloc((size_t)npc * JT_GRID + 1, sizeof(unsigned short));
    v->x0 = x0, v->y0 = y0, v->cs = cs, v->w = W, v->h = Hh;
    a->like_round = calloc((size_t)npc * JT_GRID + 1, sizeof(float));
    a->go = malloc(sizeof(simil) * JT_OWN * (size_t)(npc + 1));
    for (int q = 0; q < JT_WAYS; q++) ib_sincos((q + 0.5) * (IB_PI / JT_WAYS), &way[q].y, &way[q].x);
    if (!c || !px || !pw || !G || !sum || !pk || !nb || !nn || !nw || !a->go || !cov || !hid || !a->like_round) goto done;
    if (jmaps_build(&v->M, a, b, NULL, &H, way, x0, y0, W, Hh)) goto done;
    for (int k = 0; k < npc; k++) {
        c[k] = P(0, 0);
        for (int i = a->ps[k]; i < a->ps[k] + a->pn[k]; i++) c[k] = padd(c[k], pmul(a->p[i], 1.0 / a->pn[k]));
    }
    if (jside_round(a, c, rho)) goto done;
    for (int t = 0; t < TURNS; t++) {
        double co, si;
        ib_sincos(tens[t] * (IB_PI / 18), &si, &co);
        memset(G, 0, sizeof(unsigned short) * shifts * (size_t)npc);
        for (int k = 0; k < npc; k++)
            for (int i = a->ps[k] + 1; i < a->ps[k] + a->pn[k]; i += SOME) {
                const unsigned char *in[JT_IN];
                pt q = padd(c[k], prot(psub(a->p[i], c[k]), co, si));
                int kin, ni = jmaps_for(&v->M, a->S->sd[i], prot(a->t[i], co, si), way, cells, in, &kin), cx = (int)floor((q.x - x0) / cs), cy = (int)floor((q.y - y0) / cs);
                int lo = cx - R < 0 ? 0 : cx - R, hi = cx + R >= W ? W - 1 : cx + R;
                for (int y = cy - R < 0 ? 0 : cy - R; y <= cy + R && y < Hh && lo <= hi; y++) {
                    unsigned char least[4096];
                    unsigned short *restrict to = G + (size_t)k * shifts + (size_t)(y - cy + R) * N + (lo - cx + R);
                    int m = hi - lo + 1 < 4096 ? hi - lo + 1 : 4096;
                    jmaps_row(in, ni, kin, (size_t)y * W + (size_t)lo, m, least);
                    for (int x = 0; x < m; x++) to[x] = (unsigned short)(to[x] + (255 - least[x]));
                    int own = t || abs(y - cy) > JT_R ? SIDE_ANY : own_colours(a, i);
                    for (int x = cx - JT_R; x <= cx + JT_R && own != SIDE_ANY; x++)
                        if (x >= lo && x <= hi && least[x - lo] > 200 && !(cov[(size_t)y * W + x] & own)) hid[(size_t)k * JT_GRID + (size_t)((y - cy + JT_R) * JT_NL + x - cx + JT_R)]++;
                }
            }
        for (int k = 0; k < npc; k++) {
            double tot = 0;
            for (size_t e = 0; e < shifts; e++) sum[e] = 0;
            for (int z = 0; z < nn[k]; z++) {
                int o = nb[k * ROUND + z];
                pt d = psub(c[o], c[k]), m = psub(prot(d, co, si), d);
                float w = nw[k * ROUND + z];
                int dx = (int)floor(m.x / cs + 0.5), dy = (int)floor(m.y / cs + 0.5);
                tot += 255.0 * w * ((a->pn[o] - 1 + SOME - 1) / SOME);
                for (int y = dy < 0 ? -dy : 0; y < N && y + dy < N; y++) {
                    int lo = dx < 0 ? -dx : 0, hi = dx > 0 ? N - dx : N;
                    const unsigned short *restrict from = G + (size_t)o * shifts + (size_t)(y + dy) * N + dx;
                    float *restrict to = sum + (size_t)y * N;
                    for (int x = lo; x < hi; x++) to[x] += w * from[x];
                }
            }
            if (tot <= 0) continue;
            for (int y = 0; y < JT_NL && !t; y++)
                for (int x = 0; x < JT_NL; x++) {
                    double seen = tot;
                    for (int z = 0; z < nn[k]; z++) {
                        int o = nb[k * ROUND + z];
                        seen -= 255 * nw[k * ROUND + z] * hid[(size_t)o * JT_GRID + (size_t)(y * JT_NL + x)];
                    }
                    a->like_round[(size_t)k * JT_GRID + (size_t)(y * JT_NL + x)] =
                        seen > 0.2 * tot ? (float)(sum[(size_t)(y - JT_R + R) * N + (size_t)(x - JT_R + R)] / seen) : 0;
                }
            for (int z = 0; z < 3; z++) {
                size_t best = 0;
                float bv = sum[0];
                for (size_t e = 0; e < shifts; e++)
                    if (sum[e] > bv) bv = sum[e], best = e;
                int bx = (int)(best % (size_t)N), by = (int)(best / (size_t)N), at = -1;
                if (bv <= 0) break;
                peak p = {(float)(bv / tot), tens[t], bx - R, by - R}, *l = pk + (size_t)k * PEAKS;
                for (int e = 0; e < PEAKS; e++)
                    if (l[e].f > 0 && abs(l[e].x - p.x) <= 4 && abs(l[e].y - p.y) <= 4 && abs(l[e].turn - p.turn) <= 1) at = e;
                if (at >= 0) {
                    if (p.f > l[at].f) l[at] = p;
                } else {
                    for (int e = 0; e < PEAKS; e++)
                        if (at < 0 || l[e].f < l[at].f) at = e;
                    if (p.f > l[at].f) l[at] = p;
                }
                for (int y = by - 4 < 0 ? 0 : by - 4; y <= by + 4 && y < N; y++)
                    for (int x = bx - 4 < 0 ? 0 : bx - 4; x <= bx + 4 && x < N; x++) sum[(size_t)y * N + x] = 0;
            }
        }
    }
    a->go0 = a->np;
    for (int z = 0; z < JT_OWN; z++) {
        int q = a->np + z;
        a->q[q] = malloc(sizeof(pt) * (size_t)(n + 1)), a->u[q] = malloc(sizeof(pt) * (size_t)(n + 1));
        if (!a->q[q] || !a->u[q]) goto done;
        memcpy(a->q[q], a->p, sizeof(pt) * (size_t)n), memcpy(a->u[q], a->t, sizeof(pt) * (size_t)n);
    }
    for (int k = 0; k < npc; k++) {
        double got[PEAKS];
        simil to[PEAKS];
        int m = 0, set = 0;
        for (int e = 0; e < PEAKS; e++) {
            const peak *l = pk + (size_t)k * PEAKS + e;
            double co, si, f = 0, tot = 0;
            if (l->f <= 0) continue;
            ib_sincos(l->turn * (IB_PI / 18), &si, &co);
            simil T = {co, si, 0, 0};
            pt o = sim_apply(&T, c[k]);
            T.tx = c[k].x - o.x + l->x * cs, T.ty = c[k].y - o.y + l->y * cs;
            for (int it = 0; it <= 10; it++) {
                double r = it == 10 ? 6 * J->step : J->step * (7 - it / 2.0), g = sqrt(T.lr * T.lr + T.li * T.li);
                int q = 0;
                for (int z = 0; z < nn[k]; z++) {
                    int s = nb[k * ROUND + z];
                    double w = nw[k * ROUND + z];
                    for (int i = a->ps[s] + 1; i < a->ps[s] + a->pn[s]; i += SOME) {
                        pt y = sim_apply(&T, a->p[i]);
                        int j = jside_near(&b->g, b->p, b->t, b, a, i, y, prot(a->t[i], T.lr / g, T.li / g), r);
                        if (it == 10) tot += w, f += j < 0 ? 0 : w * (1 - pd2(y, b->p[j]) / (r * r));
                        else if (j >= 0) px[q] = a->p[i], py[q] = b->p[j], pw[q++] = w;
                    }
                }
                if (it == 10) break;
                if (q < 8) break;
                T = procrustes(px, py, pw, q, 0.8, 1.25);
            }
            if (tot > 0 && f > 0.3 * tot) {
                int at = m++;
                while (at > 0 && got[at - 1] < f / tot) got[at] = got[at - 1], to[at] = to[at - 1], at--;
                got[at] = f / tot, to[at] = T;
            }
        }
        for (int e = 0; e < m && set < JT_OWN; e++) {
            pt d = psub(sim_apply(&to[e], c[k]), c[k]);
            double g = sqrt(to[e].lr * to[e].lr + to[e].li * to[e].li);
            int new = fabs(to[e].li / g) > 0.05 || fabs(g - 1) > 0.03 || fmax(fabs(d.x), fabs(d.y)) > JT_R * J->st;
            for (int z = 0; z < set && new; z++) {
                const simil *o = &a->go[k * JT_OWN + z];
                if (pd2(sim_apply(o, c[k]), sim_apply(&to[e], c[k])) < 9 * J->step * J->step && fabs(o->li - to[e].li) < 0.08) new = 0;
            }
            if (!new) continue;
            a->go[k * JT_OWN + set] = to[e], a->in[k] |= (unsigned short)(1 << (a->go0 + set));
            for (int i = a->ps[k]; i < a->ps[k] + a->pn[k]; i++)
                a->q[a->go0 + set][i] = sim_apply(&to[e], a->p[i]), a->u[a->go0 + set][i] = prot(a->t[i], to[e].lr / g, to[e].li / g);
            set++;
        }
    }
    a->np += JT_OWN;
    rc = 0;
done:
    free(c), free(px), free(pw), free(G), free(sum), free(pk), free(hid);
    return rc;
}

static int jt_root(int *up, int k) {
    while (up[k] != k) k = up[k] = up[up[k]];
    return k;
}

static void jt_join(int *up, int a, int b) {
    a = jt_root(up, a), b = jt_root(up, b);
    if (a < b) up[b] = a;
    else up[a] = b;
}

/* how much of piece k of a's lies on lines of b's when the move T takes it there (a sample right on one: 1, one r off or
 * more: 0), and of how many samples that could be seen: what is out of the frame, or where nothing has the colours on its
 * sides, could not. Every third sample tells. */
static double jside_fit(const jside *a, const jside *b, const jset *J, int k, const simil *T, double r, double *seen) {
    const jview *v = &a->see;
    double m = sqrt(T->lr * T->lr + T->li * T->li), on = 0, most = 255 * r * r / (J->cut * J->cut);
    size_t cells = (size_t)v->w * v->h;
    for (int i = a->ps[k] + 1; i < a->ps[k] + a->pn[k]; i += 3) {
        const unsigned char *in[JT_IN];
        pt q = sim_apply(T, a->p[i]), o = sim_apply(&b->own, q);
        double fx = floor((q.x - v->x0) / v->cs), fy = floor((q.y - v->y0) / v->cs);
        if (o.x < b->S->box[0] || o.y < b->S->box[1] || o.x > b->S->box[2] || o.y > b->S->box[3] || !(fx >= 0 && fy >= 0 && fx < v->w && fy < v->h)) continue;
        size_t at = (size_t)fy * v->w + (size_t)fx;
        int kin, ni = jmaps_for(&v->M, a->S->sd[i], prot(a->t[i], T->lr / m, T->li / m), v->way, cells, in, &kin), own = own_colours(a, i);
        unsigned char least = jmaps_least(in, ni, kin, at);
        if (least >= most && own != SIDE_ANY && !(v->cov[at] & own)) continue;
        ++*seen;
        if (least < most) on += 1 - least / most;
    }
    return on;
}

/* how much of what is round each piece the moves any piece may make lay on lines of b's, of what of it could be seen there */
static int jside_like(jside *a, const jside *b, const jset *J) {
    const int npc = a->npc;
    double *f = malloc(sizeof(double) * 2 * (size_t)(npc + 1));
    a->like_all = calloc((size_t)npc * JT_ALL + 1, sizeof(float));
    if (!f || !a->like_all) {
        free(f);
        return -1;
    }
    for (int z = 0; z < a->npan; z++) {
        for (int k = 0; k < npc; k++) f[2 * k + 1] = 0, f[2 * k] = jside_fit(a, b, J, k, &a->pan[z], J->cut, &f[2 * k + 1]);
        for (int k = 0; k < npc; k++) {
            double on = 0, seen = 0, all = 0;
            for (int e = 0; e < a->nn[k]; e++) {
                int o = a->nb[k * JT_ROUND + e];
                double w = a->nw[k * JT_ROUND + e];
                on += w * f[2 * o], seen += w * f[2 * o + 1], all += w * ((a->pn[o] + 1) / 3);
            }
            a->like_all[k * JT_ALL + z] = seen > 0.2 * all ? (float)(on / seen) : 0;
        }
    }
    free(f);
    return 0;
}

/* The moves things make as a whole, from a's key to b's, JT_WHOLE at most (how many; -1 when out of memory). Each piece's own
 * moves (jside_things) come from what is round it, and so no two are quite the same, and some pieces have not the right one:
 * here every one of them is tried on all of both drawings. What counts for it is the pieces it lays on lines that no move so
 * far does, of those the most that hang together (tied to one another). The best one is fitted to those, and then the same
 * again for the rest. */
static int thing_moves(const jside *a, const jside *b, const jset *J, const simil *pan, int npan, simil *to) {
    const int na = a->npc, n = na + b->npc;
    const double r = 4 * J->step;
    int nc = 0, nt = 0, rc = -1;
    simil *T = malloc(sizeof(simil) * (size_t)(JT_OWN * n + 1));
    float *fit = NULL, *best = malloc(sizeof(float) * (size_t)(n + 1)), *win = malloc(sizeof(float) * (size_t)(n + 1));
    int *up = malloc(sizeof(int) * (size_t)(n + 1)), ns = a->S->n + b->S->n;
    pt *px = malloc(sizeof(pt) * 2 * (size_t)(ns + 1)), *py = px ? px + ns + 1 : NULL;
    double *pw = malloc(sizeof(double) * (size_t)(ns + 1));
    if (!T || !best || !win || !up || !px || !pw) goto done;
    for (int k = 0; k < n; k++) {
        const jside *s = k < na ? a : b;
        int q = k < na ? k : k - na, i = s->ps[q] + s->pn[q] / 2;
        for (int z = 0; z < JT_OWN; z++) {
            if (!(s->in[q] >> (s->go0 + z) & 1)) continue;
            simil t = s->go[q * JT_OWN + z];
            pt c = s->p[i];
            if (k >= na) c = sim_apply(&t, c), t = sim_back(&t);
            int new = 1;
            for (int e = 0; e < nc && new; e++) new = pd2(sim_apply(&T[e], c), sim_apply(&t, c)) > 9 * J->step * J->step || fabs(T[e].li - t.li) > 0.06;
            if (new) T[nc++] = t;
        }
    }
    if (!(fit = malloc(sizeof(float) * ((size_t)nc + 1) * (size_t)(n + 1)))) goto done;
#define LIES(x) clampd(((x) - 0.3) / 0.4, 0, 1)
    for (int k = 0; k < n; k++) best[k] = 0;
    for (int e = -npan; e <= nc; e++) { /* (the last row is for the one being fitted) */
        if (e == nc) break;
        const simil t = e < 0 ? pan[e + npan] : T[e], back = sim_back(&t);
        for (int k = 0; k < n; k++) {
            double seen = 0, on = k < na ? jside_fit(a, b, J, k, &t, r, &seen) : jside_fit(b, a, J, k - na, &back, r, &seen);
            float f = (float)(seen > 0 && 6 * seen >= (k < na ? a->pn[k] : b->pn[k - na]) ? LIES(on / seen) : 0);
            if (e < 0) best[k] = fmaxf(best[k], f);
            else fit[(size_t)e * n + k] = f;
        }
    }
    while (nt < JT_WHOLE) {
        double most = 0;
        int be = -1;
        for (int e = 0; e <= nc; e++) {
            const float *f = fit + (size_t)e * n;
            double tot = 0;
            if (e == nc) { /* the best is known: once more, for which pieces it is */
                if (be < 0) break;
                f = fit + (size_t)be * n;
            }
            for (int k = 0; k < n; k++) up[k] = f[k] > best[k] + 0.1f ? k : -1, win[k] = 0;
            for (int s = 0; s < 2; s++) {
                const jside *c = s ? b : a;
                int o = s ? na : 0, at = -1;
                for (int i = 0; i < c->ne; i++)
                    if (up[o + c->ed[i].a] >= 0 && up[o + c->ed[i].b] >= 0) jt_join(up, o + c->ed[i].a, o + c->ed[i].b);
                for (int k = 0; k < c->npc; k++)
                    if (up[o + k] >= 0) win[jt_root(up, o + k)] += c->pn[k] * (f[o + k] - best[o + k]) * (c->cls[c->ps[k]] ? 0.5f : 1);
                for (int k = o; k < o + c->npc; k++)
                    if (win[k] > 0 && (at < 0 || win[k] > win[at])) at = k;
                if (at >= 0) tot += win[at];
                for (int k = o; k < o + c->npc && e == nc; k++)
                    if (up[k] >= 0) up[k] = jt_root(up, k);
                for (int k = o; k < o + c->npc && e == nc; k++)
                    if (up[k] != at) up[k] = -1;
            }
            if (e < nc) { /* (things seldom get larger or smaller by much) */
                double z = T[e].lr * T[e].lr + T[e].li * T[e].li, g = (z > 1 ? z : 1 / z) - 1;
                tot *= fmax(0, 1 - 4 * g * g);
            }
            if (e < nc && tot > most) most = tot, be = e;
        }
        if (be < 0 || most < 200) break;
        simil t = T[be];
        for (int it = 0; it < 8; it++) {
            int m = 0;
            double g = sqrt(t.lr * t.lr + t.li * t.li), rr = J->step * (6 - it / 2.0);
            simil back = sim_back(&t);
            for (int k = 0; k < n; k++) {
                const jside *s = k < na ? a : b, *o = k < na ? b : a;
                int q = k < na ? k : k - na;
                if (up[k] < 0) continue;
                for (int i = s->ps[q] + 1; i < s->ps[q] + s->pn[q]; i += 3) {
                    pt y = sim_apply(k < na ? &t : &back, s->p[i]), u = k < na ? prot(s->t[i], t.lr / g, t.li / g) : prot(s->t[i], t.lr / g, -t.li / g);
                    int j = jside_near(&o->g, o->p, o->t, o, s, i, y, u, rr);
                    if (j >= 0) px[m] = k < na ? s->p[i] : o->p[j], py[m] = k < na ? o->p[j] : s->p[i], pw[m++] = 1;
                }
            }
            if (m < 20) break;
            t = procrustes(px, py, pw, m, 0.8, 1.25);
        }
        if (getenv("B1U_IB_LID")) {
            pt c = P(0, 0);
            int m = 0;
            for (int k = 0; k < na; k++)
                if (up[k] >= 0) c = padd(c, a->p[a->ps[k] + a->pn[k] / 2]), m++;
            c = pmul(c, 1.0 / (m ? m : 1));
            pt d = psub(sim_apply(&t, c), c);
            fprintf(stderr, "ib: a thing of %d pieces round %.0f %.0f moves %.1f %.1f, turned by %.1f, scale %.3f: %.0f samples better on lines (%d tried)\n", m, c.x, c.y, d.x, d.y, ib_atan2(t.li, t.lr) * 57.29578, sqrt(t.lr * t.lr + t.li * t.li), most, nc);
        }
        const simil back = sim_back(&t);
        for (int k = 0; k < n; k++) {
            double seen = 0, on = k < na ? jside_fit(a, b, J, k, &t, r, &seen) : jside_fit(b, a, J, k - na, &back, r, &seen);
            float f = (float)(seen > 0 && 6 * seen >= (k < na ? a->pn[k] : b->pn[k - na]) ? LIES(on / seen) : 0);
            best[k] = fmaxf(best[k], fmaxf(f, up[k] >= 0 ? fit[(size_t)be * n + k] : 0));
        }
        to[nt++] = t;
    }
#undef LIES
    rc = nt;
done:
    free(T), free(fit), free(best), free(win), free(up), free(px), free(pw);
    return rc;
}

/* what each move costs each piece of a by b's lines: its samples' squared distances to the
 * nearest that runs their way (within 30 degrees), strokes to strokes and outlines to outlines (in
 * keys in ink, one whose sides go with its own), cut off at the cut. With taken, only a's pieces
 * without a partner, by b's samples not taken. What a move much of the drawing shares takes out of the
 * frame of b's key is not to be looked for there. */
static int jside_data(jside *a, const jside *b, const unsigned char *taken, const jset *J) {
    const double H0 = 0.85, H1 = 0.6, H2 = 0.2;
    int n = a->S->n, nb = b->S->n, ink = a->S->sd && b->S->sd;
    double x0 = 1e300, y0 = 1e300, x1 = -1e300, y1 = -1e300, ext = JT_R * J->st + 2 * J->cut, step = J->step;
    for (int i = 0; i < n; i++) x0 = fmin(x0, a->p[i].x), y0 = fmin(y0, a->p[i].y), x1 = fmax(x1, a->p[i].x), y1 = fmax(y1, a->p[i].y);
    for (int j = 0; j < nb; j++) x0 = fmin(x0, b->p[j].x), y0 = fmin(y0, b->p[j].y), x1 = fmax(x1, b->p[j].x), y1 = fmax(y1, b->p[j].y);
    x0 -= ext, y0 -= ext;
    int W = (int)((x1 + ext - x0) / step) + 2, H = (int)((y1 + ext - y0) / step) + 2, rr = (int)ceil(J->cut / step);
    size_t cells = (size_t)W * H;
    float *map = ink ? NULL : malloc(sizeof(float) * cells * JT_WAYS * 2), c2 = (float)(J->cut * J->cut);
    jmaps M = {0};
    if (!ink && !map) return -1;
    for (size_t i = 0; !ink && i < cells * JT_WAYS * 2; i++) map[i] = c2;
    pt way[JT_WAYS];
    for (int q = 0; q < JT_WAYS; q++) ib_sincos((q + 0.5) * (IB_PI / JT_WAYS), &way[q].y, &way[q].x);
    unsigned short *cov = ink && b->S->cov && a->like_round ? cover_map(b, x0, y0, step, W, H) : NULL;
    if (ink && (jmaps_build(&M, a, b, taken, J, way, x0, y0, W, H) || (a->like_round && !cov))) {
        free(M.map), free(cov);
        return -1;
    }
    for (int j = 0; j < nb && !ink; j++) {
        if (taken && taken[j]) continue;
        double fx = (b->p[j].x - x0) / step, fy = (b->p[j].y - y0) / step;
        int cx = (int)fx, cy = (int)fy;
        for (int q = 0; q < JT_WAYS; q++) {
            if (fabs(pdot(b->t[j], way[q])) < 0.86602540378443864676) continue;
            float *m = map + (size_t)(q + (b->cls[j] ? JT_WAYS : 0)) * cells;
            for (int y = cy - rr; y <= cy + rr; y++)
                for (int x = cx - rr; x <= cx + rr; x++) {
                    float d = (float)(((x + 0.5 - fx) * (x + 0.5 - fx) + (y + 0.5 - fy) * (y + 0.5 - fy)) * step * step);
                    if (d < m[(size_t)y * W + x]) m[(size_t)y * W + x] = d;
                }
        }
    }
    for (int k = 0; k < a->npc; k++) {
        if (taken && a->two[k]) continue;
        float *u = a->U + (size_t)k * JT_L;
        unsigned char hid[JT_GRID];
        for (int i = 0; i < JT_L; i++) u[i] = 0;
        for (int i = 0; i < JT_GRID && cov; i++) hid[i] = (unsigned char)(255 * (1 - H0 * clampd((a->like_round[(size_t)k * JT_GRID + i] - H1) / H2, 0, 1)));
        for (int i = a->ps[k]; i < a->ps[k] + a->pn[k]; i++) {
            size_t set = a->cls[i] ? JT_WAYS : 0;
            const unsigned char *in[JT_IN];
            const float *m = ink ? NULL : map + (jt_way(a->t[i], way) + set) * cells;
            int xs[JT_NL], kin = 0, ni = ink ? jmaps_for(&M, a->S->sd[i], a->t[i], way, cells, in, &kin) : 0;
            int own = cov ? own_colours(a, i) : SIDE_ANY;
            for (int x = 0; x < JT_NL; x++) xs[x] = (int)((a->p[i].x + (x - JT_R) * J->st - x0) / step);
            for (int y = 0; y < JT_NL; y++) {
                size_t at = (size_t)(int)((a->p[i].y + (y - JT_R) * J->st - y0) / step) * W;
                float *uo = u + y * JT_NL;
                if (ink) {
                    unsigned char least[JT_NL];
                    for (int x = 0; x < JT_NL; x++) least[x] = jmaps_least(in, ni, kin, at + (size_t)xs[x]);
                    for (int x = 0; x < JT_NL && own != SIDE_ANY; x++)
                        if (least[x] > hid[y * JT_NL + x] && !(cov[at + (size_t)xs[x]] & own)) least[x] = hid[y * JT_NL + x];
                    for (int x = 0; x < JT_NL; x++) uo[x] += least[x];
                } else
                    for (int x = 0; x < JT_NL; x++) uo[x] += m[at + (size_t)xs[x]];
            }
            for (int z = 0; z < a->np; z++) {
                double fx = (a->q[z][i].x - x0) / step, fy = (a->q[z][i].y - y0) / step;
                int out = !(fx >= 0 && fy >= 0 && fx < W && fy < H);
                int mine = a->go && z >= a->go0 && z < a->go0 + JT_OWN;
                if (z >= a->np - a->npan || mine) {
                    pt o = sim_apply(&b->own, a->q[z][i]);
                    if (o.x < b->S->box[0] || o.y < b->S->box[1] || o.x > b->S->box[2] || o.y > b->S->box[3]) {
                        u[JT_GRID + z] += mine ? 255 : 0.06f * (ink ? 255 : c2);
                        continue;
                    }
                }
                size_t at = out ? 0 : (size_t)(int)fy * W + (size_t)(int)fx;
                if (ink) {
                    ni = out ? 0 : jmaps_for(&M, a->S->sd[i], a->u[z][i], way, cells, in, &kin);
                    unsigned char least = jmaps_least(in, ni, kin, at);
                    if (!out && least > 0 && a->like_all && z >= a->np - a->npan && own != SIDE_ANY && !(cov[at] & own)) {
                        unsigned char h = (unsigned char)(255 * (1 - H0 * clampd((a->like_all[k * JT_ALL + z - a->np + a->npan] - H1) / H2, 0, 1)));
                        least = h < least ? h : least;
                    }
                    double gx = floor((a->q[z][i].x - a->p[i].x) / J->st + 0.5), gy = floor((a->q[z][i].y - a->p[i].y) / J->st + 0.5);
                    if (!out && !mine && own != SIDE_ANY && !(cov[at] & own) && fabs(gx) <= JT_R && fabs(gy) <= JT_R) {
                        unsigned char h = hid[((int)gy + JT_R) * JT_NL + (int)gx + JT_R];
                        least = h < least ? h : least;
                    }
                    u[JT_GRID + z] += least;
                } else
                    u[JT_GRID + z] += out ? c2 : map[(jt_way(a->u[z][i], way) + set) * cells + at];
            }
        }
        if (ink)
            for (int i = 0; i < JT_L; i++) u[i] *= c2 / 255;
        float still = (float)(J->still * a->pn[k]), side = a->cls[a->ps[k]] ? 0.5f : 1;
        int mid = a->ps[k] + a->pn[k] / 2;
        pt pan[JT_ALL];
        for (int z = 0; z < a->npan; z++) pan[z] = psub(sim_apply(&a->pan[z], a->p[mid]), a->p[mid]);
        for (int y = 0; y < JT_NL; y++)
            for (int x = 0; x < JT_NL; x++) {
                double d = ((x - JT_R) * (x - JT_R) + (y - JT_R) * (y - JT_R)) * J->st * J->st;
                for (int z = 0; z < a->npan; z++) d = fmin(d, pd2(pan[z], P((x - JT_R) * J->st, (y - JT_R) * J->st)));
                u[y * JT_NL + x] += still * (float)d;
            }
        for (int z = 0; z < a->np; z++) {
            pt m = psub(a->q[z][mid], a->p[mid]);
            double d = pdot(m, m);
            for (int y = 0; y < a->npan; y++) d = fmin(d, pd2(pan[y], m));
            if (a->go && z >= a->go0 && z < a->go0 + JT_OWN) d = fmin(d, JT_R * J->st * (JT_R * J->st));
            u[JT_GRID + z] += still * (float)d;
        }
        for (int i = 0; i < JT_L; i++) u[i] *= side;
        for (int z = 0; z < JT_PL; z++)
            if (!(a->in[k] >> z & 1)) u[JT_GRID + z] = 1e9f;
    }
    free(map), free(M.map), free(cov);
    return 0;
}

/* to[i], of a grid with room round it, gets the least of in[i] and in[i +- d * by] + w * sq[d], d
 * from 1 to r cells */
static void jt_spread(const float *restrict in, float *restrict to, int by, int r, const float *sq, float w) {
    memcpy(to, in, sizeof(float) * JT_NL * JT_ROW);
    for (int d = 1; d <= r; d++) {
        const float *lo = in - d * by, *hi = in + d * by;
        float c = w * sq[d];
        for (int i = 0; i < JT_NL * JT_ROW; i++) {
            float m = (lo[i] < hi[i] ? lo[i] : hi[i]) + c;
            to[i] = m < to[i] ? m : to[i];
        }
    }
}

/* the least of n numbers, sixteen at a time */
static float jt_least(const float *v, int n) {
    float m[16], best = v[0];
    int i = 0;
    for (int k = 0; k < 16; k++) m[k] = v[0];
    for (; i + 16 <= n; i += 16)
        for (int k = 0; k < 16; k++) m[k] = v[i + k] < m[k] ? v[i + k] : m[k];
    for (; i < n; i++) best = v[i] < best ? v[i] : best;
    for (int k = 0; k < 16; k++) best = m[k] < best ? m[k] : best;
    return best;
}

/* what a piece whose moves cost it g tells one tied to it by w: for each move of the other's, the
 * least over its own of g and w times how far apart (squared) the two take the place where they
 * meet, wt at most, over its least. On the grid the square splits along x and y, r cells reaching
 * the most; where the placements take that place is in df (the teller's) and dt (the other's).
 * ex: the grid's moves along an axis; sq: a number of cells, squared; room: three grids with
 * JT_PAD rows before and after (nothing in the room round them: 1e30). */
static void jt_message(const float *g, int np, int r, const float *ex, const float *sq, float w, float wt, const pt *df, const pt *dt, float *room,
                       float *out) {
    float *a = room + JT_PAD * JT_ROW, *b = a + (JT_NL + 2 * JT_PAD) * JT_ROW, *o = b + (JT_NL + 2 * JT_PAD) * JT_ROW;
    float mn = jt_least(g, JT_GRID + np), top = mn + wt;
    for (int y = 0; y < JT_NL; y++) memcpy(a + y * JT_ROW, g + y * JT_NL, sizeof(float) * JT_NL);
    jt_spread(a, b, 1, r, sq, w);
    jt_spread(b, o, JT_ROW, r, sq, w);
    for (int z = 0; z < np; z++) {
        float gz = g[JT_GRID + z], fx = (float)df[z].x, fy = (float)df[z].y, sx[JT_NL];
        if (gz >= top) continue;
        for (int x = 0; x < JT_NL; x++) sx[x] = w * (ex[x] - fx) * (ex[x] - fx);
        for (int y = 0; y < JT_NL; y++) {
            float c = gz + w * (ex[y] - fy) * (ex[y] - fy), *to = o + y * JT_ROW;
            if (c >= top) continue;
            for (int x = 0; x < JT_NL; x++) to[x] = c + sx[x] < to[x] ? c + sx[x] : to[x];
        }
    }
    for (int z = 0; z < np; z++) {
        float best, tx = (float)dt[z].x, ty = (float)dt[z].y, sx[JT_NL], to[JT_NL];
        for (int x = 0; x < JT_NL; x++) sx[x] = w * (ex[x] - tx) * (ex[x] - tx), to[x] = top;
        for (int y = 0; y < JT_NL; y++) {
            float c = w * (ex[y] - ty) * (ex[y] - ty);
            const float *from = g + y * JT_NL;
            if (mn + c >= top) continue;
            for (int x = 0; x < JT_NL; x++) to[x] = from[x] + c + sx[x] < to[x] ? from[x] + c + sx[x] : to[x];
        }
        best = jt_least(to, JT_NL);
        for (int q = 0; q < np; q++) {
            float dx = (float)df[q].x - tx, dy = (float)df[q].y - ty, v = g[JT_GRID + q] + w * (dx * dx + dy * dy);
            best = v < best ? v : best;
        }
        out[JT_GRID + z] = (best < top ? best : top) - mn;
    }
    for (int y = 0; y < JT_NL; y++)
        for (int x = 0; x < JT_NL; x++) out[y * JT_NL + x] = (o[y * JT_ROW + x] < top ? o[y * JT_ROW + x] : top) - mn;
}

/* how far the move l takes the place where the pieces of tie e meet, for the piece at its end s */
static pt jt_at(const jside *a, int e, int s, int l, const jset *J) {
    if (l >= JT_GRID) return a->at[(2 * e + s) * JT_PL + l - JT_GRID];
    return P((l % JT_NL - JT_R) * J->st, (l / JT_NL - JT_R) * J->st);
}

/* each sample's move: its piece's at the piece's middle, and between the middles of two pieces of a
 * line from the one's to the other's */
static void jside_moves(jside *a, const jset *J) {
    int npc = a->npc;
    for (int k = 0; k < npc; k++) {
        double mid = a->ps[k] + (a->pn[k] - 1) / 2.0;
        for (int i = a->ps[k]; i < a->ps[k] + a->pn[k]; i++) {
            pt m[2];
            int o = i < mid ? k - 1 : k + 1, two = o >= 0 && o < npc && a->S->sub[a->ps[o]] == a->S->sub[i];
            for (int s = 0; s <= two; s++) {
                int c = s ? o : k, l = a->lab[c], own = l - JT_GRID - a->go0;
                if (a->go && own >= 0 && own < JT_OWN) m[s] = psub(sim_apply(&a->go[c * JT_OWN + own], a->p[i]), a->p[i]);
                else m[s] = l >= JT_GRID ? psub(a->q[l - JT_GRID][i], a->p[i]) : jt_at(a, 0, 0, l, J);
            }
            a->mv[i] = two ? plerp(m[0], m[1], (i - mid) / (a->ps[o] + (a->pn[o] - 1) / 2.0 - mid)) : m[0];
            a->tv[i] = a->lab[k] >= JT_GRID ? a->u[a->lab[k] - JT_GRID][i] : a->t[i];
        }
    }
    for (int i = 0; i < a->S->n; i++)
        if (a->like[i] != i) a->mv[i] = a->mv[a->like[i]];
}

/* the pieces' moves of the least cost that turns up in so many sweeps (fewer, when three in a row
 * find none lower); the messages go on from where they were */
static int jside_solve(jside *a, const jset *J, int sweeps) {
    int npc = a->npc, np = a->np, L = JT_GRID + np, rc = -1, stall = 0, r = (int)ceil(J->tear / J->st);
    size_t nroom = 3 * (size_t)(JT_NL + 2 * JT_PAD) * JT_ROW;
    float *b = malloc(sizeof(float) * JT_L), *g = malloc(sizeof(float) * JT_L), *room = malloc(sizeof(float) * nroom);
    float ex[JT_NL], sq[JT_NL], t2 = (float)(J->tear * J->tear);
    int *lab = malloc(sizeof(int) * (size_t)(npc + 1));
    double best = 1e300;
    if (!b || !g || !room || !lab) goto done;
    for (size_t i = 0; i < nroom; i++) room[i] = 1e30f;
    if (r > JT_PAD) r = JT_PAD;
    for (int d = 0; d < JT_NL; d++) ex[d] = (float)((d - JT_R) * J->st), sq[d] = (float)(d * d * J->st * J->st);
    while (r > 1 && sq[r] >= t2) r--; /* what costs all a tie can says nothing */
    for (int sw = 0; sw < sweeps && stall < 3; sw++) {
        for (int dir = 0; dir < 2; dir++)
            for (int kk = 0; kk < npc; kk++) {
                int k = dir ? npc - 1 - kk : kk, nf = 0, nb = 0;
                const float *u = a->U + (size_t)k * JT_L, *v = a->V + (size_t)k * JT_L;
                for (int i = 0; i < L; i++) b[i] = u[i] + v[i];
                for (int e = a->e0[k]; e < a->e0[k + 1]; e++) {
                    int up = a->ed[a->el[e]].a == k; /* the other piece comes later in the order */
                    const float *in = a->M + (size_t)(2 * a->el[e] + up) * JT_L;
                    for (int i = 0; i < L; i++) b[i] += in[i];
                    nf += up, nb += !up;
                }
                float share = 1.0f / (nf > nb ? nf : nb > 0 ? nb : 1);
                for (int e = a->e0[k]; e < a->e0[k + 1]; e++) {
                    int te = a->el[e], up = a->ed[te].a == k;
                    if (up == dir) continue;
                    const float *in = a->M + (size_t)(2 * te + up) * JT_L;
                    for (int i = 0; i < L; i++) g[i] = share * b[i] - in[i];
                    jt_message(g, np, r, ex, sq, a->w[te], a->w[te] * t2, a->at + (size_t)(2 * te + !up) * JT_PL,
                               a->at + (size_t)(2 * te + up) * JT_PL, room, a->M + (size_t)(2 * te + !up) * JT_L);
                }
            }
        /* the moves this gives: each piece's in turn, by those before it and what those after it say */
        for (int k = 0; k < npc; k++) {
            const float *u = a->U + (size_t)k * JT_L, *v = a->V + (size_t)k * JT_L;
            for (int i = 0; i < L; i++) b[i] = u[i] + v[i];
            for (int e = a->e0[k]; e < a->e0[k + 1]; e++) {
                int te = a->el[e];
                if (a->ed[te].a == k) {
                    const float *in = a->M + (size_t)(2 * te + 1) * JT_L;
                    for (int i = 0; i < L; i++) b[i] += in[i];
                    continue;
                }
                pt o = jt_at(a, te, 0, lab[a->ed[te].a], J);
                float w = a->w[te], ox = (float)o.x, oy = (float)o.y;
                for (int y = 0; y < JT_NL; y++)
                    for (int x = 0; x < JT_NL; x++) {
                        float d = (ex[x] - ox) * (ex[x] - ox) + (ex[y] - oy) * (ex[y] - oy);
                        b[y * JT_NL + x] += w * (d < t2 ? d : t2);
                    }
                for (int z = 0; z < np; z++) b[JT_GRID + z] += w * (float)fmin(pd2(jt_at(a, te, 1, JT_GRID + z, J), o), t2);
            }
            int bi = 0;
            for (int i = 1; i < L; i++)
                if (b[i] < b[bi]) bi = i;
            lab[k] = bi;
        }
        double E = 0;
        for (int k = 0; k < npc; k++) E += a->U[(size_t)k * JT_L + lab[k]] + a->V[(size_t)k * JT_L + lab[k]];
        for (int e = 0; e < a->ne; e++) E += a->w[e] * fmin(pd2(jt_at(a, e, 0, lab[a->ed[e].a], J), jt_at(a, e, 1, lab[a->ed[e].b], J)), t2);
        if (E < best - 1e-6 * fabs(best)) best = E, memcpy(a->lab, lab, sizeof(int) * (size_t)npc), stall = 0;
        else stall++;
    }
    jside_moves(a, J);
    rc = 0;
done:
    free(b), free(g), free(room), free(lab);
    return rc;
}

/* what b's lines make of a's moves: a piece of b's whose own move lays it on a piece of a's would
 * have that piece come to it, by the same move the other way. It weighs what a tie does for each
 * of its samples there, less the further off it lies. */
static int jside_claims(jside *a, const jside *b, const jset *J) {
    typedef struct {
        double w, tx, ty, d[2 * JT_PL];
    } claim;
    claim *c = calloc((size_t)a->npc + 1, sizeof(claim));
    int *hit = malloc(sizeof(int) * (size_t)(a->npc + 1));
    if (!c || !hit) {
        free(c), free(hit);
        return -1;
    }
    double c2 = J->cut * J->cut, t2 = J->tear * J->tear;
    memset(a->V, 0, sizeof(float) * (size_t)a->npc * JT_L);
    for (int l = 0; l < b->npc; l++) {
        int nh = 0;
        for (int j = b->ps[l]; j < b->ps[l] + b->pn[l]; j++) {
            pt q = padd(b->p[j], b->mv[j]);
            int i = jside_near(&a->g, a->p, a->t, a, b, j, q, b->tv[j], J->cut);
            if (i < 0 || a->pid[i] < 0) continue;
            claim *k = &c[a->pid[i]];
            double w = 1 - pd2(q, a->p[i]) / c2;
            if (w <= 0) continue;
            if (k->w == 0) hit[nh++] = a->pid[i];
            k->w += w, k->tx -= w * b->mv[j].x, k->ty -= w * b->mv[j].y;
            for (int z = 0; z < a->np; z++) k->d[2 * z] += w * (a->q[z][i].x - a->p[i].x), k->d[2 * z + 1] += w * (a->q[z][i].y - a->p[i].y);
        }
        for (int h = 0; h < nh; h++) {
            claim *k = &c[hit[h]];
            float *v = a->V + (size_t)hit[h] * JT_L;
            double w = J->tie * k->w * (b->cls[b->ps[l]] ? 0.5 : 1), tx = k->tx / k->w, ty = k->ty / k->w;
            for (int y = 0; y < JT_NL; y++)
                for (int x = 0; x < JT_NL; x++) {
                    double dx = (x - JT_R) * J->st - tx, dy = (y - JT_R) * J->st - ty;
                    v[y * JT_NL + x] += (float)(w * fmin(dx * dx + dy * dy, t2));
                }
            for (int z = 0; z < a->np; z++) v[JT_GRID + z] += (float)(w * fmin(pd2(P(k->d[2 * z] / k->w, k->d[2 * z + 1] / k->w), P(tx, ty)), t2));
            memset(k, 0, sizeof *k);
        }
    }
    free(c), free(hit);
    return 0;
}

/* how strong a's ties are by both drawings: two pieces of different lines are tied as strongly as
 * where they are further apart, in a or in b, by where b's moves have what lies there come from (a
 * brow drawn across the hair in one key, clear of it in the other, goes with the face) */
static int jside_loosen(jside *a, const jside *b, const jset *J) {
    int nb = b->S->n, rc = -1;
    grid g;
    memset(&g, 0, sizeof g);
    pt *q = malloc(sizeof(pt) * (size_t)(nb + 1));
    if (!q) return -1;
    for (int j = 0; j < nb; j++) q[j] = padd(b->p[j], b->mv[j]);
    if (grid_build(&g, q, nb, 4 * J->step)) goto done;
    for (int e = 0; e < a->ne; e++) {
        int i = a->ed[e].ia, o = a->ed[e].ib;
        a->w[e] = a->ed[e].w;
        if (a->S->sub[i] == a->S->sub[o]) continue;
        int j = jside_near(&g, q, b->tv, b, a, i, a->p[i], a->t[i], 6 * J->step);
        int l = jside_near(&g, q, b->tv, b, a, o, a->p[o], a->t[o], 6 * J->step);
        if (j < 0 || l < 0) continue;
        double here = pd2(a->p[i], a->p[o]), there = pd2(b->p[j], b->p[l]), h2 = 4 * J->h * J->h;
        if (there > here) a->w[e] = (float)(a->ed[e].w * (1 + here / h2) / (1 + there / h2));
    }
    rc = 0;
done:
    free(q);
    grid_free(&g);
    return rc;
}

/* what the moves lab cost a, each region's in cost: reg has the region of each piece, or -1 */
static void jside_costs(const jside *a, const int *lab, const int *reg, const jset *J, double *cost) {
    double t2 = J->tear * J->tear;
    for (int k = 0; k < a->npc; k++)
        if (reg[k] >= 0) cost[reg[k]] += a->U[(size_t)k * JT_L + lab[k]];
    for (int e = 0; e < a->ne; e++) {
        int r = reg[a->ed[e].a] >= 0 ? reg[a->ed[e].a] : reg[a->ed[e].b];
        if (r >= 0) cost[r] += a->w[e] * fmin(pd2(jt_at(a, e, 0, lab[a->ed[e].a], J), jt_at(a, e, 1, lab[a->ed[e].b], J)), t2);
    }
}

/* whether sample i of a leads to a line of b's that leads back, to within two line spacings along the line
 * i is of, or within 0.7 on another (drawn in pieces in the one key and not in the other); to: b's
 * sample it leads to, or -1 */
static int jside_back(const jside *a, const jside *b, int i, const jset *J, int *to) {
    int j = *to = jside_near(&b->g, b->p, b->t, b, a, i, padd(a->p[i], a->mv[i]), a->tv[i], J->cut);
    int o = j < 0 ? -1 : jside_near(&a->g, a->p, a->t, a, b, j, padd(b->p[j], b->mv[j]), b->tv[j], J->cut);
    if (o < 0) return 0;
    double lim = (a->S->sub[o] == a->S->sub[i] ? 2 : 0.7) * J->h;
    return pd2(a->p[o], a->p[i]) <= lim * lim;
}

/* and in keys in ink, what those of a's samples cost that lead to a line of b's that does not lead back: it is
 * another line's, and they have none (of a row of hair lines that swings by more than they are apart, all but the
 * last lie as well on the next one's place as on their own, and the last on one the next has taken). For their
 * piece's region (ra) or, where they go the same way by both answers, that of what they lead to (rb). */
static void jside_astray(const jside *a, const jside *b, const int *ra, const int *rb, const jset *J, double *cost) {
    for (int k = 0; k < a->npc; k++)
        for (int i = a->ps[k]; i < a->ps[k] + a->pn[k]; i++) {
            int j, r = ra[k];
            if (jside_back(a, b, i, J, &j) || j < 0) continue;
            if (r < 0 && b->pid[j] >= 0) r = rb[b->pid[j]];
            if (r >= 0) cost[r] += (a->cls[i] ? 0.5 : 1) * fmax(J->cut * J->cut - pd2(padd(a->p[i], a->mv[i]), b->p[j]), 0);
        }
}

/* the pieces of b that a's pieces lead to are of one region with them (those that differ, up[] >= 0;
 * b's come after a's) */
static void jt_leads(const jside *a, const jside *b, const jset *J, int *up, int oa, int ob) {
    for (int i = 0; i < a->S->n; i++) {
        int k = a->pid[i], j;
        if (k < 0 || up[oa + k] < 0) continue;
        j = jside_near(&b->g, b->p, b->t, b, a, i, padd(a->p[i], a->mv[i]), a->tv[i], 6 * J->step);
        if (j >= 0 && b->pid[j] >= 0 && up[ob + b->pid[j]] >= 0) jt_join(up, oa + k, ob + b->pid[j]);
    }
}

/* the two drawings' moves, found apart, made one: b solved again from a's, and a from b's, and where
 * the two differ, a region of pieces at a time (tied to each other or leading to each other), the
 * one that costs both drawings less. A line of one key may lie as near another of the other key
 * as its own (the brows of a face that slides up, where the eyes were), and from one of the
 * drawings it can look the cheaper. */
static int joint_choose(jside *a, jside *b, const jset *J) {
    int na = a->npc, nb = b->npc, n = na + nb, rc = -1;
    int *lab = malloc(sizeof(int) * (size_t)(4 * n + 4)), *up = malloc(sizeof(int) * (size_t)(n + 1));
    double *cost = calloc(2 * (size_t)n + 2, sizeof(double));
    int *l0 = lab, *l1 = lab ? lab + n : NULL, *reg = lab ? lab + 2 * n : NULL; /* a's own and b by it; b's own and a by it */
    if (!lab || !up || !cost) goto done;
    memcpy(l0, a->lab, sizeof(int) * (size_t)na), memcpy(l1 + na, b->lab, sizeof(int) * (size_t)nb);
    /* b by a's */
    if (jside_loosen(b, a, J) || jside_claims(b, a, J) || jside_solve(b, J, 6)) goto done;
    memcpy(l0 + na, b->lab, sizeof(int) * (size_t)nb);
    /* a by b's own */
    memcpy(b->lab, l1 + na, sizeof(int) * (size_t)nb), jside_moves(b, J);
    if (jside_loosen(a, b, J) || jside_claims(a, b, J) || jside_solve(a, J, 6)) goto done;
    memcpy(l1, a->lab, sizeof(int) * (size_t)na);
    /* the regions where they differ */
    for (int k = 0; k < n; k++) {
        const jside *s = k < na ? a : b;
        int p = k < na ? k : k - na, x = l0[k], y = l1[k];
        pt m[2];
        for (int z = 0; z < 2; z++) {
            int l = z ? y : x, i = s->ps[p] + s->pn[p] / 2;
            m[z] = l >= JT_GRID ? psub(s->q[l - JT_GRID][i], s->p[i]) : P((l % JT_NL - JT_R) * J->st, (l / JT_NL - JT_R) * J->st);
        }
        up[k] = pd2(m[0], m[1]) > 4 * J->st * J->st ? k : -1;
    }
    for (int s = 0; s < 2; s++) {
        const jside *c = s ? b : a;
        int o = s ? na : 0;
        for (int e = 0; e < c->ne; e++)
            if (up[o + c->ed[e].a] >= 0 && up[o + c->ed[e].b] >= 0) jt_join(up, o + c->ed[e].a, o + c->ed[e].b);
    }
    for (int s = 0; s < 2; s++) {
        const int *l = s ? l1 : l0;
        memcpy(a->lab, l, sizeof(int) * (size_t)na), memcpy(b->lab, l + na, sizeof(int) * (size_t)nb);
        jside_moves(a, J), jside_moves(b, J);
        jt_leads(a, b, J, up, 0, na), jt_leads(b, a, J, up, na, 0);
    }
    for (int k = 0; k < n; k++) reg[k] = up[k] < 0 ? -1 : jt_root(up, k);
    for (int s = 0; s < 2; s++) {
        const int *l = s ? l1 : l0;
        memcpy(a->lab, l, sizeof(int) * (size_t)na), memcpy(b->lab, l + na, sizeof(int) * (size_t)nb);
        jside_moves(a, J), jside_moves(b, J);
        if (jside_loosen(a, b, J) || jside_loosen(b, a, J)) goto done;
        jside_costs(a, l, reg, J, cost + s * n), jside_costs(b, l + na, reg + na, J, cost + s * n);
        if (a->S->sd) jside_astray(a, b, reg, reg + na, J, cost + s * n), jside_astray(b, a, reg + na, reg, J, cost + s * n);
    }
    for (int k = 0; k < n; k++) (k < na ? a->lab : b->lab)[k < na ? k : k - na] = reg[k] >= 0 && cost[reg[k]] < cost[n + reg[k]] ? l0[k] : l1[k];
    jside_moves(a, J), jside_moves(b, J);
    if (jside_loosen(a, b, J) || jside_loosen(b, a, J)) goto done;
    rc = 0;
done:
    free(lab), free(up), free(cost);
    return rc;
}

/* which of a's pieces have a partner: at least half of the samples lead to a line of b's that
 * leads back (jside_back) */
static void jside_partners(jside *a, const jside *b, const jset *J) {
    for (int k = 0; k < a->npc; k++) {
        int m = 0, j;
        for (int i = a->ps[k]; i < a->ps[k] + a->pn[k]; i++) m += jside_back(a, b, i, J, &j);
        a->two[k] = 2 * m >= a->pn[k];
    }
}

/* how many of A's samples of those listed (ix), taken by T, lie on a line of B's (gb over them) that runs
 * their way and goes with their sides, within r. With px, py and pn: the pairs, and the way across B's line. */
static int on_lines(const sset *A, const sset *B, const grid *gb, const int *ix, int n, const simil *T, double r, pt *px, pt *py, pt *pn) {
    double m = sqrt(T->lr * T->lr + T->li * T->li);
    int c = 0;
    for (int k = 0; k < n; k++) {
        int i = ix[k], j = grid_like(gb, B, NULL, 0, A, i, sim_apply(T, A->p[i]), prot(A->t[i], T->lr / m, T->li / m), r, 0.9);
        if (j < 0) continue;
        if (px) px[c] = A->p[i], py[c] = B->p[j], pn[c] = P(-B->t[j].y, B->t[j].x);
        c++;
    }
    return c;
}

/* T moved on to where it lays the samples a on the lines through b (n the way across each) the closest: along
 * its line a sample's partner is only the nearest there is and says nothing, so nothing is made of how far off that is,
 * and what no line tells of stays as T has it. 0 where that makes T larger or smaller by over a quarter. */
static int fit_across(simil *T, const pt *a, const pt *b, const pt *n, int m, double size) {
    double N[4][5] = {{0}}, cx = 0, cy = 0;
    for (int i = 0; i < m; i++) cx += a[i].x / m, cy += a[i].y / m;
    for (int i = 0; i < m; i++) {
        double x = (a[i].x - cx) / size, y = (a[i].y - cy) / size;
        pt o = sim_apply(T, a[i]);
        double row[3][5] = {{n[i].x * x + n[i].y * y, n[i].y * x - n[i].x * y, n[i].x, n[i].y, pdot(n[i], b[i])}, {x, -y, 1, 0, o.x}, {y, x, 0, 1, o.y}};
        for (int r = 0; r < 3; r++)
            for (int j = 0; j < 4; j++)
                for (int k = j; k < 5; k++) N[j][k] += (r ? 0.01 : 1) * row[r][j] * row[r][k];
    }
    for (int j = 0; j < 4; j++) { /* (it is positive definite: no pivoting) */
        for (int k = 0; k < j; k++) N[j][k] = N[k][j];
        if (N[j][j] < 1e-9) return 0;
    }
    double x[4];
    for (int j = 0; j < 4; j++)
        for (int i = j + 1; i < 4; i++) {
            double f = N[i][j] / N[j][j];
            for (int k = j; k < 5; k++) N[i][k] -= f * N[j][k];
        }
    for (int j = 3; j >= 0; j--) {
        x[j] = N[j][4];
        for (int k = j + 1; k < 4; k++) x[j] -= N[j][k] * x[k];
        x[j] /= N[j][j];
    }
    simil s = {x[0] / size, x[1] / size, 0, 0};
    double z = s.lr * s.lr + s.li * s.li;
    if (!(z >= 0.64 && z <= 1.5625)) return 0;
    s.tx = x[2] - (s.lr * cx - s.li * cy), s.ty = x[3] - (s.li * cx + s.lr * cy);
    *T = s;
    return 1;
}

/* whether the move T is one that much of the drawing shares: it lays a fifth or more of the n samples listed
 * on lines, and 1.6 times what it would by chance (as when it is a little off). And it lays them right on them:
 * those there by chance are as many further off as close by (near: how many within half as far), and what is over
 * that is a twelfth of the samples or more. */
static int is_shared(const sset *A, const sset *B, const grid *gb, const int *ix, int n, const simil *T, int near, double step) {
    int on = on_lines(A, B, gb, ix, n, T, 1.5 * step, NULL, NULL, NULL), off = 0;
    for (int z = 0; z < 4; z++) {
        simil U = *T;
        U.tx += (z & 1 ? 9 : -9) * step, U.ty += (z & 2 ? 8 : -8) * step;
        off += on_lines(A, B, gb, ix, n, &U, 1.5 * step, NULL, NULL, NULL);
    }
    if (getenv("B1U_IB_LID")) {
        pt c = P((A->box[0] + A->box[2]) / 2, (A->box[1] + A->box[3]) / 2), m = psub(sim_apply(T, c), c);
        fprintf(stderr, "ib: a move of %.1f %.1f at the middle, scale %.3f: %d of %d on lines, %d close by, %d by chance\n", m.x, m.y, sqrt(T->lr * T->lr + T->li * T->li), on, n, near, off / 4);
    }
    return 5 * on >= n && on >= 0.4 * off && 12 * (2 * near - on) >= n;
}

/* The moves much of the drawing shares, JT_PANS at most (how many; -1 when out of memory). What lies behind
 * the figures pans as one, however its lines run, and from close by the next of a row of lines looks as good a
 * partner as a line's own. Staying where it is comes first, or close to there, where that lays a tenth more
 * samples on lines of B's (gb over them). Then each sample that does not lie on one as it is votes for every
 * move, up to a fifth of the diagonal long, that lays it on one that runs its way and goes with its sides; and the
 * move the most are for is fitted, as a similarity, to the samples it lays on lines. Then the same again for the
 * samples that one leaves. */
static int shared_moves(const sset *A, const sset *B, const grid *gb, double diag, double step, simil *pan) {
    enum { VOTERS = 2000 };
    double R = 0.2 * diag;
    int r0 = (int)(R / step), W = 2 * r0 + 1, nl = A->n, np = 0, rc = -1;
    int *left = malloc(sizeof(int) * 2 * (size_t)(A->n + 1)), *ix = left ? left + A->n + 1 : NULL;
    float *hist = malloc(sizeof(float) * (size_t)W * W), *tmp = malloc(sizeof(float) * (size_t)W * W);
    pt *px = malloc(sizeof(pt) * 3 * (VOTERS + 1)), *py = px ? px + VOTERS + 1 : NULL, *pn = px ? py + VOTERS + 1 : NULL;
    if (!left || !hist || !tmp || !px) goto done;
    for (int i = 0; i < nl; i++) left[i] = i;
    for (int round = 0; np < JT_PANS && nl > 60 && 5 * nl >= A->n; round++) {
        int n = 0, b = 0, st = (nl + VOTERS - 1) / VOTERS;
        simil T = {1, 0, 0, 0};
        for (int k = 0; k < nl; k += st) ix[n++] = left[k];
        if (round) {
            memset(hist, 0, sizeof(float) * (size_t)W * W);
            for (int k = 0; k < n; k++) {
                pt p = A->p[ix[k]], t = A->t[ix[k]];
                int cx0 = grid_cell(gb, p.x - R, gb->x0, gb->gw), cx1 = grid_cell(gb, p.x + R, gb->x0, gb->gw);
                int cy0 = grid_cell(gb, p.y - R, gb->y0, gb->gh), cy1 = grid_cell(gb, p.y + R, gb->y0, gb->gh);
                for (int cy = cy0; cy <= cy1; cy++)
                    for (int e = gb->start[cy * gb->gw + cx0]; e < gb->start[cy * gb->gw + cx1 + 1]; e++) {
                        int j = gb->idx[e];
                        double along = pdot(t, B->t[j]);
                        if (fabs(along) < 0.966 || (B->sd && !sides_go(B->sd[j], side_at(A, ix[k]), along > 0))) continue;
                        int x = (int)floor((B->p[j].x - p.x) / step + 0.5) + r0, y = (int)floor((B->p[j].y - p.y) / step + 0.5) + r0;
                        if (x >= 0 && y >= 0 && x < W && y < W) hist[(size_t)y * W + x]++;
                    }
            }
            /* (a pan with a little zoom or turn: over five cells each way, twice) */
            for (int pass = 0; pass < 4; pass++) {
                size_t by = pass & 1 ? W : 1, o = pass & 1 ? 1 : W;
                const float *in = pass & 1 ? tmp : hist;
                float *to = pass & 1 ? hist : tmp;
                for (int a = 0; a < W; a++)
                    for (int c = 0; c < W; c++) {
                        float v = 0;
                        for (int d = c < 2 ? 0 : c - 2; d <= c + 2 && d < W; d++) v += in[(size_t)a * o + (size_t)d * by];
                        to[(size_t)a * o + (size_t)c * by] = v;
                    }
            }
            for (int c = 1; c < W * W; c++)
                if (hist[c] > hist[b]) b = c;
            T.tx = (b % W - r0) * step, T.ty = (b / W - r0) * step;
            for (int it = 0; it < 12; it++) {
                int m = on_lines(A, B, gb, ix, n, &T, step * (6 - it / 3.0), px, py, pn);
                if (m < 20) break;
                T = procrustes(px, py, NULL, m, 0.8, 1.25);
            }
        }
        simil U = T;
        for (int it = 0; it < 8; it++) {
            int m = on_lines(A, B, gb, ix, n, &U, step * (3 - it / 4.0), px, py, pn);
            if (m < 20 || !fit_across(&U, px, py, pn, m, diag / 4)) break;
        }
        int on = on_lines(A, B, gb, ix, n, &T, 0.75 * step, NULL, NULL, NULL), on2 = on_lines(A, B, gb, ix, n, &U, 0.75 * step, NULL, NULL, NULL);
        if (on2 > (round ? 1 : 1.1) * on) T = U, on = on2;
        if (!is_shared(A, B, gb, ix, n, &T, on, step)) {
            if (round) break;
            continue;
        }
        pan[np++] = T;
        int k = 0;
        double m = sqrt(T.lr * T.lr + T.li * T.li);
        for (int q = 0; q < nl; q++) {
            int i = left[q];
            if (grid_like(gb, B, NULL, 0, A, i, sim_apply(&T, A->p[i]), prot(A->t[i], T.lr / m, T.li / m), 1.5 * step, 0.9) < 0) left[k++] = i;
        }
        nl = k;
    }
    rc = np;
done:
    free(left), free(hist), free(tmp), free(px);
    return rc;
}

/* the first drawing's samples A, placed by the whole's move s at y0 (running the ways t), moved
 * onto the second's, B, each piece by the move the two drawings' lines make cheapest together;
 * nplace other placements of A's in place, and npan moves much of the drawing shares in pan. fa and
 * fb: the lines that are fills' outlines. mv gets each sample's move from y0 and has whether its
 * piece found a partner. */
static int joint_moves(const sset *A, const sset *B, const unsigned char *fa, const unsigned char *fb, const simil *s, const pt *y0, const pt *t,
                       const pt *const *place, int nplace, const simil *pan, int npan, double diag, double step, double h, pt *mv, unsigned char *has) {
    jset J = {step, h, 2 * step, 9 * step, 20 * step, 0.2, 0.004};
    jside a, b;
    unsigned char *ka = malloc((size_t)A->n + 1), *kb = malloc((size_t)B->n + 1);
    int rc = -1;
    memset(&a, 0, sizeof a), memset(&b, 0, sizeof b);
    if (!ka || !kb || jside_init(&a, A, y0, t, fa, &J) || jside_init(&b, B, B->p, B->t, fb, &J)) goto done;
    a.own = sim_back(s), b.own = (simil){1, 0, 0, 0};
    for (int z = 0; z < nplace && z < JT_PL - JT_ALL - JT_OWN; z++)
        if (jside_place(&a, place[z]) || jside_unplace(&b, &a, &J)) goto done;
    if (A->sd && B->sd && (jside_things(&a, &b, &J, 0.2 * diag) || jside_things(&b, &a, &J, 0.2 * diag))) goto done;
    simil all[JT_ALL];
    for (int z = 0; z < npan; z++) all[z] = pan[z];
    if (a.go && b.go) {
        int m = thing_moves(&a, &b, &J, pan, npan, all + npan);
        if (m < 0) goto done;
        npan += m;
    }
    for (int z = 0; z < npan; z++) {
        simil back = sim_back(&all[z]);
        if (jside_pan(&a, &all[z]) || jside_pan(&b, &back)) goto done;
    }
    if (a.go && b.go && (jside_like(&a, &b, &J) || jside_like(&b, &a, &J))) goto done;
    jside_meet(&a), jside_meet(&b);
    if (jside_data(&a, &b, NULL, &J) || jside_data(&b, &a, NULL, &J) || jside_solve(&a, &J, 12) || jside_solve(&b, &J, 12)) goto done;
    if (joint_choose(&a, &b, &J)) goto done;
    J.cut = 6 * step;
    for (int round = 0;; round++) {
        jside_partners(&a, &b, &J), jside_partners(&b, &a, &J);
        for (int i = 0; i < A->n; i++) ka[i] = a.pid[i] >= 0 && a.two[a.pid[i]];
        for (int j = 0; j < B->n; j++) kb[j] = b.pid[j] >= 0 && b.two[b.pid[j]];
        if (round == 2) break;
        if (jside_data(&a, &b, kb, &J) || jside_data(&b, &a, ka, &J)) goto done;
        if (jside_claims(&a, &b, &J) || jside_solve(&a, &J, 6) || jside_claims(&b, &a, &J) || jside_solve(&b, &J, 6)) goto done;
    }
    memcpy(mv, a.mv, sizeof(pt) * (size_t)A->n);
    memcpy(has, ka, (size_t)A->n);
    rc = 0;
done:
    free(ka), free(kb);
    jside_free(&a), jside_free(&b);
    return rc;
}

/* the partner of each sample of A, placed at y (turned by rot), on B: the nearest of B's that runs
 * its way, strokes to strokes and outlines to outlines, when the nearest placed sample to that one
 * is this one again, to within two line spacings along its line or 0.7 on another; else -1. fr:
 * the same for B's samples, on A. */
static int partners(const sset *A, const sset *B, const grid *gb, const int *clsA, const int *clsB, const pt *y, const pt *rot, double step,
                    double h, int *to, int *fr) {
    int rc = -1, nx = A->n > B->n ? A->n : B->n;
    double reach = 6 * step;
    grid gy;
    memset(&gy, 0, sizeof gy);
    pt *ty = malloc(sizeof(pt) * (size_t)(A->n + 1));
    int *ca = malloc(sizeof(int) * (size_t)(A->n + 1)), *cb = malloc(sizeof(int) * (size_t)(B->n + 1)), *nr = malloc(sizeof(int) * 2 * (size_t)(nx + 1));
    if (!ty || !ca || !cb || !nr || grid_build(&gy, y, A->n, 4 * step)) goto done;
    for (int i = 0; i < A->n; i++) ty[i] = prot(A->t[i], rot[i].x, rot[i].y), ca[i] = clsA[i] > 0;
    for (int j = 0; j < B->n; j++) cb[j] = clsB[j] > 0;
    int *na = nr, *nb = nr + nx + 1;
    for (int i = 0; i < A->n; i++) na[i] = grid_like(gb, B, cb, ca[i], A, i, y[i], ty[i], reach, 0.8);
    for (int j = 0; j < B->n; j++) nb[j] = grid_nnb(&gy, y, ty, ca, cb[j], NULL, 0, A->sd, side_at(B, j), B->p[j], B->t[j], reach, 0.8);
    for (int side = 0; side < 2; side++) {
        const sset *S = side ? B : A;
        const int *go = side ? nb : na, *back = side ? na : nb;
        for (int i = 0; i < S->n; i++) {
            int k = go[i] < 0 ? -1 : back[go[i]];
            double lim = k >= 0 && S->sub[k] == S->sub[i] ? 2 * h : 0.7 * h;
            (side ? fr : to)[i] = k >= 0 && pd2(S->p[k], S->p[i]) <= lim * lim ? go[i] : -1;
        }
    }
    rc = 0;
done:
    free(ty), free(ca), free(cb), free(nr);
    grid_free(&gy);
    return rc;
}

/* the first key's samples carried onto the second. First three placements: a similarity (trimmed
 * ICP from where they lie, kept only when it lays the drawings on each other better than leaving
 * them be); each piece of line by its own similarity, held to its neighbours where they meet, so an
 * arm can turn about its shoulder by more than a smooth field reaches; and the similarity with the
 * blocks' flow over it. A smooth displacement, refined coarse to fine, finishes each. Then the lines'
 * moves chosen together (joint_moves), which may take any of the three where it is the cheapest, and
 * a last, finer displacement over those, by the lines that found a partner. fa and fb: the lines
 * that are fills' outlines. y gets where each sample lands and rot its turn (a unit complex
 * number), and ly the moves much of the drawing shares (in keys in ink). */
static int register_sets(const sset *A, const sset *B, const unsigned char *fa, const unsigned char *fb, double diag, double step, double h, simil *gs,
                         pt *y, pt *rot, layers *ly) {
    grid gb, ga;
    memset(&ga, 0, sizeof ga);
    if (grid_build(&gb, B->p, B->n, fmax(4 * step, diag / 200))) {
        grid_free(&gb);
        return -1;
    }
    int n = A->n, rc = -1;
    pt *pa = malloc(sizeof(pt) * (size_t)(n + 1)), *pb = malloc(sizeof(pt) * (size_t)(n + 1));
    double *w = malloc(sizeof(double) * (size_t)(n + 1)), *dd = malloc(sizeof(double) * (size_t)(n + 1));
    double *rx = calloc((size_t)n + 1, sizeof(double)), *ry = calloc((size_t)n + 1, sizeof(double));
    double *fx = calloc((size_t)n + 1, sizeof(double)), *fy = calloc((size_t)n + 1, sizeof(double));
    double *ox = malloc(sizeof(double) * (size_t)(n + 1)), *oy = malloc(sizeof(double) * (size_t)(n + 1));
    int *pid = malloc(sizeof(int) * (size_t)(n + 1)), *mb = malloc(sizeof(int) * (size_t)(n + 1));
    pt *y0 = malloc(sizeof(pt) * (size_t)(n + 1));
    rpiece *pc = NULL;
    redge *ed = NULL;
    simil *T = NULL, *Tn = NULL;
    int *e0 = NULL, npc = 0, cappc = 0, ned = 0, caped = 0;
    pt *Y[3] = {malloc(sizeof(pt) * (size_t)(n + 1)), malloc(sizeof(pt) * (size_t)(n + 1)), malloc(sizeof(pt) * (size_t)(n + 1))};
    pt *ways = malloc(sizeof(pt) * (size_t)(n + 1));
    unsigned char *has = malloc((size_t)n + 1);
    if (!pa || !pb || !w || !dd || !rx || !ry || !fx || !fy || !ox || !oy || !pid || !mb || !y0) goto done;
    if (!Y[0] || !Y[1] || !Y[2] || !ways || !has) goto done;
    simil s = {1, 0, 0, 0};
    int sub = n > 4000 ? n / 2000 : 1;
    for (int it = 0; it < 30; it++) {
        double r = diag * (0.20 + (0.03 - 0.20) * it / 29.0);
        double m = sqrt(s.lr * s.lr + s.li * s.li);
        double cr = s.lr / m, ci = s.li / m;
        int k = 0;
        for (int i = 0; i < n; i += sub) {
            pt q = sim_apply(&s, A->p[i]);
            pt t = prot(A->t[i], cr, ci);
            int j = grid_like(&gb, B, NULL, 0, A, i, q, t, r, 0.6);
            if (j < 0) continue;
            pa[k] = A->p[i], pb[k] = B->p[j], dd[k] = sqrt(pd2(q, B->p[j]));
            k++;
        }
        if (k < 3) break;
        memcpy(w, dd, sizeof(double) * (size_t)k);
        qsort(w, (size_t)k, sizeof(double), cmp_dbl);
        double med = w[k / 2], cut = 2.5 * med + step;
        for (int i = 0; i < k; i++) w[i] = dd[i] <= cut ? 1 : 0;
        s = procrustes(pa, pb, w, k, 0.8, 1.25);
    }
    {
        simil id = {1, 0, 0, 0};
        double cap = 0.05 * diag;
        if (fit_score(A, B, &gb, &id, cap, step) <= fit_score(A, B, &gb, &s, cap, step)) s = id;
    }
    *gs = s;
    double ms = sqrt(s.lr * s.lr + s.li * s.li);
    /* a piece's own scale: near its size, or near the whole's when the whole grew or shrank */
    double slo = fmin(0.85, 0.85 * ms), shi = fmax(1.18, 1.18 * ms);
    /* the pieces */
    double Lp = fmax(8 * h, 0.06 * diag);
    for (int q = 0; q < A->nsub; q++) {
        int cnt = A->sn[q], o = A->s0[q];
        if (!cnt) continue;
        int np = (int)floor(cnt * step / Lp + 0.5);
        if (np < 1) np = 1;
        if (np > cnt / 3) np = cnt / 3 > 0 ? cnt / 3 : 1;
        for (int k = 0; k < np; k++) {
            int a = o + (int)((long)cnt * k / np), b = o + (int)((long)cnt * (k + 1) / np);
            rpiece *g = xgrow(pc, &cappc, npc + 1, sizeof(rpiece));
            if (!g) goto done;
            pc = g;
            pc[npc].s0 = a, pc[npc].n = b - a;
            for (int i = a; i < b; i++) pid[i] = npc;
            /* along the line: tied to the piece before, and round a loop the last to the first */
            for (int z = 0; z < 2; z++) {
                int other = z == 0 ? (k > 0 ? npc - 1 : -1) : (k == np - 1 && np > 2 && A->closed[q] ? npc - np + 1 : -1);
                if (other < 0) continue;
                redge *ne = xgrow(ed, &caped, ned + 1, sizeof(redge));
                if (!ne) goto done;
                ed = ne;
                int lo = other < npc ? other : npc, hi = other < npc ? npc : other;
                ed[ned].a = lo, ed[ned].b = hi;
                ed[ned].w = fmin(pc[npc].n, other < npc ? pc[other].n : pc[npc].n);
                ed[ned].c = z == 0 ? pmul(padd(A->p[a - 1], A->p[a]), 0.5) : pmul(padd(A->p[b - 1], A->p[o]), 0.5);
                ned++;
            }
            npc++;
        }
    }
    /* the nearest pieces of other lines */
    if (grid_build(&ga, A->p, n, fmax(4 * step, diag / 200))) goto done;
    {
        double rho = fmax(4 * h, 0.03 * diag), rho2 = rho * rho;
        int K = 4;
        int *nbp = malloc(sizeof(int) * (size_t)(K + 1));
        double *nbd = malloc(sizeof(double) * (size_t)(K + 1));
        pt *nbc = malloc(sizeof(pt) * (size_t)(K + 1));
        if (!nbp || !nbd || !nbc) {
            free(nbp), free(nbd), free(nbc);
            goto done;
        }
        int rr = (int)ceil(rho / ga.cs);
        for (int k = 0; k < npc; k++) {
            int nn = 0;
            int ksub = A->sub[pc[k].s0];
            for (int i = pc[k].s0; i < pc[k].s0 + pc[k].n; i += 2) {
                int cx = grid_cell(&ga, A->p[i].x, ga.x0, ga.gw), cy = grid_cell(&ga, A->p[i].y, ga.y0, ga.gh);
                for (int yy = cy - rr; yy <= cy + rr; yy++) {
                    if (yy < 0 || yy >= ga.gh) continue;
                    for (int xx = cx - rr; xx <= cx + rr; xx++) {
                        if (xx < 0 || xx >= ga.gw) continue;
                        int cell = yy * ga.gw + xx;
                        for (int e = ga.start[cell]; e < ga.start[cell + 1]; e++) {
                            int j = ga.idx[e];
                            if (A->sub[j] == ksub) continue;
                            double d = pd2(A->p[i], A->p[j]);
                            if (d > rho2) continue;
                            int l = pid[j], at = -1;
                            for (int z = 0; z < nn; z++)
                                if (nbp[z] == l) at = z;
                            if (at >= 0) {
                                if (d < nbd[at]) nbd[at] = d, nbc[at] = pmul(padd(A->p[i], A->p[j]), 0.5);
                                continue;
                            }
                            if (nn < K) at = nn++;
                            else { /* replace the farthest when nearer */
                                int far = 0;
                                for (int z = 1; z < nn; z++)
                                    if (nbd[z] > nbd[far] || (nbd[z] == nbd[far] && nbp[z] > nbp[far])) far = z;
                                if (d >= nbd[far]) continue;
                                at = far;
                            }
                            nbp[at] = l, nbd[at] = d, nbc[at] = pmul(padd(A->p[i], A->p[j]), 0.5);
                        }
                    }
                }
            }
            for (int z = 0; z < nn; z++) {
                redge *ne = xgrow(ed, &caped, ned + 1, sizeof(redge));
                if (!ne) {
                    free(nbp), free(nbd), free(nbc);
                    goto done;
                }
                ed = ne;
                double dl = sqrt(nbd[z]) / (2 * h);
                ed[ned].a = k < nbp[z] ? k : nbp[z], ed[ned].b = k < nbp[z] ? nbp[z] : k;
                ed[ned].w = 0.5 * fmin(pc[k].n, pc[nbp[z]].n) / (1 + dl * dl);
                ed[ned].c = nbc[z];
                ned++;
            }
        }
        free(nbp), free(nbd), free(nbc);
    }
    /* one edge per pair of pieces (the strongest), both ways in a list per piece */
    if (ned > 1) qsort(ed, (size_t)ned, sizeof(redge), cmp_redge);
    {
        int k = 0;
        for (int i = 0; i < ned; i++)
            if (k == 0 || ed[i].a != ed[k - 1].a || ed[i].b != ed[k - 1].b) ed[k++] = ed[i];
        ned = k;
    }
    e0 = calloc((size_t)npc + 2, sizeof(int));
    T = malloc(sizeof(simil) * (size_t)(npc + 1));
    Tn = malloc(sizeof(simil) * (size_t)(npc + 1));
    int *el = malloc(sizeof(int) * (size_t)(2 * ned + 1));
    if (!e0 || !T || !Tn || !el) {
        free(el);
        goto done;
    }
    for (int i = 0; i < ned; i++) e0[ed[i].a + 1]++, e0[ed[i].b + 1]++;
    for (int k = 0; k < npc; k++) e0[k + 1] += e0[k];
    {
        int *at = malloc(sizeof(int) * (size_t)(npc + 1));
        if (!at) {
            free(el);
            goto done;
        }
        memcpy(at, e0, sizeof(int) * (size_t)npc);
        for (int i = 0; i < ned; i++) el[at[ed[i].a]++] = i, el[at[ed[i].b]++] = i;
        free(at);
    }
    /* where each piece starts: what has not moved holds, and from there each piece joined to a
     * placed one is turned about the point where they meet, by the turn that lays it best on B (a
     * search all round), so an arm finds its new angle about its shoulder however far it swung */
    {
        double cap = fmax(0.03 * diag, 4 * step), tol = (2 * step) * (2 * step);
        double *cid = malloc(sizeof(double) * (size_t)(npc + 1)), *cs = malloc(sizeof(double) * (size_t)(npc + 1));
        double *defin = malloc(sizeof(double) * (size_t)(npc + 1));
        int *placed = calloc((size_t)npc + 1, sizeof(int)), *queue = malloc(sizeof(int) * (size_t)(npc + 1));
        pt *qa = NULL, *qb = NULL;
        double *qw = NULL;
        int maxn = 0;
        for (int k = 0; k < npc; k++) maxn = pc[k].n > maxn ? pc[k].n : maxn;
        qa = malloc(sizeof(pt) * (size_t)(maxn + 2));
        qb = malloc(sizeof(pt) * (size_t)(maxn + 2));
        qw = malloc(sizeof(double) * (size_t)(maxn + 2));
        if (!cid || !cs || !defin || !placed || !queue || !qa || !qb || !qw) {
            free(cid), free(cs), free(defin), free(placed), free(queue), free(qa), free(qb), free(qw), free(el);
            goto done;
        }
        simil id = {1, 0, 0, 0};
        for (int k = 0; k < npc; k++) {
            T[k] = s;
            cid[k] = piece_cost(A, B, &gb, &pc[k], &id, cap);
            cs[k] = piece_cost(A, B, &gb, &pc[k], &s, cap);
            /* how far from a straight line the piece is: a straight piece can slide along itself */
            double mx = 0, my = 0, sxx = 0, syy = 0, sxy = 0;
            for (int i = pc[k].s0; i < pc[k].s0 + pc[k].n; i++) mx += A->p[i].x, my += A->p[i].y;
            mx /= pc[k].n, my /= pc[k].n;
            for (int i = pc[k].s0; i < pc[k].s0 + pc[k].n; i++) {
                double dx = A->p[i].x - mx, dy = A->p[i].y - my;
                sxx += dx * dx, syy += dy * dy, sxy += dx * dy;
            }
            double tr = sxx + syy, det = sxx * syy - sxy * sxy, dsc = sqrt(fmax(tr * tr / 4 - det, 0));
            double l1 = tr / 2 + dsc, l2 = tr / 2 - dsc;
            defin[k] = l1 > 0 ? l2 / l1 : 0;
        }
        int qh = 0, qt = 0;
        for (int k = 0; k < npc; k++)
            if (cid[k] <= tol) T[k] = id, placed[k] = 1, queue[qt++] = k;
        for (;;) {
            while (qh < qt) {
                int k = queue[qh++];
                for (int e = e0[k]; e < e0[k + 1]; e++) {
                    const redge *E = &ed[el[e]];
                    int l = E->a == k ? E->b : E->a;
                    if (placed[l]) continue;
                    /* the turn about the meeting point, in 5 degree steps, then finer: all round
                     * for a piece of another line (an arm swings about its shoulder however far),
                     * within a right angle for the next piece along the same line, which bends
                     * there but never folds back over the piece before it (a straight piece laid
                     * back over its neighbour fits a straight line just as well) */
                    int along = A->sub[pc[l].s0] == A->sub[pc[k].s0];
                    double pen = tol * (along ? 0.05 : 0.01), lim = along ? M_PI / 2 : M_PI;
                    double best = 1e300, bth = 0;
                    for (int a = -36; a < 36; a++) {
                        double th = a * (M_PI / 36);
                        if (fabs(th) > lim) continue;
                        simil Tt = turn_after(&T[k], E->c, th);
                        double c = piece_cost(A, B, &gb, &pc[l], &Tt, cap) + pen * (th * th);
                        if (c < best) best = c, bth = th;
                    }
                    for (double d = M_PI / 72; d > M_PI / 2000; d /= 2) {
                        double c0 = best, th0 = bth;
                        for (int sgn = -1; sgn <= 1; sgn += 2) {
                            double th = th0 + sgn * d;
                            if (fabs(th) > lim) continue;
                            simil Tt = turn_after(&T[k], E->c, th);
                            double c = piece_cost(A, B, &gb, &pc[l], &Tt, cap) + pen * (th * th);
                            if (c < c0) c0 = c, bth = th;
                        }
                        best = c0;
                    }
                    T[l] = turn_after(&T[k], E->c, bth);
                    /* and the piece's own fit, its meeting point held */
                    for (int it = 0; it < 4; it++) {
                        double m = sqrt(T[l].lr * T[l].lr + T[l].li * T[l].li);
                        int q = 0;
                        for (int i = pc[l].s0; i < pc[l].s0 + pc[l].n; i++) {
                            pt y1 = sim_apply(&T[l], A->p[i]);
                            int j = grid_like(&gb, B, NULL, 0, A, i, y1, prot(A->t[i], T[l].lr / m, T[l].li / m), cap, 0.6);
                            if (j >= 0 && pd2(y1, B->p[j]) <= 4 * tol) qa[q] = A->p[i], qb[q] = B->p[j], qw[q] = 1, q++;
                        }
                        qa[q] = E->c, qb[q] = sim_apply(&T[k], E->c), qw[q] = 0.5 * pc[l].n + 1, q++;
                        if (q < 3) break;
                        T[l] = procrustes(qa, qb, qw, q, slo, shi);
                    }
                    placed[l] = 1;
                    queue[qt++] = l;
                }
            }
            /* a part nothing placed reached: its best placed piece by the whole's similarity (not a
             * straight one, which could lie anywhere along its match), or by leaving it be */
            int pick = -1;
            double pc0 = 1e300;
            for (int k = 0; k < npc; k++) {
                if (placed[k]) continue;
                double c = fmin(cs[k] + (defin[k] < 0.05 ? tol * 4 : 0), cid[k]);
                if (c < pc0) pc0 = c, pick = k;
            }
            if (pick < 0) break;
            T[pick] = cid[pick] <= cs[pick] ? id : s;
            placed[pick] = 1;
            queue[qt++] = pick;
        }
        free(cid), free(cs), free(defin), free(placed), free(queue), free(qa), free(qb), free(qw);
    }
    simil *T0 = malloc(sizeof(simil) * (size_t)(npc + 1));
    if (!T0) {
        free(el);
        goto done;
    }
    memcpy(T0, T, sizeof(simil) * (size_t)npc);
    /* the pieces registered: nearest points by each piece's own similarity, trimmed, then each
     * piece fitted to its points, its neighbours where they meet, and a little to where it
     * started */
    {
        int maxn = 0;
        for (int k = 0; k < npc; k++) maxn = pc[k].n > maxn ? pc[k].n : maxn;
        int cap = maxn + 2 * ned + 8;
        pt *qa = malloc(sizeof(pt) * (size_t)cap), *qb = malloc(sizeof(pt) * (size_t)cap);
        double *qw = malloc(sizeof(double) * (size_t)cap);
        if (!qa || !qb || !qw) {
            free(qa), free(qb), free(qw), free(el), free(T0);
            goto done;
        }
        int st = n > 8000 ? n / 8000 : 1;
        for (int it = 0; it < 20 && npc > 1; it++) {
            double r = fmax(diag * (0.12 + (0.02 - 0.12) * it / 19.0), 3 * step);
            int k = 0;
            for (int i = 0; i < n; i++) {
                mb[i] = -1;
                if (i % st) continue;
                const simil *Tp = &T[pid[i]];
                double m = sqrt(Tp->lr * Tp->lr + Tp->li * Tp->li);
                pt q = sim_apply(Tp, A->p[i]);
                pt t = prot(A->t[i], Tp->lr / m, Tp->li / m);
                int j = grid_like(&gb, B, NULL, 0, A, i, q, t, r, 0.6);
                if (j < 0) continue;
                mb[i] = j;
                dd[k++] = w[i] = sqrt(pd2(q, B->p[j]));
            }
            if (k < 3) break;
            qsort(dd, (size_t)k, sizeof(double), cmp_dbl);
            double cut = 2.5 * dd[k / 2] + step;
            for (int sw = 0; sw < 3; sw++) {
                for (int p = 0; p < npc; p++) {
                    int q = 0;
                    for (int i = pc[p].s0; i < pc[p].s0 + pc[p].n; i++)
                        if (mb[i] >= 0 && w[i] <= cut) qa[q] = A->p[i], qb[q] = B->p[mb[i]], qw[q] = 1, q++;
                    for (int e = e0[p]; e < e0[p + 1]; e++) {
                        const redge *E = &ed[el[e]];
                        int o = E->a == p ? E->b : E->a;
                        qa[q] = E->c, qb[q] = sim_apply(&T[o], E->c), qw[q] = E->w, q++;
                    }
                    int reps[3] = {pc[p].s0, pc[p].s0 + pc[p].n / 2, pc[p].s0 + pc[p].n - 1};
                    for (int z = 0; z < 3; z++) qa[q] = A->p[reps[z]], qb[q] = sim_apply(&T0[p], A->p[reps[z]]), qw[q] = 0.05 * pc[p].n, q++;
                    Tn[p] = procrustes(qa, qb, qw, q, slo, shi);
                }
                memcpy(T, Tn, sizeof(simil) * (size_t)npc);
            }
        }
        free(qa), free(qb), free(qw);
    }
    free(el), free(T0);
    /* three placements, each finished by the smooth field: from the pieces (a part swung about
     * its joint); from the whole's similarity alone; and from the whole's similarity and the
     * blocks' flow (a face that slides across a turning head) */
    for (int i = 0; i < n; i++) {
        const simil *Tp = npc ? &T[pid[i]] : &s;
        double m = sqrt(Tp->lr * Tp->lr + Tp->li * Tp->li);
        y0[i] = sim_apply(Tp, A->p[i]);
        rot[i] = P(Tp->lr / m, Tp->li / m);
    }
    refine_field(A, B, &gb, diag, step, 0, NULL, y0, rot, Y[0], rx, ry, fx, fy, ox, oy, w, dd);
    pt sr = P(s.lr / ms, s.li / ms);
    for (int i = 0; i < n; i++) y0[i] = sim_apply(&s, A->p[i]), rot[i] = sr, ways[i] = prot(A->t[i], sr.x, sr.y);
    refine_field(A, B, &gb, diag, step, 0, NULL, y0, rot, Y[1], rx, ry, fx, fy, ox, oy, w, dd);
    if (block_flow(y0, n, B->p, B->n, diag, pa)) goto done;
    for (int i = 0; i < n; i++) pa[i] = padd(y0[i], pa[i]);
    refine_field(A, B, &gb, diag, step, 0, NULL, pa, rot, Y[2], rx, ry, fx, fy, ox, oy, w, dd);
    /* the lines' moves chosen together, from the whole's similarity and each of those; then a
     * smooth field over them, by the lines that found a partner */
    {
        const pt *place[3] = {Y[0], Y[1], Y[2]};
        simil pan[JT_PANS];
        int npan = A->sd ? shared_moves(A, B, &gb, diag, step, pan) : 0;
        /* (from where the whole's move has them) */
        simil back = sim_back(&s);
        for (int z = 0; z < npan; z++) ly->s[z] = pan[z], pan[z] = sim_after(&pan[z], &back);
        ly->n = npan > 0 ? npan : 0;
        if (npan < 0 || joint_moves(A, B, fa, fb, &s, y0, ways, place, 3, pan, npan, diag, step, h, pa, has)) goto done;
        for (int i = 0; i < n; i++) y0[i] = padd(y0[i], pa[i]);
        for (int i = 0; i < n; i++) pb[i] = prot(A->t[i], sr.x, sr.y);
        placed_ways(A, y0, pb, ways);
        for (int i = 0; i < n; i++) rot[i] = P(pdot(A->t[i], ways[i]), pcross(A->t[i], ways[i]));
        refine_field(A, B, &gb, diag, step, 2, has, y0, rot, y, rx, ry, fx, fy, ox, oy, w, dd);
        placed_ways(A, y, pb, ways);
        for (int i = 0; i < n; i++) rot[i] = P(pdot(A->t[i], ways[i]), pcross(A->t[i], ways[i]));
    }
    rc = 0;
done:
    free(pa), free(pb), free(w), free(dd), free(rx), free(ry), free(fx), free(fy), free(ox), free(oy);
    free(pid), free(mb), free(y0), free(pc), free(ed), free(T), free(Tn), free(e0);
    for (int z = 0; z < 3; z++) free(Y[z]);
    free(ways), free(has);
    grid_free(&gb), grid_free(&ga);
    return rc;
}

/* one run of A's samples (ia[0..L-1], each landed at y[ia[k]]) laid in order along B's line
 * sbj (B samples bo .. bo + bn - 1, closed or not): the partners' indices (unwrapped, s[k] the
 * first snaps) chosen again by dynamic programming within W of the first snaps, moving on by 0,
 * 1 or 2 each step in direction dir; out gets the new partners */
static int align_run(const sset *SB, const pt *y, const int *ia, const double *s, int L, int bo, int bn, int bcl, int dir, double step,
                     int *out) {
    enum { W = 8, NW = 2 * W + 1 };
    double *cost = malloc(sizeof(double) * (size_t)L * NW);
    signed char *back = malloc((size_t)L * NW);
    int *base = malloc(sizeof(int) * (size_t)L);
    if (!cost || !back || !base) {
        free(cost), free(back), free(base);
        return -1;
    }
    double mu = 0.25 * step * step; /* the cost of B standing still or skipping a sample */
    for (int k = 0; k < L; k++) base[k] = (int)floor(s[k] + 0.5) - W;
    for (int k = 0; k < L; k++)
        for (int c = 0; c < NW; c++) {
            int j = base[k] + c, jj = j;
            double d;
            if (bcl) jj = ((jj % bn) + bn) % bn;
            if (!bcl && (j < 0 || j >= bn)) d = 1e300;
            else d = pd2(y[ia[k]], SB->p[bo + jj]);
            double best = k == 0 ? 0 : 1e300;
            int bb = -1;
            if (k > 0 && d < 1e299)
                for (int st = 0; st <= 2; st++) {
                    int jp = j - dir * st, cp = jp - base[k - 1];
                    if (cp < 0 || cp >= NW) continue;
                    double v = cost[(size_t)(k - 1) * NW + cp];
                    if (v >= 1e299) continue;
                    v += st == 1 ? 0 : mu;
                    if (v < best) best = v, bb = cp;
                }
            cost[(size_t)k * NW + c] = d < 1e299 && best < 1e299 ? best + d : 1e300;
            back[(size_t)k * NW + c] = (signed char)bb;
        }
    int bc = -1;
    double bv = 1e300;
    for (int c = 0; c < NW; c++)
        if (cost[(size_t)(L - 1) * NW + c] < bv) bv = cost[(size_t)(L - 1) * NW + c], bc = c;
    int rc = 1; /* no path: leave the run as it was */
    if (bc >= 0) {
        for (int k = L - 1; k >= 0; k--) {
            int j = base[k] + bc;
            out[k] = bcl ? bo + ((j % bn) + bn) % bn : bo + j;
            bc = k > 0 ? back[(size_t)k * NW + bc] : -1;
            if (k > 0 && bc < 0) break;
        }
        rc = 0;
    }
    free(cost), free(back), free(base);
    return rc;
}

/* every run of A's kept samples on one line of B (gaps of two or fewer inside it bridged) laid
 * along that line in order (align_run); only the lines of A marked in only, when it is given */
static int align_runs(const sset *SA, const sset *SB, const pt *y, int *snap, unsigned char *mt, double step, const unsigned char *only) {
    int *ia = malloc(sizeof(int) * (size_t)(SA->n + 1)), *out = malloc(sizeof(int) * (size_t)(SA->n + 1));
    double *sv = malloc(sizeof(double) * (size_t)(SA->n + 1));
    if (!ia || !out || !sv) {
        free(ia), free(out), free(sv);
        return -1;
    }
    for (int sa = 0; sa < SA->nsub; sa++) {
        int cnt = SA->sn[sa], o = SA->s0[sa];
        if (only && !only[sa]) continue;
        for (int k = 0; k < cnt;) {
            if (!mt[o + k]) {
                k++;
                continue;
            }
            int sbj = SB->sub[snap[o + k]], bo = SB->s0[sbj], bcl = SB->per[sbj] > 0, bn = bcl ? SB->per[sbj] : SB->sn[sbj];
            /* the run: from k while the kept samples stay on sbj, gaps of two or fewer bridged */
            int last = k;
            for (int e = k + 1; e < cnt; e++) {
                if (mt[o + e] && SB->sub[snap[o + e]] == sbj) last = e;
                else if (mt[o + e] || e - last > 2) break;
            }
            int L = last - k + 1;
            /* the first snaps, unwrapped round a closed line of B; a gap's from its ends */
            int nk = 0;
            double prev = 0;
            for (int e = k; e <= last; e++) {
                ia[e - k] = o + e;
                if (!mt[o + e]) continue;
                double v = snap[o + e] - bo;
                if (nk && bcl) {
                    while (v - prev > bn / 2.0) v -= bn;
                    while (prev - v > bn / 2.0) v += bn;
                }
                sv[e - k] = prev = v, nk++;
            }
            for (int e = 0; e < L; e++) {
                if (mt[o + k + e]) continue;
                int a = e - 1, b = e + 1;
                while (!mt[o + k + b]) b++;
                sv[e] = sv[a] + (sv[b] - sv[a]) * (e - a) / (double)(b - a);
            }
            double dsum = sv[L - 1] - sv[0];
            if (L >= 3 && fabs(dsum) >= 1) {
                int dir = dsum > 0 ? 1 : -1;
                int r = align_run(SB, y, ia, sv, L, bo, bn, bcl, dir, step, out);
                if (r < 0) {
                    free(ia), free(out), free(sv);
                    return -1;
                }
                if (r == 0)
                    for (int e = 0; e < L; e++) snap[o + k + e] = out[e], mt[o + k + e] = 1;
            }
            k = last + 1;
        }
    }
    free(ia), free(out), free(sv);
    return 0;
}

/* the runs of each line of A kept only where they go along their line of B in one order. Of the
 * runs on one line of B, the ones that follow each other along it the way they follow each other
 * along A, one way round, the most samples in all, are kept: a line paired piece by piece with
 * pieces of another taken in a jumbled order, some forwards and some back, would cross itself
 * between the keys. A run of eight or more samples of A that gets under a quarter as far along
 * B from its first to its last (a stretch of line squashed to a point, or folded back on
 * itself) goes too. */
typedef struct {
    int q0, q1, b, n;
    double s, e;
} orun;

static int order_runs(const sset *SA, const sset *SB, const int *snap, unsigned char *mt) {
    int cap = 0;
    orun *ru = NULL;
    double *val = NULL, *a = NULL, *z = NULL;
    int *prv = NULL, *idx = NULL, *chain = NULL;
    unsigned char *keep = NULL;
    int rc = -1;
    for (int sa = 0; sa < SA->nsub; sa++) {
        int cnt = SA->sn[sa], o = SA->s0[sa], cl = SA->per[sa] > 0;
        if (cnt < 2) continue;
        /* a closed line is read from the start of its longest gap, or else from a change of partner */
        int st = 0;
        if (cl) {
            int bl = 0, bs = -1;
            for (int k = 0; k < cnt; k++) {
                if (mt[o + k] || !mt[o + (k + cnt - 1) % cnt]) continue;
                int l = 0;
                while (l < cnt && !mt[o + (k + l) % cnt]) l++;
                if (l > bl) bl = l, bs = k;
            }
            if (bs < 0)
                for (int k = 0; k < cnt && bs < 0; k++) {
                    int kp = (k + cnt - 1) % cnt;
                    if (mt[o + k] && (!mt[o + kp] || SB->sub[snap[o + k]] != SB->sub[snap[o + kp]])) bs = k;
                }
            if (bs < 0) continue; /* kept all round, on one line: one run */
            st = bs;
        }
        int nr = 0;
        for (int q = 0; q < cnt;) {
            int k = (st + q) % cnt;
            if (!mt[o + k]) {
                q++;
                continue;
            }
            int sbj = SB->sub[snap[o + k]], bo = SB->s0[sbj], bcl = SB->per[sbj] > 0, bn = bcl ? SB->per[sbj] : SB->sn[sbj];
            int lq = q, n = 1;
            double s = snap[o + k] - bo, prev = s;
            for (int e = q + 1; e < cnt; e++) {
                int ke = (st + e) % cnt;
                if (mt[o + ke] && SB->sub[snap[o + ke]] == sbj) {
                    double v = snap[o + ke] - bo;
                    if (bcl) {
                        while (v - prev > bn / 2.0) v -= bn;
                        while (prev - v > bn / 2.0) v += bn;
                    }
                    prev = v, lq = e, n++;
                } else if (mt[o + ke] || e - lq > 2)
                    break;
            }
            if (nr == cap) {
                int nc = cap ? 2 * cap : 32;
                void *p1 = realloc(ru, sizeof(orun) * (size_t)nc), *p2;
                if (!p1) goto done;
                ru = p1;
                p2 = realloc(val, sizeof(double) * 3 * (size_t)nc);
                if (!p2) goto done;
                val = p2;
                p1 = realloc(prv, sizeof(int) * 3 * (size_t)nc);
                if (!p1) goto done;
                prv = p1;
                p2 = realloc(keep, (size_t)nc);
                if (!p2) goto done;
                keep = p2;
                cap = nc;
                a = val + cap, z = val + 2 * cap, idx = prv + cap, chain = prv + 2 * cap;
            }
            ru[nr].q0 = q, ru[nr].q1 = lq, ru[nr].b = sbj, ru[nr].n = n, ru[nr].s = s, ru[nr].e = prev;
            nr++;
            q = lq + 1;
        }
        for (int r = 0; r < nr; r++) keep[r] = 0;
        for (int r = 0; r < nr; r++) {
            int sbj = ru[r].b, done_b = 0;
            for (int r2 = 0; r2 < r; r2++)
                if (ru[r2].b == sbj) done_b = 1;
            if (done_b) continue;
            int m = 0;
            for (int r2 = r; r2 < nr; r2++)
                if (ru[r2].b == sbj) idx[m++] = r2;
            int bcl = SB->per[sbj] > 0, bn = bcl ? SB->per[sbj] : SB->sn[sbj];
            double tol = 3, bestv = -1;
            int bestm = 0;
            for (int dir = 1; dir >= -1; dir -= 2)
                for (int f = 0; f < m; f++) {
                    const orun *F = &ru[idx[f]];
                    if (dir * (F->e - F->s) < -2) continue;
                    for (int t = f; t < m; t++) {
                        const orun *T = &ru[idx[t]];
                        double d0 = dir * (T->s - F->s);
                        if (bcl) d0 -= bn * floor(d0 / bn);
                        a[t] = d0, z[t] = d0 + dir * (T->e - T->s);
                        val[t] = -1, prv[t] = -1;
                        if (dir * (T->e - T->s) < -2 || (bcl && z[t] > bn + tol)) continue;
                        if (t == f) {
                            val[t] = T->n;
                            continue;
                        }
                        for (int p = f; p < t; p++)
                            if (val[p] >= 0 && a[t] >= z[p] - tol && a[t] >= a[p] && val[p] + T->n > val[t]) val[t] = val[p] + T->n, prv[t] = p;
                    }
                    for (int t = f; t < m; t++)
                        if (val[t] > bestv) {
                            bestv = val[t], bestm = 0;
                            for (int p = t; p >= 0; p = prv[p]) chain[bestm++] = idx[p];
                        }
                }
            for (int c = 0; c < bestm; c++) keep[chain[c]] = 1;
        }
        for (int r = 0; r < nr; r++) {
            int len = ru[r].q1 - ru[r].q0;
            if (len >= 7 && fabs(ru[r].e - ru[r].s) + 1 < 0.25 * len) keep[r] = 0;
            if (keep[r]) continue;
            for (int q = ru[r].q0; q <= ru[r].q1; q++) mt[o + (st + q) % cnt] = 0;
        }
    }
    rc = 0;
done:
    free(ru), free(val), free(prv), free(keep);
    return rc;
}

/* every run of A's kept samples on one line of B (gaps of two or fewer bridged), its places along
 * B smoothed by a local straight-line fit over a Gaussian of 2 hs samples (hs: the line spacing in
 * samples), kept in order; a closed line paired round the whole of a closed line goes evenly round.
 * Only the lines of A marked in only, when it is given. */
static int evenout_runs(const sset *SA, const sset *SB, int *snap, unsigned char *mt, double hs, const unsigned char *only) {
    double sg = 2 * hs;
    int R = (int)ceil(3 * sg);
    double *sv = malloc(sizeof(double) * (size_t)(SA->n + 1)), *sm = malloc(sizeof(double) * (size_t)(SA->n + 1));
    double *gw = malloc(sizeof(double) * (size_t)(R + 1)), *bv = malloc(sizeof(double) * (size_t)(SA->n + 1));
    int *bc = malloc(sizeof(int) * (size_t)(SA->n + 1));
    if (!sv || !sm || !gw || !bv || !bc) {
        free(sv), free(sm), free(gw), free(bv), free(bc);
        return -1;
    }
    for (int d = 0; d <= R; d++) gw[d] = ib_exp(-(double)d * d / (2 * sg * sg));
    for (int sa = 0; sa < SA->nsub; sa++) {
        int cnt = SA->sn[sa], o = SA->s0[sa];
        if (only && !only[sa]) continue;
        for (int k = 0; k < cnt;) {
            if (!mt[o + k]) {
                k++;
                continue;
            }
            int sbj = SB->sub[snap[o + k]], bo = SB->s0[sbj], bcl = SB->per[sbj] > 0, bn = bcl ? SB->per[sbj] : SB->sn[sbj];
            int last = k;
            for (int e = k + 1; e < cnt; e++) {
                if (mt[o + e] && SB->sub[snap[o + e]] == sbj) last = e;
                else if (mt[o + e] || e - last > 2) break;
            }
            int L = last - k + 1;
            if (L < 3) {
                k = last + 1;
                continue;
            }
            int nk = 0;
            double prev = 0;
            for (int e = k; e <= last; e++) {
                if (!mt[o + e]) continue;
                double v = snap[o + e] - bo;
                if (nk && bcl) {
                    while (v - prev > bn / 2.0) v -= bn;
                    while (prev - v > bn / 2.0) v += bn;
                }
                sv[e - k] = prev = v, nk++;
            }
            for (int e = 0; e < L; e++) {
                if (mt[o + k + e]) continue;
                int a = e - 1, b = e + 1;
                while (!mt[o + k + b]) b++;
                sv[e] = sv[a] + (sv[b] - sv[a]) * (e - a) / (double)(b - a);
            }
            double tot = sv[L - 1] - sv[0];
            int dir = tot >= 0 ? 1 : -1;
            /* round the whole loop (a closed line of A paired all round a closed line of B): evenly
             * round it, from where the pairing puts it on average, as a ring or an eye that moves
             * or opens is paired; its points do not slide round it */
            int loop = SA->per[sa] > 0 && bcl && L == cnt && fabs(fabs(tot) - bn) < 0.25 * bn + 2;
            if (loop) {
                double rate = dir * (double)bn / SA->per[sa], off = 0;
                for (int e = 0; e < L; e++) off += sv[e] - e * rate;
                off /= L;
                for (int e = 0; e < L; e++) {
                    int j = (int)floor(off + e * rate + 0.5);
                    snap[o + k + e] = bo + ((j % bn) + bn) % bn, mt[o + k + e] = 1;
                }
                k = last + 1;
                continue;
            }
            for (int e = 0; e < L; e++) {
                double s0 = 0, s1 = 0, s2 = 0, t0 = 0, t1 = 0;
                for (int d = -R; d <= R; d++) {
                    int j = e + d;
                    double v;
                    if (j < 0 || j >= L) continue;
                    v = sv[j];
                    double w = gw[d < 0 ? -d : d];
                    s0 += w, s1 += w * d, s2 += w * d * d, t0 += w * v, t1 += w * d * v;
                }
                double den = s0 * s2 - s1 * s1;
                sm[e] = den > 1e-12 ? (t0 * s2 - s1 * t1) / den : t0 / s0;
            }
            /* kept in order: the nearest places that go one way (pooled where they turn back), so
             * a run that folds back is pressed flat where it folds, not held at its first place */
            int nb = 0;
            for (int e = 0; e < L; e++) {
                bv[nb] = dir * sm[e], bc[nb] = 1, nb++;
                while (nb > 1 && bv[nb - 2] > bv[nb - 1]) {
                    bv[nb - 2] = (bv[nb - 2] * bc[nb - 2] + bv[nb - 1] * bc[nb - 1]) / (bc[nb - 2] + bc[nb - 1]);
                    bc[nb - 2] += bc[nb - 1], nb--;
                }
            }
            for (int b = 0, e = 0; b < nb; b++)
                for (int c = 0; c < bc[b]; c++) sm[e++] = dir * bv[b];
            for (int e = 0; e < L; e++) {
                int j = (int)floor(sm[e] + 0.5);
                if (bcl) j = ((j % bn) + bn) % bn;
                else j = j < 0 ? 0 : j >= bn ? bn - 1 : j;
                snap[o + k + e] = bo + j, mt[o + k + e] = 1;
            }
            k = last + 1;
        }
    }
    free(sv), free(sm), free(gw), free(bv), free(bc);
    return 0;
}

/* a line's end that turns over between the keys (a mouth's corner drawn turned down in one key and
 * up in the other): the field and the pairing lay that end on the other key's end all the same,
 * and the in-betweens swing it round through the line it joins, kinked. So each run of A's kept
 * samples on one line of B (gaps of two or fewer bridged; a closed line read from its longest gap,
 * or else from where its partner changes; a closed line paired all round one line has no ends) is
 * laid on its partners by a similarity, each sample weighted by how far its partner moves on along
 * B (samples the pairing pressed onto one place count little). A stretch of three samples or more
 * at either end of the run whose tangents, so turned, run against their partners' (the cosine,
 * taken the run's way along B, below -IB_FLIP), with the samples next to it still turned by more
 * than 60 degrees, is no longer paired: that end is drawn anew (it goes, and the other key's end
 * comes), not swung round. A stretch inside a run is left (there the line folds, and keeping the
 * order along B presses it flat). The lines of A it cuts are marked in chg. */
#define IB_FLIP 0.7
static int unflip_runs(const sset *SA, const sset *SB, const int *snap, unsigned char *mt, unsigned char *chg) {
    int maxn = 0;
    for (int s = 0; s < SA->nsub; s++)
        if (SA->sn[s] > maxn) maxn = SA->sn[s];
    pt *qa = malloc(sizeof(pt) * (size_t)(maxn + 1)), *qb = malloc(sizeof(pt) * (size_t)(maxn + 1));
    double *w = malloc(sizeof(double) * (size_t)(maxn + 1));
    int *ks = malloc(sizeof(int) * (size_t)(maxn + 1));
    unsigned char *fl = malloc((size_t)maxn + 1);
    if (!qa || !qb || !w || !ks || !fl) {
        free(qa), free(qb), free(w), free(ks), free(fl);
        return -1;
    }
    for (int sa = 0; sa < SA->nsub; sa++) {
        int cnt = SA->sn[sa], o = SA->s0[sa], st = 0;
        if (cnt < 6) continue;
        if (SA->per[sa] > 0) {
            int bl = 0, bs = -1;
            for (int k = 0; k < cnt; k++) {
                if (mt[o + k] || !mt[o + (k + cnt - 1) % cnt]) continue;
                int l = 0;
                while (l < cnt && !mt[o + (k + l) % cnt]) l++;
                if (l > bl) bl = l, bs = k;
            }
            for (int k = 0; k < cnt && bs < 0; k++) {
                int kp = (k + cnt - 1) % cnt;
                if (mt[o + k] && mt[o + kp] && SB->sub[snap[o + k]] != SB->sub[snap[o + kp]]) bs = k;
            }
            if (bs < 0) continue;
            st = bs;
        }
        for (int q = 0; q < cnt;) {
            int k = (st + q) % cnt;
            if (!mt[o + k]) {
                q++;
                continue;
            }
            int sbj = SB->sub[snap[o + k]], bo = SB->s0[sbj], bcl = SB->per[sbj] > 0, bn = bcl ? SB->per[sbj] : SB->sn[sbj];
            int n = 0, lq = q;
            double s0 = snap[o + k] - bo, prev = s0;
            ks[n] = k, qa[n] = SA->p[o + k], qb[n] = SB->p[snap[o + k]], w[n] = 1, n++;
            for (int e = q + 1; e < cnt; e++) {
                int ke = (st + e) % cnt;
                if (mt[o + ke] && SB->sub[snap[o + ke]] == sbj) {
                    double v = snap[o + ke] - bo;
                    if (bcl) {
                        while (v - prev > bn / 2.0) v -= bn;
                        while (prev - v > bn / 2.0) v += bn;
                    }
                    ks[n] = ke, qa[n] = SA->p[o + ke], qb[n] = SB->p[snap[o + ke]], w[n] = fmin(fabs(v - prev), 2) + 0.05, n++;
                    prev = v, lq = e;
                } else if (mt[o + ke] || e - lq > 2)
                    break;
            }
            q = lq + 1;
            if (n < 6 || fabs(prev - s0) < 2) continue;
            double sgn = prev > s0 ? 1 : -1;
            simil S = procrustes(qa, qb, w, n, 0.5, 2);
            double m = sqrt(S.lr * S.lr + S.li * S.li), cr = S.lr / m, ci = S.li / m;
            /* 2: turned over; 1: turned by more than 60 degrees */
            for (int z = 0; z < n; z++) {
                int i = o + ks[z];
                double d = sgn * pdot(prot(SA->t[i], cr, ci), SB->t[snap[i]]);
                fl[z] = d < -IB_FLIP ? 2 : d < 0.5 ? 1 : 0;
            }
            /* the stretch turned over at the run's start (to z) and at its end (from e) */
            int z = 0, e = n;
            while (z < n && fl[z] == 2) z++;
            if (z < 3) z = 0;
            else
                while (z < n && fl[z]) z++;
            while (e > z && fl[e - 1] == 2) e--;
            if (n - e < 3) e = n;
            else
                while (e > z && fl[e - 1]) e--;
            if (z == 0 && e == n) continue;
            for (int x = 0; x < n; x++)
                if (x < z || x >= e) mt[o + ks[x]] = 0;
            chg[sa] = 1;
        }
    }
    free(qa), free(qb), free(w), free(ks), free(fl);
    return 0;
}

/* the lines of A and B not yet paired, paired by geometry into tracks */
/* where the field holds a region still beside one that moves, it mixes the two motions: an eye
 * that slides with the face under hair that holds still lands part way, on the hair, and pairs
 * with a strand. So each region of A (its samples within IB_VOTE_R line spacings of a middle,
 * one middle to each cell of a lattice half a region wide) tries the motions the field gives
 * round it (within four spacings: the most common to three steps, none beside a commoner one,
 * and the region's own median), each refined by a few steps of shifting the region onto its
 * nearest like lines of B, and is scored by the share of its samples that then lie within two
 * steps of a like line of B running their way. A region that one of them lays on B better than
 * the field does, by IB_VOTE_GAIN of its samples or more, takes that shift; each sample takes the
 * best such region that holds it, and a line takes the shifts only where most of it was voted to
 * move (the tip of a strand that reaches into an eye's region stays with its strand). */
#define IB_VOTE_R 1.5
#define IB_VOTE_GAIN 0.3
enum { VF_NC = 8 };
static int cmp_bin2(const void *a, const void *b) {
    const int *x = a, *y = b;
    return x[0] != y[0] ? (x[0] < y[0] ? -1 : 1) : x[1] != y[1] ? (x[1] < y[1] ? -1 : 1) : 0;
}
static int vote_field(const sset *A, const sset *B, const grid *gb, const int *clsA, const int *clsB, double step, double h, pt *y,
                      const pt *rot) {
    int n = A->n;
    if (n < 8 || B->n < 8) return 0;
    double r1 = IB_VOTE_R * h, r2 = 4 * h, capd = 6 * step, inl = 2 * step, bin = 3 * step;
    grid ga, gc;
    memset(&ga, 0, sizeof ga);
    memset(&gc, 0, sizeof gc);
    int *R = malloc(sizeof(int) * (size_t)n), *bk = malloc(sizeof(int) * (size_t)n * 2), *ub = malloc(sizeof(int) * (size_t)n * 3);
    int *cent = NULL;
    unsigned char *own = malloc((size_t)n);
    double *bs = malloc(sizeof(double) * (size_t)n), *mx = malloc(sizeof(double) * (size_t)n), *my = malloc(sizeof(double) * (size_t)n);
    pt *bc = malloc(sizeof(pt) * (size_t)n);
    int rc = -1, ncent = 0;
    if (!R || !bk || !ub || !own || !bs || !mx || !my || !bc) goto done;
    if (grid_build(&ga, A->p, n, h) || grid_build(&gc, A->p, n, 0.5 * r1)) goto done;
    /* the regions' middles: in each cell of the lattice, the sample nearest the cell's middle
     * (the lower on a tie) */
    cent = malloc(sizeof(int) * ((size_t)gc.gw * gc.gh + 1));
    if (!cent) goto done;
    for (int cell = 0; cell < gc.gw * gc.gh; cell++) {
        int bi = -1;
        double bd = 1e300;
        pt mid = P(gc.x0 + (cell % gc.gw + 0.5) * gc.cs, gc.y0 + (cell / gc.gw + 0.5) * gc.cs);
        for (int e = gc.start[cell]; e < gc.start[cell + 1]; e++) {
            int j = gc.idx[e];
            double d = pd2(A->p[j], mid);
            if (d < bd || (d == bd && j < bi)) bd = d, bi = j;
        }
        if (bi >= 0) cent[ncent++] = bi;
    }
    /* how well the field lays each sample on B */
    for (int i = 0; i < n; i++) {
        own[i] = grid_like(gb, B, clsB, clsA[i], A, i, y[i], prot(A->t[i], rot[i].x, rot[i].y), inl, 0.7) >= 0;
        bs[i] = -1;
    }
    int rr = (int)ceil(r2 / ga.cs);
    for (int cc = 0; cc < ncent; cc++) {
        int ci = cent[cc], nr = 0, nk = 0, no = 0;
        pt c0 = A->p[ci];
        int cx = grid_cell(&ga, c0.x, ga.x0, ga.gw), cy = grid_cell(&ga, c0.y, ga.y0, ga.gh);
        for (int yy = cy - rr; yy <= cy + rr; yy++) {
            if (yy < 0 || yy >= ga.gh) continue;
            for (int xx = cx - rr; xx <= cx + rr; xx++) {
                if (xx < 0 || xx >= ga.gw) continue;
                int cell = yy * ga.gw + xx;
                for (int e = ga.start[cell]; e < ga.start[cell + 1]; e++) {
                    int j = ga.idx[e];
                    double d = pd2(A->p[j], c0);
                    if (d > r2 * r2) continue;
                    pt dv = psub(y[j], A->p[j]);
                    bk[2 * nk] = (int)floor(dv.x / bin + 0.5), bk[2 * nk + 1] = (int)floor(dv.y / bin + 0.5), nk++;
                    if (d <= r1 * r1) R[nr++] = j, no += own[j];
                }
            }
        }
        if (nr < 8 || (double)no / nr >= 1 - IB_VOTE_GAIN) continue;
        /* the motions round it: each bin with its count (sorted by x, then y), then the most
         * common of those no commoner bin is beside (on a tie, the earlier), then the region's
         * own median */
        pt cand[VF_NC + 1];
        int nc = 0, nu = 0;
        qsort(bk, (size_t)nk, 2 * sizeof(int), cmp_bin2);
        for (int a = 0; a < nk;) {
            int b = a + 1;
            while (b < nk && bk[2 * b] == bk[2 * a] && bk[2 * b + 1] == bk[2 * a + 1]) b++;
            ub[3 * nu] = bk[2 * a], ub[3 * nu + 1] = bk[2 * a + 1], ub[3 * nu + 2] = b - a, nu++;
            a = b;
        }
        {
            int top[VF_NC], tc[VF_NC], nt = 0;
            for (int a = 0; a < nu; a++) {
                int cnt = ub[3 * a + 2], peak = 1, lo = a, hi = a;
                while (lo > 0 && ub[3 * (lo - 1)] >= ub[3 * a] - 1) lo--;
                while (hi + 1 < nu && ub[3 * (hi + 1)] <= ub[3 * a] + 1) hi++;
                for (int b = lo; b <= hi && peak; b++)
                    if (b != a && abs(ub[3 * b + 1] - ub[3 * a + 1]) <= 1 && (ub[3 * b + 2] > cnt || (ub[3 * b + 2] == cnt && b < a))) peak = 0;
                if (!peak) continue;
                int at = nt < VF_NC ? nt++ : -1;
                if (at < 0) { /* in place of the rarest, when commoner */
                    int r = 0;
                    for (int z = 1; z < VF_NC; z++)
                        if (tc[z] < tc[r]) r = z;
                    if (cnt > tc[r]) at = r;
                }
                if (at >= 0) top[at] = a, tc[at] = cnt;
            }
            for (int z = 0; z < nt; z++) cand[nc++] = P(ub[3 * top[z]] * bin, ub[3 * top[z] + 1] * bin);
        }
        for (int z = 0; z < nr; z++) mx[z] = y[R[z]].x - A->p[R[z]].x, my[z] = y[R[z]].y - A->p[R[z]].y;
        qsort(mx, (size_t)nr, sizeof(double), cmp_dbl);
        qsort(my, (size_t)nr, sizeof(double), cmp_dbl);
        cand[nc++] = P(mx[nr / 2], my[nr / 2]);
        /* each refined by shifting the region onto its nearest like lines of B, until it settles;
         * one that settles where an earlier one did scores the same */
        pt tr = rot[ci], bestc = P(0, 0), seen[VF_NC + 1];
        int best = -1, ns = 0;
        for (int k = 0; k < nc; k++) {
            pt c = cand[k];
            for (int it = 0; it < 4; it++) {
                double sx = 0, sy = 0;
                int m = 0;
                for (int z = 0; z < nr; z++) {
                    int i = R[z];
                    pt q = padd(A->p[i], c);
                    int j = grid_like(gb, B, clsB, clsA[i], A, i, q, prot(A->t[i], tr.x, tr.y), capd, 0.7);
                    if (j < 0) continue;
                    sx += B->p[j].x - q.x, sy += B->p[j].y - q.y, m++;
                }
                if (m < 3) break;
                pt dc = P(sx / m, sy / m);
                c = padd(c, dc);
                if (dc.x * dc.x + dc.y * dc.y < 0.01 * step * step) break;
            }
            int dup = 0;
            for (int z = 0; z < ns && !dup; z++) dup = pd2(seen[z], c) < 0.25 * step * step;
            if (dup) continue;
            seen[ns++] = c;
            int sc = 0;
            for (int z = 0; z < nr; z++) {
                int i = R[z];
                sc += grid_like(gb, B, clsB, clsA[i], A, i, padd(A->p[i], c), prot(A->t[i], tr.x, tr.y), inl, 0.7) >= 0;
            }
            if (sc > best) best = sc, bestc = c;
        }
        double fs = (double)best / nr;
        if (fs < (double)no / nr + IB_VOTE_GAIN) continue;
        for (int z = 0; z < nr; z++)
            if (fs > bs[R[z]]) bs[R[z]] = fs, bc[R[z]] = bestc;
    }
    for (int q = 0; q < A->nsub; q++) {
        int o = A->s0[q], cnt = A->sn[q], m = 0;
        for (int k = 0; k < cnt; k++) m += bs[o + k] >= 0;
        if (2 * m <= cnt) continue;
        for (int k = 0; k < cnt; k++)
            if (bs[o + k] >= 0) y[o + k] = padd(A->p[o + k], bc[o + k]);
    }
    rc = 0;
done:
    free(R), free(bk), free(ub), free(cent), free(own), free(bs), free(mx), free(my), free(bc);
    grid_free(&ga), grid_free(&gc);
    return rc;
}

/* heavy lines: a stroke wider and darker than most of its drawing's (by a fifth, and 0.15 in
 * luminance; both medians weighted by length), as a key draws the lids of its eyes, a closed eye
 * and the brows. Per shape; NULL when out of memory. */
typedef struct {
    double v, w;
} vw_t;

static int cmp_vw(const void *a, const void *b) {
    const vw_t *x = a, *y = b;
    return x->v < y->v ? -1 : x->v > y->v ? 1 : x->w < y->w ? -1 : x->w > y->w ? 1 : 0;
}

static double stroke_lum(const b1u_svg_shape *sh) {
    const float *c = sh->stroke_rgba;
    return 1 - c[3] * (1 - (0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2]));
}

static double wmedian(vw_t *a, int m) {
    qsort(a, (size_t)m, sizeof(vw_t), cmp_vw);
    double tot = 0, acc = 0;
    for (int k = 0; k < m; k++) tot += a[k].w;
    for (int k = 0; k < m; k++)
        if ((acc += a[k].w) >= 0.5 * tot) return a[k].v;
    return m ? a[m - 1].v : 0;
}

static unsigned char *heavy_shapes(const drawing *d) {
    unsigned char *hs = calloc((size_t)d->nsh + 1, 1);
    vw_t *w = malloc(sizeof(vw_t) * (size_t)(d->nsp + 1)), *l = malloc(sizeof(vw_t) * (size_t)(d->nsp + 1));
    if (!hs || !w || !l) {
        free(hs), free(w), free(l);
        return NULL;
    }
    int m = 0;
    double tot = 0;
    for (int s = 0; s < d->nsp; s++) {
        int k = d->sp[s].shape;
        const b1u_svg_shape *sh = &d->sh[k];
        if (k == d->bg || !sh->stroke || d->sp[s].len <= 0) continue;
        w[m].v = sh->stroke_width, w[m].w = d->sp[s].len;
        l[m].v = stroke_lum(sh), l[m].w = d->sp[s].len;
        tot += d->sp[s].len, m++;
    }
    if (m >= 5 && tot >= 20 * d->diag / 700) {
        double wm = wmedian(w, m), lm = wmedian(l, m);
        for (int k = 0; k < d->nsh; k++) {
            const b1u_svg_shape *sh = &d->sh[k];
            hs[k] = k != d->bg && sh->stroke && sh->stroke_width >= 1.2 * wm && stroke_lum(sh) <= lm - 0.15;
        }
    }
    free(w), free(l);
    return hs;
}

static unsigned char *heavy_samples(const drawing *d, const sset *S) {
    unsigned char *hs = heavy_shapes(d), *hv = calloc((size_t)S->n + 1, 1);
    if (!hs || !hv) {
        free(hs), free(hv);
        return NULL;
    }
    for (int i = 0; i < S->n; i++) hv[i] = hs[d->sp[S->sub[i]].shape];
    free(hs);
    return hv;
}

static int hv_root(int *par, int a) {
    while (par[a] != a) par[a] = par[par[a]], a = par[a];
    return a;
}

/* the heavy lines of a drawing joined into features: heavy subpaths within 2.5 spacings of each
 * other (a lid the tracer broke in three is one lid). feat[i]: the feature of sample i (its root
 * subpath), or -1 */
static int heavy_features(const sset *S, const unsigned char *hv, double step, int *feat) {
    int *par = malloc(sizeof(int) * (size_t)(S->nsub + 1)), *hs = malloc(sizeof(int) * (size_t)(S->n + 1)), nh = 0;
    if (!par || !hs) {
        free(par), free(hs);
        return -1;
    }
    for (int s = 0; s < S->nsub; s++) par[s] = s;
    for (int i = 0; i < S->n; i++)
        if (hv[i]) hs[nh++] = i;
    double r2 = 6.25 * step * step;
    for (int a = 0; a < nh; a++)
        for (int b = a + 1; b < nh; b++) {
            int i = hs[a], j = hs[b];
            if (S->sub[i] == S->sub[j] || pd2(S->p[i], S->p[j]) > r2) continue;
            int ra = hv_root(par, S->sub[i]), rb = hv_root(par, S->sub[j]);
            if (ra != rb) par[ra > rb ? ra : rb] = ra < rb ? ra : rb;
        }
    for (int i = 0; i < S->n; i++) feat[i] = hv[i] ? hv_root(par, S->sub[i]) : -1;
    free(par), free(hs);
    return 0;
}

/* the point of a heavy line of B (its samples ib[b0 .. b1 - 1], along their subpaths in order)
 * at axis coordinate t (sg: each sample's coordinate): where one of its subpaths crosses t, the
 * crossing nearest `near`; where none does (past its ends, or in a gap between its pieces), its
 * sample nearest t along the axis. *j0, *j1: the samples either side (equal when none crossed) */
static pt lid_point(const sset *SB, const int *ib, int b0, int b1, const double *sg, double t, pt near, int *j0, int *j1) {
    double bd = 1e300;
    pt best = near;
    int a0 = -1, a1 = -1;
    for (int k = b0; k + 1 < b1; k++) {
        int j = ib[k];
        if (ib[k + 1] != j + 1 || SB->sub[j + 1] != SB->sub[j]) continue;
        double u0 = sg[j] - t, u1 = sg[j + 1] - t;
        if ((u0 > 0 && u1 > 0) || (u0 < 0 && u1 < 0) || u0 == u1) continue;
        pt q = plerp(SB->p[j], SB->p[j + 1], u0 / (u0 - u1));
        double d = pd2(q, near);
        if (d < bd) bd = d, best = q, a0 = j, a1 = j + 1;
    }
    if (a0 < 0) {
        double bt = 1e300;
        for (int k = b0; k < b1; k++) {
            int j = ib[k];
            double dt = fabs(sg[j] - t);
            if (dt < bt || (dt == bt && a0 >= 0 && pd2(SB->p[j], near) < pd2(SB->p[a0], near))) bt = dt, a0 = j;
        }
        a1 = a0;
        best = SB->p[a0];
    }
    *j0 = a0, *j1 = a1;
    return best;
}

/* the principal axis of points p[idx[0 .. n - 1]] (a unit vector); *el: how thick they lie
 * across it, the second moment across over the second moment along */
static pt lid_axis(const pt *p, const int *idx, int n, double *el) {
    double cx = 0, cy = 0, a = 0, b = 0, c = 0;
    for (int k = 0; k < n; k++) cx += p[idx[k]].x, cy += p[idx[k]].y;
    cx /= n, cy /= n;
    for (int k = 0; k < n; k++) {
        double dx = p[idx[k]].x - cx, dy = p[idx[k]].y - cy;
        a += dx * dx, b += dx * dy, c += dy * dy;
    }
    double r = sqrt((a - c) * (a - c) * 0.25 + b * b), l = (a + c) * 0.5 + r;
    *el = l > 1e-12 ? ((a + c) * 0.5 - r) / l : 1;
    pt v1 = P(b, l - a), v2 = P(l - c, b);
    pt v = pdot(v1, v1) >= pdot(v2, v2) ? v1 : v2;
    double m = plen(v);
    return m > 1e-12 ? pmul(v, 1 / m) : P(1, 0);
}

/* heavy line A (samples ia[0 .. nf - 1], in order along their subpaths, carried by cf) on heavy
 * line B (samples ib[b0 .. b1 - 1]; ctB its centre): each sample of A's with the point of B's at
 * the same share of the way along their common axis (between axA and axB, B's turned A's way), so
 * corner goes to corner. Returns the mean distance between the corresponding points, or -1 when
 * the two do not overlap along the axis by three fifths of the shorter (or either is under three
 * spacings long); *span, *span_max: the shorter's length along the axis and the longer's;
 * *corner: how far the corners (the outer sixths, either end) move, over the furthest move. With lpb, the partners are kept:
 * lpb and lsh (the B shape) per sample of A, A's samples set apart in clsA (-2) and their
 * subpaths marked in lsub, B's samples reached covered. sg: scratch, a coordinate per sample of B */
static double lid_match(const sset *SA, const sset *SB, const int *ia, int nf, const int *ib, int b0, int b1, pt cf, pt ctB, pt axB, pt axA,
                        double step, double *sg, pt *lpb, int *lsh, const drawing *B, int *clsA, unsigned char *lsub, unsigned char *cov,
                        double *span, double *span_max, double *corner) {
    pt ax = padd(axA, axB);
    double al = plen(ax);
    if (al < 1e-9) return -1;
    ax = pmul(ax, 1 / al);
    double f0 = 1e300, f1 = -1e300, g0 = 1e300, g1 = -1e300;
    for (int k = 0; k < nf; k++) {
        double v = pdot(psub(padd(SA->p[ia[k]], cf), ctB), ax);
        f0 = fmin(f0, v), f1 = fmax(f1, v);
    }
    for (int k = b0; k < b1; k++) {
        int j = ib[k];
        sg[j] = pdot(psub(SB->p[j], ctB), ax);
        g0 = fmin(g0, sg[j]), g1 = fmax(g1, sg[j]);
    }
    double lf = f1 - f0, lg = g1 - g0, ov = fmin(f1, g1) - fmax(f0, g0);
    if (span) *span = fmin(lf, lg), *span_max = fmax(lf, lg);
    if (lf < 3 * step || lg < 3 * step || ov < 0.6 * fmin(lf, lg)) return -1;
    double sd = 0, ce = 0, mx = 0;
    int nce = 0;
    pt prev = P(0, 0);
    int prevs = -1, pj0 = -1;
    for (int k = 0; k < nf; k++) {
        int i = ia[k], j0, j1;
        pt q = padd(SA->p[i], cf);
        double fr = (pdot(psub(q, ctB), ax) - f0) / lf, t = g0 + fr * lg;
        pt r = lid_point(SB, ib, b0, b1, sg, t, SA->sub[i] == prevs ? prev : q, &j0, &j1);
        double d = plen(psub(r, q));
        sd += d, mx = fmax(mx, d);
        if (fr < 0.15 || fr > 0.85) ce += d, nce++;
        if (lpb) {
            lpb[i] = r;
            lsh[i] = B->sp[SB->sub[j0]].shape;
            clsA[i] = -2;
            lsub[SA->sub[i]] = 1;
            cov[j0] = cov[j1] = 1;
            /* and the samples of B passed over since the last (a longer line of B) */
            if (SA->sub[i] == prevs && pj0 >= 0 && SB->sub[pj0] == SB->sub[j0] && abs(j0 - pj0) <= 8)
                for (int z = pj0 < j0 ? pj0 : j0; z <= (pj0 < j0 ? j0 : pj0); z++) cov[z] = 1;
            pj0 = j0;
        }
        prev = r, prevs = SA->sub[i];
    }
    if (corner) *corner = nce && mx > 0 ? ce / nce / mx : 1;
    return sd / nf;
}

/* the samples of a drawing's graphite lines: stroked, light (not heavy), and not tinted. A line
 * whose colour is 10/255 or more off grey is shading drawn in colour (the edge of a shadow or a
 * highlight), and the outline of a fill drawn with no stroke is no drawn line at all. NULL when
 * out of memory */
static unsigned char *ink_samples(const drawing *d, const sset *S, const unsigned char *hv) {
    unsigned char *k = calloc((size_t)S->n + 1, 1);
    if (!k) return NULL;
    for (int i = 0; i < S->n; i++) {
        const b1u_svg_shape *sh = &d->sh[d->sp[S->sub[i]].shape];
        const float *c = sh->stroke_rgba;
        float mx = fmaxf(c[0], fmaxf(c[1], c[2])), mn = fminf(c[0], fminf(c[1], c[2]));
        k[i] = !hv[i] && sh->stroke == 1 && mx - mn < 10.0f / 255;
    }
    return k;
}

/* the sample after (dir 1) or before (dir -1) the feature's k-th sample idx[k] along its
 * subpath, as a position in idx (whose samples are in order along their subpaths), round a
 * ring's ends; -1 past a line's end or where the next sample is not the feature's */
static int edge_next(const sset *S, const int *idx, int n, int k, int dir) {
    int i = idx[k], s = S->sub[i], j = i + dir;
    if (j < S->s0[s] || j >= S->s0[s] + S->sn[s]) {
        if (!S->closed[s] && !S->per[s]) return -1;
        j = dir > 0 ? S->s0[s] : S->s0[s] + S->sn[s] - 1;
    }
    int m = k + (j - i);
    if (m >= 0 && m < n && idx[m] == j) return m;
    for (m = 0; m < n; m++)
        if (idx[m] == j) return m;
    return -1;
}

/* a heavy feature's upper edge (its samples S->p[idx[0 .. n - 1]]): up[k] is 1 for a sample no
 * more than three sample spacings under the feature's top, the top taken within two spacings
 * either way along the feature's axis, over the feature's other lines there: the stretch of the
 * sample's own line through that window is not over it (a lid's end turning steeply down is its
 * edge). The rest hang under the edge: an iris drawn heavy under its lid, or the end of a lid
 * running on down and back round the iris */
static void lid_edge(const sset *S, const int *idx, int n, double step, unsigned char *up) {
    double el, *t = malloc(sizeof(double) * (size_t)(n + 1)), *sv = malloc(sizeof(double) * (size_t)(n + 1));
    unsigned char *own = calloc((size_t)n + 1, 1);
    if (!t || !sv || !own) {
        memset(up, 1, (size_t)n);
        free(t), free(sv), free(own);
        return;
    }
    pt ax = lid_axis(S->p, idx, n, &el), nr = P(-ax.y, ax.x);
    if (nr.y < 0) nr = pmul(nr, -1);
    for (int k = 0; k < n; k++) t[k] = pdot(S->p[idx[k]], ax), sv[k] = pdot(S->p[idx[k]], nr);
    for (int k = 0; k < n; k++) {
        double top = sv[k];
        own[k] = 1;
        for (int dir = -1; dir <= 1; dir += 2)
            for (int m = edge_next(S, idx, n, k, dir), c = 0; m >= 0 && !own[m] && fabs(t[m] - t[k]) <= 2 * step && c < n; m = edge_next(S, idx, n, m, dir), c++)
                own[m] = 1;
        for (int m = 0; m < n; m++) {
            if (!own[m] && fabs(t[m] - t[k]) <= 2 * step) top = fmin(top, sv[m]);
        }
        memset(own, 0, (size_t)n);
        up[k] = sv[k] <= top + 3 * step;
    }
    free(t), free(sv), free(own);
}

/* two heavy lines paired corner to corner, bin by bin along their common axis ax, a sample spacing
 * to a bin, over the stretch from *lo to *hi along it that both span: A's (its nf samples ia,
 * carried by cf) and B's (its samples ib[b0 .. b1 - 1]), about B's centre ctB. Four rows of *nb
 * values: A's mean height over the axis in each bin and how many of its samples fell there, then
 * B's. NULL, *nb 0, when they share no stretch of three bins; NULL, *nb -1, when out of memory */
static double *lid_lines(const sset *SA, const sset *SB, const int *ia, int nf, const int *ib, int b0, int b1, pt cf, pt ctB, pt ax,
                         double step, double *lo, double *hi, int *nb) {
    pt nr = P(-ax.y, ax.x);
    double t0 = 1e300, t1 = -1e300, u0 = 1e300, u1 = -1e300;
    for (int k = 0; k < nf; k++) {
        double t = pdot(psub(padd(SA->p[ia[k]], cf), ctB), ax);
        t0 = fmin(t0, t), t1 = fmax(t1, t);
    }
    for (int k = b0; k < b1; k++) {
        double t = pdot(psub(SB->p[ib[k]], ctB), ax);
        u0 = fmin(u0, t), u1 = fmax(u1, t);
    }
    *lo = fmax(t0, u0), *hi = fmin(t1, u1), *nb = 0;
    int n = (int)((*hi - *lo) / step) + 1;
    if (*hi <= *lo || n < 3) return NULL;
    double *ln = calloc((size_t)n * 4, sizeof(double));
    *nb = ln ? n : -1;
    if (!ln) return NULL;
    for (int pass = 0; pass < 2; pass++) {
        double *v = ln + 2 * pass * n, *c = v + n;
        for (int k = pass ? b0 : 0; k < (pass ? b1 : nf); k++) {
            pt d = psub(pass ? SB->p[ib[k]] : padd(SA->p[ia[k]], cf), ctB);
            double t = pdot(d, ax);
            if (t < *lo || t > *hi) continue;
            int q = (int)((t - *lo) / step);
            if (q >= n) q = n - 1;
            v[q] += pdot(d, nr), c[q] += 1;
        }
        for (int q = 0; q < n; q++)
            if (c[q] > 0) v[q] /= c[q];
    }
    return ln;
}

/* what lies between two heavy lines paired corner to corner (as lid_lines takes them): the samples
 * of each key (A's carried by cf too), but for those on a heavy line's edge (edA, edB), strictly
 * inside the band the lid sweeps, more than a spacing from both lines, binned along the axis: in[0]
 * of A's and in[1] of B's, and in[2] and
 * in[3] how many of those are graphite (inka, inkb: ink_samples); in[4] to in[7] the same of the
 * samples that have no partner in the other key (to, fr: partners). An eye that opens has its iris
 * there in the open key and nothing in the shut one. */
static void lid_band(const sset *SA, const sset *SB, const unsigned char *edA, const unsigned char *edB, const unsigned char *inka,
                     const unsigned char *inkb, const int *to, const int *fr, const int *ia, int nf, const int *ib, int b0, int b1, pt cf, pt ctB,
                     pt ax, double step, int *in) {
    memset(in, 0, 8 * sizeof(int));
    pt nr = P(-ax.y, ax.x);
    double lo, hi;
    int nb;
    double *sa = lid_lines(SA, SB, ia, nf, ib, b0, b1, cf, ctB, ax, step, &lo, &hi, &nb);
    if (!sa) return;
    const double *ca = sa + nb, *sb = sa + 2 * nb, *cb = sa + 3 * nb;
    for (int pass = 0; pass < 2; pass++) {
        const sset *S = pass ? SB : SA;
        const unsigned char *ed = pass ? edB : edA, *ink = pass ? inkb : inka;
        const int *has = pass ? fr : to;
        pt off = pass ? P(0, 0) : cf;
        for (int i = 0; i < S->n; i++) {
            if (ed[i]) continue;
            pt v = psub(padd(S->p[i], off), ctB);
            double t = pdot(v, ax);
            if (t < lo || t > hi) continue;
            int q = (int)((t - lo) / step);
            if (q >= nb) q = nb - 1;
            if (!ca[q] || !cb[q]) continue;
            double s = pdot(v, nr), a = sa[q], b = sb[q];
            if (s <= fmin(a, b) + step || s >= fmax(a, b) - step) continue;
            for (int z = pass; z < 8; z += 4)
                if (z < 4 || has[i] < 0) in[z]++, in[z + 2] += ink[i];
        }
    }
    free(sa);
}

/* what a lid parts. A line in the opening of the open key's eye (three quarters of its samples or
 * more between the open lid's line and the shut lid's, A's carried by cf) is behind the lid when the
 * eye is shut. What the shut key draws over the shut lid's line, along it, is on the lid or over
 * it. So no pair joins the two: an iris line that ran near the shadow the shut key draws on the
 * lid was paired with it, and stood over the lid all the way as the lid came down past it. Marked
 * in both keys' bars, 1 for a lid that shuts (A the open key) and 2 for one that opens. The lines
 * are lid_lines', a bin one of them has no sample in taking its nearest bin's height. Returns -1
 * when out of memory. */
static int lid_split(sset *SA, sset *SB, const int *ia, int nf, const int *ib, int b0, int b1, pt cf, pt ctB, pt ax, double step,
                     int shuts) {
    pt nr = P(-ax.y, ax.x);
    double lo, hi, down = 0;
    int nb;
    double *ln = lid_lines(SA, SB, ia, nf, ib, b0, b1, cf, ctB, ax, step, &lo, &hi, &nb);
    if (!ln) return nb < 0 ? -1 : 0;
    for (int pass = 0; pass < 2; pass++) {
        double *v = ln + 2 * pass * nb, *c = v + nb;
        for (int q = 0; q < nb; q++)
            for (int d = 1; c[q] == 0 && d < nb; d++) {
                int z = q - d >= 0 && c[q - d] > 0 ? q - d : q + d < nb && c[q + d] > 0 ? q + d : -1;
                if (z < 0) continue;
                v[q] = v[z];
                break;
            }
    }
    const double *open = shuts ? ln : ln + 2 * nb, *shut = shuts ? ln + 2 * nb : ln;
    for (int q = 0; q < nb; q++) down += shut[q] - open[q];
    double way = down < 0 ? -1 : 1; /* the way the lid shuts, along nr */
    unsigned char bit = shuts ? 1 : 2;
    for (int pass = 0; pass < 2; pass++) {
        sset *S = pass ? SB : SA;
        pt off = pass ? P(0, 0) : cf;
        int isopen = pass ? !shuts : shuts;
        for (int s = 0; s < S->nsub; s++) {
            int in = 0, o = S->s0[s], cnt = S->sn[s];
            for (int i = o; i < o + cnt; i++) {
                pt v = psub(padd(S->p[i], off), ctB);
                double t = pdot(v, ax), d = way * pdot(v, nr);
                if (t < lo || t > hi) continue;
                int q = (int)((t - lo) / step);
                if (q >= nb) q = nb - 1;
                if (isopen) in += d > way * open[q] && d < way * shut[q];
                else if (d < way * shut[q] - step) S->bar[i] |= bit;
            }
            if (!in || 4 * in < 3 * cnt) continue;
            for (int i = o; i < o + cnt; i++) S->bar[i] |= bit;
        }
    }
    free(ln);
    return 0;
}

/* the move, within r of from, that lays the m samples g of S best on O's lines of their class (go: a grid
 * over them), coarsely (d apart) over all of it, then finer about the best; base: the move of what is round
 * them, which a little is paid to leave */
static pt eye_move(const sset *S, const int *clsS, const int *g, int m, const sset *O, const int *clsO, const grid *go, pt base, pt from,
                   double r, double d, double step) {
    enum { MOST = 120 };
    int by = m > MOST ? m / MOST : 1;
    double best = 1e300, cut = 6 * step;
    pt b = from;
    for (; d > 0.4 * step; r = d, d /= 2) {
        pt at = b;
        int w = (int)ceil(r / d);
        for (int v = -w; v <= w; v++)
            for (int u = -w; u <= w; u++) {
                pt q = P(at.x + u * d, at.y + v * d);
                double e = 0.004 * pd2(q, base) * (m / by);
                for (int z = 0; z < m && e < best; z += by) {
                    pt x = padd(S->p[g[z]], q);
                    int j = grid_nn(go, O->p, O->t, clsO, clsS[g[z]], x, S->t[g[z]], cut, 0.8);
                    e += j < 0 ? cut * cut : pd2(x, O->p[j]);
                }
                if (e < best) best = e, b = q;
            }
    }
    return b;
}

/* the eye under a lid that the other key has further open. The iris of a half-open eye is its lower part
 * and that of the open one is whole, often drawn in other strokes, and one at a time such short lines fit
 * whatever lies near about as well as what they are: they went half as far as the eye does, and half way
 * both irises showed, side by side. But an eye moves as one (it looks aside, or the head turns): the
 * strokes of the half-open key S under its lid (the lid's upper edge: its nl samples il), to half the lid's
 * length below it, are laid on the open key's, O's, by the one move that fits them best, within half the
 * lid's length of the lids' own (base). They must say where: as many samples as the lid is long at least,
 * running more ways than one (a lower lid alone slides along anything). What runs along the lid itself,
 * within a sample spacing (an iris closed along it), says nothing, and is left out of every share below.
 *
 * A line that lies on O's where the lids take it as well as where the eye goes stays with the lids: the
 * lower lid, still while the eye looks aside. It says nothing of where the eye goes, so the move is found
 * again from the rest, where that is enough to (a quarter of the lid's length, running more ways than one).
 *
 * With still, the lids stay as they are but for the face's move, and either key may be S: the iris has the
 * same lid over it in both, in another place. A tone's outline then says where the eye goes as a line does
 * (of O's tones of its colour), a line drawn across the lid goes with the eye where the eye's move alone lays
 * it on O's, and the lines that are the same one in both keys count as lines O has whole.
 *
 * Returns
 *   0 when no eye is under the lid.
 *   1 when it is one eye, with its move in *mv and what comes of each line. In wayS, for S's: 1 the eye's
 *     own, which goes with it, and 2 one that O's lines draw too, which are drawn in its place (half of it or
 *     more lies on them, and no line of theirs is the same one, whole: four fifths of either on the other);
 *     mate has the line of O's most of it lies on, or the same one, and -1 for a line O has not. In wayO, for
 *     O's: 1 the same line as one of S's, and 2 the eye that is drawn whole: what S's dropped lines lie on,
 *     half of it or more, and what the lids part. In both: 3 a tone's outline that the other key has too, in
 *     its colour (three quarters of S's on it), and 4 a line that stays with the lids.
 *   2 when no one move lays the eye under S's lid on O's (fewer than three in four of its samples within
 *     two sample spacings of O's strokes there), or more of it is in lines O has not than in those O draws
 *     whole: then each key's eye is in its own half of the move, and wayS marks S's lines of it (1).
 *   -1 when out of memory. */
static int lid_eye(const sset *S, const int *clsS, const int *il, int nl, const sset *O, const int *clsO, pt base, double step, int still,
                   pt *mv, unsigned char *wayS, unsigned char *wayO, int *mate) {
    double el, t0 = 1e300, t1 = -1e300, tol = 2 * step, xx = 0, xy = 0, yy = 0;
    pt ax = lid_axis(S->p, il, nl, &el), nr = P(-ax.y, ax.x), c = S->p[il[0]];
    if (nr.y < 0) nr = pmul(nr, -1);
    for (int k = 0; k < nl; k++) t0 = fmin(t0, pdot(psub(S->p[il[k]], c), ax)), t1 = fmax(t1, pdot(psub(S->p[il[k]], c), ax));
    int nb = (int)((t1 - t0) / step) + 1, m = 0, rc = -1, any = 0;
    double L = t1 - t0, *low = malloc(sizeof(double) * (size_t)nb);
    unsigned char *in = calloc((size_t)S->n + 1, 1), *hit = calloc((size_t)O->n + 1, 1);
    int *g = malloc(sizeof(int) * (size_t)(S->n + 1)), *un = malloc(sizeof(int) * (size_t)(S->nsub + 1));
    int *vote = calloc((size_t)O->nsub + 1, sizeof(int));
    grid go;
    memset(&go, 0, sizeof go);
    if (!low || !in || !hit || !g || !un || !vote || grid_build(&go, O->p, O->n, 4 * step)) goto done;
    memset(wayS, 0, (size_t)S->nsub), memset(wayO, 0, (size_t)O->nsub);
    /* the lid's height over its axis, a bin a sample spacing long, and what lies under it */
    for (int q = 0; q < nb; q++) low[q] = -1e300;
    for (int k = 0; k < nl; k++) {
        pt v = psub(S->p[il[k]], c);
        int q = (int)((pdot(v, ax) - t0) / step);
        low[q < nb ? q : nb - 1] = fmax(low[q < nb ? q : nb - 1], pdot(v, nr));
    }
    for (int q = 1; q < nb; q++)
        if (low[q] < -1e299) low[q] = low[q - 1];
    for (int s = 0; s < S->nsub; s++) un[s] = S->sn[s];
    for (int i = 0; i < S->n; i++) {
        pt v = psub(S->p[i], c);
        double t = pdot(v, ax);
        if (clsS[i] < 0 || t < t0 || t > t1) continue;
        int q = (int)((t - t0) / step);
        double s = pdot(v, nr) - low[q < nb ? q : nb - 1];
        if (fabs(s) <= step) in[i] = 2, un[S->sub[i]]--;
        if (s > step && s <= 0.5 * L) in[i] = 1;
    }
    rc = 0;
    /* the eye's lines: under the lid, three quarters of what does not run along it; 3: a tone's outline,
     * which says where the eye goes too where the lids stay and O has a tone like it */
    for (int s = 0; s < S->nsub; s++) {
        int ni = 0, o = S->s0[s], says = !clsS[o];
        for (int i = o; i < o + S->sn[s]; i++) ni += in[i] == 1;
        wayS[s] = 4 * ni >= 3 * un[s] && 3 * ni >= S->sn[s] && ni ? (clsS[o] ? 3 : 1) : 0;
        for (int p = 0; p < O->nsub && still && wayS[s] == 3 && !says; p++) says = O->sn[p] && clsO[O->s0[p]] == clsS[o];
        for (int i = o; i < o + S->sn[s] && says; i++) {
            if (in[i] != 1) continue;
            g[m++] = i;
            xx += S->t[i].x * S->t[i].x, xy += S->t[i].x * S->t[i].y, yy += S->t[i].y * S->t[i].y;
        }
    }
    if (m * step < L || xx + yy - sqrt((xx - yy) * (xx - yy) + 4 * xy * xy) < 0.2 * m) goto done;
    pt b = eye_move(S, clsS, g, m, O, clsO, &go, base, base, 0.5 * L, fmax(2 * step, L / 24), step);
    /* a line that lies on O's as well where the lids take it stays with them (the lower lid of an eye
     * that looks aside), and says nothing of where the eye goes: the rest does, where it is enough to
     * (a quarter of the lid's length of it, running more ways than one) */
    if (pd2(b, base) > tol * tol) {
        int z = 0, stay = 0;
        double x2 = 0, y2 = 0, xy2 = 0;
        for (int s = 0; s < S->nsub; s++) {
            int nb2 = 0, ne = 0;
            if (wayS[s] != 1) continue;
            for (int i = S->s0[s]; i < S->s0[s] + S->sn[s]; i++) {
                if (in[i] == 2) continue;
                nb2 += grid_nn(&go, O->p, O->t, clsO, 0, padd(S->p[i], base), S->t[i], tol, 0.8) >= 0;
                ne += grid_nn(&go, O->p, O->t, clsO, 0, padd(S->p[i], b), S->t[i], tol, 0.8) >= 0;
            }
            if (5 * nb2 >= 4 * un[s] && nb2 >= ne) wayS[s] = 4, stay = 1;
        }
        for (int k = 0; k < m && stay; k++)
            if (wayS[S->sub[g[k]]] != 4) {
                pt u = S->t[g[k]];
                g[z++] = g[k], x2 += u.x * u.x, xy2 += u.x * u.y, y2 += u.y * u.y;
            }
        if (stay && z * step >= 0.25 * L && x2 + y2 - sqrt((x2 - y2) * (x2 - y2) + 4 * xy2 * xy2) >= 0.2 * z)
            m = z, b = eye_move(S, clsS, g, m, O, clsO, &go, base, base, 0.5 * L, fmax(2 * step, L / 24), step);
        else if (stay) b = base;
        if (b.x == base.x && b.y == base.y) {
            for (int s = 0; s < S->nsub; s++)
                if (wayS[s] == 4) wayS[s] = 1;
        }
        /* and O's that are those, four fifths of each on them */
        for (int p = 0; p < O->nsub && stay; p++) {
            int cnt = O->sn[p], nh = 0;
            if (!cnt || clsO[O->s0[p]] != 0) continue;
            for (int j = O->s0[p]; j < O->s0[p] + cnt; j++)
                for (int s = 0, near = 0; s < S->nsub && !near; s++)
                    for (int i = S->s0[s]; i < S->s0[s] + S->sn[s] && wayS[s] == 4 && !near; i++)
                        near = pd2(padd(S->p[i], base), O->p[j]) <= tol * tol && fabs(pdot(S->t[i], O->t[j])) >= 0.8, nh += near;
            if (5 * nh >= 4 * cnt) wayO[p] = 4;
        }
    }
    int on = 0;
    for (int z = 0; z < m; z++) on += grid_nn(&go, O->p, O->t, clsO, clsS[g[z]], padd(S->p[g[z]], b), S->t[g[z]], tol, 0.8) >= 0;
    /* a line drawn over a lid that stays, a quarter of it or more under it, is the eye's as well where the
     * eye's move lays it on O's and the lids' does not (a pupil drawn whole across its lid) */
    for (int s = 0; s < S->nsub && still && 4 * on >= 3 * m; s++) {
        int ni = 0, ne = 0, nb2 = 0, o = S->s0[s], cnt = S->sn[s];
        if (wayS[s] || !cnt || clsS[o]) continue;
        for (int i = o; i < o + cnt; i++) ni += in[i] == 1;
        if (4 * ni < cnt) continue;
        for (int i = o; i < o + cnt; i++) {
            ne += grid_nn(&go, O->p, O->t, clsO, 0, padd(S->p[i], b), S->t[i], tol, 0.8) >= 0;
            nb2 += grid_nn(&go, O->p, O->t, clsO, 0, padd(S->p[i], base), S->t[i], tol, 0.8) >= 0;
        }
        if (5 * ne >= 4 * cnt && 5 * nb2 < 4 * cnt) wayS[s] = 1;
    }
    int dbg = getenv("B1U_IB_LID") != NULL;
    if (dbg)
        fprintf(stderr, "eye: %d samples under the lid (%.1f long), moved %.1f,%.1f (from %.1f,%.1f): %d on the other key's lines\n", m, L, b.x, b.y,
                base.x, base.y, on);
    rc = 2;
    if (4 * on < 3 * m) goto done;
    *mv = b, rc = 1;
    for (int s = 0; s < S->nsub; s++) {
        int cnt = S->sn[s], o = S->s0[s], nh = 0, p = -1, back = 0;
        mate[s] = -1;
        if (!wayS[s] || wayS[s] == 4) continue;
        memset(vote, 0, sizeof(int) * (size_t)O->nsub);
        for (int i = o; i < o + cnt; i++) {
            if (in[i] == 2) continue;
            int j = grid_nn(&go, O->p, O->t, clsO, clsS[o], padd(S->p[i], b), S->t[i], tol, 0.8);
            if (j < 0) continue;
            nh++, vote[O->sub[j]]++;
            if (p < 0 || vote[O->sub[j]] > vote[p]) p = O->sub[j];
        }
        if (wayS[s] == 3) { /* a tone of the eye's, on O's of its colour: both go with it */
            if (p >= 0 && 4 * vote[p] >= 3 * un[s]) wayO[p] = 3;
            else wayS[s] = 0;
            continue;
        }
        if (2 * nh < un[s]) continue;
        for (int j = O->s0[p]; j < O->s0[p] + O->sn[p]; j++)
            for (int i = o; i < o + cnt; i++)
                if (pd2(padd(S->p[i], b), O->p[j]) <= tol * tol) {
                    back++;
                    break;
                }
        if (5 * vote[p] >= 4 * un[s] && 5 * back >= 4 * O->sn[p]) {
            wayO[p] = 1, mate[s] = p;
            continue;
        }
        wayS[s] = 2, mate[s] = p;
    }
    /* what lies on lines that are not the eye's (part of a cheek's long outline) is not drawn by
     * the eye: it is kept, and what is left is looked at again */
    for (int again = 1; again;) {
        again = 0;
        memset(hit, 0, (size_t)O->n);
        for (int s = 0; s < S->nsub; s++)
            for (int j = 0; j < O->n && wayS[s] == 2; j++)
                for (int i = S->s0[s]; i < S->s0[s] + S->sn[s] && !hit[j] && clsO[j] == 0; i++)
                    hit[j] = pd2(padd(S->p[i], b), O->p[j]) <= tol * tol;
        for (int p = 0; p < O->nsub; p++) {
            int cnt = O->sn[p], o = O->s0[p], nh = 0, nbar = 0;
            if (!cnt || clsO[o] != 0 || (wayO[p] && wayO[p] != 2)) continue;
            for (int j = o; j < o + cnt; j++) nh += hit[j], nbar += O->bar[j] != 0;
            wayO[p] = 2 * nh >= cnt || 4 * nbar >= 3 * cnt ? 2 : 0;
        }
        any = 0;
        for (int s = 0; s < S->nsub; s++) {
            int nh = 0;
            if (wayS[s] != 2) continue;
            for (int i = S->s0[s]; i < S->s0[s] + S->sn[s]; i++) {
                int j = in[i] == 2 ? -1 : grid_nn(&go, O->p, O->t, clsO, 0, padd(S->p[i], b), S->t[i], tol, 0.8);
                nh += j >= 0 && wayO[O->sub[j]] == 2;
            }
            if (2 * nh < un[s]) wayS[s] = 1, mate[s] = -1, again = 1;
            else any = 1;
        }
    }
    int own = 0, whole = 0;
    for (int s = 0; s < S->nsub; s++) {
        if (wayS[s] == 2 || (still && wayS[s] == 1 && mate[s] >= 0)) whole += un[s];
        if (wayS[s] == 1 && mate[s] < 0) own += un[s];
    }
    if (own > whole) {
        any = 0, rc = 2;
        for (int s = 0; s < S->nsub; s++)
            if (wayS[s] == 2) wayS[s] = 1;
    }
    for (int p = 0; p < O->nsub && !any; p++)
        if (wayO[p] == 2) wayO[p] = 0;
    if (dbg)
        fprintf(stderr, "eye: of %d samples %d in lines the other key has whole, %d in its own: %s\n", m, whole, own,
                rc == 2 ? "each key's in its half" : "one eye");
done:
    free(low), free(in), free(hit), free(g), free(un), free(vote);
    grid_free(&go);
    return rc;
}

/* the stroke of B's that is line s of A, which goes by m: an open one with its ends where s has them then,
 * within r, and as long (within four samples); -1 where B has none. turn: whether it runs the other way */
static int same_line(const sset *SA, int s, const sset *SB, const int *clsB, pt m, double r, int *turn) {
    int o = SA->s0[s], cnt = SA->sn[s], bp = -1;
    double bd = r * r;
    if (cnt < 2 || SA->closed[s] || SA->per[s] > 0) return -1;
    pt a = padd(SA->p[o], m), z = padd(SA->p[o + cnt - 1], m);
    for (int p = 0; p < SB->nsub; p++) {
        int b = SB->s0[p], n = SB->sn[p];
        if (n < 2 || clsB[b] != 0 || SB->closed[p] || SB->per[p] > 0 || abs(n - cnt) > 4) continue;
        double d = fmax(pd2(a, SB->p[b]), pd2(z, SB->p[b + n - 1])), e = fmax(pd2(a, SB->p[b + n - 1]), pd2(z, SB->p[b]));
        if (fmin(d, e) < bd) bd = fmin(d, e), bp = p, *turn = e < d;
    }
    return bp;
}

/* where sample k of line s of A is on stroke p of B's, the same one, laid along it end to end */
static pt laid_on(const sset *SA, int s, const sset *SB, int p, int turn, int k) {
    int cnt = SA->sn[s], n = SB->sn[p];
    double w = (double)(turn ? cnt - 1 - k : k) * (n - 1) / (cnt - 1);
    int j = (int)w < n - 1 ? (int)w : n - 2;
    return plerp(SB->p[SB->s0[p] + j], SB->p[SB->s0[p] + j + 1], w - j);
}

/* a line s of A goes by m (y), and end to end along the stroke of B's that is the same one, where B has it */
static void lay_by(const sset *SA, int s, const sset *SB, const int *clsB, pt m, double r, pt *y, pt *rot) {
    int turn = 0, p = same_line(SA, s, SB, clsB, m, r, &turn), o = SA->s0[s];
    for (int k = 0; k < SA->sn[s]; k++) y[o + k] = p < 0 ? padd(SA->p[o + k], m) : laid_on(SA, s, SB, p, turn, k), rot[o + k] = P(1, 0);
}

/* a lid as a height over its axis: how far down it reaches at each sample spacing along it */
typedef struct {
    pt c, ax, nr;
    double t0, step;
    int n;
    double *low;
} lidcurve;

/* the curve of the lid whose samples are p[ix[0 .. n - 1]] (none, r->n 0, with fewer than four); -1 when
 * out of memory */
static int lid_curve(const pt *p, const int *ix, int n, double step, lidcurve *r) {
    double el, t1 = -1e300;
    memset(r, 0, sizeof *r);
    if (n < 4) return 0;
    r->ax = lid_axis(p, ix, n, &el), r->nr = P(-r->ax.y, r->ax.x), r->c = p[ix[0]], r->t0 = 1e300, r->step = step;
    if (r->nr.y < 0) r->nr = pmul(r->nr, -1);
    for (int k = 0; k < n; k++) {
        double t = pdot(psub(p[ix[k]], r->c), r->ax);
        r->t0 = fmin(r->t0, t), t1 = fmax(t1, t);
    }
    int nb = (int)((t1 - r->t0) / step) + 1;
    if (!(r->low = malloc(sizeof(double) * (size_t)nb))) return -1;
    r->n = nb;
    for (int q = 0; q < nb; q++) r->low[q] = -1e300;
    for (int k = 0; k < n; k++) {
        pt v = psub(p[ix[k]], r->c);
        int q = (int)((pdot(v, r->ax) - r->t0) / step);
        if (q >= nb) q = nb - 1;
        r->low[q] = fmax(r->low[q], pdot(v, r->nr));
    }
    for (int q = 1, a = 0; q < nb; q++) { /* a bin that holds none: between the two beside it that do */
        if (r->low[q] < -1e299) continue;
        for (int z = a + 1; z < q; z++) r->low[z] = r->low[a] + (r->low[q] - r->low[a]) * (z - a) / (q - a);
        a = q;
    }
    return 0;
}

/* how far q lies under the lid (over it: less than 0), the lid drawn on by a third of its length past
 * either end as it runs there; IB_NOLID further out. way: how the lid runs there. */
static double lid_off(const lidcurve *r, pt q, pt *way) {
    int n = r->n, e = n < 7 ? n - 1 : 6;
    if (n < 4) return IB_NOLID;
    pt v = psub(q, r->c);
    double t = (pdot(v, r->ax) - r->t0) / r->step - 0.5, s, at;
    if (t < -n / 3.0 || t > n + n / 3.0) return IB_NOLID;
    if (t < 0) s = (r->low[e] - r->low[0]) / e, at = r->low[0] + s * t;
    else if (t >= n - 1) s = (r->low[n - 1] - r->low[n - 1 - e]) / e, at = r->low[n - 1] + s * (t - (n - 1));
    else {
        int i = (int)t, a = i > 2 ? i - 2 : 0, b = i + 3 < n ? i + 3 : n - 1;
        s = (r->low[b] - r->low[a]) / (b - a), at = r->low[i] + (r->low[i + 1] - r->low[i]) * (t - i);
    }
    if (way) {
        pt d = padd(r->ax, pmul(r->nr, s / r->step));
        *way = pmul(d, 1 / plen(d));
    }
    return pdot(v, r->nr) - at;
}

/* whether a line that runs the way t at q runs along the lid there */
static int lid_along(const lidcurve *r, pt q, pt t) {
    pt way = P(0, 0);
    double d = lid_off(r, q, &way);
    return fabs(d) <= 1.5 * r->step && fabs(pdot(way, t)) >= 0.9;
}

/* the longest run of samples on (once round), from *at; its length */
static int ring_run(const unsigned char *on, int n, int *at) {
    int best = 0, s = 0;
    while (s < n && on[s]) s++;
    if (s == n) return n;
    for (int k = 0, run = 0; k < n; k++) {
        int i = (s + 1 + k) % n;
        run = on[i] ? run + 1 : 0;
        if (run > best) best = run, *at = ((i - run + 1) % n + n) % n;
    }
    return best;
}

/* An iris that looks aside under a half-open lid goes on under it: on one side of it the first key shows
 * more, where the lid was higher, and on the other the second. As lines go, what one key alone has is in
 * its half of the move, so the one end of the iris stood clear of the lid (or over it) till the middle
 * drawing, and the rest came in there. So line s of A, of an eye that goes by m under a lid that stays (its
 * curve in either key LA and LB), is made one with the rest of the line of B it lies on, as far as either
 * key draws it: t, made of A's samples as they were paired (snap, mt), with who drawing each sample and how
 * far under the lid it can be in each key. In each drawing the lid cuts it (under_visible).
 *
 * An outline closed along the lid is opened there: what runs along the lid is the lid's. An iris whole in
 * one key and cut in the other is whole here, and so is one that either key's lid cuts at another side.
 * Where the two keys' lines go on different ways past where they are one, or nothing one of them lacks is
 * behind its lid, the line is left as it was. Returns 1 when it is made, 0 when left, -1 when out of
 * memory. */
static int under_lid(track *t, const drawing *B, const sset *SA, int s, const sset *SB, const int *snap, const unsigned char *mt,
                     unsigned char *cov, pt m, const lidcurve *LA, const lidcurve *LB, double step, double h) {
    int cnt = SA->sn[s], o = SA->s0[s], na = 0, ring = SA->closed[s], rc = -1, open = 0, f0 = -1, f1 = -1, at = 0, cap = SB->n + 1;
    int nb[2] = {0, 0}, *ord = malloc(sizeof(int) * (size_t)(cnt + 1)), *bl = malloc(sizeof(int) * 2 * (size_t)cap), *sh = NULL;
    unsigned char *on = malloc((size_t)cnt + 1), *off = calloc((size_t)cap, 1), *who = NULL;
    double *lim = NULL;
    pt *pa = NULL, *pb = NULL;
    if (cnt < 1 || !ord || !bl || !on || !off) goto done;
    rc = 0;
    /* A's samples in order, without what runs along the lid; a ring from its longest stretch without a
     * partner (what B has closed along its lid is none) */
    if (ring) {
        for (int k = 0; k < cnt; k++) on[k] = (unsigned char)lid_along(LA, SA->p[o + k], SA->t[o + k]);
        int l = ring_run(on, cnt, &at);
        if (l >= 4 && l < cnt) {
            for (int k = 0; k < cnt - l; k++) ord[na++] = (at + l + k) % cnt;
            ring = 0, open = 1;
        }
    }
    for (int k = 0; k < cnt; k++) {
        int j = snap[o + k];
        on[k] = mt[o + k] && !(SB->closed[SB->sub[j]] && lid_along(LB, SB->p[j], SB->t[j]));
    }
    if (ring) {
        for (int k = 0; k < cnt; k++) on[k] = !on[k];
        int l = ring_run(on, cnt, &at);
        for (int k = 0; k < cnt; k++) on[k] = !on[k];
        if (l < 4 || l == cnt) goto done;
        for (int k = 0; k < cnt; k++) ord[na++] = (at + l + k) % cnt;
    }
    for (int k = 0; k < cnt && !ring && !open; k++) ord[na++] = k;
    for (int k = 0; k < na; k++)
        if (on[ord[k]]) f0 = f0 < 0 ? k : f0, f1 = k;
    /* (past the end of B's line, A's samples all lie nearest to that end) */
    for (int e = 0; e < 2 && f0 >= 0; e++) {
        int in = e ? -1 : 1, k = e ? f1 : f0, z = k;
        while (z + in >= f0 && z + in <= f1 && on[ord[z + in]] && snap[o + ord[z + in]] == snap[o + ord[k]]) z += in;
        if (abs(z - k) < 2) continue;
        for (; k != z; k += in) on[ord[k]] = 0;
        if (e) f1 = z;
        else f0 = z;
    }
    if (f0 < 0 || f1 - f0 < 3) goto done;
    /* what B's line has past either end of that, up to where another line of A lies on it, or this one
     * again (then the two make a ring) */
    for (int i = 0; i < SA->n; i++)
        if (mt[i] && SA->sub[i] != s) off[snap[i]] = 1;
    for (int k = f0; k <= f1; k++)
        if (on[ord[k]]) off[snap[o + ord[k]]] = 1;
    for (int e = 1, round = 0; e >= 0 && !ring && !round; e--) {
        int k0 = e ? f1 : f0, in = e ? -1 : 1, j0 = snap[o + ord[k0]], jz = snap[o + ord[f0]], p = SB->sub[j0], bo = SB->s0[p], bc = SB->sn[p], dir = 0;
        for (int k = k0 + in, z = 0; k >= f0 && k <= f1 && z < 12; k += in, z++) {
            int j = snap[o + ord[k]], d;
            if (!on[ord[k]] || SB->sub[j] != p || j == j0) continue;
            d = j0 - j;
            if (SB->closed[p] && 2 * abs(d) > bc) d += d > 0 ? -bc : bc;
            if (!dir) dir = d > 0 ? 1 : -1;
            else if (d * dir < 0) j0 = j; /* the run's outermost sample */
        }
        for (int j = j0; dir && nb[e] < bc;) {
            int i = j - bo + dir;
            if (SB->closed[p]) i = (i + bc) % bc;
            else if (i < 0 || i >= bc) break;
            j = bo + i;
            if (SB->closed[p] && lid_along(LB, SB->p[j], SB->t[j])) {
                open = 1;
                break;
            }
            if (off[j]) {
                int d = abs(j - jz);
                round = e && SB->closed[p] && SB->sub[jz] == p && (d <= 3 || bc - d <= 3);
                break;
            }
            bl[e * cap + nb[e]++] = j;
        }
        ring = round ? 2 : ring;
    }
    int a0 = f0, a1 = na - 1 - f1;
    if ((a0 > 2 && nb[0] > 2) || (a1 > 2 && nb[1] > 2)) goto done;
    if (nb[0] >= a0) a0 = 0;
    else nb[0] = 0;
    if (nb[1] >= a1) a1 = 0;
    else nb[1] = 0;
    int c0 = a0 + nb[0], c1 = c0 + f1 - f0, n = c1 + 1 + a1 + nb[1], hid = 0, room = n + n / 6 + 2;
    pa = malloc(sizeof(pt) * (size_t)room), pb = malloc(sizeof(pt) * (size_t)room), lim = malloc(sizeof(double) * 2 * (size_t)room);
    who = malloc((size_t)room), sh = malloc(sizeof(int) * (size_t)room);
    if (!pa || !pb || !lim || !who || !sh) {
        rc = -1;
        goto done;
    }
    for (int i = 0; i < n; i++) {
        int j = i < c0 && nb[0] ? bl[c0 - 1 - i] : i > c1 && nb[1] ? bl[cap + i - c1 - 1] : -1, k = j < 0 ? ord[f0 + i - c0] : -1;
        lim[2 * i] = lim[2 * i + 1] = IB_NOLID;
        who[i] = j >= 0 ? 2 : on[k] ? 0 : 1;
        if (!who[i]) j = snap[o + k];
        sh[i] = j >= 0 ? B->sp[SB->sub[j]].shape : -1;
        if (k >= 0) pa[i] = SA->p[o + k];
        if (j >= 0) pb[i] = SB->p[j];
    }
    { /* the eye's move as this line has it: what lays the one key's samples on the other's line (a
       * partner may be half a sample off along it) */
        double xx = 0, xy = 0, yy = 0, bx = 0, by = 0, k = 0;
        for (int pass = 0; pass < 2; pass++)
            for (int i = 0; i < n; i++) {
                if (who[i]) continue;
                pt d = psub(pb[i], pa[i]), nn = SB->t[snap[o + ord[f0 + i - c0]]];
                nn = P(-nn.y, nn.x);
                if (!pass) k++, bx += d.x, by += d.y;
                else xx += nn.x * nn.x, xy += nn.x * nn.y, yy += nn.y * nn.y, bx += nn.x * pdot(nn, d), by += nn.y * pdot(nn, d);
                if (!pass && i == c1) xx = yy = 0.02 * k, bx *= 0.02, by *= 0.02;
            }
        double det = xx * yy - xy * xy;
        m = P((yy * bx - xy * by) / det, (xx * by - xy * bx) / det);
    }
    /* what one key has goes as the eye does, and as the line does beside it: evenly from the one side to
     * the other, or for eight samples from its one. Is it behind the other key's lid there, three quarters
     * of it? Then how far under its lid the line ends in that key, on either side, and in its own (where
     * the line goes round there, no further than its highest) */
    for (int i = 0, e; i < n; i = e) {
        for (e = i + 1; e < n && who[e] == who[i]; e++) {}
        if (!who[i]) continue;
        int b = who[i] == 2, l = i > 0 ? i - 1 : ring ? n - 1 : -1, r = e < n ? e : ring ? 0 : -1, nh = 0;
        const lidcurve *own = b ? LB : LA, *oth = b ? LA : LB;
        pt dl = P(0, 0), dr = P(0, 0);
        for (int w = 0; w < 2; w++) /* (across the line, over the eight samples beside it) */
            for (int z = 0, q; (w ? r : l) >= 0 && (q = w ? r + z : l - z) >= 0 && q < n && !who[q] && z < 8; z++) {
                pt nn = SB->t[snap[o + ord[f0 + q - c0]]], d = psub(psub(pb[q], pa[q]), m), *s8 = w ? &dr : &dl;
                nn = P(-nn.y, nn.x), *s8 = padd(pmul(*s8, z / (z + 1.0)), pmul(nn, pdot(nn, d) / (z + 1.0)));
            }
        double hl = l < 0 ? IB_NOLID : lid_off(oth, b ? pa[l] : pb[l], NULL), hr = r < 0 ? IB_NOLID : lid_off(oth, b ? pa[r] : pb[r], NULL), far = 1e300;
        for (int z = i; z < e; z++) {
            double w = (double)(z - i + 1) / (e - i + 1), wl = r < 0 ? fmax(0, 1 - (z - i + 1) / 8.0) : 1 - w, wr = l < 0 ? fmax(0, 1 - (e - z) / 8.0) : w;
            pt v = padd(m, padd(pmul(dl, wl), pmul(dr, wr)));
            if (b) pa[z] = psub(pb[z], v);
            else pb[z] = padd(pa[z], v);
            nh += lid_off(oth, b ? pa[z] : pb[z], NULL) <= 1.5 * step;
            far = fmin(far, lid_off(own, b ? pb[z] : pa[z], NULL));
        }
        if (l >= 0 && r >= 0 && e - i < 4) { /* a sample or two between partners: both keys' */
            for (int z = i; z < e; z++) who[z] = 0;
            continue;
        }
        if (4 * nh < 3 * (e - i)) continue;
        if (l < 0 || r < 0) far = lid_off(own, (b ? pb : pa)[l < 0 ? i : e - 1], NULL), hl = hr = l < 0 ? hr : hl;
        if (hl >= IB_NOLID || hr >= IB_NOLID || far >= IB_NOLID) continue;
        hid++;
        for (int z = i; z < e; z++) {
            double w = (double)(z - i + 1) / (e - i + 1), x = hl + (hr - hl) * w;
            lim[2 * z + !b] = x, lim[2 * z + b] = l < 0 || r < 0 ? far : fmin(far, x);
        }
    }
    if (!hid && !open) goto done;
    /* an iris the lids cut at two sides, whose two ends come near each other over the top of it, where
     * neither key draws it: it is whole there, and shows where no lid is over it */
    if (!ring && n >= 24 && who[0] && who[n - 1] && lim[0] < IB_NOLID && lim[2 * n - 1] < IB_NOLID) {
        double gap = fmax(sqrt(pd2(pa[0], pa[n - 1])), sqrt(pd2(pb[0], pb[n - 1])));
        int z = (int)(gap / step);
        pt o0 = punit(psub(pa[0], pa[6])), o1 = punit(psub(pa[n - 1], pa[n - 7])), c = punit(psub(pa[0], pa[n - 1]));
        if (z <= n / 6 && (z < 2 || (pdot(o1, c) > 0.5 && pdot(o0, c) < -0.5))) {
            for (int e = 0; e < 2; e++) {
                pt *q = e ? pb : pa, q0 = q[n - 1], q1 = q[0], t0 = pmul(punit(psub(q0, q[n - 7])), gap), t1 = pmul(punit(psub(q[6], q1)), gap);
                for (int i = 0; i < z; i++) {
                    double w = (i + 1.0) / (z + 1), w2 = w * w, w3 = w2 * w;
                    q[n + i] = padd(padd(pmul(q0, 2 * w3 - 3 * w2 + 1), pmul(q1, 3 * w2 - 2 * w3)), padd(pmul(t0, w3 - 2 * w2 + w), pmul(t1, w3 - w2)));
                    lim[2 * (n + i) + e] = lim[2 * (n - 1) + e] + (lim[e] - lim[2 * (n - 1) + e]) * w;
                    who[n + i] = w < 0.5 ? who[n - 1] : who[0], sh[n + i] = -1;
                }
            }
            n += z, ring = 2;
        }
    }
    for (int pass = 0; pass < 3; pass++) { /* (the partners jitter between neighbours) */
        pt first = pb[0], pv = pb[ring ? n - 1 : 0];
        for (int i = ring ? 0 : 1; i < (ring ? n : n - 1); i++) {
            pt c = pb[i], nx = i + 1 < n ? pb[i + 1] : first;
            pb[i] = P(0.5 * c.x + 0.25 * (pv.x + nx.x), 0.5 * c.y + 0.25 * (pv.y + nx.y)), pv = c;
        }
    }
    for (int e = 0; e < 2; e++)
        for (int z = 0; z < nb[e]; z++) cov[bl[e * cap + z]] = 1;
    free(t->pa), free(t->pb);
    t->pa = pa, t->pb = pb, t->who = who, t->lim = lim, pa = pb = NULL, who = NULL, lim = NULL;
    t->n = n, t->closed = ring != 0, t->ring = 0, t->h0 = 0, t->t0 = n - 1;
    for (int i = 0; i < n; i++) /* (what A alone has: the look of what is beside it) */
        for (int d = 1; d < n && sh[i] < 0; d++) {
            if (i - d >= 0) sh[i] = sh[i - d];
            if (i + d < n && sh[i] < 0) sh[i] = sh[i + d];
        }
    rc = track_looks(t, B, sh, (int)ceil(h / step)) ? -1 : 1;
done:
    free(ord), free(bl), free(on), free(off), free(who), free(lim), free(sh), free(pa), free(pb);
    return rc;
}

/* a line one key alone has (key 1 the first, 2 the second), of an eye under a lid that stays: whether it is
 * behind the other key's lid there (three quarters of it, at q; own: where it is in its own key, under own's
 * lid L). Then the lid cuts it, too. -1 when out of memory. */
static int under_alone(track *t, const pt *own, const lidcurve *L, const pt *q, const lidcurve *oth, int key) {
    int nh = 0;
    double far = 0;
    for (int i = 0; i < t->n; i++) nh += lid_off(oth, q[i], NULL) <= 0, far = fmin(far, lid_off(L, own[i], NULL));
    if (4 * nh < 3 * t->n) return 0;
    t->who = malloc((size_t)t->n + 1), t->lim = malloc(sizeof(double) * 2 * (size_t)(t->n + 1));
    if (!t->who || !t->lim) return -1;
    for (int i = 0; i < t->n; i++) t->who[i] = (unsigned char)key, t->lim[2 * i] = t->lim[2 * i + 1] = far;
    return 1;
}

/* which samples of such a line are drawn at u, with the lid at L and the line at q; returns how many. What
 * both keys draw, and from there outward to where the line is as high under the lid as it can be there
 * (from the one key's to the other's); where no lid is over it, in its key's half */
static int under_visible(const track *t, const pt *q, const lidcurve *L, double u, unsigned char *vis) {
    int n = t->n, nv = 0, both = 0;
    for (int i = 0; i < n; i++) vis[i] = !t->who[i], both |= vis[i];
    for (int d = -1; d <= 1; d += 2)
        for (int k = 0; k < n; k++) {
            int i = d > 0 ? k : n - 1 - k, j = i + d;
            if (both && t->who[i]) continue;
            for (j = both ? j : i; t->closed || (j >= 0 && j < n); j += d) {
                int z = (j + n) % n;
                double x = t->lim[2 * z] < IB_NOLID ? lid_off(L, q[z], NULL) : IB_NOLID;
                if (vis[z] || (x >= IB_NOLID ? (t->who[z] == 1) != (u < 0.5) : x < t->lim[2 * z] + (t->lim[2 * z + 1] - t->lim[2 * z]) * u)) break;
                vis[z] = 1;
                if (!both) break;
            }
        }
    for (int i = 0; i < n; i++) nv += vis[i];
    return nv;
}

/* whether B has line s of A too, apart from what off marks: half of it or more lies, carried by cf,
 * on lines of B that run its way, to within tol, or half or more of one of those lies on it */
static int in_both(const sset *SA, int s, const sset *SB, const unsigned char *off, pt cf, double tol) {
    int o = SA->s0[s], cnt = SA->sn[s], nh = 0;
    unsigned char *hit = calloc((size_t)cnt + 1, 1);
    if (!hit) return 0;
    for (int p = 0; p < SB->nsub; p++) {
        int back = 0;
        for (int j = SB->s0[p]; j < SB->s0[p] + SB->sn[p]; j++) {
            int near = 0;
            for (int i = 0; i < cnt && !off[j]; i++)
                if (pd2(padd(SA->p[o + i], cf), SB->p[j]) <= tol * tol && fabs(pdot(SA->t[o + i], SB->t[j])) >= 0.8) near = hit[i] = 1;
            back += near;
        }
        if (back >= 4 && 2 * back >= SB->sn[p]) nh = cnt;
    }
    for (int i = 0; i < cnt && nh < cnt; i++) nh += hit[i];
    free(hit);
    return 2 * nh >= cnt;
}

/* the lids of an eye that opens or shuts. A key draws its lids heavy (wider and darker than most
 * of its lines), and a shut eye as one heavy line; between the keys the lid comes down over the
 * eye, flattening, and the shut line is where it ends. Heavy subpaths within 2.5 spacings of each
 * other are one line (a lid the tracer broke in three is one lid), carried by the median of the
 * field over the light strokes round it. The lid is the line's upper edge (lid_edge); what hangs
 * under it (an iris drawn heavy, the lid's end running down round the iris) is the eye under the
 * lid, and the tests below take the edges. A heavy line of A and one of B can pair when each is long
 * and thin (a lid, not a hook: across it, a quarter of the second moment along it at most), they
 * run the same way (axes within about 30 degrees), are within twice each other's length along it
 * and overlap by three fifths of the shorter, and lie within three snapping reaches or three
 * fifths of the shorter of each other: the mean distance between corresponding points, each
 * sample of A's (carried) with the point of B's at the same share of the way along their common
 * axis, corner to corner. Pairs are taken nearest first, each line once, so the brows pair with
 * each other before a shut eye can reach for the other key's brow. A pair under half a snapping
 * reach apart moved with the face round it, and one whose corners (the outer sixths) moved more than
 * half as far as its furthest point moved whole (an outline that swung with a limb, or a line the
 * carry missed): both are left to the general pairing. One that bends about its corners is a lid
 * that opens or shuts, and is paired here along the eye. So is one whose corners moved with it
 * when what lies between the two lines says it is a lid: an eye drawn open with its lid's ends free
 * (not meeting the lower lid) and squeezed shut low, where the lower lid is, has its whole lid
 * come down. The open key is the one whose line is the upper (an eye opens upward). Then the band
 * between the lines holds, of what has no partner in the other key (to, fr: partners), the iris in
 * the open key, as many samples as the lid is long at least, and next to nothing in the shut one (a
 * quarter as much at most). Or, in a lid at least a snapping reach long, it holds half as many or
 * more in graphite in the open key, and a quarter of those at most in the shut one: the shut key may
 * shade the lid there (the outline of a fill, the edge of a shadow drawn in colour), which is no
 * drawn line. A line that the placement lays on the other key's (half of either on it) is a lid by
 * its graphite alone, and one that only bends about its corners there needs the open key's eye in
 * the band as well. Such a pair may lie past the reach, up to 1.25 times the lid's span apart: a
 * head that nods as the eye shuts carries the shut line further than the face's move round it says.
 *
 * The partners go to lpb (and the B shape of each to lsh), A's subpaths are marked in lsub (1 when the lid
 * shuts, A the open key; 2 when it opens), B's samples reached are covered, and neither line is snapped by
 * the general pairing: their classes are set apart (-2 for A's, -3 for B's). B's line is its edge. A's is
 * the whole feature, but for a line that hangs whole under its edge (less than a quarter of it on the edge)
 * and is the eye's (lid_eye) or is in B too (in_both): a half-open eye's iris, drawn as heavy as its lid.
 * So a lid is laid by A's edge first, without such lines, for what it parts (the keys' bars: lid_split) and
 * for the eye under it, and then again with whatever else hangs from it. When it shuts, what hangs under
 * A's edge is marked (lsh -1), the eye the lid covers as it comes down; when it opens, A's is the shut eye,
 * which folds onto B's lid whole (a shut line drawn round, its lower stroke under the upper).
 *
 * The eye goes as one where it is one: its lines are marked in goA and goB (one more than the lid's
 * number), y takes A's there, and what the whole eye draws in their place is dropped but for how it says
 * the eye moves (A's lines dropA 2; B's dropB, with their move in moveB), ordB and lkA having the shape
 * each whole line is drawn for (for its place in the drawing order and its look). What stays with the lids
 * goes as they do (lay_by). Where each key's eye is in its own half, the lid's subpaths are marked in lsub
 * too (4), and the half-open eye's lines in eyA or eyB.
 *
 * And an eye that looks aside under a lid that goes with the face goes as one, where the placement tears it
 * or takes the lid along: its lines are marked in goA and goB (numbered on from the lids; *neye is the last
 * of them), with its move in y and moveB, and the samples of the lids over it in stA and stB. Its lines pair
 * with each other alone (the keys' bars). Returns -1 when out of memory. */
static int lid_pairs(const drawing *A, const drawing *B, sset *SA, sset *SB, int *clsA, int *clsB, double step, double h,
                     double rsnap, pt *y, pt *rot, const int *to, const int *fr, pt *lpb, int *lsh, unsigned char *lsub, unsigned char *cov,
                     unsigned char *dropA, int *ordB, int *lkA, unsigned char *dropB, pt *moveB, unsigned char *eyA, unsigned char *eyB,
                     int *goA, int *goB, int *stA, int *stB, int *neye) {
    int rc = -1, nlid = 0, nstill = 0, *lids = NULL, *still = NULL; /* each a feature of A, one of B; a lid's: whether it shuts */
    int dbg = getenv("B1U_IB_LID") != NULL;
    unsigned char *hva = heavy_samples(A, SA), *hvb = heavy_samples(B, SB), *inka = NULL, *inkb = NULL;
    int *fa = malloc(sizeof(int) * (size_t)(SA->n + 1)), *fb = malloc(sizeof(int) * (size_t)(SB->n + 1));
    int *ia = malloc(sizeof(int) * (size_t)(SA->n + 1)), *ib = malloc(sizeof(int) * (size_t)(SB->n + 1));
    int *ra = malloc(sizeof(int) * (size_t)(SA->nsub + 1)), *rb = malloc(sizeof(int) * (size_t)(SB->nsub + 1));
    double *dx = malloc(sizeof(double) * (size_t)(SA->n + SB->n + 1)), *dy = malloc(sizeof(double) * (size_t)(SA->n + SB->n + 1));
    double *sg = malloc(sizeof(double) * (size_t)(SB->n + 1));
    pt *cf = malloc(sizeof(pt) * (size_t)(SA->nsub + 1));
    int *a0 = NULL, *b0 = NULL, *iaw = NULL, *a0w = NULL, *il = NULL;
    unsigned char *okf = NULL, *opa = NULL, *opb = NULL, *edA = NULL, *edB = NULL, *onl = NULL, *gone = NULL, *hang = NULL;
    pt *axA = NULL, *axB = NULL, *ctA = NULL, *ctB = NULL;
    double *elA = NULL, *elB = NULL;
    if (!hva || !hvb || !fa || !fb || !ia || !ib || !ra || !rb || !dx || !dy || !sg || !cf) goto done;
    if (!(inka = ink_samples(A, SA, hva)) || !(inkb = ink_samples(B, SB, hvb))) goto done;
    /* a closed line (a ring, an iris drawn as heavy as the lid it touches) is no part of a lid */
    opa = malloc((size_t)SA->n + 1), opb = malloc((size_t)SB->n + 1);
    if (!opa || !opb) goto done;
    for (int i = 0; i < SA->n; i++) opa[i] = hva[i] && !SA->closed[SA->sub[i]] && SA->per[SA->sub[i]] <= 0;
    for (int i = 0; i < SB->n; i++) opb[i] = hvb[i] && !SB->closed[SB->sub[i]] && SB->per[SB->sub[i]] <= 0;
    if (heavy_features(SA, opa, step, fa) || heavy_features(SB, opb, step, fb)) goto done;
    /* the features as runs of sample indices (in order along their subpaths), in order of their roots */
    int nfa = 0, nfb = 0;
    for (int s = 0; s < SA->nsub; s++) ra[s] = -1;
    for (int s = 0; s < SB->nsub; s++) rb[s] = -1;
    for (int i = 0; i < SA->n; i++)
        if (fa[i] >= 0 && ra[fa[i]] < 0) ra[fa[i]] = nfa++;
    for (int i = 0; i < SB->n; i++)
        if (fb[i] >= 0 && rb[fb[i]] < 0) rb[fb[i]] = nfb++;
    if (!nfa || !nfb) {
        rc = 0;
        goto done;
    }
    a0 = calloc((size_t)nfa + 1, sizeof(int)), b0 = calloc((size_t)nfb + 1, sizeof(int));
    okf = calloc((size_t)nfa + 1, 1);
    axA = malloc(sizeof(pt) * (size_t)nfa), axB = malloc(sizeof(pt) * (size_t)nfb);
    ctA = malloc(sizeof(pt) * (size_t)nfa), ctB = malloc(sizeof(pt) * (size_t)nfb);
    elA = malloc(sizeof(double) * (size_t)nfa), elB = malloc(sizeof(double) * (size_t)nfb);
    if (!a0 || !b0 || !okf || !axA || !axB || !ctA || !ctB || !elA || !elB) goto done;
    for (int i = 0; i < SA->n; i++)
        if (fa[i] >= 0) a0[ra[fa[i]] + 1]++;
    for (int i = 0; i < SB->n; i++)
        if (fb[i] >= 0) b0[rb[fb[i]] + 1]++;
    for (int f = 0; f < nfa; f++) a0[f + 1] += a0[f];
    for (int g = 0; g < nfb; g++) b0[g + 1] += b0[g];
    {
        int *fill = malloc(sizeof(int) * (size_t)(nfa + nfb + 1));
        if (!fill) goto done;
        memcpy(fill, a0, sizeof(int) * (size_t)nfa);
        for (int i = 0; i < SA->n; i++)
            if (fa[i] >= 0) ia[fill[ra[fa[i]]]++] = i;
        memcpy(fill, b0, sizeof(int) * (size_t)nfb);
        for (int i = 0; i < SB->n; i++)
            if (fb[i] >= 0) ib[fill[rb[fb[i]]]++] = i;
        free(fill);
    }
    /* each feature cut down to its upper edge, the lid (A's whole features kept in iaw, a0w; edA and
     * edB mark the samples on an edge) */
    iaw = malloc(sizeof(int) * (size_t)(SA->n + 1)), a0w = malloc(sizeof(int) * (size_t)(nfa + 1)), il = malloc(sizeof(int) * (size_t)(SA->n + 1));
    edA = calloc((size_t)SA->n + 1, 1), edB = calloc((size_t)SB->n + 1, 1), onl = malloc((size_t)SB->n + 1), gone = malloc((size_t)SA->nsub + 1);
    hang = calloc((size_t)SA->nsub + 1, 1);
    {
        unsigned char *up = malloc((size_t)(SA->n > SB->n ? SA->n : SB->n) + 1);
        if (!iaw || !a0w || !il || !edA || !edB || !onl || !gone || !hang || !up) {
            free(up);
            goto done;
        }
        memcpy(iaw, ia, sizeof(int) * (size_t)a0[nfa]), memcpy(a0w, a0, sizeof(int) * (size_t)(nfa + 1));
        for (int side = 0; side < 2; side++) {
            const sset *S = side ? SB : SA;
            int *ix = side ? ib : ia, *x0 = side ? b0 : a0, nx = side ? nfb : nfa, w = 0;
            for (int f = 0, s0 = 0; f < nx; f++) {
                int s1 = x0[f + 1];
                lid_edge(S, ix + s0, s1 - s0, step, up);
                x0[f] = w;
                for (int k = s0; k < s1; k++)
                    if (up[k - s0]) ix[w++] = ix[k];
                s0 = s1;
            }
            x0[nx] = w;
        }
        for (int k = 0; k < a0[nfa]; k++) edA[ia[k]] = 1;
        for (int k = 0; k < b0[nfb]; k++) edB[ib[k]] = 1;
        /* A's lines that hang whole under an edge: less than a quarter of them on it (a feature all of
         * such lines has none) */
        for (int f = 0; f < nfa; f++) {
            int all = 1;
            for (int pass = 0; pass < 2; pass++)
                for (int k = a0w[f]; k < a0w[f + 1]; k++) {
                    int s = SA->sub[iaw[k]], up_ = 0;
                    if (iaw[k] != SA->s0[s]) continue;
                    for (int i = SA->s0[s]; i < SA->s0[s] + SA->sn[s]; i++) up_ += edA[i];
                    if (pass) hang[s] = !all && 4 * up_ < SA->sn[s];
                    else all &= 4 * up_ < SA->sn[s];
                }
        }
        free(up);
    }
    /* each feature of A carried by the median of the field over the light strokes round it */
    for (int f = 0; f < nfa; f++) {
        double cx = 0, cy = 0, rr = 0;
        int nf = a0[f + 1] - a0[f];
        for (int k = a0[f]; k < a0[f + 1]; k++) cx += SA->p[ia[k]].x, cy += SA->p[ia[k]].y;
        cx /= nf, cy /= nf;
        for (int k = a0[f]; k < a0[f + 1]; k++) rr = fmax(rr, pd2(SA->p[ia[k]], P(cx, cy)));
        double R = sqrt(rr) + 4 * h;
        int m = 0;
        for (int i = 0; i < SA->n; i++)
            if (clsA[i] == 0 && !hva[i] && pd2(SA->p[i], P(cx, cy)) <= R * R) dx[m] = y[i].x - SA->p[i].x, dy[m] = y[i].y - SA->p[i].y, m++;
        if (m < 8) continue;
        qsort(dx, (size_t)m, sizeof(double), cmp_dbl);
        qsort(dy, (size_t)m, sizeof(double), cmp_dbl);
        cf[f] = P(dx[m / 2], dy[m / 2]);
        ctA[f] = P(cx + cf[f].x, cy + cf[f].y);
        axA[f] = lid_axis(SA->p, ia + a0[f], nf, &elA[f]);
        okf[f] = 1;
    }
    for (int g = 0; g < nfb; g++) {
        double cx = 0, cy = 0;
        int ng = b0[g + 1] - b0[g];
        for (int k = b0[g]; k < b0[g + 1]; k++) cx += SB->p[ib[k]].x, cy += SB->p[ib[k]].y;
        ctB[g] = P(cx / ng, cy / ng);
        axB[g] = lid_axis(SB->p, ib + b0[g], ng, &elB[g]);
    }
    /* the candidates: same way, overlapping along the axis, within reach; the distance of a pair,
     * the mean between corresponding points (A's carried) */
    int nc = 0, capc = 0;
    double *cd = NULL, *cc = NULL;
    int *cfg = NULL;
    unsigned char *cop = NULL;
    for (int f = 0; f < nfa; f++) {
        if (!okf[f] || elA[f] > 0.25) continue;
        int nf = a0[f + 1] - a0[f];
        for (int g = 0; g < nfb; g++) {
            int ng = b0[g + 1] - b0[g];
            if (nf > 3 * ng || ng > 3 * nf || elB[g] > 0.25) continue;
            double c = pdot(axA[f], axB[g]);
            if (fabs(c) < 0.85) continue;
            double lid_span = 0, lid_span_max = 0, lid_corner = 1;
            double sd = lid_match(SA, SB, ia + a0[f], nf, ib, b0[g], b0[g + 1], cf[f], ctB[g], c < 0 ? pmul(axB[g], -1) : axB[g], axA[f], step, sg, NULL,
                                  NULL, NULL, NULL, NULL, NULL, &lid_span, &lid_span_max, &lid_corner);
            if (sd < 0 || lid_span_max > 2 * lid_span) continue;
            double rh = fmax(3 * rsnap, 0.6 * lid_span);
            /* an eye opens upward: the open key's lid (the one with the iris under it) lies above the
             * shut line on the page. A line that moved down onto the other key's (a brow that lowers over
             * the eye) is no lid */
            double ya = 0, yb = 0;
            for (int k = a0[f]; k < a0[f + 1]; k++) ya += SA->p[ia[k]].y + cf[f].y;
            for (int k = b0[g]; k < b0[g + 1]; k++) yb += SB->p[ib[k]].y;
            ya /= nf, yb /= ng;
            int opA = ya < yb;
            /* a line the placement lays on the other key's, half of either or more */
            int qa = 0, qb = 0;
            for (int k = a0[f]; k < a0[f + 1]; k++) {
                int j = to[ia[k]];
                qa += j >= 0 && fb[j] >= 0 && rb[fb[j]] == g;
            }
            for (int k = b0[g]; k < b0[g + 1]; k++) {
                int i = fr[ib[k]];
                qb += i >= 0 && fa[i] >= 0 && ra[fa[i]] == f;
            }
            int placed = 2 * qa >= nf || 2 * qb >= ng;
            /* and one it lays whole on the other's (nine tenths of either) that is as it was, but for where
             * it is: it moved, or held still while the light strokes round it went (a fist before a
             * background that pans), and no lid is as open as it is shut: half its samples within a spacing
             * of the other key's, moved as the middle one is, and three quarters within a fifth of how far
             * a lid would have come */
            int same = 0;
            if (10 * qa >= 9 * nf && 10 * qb >= 9 * ng) {
                int m = 0;
                pt go = P(0, 0);
                for (int pass = 0; pass < 2; pass++) {
                    m = 0;
                    for (int k = a0[f]; k < a0[f + 1]; k++) {
                        int j = to[ia[k]];
                        if (j < 0 || fb[j] < 0 || rb[fb[j]] != g) continue;
                        pt d = psub(psub(SB->p[j], SA->p[ia[k]]), go);
                        dx[m] = pass ? pdot(d, d) : d.x, dy[m++] = d.y;
                    }
                    qsort(dx, (size_t)m, sizeof(double), cmp_dbl);
                    if (!pass) qsort(dy, (size_t)m, sizeof(double), cmp_dbl), go = P(dx[m / 2], dy[m / 2]);
                }
                same = dx[m / 2] <= step * step && dx[3 * m / 4] <= 0.04 * sd * sd;
            }
            /* an eye drawn open with its lid's ends free (not meeting the lower lid at the corners)
             * shuts with the whole lid coming down: its corners move as far as its middle. What the lid
             * sweeps tells it from a line that moved whole: the band between the two holds the iris in
             * the open key and nothing in the shut one, or no drawn line in the shut one when the open
             * key draws the iris in graphite (the shut key may shade the lid there). Only what the
             * other key has nowhere counts (the hair round a brow that comes down with the face is in
             * both), and where the placement lays the one line on the other, only what is drawn: the
             * edge of a tone comes and goes. */
            int in[8], op = opA ? 0 : 1, need = (int)ceil(lid_span / step);
            lid_band(SA, SB, edA, edB, inka, inkb, to, fr, ia + a0[f], nf, ib, b0[g], b0[g + 1], cf[f], ctB[g],
                     c < 0 ? pmul(axB[g], -1) : axB[g], step, in);
            int bandok = (!placed && in[4 + op] >= need && 4 * in[5 - op] <= in[4 + op]) ||
                         (lid_span >= rsnap && 2 * in[6 + op] >= need && 4 * in[7 - op] <= in[6 + op]);
            if (dbg)
                fprintf(stderr, "lid: candidate A %d B %d: dist %.1f (reach %.1f) cos %.2f corners %.2f%s band %d/%d graphite %d/%d, "
                                "without a partner %d/%d graphite %d/%d%s (span %.1f, step %.2f)\n",
                        f, g, sd, rh, c, lid_corner, placed ? " placed" : "", in[0], in[1], in[2], in[3], in[4], in[5], in[6], in[7],
                        bandok ? ": an eye" : "", lid_span, step);
            /* past the reach only an eye, within 1.25 times its span: a head that nods as the eye shuts
             * carries the shut line further than the face's move round it says */
            if (sd >= rh && !(bandok && sd < 1.25 * lid_span)) continue;
            if (nc + 1 > capc) {
                capc = capc ? 2 * capc : 16;
                double *nd = realloc(cd, sizeof(double) * (size_t)capc);
                if (!nd) goto cand_fail;
                cd = nd;
                nd = realloc(cc, sizeof(double) * (size_t)capc);
                if (!nd) goto cand_fail;
                cc = nd;
                int *ng2 = realloc(cfg, sizeof(int) * 2 * (size_t)capc);
                if (!ng2) goto cand_fail;
                cfg = ng2;
                unsigned char *no = realloc(cop, (size_t)capc);
                if (!no) goto cand_fail;
                cop = no;
            }
            if (bandok && lid_corner > 0.5) lid_corner = 0.5;
            /* one laid on the other that bends about its corners is a lid when the open key's eye is
             * in the band at all, though the other key has it too (cut by the lid, half open) */
            if (placed && !bandok && (same || !(4 * in[op] >= need && 4 * in[1 - op] <= in[op]))) lid_corner = 2;
            cd[nc] = sd, cc[nc] = lid_corner, cop[nc] = (unsigned char)opA, cfg[2 * nc] = f, cfg[2 * nc + 1] = g, nc++;
        }
    }
    /* taken nearest first, each line once: the brows pair with each other before a shut eye can
     * reach for the other key's brow; a pair that moved with the face round it (under a snapping
     * reach apart) is left to the general pairing, and one that moved over the face (a lid that
     * opens or shuts) is paired here */
    {
        unsigned char *ua = calloc((size_t)nfa + 1, 1), *ub = calloc((size_t)nfb + 1, 1);
        lids = malloc(sizeof(int) * 5 * (size_t)(nfa + 1)), still = lids ? lids + 3 * (nfa + 1) : NULL;
        if (!ua || !ub || !lids) {
            free(ua), free(ub);
            goto cand_fail;
        }
        for (;;) {
            int bk = -1;
            for (int k = 0; k < nc; k++) {
                if (ua[cfg[2 * k]] || ub[cfg[2 * k + 1]]) continue;
                if (bk < 0 || cd[k] < cd[bk]) bk = k;
            }
            if (bk < 0) break;
            int f = cfg[2 * bk], g = cfg[2 * bk + 1];
            ua[f] = ub[g] = 1;
            int lid = cd[bk] >= 0.5 * rsnap && cc[bk] <= 0.5;
            if (dbg)
                fprintf(stderr, "lid: A feature %d (%d at %.0f,%.0f) ~ B feature %d (%d at %.0f,%.0f): dist %.1f corners %.2f carry %.1f,%.1f: %s\n", f,
                        a0[f + 1] - a0[f], SA->p[ia[a0[f]]].x, SA->p[ia[a0[f]]].y, g, b0[g + 1] - b0[g], SB->p[ib[b0[g]]].x, SB->p[ib[b0[g]]].y, cd[bk],
                        cc[bk], cf[f].x, cf[f].y,
                        !lid ? cd[bk] < 0.5 * rsnap ? "moves with the face" : "moves whole, no lid" : cop[bk] ? "a lid that shuts" : "a lid that opens");
            if (!lid) {
                still[2 * nstill] = f, still[2 * nstill++ + 1] = g;
                continue;
            }
            /* its edge on B's, for now, but for the ends of lines that hang under it */
            pt ax = pdot(axA[f], axB[g]) < 0 ? pmul(axB[g], -1) : axB[g];
            int nl = 0;
            for (int z = a0[f]; z < a0[f + 1]; z++)
                if (!hang[SA->sub[ia[z]]]) il[nl++] = ia[z];
            lid_match(SA, SB, il, nl, ib, b0[g], b0[g + 1], cf[f], ctB[g], ax, axA[f], step, sg, lpb, lsh, B, clsA, lsub, cov, NULL, NULL, NULL);
            if (lid_split(SA, SB, ia + a0[f], a0[f + 1] - a0[f], ib, b0[g], b0[g + 1], cf[f], ctB[g], ax, step, cop[bk])) {
                free(ua), free(ub);
                goto cand_fail;
            }
            lids[3 * nlid] = f, lids[3 * nlid + 1] = g, lids[3 * nlid++ + 2] = cop[bk];
            /* what hangs from the open key's lid is behind it when it is shut */
            for (int j = 0; j < SB->n && !cop[bk]; j++)
                if (fb[j] >= 0 && rb[fb[j]] == g && !cov[j]) SB->bar[j] |= 2;
        }
        free(ua), free(ub);
    }
    free(cd), free(cc), free(cfg), free(cop);
    goto cand_done;
cand_fail:
    free(cd), free(cc), free(cfg), free(cop);
    goto done;
cand_done:;
    /* B's covered samples are the lid's: no other line snaps to them */
    for (int j = 0; j < SB->n; j++)
        if (cov[j] && fb[j] >= 0) clsB[j] = -3;
    /* the eye under each, where one key has it half open (lid_eye): it moves as one, and where both
     * keys draw its iris the whole one is drawn alone */
    if (nlid || nstill) {
        unsigned char *wa = malloc((size_t)SA->nsub + 1), *wb = malloc((size_t)SB->nsub + 1);
        int *mate = malloc(sizeof(int) * ((size_t)SA->nsub + (size_t)SB->nsub + 1)), bad = !wa || !wb || !mate;
        for (int k = 0; k < nlid && !bad; k++) {
            int f = lids[3 * k], g = lids[3 * k + 1], shuts = lids[3 * k + 2];
            pt m = P(0, 0);
            int got = shuts ? lid_eye(SB, clsB, ib + b0[g], b0[g + 1] - b0[g], SA, clsA, pmul(cf[f], -1), step, 0, &m, wb, wa, mate)
                            : lid_eye(SA, clsA, ia + a0[f], a0[f + 1] - a0[f], SB, clsB, cf[f], step, 0, &m, wa, wb, mate);
            bad = got < 0;
            if (bad) continue;
            /* A's lid whole: with what hangs from its edge, but for the lines that hang whole under it
             * and are the eye's, in both keys: an iris drawn as heavy as the lid, and up to it */
            pt ax = pdot(axA[f], axB[g]) < 0 ? pmul(axB[g], -1) : axB[g];
            int nl = 0;
            memset(onl, 0, (size_t)SB->n), memset(gone, 0, (size_t)SA->nsub);
            for (int z = b0[g]; z < b0[g + 1]; z++) onl[ib[z]] = 1;
            for (int z = a0w[f]; z < a0w[f + 1]; z++) {
                int s = SA->sub[iaw[z]];
                if (iaw[z] != SA->s0[s]) continue;
                gone[s] = hang[s] && ((got == 1 && wa[s] && wa[s] != 4 && (shuts || mate[s] >= 0)) || in_both(SA, s, SB, onl, cf[f], 2 * step));
                if (dbg && gone[s]) fprintf(stderr, "lid: A line %d (%d samples) hangs under it and is in both keys: the eye's\n", s, SA->sn[s]);
            }
            for (int z = a0w[f]; z < a0w[f + 1]; z++)
                if (!gone[SA->sub[iaw[z]]]) il[nl++] = iaw[z];
            lid_match(SA, SB, il, nl, ib, b0[g], b0[g + 1], cf[f], ctB[g], ax, axA[f], step, sg, lpb, lsh, B, clsA, lsub, cov, NULL, NULL, NULL);
            for (int z = 0; z < nl; z++) {
                int i = il[z], s = SA->sub[i];
                if (shuts && !edA[i]) lsh[i] = -1; /* hangs under the lid that covers it */
                lsub[s] = shuts ? 1 : 2;
                if (got) wa[s] = 0;
            }
            for (int z = b0[g]; z < b0[g + 1]; z++)
                if (cov[ib[z]]) clsB[ib[z]] = -3;
            if (!got) continue;
            /* what stays with the lids (the lower lid) goes as they do */
            for (int s = 0; s < SA->nsub; s++) {
                if (wa[s] == 4) lay_by(SA, s, SB, clsB, cf[f], 4 * step, y, rot), wa[s] = 0;
            }
            for (int s = 0; s < SB->nsub; s++)
                if (wb[s] == 4) wb[s] = 0;
            if (got == 2) {
                for (int z = a0w[f]; z < a0w[f + 1]; z++)
                    if (lsub[SA->sub[iaw[z]]]) lsub[SA->sub[iaw[z]]] |= 4;
                for (int s = 0; s < SA->nsub && !shuts; s++) eyA[s] |= wa[s] == 1;
                for (int s = 0; s < SB->nsub && shuts; s++) eyB[s] |= wb[s] == 1;
                continue;
            }
            if (shuts) m = pmul(m, -1);
            for (int s = 0; s < SA->nsub; s++)
                if (wa[s]) goA[s] = k + 1;
            for (int s = 0; s < SB->nsub; s++)
                if (wb[s]) goB[s] = k + 1, moveB[s] = m;
            for (int s = 0; s < SA->nsub; s++) {
                if (!wa[s]) continue;
                for (int i = SA->s0[s]; i < SA->s0[s] + SA->sn[s]; i++) {
                    y[i] = padd(SA->p[i], m), rot[i] = P(1, 0);
                    if (wa[s] == 2) clsA[i] = -4;
                }
                if (wa[s] == 2 && !shuts) dropA[s] = 2, ordB[mate[s]] = A->sp[s].shape;
            }
            for (int s = 0; s < SB->nsub; s++) {
                if (wb[s] != 2) continue;
                for (int j = SB->s0[s]; j < SB->s0[s] + SB->sn[s]; j++) {
                    clsB[j] = -5;
                    if (shuts) cov[j] = 1;
                }
                if (shuts) dropB[s] = 1, lkA[mate[s]] = B->sp[s].shape;
            }
        }
        /* an eye may look aside under a lid that goes with the face, too: iris and pupil slide past the
         * lids they touch, and the placement, which moves what touches alike, tears them, or takes the
         * lids along. Where one move lays what is under either key's lid on the other's lines, and more of
         * the eye than the placement does (by a tenth of it), or the placement slides a line of the lid's
         * along the same line of the other key (by over two sample spacings, on average), the eye goes by
         * that, and the lid and what is by it end to end on the same lines of the other key */
        for (int k = 0; k < nstill && !bad; k++) {
            int f = still[2 * k], g = still[2 * k + 1], got = 0, taken = 0, all = 0, one = 0, now = 0, own = 0, turn = 0;
            double drag = 0;
            pt m = P(0, 0), base = P(0, 0);
            /* the lids' move: as their own lines go that are the same in both keys, end to end, or as what
             * is round them does; and how far off that the placement has such a line, on average */
            for (int z = a0[f]; z < a0[f + 1]; z++) {
                int s = SA->sub[ia[z]], q = hang[s] || (z > a0[f] && SA->sub[ia[z - 1]] == s) ? -1 : same_line(SA, s, SB, clsB, cf[f], h, &turn);
                double off = 0;
                for (int i = 0; i < SA->sn[s] && q >= 0; i++) {
                    pt at = laid_on(SA, s, SB, q, turn, i);
                    base = padd(base, psub(at, SA->p[SA->s0[s] + i])), own++, off += sqrt(pd2(at, y[SA->s0[s] + i]));
                }
                drag = fmax(drag, off / (SA->sn[s] + 1));
            }
            base = own ? pmul(base, 1.0 / own) : cf[f];
            for (int side = 0; side < 2 && got != 1 && !bad; side++) {
                got = side ? lid_eye(SB, clsB, ib + b0[g], b0[g + 1] - b0[g], SA, clsA, pmul(base, -1), step, 1, &m, wb, wa, mate)
                           : lid_eye(SA, clsA, ia + a0[f], a0[f + 1] - a0[f], SB, clsB, base, step, 1, &m, wa, wb, mate);
                if (side) m = pmul(m, -1);
                bad = got < 0;
            }
            if (got != 1 || pd2(m, base) <= 4 * step * step) continue;
            for (int s = 0; s < SA->nsub; s++) taken |= wa[s] && goA[s];
            for (int s = 0; s < SB->nsub; s++) taken |= wb[s] && goB[s];
            if (taken) continue;
            for (int pass = 0; pass < 2; pass++) /* how much of each key's eye lies on the other's, by the move and by the placement */
                for (int s = 0; s < (pass ? SB : SA)->nsub; s++) {
                    const sset *S = pass ? SB : SA, *O = pass ? SA : SB;
                    const unsigned char *ws = pass ? wb : wa, *wo = pass ? wa : wb;
                    for (int i = S->s0[s]; i < S->s0[s] + S->sn[s] && (ws[s] == 1 || ws[s] == 2); i++) {
                        int by = 0, at = 0;
                        for (int q = 0; q < O->nsub; q++)
                            for (int j = O->s0[q]; j < O->s0[q] + O->sn[q] && (wo[q] == 1 || wo[q] == 2) && !(by && at); j++) {
                                int a = pass ? j : i, b = pass ? i : j;
                                if (pd2(padd(SA->p[a], m), SB->p[b]) <= 4 * step * step && fabs(pdot(SA->t[a], SB->t[b])) >= 0.8) by = 1;
                                if (pd2(y[a], SB->p[b]) <= 4 * step * step && fabs(pdot(prot(SA->t[a], rot[a].x, rot[a].y), SB->t[b])) >= 0.8) at = 1;
                            }
                        all++, one += by, now += at;
                    }
                }
            /* (and the move lays most of the eye on the other key's, or it is no eye that looks aside) */
            int take = 2 * one >= all && (10 * (one - now) > all || drag > 2 * step);
            if (dbg)
                fprintf(stderr, "eye: under a lid that goes with the face (%.1f,%.1f), moved %.1f,%.1f: %d of %d on the other key's, %d as placed, and the lid %.1f off%s\n",
                        base.x, base.y, m.x, m.y, one, all, now, drag, take ? ": one eye" : "");
            if (!take) continue;
            for (int s = 0; s < SA->nsub; s++) {
                int near = wa[s] == 4;
                if (wa[s] && !near) {
                    goA[s] = nlid + k + 1;
                    for (int i = SA->s0[s]; i < SA->s0[s] + SA->sn[s]; i++) y[i] = padd(SA->p[i], m), rot[i] = P(1, 0);
                    continue;
                }
                /* what is by the lid within a line spacing (a lash at its end, the lid itself) and is the
                 * same line in both keys goes with it: the placement took that along, too */
                for (int i = SA->s0[s]; i < SA->s0[s] + SA->sn[s] && !near && clsA[i] == 0; i++)
                    for (int z = a0[f]; z < a0[f + 1] && !near; z++) near = pd2(SA->p[i], SA->p[ia[z]]) <= h * h;
                if (near && (wa[s] == 4 || same_line(SA, s, SB, clsB, base, 4 * step, &turn) >= 0)) lay_by(SA, s, SB, clsB, base, 4 * step, y, rot);
            }
            for (int s = 0; s < SB->nsub; s++)
                if (wb[s] && wb[s] != 4) goB[s] = nlid + k + 1, moveB[s] = m;
            for (int z = a0[f]; z < a0[f + 1]; z++) /* (an iris as heavy as its lid hangs from it) */
                if (!goA[SA->sub[ia[z]]]) stA[ia[z]] = nlid + k + 1;
            for (int z = b0[g]; z < b0[g + 1]; z++)
                if (!goB[SB->sub[ib[z]]]) stB[ib[z]] = nlid + k + 1;
            *neye = nlid + k + 1;
        }
        free(wa), free(wb), free(mate);
        if (bad) goto done;
        /* and its lines pair with its own alone */
        for (int i = 0; i < SA->n && *neye; i++) SA->bar[i] |= goA[SA->sub[i]] > nlid ? IB_EYE : IB_REST;
        for (int j = 0; j < SB->n && *neye; j++) SB->bar[j] |= goB[SB->sub[j]] > nlid ? IB_REST : IB_EYE;
    }
    rc = 0;
done:
    free(lids);
    free(hva), free(hvb), free(fa), free(fb), free(ia), free(ib), free(ra), free(rb), free(dx), free(dy), free(sg), free(cf);
    free(a0), free(b0), free(okf), free(opa), free(opb), free(onl), free(gone), free(hang), free(il);
    free(axA), free(axB), free(ctA), free(ctB), free(elA), free(elB);
    free(inka), free(inkb), free(iaw), free(a0w), free(edA), free(edB);
    return rc;
}

/* the lines a lid cuts. An animator draws what a lid covers cut off along it: a half-open eye's
 * iris is its lower part, closed along the lid. Between that key and one where the iris shows
 * whole, the in-between is the whole iris uncovered (or covered) by the lid as it moves, not the
 * cut shape stretched into the whole one. A line is cut when a run of it at least a line
 * spacing long (h), but not all of it, lies along its key's lid: within half the lid's width and
 * a sample spacing of its middle. A cut line and the line of the other key that most of its
 * uncut samples land on, carried by the field, are one line drawn twice when the smaller one's
 * uncut samples lie on the larger, carried, within two sample spacings or a quarter of the
 * snapping reach (whichever is more), nine in ten of them. Then the larger (the uncut one, or the
 * one less cut) alone is drawn, as a line only its key has, and the lid's sweep uncovers or covers it
 * (reveal_times). The smaller is dropped: A's makes no track (dropA 1), and the whole line of B is drawn
 * where it was among A's shapes (ordB), so what A draws over it stays over it; B's is taken as reached. In
 * an eye that goes as one (goA, goB) a dropped line still says how the eye moves (dropA 2, dropB), as
 * lid_pairs has it; a tone's outline says nothing. ordB and lkA (for a whole line of A's) also say whose
 * look the whole line has at the other key: the cut one's. Returns -1 when out of memory. */
static int cut_lines(const drawing *A, const drawing *B, const sset *SA, const sset *SB, int *clsA, int *clsB, double step, double h,
                     double rsnap, const pt *y, const grid *gb, unsigned char *cov, unsigned char *dropA, unsigned char *dropB, int *ordB, int *lkA,
                     const int *goA, const int *goB) {
    int nla = 0, nlb = 0, rc = -1;
    for (int i = 0; i < SA->n; i++) nla += clsA[i] == -2;
    for (int j = 0; j < SB->n; j++) nlb += clsB[j] == -3;
    if (!nla || !nlb) return 0;
    int *la = malloc(sizeof(int) * (size_t)nla), *lb = malloc(sizeof(int) * (size_t)nlb), *nb = malloc(sizeof(int) * (size_t)(SA->n + 1));
    unsigned char *nearA = calloc((size_t)SA->n + 1, 1), *nearB = calloc((size_t)SB->n + 1, 1);
    unsigned char *cutA = calloc((size_t)SA->nsub + 1, 1), *cutB = calloc((size_t)SB->nsub + 1, 1), *usedB = calloc((size_t)SB->nsub + 1, 1);
    int *vote = calloc((size_t)SB->nsub + 1, sizeof(int));
    if (!la || !lb || !nb || !nearA || !nearB || !cutA || !cutB || !usedB || !vote) goto done;
    nla = nlb = 0;
    double lwA = 0, lwB = 0;
    for (int i = 0; i < SA->n; i++)
        if (clsA[i] == -2) la[nla++] = i, lwA = fmax(lwA, A->sh[A->sp[SA->sub[i]].shape].stroke_width);
    for (int j = 0; j < SB->n; j++)
        if (clsB[j] == -3) lb[nlb++] = j, lwB = fmax(lwB, B->sh[B->sp[SB->sub[j]].shape].stroke_width);
    int need = (int)ceil(h / step);
    if (need < 4) need = 4;
    /* the lid's region: its samples' bounds, grown by their size (the eye under it) */
    double bx[2][4];
    for (int pass = 0; pass < 2; pass++) {
        const sset *S = pass ? SB : SA;
        const int *L = pass ? lb : la, *cls = pass ? clsB : clsA;
        int nl = pass ? nlb : nla;
        double d = 0.5 * (pass ? lwB : lwA) + step, d2 = d * d, *b = bx[pass];
        unsigned char *nr = pass ? nearB : nearA, *cut = pass ? cutB : cutA;
        b[0] = b[1] = 1e300, b[2] = b[3] = -1e300;
        for (int k = 0; k < nl; k++) {
            pt p = S->p[L[k]];
            b[0] = fmin(b[0], p.x), b[1] = fmin(b[1], p.y), b[2] = fmax(b[2], p.x), b[3] = fmax(b[3], p.y);
        }
        double gx = fmax(b[2] - b[0], b[3] - b[1]);
        b[0] -= gx, b[1] -= gx, b[2] += gx, b[3] += gx;
        for (int i = 0; i < S->n; i++) {
            if (cls[i] < 0 || S->p[i].x < b[0] || S->p[i].x > b[2] || S->p[i].y < b[1] || S->p[i].y > b[3]) continue;
            for (int k = 0; k < nl; k++)
                if (pd2(S->p[i], S->p[L[k]]) <= d2) {
                    nr[i] = 1;
                    break;
                }
        }
        for (int s = 0; s < S->nsub; s++) {
            int cnt = S->sn[s], o = S->s0[s], best = 0, run = 0;
            if (!cnt || cls[o] < 0) continue;
            for (int k = 0; k < (S->closed[s] ? 2 * cnt : cnt); k++) {
                run = nr[o + k % cnt] ? run + 1 : 0;
                if (run > best) best = run;
            }
            cut[s] = best >= need && best < cnt;
        }
    }
    /* each line of A by the lid: the line of B most of its uncut samples land on */
    for (int i = 0; i < SA->n; i++) {
        nb[i] = -1;
        pt p = SA->p[i];
        if (clsA[i] < 0 || nearA[i] || p.x < bx[0][0] || p.x > bx[0][2] || p.y < bx[0][1] || p.y > bx[0][3]) continue;
        nb[i] = grid_nnb(gb, SB->p, NULL, clsB, clsA[i], SB->bar, SA->bar[i], NULL, side_at(SA, i), y[i], P(0, 0), rsnap, 0);
    }
    double tol = fmax(2 * step, 0.25 * rsnap), tol2 = tol * tol;
    for (int s = 0; s < SA->nsub; s++) {
        int cnt = SA->sn[s], o = SA->s0[s], nv = 0, p = -1;
        if (!cnt || clsA[o] < 0) continue;
        for (int k = 0; k < cnt; k++)
            if (nb[o + k] >= 0) {
                int b = SB->sub[nb[o + k]];
                if (++vote[b] > (p >= 0 ? vote[p] : 0)) p = b;
                nv++;
            }
        for (int k = 0; k < cnt; k++)
            if (nb[o + k] >= 0) vote[SB->sub[nb[o + k]]] = 0;
        if (p < 0 || usedB[p] || 2 * nv < cnt / 4 || !(cutA[s] || cutB[p])) continue;
        int po = SB->s0[p], pc = SB->sn[p];
        if (!pc || clsB[po] < 0) continue;
        /* which is larger: the uncut one, else the one enclosing more (both closed) or the longer */
        int area = SA->closed[s] && SB->closed[p];
        double za = 0, zb = 0;
        for (int k = 0; k < cnt && area; k++) {
            pt u = SA->p[o + k], v = SA->p[o + (k + 1) % cnt];
            za += u.x * v.y - v.x * u.y;
        }
        for (int k = 0; k < pc && area; k++) {
            pt u = SB->p[po + k], v = SB->p[po + (k + 1) % pc];
            zb += u.x * v.y - v.x * u.y;
        }
        za = area ? fabs(za) : cnt, zb = area ? fabs(zb) : pc;
        int keepB = cutA[s] != cutB[p] ? cutA[s] : zb > za;
        /* the dropped line's uncut samples lie on the kept one, carried */
        int on = 0, all = 0;
        if (keepB)
            for (int k = 0; k < cnt; k++) {
                if (nearA[o + k]) continue;
                all++;
                for (int k2 = 0; k2 < pc; k2++)
                    if (pd2(y[o + k], SB->p[po + k2]) <= tol2) {
                        on++;
                        break;
                    }
            }
        else
            for (int k2 = 0; k2 < pc; k2++) {
                if (nearB[po + k2]) continue;
                all++;
                for (int k = 0; k < cnt; k++)
                    if (pd2(y[o + k], SB->p[po + k2]) <= tol2) {
                        on++;
                        break;
                    }
            }
        if (getenv("B1U_IB_LID"))
            fprintf(stderr, "cut: A%d (%s, %d samples) ~ B%d (%s, %d): %d of %d on the %s one -> %s\n", s, cutA[s] ? "cut" : "whole", cnt, p,
                    cutB[p] ? "cut" : "whole", pc, on, all, keepB ? "B" : "A", 10 * on >= 9 * all && all ? (keepB ? "B alone" : "A alone") : "paired as before");
        if (!all || 10 * on < 9 * all) continue;
        usedB[p] = 1;
        int line = !clsA[o];
        for (int k = 0; k < cnt; k++) clsA[o + k] = -4;
        for (int k = 0; k < pc; k++) {
            clsB[po + k] = -5;
            if (!keepB) cov[po + k] = 1;
        }
        if (keepB) dropA[s] = line && goA[s] ? 2 : 1, ordB[p] = A->sp[s].shape;
        else dropB[p] = line && goB[p], lkA[s] = B->sp[p].shape;
    }
    rc = 0;
done:
    free(la), free(lb), free(nb), free(nearA), free(nearB), free(cutA), free(cutB), free(usedB), free(vote);
    return rc;
}

/* the squared gap between two boxes (x0, y0, x1, y1); 0 where they overlap */
static double box_gap2(const double *p, const double *q) {
    double dx = fmax(0, fmax(q[0] - p[2], p[0] - q[2])), dy = fmax(0, fmax(q[1] - p[3], p[1] - q[3]));
    return dx * dx + dy * dy;
}

/* features the animator drew anew. A heavy line (a lid, a lash line, a pupil) with no
 * counterpart in the other key, near a heavy line of the other key that has none either and is
 * not the same line drawn twice, is a feature redrawn between the keys: an eye squeezed shut in
 * one and open in the other with its lashes, iris and pupil, which the lids cannot pair (lid_pairs
 * finds no lid in it), or a mouth that changes. The pairing still pairs the pieces round the two
 * features with whatever light lines of the other lie nearest, and half way they lie across each
 * other, a tangle. So the lines round the two are left unpaired: each key's drawing of the
 * feature is drawn whole in its half of the move, carried by the motion round it, and it changes
 * at the middle drawing, as an animator draws it.
 *
 * Heavy lines are joined into features (heavy_features). A feature has a counterpart where at
 * least half its samples lie on a lid (lid_pairs) or a cut line (cut_lines), or (A's) are paired
 * with a heavy line of B, or (B's) lie within two samples of where such a pair lands. Two
 * features with none, each at least a line spacing (h) long, whose boxes (A's carried by the
 * field) come within h of each other, are redrawn unless they are one line drawn twice (half the
 * smaller one's samples or more within two sample spacings of the larger). Features with no
 * counterpart within h of one of them join it, however short. A line is round a redrawn feature
 * when most of its samples lie within h of its key's samples of the redrawn features. A line of
 * A round one, whose partner (the line of B most of its paired samples land on) is round one
 * too, is unpaired (mt cleared). Lids, and the lines cut_lines drops, are left as they are.
 * The lines round redrawn features are marked in rda (A's) and rdb (B's), which the caller
 * zeroes. Returns -1 when out of memory. */
static int redrawn_features(const drawing *A, const drawing *B, const sset *SA, const sset *SB, const int *clsA, const int *clsB, double step,
                            double h, const pt *y, const int *snap, unsigned char *mt, const unsigned char *lsub, const unsigned char *dropA,
                            unsigned char *rda, unsigned char *rdb) {
    int rc = -1, zmin = (int)ceil(h / step), nmax = SA->n > SB->n ? SA->n : SB->n, seeds = 0;
    double r2 = h * h, tol2 = 4 * step * step;
    unsigned char *hva = heavy_samples(A, SA), *hvb = heavy_samples(B, SB);
    int *fa = malloc(sizeof(int) * (size_t)(SA->n + 1)), *fb = malloc(sizeof(int) * (size_t)(SB->n + 1));
    int *xa = malloc(sizeof(int) * (size_t)(SA->n + 1)), *xb = malloc(sizeof(int) * (size_t)(SB->n + 1)), *zl = malloc(sizeof(int) * (size_t)(nmax + 1));
    int *oa = calloc((size_t)SA->nsub + 2, sizeof(int)), *ob = calloc((size_t)SB->nsub + 2, sizeof(int));
    int *ka = calloc((size_t)SA->nsub + 1, sizeof(int)), *kb = calloc((size_t)SB->nsub + 1, sizeof(int)), *cb = calloc((size_t)SB->nsub + 1, sizeof(int));
    unsigned char *hit = calloc((size_t)SB->n + 1, 1), *za = calloc((size_t)SA->nsub + 1, 1), *zb = calloc((size_t)SB->nsub + 1, 1);
    unsigned char *ina = calloc((size_t)SA->nsub + 1, 1), *inb = calloc((size_t)SB->nsub + 1, 1);
    double *bxa = malloc(sizeof(double) * 4 * (size_t)(SA->nsub + 1)), *bxb = malloc(sizeof(double) * 4 * (size_t)(SB->nsub + 1));
    if (!hva || !hvb || !fa || !fb || !xa || !xb || !zl || !oa || !ob || !ka || !kb || !cb || !hit || !za || !zb || !ina || !inb || !bxa || !bxb) goto done;
    if (heavy_features(SA, hva, step, fa) || heavy_features(SB, hvb, step, fb)) goto done;
    /* each feature's samples, in order (o[f] .. o[f + 1] - 1 in x) */
    for (int pass = 0; pass < 2; pass++) {
        const sset *S = pass ? SB : SA;
        const int *f = pass ? fb : fa;
        int *o = pass ? ob : oa, *x = pass ? xb : xa;
        for (int i = 0; i < S->n; i++)
            if (f[i] >= 0) o[f[i] + 1]++;
        for (int s = 0; s < S->nsub; s++) o[s + 1] += o[s];
        for (int i = 0; i < S->n; i++)
            if (f[i] >= 0) x[o[f[i]]++] = i;
        for (int s = S->nsub; s > 0; s--) o[s] = o[s - 1];
        o[0] = 0;
    }
    /* B's heavy samples that a heavy line of A is paired with, two samples either way */
    for (int i = 0; i < SA->n; i++) {
        if (!hva[i] || !mt[i] || snap[i] < 0 || !hvb[snap[i]]) continue;
        int j0 = snap[i], s = SB->sub[j0], o = SB->s0[s], m = SB->per[s] > 0 ? SB->per[s] : SB->sn[s];
        hit[j0] = 1;
        for (int d = -2; d <= 2; d++) {
            int k = j0 - o + d;
            if (SB->per[s] > 0) k = (k % m + m) % m;
            else if (k < 0 || k >= m) continue;
            hit[o + k] = 1;
        }
    }
    /* how much of each feature has a counterpart, and its box (A's carried) */
    for (int pass = 0; pass < 2; pass++) {
        const sset *S = pass ? SB : SA;
        const int *o = pass ? ob : oa, *x = pass ? xb : xa;
        int *kp = pass ? kb : ka;
        double *bx = pass ? bxb : bxa;
        for (int f = 0; f < S->nsub; f++) {
            double *b = bx + 4 * f;
            b[0] = b[1] = 1e300, b[2] = b[3] = -1e300;
            for (int k = o[f]; k < o[f + 1]; k++) {
                int i = x[k];
                pt q = pass ? SB->p[i] : y[i];
                kp[f] += pass ? (clsB[i] < 0 || hit[i]) : (clsA[i] < 0 || (mt[i] && snap[i] >= 0 && hvb[snap[i]]));
                b[0] = fmin(b[0], q.x), b[1] = fmin(b[1], q.y), b[2] = fmax(b[2], q.x), b[3] = fmax(b[3], q.y);
            }
        }
    }
    /* the redrawn pairs */
    for (int f = 0; f < SA->nsub; f++) {
        int nf = oa[f + 1] - oa[f];
        if (nf < zmin || 2 * ka[f] >= nf) continue;
        for (int g = 0; g < SB->nsub; g++) {
            int ng = ob[g + 1] - ob[g];
            if (ng < zmin || 2 * kb[g] >= ng || box_gap2(bxa + 4 * f, bxb + 4 * g) > r2) continue;
            /* one line drawn twice: the smaller one's samples on the larger */
            int sa = nf <= ng, ns = sa ? nf : ng, within = 0;
            const int *x0 = sa ? xa + oa[f] : xb + ob[g], *x1 = sa ? xb + ob[g] : xa + oa[f];
            int n1 = sa ? ng : nf;
            for (int k = 0; k < ns; k++) {
                pt q = sa ? y[x0[k]] : SB->p[x0[k]];
                for (int k2 = 0; k2 < n1; k2++)
                    if (pd2(q, sa ? SB->p[x1[k2]] : y[x1[k2]]) <= tol2) {
                        within++;
                        break;
                    }
            }
            if (2 * within >= ns) continue;
            za[f] = zb[g] = 1, seeds++;
        }
    }
    if (!seeds) {
        rc = 0;
        goto done;
    }
    /* features with no counterpart near one of them join it */
    for (int f = 0; f < SA->nsub; f++) {
        if (za[f] != 1) continue;
        for (int g = 0; g < SB->nsub; g++) {
            int ng = ob[g + 1] - ob[g];
            if (ng && !zb[g] && 2 * kb[g] < ng && box_gap2(bxa + 4 * f, bxb + 4 * g) <= r2) zb[g] = 2;
        }
    }
    for (int g = 0; g < SB->nsub; g++) {
        if (zb[g] != 1) continue;
        for (int f = 0; f < SA->nsub; f++) {
            int nf = oa[f + 1] - oa[f];
            if (nf && !za[f] && 2 * ka[f] < nf && box_gap2(bxa + 4 * f, bxb + 4 * g) <= r2) za[f] = 2;
        }
    }
    /* the lines round them, each key in its own drawing: most samples within h of the features */
    for (int pass = 0; pass < 2; pass++) {
        const sset *S = pass ? SB : SA;
        const int *o = pass ? ob : oa, *x = pass ? xb : xa;
        const unsigned char *z = pass ? zb : za;
        unsigned char *in = pass ? inb : ina;
        int nz = 0;
        double b[4] = {1e300, 1e300, -1e300, -1e300};
        for (int f = 0; f < S->nsub; f++)
            if (z[f])
                for (int k = o[f]; k < o[f + 1]; k++) {
                    pt q = S->p[zl[nz++] = x[k]];
                    b[0] = fmin(b[0], q.x), b[1] = fmin(b[1], q.y), b[2] = fmax(b[2], q.x), b[3] = fmax(b[3], q.y);
                }
        for (int s = 0; s < S->nsub; s++) {
            int cnt = S->sn[s], so = S->s0[s], c = 0;
            for (int k = 0; k < cnt; k++) {
                pt q = S->p[so + k];
                if (q.x < b[0] - h || q.x > b[2] + h || q.y < b[1] - h || q.y > b[3] + h) continue;
                for (int m = 0; m < nz; m++)
                    if (pd2(q, S->p[zl[m]]) <= r2) {
                        c++;
                        break;
                    }
            }
            in[s] = cnt && 2 * c > cnt;
        }
    }
    /* A's lines round them whose partners are round them too: unpaired */
    for (int s = 0; s < SA->nsub; s++) {
        int cnt = SA->sn[s], o = SA->s0[s], D = -1, dc = 0;
        if (!cnt || !ina[s] || lsub[s] || dropA[s]) continue;
        for (int k = 0; k < cnt; k++)
            if (mt[o + k]) cb[SB->sub[snap[o + k]]]++;
        for (int k = 0; k < cnt; k++)
            if (mt[o + k] && cb[SB->sub[snap[o + k]]] > dc) D = SB->sub[snap[o + k]], dc = cb[D];
        for (int k = 0; k < cnt; k++)
            if (mt[o + k]) cb[SB->sub[snap[o + k]]] = 0;
        if (D >= 0 && inb[D]) memset(mt + o, 0, (size_t)cnt);
    }
    memcpy(rda, ina, (size_t)SA->nsub), memcpy(rdb, inb, (size_t)SB->nsub);
    rc = 0;
done:
    free(hva), free(hvb), free(fa), free(fb), free(xa), free(xb), free(zl), free(oa), free(ob), free(ka), free(kb), free(cb);
    free(hit), free(za), free(zb), free(ina), free(inb), free(bxa), free(bxb);
    return rc;
}

/* a line of A pairs when 35% or more of its samples (two at least) landed on lines of B */
static int line_pairs(int nm, int cnt) { return nm >= (cnt * 35 + 99) / 100 && nm >= 2; }

/* lines of A that would vanish (too little of them landed on B), fitted again each on its own:
 * from where the field carried the line, the similarity that lays it best on the samples of B
 * that no line of A reached (a few rounds of taking for each sample the nearest such sample
 * running its way, then fitting), turned 30 degrees at most and scaled by 0.8 to 1.25. Where 80%
 * or more of the line then lies within 1.5 sample spacings of them, and half of it within 0.75,
 * the line pairs with them where it lies on them: a line the other key drew in pieces (each too
 * short to hold a run), or one the field carried a line spacing or more off its counterpart, as
 * a jaw that turns with the head beside a neck that holds still. The longer lines are fitted
 * first; what a fitted line takes is taken. The lines round a feature drawn anew (rda, rdb:
 * redrawn_features) are left out in both keys, so the feature still changes whole at the middle
 * drawing; and a line stays as it is where the fit would move its middle more than 1.2 line
 * spacings (the moves were chosen together: what lies further off is another line). A line two line
 * spacings long or more is also fitted from its own shape, moved whole to where it lays most on
 * those samples within that reach of where the field carried it, when that place is a line spacing
 * or more from the field's and is the only one: no place a line spacing or more from it lays more
 * than 60% as much (a nose, not a strand among strands).
 * The field bends a line with its neighbours' motion: a nose that slides down a nodding face while
 * the hair beside it holds still, it carries squeezed and short of its counterpart, and the fit
 * from there takes the lines beside it. Of the two fits that pass, the one that lays more of the
 * line on B is kept, the field's on a tie. */
#define IB_TAKEN (-1000)
/* one fit of a line (samples o .. o + cnt - 1 of A, or idx[0 .. cnt - 1] of a group of lines,
 * placed at x[0 .. cnt - 1], each turned by rot[k]): the similarity *cout, how many samples then
 * lie within racc of B's free samples (jj[k] each one's, or -1) with the median of their distances
 * in *med; -1 when the fit fails */
static int refit_one(const sset *SA, const sset *SB, const grid *gb, const int *clsA, const int *cw, const int *idx, int o, int cnt,
                     const pt *x, const pt *rot, double r0, double racc, double step, simil *cout, int *jj, pt *qa, pt *qb, double *w,
                     double *dd, double *med) {
    simil c = {1, 0, 0, 0};
    double r = r0;
    for (int it = 0; it < 12; it++) {
        double m = sqrt(c.lr * c.lr + c.li * c.li), cr = c.lr / m, ci = c.li / m;
        int n2 = 0;
        for (int k = 0; k < cnt; k++) {
            int i = idx ? idx[k] : o + k;
            pt q = sim_apply(&c, x[k]), t = prot(prot(SA->t[i], rot[k].x, rot[k].y), cr, ci);
            int j = grid_nnb(gb, SB->p, SB->t, cw, clsA[i], SB->bar, SA->bar[i], SB->sd, side_at(SA, i), q, t, r, 0.6);
            if (j < 0) continue;
            qa[n2] = x[k], qb[n2] = SB->p[j], dd[n2] = sqrt(pd2(q, SB->p[j])), n2++;
        }
        if (n2 < 5 || 2 * n2 < cnt) return -1;
        memcpy(w, dd, sizeof(double) * (size_t)n2);
        qsort(w, (size_t)n2, sizeof(double), cmp_dbl);
        double cut = 2.5 * w[n2 / 2] + step;
        for (int k = 0; k < n2; k++) w[k] = dd[k] <= cut ? 1 : 0;
        c = procrustes(qa, qb, w, n2, 0.8, 1.25);
        r = fmax(2 * step, cut);
    }
    double m = sqrt(c.lr * c.lr + c.li * c.li), cr = c.lr / m, ci = c.li / m;
    if (c.lr <= 0 || fabs(c.li) > 0.5 * m) return -1;
    int on = 0;
    for (int k = 0; k < cnt; k++) {
        int i = idx ? idx[k] : o + k;
        pt q = sim_apply(&c, x[k]), t = prot(prot(SA->t[i], rot[k].x, rot[k].y), cr, ci);
        jj[k] = grid_nnb(gb, SB->p, SB->t, cw, clsA[i], SB->bar, SA->bar[i], SB->sd, side_at(SA, i), q, t, racc, 0.6);
        if (jj[k] >= 0) dd[on++] = sqrt(pd2(q, SB->p[jj[k]]));
    }
    qsort(dd, (size_t)on, sizeof(double), cmp_dbl);
    *med = on ? dd[on / 2] : 1e300;
    *cout = c;
    return on;
}

/* lines that fail alone, refitted as groups (the last pass of refit_lines). Fine detail (an iris
 * drawn as a mesh of strokes, small pieces on a collar) the two keys broke in different places: a
 * piece of A snaps by turns to two or three pieces of B and keeps no run on any, and it is too
 * short to be fitted alone (refit_lines tries a line a line spacing long or more), or fails its
 * fit alone; as a group with its neighbours it may have one place. The lines of A still unpaired
 * (but closed outlines of fills, lids and cut lines; lines round a feature taken as drawn anew are
 * tried too), three samples long or more, are clustered where they come within a line spacing of
 * each other. A cluster of two lines or more, at least two line spacings of samples, is shifted
 * as one from the field's mean carry of it to the place that lays the most of it on B's free
 * samples, a shift found as for a line's own shape; that place must be unique (no shift a line
 * spacing or more from it lays more than three fifths as many) and the cluster is then fitted as
 * one. It is taken on a line's terms: four fifths of its samples on B's free samples, half of
 * them within 0.75 steps. Returns -1 when out of memory. */
static int refit_groups(const sset *SA, const sset *SB, const grid *gb, const int *clsA, int *cw, const unsigned char *lsub,
                        const unsigned char *dropA, double step, double h, double r0, double racc, int need, pt *y, int *snap,
                        unsigned char *mt) {
    int rc = -1, nc = 0, tot = 0;
    int *cand = malloc(sizeof(int) * (size_t)(SA->nsub + 1)), *par = malloc(sizeof(int) * (size_t)(SA->nsub + 1));
    double *bb = malloc(sizeof(double) * 4 * (size_t)(SA->nsub + 1));
    int *gidx = NULL, *gj = NULL;
    pt *gx = NULL, *grot = NULL, *gqa = NULL, *gqb = NULL;
    double *gw = NULL, *gd = NULL;
    if (!cand || !par || !bb) goto done;
    for (int s = 0; s < SA->nsub; s++) {
        int cnt = SA->sn[s], o = SA->s0[s], nm = 0;
        par[s] = s;
        if (cnt < 3 || lsub[s] || dropA[s] || clsA[o] < 0 || (SA->per[s] > 0 && clsA[o] > 0)) continue;
        for (int k = 0; k < cnt; k++) nm += mt[o + k];
        if (line_pairs(nm, cnt)) continue;
        double *b = bb + 4 * nc;
        b[0] = b[2] = SA->p[o].x, b[1] = b[3] = SA->p[o].y;
        for (int k = 1; k < cnt; k++)
            b[0] = fmin(b[0], SA->p[o + k].x), b[1] = fmin(b[1], SA->p[o + k].y), b[2] = fmax(b[2], SA->p[o + k].x), b[3] = fmax(b[3], SA->p[o + k].y);
        cand[nc++] = s, tot += cnt;
    }
    /* the clusters: each line joined to every line within a line spacing of it, each cluster under
     * its lowest line */
    for (int a = 0; a < nc; a++)
        for (int c = a + 1; c < nc; c++) {
            const double *ba = bb + 4 * a, *bc = bb + 4 * c;
            if (ba[0] - h > bc[2] || bc[0] - h > ba[2] || ba[1] - h > bc[3] || bc[1] - h > ba[3]) continue;
            int sa = cand[a], sc = cand[c], near = 0;
            for (int i = SA->s0[sa]; !near && i < SA->s0[sa] + SA->sn[sa]; i++)
                for (int j = SA->s0[sc]; !near && j < SA->s0[sc] + SA->sn[sc]; j++) near = pd2(SA->p[i], SA->p[j]) <= h * h;
            if (!near) continue;
            int ra = sa, rb = sc;
            while (par[ra] != ra) ra = par[ra];
            while (par[rb] != rb) rb = par[rb];
            if (ra != rb) par[ra > rb ? ra : rb] = ra > rb ? rb : ra;
        }
    gidx = malloc(sizeof(int) * (size_t)(tot + 1)), gj = malloc(sizeof(int) * (size_t)(tot + 1));
    gx = malloc(sizeof(pt) * (size_t)(tot + 1)), grot = malloc(sizeof(pt) * (size_t)(tot + 1));
    gqa = malloc(sizeof(pt) * (size_t)(tot + 1)), gqb = malloc(sizeof(pt) * (size_t)(tot + 1));
    gw = malloc(sizeof(double) * (size_t)(tot + 1)), gd = malloc(sizeof(double) * (size_t)(tot + 1));
    if (!gidx || !gj || !gx || !grot || !gqa || !gqb || !gw || !gd) goto done;
    /* the shifts tried, as for a line's own shape */
    int R = (int)floor(r0 / step), st = R > 26 ? (R + 12) / 13 : 2, K = R / st;
    int cgrid[27 * 27];
    for (int a = 0; a < nc; a++) {
        int root = cand[a];
        while (par[root] != root) root = par[root];
        if (root != cand[a]) continue;
        int n = 0, nl = 0;
        for (int c = a; c < nc; c++) {
            int r2 = cand[c];
            while (par[r2] != r2) r2 = par[r2];
            if (r2 != root) continue;
            nl++;
            for (int k = 0; k < SA->sn[cand[c]]; k++) gidx[n++] = SA->s0[cand[c]] + k;
        }
        if (nl < 2 || n < 2 * need) continue;
        double ox = 0, oy = 0;
        for (int k = 0; k < n; k++) ox += y[gidx[k]].x - SA->p[gidx[k]].x, oy += y[gidx[k]].y - SA->p[gidx[k]].y;
        ox /= n, oy /= n;
        int bon = -1;
        double bx = 0, by = 0;
        for (int pass = 0; pass < 2; pass++) {
            int lo = pass ? -st : -K, hi = pass ? st : K, mul = pass ? 1 : st;
            double px = pass ? bx : 0, py = pass ? by : 0;
            for (int iy = lo; iy <= hi; iy++)
                for (int ix = lo; ix <= hi; ix++) {
                    double ex = px + ix * mul * step, ey = py + iy * mul * step;
                    int v = -1;
                    if (ex * ex + ey * ey <= r0 * r0) {
                        v = 0;
                        for (int k = 0; k < n; k++) {
                            int i = gidx[k];
                            pt q = P(SA->p[i].x + ox + ex, SA->p[i].y + oy + ey);
                            v += grid_nnb(gb, SB->p, SB->t, cw, clsA[i], SB->bar, SA->bar[i], SB->sd, side_at(SA, i), q, SA->t[i], racc, 0.6) >= 0;
                        }
                        if (v > bon || (v == bon && ex * ex + ey * ey < bx * bx + by * by)) bon = v, bx = ex, by = ey;
                    }
                    if (!pass) cgrid[(iy + K) * (2 * K + 1) + ix + K] = v;
                }
        }
        int sec = 0;
        for (int iy = -K; iy <= K; iy++)
            for (int ix = -K; ix <= K; ix++) {
                double ex = ix * st * step - bx, ey = iy * st * step - by;
                int v = cgrid[(iy + K) * (2 * K + 1) + ix + K];
                if (ex * ex + ey * ey >= h * h && v > sec) sec = v;
            }
        if (bon <= 0 || 10 * sec > 6 * bon) continue;
        for (int k = 0; k < n; k++) gx[k] = P(SA->p[gidx[k]].x + ox + bx, SA->p[gidx[k]].y + oy + by), grot[k] = P(1, 0);
        simil cf;
        double md = 1e300;
        int on = refit_one(SA, SB, gb, clsA, cw, gidx, 0, n, gx, grot, fmax(2 * step, racc), racc, step, &cf, gj, gqa, gqb, gw, gd, &md);
        if (on < 0 || 10 * on < 8 * n || md > 0.75 * step) continue;
        for (int k = 0; k < n; k++) {
            int i = gidx[k];
            y[i] = sim_apply(&cf, gx[k]);
            mt[i] = gj[k] >= 0;
            if (gj[k] >= 0) snap[i] = gj[k], cw[gj[k]] = IB_TAKEN;
        }
    }
    rc = 0;
done:
    free(cand), free(par), free(bb), free(gidx), free(gj), free(gx), free(grot), free(gqa), free(gqb), free(gw), free(gd);
    return rc;
}

static int refit_lines(const sset *SA, const sset *SB, const grid *gb, const int *clsA, const int *clsB, const unsigned char *cov,
                       const unsigned char *lsub, const unsigned char *dropA, const unsigned char *rda, const unsigned char *rdb, double step,
                       double h, pt *y, const pt *rot, int *snap, unsigned char *mt) {
    int rc = -1, nc = 0, maxn = 0, need = (int)ceil(h / step);
    if (need < 3) need = 3;
    double r0 = 1.2 * h, racc = 1.5 * step;
    int *cw = malloc(sizeof(int) * (size_t)(SB->n + 1)), *ord = malloc(sizeof(int) * (size_t)(SA->nsub + 1)), *jj = NULL, *j2 = NULL;
    pt *qa = NULL, *qb = NULL, *xs = NULL, *rs = NULL;
    double *w = NULL, *dd = NULL;
    if (!cw || !ord) goto done;
    /* B's samples free to take: none that a line of A which pairs reached, nor a lid's or a cut
     * line's, nor one of a line round a feature drawn anew */
    for (int j = 0; j < SB->n; j++) cw[j] = cov[j] || rdb[SB->sub[j]] ? IB_TAKEN : clsB[j];
    for (int s = 0; s < SA->nsub; s++) {
        int cnt = SA->sn[s], o = SA->s0[s], nm = 0;
        if (!cnt) continue;
        for (int k = 0; k < cnt; k++) nm += mt[o + k];
        if (lsub[s] || (!dropA[s] && line_pairs(nm, cnt))) {
            for (int k = 0; k < cnt; k++)
                if (mt[o + k]) cw[snap[o + k]] = IB_TAKEN;
            continue;
        }
        if (dropA[s] || rda[s] || cnt < need || clsA[o] < 0) continue;
        ord[nc++] = s;
        if (cnt > maxn) maxn = cnt;
    }
    if (!nc) goto groups;
    /* the longest first, ties by index */
    for (int a = 1; a < nc; a++) {
        int v = ord[a], b = a;
        while (b > 0 && (SA->sn[ord[b - 1]] < SA->sn[v] || (SA->sn[ord[b - 1]] == SA->sn[v] && ord[b - 1] > v))) ord[b] = ord[b - 1], b--;
        ord[b] = v;
    }
    qa = malloc(sizeof(pt) * (size_t)(maxn + 1)), qb = malloc(sizeof(pt) * (size_t)(maxn + 1));
    w = malloc(sizeof(double) * (size_t)(maxn + 1)), dd = malloc(sizeof(double) * (size_t)(maxn + 1));
    jj = malloc(sizeof(int) * (size_t)(maxn + 1)), j2 = malloc(sizeof(int) * (size_t)(maxn + 1));
    xs = malloc(sizeof(pt) * (size_t)(maxn + 1)), rs = malloc(sizeof(pt) * (size_t)(maxn + 1));
    if (!qa || !qb || !w || !dd || !jj || !j2 || !xs || !rs) goto done;
    /* the shifts tried for a line's own shape: every st steps out to R, then each step round the best */
    int R = (int)floor(r0 / step), st = R > 26 ? (R + 12) / 13 : 2, K = R / st;
    int cgrid[27 * 27];
    for (int k = 0; k <= maxn; k++) rs[k] = P(1, 0);
    for (int z = 0; z < nc; z++) {
        int s = ord[z], cnt = SA->sn[s], o = SA->s0[s];
        simil cf[2];
        double med[2] = {1e300, 1e300};
        int on[2] = {-1, -1};
        on[0] = refit_one(SA, SB, gb, clsA, cw, NULL, o, cnt, y + o, rot + o, r0, racc, step, &cf[0], jj, qa, qb, w, dd, &med[0]);
        /* the line's own shape, its middle where the field carried the line's */
        if (cnt >= 2 * need) {
            double gx = 0, gy = 0, ax = 0, ay = 0;
            for (int k = 0; k < cnt; k++) gx += y[o + k].x, gy += y[o + k].y, ax += SA->p[o + k].x, ay += SA->p[o + k].y;
            gx = gx / cnt - ax / cnt, gy = gy / cnt - ay / cnt;
            int bon = -1;
            double bx = 0, by = 0;
            for (int pass = 0; pass < 2; pass++) {
                int lo = pass ? -st : -K, hi = pass ? st : K, mul = pass ? 1 : st;
                double ox = pass ? bx : 0, oy = pass ? by : 0;
                for (int iy = lo; iy <= hi; iy++)
                    for (int ix = lo; ix <= hi; ix++) {
                        double ex = ox + ix * mul * step, ey = oy + iy * mul * step;
                        int cnton = -1;
                        if (ex * ex + ey * ey <= r0 * r0) {
                            cnton = 0;
                            for (int k = 0; k < cnt; k++) {
                                int i = o + k;
                                pt q = P(SA->p[i].x + gx + ex, SA->p[i].y + gy + ey);
                                cnton += grid_nnb(gb, SB->p, SB->t, cw, clsA[i], SB->bar, SA->bar[i], SB->sd, side_at(SA, i), q, SA->t[i], racc, 0.6) >= 0;
                            }
                            if (cnton > bon || (cnton == bon && ex * ex + ey * ey < bx * bx + by * by)) bon = cnton, bx = ex, by = ey;
                        }
                        if (!pass) cgrid[(iy + K) * (2 * K + 1) + ix + K] = cnton;
                    }
            }
            /* the most any shift a line spacing or more from the best lays */
            int sec = 0;
            for (int iy = -K; iy <= K; iy++)
                for (int ix = -K; ix <= K; ix++) {
                    double ex = ix * st * step - bx, ey = iy * st * step - by;
                    int v = cgrid[(iy + K) * (2 * K + 1) + ix + K];
                    if (ex * ex + ey * ey >= h * h && v > sec) sec = v;
                }
            if (bon > 0 && 10 * sec <= 6 * bon && bx * bx + by * by >= h * h) {
                for (int k = 0; k < cnt; k++) xs[k] = P(SA->p[o + k].x + gx + bx, SA->p[o + k].y + gy + by);
                on[1] = refit_one(SA, SB, gb, clsA, cw, NULL, o, cnt, xs, rs, fmax(2 * step, racc), racc, step, &cf[1], j2, qa, qb, w, dd,
                                  &med[1]);
            }
        }
        /* each fit passes when 80% of the line lies on B's free samples, half of it within 0.75
         * steps, and its middle moved no more than the reach from the field's carry */
        int pick = -1;
        for (int f = 0; f < 2; f++) {
            if (on[f] < 0 || 10 * on[f] < 8 * cnt || med[f] > 0.75 * step) continue;
            double mx = 0, my = 0;
            for (int k = 0; k < cnt; k++) {
                pt q = sim_apply(&cf[f], f ? xs[k] : y[o + k]);
                mx += q.x - y[o + k].x, my += q.y - y[o + k].y;
            }
            mx /= cnt, my /= cnt;
            if (mx * mx + my * my > r0 * r0) continue;
            if (pick < 0 || on[f] > on[pick]) pick = f;
        }
        if (pick < 0) continue;
        const int *J = pick ? j2 : jj;
        for (int k = 0; k < cnt; k++) {
            int i = o + k;
            y[i] = sim_apply(&cf[pick], pick ? xs[k] : y[i]);
            mt[i] = J[k] >= 0;
            if (J[k] >= 0) snap[i] = J[k];
        }
        for (int k = 0; k < cnt; k++)
            if (J[k] >= 0) cw[J[k]] = IB_TAKEN;
    }
groups:
    if (refit_groups(SA, SB, gb, clsA, cw, lsub, dropA, step, h, r0, racc, need, y, snap, mt)) goto done;
    rc = 0;
done:
    free(cw), free(ord), free(jj), free(j2), free(qa), free(qb), free(xs), free(rs), free(w), free(dd);
    return rc;
}

/* the samples a run of a line of cnt samples on one line of the other key needs to be kept: a
 * line spacing (h) of them, or most of a short line; three at least */
static int run_need(int cnt, double h, double step) {
    int minrun = (int)ceil(h / step), need = (cnt * 6 + 9) / 10;
    if (minrun < 3) minrun = 3;
    if (need > minrun) need = minrun;
    return need < 3 ? 3 : need;
}

/* whether segments p1-p2 and p3-p4 cross: each one's ends strictly on either side of the other */
static int seg_cross(pt p1, pt p2, pt p3, pt p4) {
    double d1 = pcross(psub(p2, p1), psub(p3, p1)), d2 = pcross(psub(p2, p1), psub(p4, p1));
    double d3 = pcross(psub(p4, p3), psub(p1, p3)), d4 = pcross(psub(p4, p3), psub(p2, p3));
    return ((d1 > 0 && d2 < 0) || (d1 < 0 && d2 > 0)) && ((d3 > 0 && d4 < 0) || (d3 < 0 && d4 > 0));
}

/* a line whose pairing tears: between two of its runs on different lines of B, the line as drawn
 * at the second key (the first run's last partner, the field's places of the samples between,
 * the second run's first partner) runs off B's lines (farther than two steps from every like
 * sample of B) for the snapping reach or more, and the two partners lie farther apart than the
 * stretch of the line between them by the snapping reach or more: near the key the line is drawn
 * across empty paper to another line's stroke. A run more than half of whose partners another line
 * of A reaches too (or the samples beside them) is that line's: it is dropped, or the shorter of
 * the two when both are. When neither is, both are kept: that is a line the tracer left a gap in.
 * torn[s] records the ends a drop frees: 1 when it was the line's first run, 2 its last. */
static int tear_runs(const sset *SA, const sset *SB, const grid *gb, const int *clsA, const int *clsB, const pt *y, double step,
                     double rsnap, int *snap, unsigned char *mt, unsigned char *torn) {
    int *r0 = malloc(sizeof(int) * (size_t)(SA->n + 1)), *r1 = malloc(sizeof(int) * (size_t)(SA->n + 1));
    int *rn = malloc(sizeof(int) * (size_t)(SA->n + 1)), *own = malloc(sizeof(int) * 2 * (size_t)(SB->n + 1));
    if (!r0 || !r1 || !rn || !own) {
        free(r0), free(r1), free(rn), free(own);
        return -1;
    }
    /* the (first two) lines of A that reach each sample of B */
    for (int j = 0; j < 2 * SB->n; j++) own[j] = -1;
    for (int i = 0; i < SA->n; i++) {
        if (!mt[i]) continue;
        int j = snap[i], s = SA->sub[i];
        if (own[2 * j] < 0) own[2 * j] = s;
        else if (own[2 * j] != s && own[2 * j + 1] < 0) own[2 * j + 1] = s;
    }
    for (int s = 0; s < SA->nsub; s++) {
        int cnt = SA->sn[s], o = SA->s0[s];
        if (cnt < 2 || SA->per[s] > 0) continue;
        for (;;) {
            /* the line's runs: its kept samples on one line of B, gaps of two or fewer bridged */
            int nr = 0;
            for (int k = 0; k < cnt;) {
                if (!mt[o + k]) {
                    k++;
                    continue;
                }
                int sb = SB->sub[snap[o + k]], last = k, m = 1;
                for (int e = k + 1; e < cnt; e++) {
                    if (!mt[o + e]) {
                        if (e - last > 2) break;
                        continue;
                    }
                    if (SB->sub[snap[o + e]] != sb) break;
                    last = e, m++;
                }
                r0[nr] = k, r1[nr] = last, rn[nr] = m, nr++;
                k = last + 1;
            }
            int drop = -1;
            for (int z = 0; z + 1 < nr && drop < 0; z++) {
                int a1 = o + r1[z], a2 = o + r0[z + 1];
                if (SB->sub[snap[a1]] == SB->sub[snap[a2]]) continue;
                /* the line at the second key from a1 to a2, sampled every half step */
                double off = 0;
                pt prev = SB->p[snap[a1]];
                for (int i = a1 + 1; i <= a2; i++) {
                    pt q = i == a2 ? SB->p[snap[a2]] : y[i];
                    double L = sqrt(pd2(prev, q));
                    int ns = (int)ceil(L / (0.5 * step));
                    for (int u = 1; u <= ns; u++) {
                        pt c = P(prev.x + (q.x - prev.x) * u / ns, prev.y + (q.y - prev.y) * u / ns);
                        if (grid_nn(gb, SB->p, NULL, clsB, clsA[a1], c, P(1, 0), 2 * step, 0) < 0) off += L / ns;
                    }
                    prev = q;
                }
                if (off < rsnap || sqrt(pd2(SB->p[snap[a1]], SB->p[snap[a2]])) < (a2 - a1) * step + rsnap) continue;
                int sh[2];
                for (int w = 0; w < 2; w++) {
                    sh[w] = 0;
                    for (int k = r0[z + w]; k <= r1[z + w]; k++) {
                        if (!mt[o + k]) continue;
                        int j = snap[o + k], sb = SB->sub[j], hit = 0;
                        for (int d = -1; d <= 1 && !hit; d++) {
                            int jj = j + d;
                            if (jj < SB->s0[sb] || jj >= SB->s0[sb] + SB->sn[sb]) continue;
                            hit = (own[2 * jj] >= 0 && own[2 * jj] != s) || (own[2 * jj + 1] >= 0 && own[2 * jj + 1] != s);
                        }
                        sh[w] += hit;
                    }
                }
                int d0 = 2 * sh[0] > rn[z], d1 = 2 * sh[1] > rn[z + 1];
                if (!d0 && !d1) continue;
                drop = d0 != d1 ? (d1 ? z + 1 : z) : (rn[z + 1] < rn[z] ? z + 1 : z);
            }
            if (drop < 0) break;
            for (int k = r0[drop]; k <= r1[drop]; k++) mt[o + k] = 0;
            torn[s] |= (unsigned char)((drop == 0 ? 1 : 0) | (drop == nr - 1 ? 2 : 0));
        }
    }
    free(r0), free(r1), free(rn), free(own);
    return 0;
}

/* the ends a tear freed (tear_runs) go on with their line, not off it at the middle drawing.
 * Where the run left stops at an end of its partner and a line of B that pairs with nothing (a
 * stroke, open) starts within two steps of that end, the freed samples from the first whose way
 * (as the field turns it) runs that line's way within 45° (a cosine of 0.7), within a line spacing
 * of the run's end, are laid along it: spread over it when the two lengths are within twice each
 * other, else one for one, up to where the two part (a cosine under a half). The samples before
 * that one are pressed onto the run's end: the corner the other key draws as two strokes meeting
 * there (c35 1 to 3: the line under the jaw turning down the neck, one stroke in the first
 * key). The stroke taking the most samples is taken, a run's worth at least, and only when the
 * laid stretch crosses no line a quarter, half and three quarters of the way (the keys' places
 * blended). Where no stroke takes them, an end up to three line spacings long goes on along its
 * own partner past the run's end while it runs that way, and the rest is pressed at the last
 * place: it draws in along the line, as an end longer than its partner does, rather than going
 * at the middle drawing. */
static int lay_torn_ends(const sset *SA, const sset *SB, const int *clsA, const int *clsB, const pt *rot, double step, double h,
                         const unsigned char *torn, int *snap, unsigned char *mt) {
    int *cntB = calloc((size_t)SB->nsub + 1, sizeof(int));
    pt *lp = malloc(sizeof(pt) * (size_t)(SA->n + 2));
    if (!cntB || !lp) {
        free(cntB), free(lp);
        return -1;
    }
    for (int i = 0; i < SA->n; i++)
        if (mt[i]) cntB[SB->sub[snap[i]]]++;
    int lim = (int)ceil(h / step);
    for (int s = 0; s < SA->nsub; s++) {
        int cnt = SA->sn[s], o = SA->s0[s];
        if (!torn[s] || cnt < 2 || SA->per[s] > 0 || clsA[o] > 0) continue;
        for (int dir = 0; dir < 2; dir++) {
            if (!(torn[s] & (dir ? 1 : 2))) continue;
            /* sg: the way into the freed end; e: the run's last sample there */
            int sg = dir ? -1 : 1, e = -1;
            for (int k = dir ? 0 : cnt - 1; k >= 0 && k < cnt; k -= sg)
                if (mt[o + k]) {
                    e = k;
                    break;
                }
            if (e < 0) continue;
            int J = snap[o + e], PL = SB->sub[J], f = e, tl = dir ? e : cnt - 1 - e;
            if (SB->per[PL] > 0 || tl < 1) continue;
            while (f - sg >= 0 && f - sg < cnt && mt[o + f - sg] && snap[o + f - sg] == J) f -= sg;
            int g = f - sg, atend = J == SB->s0[PL] || J == SB->s0[PL] + SB->sn[PL] - 1;
            int ong = g >= 0 && g < cnt && mt[o + g] && SB->sub[snap[o + g]] == PL;
            int bQ = -1, bN = 0, bC = 0, bE = 0, bS = 0, bM = 0;
            for (int Q = 0; Q < SB->nsub && atend && ong; Q++) {
                if (Q == PL || SB->sn[Q] < 2 || SB->per[Q] > 0 || cntB[Q] || clsB[SB->s0[Q]] > 0) continue;
                int q0 = SB->s0[Q], q1 = q0 + SB->sn[Q] - 1, EQ, qs;
                double e0 = pd2(SB->p[q0], SB->p[J]), e1 = pd2(SB->p[q1], SB->p[J]);
                if (e0 <= e1 && e0 <= 4 * step * step) EQ = q0, qs = 1;
                else if (e1 < e0 && e1 <= 4 * step * step) EQ = q1, qs = -1;
                else continue;
                pt dq = pmul(SB->t[EQ], qs);
                int c = -1;
                for (int k = f; k >= 0 && k < cnt && sg * (k - e) <= lim; k += sg)
                    if (pdot(pmul(prot(SA->t[o + k], rot[o + k].x, rot[o + k].y), sg), dq) >= 0.7) {
                        c = k;
                        break;
                    }
                if (c < 0) continue;
                int mm = dir ? c + 1 : cnt - c, nq = SB->sn[Q], laid = 0, spread = mm <= 2 * nq && nq <= 2 * mm;
                if (mm < 2) continue;
                for (int k = 0; k < mm && (spread || k < nq); k++) {
                    int jq = spread ? (int)floor((double)k * (nq - 1) / (mm - 1) + 0.5) : k, i = o + c + sg * k;
                    if (pdot(pmul(prot(SA->t[i], rot[i].x, rot[i].y), sg), pmul(SB->t[EQ + qs * jq], qs)) < 0.5) break;
                    laid++;
                }
                if (laid <= bN || laid < run_need(cnt, h, step)) continue;
                /* the laid stretch, from the sample before c, crosses no line on the way */
                int cross = 0;
                for (int uu = 1; uu <= 3 && !cross; uu++) {
                    double u = 0.25 * uu, bx0 = 1e30, by0 = 1e30, bx1 = -1e30, by1 = -1e30;
                    int np = 0, k0 = c - sg;
                    if (k0 >= 0 && k0 < cnt) lp[np++] = plerp(SA->p[o + k0], SB->p[sg * (k0 - e) > 0 ? J : snap[o + k0]], u);
                    for (int k = 0; k < laid; k++) {
                        int jq = spread ? (int)floor((double)k * (nq - 1) / (mm - 1) + 0.5) : k;
                        lp[np++] = plerp(SA->p[o + c + sg * k], SB->p[EQ + qs * jq], u);
                    }
                    for (int k = 0; k < np; k++) bx0 = fmin(bx0, lp[k].x), bx1 = fmax(bx1, lp[k].x), by0 = fmin(by0, lp[k].y), by1 = fmax(by1, lp[k].y);
                    int lo = o + (dir ? 0 : f - 1), hi = o + (dir ? f + 1 : cnt - 1);
                    for (int i = 0; i + 1 < SA->n && !cross; i++) {
                        if (SA->sub[i] != SA->sub[i + 1] || !mt[i] || !mt[i + 1] || clsA[i] > 0) continue;
                        if (SA->sub[i] == s && i + 1 >= lo && i <= hi) continue;
                        pt m0 = plerp(SA->p[i], SB->p[snap[i]], u), m1 = plerp(SA->p[i + 1], SB->p[snap[i + 1]], u);
                        if (fmax(m0.x, m1.x) < bx0 || fmin(m0.x, m1.x) > bx1 || fmax(m0.y, m1.y) < by0 || fmin(m0.y, m1.y) > by1) continue;
                        for (int k = 0; k + 1 < np && !cross; k++) cross = seg_cross(lp[k], lp[k + 1], m0, m1);
                    }
                }
                if (!cross) bN = laid, bQ = Q, bC = c, bE = EQ, bS = qs, bM = mm;
            }
            if (bQ >= 0) {
                for (int k = e + sg; sg * (bC - k) > 0; k += sg) snap[o + k] = J, mt[o + k] = 1;
                int nq = SB->sn[bQ], spread = bM <= 2 * nq && nq <= 2 * bM;
                for (int k = 0; k < bN; k++) {
                    int jq = spread ? (int)floor((double)k * (nq - 1) / (bM - 1) + 0.5) : k;
                    snap[o + bC + sg * k] = bE + bS * jq, mt[o + bC + sg * k] = 1;
                }
                cntB[bQ] += bN;
                continue;
            }
            if (tl > 3 * lim) continue;
            /* the way the run goes along its partner: from its farthest sample there (gaps of two
             * bridged) to J */
            int jf = J;
            for (int k = e - sg, gap = 0; k >= 0 && k < cnt && gap <= 2; k -= sg) {
                if (!mt[o + k]) {
                    gap++;
                    continue;
                }
                if (SB->sub[snap[o + k]] != PL) break;
                jf = snap[o + k], gap = 0;
            }
            int sgP = J > jf ? 1 : J < jf ? -1 : 0, last = J, k = e + sg;
            if (sgP)
                for (int jn = J + sgP; k >= 0 && k < cnt && jn >= SB->s0[PL] && jn < SB->s0[PL] + SB->sn[PL]; k += sg, jn += sgP) {
                    if (pdot(pmul(prot(SA->t[o + k], rot[o + k].x, rot[o + k].y), sg), pmul(SB->t[jn], sgP)) < 0.5) break;
                    snap[o + k] = last = jn, mt[o + k] = 1;
                }
            for (; k >= 0 && k < cnt; k += sg) snap[o + k] = last, mt[o + k] = 1;
        }
    }
    free(cntB), free(lp);
    return 0;
}

/* whether a stroke's sample of S (cls 0 or below) off line sub lies within r of q: another line
 * meets this one there, or passes by */
static int near_other(const sset *S, const int *cls, pt q, int sub, double r) {
    for (int i = 0; i < S->n; i++)
        if (S->sub[i] != sub && cls[i] <= 0 && pd2(S->p[i], q) <= r * r) return 1;
    return 0;
}

/* B's samples that A's lines reach, as the coverage in match_geometry counts them (short gaps
 * along a line bridged), and those in cov (the lids' and cut lines'), into cv */
static void reached_b(const sset *SA, const sset *SB, const unsigned char *cov, const int *snap, const unsigned char *mt, unsigned char *cv) {
    memcpy(cv, cov, (size_t)SB->n);
    for (int i = 0; i < SA->n; i++) {
        if (!mt[i]) continue;
        int j = snap[i], nx = i + 1;
        cv[j] = 1;
        if (nx < SA->n && SA->sub[nx] == SA->sub[i] && mt[nx] && SB->sub[snap[nx]] == SB->sub[j] && SB->per[SB->sub[j]] <= 0) {
            int a = j < snap[nx] ? j : snap[nx], b = j < snap[nx] ? snap[nx] : j;
            if (b - a <= 4) memset(cv + a, 1, (size_t)(b - a + 1));
        }
    }
}

/* the end of a line of A that pairs, paired with B's sample j0 of line s, whose run on s (its
 * samples there from the end in, gaps of two or fewer inside it bridged) can be spread out from
 * its inner partner to B's sample jq (dj: the way from jq to j0): the run on that side of j0,
 * spread at most twice its length, the A end running jq's way too (as the field turns it, within
 * 60 degrees), and no other line within two steps of the end (at a junction the end is another
 * line's to keep). Of those, the one with the most samples on s; its run's innermost sample in
 * *in; -1 if none. Strokes only (no lid's, no cut line's) */
static int stretch_pick(const sset *SA, const sset *SB, const int *clsA, const pt *rot, const unsigned char *lsub, const unsigned char *dropA,
                        double step, const int *snap, const unsigned char *mt, int s, int j0, int jq, int dj, int *in) {
    const double ct = 0.5; /* cos 60 degrees */
    pt bw = pmul(SB->t[j0], -dj); /* B's way out to jq */
    int be = -1, bin = -1, bn = 0;
    for (int i = 0; i < SA->n; i++) {
        if (!mt[i] || snap[i] != j0 || clsA[i] != 0) continue;
        int sa = SA->sub[i], o = SA->s0[sa], cnt = SA->sn[sa], nm = 0;
        if (cnt < 3 || SA->per[sa] > 0 || lsub[sa] || dropA[sa] || (i != o && i != o + cnt - 1)) continue;
        for (int q = o; q < o + cnt; q++) nm += mt[q];
        if (!line_pairs(nm, cnt) || near_other(SA, clsA, SA->p[i], sa, 2 * step)) continue;
        /* the end's run on B's line: n samples, the innermost `k`, m samples from the end to it */
        int d = i == o ? 1 : -1, n = 0, k = i, g = 0;
        for (int q = i; q >= o && q < o + cnt; q += d) {
            if (mt[q] && SB->sub[snap[q]] == s) n++, k = q, g = 0;
            else if (mt[q] || ++g > 2) break;
        }
        int jr = snap[k], m = d * (k - i) + 1;
        if (dj * (jr - j0) < 0 || m < 2 || dj * (jr - jq) + 1 > 2 * m) continue;
        if (pdot(pmul(prot(SA->t[i], rot[i].x, rot[i].y), -d), bw) < ct) continue;
        if (n > bn) bn = n, be = i, bin = k;
    }
    *in = bin;
    return be;
}

/* the run of A's end e (its innermost sample on B's line in) spread evenly from its inner partner
 * out to B's sample jq */
static void stretch_apply(const sset *SA, int e, int in, int jq, int *snap, unsigned char *mt) {
    int d = e == SA->s0[SA->sub[e]] ? 1 : -1, m = d * (in - e) + 1, jr = snap[in];
    for (int p = 0; p < m; p++) {
        int q = in - d * p;
        snap[q] = jr + (int)floor((double)(jq - jr) * p / (m - 1) + 0.5), mt[q] = 1;
    }
}

/* a line of B that goes on past the end of its partner (a lock, a fold or an edge the second key
 * draws longer, a line the tracer took further): the rest, which no line of A reaches, would come
 * in at the middle drawing as a piece of its own beside a line that stops short of it (a rest of
 * fewer than four samples is drawn by nothing, and the line's end would jump out to it at the key).
 * Where an end of a line of A that pairs is paired with the first sample of B's line reached, that
 * end's run (its samples on B's line, gaps of two or fewer inside it bridged) is spread evenly from
 * its inner partner out to the B line's end: the line draws out along itself as the key nears. Only
 * where the rest goes on the line's way (no turn of more than 60 degrees within three samples), the
 * A end runs that way too (as the field turns it, within 60 degrees), the spread stretches the run
 * at most twice, and no other line comes within two steps of the A end, of the first sample reached
 * or of the B line's end: at a junction the end is another line's to keep. The run with the most
 * samples on B's line is taken; strokes only (no lid's, no cut line's; stretch_pick). cov: B's
 * samples the lids and cut lines took. */
static int stretch_ends(const sset *SA, const sset *SB, const int *clsA, const int *clsB, const pt *rot, const unsigned char *lsub,
                        const unsigned char *dropA, const unsigned char *cov, double step, int *snap, unsigned char *mt) {
    const double ct = 0.5; /* cos 60 degrees */
    unsigned char *cv = malloc((size_t)SB->n + 1);
    if (!cv) return -1;
    reached_b(SA, SB, cov, snap, mt, cv);
    for (int s = 0; s < SB->nsub; s++) {
        int q0 = SB->s0[s], q1 = q0 + SB->sn[s] - 1;
        if (SB->sn[s] < 6 || SB->per[s] > 0) continue;
        for (int side = 0; side < 2; side++) {
            /* the rest: from the line's end (jq) to the first sample reached (j0) */
            int jq = side ? q1 : q0, dj = side ? -1 : 1, k = 0, ok = 1;
            while (k < SB->sn[s] && !cv[jq + dj * k]) k++;
            if (!k || k >= SB->sn[s]) continue;
            int j0 = jq + dj * k;
            for (int j = jq; ok && j != j0 + dj; j += dj) ok = clsB[j] == 0;
            for (int j = j0; ok && dj * (j - jq) >= 3; j -= dj) ok = pdot(SB->t[j], SB->t[j - 3 * dj]) >= ct;
            if (!ok || near_other(SB, clsB, SB->p[j0], s, 2 * step) || near_other(SB, clsB, SB->p[jq], s, 2 * step)) continue;
            int in, be = stretch_pick(SA, SB, clsA, rot, lsub, dropA, step, snap, mt, s, j0, jq, dj, &in);
            if (be < 0) continue;
            stretch_apply(SA, be, in, jq, snap, mt);
            /* reached now, for the line's other end */
            for (int j = jq; j != j0; j += dj) cv[j] = 1;
        }
    }
    free(cv);
    return 0;
}

/* a stretch inside a line of B that no line reaches, between two samples that are (a contour the
 * first key draws in dashes and the second whole, a pencil line the tracer broke in one key): it
 * came in at the middle drawing as a piece of its own, in a gap that held still until then. Where
 * it is two samples or more and goes the line's way (no turn of more than 60 degrees within three
 * samples), and the ends of lines of A paired with the samples reached on either side of it can
 * be spread into it (stretch_pick), each end's run is spread out to the stretch's middle, as
 * stretch_ends spreads one out to a line's end: the dashes draw out along the line to meet, the
 * gap closing by its share of the way. Where one side only has such an end, its run is spread over
 * the whole stretch, or to the middle if it may not stretch so far. Open lines of B only, strokes
 * only. cov: B's samples the lids and cut lines took. */
static int stretch_gaps(const sset *SA, const sset *SB, const int *clsA, const int *clsB, const pt *rot, const unsigned char *lsub,
                        const unsigned char *dropA, const unsigned char *cov, double step, int *snap, unsigned char *mt) {
    const double ct = 0.5; /* cos 60 degrees */
    unsigned char *cv = malloc((size_t)SB->n + 1);
    if (!cv) return -1;
    reached_b(SA, SB, cov, snap, mt, cv);
    for (int s = 0; s < SB->nsub; s++) {
        int q0 = SB->s0[s], q1 = q0 + SB->sn[s] - 1;
        if (SB->sn[s] < 6 || SB->per[s] > 0) continue;
        for (int j = q0 + 1; j < q1; j++) {
            if (cv[j] || !cv[j - 1]) continue;
            /* the stretch: ja + 1 to jb - 1, ja and jb reached */
            int ja = j - 1, jb = j;
            while (jb <= q1 && !cv[jb]) jb++;
            if (jb > q1) break; /* it runs to the line's end: stretch_ends' */
            int g = jb - ja - 1, ok = g >= 2;
            j = jb;
            for (int q = ja + 1; ok && q < jb; q++) ok = clsB[q] == 0;
            for (int q = ja + 3; ok && q <= jb; q++) ok = pdot(SB->t[q], SB->t[q - 3]) >= ct;
            if (!ok) continue;
            int jm = ja + (g + 1) / 2, ia, ib, i1;
            int ea = stretch_pick(SA, SB, clsA, rot, lsub, dropA, step, snap, mt, s, ja, jm, -1, &ia);
            int eb = stretch_pick(SA, SB, clsA, rot, lsub, dropA, step, snap, mt, s, jb, jm + 1, 1, &ib);
            if (ea >= 0 && eb >= 0) {
                stretch_apply(SA, ea, ia, jm, snap, mt);
                stretch_apply(SA, eb, ib, jm + 1, snap, mt);
            } else if (ea >= 0) {
                int e1 = stretch_pick(SA, SB, clsA, rot, lsub, dropA, step, snap, mt, s, ja, jb - 1, -1, &i1);
                if (e1 >= 0) stretch_apply(SA, e1, i1, jb - 1, snap, mt);
                else stretch_apply(SA, ea, ia, jm, snap, mt);
            } else if (eb >= 0) {
                int e1 = stretch_pick(SA, SB, clsA, rot, lsub, dropA, step, snap, mt, s, jb, ja + 1, 1, &i1);
                if (e1 >= 0) stretch_apply(SA, e1, i1, ja + 1, snap, mt);
                else stretch_apply(SA, eb, ib, jm + 1, snap, mt);
            }
        }
    }
    free(cv);
    return 0;
}

/* whether a line's run on a stroke of B (its samples a0 to a1, snapped to snap[]) is carried on by
 * its next run, on another (b0 to b1): both strokes are open, with ends within r of each other, and
 * the first run comes to that end and the second goes on away from its own */
static int runs_joined(const sset *SB, const int *snap, int a0, int a1, int b0, int b1, double r) {
    int p = SB->sub[snap[a0]], q = SB->sub[snap[b0]];
    if (p == q || SB->per[p] > 0 || SB->per[q] > 0) return 0;
    int pe[2] = {SB->s0[p], SB->s0[p] + SB->sn[p] - 1}, qe[2] = {SB->s0[q], SB->s0[q] + SB->sn[q] - 1};
    int w1 = snap[a1] - snap[a0], w2 = snap[b1] - snap[b0];
    for (int u = 0; u < 2; u++)
        for (int v = 0; v < 2; v++)
            if (pd2(SB->p[pe[u]], SB->p[qe[v]]) <= r * r && (u ? w1 > 0 : w1 < 0) && (v ? w2 < 0 : w2 > 0)) return 1;
    return 0;
}

/* a run of a line of A (its samples' partners snap[0..cnt-1]) that ended at sample i, the n of them d
 * after another, and ends at sample c now: where on B it comes to there. As far as it did, or to the
 * end of B's line, where fewer than four of its samples lie between (a rest that short is drawn by
 * nothing) and they go on the way the line comes (three samples back, turning 60 degrees at most);
 * else at the partner of c */
static int run_out(const sset *SB, const int *snap, int cnt, int i, int d, int n, int c) {
    int j = snap[i % cnt], q = j, s = SB->sub[j], j0 = snap[c % cnt], e, b;
    for (int k = 1; k < n && q == j; k++) q = snap[(i + d * k + cnt) % cnt];
    if (q == j || SB->sub[q] != s || SB->sub[j0] != s || SB->per[s] > 0) return j0;
    e = q < j ? SB->s0[s] + SB->sn[s] - 1 : SB->s0[s];
    if (abs(e - j) >= 4) e = j;
    b = q < j ? j0 - 3 : j0 + 3;
    b = b < SB->s0[s] ? SB->s0[s] : b >= SB->s0[s] + SB->sn[s] ? SB->s0[s] + SB->sn[s] - 1 : b;
    return abs(e - j0) < 4 && pdot(SB->t[e], SB->t[b]) >= 0.5 ? e : j0;
}

/* a line of A that goes over from one line of B to another, or across a gap in one: two of its
 * samples, next to each other or with others between that pair with nothing, whose partners are a
 * line spacing or more apart. B draws nothing between the two; the line was drawn straight across
 * to the key, and that bridge went at once there. It is drawn whole in the first key's half and
 * as what it turns into from the middle drawing on: the samples where it parts pair with nothing
 * (IB_PART), as many as there are steps in how far apart the two runs' moves take it sideways, but
 * no more than half of either run, and they go by the two moves, blended, so that the line bends
 * over to both. Lids aside, and outlines of filled shapes, which stay whole. */
static void part_runs(const drawing *A, const sset *SA, const sset *SB, const unsigned char *lsub, const unsigned char *dropA, double step,
                      double h, pt *y, int *snap, unsigned char *mt) {
    for (int s = 0; s < SA->nsub; s++) {
        int cnt = SA->sn[s], o = SA->s0[s], per = SA->per[s] > 0, k = 0, nm = 0;
        if (cnt < 2 || lsub[s] || dropA[s] || (per && A->sh[A->sp[s].shape].fill)) continue;
        for (int i = 0; i < cnt; i++) nm += mt[o + i];
        while (k < cnt && !mt[o + k]) k++;
        for (int k0 = k, n; k < (per ? k0 + cnt : cnt); k = n) {
            for (n = k + 1; n < (per ? k + cnt : cnt) && !mt[o + n % cnt]; n++) {}
            if (n >= (per ? k + cnt : cnt)) break;
            if (pd2(SB->p[snap[o + k % cnt]], SB->p[snap[o + n % cnt]]) < h * h) continue;
            /* the two runs, and how many samples of each go */
            int ka = o + k % cnt, na = o + n % cnt, ra = 1, rb = 1, m, a, b;
            pt dm = psub(psub(SB->p[snap[na]], SA->p[na]), psub(SB->p[snap[ka]], SA->p[ka]));
            m = (int)ceil(0.5 * (fmax(fabs(pcross(SA->t[ka], dm)), fabs(pcross(SA->t[na], dm))) / step - (n - k - 1)));
            while (ra < cnt && (per || k - ra >= 0) && mt[o + (k - ra + cnt) % cnt]) ra++;
            while (rb < cnt && (per || n + rb < cnt) && mt[o + (n + rb) % cnt]) rb++;
            if (m < 0) m = 0;
            a = m < ra / 2 ? m : ra / 2, b = m < rb / 2 ? m : rb / 2;
            if (!line_pairs(nm - a - b, cnt)) a = a > 0, b = b > 0;
            if (n == k + 1 && !a && !b) { /* one at least, of the longer run */
                if (ra < 2 && rb < 2) continue;
                a = ra >= rb, b = !a;
            }
            int i0 = k - a, i1 = n + b, c0 = o + (i0 + cnt) % cnt, c1 = o + i1 % cnt;
            int e0 = run_out(SB, snap + o, cnt, k, -1, ra, i0 + cnt), e1 = run_out(SB, snap + o, cnt, n, 1, rb, i1);
            snap[c0] = e0, snap[c1] = e1;
            pt d0 = psub(SB->p[snap[c0]], SA->p[c0]), d1 = psub(SB->p[snap[c1]], SA->p[c1]);
            for (int i = i0 + 1; i < i1; i++) {
                int c = o + (i + cnt) % cnt;
                double w = (double)(i - i0) / (i1 - i0);
                nm -= mt[c], mt[c] = 0, snap[c] = IB_PART;
                y[c] = padd(SA->p[c], plerp(d0, d1, w * w * (3 - 2 * w)));
            }
            n = i1;
        }
    }
}

static int tones_under_lines(const drawing *d);

/* ---------------------------------------------------------------- the solids of keys in ink */

/* a solid or a colour area of a key in ink */
typedef struct {
    int shape, n, nr;   /* its key's shape; its outline's points, in so many rings */
    int *r0;            /* where each ring starts, and the end */
    pt *p;              /* the points in the key */
    unsigned char *pin; /* its corners */
    int *anc;           /* the vertices of the motion round each point, and their weights */
    double *aw;
    double dc[3];       /* what its colour changes by to be the other key's there */
    simil sim;          /* how it lies in the drawing at hand, from how it lies in its key */
    /* a colour area: which of its key's lines a point lies on (rails_build; -1: none) and the segment of that (from its
     * sample tj), how far along it, and where the point is from there, along and across the line */
    int *tk, *tj;
    double *tu, *ta, *tn;
    signed char *ly;    /* and the move much of the drawing shares that a point off the lines goes with, or -1 (skins_layers) */
    /* a solid: where each point is in the other key, and what it is: 0 this key's alone, 1 both keys',
     * 2 this key's, drawn in to its foot in the other, 3 the other's, drawn out from its foot in this */
    pt *o;
    unsigned char *f;
    int *oan;
    double *oaw;
    int rim;            /* its first outline among the lines (rims_build) */
} skin;

/* the solids of the two keys */
typedef struct {
    skin *s[2];
    int n[2];
} solids;

static void skin_free(skin *z) {
    free(z->r0), free(z->p), free(z->pin), free(z->tk), free(z->tj), free(z->tu), free(z->ta), free(z->tn), free(z->anc), free(z->aw), free(z->ly);
    free(z->o), free(z->f), free(z->oan), free(z->oaw);
    memset(z, 0, sizeof *z);
}

static void solids_free(solids *S) {
    for (int key = 0; key < 2; key++) {
        for (int i = 0; i < S->n[key]; i++) skin_free(&S->s[key][i]);
        free(S->s[key]);
    }
    memset(S, 0, sizeof *S);
}

/* a skin's outline: its shape's subpaths, their points a sample spacing apart or less, corners kept */
static int skin_outline(const drawing *d, double step, skin *z) {
    int tot = 0, nr = 0;
    for (int r = d->sp0[z->shape]; r < d->sp0[z->shape + 1]; r++) {
        const subp *q = &d->sp[r];
        tot += (int)(q->len / step) + q->nseg + 4, nr++;
    }
    z->r0 = malloc(sizeof(int) * (size_t)(nr + 1)), z->p = malloc(sizeof(pt) * (size_t)(tot + 1)), z->pin = calloc((size_t)tot + 1, 1);
    if (!z->r0 || !z->p || !z->pin) return -1;
    z->r0[0] = 0;
    for (int r = d->sp0[z->shape]; r < d->sp0[z->shape + 1]; r++) {
        const subp *q = &d->sp[r];
        int n0 = z->n;
        for (int s = 0; s < q->nseg; s++) {
            int a = q->seg[s], b = q->seg[s + 1], prev = a > 0 ? a - 1 : q->n - 2;
            double l = 0;
            if (b <= a) continue;
            for (int i = a + 1; i <= b; i++) l += plen(psub(q->p[i], q->p[i - 1]));
            int k = (int)ceil(l / step);
            if (k < 1) k = 1;
            if (prev >= 0 && prev < q->n) { /* a corner: it turns by more than 30 degrees where two pieces meet */
                pt in = pnorm(psub(q->p[a], q->p[prev])), out = pnorm(psub(q->p[a + 1], q->p[a]));
                z->pin[z->n] = pdot(in, out) < 0.866;
            }
            /* k even steps along the piece, its end left to the next */
            double at = 0;
            int j = a;
            for (int i = 0; i < k; i++) {
                double want = l * i / k, sl = plen(psub(q->p[j + 1], q->p[j]));
                while (j < b - 1 && at + sl < want) at += sl, j++, sl = plen(psub(q->p[j + 1], q->p[j]));
                z->p[z->n++] = plerp(q->p[j], q->p[j + 1], sl > 0 ? clampd((want - at) / sl, 0, 1) : 0);
            }
        }
        if (z->n - n0 < 3) z->n = n0; /* (nothing to fill) */
        else z->r0[++z->nr] = z->n;
    }
    return 0;
}

/* a solid's outlines all walked with the ink on one side: an outer one round one way, a hole's the other */
static void skin_orient(skin *z) {
    for (int r = 0; r < z->nr; r++) {
        int a = z->r0[r], n = z->r0[r + 1] - a, in = 0;
        double ar = 0;
        for (int i = 0; i < n; i++) ar += pcross(z->p[a + i], z->p[a + (i + 1) % n]);
        pt q = z->p[a];
        for (int e = 0; e < z->nr; e++) {
            if (e == r) continue;
            int b = z->r0[e], m = z->r0[e + 1] - b;
            for (int i = 0; i < m; i++) {
                pt u = z->p[b + i], v = z->p[b + (i + 1) % m];
                if ((u.y > q.y) != (v.y > q.y) && q.x < u.x + (q.y - u.y) / (v.y - u.y) * (v.x - u.x)) in ^= 1;
            }
        }
        if ((ar > 0) == !in) continue;
        for (int i = 1; 2 * i < n; i++) { /* the other way round, from the same point */
            pt t = z->p[a + i];
            unsigned char c = z->pin[a + i];
            z->p[a + i] = z->p[a + n - i], z->pin[a + i] = z->pin[a + n - i];
            z->p[a + n - i] = t, z->pin[a + n - i] = c;
        }
    }
}

/* how a solid's outline runs at a point of it: close by, over a wider stretch, and how much it turns
 * there (-1 .. 1, a share of half a turn: a tip one way, a notch the other) */
typedef struct {
    pt y, t1, t2; /* y: where it is in the second key's drawing, as far as the registration knows */
    double turn;
    int ring;     /* its outline, among all of its key */
} rimpt;

/* the outline's point s along it from its first (at: the lengths to its points, L its own) */
static pt rim_at(const pt *p, const double *at, int n, double L, double s) {
    while (s < 0) s += L;
    while (s >= L) s -= L;
    int lo = 0, hi = n - 1;
    while (lo < hi) {
        int m = (lo + hi + 1) / 2;
        if (at[m] <= s) lo = m;
        else hi = m - 1;
    }
    double e = (lo + 1 < n ? at[lo + 1] : L) - at[lo];
    return plerp(p[lo], p[(lo + 1) % n], e > 0 ? (s - at[lo]) / e : 0);
}

/* what tells two places on two outlines apart, in the measure of a match: how far they are, which way
 * the outlines run there, how they turn */
static double rim_cost(const rimpt *a, const rimpt *b, double i2) {
    double dt = a->turn - b->turn;
    return pd2(a->y, b->y) * i2 + 0.25 * (2 - pdot(a->t1, b->t1) - pdot(a->t2, b->t2)) + 0.5 * dt * dt;
}

/* the outlines of a key's solids, end to end: where each starts, and each point's run of the outline */
typedef struct {
    int nr, n;
    int *r0, *of; /* where each outline starts, and which solid it is of */
    pt *p;
    rimpt *f;
    int *to;      /* each point's partner in the other key's, or -1 */
    int *al;      /* and which pairing of two outlines it is by */
    unsigned char *pin;
} rims;

static void rims_free(rims *R) {
    free(R->r0), free(R->of), free(R->p), free(R->f), free(R->to), free(R->al), free(R->pin);
}

static int rims_take(rims *R, const skin *s, int ns, double step) {
    memset(R, 0, sizeof *R);
    for (int i = 0; i < ns; i++) R->nr += s[i].nr, R->n += s[i].n;
    size_t n = (size_t)R->n + 1;
    R->r0 = malloc(sizeof(int) * (size_t)(R->nr + 1)), R->of = malloc(sizeof(int) * (size_t)(R->nr + 1));
    R->p = malloc(sizeof(pt) * n), R->f = malloc(sizeof(rimpt) * n), R->to = malloc(sizeof(int) * n), R->al = malloc(sizeof(int) * n), R->pin = malloc(n);
    double *at = malloc(sizeof(double) * n);
    if (!R->r0 || !R->of || !R->p || !R->f || !R->to || !R->al || !R->pin || !at) {
        free(at);
        return -1;
    }
    int o = 0, k = 0;
    for (int i = 0; i < ns; i++)
        for (int r = 0; r < s[i].nr; r++, k++) {
            int a = s[i].r0[r], m = s[i].r0[r + 1] - a;
            const pt *p = s[i].p + a;
            double L = 0;
            for (int j = 0; j < m; j++) at[j] = L, L += plen(psub(p[(j + 1) % m], p[j]));
            R->r0[k] = o, R->of[k] = i;
            for (int j = 0; j < m; j++) {
                rimpt *f = &R->f[o + j];
                double d1 = fmin(1.5 * step, 0.2 * L), d2 = fmin(5 * step, 0.2 * L), d3 = fmin(6 * step, 0.2 * L);
                R->p[o + j] = f->y = p[j], R->to[o + j] = R->al[o + j] = -1, R->pin[o + j] = s[i].pin[a + j], f->ring = k;
                f->t1 = pnorm(psub(rim_at(p, at, m, L, at[j] + d1), rim_at(p, at, m, L, at[j] - d1)));
                f->t2 = pnorm(psub(rim_at(p, at, m, L, at[j] + d2), rim_at(p, at, m, L, at[j] - d2)));
                pt u = pnorm(psub(p[j], rim_at(p, at, m, L, at[j] - d3))), v = pnorm(psub(rim_at(p, at, m, L, at[j] + d3), p[j]));
                /* the turn from u to v: its sine's half-angle form, no arc functions needed */
                double c = pdot(u, v), h = sqrt(fmax(0, 0.5 * (1 - c)));
                f->turn = pcross(u, v) < 0 ? -h : h;
            }
            o += m;
        }
    R->r0[k] = o;
    free(at);
    return 0;
}

typedef struct {
    double s;
    int i, j;
} rimseed;

static int cmp_rimseed(const void *x, const void *y) {
    const rimseed *a = x, *b = y;
    return a->s > b->s ? -1 : a->s < b->s ? 1 : a->i != b->i ? a->i - b->i : a->j - b->j;
}

/* what a match is worth, and what leaving a point out costs */
static const double RIM_GOOD = 0.6, RIM_SKIP = 0.3;

/* the best way round two outlines at once, from the pair of points (i0, j0) back to it: every point of
 * each is paired with one of the other, in order, or left out. Pairs not yet taken are taken; returns
 * how many (0 when they do not amount to a match), or -1 when out of memory. */
static int rims_align(rims *A, rims *B, int i0, int j0, double i2, int id) {
    int ra = A->f[i0].ring, rb = B->f[j0].ring, a0 = A->r0[ra], n = A->r0[ra + 1] - a0, b0 = B->r0[rb], m = B->r0[rb + 1] - b0;
    double *S = malloc(sizeof(double) * 2 * (size_t)(m + 1));
    unsigned char *D = malloc((size_t)(n + 1) * (size_t)(m + 1));
    int *pi = malloc(sizeof(int) * (size_t)(n + 1)), *pj = malloc(sizeof(int) * (size_t)(n + 1)), np = -1, got = 0;
    if (!S || !D || !pi || !pj) goto done;
    double *S0 = S, *S1 = S + m + 1;
    S0[0] = 0, D[0] = 0;
    for (int j = 1; j <= m; j++) S0[j] = S0[j - 1] - RIM_SKIP, D[j] = 2;
    for (int i = 1; i <= n; i++) {
        const int ai = a0 + (i0 - a0 + i) % n;
        unsigned char *Di = D + (size_t)i * (size_t)(m + 1);
        S1[0] = S0[0] - RIM_SKIP, Di[0] = 1;
        for (int j = 1; j <= m; j++) {
            const int bj = b0 + (j0 - b0 + j) % m;
            double up = S0[j] - RIM_SKIP, lf = S1[j - 1] - RIM_SKIP, best = up;
            unsigned char d = 1;
            if (lf > best) best = lf, d = 2;
            if (A->to[ai] < 0 && B->to[bj] < 0) {
                double v = S0[j - 1] + RIM_GOOD - rim_cost(&A->f[ai], &B->f[bj], i2);
                if (v >= best) best = v, d = 0;
            }
            S1[j] = best, Di[j] = d;
        }
        double *t = S0;
        S0 = S1, S1 = t;
    }
    np = 0;
    for (int i = n, j = m; i > 0 || j > 0;) {
        unsigned char d = D[(size_t)i * (size_t)(m + 1) + (size_t)j];
        if (d == 0) pi[np] = a0 + (i0 - a0 + i) % n, pj[np] = b0 + (j0 - b0 + j) % m, np++, i--, j--;
        else if (d == 1) i--;
        else j--;
    }
    /* the pairs that are one place, not merely the next best */
    for (int k = 0; k < np; k++) got += rim_cost(&A->f[pi[k]], &B->f[pj[k]], i2) < 2 * RIM_GOOD;
    if (got < 8 && 2 * got < (n < m ? n : m)) got = 0;
    for (int k = 0; k < np && got; k++)
        if (rim_cost(&A->f[pi[k]], &B->f[pj[k]], i2) < 2 * RIM_GOOD) A->to[pi[k]] = pj[k], B->to[pj[k]] = pi[k], A->al[pi[k]] = B->al[pj[k]] = id;
done:
    free(S), free(D), free(pi), free(pj);
    return np < 0 ? -1 : got;
}

/* the outlines of the two keys' solids paired: from the places that go together best, outline by outline */
static int rims_pair(rims *A, rims *B, double reach) {
    grid g;
    memset(&g, 0, sizeof g);
    pt *bp = malloc(sizeof(pt) * (size_t)(B->n + 1));
    rimseed *sd = malloc(sizeof(rimseed) * (size_t)(A->n + 1));
    int *done_ = calloc((size_t)A->nr * (size_t)B->nr + 1, sizeof(int)), ns = 0, rc = -1, id = 0;
    double i2 = 1 / (reach * reach);
    if (!bp || !sd || !done_) goto done;
    for (int j = 0; j < B->n; j++) bp[j] = B->f[j].y;
    if (B->n && grid_build(&g, bp, B->n, reach)) goto done;
    for (int i = 0; i < A->n && B->n; i++) {
        const rimpt *a = &A->f[i];
        int a0 = A->r0[a->ring], n = A->r0[a->ring + 1] - a0;
        int cx = grid_cell(&g, a->y.x, g.x0, g.gw), cy = grid_cell(&g, a->y.y, g.y0, g.gh);
        rimseed b = {-1e300, i, -1};
        for (int yy = cy - 1; yy <= cy + 1; yy++)
            for (int xx = cx - 1; xx <= cx + 1; xx++) {
                if (xx < 0 || yy < 0 || xx >= g.gw || yy >= g.gh) continue;
                for (int k = g.start[yy * g.gw + xx]; k < g.start[yy * g.gw + xx + 1]; k++) {
                    int j = g.idx[k], b0 = B->r0[B->f[j].ring], m = B->r0[B->f[j].ring + 1] - b0;
                    if (pd2(a->y, bp[j]) > reach * reach || pdot(a->t1, B->f[j].t1) < 0.5) continue;
                    int w = (n < m ? n : m) / 2 - 1, c = 0;
                    if (w > 8) w = 8;
                    double sum = 0;
                    for (int d = -w; d <= w; d++, c++)
                        sum += rim_cost(&A->f[a0 + (i - a0 + d + n) % n], &B->f[b0 + (j - b0 + d + m) % m], i2);
                    double v = c > 0 ? -sum / c : -1e300;
                    if (v > b.s || (v == b.s && j < b.j)) b.s = v, b.j = j;
                }
            }
        if (b.j >= 0 && -b.s < 0.5 * RIM_GOOD) sd[ns++] = b;
    }
    qsort(sd, (size_t)ns, sizeof(rimseed), cmp_rimseed);
    for (int k = 0; k < ns; k++) {
        int i = sd[k].i, j = sd[k].j, *d = &done_[A->f[i].ring * B->nr + B->f[j].ring];
        if (*d || A->to[i] >= 0 || B->to[j] >= 0) continue;
        *d = 1;
        if (rims_align(A, B, i, j, i2, ++id) < 0) goto done;
    }
    rc = 0;
done:
    grid_free(&g);
    free(bp), free(sd), free(done_);
    return rc;
}

/* how far the points of an outline from i to j (n of them, r0 on) stand off the line between those two */
static double rim_reach(const pt *p, int r0, int n, int i, int j) {
    pt a = p[r0 + i], e = psub(p[r0 + j], a);
    double l2 = pdot(e, e), best = 0;
    for (int k = (i + 1) % n; k != j; k = (k + 1) % n) {
        pt v = psub(p[r0 + k], a);
        double t = l2 > 0 ? clampd(pdot(v, e) / l2, 0, 1) : 0, d = pd2(v, pmul(e, t));
        if (d > best) best = d;
    }
    return sqrt(best);
}

/* the points of an outline from i to j (m of them between), how far along that each is: 0 at i, 1 at j */
static void rim_shares(const pt *p, int r0, int n, int i, int m, double *s) {
    double l = 0;
    for (int e = 1; e <= m + 1; e++) l += plen(psub(p[r0 + (i + e) % n], p[r0 + (i + e - 1) % n])), s[e] = l;
    for (int e = 1; e <= m; e++) s[e] = l > 0 ? s[e] / l : (double)e / (m + 1);
    s[0] = 0, s[m + 1] = 1;
}

/* the place at a share t of the way from i to j, k the point it was past last */
static pt rim_share_at(const pt *p, int r0, int n, int i, int m, const double *s, double t, int *k) {
    while (*k < m && s[*k + 1] <= t) ++*k;
    double d = s[*k + 1] - s[*k];
    return plerp(p[r0 + (i + *k) % n], p[r0 + (i + *k + 1) % n], d > 0 ? clampd((t - s[*k]) / d, 0, 1) : 0);
}

/* a point of a solid's outline put down for its key: in it, in the other */
static void rim_put(skin *z, pt p, pt o, int f, int pin) {
    z->p[z->n] = p, z->o[z->n] = o, z->f[z->n] = (unsigned char)f, z->pin[z->n++] = (unsigned char)pin;
}

/* a key's solids' outlines with what the other key has for each point (A: this key, B: the other). Between
 * two points paired one after the other in one pairing, a run only this key has is drawn in to its foot, one
 * only the other has out from its own, and one into the other where both have one, when they stand off their
 * feet by no more than far; a longer one is its key's alone. swap: B is the first key (where two points are
 * as far along, the first key's comes first in both). */
static int rims_lay(skin *s, int ns, const rims *A, const rims *B, double far, int swap) {
    int k = 0;
    for (int i = 0; i < ns; i++) {
        skin *z = &s[i], w;
        memset(&w, 0, sizeof w);
        size_t cap = (size_t)z->n + (size_t)B->n + 1;
        w.r0 = malloc(sizeof(int) * (size_t)(z->nr + 1)), w.p = malloc(sizeof(pt) * cap), w.o = malloc(sizeof(pt) * cap), w.f = malloc(cap), w.pin = malloc(cap);
        double *sa = malloc(sizeof(double) * (size_t)(A->n + B->n + 4)), *sb = sa ? sa + A->n + 2 : NULL;
        if (!w.r0 || !w.p || !w.o || !w.f || !w.pin || !sa) {
            skin_free(&w), free(sa);
            return -1;
        }
        w.r0[0] = 0;
        for (int r = 0; r < z->nr; r++, k++) {
            int a0 = A->r0[k], n = A->r0[k + 1] - a0, st = 0;
            while (st < n && A->to[a0 + st] < 0) st++;
            for (int c = 0; c < n;) {
                int x = (st + c) % n, j = st < n ? A->to[a0 + x] : -1;
                if (j < 0) { /* (an outline with no partner at all) */
                    rim_put(&w, A->p[a0 + x], A->p[a0 + x], 0, A->pin[a0 + x]);
                    c++;
                    continue;
                }
                rim_put(&w, A->p[a0 + x], B->p[j], 1, A->pin[a0 + x] | B->pin[j]);
                int d = 1;
                while (d < n && A->to[a0 + (x + d) % n] < 0) d++;
                int y = (x + d) % n, j2 = A->to[a0 + y], rb = B->f[j].ring, b0 = B->r0[rb], m = B->r0[rb + 1] - b0;
                int whole = A->al[a0 + y] == A->al[a0 + x] && d <= n, nb = 0; /* one pairing goes on past it */
                if (whole) {
                    nb = ((j2 - j) % m + m) % m;
                    if (!nb && d == n) nb = m;
                    for (int e = 1; e < nb && whole; e++) whole = B->to[b0 + (j - b0 + e) % m] < 0;
                    nb--;
                }
                int na = d - 1, ina = whole && na && rim_reach(A->p, a0, n, x, y) <= far, inb = whole && nb > 0 && rim_reach(B->p, b0, m, j - b0, j2 - b0) <= far;
                pt pa = A->p[a0 + x], pa2 = A->p[a0 + y], pb = B->p[j], pb2 = B->p[j2];
                if (ina && inb) { /* one run into the other */
                    int e = 1, g = 1, ka = 0, kb = 0;
                    rim_shares(A->p, a0, n, x, na, sa), rim_shares(B->p, b0, m, j - b0, nb, sb);
                    while (e <= na || g <= nb) {
                        int own = g > nb || (e <= na && (sa[e] < sb[g] || (sa[e] == sb[g] && !swap)));
                        if (own) {
                            int q = a0 + (x + e) % n;
                            rim_put(&w, A->p[q], rim_share_at(B->p, b0, m, j - b0, nb, sb, sa[e], &kb), 2, A->pin[q]), e++;
                        } else {
                            int q = b0 + (j - b0 + g) % m;
                            rim_put(&w, rim_share_at(A->p, a0, n, x, na, sa, sb[g], &ka), B->p[q], 3, B->pin[q]), g++;
                        }
                    }
                } else {
                    for (int e = 1; e <= na; e++) {
                        int q = a0 + (x + e) % n;
                        rim_put(&w, A->p[q], ina ? plerp(pb, pb2, (double)e / (na + 1)) : A->p[q], ina ? 2 : 0, A->pin[q]);
                    }
                    for (int e = 1; e <= nb && inb; e++) { /* (after a longer run of this key's: from its far end) */
                        int q = b0 + (j - b0 + e) % m;
                        rim_put(&w, na ? pa2 : plerp(pa, pa2, (double)e / (nb + 1)), B->p[q], 3, B->pin[q]);
                    }
                }
                c += d;
            }
            w.r0[++w.nr] = w.n;
        }
        w.shape = z->shape;
        skin_free(z), free(sa);
        *z = w;
    }
    return 0;
}

/* the pairs of solids' outlines say how things move, as lines do: each stretch both keys have (nothing
 * left out for longer than three points) as a line, not drawn */
static int rims_tracks(const rims *A, const rims *B, const solids *S, double step, double h, trackv *tv) {
    pt *pa = malloc(sizeof(pt) * (size_t)(A->n + 2)), *pb = malloc(sizeof(pt) * (size_t)(A->n + 2));
    double *at = malloc(sizeof(double) * (size_t)(A->n + 2));
    int rc = -1;
    if (!pa || !pb || !at) goto done;
    for (int k = 0; k < A->nr; k++) {
        int a0 = A->r0[k], n = A->r0[k + 1] - a0, st = -1;
        /* from after a longer gap, or a change of pairing; none: it is closed */
        for (int i = 0; i < n && st < 0; i++) {
            int d = 1;
            if (A->to[a0 + i] < 0) continue;
            while (d < n && A->to[a0 + (i + d) % n] < 0) d++;
            int y = a0 + (i + d) % n, j = A->to[a0 + i], b0 = B->r0[B->f[j].ring], m = B->r0[B->f[j].ring + 1] - b0;
            if (d > 4 || A->al[y] != A->al[a0 + i] || ((A->to[y] - j) % m + m) % m > 4) st = (i + d) % n;
        }
        int any = 0, closed = st < 0;
        for (int i = 0; i < n && !any; i++) any = A->to[a0 + i] >= 0;
        if (!any) continue;
        if (closed) st = 0;
        while (A->to[a0 + st] < 0) st = (st + 1) % n;
        for (int c = 0; c < n;) {
            int m = 0, with = B->of[B->f[A->to[a0 + (st + c) % n]].ring];
            double L = 0;
            for (;;) { /* a stretch: its paired points */
                int x = a0 + (st + c) % n, d = 1;
                pa[m] = A->p[x], pb[m] = B->p[A->to[x]];
                if (m) L += 0.5 * (plen(psub(pa[m], pa[m - 1])) + plen(psub(pb[m], pb[m - 1])));
                at[m++] = L;
                while (d < n && A->to[a0 + (st + c + d) % n] < 0) d++;
                int y = a0 + (st + c + d) % n, j = A->to[x], b0 = B->r0[B->f[j].ring], mb = B->r0[B->f[j].ring + 1] - b0;
                int on = c + d < n && d <= 4 && A->al[y] == A->al[x] && ((A->to[y] - j) % mb + mb) % mb <= 4;
                c += d;
                if (!on) break;
            }
            if (closed) L += 0.5 * (plen(psub(pa[0], pa[m - 1])) + plen(psub(pb[0], pb[m - 1]))), pa[m] = pa[0], pb[m] = pb[0], at[m++] = L;
            if (m < 3 || L < (closed ? 4 * step : h)) continue;
            int ns = (int)ceil(L / step) + (closed ? 0 : 1);
            track *t = tv_add(tv);
            if (!t || track_alloc(t, ns)) goto done;
            t->kind = TK_PAIR, t->hide = 1, t->closed = closed, t->sa = S->s[0][A->of[k]].shape, t->sb = S->s[1][with].shape;
            t->h0 = 0, t->t0 = ns - 1;
            for (int i = 0, q = 0; i < ns; i++) {
                double s = L * i / (closed ? ns : ns - 1);
                while (q + 2 < m && at[q + 1] <= s) q++;
                double f = at[q + 1] > at[q] ? clampd((s - at[q]) / (at[q + 1] - at[q]), 0, 1) : 0;
                t->pa[i] = plerp(pa[q], pa[q + 1], f), t->pb[i] = plerp(pb[q], pb[q + 1], f);
            }
        }
    }
    rc = 0;
done:
    free(pa), free(pb), free(at);
    return rc;
}

/* the solids of two keys in ink, and what each has of the other's (rims_lay); their pairs go to tv.
 * fp: points of the first key's solids (fs: of which shape), and where the registration has them (fy)
 * and turns them (fr) */
static int solids_match(const drawing *A, const drawing *B, const pt *fp, const pt *fy, const pt *fr, const int *fs, int nf, double step, double h, double reach,
                        solids *S, trackv *tv) {
    rims R[2];
    grid g;
    int rc = -1;
    memset(R, 0, sizeof R), memset(&g, 0, sizeof g);
    for (int key = 0; key < 2; key++) {
        const drawing *d = key ? B : A;
        if (!(S->s[key] = calloc((size_t)d->nsh + 1, sizeof(skin)))) goto done;
        for (int i = 0; i < d->nsh; i++) {
            if (d->kind[i] != K_SOLID) continue;
            skin *z = &S->s[key][S->n[key]++];
            z->shape = i;
            if (skin_outline(d, step, z)) goto done;
            skin_orient(z);
        }
        if (rims_take(&R[key], S->s[key], S->n[key], step)) goto done;
    }
    if (nf && grid_build(&g, fp, nf, 4 * step)) goto done;
    for (int i = 0; i < R[0].n && nf; i++) {
        rimpt *f = &R[0].f[i];
        int k = grid_nn(&g, fp, NULL, fs, S->s[0][R[0].of[f->ring]].shape, f->y, P(0, 0), A->diag, 0);
        if (k < 0) continue;
        f->y = padd(fy[k], prot(psub(f->y, fp[k]), fr[k].x, fr[k].y)), f->t1 = prot(f->t1, fr[k].x, fr[k].y), f->t2 = prot(f->t2, fr[k].x, fr[k].y);
    }
    if (rims_pair(&R[0], &R[1], reach) || rims_tracks(&R[0], &R[1], S, step, h, tv)) goto done;
    if (rims_lay(S->s[0], S->n[0], &R[0], &R[1], 2 * h, 0) || rims_lay(S->s[1], S->n[1], &R[1], &R[0], 2 * h, 1)) goto done;
    rc = 0;
done:
    rims_free(&R[0]), rims_free(&R[1]), grid_free(&g);
    return rc;
}

static int fill_shape(int *m, int w, int h, double x0, double y0, double cs, pt *const *ring, const int *rn, int nr, int evenodd, int val);
static void fill_at(const b1u_svg_shape *s, pt q, double *c);
static double width_near(const drawing *d, int sh, pt q);

/* what a key in ink has where: the shape on top in each cell (of half a sample spacing), its lines left
 * out, plus one; 0 where there is only the paper */
typedef struct {
    const drawing *d;
    int *m, w, h;
    double x0, y0, cs, step;
} ground;

static int ground_build(ground *G, const drawing *d, double step) {
    const float *v = d->info.viewbox;
    int most = 0, rc = -1;
    G->d = d, G->cs = 0.5 * step, G->step = step, G->x0 = v[0], G->y0 = v[1];
    G->w = (int)ceil(v[2] / G->cs - 0.5), G->h = (int)ceil(v[3] / G->cs - 0.5); /* (every cell's middle is on the drawing: past its edge is only paper, that would join all it runs along) */
    if (G->w < 1) G->w = 1;
    if (G->h < 1) G->h = 1;
    for (int s = 0; s < d->nsh; s++) most = d->sp0[s + 1] - d->sp0[s] > most ? d->sp0[s + 1] - d->sp0[s] : most;
    int *rn = malloc(sizeof(int) * (size_t)(most + 1));
    pt **ring = malloc(sizeof(pt *) * (size_t)(most + 1));
    G->m = calloc((size_t)G->w * G->h + 1, sizeof(int));
    if (!G->m || !rn || !ring) goto done;
    for (int s = 0; s < d->nsh; s++) {
        int nr = 0;
        if (s == d->bg || d->kind[s] == K_LINE) continue;
        for (int r = d->sp0[s]; r < d->sp0[s + 1]; r++)
            if (d->sp[r].n > 2) ring[nr] = d->sp[r].p, rn[nr++] = d->sp[r].n;
        if (nr && fill_shape(G->m, G->w, G->h, G->x0, G->y0, G->cs, ring, rn, nr, d->sh[s].evenodd, s + 1)) goto done;
    }
    rc = 0;
done:
    free(rn), free(ring);
    return rc;
}

/* what is at q: 1 a colour (in o: how light, how blue, how red, up to 255), 2 a solid, 0 nothing (off the
 * drawing) */
static int ground_at(const ground *G, pt q, float *o) {
    double fx = floor((q.x - G->x0) / G->cs), fy = floor((q.y - G->y0) / G->cs), c[4];
    o[0] = o[1] = o[2] = 0;
    if (!(fx >= 0 && fy >= 0 && fx < G->w && fy < G->h)) return 0;
    int at = G->m[(size_t)fy * G->w + (size_t)fx] - 1;
    if (at < 0) at = G->d->bg;
    if (at < 0) return 0;
    if (at != G->d->bg && G->d->kind[at] == K_SOLID) return 2;
    fill_at(&G->d->sh[at], q, c);
    double l = 0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2];
    o[0] = (float)(255 * l), o[1] = (float)(255 * 0.5 * (c[2] - l)), o[2] = (float)(255 * 0.7 * (c[0] - l));
    return 1;
}

/* and on the two sides of a line of shape s where it is at p, running t: just off its own ink, on the
 * left (o[0..2], known[0]) and on the right */
static void ground_sides(const ground *G, int s, pt p, pt t, float *o, unsigned char *known) {
    double off = 1.2 * G->step + (G->d->kind[s] == K_LINE ? 0.5 * width_near(G->d, s, p) : 0);
    for (int e = 0; e < 2; e++) known[e] = (unsigned char)ground_at(G, padd(p, pmul(P(-t.y, t.x), e ? -off : off)), o + 3 * e);
}

/* the group of a key a shape is in, as the tracer names it (an in-between puts some of them under or behind the others) */
static const char *layer_of(const b1u_svg_shape *s) { return s->layer + layer_at(s->layer); }

enum { FEW = 15, FEW_R = 10 }; /* how many colours are told apart (few_colours), and how near one is to be the same */

/* The parts the lines of a key in ink cut it into, as the one who paints it sees them: an arm, a hand, a door, the sky. A
 * piece is the cells of its ground that show one shape and hang together with no line between. Two are of one part where a
 * third of their border, or more, has no line on it (light and shade, the bands of a sky), those with the most of it open
 * first, and what is joined counts as one from then on: so what meets through a gap in an outline does not join, nor does a
 * scrap of colour in the gap join them. The edge of a solid is as good as a line, but to what is drawn on it. And where two
 * colours far apart meet with none, though they mostly do over one in the two keys, a line is left out (meets_two). */
typedef struct {
    int *of, w, h, n;    /* each cell's part (the cells of the ground), -1 where a line runs; how many parts there are */
    int *by;             /* the shape of the line that runs there, + 1 */
    int *size;           /* how many cells each has */
    unsigned char *thin; /* and whether it is nowhere wider than four sample spacings, from line to line: a gap the film has no
                          * true colour of */
    int *in;             /* per shape of the key, the part most of it shows in (-1: it does not show), */
    int *s0, *sp, *sn;   /* and the parts it shows in at all (sp, from s0[shape] to s0[shape + 1]), each with how many cells */
    double x0, y0, cs;
} parts;

static void parts_free(parts *pp) { free(pp->of), free(pp->by), free(pp->in), free(pp->size), free(pp->thin), free(pp->s0), free(pp->sp), free(pp->sn); }

static int parts_root(int *up, int i) {
    while (up[i] != i) up[i] = up[up[i]], i = up[i];
    return i;
}

/* how much two pieces have to do with one another: the cells of their border, those of them with no line on it, and those with none
 * where it looks as if one was left out (meets_two), or cannot be seen (meets_dark) */
typedef struct {
    int a, b, n, open, two;
} meet;

static int cmp_meet(const void *x, const void *y) {
    const meet *p = x, *q = y;
    return p->a != q->a ? (p->a < q->a ? -1 : 1) : p->b != q->b ? (p->b < q->b ? -1 : 1) : 0;
}

/* the same two pieces' borders taken together. Returns how many are left */
static int meets_sum(meet *m, int n) {
    int k = 0;
    if (n) qsort(m, (size_t)n, sizeof(meet), cmp_meet);
    for (int i = 0; i < n; i++)
        if (k && m[k - 1].a == m[i].a && m[k - 1].b == m[i].b) m[k - 1].n += m[i].n, m[k - 1].open += m[i].open, m[k - 1].two += m[i].two;
        else m[k++] = m[i];
    return k;
}

/* The pieces joined into parts (up), each round every one with the one it has the most of its border open to, if that is so
 * for both: first those of which that is in no doubt, then the others, where what is open is a quarter of all the border one of
 * them has (round: how long that is, each) */
static int meets_join(meet *m, int nm, int *up, int n) {
    int *best = malloc(sizeof(int) * 2 * (size_t)(n + 1)), *round = best + n + 1;
    if (!best) return -1;
    for (int ch = 1, doubt = 0; ch || !doubt++;) {
        ch = 0, nm = meets_sum(m, nm);
        for (int i = 0; i < n; i++) best[i] = -1, round[i] = 0;
        for (int i = 0; i < nm; i++) round[m[i].a] += m[i].n, round[m[i].b] += m[i].n;
        for (int i = 0; i < nm; i++) {
            int open = m[i].open + (doubt ? m[i].two : 0), all = round[m[i].a] < round[m[i].b] ? round[m[i].a] : round[m[i].b];
            if (open < 2 || 3 * open < m[i].n || (3 * m[i].open < m[i].n && 4 * open < all)) continue;
            for (int e = 0; e < 2; e++) {
                int *b = &best[e ? m[i].b : m[i].a];
                const meet *o = &m[*b < 0 ? i : *b];
                int was = o->open + (doubt ? o->two : 0);
                double d = (double)open * o->n - (double)was * m[i].n;
                if (*b < 0 || d > 0 || (d == 0 && open > was)) *b = i;
            }
        }
        for (int i = 0; i < nm; i++)
            if (best[m[i].a] == i && best[m[i].b] == i) up[m[i].b] = m[i].a, ch = 1;
        for (int i = 0, k = nm; ch && i < k; i++) {
            int a = parts_root(up, m[i].a), b = parts_root(up, m[i].b);
            m[i].a = a < b ? a : b, m[i].b = a < b ? b : a;
        }
        if (!ch) continue;
        int k = 0;
        for (int i = 0; i < nm; i++)
            if (m[i].a != m[i].b) m[k++] = m[i];
        nm = k;
    }
    free(best);
    return 0;
}

/* whether shape s (-1: the paper) is a solid, or drawn on one */
static int on_solid(const drawing *d, int s) { return s >= 0 && (d->kind[s] == K_SOLID || !strcmp(layer_of(&d->sh[s]), "on-black")); }

/* a key cut into pieces: where they meet, what each is (pc: the shape it shows, its number and how many cells it has) and how it is
 * painted (col: how light, how blue, how red; known 1, else it is a solid) */
typedef struct {
    int n, nm;
    meet *m, *pc;
    double *col;
    unsigned char *known;
} pieces;

static int pieces_build(pieces *Q, parts *pp, const ground *G) {
    const drawing *d = G->d;
    const int w = G->w, h = G->h;
    const size_t nc = (size_t)w * h;
    int *q = malloc(sizeof(int) * (nc + 1)), *near = malloc(sizeof(int) * (nc + 1)), rc = -1, capm = 0, capp = 0, t = 0;
    pp->w = w, pp->h = h, pp->x0 = G->x0, pp->y0 = G->y0, pp->cs = G->cs;
    pp->of = malloc(sizeof(int) * (nc + 1)), pp->by = calloc(nc + 1, sizeof(int)), pp->in = malloc(sizeof(int) * (size_t)(d->nsh + 1));
    if (!q || !near || !pp->of || !pp->by || !pp->in) goto done;
    for (size_t c = 0; c < nc; c++) pp->of[c] = -2;
    for (int s = 0; s < d->nsh; s++) { /* the lines */
        if (d->kind[s] != K_LINE) continue;
        for (int r = d->sp0[s]; r < d->sp0[s + 1]; r++)
            for (int i = 0; i + 1 < d->sp[r].n; i++) {
                pt a = d->sp[r].p[i], b = d->sp[r].p[i + 1];
                int k = (int)ceil(2.5 * plen(psub(b, a)) / G->cs) + 1;
                for (int j = 0; j <= k; j++) {
                    pt o = plerp(a, b, (double)j / k);
                    double fx = floor((o.x - G->x0) / G->cs), fy = floor((o.y - G->y0) / G->cs);
                    if (fx >= 0 && fy >= 0 && fx < w && fy < h) pp->of[(size_t)fy * w + (size_t)fx] = -1, pp->by[(size_t)fy * w + (size_t)fx] = s + 1;
                }
            }
    }
    for (size_t c = 0; c < nc; c++) { /* the pieces */
        int k = 0;
        if (pp->of[c] != -2) continue;
        q[k++] = (int)c, pp->of[c] = Q->n;
        for (int j = 0; j < k; j++)
            for (int e = 0; e < 4; e++) {
                int x = q[j] % w + (e == 0) - (e == 1), y = q[j] / w + (e == 2) - (e == 3), o = y * w + x;
                if (x < 0 || y < 0 || x >= w || y >= h || pp->of[o] != -2 || G->m[o] != G->m[c]) continue;
                pp->of[o] = Q->n, q[k++] = o;
            }
        meet *mm = xgrow(Q->pc, &capp, Q->n + 1, sizeof(meet));
        if (!mm) goto done;
        Q->pc = mm, Q->pc[Q->n] = (meet){G->m[c] ? G->m[c] - 1 : d->bg, Q->n, k, 0, 0}, Q->n++;
    }
    if (!(Q->col = calloc(3 * (size_t)Q->n + 3, sizeof(double))) || !(Q->known = calloc((size_t)Q->n + 1, 1))) goto done;
    for (size_t c = 0; c < nc; c++) {
        float o[3];
        int k = pp->of[c];
        if (k < 0 || ground_at(G, P(G->x0 + ((double)(c % (size_t)w) + 0.5) * G->cs, G->y0 + ((double)(c / (size_t)w) + 0.5) * G->cs), o) != 1) continue;
        for (int z = 0; z < 3; z++) Q->col[3 * k + z] += o[z] / Q->pc[k].n;
        Q->known[k] = 1;
    }
    /* where they meet: side by side, or over a line: each cell of that goes with the piece nearest it */
    for (size_t c = 0; c < nc; c++)
        if ((near[c] = pp->of[c]) >= 0) q[t++] = (int)c;
    for (int j = 0; j < t; j++)
        for (int e = 0; e < 4; e++) {
            int x = q[j] % w + (e == 0) - (e == 1), y = q[j] / w + (e == 2) - (e == 3), o = y * w + x;
            if (x < 0 || y < 0 || x >= w || y >= h || near[o] >= 0) continue;
            near[o] = near[q[j]], q[t++] = o;
        }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            for (int e = 0; e < 2; e++) {
                int c = y * w + x, o = c + (e ? w : 1), a = near[c];
                if ((e ? y + 1 >= h : x + 1 >= w) || a < 0 || near[o] < 0 || a == near[o]) continue;
                meet *mm = xgrow(Q->m, &capm, Q->nm + 1, sizeof(meet));
                if (!mm) goto done;
                int b = near[o];
                Q->m = mm, Q->m[Q->nm++] = (meet){a < b ? a : b, a < b ? b : a, 1, pp->of[c] >= 0 && pp->of[o] >= 0 && on_solid(d, G->m[c] - 1) == on_solid(d, G->m[o] - 1), 0};
            }
    Q->nm = meets_sum(Q->m, Q->nm);
    rc = 0;
done:
    free(q), free(near);
    return rc;
}

/* how alike two colours are: 1 the same, 0 from r on */
static double col_like(const double *a, const double *b, double r) {
    double x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return fmax(0, 1 - (x * x + y * y + z * z) / (r * r));
}

/* whether two colours can be the same paint, one a little darker than the other (the bands of a sky): much the same hue, and as strong for
 * how light each is */
static int paint_like(const double *a, const double *b) {
    const double k = b[0] > 0 ? a[0] / b[0] : 1, y = a[1] - k * b[1], z = a[2] - k * b[2];
    return fabs(a[0] - b[0]) < 3 * FEW_R && y * y + z * z < FEW_R * FEW_R;
}

/* Two colours far apart that meet with no line between are the light on a thing and the thing (a gleam on glass), or they are two
 * things and the line is left out: the arm before a white wall, drawn in a fast move with its edge open. Which it is shows where
 * else in the two keys the same two colours meet: where less than a third of that is open it is in doubt here (two) */
static void meets_two(pieces *Q) {
    const double r = 2 * FEW_R;
    for (int key = 0; key < 2; key++)
        for (int i = 0; i < Q[key].nm; i++) {
            meet *m = &Q[key].m[i];
            const double *a = Q[key].col + 3 * m->a, *b = Q[key].col + 3 * m->b;
            double all = 0, open = 0;
            if (!m->open || !Q[key].known[m->a] || !Q[key].known[m->b] || col_like(a, b, 2 * r) > 0) continue;
            for (int k = 0; k < 2; k++)
                for (int j = 0; j < Q[k].nm; j++) {
                    const meet *o = &Q[k].m[j];
                    const double *c = Q[k].col + 3 * o->a, *d = Q[k].col + 3 * o->b;
                    if (!Q[k].known[o->a] || !Q[k].known[o->b]) continue;
                    double like = fmax(col_like(a, c, r) * col_like(b, d, r), col_like(a, d, r) * col_like(b, c, r));
                    all += like * o->n, open += like * (o->open + o->two);
                }
            if (3 * open < all) m->two = m->open, m->open = 0;
        }
}

typedef struct {
    double l, n;
} lightlen;

static int cmp_lightlen(const void *x, const void *y) {
    const lightlen *p = x, *q = y;
    return p->l != q->l ? (p->l < q->l ? -1 : 1) : p->n < q->n ? -1 : p->n > q->n;
}

/* how light the ink of a drawing is, half of all the length of its lines being darker (up to 255); -1 where it has none */
static double ink_light(const drawing *d) {
    lightlen *v = malloc(sizeof(lightlen) * (size_t)(d->nsh + 1));
    double all = 0, sum = 0, l = -1;
    int n = 0;
    if (!v) return -1;
    for (int s = 0; s < d->nsh; s++) {
        const float *c = d->sh[s].stroke_rgba;
        double len = 0;
        if (d->kind[s] != K_LINE) continue;
        for (int r = d->sp0[s]; r < d->sp0[s + 1]; r++)
            for (int i = 0; i + 1 < d->sp[r].n; i++) len += plen(psub(d->sp[r].p[i + 1], d->sp[r].p[i]));
        v[n++] = (lightlen){255 * (0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2]), len}, all += len;
    }
    if (n) qsort(v, (size_t)n, sizeof(lightlen), cmp_lightlen);
    for (int i = 0; i < n && l < 0; i++) sum += v[i].n, l = 2 * sum >= all ? v[i].l : -1;
    free(v);
    return l;
}

/* The line round a thing nearly as dark as the ink (black hair before the sky) cannot be told from the thing: with something much
 * lighter beside it the two are two things, whether there is a line or not. But what is light and all round has the dark
 * one is a gleam on it */
static int meets_dark(pieces *Q, double ink) {
    int *round = calloc((size_t)Q->n + 1, sizeof(int));
    if (!round) return -1;
    for (int i = 0; i < Q->nm; i++) round[Q->m[i].a] += Q->m[i].n, round[Q->m[i].b] += Q->m[i].n;
    for (int i = 0; i < Q->nm && ink >= 0; i++) {
        meet *m = &Q->m[i];
        const double *a = Q->col + 3 * m->a, *b = Q->col + 3 * m->b;
        const int light = a[0] > b[0] ? m->a : m->b;
        const double lo = fmin(a[0], b[0]) - ink, hi = fmax(a[0], b[0]) - ink;
        if (m->open + m->two && Q->known[m->a] && Q->known[m->b] && 4 * lo < hi && col_like(a, b, 4 * FEW_R) <= 0 && 4 * m->n < 3 * round[light]) m->open = m->two = 0;
    }
    free(round);
    return 0;
}

/* a key's pieces put together */
static int pieces_join(pieces *Q, parts *pp, const drawing *d) {
    const size_t nc = (size_t)pp->w * pp->h;
    int n = Q->n, rc = -1, *up = malloc(sizeof(int) * (size_t)(n + 1)), *no = malloc(sizeof(int) * (size_t)(n + 1));
    if (!up || !no) goto done;
    for (int i = 0; i < n; i++) up[i] = i;
    if (meets_join(Q->m, Q->nm, up, n)) goto done;
    for (int i = 0; i < n; i++) no[i] = up[i] == i ? pp->n++ : -1;
    for (int i = 0; i < n; i++)
        if (no[i] < 0) no[i] = no[parts_root(up, i)];
    if (!(pp->size = calloc((size_t)pp->n + 1, sizeof(int)))) goto done;
    for (size_t c = 0; c < nc; c++)
        if (pp->of[c] >= 0) pp->of[c] = no[pp->of[c]], pp->size[pp->of[c]]++;
    for (int i = 0; i < n; i++) Q->pc[i].b = no[Q->pc[i].b];
    for (int s = 0; s < d->nsh; s++) pp->in[s] = -1;
    n = meets_sum(Q->pc, n);
    pp->s0 = calloc((size_t)d->nsh + 2, sizeof(int)), pp->sp = malloc(sizeof(int) * (size_t)(n + 1)), pp->sn = malloc(sizeof(int) * (size_t)(n + 1));
    if (!pp->s0 || !pp->sp || !pp->sn) goto done;
    for (int i = 0, k = 0, most = 0; i < n; i++) {
        const int s = Q->pc[i].a;
        if (s < 0) continue;
        if (pp->in[s] < 0 || Q->pc[i].n > most) most = Q->pc[i].n, pp->in[s] = Q->pc[i].b;
        pp->sp[k] = Q->pc[i].b, pp->sn[k++] = Q->pc[i].n, pp->s0[s + 1] = k;
    }
    for (int s = 0; s < d->nsh; s++) pp->s0[s + 1] = pp->s0[s + 1] > pp->s0[s] ? pp->s0[s + 1] : pp->s0[s];
    rc = 0;
done:
    free(up), free(no);
    return rc;
}

/* which parts are thin: every cell more than two sample spacings (four cells) from the edge of its part shows that that is not */
static int parts_thin(parts *pp) {
    const int w = pp->w, h = pp->h;
    const size_t nc = (size_t)w * h;
    int *q = malloc(sizeof(int) * (nc + 1)), n = 0;
    unsigned char *far = calloc(nc + 1, 1); /* how many cells in, + 1 */
    if (!(pp->thin = malloc((size_t)pp->n + 1)) || !q || !far) {
        free(q), free(far);
        return -1;
    }
    memset(pp->thin, 1, (size_t)pp->n + 1);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const int c = y * w + x, s = pp->of[c];
            if (s < 0 || !((x > 0 && pp->of[c - 1] != s) || (x + 1 < w && pp->of[c + 1] != s) || (y > 0 && pp->of[c - w] != s) || (y + 1 < h && pp->of[c + w] != s))) continue;
            far[c] = 1, q[n++] = c;
        }
    for (int j = 0; j < n; j++)
        for (int e = 0; e < 4; e++) {
            const int x = q[j] % w + (e == 0) - (e == 1), y = q[j] / w + (e == 2) - (e == 3), o = y * w + x;
            if (x < 0 || y < 0 || x >= w || y >= h || far[o] || pp->of[o] < 0) continue;
            far[o] = (unsigned char)(far[q[j]] + 1);
            if (far[o] > 4) pp->thin[pp->of[o]] = 0;
            else q[n++] = o;
        }
    free(q), free(far);
    return 0;
}

/* both keys' */
static int parts_build(parts *pp, const ground *G) {
    pieces Q[2];
    memset(Q, 0, sizeof Q), memset(pp, 0, 2 * sizeof *pp);
    int bad = pieces_build(&Q[0], &pp[0], &G[0]) || pieces_build(&Q[1], &pp[1], &G[1]);
    if (!bad) meets_two(Q);
    bad = bad || meets_dark(&Q[0], ink_light(G[0].d)) || meets_dark(&Q[1], ink_light(G[1].d));
    bad = bad || pieces_join(&Q[0], &pp[0], G[0].d) || pieces_join(&Q[1], &pp[1], G[1].d) || parts_thin(&pp[0]) || parts_thin(&pp[1]);
    for (int key = 0; key < 2; key++) free(Q[key].m), free(Q[key].pc), free(Q[key].col), free(Q[key].known);
    return -bad;
}

/* the part at q; -1 on a line, -2 off the drawing */
static int part_at(const parts *pp, pt q) {
    double fx = floor((q.x - pp->x0) / pp->cs), fy = floor((q.y - pp->y0) / pp->cs);
    return fx >= 0 && fy >= 0 && fx < pp->w && fy < pp->h ? pp->of[(size_t)fy * pp->w + (size_t)fx] : -2;
}

/* and on the two sides of a line as wide as w at p, running t: past what else runs close by there (-1: nothing but lines
 * within four sample spacings) */
static void part_sides(const parts *pp, pt p, pt t, double w, int *a, int *b) {
    for (int e = 0; e < 2; e++) {
        int *to = e ? b : a;
        *to = -1;
        for (int k = 0; k <= 5 && *to == -1; k++) *to = part_at(pp, padd(p, pmul(P(-t.y, t.x), (e ? -1 : 1) * (0.5 * w + (2.4 + k) * pp->cs))));
    }
}

typedef struct {
    int key, n;
    double c[3];
} sidecol;

static int cmp_sidecol(const void *x, const void *y) {
    const sidecol *p = x, *q = y;
    return p->key < q->key ? -1 : p->key > q->key;
}

static double col_d2(const double *a, const float *b) {
    double x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return x * x + y * y + z * z;
}

/* the few colours (FEW at most) that most of n are near (col, three numbers each; those not known 1 are
 * none): the one the most are near, then the one most of the others are, and so on. How many; -1 when out
 * of memory. few_of: which of them a colour is, -1 none */
static int few_colours(const float *col, const unsigned char *known, int n, double pal[FEW][3]) {
    const double CELL = 5;
    int nc = 0, np = 0, k = 0;
    sidecol *c = malloc(sizeof(sidecol) * (size_t)(n + 1));
    if (!c) return -1;
    for (int i = 0; i < n; i++) {
        const float *q = col + 3 * i;
        if (known[i] != 1) continue;
        int l = (int)(q[0] / CELL), u = (int)((q[1] + 128) / CELL), v = (int)((q[2] + 180) / CELL);
        c[nc++] = (sidecol){(l * 128 + u) * 128 + v, 1, {q[0], q[1], q[2]}};
    }
    qsort(c, (size_t)nc, sizeof(sidecol), cmp_sidecol);
    for (int i = 0; i < nc; i++) {
        if (k && c[k - 1].key == c[i].key) {
            c[k - 1].n++;
            for (int z = 0; z < 3; z++) c[k - 1].c[z] += c[i].c[z];
        } else
            c[k++] = c[i];
    }
    nc = k;
    for (int i = 0; i < nc; i++)
        for (int z = 0; z < 3; z++) c[i].c[z] /= c[i].n;
    while (np < FEW) { /* (what is near counts the more the nearer it is, or two colours a little apart would make one between them) */
        int bi = -1, m = 0;
        double most = 0, at[3] = {0, 0, 0};
        for (int i = 0; i < nc; i++) {
            double w = 0;
            float q[3] = {(float)c[i].c[0], (float)c[i].c[1], (float)c[i].c[2]};
            if (!c[i].n) continue;
            for (int j = 0; j < nc; j++) w += c[j].n ? c[j].n * fmax(0, 1 - col_d2(c[j].c, q) / (FEW_R * FEW_R)) : 0;
            if (w > most) most = w, bi = i;
        }
        if (bi < 0) break;
        float q[3] = {(float)c[bi].c[0], (float)c[bi].c[1], (float)c[bi].c[2]};
        for (int j = 0; j < nc; j++) {
            double d = c[j].n ? col_d2(c[j].c, q) : 1e300;
            if (d > FEW_R * FEW_R) continue;
            for (int z = 0; z < 3; z++) at[z] += c[j].c[z] * c[j].n * (1 - d / (FEW_R * FEW_R));
            m += c[j].n, c[j].n = 0;
        }
        if (m < 0.0025 * n) break;
        for (int z = 0; z < 3; z++) pal[np][z] = at[z] / most;
        np++;
    }
    free(c);
    return np;
}

static int few_of(double pal[FEW][3], int np, const float *q) {
    int b = -1;
    double bd = FEW_R * FEW_R;
    for (int z = 0; z < np; z++) {
        double d = col_d2(pal[z], q);
        if (d <= bd && (b < 0 || d < bd)) bd = d, b = z;
    }
    return b;
}

/* the colour classes of a key's cells (of S->cov's grid; -1: a solid or none of the few) */
static signed char *cell_colours(const ground *G, const sset *S, double pal[FEW][3], int np) {
    signed char *cl = malloc((size_t)S->cw * S->ch + 1);
    for (int y = 0; cl && y < S->ch; y++)
        for (int x = 0; x < S->cw; x++) {
            float q[3];
            cl[(size_t)y * S->cw + x] = (signed char)(ground_at(G, P(S->box[0] + (x + 0.5) * S->ccs, S->box[1] + (y + 0.5) * S->ccs), q) == 1 ? few_of(pal, np, q) : -1);
        }
    return cl;
}

/* which of the few colours are tones of one thing (a bit each): those that meet with no line drawn between (what is lit
 * and what is in shade, a gleam), in either key, over a third of where they meet or more. Things have a line round them. */
static int tones_alike(const ground *gr, const sset *SA, const sset *SB, double pal[FEW][3], int np, unsigned short like[FEW]) {
    int with[FEW][FEW] = {{0}}, none[FEW][FEW] = {{0}};
    for (int key = 0; key < 2; key++) {
        const sset *S = key ? SB : SA;
        int w = S->cw, h = S->ch, r = 3;
        signed char *cl = cell_colours(&gr[key], S, pal, np);
        unsigned char *ln = calloc((size_t)w * h + 1, 1);
        if (!cl || !ln) {
            free(cl), free(ln);
            return -1;
        }
        for (int i = 0; i < S->n; i++) {
            int cx = (int)floor((S->p[i].x - S->box[0]) / S->ccs), cy = (int)floor((S->p[i].y - S->box[1]) / S->ccs);
            for (int y = cy - r < 0 ? 0 : cy - r; y <= cy + r && y < h; y++)
                for (int x = cx - r < 0 ? 0 : cx - r; x <= cx + r && x < w; x++) ln[(size_t)y * w + x] = 1;
        }
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                for (int e = 0; e < 2; e++) {
                    int xx = x + !e, yy = y + e, c = cl[(size_t)y * w + x];
                    if (xx >= w || yy >= h || c < 0) continue;
                    int o = cl[(size_t)yy * w + xx];
                    if (o < 0 || o == c) continue;
                    (ln[(size_t)y * w + x] ? with : none)[c < o ? c : o][c < o ? o : c]++;
                }
        free(cl), free(ln);
    }
    for (int c = 0; c < np; c++) like[c] = (unsigned short)(1 << c);
    for (int c = 0; c < np; c++)
        for (int o = c + 1; o < np; o++) {
            if (none[c][o] >= 12 && 3 * none[c][o] >= with[c][o] + none[c][o]) like[c] |= (unsigned short)(1 << o), like[o] |= (unsigned short)(1 << c);
        }
    return 0;
}

/* the parts a key's lines cut it into (as the one who paints it sees them): how many of S->cov's cells the part of each cell has,
 * 0 where a line runs. NULL when out of memory */
static int *part_sizes(const sset *S) {
    int w = S->cw, h = S->ch;
    size_t nc = (size_t)w * h;
    int *size = calloc(nc + 1, sizeof(int)), *q = malloc(sizeof(int) * (nc + 1));
    if (!size || !q) {
        free(size), free(q);
        return NULL;
    }
    for (int i = 0; i < S->n; i++) {
        int cx = (int)floor((S->p[i].x - S->box[0]) / S->ccs), cy = (int)floor((S->p[i].y - S->box[1]) / S->ccs);
        for (int y = cy - 1 < 0 ? 0 : cy - 1; y <= cy + 1 && y < h; y++)
            for (int x = cx - 1 < 0 ? 0 : cx - 1; x <= cx + 1 && x < w; x++)
                if (x == cx || y == cy) size[(size_t)y * w + x] = -1;
    }
    for (size_t c = 0; c < nc; c++) {
        int n = 0;
        if (size[c]) continue;
        q[n++] = (int)c, size[c] = 1;
        for (int k = 0; k < n; k++) {
            int x = q[k] % w, y = q[k] / w;
            for (int e = 0; e < 4; e++) {
                int xx = x + (e == 0) - (e == 1), yy = y + (e == 2) - (e == 3);
                if (xx < 0 || yy < 0 || xx >= w || yy >= h || size[(size_t)yy * w + xx]) continue;
                size[(size_t)yy * w + xx] = 1, q[n++] = yy * w + xx;
            }
        }
        for (int k = 0; k < n; k++) size[q[k]] = n;
    }
    for (size_t c = 0; c < nc; c++)
        if (size[c] < 0) size[c] = 0;
    free(q);
    return size;
}

/* and of the parts on the left and the right of sample i */
static void beside_sizes(const sset *S, const int *size, int i, int *l, int *r) {
    for (int e = 0; e < 2; e++) {
        int *to = e ? r : l;
        *to = 0;
        for (int k = 2; k <= 6 && !*to; k++) {
            pt q = padd(S->p[i], pmul(P(-S->t[i].y, S->t[i].x), (e ? -k : k) * S->ccs));
            double fx = floor((q.x - S->box[0]) / S->ccs), fy = floor((q.y - S->box[1]) / S->ccs);
            if (fx >= 0 && fy >= 0 && fx < S->cw && fy < S->ch) *to = size[(size_t)fy * S->cw + (size_t)fx];
        }
    }
}

/* Whose edge a line is, where the keys in ink show it (own: 1 what is on its left's, 2 its right's, 0 not known). Where an
 * outline between two things ends at a line, with one of the two on the line's near side before there and the other
 * after, and on its far side the same runs on, what is on the far side covers them, and the line is its edge, as far as it
 * runs beside it. (Where a sleeve's hem ends at the arm's outline, it is not the sky beyond that covers sleeve and hand:
 * what covers takes up less of the key than the larger of the two.) */
static int sides_owned(const ground *gr, sset *SA, sset *SB, const unsigned short like[FEW], unsigned char *ownA, unsigned char *ownB) {
    enum { IN = 5, BY = 5, GAP = 8 };
    int *vote[2] = {NULL, NULL}, *size[2] = {NULL, NULL}, rc = -1;
    grid g;
    memset(&g, 0, sizeof g);
    for (int key = 0; key < 2; key++) {
        const ground *G = &gr[key];
        const sset *S = key ? SB : SA;
        const drawing *d = G->d;
        vote[key] = calloc(2 * (size_t)S->n + 2, sizeof(int)), size[key] = part_sizes(S);
        grid_free(&g);
        if (!vote[key] || !size[key] || grid_build(&g, S->p, S->n, 4 * G->step)) goto done;
        for (int s = 0; s < S->nsub; s++) {
            int m = S->sn[s], o = S->s0[s];
            if (m < IN + 2 || S->per[s] || d->kind[d->sp[s].shape] != K_LINE) continue;
            for (int e = 0; e < 2; e++) {
                int end = e ? o + m - 1 : o, in = e ? end - IN : end + IN, j = -1, alike = 0;
                sides k = S->sd[in];
                if (k.l == SIDE_ANY || k.r == SIDE_ANY || (k.l & k.r)) continue;
                for (int c = 0; c < FEW; c++) alike |= (k.l >> c & 1) && (like[c] & k.r);
                if (alike) continue;
                pt way = punit(psub(S->p[end], S->p[in])), q = padd(S->p[end], pmul(way, G->step));
                double r = 5 * G->step, best = r * r;
                int cx0 = grid_cell(&g, q.x - r, g.x0, g.gw), cx1 = grid_cell(&g, q.x + r, g.x0, g.gw);
                int cy0 = grid_cell(&g, q.y - r, g.y0, g.gh), cy1 = grid_cell(&g, q.y + r, g.y0, g.gh);
                for (int cy = cy0; cy <= cy1; cy++)
                    for (int c = g.start[cy * g.gw + cx0]; c < g.start[cy * g.gw + cx1 + 1]; c++) {
                        int i = g.idx[c];
                        double dd = pd2(S->p[i], q);
                        if (S->sub[i] == s || fabs(pdot(S->t[i], way)) > 0.85 || dd > best || (dd == best && j >= 0 && i > j)) continue;
                        best = dd, j = i;
                    }
                if (j < 0) continue;
                int b = S->sub[j], bo = S->s0[b], bm = S->sn[b], at = j - bo, ring = S->per[b], lo = at - BY, hi = at + BY;
                if (ring) lo = (lo + ring) % ring, hi %= ring;
                else if (lo < 0 || hi >= bm) continue;
                int left = pdot(psub(S->p[in], S->p[j]), P(-S->t[j].y, S->t[j].x)) > 0; /* the outline comes from the left */
                sides x = S->sd[bo + lo], y = S->sd[bo + hi];
                int nx = left ? x.l : x.r, ny = left ? y.l : y.r, fx = left ? x.r : x.l, fy = left ? y.r : y.l, on = fx & fy, kl, kr, fl, fr;
                if (fx == SIDE_ANY || fy == SIDE_ANY || nx == SIDE_ANY || ny == SIDE_ANY || !on || (on & (k.l | k.r))) continue;
                if (!((nx & k.l) && (ny & k.r)) && !((nx & k.r) && (ny & k.l))) continue;
                beside_sizes(S, size[key], in, &kl, &kr), beside_sizes(S, size[key], bo + lo, &fl, &fr);
                if ((left ? fr : fl) >= (kl > kr ? kl : kr)) continue;
                for (int c = 0, was = on; c < FEW; c++) on |= was >> c & 1 ? like[c] : 0;
                for (int dir = -1; dir <= 1; dir += 2)
                    for (int z = dir > 0 ? 0 : 1, len = ring ? ring / 2 : bm, miss = 0; z < len && miss <= GAP; z++) {
                        int i = at + dir * z;
                        if (ring) i = (i + ring) % ring;
                        else if (i < 0 || i >= bm) break;
                        int far = left ? S->sd[bo + i].r : S->sd[bo + i].l;
                        if (far == SIDE_ANY || !(far & on)) miss++;
                        else miss = 0, vote[key][2 * (bo + i) + left]++;
                    }
            }
        }
    }
    for (int key = 0; key < 2; key++) {
        const sset *S = key ? SB : SA;
        for (int i = 0; i < S->n; i++) {
            int l = vote[key][2 * i], r = vote[key][2 * i + 1];
            (key ? ownB : ownA)[i] = l > r ? 1 : r > l ? 2 : 0;
        }
    }
    rc = 0;
done:
    for (int key = 0; key < 2; key++) free(vote[key]), free(size[key]);
    grid_free(&g);
    return rc;
}

/* what is on the two sides of every sample of two keys in ink (sset.sd), its colours told apart by the few
 * the two keys have. A solid's outline has the solid on one side, and its other does not matter. Where the
 * two keys have not half of their sides' colours in common (a flash, night falling), their sides tell
 * nothing, and none are given. */
static int sides_build(const ground *gr, const parts *pp, sset *SA, sset *SB) {
    int na = SA->n, n = na + SB->n, np = 0, rc = -1;
    float *col = malloc(sizeof(float) * 6 * (size_t)(n + 1));
    unsigned char *known = malloc(2 * (size_t)(n + 1));
    double pal[FEW][3], hit[2][FEW + 1] = {{0}}, tot[2] = {0, 0}, both = 0, pale[2] = {0, 0}, lines[2] = {0, 0};
    if (!col || !known) goto done;
    for (int i = 0; i < n; i++) {
        const sset *S = i < na ? SA : SB;
        const ground *G = &gr[i >= na];
        int j = i < na ? i : i - na;
        ground_sides(G, G->d->sp[S->sub[j]].shape, S->p[j], S->t[j], col + 6 * i, known + 2 * i);
    }
    if ((np = few_colours(col, known, 2 * n, pal)) < 0) goto done;
    for (int key = 0; key < 2; key++) {
        sset *S = key ? SB : SA;
        const drawing *d = gr[key].d;
        if (!(S->sd = malloc(sizeof(sides) * (size_t)(S->n + 1)))) goto done;
        for (int i = 0; i < S->n; i++) {
            int o = (key ? na : 0) + i, m[2];
            for (int e = 0; e < 2; e++) {
                int k = known[2 * o + e], on = k == 2 ? SIDE_SOLID : 0;
                for (int z = 0; z < np && k == 1; z++)
                    if (col_d2(pal[z], col + 6 * o + 3 * e) <= FEW_R * FEW_R) on |= 1 << z;
                m[e] = on ? on : SIDE_ANY;
            }
            if (d->kind[d->sp[S->sub[i]].shape] == K_SOLID) {
                int l = m[0] == SIDE_SOLID, r = m[1] == SIDE_SOLID;
                S->sd[i] = l == r ? SIDES_ANY : (sides){(unsigned short)(l ? SIDE_SOLID : 0), (unsigned short)(r ? SIDE_SOLID : 0), INK_ANY};
                continue;
            }
            const b1u_svg_shape *sh = &d->sh[d->sp[S->sub[i]].shape];
            const float *k4 = sh->stroke ? sh->stroke_rgba : sh->fill_rgba;
            double light = 0.299 * k4[0] + 0.587 * k4[1] + 0.114 * k4[2];
            S->sd[i] = (sides){(unsigned short)m[0], (unsigned short)m[1], light <= 0.16 ? 1 : light >= 0.31 ? 2 : INK_ANY};
            pale[key] += S->sd[i].ink == 2, lines[key]++;
            for (int e = 0; e < 2; e++) {
                int k = 0;
                while (k < np && !(m[e] >> k & 1)) k++;
                if (m[e] != SIDE_ANY) hit[key][m[e] == SIDE_SOLID ? FEW : k]++, tot[key]++;
            }
        }
    }
    for (int key = 0; key < 2; key++) {
        sset *S = key ? SB : SA;
        const int out = 3;
        S->ccs = gr[key].step, S->cw = (int)ceil((S->box[2] - S->box[0]) / S->ccs), S->ch = (int)ceil((S->box[3] - S->box[1]) / S->ccs);
        size_t nc = (size_t)S->cw * S->ch;
        unsigned short *u = malloc(sizeof(unsigned short) * (nc + 1)), *v = S->cov = malloc(sizeof(unsigned short) * (nc + 1));
        if (!u || !v) {
            free(u);
            goto done;
        }
        for (int y = 0; y < S->ch; y++)
            for (int x = 0; x < S->cw; x++) {
                float q[3];
                int k = ground_at(&gr[key], P(S->box[0] + (x + 0.5) * S->ccs, S->box[1] + (y + 0.5) * S->ccs), q), on = k == 2 ? SIDE_SOLID : 0;
                for (int z = 0; z < np && k == 1; z++)
                    if (col_d2(pal[z], q) <= FEW_R * FEW_R) on |= 1 << z;
                u[(size_t)y * S->cw + x] = (unsigned short)(on ? on : SIDE_ANY);
            }
        for (int pass = 0; pass < 2; pass++) {
            const unsigned short *in = pass ? v : u;
            unsigned short *to = pass ? u : v;
            for (int y = 0; y < S->ch; y++)
                for (int x = 0; x < S->cw; x++) {
                    int on = 0;
                    for (int d = -out; d <= out; d++) {
                        int xx = pass ? x : x + d, yy = pass ? y + d : y;
                        if (xx >= 0 && yy >= 0 && xx < S->cw && yy < S->ch) on |= in[(size_t)yy * S->cw + xx];
                    }
                    to[(size_t)y * S->cw + x] = (unsigned short)on;
                }
        }
        memcpy(v, u, sizeof(unsigned short) * nc);
        free(u);
    }
    for (int z = 0; z <= FEW && tot[0] > 0 && tot[1] > 0; z++) both += fmin(hit[0][z] / tot[0], hit[1][z] / tot[1]);
    if (both >= 0.5) {
        unsigned short like[FEW];
        unsigned char *own[2] = {calloc((size_t)na + 1, 1), calloc((size_t)SB->n + 1, 1)};
        int bad = !own[0] || !own[1] || tones_alike(gr, SA, SB, pal, np, like) || sides_owned(gr, SA, SB, like, own[0], own[1]);
        for (int i = 0; i < n && !bad; i++) {
            sides *k = i < na ? &SA->sd[i] : &SB->sd[i - na];
            int o = i < na ? own[0][i] : own[1][i - na];
            if (o) *(o == 1 ? &k->r : &k->l) = 0;
        }
        free(own[0]), free(own[1]);
        if (bad) goto done;
        for (int key = 0; key < 2; key++) {
            sset *S = key ? SB : SA;
            const drawing *d = gr[key].d;
            if (!(S->part = malloc(sizeof(int) * 2 * (size_t)(S->n + 1)))) goto done;
            S->psize = pp[key].size;
            for (int i = 0; i < S->n; i++) {
                int sh = d->sp[S->sub[i]].shape;
                part_sides(&pp[key], S->p[i], S->t[i], d->kind[sh] == K_LINE ? width_near(d, sh, S->p[i]) : 0, &S->part[2 * i], &S->part[2 * i + 1]);
            }
        }
    }
    if (both < 0.5) free(SA->sd), free(SB->sd), SA->sd = SB->sd = NULL;
    /* (and nor does the ink where few lines are pale, those being dark ones drawn thin, or the lines of one key are much
     * paler than the other's) */
    else if (!(pale[0] >= 0.08 * lines[0] && pale[1] >= 0.08 * lines[1] && lines[0] > 0 && lines[1] > 0 && fabs(pale[0] / lines[0] - pale[1] / lines[1]) <= 0.35))
        for (int i = 0; i < n; i++) (i < na ? &SA->sd[i] : &SB->sd[i - na])->ink = INK_ANY;
    rc = 0;
done:
    free(col), free(known);
    return rc;
}

static int match_geometry(const drawing *A, const drawing *B, const ground *gr, const parts *pp, const unsigned char *useA, const unsigned char *useB, double step,
                          double h, solids *so, layers *ly, trackv *tv) {
    sset SA, SB;
    memset(&SA, 0, sizeof SA);
    memset(&SB, 0, sizeof SB);
    int rc = -1;
    pt *y = NULL, *yb = NULL, *rot = NULL;
    int *snap = NULL, *clsA = NULL, *clsB = NULL;
    unsigned char *cov = NULL, *mt = NULL, *lsub = NULL, *dropA = NULL, *dropB = NULL;
    unsigned char *eyA = NULL, *eyB = NULL, *fla = NULL, *flb = NULL;
    pt *lpb = NULL, *moveB = NULL;
    int *lsh = NULL, *gcl = NULL, *ordB = NULL, *lkA = NULL, *to = NULL, *fr = NULL, *at = NULL, *trA = NULL, *rev = NULL, *goA = NULL, *goB = NULL;
    int *stA = NULL, *stB = NULL, neye = 0; /* the lids that stay over an eye that looks aside: per sample, the eye */
    lidcurve *lc = NULL;                    /* their curves, by eye and key */
    grid gb, gy;
    memset(&gb, 0, sizeof gb);
    memset(&gy, 0, sizeof gy);
    if (sset_build(&SA, A, useA, step) || sset_build(&SB, B, useB, step)) goto done;
    if (SA.n == 0 && SB.n == 0) {
        rc = 0;
        goto done;
    }
    if (gr[0].m && sides_build(gr, pp, &SA, &SB)) goto done;
    double diag = A->diag;
    y = malloc(sizeof(pt) * (size_t)(SA.n + 1));
    rot = malloc(sizeof(pt) * (size_t)(SA.n + 1));
    snap = malloc(sizeof(int) * (size_t)(SA.n + 1));
    clsA = malloc(sizeof(int) * (size_t)(SA.n + 1));
    clsB = malloc(sizeof(int) * (size_t)(SB.n + 1));
    cov = calloc((size_t)SB.n + 1, 1);
    mt = calloc((size_t)SA.n + 1, 1);
    yb = malloc(sizeof(pt) * (size_t)(SB.n + 1));
    lpb = malloc(sizeof(pt) * (size_t)(SA.n + 1));
    lsh = malloc(sizeof(int) * (size_t)(SA.n + 1));
    gcl = calloc((size_t)SA.n + 1, sizeof(int));
    lsub = calloc((size_t)SA.nsub + 1, 1);
    lkA = malloc(sizeof(int) * (size_t)(SA.nsub + 1)), trA = malloc(sizeof(int) * (size_t)(SA.nsub + 1));
    rev = malloc(sizeof(int) * (size_t)(SB.n + 1));
    dropA = calloc((size_t)SA.nsub + 1, 1), dropB = calloc((size_t)SB.nsub + 1, 1);
    moveB = malloc(sizeof(pt) * (size_t)(SB.nsub + 1));
    eyA = calloc((size_t)SA.nsub + 1, 1), eyB = calloc((size_t)SB.nsub + 1, 1);
    goA = calloc((size_t)SA.nsub + 1, sizeof(int)), goB = calloc((size_t)SB.nsub + 1, sizeof(int));
    ordB = malloc(sizeof(int) * (size_t)(SB.nsub + 1));
    fla = calloc((size_t)SA.nsub + 1, 1), flb = calloc((size_t)SB.nsub + 1, 1);
    to = malloc(sizeof(int) * (size_t)(SA.n + 1)), fr = malloc(sizeof(int) * (size_t)(SB.n + 1));
    at = malloc(sizeof(int) * (size_t)(SA.n + 1));
    stA = calloc((size_t)SA.n + 1, sizeof(int)), stB = calloc((size_t)SB.n + 1, sizeof(int));
    if (!stA || !stB) goto done;
    if (!y || !rot || !snap || !clsA || !clsB || !cov || !mt || !yb || !lpb || !lsh || !gcl || !lsub || !dropA || !dropB) goto done;
    if (!moveB || !eyA || !eyB || !goA || !goB || !ordB || !lkA || !fla || !flb || !to || !fr || !at || !trA || !rev) goto done;
    for (int s = 0; s < SB.nsub; s++) ordB[s] = -1;
    for (int s = 0; s < SA.nsub; s++) lkA[s] = -1;
    /* a stroke pairs with strokes, a fill's outline with outlines of a like colour */
    for (int pass = 0; pass < 2; pass++) {
        const drawing *d = pass ? B : A;
        const sset *S = pass ? &SB : &SA;
        int *cls = pass ? clsB : clsA;
        for (int i = 0; i < S->n; i++) {
            const b1u_svg_shape *sh = &d->sh[d->sp[S->sub[i]].shape];
            if (sh->stroke || !sh->fill) cls[i] = 0;
            else if (d->kind) cls[i] = 1; /* a solid's outline: with a solid's */
            else {
                int r = (int)(sh->fill_rgba[0] * 3.999f), g = (int)(sh->fill_rgba[1] * 3.999f), b = (int)(sh->fill_rgba[2] * 3.999f);
                cls[i] = 1 + r * 16 + g * 4 + b;
                (pass ? flb : fla)[S->sub[i]] = 1;
            }
        }
    }
    simil gs = {1, 0, 0, 0};
    if (SA.n && SB.n) {
        if (register_sets(&SA, &SB, fla, flb, diag, step, h, &gs, y, rot, ly)) goto done;
    } else
        for (int i = 0; i < SA.n; i++) y[i] = SA.p[i], rot[i] = P(1, 0);
    if (grid_build(&gb, SB.p, SB.n, fmax(4 * step, diag / 200))) goto done;
    double rsnap = fmax(3 * step, 0.012 * diag);
    if (SA.n && SB.n && vote_field(&SA, &SB, &gb, clsA, clsB, step, h, y, rot)) goto done;
    if (SA.n && SB.n) {
        if (partners(&SA, &SB, &gb, clsA, clsB, y, rot, step, h, to, fr)) goto done;
        if (lid_pairs(A, B, &SA, &SB, clsA, clsB, step, h, rsnap, y, rot, to, fr, lpb, lsh, lsub, cov, dropA, ordB, lkA, dropB, moveB, eyA, eyB, goA, goB, stA, stB, &neye)) goto done;
        if (cut_lines(A, B, &SA, &SB, clsA, clsB, step, h, rsnap, y, &gb, cov, dropA, dropB, ordB, lkA, goA, goB)) goto done;
    }
    /* the tones under the lines pair with nothing: they are in-betweened whole, as areas
     * (tone_build). An iris's tone paired along part of its outline was opened there, and went as
     * the lid came off it. */
    int tones = !A->kind && tones_under_lines(A) && tones_under_lines(B);
    /* the solids of keys in ink are paired outline by outline, and not here */
    if (A->kind) {
        pt *f = malloc(sizeof(pt) * 3 * (size_t)(SA.n + 1));
        int *fs = malloc(sizeof(int) * (size_t)(SA.n + 1)), m = 0;
        for (int i = 0; f && fs && i < SA.n; i++)
            m += clsA[i] > 0;
        for (int i = 0, k = 0; f && fs && i < SA.n; i++)
            if (clsA[i] > 0) f[k] = SA.p[i], f[m + k] = y[i], f[2 * m + k] = rot[i], fs[k++] = A->sp[SA.sub[i]].shape;
        int bad = !f || !fs || solids_match(A, B, f, f + m, f + 2 * m, fs, m, step, h, 2 * rsnap, so, tv);
        free(f), free(fs);
        if (bad) goto done;
    }
    for (int i = 0; (tones || A->kind) && i < SA.n; i++)
        if (clsA[i] > 0) clsA[i] = IB_ALONE;
    for (int i = 0; i < SA.n; i++) {
        snap[i] = SB.n ? grid_nnb(&gb, SB.p, SB.t, clsB, clsA[i], SB.bar, SA.bar[i], SB.sd, side_at(&SA, i), y[i],
                                  prot(SA.t[i], rot[i].x, rot[i].y), rsnap, 0.5)
                       : -1;
        mt[i] = 0;
    }
    /* a line's samples are kept on B only in runs that stay on one line of B for at least a
     * line spacing (h): a sample that jumps to a neighbouring line of B is noise, not a match */
    {
        for (int s = 0; s < SA.nsub; s++) {
            int cnt = SA.sn[s], o = SA.s0[s], need = run_need(cnt, h, step);
            for (int k = 0; k < cnt;) {
                if (snap[o + k] < 0) {
                    k++;
                    continue;
                }
                int sbj = SB.sub[snap[o + k]], last = k;
                for (int e = k + 1; e < cnt; e++) {
                    int j = snap[o + e];
                    if (j >= 0 && SB.sub[j] != sbj) break;
                    if (j < 0 && e - last > 2) break;
                    if (j >= 0) last = e;
                }
                int ok = last - k + 1 >= need;
                for (int z = k; z <= last; z++)
                    if (snap[o + z] >= 0) mt[o + z] = (unsigned char)ok;
                k = last + 1;
            }
        }
        /* and a line whose kept samples sit, in the middle, half the snapping reach or more off
         * where the field put them is paired with the wrong line: it is not paired */
        {
            double *r = malloc(sizeof(double) * (size_t)(SA.n + 1));
            if (!r) goto done;
            for (int s = 0; s < SA.nsub; s++) {
                int cnt = SA.sn[s], o = SA.s0[s], m = 0;
                for (int k = 0; k < cnt; k++)
                    if (mt[o + k]) r[m++] = pd2(SB.p[snap[o + k]], y[o + k]);
                if (!m) continue;
                qsort(r, (size_t)m, sizeof(double), cmp_dbl);
                if (r[m / 2] >= 0.25 * rsnap * rsnap)
                    for (int k = 0; k < cnt; k++) mt[o + k] = 0;
            }
            free(r);
        }
    }
    /* a line pairs with one line of B where it can: a kept sample that snapped to another line of
     * B than the one most of the line's samples snapped to goes to that line instead, when it is
     * within twice the snapping reach there (the top of an eye is not the lid drawn just over it,
     * though the field leaned the eye's top up onto the lid). Where that line is further (a line
     * of A that B draws as two, split at a junction) it stays. And a sample so moved that joins
     * no run on that line long enough to keep (run_need; gaps of two or fewer bridged) goes back
     * where it was: the few samples at the end of a piece of B that B's main line reached across
     * a gap, moved onto it, were left alone on it when the main line's own run went (a stretch of
     * the line pressed onto a short stroke), and the line was drawn on to them and back, a knot
     * (the top of a head in c35 5 to 7). So does a run on a stroke of B that carries the main one
     * on, end to end (runs_joined): the one line of A, drawn as two. */
    {
        int *cs = malloc(sizeof(int) * 2 * (size_t)(SA.n + 1)), *old = malloc(sizeof(int) * (size_t)(SA.n + 1));
        int *r0 = malloc(sizeof(int) * (size_t)(SA.n + 1)), *r1 = malloc(sizeof(int) * (size_t)(SA.n + 1));
        unsigned char *stay = malloc((size_t)SA.n + 1);
        if (!cs || !old || !r0 || !r1 || !stay) {
            free(cs), free(old), free(r0), free(r1), free(stay);
            goto done;
        }
        for (int s = 0; s < SA.nsub; s++) {
            int cnt = SA.sn[s], o = SA.s0[s], nd = 0;
            for (int k = 0; k < cnt; k++) {
                if (!mt[o + k]) continue;
                int b = SB.sub[snap[o + k]], z = 0;
                while (z < nd && cs[2 * z] != b) z++;
                if (z == nd) cs[2 * nd] = b, cs[2 * nd + 1] = 0, nd++;
                cs[2 * z + 1]++;
            }
            if (nd < 2) continue;
            int D = cs[0], dc = cs[1];
            for (int z = 1; z < nd; z++)
                if (cs[2 * z + 1] > dc || (cs[2 * z + 1] == dc && cs[2 * z] < D)) D = cs[2 * z], dc = cs[2 * z + 1];
            int bo = SB.s0[D], bn = SB.sn[D], nr = 0;
            for (int k = 0; k < cnt; k++) old[o + k] = -1;
            /* the runs (gaps of two or fewer bridged), and which of them carry D on: from those on D
             * onward along the line, then back */
            memset(stay, 0, (size_t)cnt);
            for (int k = 0; k < cnt && SA.per[s] <= 0; k++) {
                if (!mt[o + k]) continue;
                int sb = SB.sub[snap[o + k]];
                r0[nr] = r1[nr] = k;
                for (int e = k + 1; e < cnt && e - r1[nr] <= 3; e++) {
                    if (!mt[o + e]) continue;
                    if (SB.sub[snap[o + e]] != sb) break;
                    r1[nr] = e;
                }
                k = r1[nr++];
            }
            for (int back = 0; back < 2; back++)
                for (int z = 0; z + 1 < nr; z++) {
                    int u = back ? nr - 2 - z : z, w = back ? u + 1 : u, x = back ? u : u + 1; /* w holds; x, next to it? */
                    if ((SB.sub[snap[o + r0[w]]] != D && !stay[r0[w]]) || SB.sub[snap[o + r0[x]]] == D || r0[u + 1] - r1[u] > 3) continue;
                    if (runs_joined(&SB, snap, o + r0[u], o + r1[u], o + r0[u + 1], o + r1[u + 1], 2 * step))
                        memset(stay + r0[x], 1, (size_t)(r1[x] - r0[x] + 1));
                }
            for (int k = 0; k < cnt; k++) {
                int i = o + k;
                if (!mt[i] || SB.sub[snap[i]] == D || stay[k]) continue;
                pt ta = prot(SA.t[i], rot[i].x, rot[i].y);
                double bd = 4 * rsnap * rsnap;
                int bj = -1;
                for (int j = bo; j < bo + bn; j++) {
                    double d = pd2(SB.p[j], y[i]);
                    if (d < bd && !(SA.bar[i] & SB.bar[j]) && fabs(pdot(SB.t[j], ta)) >= 0.5) bd = d, bj = j;
                }
                if (bj >= 0) old[i] = snap[i], snap[i] = bj;
            }
            /* the runs on D, a closed line read from its longest gap or else from a change of
             * partner (as order_runs reads it): the moves into one too short go back */
            int need = run_need(cnt, h, step), k0 = 0;
            if (SA.per[s] > 0) {
                int bl = 0;
                k0 = -1;
                for (int k = 0; k < cnt; k++) {
                    if (mt[o + k] || !mt[o + (k + cnt - 1) % cnt]) continue;
                    int l = 0;
                    while (l < cnt && !mt[o + (k + l) % cnt]) l++;
                    if (l > bl) bl = l, k0 = k;
                }
                for (int k = 0; k < cnt && k0 < 0; k++) {
                    int kp = (k + cnt - 1) % cnt;
                    if (mt[o + k] && mt[o + kp] && SB.sub[snap[o + k]] != SB.sub[snap[o + kp]]) k0 = k;
                }
                if (k0 < 0) continue;
            }
            for (int q = 0; q < cnt;) {
                int k = (k0 + q) % cnt;
                if (!mt[o + k] || SB.sub[snap[o + k]] != D) {
                    q++;
                    continue;
                }
                int lq = q;
                for (int e = q + 1; e < cnt; e++) {
                    int ke = (k0 + e) % cnt;
                    if (mt[o + ke] && SB.sub[snap[o + ke]] != D) break;
                    if (!mt[o + ke] && e - lq > 2) break;
                    if (mt[o + ke]) lq = e;
                }
                if (lq - q + 1 < need)
                    for (int z = q; z <= lq; z++) {
                        int i = o + (k0 + z) % cnt;
                        if (old[i] >= 0) snap[i] = old[i];
                    }
                q = lq + 1;
            }
        }
        free(cs), free(old), free(r0), free(r1), free(stay);
    }
    /* each kept run laid along its line of B in order: the samples' partners chosen again by
     * dynamic programming, B's index moving on by 0, 1 or 2 samples for each sample of A (one
     * way along the line, the run's), within a band about the first snaps, the partners as near
     * as they can be to where the field put the samples. A partner the field pulled back along
     * the line (so the line would fold over itself between the keys) is laid in its place. Only
     * the runs that go along their line of B in one order are kept, before and after. */
    if (order_runs(&SA, &SB, snap, mt)) goto done;
    if (align_runs(&SA, &SB, y, snap, mt, step, NULL)) goto done;
    /* each kept run grown along its line of B, sample by sample, while the next sample of A,
     * carried by the run's own motion (the similarity of its last few samples), lands within
     * half the snapping reach of the next samples of that same line: a strand that holds still
     * stays matched to its tip, though the field round a moving eye just below leaned it over */
    {
        int K = (int)ceil(h / step);
        if (K < 3) K = 3;
        pt *qa = malloc(sizeof(pt) * (size_t)(K + 1)), *qb = malloc(sizeof(pt) * (size_t)(K + 1));
        if (!qa || !qb) {
            free(qa), free(qb);
            goto done;
        }
        double r2 = 0.25 * rsnap * rsnap;
        for (int sa = 0; sa < SA.nsub; sa++) {
            int cnt = SA.sn[sa], o = SA.s0[sa], cl = SA.per[sa] > 0;
            if (cnt < 2) continue;
            for (int dir = -1; dir <= 1; dir += 2)
                for (int k = 0; k < cnt; k++) {
                    int nx = k + dir;
                    if (cl) nx = (nx + cnt) % cnt;
                    else if (nx < 0 || nx >= cnt) continue;
                    if (!mt[o + k] || mt[o + nx]) continue;
                    /* the run's last K samples (back from k) and where they landed */
                    int q = 0, sbj = SB.sub[snap[o + k]];
                    for (int z = 0, i = k; z < K; z++) {
                        if (!mt[o + i] || SB.sub[snap[o + i]] != sbj) break;
                        qa[q] = SA.p[o + i], qb[q] = SB.p[snap[o + i]], q++;
                        i -= dir;
                        if (cl) i = (i + cnt) % cnt;
                        else if (i < 0 || i >= cnt) break;
                        if (i == k) break;
                    }
                    if (q < 2) continue;
                    simil S = procrustes(qa, qb, NULL, q, 0.5, 2);
                    double sm = sqrt(S.lr * S.lr + S.li * S.li);
                    int jp = snap[o + k], bo = SB.s0[sbj], bcl = SB.per[sbj] > 0, bn = bcl ? SB.per[sbj] : SB.sn[sbj];
                    /* the way the run goes along B's line: over its last K samples (one step can
                     * go either way where the pairing stood still) */
                    int db = 0;
                    for (int z = 0, i = k, prevb = jp; z < q - 1; z++) {
                        i -= dir;
                        if (cl) i = (i + cnt) % cnt;
                        int d1 = prevb - snap[o + i];
                        if (bcl && d1 > bn / 2) d1 -= bn;
                        if (bcl && d1 < -bn / 2) d1 += bn;
                        db += d1, prevb = snap[o + i];
                    }
                    if (db == 0) continue;
                    int bdir = db > 0 ? 1 : -1;
                    for (int i = nx, steps = 0; !mt[o + i] && steps < cnt; steps++) {
                        pt pr = sim_apply(&S, SA.p[o + i]), ta = prot(SA.t[o + i], S.lr / sm, S.li / sm);
                        int bj = -1;
                        double bd = r2;
                        for (int dz = 1; dz <= 2; dz++) {
                            int jj = jp - bo + bdir * dz;
                            if (bcl) jj = ((jj % bn) + bn) % bn;
                            else if (jj < 0 || jj >= bn) continue;
                            double d = pd2(SB.p[bo + jj], pr);
                            if (d < bd && !(SA.bar[o + i] & SB.bar[bo + jj]) && fabs(pdot(SB.t[bo + jj], ta)) >= 0.5) bd = d, bj = bo + jj;
                        }
                        if (bj < 0) break;
                        snap[o + i] = bj, mt[o + i] = 1, jp = bj;
                        i += dir;
                        if (cl) i = (i + cnt) % cnt;
                        else if (i < 0 || i >= cnt) break;
                    }
                }
        }
        free(qa), free(qb);
    }
    /* each run's partners evened out along its line of B: the place along B fitted by a straight
     * line through its neighbours' places, weighted by a Gaussian two line spacings wide, so the
     * pairing does not slide to and fro along a line that only moved (a ring's points bunched on
     * one side and spread on the other, by the pull of a line near it), while a line that
     * stretches more in one part than another keeps that */
    if (order_runs(&SA, &SB, snap, mt)) goto done;
    if (evenout_runs(&SA, &SB, snap, mt, h / step, NULL)) goto done;
    /* a line that runs from one line of B onto another that B's tracer joined to its end (a line
     * of A that B draws as two strokes, end to end) runs along both, through the joint. The pairing
     * above keeps a line to one partner, so the samples by the joint were moved onto the first
     * stroke and pressed onto its end, and the second stroke's run began a stretch further on: the
     * line was drawn straight across that stretch, and the second stroke's start was drawn by
     * nothing paired, so it came in at the middle drawing beside the line (a cheek in c35 5 to 7).
     * So between two runs of a line on two strokes with ends within two steps of each other, the
     * first run coming to that end and the second going on away from it, the samples from the
     * first of those pressed with the first run's last partner to the last of those pressed with
     * the second run's first partner are laid evenly along the two strokes, through the joint,
     * where B's index moves on by two samples at most for each sample of A and the line runs the
     * strokes' way (the mean of the cosines between them a half or more). Not evened out again:
     * that would draw the start of the second stroke back off the joint. */
    {
        int *r0 = malloc(sizeof(int) * (size_t)(SA.n + 1)), *r1 = malloc(sizeof(int) * (size_t)(SA.n + 1)), *jj = malloc(sizeof(int) * (size_t)(SA.n + 1));
        if (!r0 || !r1 || !jj) {
            free(r0), free(r1), free(jj);
            goto done;
        }
        for (int s = 0; s < SA.nsub; s++) {
            int cnt = SA.sn[s], o = SA.s0[s], nr = 0;
            if (cnt < 2 || SA.per[s] > 0) continue;
            /* the line's runs: its kept samples on one line of B, gaps of two or fewer bridged */
            for (int k = 0; k < cnt;) {
                if (!mt[o + k]) {
                    k++;
                    continue;
                }
                int sb = SB.sub[snap[o + k]], last = k;
                for (int e = k + 1; e < cnt; e++) {
                    if (!mt[o + e]) {
                        if (e - last > 2) break;
                        continue;
                    }
                    if (SB.sub[snap[o + e]] != sb) break;
                    last = e;
                }
                r0[nr] = k, r1[nr] = last, nr++;
                k = last + 1;
            }
            for (int z = 0; z + 1 < nr; z++) {
                int a1 = o + r1[z], a2 = o + r0[z + 1], P = SB.sub[snap[a1]], Q = SB.sub[snap[a2]];
                if (P == Q || SB.per[P] > 0 || SB.per[Q] > 0) continue;
                /* the joint: the nearest two ends, one of each stroke, within two steps */
                int pe[2] = {SB.s0[P], SB.s0[P] + SB.sn[P] - 1}, qe[2] = {SB.s0[Q], SB.s0[Q] + SB.sn[Q] - 1}, EP = -1, EQ = -1;
                double bd = 4 * step * step;
                for (int u = 0; u < 2; u++)
                    for (int v = 0; v < 2; v++) {
                        double d = pd2(SB.p[pe[u]], SB.p[qe[v]]);
                        if (d <= bd) bd = d, EP = pe[u], EQ = qe[v];
                    }
                if (EP < 0) continue;
                int a = a1, b = a2;
                while (a - 1 >= o + r0[z] && mt[a - 1] && snap[a - 1] == snap[a1]) a--;
                while (b + 1 <= o + r1[z + 1] && mt[b + 1] && snap[b + 1] == snap[a2]) b++;
                /* no fold: the first run comes toward the joint, the second goes on away from it */
                int dp = EP - snap[a], dq = snap[b] - EQ, w1 = snap[a] - snap[o + r0[z]], w2 = snap[o + r1[z + 1]] - snap[b];
                if ((dp && w1 && (dp > 0) != (w1 > 0)) || (dq && w2 && (dq > 0) != (w2 > 0))) continue;
                int lp = abs(dp), lq = abs(dq), L = lp + lq + 1, n = b - a;
                if (n < 1 || L > 2 * n) continue;
                double dot = 0;
                for (int i = 0; i <= n; i++) {
                    int pos = (int)floor((double)i * L / n + 0.5);
                    int j = pos <= lp ? snap[a] + (dp > 0 ? pos : -pos) : EQ + (dq > 0 ? pos - lp - 1 : lp + 1 - pos);
                    jj[i] = j;
                    dot += fabs(pdot(prot(SA.t[a + i], rot[a + i].x, rot[a + i].y), SB.t[j]));
                }
                if (dot < 0.5 * (n + 1)) continue;
                for (int i = 0; i <= n; i++) snap[a + i] = jj[i], mt[a + i] = 1;
            }
        }
        free(r0), free(r1), free(jj);
    }
    /* a line whose pairing tears near the key gives up the run that is another line's, and the end
     * that frees goes on with the line (tear_runs, lay_torn_ends) */
    {
        unsigned char *torn = calloc((size_t)SA.nsub + 1, 1);
        int bad = !torn || tear_runs(&SA, &SB, &gb, clsA, clsB, y, step, rsnap, snap, mt, torn) ||
                  lay_torn_ends(&SA, &SB, clsA, clsB, rot, step, h, torn, snap, mt);
        free(torn);
        if (bad) goto done;
    }
    /* a line of B drawn on past its partner's end: the run spread out to the end (stretch_ends) */
    unsigned char *stay = dropA;
    if (neye) { /* (but for an eye under a lid that stays: there the rest is behind the lid) */
        if (!(stay = malloc((size_t)SA.nsub + 1))) goto done;
        for (int s = 0; s < SA.nsub; s++) stay[s] = dropA[s] || (goA[s] && !lsub[s]);
    }
    int failed = stretch_ends(&SA, &SB, clsA, clsB, rot, lsub, stay, cov, step, snap, mt);
    if (stay != dropA) free(stay);
    if (failed) goto done;
    /* a line's end that turns over between the keys drawn anew, not swung round (unflip_runs);
     * the rest of each line it cut laid along its partner again */
    {
        unsigned char *chg = calloc((size_t)SA.nsub + 1, 1);
        int bad = !chg || unflip_runs(&SA, &SB, snap, mt, chg), any = 0;
        for (int s = 0; !bad && s < SA.nsub; s++) any |= chg[s];
        if (any) bad = align_runs(&SA, &SB, y, snap, mt, step, chg) || evenout_runs(&SA, &SB, snap, mt, h / step, chg);
        free(chg);
        if (bad) goto done;
    }
    /* a feature drawn anew (an eye shut in one key, open in the other, that is no lid): the
     * lines round it are not paired across it */
    {
        unsigned char *rda = calloc((size_t)SA.nsub + 1, 1), *rdb = calloc((size_t)SB.nsub + 1, 1);
        int bad = !rda || !rdb;
        if (!bad && SA.n && SB.n) bad = redrawn_features(A, B, &SA, &SB, clsA, clsB, step, h, y, snap, mt, lsub, dropA, rda, rdb);
        for (int s = 0; !bad && s < SA.nsub; s++)
            if (SA.sn[s] && clsA[SA.s0[s]] == IB_ALONE) rda[s] = 1;
        /* lines of A that would vanish: fitted again on their own (refit_lines) */
        if (!bad && SA.n && SB.n) bad = refit_lines(&SA, &SB, &gb, clsA, clsB, cov, lsub, dropA, rda, rdb, step, h, y, rot, snap, mt);
        free(rda), free(rdb);
        if (bad) goto done;
    }
    /* an eye both keys show and draw too differently to be drawn as one: a line of it pairs only with
     * the same line of the other key, four fifths of either on the other (its lower lid), and what
     * else it reaches is by chance (one half of an iris on part of another) */
    for (int s = 0; s < SA.nsub; s++) {
        int cnt = SA.sn[s], o = SA.s0[s];
        for (int k = 0; k < cnt && !lsub[s]; k++) {
            int p = mt[o + k] ? SB.sub[snap[o + k]] : -1, on = 0, back = 0, pc, po;
            if (p < 0 || !(eyA[s] || eyB[p])) continue;
            pc = SB.sn[p], po = SB.s0[p];
            for (int i = o; i < o + cnt; i++) on += mt[i] && SB.sub[snap[i]] == p;
            for (int j = po; j < po + pc; j++)
                for (int i = o; i < o + cnt; i++)
                    if (mt[i] && SB.sub[snap[i]] == p && abs(snap[i] - j) <= 2) {
                        back++;
                        break;
                    }
            if (5 * on >= 4 * cnt && 5 * back >= 4 * pc) break;
            for (int i = o; i < o + cnt; i++)
                if (mt[i] && SB.sub[snap[i]] == p) mt[i] = 0;
        }
    }
    /* an end of a line, three samples at most, that lies on one point along another line of B than the
     * rest only passes it by (the corner of a shut lid, by the end of the crease over the open one):
     * it has no counterpart */
    for (int s = 0; s < SA.nsub; s++) {
        int cnt = SA.sn[s], o = SA.s0[s];
        if (!cnt || lsub[s] || dropA[s] || SA.closed[s]) continue;
        for (int side = 0; side < 2; side++) {
            int a = side ? cnt - 1 : 0, d = side ? -1 : 1, r = 0;
            while (a >= 0 && a < cnt && !mt[o + a]) a += d;
            if (a < 0 || a >= cnt) break;
            int j = snap[o + a], p = SB.sub[j], pa = j - SB.s0[p];
            while (a + r * d >= 0 && a + r * d < cnt && mt[o + a + r * d] && snap[o + a + r * d] == j) r++;
            int n = a + r * d; /* the next sample, on another line or on none */
            if (r > 3 || n < 0 || n >= cnt || (mt[o + n] && SB.sub[snap[o + n]] == p) || SB.closed[p] || pa < 3 || pa > SB.sn[p] - 4) continue;
            for (int k = 0; k < r; k++) mt[o + a + k * d] = 0;
        }
    }
    /* a line of A too little of which landed on B vanishes (below): what it reached of B is B's
     * own, drawn as a line only B has, not left to a line that is gone (else that part of B is
     * drawn by nothing until the key) */
    for (int s = 0; s < SA.nsub; s++) {
        int cnt = SA.sn[s], o = SA.s0[s], nm = 0;
        if (!cnt || lsub[s]) continue;
        for (int k = 0; k < cnt; k++) nm += mt[o + k];
        if (nm && !line_pairs(nm, cnt)) memset(mt + o, 0, (size_t)cnt);
    }
    /* a stretch inside a line of B that no line reaches, between two that are: the ends on either
     * side drawn out along it to meet (stretch_gaps) */
    if (stretch_gaps(&SA, &SB, clsA, clsB, rot, lsub, dropA, cov, step, snap, mt)) goto done;
    part_runs(A, &SA, &SB, lsub, dropA, step, h, y, snap, mt);
    /* B's samples that A's lines reach (with short gaps along a line bridged) */
    for (int i = 0; i < SA.n; i++) {
        if (!mt[i]) continue;
        int j = snap[i];
        cov[j] = 1;
        int nx = i + 1;
        if (nx < SA.n && SA.sub[nx] == SA.sub[i] && mt[nx] && SB.sub[snap[nx]] == SB.sub[j]) {
            int a = j, b = snap[nx];
            int sb = SB.sub[j], o = SB.s0[sb], cnt = SB.sn[sb];
            int fw = ((b - a) % cnt + cnt) % cnt, bw = ((a - b) % cnt + cnt) % cnt;
            int closed = B->sp[sb].closed;
            if (!closed) {
                fw = b >= a ? b - a : 1 << 30;
                bw = a >= b ? a - b : 1 << 30;
            }
            if (fw <= 4)
                for (int k = 0; k <= fw; k++) cov[o + ((a - o + k) % cnt)] = 1;
            else if (bw <= 4)
                for (int k = 0; k <= bw; k++) cov[o + ((b - o + k) % cnt)] = 1;
        }
    }
    /* where B's samples were in A: the field's displacements near them, taken back (a lid's
     * samples aside: they went where the other key's lid is, not where the eye went) */
    for (int i = 0; i < SA.n; i++) gcl[i] = clsA[i] == -2;
    if (grid_build(&gy, y, SA.n, fmax(4 * step, diag / 200))) goto done;
    {
        double sg = fmax(0.0125 * diag, 3 * step);
        for (int j = 0; j < SB.n; j++) {
            /* the displacement of the nearest sample of A where it landed, averaged nearby */
            int i = SA.n ? grid_nn(&gy, y, NULL, gcl, 0, SB.p[j], P(0, 0), 3 * sg, 0) : -1;
            if (i < 0) {
                /* the similarity undone */
                double den = gs.lr * gs.lr + gs.li * gs.li;
                double qx = SB.p[j].x - gs.tx, qy = SB.p[j].y - gs.ty;
                yb[j] = P((gs.lr * qx + gs.li * qy) / den, (gs.lr * qy - gs.li * qx) / den);
                continue;
            }
            yb[j] = psub(SB.p[j], psub(y[i], SA.p[i]));
        }
    }
    /* the lids that stay over an eye that looks aside, where they are paired along three quarters */
    if (neye) {
        int *ix = malloc(sizeof(int) * (size_t)(SA.n + SB.n + 1)), bad = !ix || !(lc = calloc(2 * (size_t)neye + 2, sizeof(lidcurve)));
        for (int e = 1; e <= neye && !bad; e++) {
            int n = 0, on = 0;
            for (int i = 0; i < SA.n; i++)
                if (stA[i] == e) ix[n++] = i, on += mt[i];
            if (4 * on < 3 * n || !n) continue;
            bad = lid_curve(SA.p, ix, n, step, &lc[2 * e]);
            n = 0;
            for (int j = 0; j < SB.n; j++)
                if (stB[j] == e) ix[n++] = j;
            bad |= n && lid_curve(SB.p, ix, n, step, &lc[2 * e + 1]);
            if (!lc[2 * e].n || !lc[2 * e + 1].n) lc[2 * e].n = lc[2 * e + 1].n = 0;
        }
        free(ix);
        if (bad) goto done;
    }
    /* A's lines: pairs, or lines only A has */
    for (int s = 0; s < SA.nsub; s++) {
        int cnt = SA.sn[s], o = SA.s0[s];
        trA[s] = 0;
        if (!cnt || dropA[s] == 1 || (A->kind && A->kind[A->sp[s].shape] == K_SOLID)) continue;
        int nm = 0;
        for (int k = 0; k < cnt; k++) nm += mt[o + k];
        const subp *q = &A->sp[s];
        track *t = tv_add(tv);
        if (!t || track_alloc(t, cnt)) goto done;
        t->closed = q->closed;
        t->sa = q->shape, t->eye = goA[s];
        for (int k = 0; k < cnt; k++) t->pa[k] = SA.p[o + k];
        if (dropA[s]) { /* half an iris, drawn by B's whole one: it says how the eye moves */
            t->hide = 1;
            for (int k = 0; k < cnt; k++) t->pb[k] = y[o + k];
            continue;
        }
        if (lsub[s]) { /* a lid: its partners along the other key's lid, evened out */
            /* what hangs under a lid that shuts (lsh -1) is a line only A has, which the lid covers as
             * it comes down: a subpath that hangs whole (an iris drawn heavy), and a run of two samples
             * or more at either end of an open one (the lid's end running down round the iris), drawn
             * from the lid's sample it hangs from */
            int hh = 0, ht = 0;
            while (hh < cnt && lsh[o + hh] < 0) hh++;
            if (hh == cnt) {
                t->kind = TK_VANISH;
                for (int k = 0; k < cnt; k++) t->pb[k] = y[o + k];
                continue;
            }
            while (lsh[o + cnt - 1 - ht] < 0) ht++;
            if (q->closed || hh < 2) hh = 0;
            if (q->closed || ht < 2) ht = 0;
            if (hh + ht) {
                size_t ti = (size_t)(t - tv->t);
                for (int side = 0; side < 2; side++) {
                    int len = side ? ht : hh, r0 = side ? cnt - ht - 1 : 0;
                    if (!len) continue;
                    track *v = tv_add(tv);
                    if (!v || track_alloc(v, len + 1)) goto done;
                    v->kind = TK_VANISH;
                    v->sa = q->shape;
                    for (int k = 0; k <= len; k++) v->pa[k] = SA.p[o + r0 + k], v->pb[k] = y[o + r0 + k];
                }
                t = &tv->t[ti]; /* tv_add may have moved the tracks */
                o += hh, cnt -= hh + ht;
                memmove(t->pa, t->pa + hh, sizeof(pt) * (size_t)cnt);
                t->n = cnt;
            }
            t->kind = TK_PAIR;
            t->lid = lsub[s] & 3, t->half = lsub[s] >> 2;
            int bc = 0;
            for (int k = 0; k < cnt; k++) {
                if (lsh[o + k] < 0) continue;
                int c = 0;
                for (int k2 = 0; k2 < cnt; k2++) c += lsh[o + k2] == lsh[o + k];
                if (c > bc || (c == bc && lsh[o + k] < t->sb)) bc = c, t->sb = lsh[o + k];
            }
            for (int k = 0; k < cnt; k++) t->pb[k] = lpb[o + k];
            if (track_looks(t, B, lsh + o, cnt)) goto done;
            for (int pass = 0; pass < 3 && cnt > 2; pass++) {
                pt pv = t->pb[0];
                for (int k = 1; k + 1 < cnt; k++) {
                    pt c = t->pb[k];
                    t->pb[k] = P(c.x * 0.5 + (pv.x + t->pb[k + 1].x) * 0.25, c.y * 0.5 + (pv.y + t->pb[k + 1].y) * 0.25);
                    pv = c;
                }
            }
            t->h0 = 0;
            t->t0 = cnt - 1;
            continue;
        }
        const lidcurve *lo = lc && goA[s] && lc[2 * goA[s]].n && !A->sh[q->shape].fill ? &lc[2 * goA[s]] : NULL;
        if (!line_pairs(nm, cnt)) {
            t->kind = TK_VANISH, t->lk = lkA[s];
            for (int k = 0; k < cnt; k++) t->pb[k] = y[o + k];
            if (lo && under_alone(t, t->pa, lo, t->pb, lo + 1, 1) < 0) goto done;
            continue;
        }
        t->kind = TK_PAIR;
        for (int k = 0; k < cnt && !t->edge && lc && !q->closed; k++) {
            int e = stA[o + k];
            if (!e || !lc[2 * e].n) continue;
            if (!(t->edge = calloc((size_t)cnt + 1, 1))) goto done;
            t->over = e;
            for (int i = k; i < cnt; i++) t->edge[i] = stA[o + i] == e;
        }
        if (!q->closed) trA[s] = tv->n;
        /* the B shape most of the samples landed on */
        int bestsh = -1, bestc = 0;
        for (int k = 0; k < cnt; k++) {
            if (!mt[o + k]) continue;
            int sh = B->sp[SB.sub[snap[o + k]]].shape, c = 0;
            for (int k2 = 0; k2 < cnt; k2++)
                if (mt[o + k2] && B->sp[SB.sub[snap[o + k2]]].shape == sh) c++;
            if (c > bestc) bestc = c, bestsh = sh;
            if (bestc * 2 > nm) break;
        }
        t->sb = bestsh;
        if (lo && !B->sh[bestsh].fill) {
            int z = 0;
            while (z < SB.nsub && goB[z] != goA[s]) z++;
            z = z < SB.nsub ? under_lid(t, B, &SA, s, &SB, snap, mt, cov, moveB[z], lo, lo + 1, step, h) : 0;
            if (z < 0) goto done;
            if (z) {
                trA[s] = 0;
                continue;
            }
        }
        for (int k = 0; k < cnt; k++) t->pb[k] = mt[o + k] ? SB.p[snap[o + k]] : y[o + k];
        /* snapped points jitter between neighbours: smooth them along the line, but not across where it
         * parts */
        pt *tmp = malloc(sizeof(pt) * (size_t)cnt);
        if (!tmp) goto done;
        for (int pass = 0; pass < 3; pass++) {
            for (int k = 0; k < cnt; k++) {
                int a = k - 1, b = k + 1;
                if (q->closed) a = (a + cnt) % cnt, b %= cnt;
                if (a < 0 || b >= cnt || (snap[o + k] != IB_PART && (snap[o + a] == IB_PART || snap[o + b] == IB_PART))) {
                    tmp[k] = t->pb[k];
                    continue;
                }
                tmp[k] = P(t->pb[k].x * 0.5 + (t->pb[a].x + t->pb[b].x) * 0.25, t->pb[k].y * 0.5 + (t->pb[a].y + t->pb[b].y) * 0.25);
            }
            memcpy(t->pb, tmp, sizeof(pt) * (size_t)cnt);
        }
        free(tmp);
        t->h0 = 0;
        t->t0 = cnt - 1;
        if (!q->closed) {
            while (t->h0 < cnt - 1 && !mt[o + t->h0]) t->h0++;
            while (t->t0 > 0 && !mt[o + t->t0]) t->t0--;
            if (t->t0 < t->h0) t->h0 = 0, t->t0 = cnt - 1;
        }
        int st0 = 0;
        if (q->closed && !A->sh[q->shape].fill) {
            /* a ring paired along part of its length only (with an open line, or with part of a
             * line): its samples without a partner went where the field put them and were drawn
             * to the second key, which has nothing there, and went only at the key (a ring the
             * second key draws as a C was pressed into a D, the bar across the C's mouth gone at
             * once at the key). So it is opened at its longest stretch without a partner, four
             * samples or more, and the samples beside that stretch pressed onto one end of an
             * open line of B go with it (all but the one furthest from it). That stretch is then
             * the first key's alone, as the ends of a line paired along part of it are: it rides
             * the lines round it and goes at the middle drawing, and the first key's half draws
             * the ring whole and closed */
            int bl = 0, bs = -1;
            for (int k = 0; k < cnt; k++) {
                if (mt[o + k] || !mt[o + (k + cnt - 1) % cnt]) continue;
                int l = 0;
                while (l < cnt && !mt[o + (k + l) % cnt]) l++;
                if (l > bl) bl = l, bs = k;
            }
            if (bs >= 0 && bl >= 4 && bl < cnt) {
                for (int side = 0; side < 2; side++)
                    for (;;) {
                        int c = side ? (bs + bl) % cnt : (bs + cnt - 1) % cnt, c2 = side ? (bs + bl + 1) % cnt : (bs + cnt - 2) % cnt;
                        if (bl + 2 >= cnt || !mt[o + c] || !mt[o + c2] || snap[o + c] != snap[o + c2]) break;
                        int sj = SB.sub[snap[o + c]], j = snap[o + c] - SB.s0[sj];
                        if (SB.per[sj] > 0 || (j != 0 && j != SB.sn[sj] - 1)) break;
                        if (!side) bs = c;
                        bl++;
                    }
                int st = (bs + bl) % cnt;
                pt *ra = malloc(sizeof(pt) * 2 * (size_t)cnt);
                if (!ra) goto done;
                for (int k = 0; k < cnt; k++) ra[k] = t->pa[(st + k) % cnt], ra[cnt + k] = t->pb[(st + k) % cnt];
                memcpy(t->pa, ra, sizeof(pt) * (size_t)cnt), memcpy(t->pb, ra + cnt, sizeof(pt) * (size_t)cnt);
                free(ra);
                t->closed = 0, t->ring = 1, t->t0 = cnt - 1 - bl, st0 = st;
            }
        }
        for (int k = 0; k < cnt; k++) {
            int i = o + (st0 + k) % cnt;
            at[k] = mt[i] ? B->sp[SB.sub[snap[i]]].shape : snap[i] == IB_PART ? IB_PART : -1;
        }
        if (track_looks(t, B, at, (int)ceil(h / step))) goto done;
    }
    /* what of an eye's outline runs along a lid that stays over it is the lid's */
    for (int j = 0; j < SB.n && lc; j++) {
        int e = goB[SB.sub[j]];
        if (e && lc[2 * e].n && SB.closed[SB.sub[j]] && !B->sh[B->sp[SB.sub[j]].shape].fill && lid_along(&lc[2 * e + 1], SB.p[j], SB.t[j])) cov[j] = 1;
    }
    /* B's lines (or parts) that no line of A reached: lines only B has. rev: a sample of A that leads
     * to each of B's */
    for (int j = 0; j < SB.n; j++) rev[j] = -1;
    for (int i = 0; i < SA.n; i++)
        if (mt[i]) rev[snap[i]] = i;
    for (int s = 0; s < SB.nsub; s++) {
        int cnt = SB.sn[s], o = SB.s0[s];
        if (!cnt || (B->kind && B->kind[B->sp[s].shape] == K_SOLID)) continue;
        const subp *q = &B->sp[s];
        if (dropB[s]) { /* half an iris, drawn by A's whole one */
            track *t = tv_add(tv);
            if (!t || track_alloc(t, cnt)) goto done;
            t->hide = 1, t->closed = q->closed, t->sb = q->shape, t->eye = goB[s];
            for (int k = 0; k < cnt; k++) t->pb[k] = SB.p[o + k], t->pa[k] = psub(SB.p[o + k], moveB[s]);
            continue;
        }
        int nc = 0;
        for (int k = 0; k < cnt; k++) nc += cov[o + k];
        if (nc == 0) { /* a whole new line */
            track *t = tv_add(tv);
            if (!t || track_alloc(t, cnt)) goto done;
            t->kind = TK_APPEAR;
            t->closed = q->closed;
            t->sb = q->shape, t->eye = goB[s];
            t->ord = t->lk = ordB[s];
            for (int k = 0; k < cnt; k++) t->pb[k] = SB.p[o + k], t->pa[k] = yb[o + k];
            if (lc && t->eye && lc[2 * t->eye].n && !B->sh[q->shape].fill) {
                for (int k = 0; k < cnt; k++) t->pa[k] = psub(SB.p[o + k], moveB[s]);
                if (under_alone(t, t->pb, &lc[2 * t->eye + 1], t->pa, &lc[2 * t->eye], 2) < 0) goto done;
            }
            continue;
        }
        if (nc == cnt) continue;
        /* runs of uncovered samples, four or more long */
        int start = 0;
        if (q->closed) /* begin the scan just after a covered sample */
            while (!cov[o + start]) start++;
        for (int k = 0; k < cnt;) {
            int i = q->closed ? (start + k) % cnt : k;
            if (cov[o + i]) {
                k++;
                continue;
            }
            int len = 0;
            while (k + len < cnt && !cov[o + (q->closed ? (start + k + len) % cnt : k + len)]) len++;
            if (len >= 4) {
                track *t = tv_add(tv);
                int ext0 = q->closed || i > 0, ext1 = q->closed || k + len < cnt; /* a covered neighbour on each side */
                int n2 = len + ext0 + ext1;
                if (!t || track_alloc(t, n2)) goto done;
                t->kind = TK_APPEAR;
                t->closed = 0;
                t->sb = q->shape;
                for (int k2 = 0; k2 < n2; k2++) {
                    int j = q->closed ? ((start + k - ext0 + k2) % cnt + cnt) % cnt : k - ext0 + k2;
                    t->pb[k2] = SB.p[o + j], t->pa[k2] = yb[o + j];
                }
                /* the runs it goes on from */
                for (int side = 0; side < 2 && !q->closed; side++) {
                    int j = side ? k + len : k - 1, i = -1, sa, r0, r1;
                    for (int d = 0; d < 5 && i < 0 && j >= 0 && j < cnt; d++, j += side ? 1 : -1) i = rev[o + j];
                    if (i < 0 || !trA[sa = SA.sub[i]]) continue;
                    for (r0 = i; r0 > SA.s0[sa] && mt[r0 - 1] && SB.sub[snap[r0 - 1]] == s; r0--) {}
                    for (r1 = i; r1 + 1 < SA.s0[sa] + SA.sn[sa] && mt[r1 + 1] && SB.sub[snap[r1 + 1]] == s; r1++) {}
                    t->by[side].t = trA[sa], t->by[side].r0 = r0 - SA.s0[sa], t->by[side].r1 = r1 - SA.s0[sa];
                }
            }
            k += len;
        }
    }
    rc = 0;
done:
    sset_free(&SA), sset_free(&SB);
    grid_free(&gb), grid_free(&gy);
    free(y), free(yb), free(rot), free(snap), free(clsA), free(clsB), free(cov), free(mt);
    free(lpb), free(lsh), free(gcl), free(lsub), free(dropA), free(dropB), free(eyA), free(eyB), free(goA), free(goB), free(moveB), free(ordB), free(lkA);
    for (int e = 0; lc && e < 2 * neye + 2; e++) free(lc[e].low);
    free(lc), free(stA), free(stB);
    free(fla), free(flb), free(to), free(fr), free(at), free(trA), free(rev);
    return rc;
}

/* ---------------------------------------------------------------- pairing by structure and ids */

/* the same shapes, painted the same ways, with the same subpaths: one key edited from the other */
static int same_structure(const drawing *A, const drawing *B) {
    if (A->nsh != B->nsh || (A->bg >= 0) != (B->bg >= 0)) return 0;
    for (int i = 0; i < A->nsh; i++) {
        if ((A->sh[i].fill != 0) != (B->sh[i].fill != 0) || (A->sh[i].stroke != 0) != (B->sh[i].stroke != 0)) return 0;
        int na = A->sp0[i + 1] - A->sp0[i], nb = B->sp0[i + 1] - B->sp0[i];
        if (na != nb) return 0;
        for (int j = 0; j < na; j++)
            if (A->sp[A->sp0[i] + j].closed != B->sp[B->sp0[i] + j].closed) return 0;
    }
    return 1;
}

/* shape a of A with shape b of B, subpath by subpath (the first min(count) of each) */
static int pair_shapes(const drawing *A, int a, const drawing *B, int b, double step, trackv *tv, unsigned char *useA, unsigned char *useB) {
    int na = A->sp0[a + 1] - A->sp0[a], nb = B->sp0[b + 1] - B->sp0[b];
    for (int j = 0; j < na && j < nb; j++) {
        const subp *sa = &A->sp[A->sp0[a] + j], *sb = &B->sp[B->sp0[b] + j];
        if (sa->closed != sb->closed) continue;
        track *t = tv_add(tv);
        if (!t || pair_subpaths(t, sa, sb, step)) return -1;
        useA[A->sp0[a] + j] = 0;
        useB[B->sp0[b] + j] = 0;
    }
    return 0;
}

/* the mean distance between paired samples once the best similarity is taken out: small when
 * the pairing is right */
static double pairing_error(const trackv *tv) {
    int n = 0;
    for (int i = 0; i < tv->n; i++) n += tv->t[i].n;
    if (!n) return 0;
    pt *a = malloc(sizeof(pt) * (size_t)n), *b = malloc(sizeof(pt) * (size_t)n);
    if (!a || !b) {
        free(a), free(b);
        return 0;
    }
    int k = 0;
    for (int i = 0; i < tv->n; i++)
        for (int j = 0; j < tv->t[i].n; j++) a[k] = tv->t[i].pa[j], b[k] = tv->t[i].pb[j], k++;
    simil s = procrustes(a, b, NULL, n, 0.2, 5);
    double e = 0;
    for (int i = 0; i < n; i++) e += sqrt(pd2(sim_apply(&s, a[i]), b[i]));
    free(a), free(b);
    return e / n;
}

/* ---------------------------------------------------------------- closed lines that look the same turned */

/* the fit of closed track t's second key, started s samples on (fractions between samples
 * interpolated), centres aside: the best turn th and what that turn and a scale leave (res), over
 * every stride-th sample; aa: the first key's spread about its centre */
static void shift_fit(const track *t, pt ca, pt cb, double s, int stride, double *th, double *res, double *aa) {
    int m = t->n;
    double sd = 0, sc = 0, sbb = 0, saa = 0;
    for (int i = 0; i < m; i += stride) {
        double x = i + s;
        x -= m * floor(x / m);
        int j = (int)floor(x);
        double f = x - j;
        pt b = plerp(t->pb[j % m], t->pb[(j + 1) % m], f);
        pt a = psub(t->pa[i], ca);
        b = psub(b, cb);
        sd += pdot(a, b), sc += pcross(a, b), sbb += pdot(b, b), saa += pdot(a, a);
    }
    *th = ib_atan2(sc, sd);
    *res = saa > 0 ? sbb - (sd * sd + sc * sc) / saa : 0;
    *aa = saa;
}

/* A closed line that looks the same turned (a circle, an eye, a wheel, a square) can be paired
 * starting anywhere, and the start the keys' drawing gives is arbitrary: an eye drawn with the
 * same tool in both keys pairs unturned while the head around it turns, and the two then pull
 * against each other between the keys. Such a line is started so it turns with the lines around
 * it (by the turn of their tangents, the nearest counting most); a line with one clear fit keeps
 * it. */
static int reshift_closed(trackv *tv, double h) {
    int nt = tv->n;
    unsigned char *amb = calloc((size_t)nt + 1, 1);
    if (!amb) return -1;
    for (int k = 0; k < nt; k++) {
        track *t = &tv->t[k];
        if (t->kind != TK_PAIR || !t->closed || t->n < 8 || t->who) continue;
        int m = t->n, stride = m > 256 ? m / 256 : 1;
        pt ca = P(0, 0), cb = P(0, 0);
        for (int i = 0; i < m; i++) ca = padd(ca, t->pa[i]), cb = padd(cb, t->pb[i]);
        ca = pmul(ca, 1.0 / m), cb = pmul(cb, 1.0 / m);
        double th0, r0, aa, best = 1e300;
        shift_fit(t, ca, cb, 0, stride, &th0, &r0, &aa);
        int bs = 0;
        for (int s = 0; s < m; s++) {
            double th, r, a2;
            shift_fit(t, ca, cb, s, stride, &th, &r, &a2);
            if (r < best) best = r, bs = s;
        }
        double thb, rb, a2;
        shift_fit(t, ca, cb, bs, stride, &thb, &rb, &a2);
        /* another start, turned well away from the best, that fits nearly as well */
        for (int s = 0; s < m && !amb[k]; s++) {
            double th, r;
            shift_fit(t, ca, cb, s, stride, &th, &r, &a2);
            if (fabs(wrap_pi(th - thb)) > 0.26 && r <= best + 0.02 * aa) amb[k] = 1;
        }
    }
    for (int k = 0; k < nt; k++) {
        if (!amb[k]) continue;
        track *t = &tv->t[k];
        int m = t->n, stride = m > 256 ? m / 256 : 1;
        pt ca = P(0, 0), cb = P(0, 0);
        for (int i = 0; i < m; i++) ca = padd(ca, t->pa[i]), cb = padd(cb, t->pb[i]);
        ca = pmul(ca, 1.0 / m), cb = pmul(cb, 1.0 / m);
        double rc2 = 0;
        for (int i = 0; i < m; i++) rc2 += pd2(t->pa[i], ca);
        double R = fmax(2 * sqrt(rc2 / m), 4 * h);
        /* the turn of the lines around: their tangents' turn, averaged as directions */
        double wx = 0, wy = 0, wsum = 0;
        for (int q = 0; q < nt; q++) {
            const track *o = &tv->t[q];
            if (q == k || o->kind != TK_PAIR || amb[q] || o->n < 3) continue;
            int n = o->n;
            for (int i = 0; i < n; i++) {
                int i0 = i - 1, i1 = i + 1;
                if (o->closed) i0 = (i0 + n) % n, i1 = i1 % n;
                else {
                    if (i0 < 0) i0 = 0;
                    if (i1 > n - 1) i1 = n - 1;
                }
                pt ta = psub(o->pa[i1], o->pa[i0]), tb = psub(o->pb[i1], o->pb[i0]);
                double la = plen(ta), lb = plen(tb);
                if (la < 1e-9 || lb < 1e-9) continue;
                double d = sqrt(pd2(o->pa[i], ca)) / R, w = 1 / (1 + d * d);
                w = w * w * w;
                if (w < 1e-6) continue;
                /* the turn as a unit direction */
                double c = pdot(ta, tb) / (la * lb), sn = pcross(ta, tb) / (la * lb);
                wx += w * c, wy += w * sn, wsum += w;
            }
        }
        if (wsum < 1e-3 || wx * wx + wy * wy < 1e-12) continue;
        double prior = ib_atan2(wy, wx);
        /* the start that fits best with its turn near the prior one */
        double lam = 0.05, best = 1e300;
        int bs = 0;
        double cost[3];
        for (int s = 0; s < m; s++) {
            double th, r, aa;
            shift_fit(t, ca, cb, s, stride, &th, &r, &aa);
            double dt = wrap_pi(th - prior), e = r + lam * aa * dt * dt;
            if (e < best) best = e, bs = s;
        }
        for (int d = -1; d <= 1; d++) {
            double th, r, aa;
            shift_fit(t, ca, cb, bs + d, stride, &th, &r, &aa);
            double dt = wrap_pi(th - prior);
            cost[d + 1] = r + lam * aa * dt * dt;
        }
        /* between samples: the bottom of the parabola through the three */
        double den = cost[0] - 2 * cost[1] + cost[2], fs = bs;
        if (den > 1e-18) fs += clampd(0.5 * (cost[0] - cost[2]) / den, -0.5, 0.5);
        if (fabs(fs) < 1e-9) continue;
        pt *nb = malloc(sizeof(pt) * (size_t)m);
        if (!nb) {
            free(amb);
            return -1;
        }
        for (int i = 0; i < m; i++) {
            double x = i + fs;
            x -= m * floor(x / m);
            int j = (int)floor(x);
            nb[i] = plerp(t->pb[j % m], t->pb[(j + 1) % m], x - j);
        }
        memcpy(t->pb, nb, sizeof(pt) * (size_t)m);
        if (t->sk) { /* the looks go with them */
            int *ns = (int *)nb;
            for (int i = 0; i < m; i++) ns[i] = t->sk[(((int)floor(i + fs + 0.5)) % m + m) % m];
            memcpy(t->sk, ns, sizeof(int) * (size_t)m);
        }
        free(nb);
    }
    free(amb);
    return 0;
}

/* ---------------------------------------------------------------- motion */

typedef struct {
    int nv, capv;
    pt *va, *vb;  /* vertices in the two keys */
    int *comp;    /* the connected part of each vertex */
    int ncomp;
    int *pin;     /* per part: the vertex held at the origin while solving (-1: the part has held
                   * vertices and is placed by them) */
    unsigned char *held; /* per vertex: still between the keys (or all but), so it keeps its place */
    int *cnt;     /* per part: its vertices */
    pt *ca, *cb;  /* per part: its centre in each key */
    simil *sim;   /* per part: the similarity from the first key to the second */
    double *th, *sc;
    simil gsim;   /* the whole drawing's */
    pt gca, gcb;
    double gth, gsc;
    int nl, capl; /* links: i to j, weight, rest vector (first key), rotation, length ratio */
    int *li, *lj;
    double *lw, *lphi, *lrho;
    pt *la;
    double *lbeta; /* per link: 0 turns with its ends, 1 runs straight between the keys' vectors */
    int nseg;     /* links 0 .. nseg-1 run along the lines (the segments samples ride on) */
    int *red, nred; /* the solved vertices' indices in the system (pins: -1) */
    int *perm;    /* system row -> reduced index */
    int *first;   /* the envelope: row r holds columns first[r] .. r */
    long *off;
    double *env;
    double *bx, *by, *wx, *wy; /* scratch for each solve */
    pt *x;        /* the vertices of the latest in-between */
    simil *vsim;  /* per vertex: the similarity of it and its neighbours between the keys */
    double *vth, *vsc;
    pt *vres;     /* per vertex: what that similarity leaves (taken up linearly) */
    double *vw;   /* per vertex: how rigidly its piece of line moves (the trust in its spiral) */
    pt *cd;       /* per part: scratch for placing it */
    double *cw, *cs;
    pt *vwant;    /* per vertex: scratch, the shift its spiral asks for */
    double h;     /* the vertex spacing */
    int *ln0, *ln1; /* per vertex: its neighbours along its line (-1: none; ln0 -2: a junction) */
    int *vn0, *vn; /* per vertex: the vertices of its part round it (CSR), for placing it */
    double *vnw;  /* their weights: a Gaussian of the distance in the first key */
    pt *vcorr;    /* per vertex: scratch, the shift the vertices round it ask for */
    double *vom;  /* per vertex: scratch, its weight in that consensus */
} motion;

static void motion_free(motion *M) {
    free(M->va), free(M->vb), free(M->comp), free(M->pin), free(M->held), free(M->cnt), free(M->ca), free(M->cb), free(M->sim), free(M->th), free(M->sc);
    free(M->li), free(M->lj), free(M->lw), free(M->lphi), free(M->lrho), free(M->la), free(M->lbeta);
    free(M->red), free(M->perm), free(M->first), free(M->off), free(M->env), free(M->bx), free(M->by), free(M->wx), free(M->wy), free(M->x);
    free(M->vsim), free(M->vth), free(M->vsc), free(M->vres), free(M->vw), free(M->cd), free(M->cw), free(M->cs), free(M->vwant);
    free(M->ln0), free(M->ln1), free(M->vn0), free(M->vn), free(M->vnw), free(M->vcorr), free(M->vom);
    memset(M, 0, sizeof *M);
}

static int add_vertex(motion *M, pt a, pt b) {
    int c = M->capv;
    pt *na = xgrow(M->va, &c, M->nv + 1, sizeof(pt));
    if (!na) return -1;
    M->va = na;
    c = M->capv;
    pt *nb = xgrow(M->vb, &c, M->nv + 1, sizeof(pt));
    if (!nb) return -1;
    M->vb = nb;
    M->capv = c;
    M->va[M->nv] = a;
    M->vb[M->nv] = b;
    return M->nv++;
}

static int add_link(motion *M, int i, int j, double w) {
    pt a = psub(M->va[j], M->va[i]), b = psub(M->vb[j], M->vb[i]);
    double la = plen(a);
    if (la < 1e-9 || i == j) return 0;
    int c = M->capl;
#define LGROW(f, T)                                              \
    do {                                                         \
        int c2 = M->capl;                                        \
        T *q = xgrow(M->f, &c2, M->nl + 1, sizeof(T));           \
        if (!q) return -1;                                       \
        M->f = q;                                                \
        c = c2;                                                  \
    } while (0)
    LGROW(li, int);
    LGROW(lj, int);
    LGROW(lw, double);
    LGROW(lphi, double);
    LGROW(lrho, double);
    LGROW(la, pt);
#undef LGROW
    M->capl = c;
    M->li[M->nl] = i;
    M->lj[M->nl] = j;
    M->lw[M->nl] = w;
    M->lphi[M->nl] = ib_atan2(pcross(a, b), pdot(a, b));
    M->lrho[M->nl] = plen(b) / la;
    M->la[M->nl] = a;
    M->nl++;
    return 0;
}

static int uf_root(int *p, int x) {
    while (p[x] != x) {
        p[x] = p[p[x]];
        x = p[x];
    }
    return x;
}

typedef struct {
    double d;
    int j;
} nbr;

static int cmp_nbr(const void *x, const void *y) {
    const nbr *a = x, *b = y;
    return a->d < b->d ? -1 : a->d > b->d ? 1 : a->j - b->j;
}

typedef struct {
    int deg, i;
} dnode;

static int cmp_dnode(const void *x, const void *y) {
    const dnode *a = x, *b = y;
    return a->deg != b->deg ? a->deg - b->deg : a->i - b->i;
}

/* how wide the neighbourhood is whose spirals place a vertex: the Gaussian's width, in vertex
 * spacings */
#define IB_SHIFT_W 3.0

/* each vertex's neighbours in its part, within three widths sg of it in the first key, with their
 * Gaussian weights */
static int motion_nbrs(motion *M, double sg) {
    int nv = M->nv;
    M->vcorr = malloc(sizeof(pt) * (size_t)(nv + 1));
    M->vom = malloc(sizeof(double) * (size_t)(nv + 1));
    M->vn0 = malloc(sizeof(int) * (size_t)(nv + 1));
    if (!M->vcorr || !M->vom || !M->vn0) return -1;
    grid gv;
    if (grid_build(&gv, M->va, nv, sg)) {
        grid_free(&gv);
        return -1;
    }
    double r2 = 9 * sg * sg;
    for (int pass = 0; pass < 2; pass++) {
        int k = 0;
        for (int i = 0; i < nv; i++) {
            M->vn0[i] = k;
            int cx = grid_cell(&gv, M->va[i].x, gv.x0, gv.gw), cy = grid_cell(&gv, M->va[i].y, gv.y0, gv.gh);
            for (int yy = cy - 3; yy <= cy + 3; yy++) {
                if (yy < 0 || yy >= gv.gh) continue;
                for (int xx = cx - 3; xx <= cx + 3; xx++) {
                    if (xx < 0 || xx >= gv.gw) continue;
                    int cell = yy * gv.gw + xx;
                    for (int c = gv.start[cell]; c < gv.start[cell + 1]; c++) {
                        int j = gv.idx[c];
                        if (M->comp[j] != M->comp[i]) continue;
                        double d = pd2(M->va[i], M->va[j]);
                        if (d > r2) continue;
                        if (pass) M->vn[k] = j, M->vnw[k] = ib_exp(-d / (2 * sg * sg));
                        k++;
                    }
                }
            }
        }
        M->vn0[nv] = k;
        if (!pass) {
            M->vn = malloc(sizeof(int) * (size_t)(k + 1));
            M->vnw = malloc(sizeof(double) * (size_t)(k + 1));
            if (!M->vn || !M->vnw) {
                grid_free(&gv);
                return -1;
            }
        }
    }
    grid_free(&gv);
    return 0;
}

/* the IB_K vertices of ref nearest q (grid g over them), weighted by a Gaussian of how much
 * further each is than the nearest (e2: the squared width), less the weight of the next nearest */
static void near_anchors(const grid *g, const pt *ref, pt q, double e2, int *an, double *aw) {
    int ki[IB_K + 1];
    double kd[IB_K + 1];
    int m = grid_knn(g, ref, q, IB_K + 1, ki, kd);
    double cut = m == IB_K + 1 ? ib_exp(-(kd[IB_K] - kd[0]) / (2 * e2)) : 0;
    for (int j = 0; j < IB_K; j++) {
        an[j] = j < m ? ki[j] : 0;
        aw[j] = j < m ? ib_exp(-(kd[j] - kd[0]) / (2 * e2)) - cut : 0;
        if (aw[j] < 0) aw[j] = 0;
    }
}

/* the same for a point of a piece of a line of B whose rest is paired (own: the nown vertices of that
 * rest beside it), s along the line from where the rest ends: up to IB_REACH line spacings along,
 * other lines' vertices count as if they were further off, the less the further along it is, so that
 * the piece goes on from its own line and not with another it runs by. Never with the line the first
 * key's line parts from it for (away: that line's vertices are marked k). And for a line of an eye
 * that goes as one: own the vertices of its other lines, s 0 all along */
enum { IB_REACH = 4, IB_NEAR = 4 * IB_K };

static void own_anchors(const grid *g, const pt *ref, pt q, double e2, const int *own, int nown, const int *away, int k, double s,
                        int *an, double *aw) {
    int ki[IB_NEAR + IB_K + 2], n = 0, m;
    double kd[IB_NEAR + IB_K + 2], far = IB_REACH * IB_REACH * e2 - s * s;
    m = grid_knn(g, ref, q, IB_NEAR, ki, kd);
    if (far <= 0) far = 0;
    for (int j = 0; j < m && n <= IB_K; j++)
        if (away[ki[j]] != k) ki[n] = ki[j], kd[n++] = kd[j] + far;
    for (int z = 0; z < nown; z++) {
        double d = pd2(ref[own[z]], q);
        int c = n;
        if (n == IB_NEAR + IB_K + 2) {
            if (d >= kd[n - 1]) continue;
            c = --n;
        }
        for (; c > 0 && kd[c - 1] > d; c--) ki[c] = ki[c - 1], kd[c] = kd[c - 1];
        ki[c] = own[z], kd[c] = d, n++;
    }
    double cut = n > IB_K ? ib_exp(-(kd[IB_K] - kd[0]) / (2 * e2)) : 0;
    for (int j = 0; j < IB_K; j++) {
        an[j] = j < n ? ki[j] : 0;
        aw[j] = j < n ? ib_exp(-(kd[j] - kd[0]) / (2 * e2)) - cut : 0;
        if (aw[j] < 0) aw[j] = 0;
    }
}

/* What goes with what, in keys in ink. A line only one key has goes with what it is drawn on, and what is
 * nearest it may be something else: the lines of a wall go with the wall, and not with the arm before it
 * that they come out from behind. The colours beside a line tell: with the same colour on both its sides a
 * line is drawn on that; one between two colours is the outline of one of them, before the other. Which, how
 * they move tells, over all the outlines between those two: as what is drawn on the one does, or as what is
 * drawn on the other. */
typedef struct {
    signed char reg[2]; /* what is on its left and right: one of the few colours, FEW a solid, -1 not known */
    unsigned char on;   /* what it goes with, a bit for each (kin_on) */
    unsigned char ink;  /* how light it is itself */
} look;

typedef struct {
    double pal[FEW][3];
    int np;
    signed char own[FEW + 1][FEW + 1]; /* whose the outlines between two of them are: one of the two, or -1 */
    look *v[2];                        /* each vertex's, in each key */
} kin;

static look look_at(const kin *K, const ground *G, int s, pt p, pt t) {
    float o[6];
    unsigned char known[2];
    const b1u_svg_shape *sh = &G->d->sh[s];
    const float *c = G->d->kind[s] == K_LINE && sh->stroke ? sh->stroke_rgba : sh->fill_rgba;
    look l = {{-1, -1}, 255, (unsigned char)(255 * clampd(0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2], 0, 1))};
    ground_sides(G, s, p, t, o, known);
    for (int e = 0; e < 2; e++) l.reg[e] = (signed char)(known[e] == 2 ? FEW : known[e] == 1 ? few_of((double(*)[3])K->pal, K->np, o + 3 * e) : -1);
    return l;
}

static unsigned char kin_on(const kin *K, const look *l) {
    int a = l->reg[0], b = l->reg[1];
    if (a < 0 || b < 0) return 255;
    if (a == b) return (unsigned char)(1 << a);
    return (unsigned char)(K->own[a][b] >= 0 ? 1 << K->own[a][b] : 1 << a | 1 << b);
}

static void kin_free(kin *K) { free(K->v[0]), free(K->v[1]); }

/* the way track t runs in a key (its samples q) where its sample i is */
static pt track_way(const pt *q, int n, int closed, int i) {
    int a = closed ? (i + n - 1) % n : i > 0 ? i - 1 : i, b = closed ? (i + 1) % n : i + 1 < n ? i + 1 : i;
    pt t = pnorm(psub(q[b], q[a]));
    return pdot(t, t) > 0.5 ? t : P(1, 0);
}

/* the looks of the vertices (vt, vs: the track and sample each is at), the few colours, and whose the
 * outlines are */
static int kin_build(kin *K, const ground *gr, const motion *M, const track *T, const int *vt, const int *vs) {
    int nv = M->nv, rc = -1;
    float *col = malloc(sizeof(float) * 12 * (size_t)(nv + 1));
    unsigned char *known = malloc(4 * (size_t)(nv + 1));
    double vote[FEW + 1][FEW + 1] = {{0}};
    if (!col || !known) goto done;
    memset(known, 0, 4 * (size_t)(nv + 1));
    for (int key = 0; key < 2; key++) {
        if (!(K->v[key] = malloc(sizeof(look) * (size_t)(nv + 1)))) goto done;
        for (int i = 0; i < nv; i++) {
            const track *t = &T[vt[i]];
            const pt *q = key ? t->pb : t->pa;
            int s = key ? t->sb : t->sa;
            if (s >= 0) ground_sides(&gr[key], s, q[vs[i]], track_way(q, t->n, t->closed, vs[i]), col + 6 * (key * nv + i), known + 2 * (key * nv + i));
        }
    }
    if ((K->np = few_colours(col, known, 4 * nv, K->pal)) < 0) goto done;
    for (int key = 0; key < 2; key++)
        for (int i = 0; i < nv; i++) { /* (half an iris is in one key only: as it looks there) */
            const track *t = &T[vt[i]];
            int at = (key ? t->sb : t->sa) >= 0 ? key : 1 - key;
            const pt *q = at ? t->pb : t->pa;
            K->v[key][i] = look_at(K, &gr[at], at ? t->sb : t->sa, q[vs[i]], track_way(q, t->n, t->closed, vs[i]));
        }
    /* whose the outlines are: each votes, by how much further from its move the nearest line's on the one
     * colour is than the nearest's on the other, up to a line spacing */
    for (int i = 0; i < nv; i++) {
        const look *l = &K->v[0][i];
        int c[2] = {l->reg[0], l->reg[1]}, at[2] = {-1, -1};
        double bd[2] = {100 * M->h * M->h, 100 * M->h * M->h}, off[2];
        if (c[0] < 0 || c[1] < 0 || c[0] == c[1]) continue;
        for (int j = 0; j < nv; j++) {
            const look *o = &K->v[0][j];
            int e = o->reg[0] != o->reg[1] ? -1 : o->reg[0] == c[0] ? 0 : o->reg[0] == c[1] ? 1 : -1;
            if (e < 0) continue;
            double d = pd2(M->va[i], M->va[j]);
            if (d < bd[e]) bd[e] = d, at[e] = j;
        }
        if (at[0] < 0 || at[1] < 0) continue;
        for (int e = 0; e < 2; e++) off[e] = plen(psub(psub(M->vb[i], M->va[i]), psub(M->vb[at[e]], M->va[at[e]])));
        vote[c[0]][c[1]] += clampd((off[1] - off[0]) / M->h, -1, 1);
    }
    for (int a = 0; a <= FEW; a++)
        for (int b = 0; b <= FEW; b++) {
            double v = vote[a][b] - vote[b][a];
            K->own[a][b] = (signed char)(v >= 4 ? a : v <= -4 ? b : -1);
        }
    for (int key = 0; key < 2; key++)
        for (int i = 0; i < nv; i++) K->v[key][i].on = kin_on(K, &K->v[key][i]);
    rc = 0;
done:
    free(col), free(known);
    return rc;
}

/* the looks of a track only one key has, sample by sample, what it goes with evened out along it (that
 * of most of the samples within two line spacings) */
static int kin_track(const kin *K, const ground *G, const track *t, int key, double step, double h, look *l) {
    const pt *q = key ? t->pb : t->pa;
    int n = t->n, r = (int)ceil(2 * h / step);
    unsigned char *was = malloc((size_t)n + 1);
    if (!was) return -1;
    for (int i = 0; i < n; i++) {
        l[i] = look_at(K, G, key ? t->sb : t->sa, q[i], track_way(q, n, t->closed, i));
        was[i] = kin_on(K, &l[i]);
    }
    for (int i = 0; i < n; i++) {
        int num[256] = {0}, b = was[i];
        for (int k = i - r; k <= i + r; k++) {
            if (!t->closed && (k < 0 || k >= n)) continue;
            num[was[((k % n) + n) % n]]++;
        }
        for (int c = 0; c < 256; c++)
            if (num[c] > num[b]) b = c;
        l[i].on = (unsigned char)b;
    }
    free(was);
    return 0;
}

/* own_anchors for a key in ink (near_anchors without own, mine NULL), of all the vertices: one that is
 * drawn on something else than the line is there (l) counts as if it were IB_REACH line spacings further
 * off, and one of another ink half as much. mine: a line's own vertices are marked k. */
static void kin_anchors(const pt *ref, int nv, const look *lv, const look *l, pt q, double e2, const int *mine, const int *away, int k, double s, int *an,
                        double *aw) {
    int ki[IB_K + 1], n = 0;
    double kd[IB_K + 1], reach = IB_REACH * IB_REACH * e2, far = mine ? fmax(0, reach - s * s) : 0;
    for (int v = 0; v < nv; v++) {
        double d = pd2(ref[v], q);
        if (n == IB_K + 1 && d >= kd[IB_K]) continue;
        if (!mine || mine[v] != k) {
            if (mine && away[v] == k) continue;
            d += far + (lv[v].on & l->on ? 0 : reach) + (abs(lv[v].ink - l->ink) > 40 ? 0.5 * reach : 0);
            if (n == IB_K + 1 && d >= kd[IB_K]) continue;
        }
        int c = n < IB_K + 1 ? n++ : IB_K;
        for (; c > 0 && kd[c - 1] > d; c--) ki[c] = ki[c - 1], kd[c] = kd[c - 1];
        ki[c] = v, kd[c] = d;
    }
    double cut = n > IB_K ? ib_exp(-(kd[IB_K] - kd[0]) / (2 * e2)) : 0;
    for (int j = 0; j < IB_K; j++) {
        an[j] = j < n ? ki[j] : 0;
        aw[j] = j < n ? ib_exp(-(kd[j] - kd[0]) / (2 * e2)) - cut : 0;
        if (aw[j] < 0) aw[j] = 0;
    }
}

/* vertices along the paired lines, links along them and to near neighbours, the parts, and the
 * factored system; then every track's samples tied to their segments */
static int motion_build(motion *M, track *T, int nt, const ground *gr, double step, double h, double diag) {
    memset(M, 0, sizeof *M);
    int rc = -1;
    int **cidx = calloc((size_t)nt + 1, sizeof(int *)), **cver = calloc((size_t)nt + 1, sizeof(int *));
    int *ccnt = calloc((size_t)nt + 1, sizeof(int));
    int *ends = NULL, nends = 0, capends = 0;
    int *par = NULL, *adj0 = NULL, *adj = NULL, *order = NULL, *visited = NULL, *queue = NULL, *rowpos = NULL;
    nbr *nb = NULL;
    dnode *dn = NULL;
    int *vt = NULL, *vs = NULL, capvt = 0, capvs = 0; /* keys in ink: the track and sample each vertex is at */
    look *lk = NULL;
    kin K = {0};
    if (!cidx || !cver || !ccnt) goto done;
    int every = (int)floor(h / step + 0.5);
    if (every < 1) every = 1;
    double eps2 = (0.3 * step) * (0.3 * step);
    /* vertices: every few samples along the part of each paired line both keys have, its ends
     * always; ends that meet in both keys are one vertex (a junction). The ends of a line only
     * one key has (h0, t0) carry no vertex: where the other key would have them is a guess, so
     * they ride the paired lines round them as a line only one key has does */
    for (int k = 0; k < nt; k++) {
        track *t = &T[k];
        if (t->kind != TK_PAIR || t->lid || t->tone) continue;
        int n = t->n, m = every;
        if (t->closed && m > n / 3) m = n / 3 > 0 ? n / 3 : 1;
        int cap = n / m + 3, c = 0;
        cidx[k] = malloc(sizeof(int) * (size_t)cap);
        cver[k] = malloc(sizeof(int) * (size_t)cap);
        if (!cidx[k] || !cver[k]) goto done;
        if (t->closed) {
            for (int i = 0; i + m / 2 < n || i == 0; i += m) cidx[k][c++] = i;
        } else {
            int a0 = t->h0, a1 = t->t0;
            if (a1 <= a0) a0 = 0, a1 = n - 1;
            for (int i = a0; i < a1; i += m) cidx[k][c++] = i;
            if (c > 1 && a1 - cidx[k][c - 1] < (m + 1) / 2) c--;
            cidx[k][c++] = a1;
        }
        ccnt[k] = c;
        for (int j = 0; j < c; j++) {
            int s = cidx[k][j];
            pt a = t->pa[s], b = t->pb[s];
            int v = -1, is_end = !t->closed && (s == 0 || s == n - 1);
            if (is_end)
                for (int e = 0; e < nends && v < 0; e++)
                    if (pd2(M->va[ends[e]], a) <= eps2 && pd2(M->vb[ends[e]], b) <= eps2) v = ends[e];
            if (v < 0) {
                v = add_vertex(M, a, b);
                if (v < 0) goto done;
                if (gr) {
                    int *nt2 = xgrow(vt, &capvt, v + 1, sizeof(int)), *ns = nt2 ? xgrow(vs, &capvs, v + 1, sizeof(int)) : NULL;
                    vt = nt2 ? nt2 : vt, vs = ns ? ns : vs;
                    if (!ns) goto done;
                    vt[v] = k, vs[v] = s;
                }
                if (is_end) {
                    int *ne = xgrow(ends, &capends, nends + 1, sizeof(int));
                    if (!ne) goto done;
                    ends = ne;
                    ends[nends++] = v;
                }
            }
            cver[k][j] = v;
        }
    }
    int nv = M->nv;
    /* links along the lines: the segments the samples ride on */
    for (int k = 0; k < nt; k++) {
        if (!cidx[k]) continue;
        int c = ccnt[k];
        for (int j = 0; j + 1 < c; j++)
            if (add_link(M, cver[k][j], cver[k][j + 1], 4.0)) goto done;
        if (T[k].closed && c >= 2 && add_link(M, cver[k][c - 1], cver[k][0], 4.0)) goto done;
    }
    M->nseg = M->nl;
    /* each vertex's neighbours along its line, for the way the line runs there */
    M->ln0 = malloc(sizeof(int) * (size_t)(nv + 1));
    M->ln1 = malloc(sizeof(int) * (size_t)(nv + 1));
    if (!M->ln0 || !M->ln1) goto done;
    for (int i = 0; i < nv; i++) M->ln0[i] = M->ln1[i] = -1;
    for (int l = 0; l < M->nseg; l++)
        for (int e = 0; e < 2; e++) {
            int i = e ? M->lj[l] : M->li[l], o = e ? M->li[l] : M->lj[l];
            if (M->ln0[i] == -2) continue;
            if (M->ln0[i] < 0) M->ln0[i] = o;
            else if (M->ln1[i] < 0) M->ln1[i] = o;
            else M->ln0[i] = -2;
        }
    /* links to the nearest vertices around, weaker the longer they are */
    if (nv > 1) {
        double R2 = fmax(4 * h, 0.06 * diag);
        R2 *= R2;
        nb = malloc(sizeof(nbr) * (size_t)nv);
        if (!nb) goto done;
        /* existing links, to skip doubles: a sorted list of (min, max) pairs */
        for (int i = 0; i < nv; i++) {
            int nn = 0;
            for (int j = 0; j < nv; j++) {
                if (j == i) continue;
                double d = pd2(M->va[i], M->va[j]);
                if (d <= R2 && d > 1e-18) nb[nn].d = d, nb[nn].j = j, nn++;
            }
            qsort(nb, (size_t)nn, sizeof(nbr), cmp_nbr);
            for (int q = 0; q < nn && q < 6; q++) {
                int j = nb[q].j;
                if (j < i) { /* added from j's side when i was among j's nearest */
                    int seen = 0;
                    for (int l = M->nseg; l < M->nl && !seen; l++) seen = M->li[l] == j && M->lj[l] == i;
                    if (seen) continue;
                }
                double len = sqrt(nb[q].d) / (2 * h);
                if (add_link(M, i < j ? i : j, i < j ? j : i, 1 / (1 + len * len))) goto done;
            }
        }
    }
    /* the connected parts */
    par = malloc(sizeof(int) * (size_t)(nv + 1));
    M->comp = malloc(sizeof(int) * (size_t)(nv + 1));
    if (!par || !M->comp) goto done;
    for (int i = 0; i < nv; i++) par[i] = i;
    for (int l = 0; l < M->nl; l++) {
        int a = uf_root(par, M->li[l]), b = uf_root(par, M->lj[l]);
        if (a != b) par[a > b ? a : b] = a < b ? a : b;
    }
    M->ncomp = 0;
    for (int i = 0; i < nv; i++) M->comp[i] = -1;
    for (int i = 0; i < nv; i++) {
        int r = uf_root(par, i);
        if (M->comp[r] < 0) M->comp[r] = M->ncomp++;
        M->comp[i] = M->comp[r];
    }
    int nc = M->ncomp;
    M->pin = malloc(sizeof(int) * (size_t)(nc + 1));
    M->cnt = calloc((size_t)nc + 1, sizeof(int));
    M->ca = calloc((size_t)nc + 1, sizeof(pt));
    M->cb = calloc((size_t)nc + 1, sizeof(pt));
    M->sim = calloc((size_t)nc + 1, sizeof(simil));
    M->th = calloc((size_t)nc + 1, sizeof(double));
    M->sc = calloc((size_t)nc + 1, sizeof(double));
    M->cd = calloc((size_t)nc + 1, sizeof(pt));
    M->cw = calloc((size_t)nc + 1, sizeof(double));
    M->cs = calloc((size_t)nc + 1, sizeof(double));
    M->vwant = calloc((size_t)nv + 1, sizeof(pt));
    M->h = h;
    if (!M->pin || !M->cnt || !M->ca || !M->cb || !M->sim || !M->th || !M->sc || !M->cd || !M->cw || !M->cs || !M->vwant) goto done;
    /* held vertices: a line that does not move between the keys stays exactly where it is, and
     * what turns about it (an arm about its shoulder) keeps its pivot */
    M->held = calloc((size_t)nv + 1, 1);
    if (!M->held) goto done;
    double hold2 = (0.6 * step) * (0.6 * step);
    /* still with something still beside it (a still line, a pivot on one): a vertex of a moving
     * part that happens to land where it was, with nothing still near it, must not hold the whole
     * part in place */
    for (int i = 0; i < nv; i++) M->held[i] = pd2(M->va[i], M->vb[i]) <= hold2;
    {
        double near2 = (1.5 * h) * (1.5 * h);
        for (int i = 0; i < nv; i++) {
            if (!(M->held[i] & 1)) continue;
            int a0 = M->ln0[i], a1 = M->ln1[i];
            if ((a0 >= 0 && (M->held[a0] & 1)) || (a1 >= 0 && (M->held[a1] & 1))) {
                M->held[i] |= 2;
                continue;
            }
            for (int j = 0; j < nv; j++)
                if (j != i && (M->held[j] & 1) && pd2(M->va[i], M->va[j]) <= near2) {
                    M->held[i] |= 2;
                    break;
                }
        }
        for (int i = 0; i < nv; i++) M->held[i] = (M->held[i] & 2) != 0;
    }
    for (int c = 0; c < nc; c++) M->pin[c] = -1;
    for (int i = 0; i < nv; i++)
        if (M->held[i]) M->pin[M->comp[i]] = -2;
    for (int i = 0; i < nv; i++) {
        int c = M->comp[i];
        if (M->pin[c] == -1) M->pin[c] = i;
        M->cnt[c]++;
        M->ca[c] = padd(M->ca[c], M->va[i]);
        M->cb[c] = padd(M->cb[c], M->vb[i]);
    }
    {
        pt *sa = malloc(sizeof(pt) * (size_t)(nv + 1)), *sb = malloc(sizeof(pt) * (size_t)(nv + 1));
        if (!sa || !sb) {
            free(sa), free(sb);
            goto done;
        }
        for (int c = 0; c < nc; c++) {
            M->ca[c] = pmul(M->ca[c], 1.0 / M->cnt[c]);
            M->cb[c] = pmul(M->cb[c], 1.0 / M->cnt[c]);
            int k = 0;
            for (int i = 0; i < nv; i++)
                if (M->comp[i] == c) sa[k] = M->va[i], sb[k] = M->vb[i], k++;
            M->sim[c] = procrustes(sa, sb, NULL, k, 0.2, 5);
            if (k < 2) M->sim[c].lr = 1, M->sim[c].li = 0, M->sim[c].tx = M->cb[c].x - M->ca[c].x, M->sim[c].ty = M->cb[c].y - M->ca[c].y;
            M->th[c] = ib_atan2(M->sim[c].li, M->sim[c].lr);
            M->sc[c] = sqrt(M->sim[c].lr * M->sim[c].lr + M->sim[c].li * M->sim[c].li);
        }
        M->gsim = procrustes(M->va, M->vb, NULL, nv, 0.2, 5);
        M->gca = M->gcb = P(0, 0);
        for (int i = 0; i < nv; i++) M->gca = padd(M->gca, M->va[i]), M->gcb = padd(M->gcb, M->vb[i]);
        if (nv) M->gca = pmul(M->gca, 1.0 / nv), M->gcb = pmul(M->gcb, 1.0 / nv);
        M->gth = ib_atan2(M->gsim.li, M->gsim.lr);
        M->gsc = sqrt(M->gsim.lr * M->gsim.lr + M->gsim.li * M->gsim.li);
        free(sa), free(sb);
    }
    /* each link turns the way nearest its part's turn */
    for (int l = 0; l < M->nl; l++) {
        double th = M->th[M->comp[M->li[l]]];
        M->lphi[l] = th + wrap_pi(M->lphi[l] - th);
    }
    /* each vertex's own similarity, from the piece of its line two vertices either side: the path
     * it would take if that piece moved rigidly (a spiral about the piece's pivot), trusted as much
     * as the piece does move rigidly */
    M->vsim = malloc(sizeof(simil) * (size_t)(nv + 1));
    M->vth = malloc(sizeof(double) * (size_t)(nv + 1));
    M->vsc = malloc(sizeof(double) * (size_t)(nv + 1));
    M->vres = malloc(sizeof(pt) * (size_t)(nv + 1));
    M->vw = malloc(sizeof(double) * (size_t)(nv + 1));
    if (!M->vsim || !M->vth || !M->vsc || !M->vres || !M->vw) goto done;
    {
        int *deg = calloc((size_t)nv + 2, sizeof(int)), *nbl = NULL, *pos = NULL, *mark = NULL, *list = NULL;
        pt *qa = NULL, *qb = NULL;
        if (!deg) goto done;
        for (int l = 0; l < M->nseg; l++) deg[M->li[l] + 1]++, deg[M->lj[l] + 1]++;
        for (int i = 0; i < nv; i++) deg[i + 1] += deg[i];
        nbl = malloc(sizeof(int) * (size_t)(deg[nv] + 1));
        pos = malloc(sizeof(int) * (size_t)(nv + 1));
        mark = malloc(sizeof(int) * (size_t)(nv + 1));
        list = malloc(sizeof(int) * (size_t)(nv + 1));
        qa = malloc(sizeof(pt) * (size_t)(nv + 1));
        qb = malloc(sizeof(pt) * (size_t)(nv + 1));
        if (!nbl || !pos || !mark || !list || !qa || !qb) {
            free(deg), free(nbl), free(pos), free(mark), free(list), free(qa), free(qb);
            goto done;
        }
        memcpy(pos, deg, sizeof(int) * (size_t)nv);
        for (int l = 0; l < M->nseg; l++) nbl[pos[M->li[l]]++] = M->lj[l], nbl[pos[M->lj[l]]++] = M->li[l];
        for (int i = 0; i < nv; i++) mark[i] = -1;
        double sres = 0.05 * h;
        for (int i = 0; i < nv; i++) {
            /* the vertices two steps or fewer along the lines from i */
            int k = 0, a = 0;
            list[k++] = i;
            mark[i] = i;
            for (int hop = 0; hop < 2; hop++) {
                int b = k;
                for (int q = a; q < b; q++)
                    for (int e = deg[list[q]]; e < deg[list[q] + 1]; e++)
                        if (mark[nbl[e]] != i) mark[nbl[e]] = i, list[k++] = nbl[e];
                a = b;
            }
            for (int q = 0; q < k; q++) qa[q] = M->va[list[q]], qb[q] = M->vb[list[q]];
            simil sm = k >= 2 ? procrustes(qa, qb, NULL, k, 0.2, 5) : M->sim[M->comp[i]];
            double r2 = 0;
            for (int q = 0; q < k; q++) r2 += pd2(sim_apply(&sm, qa[q]), qb[q]);
            double rms = sqrt(r2 / k) / sres;
            M->vsim[i] = sm;
            M->vth[i] = ib_atan2(sm.li, sm.lr);
            M->vsc[i] = sqrt(sm.lr * sm.lr + sm.li * sm.li);
            M->vres[i] = psub(M->vb[i], sim_apply(&sm, M->va[i]));
            M->vw[i] = k >= 2 ? 1 / (1 + rms * rms) : 1e-3;
        }
        free(deg), free(nbl), free(pos), free(mark), free(list), free(qa), free(qb);
    }
    /* a link between two lines that move as one (a sleeve on its arm) turns with them; one
     * between lines that slide past each other (an eye moving under hair that holds still) runs
     * straight from its first key's vector to its second's, and holds less, so neither line's
     * path is bent toward the other's: how far each end strays from where the other end's own
     * motion would carry it, in line spacings, decides */
    M->lbeta = calloc((size_t)M->nl + 1, sizeof(double));
    if (!M->lbeta) goto done;
    for (int l = M->nseg; l < M->nl; l++) {
        int i = M->li[l], j = M->lj[l];
        double slip = sqrt(fmax(pd2(sim_apply(&M->vsim[i], M->va[j]), M->vb[j]), pd2(sim_apply(&M->vsim[j], M->va[i]), M->vb[i]))) / h;
        M->lbeta[l] = slip * slip / (1 + slip * slip);
        M->lw[l] /= 1 + slip * slip;
    }
    /* the system: one vertex of each part held at the origin, the rest solved */
    M->red = malloc(sizeof(int) * (size_t)(nv + 1));
    if (!M->red) goto done;
    M->nred = 0;
    for (int i = 0; i < nv; i++) M->red[i] = M->held[i] || M->pin[M->comp[i]] == i ? -1 : M->nred++;
    int N = M->nred;
    M->bx = calloc((size_t)N + 1, sizeof(double));
    M->by = calloc((size_t)N + 1, sizeof(double));
    M->wx = calloc((size_t)N + 1, sizeof(double));
    M->wy = calloc((size_t)N + 1, sizeof(double));
    M->x = calloc((size_t)nv + 1, sizeof(pt));
    M->perm = malloc(sizeof(int) * (size_t)(N + 1));
    M->first = malloc(sizeof(int) * (size_t)(N + 1));
    M->off = malloc(sizeof(long) * (size_t)(N + 2));
    if (!M->bx || !M->by || !M->wx || !M->wy || !M->x || !M->perm || !M->first || !M->off) goto done;
    if (N > 0) {
        /* adjacency (CSR) of the solved vertices */
        adj0 = calloc((size_t)N + 2, sizeof(int));
        if (!adj0) goto done;
        for (int l = 0; l < M->nl; l++) {
            int a = M->red[M->li[l]], b = M->red[M->lj[l]];
            if (a >= 0 && b >= 0) adj0[a + 1]++, adj0[b + 1]++;
        }
        for (int r = 0; r < N; r++) adj0[r + 1] += adj0[r];
        adj = malloc(sizeof(int) * (size_t)(adj0[N] + 1));
        rowpos = malloc(sizeof(int) * (size_t)(N + 1));
        if (!adj || !rowpos) goto done;
        memcpy(rowpos, adj0, sizeof(int) * (size_t)N);
        for (int l = 0; l < M->nl; l++) {
            int a = M->red[M->li[l]], b = M->red[M->lj[l]];
            if (a >= 0 && b >= 0) adj[rowpos[a]++] = b, adj[rowpos[b]++] = a;
        }
        /* reverse Cuthill-McKee: breadth first from a far vertex, neighbours by degree */
        order = malloc(sizeof(int) * (size_t)(N + 1));
        visited = calloc((size_t)N + 1, sizeof(int));
        queue = malloc(sizeof(int) * (size_t)(N + 1));
        dn = malloc(sizeof(dnode) * (size_t)(N + 1));
        if (!order || !visited || !queue || !dn) goto done;
        int no = 0;
        for (int s0 = 0; s0 < N; s0++) {
            if (visited[s0]) continue;
            /* the far end: breadth first twice from the lowest-degree vertex of this piece */
            int start = s0;
            for (int rep = 0; rep < 2; rep++) {
                int qh = 0, qt = 0, last = start;
                queue[qt++] = start;
                visited[start] = 2 + rep;
                while (qh < qt) {
                    int v = queue[qh++];
                    last = v;
                    for (int e = adj0[v]; e < adj0[v + 1]; e++)
                        if (visited[adj[e]] != 2 + rep) visited[adj[e]] = 2 + rep, queue[qt++] = adj[e];
                }
                /* the far end: the last reached, of least degree among the last level */
                start = last;
            }
            int qh = 0, qt = 0;
            queue[qt++] = start;
            visited[start] = 1;
            while (qh < qt) {
                int v = queue[qh++];
                order[no++] = v;
                int k = 0;
                for (int e = adj0[v]; e < adj0[v + 1]; e++)
                    if (visited[adj[e]] != 1) {
                        visited[adj[e]] = 1;
                        dn[k].deg = adj0[adj[e] + 1] - adj0[adj[e]];
                        dn[k].i = adj[e];
                        k++;
                    }
                qsort(dn, (size_t)k, sizeof(dnode), cmp_dnode);
                for (int q = 0; q < k; q++) queue[qt++] = dn[q].i;
            }
        }
        /* reversed: system row r is reduced vertex perm[r] */
        for (int r = 0; r < N; r++) M->perm[r] = order[N - 1 - r];
        for (int r = 0; r < N; r++) rowpos[M->perm[r]] = r; /* reduced -> row */
        for (int r = 0; r < N; r++) {
            int v = M->perm[r], f = r;
            for (int e = adj0[v]; e < adj0[v + 1]; e++)
                if (rowpos[adj[e]] < f) f = rowpos[adj[e]];
            M->first[r] = f;
        }
        M->off[0] = 0;
        for (int r = 0; r < N; r++) M->off[r + 1] = M->off[r] + (r - M->first[r] + 1);
        M->env = calloc((size_t)M->off[N] + 1, sizeof(double));
        if (!M->env) goto done;
        /* the matrix: link weights summed (diagonal), minus each weight between solved ends */
        for (int l = 0; l < M->nl; l++) {
            int a = M->red[M->li[l]], b = M->red[M->lj[l]];
            double w = M->lw[l];
            if (a >= 0) M->env[M->off[rowpos[a]] + rowpos[a] - M->first[rowpos[a]]] += w;
            if (b >= 0) M->env[M->off[rowpos[b]] + rowpos[b] - M->first[rowpos[b]]] += w;
            if (a >= 0 && b >= 0) {
                int ra = rowpos[a], rb = rowpos[b];
                int r = ra > rb ? ra : rb, c = ra > rb ? rb : ra;
                M->env[M->off[r] + c - M->first[r]] -= w;
            }
        }
        /* Cholesky within the envelope */
        for (int i = 0; i < N; i++) {
            double *Li = M->env + M->off[i] - M->first[i];
            for (int j = M->first[i]; j < i; j++) {
                double *Lj = M->env + M->off[j] - M->first[j];
                int k0 = M->first[i] > M->first[j] ? M->first[i] : M->first[j];
                double s = Li[j];
                for (int k = k0; k < j; k++) s -= Li[k] * Lj[k];
                Li[j] = s / Lj[j];
            }
            double s = Li[i];
            for (int k = M->first[i]; k < i; k++) s -= Li[k] * Li[k];
            Li[i] = sqrt(s > 1e-12 ? s : 1e-12);
        }
        /* keep row -> reduced in perm, and reduced -> row in red (for the solves) */
        for (int i = 0; i < nv; i++)
            if (M->red[i] >= 0) M->red[i] = rowpos[M->red[i]];
    }
    /* the samples of each paired line, tied to the segment between their vertices */
    for (int k = 0; k < nt; k++) {
        track *t = &T[k];
        if (t->kind != TK_PAIR || !cidx[k]) continue;
        int n = t->n, c = ccnt[k];
        t->v0 = malloc(sizeof(int) * (size_t)n);
        t->v1 = malloc(sizeof(int) * (size_t)n);
        t->mode = malloc((size_t)n);
        t->ala = malloc(sizeof(double) * (size_t)n);
        t->bea = malloc(sizeof(double) * (size_t)n);
        t->alb = malloc(sizeof(double) * (size_t)n);
        t->beb = malloc(sizeof(double) * (size_t)n);
        if (!t->v0 || !t->v1 || !t->mode || !t->ala || !t->bea || !t->alb || !t->beb) goto done;
        int j = 0;
        for (int i = 0; i < n; i++) {
            while (j + 1 < c && cidx[k][j + 1] <= i) j++;
            if (!t->closed && t->t0 > t->h0 && (i < t->h0 || i > t->t0)) { /* an end one key has: it rides */
                t->v0[i] = t->v1[i] = cver[k][j], t->mode[i] = 3;
                t->ala[i] = t->bea[i] = t->alb[i] = t->beb[i] = 0;
                continue;
            }
            int a = cver[k][j], b;
            if (j + 1 < c) b = cver[k][j + 1];
            else b = t->closed ? cver[k][0] : a;
            if (!t->closed && j + 1 >= c && j > 0) { /* the last sample: the segment before it */
                b = a;
                a = cver[k][j - 1];
            }
            t->v0[i] = a, t->v1[i] = b;
            pt ea = psub(M->va[b], M->va[a]), eb = psub(M->vb[b], M->vb[a]);
            pt da = psub(t->pa[i], M->va[a]), db = psub(t->pb[i], M->vb[a]);
            double la = pdot(ea, ea), lb = pdot(eb, eb);
            if (a != b && la > 1e-12 && lb > 1e-12) {
                t->mode[i] = 0;
                t->ala[i] = pdot(da, ea) / la, t->bea[i] = (da.y * ea.x - da.x * ea.y) / la;
                t->alb[i] = pdot(db, eb) / lb, t->beb[i] = (db.y * eb.x - db.x * eb.y) / lb;
            } else {
                t->mode[i] = 1;
                t->ala[i] = da.x, t->bea[i] = da.y, t->alb[i] = db.x, t->beb[i] = db.y;
            }
        }
    }
    /* a line only one key has rides what it is drawn on, in one piece: each of its samples keeps
     * the IB_K vertices of the motion nearest it in that key, weighted by a Gaussian of how much
     * further each is than the nearest (one vertex spacing wide), less the weight of the next
     * nearest, so the weights change smoothly along the line and the line it is drawn on (a lid
     * on its eye) outweighs one further off (the hair over it). At u the sample goes where the
     * similarity that best carries those vertices from that key to their places at u takes it: a
     * short line keeps its shape and moves with what it is on; a long one bends smoothly with
     * it. Never torn between two neighbours. A lid rides the same way (mode 4), blending its
     * own two keys: it has no vertices, so the eye under it does not follow it. So does a tone's
     * outline both keys have: where a tone happens to end says nothing of how the lines over it
     * go. */
    if (M->nv > 0) {
        grid ga, gb2;
        memset(&ga, 0, sizeof ga);
        memset(&gb2, 0, sizeof gb2);
        if (grid_build(&ga, M->va, M->nv, h) || grid_build(&gb2, M->vb, M->nv, h)) {
            grid_free(&ga), grid_free(&gb2);
            goto done;
        }
        double e2 = h * h;
        int *own = malloc(sizeof(int) * 3 * (size_t)(M->nv + 1)), *away = own + M->nv + 1, *mine = away + M->nv + 1, most = 0;
        for (int k = 0; k < nt; k++) most = T[k].n > most ? T[k].n : most;
        if (!own || (gr && (kin_build(&K, gr, M, T, vt, vs) || !(lk = malloc(sizeof(look) * (size_t)(most + 1)))))) {
            free(own), grid_free(&ga), grid_free(&gb2);
            goto done;
        }
        for (int i = 0; i < M->nv; i++) away[i] = mine[i] = -1;
        for (int k = 0; k < nt; k++) {
            track *t = &T[k];
            int ends = t->kind == TK_PAIR && t->mode && !t->closed && t->t0 > t->h0 && (t->h0 > 0 || t->t0 < t->n - 1);
            if (t->kind == TK_PAIR && !ends && !t->lid && !t->tone) continue;
            int n = t->n;
            if (!ends) t->mode = malloc((size_t)n);
            t->anc = malloc(sizeof(int) * (size_t)n * IB_K);
            t->aw = malloc(sizeof(double) * (size_t)n * IB_K);
            if (!t->mode || !t->anc || !t->aw) {
                free(own), grid_free(&ga), grid_free(&gb2);
                goto done;
            }
            /* a piece of a line in part paired: the vertices of the runs it goes on from, and how far
             * along it each sample is from the nearer of them */
            int nown = 0;
            double len = 0, along = 0;
            for (int side = 0; side < 2; side++) {
                int b = t->by[side].t - 1, r0 = t->by[side].r0, r1 = t->by[side].r1;
                if (b < 0 || !cidx[b] || (side && t->by[0].t == b + 1 && t->by[0].r0 == r0)) continue; /* (one run on both sides: once) */
                for (int j = 0; j < ccnt[b]; j++) {
                    away[cver[b][j]] = k;
                    if (cidx[b][j] >= r0 && cidx[b][j] <= r1 && nown < M->nv) own[nown++] = cver[b][j];
                }
            }
            /* a line of an eye that goes as one: the vertices of its other lines */
            for (int b = 0; b < nt && t->eye; b++)
                for (int j = 0; j < ccnt[b] && T[b].eye == t->eye; j++)
                    if (nown < M->nv) own[nown++] = cver[b][j];
            for (int i = 1; i < n && nown && !t->eye; i++) len += sqrt(pd2(t->pb[i], t->pb[i - 1]));
            int key = t->kind == TK_APPEAR;
            for (int z = 0; z < nown; z++) mine[own[z]] = k;
            if (gr && kin_track(&K, &gr[key], t, key, step, h, lk)) {
                free(own), grid_free(&ga), grid_free(&gb2);
                goto done;
            }
            const grid *g = t->kind == TK_APPEAR ? &gb2 : &ga;
            const pt *ref = t->kind == TK_APPEAR ? M->vb : M->va;
            for (int i = 0; i < n; i++) {
                if (ends && t->mode[i] != 3) continue;
                int *an = t->anc + (size_t)i * IB_K;
                double *aw = t->aw + (size_t)i * IB_K;
                if (i && nown) along += sqrt(pd2(t->pb[i], t->pb[i - 1]));
                double s = t->eye ? 0 : !t->by[0].t ? len - along : !t->by[1].t ? along : fmin(along, len - along);
                if (gr) kin_anchors(ref, M->nv, K.v[key], &lk[i], key ? t->pb[i] : t->pa[i], e2, nown ? mine : NULL, away, k, s, an, aw);
                else if (nown) own_anchors(g, ref, t->kind == TK_APPEAR ? t->pb[i] : t->pa[i], e2, own, nown, away, k, s, an, aw);
                else near_anchors(g, ref, t->kind == TK_APPEAR ? t->pb[i] : t->pa[i], e2, an, aw);
                t->mode[i] = t->lid || (t->tone && t->kind == TK_PAIR) ? 4 : 3;
            }
        }
        free(own), grid_free(&ga), grid_free(&gb2);
    }
    if (motion_nbrs(M, IB_SHIFT_W * h)) goto done;
    rc = 0;
done:
    for (int k = 0; k < nt; k++) free(cidx ? cidx[k] : NULL), free(cver ? cver[k] : NULL);
    free(cidx), free(cver), free(ccnt), free(ends), free(par), free(adj0), free(adj), free(order), free(visited), free(queue), free(rowpos);
    free(nb), free(dn);
    free(vt), free(vs), free(lk), kin_free(&K);
    return rc;
}

/* where the centre of a part (or of the drawing) is at u: on the spiral of its similarity about
 * the similarity's fixed point, so a turning part swings round its pivot */
static pt spiral_at(const simil *s, double th, double sc, pt ca, pt cb, double u) {
    double dr = s->lr - 1, di = s->li;
    if (dr * dr + di * di < 1e-14) return plerp(ca, cb, u);
    double sn, cs;
    ib_sincos(th * u, &sn, &cs);
    double m = (1 - u) + u * sc;
    double mr = m * cs, mi = m * sn; /* mu(u) */
    /* mu ca + tau (mu - 1) / (l - 1) */
    double qr = mr - 1, qi = mi;
    double den = dr * dr + di * di;
    double fr = (qr * dr + qi * di) / den, fi = (qi * dr - qr * di) / den;
    return P(mr * ca.x - mi * ca.y + s->tx * fr - s->ty * fi, mi * ca.x + mr * ca.y + s->tx * fi + s->ty * fr);
}

/* the similarity u of the way from leaving things be to s, as a part of the drawing goes that s takes */
static simil sim_part(const simil *s, double u, int arcs) {
    simil r = {1, 0, u * s->tx, u * s->ty};
    double dr = s->lr - 1, di = s->li, den = dr * dr + di * di, m, sn, cs;
    if (!arcs) return (simil){1 + u * dr, u * di, r.tx, r.ty};
    if (den < 1e-14) return r;
    ib_sincos(ib_atan2(s->li, s->lr) * u, &sn, &cs);
    m = 1 - u + u * sqrt(s->lr * s->lr + s->li * s->li);
    r.lr = m * cs, r.li = m * sn;
    double qr = r.lr - 1, fr = (qr * dr + r.li * di) / den, fi = (r.li * dr - qr * di) / den;
    r.tx = s->tx * fr - s->ty * fi, r.ty = s->tx * fi + s->ty * fr;
    return r;
}

/* where the moves much of the drawing shares take each key's places at u. What stays where it is stays; the
 * bend of the path through the keys (shift) is for the others, when nothing does */
static void layers_at(layers *L, double u, int arcs, pt shift) {
    int stay = 0;
    for (int z = 0; z < L->n; z++) stay |= L->s[z].lr == 1 && L->s[z].li == 0 && L->s[z].tx == 0 && L->s[z].ty == 0;
    for (int z = 0; z < L->n; z++) {
        simil b = sim_back(&L->s[z]);
        L->at[0][z] = sim_part(&L->s[z], u, arcs);
        if (!stay) L->at[0][z].tx += shift.x, L->at[0][z].ty += shift.y;
        L->at[1][z] = sim_after(&L->at[0][z], &b);
    }
}

/* the vertices at u: every link turned by its share of its rotation and stretched by its share
 * of its change of length, fitted by least squares; each part's centre on its spiral, plus the
 * bend of the path through the keys (shift). arcs = 0: the straight average, for comparison. */
static void motion_eval(motion *M, double u, int arcs, pt shift) {
    int nv = M->nv, N = M->nred;
    if (!arcs) {
        for (int i = 0; i < nv; i++) M->x[i] = plerp(M->va[i], M->vb[i], u);
        return;
    }
    for (int r = 0; r < N; r++) M->bx[r] = M->by[r] = 0;
    for (int i = 0; i < nv; i++) M->x[i] = M->held[i] ? plerp(M->va[i], M->vb[i], u) : P(0, 0);
    for (int l = 0; l < M->nl; l++) {
        double sn, cs;
        ib_sincos(M->lphi[l] * u, &sn, &cs);
        double k = (1 - u) + u * M->lrho[l];
        if (k < 0.05) k = 0.05;
        pt d = pmul(prot(M->la[l], cs, sn), k);
        double be = M->lbeta ? M->lbeta[l] : 0;
        if (be > 0) {
            int i = M->li[l], j = M->lj[l];
            pt dl = plerp(psub(M->va[j], M->va[i]), psub(M->vb[j], M->vb[i]), u);
            d = P(d.x + be * (dl.x - d.x), d.y + be * (dl.y - d.y));
        }
        d = pmul(d, M->lw[l]);
        int i = M->li[l], j = M->lj[l], a = M->red[i], b = M->red[j];
        if (a >= 0) {
            M->bx[a] -= d.x, M->by[a] -= d.y;
            if (b < 0) M->bx[a] += M->lw[l] * M->x[j].x, M->by[a] += M->lw[l] * M->x[j].y;
        }
        if (b >= 0) {
            M->bx[b] += d.x, M->by[b] += d.y;
            if (a < 0) M->bx[b] += M->lw[l] * M->x[i].x, M->by[b] += M->lw[l] * M->x[i].y;
        }
    }
    /* L y = b, then L^T x = y */
    for (int i = 0; i < N; i++) {
        const double *Li = M->env + M->off[i] - M->first[i];
        double sx = M->bx[i], sy = M->by[i];
        for (int k = M->first[i]; k < i; k++) sx -= Li[k] * M->wx[k], sy -= Li[k] * M->wy[k];
        M->wx[i] = sx / Li[i], M->wy[i] = sy / Li[i];
    }
    for (int i = N - 1; i >= 0; i--) {
        const double *Li = M->env + M->off[i] - M->first[i];
        M->wx[i] /= Li[i], M->wy[i] /= Li[i];
        for (int k = M->first[i]; k < i; k++) M->wx[k] -= Li[k] * M->wx[i], M->wy[k] -= Li[k] * M->wy[i];
    }
    for (int i = 0; i < nv; i++)
        if (M->red[i] >= 0) M->x[i] = P(M->wx[M->red[i]], M->wy[M->red[i]]);
    /* each part placed where its vertices' own spirals put it, on average: a still line stays
     * still and a swinging one keeps its pivot */
    for (int i = 0; i < nv; i++) {
        pt sa = M->va[i], sb = sim_apply(&M->vsim[i], sa);
        M->vwant[i] = psub(padd(spiral_at(&M->vsim[i], M->vth[i], M->vsc[i], sa, sb, u), pmul(M->vres[i], u)), M->x[i]);
    }
    /* the shift of each part: the average of what its vertices want, reweighted a few times so the
     * consensus wins over pieces that disagree (a circle paired by its start point slides where it
     * should turn); it places a vertex where nothing round it counts */
    for (int it = 0; it < 8; it++) {
        for (int c = 0; c < M->ncomp; c++) M->cw[c] = 0, M->cs[c] = 0;
        if (it > 0) { /* the spread: the mean distance from the current shift */
            for (int i = 0; i < nv; i++) {
                int c = M->comp[i];
                M->cs[c] += sqrt(pd2(M->vwant[i], M->cd[c]));
                M->cw[c] += 1;
            }
            for (int c = 0; c < M->ncomp; c++) M->cs[c] = M->cs[c] / (M->cw[c] > 0 ? M->cw[c] : 1) + 0.01 * M->h, M->cw[c] = 0;
        }
        pt *acc = M->ca; /* scratch: the part centres are not needed once built */
        for (int c = 0; c < M->ncomp; c++) acc[c] = P(0, 0);
        for (int i = 0; i < nv; i++) {
            int c = M->comp[i];
            double w = M->pin[c] >= 0 ? M->vw[i] : 0;
            if (it > 0) {
                double r = sqrt(pd2(M->vwant[i], M->cd[c])) / M->cs[c];
                w /= 1 + r * r;
            }
            acc[c] = padd(acc[c], pmul(M->vwant[i], w));
            M->cw[c] += w;
        }
        for (int c = 0; c < M->ncomp; c++) M->cd[c] = pmul(acc[c], M->cw[c] > 0 ? 1.0 / M->cw[c] : 0);
    }
    /* and each vertex's own shift: what the vertices round it want, weighted by nearness and
     * reweighted the same way against that local consensus. One shift for a whole part let the
     * solve's slow drift through a large part (a head linked from crown to chin) put the crown
     * off where both keys have it; the shift that varies smoothly over the part keeps each region
     * on its own spirals while the links keep the lines' shapes. */
    {
        for (int i = 0; i < nv; i++) M->vom[i] = M->vw[i];
        for (int it = 0; it < 8; it++) {
            for (int i = 0; i < nv; i++) {
                int c = M->comp[i];
                double sw = 0, sx = 0, sy = 0;
                for (int e = M->vn0[i]; e < M->vn0[i + 1]; e++) {
                    int j = M->vn[e];
                    double w = M->vnw[e] * M->vom[j];
                    sw += w, sx += w * M->vwant[j].x, sy += w * M->vwant[j].y;
                }
                M->vcorr[i] = sw > 1e-12 ? P(sx / sw, sy / sw) : M->pin[c] >= 0 ? M->cd[c] : P(0, 0);
            }
            if (it == 7) break;
            for (int c = 0; c < M->ncomp; c++) M->cs[c] = 0, M->cw[c] = 0;
            for (int i = 0; i < nv; i++) {
                int c = M->comp[i];
                M->cs[c] += sqrt(pd2(M->vwant[i], M->vcorr[i]));
                M->cw[c] += 1;
            }
            for (int c = 0; c < M->ncomp; c++) M->cs[c] = M->cs[c] / (M->cw[c] > 0 ? M->cw[c] : 1) + 0.01 * M->h;
            for (int i = 0; i < nv; i++) {
                int c = M->comp[i];
                double r = sqrt(pd2(M->vwant[i], M->vcorr[i])) / M->cs[c];
                M->vom[i] = M->vw[i] / (1 + r * r);
            }
        }
    }
    /* a part placed by its held vertices keeps them where they are */
    for (int i = 0; i < nv; i++) {
        int c = M->comp[i];
        if (M->pin[c] >= 0) M->x[i] = padd(M->x[i], padd(M->vcorr[i], shift));
        else if (!M->held[i]) M->x[i] = padd(M->x[i], M->vcorr[i]);
    }
}

/* q, a point of a key whose vertices are ref, carried by its IB_K vertices an (weights aw) to
 * where they are (X) */
static pt ride(const motion *M, const int *an, const double *aw, const pt *ref, pt q, const pt *X) {
    double sw = 0, ax = 0, ay = 0;
    for (int j = 0; j < IB_K; j++) sw += aw[j], ax += aw[j] * ref[an[j]].x, ay += aw[j] * ref[an[j]].y;
    if (sw <= 0) return q;
    ax /= sw, ay /= sw;
    /* the similarity z -> (ar + i ai) z + c fitted to the vertices: across the line each is on
     * (where it is sure), and only a tenth as much along it (where the pairing of a line's
     * points is loose: a ring's vertices can slide round it with no move at all); a vertex where
     * lines meet is sure both ways. The turn and stretch are held towards none unless the
     * vertices spread well beyond two vertex spacings: a few vertices close together (the top
     * of an eye) say where the line goes, not how it turns. The way each line runs is taken
     * where it is carried to (X), never from whichever drawing was worked out last: a carry to
     * a key (when a lid uncovers a line) is the same whichever drawings are asked for. */
    double A[4][5];
    memset(A, 0, sizeof A);
    for (int j = 0; j < IB_K; j++) {
        double w = aw[j];
        if (w <= 0) continue;
        int v = an[j];
        double px = ref[v].x - ax, py = ref[v].y - ay;
        pt qq = X[v];
        double J[2][4] = {{px, -py, 1, 0}, {py, px, 0, 1}};
        double mu = 1, nx = 0, ny = 0;
        int a0 = M->ln0[v], a1 = M->ln1[v];
        if (a0 != -2 && (a0 >= 0 || a1 >= 0)) {
            pt e = psub(X[a1 >= 0 ? a1 : v], X[a0 >= 0 ? a0 : v]);
            double el = plen(e);
            if (el > 1e-9) nx = -e.y / el, ny = e.x / el, mu = 0.1;
        }
        double g[4], gq = nx * qq.x + ny * qq.y;
        for (int c = 0; c < 4; c++) g[c] = nx * J[0][c] + ny * J[1][c];
        for (int r = 0; r < 4; r++) {
            for (int c = 0; c < 4; c++) A[r][c] += w * (g[r] * g[c] + mu * (J[0][r] * J[0][c] + J[1][r] * J[1][c]));
            A[r][4] += w * (g[r] * gq + mu * (J[0][r] * qq.x + J[1][r] * qq.y));
        }
    }
    double L2 = 4 * M->h * M->h * sw;
    A[0][0] += L2, A[1][1] += L2, A[0][4] += L2;
    /* Gauss-Jordan with partial pivoting, in a fixed order */
    for (int c = 0; c < 4; c++) {
        int pv = c;
        for (int r = c + 1; r < 4; r++)
            if (fabs(A[r][c]) > fabs(A[pv][c])) pv = r;
        if (fabs(A[pv][c]) < 1e-12) return q;
        if (pv != c)
            for (int k2 = 0; k2 < 5; k2++) {
                double tmp = A[c][k2];
                A[c][k2] = A[pv][k2], A[pv][k2] = tmp;
            }
        for (int r = 0; r < 4; r++) {
            if (r == c) continue;
            double f = A[r][c] / A[c][c];
            for (int k2 = c; k2 < 5; k2++) A[r][k2] -= f * A[c][k2];
        }
    }
    double lr = A[0][4] / A[0][0], li = A[1][4] / A[1][1], cx = A[2][4] / A[2][2], cy = A[3][4] / A[3][3];
    double mm = sqrt(lr * lr + li * li);
    if (mm < 1e-12) lr = 1, li = 0, mm = 1;
    double kk = mm < 0.5 ? 0.5 / mm : mm > 2 ? 2 / mm : 1;
    lr *= kk, li *= kk;
    double dx = q.x - ax, dy = q.y - ay;
    return P(cx + lr * dx - li * dy, cy + li * dx + lr * dy);
}

/* a sample of a track at u; X: the vertices where they are (M->x, or a key's own) */
static pt track_at_x(const motion *M, const track *t, int i, double u, const pt *X) {
    if (!t->mode || t->mode[i] == 2) return plerp(t->pa[i], t->pb[i], u);
    if (t->mode[i] == 3 || t->mode[i] == 4) { /* a line one key has (3), or a lid (4): carried by the vertices round it */
        const int *an = t->anc + (size_t)i * IB_K;
        const double *aw = t->aw + (size_t)i * IB_K;
        if (t->mode[i] == 4) return plerp(ride(M, an, aw, M->va, t->pa[i], X), ride(M, an, aw, M->vb, t->pb[i], X), u);
        return t->kind == TK_APPEAR ? ride(M, an, aw, M->vb, t->pb[i], X) : ride(M, an, aw, M->va, t->pa[i], X);
    }
    pt a = X[t->v0[i]];
    double al = t->ala[i] + (t->alb[i] - t->ala[i]) * u, be = t->bea[i] + (t->beb[i] - t->bea[i]) * u;
    if (t->mode[i] == 1) return padd(a, P(al, be));
    pt e = psub(X[t->v1[i]], a);
    return P(a.x + al * e.x - be * e.y, a.y + al * e.y + be * e.x);
}

static pt track_at(const motion *M, const track *t, int i, double u) { return track_at_x(M, t, i, u, M->x); }

/* ---------------------------------------------------------------- timing */

/* the share of a move at time fraction tau: cushions out of the start and into the end */
static double spacing(double tau, int slow_out, int slow_in, double p) {
    tau = clampd(tau, 0, 1);
    if (p <= 1.0001 || (!slow_out && !slow_in)) return tau;
    double a = ib_pow(tau, p), b = ib_pow(1 - tau, p);
    if (slow_out && slow_in) return a + b > 0 ? a / (a + b) : tau;
    if (slow_out) return a;
    return 1 - b;
}

/* u at time fraction tau of a gap: with an anticipation (the first gap) the drawing backs off
 * first, cushioned into the wind-up, then snaps out of it; with an overshoot (the last gap) it
 * runs past the key, slows to turn, and settles back */
static double gap_u(double tau, int first, int last, int slow_out, int slow_in, double p, double ant, double ovs) {
    double a0 = first && ant > 0 ? 0.3 : 0, a1 = last && ovs > 0 ? 0.65 : 1;
    if (tau < a0) return -ant * spacing(tau / a0, slow_out, 1, p);
    double from = a0 > 0 ? -ant : 0, to = a1 < 1 ? 1 + ovs : 1;
    if (tau <= a1) {
        double v = (tau - a0) / (a1 - a0);
        return from + (to - from) * spacing(v, a0 > 0 ? 0 : slow_out, a1 < 1 ? 1 : slow_in, p);
    }
    return 1 + ovs * (1 - spacing((tau - a1) / (1 - a1), 1, 1, p));
}

/* u of the drawing on frame f, from key k to the next: by the key's own timing chart, or by the ease */
static double place_of(const b1u_ib_key *keys, int n, int k, int f, int on, const b1u_ib_opts *o) {
    int f0 = keys[k].frame, f1 = keys[k + 1].frame, i = (f - f0) / on - 1;
    if (keys[k].chart && i >= 0 && i < keys[k].charted) return (double)keys[k].chart[i];
    int so = !keys[k].breakdown && (o->ease == B1U_IB_SLOW_OUT || o->ease == B1U_IB_SLOW_BOTH);
    int si = !keys[k + 1].breakdown && (o->ease == B1U_IB_SLOW_IN || o->ease == B1U_IB_SLOW_BOTH);
    return gap_u((double)(f - f0) / (f1 - f0), k == 0, k + 2 == n, so, si, o->ease_power > 0 ? o->ease_power : 1, o->anticipation, o->overshoot);
}

/* ---------------------------------------------------------------- arcs through the keys */

/* the point at fraction t along the circular arc from p1 to p2 that leaves p1 at angle al to the
 * chord (straight when al is 0); t past 0..1 carries on round the circle */
static pt arc_at(pt p1, pt p2, double al, double t) {
    pt c = psub(p2, p1);
    if (fabs(al) < 1e-9) return padd(p1, pmul(c, t));
    double s1, c1, st, ct, sr, cr;
    ib_sincos(al, &s1, &c1);
    ib_sincos(t * al, &st, &ct);
    ib_sincos(al * (1 - t), &sr, &cr);
    return padd(p1, pmul(prot(c, cr, sr), st / s1));
}

static double vang(pt a, pt b) { return ib_atan2(pcross(a, b), pdot(a, b)); }

/* the circle spline through the keys' centres K[0..n-1], on the stretch from K[k] to K[k+1]:
 * the arcs through the key before and the key after, blended across the stretch */
static pt circle_spline(const pt *K, int n, int k, double u, double tiny) {
    pt p1 = K[k], p2 = K[k + 1];
    if (plen(psub(p2, p1)) < tiny) return plerp(p1, p2, u);
    int h1 = k > 0 && plen(psub(p1, K[k - 1])) >= tiny, h2 = k + 2 < n && plen(psub(K[k + 2], p2)) >= tiny;
    pt q1 = P(0, 0), q2 = P(0, 0);
    if (h1) q1 = arc_at(p1, p2, clampd(vang(psub(p2, K[k - 1]), psub(p1, K[k - 1])), -1.2, 1.2), u);
    if (h2) q2 = arc_at(p1, p2, clampd(vang(psub(p2, K[k + 2]), psub(p1, K[k + 2])), -1.2, 1.2), u);
    if (h1 && h2) {
        double w = clampd(u, 0, 1);
        w = w * w * (3 - 2 * w);
        return plerp(q1, q2, w);
    }
    if (h1) return q1;
    if (h2) return q2;
    return plerp(p1, p2, u);
}

/* ---------------------------------------------------------------- a gap between two keys */

/* a line's end that meets another line in a key, standing on it (a T) or meeting its end: where it
 * is on that line, so that the in-betweens keep it there rather than poking through or stopping short */
typedef struct {
    int t, i, dir; /* the track, its end sample, and +1 where the line goes on from it to higher samples */
    int key;       /* 0: in the first key, 1: in the second */
    int s, j;      /* the line it meets, and the sample of that line nearest it */
    int end;       /* that sample is by an end of the line: the two ends meet */
    double la, ln; /* where the end is from that sample: along that line and across it */
    double fw;     /* how much it counts: less the further the end is from it in the middle drawing */
} junc;

/* a junction in a drawing: the end it holds (2 * track, + 1 for the last), the line and sample it
 * holds it to, how far that is from where the end is now, the line's normal there (the end is held
 * across the line, free to slide along it) or (0, 0) (held to the point, where two ends meet), and
 * how much it counts */
typedef struct {
    int a, s, j;
    pt b, nrm;
    double w;
} jcon;

/* a ring of a tone drawn as an area: its points in its key, and the vertices each rides */
typedef struct {
    pt *p;
    int n, side, shape, lev;
    int *anc;
    double *aw;
} tring;

/* the lines a key has, as points: every sample of each, its track (or its rail) and number */
typedef struct {
    pt *p;
    int *k, *i, n;
    grid g;
} linepts;

static void linepts_free(linepts *L) {
    free(L->p), free(L->k), free(L->i), grid_free(&L->g);
}

/* a line of a key in ink as that key draws it, and the tracks it goes with (strands_build) */
typedef struct {
    int shape, n, closed;
    pt *p;                /* its middle in the key, a sample spacing apart */
    double *w;            /* how wide it is at each of those in this key and in the other (two a point) */
    int *tk, *tj;         /* the track each goes with (-1: none) and the segment of it (from sample tj), */
    double *tu, *ta, *tn; /* how far along that, and where the point is from there, along and across the line */
    double oc[4];         /* its colour in the other key */
    unsigned char *how;   /* what each point goes with (GO_...) */
    int *anc;             /* those that go with their part: the anchors round it they ride on (gap.held), and their weights */
    double *aw;
    unsigned char bl;     /* some of it is on what lies behind */
    unsigned char *up;    /* then, where it is the outline of something in front (NULL: nowhere): drawn over that */
    unsigned char *tr;    /* and the tier of what is in front it is drawn on (NULL: the first, all of it; tiers_build) */
    pt *at;               /* where its points are in the drawing (strands_at) */
} strand;

/* what a point of a line of a key goes with: the track that carries it; what lies behind; the others round the part it is on; or the track,
 * and on what lies behind all the same (strand_own) */
enum { GO_TRACK, GO_BEHIND, GO_PART, GO_OWN };

/* a line of a key in ink that its colours keep to: one it draws, or the outline of one of its solids */
typedef struct {
    const pt *p; /* its points in the key */
    int n, closed;
    int st, rim; /* the strand it is, or (-1) the track of the solid's outline */
    int a0, na;  /* its anchors: places every line spacing along it that the points off the lines ride on */
} rail;

typedef struct {
    drawing *A, *B;
    trackv tv;
    int *order; /* tracks in drawing order: the first key's shapes, then the second key's own */
    motion M;
    double step, h;
    int by_order;
    int npair, nappear, nvanish;
    pt *sub; /* scratch */
    uint8_t *pin, *vis;
    bezv bz;
    /* the tones drawn as areas (tone_build) */
    uint8_t *areaA, *areaB; /* per shape of each key */
    uint8_t *warmA, *warmB; /* and a warm tone's level + 1 in the warm stack (0: not warm) */
    tring *tr;              /* their rings, by group, key and shape */
    int ntr, captr, nlev, nlev0; /* levels nlev0.. are the warm stack's */
    double *tcol; /* per level, each key's colour times area (4) and area */
    /* the junctions (junctions_build), and a drawing's lines before they are put down (gap_frame) */
    junc *jn;
    int njn, capjn;
    pt *pos;              /* every track's samples, from pos0[track] */
    double *arc;          /* their lengths along the line from the first drawn (and even_carry's scratch) */
    int *pos0, *lo, *hi;  /* the samples drawn: lo..hi */
    unsigned char *drawn; /* per track: 0 not drawn, 1 drawn whole, 2 in part (a lid uncovers it) */
    jcon *jc;             /* a drawing's junctions; per end of a track (two per track) the ones it */
    int *jc0, *jcl, *jcp; /* is in (jcl from jc0[end] to jc0[end + 1]; jcp scratch), */
    pt *jd;               /* its move, */
    double *jf, *jw, *jl; /* what holds it where it is, the weight of its junctions, how far its move spreads */
    unsigned char *jm;    /* and how: 0 not at all, 1 smoothly out from the end, 2 down a line one key has */
    /* a line one key has drawn along a line both keys have (the same contour drawn twice): per
     * sample, the line it lies on or -1, the segment of it (from sample alj, alu of the way) where
     * the sample is nearest it, and where the sample is from there, along and across the line
     * (along_build); per track, whether any sample does; scratch */
    int *als, *alj;
    double *alu, *ala, *aln;
    unsigned char *alt, *alon;
    pt *ald;
    /* the lids that stay over an eye that looks aside: their curves in a drawing, by eye (lid_curves) */
    int neye, *lix;
    lidcurve *lc;
    uint8_t *cvis; /* what they leave of a line (scratch) */
    /* keys in ink: their solids; each key's solids and colour areas (skins_build), in its order; how
     * many of the tracks are lines (the rest are the solids' outlines, rims_build) */
    ground gr[2];
    parts pp[2]; /* the parts their lines cut them into */
    layers ly;
    solids so;
    skin *sk[2], **fills[2]; /* (its colour areas, and all of them in its order) */
    int nsk[2], nfills[2], nline;
    /* what lies behind everything (regions_behind): the shared move it goes with, + 1 (0: nothing does); per part of
     * each key, and per shape, the move it goes with (OWN: none); how many of its fills come first, those behind; and
     * per track, whether it is a line on what lies behind, or a solid's outline there */
    int back, nback[2];
    signed char *pl[2], *rl[2];
    unsigned char *bl;
    unsigned char *over[2]; /* the cells of each key (as its ground's) that what is in front covers (over_front) */
    struct inklook *ink; /* what each line's ink is like (lines_behind) */
    /* what is in front lies in tiers, one over the other (tiers_build): how many each key has, the one each of its parts is on, from 1, and
     * up to where its fills are those of each and of the ones below it */
    int ntier[2], *tend[2];
    unsigned char *tier[2];
    strand *st[2]; /* each key's lines, in its order */
    int nst[2];
    rail *rails[2]; /* those and its solids' outlines, for its colours to keep to; their anchors, as the vertices of a
                     * motion (va where they are in the key, x in the drawing), and the parts on the two sides of each */
    int nrail[2];
    motion held[2];
    int *hside[2];
    linepts lp[2]; /* and their points */
    unsigned char *tvis; /* a drawing's: per sample of the tracks, whether a lid leaves it */
    pt *rmiss;     /* scratch for the solids' places */
    unsigned char *ron;
    pt *skq;       /* scratch: where a skin's points are, and what a point that rides misses its line by */
    double *skw;   /* scratch: a line's widths, and lengths */
    int npaint;    /* gradients put down in a drawing */
} gap;

static void strand_free(strand *z) {
    free(z->p), free(z->w), free(z->tk), free(z->tj), free(z->tu), free(z->ta), free(z->tn), free(z->up), free(z->tr), free(z->at), free(z->how), free(z->anc), free(z->aw);
}

static void gap_free(gap *g) {
    for (int key = 0; key < 2; key++) {
        for (int i = 0; i < g->nst[key]; i++) strand_free(&g->st[key][i]);
        free(g->st[key]), free(g->rails[key]), free(g->hside[key]), motion_free(&g->held[key]);
    }
    free(g->tvis), free(g->ink), free(g->over[0]), free(g->over[1]);
    for (int i = 0; i < g->tv.n; i++) track_free(&g->tv.t[i]);
    free(g->tv.t);
    free(g->order);
    motion_free(&g->M);
    free(g->sub), free(g->pin), free(g->vis), free(g->bz.b);
    for (int i = 0; i < g->ntr; i++) free(g->tr[i].p), free(g->tr[i].anc), free(g->tr[i].aw);
    free(g->tr), free(g->areaA), free(g->areaB), free(g->warmA), free(g->warmB), free(g->tcol);
    free(g->jn), free(g->pos), free(g->arc), free(g->pos0), free(g->lo), free(g->hi), free(g->drawn);
    free(g->jc), free(g->jc0), free(g->jcl), free(g->jcp), free(g->jd), free(g->jf), free(g->jw), free(g->jl), free(g->jm);
    free(g->als), free(g->alj), free(g->alu), free(g->ala), free(g->aln), free(g->alt), free(g->alon), free(g->ald);
    for (int e = 0; g->lc && e <= g->neye; e++) free(g->lc[e].low);
    free(g->lc), free(g->lix), free(g->cvis);
    for (int key = 0; key < 2; key++) {
        for (int i = 0; g->sk[key] && i < g->nsk[key]; i++) skin_free(&g->sk[key][i]);
        free(g->sk[key]), free(g->fills[key]), free(g->gr[key].m), free(g->pl[key]), free(g->rl[key]), free(g->tier[key]), free(g->tend[key]), parts_free(&g->pp[key]);
    }
    solids_free(&g->so), free(g->rmiss), free(g->ron);
    free(g->skq), free(g->skw), free(g->bl);
    linepts_free(&g->lp[0]), linepts_free(&g->lp[1]);
    memset(g, 0, sizeof *g);
}

static int cmp_pair_int(const void *x, const void *y) {
    const int *a = x, *b = y;
    return a[0] != b[0] ? a[0] - b[0] : a[1] - b[1];
}

static int tone_build(gap *g);
static int junctions_build(gap *g, int arcs);
static int rims_build(gap *g);
static int skins_grid(const gap *g, int key, int i0, int i1, int areas, pt *const *at, int *cell, int w, int h, double cs);
static void rims_place(gap *g, double u);
static int line_widths(gap *g);
static int skins_build(gap *g, int arcs);
static int strands_at(gap *g, int key, double u, int own);

/* the solids of keys in ink paired shape by shape (built the same way, or by order): from those pairs */
static int solids_as_paired(gap *g) {
    int m = 0, k = 0;
    for (int i = 0; i < g->tv.n; i++)
        if (g->A->kind[g->tv.t[i].sa] == K_SOLID) m += g->tv.t[i].n, g->tv.t[i].hide = 1;
    pt *f = malloc(sizeof(pt) * 3 * (size_t)(m + 1));
    int *fs = malloc(sizeof(int) * (size_t)(m + 1)), rc = -1;
    for (int i = 0; f && fs && i < g->tv.n; i++) {
        const track *t = &g->tv.t[i];
        for (int j = 0; t->hide && j < t->n; j++, k++) {
            int a = j ? j - 1 : j, b = j + 1 < t->n ? j + 1 : j;
            pt u = pnorm(psub(t->pa[b], t->pa[a])), v = pnorm(psub(t->pb[b], t->pb[a]));
            f[k] = t->pa[j], f[m + k] = t->pb[j], f[2 * m + k] = pdot(u, u) > 0.5 && pdot(v, v) > 0.5 ? P(pdot(u, v), pcross(u, v)) : P(1, 0), fs[k] = t->sa;
        }
    }
    if (f && fs) rc = solids_match(g->A, g->B, f, f + m, f + 2 * m, fs, m, g->step, g->h, 0.05 * g->A->diag, &g->so, &g->tv);
    free(f), free(fs);
    return rc;
}

/* the lines to be paired: all but the paper, and a key in ink's colour areas (skins, below) */
static void lines_used(const drawing *d, unsigned char *use) {
    for (int i = 0; i < d->nsp; i++) use[i] = d->sp[i].shape != d->bg && !(d->kind && d->kind[d->sp[i].shape] == K_AREA);
}

static int gap_build(gap *g, drawing *A, drawing *B, const b1u_ib_opts *o, char *err, size_t errn) {
    memset(g, 0, sizeof *g);
    g->A = A, g->B = B;
    double diag = A->diag;
    g->step = clampd(diag / 700, 0.35, 4);
    g->h = fmax(4 * g->step, diag / 80);
    int rc = -1;
    unsigned char *useA = calloc((size_t)A->nsp + 1, 1), *useB = calloc((size_t)B->nsp + 1, 1);
    unsigned char *shB = calloc((size_t)B->nsh + 1, 1);
    if (!useA || !useB || !shB) goto done;
    lines_used(A, useA), lines_used(B, useB);
    if (A->kind && (ground_build(&g->gr[0], A, g->step) || ground_build(&g->gr[1], B, g->step))) goto done;
    if (A->kind && parts_build(g->pp, g->gr)) goto done;
    int same = same_structure(A, B);
    if (o->match == B1U_IB_MATCH_ORDER && !same) {
        snprintf(err, errn, "the keys are not built the same way (shapes and subpaths differ), so they cannot be paired by order");
        goto done;
    }
    if (same && o->match != B1U_IB_MATCH_SHAPE) {
        for (int i = 0; i < A->nsh; i++)
            if (i != A->bg && !(A->kind && A->kind[i] == K_AREA) && pair_shapes(A, i, B, i, g->step, &g->tv, useA, useB)) goto done;
        g->by_order = 1;
        /* the same counts by chance (two traced drawings): if the pairs lie far apart, pair by
         * geometry instead */
        if (o->match == B1U_IB_MATCH_AUTO && pairing_error(&g->tv) > 0.06 * diag) {
            for (int i = 0; i < g->tv.n; i++) track_free(&g->tv.t[i]);
            g->tv.n = 0;
            lines_used(A, useA), lines_used(B, useB);
            g->by_order = 0;
        }
    }
    if (!g->by_order) {
        if (o->match != B1U_IB_MATCH_SHAPE) /* shapes with the same id */
            for (int i = 0; i < A->nsh; i++) {
                if (i == A->bg || !A->sh[i].id[0] || (A->kind && A->kind[i] == K_AREA)) continue;
                for (int j = 0; j < B->nsh; j++)
                    if (j != B->bg && !shB[j] && !strcmp(A->sh[i].id, B->sh[j].id)) {
                        shB[j] = 1;
                        if (pair_shapes(A, i, B, j, g->step, &g->tv, useA, useB)) goto done;
                        break;
                    }
            }
        if (match_geometry(A, B, g->gr, g->pp, useA, useB, g->step, g->h, &g->so, &g->ly, &g->tv)) goto done;
    } else if (A->kind && solids_as_paired(g)) goto done;
    for (int i = 0; i < g->tv.n; i++) {
        int k = g->tv.t[i].kind;
        g->npair += k == TK_PAIR && !g->tv.t[i].hide, g->nappear += k == TK_APPEAR, g->nvanish += k == TK_VANISH;
    }
    if (reshift_closed(&g->tv, g->h)) goto done;
    int tones = !A->kind && tones_under_lines(A) && tones_under_lines(B);
    for (int i = 0; tones && i < g->tv.n; i++) {
        track *t = &g->tv.t[i];
        t->tone = (t->sa >= 0 && A->sh[t->sa].fill && !A->sh[t->sa].stroke) || (t->sb >= 0 && B->sh[t->sb].fill && !B->sh[t->sb].stroke);
    }
    if (motion_build(&g->M, g->tv.t, g->tv.n, g->gr[0].m ? g->gr : NULL, g->step, g->h, diag)) goto done;
    {
        int k = 0;
        for (int i = 0; i < g->tv.n; i++) {
            if (g->tv.t[i].hide) track_free(&g->tv.t[i]);
            else g->tv.t[k++] = g->tv.t[i];
        }
        g->tv.n = k;
    }
    /* the drawing order */
    {
        int n = g->tv.n, maxn = 2;
        int *key = malloc(sizeof(int) * 2 * (size_t)(n + 1));
        g->order = malloc(sizeof(int) * (size_t)(n + 1));
        if (!key || !g->order) {
            free(key);
            goto done;
        }
        for (int i = 0; i < n; i++) {
            const track *t = &g->tv.t[i];
            int at = t->kind == TK_APPEAR ? A->nsh + t->sb : t->sa;
            /* a tone under every line, as its key has it; a lid over what it uncovers */
            key[2 * i] = t->tone ? at - A->nsh - B->nsh : t->lid ? A->nsh + B->nsh + i : t->ord >= 0 ? t->ord : at;
            key[2 * i + 1] = i;
            if (t->n + 2 > maxn) maxn = t->n + 2;
        }
        qsort(key, (size_t)n, 2 * sizeof(int), cmp_pair_int);
        for (int i = 0; i < n; i++) g->order[i] = key[2 * i + 1];
        free(key);
        g->sub = malloc(sizeof(pt) * (size_t)(maxn + 5));
        g->pin = malloc((size_t)maxn + 5);
        g->vis = malloc((size_t)maxn + 3), g->cvis = malloc((size_t)maxn + 3);
        if (!g->sub || !g->pin || !g->vis || !g->cvis) goto done;
    }
    g->nline = g->tv.n;
    if (A->kind && rims_build(g)) goto done;
    if (tone_build(g)) goto done;
    if (junctions_build(g, o->arcs)) goto done;
    if (A->kind && (line_widths(g) || skins_build(g, o->arcs))) goto done;
    rc = 0;
done:
    free(useA), free(useB), free(shB);
    if (rc && !err[0]) snprintf(err, errn, "out of memory");
    return rc;
}

/* attr="#rrggbb" (and attr-opacity when not opaque) */
static void put_paint(sbuf *sb, const char *name, const double *c) {
    double v[3] = {c[0] * 255, c[1] * 255, c[2] * 255};
    sb_printf(sb, " %s=\"", name);
    put_hex(sb, v);
    sb_str(sb, "\"");
    if (c[3] < 0.995) {
        sb_printf(sb, " %s-opacity=\"", name);
        sb_num(sb, clampd(c[3], 0, 1));
        sb_str(sb, "\"");
    }
}

static void put_pt(sbuf *sb, pt p) {
    sb_num(sb, p.x);
    sb_str(sb, " ");
    sb_num(sb, p.y);
}

/* when each sample of a line one key has is uncovered or covered: a lid whose path between the
 * keys, seen from the line (its own carry taken off), runs over the sample at fraction v of the
 * way. A lid that opens uncovers the iris below it as it goes, and one that shuts covers it; so it
 * times the open key's lines. A shut key's fringe or shadow on its path is not its own, but what
 * that key draws wholly inside the path (a highlight, a shade) is on the lid itself, and is there
 * only where the lid has come down past it: from then on as it shuts, till then as it opens, and in
 * the shut key's half of the move (drawn whole at the middle drawing, it lay over the eye).
 *
 * A sample of the open key's short of where an opening lid sets off (by a sweep, or half the lid's
 * length when that is more) was under its fold all along (the lower iris of a shut eye) and shows
 * from the first in-between, and one as far past where a shutting lid stops shows until the last.
 * One a little past where an opening lid stops (three sample spacings), or as little short of where
 * a shutting one sets off, is timed to that key: the iris's top, drawn up to the lid and under its
 * line, shows only with the lid there. Where the lid passes over the sample on its way as well,
 * that is when: an iris that looks aside slides under the lid as it goes. A sweep that runs over the
 * sample comes first: only a sample no sweep runs over takes that reach, so a short sweep by a
 * corner, reaching far back, never times a sample that the lid itself passes over. What lies past an
 * end of the lid, on its line drawn on by a third of its length (the eye goes on past the lid's heavy
 * line), is timed as that passes, and a stretch no sweep runs over between two that one does is timed
 * between them.
 *
 * Where each key's eye is in its own half of the move (half), so is what the lid uncovers or covers.
 * -2: no lid sweeps over it, and the line keeps to its half of the move, whole; so does a line the
 * sweeps time less than half of (a strand whose tip reaches under a lid), rather than being
 * uncovered piece by piece. */
static int reveal_times(gap *g, track *t) {
    const motion *M = &g->M;
    int n = t->n, app = t->kind == TK_APPEAR;
    t->rv = malloc(sizeof(double) * (size_t)(n + 1));
    if (!t->rv) return -1;
    t->nrv = 0;
    double tol2 = g->step * g->step, min2 = 4 * g->step * g->step;
    /* the open key's lines under the lid, then the shut key's on it (own) */
    for (int own = 0; own < 2 && !t->nrv; own++) {
        int nconsid = 0;
        for (int i = 0; i < n; i++) {
            t->rv[i] = -2;
            if (!t->mode || t->mode[i] != 3) continue;
            nconsid++;
            pt q = app ? t->pb[i] : t->pa[i];
            pt o = track_at_x(M, t, i, app ? 0 : 1, app ? M->va : M->vb);
            pt r = app ? psub(q, o) : psub(o, q);
            double bd = tol2, bv = 0, xd = tol2, xv = 0, sdd = 1e300, sv = 0;
            int found = 0, xfound = 0, sfound = 0, bh = 0, xh = 0, sh = 0, late = 1;
            for (int k = 0; k < g->tv.n; k++) {
                const track *e = &g->tv.t[k];
                /* the lid that shuts has the open key's lines (A's) under it and the shut key's (B's) on
                 * it; the one that opens, B's under it and A's on it */
                if (e->kind != TK_PAIR || e->lid != (app != own ? 2 : 1)) continue;
                int j0 = 0, j1 = e->n - 1, hf = e->half;
                if (!e->closed && e->t0 > e->h0) j0 = e->h0, j1 = e->t0;
                /* the lid's fold reaches half its length past where it sets off (or stops) */
                const pt *lk = app ? e->pb : e->pa;
                double le = 0;
                for (int j = j0 + 1; j <= j1; j++) le += plen(psub(lk[j], lk[j - 1]));
                for (int j = j0; j <= j1; j++) {
                    pt s0 = app ? padd(e->pa[j], r) : e->pa[j], s1 = app ? e->pb[j] : psub(e->pb[j], r);
                    pt dv = psub(s1, s0);
                    double L2 = pdot(dv, dv);
                    if (L2 < min2) continue;
                    double v = pdot(psub(q, s0), dv) / L2, w = fmax(1, 0.5 * le / sqrt(L2)), ds = g->step / sqrt(L2);
                    /* a little past where an opening lid stops, or short of where a shutting one sets off */
                    double lo = app ? -ds : -3 * ds, hi = app ? 1 + 3 * ds : 1 + ds;
                    /* past either end of the lid, on its line drawn on (by a third of its length): the eye
                     * goes on beyond the lid's heavy line, and what is there is uncovered as that passes */
                    if ((j == j0 || j == j1) && j1 > j0) {
                        int jn = j == j0 ? j0 + 1 : j1 - 1;
                        pt oa = psub(e->pa[j], e->pa[jn]), ob = psub(e->pb[j], e->pb[jn]);
                        pt out = padd(pmul(oa, 1 / fmax(plen(oa), 1e-9)), pmul(ob, 1 / fmax(plen(ob), 1e-9)));
                        double cr = pcross(dv, out), ol = plen(out);
                        if (fabs(cr) > 0.1 * sqrt(L2) * ol) {
                            double x = pcross(psub(q, s0), out) / cr, past = pcross(dv, psub(q, s0)) / cr * ol;
                            if (x >= lo && x <= hi && past > 0 && past <= le / 3 && past < sdd) sdd = past, sv = x, sfound = 1, sh = hf;
                        }
                    }
                    if (app ? v < -w || v > hi : v < lo || v > 1 + w) continue;
                    double d = pd2(q, padd(s0, P(dv.x * v, dv.y * v)));
                    if (v >= lo && v <= hi) { /* within the move first, then a little past it */
                        int o1 = v < 0 || v > 1;
                        if (d < tol2 && (o1 < late || (o1 == late && d < bd))) late = o1, bd = d, bv = v, found = 1, bh = hf;
                    } else if (d < xd)
                        xd = d, xv = v, xfound = 1, xh = hf;
                }
            }
            if (own && !found && !sfound) continue;
            if (found || sfound || xfound) t->rv[i] = clampd(found ? bv : sfound ? sv : xv, 0, 1), t->nrv++;
            if (own || (found ? bh : sfound ? sh : xfound && xh)) t->rv[i] = app ? fmax(t->rv[i], 0.5 - 1e-9) : fmin(t->rv[i], 0.5);
        }
        /* a line the lid sweeps over only in part (a strand whose tip reaches under a brow) keeps to its
         * half of the move, whole: it is not uncovered piece by piece */
        if (own ? t->nrv < nconsid : 2 * t->nrv < nconsid) {
            for (int i = 0; i < n; i++) t->rv[i] = -2;
            t->nrv = 0;
        }
    }
    /* a stretch no sweep runs over, between two samples that one does (the side of an iris past the
     * end of the lid's heavy line), is timed between them */
    if (t->nrv) {
        int s0 = 0, len;
        while (t->rv[s0] < -1) s0++;
        len = t->closed ? n : n - 1 - s0;
        for (int k = 0, l; k < len; k += l) {
            int i = (s0 + k) % n;
            for (l = 1; k + l < len && t->rv[(i + l) % n] < -1;) l++;
            double v0 = t->rv[i], v1 = t->rv[(i + l) % n];
            for (int z = 1; z < l && v1 >= -1; z++) t->rv[(i + z) % n] = v0 + (v1 - v0) * z / l, t->nrv++;
        }
    }
    return 0;
}

/* which samples of a line one key has are drawn at u; returns how many */
static int one_key_visible(const track *t, double uc, unsigned char *vis) {
    int app = t->kind == TK_APPEAR, nv = 0;
    for (int i = 0; i < t->n; i++) {
        double r = t->rv ? t->rv[i] : -2;
        vis[i] = (unsigned char)(r < -1 ? (app ? uc >= 0.5 : uc < 0.5) : (app ? uc > r : uc < r));
        nv += vis[i];
    }
    return nv;
}

static void put_bezier(sbuf *sb, const bez *z) {
    if (z->line) {
        sb_str(sb, "L");
        put_pt(sb, z->p[3]);
        return;
    }
    sb_str(sb, "C");
    for (int k = 1; k < 4; k++) {
        if (k > 1) sb_str(sb, " ");
        put_pt(sb, z->p[k]);
    }
}

static void put_beziers(sbuf *sb, const bezv *v, int closed) {
    if (!v->n) return;
    sb_str(sb, "M");
    put_pt(sb, v->b[0].p[0]);
    for (int i = 0; i < v->n; i++) put_bezier(sb, &v->b[i]);
    if (closed) sb_str(sb, "Z");
}

/* a run of points as path data, fitted with cubics; ends: a closed run's first and last points
 * kept as corners, so the edge from the last back to the first is straight */
static void put_run_ends(gap *g, sbuf *sb, const pt *q, int n, int closed, int ends, double tol) {
    if (n < 2) return;
    memset(g->pin, 0, (size_t)n);
    if (ends) g->pin[0] = g->pin[n - 1] = 1;
    fit_points(q, g->pin, n, closed, 0, tol, &g->bz);
    put_beziers(sb, &g->bz, closed);
}

static void put_run(gap *g, sbuf *sb, const pt *q, int n, int closed, double tol) { put_run_ends(g, sb, q, n, closed, 0, tol); }

static pt at_frac(const pt *q, int n, double x) {
    if (x <= 0) return q[0];
    if (x >= n - 1) return q[n - 1];
    int i = (int)floor(x);
    return plerp(q[i], q[i + 1], x - i);
}

/* the part of q between fractional indices lo and hi, as path data */
static void put_range(gap *g, sbuf *sb, const pt *q, int n, double lo, double hi, double tol) {
    if (hi - lo < 0.5) return;
    int k = 0;
    g->sub[k++] = at_frac(q, n, lo);
    for (int i = (int)floor(lo) + 1; i < hi && i < n; i++) g->sub[k++] = q[i];
    g->sub[k++] = at_frac(q, n, hi);
    put_run(g, sb, g->sub, k, 0, tol);
}

/* where a run of samples that is drawn ends, a its last sample, b the one before it, off the next, not
 * drawn: halfway to that one, or at a where that one lies further off than twice the step from b to a
 * (where a line parts) */
static pt run_end(pt b, pt a, pt off) { return pd2(a, off) > 4 * pd2(a, b) ? a : plerp(a, off, 0.5); }

/* the runs of q that are drawn (g->vis), two samples or more, each from halfway to the hidden
 * sample before it to halfway to the one after (run_end): a closed line's runs may wrap past its start.
 * close: each run closed (a tone's uncovered part, closed along the lid that uncovers it, the
 * corners where the lid cuts its outline kept sharp, so the fill never rounds over the lid) */
static void put_visible(gap *g, sbuf *sb, const pt *q, int n, int closed, int close, double tol) {
    int s = 0;
    if (closed)
        while (s < n && g->vis[s]) s++;
    if (s == n) {
        put_run(g, sb, q, n, 1, tol);
        return;
    }
    for (int k = 0; k < n;) {
        int i = closed ? (s + k) % n : k;
        if (!g->vis[i]) {
            k++;
            continue;
        }
        int e = k;
        while (e + 1 < n && g->vis[closed ? (s + e + 1) % n : e + 1]) e++;
        if (e > k) {
            int m = 0, first = i, last = closed ? (s + e) % n : e;
            if (closed || k > 0) g->sub[m++] = run_end(q[(first + 1) % n], q[first], q[(first - 1 + n) % n]);
            for (int z = k; z <= e; z++) g->sub[m++] = q[closed ? (s + z) % n : z];
            if (closed || e < n - 1) g->sub[m++] = run_end(q[(last - 1 + n) % n], q[last], q[(last + 1) % n]);
            put_run_ends(g, sb, g->sub, m, close, close, tol);
        }
        k = e + 1;
    }
}

static void lerp4(const float *a, const float *b, double t, double *o) {
    for (int k = 0; k < 4; k++) o[k] = a[k] + (b[k] - a[k]) * t;
}

static void put_svg_open(sbuf *sb, const drawing *A, const char *note) {
    const b1u_svg_info *in = &A->info;
    sb_str(sb, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"");
    sb_num(sb, in->width);
    sb_str(sb, "\" height=\"");
    sb_num(sb, in->height);
    sb_str(sb, "\" viewBox=\"");
    for (int k = 0; k < 4; k++) {
        if (k) sb_str(sb, " ");
        sb_num(sb, in->viewbox[k]);
    }
    sb_str(sb, "\">\n<!-- ");
    sb_str(sb, note);
    sb_str(sb, " -->\n");
}

/* ---------------------------------------------------------------- tones, in-betweened as areas */

/* The tones of a pencil key (its shading: filled shapes with no line, under the lines) are cut by
 * the tracer into flat patches that differ from key to key: a patch in one key is two in the
 * next, or merged with its neighbour, or a little larger. In-betweened patch by patch as lines
 * are, a patch paired with part of another leaves the rest of it as an open piece, never filled,
 * so tone is missing near the second key; and a patch only one key has changes at the middle
 * drawing. So the tones are in-betweened as areas. Each key's tones are carried to the
 * in-between by the motion (each point by the vertices round it, as a line one key has is) and
 * laid on a grid of cells in their key's order, each cell taking the tone drawn last over it.
 * The tones of both keys are sorted by lightness into a few levels. Level by level, lightest
 * first, the area at that level or darker in each key is taken as a signed distance (felt no
 * further than 2% of the drawing's diagonal outside it), and the two are blended by u. The tone
 * at that level is cut into pieces (cells of tone in either key, side by side), each owning the
 * cells nearer it than any other piece; in each, the line is put where the area inside it is the
 * piece's areas in the keys blended by u (and inside the line of the level before, so the levels
 * nest as the keys' do). Where the keys' tones overlap once carried, one turns into the other; a
 * piece only one key has shrinks away evenly over the move, to the middle of its shape (or
 * grows from it); and no piece takes another's area. Nothing is left open and nothing changes
 * at the middle drawing. Each piece of a level is drawn in the colour of that level's tones under
 * it in each key, blended by u, so the in-betweens keep the keys' own greys. A key's warm tones
 * (yellow, cream, peach or pink highlights over grey or lavender shading) are as light as some of
 * its shading, and the shading of one key may be a level darker in the next; a piece coloured by
 * every tone of its level would then take the highlights' colour across the body. So the warm
 * tones are a stack of levels of their own, drawn over the rest; below it they still nest with
 * the others (no gap opens where a highlight leaves) but give no colour. Keys with no lines
 * (cels) are left as they were: their fills are their drawing. */

#define TBIG 1e20

/* the squared distance from each cell of a row to the nearest set cell (f 0 there, TBIG
 * elsewhere, or a column's squared distances so far): the lower envelope of the parabolas rooted
 * at the cells. v and z are work arrays of n and n + 1. */
static void edt1(const double *f, int n, double *d, int *v, double *z) {
    int k = 0;
    v[0] = 0, z[0] = -1e300, z[1] = 1e300;
    for (int q = 1; q < n; q++) {
        double s = ((f[q] + (double)q * q) - (f[v[k]] + (double)v[k] * v[k])) / (2.0 * (q - v[k]));
        while (k > 0 && s <= z[k]) {
            k--;
            s = ((f[q] + (double)q * q) - (f[v[k]] + (double)v[k] * v[k])) / (2.0 * (q - v[k]));
        }
        k++;
        v[k] = q, z[k] = s, z[k + 1] = 1e300;
    }
    k = 0;
    for (int q = 0; q < n; q++) {
        while (z[k + 1] < q) k++;
        double dq = q - v[k];
        d[q] = dq * dq + f[v[k]];
    }
}

/* the signed distance from each cell of a w x h mask (cells of cs) to its edge, negative inside:
 * to the nearest centre of a cell on the other side, less half a cell (Felzenszwalb and
 * Huttenlocher's transform, rows then columns). T is w * h, f and d max(w, h), v max(w, h), z
 * max(w, h) + 1. */
static void sdf_mask(const uint8_t *m, int w, int h, double cs, double *out, double *T, double *f, double *d, int *v, double *z) {
    for (int pass = 0; pass < 2; pass++) { /* to the nearest inside cell, then to the nearest outside one */
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) f[x] = (m[(size_t)y * w + x] != 0) == (pass == 0) ? 0 : TBIG;
            edt1(f, w, d, v, z);
            for (int x = 0; x < w; x++) T[(size_t)y * w + x] = d[x];
        }
        for (int x = 0; x < w; x++) {
            for (int y = 0; y < h; y++) f[y] = T[(size_t)y * w + x];
            edt1(f, h, d, v, z);
            for (int y = 0; y < h; y++) {
                size_t c = (size_t)y * w + x;
                int in = m[c] != 0;
                if (in != (pass == 1)) continue;
                double r = (sqrt(d[y]) - 0.5) * cs;
                out[c] = in ? -r : r;
            }
        }
    }
}

typedef struct {
    double x;
    int dir;
} xing;

static int cmp_xing(const void *a, const void *b) {
    const xing *p = a, *q = b;
    return p->x < q->x ? -1 : p->x > q->x ? 1 : p->dir - q->dir;
}

/* the cells of a w x h grid (cells of cs from (x0, y0)) whose centres a shape covers: its rings
 * (closed, rn[k] points at ring[k]) by its fill rule; those cells are set to val, others left */
static int fill_shape(int *m, int w, int h, double x0, double y0, double cs, pt *const *ring, const int *rn, int nr, int evenodd, int val) {
    int *row = calloc((size_t)h + 2, sizeof(int)); /* where each row's crossings start */
    xing *all = NULL;
    if (!row) return -1;
    for (int pass = 0; pass < 2; pass++) {
        for (int k = 0; k < nr; k++)
            for (int i = 0; i < rn[k]; i++) {
                pt a = ring[k][i], b = ring[k][i + 1 < rn[k] ? i + 1 : 0];
                double lo = (fmin(a.y, b.y) - y0) / cs - 1.5, hi = (fmax(a.y, b.y) - y0) / cs + 0.5; /* (a row to spare each way) */
                if (!(hi >= 0 && lo < h)) continue;
                for (int j = lo > 0 ? (int)lo : 0; j < h && j <= hi; j++) {
                    double yc = y0 + (j + 0.5) * cs;
                    if ((a.y <= yc) == (b.y <= yc)) continue;
                    if (pass) all[row[j]++] = (xing){a.x + (yc - a.y) * (b.x - a.x) / (b.y - a.y), b.y > a.y ? 1 : -1};
                    else row[j + 1]++;
                }
            }
        if (pass) break;
        for (int j = 0; j < h; j++) row[j + 1] += row[j];
        if (!(all = malloc(sizeof(xing) * (size_t)(row[h] + 1)))) {
            free(row);
            return -1;
        }
    }
    for (int j = 0, at = 0; j < h; j++) { /* (row j's end is now in row[j]) */
        xing *xs = all + at;
        int nx = row[j] - at;
        at = row[j];
        if (nx < 2) continue;
        qsort(xs, (size_t)nx, sizeof(xing), cmp_xing);
        int wind = 0;
        for (int q = 0; q + 1 < nx; q++) {
            wind += xs[q].dir;
            if (evenodd ? !(wind & 1) : !wind) continue;
            /* the cells whose centres lie in [xs[q].x, xs[q + 1].x) */
            double i0 = ceil((xs[q].x - x0) / cs - 0.5), i1 = ceil((xs[q + 1].x - x0) / cs - 0.5);
            int a = i0 < 0 ? 0 : i0 > w ? w : (int)i0, b = i1 < 0 ? 0 : i1 > w ? w : (int)i1;
            for (int i = a; i < b; i++) m[(size_t)j * w + i] = val;
        }
    }
    free(row), free(all);
    return 0;
}

/* the zero line of D (w x h values at the cells' centres, not negative all round the border) as
 * closed loops, by marching squares (a saddle split as its centre, the corners' mean, lies); each
 * loop's points go to the curve fit and out as path data. A speck of a cell or two is left out. */
static int put_zero_loops(gap *g, sbuf *sb, const double *D, int w, int h, double x0, double y0, double cs, double tol) {
    size_t nh = (size_t)h * (w - 1), ne = nh + (size_t)(h - 1) * w;
    int *link = malloc(sizeof(int) * 2 * ne);
    uint8_t *seen = calloc(ne, 1), *pin = NULL;
    pt *q = NULL;
    int rc = -1, capq = 0, nq;
    if (!link || !seen) goto out;
    for (size_t e = 0; e < 2 * ne; e++) link[e] = -1;
#define EH(i, j) ((size_t)(j) * (w - 1) + (size_t)(i))
#define EV(i, j) (nh + (size_t)(j) * w + (size_t)(i))
    for (int j = 0; j + 1 < h; j++)
        for (int i = 0; i + 1 < w; i++) {
            double a = D[(size_t)j * w + i], b = D[(size_t)j * w + i + 1], c = D[(size_t)(j + 1) * w + i + 1], d = D[(size_t)(j + 1) * w + i];
            int code = (a < 0) | (b < 0) << 1 | (c < 0) << 2 | (d < 0) << 3;
            if (!code || code == 15) continue;
            size_t T = EH(i, j), Bm = EH(i, j + 1), L = EV(i, j), R = EV(i + 1, j);
            size_t sg[4];
            int ns = 0, mid = a + b + c + d < 0;
            switch (code) {
            case 1: case 14: sg[0] = L, sg[1] = T, ns = 2; break;
            case 2: case 13: sg[0] = T, sg[1] = R, ns = 2; break;
            case 3: case 12: sg[0] = L, sg[1] = R, ns = 2; break;
            case 4: case 11: sg[0] = R, sg[1] = Bm, ns = 2; break;
            case 6: case 9: sg[0] = T, sg[1] = Bm, ns = 2; break;
            case 7: case 8: sg[0] = Bm, sg[1] = L, ns = 2; break;
            case 5: /* a and c in */
                if (mid) sg[0] = T, sg[1] = R, sg[2] = Bm, sg[3] = L;
                else sg[0] = L, sg[1] = T, sg[2] = R, sg[3] = Bm;
                ns = 4;
                break;
            case 10: /* b and d in */
                if (mid) sg[0] = L, sg[1] = T, sg[2] = R, sg[3] = Bm;
                else sg[0] = T, sg[1] = R, sg[2] = Bm, sg[3] = L;
                ns = 4;
                break;
            }
            for (int s = 0; s < ns; s += 2)
                for (int z = 0; z < 2; z++) {
                    size_t e = sg[s + z], o = sg[s + 1 - z];
                    link[2 * e + (link[2 * e] >= 0)] = (int)o;
                }
        }
    for (size_t e0 = 0; e0 < ne; e0++) {
        if (link[2 * e0] < 0 || seen[e0]) continue;
        nq = 0;
        size_t cur = e0, prev = (size_t)-1;
        for (;;) {
            if (nq + 1 > capq) {
                int nc = capq ? 2 * capq : 256;
                pt *nqv = realloc(q, sizeof(pt) * (size_t)nc);
                uint8_t *np = realloc(pin, (size_t)nc);
                if (!nqv || !np) {
                    q = nqv ? nqv : q, pin = np ? np : pin;
                    goto out;
                }
                q = nqv, pin = np, capq = nc;
            }
            /* the crossing on edge cur */
            int horiz = cur < nh;
            size_t c0 = horiz ? cur : cur - nh;
            int i = (int)(c0 % (size_t)(horiz ? w - 1 : w)), j = (int)(c0 / (size_t)(horiz ? w - 1 : w));
            double va = D[(size_t)j * w + i], vb = horiz ? D[(size_t)j * w + i + 1] : D[(size_t)(j + 1) * w + i];
            double t = va / (va - vb);
            q[nq++] = P(x0 + (i + 0.5 + (horiz ? t : 0)) * cs, y0 + (j + 0.5 + (horiz ? 0 : t)) * cs);
            seen[cur] = 1;
            size_t nx = (size_t)link[2 * cur];
            if (nx == prev || seen[nx]) nx = link[2 * cur + 1] >= 0 ? (size_t)link[2 * cur + 1] : nx;
            if (seen[nx]) break;
            prev = cur, cur = nx;
        }
        /* a speck of a cell or two is no tone */
        double ar = 0;
        for (int k = 0; k < nq; k++) ar += q[k].x * q[(k + 1) % nq].y - q[(k + 1) % nq].x * q[k].y;
        if (nq < 4 || fabs(ar) < 4 * cs * cs) continue;
        memset(pin, 0, (size_t)nq);
        fit_points(q, pin, nq, 1, 0, tol, &g->bz);
        if (!g->bz.n) continue;
        sb_str(sb, "M");
        put_pt(sb, g->bz.b[0].p[0]);
        for (int k = 0; k < g->bz.n; k++) {
            const bez *bz = &g->bz.b[k];
            if (bz->line) {
                sb_str(sb, "L");
                put_pt(sb, bz->p[3]);
            } else {
                sb_str(sb, "C");
                put_pt(sb, bz->p[1]);
                sb_str(sb, " ");
                put_pt(sb, bz->p[2]);
                sb_str(sb, " ");
                put_pt(sb, bz->p[3]);
            }
        }
        sb_str(sb, "Z");
    }
#undef EH
#undef EV
    rc = 0;
out:
    free(link), free(seen), free(q), free(pin);
    return rc;
}

/* whether a drawing's tones are under its lines, as the tracer draws pencil keys: it has a
 * stroked line, and no filled shape without a line comes after one */
static int tones_under_lines(const drawing *d) {
    int lines = 0;
    for (int s = 0; s < d->nsh; s++) {
        const b1u_svg_shape *sh = &d->sh[s];
        if (s == d->bg) continue;
        if (sh->stroke) lines = 1;
        else if (sh->fill && lines) return 0;
    }
    return lines;
}

static double ring_area(const pt *p, int n) {
    double a = 0;
    for (int i = 0; i < n; i++) a += pcross(p[i], p[(i + 1) % n]);
    return fabs(a) / 2;
}

enum { TONE_LEVELS = 10 };

typedef struct {
    double lum;
    int s;
} tlum;

/* lightest first; ties by shape */
static int cmp_tlum(const void *x, const void *y) {
    const tlum *a = x, *b = y;
    if (a->lum != b->lum) return a->lum > b->lum ? -1 : 1;
    return a->s - b->s;
}

/* the tones drawn as areas: which shapes, the levels of grey they are sorted into, and their
 * rings with the vertices they ride. A filled shape with no line, in keys whose tones are under
 * their lines, is a tone, drawn as an area, and so is every shape paired with it; unless a lid
 * sweeps one of them (an iris the lid uncovers keeps its timing) or one is paired with a shape
 * that is not a tone: then they all stay lines. The tones of both keys are sorted by lightness
 * into up to TONE_LEVELS levels (k-means, weighted by area, from the quantiles), lightest first;
 * g->areaA and areaB hold each shape's level + 1 (0: not drawn as an area). The warm tones, when
 * some are not, are also sorted into a stack of their own by the same levels: levels nlev0.. of
 * g, the shape's level there + 1 in g->warmA and warmB. Below that stack a level's colour is its
 * other tones'; there, its warm tones'. */
static int warm_tone(const float *c) {
    return (c[0] - c[1]) + (c[0] + c[1]) / 2 - c[2] > 0.02f; /* red over green, and both over blue */
}

static int tone_build(gap *g) {
    drawing *A = g->A, *B = g->B;
    const motion *M = &g->M;
    int na = A->nsh, nb = B->nsh, ns = na + nb, rc = -1, nt = 0, k = 0;
    int *par = malloc(sizeof(int) * (size_t)(ns + 1)), *idx = malloc(sizeof(int) * (size_t)(ns + 1)), *lv = malloc(sizeof(int) * (size_t)(ns + 1));
    int *lvw = malloc(sizeof(int) * (size_t)(ns + 1));
    uint8_t *tone = calloc((size_t)ns + 1, 1), *keep = calloc((size_t)ns + 1, 1);
    double *lum = calloc((size_t)ns + 1, sizeof(double)), *area = calloc((size_t)ns + 1, sizeof(double)), *tall = NULL;
    double ctr[TONE_LEVELS];
    grid gr[2];
    memset(gr, 0, sizeof gr);
    g->areaA = calloc((size_t)na + 1, 1), g->areaB = calloc((size_t)nb + 1, 1);
    g->warmA = calloc((size_t)na + 1, 1), g->warmB = calloc((size_t)nb + 1, 1);
    if (!par || !idx || !lv || !lvw || !tone || !keep || !lum || !area || !g->areaA || !g->areaB || !g->warmA || !g->warmB) goto done;
    if (M->nv <= 0 || A->kind || !tones_under_lines(A) || !tones_under_lines(B)) {
        rc = 0;
        goto done;
    }
    for (int s = 0; s < ns; s++) {
        const drawing *d = s < na ? A : B;
        int q = s < na ? s : s - na;
        par[s] = s;
        tone[s] = q != d->bg && d->sh[q].fill && !d->sh[q].stroke;
    }
    for (int i = 0; i < g->tv.n; i++) {
        track *t = &g->tv.t[i];
        int a = t->sa, b = t->sb >= 0 ? na + t->sb : -1;
        int ta = a >= 0 && tone[a], tb = b >= 0 && tone[b];
        if (!ta && !tb) continue;
        int lid = t->lid;
        if (!lid && t->kind != TK_PAIR) {
            if (!t->rv && reveal_times(g, t)) goto done;
            lid = t->nrv > 0;
        }
        if (lid || (t->kind == TK_PAIR && ta != tb)) {
            if (a >= 0) keep[a] = 1;
            if (b >= 0) keep[b] = 1;
        }
        if (t->kind == TK_PAIR && a >= 0 && b >= 0) { /* one group */
            int ra = a, rb = b;
            while (par[ra] != ra) ra = par[ra];
            while (par[rb] != rb) rb = par[rb];
            if (ra != rb) par[ra > rb ? ra : rb] = ra < rb ? ra : rb;
        }
    }
    for (int s = 0; s < ns; s++) {
        int r = s;
        while (par[r] != r) r = par[r];
        par[s] = r;
        if (keep[s]) keep[r] = 1;
    }
    for (int s = 0; s < ns; s++) {
        if (!tone[s] || keep[par[s]]) continue;
        const drawing *d = s < na ? A : B;
        int q = s < na ? s : s - na;
        const float *c = d->sh[q].fill_rgba;
        for (int r = d->sp0[q]; r < d->sp0[q + 1]; r++) area[s] += ring_area(d->sp[r].p, d->sp[r].n);
        area[s] += 1e-6;
        lum[s] = 0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2];
        idx[nt++] = s;
    }
    if (!nt) {
        rc = 0;
        goto done;
    }
    /* the levels: from the area-weighted quantiles of lightness, moved to their members' means */
    {
        double wt = 0, lo = 1e300, hi = -1e300;
        for (int i = 0; i < nt; i++) wt += area[idx[i]], lo = fmin(lo, lum[idx[i]]), hi = fmax(hi, lum[idx[i]]);
        k = hi - lo < 1e-9 ? 1 : TONE_LEVELS < nt ? TONE_LEVELS : nt;
        /* the shapes lightest first */
        tlum *tl = malloc(sizeof(tlum) * (size_t)nt);
        if (!tl) goto done;
        for (int i = 0; i < nt; i++) tl[i].lum = lum[idx[i]], tl[i].s = idx[i];
        qsort(tl, (size_t)nt, sizeof(tlum), cmp_tlum);
        for (int i = 0; i < nt; i++) idx[i] = tl[i].s;
        free(tl);
        for (int j = 0, i = 0; j < k; j++) {
            double want = wt * (j + 0.5) / k, cum = 0;
            for (i = 0; i < nt - 1 && cum + area[idx[i]] < want; i++) cum += area[idx[i]];
            ctr[j] = lum[idx[i]];
        }
        for (int it = 0; it < 30; it++) {
            double sw[TONE_LEVELS], sl[TONE_LEVELS];
            for (int j = 0; j < k; j++) sw[j] = sl[j] = 0;
            for (int i = 0; i < nt; i++) {
                int s = idx[i], bj = 0;
                for (int j = 1; j < k; j++)
                    if (fabs(lum[s] - ctr[j]) < fabs(lum[s] - ctr[bj])) bj = j;
                lv[s] = bj, sw[bj] += area[s], sl[bj] += area[s] * lum[s];
            }
            for (int j = 0; j < k; j++)
                if (sw[j] > 0) ctr[j] = sl[j] / sw[j];
        }
        /* lightest first (the centres keep the order they started in, but sort them), and only
         * the levels some tone has */
        for (int j = 1; j < k; j++)
            for (int m = j; m > 0 && ctr[m] > ctr[m - 1]; m--) {
                double tmp = ctr[m];
                ctr[m] = ctr[m - 1], ctr[m - 1] = tmp;
            }
        int used[TONE_LEVELS], nk = 0;
        for (int j = 0; j < k; j++) used[j] = -1;
        for (int i = 0; i < nt; i++) {
            int s = idx[i], bj = 0;
            for (int j = 1; j < k; j++)
                if (fabs(lum[s] - ctr[j]) < fabs(lum[s] - ctr[bj])) bj = j;
            lv[s] = bj, used[bj] = 0;
        }
        for (int j = 0; j < k; j++)
            if (!used[j]) used[j] = nk++;
        for (int i = 0; i < nt; i++) lv[idx[i]] = used[lv[idx[i]]];
        k = nk;
    }
    /* the warm stack: the warm tones' levels, when some tones are not warm */
    int kw = 0;
    {
        int usew[TONE_LEVELS], ncool = 0;
        for (int j = 0; j < k; j++) usew[j] = -1;
        for (int i = 0; i < nt; i++) {
            int s = idx[i];
            const drawing *d = s < na ? A : B;
            lvw[s] = warm_tone(d->sh[s < na ? s : s - na].fill_rgba);
            ncool += !lvw[s];
        }
        for (int i = 0; i < nt; i++)
            if (ncool && lvw[idx[i]]) usew[lv[idx[i]]] = 0;
        for (int j = 0; j < k; j++)
            if (!usew[j]) usew[j] = kw++;
        for (int i = 0; i < nt; i++) lvw[idx[i]] = ncool && lvw[idx[i]] ? usew[lv[idx[i]]] : -1;
    }
    g->nlev0 = k, g->nlev = k + kw;
    g->tcol = calloc((size_t)(k + kw) * 10, sizeof(double));
    tall = calloc((size_t)k * 10, sizeof(double)); /* every tone's, for a level with only warm ones */
    if (!g->tcol || !tall) goto done;
    if (grid_build(&gr[0], M->va, M->nv, g->h) || grid_build(&gr[1], M->vb, M->nv, g->h)) goto done;
    double e2 = g->h * g->h;
    /* the rings, each key's in its drawing order */
    for (int s = 0; s < ns; s++) {
        if (!tone[s] || keep[par[s]]) continue;
        int side = s >= na, q = side ? s - na : s;
        const drawing *d = side ? B : A;
        (side ? g->areaB : g->areaA)[q] = (uint8_t)(lv[s] + 1);
        if (lvw[s] >= 0) (side ? g->warmB : g->warmA)[q] = (uint8_t)(lvw[s] + 1);
        double *c = g->tcol + ((size_t)(lvw[s] >= 0 ? k + lvw[s] : lv[s]) * 2 + side) * 5, *ca = tall + ((size_t)lv[s] * 2 + side) * 5;
        for (int j = 0; j < 4; j++) c[j] += d->sh[q].fill_rgba[j] * area[s], ca[j] += d->sh[q].fill_rgba[j] * area[s];
        c[4] += area[s], ca[4] += area[s];
        for (int r0 = d->sp0[q]; r0 < d->sp0[q + 1]; r0++) {
            const subp *sp = &d->sp[r0];
            int n = sp->n;
            if (n >= 2 && sp->p[n - 1].x == sp->p[0].x && sp->p[n - 1].y == sp->p[0].y) n--;
            if (n < 3) continue;
            tring *nr = xgrow(g->tr, &g->captr, g->ntr + 1, sizeof(tring));
            if (!nr) goto done;
            g->tr = nr;
            tring *r = &g->tr[g->ntr++];
            memset(r, 0, sizeof *r);
            r->side = side, r->shape = q, r->lev = lv[s], r->n = n;
            r->p = malloc(sizeof(pt) * (size_t)n);
            r->anc = malloc(sizeof(int) * (size_t)n * IB_K);
            r->aw = malloc(sizeof(double) * (size_t)n * IB_K);
            if (!r->p || !r->anc || !r->aw) goto done;
            for (int i = 0; i < n; i++) {
                r->p[i] = sp->p[i];
                near_anchors(&gr[side], side ? M->vb : M->va, sp->p[i], e2, r->anc + (size_t)i * IB_K, r->aw + (size_t)i * IB_K);
            }
        }
    }
    /* a level below the warm stack with none but warm tones is coloured by them */
    for (int j = 0; j < k; j++)
        if (g->tcol[(size_t)j * 10 + 4] <= 0 && g->tcol[(size_t)j * 10 + 9] <= 0) memcpy(g->tcol + (size_t)j * 10, tall + (size_t)j * 10, sizeof(double) * 10);
    rc = 0;
done:
    grid_free(&gr[0]), grid_free(&gr[1]);
    free(par), free(idx), free(lv), free(lvw), free(tone), free(keep), free(lum), free(area), free(tall);
    return rc;
}

/* the k-th smallest of v[0..n) (k from 0), v reordered so that none before it is larger and none
 * after it smaller: Hoare's selection about the median of three, in a fixed order */
static double kth_smallest(double *v, long n, long k) {
    long lo = 0, hi = n - 1;
    while (lo < hi) {
        double a = v[lo], b = v[lo + (hi - lo) / 2], c = v[hi];
        double pv = a < b ? (b < c ? b : a < c ? c : a) : (a < c ? a : b < c ? c : b);
        long i = lo, j = hi;
        while (i <= j) {
            while (v[i] < pv) i++;
            while (v[j] > pv) j--;
            if (i <= j) {
                double tmp = v[i];
                v[i++] = v[j], v[j--] = tmp;
            }
        }
        if (k <= j) hi = j;
        else if (k >= i) lo = i;
        else return v[k];
    }
    return v[k];
}

/* the tones at u (motion_eval done), as the section's opening says: each key's tones carried to
 * u and laid on a grid of cells in their key's order (each cell taking the last tone over it);
 * level by level, the blended signed distance, cut where each piece keeps its share of area;
 * each piece of a level a path in its own colour; then the warm stack's levels likewise. */
static int put_tone_layer(gap *g, sbuf *sb, double u, double tol) {
    const drawing *A = g->A, *B = g->B;
    const motion *M = &g->M;
    double uc = clampd(u, 0, 1);
    int rc = -1, tot = 0, capr = 0, capb = 0;
    pt *cp = NULL, **ring = NULL;
    int *off = NULL, *rn = NULL, *vv = NULL, *Sh[2] = {NULL, NULL}, *lab = NULL, *qu = NULL, *ul = NULL, *cell = NULL, *pc = NULL;
    uint8_t *mk = NULL, *mab = NULL;
    double *plev = NULL;
    int cappc = 0;
    double *Dk[2] = {NULL, NULL}, *Dp = NULL, *T = NULL, *Sv = NULL, *f = NULL, *dd = NULL, *zz = NULL, *Db = NULL;
    if (!g->ntr) return 0;
    off = malloc(sizeof(int) * (size_t)(g->ntr + 1));
    if (!off) goto out;
    for (int r = 0; r < g->ntr; r++) off[r] = tot, tot += g->tr[r].n;
    cp = malloc(sizeof(pt) * (size_t)(tot + 1));
    if (!cp) goto out;
    double x0 = 1e300, y0 = 1e300, x1 = -1e300, y1 = -1e300;
    for (int r = 0; r < g->ntr; r++) {
        const tring *t = &g->tr[r];
        for (int i = 0; i < t->n; i++) {
            pt p = ride(M, t->anc + (size_t)i * IB_K, t->aw + (size_t)i * IB_K, t->side ? M->vb : M->va, t->p[i], M->x);
            cp[off[r] + i] = p;
            x0 = fmin(x0, p.x), y0 = fmin(y0, p.y), x1 = fmax(x1, p.x), y1 = fmax(y1, p.y);
        }
    }
    double cs = g->step;
    while ((x1 - x0) * (y1 - y0) > 4e6 * cs * cs) cs *= 2;
    double reach = 0.02 * A->diag; /* how far a key's tone is felt outside it */
    int margin = 3 + (int)ceil(reach / cs);
    x0 -= margin * cs, y0 -= margin * cs, x1 += margin * cs, y1 += margin * cs;
    int w = (int)ceil((x1 - x0) / cs) + 1, h = (int)ceil((y1 - y0) / cs) + 1, mx = w > h ? w : h;
    size_t n = (size_t)w * h;
    Sh[0] = calloc(n, sizeof(int)), Sh[1] = calloc(n, sizeof(int)), lab = malloc(sizeof(int) * n), qu = malloc(sizeof(int) * n), mk = malloc(n);
    ul = malloc(sizeof(int) * n), cell = malloc(sizeof(int) * n), mab = malloc(n);
    Dk[0] = malloc(sizeof(double) * n), Dk[1] = malloc(sizeof(double) * n), Dp = malloc(sizeof(double) * n);
    T = malloc(sizeof(double) * n), Sv = malloc(sizeof(double) * n);
    f = malloc(sizeof(double) * (size_t)(mx + 1)), dd = malloc(sizeof(double) * (size_t)(mx + 1)), zz = malloc(sizeof(double) * (size_t)(mx + 2));
    vv = malloc(sizeof(int) * (size_t)(mx + 1));
    if (!Sh[0] || !Sh[1] || !lab || !qu || !mk || !ul || !cell || !mab || !Dk[0] || !Dk[1] || !Dp || !T || !Sv || !f || !dd || !zz || !vv) goto out;
    /* each key's tones in its order, each shape by its own fill rule: the cell takes the shape */
    for (int r = 0; r < g->ntr;) {
        const tring *t = &g->tr[r];
        int e = r + 1;
        while (e < g->ntr && g->tr[e].side == t->side && g->tr[e].shape == t->shape) e++;
        if (e - r > capr) {
            pt **r2 = realloc(ring, sizeof(pt *) * (size_t)(e - r));
            if (!r2) goto out;
            ring = r2;
            int *n2 = realloc(rn, sizeof(int) * (size_t)(e - r));
            if (!n2) goto out;
            rn = n2, capr = e - r;
        }
        int nr = 0;
        for (int q = r; q < e; q++) ring[nr] = cp + off[q], rn[nr++] = g->tr[q].n;
        const b1u_svg_shape *sh = t->side ? &B->sh[t->shape] : &A->sh[t->shape];
        if (fill_shape(Sh[t->side], w, h, x0, y0, cs, ring, rn, nr, sh->evenodd, t->shape + 1)) goto out;
        r = e;
    }
    for (size_t q = 0; q < n; q++) Dp[q] = -TBIG;
    for (int lev = 0; lev < g->nlev; lev++) {
        size_t cnt[2] = {0, 0};
        int wl = lev >= g->nlev0, lw = wl ? lev - g->nlev0 : lev; /* a level of the warm stack, its level there */
        if (lev == g->nlev0)
            for (size_t q = 0; q < n; q++) Dp[q] = -TBIG; /* which nests in itself */
        for (int side = 0; side < 2; side++) {
            const uint8_t *lv = wl ? (side ? g->warmB : g->warmA) : side ? g->areaB : g->areaA;
            const int *S = Sh[side];
            for (size_t q = 0; q < n; q++) mk[q] = S[q] && lv[S[q] - 1] > lw, cnt[side] += mk[q];
            if (!side)
                for (size_t q = 0; q < n; q++) mab[q] = mk[q];
            else
                for (size_t q = 0; q < n; q++) mab[q] |= (uint8_t)(mk[q] << 1);
            if (cnt[side]) sdf_mask(mk, w, h, cs, Dk[side], T, f, dd, vv, zz);
            for (size_t q = 0; q < n; q++) Dk[side][q] = cnt[side] ? fmin(Dk[side][q], reach) : reach;
        }
        if (!cnt[0] && !cnt[1]) { /* and none darker: on to the warm stack, if any */
            if (!wl && g->nlev0 < g->nlev) {
                lev = g->nlev0 - 1;
                continue;
            }
            break;
        }
        double *D = Dk[0];
        for (size_t q = 0; q < n; q++) D[q] = D[q] * (1 - uc) + Dk[1][q] * uc;
        /* the pieces of tone at this level in either key (cells side by side), each with the
         * cells nearer it than any other's: in each, the line where its area is its keys' areas
         * blended by u. A piece only one key has shrinks away (or grows) evenly, and none takes
         * another's area. */
        int npu = 0, uh = 0, ut = 0;
        for (size_t q = 0; q < n; q++) ul[q] = -1;
        for (size_t q0 = 0; q0 < n; q0++) {
            if (!mab[q0] || ul[q0] >= 0) continue;
            if (npu + 1 > cappc) {
                int nc = cappc ? 2 * cappc : 64;
                int *p2 = realloc(pc, sizeof(int) * 4 * (size_t)nc);
                if (!p2) goto out;
                pc = p2;
                double *l2 = realloc(plev, sizeof(double) * (size_t)nc);
                if (!l2) goto out;
                plev = l2, cappc = nc;
            }
            int *c4 = pc + 4 * npu; /* cells of A, of B, territory, start */
            c4[0] = c4[1] = c4[2] = c4[3] = 0;
            int h0 = ut;
            ul[q0] = npu, qu[ut++] = (int)q0;
            while (h0 < ut) {
                int q = qu[h0++], i = q % w, j = q / w;
                c4[0] += mab[q] & 1, c4[1] += mab[q] >> 1;
                int nb4[4] = {i > 0 ? q - 1 : -1, i + 1 < w ? q + 1 : -1, j > 0 ? q - w : -1, j + 1 < h ? q + w : -1};
                for (int z = 0; z < 4; z++)
                    if (nb4[z] >= 0 && mab[nb4[z]] && ul[nb4[z]] < 0) ul[nb4[z]] = npu, qu[ut++] = nb4[z];
            }
            npu++;
        }
        /* every other cell to the piece that reaches it first, the pieces growing a cell a step */
        for (uh = 0; uh < ut; uh++) {
            int q = qu[uh], i = q % w, j = q / w;
            int nb4[4] = {i > 0 ? q - 1 : -1, i + 1 < w ? q + 1 : -1, j > 0 ? q - w : -1, j + 1 < h ? q + w : -1};
            for (int z = 0; z < 4; z++)
                if (nb4[z] >= 0 && ul[nb4[z]] < 0) ul[nb4[z]] = ul[q], qu[ut++] = nb4[z];
        }
        /* the cells of each piece's own, together */
        for (size_t q = 0; q < n; q++) pc[4 * ul[q] + 2]++;
        for (int c = 0, s = 0; c < npu; c++) pc[4 * c + 3] = s, s += pc[4 * c + 2];
        for (size_t q = 0; q < n; q++) {
            int c = ul[q];
            cell[pc[4 * c + 3]++] = (int)q;
        }
        for (int c = 0, s = 0; c < npu; c++) pc[4 * c + 3] = s, s += pc[4 * c + 2];
        for (int c = 0; c < npu; c++) {
            int s0 = pc[4 * c + 3], m = pc[4 * c + 2];
            long k = (long)floor(pc[4 * c] * (1 - uc) + pc[4 * c + 1] * uc + 0.5);
            if (k <= 0 || k >= m) { /* none, or all */
                plev[c] = k <= 0 ? -TBIG : TBIG;
                continue;
            }
            for (int z = 0; z < m; z++) Sv[z] = D[cell[s0 + z]];
            double lo = kth_smallest(Sv, m, k - 1), hi = TBIG;
            for (int z = (int)k; z < m; z++) hi = fmin(hi, Sv[z]);
            plev[c] = 0.5 * (lo + hi);
        }
        for (size_t q = 0; q < n; q++) {
            double lv = plev[ul[q]];
            D[q] = lv <= -TBIG ? fmax(cs, Dp[q]) : fmax(D[q] - lv, Dp[q]);
        }
        for (int i = 0; i < w; i++) D[i] = fmax(D[i], cs), D[(size_t)(h - 1) * w + i] = fmax(D[(size_t)(h - 1) * w + i], cs);
        for (int j = 0; j < h; j++) D[(size_t)j * w] = fmax(D[(size_t)j * w], cs), D[(size_t)j * w + w - 1] = fmax(D[(size_t)j * w + w - 1], cs);
        memcpy(Dp, D, sizeof(double) * n);
        /* the pieces of the level (cells joined side by side), each in the colour under it */
        for (size_t q = 0; q < n; q++) lab[q] = -1;
        int npc = 0;
        for (size_t q0 = 0; q0 < n; q0++) {
            if (D[q0] >= 0 || lab[q0] >= 0) continue;
            int qh = 0, qt = 0, bi0 = w, bj0 = h, bi1 = -1, bj1 = -1;
            double cA[5] = {0, 0, 0, 0, 0}, cB[5] = {0, 0, 0, 0, 0};
            lab[q0] = npc, qu[qt++] = (int)q0;
            while (qh < qt) {
                int q = qu[qh++], i = q % w, j = q / w;
                bi0 = i < bi0 ? i : bi0, bi1 = i > bi1 ? i : bi1, bj0 = j < bj0 ? j : bj0, bj1 = j > bj1 ? j : bj1;
                for (int side = 0; side < 2; side++) {
                    int s = Sh[side][q];
                    const uint8_t *lvs = wl ? (side ? g->warmB : g->warmA) : side ? g->areaB : g->areaA, *wv = side ? g->warmB : g->warmA;
                    if (!s || lvs[s - 1] != lw + 1 || (!wl && wv[s - 1])) continue; /* below the warm stack, its tones give no colour */
                    const float *c = (side ? B : A)->sh[s - 1].fill_rgba;
                    double *acc = side ? cB : cA;
                    for (int z = 0; z < 4; z++) acc[z] += c[z];
                    acc[4] += 1;
                }
                int nb4[4] = {i > 0 ? q - 1 : -1, i + 1 < w ? q + 1 : -1, j > 0 ? q - w : -1, j + 1 < h ? q + w : -1};
                for (int z = 0; z < 4; z++)
                    if (nb4[z] >= 0 && D[nb4[z]] < 0 && lab[nb4[z]] < 0) lab[nb4[z]] = npc, qu[qt++] = nb4[z];
            }
            /* the piece alone on a grid round it (other pieces left out) */
            int bw = bi1 - bi0 + 3, bh = bj1 - bj0 + 3;
            if ((long)bw * bh > capb) {
                free(Db);
                capb = bw * bh;
                Db = malloc(sizeof(double) * (size_t)capb);
                if (!Db) goto out;
            }
            for (int j = 0; j < bh; j++)
                for (int i = 0; i < bw; i++) {
                    int gi = bi0 - 1 + i, gj = bj0 - 1 + j;
                    double v = cs;
                    if (gi >= 0 && gj >= 0 && gi < w && gj < h && i > 0 && j > 0 && i < bw - 1 && j < bh - 1) {
                        size_t q = (size_t)gj * w + gi;
                        v = lab[q] == npc ? D[q] : D[q] < 0 ? cs : fmax(D[q], 1e-9);
                    } else if (gi >= 0 && gj >= 0 && gi < w && gj < h) {
                        size_t q = (size_t)gj * w + gi;
                        v = D[q] < 0 ? cs : fmax(D[q], 1e-9);
                    }
                    Db[(size_t)j * bw + i] = v;
                }
            npc++;
            const double *la = g->tcol + (size_t)lev * 10, *lb = la + 5;
            double ka[4], kb[4], fc[4];
            for (int z = 0; z < 4; z++) {
                /* each key's colour here: its tones of this level under the piece, else its level's */
                double ma = la[4] > 0 ? la[z] / la[4] : lb[z] / lb[4], mb = lb[4] > 0 ? lb[z] / lb[4] : ma;
                ka[z] = cA[4] > 0 ? cA[z] / cA[4] : cB[4] > 0 && la[4] <= 0 ? cB[z] / cB[4] : ma;
                kb[z] = cB[4] > 0 ? cB[z] / cB[4] : cA[4] > 0 && lb[4] <= 0 ? cA[z] / cA[4] : mb;
                fc[z] = ka[z] + (kb[z] - ka[z]) * uc;
            }
            sb_str(sb, "<path d=\"");
            size_t mark = sb->n;
            if (put_zero_loops(g, sb, Db, bw, bh, x0 + (bi0 - 1) * cs, y0 + (bj0 - 1) * cs, cs, fmax(tol, 0.5 * cs))) goto out;
            if (sb->n == mark) { /* nothing: take the element back */
                sb->n = mark - 9;
                sb->p[sb->n] = 0;
            } else {
                sb_str(sb, "\"");
                put_paint(sb, "fill", fc);
                sb_str(sb, " fill-rule=\"evenodd\"/>\n");
            }
        }
    }
    rc = 0;
out:
    free(off), free(cp), free(ring), free(rn), free(vv), free(Sh[0]), free(Sh[1]), free(lab), free(qu), free(mk);
    free(ul), free(cell), free(mab), free(pc), free(plev);
    free(Dk[0]), free(Dk[1]), free(Dp), free(T), free(Sv), free(f), free(dd), free(zz), free(Db);
    return rc;
}

/* ---------------------------------------------------------------- junctions */

/* a track drawn as a line (not a tone drawn as an area): its stroke width in a key and the samples
 * of it the key has (lo..hi); 0 where the key has none of it */
static int line_in_key(const gap *g, const track *t, int key, int *lo, int *hi, double *w) {
    const drawing *A = g->A, *B = g->B;
    if ((t->sa >= 0 && g->areaA && g->areaA[t->sa]) || (t->sb >= 0 && g->areaB && g->areaB[t->sb])) return 0;
    const b1u_svg_shape *sa = t->sa >= 0 ? &A->sh[t->sa] : NULL, *sb = t->sb >= 0 ? &B->sh[t->sb] : NULL;
    const b1u_svg_shape *base = sa ? sa : sb;
    if (!base || (!base->stroke && !A->kind) || (key == 0 ? t->kind == TK_APPEAR : t->kind == TK_VANISH)) return 0;
    *lo = 0, *hi = t->n - 1;
    if (key == 1 && t->kind == TK_PAIR && !t->closed) *lo = t->h0, *hi = t->t0;
    *w = key == 1 && sb && sb->stroke ? sb->stroke_width : base->stroke ? base->stroke_width : 0; /* (a solid's edge: none) */
    return *hi > *lo;
}

/* the way a line runs at its sample j: from sp samples before it to sp after */
static pt line_dir(const pt *q, int n, int closed, int lo, int hi, int j, int sp) {
    if (closed && 2 * sp >= n) sp = (n - 1) / 2 > 0 ? (n - 1) / 2 : 1;
    pt a = closed ? q[(j - sp + 2 * n) % n] : q[j - sp < lo ? lo : j - sp];
    pt b = closed ? q[(j + sp) % n] : q[j + sp > hi ? hi : j + sp];
    pt d = psub(b, a);
    double l = plen(d);
    return l > 1e-12 ? P(d.x / l, d.y / l) : P(1, 0);
}

/* keeping junctions: how much the motion holds an end both keys' halves draw where it puts it (as
 * much as both keys together); the misses, in vertex spacings, from which a junction counts less and
 * from which not at all, on a line both keys have (tight) and on a line one key has (loose); and how
 * far line_dir looks each way along a line, in vertex spacings */
static const double JN_STAY = 1, JN_TIGHT0 = 0.4, JN_TIGHT1 = 0.8, JN_LOOSE0 = 1.5, JN_LOOSE1 = 3, JN_SPAN = 0.25;

/* the samples line_dir spans each way: a quarter of a vertex spacing, two at least */
static int jspan(const gap *g) {
    int sp = (int)(JN_SPAN * g->h / g->step + 0.5);
    return sp < 2 ? 2 : sp;
}

/* a line one key has, carried by the vertices round each of its points (ride): the carries of
 * neighbouring points, each fitted to its own few vertices, differ a little, and a line whose
 * vertices move different ways can fold on itself. Each point is carried instead as a straight
 * line through the carries along the line within a vertex spacing or so (weighted least squares,
 * Gaussian, sigma half a vertex spacing) has it: a carry that slides, turns or stretches the line
 * evenly is kept as it is. q: the points now; k: the key's points; ar: scratch. */
static void even_carry(const gap *g, pt *q, const pt *k, int n, int closed, double *ar) {
    if (n < 3) return;
    double sg = 0.5 * g->h, i2 = 1 / (2 * sg * sg), cut = 3 * sg;
    ar[0] = 0;
    for (int i = 1; i < n; i++) ar[i] = ar[i - 1] + sqrt(pd2(k[i], k[i - 1]));
    double L = ar[n - 1] + (closed ? sqrt(pd2(k[0], k[n - 1])) : 0);
    pt *dv = (pt *)(ar + n); /* the carries, after the lengths */
    for (int i = 0; i < n; i++) dv[i] = psub(q[i], k[i]);
    for (int i = 0; i < n; i++) {
        double sw = 0, ss = 0, s2 = 0, sx = 0, sy = 0, sxs = 0, sys_ = 0;
        for (int dir = -1; dir <= 1; dir += 2)
            for (int m = dir < 0 ? 0 : 1; m < n; m++) {
                int j = i + dir * m;
                if (closed) j = ((j % n) + n) % n;
                else if (j < 0 || j >= n) break;
                double s = dir * (closed ? fmin(fabs(ar[j] - ar[i]), L - fabs(ar[j] - ar[i])) : fabs(ar[j] - ar[i]));
                if (fabs(s) > cut) break;
                if (closed && 2 * m >= n) break;
                double w = ib_exp(-s * s * i2);
                sw += w, ss += w * s, s2 += w * s * s, sx += w * dv[j].x, sy += w * dv[j].y, sxs += w * s * dv[j].x, sys_ += w * s * dv[j].y;
            }
        double det = sw * s2 - ss * ss;
        /* the line through them, at this point (s = 0): its intercept */
        pt c = det > 1e-12 * sw * sw ? P((s2 * sx - ss * sxs) / det, (s2 * sy - ss * sys_) / det) : P(sx / sw, sy / sw);
        q[i] = padd(k[i], c);
    }
}

/* where track k's samples are in the drawing at u (the motion is at u): into pos */
static void line_place(gap *g, int k, double u) {
    const track *t = &g->tv.t[k];
    pt *q = g->pos + g->pos0[k];
    if (g->bl && g->bl[k]) { /* on what lies behind: where that takes its place in each key, blended */
        const simil *Ta = &g->ly.at[0][g->back - 1], *Tb = &g->ly.at[1][g->back - 1];
        pt off = P(0, 0);
        for (int e = 0; e < 2; e++) /* (what only the first key has keeps the way next to it) */
            for (int z = 0, seen = 0; z < t->n; z++) {
                int i = e ? z : t->n - 1 - z, both = t->kind == TK_PAIR && (t->closed || (i >= t->h0 && i <= t->t0)) && !(t->sk && t->sk[i] < 0);
                pt a = sim_apply(Ta, t->pa[i]);
                if (t->kind == TK_APPEAR) q[i] = sim_apply(Tb, t->pb[i]);
                else if (both) off = pmul(psub(sim_apply(Tb, t->pb[i]), a), u), q[i] = padd(a, off), seen = 1;
                else if (!e || seen) q[i] = padd(a, off);
            }
        return;
    }
    for (int i = 0; i < t->n; i++) q[i] = track_at(&g->M, t, i, u);
    if (t->kind != TK_PAIR && t->mode) even_carry(g, q, t->kind == TK_APPEAR ? t->pb : t->pa, t->n, t->closed, g->arc);
}

/* a junction's miss in a drawing: from the end to where the junction has it (b), and the line's
 * normal there (or (0, 0) where two ends meet); lo..hi: the samples of the line drawn */
static pt junc_miss(const gap *g, const junc *J, int lo, int hi, pt *nrm) {
    const track *s = &g->tv.t[J->s];
    const pt *sq = g->pos + g->pos0[J->s];
    pt c = s->rim ? P(1, 0) : line_dir(sq, s->n, s->closed, lo, hi, J->j, jspan(g)), o = sq[J->j], E = g->pos[g->pos0[J->t] + J->i];
    *nrm = J->end ? P(0, 0) : P(-c.y, c.x);
    return P(o.x + J->la * c.x - J->ln * c.y - E.x, o.y + J->la * c.y + J->ln * c.x - E.y);
}

/* q times v: v across the line (q's normal), or the whole of v (no normal: held to a point) */
static pt jproj(pt n, pt v) {
    if (n.x == 0 && n.y == 0) return v;
    double d = n.x * v.x + n.y * v.y;
    return P(n.x * d, n.y * d);
}

/* how much a junction whose end misses it by b (across the line, nrm) counts: a miss bigger than
 * four tenths of a vertex spacing on a line both keys have (one and a half on a line one key has,
 * which the motion only carries) counts less and less, and from twice that not at all: the lines
 * have gone different ways there, not slipped */
static double junc_fade(const gap *g, const junc *J, pt b, pt nrm) {
    const track *t = &g->tv.t[J->t], *s = &g->tv.t[J->s];
    int loose = t->kind != TK_PAIR || (J->end && s->kind != TK_PAIR); /* a line one key has gives way */
    double r1 = loose ? JN_LOOSE0 : JN_TIGHT0, r2 = loose ? JN_LOOSE1 : JN_TIGHT1;
    double z = (plen(jproj(nrm, b)) / g->h - r1) / (r2 - r1);
    return z <= 0 ? 1 : z >= 1 ? 0 : 1 - z * z * (3 - 2 * z);
}

/* the way a line runs at the point tau along its segment from sample i0 (line_dir at each end, blended) */
static pt along_dir(const pt *q, int n, int closed, int lo, int hi, int i0, double tau, int sp) {
    int i1 = closed ? (i0 + 1) % n : i0 + 1;
    pt a = line_dir(q, n, closed, lo, hi, i0, sp), b = line_dir(q, n, closed, lo, hi, i1, sp), d = P(a.x + (b.x - a.x) * tau, a.y + (b.y - a.y) * tau);
    double l = plen(d);
    return l > 1e-12 ? P(d.x / l, d.y / l) : a;
}

/* lines one key has drawn along a line both keys have (the same contour drawn twice, as two
 * overlapping strokes): each sample of such a line within half their widths of a line both keys
 * have, beside it (not past its end), running the same way there (or back) within 30 degrees; the
 * nearest such line, the point of it nearest the sample (on a segment, a share of the way along),
 * and where the sample is from that point, along the line and across it, in the key. A line a lid
 * times is left to the lid. */
static int along_build(gap *g, int tot) {
    int nt = g->tv.n;
    g->als = malloc(sizeof(int) * (size_t)(tot + 1)), g->alj = malloc(sizeof(int) * (size_t)(tot + 1));
    g->alu = malloc(sizeof(double) * (size_t)(tot + 1));
    g->ala = malloc(sizeof(double) * (size_t)(tot + 1)), g->aln = malloc(sizeof(double) * (size_t)(tot + 1));
    g->alt = calloc((size_t)nt + 1, 1), g->alon = malloc((size_t)tot + 1), g->ald = malloc(sizeof(pt) * (size_t)(tot + 1));
    double *bb = malloc(sizeof(double) * 4 * (size_t)(nt + 1));
    if (!g->als || !g->alj || !g->alu || !g->ala || !g->aln || !g->alt || !g->alon || !g->ald || !bb) {
        free(bb);
        return -1;
    }
    for (int x = 0; x < tot; x++) g->als[x] = -1;
    const double cmin = 0.5 * sqrt(3.0); /* cos 30 degrees */
    int sp = jspan(g);
    for (int key = 0; key < 2; key++) {
        for (int m = 0; m < nt; m++) { /* the bounds of the lines both keys have, in the key */
            const track *s = &g->tv.t[m];
            double *b = bb + 4 * m, w;
            int lo, hi;
            b[0] = 1, b[2] = 0;
            if (s->kind != TK_PAIR || !line_in_key(g, s, key, &lo, &hi, &w)) continue;
            const pt *q = key ? s->pb : s->pa;
            b[0] = b[2] = q[lo].x, b[1] = b[3] = q[lo].y;
            for (int i = lo + 1; i <= hi; i++)
                b[0] = fmin(b[0], q[i].x), b[1] = fmin(b[1], q[i].y), b[2] = fmax(b[2], q[i].x), b[3] = fmax(b[3], q[i].y);
        }
        for (int k = 0; k < nt; k++) {
            track *t = &g->tv.t[k];
            int lo, hi;
            double wt;
            if (t->kind != (key ? TK_APPEAR : TK_VANISH) || t->closed || !line_in_key(g, t, key, &lo, &hi, &wt)) continue;
            if (!t->rv && reveal_times(g, t)) {
                free(bb);
                return -1;
            }
            if (t->nrv) continue; /* a lid times it */
            const pt *q = key ? t->pb : t->pa;
            for (int i = lo; i <= hi; i++) {
                pt ct = line_dir(q, t->n, 0, lo, hi, i, sp);
                double bd = 1e300, bu = 0;
                int bs = -1, bj = 0;
                for (int m = 0; m < nt; m++) {
                    const double *b = bb + 4 * m;
                    if (m == k || b[0] > b[2]) continue;
                    const track *s = &g->tv.t[m];
                    double ws;
                    int slo, shi;
                    line_in_key(g, s, key, &slo, &shi, &ws);
                    double r = 0.5 * (wt + ws);
                    if (q[i].x < b[0] - r || q[i].x > b[2] + r || q[i].y < b[1] - r || q[i].y > b[3] + r) continue;
                    const pt *sq = key ? s->pb : s->pa;
                    int nseg = s->closed ? s->n : shi - slo, ni0 = -1;
                    double nd = 1e300, nu = 0;
                    for (int a = 0; a < nseg; a++) { /* the point of the line nearest the sample */
                        int i0 = s->closed ? a : slo + a, i1 = s->closed ? (a + 1) % s->n : i0 + 1;
                        pt p0 = sq[i0], d = psub(sq[i1], p0);
                        double l2 = d.x * d.x + d.y * d.y;
                        double tau = clampd(l2 > 0 ? ((q[i].x - p0.x) * d.x + (q[i].y - p0.y) * d.y) / l2 : 0, 0, 1);
                        double dd = pd2(q[i], P(p0.x + d.x * tau, p0.y + d.y * tau));
                        if (dd < nd) nd = dd, ni0 = i0, nu = tau;
                    }
                    if (ni0 < 0 || nd >= r * r || nd >= bd) continue;
                    if (!s->closed && ((ni0 == slo && nu <= 0) || (ni0 + 1 == shi && nu >= 1))) continue; /* past its end */
                    if (fabs(pdot(along_dir(sq, s->n, s->closed, slo, shi, ni0, nu, sp), ct)) < cmin) continue;
                    bd = nd, bs = m, bj = ni0, bu = nu;
                }
                if (bs < 0) continue;
                const track *s = &g->tv.t[bs];
                double ws;
                int slo, shi;
                line_in_key(g, s, key, &slo, &shi, &ws);
                const pt *sq = key ? s->pb : s->pa;
                int j1 = s->closed ? (bj + 1) % s->n : bj + 1;
                pt c = along_dir(sq, s->n, s->closed, slo, shi, bj, bu, sp), v = psub(q[i], plerp(sq[bj], sq[j1], bu));
                int x = g->pos0[k] + i;
                g->als[x] = bs, g->alj[x] = bj, g->alu[x] = bu, g->ala[x] = v.x * c.x + v.y * c.y, g->aln[x] = v.y * c.x - v.x * c.y;
                g->alt[k] = 1;
            }
        }
    }
    free(bb);
    return 0;
}

/* a line one key has drawn along a line both keys have stays on it: each of its samples beside
 * that line is put where the key has it from the line's nearest point (along the line and across
 * it, as the line runs now); the samples off it move with the nearest on it, less and less over
 * six times that move (four sample spacings at least) */
static void along_hold(gap *g) {
    int nt = g->tv.n, sp = jspan(g);
    for (int k = 0; k < nt; k++) {
        if (!g->alt[k] || g->drawn[k] != 1) continue;
        const track *t = &g->tv.t[k];
        int key = t->kind == TK_APPEAR, n = t->n, any = 0, p0 = g->pos0[k];
        const pt *kq = key ? t->pb : t->pa;
        pt *q = g->pos + p0, *dl = g->ald + p0;
        unsigned char *on = g->alon + p0;
        for (int i = 0; i < n; i++) {
            int x = p0 + i, m = g->als[x], slo, shi;
            double ws;
            on[i] = 0;
            if (m < 0 || g->drawn[m] != 1 || (g->bl && g->bl[k] != g->bl[m])) continue;
            const track *s = &g->tv.t[m];
            if (!line_in_key(g, s, key, &slo, &shi, &ws)) continue;
            const pt *sq = g->pos + g->pos0[m];
            int j0 = g->alj[x], j1 = s->closed ? (j0 + 1) % s->n : j0 + 1;
            pt c = along_dir(sq, s->n, s->closed, slo, shi, j0, g->alu[x], sp), o = plerp(sq[j0], sq[j1], g->alu[x]);
            dl[i] = P(o.x + g->ala[x] * c.x - g->aln[x] * c.y - q[i].x, o.y + g->ala[x] * c.y + g->aln[x] * c.x - q[i].y);
            on[i] = 1, any = 1;
        }
        if (!any) continue;
        double *ak = g->arc; /* the lengths along the line in its key */
        ak[0] = 0;
        for (int i = 1; i < n; i++) ak[i] = ak[i - 1] + sqrt(pd2(kq[i], kq[i - 1]));
        pt *fd = (pt *)(g->arc + n);
        for (int i = 0; i < n; i++) {
            if (on[i]) {
                fd[i] = dl[i];
                continue;
            }
            double sw = 0;
            pt acc = P(0, 0);
            for (int dir = -1; dir <= 1; dir += 2) {
                int j = i + dir;
                while (j >= 0 && j < n && !on[j]) j += dir;
                if (j < 0 || j >= n) continue;
                double lf = fmax(6 * plen(dl[j]), 4 * g->step), z = fabs(ak[i] - ak[j]) / lf;
                if (z >= 1) continue;
                double w = 1 - z * z * (3 - 2 * z);
                sw += w, acc.x += w * dl[j].x, acc.y += w * dl[j].y;
            }
            double nw = fmax(1, sw);
            fd[i] = P(acc.x / nw, acc.y / nw);
        }
        for (int i = 0; i < n; i++) q[i] = padd(q[i], fd[i]);
    }
}

/* whether a point is inside a closed outline */
static int inside_rim(const pt *p, int n, pt q) {
    int in = 0;
    for (int i = 0; i < n; i++) {
        pt u = p[i], v = p[i + 1 < n ? i + 1 : 0];
        if ((u.y > q.y) != (v.y > q.y) && q.x < u.x + (q.y - u.y) / (v.y - u.y) * (v.x - u.x)) in ^= 1;
    }
    return in;
}

/* the junctions of each key: each end of a line within half its width and half the other's, and a
 * sample spacing, of another line (the nearest); by an end of that line (two samples or less from
 * it), the two ends meet */
static int junctions_build(gap *g, int arcs) {
    int nt = g->tv.n, tot = 0, rc = -1;
    size_t ne = 2 * (size_t)nt + 1;
    double *bb = malloc(sizeof(double) * 4 * (size_t)(nt + 1));
    g->pos0 = malloc(sizeof(int) * (size_t)(nt + 1));
    g->lo = malloc(sizeof(int) * (size_t)(nt + 1));
    g->hi = malloc(sizeof(int) * (size_t)(nt + 1));
    g->drawn = calloc((size_t)nt + 1, 1);
    g->jc0 = malloc(sizeof(int) * (ne + 1));
    g->jcp = malloc(sizeof(int) * ne);
    g->jd = malloc(sizeof(pt) * ne);
    g->jf = malloc(sizeof(double) * ne);
    g->jw = malloc(sizeof(double) * ne);
    g->jl = malloc(sizeof(double) * ne);
    g->jm = malloc(ne);
    if (!bb || !g->pos0 || !g->lo || !g->hi || !g->drawn || !g->jc0 || !g->jcp || !g->jd || !g->jf || !g->jw || !g->jl || !g->jm) goto done;
    for (int k = 0; k < nt; k++) g->pos0[k] = tot, tot += g->tv.t[k].n;
    g->pos = malloc(sizeof(pt) * (size_t)(tot + 1));
    g->arc = malloc(sizeof(double) * 3 * (size_t)(tot + 1));
    for (int k = 0; k < nt; k++) g->neye = g->tv.t[k].over > g->neye ? g->tv.t[k].over : g->neye;
    g->lix = malloc(sizeof(int) * (size_t)(tot + 1)), g->lc = calloc((size_t)g->neye + 1, sizeof(lidcurve));
    if (!g->pos || !g->arc || !g->lix || !g->lc || along_build(g, tot)) goto done;
    for (int key = 0; key < 2; key++) {
        for (int k = 0; k < nt; k++) { /* each line's bounds in the key */
            const track *s = &g->tv.t[k];
            double *b = bb + 4 * k, w;
            int lo, hi;
            b[0] = 1, b[2] = 0;
            if (!line_in_key(g, s, key, &lo, &hi, &w)) continue;
            const pt *q = key ? s->pb : s->pa;
            b[0] = b[2] = q[lo].x, b[1] = b[3] = q[lo].y;
            for (int i = lo + 1; i <= hi; i++)
                b[0] = fmin(b[0], q[i].x), b[1] = fmin(b[1], q[i].y), b[2] = fmax(b[2], q[i].x), b[3] = fmax(b[3], q[i].y);
        }
        for (int k = 0; k < nt; k++) {
            const track *t = &g->tv.t[k];
            double wt;
            int lo, hi;
            if (t->closed || t->lid || (t->ring && key == 0) || !line_in_key(g, t, key, &lo, &hi, &wt)) continue; /* a ring has no ends */
            const pt *q = key ? t->pb : t->pa;
            for (int e = 0; e < 2; e++) {
                if (t->who && t->who[e ? hi : lo]) continue; /* (a lid cuts it) */
                pt E = q[e ? hi : lo];
                double bd = 1e300;
                int bs = -1, bj = 0;
                for (int m = 0; m < nt; m++) {
                    const double *b = bb + 4 * m;
                    if (m == k || b[0] > b[2]) continue;
                    const track *s = &g->tv.t[m];
                    double ws;
                    int slo, shi;
                    line_in_key(g, s, key, &slo, &shi, &ws);
                    double r = 0.5 * (wt + ws) + g->step, r2 = r * r;
                    if (s->rim && inside_rim(key ? s->pb : s->pa, s->n, E)) r2 = fmax(r2, 16 * g->step * g->step); /* it runs into a solid */
                    if (E.x < b[0] - r || E.x > b[2] + r || E.y < b[1] - r || E.y > b[3] + r) continue;
                    const pt *sq = key ? s->pb : s->pa;
                    int nseg = s->closed ? s->n : shi - slo;
                    for (int a = 0; a < nseg; a++) {
                        int i0 = s->closed ? a : slo + a, i1 = s->closed ? (a + 1) % s->n : i0 + 1;
                        pt p0 = sq[i0], d = psub(sq[i1], p0);
                        double l2 = d.x * d.x + d.y * d.y;
                        double tau = clampd(l2 > 0 ? ((E.x - p0.x) * d.x + (E.y - p0.y) * d.y) / l2 : 0, 0, 1);
                        double dd = pd2(E, P(p0.x + d.x * tau, p0.y + d.y * tau));
                        if (dd < r2 && dd < bd) bd = dd, bs = m, bj = tau < 0.5 ? i0 : i1;
                    }
                }
                if (bs < 0) continue;
                const track *s = &g->tv.t[bs];
                double ws;
                int slo, shi;
                line_in_key(g, s, key, &slo, &shi, &ws);
                const pt *sq = key ? s->pb : s->pa;
                pt c = s->rim ? P(1, 0) : line_dir(sq, s->n, s->closed, slo, shi, bj, jspan(g)), v = psub(E, sq[bj]);
                junc *nj = xgrow(g->jn, &g->capjn, g->njn + 1, sizeof(junc));
                if (!nj) goto done;
                g->jn = nj;
                junc *J = &g->jn[g->njn++];
                J->t = k, J->i = e ? hi : lo, J->dir = e ? -1 : 1, J->key = key, J->s = bs, J->j = bj;
                J->end = s->rim || (!s->closed && (bj - slo <= 2 || shi - bj <= 2)); /* (a solid holds it whole) */
                J->la = v.x * c.x + v.y * c.y, J->ln = v.y * c.x - v.x * c.y;
            }
        }
    }
    g->jc = malloc(sizeof(jcon) * (size_t)(g->njn + 1));
    g->jcl = malloc(sizeof(int) * 3 * (size_t)(g->njn + 1));
    if (!g->jc || !g->jcl) goto done;
    /* how much each counts, by its miss in the middle drawing (junc_fade): the same in every
     * drawing. Measured in each drawing, it changes fast where the lines near each other fast, and
     * the end jumps as its junction takes hold. */
    if (g->njn) {
        motion_eval(&g->M, 0.5, arcs, P(0, 0));
        for (int k = 0; k < nt; k++) g->drawn[k] = 0;
        for (int a = 0; a < g->njn; a++) g->drawn[g->jn[a].t] = g->drawn[g->jn[a].s] = 1;
        for (int k = 0; k < nt; k++)
            if (g->drawn[k] && g->alt[k])
                for (int i = 0; i < g->tv.t[k].n; i++)
                    if (g->als[g->pos0[k] + i] >= 0) g->drawn[g->als[g->pos0[k] + i]] = 1;
        for (int k = 0; k < nt; k++)
            if (g->drawn[k] && !g->tv.t[k].rim) line_place(g, k, 0.5);
        rims_place(g, 0.5);
        along_hold(g);
        for (int a = 0; a < g->njn; a++) {
            junc *J = &g->jn[a];
            double ws;
            int slo, shi;
            line_in_key(g, &g->tv.t[J->s], J->key, &slo, &shi, &ws);
            pt nrm, b = junc_miss(g, J, slo, shi, &nrm);
            J->fw = junc_fade(g, J, b, nrm);
        }
        for (int k = 0; k < nt; k++) g->drawn[k] = 0;
    }
    rc = 0;
done:
    free(bb);
    return rc;
}

/* how much of the move of end e of track k a point of it x along the line (from its first drawn
 * sample) takes: on a line both keys have, the move fades out smoothly over jl from the end, so the
 * line keeps its shape away from it; a line one key has goes whole with its one held end, or
 * stretches between two */
static double jshare(const gap *g, int k, int e, double x) {
    int m = g->jm[2 * k + e];
    if (!m) return 0;
    double L = g->arc[g->pos0[k] + g->hi[k]], s = e ? L - x : x;
    if (m == 2) return L > 0 ? 1 - fmin(1, 4 * g->jw[2 * k + 1 - e]) * clampd(s / L, 0, 1) : 1;
    if (g->jl[2 * k + e] <= 0) return 1;
    double z = s / g->jl[2 * k + e];
    return z >= 1 ? 0 : 1 - z * z * (3 - 2 * z);
}

/* the junctions in a drawing. Each end that meets a line in a key is held where that line now is:
 * across it, at the key's distance from it (free to slide along it: the line's own points slide
 * along it between the keys), or, where two ends meet, to the other end. The key counts as much as
 * it is near: for an end both keys' halves draw, the first key less the further the drawing is
 * from it; for an end only one key's half draws, that key wholly. A line both keys have holds its
 * end where the motion puts it too, as much as both keys together (but not against a solid, which
 * the line gives way to), and as much again as a key that
 * holds it to no line; a line one key has, only as much as a key holding it to no line. A junction
 * the end misses by much in the middle drawing counts less, or not at all (junc_fade). The ends then
 * go where they best meet all of that (least squares, the lines they meet moving with them; each end
 * giving way a twentieth, so two ends that hold each other meet half way). */
static void keep_junctions(gap *g, double uc) {
    int nt = g->tv.n, nc = 0;
    for (int x = 0; x < 2 * nt; x++) g->jd[x] = P(0, 0), g->jf[x] = g->jw[x] = g->jl[x] = 0, g->jm[x] = 0;
    for (int a = 0; a < g->njn; a++) {
        const junc *J = &g->jn[a];
        const track *t = &g->tv.t[J->t], *s = &g->tv.t[J->s];
        if (g->drawn[J->t] != 1 || g->drawn[J->s] != 1 || J->i != (J->dir > 0 ? g->lo[J->t] : g->hi[J->t])) continue;
        if ((t->rv && t->nrv) || (s->rv && s->nrv)) continue; /* a lid times it: it keeps to that */
        if (g->bl && g->bl[J->t] != g->bl[J->s]) continue; /* it runs in behind the other */
        int slo = g->lo[J->s], shi = g->hi[J->s];
        if (!s->closed && (J->j < slo || J->j > shi)) continue;
        double w = 1;
        if (t->kind == TK_PAIR && (J->dir > 0 ? t->h0 == 0 : t->t0 == t->n - 1)) w = J->key ? uc : 1 - uc;
        pt nrm, b = junc_miss(g, J, slo, shi, &nrm);
        w *= J->fw;
        if (w <= 0) continue;
        jcon *C = &g->jc[nc++];
        C->a = 2 * J->t + (J->dir > 0 ? 0 : 1), C->s = J->s, C->j = J->j, C->b = b, C->nrm = nrm, C->w = w;
        pt pb = jproj(nrm, b);
        g->jd[C->a].x += w * pb.x, g->jd[C->a].y += w * pb.y, g->jw[C->a] += w;
        if (s->rim) g->jl[C->a] = -1; /* held by a solid */
    }
    if (!nc) return;
    /* the lengths along the lines drawn */
    for (int k = 0; k < nt; k++) {
        if (!g->drawn[k]) continue;
        const pt *q = g->pos + g->pos0[k];
        double *ar = g->arc + g->pos0[k];
        ar[g->lo[k]] = 0;
        for (int i = g->lo[k] + 1; i <= g->hi[k]; i++) ar[i] = ar[i - 1] + sqrt(pd2(q[i], q[i - 1]));
    }
    /* what holds each end where it is, and how far its move spreads: over six times the move it is
     * likely to make (four sample spacings at least), and not past the line's other end where that
     * end is held too */
    for (int k = 0; k < nt; k++) {
        if (g->jw[2 * k] <= 0 && g->jw[2 * k + 1] <= 0) continue;
        const track *t = &g->tv.t[k];
        double L = g->arc[g->pos0[k] + g->hi[k]];
        for (int e = 0; e < 2; e++) {
            int x = 2 * k + e;
            if (g->jw[x] <= 0) continue;
            int both = t->kind == TK_PAIR && (e ? t->t0 == t->n - 1 : t->h0 == 0);
            g->jf[x] = (both && g->jl[x] >= 0 ? JN_STAY : 0) + fmax(0, 1 - g->jw[x]);
            if (t->kind != TK_PAIR) {
                g->jm[x] = 2;
                continue;
            }
            double lf = fmax(6 * plen(g->jd[x]) / (g->jw[x] + g->jf[x]), 4 * g->step);
            if (lf > L) lf = L + (lf - L) * (1 - fmin(1, 4 * g->jw[2 * k + 1 - e]));
            g->jm[x] = 1, g->jl[x] = lf;
        }
    }
    /* each end's junctions: those holding it, and those holding an end to its line near it */
    int *c0 = g->jc0, *cl = g->jcl, *cp = g->jcp;
    for (int x = 0; x <= 2 * nt; x++) c0[x] = 0;
    for (int c = 0; c < nc; c++) {
        const jcon *C = &g->jc[c];
        c0[C->a + 1]++;
        for (int e = 0; e < 2; e++)
            if (g->jm[2 * C->s + e]) c0[2 * C->s + e + 1]++;
    }
    for (int x = 0; x < 2 * nt; x++) c0[x + 1] += c0[x], cp[x] = c0[x], g->jd[x] = P(0, 0);
    for (int c = 0; c < nc; c++) {
        const jcon *C = &g->jc[c];
        cl[cp[C->a]++] = c;
        for (int e = 0; e < 2; e++)
            if (g->jm[2 * C->s + e]) cl[cp[2 * C->s + e]++] = c;
    }
    /* least squares, sweep by sweep (Gauss-Seidel, in a fixed order) */
    for (int it = 0; it < 40; it++)
        for (int x = 0; x < 2 * nt; x++) {
            if (!g->jm[x]) continue;
            double m00 = g->jf[x] + 0.05, m01 = 0, m11 = m00, r0 = 0, r1 = 0;
            for (int z = c0[x]; z < c0[x + 1]; z++) {
                const jcon *C = &g->jc[cl[z]];
                double xs = g->arc[g->pos0[C->s] + C->j], f0 = jshare(g, C->s, 0, xs), f1 = jshare(g, C->s, 1, xs);
                pt d0 = g->jd[2 * C->s], d1 = g->jd[2 * C->s + 1], v;
                double f;
                if (C->a == x) { /* this end's miss: the line's move there, and b */
                    f = 1;
                    v = P(C->b.x + f0 * d0.x + f1 * d1.x, C->b.y + f0 * d0.y + f1 * d1.y);
                } else { /* an end held to this line near this end: its move, less the rest */
                    int e = x - 2 * C->s;
                    f = e ? f1 : f0;
                    if (f <= 0) continue;
                    pt da = g->jd[C->a], dot = e ? d0 : d1;
                    double fo = e ? f0 : f1;
                    v = P((da.x - fo * dot.x - C->b.x) / f, (da.y - fo * dot.y - C->b.y) / f);
                }
                double w = C->w * f * f, nx = C->nrm.x, ny = C->nrm.y;
                if (nx == 0 && ny == 0) {
                    m00 += w, m11 += w, r0 += w * v.x, r1 += w * v.y;
                } else {
                    double dv = nx * v.x + ny * v.y;
                    m00 += w * nx * nx, m01 += w * nx * ny, m11 += w * ny * ny, r0 += w * nx * dv, r1 += w * ny * dv;
                }
            }
            double det = m00 * m11 - m01 * m01;
            g->jd[x] = P((m11 * r0 - m01 * r1) / det, (m00 * r1 - m01 * r0) / det);
        }
    /* the moves, spread along the lines */
    for (int k = 0; k < nt; k++) {
        if (!g->jm[2 * k] && !g->jm[2 * k + 1]) continue;
        pt *q = g->pos + g->pos0[k];
        const double *ar = g->arc + g->pos0[k];
        pt d0 = g->jd[2 * k], d1 = g->jd[2 * k + 1];
        for (int i = g->lo[k]; i <= g->hi[k]; i++) {
            double f0 = jshare(g, k, 0, ar[i]), f1 = jshare(g, k, 1, ar[i]);
            q[i].x += f0 * d0.x + f1 * d1.x, q[i].y += f0 * d0.y + f1 * d1.y;
        }
    }
}

/* the lids that stay over an eye that looks aside, where they are in the drawing */
static int lid_curves(gap *g) {
    for (int e = 1; e <= g->neye; e++) {
        int n = 0;
        for (int k = 0; k < g->tv.n; k++)
            for (int i = 0; i < g->tv.t[k].n && g->tv.t[k].over == e; i++)
                if (g->tv.t[k].edge[i]) g->lix[n++] = g->pos0[k] + i;
        free(g->lc[e].low);
        if (lid_curve(g->pos, g->lix, n, g->step, &g->lc[e])) return -1;
    }
    return 0;
}

/* where each line is in the drawing at u; then the ends that meet lines kept on them. half: whether
 * the drawing is one of the second key's half of the move (0: the first key's) */
static int lines_place(gap *g, double u, int half, int arcs, pt shift) {
    motion_eval(&g->M, u, arcs, shift);
    layers_at(&g->ly, u, arcs, shift);
    double uc = clampd(u, 0, 1), uh = half ? fmax(uc, 0.5) : fmin(uc, 0.5 - 1e-9);
    for (int k = 0; k < g->tv.n; k++) {
        track *t = &g->tv.t[k];
        int n = t->n;
        g->drawn[k] = 0;
        if (t->rim) continue; /* (rims_place) */
        if ((t->sa >= 0 && g->areaA && g->areaA[t->sa]) || (t->sb >= 0 && g->areaB && g->areaB[t->sb])) continue; /* in the tones */
        if (t->sa < 0 && t->sb < 0) continue;
        /* a line or a tone only one key has is in the drawings of its half of the move, whole,
         * as the in-betweener draws it (never drawn on, never faded); where a lid sweeps over it,
         * it shows as the lid uncovers it (or until the lid covers it). A tone shows whole, while
         * most of its outline is uncovered. (What a lid that stays leaves of an eye's line is known
         * once all are placed: under_visible.) */
        if (t->kind != TK_PAIR && !t->who && !t->rv && reveal_times(g, t)) continue;
        int nv = t->kind == TK_PAIR || t->who ? n : one_key_visible(t, uh, g->vis);
        if (!nv) continue;
        g->drawn[k] = (unsigned char)(nv < n ? 2 : 1);
        g->lo[k] = 0, g->hi[k] = n - 1;
        if (t->kind == TK_PAIR && !t->closed && half) g->lo[k] = t->h0, g->hi[k] = t->t0;
        line_place(g, k, u);
    }
    rims_place(g, u);
    along_hold(g);
    keep_junctions(g, uc);
    return lid_curves(g);
}

/* ---------------------------------------------------------------- keys in ink */

/* Keys in ink (what the ink tracer draws, docs/VECTOR.md) have lines that swell and taper, solids, and
 * colour areas under them. A line goes as its middle does, as wide at each place as it is there in the
 * two keys, blended. The solids' outlines are paired with the lines. The solids and the colour areas
 * themselves are drawn as they are in a key, the first key's in its half of the move and the second's
 * in its own, as the lines that key alone has are: each point of an outline that lies on a line (or on
 * a solid's edge) stays on it as it goes, so a colour ends where its line is, and the others are
 * carried by the motion round them. A fill's colour turns to what the other key has there. */

/* the width of line sh of a key in ink where it is nearest q */
static double width_near(const drawing *d, int sh, pt q) {
    const subp *l = &d->sp[d->sp0[sh]];
    const b1u_svg_shape *s = &d->sh[sh];
    double at = 0, best = 1e300, f = 0;
    if (d->sp0[sh + 1] <= d->sp0[sh]) return s->stroke_width;
    for (int i = 0; i + 1 < l->n; i++) {
        pt e = psub(l->p[i + 1], l->p[i]), v = psub(q, l->p[i]);
        double l2 = pdot(e, e), t = l2 > 0 ? clampd(pdot(v, e) / l2, 0, 1) : 0, sl = sqrt(l2);
        double dd = pd2(v, pmul(e, t));
        if (dd < best) best = dd, f = at + t * sl;
        at += sl;
    }
    f = at > 0 ? f / at * (s->nwidth - 1) : 0;
    int j = (int)f;
    if (j > s->nwidth - 2) j = s->nwidth - 2;
    if (j < 0) return s->width[0];
    return s->width[j] + (s->width[j + 1] - s->width[j]) * (f - j);
}

/* how wide each line is at its samples in the two keys; where one key alone has it, as it is there */
static int line_widths(gap *g) {
    const drawing *A = g->A, *B = g->B;
    for (int k = 0; k < g->tv.n; k++) {
        track *t = &g->tv.t[k];
        int la = t->sa >= 0 && A->kind[t->sa] == K_LINE, lb = t->sb >= 0 && B->kind[t->sb] == K_LINE;
        if (!la && !lb) continue;
        if (!(t->wd = malloc(sizeof(double) * 2 * (size_t)t->n))) return -1;
        for (int i = 0; i < t->n; i++) {
            int bs = t->sk ? (t->sk[i] < 0 ? ~t->sk[i] : t->sk[i]) : t->sb;
            int own = t->kind == TK_PAIR && ((!t->closed && (i < t->h0 || i > t->t0)) || (t->sk && t->sk[i] < 0));
            double wa = la && t->kind != TK_APPEAR ? width_near(A, t->sa, t->pa[i]) : -1;
            double wb = lb && t->kind != TK_VANISH && !own ? width_near(B, bs, t->pb[i]) : -1;
            t->wd[2 * i] = wa < 0 ? wb : wa, t->wd[2 * i + 1] = wb < 0 ? wa : wb;
        }
    }
    return 0;
}

static int linepts_build(const gap *g, int key, linepts *L) {
    int tot = 0;
    memset(L, 0, sizeof *L);
    for (int k = 0; k < g->tv.n; k++) tot += g->tv.t[k].n;
    L->p = malloc(sizeof(pt) * (size_t)(tot + 1)), L->k = malloc(sizeof(int) * (size_t)(tot + 1)), L->i = malloc(sizeof(int) * (size_t)(tot + 1));
    if (!L->p || !L->k || !L->i) return -1;
    for (int k = 0; k < g->tv.n; k++) {
        const track *t = &g->tv.t[k];
        int lo, hi;
        double w;
        if (!line_in_key(g, t, key, &lo, &hi, &w)) continue;
        for (int i = lo; i <= hi; i++) {
            if (key && t->sk && t->sk[i] < 0) continue;
            L->p[L->n] = key ? t->pb[i] : t->pa[i], L->k[L->n] = k, L->i[L->n++] = i;
        }
    }
    return grid_build(&L->g, L->p, L->n, 4 * g->step);
}

/* the sample of a rail its anchor a is at */
static int rail_anchor(const rail *r, int a) {
    return r->closed ? (int)((long long)a * r->n / r->na) : r->na > 1 ? (int)((long long)a * (r->n - 1) / (r->na - 1)) : 0;
}

/* The lines of a key that its colours keep to (rails): those it draws, and its solids' outlines; as points (L); and the anchors
 * along them (held), each with the parts it is the border of. What a hidden line does, the key's colours do not know of:
 * the edge of a door goes on behind the arm before it, and the arm's colours have nothing to do with it. */
static int rails_build(gap *g, int key, linepts *L) {
    const solids *S = &g->so;
    motion *H = &g->held[key];
    int tot = 0, cap = g->nst[key], na = 0, every = (int)fmax(1, floor(g->h / g->step + 0.5));
    memset(L, 0, sizeof *L);
    for (int i = 0; i < S->n[key]; i++) cap += S->s[key][i].nr;
    if (!(g->rails[key] = calloc((size_t)cap + 1, sizeof(rail)))) return -1;
    for (int i = 0; i < g->nst[key]; i++) {
        const strand *z = &g->st[key][i];
        g->rails[key][g->nrail[key]++] = (rail){z->p, z->n, z->closed, i, -1, 0, 0};
    }
    for (int i = 0; i < S->n[key]; i++)
        for (int r = 0; r < S->s[key][i].nr; r++) {
            const skin *z = &S->s[key][i];
            g->rails[key][g->nrail[key]++] = (rail){z->p + z->r0[r], z->r0[r + 1] - z->r0[r], 1, -1, z->rim + r, 0, 0};
        }
    for (int k = 0; k < g->nrail[key]; k++) {
        rail *r = &g->rails[key][k];
        int m = (int)floor((double)(r->n - !r->closed) / every + 0.5);
        if (m < (r->closed ? 3 : 1)) m = r->closed ? 3 : 1;
        r->a0 = na, r->na = r->n < 1 ? 0 : r->closed ? m : r->n > 1 ? m + 1 : 1, na += r->na, tot += r->n;
    }
    L->p = malloc(sizeof(pt) * (size_t)(tot + 1)), L->k = malloc(sizeof(int) * (size_t)(tot + 1)), L->i = malloc(sizeof(int) * (size_t)(tot + 1));
    H->nv = na, H->h = g->h, H->va = malloc(sizeof(pt) * (size_t)(na + 1)), H->x = malloc(sizeof(pt) * (size_t)(na + 1));
    H->ln0 = malloc(sizeof(int) * (size_t)(na + 1)), H->ln1 = malloc(sizeof(int) * (size_t)(na + 1)), g->hside[key] = malloc(sizeof(int) * 2 * (size_t)(na + 1));
    if (!L->p || !L->k || !L->i || !H->va || !H->x || !H->ln0 || !H->ln1 || !g->hside[key]) return -1;
    for (int k = 0; k < g->nrail[key]; k++) {
        const rail *r = &g->rails[key][k];
        for (int i = 0; i < r->n; i++) L->p[L->n] = r->p[i], L->k[L->n] = k, L->i[L->n++] = i;
        for (int a = 0; a < r->na; a++) {
            int v = r->a0 + a, i = rail_anchor(r, a);
            H->va[v] = r->p[i];
            H->ln0[v] = a > 0 ? v - 1 : r->closed ? r->a0 + r->na - 1 : -1, H->ln1[v] = a + 1 < r->na ? v + 1 : r->closed ? r->a0 : -1;
            part_sides(&g->pp[key], r->p[i], track_way(r->p, r->n, r->closed, i), r->st >= 0 ? g->st[key][r->st].w[2 * i] : 0, &g->hside[key][2 * v], &g->hside[key][2 * v + 1]);
        }
    }
    return grid_build(&L->g, L->p, L->n, 4 * g->step);
}

/* where the points of one are in the drawing at hand (NULL: it has no place there), and whether point j is on what lies behind */
static const pt *rail_at(const gap *g, int key, const rail *r) {
    return r->st >= 0 ? g->st[key][r->st].at : g->drawn[r->rim] ? g->pos + g->pos0[r->rim] : NULL;
}

static int rail_behind(const gap *g, int key, const rail *r, int j) { return r->st >= 0 ? g->st[key][r->st].how[j] == GO_BEHIND : g->bl && g->bl[r->rim]; }

/* the anchors to where the lines are in the drawing at hand */
static void rails_place(gap *g, int key) {
    for (int k = 0; k < g->nrail[key]; k++) {
        const rail *r = &g->rails[key][k];
        const pt *at = rail_at(g, key, r);
        for (int a = 0; a < r->na; a++) g->held[key].x[r->a0 + a] = (at ? at : r->p)[rail_anchor(r, a)];
    }
}

/* where a point of a skin that lies on a line is, that line being where it is (q) in the drawing at hand */
static pt skin_on(const gap *g, const skin *z, int i, const rail *r, const pt *q) {
    int j = z->tj[i], j1 = (j + 1) % r->n;
    pt c = along_dir(q, r->n, r->closed, 0, r->n - 1, j, z->tu[i], jspan(g)), o = plerp(q[j], q[j1], z->tu[i]);
    return P(o.x + z->ta[i] * c.x - z->tn[i] * c.y, o.y + z->ta[i] * c.y + z->tn[i] * c.x);
}

/* The points of a skin that lie on a line of its key: within two sample spacings of its middle. Lines run close
 * together, and part as the drawing moves; were each point put on the line nearest to it, an outline between two
 * would go to and fro from one to the other and come apart in teeth. So it is put on them as a whole: what
 * it costs is how far each point is off its line, and how much across it the outline runs there, and to go
 * over to another line, or to another stretch of the same one (a lock of hair is one line, up to its tip and back),
 * or to leave them. */
enum { SKIN_ON = 8 }; /* places a point may have, the first of them none */
typedef struct {
    int k, j; /* the line (-1: none) and its segment, from sample j */
    double u, c; /* how far along that, and what the point costs there */
} skinat;

/* the part of its key a point of a skin's outline is the edge of: the one the most of the skin round it shows in, within three sample
 * spacings; but an area goes a little way past the middle of the line it ends on, and what shows of it there is not its own part: none
 * counts that has less than a tenth of it that another there has. An edge under another colour: the part most of the skin shows in; -1: it
 * does not show */
static int skin_part(const gap *g, int key, const skin *z, pt p) {
    enum { MOST = 12, R = 6 };
    const parts *pp = &g->pp[key];
    const int *m = g->gr[key].m, x = (int)floor((p.x - pp->x0) / pp->cs), y = (int)floor((p.y - pp->y0) / pp->cs), k0 = pp->s0[z->shape], k1 = pp->s0[z->shape + 1];
    int of[MOST], num[MOST], n = 0, top = -1, most = 0;
    if (k1 - k0 < 2) return pp->in[z->shape];
    for (int b = y - R; b <= y + R; b++)
        for (int a = x - R; a <= x + R; a++) {
            if (a < 0 || b < 0 || a >= pp->w || b >= pp->h || (a - x) * (a - x) + (b - y) * (b - y) > R * R) continue;
            size_t c = (size_t)b * pp->w + a;
            int k = 0;
            if (pp->of[c] < 0 || m[c] != z->shape + 1) continue;
            while (k < n && of[k] != pp->of[c]) k++;
            if (k == MOST) continue;
            if (k == n) of[k] = pp->of[c], num[n++] = 0;
            num[k]++;
        }
    for (int pass = 0; pass < 2; pass++)
        for (int k = 0; k < n; k++) {
            int i = k0;
            while (i < k1 && pp->sp[i] != of[k]) i++;
            const int all = i < k1 ? pp->sn[i] : 0;
            if (!pass) most = all > most ? all : most;
            else if (10 * all >= most && (top < 0 || num[k] > num[top])) top = k;
        }
    return top < 0 ? pp->in[z->shape] : of[top];
}

/* the part right beside a line of shape s (-1: a solid's outline) at p, running t, on the left (e 1) or the right (-1); -1 where another
 * line runs between, or none is within four cells */
static int part_beside(const parts *pp, int s, pt p, pt t, int e) {
    for (int d = 1; d <= 8; d++) {
        pt q = padd(p, pmul(P(-t.y, t.x), 0.5 * e * d * pp->cs));
        int o = part_at(pp, q);
        if (o != -1) return o < 0 ? -1 : o;
        if (pp->by[(size_t)floor((q.y - pp->y0) / pp->cs) * pp->w + (size_t)floor((q.x - pp->x0) / pp->cs)] != s + 1) return -1;
    }
    return -1;
}

/* whether part s of a key is right beside a line of it round sample j, on either side: at most of the seven nearest. If it is on one
 * side only there (at one of them at most on the other): on which (1 left, -1 right) goes to side, or 0 */
static int rail_beside(const parts *pp, const rail *r, int shape, int j, int s, int *side) {
    int most = r->n < 7 ? r->n : 7, i0 = r->closed ? j - 3 : j < 3 ? 0 : j + 3 >= r->n ? r->n - most : j - 3, n = 0, on[2] = {0, 0};
    for (int k = i0; k < i0 + most; k++) {
        const int i = (k + r->n) % r->n;
        const pt t = track_way(r->p, r->n, r->closed, i);
        const int a = part_beside(pp, shape, r->p[i], t, 1) == s, b = part_beside(pp, shape, r->p[i], t, -1) == s;
        n += a || b, on[0] += a, on[1] += b;
    }
    if (side) *side = 2 * on[0] > most && on[1] < 2 ? 1 : 2 * on[1] > most && on[0] < 2 ? -1 : 0;
    return 2 * n > most;
}

/* the places on the lines L of a key a point of an outline that runs t, the edge of a part of the key (-1: not known), may have:
 * on those of that part */
static int skin_places(const gap *g, int key, const linepts *L, pt p, pt t, int part, skinat *at) {
    const double st = g->step, r = 2.1 * st;
    const grid *G = &L->g;
    int near[96], m = 0, n = 1;
    at[0] = (skinat){-1, 0, 0, 4};
    if (!L->n) return n;
    for (int y = grid_cell(G, p.y - r, G->y0, G->gh); y <= grid_cell(G, p.y + r, G->y0, G->gh); y++)
        for (int x = grid_cell(G, p.x - r, G->x0, G->gw); x <= grid_cell(G, p.x + r, G->x0, G->gw); x++)
            for (int e = G->start[y * G->gw + x]; e < G->start[y * G->gw + x + 1]; e++) {
                int i = G->idx[e], w = m;
                if (pd2(L->p[i], p) > r * r || m == 96) continue;
                for (; w > 0 && near[w - 1] > i; w--) near[w] = near[w - 1]; /* (in their order along the lines) */
                near[w] = i, m++;
            }
    for (int w = 0; w < m; w++) { /* the nearest on each stretch */
        int i = near[w], k = L->k[i], bj = -1;
        const rail *z = &g->rails[key][k];
        const pt *q = z->p;
        double d = pd2(L->p[i], p), best = 1e300, bu = 0;
        if (w && near[w - 1] == i - 1 && L->k[i - 1] == k && pd2(L->p[i - 1], p) < d) continue;
        if (w + 1 < m && near[w + 1] == i + 1 && L->k[i + 1] == k && pd2(L->p[i + 1], p) <= d) continue;
        for (int s = L->i[i] - 1; s <= L->i[i]; s++) { /* the segments on either side of that sample */
            int a = z->closed ? (s + z->n) % z->n : s, a1 = z->closed ? (a + 1) % z->n : a + 1;
            if (!z->closed && (a < 0 || a1 >= z->n)) continue;
            pt e = psub(q[a1], q[a]);
            double l2 = pdot(e, e), u = l2 > 0 ? clampd(pdot(psub(p, q[a]), e) / l2, 0, 1) : 0, c = pd2(p, plerp(q[a], q[a1], u)) / (st * st);
            if (c > 4) continue;
            if (l2 > 0) c += 0.75 * (1 - fmin(1, pdot(e, t) * pdot(e, t) / l2));
            if (c < best) best = c, bj = a, bu = u;
        }
        if (bj < 0 || (part >= 0 && !rail_beside(&g->pp[key], z, z->st >= 0 ? g->st[key][z->st].shape : -1, bj, part, NULL))) continue;
        if (n == SKIN_ON && best >= at[n - 1].c) continue;
        int x = n < SKIN_ON ? n++ : n - 1; /* (the nearest first) */
        for (; x > 1 && at[x - 1].c > best; x--) at[x] = at[x - 1];
        at[x] = (skinat){k, bj, bu, best};
    }
    return n;
}

/* what it costs an outline to go from one place on the lines to the next */
static double skin_go(const rail *r, const skinat *a, const skinat *b) {
    if (a->k < 0 || b->k < 0) return a->k == b->k ? 0 : 0.75;
    if (a->k != b->k) return 2;
    double d = fabs(a->j + a->u - b->j - b->u);
    if (r[a->k].closed) d = fmin(d, r[a->k].n - d);
    return d < 3 ? 0 : fmin(2, 0.25 * (d - 3));
}

static int skin_bind(const gap *g, skin *z, int key, const linepts *L) {
    int most = 0, rc = -1;
    for (int r = 0; r < z->nr; r++) most = z->r0[r + 1] - z->r0[r] > most ? z->r0[r + 1] - z->r0[r] : most;
    skinat *at = malloc(sizeof(skinat) * SKIN_ON * (size_t)(most + 1));
    double *cost = malloc(sizeof(double) * SKIN_ON * (size_t)(most + 1));
    unsigned char *from = malloc(SKIN_ON * (size_t)(most + 1)), *num = malloc((size_t)most + 1);
    if (!at || !cost || !from || !num) goto done;
    for (int r = 0; r < z->nr; r++) {
        const int a = z->r0[r], n = z->r0[r + 1] - a;
        double sure = -1;
        int i0 = 0, s0 = 0;
        for (int i = 0; i < n; i++) {
            skinat *x = at + (size_t)i * SKIN_ON;
            num[i] = (unsigned char)skin_places(g, key, L, z->p[a + i], track_way(z->p + a, n, 1, i), skin_part(g, key, z, z->p[a + i]), x);
            double top = 1e300, next = 1e300;
            int b = 0;
            for (int s = 0; s < num[i]; s++)
                if (x[s].c < top) next = top, top = x[s].c, b = s;
                else next = fmin(next, x[s].c);
            if (fmin(next, 8) - top > sure) sure = fmin(next, 8) - top, i0 = i, s0 = b;
        }
        /* round it once, from the point that is surest of its place, and back to that */
        for (int s = 0; s < SKIN_ON; s++) cost[s] = s == s0 ? 0 : 1e300;
        for (int c = 1; c <= n; c++) {
            const int i = (i0 + c) % n, pv = (i0 + c - 1) % n;
            for (int s = 0; s < num[i]; s++) {
                double best = 1e301;
                for (int t = 0; t < num[pv]; t++) {
                    double v = cost[(size_t)(c - 1) * SKIN_ON + t] + skin_go(g->rails[key], &at[(size_t)pv * SKIN_ON + t], &at[(size_t)i * SKIN_ON + s]);
                    if (v < best) best = v, from[(size_t)c * SKIN_ON + s] = (unsigned char)t;
                }
                cost[(size_t)c * SKIN_ON + s] = best + at[(size_t)i * SKIN_ON + s].c;
            }
        }
        for (int c = n, s = s0; c > 0; c--) {
            const int i = (i0 + c) % n, x = a + i;
            const skinat *w = &at[(size_t)i * SKIN_ON + s];
            s = from[(size_t)c * SKIN_ON + s];
            z->tk[x] = w->k;
            if (w->k < 0) continue;
            const rail *t = &g->rails[key][w->k];
            pt d = along_dir(t->p, t->n, t->closed, 0, t->n - 1, w->j, w->u, jspan(g)), v = psub(z->p[x], plerp(t->p[w->j], t->p[(w->j + 1) % t->n], w->u));
            z->tj[x] = w->j, z->tu[x] = w->u, z->ta[x] = pdot(v, d), z->tn[x] = pcross(d, v);
        }
    }
    rc = 0;
done:
    free(at), free(cost), free(from), free(num);
    return rc;
}

/* the points of an outline that hold to nothing (on 0) ride, and where it leaves what holds it, what the
 * ride misses that by there (miss) is taken up along the outline, less and less over six times that
 * (six sample spacings at least). q: the points now, those that ride where that takes them */
static void skin_even(const gap *g, const skin *z, pt *q, const pt *miss, const unsigned char *on) {
    for (int r = 0; r < z->nr; r++) {
        int a = z->r0[r], n = z->r0[r + 1] - a, i0 = 0;
        while (i0 < n && !on[a + i0]) i0++;
        for (int i = 0; i < n && i0 < n;) { /* each stretch off, from what holds before it to what holds after */
            if (on[a + (i0 + i) % n]) {
                i++;
                continue;
            }
            int m = 0, xa = a + (i0 + i - 1 + n) % n, xb;
            while (!on[a + (i0 + i + m) % n]) m++;
            xb = a + (i0 + i + m) % n;
            double L = 0, s = 0, ra = fmax(6 * plen(miss[xa]), 6 * g->step), rb = fmax(6 * plen(miss[xb]), 6 * g->step);
            for (int j = 0; j <= m; j++) L += sqrt(pd2(z->p[a + (i0 + i + j) % n], z->p[a + (i0 + i + j - 1 + n) % n]));
            for (int j = 0; j < m; j++) {
                int x = a + (i0 + i + j) % n;
                s += sqrt(pd2(z->p[x], z->p[a + (i0 + i + j - 1 + n) % n]));
                double ta = fmin(1, s / ra), tb = fmin(1, (L - s) / rb), wa = 1 - ta * ta * (3 - 2 * ta), wb = 1 - tb * tb * (3 - 2 * tb);
                if (wa + wb > 1) wa /= wa + wb, wb = 1 - wa;
                q[x] = padd(q[x], padd(pmul(miss[xa], wa), pmul(miss[xb], wb)));
            }
            i += m;
        }
    }
}

/* the edges between two of a key's colours where they show, as points: the area each is an edge of and its
 * point, where it is, the way it runs, the colours on its left and right, and which of the few of the two
 * keys those are (FEW: none) */
typedef struct {
    int *z, *i, n;
    pt *p, *t;
    float *c;
    unsigned char *few;
    grid g;
} edgepts;

static void edgepts_free(edgepts *E) {
    free(E->z), free(E->i), free(E->p), free(E->t), free(E->c), free(E->few), grid_free(&E->g);
}

static int edgepts_build(const gap *g, int key, edgepts *E) {
    int tot = 0;
    double off = 1.2 * g->step;
    for (int s = 0; s < g->nsk[key]; s++) tot += g->sk[key][s].n;
    E->z = malloc(sizeof(int) * (size_t)(tot + 1)), E->i = malloc(sizeof(int) * (size_t)(tot + 1)), E->few = malloc(2 * (size_t)(tot + 1));
    E->p = malloc(sizeof(pt) * (size_t)(tot + 1)), E->t = malloc(sizeof(pt) * (size_t)(tot + 1)), E->c = malloc(sizeof(float) * 6 * (size_t)(tot + 1));
    if (!E->z || !E->i || !E->p || !E->t || !E->c || !E->few) return -1;
    for (int s = 0; s < g->nsk[key]; s++) {
        const skin *z = &g->sk[key][s];
        for (int r = 0; r < z->nr; r++) {
            int a = z->r0[r], n = z->r0[r + 1] - a;
            for (int i = 0; i < n; i++) {
                pt p = z->p[a + i], t = pnorm(psub(z->p[a + (i + 1) % n], z->p[a + (i + n - 1) % n])), o = pmul(P(-t.y, t.x), off);
                float *c = E->c + 6 * E->n, d = 0;
                if (ground_at(&g->gr[key], padd(p, o), c) != 1 || ground_at(&g->gr[key], psub(p, o), c + 3) != 1) continue;
                for (int k = 0; k < 3; k++) d += (c[k] - c[3 + k]) * (c[k] - c[3 + k]);
                if (d < 4) continue;
                E->z[E->n] = s, E->i[E->n] = a + i, E->p[E->n] = p, E->t[E->n++] = t;
            }
        }
    }
    return grid_build(&E->g, E->p, E->n, 4 * g->step);
}

/* how far across it, within r (three sample spacings at most), the nearest edge of E's is that is like edge k of O's
 * taken by T: it runs its way, and what the one side has over the other is much the same; r when there
 * is none. at: which */
static double edge_off(const edgepts *E, const edgepts *O, int k, const simil *T, double step, double r, int *at) {
    const grid *g = &E->g;
    const float *c = O->c + 6 * k;
    double m = sqrt(T->lr * T->lr + T->li * T->li), best = r;
    pt q = sim_apply(T, O->p[k]), t = prot(O->t[k], T->lr / m, T->li / m);
    float d[3], d2 = 0;
    *at = -1;
    if (!E->n) return r;
    for (int i = 0; i < 3; i++) d[i] = c[i] - c[3 + i], d2 += d[i] * d[i];
    int cx = grid_cell(g, q.x, g->x0, g->gw), cy = grid_cell(g, q.y, g->y0, g->gh);
    for (int y = cy > 0 ? cy - 1 : 0; y <= cy + 1 && y < g->gh; y++)
        for (int x = cx > 0 ? cx - 1 : 0; x <= cx + 1 && x < g->gw; x++)
            for (int e = g->start[y * g->gw + x]; e < g->start[y * g->gw + x + 1]; e++) {
                int j = g->idx[e];
                pt v = psub(q, E->p[j]);
                double along = pdot(t, E->t[j]), ac = fabs(pcross(E->t[j], v));
                if (ac >= best || fabs(pdot(E->t[j], v)) > step || fabs(along) < 0.85) continue;
                const float *f = E->c + 6 * j;
                float o = 0;
                for (int i = 0; i < 3; i++) {
                    float w = d[i] - (along > 0 ? f[i] - f[3 + i] : f[3 + i] - f[i]);
                    o += w * w;
                }
                if (o <= 0.4f * d2 + 9) best = ac, *at = j;
            }
    return best;
}

/* What goes with the moves much of the drawing shares (layers), of what is round each place of a key: how much with
 * each, and how much with none, in cells a line spacing wide, apart for each of the few colours */
typedef struct {
    float *h;
    int w, hh, n;
    double x0, y0, cs;
} layplane;

static float *plane_at(const layplane *L, pt p) {
    double fx = floor((p.x - L->x0) / L->cs), fy = floor((p.y - L->y0) / L->cs);
    int x = fx > 0 ? fx < L->w - 1 ? (int)fx : L->w - 1 : 0, y = fy > 0 ? fy < L->hh - 1 ? (int)fy : L->hh - 1 : 0;
    return L->h + ((size_t)y * L->w + x) * (FEW + 1) * (size_t)(L->n + 1);
}

/* blurred: 1 2 1 each way, twice */
static void plane_blur(layplane *L, float *line) {
    size_t v = (FEW + 1) * (size_t)(L->n + 1);
    for (int pass = 0; pass < 4; pass++) {
        int along = pass & 1 ? L->hh : L->w, rows = pass & 1 ? L->w : L->hh;
        size_t by = pass & 1 ? L->w * v : v, o = pass & 1 ? v : L->w * v;
        for (int r = 0; r < rows; r++)
            for (size_t k = 0; k < v; k++) {
                float *q = L->h + r * o + k;
                for (int i = 0; i < along; i++) line[i] = q[(size_t)i * by];
                for (int i = 0; i < along; i++) q[(size_t)i * by] = 2 * line[i] + (i ? line[i - 1] : 0) + (i + 1 < along ? line[i + 1] : 0);
            }
    }
}

/* the moves much of the drawing shares fitted to the edges of its colour areas as well, each to those it lays
 * near one like them */
static int layers_fit(gap *g, const edgepts *E) {
    int st = E[0].n / 4000 + 1, m0 = E[0].n / st + 2;
    pt *a = malloc(sizeof(pt) * 3 * (size_t)m0);
    if (!a) return -1;
    for (int z = 0; z < g->ly.n; z++) {
        simil T = g->ly.s[z], U = T;
        int on[2] = {0, 0};
        for (int it = 0; it < 7; it++) {
            int m = 0, c = 0, j;
            double r = g->step * fmax(0.75, 2 - it / 4.0);
            for (int k = 0; k < E[0].n; k += st) {
                double d = edge_off(&E[1], &E[0], k, &U, g->step, r, &j);
                if (j < 0) continue;
                c += d < 0.5 * g->step, a[m] = E[0].p[k], a[m0 + m] = E[1].p[j], a[2 * m0 + m++] = P(-E[1].t[j].y, E[1].t[j].x);
            }
            if (!it) on[0] = c;
            on[1] = c;
            if (it == 6 || m < 100 || !fit_across(&U, a, a + m0, a + 2 * m0, m, 0.25 * g->A->diag)) break;
        }
        if (getenv("B1U_IB_LID")) {
            pt c = P(g->A->info.viewbox[2] / 2, g->A->info.viewbox[3] / 2), p = psub(sim_apply(&T, c), c), q = psub(sim_apply(&U, c), c);
            fprintf(stderr, "ib: layer %d %.1f %.1f x%.3f: %d edges of %d; fitted %.1f %.1f x%.3f: %d\n", z, p.x, p.y, sqrt(T.lr * T.lr + T.li * T.li), on[0], m0, q.x, q.y, sqrt(U.lr * U.lr + U.li * U.li), on[1]);
        }
        if (on[1] > 1.1 * on[0] + 10) g->ly.s[z] = U;
    }
    free(a);
    return 0;
}

/* What lies behind. The regions of a key in ink are the parts its lines cut it into. A line, or the edge of a colour,
 * between two of them is the outline of the one in front, and goes as that one does. So a room or a sky is told by its
 * borders: the lines on it go with one of the moves much of the drawing shares, the outlines round it do not. Each
 * region goes with one of those moves, or with none (OWN), as its borders best have it. */
enum { OWN = JT_PANS };
enum { AT_LINE, AT_EDGE, AT_ALONE }; /* what is on a border: a line (or a solid's edge), nothing but the change of colour, a
                                      * line the key alone has */
typedef struct {
    int a, b;         /* the regions on its two sides */
    float e[JT_PANS]; /* how near each move takes it to where the other key has it: 1 there, 0 two sample spacings off */
    pt p, t;          /* where it is, and which way it runs */
    unsigned char is;
} border;

typedef struct {
    border *b;
    int n, cap;
    int *at, *ix;      /* those of each region: ix[at[s]] .. ix[at[s + 1] - 1] */
    unsigned char *of; /* each region's colour, of the few: FEW none of them, FEW + 1 a solid, FEW + 2 it does not show */
    int *seen;         /* how many of the cells looked at it has; those: their region, and the other key's where */
    int *reg, *to, nc; /* each move takes the cell: that part where it is of another colour, -2 - it where it is not, or -1 */
    float *off;        /* how much of a region each move takes to where the other key has something else that goes with it */
} regions;

static void regions_free(regions *R) {
    free(R->b), free(R->at), free(R->ix), free(R->of), free(R->seen), free(R->reg), free(R->to), free(R->off);
}

/* the colour at q, of the few */
static int region_colour(const ground *G, pt q, double pal[FEW][3], int np) {
    float c[3];
    int is = ground_at(G, q, c), f = is == 1 ? few_of(pal, np, c) : -1;
    return is == 2 ? FEW + 1 : f < 0 ? FEW : f;
}

static border *border_add(regions *R, const parts *pp, pt p, pt t, double w, int is) {
    border *b = xgrow(R->b, &R->cap, R->n + 1, sizeof(border));
    if (!b) return NULL;
    R->b = b, b += R->n;
    memset(b, 0, sizeof *b);
    part_sides(pp, p, t, w, &b->a, &b->b), b->is = (unsigned char)is, b->p = p, b->t = t;
    if (b->a >= 0 && b->b >= 0) R->n++;
    return b;
}

static float close_by(double d, double r) { return d * d < r * r ? (float)(1 - d * d / (r * r)) : 0; }

/* whether a line's sample is there in the key */
static int sample_in(const track *t, int i, int key) {
    if (t->kind != TK_PAIR) return t->kind == (key ? TK_APPEAR : TK_VANISH);
    return !key || ((t->closed || (i >= t->h0 && i <= t->t0)) && !(t->sk && t->sk[i] < 0));
}

/* what a point of a line that both keys have there moves by from this key to the other. 0 where they do not */
static int strand_goes(const gap *g, const strand *z, int key, int i, pt *d) {
    const int k = z->tk[i], j = z->tj[i];
    if (k < 0) return 0;
    const track *t = &g->tv.t[k];
    const int j1 = (j + 1) % t->n;
    if (t->kind != TK_PAIR || !sample_in(t, j, 1) || !sample_in(t, j1, 1)) return 0;
    const pt *q = key ? t->pb : t->pa, *o = key ? t->pa : t->pb;
    *d = psub(plerp(o[j], o[j1], z->tu[i]), plerp(q[j], q[j1], z->tu[i]));
    return 1;
}

/* what is on both sides of a line of shape s of a key where it is at p, running t (ground_sides); known 3: a gap too thin for its colour to be
 * sure */
static void line_sides(const gap *g, int key, int s, pt p, pt t, float *c, unsigned char *known) {
    const double off = 1.2 * g->step + 0.5 * width_near(g->gr[key].d, s, p);
    ground_sides(&g->gr[key], s, p, t, c, known);
    for (int e = 0; e < 2; e++) {
        int o = part_at(&g->pp[key], padd(p, pmul(P(-t.y, t.x), e ? -off : off)));
        if (known[e] == 1 && (o == -1 || (o >= 0 && g->pp[key].thin[o]))) known[e] = 3;
    }
}

/* How near one of the other key's lines that is like a line of this key comes to it, that being at q there and running t: 1 on it, 0
 * where there is none within two sample spacings. One like it runs the same way and has the same on both sides (c, known), as far
 * as that is sure, on one at least */
static float line_there(const gap *g, int other, pt q, pt t, const float *c, const unsigned char *known) {
    const linepts *L = &g->lp[other];
    const grid *G = &L->g;
    const double r = 2 * g->step;
    float best = 0;
    if (!L->n) return 0;
    for (int y = grid_cell(G, q.y - r, G->y0, G->gh); y <= grid_cell(G, q.y + r, G->y0, G->gh); y++)
        for (int x = grid_cell(G, q.x - r, G->x0, G->gw); x <= grid_cell(G, q.x + r, G->x0, G->gw); x++)
            for (int e = G->start[y * G->gw + x]; e < G->start[y * G->gw + x + 1]; e++) {
                int j = G->idx[e], like = 1, sure = 0;
                const rail *l = &g->rails[other][L->k[j]];
                if (l->st < 0) continue;
                pt v = psub(q, L->p[j]), w = track_way(l->p, l->n, l->closed, L->i[j]);
                double along = pdot(w, t);
                float n = close_by(pcross(w, v), r), d[6];
                unsigned char k[2];
                if (n <= best || fabs(along) < 0.85 || fabs(pdot(w, v)) > g->step) continue;
                line_sides(g, other, g->st[other][l->st].shape, L->p[j], w, d, k);
                for (int s = 0; s < 2 && like; s++) {
                    int o = along > 0 ? s : !s;
                    float f = 0;
                    if (known[s] == 3 || k[o] == 3) continue;
                    for (int z = 0; z < 3; z++) f += (c[3 * s + z] - d[3 * o + z]) * (c[3 * s + z] - d[3 * o + z]);
                    like = known[s] == k[o] && (k[o] != 1 || f <= 2.25f * FEW_R * FEW_R), sure++;
                }
                if (like && sure) best = n;
            }
    return best;
}

/* ev: how near each move takes each of the edges E of the key's colour areas */
static int regions_build(const gap *g, int key, const edgepts *E, const float *ev, double pal[FEW][3], int np, regions *R) {
    const ground *G = &g->gr[key], *O = &g->gr[!key];
    const parts *pp = &g->pp[key], *op = &g->pp[!key];
    const int nl = g->ly.n, ns = pp->n;
    const double r = 2 * g->step;
    simil to[JT_PANS];
    for (int z = 0; z < nl; z++) to[z] = key ? sim_back(&g->ly.s[z]) : g->ly.s[z];
    for (int si = 0; si < g->nst[key]; si++) {
        const strand *q = &g->st[key][si];
        for (int i = 0; i < q->n; i++) {
            pt w = track_way(q->p, q->n, q->closed, i), d = P(0, 0);
            const int both = strand_goes(g, q, key, i, &d);
            float c[6];
            unsigned char known[2];
            border *b = border_add(R, pp, q->p[i], w, q->w[2 * i], both ? AT_LINE : AT_ALONE);
            if (!b) return -1;
            line_sides(g, key, g->st[key][si].shape, q->p[i], w, c, known);
            for (int z = 0; z < nl; z++) { /* where its other key's line was taken for the one beside it, or for none, what is there tells */
                double m = sqrt(to[z].lr * to[z].lr + to[z].li * to[z].li);
                pt go = psub(sim_apply(&to[z], q->p[i]), q->p[i]), t = prot(w, to[z].lr / m, to[z].li / m);
                if (both) b->e[z] = close_by(pcross(t, psub(go, d)), r);
                if (!both || pd2(go, d) < 2.25 * g->h * g->h) b->e[z] = fmaxf(b->e[z], line_there(g, !key, padd(q->p[i], go), t, c, known));
                if (b->e[z] >= 0.5f) b->is = AT_LINE;
            }
        }
    }
    for (int k = 0; k < E->n; k++) {
        if (g->sk[key][E->z[k]].tk[E->i[k]] >= 0) continue;
        border *b = border_add(R, pp, E->p[k], E->t[k], 0, AT_EDGE);
        if (!b) return -1;
        for (int z = 0; z < nl; z++) b->e[z] = ev[k * nl + z];
    }
    for (int s = 0; s < g->so.n[key]; s++) {
        const skin *z = &g->so.s[key][s];
        for (int c = 0; c < z->nr; c++)
            for (int i = z->r0[c], n = z->r0[c + 1] - i, x = 0; x < n; x++) {
                if (z->f[i + x] != 1) continue; /* (both keys have it there) */
                pt w = track_way(z->p + i, n, 1, x);
                border *b = border_add(R, pp, z->p[i + x], w, 0, AT_LINE);
                if (!b) return -1;
                for (int y = 0; y < nl; y++) b->e[y] = close_by(pcross(w, psub(sim_apply(&to[y], z->p[i + x]), z->o[i + x])), r);
            }
    }
    R->at = calloc((size_t)ns + 2, sizeof(int)), R->ix = malloc(sizeof(int) * 2 * (size_t)(R->n + 1));
    R->of = malloc((size_t)ns + 1), R->seen = calloc((size_t)ns + 1, sizeof(int)), R->off = malloc(sizeof(float) * (size_t)(ns + 1) * nl);
    int cw = (G->w + 1) / 3, ch = (G->h + 1) / 3, *num = calloc((size_t)(ns + 1) * (FEW + 2), sizeof(int));
    R->reg = malloc(sizeof(int) * ((size_t)cw * ch + 1)), R->to = malloc(sizeof(int) * ((size_t)cw * ch + 1) * nl);
    if (!R->at || !R->ix || !R->of || !R->seen || !R->off || !R->reg || !R->to || !num) {
        free(num);
        return -1;
    }
    /* each region's borders */
    for (int i = 0; i < R->n; i++) R->at[R->b[i].a + 2]++, R->at[R->b[i].b + 2] += R->b[i].a != R->b[i].b;
    for (int s = 0; s <= ns; s++) R->at[s + 1] += R->at[s];
    for (int i = 0; i < R->n; i++) {
        R->ix[R->at[R->b[i].a + 1]++] = i;
        if (R->b[i].a != R->b[i].b) R->ix[R->at[R->b[i].b + 1]++] = i;
    }
    /* its cells, one of nine */
    for (int y = 0; y < ch; y++)
        for (int x = 0; x < cw; x++) {
            pt p = P(G->x0 + (3 * x + 1.5) * G->cs, G->y0 + (3 * y + 1.5) * G->cs);
            int s = part_at(pp, p);
            if (s < 0) continue;
            int f = region_colour(G, p, pal, np);
            R->reg[R->nc] = s, R->seen[s]++, num[(size_t)s * (FEW + 2) + f]++;
            for (int z = 0; z < nl; z++) {
                pt q = sim_apply(&to[z], p);
                int o = part_at(op, q), c = o < 0 ? f : region_colour(O, q, pal, np);
                R->to[R->nc * nl + z] = o < 0 ? -1 : c == f || c == FEW || f == FEW ? -2 - o : o;
            }
            R->nc++;
        }
    for (int s = 0; s < ns; s++) {
        R->of[s] = FEW + 2;
        for (int f = 0, most = 0; f < FEW + 2; f++)
            if (num[(size_t)s * (FEW + 2) + f] > most) most = num[(size_t)s * (FEW + 2) + f], R->of[s] = (unsigned char)f;
    }
    free(num);
    return 0;
}

/* The move each region of a key goes with (lab), given those of the other key's (other), swept over till none changes. For a move speaks that
 * the borders which it takes to where the other key has them are the region's, or its neighbour's; that the lines drawn on that colour
 * go with it (share); and what goes with one move is one region, more likely, than several, where there is no line
 * between. Against it, what the region is taken to: a place where the other key has something of another colour that goes
 * with that move too (what is in front of it there says nothing), the more the bigger it is: small patches (some: this many
 * cells) come and go with the tracing. Once it is known what lies behind (back: 1 + the
 * move), a border of that is the outline of what is on its other side, and goes with that; and nothing else is taken to where the other
 * key has what lies behind, of whatever colour: it would be in sight there, before it. */
static void regions_label(const regions *R, int ns, int nl, double some, double share[FEW + 3][JT_PANS + 1], const signed char *other, int back, signed char *lab) {
    memset(R->off, 0, sizeof(float) * (size_t)(ns + 1) * nl);
    for (int c = 0; c < R->nc; c++)
        for (int z = 0; z < nl; z++) {
            const int o = R->to[c * nl + z], p = o < -1 ? -2 - o : o;
            if (p >= 0 && (o >= 0 ? other[p] == z || (back && other[p] == back - 1) : back && z != back - 1 && other[p] == back - 1)) R->off[R->reg[c] * nl + z]++;
        }
    for (int sweep = 0, ch = 1; sweep < 30 && ch; sweep++) {
        ch = 0;
        for (int s = 0; s < ns; s++) {
            double best = 1e300, m = R->at[s + 1] - R->at[s], big = R->seen[s] / (R->seen[s] + some);
            int bl = lab[s];
            if (!R->seen[s]) continue;
            for (int z = 0; z <= OWN; z++) {
                if (z >= nl && z != OWN) continue;
                double c = (20 + 0.2 * m) * (1 - share[R->of[s]][z]) + (z == OWN ? 3 : 0.5 * m * big * R->off[s * nl + z] / R->seen[s]);
                for (int k = R->at[s]; k < R->at[s + 1]; k++) {
                    const border *b = &R->b[R->ix[k]];
                    if (b->is == AT_ALONE) continue;
                    int o = b->a == s ? b->b : b->a, l = o == s ? z : lab[o];
                    double x = z == OWN ? 0.5 : b->e[z], y = l == OWN ? 0.5 : b->e[l];
                    c += 1 - (back && z != l && z == back - 1 ? y : back && z != l && l == back - 1 ? x : fmax(x, y));
                    if (z != l || z == OWN) c += b->is == AT_EDGE ? 0.5 : 0.15;
                }
                if (c < best - 1e-9) best = c, bl = z;
            }
            if (bl != lab[s]) lab[s] = (signed char)bl, ch++;
        }
    }
}

/* What lies behind goes as one (z), and a line between two parts of it with it. One that does not, so many samples or more,
 * is the outline of one of the two, and that is in front: a sheet of hair that swings out over the sky, though most of what
 * is round it holds still. The one that has the more such lines round it for all that does go with what lies behind, round it
 * and on it; and a tenth of that at least, or it is a line or two paired wrongly. A line with one colour on both sides is most
 * often drawn on a thing, and no outline. Nor does a line tell that would be under something in front in the other key, of
 * neither of its two colours: it is hidden there (the edge of a cloth, with an arm now before it), and was paired with the
 * nearest like it; unless most of what is round the part does not go with what lies behind (a shoe that is lifted, its sole now
 * where it was). So the surest first, in either key, as each that is known to be in front may account for others. */
static int outlines_go(gap *g, const regions *R, int z, int some) {
    int *off = NULL, *under[2] = {NULL, NULL}, most_n = g->pp[0].n > g->pp[1].n ? g->pp[0].n : g->pp[1].n, rc = -1;
    double *on = malloc(sizeof(double) * (size_t)(most_n + 1));
    if (!on || !(off = malloc(sizeof(int) * 2 * (size_t)(most_n + 1)))) goto done;
    int *hides = off + most_n + 1;
    for (int key = 0; key < 2; key++) { /* the other key's parts where each would be, if it went as what lies behind does */
        const simil to = key ? sim_back(&g->ly.s[z]) : g->ly.s[z];
        const double m = sqrt(to.lr * to.lr + to.li * to.li);
        if (!(under[key] = malloc(sizeof(int) * 2 * (size_t)(R[key].n + 1)))) goto done;
        for (int i = 0; i < R[key].n; i++) {
            const border *b = &R[key].b[i];
            part_sides(&g->pp[!key], sim_apply(&to, b->p), prot(b->t, to.lr / m, to.li / m), 0, &under[key][2 * i], &under[key][2 * i + 1]);
        }
    }
    for (;;) {
        double most = 0;
        int of = 0, in = -1, no = 0;
        for (int key = 0; key < 2; key++) {
            const regions *r = &R[key], *o = &R[!key];
            const signed char *lab = g->pl[key], *there = g->pl[!key];
            const int ns = g->pp[key].n;
            for (int s = 0; s <= ns; s++) off[s] = hides[s] = 0, on[s] = 0;
            for (int i = 0; i < r->n; i++) {
                const border *b = &r->b[i];
                int hid = 0;
                if (b->is == AT_ALONE) continue;
                on[b->a] += fmaxf(b->e[z], 0), on[b->b] += b->a == b->b ? 0 : fmaxf(b->e[z], 0);
                if (b->a == b->b || r->of[b->a] == r->of[b->b] || b->is != AT_LINE || lab[b->a] != z || lab[b->b] != z || b->e[z] >= 0.25f) continue;
                for (int e = 0; e < 2 && !hid; e++) {
                    int q = under[key][2 * i + e];
                    hid = q >= 0 && there[q] != z && o->of[q] != r->of[b->a] && o->of[q] != r->of[b->b];
                }
                off[b->a]++, off[b->b]++, hides[b->a] += hid, hides[b->b] += hid;
            }
            for (int s = 0; s < ns; s++) {
                if (on[s] >= off[s]) off[s] -= hides[s];
                if (lab[s] == z && off[s] >= some && 9 * off[s] >= on[s] && off[s] / (on[s] + 2 * some) > most) most = off[s] / (on[s] + 2 * some), of = key, in = s, no = off[s];
            }
        }
        if (in < 0) break;
        if (getenv("B1U_IB_LID")) fprintf(stderr, "ib: key %d part %d is in front: %d border samples do not go with what lies behind\n", of + 1, in, no);
        g->pl[of][in] = OWN;
    }
    rc = 0;
done:
    free(off), free(on), free(under[0]), free(under[1]);
    return rc;
}

/* whether something that lies behind (z) and has the colour of part s shows beside what is in front round it, too: the wall between
 * two legs is there on their other side as well. mean: the parts' colours */
static int like_beside(const regions *R, const signed char *lab, const double *mean, int s, int z) {
    for (int k = R->at[s], last = -1; k < R->at[s + 1]; k++) {
        const int o = R->b[R->ix[k]].a == s ? R->b[R->ix[k]].b : R->b[R->ix[k]].a;
        if (o == last || lab[o] == z) continue;
        last = o;
        for (int i = R->at[o]; i < R->at[o + 1]; i++) {
            const int q = R->b[R->ix[i]].a == o ? R->b[R->ix[i]].b : R->b[R->ix[i]].a;
            int on = 0;
            if (q == s || lab[q] != z || !((R->of[q] == R->of[s] && R->of[s] < FEW) || paint_like(mean + 3 * q, mean + 3 * s))) continue;
            for (int j = R->at[q]; j < R->at[q + 1] && on < 3; j++) { /* (and is known to, by what is not the outline of something in front) */
                const border *b = &R->b[R->ix[j]];
                on += b->e[z] >= 0.5f && lab[b->a] == z && lab[b->b] == z;
            }
            if (on > 2) return 1;
        }
    }
    return 0;
}

/* A part next to something in front is of that, not of what lies behind (z), where the other key has no trace of it though it would be
 * in sight there: a finger nail, the skin between two fingers, a thumb whose lines were found nowhere. What tells is its colour: where the
 * other key has the same there, it is what lies behind seen past the thing in front (the wall between thumb and finger). And its outline
 * against what lies behind (that against what is in front is the outline of that): does the other key have it there? Where it is hidden
 * there and has next to no such outline, it is shut in by what is in front; a small part, that is: a bigger one only if it has no colour of
 * what lies behind there, either (the inside of a shoe's collar, a leg that comes in), and in sight it needs more that tells */
static int small_go(gap *g, const regions *R, int z) {
    int *at[2] = {NULL, NULL}, *cell[2] = {NULL, NULL}, rc = -1;
    double *mean[2] = {NULL, NULL};
    const double most = 4 * g->h * g->h / (g->pp[0].cs * g->pp[0].cs);
    for (int key = 0; key < 2; key++) { /* the parts' cells */
        const parts *pp = &g->pp[key];
        const size_t nc = (size_t)pp->w * pp->h;
        if (!(at[key] = calloc((size_t)pp->n + 2, sizeof(int)))) goto done;
        for (int s = 0; s < pp->n; s++) at[key][s + 2] = at[key][s + 1] + pp->size[s];
        if (!(cell[key] = malloc(sizeof(int) * (size_t)(at[key][pp->n + 1] + 1)))) goto done;
        for (size_t c = 0; c < nc; c++)
            if (pp->of[c] >= 0) cell[key][at[key][pp->of[c] + 1]++] = (int)c;
        if (!(mean[key] = calloc(3 * (size_t)pp->n + 3, sizeof(double)))) goto done;
        for (int s = 0; s < pp->n; s++) {
            int n = 0;
            for (int k = at[key][s]; k < at[key][s + 1]; k++) {
                float a[3];
                if (ground_at(&g->gr[key], P(pp->x0 + (cell[key][k] % pp->w + 0.5) * pp->cs, pp->y0 + (cell[key][k] / pp->w + 0.5) * pp->cs), a) != 1) continue;
                n++;
                for (int c = 0; c < 3; c++) mean[key][3 * s + c] += a[c];
            }
            for (int c = 0; c < 3 && n; c++) mean[key][3 * s + c] /= n;
        }
    }
    for (int round = 0, ch = 1; round < 6 && ch; round++) {
        ch = 0;
        for (int key = 0; key < 2; key++) {
            const regions *r = &R[key];
            const parts *pp = &g->pp[key], *op = &g->pp[!key];
            const signed char *there = g->pl[!key];
            const simil to = key ? sim_back(&g->ly.s[z]) : g->ly.s[z];
            const double m = sqrt(to.lr * to.lr + to.li * to.li);
            for (int s = 0; s < pp->n; s++) {
                const int big = pp->size[s] > most, every = big ? 7 : 1;
                int front = 0, n = 0, on = 0, all = 0, off = 0, gone;
                if (g->pl[key][s] != z || at[key][s] == at[key][s + 1]) continue;
                for (int k = r->at[s]; k < r->at[s + 1]; k++) {
                    const border *b = &r->b[r->ix[k]];
                    int q[2];
                    if (g->pl[key][b->a == s ? b->b : b->a] != z) {
                        front++;
                        continue;
                    }
                    part_sides(op, sim_apply(&to, b->p), prot(b->t, to.lr / m, to.li / m), 0, &q[0], &q[1]);
                    if ((q[0] >= 0 && there[q[0]] != z) || (q[1] >= 0 && there[q[1]] != z)) continue; /* (hidden) */
                    n++, on += b->e[z] >= 0.5f;
                }
                if (front < 3) continue;
                for (int k = at[key][s]; k < at[key][s + 1]; k += every) {
                    const pt p = P(pp->x0 + (cell[key][k] % pp->w + 0.5) * pp->cs, pp->y0 + (cell[key][k] / pp->w + 0.5) * pp->cs), q = sim_apply(&to, p);
                    const int o = part_at(op, q);
                    float a[3], b[3];
                    if (o < 0 || there[o] != z || ground_at(&g->gr[key], p, a) != 1 || ground_at(&g->gr[!key], q, b) != 1) continue;
                    const double c[3] = {a[0], a[1], a[2]}, d[3] = {b[0], b[1], b[2]};
                    all++, off += col_like(c, d, 3 * FEW_R) <= 0;
                }
                all *= every, off *= every;
                const int hid = 4 * all < pp->size[s], shut = n < 3;
                if (big) gone = (shut || 4 * on < n) && (hid ? !like_beside(r, g->pl[key], mean[key], s, z) : (shut || 2 * all > pp->size[s]) && 4 * off > 3 * all);
                else if (hid) gone = shut || 4 * on < n;
                else gone = 2 * off > all && (shut || 2 * on < n);
                if (gone) g->pl[key][s] = OWN, ch = 1;
                if (gone && getenv("B1U_IB_LID")) fprintf(stderr, "ib: key %d part %d (%d cells) is of what is in front beside it: %d border samples against that, %d of %d others there; of %d cells in sight there %d of another colour\n", key + 1, s, pp->size[s], front, on, n, all, off);
            }
        }
    }
    rc = 0;
done:
    free(at[0]), free(at[1]), free(cell[0]), free(cell[1]), free(mean[0]), free(mean[1]);
    return rc;
}

/* What is in front in one key is in front in the other. So a part that was taken to lie behind (z) is in front too where its outline is
 * paired with that of a part of the same colour that is, on the same side, for so many samples (some) and for twice as many as are paired with
 * one that lies behind, or stay with it themselves. How many there are; -1 when out of memory */
static int fronts_go(gap *g, const regions *R, int z, int some) {
    typedef struct {
        int s, o, still;
    } pairing;
    pairing *P2[2] = {NULL, NULL};
    int n[2] = {0, 0}, *num = NULL, rc = -1, all = 0;
    for (int key = 0; key < 2; key++) {
        const simil to = key ? sim_back(&g->ly.s[z]) : g->ly.s[z];
        int cap = 0;
        for (int si = 0; si < g->nst[key]; si++) cap += 2 * g->st[key][si].n;
        if (!(P2[key] = malloc(sizeof(pairing) * (size_t)(cap + 1)))) goto done;
        for (int si = 0; si < g->nst[key]; si++) {
            const strand *q = &g->st[key][si];
            for (int i = 0; i < q->n; i++) {
                pt w = track_way(q->p, q->n, q->closed, i), d, d0, d1, t = w;
                int in[2], on[2];
                if (!strand_goes(g, q, key, i, &d)) continue;
                if (i > 0 && i + 1 < q->n && strand_goes(g, q, key, i - 1, &d0) && strand_goes(g, q, key, i + 1, &d1)) {
                    pt v = psub(padd(q->p[i + 1], d1), padd(q->p[i - 1], d0));
                    if (pdot(v, v) > 0.25 * g->step * g->step) t = pmul(v, 1 / sqrt(pdot(v, v)));
                }
                part_sides(&g->pp[key], q->p[i], w, q->w[2 * i], &in[0], &in[1]);
                part_sides(&g->pp[!key], padd(q->p[i], d), t, q->w[2 * i], &on[0], &on[1]);
                if (in[0] == in[1]) continue;
                const int still = fabs(pcross(w, psub(psub(sim_apply(&to, q->p[i]), q->p[i]), d))) < 1.4 * g->step;
                for (int e = 0; e < 2; e++)
                    if (in[e] >= 0 && on[e] >= 0 && R[key].of[in[e]] == R[!key].of[on[e]] && R[key].of[in[e]] < FEW) P2[key][n[key]++] = (pairing){in[e], on[e], still};
            }
        }
    }
    if (!(num = malloc(sizeof(int) * 2 * (size_t)((g->pp[0].n > g->pp[1].n ? g->pp[0].n : g->pp[1].n) + 1)))) goto done;
    for (int round = 0, ch = 1; round < 6 && ch; round++) {
        ch = 0;
        for (int key = 0; key < 2; key++) {
            memset(num, 0, sizeof(int) * 2 * (size_t)(g->pp[key].n + 1));
            for (int k = 0; k < n[key]; k++) num[2 * P2[key][k].s + (g->pl[!key][P2[key][k].o] != z && !P2[key][k].still)]++;
            for (int s = 0; s < g->pp[key].n; s++) {
                if (g->pl[key][s] != z || num[2 * s + 1] < some || num[2 * s + 1] < 2 * num[2 * s]) continue;
                if (getenv("B1U_IB_LID")) fprintf(stderr, "ib: key %d part %d is in front, as in the other key: %d border samples paired with that, %d not\n", key + 1, s, num[2 * s + 1], num[2 * s]);
                g->pl[key][s] = OWN, ch = 1, all++;
            }
        }
    }
    rc = all;
done:
    free(P2[0]), free(P2[1]), free(num);
    return rc;
}

/* whether a line as wide as w at p, running t, has what lies behind on both sides. One at the frame's edge has nothing on the
 * other side */
static int sides_behind(const gap *g, int key, pt p, pt t, double w) {
    int a, b, z = g->back - 1;
    part_sides(&g->pp[key], p, t, w, &a, &b);
    return (a < 0 || g->pl[key][a] == z) && (b < 0 || g->pl[key][b] == z) && (a >= 0 || b >= 0);
}

/* a line's ink: its colour (as light and two hues, 0 to 255) and how wide it is; with how many samples both keys have */
typedef struct inklook {
    double c[3], w, n;
} inklook;

static void ink_of(const float *rgba, double w, double n, inklook *l) {
    double y = 0.299 * rgba[0] + 0.587 * rgba[1] + 0.114 * rgba[2];
    l->c[0] = 255 * y, l->c[1] = 255 * 0.5 * (rgba[2] - y), l->c[2] = 255 * 0.7 * (rgba[0] - y), l->w = w, l->n = n;
}

/* whether a line's ink is more like that of the lines both keys have on what lies behind (g->bl) than like that of the others they have:
 * a strand of hair stands out over the sky, and is no line of it */
static int ink_behind(const gap *g, const inklook *of, const inklook *l) {
    double like[2] = {0, 0}, all[2] = {0, 0};
    for (int j = 0; j < g->nline; j++) {
        const inklook *o = of + j;
        double x = l->c[0] - o->c[0], y = l->c[1] - o->c[1], z = l->c[2] - o->c[2];
        if (o->n <= 0) continue;
        all[g->bl[j]] += o->n;
        if (x * x + y * y + z * z < 30 * 30 && l->w < 1.5 * o->w && o->w < 1.5 * l->w) like[g->bl[j]] += o->n;
    }
    return like[1] * all[0] >= like[0] * all[1];
}

/* the lines on what lies behind: those with it on both sides, for the most part, that go with it, where both keys
 * have them; and those a single key has there, by their ink. of: what each line's ink is like */
static int lines_behind(gap *g, inklook *of) {
    const simil *T = &g->ly.s[g->back - 1];
    unsigned char *is = calloc((size_t)g->nline + 1, 1);
    if (!is) return -1;
    for (int k = 0; k < g->nline; k++) {
        const track *t = &g->tv.t[k];
        const b1u_svg_shape *sh = t->sa >= 0 ? &g->A->sh[t->sa] : &g->B->sh[t->sb];
        int n = 0, on = 0, go = 0, both = 0;
        double wide = 0;
        for (int key = 0; key < 2; key++)
            for (int i = 0; i < t->n; i++) {
                if (!sample_in(t, i, key)) continue;
                const pt *q = key ? t->pb : t->pa;
                pt w = track_way(q, t->n, t->closed, i);
                n++, on += sides_behind(g, key, q[i], w, t->wd ? t->wd[2 * i + key] : 0), wide += t->wd ? t->wd[2 * i + key] : 1;
                if (key && t->kind == TK_PAIR) both++, go += fabs(pcross(w, psub(sim_apply(T, t->pa[i]), t->pb[i]))) < 1.4 * g->step;
            }
        ink_of(sh->stroke ? sh->stroke_rgba : sh->fill_rgba, n ? wide / n : 1, both, &of[k]);
        is[k] = n && 4 * on >= 3 * n && 2 * go >= both;
        g->bl[k] = is[k] && both;
    }
    for (int k = 0; k < g->nline; k++) is[k] = is[k] && !g->bl[k] && ink_behind(g, of, &of[k]);
    for (int k = 0; k < g->nline; k++) g->bl[k] |= is[k];
    free(is);
    return 0;
}

/* What is drawn over something in front is in front too: an area runs on under the solids on it, and is filled over
 * its holes, so painted after what covers it there it would hide that. Of the key's regions that lie behind (z),
 * those that would be, clear of their rims (an area reaches a little way under the next) or for the most part, lie
 * behind no more; but a thin one only with nothing behind beside it (R): what shows of a door at the edge of an arm
 * before it, that is so narrow that the arm's colour reaches over it, is still the door's */
static int over_front(gap *g, int key, int z, const regions *R) {
    const drawing *d = key ? g->B : g->A;
    const ground *G = &g->gr[key];
    const int w = G->w, h = G->h, r = (int)ceil(2.5 * g->step / G->cs);
    signed char *lab = g->rl[key];
    size_t nc = (size_t)w * h;
    int *over = malloc(sizeof(int) * (nc + 1)), *num = malloc(sizeof(int) * 3 * (size_t)(d->nsh + 1)), rc = -1;
    if (!over || !num) goto done;
    for (int ch = 1; ch;) {
        ch = 0;
        memset(over, 0, sizeof(int) * nc), memset(num, 0, sizeof(int) * 3 * (size_t)(d->nsh + 1));
        for (int i = 0; i < g->nfills[key]; i++)
            if (lab[g->fills[key][i]->shape] != z && skins_grid(g, key, i, i + 1, 0, NULL, over, w, h, G->cs)) goto done;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                size_t c = (size_t)y * w + x;
                int s = G->m[c] - 1, deep = 1;
                if (s < 0 || lab[s] != z) continue;
                num[3 * s]++;
                if (!over[c]) continue;
                num[3 * s + 1]++;
                for (int k = 0; k < 8 && deep; k++) {
                    int a = x + (k % 4 ? k < 4 ? r : -r : 0), b = y + ((k + 2) % 4 ? k > 6 || k < 2 ? r : -r : 0);
                    deep = a < 0 || b < 0 || a >= w || b >= h || (G->m[(size_t)b * w + a] && lab[G->m[(size_t)b * w + a] - 1] == z);
                }
                num[3 * s + 2] += deep;
            }
        for (int s = 0; s < d->nsh; s++) {
            const int in = g->pp[key].in[s];
            if (lab[s] != z) continue;
            int most = 2 * num[3 * s + 1] > num[3 * s], all = 0, on = 0;
            for (int k = most && in >= 0 && g->pp[key].thin[in] ? R->at[in] : 0; most && in >= 0 && g->pp[key].thin[in] && k < R->at[in + 1]; k++) {
                const border *b = &R->b[R->ix[k]];
                int o = b->a == in ? b->b : b->a;
                if (o != in) all++, on += g->pl[key][o] == z;
            }
            if ((most && 5 * on <= all) || num[3 * s + 2] * G->cs * G->cs > 4 * g->step * g->step) lab[s] = OWN, ch = 1;
        }
    }
    if (!(g->over[key] = malloc(nc + 1))) goto done;
    for (size_t c = 0; c < nc; c++) g->over[key][c] = over[c] != 0;
    rc = 0;
done:
    free(over), free(num);
    return rc;
}

/* which of the moves much of the drawing shares lies behind, and what goes with it: the parts of the keys, their colours first of
 * their key's fills from now on, and the lines on it. ev: how near each move takes each edge of E */
static int regions_behind(gap *g, const edgepts *E, float *const *ev, double pal[FEW][3], int np) {
    regions R[2];
    const int nl = g->ly.n;
    double share[FEW + 3][JT_PANS + 1] = {{0}}, best = 0.35;
    int rc = -1;
    memset(R, 0, sizeof R);
    for (int key = 0; key < 2; key++) {
        g->pl[key] = malloc((size_t)g->pp[key].n + 1), g->rl[key] = malloc((size_t)(key ? g->B : g->A)->nsh + 1);
        if (!g->pl[key] || !g->rl[key] || regions_build(g, key, &E[key], ev[key], pal, np, &R[key])) goto done;
        for (int i = 0; i < R[key].n; i++) { /* what goes with what, on each colour */
            const border *b = &R[key].b[i];
            int f = R[key].of[b->a];
            double top = 0;
            if (b->is == AT_ALONE || f != R[key].of[b->b]) continue;
            for (int z = 0; z < nl; z++) share[f][z] += b->e[z], top = fmax(top, b->e[z]);
            if (b->is == AT_LINE) share[f][OWN] += 1 - top; /* (a colour's edge that the other key has nowhere near is most often the tracer's) */
        }
    }
    for (int f = 0; f < FEW + 3; f++) {
        double all = 0;
        for (int z = 0; z <= OWN; z++) all += share[f][z];
        for (int z = 0; z <= OWN; z++) share[f][z] = all > 0 ? share[f][z] / all : 0;
    }
    for (int key = 0; key < 2; key++)
        for (int s = 0; s < g->pp[key].n; s++) {
            int l = OWN;
            for (int z = nl - 1; z >= 0; z--)
                if (share[R[key].of[s]][z] >= share[R[key].of[s]][l]) l = z;
            g->pl[key][s] = (signed char)l;
        }
    for (int round = 0; round < 6; round++) {
        for (int key = 0; key < 2; key++) regions_label(&R[key], g->pp[key].n, nl, 8 * g->h * g->h / (2.25 * g->step * g->step), share, g->pl[!key], g->back, g->pl[key]);
        if (round != 2 && round != 5) continue;
        for (int z = 0; z < nl; z++) { /* what the borders of its regions do not go with, for the most part */
            int n = 0, on = 0;
            for (int key = 0; key < 2; key++)
                for (int i = 0; i < R[key].n; i++) {
                    const border *b = &R[key].b[i];
                    if (b->is != AT_LINE || (g->pl[key][b->a] == z) == (g->pl[key][b->b] == z)) continue;
                    n++, on += b->e[z] >= 0.5f;
                }
            if (round == 2 && n * g->step > g->A->diag && on <= best * n) best = (double)on / n, g->back = z + 1;
            if (getenv("B1U_IB_LID")) fprintf(stderr, "ib: move %d: %d of the %d border samples of its regions go with it%s\n", z, on, n, g->back == z + 1 ? ": behind" : "");
        }
        if (!g->back) break;
    }
    if (g->back) { /* the fills in their new order; the lines */
        const int z = g->back - 1;
        if (outlines_go(g, R, z, (int)ceil(2 * g->h / g->step)) || small_go(g, R, z)) goto done;
        for (int more = 1, round = 0; more && round < 4; round++)
            if ((more = fronts_go(g, R, z, (int)ceil(2 * g->h / g->step))) < 0 || (more && small_go(g, R, z))) goto done;
        for (int key = 0; key < 2; key++)
            for (int s = 0; s < (key ? g->B : g->A)->nsh; s++) g->rl[key][s] = g->pp[key].in[s] < 0 ? OWN : g->pl[key][g->pp[key].in[s]];
        if (!(g->bl = calloc((size_t)g->tv.n + 1, 1)) || over_front(g, 0, z, &R[0]) || over_front(g, 1, z, &R[1])) goto done;
        for (int key = 0; key < 2; key++) {
            skin **f = malloc(sizeof(skin *) * (size_t)(g->nfills[key] + 1));
            int n = 0;
            if (!f) goto done;
            for (int pass = 0; pass < 2; pass++) {
                for (int i = 0; i < g->nfills[key]; i++)
                    if ((g->rl[key][g->fills[key][i]->shape] == z) == !pass) f[n++] = g->fills[key][i];
                if (!pass) g->nback[key] = n;
            }
            memcpy(g->fills[key], f, sizeof(skin *) * (size_t)n), free(f);
            for (int i = 0; i < g->so.n[key]; i++)
                for (int r = 0; r < g->so.s[key][i].nr; r++) g->bl[g->so.s[key][i].rim + r] = g->rl[key][g->so.s[key][i].shape] == z;
        }
        if (!(g->ink = malloc(sizeof(inklook) * (size_t)(g->nline + 1))) || lines_behind(g, g->ink)) goto done;
    }
    rc = 0;
done:
    regions_free(&R[0]), regions_free(&R[1]);
    return rc;
}

/* What the edges of the colour areas go with. One on a line goes with the line. An edge between two colours
 * with no line on it goes with one of the moves much of the drawing shares, where the other key has an edge like
 * it there: as those within four line spacings of it along the outline are for, between where that leaves a line
 * and where it meets one, and as most of what is round it with its colours goes, edges and lines. What does not show,
 * under the edge of another area, goes as that one. What none of the moves explains rides (skin_place). */
static int skins_layers(gap *g) {
    enum { N = JT_PANS + 1 };
    edgepts E[2];
    layplane L = {NULL, 0, 0, g->ly.n, g->A->info.viewbox[0], g->A->info.viewbox[1], g->h};
    const int nl = g->ly.n, W = (int)ceil(4 * g->h / g->step);
    int rc = -1, most = 1, np = 0, *ix = NULL, *who = NULL, *o0 = NULL;
    double *cum = NULL, pal[FEW][3];
    float *evs[2] = {NULL, NULL}, *win = NULL, *col = NULL, *line = NULL;
    unsigned char *known = NULL;
    signed char *lab = NULL;
    memset(E, 0, sizeof E);
    for (int key = 0; key < 2; key++)
        for (int s = 0; s < g->nsk[key]; s++) {
            memset(g->sk[key][s].ly, -1, (size_t)g->sk[key][s].n + 1);
            most = g->sk[key][s].n > most ? g->sk[key][s].n : most;
        }
    if (!nl) return 0;
    L.w = (int)ceil(g->A->info.viewbox[2] / L.cs) + 1, L.hh = (int)ceil(g->A->info.viewbox[3] / L.cs) + 1;
    const size_t cells = (size_t)L.w * L.hh * (FEW + 1) * (size_t)(nl + 1);
    if (edgepts_build(g, 0, &E[0]) || edgepts_build(g, 1, &E[1]) || layers_fit(g, E)) goto done;
    {
        int n = 2 * (E[0].n + E[1].n);
        col = malloc(sizeof(float) * 3 * (size_t)(n + 1)), known = malloc((size_t)n + 1);
        if (!col || !known) goto done;
        memset(known, 1, (size_t)n + 1);
        memcpy(col, E[0].c, sizeof(float) * 6 * (size_t)E[0].n), memcpy(col + 6 * E[0].n, E[1].c, sizeof(float) * 6 * (size_t)E[1].n);
        if ((np = few_colours(col, known, n, pal)) < 0) goto done;
        for (int key = 0; key < 2; key++)
            for (int k = 0; k < 2 * E[key].n; k++) {
                int f = few_of(pal, np, E[key].c + 3 * k);
                E[key].few[k] = (unsigned char)(f < 0 ? FEW : f);
            }
    }
    L.h = malloc(sizeof(float) * (cells + 1)), line = malloc(sizeof(float) * (size_t)(L.w > L.hh ? L.w : L.hh));
    cum = malloc(sizeof(double) * (size_t)(most + 1) * N), ix = malloc(sizeof(int) * (size_t)(most + 1));
    if (!L.h || !line || !cum || !ix) goto done;
    for (int key = 0; key < 2; key++) {
        const edgepts *e = &E[key];
        simil to[JT_PANS];
        int tot = 0;
        float *ev = evs[key] = malloc(sizeof(float) * (size_t)(e->n + 1) * nl);
        free(win), free(lab), free(who), free(o0);
        win = calloc((size_t)(e->n + 1) * N, sizeof(float)), lab = malloc((size_t)e->n + 1);
        o0 = malloc(sizeof(int) * (size_t)(g->nsk[key] + 1));
        if (!ev || !win || !lab || !o0) goto done;
        for (int s = 0; s < g->nsk[key]; s++) o0[s] = tot, tot += g->sk[key][s].n;
        if (!(who = malloc(sizeof(int) * (size_t)(tot + 1)))) goto done;
        memset(who, -1, sizeof(int) * (size_t)(tot + 1));
        for (int z = 0; z < nl; z++) to[z] = key ? sim_back(&g->ly.s[z]) : g->ly.s[z];
        for (int k = 0; k < e->n; k++) {
            who[o0[e->z[k]] + e->i[k]] = k;
            for (int z = 0; z < nl; z++) {
                int j;
                double d = edge_off(&E[!key], e, k, &to[z], g->step, 2 * g->step, &j) / (2 * g->step);
                ev[k * nl + z] = (float)(1 - d * d);
            }
        }
        /* what the edges near each along its outline are for (win: each move's, and how many they are) */
        for (int s = 0; s < g->nsk[key]; s++) {
            const skin *z = &g->sk[key][s];
            for (int r = 0; r < z->nr; r++) {
                int a = z->r0[r], n = z->r0[r + 1] - a, i0 = 0;
                while (i0 < n && z->tk[a + i0] < 0) i0++;
                int ring = i0 == n;
                for (int i = ring ? 0 : 1; i < (ring ? 1 : n);) {
                    int m = 0;
                    if (!ring && z->tk[a + (i0 + i) % n] >= 0) {
                        i++;
                        continue;
                    }
                    while (m < n && (ring || z->tk[a + (i0 + i + m) % n] < 0)) ix[m] = who[o0[s] + a + (ring ? m : (i0 + i + m) % n)], m++;
                    i += m;
                    for (int c = 0; c < N; c++) cum[c] = 0;
                    for (int k = 0; k < m; k++)
                        for (int c = 0; c < N; c++) cum[(k + 1) * N + c] = cum[k * N + c] + (ix[k] < 0 ? 0 : c == JT_PANS ? 1 : c < nl ? ev[ix[k] * nl + c] : 0);
                    for (int k = 0; k < m; k++) {
                        int lo = k - W, hi = k + W + 1;
                        if (ix[k] < 0) continue;
                        if (ring && hi - lo > m) lo = 0, hi = m;
                        for (int c = 0; c < N; c++) {
                            double v = 0;
                            for (int w = ring ? -1 : 0; w <= (ring ? 1 : 0); w++) { /* (a ring's go round it) */
                                int x0 = lo - w * m > 0 ? lo - w * m : 0, x1 = hi - w * m < m ? hi - w * m : m;
                                if (x1 > x0) v += cum[x1 * N + c] - cum[x0 * N + c];
                            }
                            win[ix[k] * N + c] = (float)v;
                        }
                    }
                }
            }
        }
        for (int round = 0; round < 3; round++) {
            memset(L.h, 0, sizeof(float) * cells);
            for (int k = 0; k < e->n; k++) {
                float *q = plane_at(&L, e->p[k]), top = 0;
                for (int f = 0; f < 2; f++) {
                    float *h = q + e->few[2 * k + f] * (nl + 1);
                    if (round) {
                        h[lab[k] < 0 ? nl : lab[k]] += 1;
                        continue;
                    }
                    for (int z = 0; z < nl; z++) h[z] += ev[k * nl + z], top = fmaxf(top, ev[k * nl + z]);
                    h[nl] += 0.5f * (1 - top);
                }
            }
            for (int k = 0; k < g->nline; k++) { /* the lines both keys have, on one colour */
                const track *t = &g->tv.t[k];
                if (t->kind != TK_PAIR || t->rim) continue;
                for (int i = 0; i < t->n; i++) {
                    int a = i ? i - 1 : i, b = i + 1 < t->n ? i + 1 : i;
                    if (key && t->sk && t->sk[i] < 0) continue;
                    pt d = pnorm(psub(t->pb[b], t->pb[a])), o = key ? d : pnorm(psub(t->pa[b], t->pa[a]));
                    unsigned char kn[2];
                    float c[6], top = 0;
                    int sh = key ? t->sk ? t->sk[i] : t->sb : t->sa;
                    ground_sides(&g->gr[key], sh, key ? t->pb[i] : t->pa[i], o, c, kn);
                    if (kn[0] != 1 || kn[1] != 1) continue;
                    int f = few_of(pal, np, c), f2 = few_of(pal, np, c + 3);
                    if (f != f2) continue;
                    float *h = plane_at(&L, key ? t->pb[i] : t->pa[i]) + (f < 0 ? FEW : f) * (nl + 1);
                    for (int z = 0; z < nl; z++) {
                        double ac = pcross(d, psub(sim_apply(&g->ly.s[z], t->pa[i]), t->pb[i])) / (2 * g->step);
                        float v = ac * ac < 1 ? (float)(1 - ac * ac) : 0;
                        h[z] += 2 * v, top = fmaxf(top, v);
                    }
                    h[nl] += 2 * (1 - top);
                }
            }
            plane_blur(&L, line);
            for (int k = 0; k < e->n; k++) {
                const float *q = plane_at(&L, e->p[k]), *w = win + k * N;
                double sum = 0, v[N], sure = w[JT_PANS] / (w[JT_PANS] + 6.0), bs = 0;
                for (int c = 0; c <= nl; c++) sum += v[c] = q[e->few[2 * k] * (nl + 1) + c] + q[e->few[2 * k + 1] * (nl + 1) + c];
                lab[k] = -1;
                if (w[JT_PANS] <= 0) continue;
                for (int c = nl; c >= 0; c--) {
                    double sc = sure * (c == nl ? 0.35 : w[c] / w[JT_PANS]) + (1 - 0.5 * sure) * (sum > 0 ? v[c] / sum : 0);
                    if (sc >= bs) bs = sc, lab[k] = (signed char)(c == nl ? -1 : c);
                }
            }
        }
        for (int k = 0; k < e->n; k++) g->sk[key][e->z[k]].ly[e->i[k]] = lab[k];
        int num[JT_PANS + 2] = {0};
        for (int s = 0; s < g->nsk[key]; s++) {
            skin *z = &g->sk[key][s];
            for (int i = 0; i < z->n; i++) {
                if (z->tk[i] >= 0) z->ly[i] = -1;
                else if (who[o0[s] + i] < 0) { /* as the nearest edge that shows, within three sample spacings */
                    int j = e->n ? grid_nn(&e->g, e->p, NULL, NULL, 0, z->p[i], P(0, 0), 3 * g->step, 0) : -1;
                    if (j >= 0) z->ly[i] = lab[j];
                }
                num[z->tk[i] >= 0 ? JT_PANS + 1 : z->ly[i] < 0 ? JT_PANS : z->ly[i]]++;
            }
        }
        if (getenv("B1U_IB_LID"))
            fprintf(stderr, "ib: key %d's area edges: %d on lines, %d %d %d with a shared move, %d ride\n", key + 1, num[JT_PANS + 1], num[0], num[1], num[2], num[JT_PANS]);
    }
    rc = regions_behind(g, E, evs, pal, np);
done:
    edgepts_free(&E[0]), edgepts_free(&E[1]);
    free(cum), free(ix), free(who), free(o0), free(evs[0]), free(evs[1]), free(win), free(col), free(line), free(known), free(lab), free(L.h);
    return rc;
}

/* where a colour area is in the drawing at hand (rails_place): its points into q, and how it lies as a
 * whole. A point on a line is where the line has it, one that goes with a move much of the drawing shares
 * where that takes it; the others ride on the lines round their own part (skin_even) */
static void skin_place(gap *g, skin *z, int key, pt *q, pt *miss, unsigned char *on) {
    const motion *H = &g->held[key];
    for (int i = 0; i < z->n; i++) {
        const rail *r = z->tk[i] >= 0 ? &g->rails[key][z->tk[i]] : NULL;
        const pt *at = r ? rail_at(g, key, r) : NULL;
        int line = at && (z->ly[i] < 0 || rail_behind(g, key, r, z->tj[i]));
        q[i] = ride(H, z->anc + (size_t)i * IB_K, z->aw + (size_t)i * IB_K, H->va, z->p[i], H->x);
        on[i] = line || z->ly[i] >= 0;
        if (!on[i]) continue;
        pt o = line ? skin_on(g, z, i, r, at) : sim_apply(&g->ly.at[key][z->ly[i]], z->p[i]);
        miss[i] = psub(o, q[i]), q[i] = o;
    }
    skin_even(g, z, q, miss, on);
    z->sim = procrustes(z->p, q, NULL, z->n, 0.5, 2);
}

/* where a solid's outline is in the drawing at u: each point both keys have where each key's motion
 * round it carries it, the nearer the key the more; one that one key alone has rides (skin_even) */
static void solid_place(gap *g, skin *z, int key, double u, pt *q) {
    const motion *M = &g->M;
    const pt *ref = key ? M->vb : M->va, *oref = key ? M->va : M->vb;
    double w = key ? 1 - u : u;
    if (g->bl && g->bl[z->rim]) { /* what lies behind goes as one */
        z->sim = g->ly.at[key][g->back - 1];
        for (int i = 0; i < z->n; i++) q[i] = sim_apply(&z->sim, z->p[i]);
        return;
    }
    for (int i = 0; i < z->n; i++) {
        q[i] = ride(M, z->anc + (size_t)i * IB_K, z->aw + (size_t)i * IB_K, ref, z->p[i], M->x);
        g->ron[i] = z->f[i] > 0;
        if (!z->f[i]) continue;
        pt o = plerp(q[i], ride(M, z->oan + (size_t)i * IB_K, z->oaw + (size_t)i * IB_K, oref, z->o[i], M->x), w);
        g->rmiss[i] = psub(o, q[i]), q[i] = o;
    }
    skin_even(g, z, q, g->rmiss, g->ron);
    z->sim = procrustes(z->p, q, NULL, z->n, 0.5, 2);
}

/* the solids of both keys tied to the motion, and their outlines put among the lines, for lines and
 * colours to keep to: each key's as it has them (where they are in a drawing: rims_place) */
static int rims_build(gap *g) {
    const motion *M = &g->M;
    int most = 0;
    for (int key = 0; key < 2; key++) {
        const pt *ref = key ? M->vb : M->va, *oref = key ? M->va : M->vb;
        grid gv, go;
        memset(&gv, 0, sizeof gv), memset(&go, 0, sizeof go);
        int bad = M->nv > 0 && (grid_build(&gv, ref, M->nv, g->h) || grid_build(&go, oref, M->nv, g->h));
        for (int i = 0; i < g->so.n[key] && !bad; i++) {
            skin *z = &g->so.s[key][i];
            size_t n = (size_t)(z->n + 1) * IB_K;
            z->anc = calloc(n, sizeof(int)), z->oan = calloc(n, sizeof(int)), z->aw = calloc(n, sizeof(double)), z->oaw = calloc(n, sizeof(double));
            bad = !z->anc || !z->oan || !z->aw || !z->oaw;
            for (int j = 0; j < z->n && M->nv > 0 && !bad; j++) {
                near_anchors(&gv, ref, z->p[j], g->h * g->h, z->anc + (size_t)j * IB_K, z->aw + (size_t)j * IB_K);
                if (z->f[j]) near_anchors(&go, oref, z->o[j], g->h * g->h, z->oan + (size_t)j * IB_K, z->oaw + (size_t)j * IB_K);
            }
            if (z->n > most) most = z->n;
            z->rim = g->tv.n;
            for (int r = 0; r < z->nr && !bad; r++) {
                int a = z->r0[r], m = z->r0[r + 1] - a;
                track *t = tv_add(&g->tv);
                if ((bad = !t || track_alloc(t, m))) break;
                t->rim = t->closed = 1, t->kind = key ? TK_APPEAR : TK_VANISH;
                if (key) t->sb = z->shape;
                else t->sa = z->shape;
                memcpy(t->pa, z->p + a, sizeof(pt) * (size_t)m), memcpy(t->pb, z->p + a, sizeof(pt) * (size_t)m);
            }
        }
        grid_free(&gv), grid_free(&go);
        if (bad) return -1;
    }
    g->rmiss = malloc(sizeof(pt) * (size_t)(most + 1)), g->ron = malloc((size_t)most + 1);
    return g->rmiss && g->ron ? 0 : -1;
}

/* where the solids' outlines are in the drawing at u */
static void rims_place(gap *g, double u) {
    for (int key = 0; key < 2; key++)
        for (int i = 0; i < g->so.n[key]; i++) {
            skin *z = &g->so.s[key][i];
            if (!z->nr) continue;
            solid_place(g, z, key, u, g->pos + g->pos0[z->rim]);
            for (int r = 0; r < z->nr; r++) g->drawn[z->rim + r] = 1, g->lo[z->rim + r] = 0, g->hi[z->rim + r] = z->r0[r + 1] - z->r0[r] - 1;
        }
}

/* a fill's colour at q (where the fill is as in its key) */
static void fill_at(const b1u_svg_shape *s, pt q, double *c) {
    for (int k = 0; k < 4; k++) c[k] = s->fill_rgba[k];
    if (!s->nstop) return;
    double dx = s->grad[2] - s->grad[0], dy = s->grad[3] - s->grad[1], l2 = dx * dx + dy * dy;
    double t = l2 > 0 ? ((q.x - s->grad[0]) * dx + (q.y - s->grad[1]) * dy) / l2 : 0;
    int j = 0;
    while (j < s->nstop && s->stop[j][0] < t) j++;
    const float *a = s->stop[j > 0 ? j - 1 : 0], *b = s->stop[j < s->nstop ? j : s->nstop - 1];
    double f = b[0] > a[0] ? clampd((t - a[0]) / (b[0] - a[0]), 0, 1) : 0;
    for (int k = 0; k < 4; k++) c[k] = a[1 + k] + (b[1 + k] - a[1 + k]) * f;
}

/* a key's skins, i0 to i1 (areas: its colour areas alone) put over a grid of cells: per cell the last over it, 1 on.
 * at: their points (NULL: as in the key) */
static int skins_grid(const gap *g, int key, int i0, int i1, int areas, pt *const *at, int *cell, int w, int h, double cs) {
    const drawing *d = key ? g->B : g->A;
    pt **ring = NULL;
    int *rn = NULL, cap = 0, rc = -1;
    for (int i = i0; i < i1; i++) {
        const skin *z = g->fills[key][i];
        if (areas && z->f) continue;
        if (z->nr > cap) {
            cap = z->nr;
            pt **r2 = realloc(ring, sizeof(pt *) * (size_t)cap);
            if (r2) ring = r2;
            int *n2 = realloc(rn, sizeof(int) * (size_t)cap);
            if (n2) rn = n2;
            if (!r2 || !n2) goto done;
        }
        for (int r = 0; r < z->nr; r++) ring[r] = (at ? at[i] : z->p) + z->r0[r], rn[r] = z->r0[r + 1] - z->r0[r];
        if (z->nr && fill_shape(cell, w, h, d->info.viewbox[0], d->info.viewbox[1], cs, ring, rn, z->nr, !z->f && d->sh[z->shape].evenodd, i + 1)) goto done;
    }
    rc = 0;
done:
    free(ring), free(rn);
    return rc;
}

/* what each skin's colour changes by between the keys: carried to the other key, the mean difference
 * from what is there, over the cells where the two are near enough alike to be one thing; none where
 * they are not over most of it */
static int skins_colour(gap *g, int arcs) {
    const float *vb = g->A->info.viewbox;
    double cs = g->step;
    while ((double)vb[2] * vb[3] > 1e6 * cs * cs) cs *= 2;
    int w = (int)ceil(vb[2] / cs), h = (int)ceil(vb[3] / cs), rc = -1;
    size_t nc = (size_t)w * h;
    int *own = malloc(sizeof(int) * nc), *oth = malloc(sizeof(int) * nc);
    for (int key = 0; own && oth && key < 2; key++) {
        int ns = g->nfills[key], tot = 0;
        const drawing *d = key ? g->B : g->A, *e = key ? g->A : g->B;
        for (int i = 0; i < ns; i++) tot += g->fills[key][i]->n;
        pt *q = malloc(sizeof(pt) * (size_t)(tot + 1)), **at = malloc(sizeof(pt *) * (size_t)(ns + 1));
        double *acc = calloc(5 * (size_t)(ns + 1), sizeof(double)); /* the sum of its differences, their cells, and all its cells */
        int bad = !q || !at || !acc || lines_place(g, key ? 0 : 1, key, arcs, P(0, 0)) || strands_at(g, key, key ? 0 : 1, 1);
        for (int i = 0, o = 0; i < ns && !bad; i++) {
            skin *z = g->fills[key][i];
            at[i] = z->f ? g->pos + g->pos0[z->rim] : q + o;
            if (!z->f) skin_place(g, z, key, at[i], g->skq, g->vis), o += z->n;
        }
        memset(own, 0, sizeof(int) * nc), memset(oth, 0, sizeof(int) * nc);
        bad = bad || skins_grid(g, key, 0, ns, 0, at, own, w, h, cs) || skins_grid(g, !key, 0, g->nfills[!key], 0, NULL, oth, w, h, cs);
        for (size_t c = 0; c < nc && !bad; c++) {
            if (!own[c]) continue;
            skin *z = g->fills[key][own[c] - 1];
            double *a = acc + 5 * (own[c] - 1), x[4], y[4], n2 = z->sim.lr * z->sim.lr + z->sim.li * z->sim.li, most = 0;
            pt p = P(vb[0] + (c % (size_t)w + 0.5) * cs, vb[1] + (c / (size_t)w + 0.5) * cs), v = P(p.x - z->sim.tx, p.y - z->sim.ty);
            fill_at(&d->sh[z->shape], P((z->sim.lr * v.x + z->sim.li * v.y) / n2, (z->sim.lr * v.y - z->sim.li * v.x) / n2), x);
            a[4]++;
            if (oth[c]) fill_at(&e->sh[g->fills[!key][oth[c] - 1]->shape], p, y);
            else if (e->bg >= 0) fill_at(&e->sh[e->bg], p, y);
            else continue;
            for (int k = 0; k < 3; k++) most = fmax(most, fabs(y[k] - x[k]));
            if (most > 0.12) continue;
            for (int k = 0; k < 3; k++) a[k] += y[k] - x[k];
            a[3]++;
        }
        for (int i = 0; i < ns && !bad; i++)
            for (int k = 0; k < 3; k++) g->fills[key][i]->dc[k] = acc[5 * i + 3] > 0.5 * acc[5 * i + 4] ? acc[5 * i + k] / acc[5 * i + 3] : 0;
        free(q), free(at), free(acc);
        if (bad) goto done;
    }
    rc = own && oth ? 0 : -1;
done:
    free(own), free(oth);
    return rc;
}

/* ---- a key's lines as it draws them */

/* A drawing of a move between keys in ink has the lines of the key whose half of it that is, as that key draws them:
 * where they start and end, how they swell and what colour they are. The tracks carry them, each point as the place of the track
 * goes that was taken for it; so what joins two lines or parts one between the keys, and the two keys' looks, do not mix, and
 * a move ends on its key. */

/* the shape of a key that a track's sample is on there, or -1 */
static int sample_shape(const track *t, int i, int key) { return !key ? t->sa : !t->sk ? t->sb : t->sk[i] < 0 ? -1 : t->sk[i]; }

/* a strand's points not tied to a track yet, tied to track k: each to the nearest point of it on the m segments from sample
 * seg[1], seg[3].. (seg NULL: all it has in the key), where that is within two sample spacings, and along it on
 * from where the point before is. Returns how many */
static int strand_tie(const gap *g, strand *z, int key, int k, const int *seg, int m) {
    const track *t = &g->tv.t[k];
    const pt *q = key ? t->pb : t->pa;
    int lo = 0, hi = t->n - 1, last = -1, tied = 0;
    if (key && t->kind == TK_PAIR && !t->closed) lo = t->h0, hi = t->t0;
    if (!seg) m = hi - lo + (t->closed != 0);
    for (int i = 0; i < z->n; i++) {
        double best = 1e300, bu = 0;
        int bj = -1;
        if (z->tk[i] >= 0) continue;
        for (int j = 0; j < m; j++) {
            int a = seg ? seg[2 * j + 1] : lo + j, a1 = (a + 1) % t->n;
            if (key && t->sk && (t->sk[a] < 0 || t->sk[a1] < 0)) continue;
            pt e = psub(q[a1], q[a]);
            double l2 = pdot(e, e), u = l2 > 0 ? clampd(pdot(psub(z->p[i], q[a]), e) / l2, 0, 1) : 0, dd = pd2(z->p[i], plerp(q[a], q[a1], u)) / (g->step * g->step);
            if (dd > 4) continue;
            if (last >= 0) dd += 0.02 * fmin(abs(a - last), 50);
            if (dd < best) best = dd, bj = a, bu = u;
        }
        if (bj < 0) continue;
        pt c = along_dir(q, t->n, t->closed, lo, hi, bj, bu, jspan(g)), v = psub(z->p[i], plerp(q[bj], q[(bj + 1) % t->n], bu));
        z->tk[i] = k, z->tj[i] = last = bj, z->tu[i] = bu, z->ta[i] = pdot(v, c), z->tn[i] = pcross(c, v), tied++;
    }
    return tied;
}

/* A strand's points tied to the tracks: to those said to be on its shape (seg: track, sample, of nseg segments, those of a track
 * together), the one that has most of it first; then to those that run along it none the less (a track says one shape for
 * several that look alike): L the lines' samples, dir the ways they run. One with none is held by the line nearest its middle */
static int strand_bind(const gap *g, strand *z, int key, const int *seg, int nseg, const linepts *L, const pt *dir, int *votes) {
    int *run = malloc(sizeof(int) * 2 * (size_t)(nseg + 1)), nr = 0, left = z->n;
    if (!run) return -1;
    for (int i = 0; i < nseg; i++)
        if (!i || seg[2 * i] != seg[2 * i - 2]) run[2 * nr] = i, run[2 * nr++ + 1] = 1;
        else run[2 * nr - 1]++;
    for (int i = 0; i < z->n; i++) z->tk[i] = -1;
    while (nr && left > 0) {
        int b = 0;
        for (int r = 1; r < nr; r++)
            if (run[2 * r + 1] > run[2 * b + 1]) b = r;
        if (!run[2 * b + 1]) break;
        left -= strand_tie(g, z, key, seg[2 * run[2 * b]], seg + 2 * run[2 * b], run[2 * b + 1]);
        run[2 * b + 1] = 0;
    }
    free(run);
    for (int round = 0; round < 32 && left > 0 && L->n; round++) {
        int b = -1, got;
        for (int pass = 0; pass < 2; pass++)
            for (int i = 0; i < z->n; i++) {
                if (z->tk[i] >= 0) continue;
                int n = grid_nn(&L->g, L->p, dir, NULL, 0, z->p[i], track_way(z->p, z->n, z->closed, i), 1.5 * g->step, 0.7);
                if (n < 0) continue;
                if (pass) votes[L->k[n]] = 0;
                else if (++votes[L->k[n]] && (b < 0 || votes[L->k[n]] > votes[b] || (votes[L->k[n]] == votes[b] && L->k[n] < b))) b = L->k[n];
            }
        if (b < 0 || !(got = strand_tie(g, z, key, b, NULL, 0))) break;
        left -= got;
    }
    if (left == z->n && L->n) {
        int n = grid_nn(&L->g, L->p, NULL, NULL, 0, z->p[z->n / 2], P(0, 0), g->A->diag, 0);
        const track *t = n < 0 ? NULL : &g->tv.t[L->k[n]];
        if (!t || t->n < 2) return 0;
        const pt *q = key ? t->pb : t->pa;
        int j = L->i[n] < t->n - 1 ? L->i[n] : L->i[n] - 1, lo = 0, hi = t->n - 1;
        if (key && t->kind == TK_PAIR && !t->closed) lo = t->h0, hi = t->t0;
        pt c = along_dir(q, t->n, t->closed, lo, hi, j, 0, jspan(g));
        for (int i = 0; i < z->n; i++) {
            pt v = psub(z->p[i], q[j]);
            z->tk[i] = L->k[n], z->tj[i] = j, z->tu[i] = 0, z->ta[i] = pdot(v, c), z->tn[i] = pcross(c, v);
        }
    }
    return 0;
}

/* A line shows all along in its key: where what is in front would cover one that goes with what lies behind, painted
 * after it, the line is drawn over that. Not for the little by its ends that may run in under a figure's outline */
static int strand_up(const gap *g, strand *z, int key) {
    const ground *G = &g->gr[key];
    const int n = z->n, few = 6;
    int any = 0;
    if (!(z->up = malloc((size_t)n + 1))) return -1;
    for (int i = 0; i < n; i++) {
        pt t = track_way(z->p, n, z->closed, i);
        z->up[i] = 0;
        for (int k = -1; k <= 1; k++) {
            pt q = padd(z->p[i], pmul(P(-t.y, t.x), 0.35 * k * z->w[2 * i]));
            double x = floor((q.x - G->x0) / G->cs), y = floor((q.y - G->y0) / G->cs);
            if (x >= 0 && y >= 0 && x < G->w && y < G->h) z->up[i] |= g->over[key][(size_t)y * G->w + (size_t)x];
        }
    }
    for (int on = 0; on < 2; on++)
        for (int i = 0; i < n;) {
            int e = i, end = i == 0;
            while (e < n && z->up[e] == z->up[i]) e++;
            end = !z->closed && (end || e == n);
            if (z->up[i] == on && e - i < few && end == on) memset(z->up + i, !on, (size_t)(e - i));
            i = e;
        }
    for (int i = 0; i < n; i++) any |= z->up[i];
    if (!any) free(z->up), z->up = NULL;
    return 0;
}

static int strands_build(gap *g, int key) {
    const drawing *d = key ? g->B : g->A, *e = key ? g->A : g->B;
    int *at = calloc((size_t)d->nsh + 2, sizeof(int)), *votes = calloc((size_t)g->tv.n + 1, sizeof(int)), *seg = NULL, rc = -1;
    pt *dir = NULL;
    linepts L;
    if (linepts_build(g, key, &L) || !at || !votes || !(g->st[key] = calloc((size_t)d->nsh + 1, sizeof(strand))) || !(dir = malloc(sizeof(pt) * (size_t)(L.n + 1)))) goto done;
    for (int i = 0; i < L.n; i++) dir[i] = track_way(key ? g->tv.t[L.k[i]].pb : g->tv.t[L.k[i]].pa, g->tv.t[L.k[i]].n, g->tv.t[L.k[i]].closed, L.i[i]);
    for (int pass = 0; pass < 2; pass++) { /* the tracks' segments on each shape */
        for (int k = 0; k < g->nline; k++) {
            const track *t = &g->tv.t[k];
            int lo, hi;
            double w;
            if (!t->wd || !line_in_key(g, t, key, &lo, &hi, &w)) continue;
            for (int i = lo; i < hi + (t->closed != 0); i++) {
                int s = sample_shape(t, i, key);
                if (s < 0 || s != sample_shape(t, (i + 1) % t->n, key)) continue;
                if (pass) seg[2 * at[s + 1]] = k, seg[2 * at[s + 1]++ + 1] = i;
                else at[s + 2]++;
            }
        }
        if (pass) break;
        for (int s = 0; s < d->nsh; s++) at[s + 2] += at[s + 1];
        if (!(seg = malloc(sizeof(int) * 2 * (size_t)(at[d->nsh + 1] + 1)))) goto done;
    }
    for (int s = 0; s < d->nsh; s++) {
        const b1u_svg_shape *sh = &d->sh[s];
        if (d->kind[s] != K_LINE || d->sp0[s + 1] <= d->sp0[s]) continue;
        const subp *l = &d->sp[d->sp0[s]];
        strand *z = &g->st[key][g->nst[key]];
        int c = l->closed, n = (int)ceil(l->len / g->step) + !c, j = 0;
        if (n < (c ? 3 : 2)) n = c ? 3 : 2;
        size_t N = (size_t)n + 1;
        g->nst[key]++, z->shape = s, z->n = n, z->closed = c;
        z->p = malloc(sizeof(pt) * N), z->w = malloc(sizeof(double) * 2 * N), z->tk = malloc(sizeof(int) * N), z->tj = malloc(sizeof(int) * N);
        z->tu = malloc(sizeof(double) * N), z->ta = malloc(sizeof(double) * N), z->tn = malloc(sizeof(double) * N), z->how = calloc(N, 1);
        if (!z->p || !z->w || !z->tk || !z->tj || !z->tu || !z->ta || !z->tn || !z->how) goto done;
        double a = 0;
        for (int i = 0; i < n; i++) { /* evenly along it */
            double want = l->len * i / (c ? n : n - 1), sl = plen(psub(l->p[j + 1], l->p[j])), f = l->len > 0 ? want / l->len * (sh->nwidth - 1) : 0;
            while (j < l->n - 2 && a + sl < want) a += sl, j++, sl = plen(psub(l->p[j + 1], l->p[j]));
            z->p[i] = plerp(l->p[j], l->p[j + 1], sl > 0 ? clampd((want - a) / sl, 0, 1) : 0);
            int y = (int)f;
            if (y > sh->nwidth - 2) y = sh->nwidth - 2;
            z->w[2 * i] = y < 0 ? sh->width[0] : sh->width[y] + (sh->width[y + 1] - sh->width[y]) * (f - y);
        }
        if (strand_bind(g, z, key, seg + 2 * at[s], at[s + 1] - at[s], &L, dir, votes)) goto done;
        /* the other key's widths and colour where both have it */
        for (int k = 0; k < 4; k++) z->oc[k] = 0;
        for (int i = 0; i < n; i++) {
            const track *t = z->tk[i] >= 0 ? &g->tv.t[z->tk[i]] : NULL;
            z->w[2 * i + 1] = z->w[2 * i];
            if (!t) continue;
            if (t->kind != TK_PAIR) continue;
            int j1 = (z->tj[i] + 1) % t->n, o = sample_shape(t, z->tj[i], !key);
            z->w[2 * i + 1] = t->wd[2 * z->tj[i] + !key] + (t->wd[2 * j1 + !key] - t->wd[2 * z->tj[i] + !key]) * z->tu[i];
            for (int k = 0; k < 4 && o >= 0; k++) z->oc[k] += e->sh[o].stroke_rgba[k] - sh->stroke_rgba[k];
        }
        for (int k = 0; k < 4; k++) z->oc[k] = sh->stroke_rgba[k] + z->oc[k] / n;
    }
    rc = 0;
done:
    free(at), free(seg), free(votes), free(dir), linepts_free(&L);
    return rc;
}

/* whether something in front is at q in a key, or on either side of a line there that runs t */
static int under_front(const gap *g, int key, pt q, pt t) {
    int s[2];
    part_sides(&g->pp[key], q, t, 0, &s[0], &s[1]);
    return (s[0] >= 0 && g->pl[key][s[0]] != g->back - 1) || (s[1] >= 0 && g->pl[key][s[1]] != g->back - 1);
}

/* A line behind that is hidden in the other key by something in front (an arm, before the edge of a door) has none there, though it
 * was paired with the edge of what hides it: those points go as what lies behind does, and no track carries them. So do the few
 * between two such stretches (where the two edges cross), and what the key alone has next to them, or next to points that go as
 * what lies behind does */
static int strand_hidden(const gap *g, strand *z, int key) {
    enum { NONE, AWAY, THERE, ALONE, HID };
    const simil *T = &g->ly.s[g->back - 1], back = sim_back(T), *to = key ? &back : T;
    const double x = sqrt(to->lr * to->lr + to->li * to->li);
    const int n = z->n, some = (int)(2 * g->h / g->step);
    unsigned char *is = calloc((size_t)n + 1, 1);
    int any = 0;
    if (!is) return -1;
    for (int i = 0; i < n; i++) {
        pt v, q = sim_apply(to, z->p[i]), w = track_way(z->p, n, z->closed, i);
        if (z->how[i] != GO_BEHIND || z->tk[i] < 0) continue;
        w = prot(w, to->lr / x, to->li / x);
        if (!strand_goes(g, z, key, i, &v)) {
            is[i] = ALONE;
            continue;
        }
        is[i] = pd2(psub(q, z->p[i]), v) <= 9 * g->step * g->step ? THERE : AWAY;
        if (is[i] == AWAY && under_front(g, !key, q, w) && under_front(g, !key, padd(z->p[i], v), w)) is[i] = HID, any = 1;
    }
    for (int i = 0, e; i < n && any; i = e) { /* the few between two */
        for (e = i + 1; e < n && is[e] == is[i]; e++) {}
        if (is[i] == THERE && i > 0 && e < n && e - i < some && is[i - 1] == HID && is[e] == HID) memset(is + i, HID, (size_t)(e - i));
    }
    for (int i = 0, e; i < n; i = e) { /* (a line that comes round: its first and last run are taken each for itself) */
        for (e = i + 1; e < n && is[e] == is[i]; e++) {}
        if (is[i] != ALONE) continue;
        int a = i > 0 ? is[i - 1] : z->closed && e < n ? is[n - 1] : NONE, b = e < n ? is[e] : z->closed && i > 0 ? is[0] : NONE;
        if ((a == HID || a == THERE || a == NONE) && (b == HID || b == THERE || b == NONE)) memset(is + i, HID, (size_t)(e - i));
    }
    for (int i = 0; i < n; i++)
        if (is[i] == HID) z->tk[i] = -1, z->w[2 * i + 1] = z->w[2 * i];
    free(is);
    return 0;
}

/* A line on what lies behind can go its own way there: a fold in a cloth that a knee pushes up, a strand of hair before the sky. Those
 * stretches with that on both sides lie with it, under what is in front, and what of the line the key alone has goes on with
 * the rest of it. Returns whether there are any */
static int strand_own(const gap *g, strand *z, int key) {
    const int n = z->n, few = 3;
    int on = 0;
    pt v;
    for (int i = 0; i < n; i++)
        if (z->how[i] == GO_TRACK && sides_behind(g, key, z->p[i], track_way(z->p, n, z->closed, i), z->w[2 * i])) z->how[i] = GO_OWN, on += strand_goes(g, z, key, i, &v);
    for (int i = 0, e; i < n; i = e) { /* (not a few points) */
        for (e = i + 1; e < n && z->how[e] == z->how[i]; e++) {}
        if (z->how[i] == GO_OWN && (on < few || e - i < few)) memset(z->how + i, GO_TRACK, (size_t)(e - i));
    }
    on = 0;
    for (int i = 0; i < n; i++) {
        if (z->how[i] != GO_OWN) continue;
        on = 1;
        if (!strand_goes(g, z, key, i, &v)) z->tk[i] = -1, z->w[2 * i + 1] = z->w[2 * i];
    }
    return on;
}

/* which points of a key's lines are on what lies behind: all those of a line whose tracks are, for the most part, and of one that
 * lies there in its key and has the ink for it, whatever it was taken for in the other. And of the others, those stretches
 * with what lies behind on both sides that go with it (a line is drawn from the edge of an arm on down the edge of the door
 * behind it), or that are the edge of one thing there against another: where something in front is there in the other key,
 * they are hidden, whatever they were taken for; or the key alone has them. One it alone has with the same on both sides
 * needs the ink for it, or to be the lesser part of a line that lies behind */
static int strands_behind(gap *g, int key) {
    const drawing *d = key ? g->B : g->A;
    const simil *T = &g->ly.s[g->back - 1], back = sim_back(T);
    const int few = 6;
    for (int si = 0; si < g->nst[key]; si++) {
        strand *z = &g->st[key][si];
        const b1u_svg_shape *sh = &d->sh[z->shape];
        const int n = z->n;
        int on = 0, m = 0, there = 0;
        double wide = 0;
        inklook l;
        for (int i = 0; i < n; i++)
            if (z->tk[i] >= 0) m++, on += g->bl[z->tk[i]];
        z->bl = 2 * on > m, m = 0;
        if (!z->bl) {
            for (int i = 0; i < n; i++)
                z->how[i] = sides_behind(g, key, z->p[i], track_way(z->p, n, z->closed, i), z->w[2 * i]) ? GO_BEHIND : GO_TRACK, there += z->how[i] == GO_BEHIND, wide += z->w[2 * i];
            ink_of(sh->stroke_rgba, wide / n, 0, &l);
            const int inked = ink_behind(g, g->ink, &l);
            if (4 * there >= 3 * n && inked) {
                z->bl = 1;
                for (int i = 0; i < n; i++)
                    if (z->tk[i] >= 0 && !g->bl[z->tk[i]]) z->w[2 * i + 1] = z->w[2 * i];
                for (int k = 0; k < 4; k++) z->oc[k] = sh->stroke_rgba[k];
            }
            int sure = 0, doubt = 0;
            for (int i = 0; i < n && !z->bl; i++) {
                const simil *to = key ? &back : T;
                const double x = sqrt(to->lr * to->lr + to->li * to->li);
                float c[6];
                unsigned char known[2];
                if (z->how[i] != GO_BEHIND) continue;
                sure++;
                if (z->tk[i] >= 0 && g->bl[z->tk[i]]) continue;
                pt v, q = sim_apply(to, z->p[i]), w = track_way(z->p, n, z->closed, i), y = prot(w, to->lr / x, to->li / x);
                line_sides(g, key, z->shape, z->p[i], w, c, known);
                if (line_there(g, !key, q, y, c, known) >= 0.5f) continue;
                double f = 0;
                int a, b;
                for (int e = 0; e < 3; e++) f += (c[e] - c[3 + e]) * (c[e] - c[3 + e]);
                part_sides(&g->pp[key], z->p[i], w, z->w[2 * i], &a, &b);
                const int edge = a != b && (known[0] != known[1] || (known[0] == 1 && f > 0.25 * FEW_R * FEW_R));
                if (edge && under_front(g, !key, q, y)) continue;
                if (strand_goes(g, z, key, i, &v)) z->how[i] = pd2(psub(q, z->p[i]), v) > 4 * g->step * g->step ? GO_TRACK : GO_BEHIND;
                else if (!inked && !edge) z->how[i] = GO_PART, doubt++;
                sure -= z->how[i] != GO_BEHIND;
            }
            for (int i = 0; i < n; i++)
                if (z->how[i] == GO_PART) z->how[i] = sure >= doubt ? GO_BEHIND : GO_TRACK;
            for (int pass = 0; pass < 2 && !z->bl; pass++) /* (a gap of a few points is none, nor the end of a line that comes up against something in
                                                             * front; nor is a stretch of so few one) */
                for (int i = 0, e; i < n; i = e) {
                    for (e = i + 1; e < n && z->how[e] == z->how[i]; e++) {}
                    int is = z->how[i] == (pass ? GO_BEHIND : GO_TRACK) && e - i < (pass ? few : few / 2) && (pass || i > 0 || e < n);
                    for (int j = i; j < e && is; j++) z->how[j] = pass ? GO_TRACK : GO_BEHIND;
                }
        }
        for (int i = 0; i < n; i++) z->how[i] = z->bl & 1 ? GO_BEHIND : z->how[i], m |= z->how[i] == GO_BEHIND;
        if (m && strand_hidden(g, z, key)) return -1;
        m |= strand_own(g, z, key);
        z->bl = m != 0;
        if (z->bl && strand_up(g, z, key)) return -1;
    }
    return 0;
}

/* How far it is from place to place over what is in front: the two sides of a lock of hair are near each other, the tips of two
 * locks, with the sky between, are not. There is a node every other cell of a key's parts; from one to the next is as far as it
 * is, and over a line into another part some more; over what lies behind there is no way. reach_start looks from some
 * nodes, reach_next gives those round them, nearest first */
enum { REACH_NO = 1 << 30 };
typedef struct {
    int w, h, *id;                        /* the part each node is in (-1: none, or one that lies behind) */
    double ns, x0, y0;                    /* how far apart they are */
    int *d, *at, nat;                     /* how far each is (REACH_NO: not reached yet), in fifths of that; those reached */
    int *head, *next, *node, nn, cap, cp; /* the nodes by how far they are, and where that has got to */
    int most, far, line;                  /* how far one can look, how far one does, and what a line costs */
} reach;

static void reach_free(reach *R) { free(R->id), free(R->d), free(R->at), free(R->head), free(R->next), free(R->node); }

static int reach_build(const gap *g, int key, double far, double line, reach *R) {
    const parts *pp = &g->pp[key];
    const int z = g->back - 1;
    memset(R, 0, sizeof *R);
    R->w = (pp->w + 1) / 2, R->h = (pp->h + 1) / 2, R->ns = 2 * pp->cs, R->x0 = pp->x0, R->y0 = pp->y0;
    R->far = R->most = (int)(5 * far / R->ns), R->line = (int)(5 * line / R->ns);
    const size_t n = (size_t)R->w * R->h;
    R->id = malloc(sizeof(int) * (n + 1)), R->d = malloc(sizeof(int) * (n + 1)), R->at = malloc(sizeof(int) * (n + 1)), R->head = malloc(sizeof(int) * (size_t)(R->most + 1));
    if (!R->id || !R->d || !R->at || !R->head) return -1;
    for (int y = 0; y < R->h; y++)
        for (int x = 0; x < R->w; x++) {
            int s = -1;
            for (int k = 0; k < 4 && s < 0; k++) { /* (a node on a line is on one of its sides) */
                int a = 2 * x + (k & 1), b = 2 * y + (k >> 1);
                if (a < pp->w && b < pp->h) s = pp->of[(size_t)b * pp->w + a];
            }
            R->id[(size_t)y * R->w + x] = s >= 0 && (z < 0 || g->pl[key][s] != z) ? s : -1;
        }
    for (size_t i = 0; i < n; i++) R->d[i] = REACH_NO;
    return 0;
}

/* the node of part s nearest p (-1: none within four) */
static int reach_node(const reach *R, int s, pt p) {
    const int cx = (int)floor((p.x - R->x0) / R->ns), cy = (int)floor((p.y - R->y0) / R->ns);
    int b = -1;
    double bd = 1e300;
    for (int r = 0; r <= 4 && s >= 0 && b < 0; r++)
        for (int y = cy - r; y <= cy + r; y++)
            for (int x = cx - r; x <= cx + r; x += y == cy - r || y == cy + r || !r ? 1 : 2 * r) {
                if (x < 0 || y < 0 || x >= R->w || y >= R->h || R->id[(size_t)y * R->w + x] != s) continue;
                double d = pd2(p, P(R->x0 + (x + 0.5) * R->ns, R->y0 + (y + 0.5) * R->ns));
                if (d < bd) bd = d, b = y * R->w + x;
            }
    return b;
}

static int reach_put(reach *R, int i, int d) {
    if (d >= R->d[i] || d > R->far) return 0;
    if (R->nn == R->cap) {
        int c = R->cap ? 2 * R->cap : 4096, *a = realloc(R->next, sizeof(int) * (size_t)c), *b;
        if (!a) return -1;
        R->next = a;
        if (!(b = realloc(R->node, sizeof(int) * (size_t)c))) return -1;
        R->node = b, R->cap = c;
    }
    if (R->d[i] == REACH_NO) R->at[R->nat++] = i;
    R->d[i] = d, R->node[R->nn] = i, R->next[R->nn] = R->head[d], R->head[d] = R->nn++;
    return 0;
}

static int reach_start(reach *R, const int *from, int n) {
    for (int i = 0; i < R->nat; i++) R->d[R->at[i]] = REACH_NO;
    for (int i = 0; i <= R->most; i++) R->head[i] = -1;
    R->nat = R->nn = R->cp = 0;
    for (int i = 0; i < n; i++)
        if (from[i] >= 0 && reach_put(R, from[i], 0)) return -1;
    return 0;
}

/* (-1: that is all; -2: out of memory) */
static int reach_next(reach *R) {
    static const int DX[8] = {1, -1, 0, 0, 1, 1, -1, -1}, DY[8] = {0, 0, 1, -1, 1, -1, 1, -1};
    for (;;) {
        while (R->cp <= R->far && R->head[R->cp] < 0) R->cp++;
        if (R->cp > R->far) return -1;
        const int e = R->head[R->cp], i = R->node[e], x = i % R->w, y = i / R->w;
        R->head[R->cp] = R->next[e];
        if (R->d[i] != R->cp) continue; /* (nearer another way) */
        for (int k = 0; k < 8; k++) {
            const int a = x + DX[k], b = y + DY[k], j = b * R->w + a;
            if (a < 0 || b < 0 || a >= R->w || b >= R->h || R->id[j] < 0) continue;
            if (reach_put(R, j, R->cp + (k < 4 ? 5 : 7) + (R->id[j] == R->id[i] ? 0 : R->line))) return -2;
        }
        return i;
    }
}

/* the anchors nearest two nodes (head, next: two a node's anchor, by the nodes they are at; was, look: scratch, and a new number each time), as
 * near_anchors weighs them. Returns how many */
static int reach_anchors(reach *R, const int *from, double h, const int *head, const int *next, int *was, int look, int *an, double *aw) {
    int ki[IB_K + 1], m = 0, i = -1;
    double kd[IB_K + 1];
    if (reach_start(R, from, 2)) return -1;
    while (m <= IB_K && (i = reach_next(R)) >= 0)
        for (int k = head[i]; k >= 0 && m <= IB_K; k = next[k])
            if (was[k / 2] != look) was[k / 2] = look, ki[m] = k / 2, kd[m] = R->d[i] * R->ns / 5, kd[m] *= kd[m], m++;
    if (i < -1) return -1;
    const double e2 = h * h, cut = m == IB_K + 1 ? ib_exp(-(kd[IB_K] - kd[0]) / (2 * e2)) : 0;
    for (int j = 0; j < IB_K; j++) an[j] = j < m ? ki[j] : 0, aw[j] = j < m ? fmax(ib_exp(-(kd[j] - kd[0]) / (2 * e2)) - cut, 0) : 0;
    return m;
}

/* A painted part moves as one: an arm that comes in, a shoe lifted. A stretch of a line on it that is taken to somewhere else (the
 * edge of the arm, onto the edge of a door that runs where it is now) is taken wrongly, and what the key alone has there
 * goes with the part it is on, not with what is beside it. Each stretch one track takes from key to key votes, with a point in
 * four, for where the parts on its two sides go (those that do not lie behind). Two votes agree when they are no
 * further apart than a line spacing and half the way between them, across the line of either (how far along it a line has
 * slid says little: a quarter), and the nearer the more they count; those that most of the others round the part do not
 * agree with count for less, and so on round till it is settled. */
typedef struct {
    pt p, d, t;           /* where it is, where it says that goes, and the way its line runs there */
    int run, st, i, s[2]; /* its stretch; its line and point; the parts on its sides, or -1 */
} vote;

static double vote_off(pt e, pt t) {
    double a = pcross(t, e), b = 0.25 * pdot(t, e);
    return a * a + b * b;
}

/* the votes round each, on one of its sides (2 a vote): which (of, from at[side]), and how far they are */
typedef struct {
    int *at, *of, n, cap, capd;
    float *d;
} votenear;

/* how much of what the others round vote v on side e of it say of where it is agrees with it (all: how much they are) */
static double vote_agrees(int v0, int e, const vote *V, const votenear *N, const double *ok, double h, double step, double *all) {
    const vote *v = &V[v0];
    double num = 0, den = 0;
    for (int k = N->at[2 * v0 + e]; k < N->at[2 * v0 + e + 1]; k++) {
        const vote *o = &V[N->of[k]];
        double d = N->d[k], w = (o->run == v->run ? 0.25 : 1) * ok[o->run] / (1 + d * d / (16 * h * h)), lim = 2.5 * step + 0.6 * d;
        den += w;
        pt e = psub(v->d, o->d);
        if (fmin(vote_off(e, v->t), vote_off(e, o->t)) <= lim * lim) num += w;
    }
    *all = den;
    return den > 0 ? num / den : 0;
}

/* the way those have it go there */
static simil votes_move(int v0, int e, const vote *V, const votenear *N, const double *ok, double h, pt *a, double *w, double *all) {
    const int run = V[v0].run, most = N->at[2 * v0 + e + 1] - N->at[2 * v0 + e];
    int n = 0;
    *all = 0;
    for (int k = N->at[2 * v0 + e]; k < N->at[2 * v0 + e + 1]; k++) {
        const vote *o = &V[N->of[k]];
        double x = 1 + (double)N->d[k] * N->d[k] / (16 * h * h), y = ok[o->run] / (x * x);
        if (o->run == run || y <= 0) continue;
        a[n] = o->p, a[most + n] = padd(o->p, o->d), w[n++] = y, *all += y;
    }
    return procrustes(a, a + most, w, n, 0.7, 1.4);
}

/* whether a point of a line of what is in front was taken onto a line the other key has among what lies behind, with that on both sides and
 * other colours: the tip of a finger, onto the hem of the cloth it hangs before. That cannot be the same line */
static int strand_onto(const gap *g, const strand *z, int key, int i) {
    const track *t = z->tk[i] >= 0 ? &g->tv.t[z->tk[i]] : NULL;
    const int j = z->tj[i];
    float c[2][6];
    unsigned char known[2][2];
    if (!g->back || !t || t->kind != TK_PAIR || z->how[i] != GO_TRACK) return 0;
    const int s = !key ? t->sk ? t->sk[j] : t->sb : t->sa;
    const pt *o = key ? t->pa : t->pb, w = track_way(z->p, z->n, z->closed, i), v = track_way(o, t->n, t->closed, j);
    if (s < 0 || !sides_behind(g, !key, o[j], v, 0) || sides_behind(g, key, z->p[i], w, z->w[2 * i])) return 0;
    line_sides(g, key, z->shape, z->p[i], w, c[0], known[0]), line_sides(g, !key, s, o[j], v, c[1], known[1]);
    for (int e = 0; e < 2; e++) {
        double f = 0;
        for (int k = 0; k < 3; k++) f += (c[0][3 * e + k] - c[1][3 * e + k]) * (c[0][3 * e + k] - c[1][3 * e + k]);
        if (known[0][e] == 1 && known[1][e] == 1 && f > 9 * FEW_R * FEW_R) return 1;
    }
    return 0;
}

/* whether the track of a point runs another way in the other key (more than some 75 degrees off), or is less than a third as long there or
 * more than three times: over the eight samples round it. A line is not drawn back to front from one drawing to the next */
static int strand_turned(const gap *g, const strand *z, int i) {
    const track *t = z->tk[i] >= 0 ? &g->tv.t[z->tk[i]] : NULL;
    if (!t || t->kind != TK_PAIR || t->n < 6) return 0;
    int a = z->tj[i] - 4, b = z->tj[i] + 4;
    if (!t->closed) {
        a = a < 0 ? 0 : a, b = b > t->n - 1 ? t->n - 1 : b;
        while (a < z->tj[i] && !(sample_in(t, a, 0) && sample_in(t, a, 1))) a++;
        while (b > z->tj[i] && !(sample_in(t, b, 0) && sample_in(t, b, 1))) b--;
        if (b - a < 4) return 0;
    } else a = (a + t->n) % t->n, b %= t->n;
    pt p = psub(t->pa[b], t->pa[a]), q = psub(t->pb[b], t->pb[a]);
    const double x = plen(p), y = plen(q);
    return y < x / 3 || x < y / 3 || pdot(p, q) < 0.25 * x * y;
}

/* those round each, no further than far: from the parts on its two sides out, as far as one gets over what is in front */
static int votes_near(reach *R, double far, const vote *V, int nv, votenear *N) {
    const size_t nn = (size_t)R->w * R->h;
    int *head = malloc(sizeof(int) * (nn + 1)), *next = malloc(sizeof(int) * 2 * (size_t)(nv + 1)), *node = malloc(sizeof(int) * 2 * (size_t)(nv + 1)), *was = malloc(sizeof(int) * (size_t)(nv + 1)), rc = -1, i;
    if (!head || !next || !node || !was || !(N->at = calloc(2 * (size_t)nv + 1, sizeof(int)))) goto done;
    R->far = (int)fmin(5 * far / R->ns, R->most);
    for (size_t k = 0; k < nn; k++) head[k] = -1;
    for (int v = 0; v < nv; v++) was[v] = -1;
    for (int k = 0; k < 2 * nv; k++)
        if ((node[k] = reach_node(R, V[k / 2].s[k & 1], V[k / 2].p)) >= 0) next[k] = head[node[k]], head[node[k]] = k;
    for (int k = 0; k < 2 * nv; k++) {
        N->at[k + 1] = N->n;
        if (node[k] < 0) continue;
        if (reach_start(R, &node[k], 1)) goto done;
        for (was[k / 2] = k; (i = reach_next(R)) >= 0;)
            for (int j = head[i]; j >= 0; j = next[j]) {
                if (was[j / 2] == k) continue;
                int *of = xgrow(N->of, &N->cap, N->n + 1, sizeof(int));
                if (of) N->of = of;
                float *d = of ? xgrow(N->d, &N->capd, N->n + 1, sizeof(float)) : NULL;
                if (!d) goto done;
                N->d = d, was[j / 2] = k, N->of[N->n] = j / 2, N->d[N->n++] = (float)(R->d[i] * R->ns / 5);
            }
        if (i < -1) goto done;
        N->at[k + 1] = N->n;
    }
    rc = 0;
done:
    free(head), free(next), free(node), free(was);
    return rc;
}

static int strands_vote(gap *g, int key) {
    const parts *pp = &g->pp[key];
    const motion *H = &g->held[key];
    const strand *S = g->st[key];
    const int z = g->back - 1, ns = g->nst[key], every = 4;
    int nv = 0, nr = 0, tot = 0, cap = 0, rc = -1, nf = 0, onto = 0;
    vote *V = NULL;
    votenear N;
    reach R;
    memset(&N, 0, sizeof N);
    for (int si = 0; si < ns; si++) tot += S[si].n;
    int *run = malloc(sizeof(int) * (size_t)(tot + 1)), *o0 = malloc(sizeof(int) * (size_t)(ns + 1)), *side = malloc(sizeof(int) * 2 * (size_t)(tot + 1));
    int *ahead = NULL, *anext = malloc(sizeof(int) * 2 * (size_t)(H->nv + 1)), *awas = malloc(sizeof(int) * (size_t)(H->nv + 1)), *fi = malloc(sizeof(int) * (size_t)(H->nv + 1));
    unsigned char *sure = calloc((size_t)H->nv + 1, 1);
    double *ok = NULL, *w = NULL;
    pt *a = NULL, *fp = malloc(sizeof(pt) * (size_t)(H->nv + 1)), *ep = NULL, *et = NULL;
    grid ge, gf;
    memset(&ge, 0, sizeof ge), memset(&gf, 0, sizeof gf);
    if (reach_build(g, key, 16 * g->h, g->h, &R) || !run || !o0 || !side || !anext || !awas || !fi || !sure || !fp) goto done;
    /* the parts on both sides of each point that do not lie behind; the stretches, and their votes */
    for (int si = 0, o = 0; si < ns; o += S[si++].n) {
        const strand *q = &S[si];
        pt was = P(0, 0), d;
        o0[si] = o;
        for (int i = 0; i < q->n; i++) {
            int *s = side + 2 * (o + i);
            part_sides(pp, q->p[i], track_way(q->p, q->n, q->closed, i), q->w[2 * i], &s[0], &s[1]);
            for (int e = 0; e < 2; e++)
                if (s[e] >= 0 && z >= 0 && g->pl[key][s[e]] == z) s[e] = -1;
        }
        for (int i = 0, from = 0; i < q->n; i++) {
            int has = q->how[i] != GO_BEHIND && q->how[i] != GO_OWN && strand_goes(g, q, key, i, &d);
            if (has && (strand_turned(g, q, i) || strand_onto(g, q, key, i))) has = 0, onto++;
            run[o + i] = !has ? -1 : i && run[o + i - 1] >= 0 && pd2(d, was) < 4 * g->step * g->step ? run[o + i - 1] : nr++;
            was = d;
            if (!has) continue;
            if (!i || run[o + i] != run[o + i - 1]) from = i;
            if ((i - from) % every != every / 2 && !((i == q->n - 1 || i == from) && i - from < every / 2)) continue;
            const int *s = side + 2 * (o + i);
            if (s[0] < 0 && s[1] < 0) continue;
            vote *nw = xgrow(V, &cap, nv + 1, sizeof(vote));
            if (!nw) goto done;
            V = nw, V[nv++] = (vote){q->p[i], d, track_way(q->p, q->n, q->closed, i), run[o + i], si, i, {s[0], s[1] == s[0] ? -1 : s[1]}};
        }
    }
    if (!(ok = malloc(sizeof(double) * 5 * (size_t)(nr + 1))) || votes_near(&R, 4 * g->h, V, nv, &N)) goto done;
    double *sum = ok + nr + 1, *num = ok + 2 * (nr + 1), *way = ok + 3 * (nr + 1), *got = ok + 4 * (nr + 1);
    for (int r = 0; r < nr; r++) ok[r] = 1, way[r] = 0;
    for (int round = 0; round < 8; round++) {
        for (int r = 0; r < nr; r++) sum[r] = num[r] = 0;
        for (int v = 0; v < nv; v++) {
            double most = 0, all;
            for (int e = 0; e < 2; e++)
                if (N.at[2 * v + e + 1] > N.at[2 * v + e]) most = fmax(most, vote_agrees(v, e, V, &N, ok, g->h, g->step, &all));
            if (N.at[2 * v + 2] > N.at[2 * v]) sum[V[v].run] += most, num[V[v].run]++;
        }
        for (int r = 0; r < nr; r++) {
            double x = got[r] = num[r] > 0 ? sum[r] / num[r] : 1;
            x = clampd((x - 0.35) / 0.3, 0, 1), ok[r] = x * x * (3 - 2 * x);
        }
    }
    /* one that does not agree is wrong where the way the others go tells as well of what the other key has: there is a line there
     * that runs the same way, or it has gone out of the frame, or in behind something */
    {
        const strand *O = g->st[!key];
        int m = 0, most = 0;
        for (int si = 0; si < g->nst[!key]; si++) m += O[si].n;
        for (int k = 0; k < 2 * nv; k++) most = N.at[k + 1] - N.at[k] > most ? N.at[k + 1] - N.at[k] : most;
        ep = malloc(sizeof(pt) * (size_t)(m + 1)), et = malloc(sizeof(pt) * (size_t)(m + 1)), a = malloc(sizeof(pt) * 2 * (size_t)(most + 1)), w = malloc(sizeof(double) * (size_t)(most + 1));
        if (!ep || !et || !a || !w) goto done;
        m = 0;
        for (int si = 0; si < g->nst[!key]; si++)
            for (int i = 0; i < O[si].n; i++) ep[m] = O[si].p[i], et[m++] = track_way(O[si].p, O[si].n, O[si].closed, i);
        if (grid_build(&ge, ep, m, 4 * g->step)) goto done;
        const float *vb = g->A->info.viewbox;
        for (int v = 0; v < nv; v++) {
            double most_d = 0, all[2] = {0, 0};
            if (got[V[v].run] >= 0.5) continue;
            for (int e = 0; e < 2; e++)
                vote_agrees(v, e, V, &N, ok, g->h, g->step, &all[e]);
            int e = all[1] > all[0];
            if (V[v].s[e] < 0) continue;
            simil T = votes_move(v, e, V, &N, ok, g->h, a, w, &most_d);
            if (most_d <= 0) continue;
            pt t = V[v].t, q = sim_apply(&T, V[v].p), c = padd(V[v].p, pmul(P(-t.y, t.x), (e ? -1 : 1) * (0.5 * S[V[v].st].w[2 * V[v].i] + 2.4 * g->step)));
            double l = sqrt(T.lr * T.lr + T.li * T.li);
            float x[3], y[3];
            int is = q.x < vb[0] || q.y < vb[1] || q.x > vb[0] + vb[2] || q.y > vb[1] + vb[3] || grid_nn(&ge, ep, et, NULL, 0, q, prot(t, T.lr / l, T.li / l), 3 * g->step, 0.85) >= 0;
            if (!is && ground_at(&g->gr[key], c, x) == 1) {
                int there = ground_at(&g->gr[!key], sim_apply(&T, c), y);
                is = there != 1 || (x[0] - y[0]) * (x[0] - y[0]) + (x[1] - y[1]) * (x[1] - y[1]) + (x[2] - y[2]) * (x[2] - y[2]) > 2.25 * FEW_R * FEW_R;
            }
            way[V[v].run] += is;
        }
    }
    for (int r = 0; r < nr; r++) ok[r] = got[r] >= 0.5 || 2 * way[r] < num[r];
    /* the anchors that are sure, by the nodes they are at, and all of them */
    for (int k = 0; k < g->nrail[key]; k++) {
        const rail *r = &g->rails[key][k];
        for (int y = 0; y < r->na && r->st >= 0; y++) {
            int i = rail_anchor(r, y), x = o0[r->st] + i, v = r->a0 + y;
            sure[v] = S[r->st].how[i] == GO_TRACK && run[x] >= 0 && ok[run[x]] && (side[2 * x] >= 0 || side[2 * x + 1] >= 0);
            if (sure[v]) fp[nf] = H->va[v], fi[nf++] = v;
        }
    }
    if (!(ahead = malloc(sizeof(int) * ((size_t)R.w * R.h + 1)))) goto done;
    for (size_t k = 0; k < (size_t)R.w * R.h; k++) ahead[k] = -1;
    for (int k = 0; k < 2 * H->nv; k++) {
        const int i = sure[k / 2] ? reach_node(&R, g->hside[key][k], H->va[k / 2]) : -1;
        if (i >= 0) anext[k] = ahead[i], ahead[i] = k;
    }
    for (int v = 0; v < H->nv; v++) awas[v] = -1;
    R.far = R.most;
    if (nf > 0 && grid_build(&gf, fp, nf, g->h)) goto done;
    for (int si = 0, look = 0; si < ns; si++) {
        strand *q = &g->st[key][si];
        int any = 0;
        for (int i = 0; i < q->n; i++) {
            int r = run[o0[si] + i], k = q->tk[i];
            const track *t = k >= 0 ? &g->tv.t[k] : NULL;
            if (q->how[i] == GO_BEHIND || q->how[i] == GO_OWN || (r >= 0 && ok[r]) || (t && (t->who || t->nrv)) || nf < 3) continue;
            q->how[i] = GO_PART, any = 1;
        }
        if (!any) continue;
        if (!(q->anc = calloc((size_t)q->n * IB_K, sizeof(int))) || !(q->aw = calloc((size_t)q->n * IB_K, sizeof(double)))) goto done;
        for (int i = 0; i < q->n; i++) {
            if (q->how[i] != GO_PART) continue;
            int from[2] = {-1, -1}, *an = q->anc + (size_t)i * IB_K, m;
            for (int d = 0; d < q->n && from[0] < 0 && from[1] < 0 && d <= 6; d++)
                for (int e = -1; e <= 1; e += 2)
                    if (i + e * d >= 0 && i + e * d < q->n && from[0] < 0 && from[1] < 0)
                        for (int k = 0; k < 2; k++) from[k] = reach_node(&R, side[2 * (o0[si] + i + e * d) + k], q->p[i + e * d]);
            if ((m = reach_anchors(&R, from, g->h, ahead, anext, awas, look++, an, q->aw + (size_t)i * IB_K)) < 0) goto done;
            if (m) continue;
            near_anchors(&gf, fp, q->p[i], g->h * g->h, an, q->aw + (size_t)i * IB_K);
            for (int j = 0; j < IB_K; j++) an[j] = fi[an[j]];
        }
    }
    if (getenv("B1U_IB_LID")) {
        if (onto) fprintf(stderr, "ib: key %d: %d points of lines in front were taken onto lines behind, or back to front\n", key + 1, onto);
        for (int r = 0; r < nr; r++) {
            int x = 0, si = 0, n = 0;
            if (ok[r]) continue;
            while (run[x] != r) x++;
            while (si + 1 < ns && o0[si + 1] <= x) si++;
            while (x + n < tot && run[x + n] == r) n++;
            pt b = S[si].p[x - o0[si]], c = S[si].p[x - o0[si] + n - 1];
            fprintf(stderr, "ib: key %d line %d points %d-%d (%.0f,%.0f)-(%.0f,%.0f) do not go with their part: %.2f agree\n", key + 1, si, x - o0[si], x - o0[si] + n - 1, b.x, b.y, c.x, c.y, got[r]);
        }
    }
    rc = 0;
done:
    free(run), free(o0), free(side), free(ahead), free(anext), free(awas), free(fi), free(sure), free(ok), free(w), free(a), free(fp), free(ep), free(et), free(V), free(N.at), free(N.of), free(N.d);
    reach_free(&R);
    grid_free(&ge), grid_free(&gf);
    return rc;
}

/* the points of a key's colours that lie behind go with that, all but those on a line that lies there too and goes its own way (that
 * holds them). A colour that is held by such lines more than by others there goes with them, all round: the shade of a fold.
 * Those of what is in front go with their own lines */
static void skins_behind(gap *g, int key) {
    const int z = g->back - 1;
    for (int i = 0; i < g->nfills[key]; i++) {
        skin *f = g->fills[key][i];
        int own = 0, still = 0;
        for (int j = 0; j < f->n && !f->f; j++) {
            const rail *r = f->tk[j] >= 0 ? &g->rails[key][f->tk[j]] : NULL;
            if (i >= g->nback[key]) f->ly[j] = -1;
            else if (r && r->st >= 0 && g->st[key][r->st].how[f->tj[j]] == GO_OWN) f->ly[j] = -1, own++;
            else f->ly[j] = (signed char)z, still += r && rail_behind(g, key, r, f->tj[j]);
        }
        for (int j = 0; j < f->n && !f->f && own > still; j++)
            if (f->ly[j] >= 0) f->tk[j] = -1, f->ly[j] = -1;
    }
}

/* Where a strand's points are in the drawing at u (q), how wide the line is there (w), which of them show (vis),
 * and after which the line is torn (4 set in vis). One that no track carries goes along with those beside it. under: only what
 * the other key does not have (1), or all of it, whichever half this is (2). Returns how many show; -1 where nothing carries it */
static int strand_place(gap *g, const strand *z, int key, double u, int under, pt *q, double *w, unsigned char *vis) {
    const int n = z->n, c = z->closed;
    const double f = key ? 1 - u : u, far = g->h;
    int first = -1, last = -1, nv = 0;
    for (int i = 0; i < n; i++) {
        int k = z->tk[i], j = z->tj[i];
        const track *t = k >= 0 ? &g->tv.t[k] : NULL;
        vis[i] = 1;
        if (under) vis[i] = under > 1 || !t || t->kind != TK_PAIR || !(sample_in(t, j, 1) && sample_in(t, (j + 1) % t->n, 1));
        else if (t) vis[i] = g->drawn[k] && g->tvis[g->pos0[k] + (z->tu[i] < 0.5 ? j : (j + 1) % t->n)];
        w[i] = z->w[2 * i] + (z->w[2 * i + 1] - z->w[2 * i]) * f;
        if (z->how[i] == GO_BEHIND && !(t && g->bl[k])) q[i] = sim_apply(&g->ly.at[key][g->back - 1], z->p[i]);
        else if (z->how[i] == GO_PART) q[i] = z->at ? z->at[i] : z->p[i], vis[i] = under != 1;
        else if (t && g->drawn[k]) {
            const pt *o = g->pos + g->pos0[k];
            int lo = 0, hi = t->n - 1;
            if (key && t->kind == TK_PAIR && !t->closed) lo = t->h0, hi = t->t0;
            pt d = along_dir(o, t->n, t->closed, lo, hi, j, z->tu[i], jspan(g)), a = plerp(o[j], o[(j + 1) % t->n], z->tu[i]);
            q[i] = P(a.x + z->ta[i] * d.x - z->tn[i] * d.y, a.y + z->ta[i] * d.y + z->tn[i] * d.x);
        } else {
            vis[i] |= 2; /* (to be placed) */
            continue;
        }
        if (first < 0) first = i;
        last = i;
    }
    if (first < 0) return -1;
    for (int i = 0; i < n; i++) { /* those no track carries, between or past those one does */
        if (!(vis[i] & 2)) continue;
        int a = i - 1, b = i + 1;
        while (b < n && (vis[b] & 2)) b++;
        if (a < 0) a = c ? last : -1;
        if (b >= n) b = c ? first : -1;
        int da = a < 0 ? 0 : (i - a + n) % n, db = b < 0 ? 0 : (b - i + n) % n;
        pt va = a < 0 ? P(0, 0) : psub(q[a], z->p[a]), vb = b < 0 ? va : psub(q[b], z->p[b]);
        if (a < 0) va = vb;
        q[i] = padd(z->p[i], a >= 0 && b >= 0 ? plerp(va, vb, (double)da / (da + db)) : va);
        vis[i] &= 1;
    }
    for (int i = 0; i + !c < n; i++) /* torn */
        if (pd2(psub(q[i], z->p[i]), psub(q[(i + 1) % n], z->p[(i + 1) % n])) > far * far) vis[i] |= 4;
    for (int i = 0; i < n; i++) nv += vis[i] & 1;
    return nv;
}

/* the median of n numbers, at most 11 (v is sorted) */
static double few_median(double *v, int n) {
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && v[j] < v[j - 1]; j--) {
            double t = v[j];
            v[j] = v[j - 1], v[j - 1] = t;
        }
    return n & 1 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

/* A line of a key is one line in its half of the move too, whatever carries it: where the tracks along it put two
 * neighbours apart (its other key's line was taken from another there), the break is closed. d: the moves of its n points.
 * go: how they go on from each point to the next, as they do on either side of it (the median of those near it); brk:
 * after which points they do not. Returns how many */
enum { MEND_W = 5 };
static const double MEND_BREAK = 0.5, MEND_SPREAD = 6, MEND_FAR = 2;

static int moves_breaks(const pt *d, int n, int closed, double step, pt *go, int *brk) {
    const int m = closed ? n : n - 1;
    int nb = 0;
    for (int i = 0; i < m; i++) {
        double vx[2 * MEND_W + 1], vy[2 * MEND_W + 1];
        int k = 0;
        for (int j = i - MEND_W; j <= i + MEND_W && k < m; j++) {
            if (!closed && (j < 0 || j >= m)) continue;
            int a = ((j % n) + n) % n;
            pt v = psub(d[(a + 1) % n], d[a]);
            vx[k] = v.x, vy[k++] = v.y;
        }
        go[i] = P(few_median(vx, k), few_median(vy, k));
        if (pd2(psub(d[(i + 1) % n], d[i]), go[i]) > MEND_BREAK * MEND_BREAK * step * step) brk[nb++] = i;
    }
    return nb;
}

/* the breaks closed: what a break is over how the moves go on is shared by the two parts beside it, the one with less to say
 * (sure: how much each point has) taking more, and spread along each over six times its share (six samples at least). The
 * part with least to say is joined first. One wider than far stays: the two have gone different ways. sum: n + 1 numbers */
static void moves_close(pt *d, const pt *go, const double *sure, int n, int closed, double step, double far, int *brk, int nb, double *sum) {
    sum[0] = 0;
    for (int i = 0; i < n; i++) sum[i + 1] = sum[i] + sure[i];
    while (nb) {
        int b = -1, la = 0, ra = 0;
        double bw = 0, bl = 0, br = 0;
        for (int k = 0; k < nb; k++) { /* the parts beside each: la and ra samples */
            int i = brk[k], p0 = k ? brk[k - 1] + 1 : closed ? brk[nb - 1] + 1 - n : 0, p1 = k + 1 < nb ? brk[k + 1] : closed ? brk[0] + n : n - 1;
            if (pd2(psub(d[(i + 1) % n], d[i]), go[i]) > far * far) continue;
            double l = p0 < 0 ? sum[i + 1] + sum[n] - sum[p0 + n] : sum[i + 1] - sum[p0], r = p1 >= n ? sum[n] - sum[i + 1] + sum[p1 - n + 1] : sum[p1 + 1] - sum[i + 1], w = fmin(l, r);
            if (b < 0 || w < bw) b = k, bw = w, bl = l, br = r, la = i - p0 + 1, ra = p1 - i;
        }
        if (b < 0) break;
        const int i = brk[b];
        pt x = psub(psub(d[(i + 1) % n], d[i]), go[i]);
        double sl = bl * bl + br * br > 0 ? br * br / (bl * bl + br * br) : 0.5, l = plen(x) / step;
        double rl = fmax(MEND_SPREAD * l * sl, MEND_SPREAD), rr = fmax(MEND_SPREAD * l * (1 - sl), MEND_SPREAD);
        for (int j = 0; j < la && j < rl; j++) {
            double z = j / rl, w = sl * (1 - z * z * (3 - 2 * z));
            int a = ((i - j) % n + n) % n;
            d[a] = padd(d[a], pmul(x, w));
        }
        for (int j = 0; j < ra && j < rr; j++) {
            double z = j / rr, w = (1 - sl) * (1 - z * z * (3 - 2 * z));
            int a = (i + 1 + j) % n;
            d[a] = psub(d[a], pmul(x, w));
        }
        for (nb--; b < nb; b++) brk[b] = brk[b + 1];
    }
}

/* the moves of a key's lines at every fourth sample of each, and which line it is of */
typedef struct {
    pt *p, *d;
    double *sure;
    int *z, n;
    grid g;
} movepts;

/* how much a point of line si that moves by d goes with the other lines round it: 1 as they do, 0 nothing like them */
static double moves_agree(const movepts *V, int si, pt p, pt d, double h) {
    const double R = V->g.cs, i2 = 4 / (h * h);
    double sw = 0, sk = 0;
    int cx = grid_cell(&V->g, p.x, V->g.x0, V->g.gw), cy = grid_cell(&V->g, p.y, V->g.y0, V->g.gh);
    for (int y = cy > 0 ? cy - 1 : 0; y <= cy + 1 && y < V->g.gh; y++)
        for (int x = cx > 0 ? cx - 1 : 0; x <= cx + 1 && x < V->g.gw; x++)
            for (int c = y * V->g.gw + x, e = V->g.start[c]; e < V->g.start[c + 1]; e++) {
                int j = V->g.idx[e];
                double dd = pd2(V->p[j], p) / (R * R);
                if (V->z[j] == si || dd >= 1) continue;
                double w = (1 - dd) * V->sure[j];
                sw += w, sk += w / (1 + pd2(V->d[j], d) * i2);
            }
    return sw > 0.5 ? sk / sw : 0.5;
}

/* the lines of a key in the drawing at u, each whole (moves_close; what lies behind goes as one): where their points are
 * (strand.at), and with them the anchors of its colours. own: the tracks that carry them moved with them, for what holds to
 * those; what the drawing does not show of them is put where it would be (drawn 3). A part of a line has the more to
 * say the longer it is, where both keys have it, and as it goes with the lines round it */
static int strands_at(gap *g, int key, double u, int own) {
    int most = 0, all = 0, rc = -1, tot = g->tv.n ? g->pos0[g->tv.n - 1] + g->tv.t[g->tv.n - 1].n : 0;
    for (int i = 0; i < g->nst[key]; i++) most = g->st[key][i].n > most ? g->st[key][i].n : most, all += g->st[key][i].n / 4 + 1;
    size_t N = (size_t)most + 1, M = (size_t)all + 1;
    movepts V = {malloc(sizeof(pt) * M), malloc(sizeof(pt) * M), malloc(sizeof(double) * M), malloc(sizeof(int) * M), 0, {0}};
    pt *d = malloc(sizeof(pt) * 2 * N), *go = d ? d + N : NULL, *off = calloc((size_t)tot + 1, sizeof(pt));
    double *w = malloc(sizeof(double) * 3 * N), *sure = w ? w + N : NULL, *sum = w ? w + 2 * N : NULL, *sw = calloc((size_t)tot + 1, sizeof(double));
    int *brk = malloc(sizeof(int) * N), any = 0;
    if (!V.p || !V.d || !V.sure || !V.z || !d || !w || !brk || !off || !sw) goto done;
    for (int si = 0; si < g->nst[key]; si++)
        for (int i = 0; i < g->st[key][si].n; i++) {
            int k = g->st[key][si].tk[i];
            if (k >= 0 && !g->drawn[k] && !g->tv.t[k].rim) line_place(g, k, u), g->drawn[k] = 3;
        }
    for (int si = 0; si < g->nst[key]; si++) {
        strand *z = &g->st[key][si];
        if (!z->at && !(z->at = malloc(sizeof(pt) * (size_t)(z->n + 1)))) goto done;
        for (int i = 0; i < z->n; i++)
            if (z->how[i] == GO_PART) z->at[i] = z->p[i];
        if (strand_place(g, z, key, u, 0, z->at, w, g->vis) < 0) free(z->at), z->at = NULL;
    }
    rails_place(g, key);
    for (int si = 0; si < g->nst[key]; si++) { /* (those that ride do so on others that do not) */
        const strand *z = &g->st[key][si];
        const motion *H = &g->held[key];
        for (int i = 0; i < z->n && z->at && z->anc; i++)
            if (z->how[i] == GO_PART) z->at[i] = ride(H, z->anc + (size_t)i * IB_K, z->aw + (size_t)i * IB_K, H->va, z->p[i], H->x);
    }
    for (int pass = 0; pass < 2; pass++) {
        for (int si = 0; si < g->nst[key]; si++) {
            strand *z = &g->st[key][si];
            const int n = z->n;
            int front = 0;
            for (int i = 0; i < n && !front; i++) front = z->how[i] != GO_BEHIND;
            if (!front || !z->at) continue;
            for (int i = 0; i < n; i++) {
                const track *t = z->tk[i] >= 0 ? &g->tv.t[z->tk[i]] : NULL;
                d[i] = psub(z->at[i], z->p[i]);
                sure[i] = z->how[i] == GO_BEHIND ? 100 : !t || !g->drawn[z->tk[i]] || z->how[i] == GO_PART ? 0.1 : t->kind == TK_PAIR && sample_in(t, z->tj[i], 1) && sample_in(t, (z->tj[i] + 1) % t->n, 1) ? 1 : 0.25;
            }
            if (!pass) {
                for (int i = n > 2 ? 2 : 0; i < n; i += 4) V.p[V.n] = z->p[i], V.d[V.n] = d[i], V.sure[V.n] = sure[i], V.z[V.n++] = si;
                continue;
            }
            int nb = moves_breaks(d, n, z->closed, g->step, go, brk);
            if (!nb) continue;
            for (int i = 0; i < n; i += 4) {
                int c = i + 2 < n ? i + 2 : n - 1;
                double a = moves_agree(&V, si, z->p[c], d[c], g->h);
                for (int j = i; j < i + 4 && j < n; j++) sure[j] *= 0.02 + a * a;
            }
            moves_close(d, go, sure, n, z->closed, g->step, MEND_FAR * g->h, brk, nb, sum);
            for (int i = 0; i < n; i++) {
                pt q = padd(z->p[i], d[i]), e = psub(q, z->at[i]);
                int k = z->tk[i];
                z->at[i] = q;
                if (!own || k < 0 || !g->drawn[k] || (z->how[i] != GO_TRACK && z->how[i] != GO_OWN)) continue;
                int j0 = g->pos0[k] + z->tj[i], j1 = g->pos0[k] + (z->tj[i] + 1) % g->tv.t[k].n;
                off[j0] = padd(off[j0], pmul(e, 1 - z->tu[i])), sw[j0] += 1 - z->tu[i], off[j1] = padd(off[j1], pmul(e, z->tu[i])), sw[j1] += z->tu[i];
                any = 1;
            }
        }
        if (!pass && grid_build(&V.g, V.p, V.n, 4 * g->h)) goto done;
    }
    for (int k = 0; k < g->tv.n && any; k++) { /* (a sample between two moved, with them) */
        const int n = g->tv.t[k].n, p0 = g->pos0[k];
        for (int i = 0, last = -1; i < n; i++) {
            if (!(sw[p0 + i] > 0)) continue;
            off[p0 + i] = pmul(off[p0 + i], 1 / sw[p0 + i]);
            for (int j = last + 1; last >= 0 && j < i && i - last <= 4; j++) g->pos[p0 + j] = padd(g->pos[p0 + j], plerp(off[p0 + last], off[p0 + i], (double)(j - last) / (i - last)));
            g->pos[p0 + i] = padd(g->pos[p0 + i], off[p0 + i]), last = i;
        }
    }
    rails_place(g, key);
    rc = 0;
done:
    free(V.p), free(V.d), free(V.sure), free(V.z), grid_free(&V.g), free(d), free(w), free(brk), free(off), free(sw);
    return rc;
}

/* where the points of a line made whole are (q), and after which it is torn all the same (4 set in vis) */
static void strand_whole(const gap *g, const strand *z, pt *q, unsigned char *vis) {
    const int n = z->n;
    for (int i = 0; i < n; i++) q[i] = z->at[i], vis[i] &= 1;
    for (int i = 0; i + !z->closed < n; i++)
        if (pd2(psub(q[i], z->p[i]), psub(q[(i + 1) % n], z->p[(i + 1) % n])) > g->h * g->h) vis[i] |= 4;
}

/* what each of a skin's points rides on: the nearest anchors of the lines round its own part, weighted as near_anchors has it.
 * at, of: the anchors of each part (of[at[s]] .. of[at[s + 1] - 1]) */
static void skin_anchors(const gap *g, int key, skin *z, const int *at, const int *of, const grid *all) {
    const motion *H = &g->held[key];
    for (int i = 0; i < z->n; i++) {
        int ki[IB_K + 1], m = 0, s = skin_part(g, key, z, z->p[i]);
        double kd[IB_K + 1];
        for (int k = s < 0 ? 0 : at[s]; k < (s < 0 ? 0 : at[s + 1]); k++) {
            double d = pd2(H->va[of[k]], z->p[i]);
            int c = m;
            if (m == IB_K + 1) {
                if (d >= kd[m - 1]) continue;
                c = --m;
            }
            for (; c > 0 && kd[c - 1] > d; c--) ki[c] = ki[c - 1], kd[c] = kd[c - 1];
            ki[c] = of[k], kd[c] = d, m++;
        }
        if (m < 3) m = grid_knn(all, H->va, z->p[i], IB_K + 1, ki, kd);
        const double e2 = g->h * g->h, cut = m == IB_K + 1 ? ib_exp(-(kd[IB_K] - kd[0]) / (2 * e2)) : 0;
        for (int j = 0; j < IB_K; j++) {
            z->anc[(size_t)i * IB_K + j] = j < m ? ki[j] : 0;
            z->aw[(size_t)i * IB_K + j] = j < m ? fmax(ib_exp(-(kd[j] - kd[0]) / (2 * e2)) - cut, 0) : 0;
        }
    }
}

/* a place on a line of a key, and what it moves by to the other */
typedef struct {
    pt p, d;
} moved;

/* that part a lies over part b, and how much speaks for it */
typedef struct {
    int a, b;
    double n;
} lying;

static int cmp_lying(const void *x, const void *y) {
    const lying *p = x, *q = y;
    return p->a != q->a ? (p->a < q->a ? -1 : 1) : p->b < q->b ? -1 : p->b > q->b;
}

/* where the lines m go by q: as a similarity fitted to them, the nearer the more. 0 where there are none within far */
static int moved_near(const moved *m, int n, pt q, double h, double far, pt *d) {
    double sw = 0, xx = 0, rot = 0, big = 0;
    pt c = P(0, 0), t = P(0, 0);
    int few = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < n; i++) {
            const pt v = psub(m[i].p, q);
            const double l = pdot(v, v);
            if (l > far * far) continue;
            const double w = 1 / (l + h * h);
            if (!pass) sw += w, c = padd(c, pmul(v, w)), t = padd(t, pmul(m[i].d, w)), few++;
            else {
                const pt x = psub(v, c), y = psub(m[i].d, t);
                xx += w * pdot(x, x), big += w * pdot(x, y), rot += w * pcross(x, y);
            }
        }
        if (few < 4) return 0;
        if (!pass) c = pmul(c, 1 / sw), t = pmul(t, 1 / sw);
    }
    xx += 4 * h * h * sw;
    *d = psub(t, P((big * c.x - rot * c.y) / xx, (rot * c.x + big * c.y) / xx));
    return 1;
}

/* a list of those: one more; each pair once, all that speaks for it together */
typedef struct {
    lying *v;
    int n, cap;
} lyings;

static int lying_add(lyings *L, int a, int b, double n) {
    if (L->n == L->cap) {
        int c = L->cap ? 2 * L->cap : 256;
        lying *v = realloc(L->v, sizeof(lying) * (size_t)c);
        if (!v) return -1;
        L->v = v, L->cap = c;
    }
    L->v[L->n++] = (lying){a, b, n};
    return 0;
}

static void lying_join(lyings *L) {
    int m = 0;
    if (!L->n) return;
    qsort(L->v, (size_t)L->n, sizeof(lying), cmp_lying);
    for (int i = 0; i < L->n; i++) {
        if (m && L->v[m - 1].a == L->v[i].a && L->v[m - 1].b == L->v[i].b) L->v[m - 1].n += L->v[i].n;
        else L->v[m++] = L->v[i];
    }
    L->n = m;
}

/* whether a part of a key is in front */
static int part_front(const gap *g, int key, int s) { return s >= 0 && (!g->back || g->pl[key][s] != g->back - 1); }

/* Which of the parts in front lie over which, as far as the lines between them show it: an outline goes with what it is the edge of. So
 * where the line between two parts goes as the lines that are one's alone do (those inside it, and those it has against what lies behind),
 * and not as the other's, the one lies over the other; and where one has none near, but it does not go as the other's, too. Every other
 * point tells */
static int fronts_lie(const gap *g, int key, lyings *L) {
    typedef struct {
        int a, b;
        pt p, d, t;
    } sample;
    const parts *pp = &g->pp[key];
    const int np = pp->n;
    const double tell = 2.5 * g->step;
    int tot = 0, n = 0, rc = -1, *n0 = calloc((size_t)np + 2, sizeof(int));
    for (int si = 0; si < g->nst[key]; si++) tot += g->st[key][si].n;
    sample *q = malloc(sizeof(sample) * (size_t)(tot + 1));
    moved *own = malloc(sizeof(moved) * (size_t)(tot + 1));
    if (!n0 || !q || !own) goto done;
    for (int si = 0; si < g->nst[key]; si++) {
        const strand *s = &g->st[key][si];
        for (int i = 0; i < s->n; i += 2) {
            const pt t = track_way(s->p, s->n, s->closed, i);
            pt d;
            int a, b;
            if (s->how[i] != GO_TRACK || !strand_goes(g, s, key, i, &d)) continue;
            part_sides(pp, s->p[i], t, s->w[2 * i], &a, &b);
            const int fa = part_front(g, key, a), fb = part_front(g, key, b);
            if (a < 0 || b < 0 || (!fa && !fb)) continue;
            q[n++] = (sample){fa ? a : b, fb ? b : a, s->p[i], d, t};
            if (q[n - 1].a == q[n - 1].b) n0[q[n - 1].a + 2]++;
        }
    }
    for (int s = 0; s < np; s++) n0[s + 2] += n0[s + 1];
    for (int i = 0; i < n; i++)
        if (q[i].a == q[i].b) own[n0[q[i].a + 1]++] = (moved){q[i].p, q[i].d};
    for (int i = 0; i < n; i++) {
        const int of[2] = {q[i].a, q[i].b};
        double off[2] = {-1, -1};
        pt e;
        if (of[0] == of[1]) continue;
        for (int x = 0; x < 2; x++)
            if (moved_near(own + n0[of[x]], n0[of[x] + 1] - n0[of[x]], q[i].p, g->h, 12 * g->h, &e)) off[x] = fabs(pcross(q[i].t, psub(e, q[i].d)));
        for (int x = 0; x < 2; x++) {
            if (off[!x] < (off[x] < 0 ? 2 * tell : tell) || off[x] > 0.4 * off[!x]) continue;
            if (lying_add(L, of[x], of[!x], 1)) goto done;
        }
    }
    lying_join(L);
    rc = 0;
done:
    free(n0), free(q), free(own);
    return rc;
}

/* the mean colour of each of a key's parts (three numbers each; one cell of nine tells) */
static double *parts_mean(const gap *g, int key) {
    const parts *pp = &g->pp[key];
    double *mean = calloc(3 * (size_t)pp->n + 3, sizeof(double));
    int *n = calloc((size_t)pp->n + 1, sizeof(int));
    for (int y = 1; mean && n && y < pp->h; y += 3)
        for (int x = 1; x < pp->w; x += 3) {
            const int s = pp->of[(size_t)y * pp->w + x];
            float a[3];
            if (s < 0 || ground_at(&g->gr[key], P(pp->x0 + (x + 0.5) * pp->cs, pp->y0 + (y + 0.5) * pp->cs), a) != 1) continue;
            n[s]++;
            for (int c = 0; c < 3; c++) mean[3 * s + c] += a[c];
        }
    for (int s = 0; mean && n && s < pp->n; s++)
        for (int c = 0; c < 3 && n[s]; c++) mean[3 * s + c] /= n[s];
    if (!n) free(mean), mean = NULL;
    free(n);
    return mean;
}

/* which parts of the second key each of the first's in front is there: those of the same colour on the same side of a line both have,
 * and for how many of its points (n) */
static int fronts_same(const gap *g, lyings *L) {
    double *mean[2] = {parts_mean(g, 0), parts_mean(g, 1)};
    int rc = -1;
    if (!mean[0] || !mean[1]) goto done;
    for (int si = 0; si < g->nst[0]; si++) {
        const strand *q = &g->st[0][si];
        for (int i = 0; i < q->n; i++) {
            const pt w = track_way(q->p, q->n, q->closed, i);
            pt d;
            int in[2], on[2];
            if (q->how[i] != GO_TRACK || !strand_goes(g, q, 0, i, &d)) continue;
            part_sides(&g->pp[0], q->p[i], w, q->w[2 * i], &in[0], &in[1]);
            part_sides(&g->pp[1], padd(q->p[i], d), w, q->w[2 * i], &on[0], &on[1]);
            for (int e = 0; e < (in[0] == in[1] && on[0] == on[1] ? 1 : 2); e++)
                if (part_front(g, 0, in[e]) && part_front(g, 1, on[e]) && paint_like(mean[0] + 3 * in[e], mean[1] + 3 * on[e]) && lying_add(L, in[e], on[e], 1)) goto done;
        }
    }
    lying_join(L);
    rc = 0;
done:
    free(mean[0]), free(mean[1]);
    return rc;
}

/* which of a key's parts are drawn on which others, of those painted in front (up): where the one shows the other's areas run on under it,
 * clear of its rim (an area reaches a little way under the next) or under most of it. n: how many cells that is */
static int fronts_on(const gap *g, int key, const unsigned char *up, lyings *L) {
    const parts *pp = &g->pp[key];
    const int w = pp->w, h = pp->h, r = (int)ceil(2.5 * g->step / pp->cs);
    int *over = calloc((size_t)w * h + 1, sizeof(int)), *num = calloc(2 * (size_t)pp->n + 2, sizeof(int)), rc = -1;
    if (!over || !num) goto done;
    for (int i = g->nback[key]; i < g->nfills[key]; i++) {
        const skin *z = g->fills[key][i];
        const int a = pp->in[z->shape];
        double x0 = 1e300, y0 = 1e300, x1 = -1e300, y1 = -1e300;
        if (a < 0 || !z->n) continue;
        if (skins_grid(g, key, i, i + 1, 0, NULL, over, w, h, pp->cs)) goto done;
        for (int j = 0; j < z->n; j++) x0 = fmin(x0, z->p[j].x), y0 = fmin(y0, z->p[j].y), x1 = fmax(x1, z->p[j].x), y1 = fmax(y1, z->p[j].y);
        const int ax = (int)clampd((x0 - pp->x0) / pp->cs - 1, 0, w), bx = (int)clampd((x1 - pp->x0) / pp->cs + 2, 0, w);
        const int ay = (int)clampd((y0 - pp->y0) / pp->cs - 1, 0, h), by = (int)clampd((y1 - pp->y0) / pp->cs + 2, 0, h);
        for (int y = ay; y < by; y++)
            for (int x = ax; x < bx; x++) {
                const size_t c = (size_t)y * w + x;
                const int s = pp->of[c];
                int deep = 1;
                if (over[c] != i + 1 || s < 0 || s == a || !up[s]) continue;
                for (int k = 0; k < 8 && deep; k++) {
                    const int u = x + (k % 4 ? k < 4 ? r : -r : 0), v = y + ((k + 2) % 4 ? k > 6 || k < 2 ? r : -r : 0);
                    deep = u < 0 || v < 0 || u >= w || v >= h || pp->of[(size_t)v * w + u] != a;
                }
                num[2 * s]++, num[2 * s + 1] += deep;
            }
        for (int s = 0; s < pp->n; s++) {
            if (num[2 * s] && (2 * num[2 * s] > pp->size[s] || num[2 * s + 1] * pp->cs * pp->cs > 4 * g->step * g->step) && lying_add(L, s, a, num[2 * s])) goto done;
            num[2 * s] = num[2 * s + 1] = 0;
        }
    }
    lying_join(L);
    rc = 0;
done:
    free(over), free(num);
    return rc;
}

static int cmp_lying_most(const void *x, const void *y) {
    const lying *p = x, *q = y;
    return p->n != q->n ? (p->n > q->n ? -1 : 1) : cmp_lying(x, y);
}

/* whether part a is to lie as high as b, or higher, by what is known: the first nl of over, and on */
static int lies_above(const lyings *over, int nl, const lyings *on, int a, int b, int np, int *seen, int *open) {
    int n = 0;
    memset(seen, 0, sizeof(int) * (size_t)np);
    open[n++] = a, seen[a] = 1;
    while (n) {
        const int s = open[--n];
        if (s == b) return 1;
        for (int k = 0; k < nl + on->n; k++) {
            const lying *l = k < nl ? &over->v[k] : &on->v[k - nl];
            if (l->a == s && !seen[l->b]) seen[l->b] = 1, open[n++] = l->b;
        }
    }
    return 0;
}

/* The things in front lie one over the other: the hand that moves up over a cloth covers it, lines and all, though no key has the two
 * over one another. What the lines between two parts show (fronts_lie), in either key, for as much as fits together, what shows most first,
 * puts each part on a tier over those of the ones it lies over, and what is drawn on it no lower (fronts_on). A key's
 * areas come in the order of their tiers from now on, and each line goes on the higher of those on its two sides. */
static int tiers_build(gap *g) {
    const double few = 4;
    lyings lie[2], on[2], same, all;
    int *seen = NULL, *open = NULL, rc = -1;
    unsigned char *keep = NULL, *up[2] = {NULL, NULL}; /* up: the parts painted in front: those that are, and those of an area kept there for what is under it (over_front) */
    memset(lie, 0, sizeof lie), memset(on, 0, sizeof on), memset(&same, 0, sizeof same), memset(&all, 0, sizeof all);
    if (fronts_same(g, &same)) goto done;
    for (int key = 0; key < 2; key++) {
        const parts *pp = &g->pp[key];
        if (!(up[key] = malloc((size_t)pp->n + 1))) goto done;
        for (int s = 0; s < pp->n; s++) up[key][s] = (unsigned char)part_front(g, key, s);
        for (int i = g->nback[key]; i < g->nfills[key]; i++)
            if (pp->in[g->fills[key][i]->shape] >= 0) up[key][pp->in[g->fills[key][i]->shape]] = 1;
        if (fronts_lie(g, key, &lie[key]) || fronts_on(g, key, up[key], &on[key])) goto done;
    }
    for (int key = 0; key < 2; key++) {
        const parts *pp = &g->pp[key];
        const int np = pp->n, nf = g->nfills[key];
        int m = 0, top = 1;
        free(seen), free(open);
        seen = malloc(sizeof(int) * ((size_t)np + 1)), open = malloc(sizeof(int) * ((size_t)np + 1));
        unsigned char *t = g->tier[key] = malloc((size_t)np + 1);
        if (!seen || !open || !t) goto done;
        memset(t, 1, (size_t)np + 1);
        /* what this key shows, and the other of the same parts */
        all.n = 0;
        for (int k = 0; k < lie[key].n; k++)
            if (lying_add(&all, lie[key].v[k].a, lie[key].v[k].b, lie[key].v[k].n)) goto done;
        for (int k = 0; k < lie[!key].n; k++) {
            const lying *l = &lie[!key].v[k];
            for (int i = 0; i < same.n; i++)
                for (int j = 0; j < same.n && (key ? same.v[i].a : same.v[i].b) == l->a; j++) {
                    if ((key ? same.v[j].a : same.v[j].b) != l->b || same.v[i].n < 4 * few || same.v[j].n < 4 * few) continue;
                    const int a = key ? same.v[i].b : same.v[i].a, b = key ? same.v[j].b : same.v[j].a;
                    if (a != b && lying_add(&all, a, b, l->n)) goto done;
                }
        }
        lying_join(&all), free(keep);
        if (!(keep = malloc((size_t)all.n + 1))) goto done;
        for (int k = 0; k < all.n; k++) { /* what speaks for the one way must outweigh what does for the other */
            double back = 0;
            for (int j = 0; j < all.n; j++) back += all.v[j].a == all.v[k].b && all.v[j].b == all.v[k].a ? all.v[j].n : 0;
            keep[k] = all.v[k].n >= few + back && all.v[k].n >= 2.5 * back;
        }
        for (int k = 0; k < all.n; k++)
            if (keep[k]) all.v[m++] = all.v[k];
        all.n = m, m = 0;
        if (all.n) qsort(all.v, (size_t)all.n, sizeof(lying), cmp_lying_most);
        for (int k = 0; k < all.n; k++) {
            if (!lies_above(&all, m, &on[key], all.v[k].b, all.v[k].a, np, seen, open)) all.v[m++] = all.v[k];
            else if (getenv("B1U_IB_LID")) {
                lyings none = {NULL, 0, 0};
                fprintf(stderr, "ib: key %d part %d does not go over part %d: %.0f; %s\n", key + 1, all.v[k].a, all.v[k].b, all.v[k].n, lies_above(&all, m, &none, all.v[k].b, all.v[k].a, np, seen, open) ? "the others" : "what is drawn on it");
            }
        }
        all.n = m;
        for (int ch = 1; ch;) {
            ch = 0;
            for (int k = 0; k < all.n + on[key].n; k++) {
                const lying *l = k < all.n ? &all.v[k] : &on[key].v[k - all.n];
                const int least = t[l->b] + (k < all.n);
                if (t[l->a] >= least || least > 250) continue;
                t[l->a] = (unsigned char)least, top = least > top ? least : top, ch = 1;
            }
        }
        if (getenv("B1U_IB_LID"))
            for (int k = 0; k < all.n; k++) fprintf(stderr, "ib: key %d part %d (tier %d) lies over part %d (tier %d): %.0f\n", key + 1, all.v[k].a, t[all.v[k].a], all.v[k].b, t[all.v[k].b], all.v[k].n);
        /* its fills in that order */
        skin **f = malloc(sizeof(skin *) * (size_t)(nf + 1));
        g->ntier[key] = top;
        if (!(g->tend[key] = malloc(sizeof(int) * (size_t)(top + 1))) || !f) {
            free(f);
            goto done;
        }
        int n = g->tend[key][0] = g->nback[key];
        for (int c = 1; c <= top; c++) {
            for (int i = g->nback[key]; i < nf; i++) {
                const int in = pp->in[g->fills[key][i]->shape];
                if ((in < 0 ? 1 : t[in]) == c) f[n++] = g->fills[key][i];
            }
            g->tend[key][c] = n;
        }
        memcpy(g->fills[key] + g->nback[key], f + g->nback[key], sizeof(skin *) * (size_t)(n - g->nback[key])), free(f);
        for (int si = 0; si < g->nst[key] && top > 1; si++) { /* and its lines */
            strand *z = &g->st[key][si];
            int most = 1, known = 0;
            if (!(z->tr = malloc((size_t)z->n + 1))) goto done;
            for (int i = 0; i < z->n; i++) {
                int a, b;
                part_sides(pp, z->p[i], track_way(z->p, z->n, z->closed, i), z->w[2 * i], &a, &b);
                const int ta = a >= 0 && up[key][a] ? t[a] : 0, tb = b >= 0 && up[key][b] ? t[b] : 0;
                z->tr[i] = (unsigned char)(ta > tb ? ta : tb);
                if (z->tr[i] > 1) most = z->tr[i];
                known |= z->tr[i];
            }
            if (most == 1 || !known) {
                free(z->tr), z->tr = NULL;
                continue;
            }
            for (int pass = 0; pass < 2; pass++) /* what is not known is as what is beside it; and so are a few points, more of them at an end */
                for (int i = 0, e; i < z->n; i = e) {
                    for (e = i + 1; e < z->n && z->tr[e] == z->tr[i]; e++) {}
                    const int edge = !z->closed && (i == 0 || e == z->n);
                    if (pass ? e - i >= (edge ? 6 : 3) || (i == 0 && e == z->n) : z->tr[i] != 0) continue;
                    const int a = i > 0 ? z->tr[i - 1] : 0, b = e < z->n ? z->tr[e] : 0;
                    memset(z->tr + i, a && (a < b || !b) ? a : b ? b : 1, (size_t)(e - i));
                }
            for (int pass = 0; pass < 2; pass++) { /* one that comes in over the edge of what lies higher shows from that edge on */
                for (int i = 1; i < z->n; i++)
                    if (z->tr[i - 1] < z->tr[i]) z->tr[i - 1] = z->tr[i], i++;
                for (int i = z->n - 2; i >= 0; i--)
                    if (z->tr[i + 1] < z->tr[i]) z->tr[i + 1] = z->tr[i], i--;
            }
        }
    }
    rc = 0;
done:
    free(lie[0].v), free(lie[1].v), free(on[0].v), free(on[1].v), free(same.v), free(all.v), free(seen), free(open), free(up[0]), free(up[1]), free(keep);
    return rc;
}

/* The tracer has an area go on a little under those painted after it, past the line it ends on. What is in front may be painted over them
 * now, and must not show there: it ends under its line */
static void skins_trim(gap *g, int key) {
    int num = 0;
    for (int i = g->nback[key]; i < g->nfills[key]; i++) {
        skin *z = g->fills[key][i];
        for (int j = 0; j < z->n && !z->f; j++) {
            if (z->tk[j] < 0 || z->ly[j] >= 0) continue;
            const rail *r = &g->rails[key][z->tk[j]];
            const strand *l = r->st >= 0 ? &g->st[key][r->st] : NULL;
            const int s = skin_part(g, key, z, z->p[j]);
            int e;
            if (s < 0 || !rail_beside(&g->pp[key], r, l ? l->shape : -1, z->tj[j], s, &e) || !e) continue;
            const double past = fmax(0.25 * (l ? l->w[2 * z->tj[j]] : 0), 0.3 * g->step);
            if (e * z->tn[j] < -past) z->tn[j] = -past * e, num++;
        }
    }
    if (getenv("B1U_IB_LID")) fprintf(stderr, "ib: key %d: %d points of the areas in front end under their lines now\n", key + 1, num);
}

/* the two keys' lines and skins, tied to what carries them */
static int skins_build(gap *g, int arcs) {
    int most = 0;
    for (int key = 0; key < 2; key++) {
        const drawing *d = key ? g->B : g->A;
        const motion *H = &g->held[key];
        const int np = g->pp[key].n;
        linepts *L = &g->lp[key];
        grid gv;
        memset(&gv, 0, sizeof gv);
        g->sk[key] = calloc((size_t)d->nsh + 1, sizeof(skin)), g->fills[key] = malloc(sizeof(skin *) * (size_t)(d->nsh + 1));
        int so = 0, bad = !g->sk[key] || !g->fills[key] || strands_build(g, key) || rails_build(g, key, L) || (H->nv > 0 && grid_build(&gv, H->va, H->nv, g->h));
        int *at = calloc((size_t)np + 2, sizeof(int)), *of = malloc(sizeof(int) * 2 * (size_t)(H->nv + 1)); /* each part's anchors */
        bad = bad || !at || !of;
        for (int pass = 0; pass < 2 && !bad; pass++) {
            for (int v = 0; v < H->nv; v++)
                for (int e = 0; e < 2; e++) {
                    int s = g->hside[key][2 * v + e];
                    if (s < 0 || (e && s == g->hside[key][2 * v])) continue;
                    if (pass) of[at[s + 1]++] = v;
                    else at[s + 2]++;
                }
            for (int s = 0; s < np && !pass; s++) at[s + 2] += at[s + 1];
        }
        for (int s = 0; s < d->nsh && !bad; s++) {
            if (d->kind[s] == K_SOLID) g->fills[key][g->nfills[key]++] = &g->so.s[key][so++];
            if (d->kind[s] != K_AREA) continue;
            skin *z = g->fills[key][g->nfills[key]++] = &g->sk[key][g->nsk[key]++];
            z->shape = s;
            bad = skin_outline(d, g->step, z);
            size_t n = (size_t)z->n + 1;
            z->tk = malloc(sizeof(int) * n), z->tj = malloc(sizeof(int) * n);
            z->tu = malloc(sizeof(double) * n), z->ta = malloc(sizeof(double) * n), z->tn = malloc(sizeof(double) * n);
            z->anc = calloc(n * IB_K, sizeof(int)), z->aw = calloc(n * IB_K, sizeof(double)), z->ly = calloc(n, 1);
            bad = bad || !z->tk || !z->tj || !z->tu || !z->ta || !z->tn || !z->anc || !z->aw || !z->ly;
            if (bad) break;
            if ((bad = skin_bind(g, z, key, L))) break;
            if (H->nv > 0) skin_anchors(g, key, z, at, of, &gv);
            if (z->n > most) most = z->n;
        }
        grid_free(&gv), free(at), free(of);
        if (bad) return -1;
    }
    if (skins_layers(g)) return -1;
    for (int key = 0; key < 2 && g->back; key++)
        if (strands_behind(g, key)) return -1;
    for (int key = 0; key < 2; key++) {
        if (strands_vote(g, key)) return -1;
        if (g->back) skins_behind(g, key);
    }
    if (tiers_build(g)) return -1;
    for (int key = 0; key < 2; key++) skins_trim(g, key);
    int tot = 0;
    for (int k = 0; k < g->tv.n; k++) tot += g->tv.t[k].n;
    if (!(g->tvis = calloc((size_t)tot + 1, 1))) return -1;
    /* scratch as long as the longest outline and the longest line */
    for (int key = 0; key < 2; key++)
        for (int i = 0; i < g->nst[key]; i++) most = g->st[key][i].n > most ? g->st[key][i].n : most;
    for (int k = 0; k < g->tv.n; k++) most = g->tv.t[k].n > most ? g->tv.t[k].n : most;
    most = 8 * most + 64;
    free(g->pin), free(g->vis), free(g->cvis), free(g->sub);
    g->pin = malloc((size_t)most), g->vis = malloc((size_t)most), g->cvis = malloc((size_t)most), g->sub = malloc(sizeof(pt) * (size_t)most);
    g->skq = malloc(sizeof(pt) * (size_t)most), g->skw = malloc(sizeof(double) * (size_t)most);
    if (!g->pin || !g->vis || !g->cvis || !g->sub || !g->skq || !g->skw) return -1;
    return skins_colour(g, arcs);
}

/* the sides of the frame a place in a key lies on, or past, within tol: 1 left, 2 right, 4 top, 8 bottom */
static int at_edge(const drawing *d, pt p, double tol) {
    const float *v = d->info.viewbox;
    return (p.x <= v[0] + tol) | (p.x >= v[0] + v[2] - tol) << 1 | (p.y <= v[1] + tol) << 2 | (p.y >= v[1] + v[3] - tol) << 3;
}

/* how far on from p, the way d, it is until m past the frame's sides (of side), where d leaves it by one of
 * them at all; 0 where p is past it, -1 where d does not leave */
static double to_edge(const drawing *D, pt p, pt d, int side, double m) {
    const float *v = D->info.viewbox;
    double best = -1;
    for (int k = 0; k < 4; k++) {
        if (!(side >> k & 1)) continue;
        double need = k == 0 ? p.x - v[0] : k == 1 ? v[0] + v[2] - p.x : k == 2 ? p.y - v[1] : v[1] + v[3] - p.y;
        double go = k == 0 ? -d.x : k == 1 ? d.x : k == 2 ? -d.y : d.y;
        if (need + m <= 0) return 0;
        if (go >= 0.2 && (best < 0 || (need + m) / go < best)) best = (need + m) / go;
    }
    return best;
}

/* what lies along the frame's edge in the key and is as good as on it in the drawing (as near as a line's width) goes past it, so
 * nothing shows beside it. What has come further in leaves the frame's edge to what the other key has there (inkdraw.in) */
static const double EDGE_NEAR = 1.5;

static void skin_edge(const gap *g, const skin *z, int key, pt *q) {
    const drawing *D = key ? g->B : g->A;
    const float *v = D->info.viewbox;
    const double m = 4 * g->step, near = EDGE_NEAR * g->step;
    for (int i = 0; i < z->n; i++) {
        int side = at_edge(D, z->p[i], 0.3);
        if (side & 1 && q[i].x < v[0] + near) q[i].x = fmin(q[i].x, v[0] - m);
        if (side & 2 && q[i].x > v[0] + v[2] - near) q[i].x = fmax(q[i].x, v[0] + v[2] + m);
        if (side & 4 && q[i].y < v[1] + near) q[i].y = fmin(q[i].y, v[1] - m);
        if (side & 8 && q[i].y > v[1] + v[3] - near) q[i].y = fmax(q[i].y, v[1] + v[3] + m);
    }
}

/* a skin's paint, turned by w towards the other key's: the gradient it needs, if any, before its path (returns which; -1: none), and the fill of that */
static int put_shades(gap *g, sbuf *sb, int key, const skin *z, double w) {
    const b1u_svg_shape *s = &(key ? g->B : g->A)->sh[z->shape];
    double c[4];
    if (!s->nstop) return -1;
    pt a = sim_apply(&z->sim, P(s->grad[0], s->grad[1])), b = sim_apply(&z->sim, P(s->grad[2], s->grad[3]));
    sb_printf(sb, "<linearGradient id=\"g%d\" gradientUnits=\"userSpaceOnUse\" x1=\"", g->npaint);
    sb_num(sb, a.x), sb_str(sb, "\" y1=\""), sb_num(sb, a.y), sb_str(sb, "\" x2=\""), sb_num(sb, b.x), sb_str(sb, "\" y2=\""), sb_num(sb, b.y);
    sb_str(sb, "\">");
    for (int j = 0; j < s->nstop; j++) {
        for (int k = 0; k < 3; k++) c[k] = 255 * (s->stop[j][1 + k] + w * z->dc[k]);
        sb_str(sb, "<stop offset=\""), sb_num(sb, s->stop[j][0]), sb_str(sb, "\" stop-color=\""), put_hex(sb, c), sb_str(sb, "\"/>");
    }
    sb_str(sb, "</linearGradient>\n");
    return g->npaint++;
}

static void put_skin_paint(gap *g, sbuf *sb, int key, const skin *z, double w, int shades) {
    const b1u_svg_shape *s = &(key ? g->B : g->A)->sh[z->shape];
    double c[4];
    for (int k = 0; k < 4; k++) c[k] = s->fill_rgba[k] + (k < 3 ? w * z->dc[k] : 0);
    if (shades >= 0) sb_printf(sb, " fill=\"url(#g%d)\"", shades);
    else put_paint(sb, "fill", c);
}

/* the solids and the colour areas of one key, i0 to i1 (of them, with only, those it names), at their points (at)
 * in the drawing at hand, in its order and its groups (their names after pre); w: how far their colour has turned
 * to the other key's. */
static int put_skins(gap *g, sbuf *sb, int key, int i0, int i1, pt *const *at, const unsigned char *only, const char *pre, double w, double tol) {
    const drawing *d = key ? g->B : g->A;
    const char *layer = "";
    for (int i = i0; i < i1; i++) {
        skin *z = g->fills[key][i];
        const b1u_svg_shape *s = &d->sh[z->shape];
        const pt *q = at[i];
        if (!z->n || (only && !only[i])) continue;
        const char *name = layer_of(s);
        if (strcmp(layer, name)) {
            if (layer[0]) sb_str(sb, "</g>\n");
            layer = name, sb_printf(sb, "<g id=\"%s%s\">\n", pre, layer);
        }
        const int shades = put_shades(g, sb, key, z, w);
        sb_str(sb, "<path d=\"");
        for (int r = 0; r < z->nr; r++) {
            int a = z->r0[r], n = z->r0[r + 1] - a;
            memcpy(g->pin, z->pin + a, (size_t)n);
            fit_points(q + a, g->pin, n, 1, 0, tol, &g->bz);
            put_beziers(sb, &g->bz, 1);
        }
        sb_str(sb, "\""), put_skin_paint(g, sb, key, z, w, shades);
        if (s->evenodd && !z->f) sb_str(sb, " fill-rule=\"evenodd\""); /* (a solid's outlines run round it all one way) */
        sb_str(sb, "/>\n");
    }
    if (layer[0]) sb_str(sb, "</g>\n");
    return 0;
}

/* a line in ink through the points q, as wide as w has it at each: its outline, both sides set off by
 * half the width there and round ends, with its middle and its widths beside it, as the tracer draws it */
static int put_wide(gap *g, sbuf *sb, const pt *q, const double *w, int n, int closed, const double *rgba, double tol) {
    if (n < 2) return 0;
    /* its middle, evenly walked: points, the way it runs there, lengths */
    double *at = g->skw + n + 4, L = 0, walk = 0.45 * g->step;
    at[0] = 0;
    for (int i = 1; i < n + (closed ? 1 : 0); i++) at[i] = L += plen(psub(q[i % n], q[i - 1]));
    if (L <= 1e-9) return 0;
    memset(g->pin, 0, (size_t)n);
    fit_points(q, g->pin, n, closed, 0, tol, &g->bz);
    int cap = 0, m = 0, rc = -1, k = 0;
    for (int b = 0; b < g->bz.n; b++) {
        const pt *z = g->bz.b[b].p;
        cap += (int)((plen(psub(z[1], z[0])) + plen(psub(z[2], z[1])) + plen(psub(z[3], z[2]))) / walk) + 8;
    }
    if (!cap) return 0;
    pt *p = malloc(sizeof(pt) * (size_t)cap * 10), *t = p + cap, *side[2] = {p + 2 * cap, p + 6 * cap};
    double *s = malloc(sizeof(double) * (size_t)cap);
    uint8_t *pin = malloc(4 * (size_t)cap);
    bezv sv = {0};
    if (!p || !s || !pin) goto done;
    for (int b = 0; b < g->bz.n; b++) {
        const pt *z = g->bz.b[b].p;
        int line = g->bz.b[b].line;
        double l = line ? plen(psub(z[3], z[0])) : plen(psub(z[1], z[0])) + plen(psub(z[2], z[1])) + plen(psub(z[3], z[2]));
        int c = (int)ceil(l / walk);
        if (c < 2) c = 2;
        for (int i = 0; i <= c; i++, m++) {
            double x = (double)i / c, y = 1 - x;
            p[m] = line ? plerp(z[0], z[3], x) : bez_at(z, x);
            pt d = line ? psub(z[3], z[0]) : padd(padd(pmul(psub(z[1], z[0]), y * y), pmul(psub(z[2], z[1]), 2 * y * x)), pmul(psub(z[3], z[2]), x * x));
            if (plen(d) < 1e-6) d = i < c ? psub(line ? z[3] : bez_at(z, (double)(i + 1) / c), p[m]) : psub(p[m], p[m - 1]);
            t[m] = pnorm(d);
            s[m] = m ? s[m - 1] + plen(psub(p[m], p[m - 1])) : 0;
        }
    }
    sb_str(sb, "<path");
    put_paint(sb, "fill", rgba);
    sb_str(sb, " data-mid=\""), put_beziers(sb, &g->bz, closed), sb_str(sb, "\" data-width=\"");
    int nw = 2 + (int)(L / (3.3 * g->step));
    if (nw > 400) nw = 400;
    for (int i = 0, j = 0; i < nw; i++) {
        double x = L * i / (nw - 1);
        while (j + 2 < n + (closed ? 1 : 0) && at[j + 1] < x) j++;
        double f = at[j + 1] > at[j] ? clampd((x - at[j]) / (at[j + 1] - at[j]), 0, 1) : 0;
        if (i) sb_str(sb, " ");
        sb_num(sb, w[j] + (w[(j + 1) % n] - w[j]) * f);
    }
    /* its two sides; at a corner, round the outer one */
    int ns = 0;
    double h0 = 0, h1 = 0;
    for (int i = 0; i < m; i++) {
        double x = s[m - 1] > 0 ? s[i] / s[m - 1] * L : 0;
        while (k + 2 < n + (closed ? 1 : 0) && at[k + 1] < x) k++;
        double f = at[k + 1] > at[k] ? clampd((x - at[k]) / (at[k + 1] - at[k]), 0, 1) : 0, h = 0.5 * (w[k] + (w[(k + 1) % n] - w[k]) * f);
        pt nn = P(-t[i].y, t[i].x);
        if (!i) h0 = h;
        h1 = h;
        if (i && s[i] - s[i - 1] < 1e-9) {
            pt o = P(-t[i - 1].y, t[i - 1].x);
            double c = pdot(o, nn);
            int ks = c > 0.94 ? 0 : c > 0.5 ? 1 : c > -0.3 ? 2 : 3;
            for (int z = 1; z <= ks && ns < 4 * cap; z++, ns++) {
                pt mix = pnorm(padd(pmul(o, (double)(ks + 1 - z)), pmul(nn, (double)z)));
                side[0][ns] = padd(p[i], pmul(mix, h)), side[1][ns] = psub(p[i], pmul(mix, h));
            }
        }
        if (ns < 4 * cap) side[0][ns] = padd(p[i], pmul(nn, h)), side[1][ns] = psub(p[i], pmul(nn, h)), ns++;
    }
    sb_str(sb, "\" d=\"");
    pt a0 = side[0][0], b1 = side[1][ns - 1];
    for (int z = 0; z < 2; z++) {
        pt *e = side[z];
        int u = 0;
        for (int i = 0; z && 2 * i < ns - 1; i++) { /* back along the other side */
            pt x = e[i];
            e[i] = e[ns - 1 - i], e[ns - 1 - i] = x;
        }
        for (int i = 0; i < ns; i++) /* places that fell on one another are one */
            if (!u || pd2(e[i], e[u - 1]) > 1e-6) e[u++] = e[i];
        if (closed && u > 2 && pd2(e[0], e[u - 1]) < 1e-6) u--;
        if (u < 2) e[1] = e[0], u = 2;
        memset(pin, 0, (size_t)u);
        fit_points(e, pin, u, closed, 0, 0.6 * tol, &sv);
        if (closed) {
            put_beziers(sb, &sv, 1);
            continue;
        }
        if (!z) sb_str(sb, "M"), put_pt(sb, e[0]);
        for (int i = 0; i < sv.n; i++) put_bezier(sb, &sv.b[i]);
        /* round the end, to where the other side starts */
        pt d = z ? pmul(t[0], -1) : t[m - 1], a = e[u - 1], b = z ? a0 : b1;
        double r = 4.0 / 3 * (z ? h0 : h1);
        bez cp = {{a, padd(a, pmul(d, r)), padd(b, pmul(d, r)), b}, 0};
        put_bezier(sb, &cp);
    }
    sb_str(sb, closed ? "\"/>\n" : "Z\"/>\n");
    rc = 0;
done:
    free(p), free(s), free(pin), free(sv.b);
    return rc;
}

/* whether a line's end, sample i of track t, is at the frame's edge in the key of this half of the move, and
 * the line goes on past it: in the other key it ends there too, or goes on, or is not */
static int runs_out(const gap *g, const track *t, int i, int half) {
    const drawing *D = half ? g->B : g->A, *E = half ? g->A : g->B;
    int side = at_edge(D, half ? t->pb[i] : t->pa[i], 0.9), sh = half ? t->sa : t->sb;
    if (!side || t->kind != TK_PAIR || sh < 0) return side;
    pt q = half ? t->pa[i] : t->pb[i];
    if (at_edge(E, q, 0.9)) return side;
    for (int r = E->sp0[sh]; r < E->sp0[sh + 1]; r++) {
        const subp *l = &E->sp[r];
        if (!l->closed && (pd2(l->p[0], q) < 9 * g->step * g->step || pd2(l->p[l->n - 1], q) < 9 * g->step * g->step)) return 0;
    }
    return side;
}

/* the same for a point of a strand */
static int strand_out(const gap *g, const strand *z, int key, int i) {
    int side = at_edge(key ? g->B : g->A, z->p[i], 0.9);
    return !side || z->tk[i] < 0 ? side : runs_out(g, &g->tv.t[z->tk[i]], z->tu[i] < 0.5 ? z->tj[i] : (z->tj[i] + 1) % g->tv.t[z->tk[i]].n, key) ? side : 0;
}

/* the colours of a drawing of a move between keys in ink: where the points of each key's skins are in it (at, all in
 * q); per cell, 1 + the skin of the key whose half of the move it is on top there (own), 0 where they leave the
 * drawing bare; 1 + the other key's skin that shows there where they do (oth); which of the other key's skins show in such places
 * (show). And what has come in at the frame's edge (in, on a grid with PADS more cells on every side: 1 there, 2 round it, where
 * something of the key's is over it): what is in front there is as the other key has it; which skins of its that takes (edge) */
enum { PADS = 6 };
typedef struct {
    pt *q[2], **at[2];
    int *own, *oth, w, h, come;
    double cs;
    unsigned char *in, *show, *edge;
} inkdraw;

static void inkdraw_free(inkdraw *D) {
    for (int key = 0; key < 2; key++) free(D->q[key]), free(D->at[key]);
    free(D->own), free(D->oth), free(D->in), free(D->show), free(D->edge);
}

/* Where a key's drawing is cut by the frame and what is on it goes further in, nothing is drawn beyond the cut: the cells the
 * cuts of a key's skins, i0 to i1, have come over since the key, to val */
static int skins_come(const gap *g, int key, int i0, int i1, pt *const *at, int *cell, int w, int h, double cs, int val) {
    const drawing *D = key ? g->B : g->A;
    const float *v = D->info.viewbox;
    const double near = EDGE_NEAR * g->step, m = 4 * g->step;
    int most = 0, rc = -1;
    for (int i = i0; i < i1; i++) most = g->fills[key][i]->n > most ? g->fills[key][i]->n : most;
    pt *ring = malloc(sizeof(pt) * 2 * ((size_t)most + 1));
    unsigned char *in = malloc((size_t)most + 1);
    if (!ring || !in) goto done;
    for (int i = i0; i < i1; i++) {
        const skin *z = g->fills[key][i];
        for (int r = 0; r < z->nr; r++) {
            const int a = z->r0[r], n = z->r0[r + 1] - a;
            const pt *p = z->p + a, *q = at[i] + a;
            int st = -1;
            for (int j = 0; j < n; j++) {
                const int side = at_edge(D, p[j], 0.3);
                in[j] = (unsigned char)((side & 1 && q[j].x > v[0] + near ? 1 : 0) | (side & 2 && q[j].x < v[0] + v[2] - near ? 2 : 0) |
                                        (side & 4 && q[j].y > v[1] + near ? 4 : 0) | (side & 8 && q[j].y < v[1] + v[3] - near ? 8 : 0));
                if (!in[j]) st = j;
            }
            if (st < 0) st = 0;
            for (int c = 0; c < n;) {
                int j = (st + c) % n, e = c, k = 0;
                while (e + 1 < n && in[(st + e) % n] & in[(st + e + 1) % n]) e++;
                for (int x = c; x <= e && e > c; x++, k++) {
                    j = (st + x) % n;
                    ring[k] = P(p[j].x + (in[j] & 1 ? -m : in[j] & 2 ? m : 0), p[j].y + (in[j] & 4 ? -m : in[j] & 8 ? m : 0));
                }
                for (int x = e; x >= c && e > c; x--, k++) ring[k] = q[(st + x) % n];
                if (k && fill_shape(cell, w, h, v[0], v[1], cs, &ring, &k, 1, 0, val)) goto done;
                c = e + 1;
            }
        }
    }
    rc = 0;
done:
    free(ring), free(in);
    return rc;
}

/* Where a figure goes from what is behind it, or lines part, the key's colours leave a hole: what is there is in the
 * other key, so its colours that show there, where they are by now, go under them; what lies behind first. What comes in at
 * the frame's edge, where the key's drawing was cut, is the other key's drawing too: its colours one on the other as it
 * has them, and its lines; what of that is in front goes over what lies behind here as well */
static int inkdraw_make(gap *g, int half, inkdraw *D) {
    const float *vb = g->A->info.viewbox;
    int rc = -1;
    memset(D, 0, sizeof *D);
    D->cs = 0.5 * g->step;
    while ((double)vb[2] * vb[3] > 4e6 * D->cs * D->cs) D->cs *= 2;
    const int w = D->w = (int)ceil(vb[2] / D->cs), h = D->h = (int)ceil(vb[3] / D->cs), nb = g->nback[!half], nf = g->nfills[!half], W = w + 2 * PADS;
    const size_t nc = (size_t)w * h;
    int *oth = D->oth = calloc(nc, sizeof(int)), *nat = calloc(nc, sizeof(int)), *come = calloc(nc, sizeof(int));
    D->own = calloc(nc, sizeof(int)), D->in = calloc((size_t)W * (h + 2 * PADS), 1), D->show = calloc((size_t)nf + 1, 1), D->edge = calloc((size_t)nf + 1, 1);
    if (!D->own || !oth || !nat || !come || !D->in || !D->show || !D->edge) goto done;
    for (int key = 0; key < 2; key++) {
        int tot = 0, n = g->nfills[key];
        for (int i = 0; i < n; i++) tot += g->fills[key][i]->n;
        D->q[key] = malloc(sizeof(pt) * (size_t)(tot + 1)), D->at[key] = malloc(sizeof(pt *) * (size_t)(n + 1));
        if (!D->q[key] || !D->at[key]) goto done;
        for (int i = 0, o = 0; i < n; i++) {
            skin *z = g->fills[key][i];
            pt *q = D->at[key][i] = D->q[key] + o;
            o += z->n;
            if (z->f) memcpy(q, g->pos + g->pos0[z->rim], sizeof(pt) * (size_t)z->n);
            else skin_place(g, z, key, q, g->skq, g->vis);
            skin_edge(g, z, key, q);
        }
    }
    const int kb = g->nback[half], kf = g->nfills[half];
    if (skins_grid(g, half, 0, kf, 0, D->at[half], D->own, w, h, D->cs) || skins_grid(g, !half, nb, nf, 1, D->at[!half], oth, w, h, D->cs) ||
        skins_grid(g, !half, 0, nb, 0, D->at[!half], oth, w, h, D->cs) || skins_grid(g, !half, 0, nf, 0, D->at[!half], nat, w, h, D->cs) ||
        skins_come(g, half, 0, kb, D->at[half], come, w, h, D->cs, 1) || skins_come(g, half, kb, kf, D->at[half], come, w, h, D->cs, 2))
        goto done;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const int c = y * w + x, front = nat[c] > nb, i = D->own[c];
            if (come[c] && nat[c] && (!i || (i <= kb && come[c] == 2 && front))) {
                oth[c] = nat[c];
                if (front) D->in[(y + PADS) * W + x + PADS] = 1, D->come = 1;
            }
        }
    for (int y = 0; y < h + 2 * PADS && D->come; y++) /* and on round that: past the frame, under what is over it, and to where it ends */
        for (int x = 0; x < W; x++) {
            const int X = x - PADS, Y = y - PADS, out = X < 0 || Y < 0 || X >= w || Y >= h, c = out ? 0 : Y * w + X;
            if (D->in[y * W + x] == 1 || (!out && D->own[c] <= kb && nat[c] > nb)) continue;
            int by = 0;
            for (int b = y > 3 ? y - 3 : 0; b <= y + 3 && b < h + 2 * PADS && !by; b++)
                for (int a = x > 3 ? x - 3 : 0; a <= x + 3 && a < W && !by; a++) by = D->in[b * W + a] == 1;
            if (by) D->in[y * W + x] = 2;
        }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const int c = y * w + x, in = D->in[(y + PADS) * W + x + PADS] == 1;
            if (D->own[c] && !in) continue;
            for (int b = y > 0 ? y - 1 : 0; b <= y + 1 && b < h; b++)
                for (int a = x > 0 ? x - 1 : 0; a <= x + 1 && a < w; a++) {
                    const int k = (in ? nat : oth)[b * w + a] - 1;
                    if (k >= 0) (in && k >= nb ? D->edge : D->show)[k] = 1;
                }
        }
    rc = 0;
done:
    free(nat), free(come);
    return rc;
}

/* those of the other key's skins that have come in at the frame's edge, as far as they have (D->in) */
static int put_come(gap *g, sbuf *sb, int key, const inkdraw *D, double turn, double tol) {
    enum { FAR = 2 };
    const int W = D->w + 2 * PADS, H = D->h + 2 * PADS;
    const float *vb = g->A->info.viewbox;
    const double cs = D->cs, x0 = vb[0] - PADS * cs, y0 = vb[1] - PADS * cs;
    const size_t nc = (size_t)W * H;
    const char *layer = "";
    int rc = -1;
    if (!D->come) return 0;
    double *f = malloc(sizeof(double) * 2 * nc), *edge = f ? f + nc : NULL;
    int *in = malloc(sizeof(int) * nc);
    if (!f || !in) goto done;
    for (size_t c = 0; c < nc; c++) edge[c] = D->in[c] ? -0.5 : 0.5;
    for (int i = g->nback[key]; i < g->nfills[key]; i++) {
        const skin *z = g->fills[key][i];
        const pt *q = D->at[key][i];
        if (!z->n || !D->edge[i]) continue;
        /* how far each cell is from its outline, less than nothing in it, or from what has come in, whichever is more */
        memset(in, 0, sizeof(int) * nc);
        for (size_t c = 0; c < nc; c++) f[c] = FAR;
        for (int r = 0; r < z->nr; r++) {
            const int a = z->r0[r], n = z->r0[r + 1] - a;
            for (int j = 0; j < n; j++) {
                const pt u = pmul(psub(q[a + j], P(x0, y0)), 1 / cs), v = pmul(psub(q[a + (j + 1) % n], P(x0, y0)), 1 / cs), t = psub(v, u);
                const double l2 = pdot(t, t);
                const double bx = fmin(u.x, v.x) - FAR - 1, ex = fmax(u.x, v.x) + FAR, by = fmin(u.y, v.y) - FAR - 1, ey = fmax(u.y, v.y) + FAR;
                if (!(ex >= 0 && ey >= 0 && bx < W && by < H)) continue;
                for (int y = by > 0 ? (int)by : 0; y < H && y <= ey; y++)
                    for (int x = bx > 0 ? (int)bx : 0; x < W && x <= ex; x++) {
                        const pt o = psub(P(x + 0.5, y + 0.5), u), e = psub(o, pmul(t, l2 > 0 ? clampd(pdot(o, t) / l2, 0, 1) : 0));
                        f[(size_t)y * W + x] = fmin(f[(size_t)y * W + x], plen(e));
                    }
            }
        }
        const b1u_svg_shape *s = &(key ? g->B : g->A)->sh[z->shape];
        pt **ring = malloc(sizeof(pt *) * (size_t)(z->nr + 1));
        int *rn = malloc(sizeof(int) * (size_t)(z->nr + 1)), bad = !ring || !rn, any = 0;
        for (int r = 0; r < z->nr && !bad; r++) ring[r] = D->at[key][i] + z->r0[r], rn[r] = z->r0[r + 1] - z->r0[r];
        bad = bad || fill_shape(in, W, H, x0, y0, cs, ring, rn, z->nr, !z->f && s->evenodd, 1);
        free(ring), free(rn);
        if (bad) goto done;
        for (size_t c = 0; c < nc; c++) f[c] = fmax(in[c] ? -fmax(f[c], 1e-6) : fmax(f[c], 1e-6), edge[c]), any |= f[c] < 0;
        if (!any) continue;
        const char *name = layer_of(s);
        if (strcmp(layer, name)) {
            if (layer[0]) sb_str(sb, "</g>\n");
            layer = name, sb_printf(sb, "<g id=\"behind-%s\">\n", layer);
        }
        const int shades = put_shades(g, sb, key, z, turn);
        sb_str(sb, "<path d=\"");
        if (put_zero_loops(g, sb, f, W, H, x0, y0, cs, tol)) goto done;
        sb_str(sb, "\""), put_skin_paint(g, sb, key, z, turn, shades), sb_str(sb, "/>\n");
    }
    rc = 0;
done:
    if (layer[0]) sb_str(sb, "</g>\n");
    free(f), free(in);
    return rc;
}

/* Where neither key's colours are (what two things that part leave bare was in sight in neither key, or a colour is torn) the
 * drawing shows what is beside it: under it all goes the colour that is nearest, what lies behind sooner than what is in front, by
 * two sample spacings, and that sooner than a solid. A patch for each place of one colour, its edge under what is round it */
static int put_holes(gap *g, sbuf *sb, int half, const inkdraw *D, double turn, double tol) {
    enum { LATER = 4, LAST = 2 * LATER, OVER = 2, PAD = OVER + 3 };
    const int w = D->w, h = D->h;
    const size_t nc = (size_t)w * h;
    const float *vb = g->A->info.viewbox;
    int bare = 0, rc = -1, any = 0;
    for (size_t c = 0; c < nc; c++) bare += !D->own[c] && !D->oth[c];
    if (!bare) return 0;
    /* of: whose colour each cell has: 1 + the skin of the key whose half it is, or minus that of the other key's; from: where from */
    int *of = calloc(nc, sizeof(int)), *from = malloc(sizeof(int) * nc), *q = malloc(sizeof(int) * 4 * ((size_t)bare + 1)), *next = q ? q + 2 * ((size_t)bare + 1) : NULL, n = 0, m;
    unsigned char *was = calloc(nc, 1);
    double *f = NULL;
    size_t capf = 0;
    if (!of || !from || !q || !was) goto done;
    for (size_t c = 0; c < nc; c++) of[c] = D->own[c] ? D->own[c] : -D->oth[c], was[c] = of[c] != 0;
    for (int d = 0, left = bare; left > 0; d++) {
        for (int y = 0; y < h && (!d || d == LATER || d == LAST); y++) /* those beside a cell that has one */
            for (int x = 0; x < w; x++) {
                const int c = y * w + x;
                if (was[c]) continue;
                for (int e = 0; e < 4 && !of[c]; e++) {
                    const int a = x + (e == 0) - (e == 1), b = y + (e == 2) - (e == 3), o = b * w + a;
                    if (a < 0 || b < 0 || a >= w || b >= h || !was[o]) continue;
                    const int key = of[o] > 0 ? half : !half, i = abs(of[o]) - 1;
                    if ((g->fills[key][i]->f ? LAST : i >= g->nback[key] ? LATER : 0) != d) continue;
                    of[c] = of[o], from[c] = o, q[n++] = c, left--;
                }
            }
        if (!n && d >= LAST) break;
        m = 0;
        for (int j = 0; j < n; j++) /* and on from there */
            for (int e = 0; e < 4; e++) {
                const int x = q[j] % w + (e == 0) - (e == 1), y = q[j] / w + (e == 2) - (e == 3), o = y * w + x;
                if (x < 0 || y < 0 || x >= w || y >= h || of[o]) continue;
                of[o] = of[q[j]], from[o] = from[q[j]], next[m++] = o, left--;
            }
        int *sw = q;
        q = next, next = sw, n = m;
    }
    if (next < q) q = next;
    for (size_t s = 0; s < nc; s++) {
        if (was[s] || !of[s]) continue;
        int x0 = w, x1 = 0, y0 = h, y1 = 0, k = 0, key = of[s] > 0 ? half : !half;
        const skin *z = g->fills[key][abs(of[s]) - 1];
        const b1u_svg_shape *sh = &(key ? g->B : g->A)->sh[z->shape];
        q[k++] = (int)s, was[s] = 1;
        for (int j = 0; j < k; j++) {
            const int x = q[j] % w, y = q[j] / w;
            x0 = x < x0 ? x : x0, x1 = x > x1 ? x : x1, y0 = y < y0 ? y : y0, y1 = y > y1 ? y : y1;
            for (int e = 0; e < 4; e++) {
                const int a = x + (e == 0) - (e == 1), b = y + (e == 2) - (e == 3), o = b * w + a;
                if (a < 0 || b < 0 || a >= w || b >= h || was[o] || of[o] != of[s]) continue;
                was[o] = 1, q[k++] = o;
            }
        }
        const int W = x1 - x0 + 1 + 2 * PAD, H = y1 - y0 + 1 + 2 * PAD;
        if ((size_t)W * H > capf) {
            free(f);
            if (!(f = malloc(sizeof(double) * (capf = (size_t)W * H)))) goto done;
        }
        for (int i = 0; i < W * H; i++) f[i] = OVER + 1.5; /* how far each cell of a window round it is from it, less what it goes on under the rest */
        for (int j = 0; j < k; j++) {
            const int x = q[j] % w - x0 + PAD, y = q[j] / w - y0 + PAD;
            for (int b = -OVER - 1; b <= OVER + 1; b++)
                for (int a = -OVER - 1; a <= OVER + 1; a++) f[(y + b) * W + x + a] = fmin(f[(y + b) * W + x + a], sqrt(a * a + b * b));
        }
        for (int i = 0; i < W * H; i++) f[i] -= OVER + 0.25;
        const pt at = P(vb[0] + (from[s] % w + 0.5) * D->cs, vb[1] + (from[s] / w + 0.5) * D->cs);
        const simil back = sim_back(&z->sim);
        double c[4];
        fill_at(sh, sh->nstop ? sim_apply(&back, at) : at, c);
        for (int i = 0; i < 3; i++) c[i] += (key == half ? turn : 1 - turn) * z->dc[i];
        if (!any) sb_str(sb, "<g id=\"under-areas\">\n"), any = 1;
        sb_str(sb, "<path d=\"");
        if (put_zero_loops(g, sb, f, W, H, vb[0] + (x0 - PAD) * D->cs, vb[1] + (y0 - PAD) * D->cs, D->cs, tol)) goto done;
        sb_str(sb, "\""), put_paint(sb, "fill", c), sb_str(sb, "/>\n");
    }
    rc = 0;
done:
    if (any) sb_str(sb, "</g>\n");
    free(of), free(from), free(q), free(was), free(f);
    return rc;
}

/* whether a line shows where the colours leave the drawing bare: a sample of those drawn (vis) */
static int line_bare(const gap *g, const inkdraw *D, const pt *q, const unsigned char *vis, int n) {
    const float *vb = g->A->info.viewbox;
    for (int i = 0; i < n; i++) {
        double x = floor((q[i].x - vb[0]) / D->cs), y = floor((q[i].y - vb[1]) / D->cs);
        if (vis[i] && x >= 0 && y >= 0 && x < D->w && y < D->h && !D->own[(size_t)y * D->w + (size_t)x]) return 1;
    }
    return 0;
}

/* whether a place in the drawing is in what has come in at the frame's edge */
static int cell_in(const gap *g, const inkdraw *D, pt q) {
    const float *vb = g->A->info.viewbox;
    const int W = D->w + 2 * PADS, H = D->h + 2 * PADS;
    double x = floor((q.x - vb[0]) / D->cs) + PADS, y = floor((q.y - vb[1]) / D->cs) + PADS;
    return x >= 0 && y >= 0 && x < W && y < H && D->in[(size_t)y * W + (size_t)x];
}

/* a line of the other key's: only what of it comes in at the frame's edge is drawn (vis), and a little on, under the key's
 * colours and past the edge. Returns how many samples that is */
static int line_come(const gap *g, const inkdraw *D, const pt *q, unsigned char *vis, int n, int closed) {
    enum { ON = 2 };
    int nv = 0;
    for (int i = 0; i < n; i++) vis[i] = (unsigned char)((vis[i] & 5) | (vis[i] & 1 && cell_in(g, D, q[i]) ? 16 : 0));
    for (int i = 0; i < n; i++) {
        int in = 0;
        for (int e = -ON; e <= ON && !in; e++) {
            int j = i + e;
            if (closed) j = (j % n + n) % n;
            in = j >= 0 && j < n && vis[j] & 16;
        }
        if (vis[i] & 1 && in) vis[i] |= 32, nv++;
    }
    for (int i = 0; i < n; i++) vis[i] = (unsigned char)((vis[i] & 4) | (vis[i] & 32 ? 1 : 0));
    return nv;
}

/* which samples of the tracks a lid leaves in the drawing at u */
static void tracks_visible(gap *g, double uc) {
    for (int k = 0; k < g->tv.n; k++) {
        const track *t = &g->tv.t[k];
        unsigned char *v = g->tvis + g->pos0[k];
        if (!g->drawn[k] || t->rim) memset(v, t->rim, (size_t)t->n);
        else if (t->who) under_visible(t, g->pos + g->pos0[k], &g->lc[t->eye], uc, v);
        else if (t->kind != TK_PAIR) one_key_visible(t, uc, v);
        else memset(v, 1, (size_t)t->n);
    }
}

/* the lines of a drawing of a move between keys in ink: those of the key whose half of it that is, on what lies
 * behind or the others; or, of what lies behind, what the other key alone has (that goes under it all), where it
 * shows (D); or those of the other key that come in at the frame's edge with what they are on */
enum { LN_FRONT, LN_BEHIND, LN_UNDER, LN_EDGE };

/* whether a point of a line is of those (and, tier not 0, on that) */
static int strand_with(const strand *z, int i, int which, int tier) {
    int behind = z->how[i] == GO_BEHIND || z->how[i] == GO_OWN;
    if (tier && (z->tr ? z->tr[i] : 1) != tier) return 0;
    return which == LN_UNDER ? behind : (behind && !(z->up && z->up[i])) == (which == LN_BEHIND);
}

static int put_ink_lines(gap *g, sbuf *sb, double uc, int which, int tier, const inkdraw *D, double tol) {
    const int half = uc >= 0.5, key = which >= LN_UNDER ? !half : half;
    const drawing *d = key ? g->B : g->A;
    int any = 0, most = 0, rc = -1;
    if (which == LN_FRONT && tier == 1) sb_str(sb, "<g id=\"lines\">\n"), any = 1;
    else if (which != LN_FRONT && !g->back) return 0;
    for (int i = 0; i < g->nst[key]; i++) most = g->st[key][i].n > most ? g->st[key][i].n : most;
    pt *q = malloc(sizeof(pt) * (size_t)(most + 1));
    double *w = malloc(sizeof(double) * (size_t)(most + 1));
    if (!q || !w) goto done;
    for (int si = 0; si < g->nst[key]; si++) {
        const strand *z = &g->st[key][si];
        unsigned char *v = g->vis;
        const int n = z->n;
        int some = 0;
        for (int i = 0; i < n && !some; i++) some = strand_with(z, i, which, tier);
        if (!some) continue;
        int nv = strand_place(g, z, key, uc, which == LN_UNDER ? 1 : which == LN_EDGE ? 2 : 0, q, w, v);
        if (z->at && which != LN_UNDER) strand_whole(g, z, q, v);
        if (which == LN_EDGE) nv = line_come(g, D, q, v, n, z->closed);
        if ((z->bl || (tier && z->tr)) && nv > 0) { /* what of it goes over what is in front, or under it, or on another tier */
            nv = 0;
            for (int i = 0; i < n; i++) {
                if (!strand_with(z, i, which, tier)) v[i] = (unsigned char)(v[i] & 1 ? 8 | (v[i] & 4) : v[i] & 4);
                nv += v[i] & 1;
            }
        }
        if (nv <= 0 || (which == LN_UNDER && !line_bare(g, D, q, v, n))) continue;
        double c[4];
        for (int k = 0; k < 4; k++) c[k] = d->sh[z->shape].stroke_rgba[k] + (z->oc[k] - d->sh[z->shape].stroke_rgba[k]) * (key ? 1 - uc : uc);
        if (!any && which == LN_FRONT) sb_printf(sb, "<g id=\"over-%d-lines\">\n", tier), any = 1;
        if (!any) sb_printf(sb, "<g id=\"%s-lines\">\n", which == LN_UNDER ? "under" : "behind"), any = 1;
        int s = 0, whole = z->closed && nv == n;
        for (int i = 0; i < n && whole; i++) whole = !(v[i] & 4);
        while (z->closed && !whole && s < n && v[s] == 1) s++; /* a closed one is opened where it is hidden or torn */
        if (z->closed && !whole) s = (s + 1) % n;
        for (int a = 0; a < n;) { /* each run of it, to half way to the hidden point beside it (run_end) */
            int e = a, m = 1, i = (s + a) % n;
            if (!(v[i] & 1)) {
                a++;
                continue;
            }
            while (e + 1 < n && (v[(s + e) % n] & 5) == 1 && (v[(s + e + 1) % n] & 1)) e++;
            int last = (s + e) % n;
            if (e > a) { /* (g->sub[0] is left for what goes before the first) */
                int b = (i - 1 + n) % n, f = (last + 1) % n;
                if (!whole && (z->closed || a > 0) && !(v[b] & 4)) g->skw[m] = v[b] & 8 ? w[b] : w[i], g->sub[m++] = v[b] & 8 ? q[b] : run_end(q[(i + 1) % n], q[i], q[b]);
                for (int y = a; y <= e; y++) g->skw[m] = w[(s + y) % n], g->sub[m++] = q[(s + y) % n];
                if (!whole && (z->closed || e < n - 1) && !(v[last] & 4)) g->skw[m] = v[f] & 8 ? w[f] : w[last], g->sub[m++] = v[f] & 8 ? q[f] : run_end(q[(last - 1 + n) % n], q[last], q[f]);
                int m0 = 1;
                for (int x = 0; x < 2 && !z->closed && (which == LN_FRONT || which == LN_UNDER); x++) { /* an end at the frame's edge goes on past it, or to where the other key goes on with it */
                    int side = strand_out(g, z, key, x ? last : i), k0 = x ? m - 1 : m0, o = x ? k0 - 4 : k0 + 4;
                    if (!side) continue;
                    pt y = pnorm(psub(g->sub[k0], g->sub[o < m0 ? m0 : o > m - 1 ? m - 1 : o]));
                    double l = to_edge(d, g->sub[k0], y, side, 1 + g->skw[k0]);
                    if (l <= g->step || cell_in(g, D, padd(g->sub[k0], pmul(y, 2 * g->step)))) continue;
                    if (x) g->skw[m] = g->skw[k0], g->sub[m++] = padd(g->sub[k0], pmul(y, l));
                    else m0 = 0, g->skw[0] = g->skw[k0], g->sub[0] = padd(g->sub[k0], pmul(y, l));
                }
                if (put_wide(g, sb, g->sub + m0, g->skw + m0, m - m0, whole, c, tol)) goto done;
            }
            a = e + 1;
        }
    }
    rc = 0;
done:
    if (any) sb_str(sb, "</g>\n");
    free(q), free(w);
    return rc;
}

/* a drawing of a move between keys in ink, its lines placed (lines_place): what neither key has a colour for, and what the other alone has of what shows;
 * what lies behind, with its lines; and what is in front, tier by tier, its colours and the lines on them */
static int put_ink(gap *g, sbuf *sb, double u, double tol) {
    double uc = clampd(u, 0, 1), w = uc >= 0.5 ? 1 - uc : uc;
    int half = uc >= 0.5, nb = g->nback[half];
    inkdraw D;
    g->npaint = 0, tracks_visible(g, uc);
    if (strands_at(g, half, uc, 1) || strands_at(g, !half, uc, 0)) return -1;
    int bad = inkdraw_make(g, half, &D) || put_holes(g, sb, half, &D, w, tol) ||
              put_skins(g, sb, !half, g->nback[!half], g->nfills[!half], D.at[!half], D.show, "under-", 1 - w, tol) ||
              put_skins(g, sb, !half, 0, g->nback[!half], D.at[!half], D.show, "under-", 1 - w, tol) || put_ink_lines(g, sb, uc, LN_UNDER, 0, &D, tol) ||
              put_skins(g, sb, half, 0, nb, D.at[half], NULL, "behind-", w, tol) || put_ink_lines(g, sb, uc, LN_BEHIND, 0, &D, tol) ||
              put_come(g, sb, !half, &D, 1 - w, tol) || (D.come && put_ink_lines(g, sb, uc, LN_EDGE, 0, &D, tol));
    for (int t = 1; t <= g->ntier[half] && !bad; t++) {
        char pre[24] = "";
        if (t > 1) snprintf(pre, sizeof pre, "over-%d-", t);
        bad = put_skins(g, sb, half, g->tend[half][t - 1], g->tend[half][t], D.at[half], NULL, pre, w, tol) || put_ink_lines(g, sb, uc, LN_FRONT, t, &D, tol);
    }
    inkdraw_free(&D);
    return bad ? -1 : 0;
}

/* the in-between at u as SVG text */
static char *gap_frame(gap *g, double u, int arcs, pt shift, double tol, const char *note, size_t *len) {
    const drawing *A = g->A, *B = g->B;
    double uc = clampd(u, 0, 1);
    sbuf sb = {0};
    put_svg_open(&sb, A, note);
    if (A->bg >= 0) { /* the paper stays where it is */
        const b1u_svg_shape *s = &A->sh[A->bg];
        double c[4];
        lerp4(s->fill_rgba, B->bg >= 0 ? B->sh[B->bg].fill_rgba : s->fill_rgba, uc, c);
        sb_str(&sb, "<path d=\"");
        const subp *q = &A->sp[A->sp0[A->bg]];
        for (int i = 0; i < q->n - (q->closed ? 1 : 0); i++) {
            sb_str(&sb, i ? "L" : "M");
            put_pt(&sb, q->p[i]);
        }
        if (q->closed) sb_str(&sb, "Z");
        sb_str(&sb, "\"");
        put_paint(&sb, "fill", c);
        sb_str(&sb, "/>\n");
    }
    if (lines_place(g, u, uc >= 0.5, arcs, shift) || (A->kind ? put_ink(g, &sb, u, tol) : put_tone_layer(g, &sb, u, tol))) {
        free(sb.p);
        return NULL;
    }
    for (int oi = 0; oi < g->nline && !A->kind; oi++) {
        const track *t = &g->tv.t[g->order[oi]];
        int n = t->n;
        if (!g->drawn[g->order[oi]]) continue;
        const b1u_svg_shape *sa = t->sa >= 0 ? &A->sh[t->sa] : NULL, *sbs = t->sb >= 0 ? &B->sh[t->sb] : NULL;
        const b1u_svg_shape *base = sa ? sa : sbs;
        const pt *q = g->pos + g->pos0[g->order[oi]];
        int nv = t->who ? under_visible(t, q, &g->lc[t->eye], uc, g->cvis) : t->kind == TK_PAIR ? n : one_key_visible(t, uc, g->vis);
        for (int i = 0; i < n && t->who; i++) g->vis[i] = g->cvis[i];
        /* the paint, blended between the keys */
        double fc[4] = {0, 0, 0, 0}, scl[4] = {0, 0, 0, 0}, sw = 0;
        int fill = base->fill && t->closed, stroke = base->stroke != 0;
        if (t->kind == TK_PAIR && sa && sbs) {
            lerp4(sa->fill_rgba, sbs->fill ? sbs->fill_rgba : sa->fill_rgba, uc, fc);
            lerp4(sa->stroke_rgba, sbs->stroke ? sbs->stroke_rgba : sa->stroke_rgba, uc, scl);
            sw = sa->stroke_width + ((sbs->stroke ? sbs->stroke_width : sa->stroke_width) - sa->stroke_width) * uc;
        } else { /* one drawn for a line the other key's lid cuts has that one's look there */
            const b1u_svg_shape *o = t->lk < 0 ? base : t->kind == TK_APPEAR ? &A->sh[t->lk] : &B->sh[t->lk];
            double w = t->kind == TK_APPEAR ? uc : 1 - uc;
            if (!o->stroke) o = base;
            lerp4(base->fill_rgba, base->fill_rgba, 0, fc);
            lerp4(o->stroke_rgba, base->stroke_rgba, w, scl);
            sw = o->stroke_width + (base->stroke_width - o->stroke_width) * w;
        }
        /* a tone a lid has partly uncovered: its uncovered part filled, closed along the lid, and
         * its line drawn over that part alone; a line the second key draws as strokes of more than
         * one look (sk): drawn in as many parts, each turning to its own */
        int split = t->kind != TK_PAIR && nv < n && fill, looks = t->sk && stroke, wh = t->closed || (t->ring && uc < 0.5);
        int lo = !wh && uc >= 0.5 ? t->h0 : 0, hi = !wh && uc >= 0.5 ? t->t0 : n - 1;
        for (int part = 0, at = lo; looks ? part == 0 || at <= hi : part < 1 + (split && stroke); part++) {
            int pf = fill && part == 0, ps = stroke && (!(split || (looks && fill)) || part > 0);
            if (looks && ps) { /* the next look: the samples that turn to it */
                int r = t->sk[at] < 0 ? ~t->sk[at] : t->sk[at];
                const b1u_svg_shape *bs = &B->sh[r];
                for (int i = lo; i <= hi; i++) g->vis[i - lo] = (t->sk[i] == r || (t->sk[i] == ~r && uc < 0.5)) && (!t->who || g->cvis[i]);
                for (int seen = 1; seen && at <= hi;) {
                    seen = 0;
                    if (++at <= hi)
                        for (int i = lo; i < at && !seen; i++) seen = t->sk[i] == t->sk[at] || t->sk[i] == ~t->sk[at];
                }
                lerp4(sa->stroke_rgba, bs->stroke ? bs->stroke_rgba : sa->stroke_rgba, uc, scl);
                sw = sa->stroke_width + ((bs->stroke ? bs->stroke_width : sa->stroke_width) - sa->stroke_width) * uc;
            }
            sb_str(&sb, "<path d=\"");
            size_t mark = sb.n;
            if (looks && ps)
                put_visible(g, &sb, q + lo, hi - lo + 1, wh, 0, tol);
            else if (t->kind == TK_PAIR && !wh && !t->who) /* the ends one key has: in that key's half, whole */
                put_range(g, &sb, q, n, lo, hi, tol);
            else if (nv < n) /* the runs a lid has uncovered */
                put_visible(g, &sb, q, n, t->closed, split && part == 0, tol);
            else /* (the first key's ring whole and closed in its half) */
                put_run(g, &sb, q, n, wh, tol);
            if (sb.n == mark) { /* nothing drawn: take the element back */
                sb.n = mark - 9;
                sb.p[sb.n] = 0;
                continue;
            }
            sb_str(&sb, "\"");
            if (pf) {
                put_paint(&sb, "fill", fc);
                if (base->evenodd) sb_str(&sb, " fill-rule=\"evenodd\"");
            } else sb_str(&sb, " fill=\"none\"");
            if (ps) {
                put_paint(&sb, "stroke", scl);
                sb_str(&sb, " stroke-width=\"");
                sb_num(&sb, fmax(sw, 0.01));
                sb_str(&sb, "\"");
                static const char *CAP[3] = {"butt", "round", "square"}, *JOIN[3] = {"miter", "round", "bevel"};
                if (base->cap > 0 && base->cap < 3) sb_printf(&sb, " stroke-linecap=\"%s\"", CAP[base->cap]);
                if (base->join > 0 && base->join < 3) sb_printf(&sb, " stroke-linejoin=\"%s\"", JOIN[base->join]);
            }
            sb_str(&sb, "/>\n");
        }
    }
    sb_str(&sb, "</svg>\n");
    *len = sb.n;
    return sb.p;
}

/* ---------------------------------------------------------------- the public calls */

void b1u_ib_defaults(b1u_ib_opts *o) {
    memset(o, 0, sizeof *o);
    o->fps = 24;
    o->on = 2;
    o->ease = B1U_IB_SLOW_BOTH;
    o->ease_power = 2;
    o->match = B1U_IB_MATCH_AUTO;
    o->arcs = 1;
    o->tolerance = 0.1f;
    o->ground = 1;
}

static void stats_add(b1u_ib_stats *st, const gap *g) {
    if (!st) return;
    st->paired += g->npair;
    st->appearing += g->nappear;
    st->vanishing += g->nvanish;
    st->vertices += g->M.nv;
    st->links += g->M.nl;
    st->by_order += g->by_order;
}

/* the motion network, when keys like d are to be carried and it can be had: 1. 0: they go by lines. -1 with
 * err: they were to be carried and cannot be. */
static int to_carry(const b1u_ib_opts *o, const drawing *d, b1u_flow_net **m, char *err, size_t errn) {
    *m = NULL;
    if (o->by == B1U_IB_BY_LINES || (o->by != B1U_IB_BY_CARRY && !d->kind)) return 0;
    *m = b1u_flow_open(NULL, err, errn);
    if (*m) return 1;
    if (o->by == B1U_IB_BY_CARRY) return -1;
    if (err && errn) err[0] = 0;
    return 0;
}

/* what is said in a carried drawing about how it was made */
static void carried_note(const b1u_flow_net *m, char *out, size_t n, const char *what) {
    char name[64];
    snprintf(out, n, "%s: the nearer key, carried by the motion that %s finds between the two, and traced again", what, b1u_flow_about(m, "name", name, sizeof name));
}

char *b1u_ib_pair(const char *svg_a, size_t na, const char *svg_b, size_t nb, const b1u_ib_opts *o, float u, size_t *len,
                  b1u_ib_stats *st, char *err, size_t errn) {
    b1u_ib_opts def;
    if (!o) {
        b1u_ib_defaults(&def);
        o = &def;
    }
    if (err && errn) err[0] = 0;
    double t0 = b1u_now_ms();
    if (st) memset(st, 0, sizeof *st);
    drawing A, B;
    memset(&B, 0, sizeof B);
    if (drawing_load(&A, svg_a, na, "the first key", err, errn)) {
        drawing_free(&A);
        return NULL;
    }
    if (drawing_load(&B, svg_b, nb, "the second key", err, errn)) {
        drawing_free(&A), drawing_free(&B);
        return NULL;
    }
    drawing K[2] = {A, B};
    int bad = keys_ready(K, 2);
    A = K[0], B = K[1];
    if (bad) {
        drawing_free(&A), drawing_free(&B);
        if (err && errn) snprintf(err, errn, "out of memory");
        return NULL;
    }
    char note[128];
    snprintf(note, sizeof note, "an in-between by the B1U in-betweener, %d%% of the way from the first key to the second",
             (int)floor(u * 100 + 0.5));
    b1u_flow_net *net;
    int way = to_carry(o, &A, &net, err, errn);
    if (way) {
        char more[256];
        carried f = {.u = u, .note = more};
        if (way > 0) carried_note(net, more, sizeof more, note), way = carried_go(net, svg_a, na, svg_b, nb, A.kind != NULL, o->size, NULL, 0, &f, 1, o->threads, err, errn);
        b1u_flow_close(net);
        drawing_free(&A), drawing_free(&B);
        if (way) return NULL;
        if (len) *len = f.len;
        if (st) st->drawings = st->carried = 1, st->ms = b1u_now_ms() - t0;
        return f.svg;
    }
    gap g;
    char *out = NULL;
    if (!gap_build(&g, &A, &B, o, err, errn)) {
        out = gap_frame(&g, u, o->arcs, P(0, 0), o->tolerance > 0 ? o->tolerance : 0.1, note, len);
        stats_add(st, &g);
        if (st) st->drawings = 1;
    }
    gap_free(&g);
    drawing_free(&A), drawing_free(&B);
    if (st) st->ms = b1u_now_ms() - t0;
    return out;
}

/* the drawings written so far: their frames, and when they are to be laid over a ground themselves, and which are keys */
typedef struct {
    int *f, n, cap, keep, tcap, lcap, kcap;
    char **text;
    size_t *len;
    uint8_t *key;
} shelf;

static int put_file(const char *dir, int f, const char *text, size_t n, char *err, size_t errn) {
    char path[4096];
    snprintf(path, sizeof path, "%s/ib_%05d.svg", dir, f);
    if (text && !b1u_write_file(path, text, n)) return 0;
    snprintf(err, errn, "cannot write %s", path);
    return -1;
}

/* the drawing at frame f, into its file. 0, or -1 with err. */
static int put_drawing(shelf *s, const char *dir, int f, const char *text, size_t n, int key, char *err, size_t errn) {
    if (put_file(dir, f, text, n, err, errn)) return -1;
    int *nf = xgrow(s->f, &s->cap, s->n + 1, sizeof(int));
    if (!nf) return -1;
    s->f = nf;
    if (s->keep) {
        char **nt = xgrow(s->text, &s->tcap, s->n + 1, sizeof *nt);
        if (nt) s->text = nt;
        size_t *nl = xgrow(s->len, &s->lcap, s->n + 1, sizeof *nl);
        if (nl) s->len = nl;
        uint8_t *nk = xgrow(s->key, &s->kcap, s->n + 1, sizeof *nk);
        if (nk) s->key = nk;
        char *t = nt && nl && nk ? malloc(n + 1) : NULL;
        if (!t) return -1;
        memcpy(t, text, n), t[n] = 0;
        s->text[s->n] = t, s->len[s->n] = n, s->key[s->n] = (uint8_t)key;
    }
    s->f[s->n++] = f;
    return 0;
}

/* what stands still in the keys drawn once, and all the drawings laid over it */
static int lay_all(shelf *s, const char *dir, const b1u_ib_opts *o, int inked, b1u_ib_stats *st, char *err, size_t errn) {
    b1u_ground_opts go = {.size = o->size, .threads = o->threads, .inked = inked, .tell = s->key};
    b1u_ground_stats gs;
    if (b1u_ground(s->text, s->len, s->n, &go, &gs, err, errn)) return -1;
    for (int i = 0; i < s->n && gs.laid; i++)
        if (put_file(dir, s->f[i], s->text[i], s->len[i], err, errn)) return -1;
    if (st) st->laid = gs.laid, st->ground = gs.share;
    return 0;
}

int b1u_inbetween(const b1u_ib_key *keys, int n, const b1u_ib_opts *o, const char *dir, b1u_ib_stats *st, char *err, size_t errn) {
    b1u_ib_opts def;
    if (!o) {
        b1u_ib_defaults(&def);
        o = &def;
    }
    if (err && errn) err[0] = 0;
    double t0 = b1u_now_ms();
    if (st) memset(st, 0, sizeof *st);
    if (n < 2) {
        snprintf(err, errn, "in-betweens need two keys or more");
        return -1;
    }
    for (int i = 1; i < n; i++)
        if (keys[i].frame <= keys[i - 1].frame) {
            snprintf(err, errn, "key %d is at frame %d, not after key %d (frame %d)", i + 1, keys[i].frame, i, keys[i - 1].frame);
            return -1;
        }
    if (keys[0].frame < 0) {
        snprintf(err, errn, "frames start at 0");
        return -1;
    }
    int on = o->on >= 1 ? o->on : 1;
    double fps = o->fps > 0 ? o->fps : 24, tol = o->tolerance > 0 ? o->tolerance : 0.1;
    for (int i = 0; i + 1 < n; i++) {
        int between = (keys[i + 1].frame - keys[i].frame - 1) / on;
        if (!keys[i].chart) continue;
        if (keys[i].charted != between) {
            snprintf(err, errn, "the timing chart of key %d has %d places; there are %d drawings up to the next key", i + 1, keys[i].charted, between);
            return -1;
        }
        for (int j = 0; j < between; j++)
            if (!(keys[i].chart[j] >= -1 && keys[i].chart[j] <= 2)) {
                snprintf(err, errn, "the timing chart of key %d: a place lies from -1 to 2 (0 is this key, 1 the next)", i + 1);
                return -1;
            }
    }
    if (b1u_mkdirs(dir)) {
        snprintf(err, errn, "cannot make %s", dir);
        return -1;
    }
    drawing *D = calloc((size_t)n, sizeof(drawing));
    pt *K = calloc((size_t)n, sizeof(pt));
    shelf out = {0};
    b1u_flow_net *net = NULL;
    carried_shot shot = {0};
    const char **text = NULL;
    size_t *textn = NULL;
    int rc = -1;
    if (!D || !K) goto done;
    for (int i = 0; i < n; i++) {
        size_t len = 0;
        uint8_t *text = b1u_read_file(keys[i].path, &len);
        if (!text) {
            snprintf(err, errn, "cannot read %s", keys[i].path);
            goto done;
        }
        int bad = drawing_load(&D[i], (const char *)text, len, keys[i].path, err, errn);
        free(text);
        if (bad) {
            if (!strstr(err, keys[i].path)) {
                char tmp[512];
                snprintf(tmp, sizeof tmp, "%s: %s", keys[i].path, err);
                snprintf(err, errn, "%s", tmp);
            }
            goto done;
        }
    }
    if (keys_ready(D, n)) goto done;
    for (int i = 0; i < n; i++) K[i] = D[i].ink;
    double tiny = 0.002 * D[0].diag;
    if (to_carry(o, &D[0], &net, err, errn) < 0) goto done;
    if (net && (text = calloc((size_t)n, sizeof *text)) && (textn = calloc((size_t)n, sizeof *textn))) {
        for (int i = 0; i < n; i++) text[i] = D[i].text, textn[i] = D[i].textn;
        carried_shot_open(&shot, text, textn, n, D[0].kind != NULL, o->size);
    }
    for (int i = 0; !net && i < n; i++) /* by lines the keys are drawn as what is between them */
        if (D[i].flat) free(D[i].text), D[i].text = D[i].flat, D[i].textn = D[i].flatn, D[i].flat = NULL;
    out.keep = net && o->ground && n >= 3;
    for (int k = 0; k + 1 < n; k++) {
        int f0 = keys[k].frame, f1 = keys[k + 1].frame;
        if (put_drawing(&out, dir, f0, D[k].text, D[k].textn, 1, err, errn)) goto done;
        if (f0 + on >= f1) continue;
        if (net) {
            enum { NOTE = 256 };
            int m = (f1 - f0 - 1) / on, bad;
            carried *c = calloc((size_t)m, sizeof *c);
            char *note = calloc((size_t)m, NOTE);
            for (int i = 0; c && note && i < m; i++) {
                int f = f0 + (i + 1) * on;
                char what[160];
                double u = place_of(keys, n, k, f, on, o);
                snprintf(what, sizeof what, "frame %d: an in-between by the B1U in-betweener, %d%% of the way from key %d to key %d", f, (int)floor(u * 100 + 0.5), k + 1, k + 2);
                carried_note(net, note + (size_t)i * NOTE, NOTE, what);
                c[i].u = (float)u, c[i].note = note + (size_t)i * NOTE;
            }
            bad = !c || !note || carried_go(net, D[k].text, D[k].textn, D[k + 1].text, D[k + 1].textn, D[k].kind != NULL, o->size, &shot, k, c, m, o->threads, err, errn);
            for (int i = 0; c && i < m; i++) {
                if (!bad) bad = put_drawing(&out, dir, f0 + (i + 1) * on, c[i].svg, c[i].len, 0, err, errn);
                free(c[i].svg);
            }
            free(c), free(note);
            if (bad) goto done;
            if (st) st->carried += m;
            continue;
        }
        gap g;
        if (gap_build(&g, &D[k], &D[k + 1], o, err, errn)) {
            char tmp[512];
            snprintf(tmp, sizeof tmp, "keys %d and %d: %s", k + 1, k + 2, err);
            snprintf(err, errn, "%s", tmp);
            gap_free(&g);
            goto done;
        }
        stats_add(st, &g);
        for (int f = f0 + on; f < f1; f += on) {
            double u = place_of(keys, n, k, f, on, o);
            pt shift = P(0, 0);
            if (o->arcs && n >= 3) { /* the bend of the path through the keys */
                pt S = circle_spline(K, n, k, u, tiny);
                pt gp = spiral_at(&g.M.gsim, g.M.gth, g.M.gsc, g.M.gca, g.M.gcb, u);
                pt L = padd(K[k], padd(psub(gp, g.M.gca), pmul(psub(psub(K[k + 1], K[k]), psub(g.M.gcb, g.M.gca)), u)));
                shift = psub(S, L);
            }
            char note[160];
            snprintf(note, sizeof note, "frame %d: an in-between by the B1U in-betweener, %d%% of the way from key %d to key %d", f,
                     (int)floor(u * 100 + 0.5), k + 1, k + 2);
            size_t len = 0;
            char *svg = gap_frame(&g, u, o->arcs, shift, tol, note, &len);
            int bad = put_drawing(&out, dir, f, svg, len, 0, err, errn);
            free(svg);
            if (bad) {
                gap_free(&g);
                goto done;
            }
        }
        gap_free(&g);
    }
    if (put_drawing(&out, dir, keys[n - 1].frame, D[n - 1].text, D[n - 1].textn, 1, err, errn)) goto done;
    if (out.keep && lay_all(&out, dir, o, D[0].kind != NULL, st, err, errn)) goto done;
    {
        char mp[4096];
        snprintf(mp, sizeof mp, "%s/frames.txt", dir);
        sbuf sb = {0};
        static const char *ON[4] = {"", "ones", "twos", "threes"};
        sb_printf(&sb, "# b1u inbetween: %d keys, %d drawings on %s at %g fps (the keys are frames", n, out.n, on <= 3 ? ON[on] : "longer holds",
                  fps);
        for (int i = 0; i < n; i++) sb_printf(&sb, " %d%s", keys[i].frame, keys[i].breakdown ? "b" : "");
        sb_str(&sb, ")\nfade 0\n");
        for (int i = 0; i < out.n; i++) sb_printf(&sb, "%.4f ib_%05d.svg\n", out.f[i] / fps, out.f[i]);
        int bad = b1u_write_file(mp, sb.p, sb.n);
        free(sb.p);
        if (bad) {
            snprintf(err, errn, "cannot write %s", mp);
            goto done;
        }
    }
    if (st) {
        st->drawings = out.n;
        st->frames = keys[n - 1].frame - keys[0].frame + 1;
    }
    rc = 0;
done:
    if (rc && err && errn && !err[0]) snprintf(err, errn, "out of memory");
    for (int i = 0; D && i < n; i++) drawing_free(&D[i]);
    b1u_flow_close(net);
    carried_shot_close(&shot);
    for (int i = 0; i < out.n && out.keep; i++) free(out.text[i]);
    free(D), free(K), free(out.f), free(out.text), free(out.len), free(out.key), free(text), free(textn);
    if (st) st->ms = b1u_now_ms() - t0;
    return rc;
}
