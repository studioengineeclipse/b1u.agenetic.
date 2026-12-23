/*
 * What stands still in a shot, drawn once (b1u/svg.h).
 *
 * Every drawing of a shot is traced on its own, so a background that does not move comes out a little different each time, and
 * shimmers. A studio paints it once and lays the cels over it, and so does this:
 * 1. The drawings are looked at, small, and in each place the one that most of the others look like there leads (pairs_rows,
 *    lead_rows).
 * 2. The mean of all that look so, drawn large (mean_rows), is traced. That is the ground: the painting, with everything
 *    else in it that stands still for most of the shot. Where no two drawings agree there is none.
 * 3. Each drawing is laid over the ground, cut out to where it does not look the same (lay_one). So nothing that is
 *    only like the ground, but not the same, gets lost: a place is taken from the ground only where nobody can tell.
 *    It is held against that mean, not against the ground as traced: where the tracer rounds a corner off, or loses a dot,
 *    all the drawings would differ from it. But where the ground came out as something else, each keeps its own (poor), and
 *    round what is cut out the drawing goes on for as far as the ground as traced would show beside it (cells_own).
 * Deterministic: only integers but for the drawing itself.
 */
#include "alike.h"
#include "carried.h"
#include "vgeom.h"
#include "b1u/core.h"

#include <stdio.h>
#include <stdlib.h>

enum {
    SMALL = 1152, /* about how wide (or high) the drawings are looked at */
    TELL = 24,    /* so many of them tell what the ground is, spread over the shot */
    CELL = 4,     /* they are cut out in cells of so many places each way */
    ALONG = 8,    /* so many cells a line that is a little off is taken from the drawing, next to something that is not the ground's */
    SEAM = 2,     /* and so many what is as it should be, but where the ground was traced a little off */
    ISLE = 150    /* and so few cells of ground in the midst of a thing are taken for the thing */
};

typedef struct {
    char **svg;
    size_t *len;
    int w, h, m; /* the drawings' size as they are looked at, and how many of them tell what the ground is */
    int pick[TELL]; /* which */
    uint8_t *px[TELL];
    uint8_t *bits; /* for each two of them, a bit for each place: 1 where they look the same */
    size_t row;    /* bytes of these to a row of places */
    uint8_t *lead; /* the one that leads in each place */
    /* the ground, drawn large */
    int W, H, at, batch;
    uint8_t *big[ROWS_MOST];
    uint16_t *sum;
    uint8_t *of;
    /* laying the drawings over it */
    const char *ground; /* its drawing, without the root */
    size_t groundn;
    uint8_t *traced, *look; /* what it looks like, small, and what it should */
    uint8_t *lone; /* 1 where no two drawings look the same */
    uint8_t *poor; /* 1 where the ground is not what it should be, or there is none */
    uint8_t *calm; /* 1 where most of those that tell look like that */
    double x0, y0, unit; /* the drawing's corner, and units to a place */
    double *share;
    int *bad;
} ground_job;

static size_t pair_at(const ground_job *J, int i, int j) { return ((size_t)i * (size_t)(2 * J->m - i - 1) / 2 + (size_t)(j - i - 1)) * J->row * (size_t)J->h; }

static void small_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    ground_job *J = ctx;
    for (int i = lo; i < hi; i++) J->px[i] = carried_small(J->svg[J->pick[i]], J->len[J->pick[i]], J->w, J->h);
}

static void pairs_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    ground_job *J = ctx;
    size_t n = (size_t)J->w * (size_t)J->h;
    uint8_t *ok = malloc(n), *room = malloc(ALIKE_ROOM(J->w, J->h));
    for (int i = 0, k = 0; i < J->m; i++)
        for (int j = i + 1; j < J->m; j++, k++) {
            if (k < lo || k >= hi || !ok || !room) continue;
            rows_alike(J->px[i], J->px[j], J->w, J->h, 1, ok, room);
            uint8_t *to = J->bits + pair_at(J, i, j);
            for (int y = 0; y < J->h; y++, to += J->row)
                for (int x = 0; x < J->w; x++) to[x >> 3] = (uint8_t)(to[x >> 3] | ok[(size_t)y * (size_t)J->w + (size_t)x] << (x & 7));
        }
    free(ok), free(room);
}

/* 1 where drawings i and j look the same */
static int same_at(const ground_job *J, int i, int j, int x, int y) {
    return i == j || J->bits[pair_at(J, i < j ? i : j, i < j ? j : i) + (size_t)y * J->row + (size_t)(x >> 3)] >> (x & 7) & 1;
}

static void lead_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    ground_job *J = ctx;
    int w = J->w;
    uint8_t *votes = malloc((size_t)J->m * (size_t)w);
    for (int y = lo; y < hi && votes; y++) {
        uint8_t *lead = J->lead + (size_t)y * (size_t)w;
        memset(votes, 0, (size_t)J->m * (size_t)w);
        for (int i = 0; i < J->m; i++)
            for (int j = i + 1; j < J->m; j++) {
                const uint8_t *b = J->bits + pair_at(J, i, j) + (size_t)y * J->row;
                uint8_t *p = votes + (size_t)i * (size_t)w, *q = votes + (size_t)j * (size_t)w;
                for (int x = 0; x < w; x++) {
                    uint8_t s = b[x >> 3] >> (x & 7) & 1;
                    p[x] = (uint8_t)(p[x] + s), q[x] = (uint8_t)(q[x] + s);
                }
            }
        for (int x = 0; x < w; x++) {
            int best = 0;
            for (int i = 1; i < J->m; i++)
                if (votes[(size_t)i * (size_t)w + (size_t)x] > votes[(size_t)best * (size_t)w + (size_t)x]) best = i;
            lead[x] = (uint8_t)best;
        }
    }
    free(votes);
}

static void big_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    ground_job *J = ctx;
    for (int i = lo; i < hi; i++) {
        char err[200];
        float mat[6];
        int k = J->pick[J->at + i];
        b1u_svg *g = b1u_svg_parse(J->svg[k], J->len[k], err, sizeof err);
        if (g) b1u_svg_fit(g, J->W, J->H, 0, mat), b1u_svg_render_rgba(g, J->big[i], J->W, J->H, mat, 1);
        b1u_svg_free(g);
    }
}

/* the drawings in hand are added up, where they look as the one that leads does */
static void mean_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    ground_job *J = ctx;
    for (int k = 0; k < J->batch; k++) {
        int i = J->at + k;
        for (int y = lo; y < hi; y++) {
            int sy = (int)((long)y * J->h / J->H);
            const uint8_t *p = J->big[k] + 4 * (size_t)y * (size_t)J->W, *lead = J->lead + (size_t)sy * (size_t)J->w;
            uint16_t *s = J->sum + 3 * (size_t)y * (size_t)J->W;
            uint8_t *of = J->of + (size_t)y * (size_t)J->W;
            for (int x = 0; x < J->W; x++) {
                int sx = (int)((long)x * J->w / J->W);
                if (!same_at(J, lead[sx], i, sx, sy)) continue;
                int a = p[4 * x + 3];
                for (int c = 0; c < 3; c++) s[3 * x + c] = (uint16_t)(s[3 * x + c] + (p[4 * x + c] * a + 255 * (255 - a) + 127) / 255);
                of[x]++;
            }
        }
    }
}

/* the same, small; and where the one that leads is alone */
static void look_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    ground_job *J = ctx;
    size_t n = (size_t)J->w * (size_t)J->h;
    for (int y = lo; y < hi; y++)
        for (int x = 0; x < J->w; x++) {
            size_t p = (size_t)y * (size_t)J->w + (size_t)x;
            int of = 0, s[3] = {0, 0, 0};
            for (int i = 0; i < J->m; i++) {
                if (!same_at(J, J->lead[p], i, x, y)) continue;
                of++;
                for (int c = 0; c < 3; c++) s[c] += J->px[i][n * (size_t)c + p];
            }
            for (int c = 0; c < 3; c++) J->look[n * (size_t)c + p] = (uint8_t)((s[c] + of / 2) / of);
            J->lone[p] = of < 2;
        }
}

static void calm_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    ground_job *J = ctx;
    size_t n = (size_t)J->w * (size_t)J->h;
    uint8_t *ok = malloc(n), *room = malloc(ALIKE_ROOM(J->w, J->h));
    for (int i = lo; i < hi; i++) {
        uint8_t *bit = J->bits + (size_t)i * J->row * (size_t)J->h;
        memset(bit, 0, J->row * (size_t)J->h);
        if (!ok || !room) continue;
        rows_alike(J->px[i], J->look, J->w, J->h, 2, ok, room);
        for (int y = 0; y < J->h; y++, bit += J->row)
            for (int x = 0; x < J->w; x++) bit[x >> 3] = (uint8_t)(bit[x >> 3] | ok[(size_t)y * (size_t)J->w + (size_t)x] << (x & 7));
    }
    free(ok), free(room);
}

/* ---------------------------------------------------------------- laying a drawing over the ground */

/* where the root's tag ends and where the root does; 0 when the text is no drawing, or lies over a ground already */
static int root_of(const char *t, size_t n, size_t *from, size_t *to) {
    const char *r = strstr(t, "<svg"), *e = NULL;
    if (!r || strstr(t, "<g id=\"ground\">")) return 0;
    char q = 0;
    for (; *r && (q || *r != '>'); r++)
        if (q ? *r == q : *r == '"' || *r == '\'') q = q ? 0 : *r;
    if (!*r || r[-1] == '/') return 0;
    for (const char *p = r; (p = strstr(p, "</svg>")) != NULL; p += 6) e = p;
    if (!e) return 0;
    *from = (size_t)(r + 1 - t), *to = (size_t)(e - t);
    return *to <= n;
}

/* the ground's own names must not be those of the drawings */
static void put_named(sbuf *sb, const char *t, size_t n) {
    static const char *const AT[2] = {"id=\"", "url(#"};
    size_t from = 0;
    for (size_t i = 0; i + 5 < n; i++)
        for (int k = 0; k < 2; k++) {
            size_t l = strlen(AT[k]);
            if (memcmp(t + i, AT[k], l)) continue;
            sb_put(sb, t + from, i + l - from), sb_str(sb, "ground-"), from = i + l;
        }
    sb_put(sb, t + from, n - from);
}

/* Which cells are the drawing's own. In: 3 where it surely shows something else than the ground does, 2 where it may be the
 * same, drawn a little off, 1 where it is the same but the ground was traced a little off, 0 where all is well. Out: 1 for its
 * own. A line that is only a little off is not cut up, a bit from here and a bit from there: it is the drawing's own next to
 * its other things, and the ground's further on. */
static void cells_own(uint8_t *cell, int *list, int w, int h) {
    int n = 0, m = 0;
    for (int i = 0; i < w * h; i++)
        if (cell[i] == 3) list[n++] = i;
    for (int k = 0, from = 0, to = n; k < ALONG && from < to; k++, from = to, to = n)
        for (int i = from; i < to; i++)
            for (int d = 0; d < 9; d++) {
                int x = list[i] % w + d % 3 - 1, y = list[i] / w + d / 3 - 1;
                if (x >= 0 && y >= 0 && x < w && y < h && cell[y * w + x] < 3 && cell[y * w + x] >= (k < SEAM ? 1 : 2)) cell[y * w + x] = 3, list[n++] = y * w + x;
            }
    for (int i = 0; i < w * h; i++) cell[i] = cell[i] == 3;
    for (int i = 0; i < w * h; i++) { /* the pieces of ground: 2 once they are seen */
        if (cell[i]) continue;
        n = 0, m = 1, list[0] = i, cell[i] = 2;
        while (n < m) {
            int x = list[n] % w, y = list[n] / w, at = list[n++];
            if (x && !cell[at - 1]) cell[at - 1] = 2, list[m++] = at - 1;
            if (x + 1 < w && !cell[at + 1]) cell[at + 1] = 2, list[m++] = at + 1;
            if (y && !cell[at - w]) cell[at - w] = 2, list[m++] = at - w;
            if (y + 1 < h && !cell[at + w]) cell[at + w] = 2, list[m++] = at + w;
        }
        for (int j = 0; m < ISLE && j < m; j++) cell[list[j]] = 1;
    }
    for (int i = 0; i < w * h; i++) cell[i] = cell[i] == 1;
}

/* The outline of the cells that are 1, as a path: round each piece with its cells on the right, and round its holes the other
 * way. (Cell by cell, the seams between them would show.) */
static void put_cells(sbuf *sb, const uint8_t *cell, int *list, int w, int h, double x0, double y0, double unit) {
    static const int GX[4] = {1, 0, -1, 0}, GY[4] = {0, 1, 0, -1}; /* right, down, left, up */
#define CELL_AT(x, y) ((x) >= 0 && (y) >= 0 && (x) < w && (y) < h && cell[(y) * w + (x)])
    memset(list, 0, sizeof(int) * (size_t)w * (size_t)h); /* 1 where the upper side of a cell has been walked along */
    for (int at = 0; at < w * h; at++) {
        if (!cell[at] || CELL_AT(at % w, at / w - 1) || list[at]) continue;
        int x = at % w, y = at / w, way = 0, first = 1; /* a corner, and the way on from it */
        const int sx = x, sy = y;
        do {
            sb_printf(sb, "%s%g %g", first ? "M" : "L", x0 + x * unit, y0 + y * unit), first = 0;
            for (;;) { /* on to the next corner: the cell on the right hand is one, that on the left is none */
                if (way == 0) list[y * w + x] = 1;
                x += GX[way], y += GY[way];
                /* the two cells ahead of the place that has been come to */
                int right = way == 0 ? CELL_AT(x, y) : way == 1 ? CELL_AT(x - 1, y) : way == 2 ? CELL_AT(x - 1, y - 1) : CELL_AT(x, y - 1);
                int left = way == 0 ? CELL_AT(x, y - 1) : way == 1 ? CELL_AT(x, y) : way == 2 ? CELL_AT(x - 1, y) : CELL_AT(x - 1, y - 1);
                if (right && !left) continue;
                way = (way + (right ? 3 : 1)) & 3; /* cells that touch at a corner are two pieces */
                break;
            }
        } while (x != sx || y != sy || way != 0);
        sb_str(sb, "Z");
    }
#undef CELL_AT
}

static char *lay_one(const ground_job *J, const char *t, size_t n, size_t *len, double *share) {
    int w = J->w, h = J->h, cw = (w + CELL - 1) / CELL, ch = (h + CELL - 1) / CELL, own = 0;
    size_t from, to, N = (size_t)w * (size_t)h;
    if (!root_of(t, n, &from, &to)) return NULL;
    uint8_t *px = carried_small(t, n, w, h), *ok = malloc(N), *near = malloc(N), *far = malloc(N), *seam = malloc(N), *room = malloc(ALIKE_ROOM(w, h)), *cell = calloc((size_t)cw, (size_t)ch);
    int *list = malloc(sizeof(int) * (size_t)cw * (size_t)ch);
    sbuf sb = {0}, d = {0};
    if (!px || !ok || !near || !far || !seam || !room || !cell || !list) goto done;
    rows_alike(px, J->look, w, h, 1, ok, room), rows_alike(px, J->look, w, h, 2, near, room), rows_alike(px, J->look, w, h, 3, far, room);
    rows_alike(px, J->traced, w, h, 1, seam, room);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            size_t p = (size_t)y * (size_t)w + (size_t)x;
            uint8_t *to = cell + (size_t)(y / CELL) * (size_t)cw + (size_t)(x / CELL), own = J->poor[p] ? 3 : ok[p] ? !seam[p] : near[p] || (far[p] && J->calm[p]) ? 2 : 3;
            *to = *to > own ? *to : own;
        }
    cells_own(cell, list, cw, ch);
    for (int i = 0; i < cw * ch; i++) own += cell[i];
    put_cells(&d, cell, list, cw, ch, J->x0, J->y0, J->unit * CELL);
    *share = 1 - (double)own / ((double)cw * (double)ch);
    if (*share < 0.02) { /* a shot in which nothing stands still, or a drawing like none of the others */
        *share = 0;
        goto done;
    }
    sb_put(&sb, t, from), sb_str(&sb, "\n<g id=\"ground\">\n"), sb_put(&sb, J->ground, J->groundn), sb_str(&sb, "</g>\n");
    if (own) {
        sb_str(&sb, "<clipPath id=\"moves\"><path d=\""), sb_put(&sb, d.p, d.n), sb_str(&sb, "\"/></clipPath>\n<g clip-path=\"url(#moves)\">");
        sb_put(&sb, t + from, to - from), sb_str(&sb, "</g>\n");
    }
    sb_put(&sb, t + to, n - to);
done:
    free(px), free(ok), free(near), free(far), free(seam), free(room), free(cell), free(list), free(d.p);
    *len = sb.n;
    return sb.p;
}

static void over_rows(void *ctx, int lo, int hi, float *desk) {
    (void)desk;
    ground_job *J = ctx;
    for (int i = lo; i < hi; i++) {
        size_t len = 0;
        char *s = lay_one(J, J->svg[i], J->len[i], &len, &J->share[i]);
        if (s) free(J->svg[i]), J->svg[i] = s, J->len[i] = len;
        else J->bad[i] = 1;
    }
}

void b1u_ground_defaults(b1u_ground_opts *o) { *o = (b1u_ground_opts){.size = 0, .threads = 0, .inked = 1}; }

int b1u_ground(char **svg, size_t *len, int n, const b1u_ground_opts *o, b1u_ground_stats *st, char *err, size_t errn) {
    b1u_ground_opts def;
    if (!o) b1u_ground_defaults(&def), o = &def;
    if (st) *st = (b1u_ground_stats){.drawings = n};
    if (err && errn) err[0] = 0;
    double t0 = b1u_now_ms();
    int threads = o->threads > 0 ? o->threads : b1u_cpu_count(), rc = -1, tell = 0;
    if (threads > ROWS_MOST) threads = ROWS_MOST;
    for (int i = 0; i < n; i++) tell += !o->tell || o->tell[i];
    if (tell < 3) return 0;
    ground_job J = {.svg = svg, .len = len, .m = tell < TELL ? tell : TELL};
    uint8_t *px = NULL, *room = NULL;
    char *g = NULL;
    size_t gn = 0, from, to;
    sbuf inner = {0};
    b1u_svg *first = b1u_svg_parse(svg[0], len[0], err, errn);
    if (!first) return -1;
    b1u_svg_info in;
    b1u_svg_stats(first, &in);
    double z = carried_size(first, o->inked, o->size, &J.W, &J.H), s = carried_size(first, o->inked, SMALL, &J.w, &J.h);
    b1u_svg_free(first);
    if (!(z > 0) || !(s > 0)) {
        snprintf(err, errn, "the first drawing has no size");
        return -1;
    }
    J.x0 = in.viewbox[0], J.y0 = in.viewbox[1], J.unit = 1 / s;
    for (int i = 0, k = 0, at = 0; i < n && k < J.m; i++) /* evenly over those that tell */
        if ((!o->tell || o->tell[i]) && at++ == (int)((long)k * (tell - 1) / (J.m - 1))) J.pick[k++] = i;
    rows_share(threads, NULL, small_rows, &J, J.m);
    for (int i = 0; i < J.m; i++)
        if (!J.px[i]) {
            snprintf(err, errn, "drawing %d cannot be read", J.pick[i] + 1);
            goto done;
        }
    int pairs = J.m * (J.m - 1) / 2;
    size_t N = (size_t)J.W * (size_t)J.H;
    J.row = (size_t)(J.w + 7) / 8;
    J.bits = calloc((size_t)pairs * (size_t)J.h, J.row), J.lead = calloc((size_t)J.w, (size_t)J.h);
    if (!J.bits || !J.lead) goto done;
    rows_share(threads, NULL, pairs_rows, &J, pairs);
    rows_share(threads, NULL, lead_rows, &J, J.h);
    J.sum = calloc(3 * N, sizeof *J.sum), J.of = calloc(N, 1), px = malloc(4 * N);
    if (!J.sum || !J.of || !px) goto done;
    for (J.at = 0; J.at < J.m; J.at += J.batch) {
        J.batch = J.m - J.at < threads ? J.m - J.at : threads;
        for (int i = 0; i < J.batch; i++) {
            if (!J.big[i] && !(J.big[i] = malloc(4 * N))) goto done;
            memset(J.big[i], 0, 4 * N);
        }
        rows_share(threads, NULL, big_rows, &J, J.batch), rows_share(threads, NULL, mean_rows, &J, J.H);
    }
    for (int i = 0; i < threads; i++) free(J.big[i]), J.big[i] = NULL;
    for (size_t p = 0; p < N; p++) {
        int of = J.of[p] ? J.of[p] : 1;
        for (int c = 0; c < 3; c++) px[4 * p + c] = (uint8_t)((J.sum[3 * p + c] + of / 2) / of);
        px[4 * p + 3] = 255;
    }
    free(J.sum), free(J.of), J.sum = NULL, J.of = NULL;
    g = carried_trace(px, J.W, J.H, z, o->inked, "", threads, &gn);
    if (!g || !root_of(g, gn, &from, &to) || !(J.traced = carried_small(g, gn, J.w, J.h))) goto done;
    int moved = J.x0 != 0 || J.y0 != 0;
    if (moved) sb_printf(&inner, "<g transform=\"translate(%g %g)\">", J.x0, J.y0);
    put_named(&inner, g + from, to - from);
    if (moved) sb_str(&inner, "</g>\n");
    J.ground = inner.p, J.groundn = inner.n;
    J.look = malloc(3 * (size_t)J.w * (size_t)J.h), J.lone = malloc((size_t)J.w * (size_t)J.h), J.poor = malloc((size_t)J.w * (size_t)J.h), J.calm = malloc((size_t)J.w * (size_t)J.h), room = malloc(ALIKE_ROOM(J.w, J.h));
    if (!J.look || !J.lone || !J.poor || !J.calm || !room) goto done;
    rows_share(threads, NULL, look_rows, &J, J.h);
    rows_alike(J.traced, J.look, J.w, J.h, 3, J.poor, room);
    rows_share(threads, NULL, calm_rows, &J, J.m);
    for (int y = 0; y < J.h; y++)
        for (int x = 0; x < J.w; x++) {
            int k = 0;
            for (int i = 0; i < J.m; i++) k += J.bits[((size_t)i * (size_t)J.h + (size_t)y) * J.row + (size_t)(x >> 3)] >> (x & 7) & 1;
            size_t p = (size_t)y * (size_t)J.w + (size_t)x;
            J.calm[p] = 2 * k > J.m, J.poor[p] = !J.poor[p] || (J.lone[p] && !J.calm[p]);
        }
    for (int i = 0; i < J.m; i++) free(J.px[i]), J.px[i] = NULL;
    J.share = calloc((size_t)n, sizeof *J.share), J.bad = calloc((size_t)n, sizeof *J.bad);
    if (!J.ground || !J.share || !J.bad) goto done;
    rows_share(threads, NULL, over_rows, &J, n);
    for (int i = 0; st && i < n; i++) st->laid += !J.bad[i], st->share += (float)(J.share[i] / n);
    rc = 0;
done:
    if (rc && err && errn && !err[0]) snprintf(err, errn, "out of memory");
    for (int i = 0; i < J.m; i++) free(J.px[i]);
    for (int i = 0; i < threads; i++) free(J.big[i]);
    free(J.bits), free(J.lead), free(J.look), free(J.lone), free(J.poor), free(J.calm), free(J.sum), free(J.of), free(px), free(J.traced), free(room), free(g), free(inner.p), free(J.share), free(J.bad);
    if (st) st->ms = b1u_now_ms() - t0;
    return rc;
}
