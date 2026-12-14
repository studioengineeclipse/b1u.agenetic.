/*
 * B1U SVG — a from-scratch SVG reader and anti-aliased rasterizer.
 *
 * It draws the vector images that Unlimited-SVG traces from pictures (see `b1u vectorize`
 * and docs/VECTOR.md), and any other plain SVG, into B1U's RGB8 frames: at any size, the
 * same pixels on every run and machine (no FMA contraction; rows are drawn in bands on
 * threads, with the same bytes at any thread count). Text depends on the fonts installed:
 * the same fonts give the same pixels (B1U_FONT_PATH and B1U_FONT_SYSTEM=0 pin them).
 *
 * Supported: <svg> (viewBox, preserveAspectRatio, nested viewports clipped unless overflow
 * is visible), <g>, <a>, <switch>, <path> (every command, arcs included), <rect> (rounded),
 * <circle>, <ellipse>, <line>, <polyline>, <polygon>, <use>, <symbol> (a clipped viewport),
 * <linearGradient> and <radialGradient> (stops, href chains, units, transform,
 * pad/reflect/repeat), <pattern> (both unit systems, viewBox, patternTransform, href
 * chains), <marker> (start/mid/end, orient auto and auto-start-reverse, markerUnits),
 * pathLength, <style> (type, class, id and * selectors), presentation attributes and
 * style="", every transform, fill/stroke/opacity, fill-rule, stroke joins and caps,
 * stroke-dasharray, currentColor, the CSS named colours, group opacity, <clipPath>,
 * <mask>, <filter> (the primitives docs/VECTOR.md lists), and <text>/<tspan> drawn from the
 * machine's fonts. Not drawn (counted in b1u_svg_info.skipped): raster images,
 * foreignObject, textPath, tref, a few filter primitives, and text when no font is found.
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
    int skipped;       /* elements not drawn: image, foreignObject, textPath, ... */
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


/* ---- tracing: images and video frames into SVG (Unlimited-SVG through the Python
 * sidecar tools/usvg/vectorize.py; src/svg/trace.c). The model redraws an existing
 * picture as SVG; it does not make pictures from text. */
typedef struct {
    const char *python;    /* interpreter; NULL: $B1U_USVG_PYTHON or python3 */
    const char *script;    /* sidecar; NULL: $B1U_USVG_SCRIPT or ../tools/usvg next to the binary */
    const char *model;     /* model directory; NULL: $B1U_USVG_MODEL or ~/.cache/b1u/models/Unlimited-SVG */
    const char *cache_dir; /* NULL: $B1U_USVG_CACHE or ~/.cache/b1u/usvg */
    const char *device;    /* auto | cpu | cuda */
    int threads;           /* CPU threads for the model; 0: all */
    int max_tokens;        /* the decoding limit (30000, as upstream); a cut-off SVG is repaired */
    int keep_pad;          /* keep the padded 2048 square as the viewBox */
    int no_cache;
} b1u_trace_opts;

typedef struct {
    int ok, cached, complete, repaired, tokens;
    float seconds, prefill_seconds, tokens_per_second;
    char error[256];
    b1u_svg_info info; /* what the native reader found in the result */
} b1u_trace_result;

void b1u_trace_defaults(b1u_trace_opts *o);
/* trace n images (in[i] -> out[i] SVG files) in one model load; res has n entries.
 * Returns 0 when every image was traced. */
int b1u_trace_images(const b1u_trace_opts *o, const char *const *in, const char *const *out, int n, b1u_trace_result *res,
                     char *err, size_t errn);
/* what the sidecar finds installed (packages, model files, weights); 0 when ready */
int b1u_trace_check(const b1u_trace_opts *o, char *report, size_t rn);
/* frames of a video every `every` seconds into dir/src_00000.png ...; the frame count or -1 */
int b1u_video_extract(const char *video, const char *dir, float every, int max_frames, char *err, size_t errn);
int b1u_trace_is_video(const char *path);
int b1u_mkdirs(const char *path);

/* ---- the native tracer (src/svg/ntrace.c): no model, deterministic, in C (the same picture
 * gives the same SVG bytes on every machine). Colour mode: cel-shaded frames and film stills
 * become stacked colour regions with smooth Bezier outlines, flat or linearly shaded, with ink
 * lines kept as their own regions. Line mode: pencil keys and inked drawings become centre-line
 * strokes, each as wide and dark as the ink it covers, over the paper colour. */
#define B1U_NTRACE_AUTO 0
#define B1U_NTRACE_COLOR 1
#define B1U_NTRACE_LINE 2
typedef struct {
    int mode;        /* B1U_NTRACE_AUTO (line art when the picture is mostly paper), _COLOR, _LINE */
    float detail;    /* 0..1: more colour regions, fainter lines kept (default 0.5) */
    float tolerance; /* curve fit error in pixels (default 0.6) */
    float smooth;    /* smoothing passes between corners (default 4) */
} b1u_ntrace_opts;

typedef struct {
    int mode;      /* the mode used: 1 colour, 2 line */
    int regions;   /* colour regions found */
    int paths;     /* paths written (regions or strokes) */
    int segments;  /* curve and line segments in them */
    int gradients; /* regions shaded with a linear gradient */
} b1u_ntrace_stats;

void b1u_ntrace_defaults(b1u_ntrace_opts *o);
/* an RGBA8 picture (transparent parts over white) to SVG text; the caller frees it */
char *b1u_ntrace(const uint8_t *rgba, int w, int h, const b1u_ntrace_opts *o, size_t *len, b1u_ntrace_stats *st);
/* the same from an image file to an SVG file (src/svg/trace.c); 0 on success */
int b1u_ntrace_file(const char *in, const char *out, const b1u_ntrace_opts *o, b1u_ntrace_stats *st, char *err, size_t errn);
/* an image file as RGBA8 (caller frees): PNG natively, other formats through ffmpeg */
int b1u_image_load(const char *path, uint8_t **rgba, int *w, int *h, char *err, size_t errn);

#ifdef __cplusplus
}
#endif
#endif
