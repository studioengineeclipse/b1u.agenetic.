/* B1U SVG renderer: anti-aliased filling as Chromium's Skia computes it.
 *
 * A port of Skia's analytic anti-aliasing (SkScan_AAAPath with SkAnalyticEdge and
 * SkEdgeBuilder), of the clippers that cut a path to the device (SkEdgeClipper and
 * SkLineClipper) and of its rectangle fillers (SkScan::AntiFillRect and AntiFrameRect), so that
 * the edges of filled shapes get the 8-bit coverage Chromium gives them. */

#ifndef B1U_SVG_AAA_H
#define B1U_SVG_AAA_H

#include <stdint.h>

/* which of Skia's blitter calls a run of coverage stands for: blitAntiH, blitV, blitH or
 * blitRect (AAA_RUN), blitAntiH2 or blitAntiV2 (AAA_PAIR), or blitMask with an A8 mask
 * (AAA_MASK). Skia's 32-bit blitters round each kind differently. */
enum { AAA_RUN, AAA_PAIR, AAA_MASK };

/* where coverage goes. blit() blends n pixels of row y from column x with 8-bit coverages
 * a[0..n-1] (a coverage may be 0: Skia skips it in a run but not in a pair or a mask) by the
 * blitter call kind. Each call blends on its own, so two calls on one pixel blend twice, as
 * with Skia's blitters. The device's pixel (x, y) is the caller's (x + ox, y + oy): a raster
 * tile is a device whose origin sits at (ox, oy). Only the caller's pixels in columns
 * [xa, xb) and rows [ya, yb) are passed. */
typedef struct {
    void *ctx;
    void (*blit)(void *ctx, int y, int x, int n, const uint8_t *a, int kind);
    int xa, xb, ya, yb;
    int ox, oy;
} aaa_blitter;

/* a path in device space, built like an SkPath */
enum { AAA_MOVE, AAA_LINE, AAA_QUAD, AAA_CONIC, AAA_CUBIC, AAA_CLOSE };

typedef struct {
    uint8_t *vb;
    int nv, capv;
    float *pt; /* x y pairs */
    int np, capp;
    float *wt; /* conic weights */
    int nw, capw;
    int last_move; /* the point a lone close returns to */
    int need_move; /* a close came last: the next segment starts a contour of its own */
    int err;
} aaa_path;

void aaa_path_reset(aaa_path *p);
void aaa_path_free(aaa_path *p);
void aaa_move(aaa_path *p, float x, float y);
void aaa_line(aaa_path *p, float x, float y);
void aaa_quad(aaa_path *p, float x1, float y1, float x2, float y2);
void aaa_conic(aaa_path *p, float x1, float y1, float x2, float y2, float w);
void aaa_cubic(aaa_path *p, float x1, float y1, float x2, float y2, float x3, float y3);
void aaa_close(aaa_path *p);

/* fill a path, in device coordinates, by the nonzero or even-odd rule. clip (x0, y0, x1, y1) is
 * the device, within 8191 of its origin; a path reaching beyond it is cut to it as Skia cuts it.
 * Returns 0, or -1 when the path is not finite or the clip is out of range (nothing is drawn
 * then). */
int aaa_fill_path(const aaa_path *p, int evenodd, const int clip[4], const aaa_blitter *B);

/* SkScan::AntiFillRect: rectangle (l, t, r, b) in device space */
void aaa_fill_rect(float l, float t, float r, float b, const int clip[4], const aaa_blitter *B);

/* SkScan::AntiFrameRect: the stroke of rectangle (l, t, r, b), sx wide on the vertical sides
 * and sy on the horizontal ones, with miter joins */
void aaa_frame_rect(float l, float t, float r, float b, float sx, float sy, const int clip[4], const aaa_blitter *B);

/* SkLineClipper::IntersectLine: the part of line src (x0 y0 x1 y1) within rect c (left top right
 * bottom) into dst (which may be src); 0 when none of it is */
int aaa_intersect_line(const float src[4], const float c[4], float dst[4]);

#endif
