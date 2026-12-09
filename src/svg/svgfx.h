/*
 * B1U SVG filters (internal to src/svg): the filter primitives run on premultiplied float
 * RGBA buffers. svg.c reads <filter> elements into a b1u_fx and calls b1u_fx_apply.
 */
#ifndef B1U_SVGFX_H
#define B1U_SVGFX_H

enum {
    FX_BLUR = 0,
    FX_OFFSET,
    FX_FLOOD,
    FX_COMPOSITE,
    FX_MERGE,
    FX_BLEND,
    FX_CMATRIX,
    FX_COMPONENT,
    FX_DROPSHADOW,
    FX_MORPH,
    FX_TURB,
    FX_DISP,
    FX_TILE,
    FX_PASS /* not drawn: the input passes through */
};

/* inputs: a primitive index (>= 0), or one of these */
enum { FXI_SOURCE = -1, FXI_ALPHA = -2, FXI_NONE = -3 };

enum { FXC_OVER = 0, FXC_IN, FXC_OUT, FXC_ATOP, FXC_XOR, FXC_ARITH, FXC_LIGHTER };

enum {
    FXB_NORMAL = 0,
    FXB_MULTIPLY,
    FXB_SCREEN,
    FXB_DARKEN,
    FXB_LIGHTEN,
    FXB_OVERLAY,
    FXB_DODGE,
    FXB_BURN,
    FXB_HARD,
    FXB_SOFT,
    FXB_DIFF,
    FXB_EXCL,
    FXB_HUE,
    FXB_SAT,
    FXB_COLOR,
    FXB_LUM
};

enum { FXF_IDENTITY = 0, FXF_TABLE, FXF_DISCRETE, FXF_LINEAR, FXF_GAMMA };

#define FX_MAX_TABLE 32
#define FX_MAX_MERGE 16

typedef struct {
    int type, nv;
    float v[FX_MAX_TABLE];
    float slope, intercept, amplitude, exponent, offset;
} b1u_fxfunc;

typedef struct {
    int type;
    int in1, in2;
    int linear;    /* color-interpolation-filters: linearRGB (1) or sRGB (0) */
    float a, b;    /* blur: std deviation x, y; offset: dx, dy; morphology: radius x, y;
                      turbulence: base frequency x, y; displacement: scale (a) */
    float c[4];    /* flood and shadow colour, straight alpha, sRGB */
    float dx, dy;  /* drop shadow offset */
    int op;        /* composite operator, blend mode, colour matrix kind (0 matrix, 1 saturate,
                      2 hueRotate, 3 luminanceToAlpha), dilate (1) or erode (0), turbulence
                      kind (1 fractal noise), displacement x channel */
    int op2;       /* displacement y channel; turbulence octaves */
    float k[4];    /* arithmetic k1..k4; turbulence seed in k[0], stitch in k[1] */
    float m[20];   /* colour matrix, or saturate / hue angle in m[0] */
    b1u_fxfunc fn[4];
    int nmerge;
    int merge[FX_MAX_MERGE];
    int has_sub[4];
    float sub[4]; /* primitive subregion x, y, width, height (primitive units) */
} b1u_fxprim;

typedef struct {
    char id[64];
    int region_user;  /* filterUnits userSpaceOnUse */
    int prim_obb;     /* primitiveUnits objectBoundingBox */
    float region[4];  /* x, y, width, height */
    int nprim;
    b1u_fxprim *p;
    int unsupported;  /* primitives passed through */
} b1u_fx;

/* one run of a filter over a buffer */
typedef struct {
    int x0, y0, w, h; /* the buffer's rectangle in canvas pixels */
    int region[4];    /* the filter region in canvas pixels: x0, y0, x1, y1 */
    float tf[6];      /* primitive units -> canvas pixels */
} b1u_fxrun;

/* how far (in pixels) a result reaches from its input, x and y */
void b1u_fx_margin(const b1u_fx *f, const float tf[6], int *mx, int *my);

/* run the filter: src is the SourceGraphic (premultiplied sRGB RGBA, w*h*4) and out
 * receives the result in the same form; returns 0, or -1 when out of memory */
int b1u_fx_apply(const b1u_fx *f, const b1u_fxrun *r, const float *src, float *out);

#endif
