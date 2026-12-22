/*
 * Shared by the two halves of the native tracer (src/svg/ntrace.c, src/svg/ink.c): colour, the cut
 * into flat regions, outlines, and paths out. Internal to the library; the exported names carry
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
#define put_regions b1u_nt_put_regions
#define trace_ink b1u_nt_trace_ink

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

/* ---- outlines and paths out */

void trace_outline(const uint8_t *m, int mw, int mh, int ox, int oy, ptv *v);
void fit_outline(const ptv *v, int W, int H, int passes, double tol, bezv *out);
/* an M to p, and a run of Beziers as commands after it, k units to theirs; to_close: Z follows, so a
 * straight last one is left to it. segs counts them. */
void put_move(sbuf *sb, pt p, double k);
void put_run(sbuf *sb, const bezv *bv, double k, int to_close, int *segs);

typedef struct {
    const uint8_t *none; /* pixels whose colour is not their own: no part in their region's paint (NULL: none) */
    const uint8_t *skip; /* regions not to be drawn (NULL: none) */
    double k;            /* drawing units to a pixel */
    double tol, nlin;    /* the outlines' fit, in pixels; the noise a shading has to stand out from */
    int passes;          /* smoothing of the outlines */
} regions_opts;
/* flat regions (lbl: 0..nreg - 1, or -1 for no region) as filled paths, the largest first, each filled
 * over its holes and grown two pixels under those after it. gid: gradients so far. Returns the paths. */
int put_regions(sbuf *sb, const uint8_t *rgb, const int *lbl, int nreg, int w, int h, const regions_opts *o, int *segs, int *gid);

/* ---- the ink tracer (src/svg/ink.c): rgb is w x h, 3 bytes to a pixel */

char *trace_ink(const labtab *T, const uint8_t *rgb, int w, int h, const b1u_ntrace_opts *o, b1u_ntrace_stats *st, size_t *len);

#endif
