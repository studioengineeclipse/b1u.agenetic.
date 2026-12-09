/*
 * B1U SVG — a from-scratch SVG reader and anti-aliased rasterizer.
 *
 * It draws the vector images that Unlimited-SVG traces from pictures (see `b1u vectorize`
 * and docs/VECTOR.md), and any other plain SVG, into B1U's RGB8 frames: at any size, the
 * same pixels on every run and machine (no FMA contraction, no threads, document order).
 *
 * Supported: <svg> (viewBox, nested), <g>, <a>, <switch>, <path> (every command, arcs
 * included), <rect> (rounded), <circle>, <ellipse>, <line>, <polyline>, <polygon>, <use>,
 * <symbol>, <linearGradient> and <radialGradient> (stops, href chains, units, transform,
 * pad/reflect/repeat), <style> (type, class, id and * selectors), presentation attributes
 * and style="", every transform, fill/stroke/opacity, fill-rule, stroke joins and caps,
 * stroke-dasharray, currentColor, the CSS named colours. Not drawn (counted in
 * b1u_svg_info.skipped): text, raster images, filters, clip paths and masks.
 */
#ifndef B1U_SVG_H
#define B1U_SVG_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct b1u_svg b1u_svg;

typedef struct {
    int shapes;        /* drawn shapes (one per element with a visible fill or stroke) */
    int commands;      /* path commands after normalisation (moves, lines, cubics, closes) */
    int gradients;     /* gradient definitions */
    int skipped;       /* elements not drawn: text, image, filter, clipPath, mask, ... */
    char skipped_names[96]; /* the kinds skipped, comma separated */
    float viewbox[4];  /* x, y, width, height of the root viewBox */
    float width, height; /* the root's intrinsic size in px (viewBox size when not given) */
} b1u_svg_info;

/* parse SVG text (UTF-8). Returns NULL with a message in err on failure. */
b1u_svg *b1u_svg_parse(const char *text, size_t n, char *err, size_t errn);
b1u_svg *b1u_svg_load(const char *path, char *err, size_t errn);
void b1u_svg_free(b1u_svg *s);
void b1u_svg_stats(const b1u_svg *s, b1u_svg_info *info);

/* the matrix that maps the root viewBox into a w x h canvas, centred: slice = 0 fits it
 * inside ("meet"), 1 fills the canvas and crops ("slice"). m maps x' = m0 x + m2 y + m4,
 * y' = m1 x + m3 y + m5 (canvas pixels, y down). */
void b1u_svg_fit(const b1u_svg *s, int w, int h, int slice, float m[6]);

/* draw the image over an RGB8 canvas (w x h x 3) in document order, through matrix m,
 * with every alpha multiplied by opacity (0..1). Returns 0, or -1 on bad arguments. */
int b1u_svg_render(const b1u_svg *s, uint8_t *rgb, int w, int h, const float m[6], float opacity);

/* the same over an RGBA8 canvas (premultiplied-free "over"), so a traced layer can carry
 * its own transparency into a composite */
int b1u_svg_render_rgba(const b1u_svg *s, uint8_t *rgba, int w, int h, const float m[6], float opacity);

/* matrix helpers: r = a then b (apply a first), and the inverse (returns 0 if singular) */
void b1u_mat_mul(const float a[6], const float b[6], float r[6]);
int b1u_mat_inv(const float a[6], float r[6]);

#ifdef __cplusplus
}
#endif
#endif
