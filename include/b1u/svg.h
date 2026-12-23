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


/* ---- the drawing as data, for tools that edit or animate drawings (the in-betweener): every
 * shape the image draws, in document order, its outline in root user space with its paint.
 * Clip paths, masks, and the insides of markers and patterns are left out; group opacity is
 * folded into the colours, and a gradient or pattern paint becomes one mean colour (a linear
 * gradient fill is given as it is too). */
#define B1U_PATH_MOVE 0
#define B1U_PATH_LINE 1
#define B1U_PATH_CUBIC 2
#define B1U_PATH_CLOSE 3
typedef struct {
    int op;     /* B1U_PATH_* */
    float p[6]; /* MOVE, LINE: the point (p[0], p[1]); CUBIC: two control points, then the end */
} b1u_path_cmd;

typedef struct {
    b1u_path_cmd *cmd;
    int ncmd;
    int fill, stroke;                   /* 0 none, 1 a colour, 2 a gradient or pattern (its mean colour) */
    float fill_rgba[4], stroke_rgba[4]; /* 0..1, straight alpha, every opacity applied */
    float stroke_width;                 /* root user units */
    int cap, join;                      /* cap: 0 butt, 1 round, 2 square; join: 0 miter, 1 round, 2 bevel */
    int evenodd;                        /* the fill rule */
    char id[64];                        /* the element's id, or "" */
    char layer[64];                     /* the id of the outermost group it is in, or "" */
    b1u_path_cmd *mid;                  /* a stroke drawn as its outline (the ink tracer's): its middle */
    int nmid;                           /*   line (data-mid), or NULL */
    float *width;                       /*   and its widths at even steps along that (data-width) */
    int nwidth;
    float grad[4];                      /* a fill that is a linear gradient: from (x, y) to (x, y), */
    float (*stop)[5];                   /*   and its stops, each its offset, then its rgba as above; */
    int nstop;                          /*   0 for any other fill */
} b1u_svg_shape;

/* the shapes (n of them), or NULL when there are none; free with b1u_svg_shapes_free */
b1u_svg_shape *b1u_svg_shapes(const b1u_svg *s, int *n);
void b1u_svg_shapes_free(b1u_svg_shape *sh, int n);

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

/* ---- the native tracer (src/svg/ntrace.c, src/svg/ink.c): deterministic, in C (the same picture
 * gives the same SVG bytes on every machine). Colour mode: cel-shaded frames and film stills
 * become stacked colour regions with smooth Bezier outlines, flat or linearly shaded, with ink
 * lines kept as their own regions. Line mode: pencil keys become centre-line strokes, each as wide
 * and dark as the pencil it covers, over the paper colour. Ink mode: inked and cel-painted anime
 * frames become colour areas under solid blacks under strokes that swell and taper as the ink does;
 * each stroke is its ink's outline and also carries its middle line (data-mid) and widths
 * (data-width). Colour and line mode use no model. Ink mode first enlarges the picture with the
 * trained network of b1u/enlarge.h, unless enlarge is 0 or the library was built without it. */
#define B1U_NTRACE_AUTO 0
#define B1U_NTRACE_COLOR 1
#define B1U_NTRACE_LINE 2
#define B1U_NTRACE_INK 3
typedef struct {
    int mode;        /* B1U_NTRACE_AUTO (line art when the picture is mostly paper, else colour), _COLOR, _LINE, _INK */
    float detail;    /* 0..1: more colour regions, fainter lines kept (default 0.5) */
    float tolerance; /* curve fit error in pixels (default 0.6; ink mode has its own) */
    float smooth;    /* smoothing passes between corners (default 4; ink mode has its own) */
    int enlarge;     /* ink mode: 1 (the default) enlarges with the network first, 0 smoothly */
    int threads;     /* for the network: 0 (the default) one per processor; the result is the same */
    float zoom;      /* ink mode: pixels of the picture to one unit of the drawing (1): what is drawn larger than it is */
    int soft;        /* ink mode: borders between colour areas that are soft in the picture are drawn soft (1); 0: all as edges */
} b1u_ntrace_opts;

typedef struct {
    int mode;      /* the mode used: 1 colour, 2 line, 3 ink */
    int regions;   /* colour regions found (line art: the tone regions under the lines) */
    int paths;     /* paths written (regions; for line art and ink, all there is) */
    int segments;  /* curve and line segments in them */
    int gradients; /* regions shaded with a linear gradient */
    int strokes;   /* ink: lines */
    int blacks;    /* ink: solid blacks */
    int enlarged;  /* ink: 1 when the network enlarged the picture first */
    int soft;      /* ink: colour areas with a soft border */
} b1u_ntrace_stats;

void b1u_ntrace_defaults(b1u_ntrace_opts *o);
/* an RGBA8 picture (transparent parts over white) to SVG text; the caller frees it */
char *b1u_ntrace(const uint8_t *rgba, int w, int h, const b1u_ntrace_opts *o, size_t *len, b1u_ntrace_stats *st);
/* the same from an image file to an SVG file (src/svg/trace.c); 0 on success */
int b1u_ntrace_file(const char *in, const char *out, const b1u_ntrace_opts *o, b1u_ntrace_stats *st, char *err, size_t errn);
/* an image file as RGBA8 (caller frees): PNG natively, other formats through ffmpeg */
int b1u_image_load(const char *path, uint8_t **rgba, int *w, int *h, char *err, size_t errn);

/* ---- the in-betweener (src/svg/inbetween.c): the drawings between key drawings, made as an
 * animator's in-betweens are, in one of two ways (by, below).
 * By carrying (b1u/carry.h), for inked and painted keys: a trained network finds where everything
 * goes, and each drawing is the nearer key carried whole to where it is at that moment, and traced
 * again; spacing, anticipation and overshoot as below, straight from key to key (arcs, match and
 * tolerance have no effect).
 * By lines, for all other keys: the keys' lines are paired (by element id, by drawing order when
 * the keys have the same structure, else by registering one drawing onto the other: where each
 * region went is found as a block matcher finds motion, coarse to fine, so the features that slide
 * across a turning head go with each other and not with the hair round them), and the
 * in-betweens move them as rigidly as the keys allow: a part that turns between the keys swings
 * on an arc about its pivot instead of sliding along the straight line between its positions
 * (as-rigid-as-possible interpolation over a mesh of the drawing), and a run of three or more
 * keys carries the drawing along a circle spline through them, so a breakdown bends the path.
 * The spacing follows the timing chart: slow out of a key, slow into the next, even through a
 * breakdown; anticipation backs off before the first move and overshoot passes the last key and
 * settles. Lines that do not move between the keys stay exactly where they are (and what turns
 * about them keeps its pivot); a closed line that looks the same turned (a circle, an eye) turns
 * with the lines around it. A line (or a tone) found in only one key is in the drawings of that
 * key's half of the move, whole and carried with the lines round it, as an in-betweener draws it:
 * never drawn on like a pen writing, never faded; the part of a paired line that only one key
 * has grows or shrinks with the move.
 * Deterministic: the same keys give the same SVG bytes on every machine. */
#define B1U_IB_EVEN 0
#define B1U_IB_SLOW_OUT 1  /* leave each key slowly */
#define B1U_IB_SLOW_IN 2   /* arrive at each key slowly */
#define B1U_IB_SLOW_BOTH 3 /* both: the usual chart */

#define B1U_IB_BY_AUTO 0  /* carried when the keys are the ink tracer's drawings and the library has the network, else by lines */
#define B1U_IB_BY_LINES 1
#define B1U_IB_BY_CARRY 2

#define B1U_IB_MATCH_AUTO 0  /* ids, then the drawing order when the keys have the same structure, else geometry */
#define B1U_IB_MATCH_ORDER 1 /* shape i with shape i (the keys must have the same structure) */
#define B1U_IB_MATCH_SHAPE 2 /* geometry only: register the drawings and pair the lines that land on each other */

typedef struct {
    float fps;          /* frames per second (24) */
    int on;             /* a new drawing every `on` frames: 1 ones, 2 twos (the default), 3 threes */
    int ease;           /* the spacing between keys: B1U_IB_* (SLOW_BOTH) */
    float ease_power;   /* how strong the cushions are (2; 1 is even) */
    float anticipation; /* back by this fraction of the first move before it starts (0) */
    float overshoot;    /* past the last key by this fraction of the last move, then settle (0) */
    int match;          /* B1U_IB_MATCH_* */
    int arcs;           /* 1: parts move on arcs (the default); 0: straight lines, for comparison */
    float tolerance;    /* curve fit tolerance of the written paths, in drawing units (0.1) */
    int by;             /* how: B1U_IB_BY_* */
    int threads;        /* carrying: 0 one per processor; the result is the same */
    int size;           /* carrying: how many pixels wide (or high) the keys are drawn for it, about; 0: 2656, which
                         * suits the network and the tracer; fewer are quicker and coarser */
    int ground;         /* carrying, three keys or more: 1 (the default): what stands still in the keys is drawn once, and
                         * every drawing, the keys too, is laid over it (b1u_ground, below); 0: each stands for itself */
} b1u_ib_opts;

typedef struct {
    const char *path; /* the key's SVG */
    int frame;        /* its frame on the timeline (frames start at 0) */
    int breakdown;    /* 1: a breakdown: the motion passes through it without cushions */
    const float *chart; /* its timing chart: where each drawing up to the next key lies between the two (0: here, 1: at
                         * the next key; below 0 it backs off, above 1 it goes past). NULL: the spacing goes by `ease` */
    int charted;        /* how many places the chart has: one for each drawing between the two keys */
} b1u_ib_key;

typedef struct {
    int drawings;     /* SVGs written, the keys included */
    int frames;       /* frames on the timeline */
    int paired;       /* lines paired between keys (over all gaps) */
    int appearing;    /* lines only the later key of a gap has (in from the middle drawing) */
    int vanishing;    /* lines only the earlier key has (gone from the middle drawing) */
    int vertices;     /* the motion meshes' vertices and the links between them (over all gaps) */
    int links;
    int by_order;     /* gaps whose keys were paired by structure (the rest by ids or geometry) */
    int carried;      /* drawings made by carrying (no lines are paired for them) */
    int laid;         /* drawings laid over the shot's still ground, and how much of the picture that is */
    float ground;
    double ms;
} b1u_ib_stats;

void b1u_ib_defaults(b1u_ib_opts *o);

/* the in-betweens of n keys (frames increasing): dir/ib_00000.svg ... one per drawing (the keys
 * copied as they are, or laid over the ground) and dir/frames.txt with the time of each. Returns 0
 * on success. */
int b1u_inbetween(const b1u_ib_key *keys, int n, const b1u_ib_opts *o, const char *dir, b1u_ib_stats *st, char *err, size_t errn);

/* one in-between of two keys (SVG texts) at position u (0: the first key, 1: the second; outside
 * 0..1 the motion carries on): the SVG text (the caller frees), or NULL with err */
char *b1u_ib_pair(const char *svg_a, size_t na, const char *svg_b, size_t nb, const b1u_ib_opts *o, float u, size_t *len,
                  b1u_ib_stats *st, char *err, size_t errn);

/* ---- what stands still in a shot, drawn once (src/svg/ground.c). Each drawing of a shot is traced on
 * its own, so a painted background comes out a little different every time, and shimmers. Here it is
 * drawn once, from all the drawings of the shot, and each of them is laid over it as a cel is, cut out
 * to where it does not look the same. */
typedef struct {
    int size;    /* how many pixels wide (or high) the ground is drawn to be traced, about; 0: 2656, which suits the tracer */
    int threads; /* 0: one per processor; the result is the same */
    int inked;   /* the drawings are the ink tracer's (1), or line art (0) */
    const uint8_t *tell; /* which of the drawings tell what stands still: 1 for each that does. NULL: all of them */
} b1u_ground_opts;

typedef struct {
    int drawings, laid; /* the drawings, and those that lie over the ground now */
    float share;        /* how much of the picture is ground, the mean of all */
    double ms;
} b1u_ground_stats;

void b1u_ground_defaults(b1u_ground_opts *o);
/* svg: the n drawings of a shot in their order (SVG texts of one size, each from malloc), and their lengths. Each is
 * replaced by the same drawing over the ground, but for those in which nothing of it is to be seen. With fewer than three
 * that tell nothing is done. Returns 0, or -1 with err and the drawings as they were. */
int b1u_ground(char **svg, size_t *len, int n, const b1u_ground_opts *o, b1u_ground_stats *st, char *err, size_t errn);

#ifdef __cplusplus
}
#endif
#endif
