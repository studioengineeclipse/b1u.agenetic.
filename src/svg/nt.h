/*
 * Shared by the parts of the native tracer (src/svg/ntrace.c, src/svg/ink.c, src/svg/soft.c): colour, the
 * cut into flat regions, outlines, soft shading, and paths out. Internal to the library; the exported names carry
 * the b1u_nt_ prefix through the macros below, so the code reads with short names.
 *
 * Deterministic: only + - * / and sqrt.
 */
#ifndef B1U_NT_H
#define B1U_NT_H

#include "b1u/svg.h"
#include "vgeom.h"

#define labtab_init b1u_nt_labtab_init
#define to_lab b1u_nt_to_lab
#define d2lab b1u_nt_d2lab
#define nt_exp b1u_nt_exp
#define bilateral b1u_nt_bilateral
#define flat_zones b1u_nt_flat_zones
#define merge_regions b1u_nt_merge_regions
#define trace_outline b1u_nt_trace_outline
#define fit_outline b1u_nt_fit_outline
#define fill_holes b1u_nt_fill_holes
#define sk_deg b1u_nt_sk_deg
#define put_move b1u_nt_put_move
#define put_run b1u_nt_put_run
#define put_outlines b1u_nt_put_outlines
#define put_regions b1u_nt_put_regions
#define trace_ink b1u_nt_trace_ink
#define distances b1u_nt_distances
#define nearest b1u_nt_nearest
#define blur b1u_nt_blur
#define paint_at b1u_nt_paint_at
#define soft_groups b1u_nt_soft_groups
#define soft_free b1u_nt_soft_free
#define put_soft b1u_nt_put_soft
#define flat_from b1u_nt_flat_from

/* ---- colour */

#define LAB_N 4096

typedef struct {
    float lin[256];        /* sRGB byte -> linear */
    float f[LAB_N + 2];    /* the L*a*b* f(t) on [0, 1] */
} labtab;

void labtab_init(labtab *T);
void to_lab(const labtab *T, int r, int g, int b, float *out);
float d2lab(const float *p, const float *q); /* the square of the distance */
double nt_exp(double x);                     /* e^x for x <= 0 */

/* ---- regions (src/svg/ntrace.c describes each) */

void bilateral(const float *in, float *out, int w, int h, float sr, const uint8_t *ln);
int flat_zones(const float *lab, int w, int h, float range, const uint8_t *ln, int *lbl);
int merge_regions(const float *lab, const uint8_t *ln, int w, int h, int *lbl, int min_area, int min_line, double ward_max, float dmax, double nlin);

/* ---- masks */

static const int NX[8] = {0, 1, 1, 1, 0, -1, -1, -1}, NY[8] = {-1, -1, 0, 1, 1, 1, 0, -1}; /* N NE E SE S SW W NW */

static inline int sk_at(const uint8_t *m, int w, int h, int x, int y) { return x >= 0 && y >= 0 && x < w && y < h && m[(size_t)y * w + x]; }
int sk_deg(const uint8_t *sk, int w, int h, int x, int y);
long fill_holes(uint8_t *m, int mw, int mh, int *stack, uint8_t v);
/* (src/svg/ink.c) the squares of the distances to the nearest sample where m is not `on`; for each sample the nearest one
 * where has is on; and a Gaussian blur of scale sg, in place, edges repeated */
void distances(const uint8_t *m, int on, int W, int H, float *d2);
void nearest(const uint8_t *has, int W, int H, int *at);
void blur(float *a, int W, int H, double sg, float *tmp);

/* ---- outlines and paths out */

void trace_outline(const uint8_t *m, int mw, int mh, int ox, int oy, ptv *v);
void fit_outline(const ptv *v, int W, int H, int passes, double tol, bezv *out);
/* an M to p, and a run of Beziers as commands after it, k units to theirs; to_close: Z follows, so a
 * straight last one is left to it. segs counts them. */
void put_move(sbuf *sb, pt p, double k);
void put_run(sbuf *sb, const bezv *bv, double k, int to_close, int *segs);
/* The outlines of what is not 0 in m (mw x mh, with an empty rim, its corner at x0, y0 of a picture of W x H) as path data: round
 * the first piece of it, and round each hole in that, which is 2 in m (3 after). Returns how many; with more than one the even-odd rule is needed. */
int put_outlines(sbuf *sb, uint8_t *m, int mw, int mh, int x0, int y0, int W, int H, int passes, double tol, double k, int *segs);

/* a region's paint: its mean colour, or a linear gradient along (gx, gy) through (mx, my), from t0 to t1 pixels, its
 * colours held within lo..hi */
typedef struct {
    int lin;
    double mean[3], sl[3], gx, gy, mx, my, t0, t1, lo[3], hi[3];
} area_paint;

void paint_at(const area_paint *p, double x, double y, double *c);

typedef struct {
    int x0, y0, x1, y1, first; /* the box of its pixels, and the first of them in raster order */
    long filled;               /* its pixels, its holes filled */
    int drawn;                 /* 0: it has no colour of its own, or is not to be drawn */
    area_paint p;
} region_facts;

typedef struct {
    const uint8_t *none; /* pixels whose colour is not their own: no part in their region's paint (NULL: none) */
    const uint8_t *skip; /* regions not to be drawn (NULL: none) */
    double k;            /* drawing units to a pixel */
    double tol, nlin;    /* the outlines' fit, in pixels; the noise a shading has to stand out from */
    int passes;          /* smoothing of the outlines */
    int open;            /* 1: something lies under all of them that is to be seen where none of them is drawn */
    double unit;         /* pixels to what counts as one unit of the drawing: how far a border has to be spread to be soft */
    int *soft;           /* soft borders are drawn so (needs none): how many groups and how many blurs there are so far; NULL: all are drawn as edges */
} regions_opts;
/* flat regions (lbl: 0..nreg - 1, or -1 for no region) as filled paths, the largest first, each filled
 * over its holes and grown two pixels under those after it. gid: gradients so far. Returns the paths. */
int put_regions(sbuf *sb, const uint8_t *rgb, const int *lbl, int nreg, int w, int h, const regions_opts *o, int *segs, int *gid);

/* ---- soft shading (src/svg/soft.c): the regions between which the picture has no edge, but a slow change */

typedef struct {
    const uint8_t *rgb, *none; /* as for put_regions */
    const int *lbl;
    int w, h, n;
    const region_facts *f; /* of the n regions */
    double c, k, tol;      /* pixels to a unit, units to a pixel; the outlines' fit */
    int passes;
} soft_in;

typedef struct {
    int r, holes;       /* the region; 1 when its outline has holes */
    double by, less;    /* how much it is blurred (sigma, in pixels); 0: not; and what is tried next if that is too much */
    char *d;            /* its outline (path data), for the first of a group NULL: it is drawn all over */
    int x0, y0, x1, y1; /* the box of that, in pixels */
} soft_part;

typedef struct {
    int n, x0, y0, x1, y1; /* the parts, in the order they are drawn, and the box of their regions */
    soft_part *p;
} soft_group;

/* the groups of regions to be drawn softly; how many. The caller frees them. */
int soft_groups(const soft_in *in, soft_group **out);
void soft_free(soft_group *g, int n);
/* one of them: fill: per part its fill attribute; outline: that of the whole group (path data), holes: 1 when it has some. Counts
 * groups and blurs, which name them. */
void put_soft(sbuf *sb, const soft_in *in, const soft_group *g, const char (*fill)[32], const char *outline, int holes, int *groups, int *blurs);
/* after it come the same regions as they are, which are not shown: this, their paths, and </g> */
void flat_from(sbuf *sb);

/* ---- the ink tracer (src/svg/ink.c): rgb is w x h, 3 bytes to a pixel */

char *trace_ink(const labtab *T, const uint8_t *rgb, int w, int h, const b1u_ntrace_opts *o, b1u_ntrace_stats *st, size_t *len);

#endif
