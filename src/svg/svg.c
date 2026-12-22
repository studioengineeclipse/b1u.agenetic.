/*
 * B1U SVG: reader and anti-aliased rasterizer, from scratch (see include/b1u/svg.h).
 *
 * Reading is two passes over the XML text. The first collects what may be referenced
 * before it is defined: gradients (with their stops and href chains), <style> rules, and
 * the offsets of elements with an id (for <use>, clip paths, masks and filters). The
 * second walks the tree in document order with the inherited style and the current
 * transform, and turns every visible element into a shape: path commands normalised to
 * moves, lines, cubics and closes in the root's user space, and a fill and a stroke paint.
 *
 * The shapes go into a display list. An element with opacity, a clip path, a mask or a
 * filter becomes a group around its content; its clip path and mask are read where it
 * ends (their bounding-box units need its content's box) and stored after it as blocks
 * the list skips. A group is drawn to a premultiplied float buffer, then filtered
 * (svgfx.c), clipped, masked and composited with its opacity.
 *
 * Drawing fills a shape with Skia's analytic coverage (aaa.c), as Chromium draws it on the
 * CPU. Glyphs, curved strokes and shapes beyond Skia's fixed-point range take the area
 * rasterizer here instead: the shape flattened through the canvas matrix to within a tenth
 * of a pixel and filled scanline by scanline, 16 sub-scanlines per pixel row, each
 * crossing's span added with its exact horizontal coverage, the winding counted for the
 * fill rule. A stroke is the nonzero union of a quad per segment, a wedge or disc per join,
 * and its caps.
 */
#include "b1u/svg.h"
#include "aaa.h"
#include "font.h"
#include "svgfx.h"

#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define SVG_PI 3.14159265358979323846f
#define SUBS 16          /* sub-scanlines per pixel row */
#define FLAT_TOL 0.1f    /* curve flattening tolerance, px */
#define MAX_DEPTH 48     /* nesting and <use> recursion */

/* ------------------------------------------------------------------ matrices */

void b1u_mat_mul(const float a[6], const float b[6], float r[6]) {
    float t[6];
    t[0] = b[0] * a[0] + b[2] * a[1];
    t[1] = b[1] * a[0] + b[3] * a[1];
    t[2] = b[0] * a[2] + b[2] * a[3];
    t[3] = b[1] * a[2] + b[3] * a[3];
    t[4] = b[0] * a[4] + b[2] * a[5] + b[4];
    t[5] = b[1] * a[4] + b[3] * a[5] + b[5];
    memcpy(r, t, sizeof t);
}

int b1u_mat_inv(const float a[6], float r[6]) {
    float det = a[0] * a[3] - a[1] * a[2];
    if (fabsf(det) < 1e-12f) return 0;
    float id = 1.0f / det, t[6];
    t[0] = a[3] * id;
    t[1] = -a[1] * id;
    t[2] = -a[2] * id;
    t[3] = a[0] * id;
    t[4] = -(t[0] * a[4] + t[2] * a[5]);
    t[5] = -(t[1] * a[4] + t[3] * a[5]);
    memcpy(r, t, sizeof t);
    return 1;
}

static void mat_id(float m[6]) {
    m[0] = m[3] = 1;
    m[1] = m[2] = m[4] = m[5] = 0;
}

static void mat_apply(const float m[6], float x, float y, float *ox, float *oy) {
    *ox = m[0] * x + m[2] * y + m[4];
    *oy = m[1] * x + m[3] * y + m[5];
}

static float mat_scale(const float m[6]) { return sqrtf(fabsf(m[0] * m[3] - m[1] * m[2])); }

/* ------------------------------------------------------------------ storage */

static int grow(void **p, int *cap, int need, size_t sz) {
    if (need <= *cap) return 0;
    int nc = *cap ? *cap : 64;
    while (nc < need) nc *= 2;
    void *q = realloc(*p, (size_t)nc * sz);
    if (!q) return -1;
    *p = q;
    *cap = nc;
    return 0;
}

enum { PC_MOVE = 0, PC_LINE, PC_CUBIC, PC_CLOSE };
/* A path command. A cubic may stand for a curve Chromium keeps as Skia's quad or conic: then
 * q[2] > 0 is the conic's weight (1 for a quad) and (q[0], q[1]) its control point. The cubic
 * is the quad itself raised to degree three, or for a quarter-ellipse conic the usual cubic of
 * that quarter. Only the edges that follow Skia exactly (aaa_shape_path, hair_shape) use it. */
typedef struct {
    int op;
    float p[6];
    float q[3];
} pcmd;

#define CONIC_W 0.707106781f /* SK_ScalarRoot2Over2: the weight of a quarter ellipse's conic */

enum { PAINT_NONE = 0, PAINT_COLOR, PAINT_GRAD, PAINT_PAT };
typedef struct {
    int kind;
    float c[4];  /* colour (straight alpha) */
    int grad;    /* gradient index, or (PAINT_PAT) pattern tile index */
    float gm[6]; /* gradient space (or pattern tile space) -> root user space */
} paint;

/* a pattern's tile: its content's items (drawn in tile space), and its size there */
typedef struct {
    long off;    /* the <pattern> holding the content */
    float C[6];  /* content -> tile space (viewBox, or bounding box units) */
    float tw, th;
    int i0, i1;
} patr;

typedef struct {
    float off, c[4];
} gstop;

#define MAX_STOPS 64
enum { GA_X1, GA_Y1, GA_X2, GA_Y2, GA_CX, GA_CY, GA_R, GA_FX, GA_FY, GA_N };
typedef struct {
    char id[64], href[64];
    int radial, units_user, spread;
    int has_units, has_spread, has_tf, has[GA_N], pct[GA_N];
    float tf[6], v[GA_N];
    int nstop;
    gstop stops[MAX_STOPS];
    int resolved;
} grad;

typedef struct {
    int c0, nc;
    paint fill, stroke;
    float fill_a, stroke_a; /* opacity multipliers */
    int evenodd;
    float sw; /* stroke width in root user units */
    float swv[4]; /* the stroke width along the element's x and y axes, in root space (Skia's hairline test) */
    int join, cap;
    float miter;
    int ndash;
    float dash[8], dash_off;
    float embolden; /* synthetic bold: the fill grows by half this on each side (root units) */
    float bb[4];    /* bounds in root user space, the stroke included */
    int plain_rect; /* an axis-aligned <rect> without rounded corners (Chromium frames its stroke directly);
                     * 2: text decorations, rects of M L L L Z each (Chromium fills them as rects) */
    int glyph;      /* text glyphs: coverage as a font rasterizer gives it, not Skia's path filler */
    float vr[4];    /* Blink's visual rect for the shape (its drawable bounds), in root space */
    int vr_ok;      /* vr is known (no rotation or skew, not text or a marker's content) */
    int id1;        /* 1 + the offset of the element's id in b1u_svg.idpool, or 0 */
    int layer1;     /* the same for the id of the outermost group it is in */
    int mid1;       /* 1 + the index of its middle line in b1u_svg.mid, or 0 */
} shape;

/* a stroke drawn as its outline: its middle line (data-mid) and widths along it (data-width) */
typedef struct {
    pcmd *cmd;
    int nc;
    float *w;
    int nw;
} middle;

typedef struct {
    char sel[96];
    char *decl;
} cssrule;

typedef struct {
    char id[64];
    long off;
} idref;

/* the display list: shapes, and groups drawn offscreen (opacity, clip path, mask, filter) */
enum { IT_SHAPE = 0, IT_PUSH, IT_POP, IT_SKIP };
typedef struct {
    int kind, idx; /* a shape, a group, or (IT_SKIP) the index after a block of definitions */
} item;

typedef struct {
    float opacity;
    int start, end;       /* the indices of the group's IT_PUSH and IT_POP */
    int clip0, clip1;     /* the clip path's items (clip1 > clip0), or none */
    int mask0, mask1;     /* the mask's items */
    int has_mask, mask_alpha, mask_linear;
    float mreg[4], mm[6]; /* the mask region (x, y, w, h) and its space -> root */
    int fx;               /* a filter, or -1 */
    float freg[4], fm[6]; /* the filter region and its space -> root */
    float ftf[6];         /* filter primitive units -> root */
    float bb[4];          /* what the group can draw, in root space */
    int sh0, c0, pt0;     /* the shape, command and pattern counts when it began */
    float lb[4];          /* the bounds Blink gives its layer (its content's visual rects), in root space */
    int lb_ok;            /* lb is known */
    long unk0;            /* pctx.vr_unknown when it began */
    int vclip;            /* a nested viewport's clip (Blink: a clip node, not an effect) */
} grp;

struct b1u_svg {
    float vb[4], width, height;
    pcmd *cmd;
    int ncmd, capcmd;
    shape *sh;
    int nsh, capsh;
    grad *g;
    int ng, capg;
    item *it;
    int nit, capit;
    grp *gr;
    int ngr, capgr;
    b1u_fx *fx;
    int nfx, capfx;
    int skipped;
    char skipped_names[96];
    int par_al, par_sl; /* the root's preserveAspectRatio */
    patr *pat;
    int npat, cappat;
    char *idpool; /* the ids of shapes' elements, each ending in a NUL */
    int nidpool, capidpool;
    middle *mid;
    int nmid, capmid;
};

/* parsing context (not kept) */
struct istyle;

typedef struct {
    b1u_svg *s;
    const char *text, *end;
    struct istyle *isc; /* inherited styles already found, by element offset */
    int nisc, capisc;
    cssrule *css;
    int ncss, capcss;
    idref *ids;
    int nids, capids;
    int failed;
    int uses, use_depth; /* <use> expansions in all, and nested */
    char *err;
    size_t errn;
    /* scratch for a path in local coordinates */
    pcmd *loc;
    int nloc, caploc;
    int in_clip;    /* walking a clipPath's content: shapes only, painted as coverage */
    long refs[32];  /* clipPath, mask and filter elements being expanded (cycles) */
    int nrefs;
    const float *bbox_over; /* text: the object bounding box for the next shape's paint */
    float emb;              /* text: synthetic bold for the next shape (local units) */
    int glyph;              /* text: the next shape is glyphs */
    unsigned char *lflag;   /* per loc command: 1 for an arc's pieces before its last */
    int caplflag, arc_inner;
    long markers;  /* marker instances drawn (a bound) */
    int plain_rect; /* the geometry in loc is a <rect> without rounded corners (2: decoration rects) */
    int pdepth;    /* the depth of the element being drawn */
    long patterns; /* pattern contents walked (a bound) */
    float shape_ctm[6]; /* the transform of the last shape drawn (folding a group into it) */
    int in_marker;      /* walking a marker's content */
    long vr_unknown;    /* drawings Blink bounds that B1U does not keep (alpha 0, opacity 0) */
    const char *shape_id; /* the id of the element whose shape is being added (shape_idl bytes) */
    int shape_idl;
    const char *layer;    /* the id of the outermost group being walked (layerl bytes), or NULL */
    int layerl;
    int geom;           /* the shape being added: 0 a path, polyline or polygon, 1 a line, 2 a rect,
                         * circle or ellipse (LayoutSVGShape's geometry types) */
} pctx;

/* ------------------------------------------------------------------ numbers and colours */

static int is_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

static const char *skip_wsc(const char *p, const char *e) {
    while (p < e && (is_ws(*p) || *p == ',')) p++;
    return p;
}

/* a float in SVG/CSS syntax; no locale. Returns the end, or p if none. */
static const char *parse_float(const char *p, const char *e, float *out) {
    const char *q = p;
    double sign = 1, v = 0;
    int digits = 0;
    if (q < e && (*q == '+' || *q == '-')) {
        if (*q == '-') sign = -1;
        q++;
    }
    while (q < e && *q >= '0' && *q <= '9') {
        v = v * 10 + (*q - '0');
        q++;
        digits++;
    }
    if (q < e && *q == '.') {
        q++;
        double f = 0.1;
        while (q < e && *q >= '0' && *q <= '9') {
            v += (*q - '0') * f;
            f *= 0.1;
            q++;
            digits++;
        }
    }
    if (!digits) return p;
    if (q < e && (*q == 'e' || *q == 'E')) {
        const char *r = q + 1;
        int es = 1, ev = 0, ed = 0;
        if (r < e && (*r == '+' || *r == '-')) {
            if (*r == '-') es = -1;
            r++;
        }
        while (r < e && *r >= '0' && *r <= '9') {
            if (ev < 400) ev = ev * 10 + (*r - '0');
            r++;
            ed++;
        }
        if (ed) {
            v *= pow(10.0, es * ev);
            q = r;
        }
    }
    *out = (float)(sign * v);
    return q;
}

/* a length with a unit; percentages relative to ref */
static float parse_length_s(const char *p, const char *e, float ref, int *ok) {
    float v = 0;
    p = skip_wsc(p, e);
    const char *q = parse_float(p, e, &v);
    if (q == p) {
        if (ok) *ok = 0;
        return 0;
    }
    if (ok) *ok = 1;
    if (q < e) {
        if (*q == '%') return v * ref / 100.0f;
        if (q + 1 < e) {
            if (!strncmp(q, "px", 2)) return v;
            if (!strncmp(q, "pt", 2)) return v * (96.0f / 72.0f);
            if (!strncmp(q, "pc", 2)) return v * 16.0f;
            if (!strncmp(q, "mm", 2)) return v * (96.0f / 25.4f);
            if (!strncmp(q, "cm", 2)) return v * (96.0f / 2.54f);
            if (!strncmp(q, "in", 2)) return v * 96.0f;
            if (!strncmp(q, "em", 2)) return v * 16.0f;
            if (!strncmp(q, "ex", 2)) return v * 8.0f;
        }
    }
    return v;
}

typedef struct {
    const char *n;
    unsigned rgb;
} ncolor;
static const ncolor named[] = {
    {"aliceblue", 0xf0f8ff}, {"antiquewhite", 0xfaebd7}, {"aqua", 0x00ffff}, {"aquamarine", 0x7fffd4}, {"azure", 0xf0ffff},
    {"beige", 0xf5f5dc}, {"bisque", 0xffe4c4}, {"black", 0x000000}, {"blanchedalmond", 0xffebcd}, {"blue", 0x0000ff},
    {"blueviolet", 0x8a2be2}, {"brown", 0xa52a2a}, {"burlywood", 0xdeb887}, {"cadetblue", 0x5f9ea0}, {"chartreuse", 0x7fff00},
    {"chocolate", 0xd2691e}, {"coral", 0xff7f50}, {"cornflowerblue", 0x6495ed}, {"cornsilk", 0xfff8dc}, {"crimson", 0xdc143c},
    {"cyan", 0x00ffff}, {"darkblue", 0x00008b}, {"darkcyan", 0x008b8b}, {"darkgoldenrod", 0xb8860b}, {"darkgray", 0xa9a9a9},
    {"darkgreen", 0x006400}, {"darkgrey", 0xa9a9a9}, {"darkkhaki", 0xbdb76b}, {"darkmagenta", 0x8b008b}, {"darkolivegreen", 0x556b2f},
    {"darkorange", 0xff8c00}, {"darkorchid", 0x9932cc}, {"darkred", 0x8b0000}, {"darksalmon", 0xe9967a}, {"darkseagreen", 0x8fbc8f},
    {"darkslateblue", 0x483d8b}, {"darkslategray", 0x2f4f4f}, {"darkslategrey", 0x2f4f4f}, {"darkturquoise", 0x00ced1},
    {"darkviolet", 0x9400d3}, {"deeppink", 0xff1493}, {"deepskyblue", 0x00bfff}, {"dimgray", 0x696969}, {"dimgrey", 0x696969},
    {"dodgerblue", 0x1e90ff}, {"firebrick", 0xb22222}, {"floralwhite", 0xfffaf0}, {"forestgreen", 0x228b22}, {"fuchsia", 0xff00ff},
    {"gainsboro", 0xdcdcdc}, {"ghostwhite", 0xf8f8ff}, {"gold", 0xffd700}, {"goldenrod", 0xdaa520}, {"gray", 0x808080},
    {"green", 0x008000}, {"greenyellow", 0xadff2f}, {"grey", 0x808080}, {"honeydew", 0xf0fff0}, {"hotpink", 0xff69b4},
    {"indianred", 0xcd5c5c}, {"indigo", 0x4b0082}, {"ivory", 0xfffff0}, {"khaki", 0xf0e68c}, {"lavender", 0xe6e6fa},
    {"lavenderblush", 0xfff0f5}, {"lawngreen", 0x7cfc00}, {"lemonchiffon", 0xfffacd}, {"lightblue", 0xadd8e6}, {"lightcoral", 0xf08080},
    {"lightcyan", 0xe0ffff}, {"lightgoldenrodyellow", 0xfafad2}, {"lightgray", 0xd3d3d3}, {"lightgreen", 0x90ee90}, {"lightgrey", 0xd3d3d3},
    {"lightpink", 0xffb6c1}, {"lightsalmon", 0xffa07a}, {"lightseagreen", 0x20b2aa}, {"lightskyblue", 0x87cefa},
    {"lightslategray", 0x778899}, {"lightslategrey", 0x778899}, {"lightsteelblue", 0xb0c4de}, {"lightyellow", 0xffffe0},
    {"lime", 0x00ff00}, {"limegreen", 0x32cd32}, {"linen", 0xfaf0e6}, {"magenta", 0xff00ff}, {"maroon", 0x800000},
    {"mediumaquamarine", 0x66cdaa}, {"mediumblue", 0x0000cd}, {"mediumorchid", 0xba55d3}, {"mediumpurple", 0x9370db},
    {"mediumseagreen", 0x3cb371}, {"mediumslateblue", 0x7b68ee}, {"mediumspringgreen", 0x00fa9a}, {"mediumturquoise", 0x48d1cc},
    {"mediumvioletred", 0xc71585}, {"midnightblue", 0x191970}, {"mintcream", 0xf5fffa}, {"mistyrose", 0xffe4e1}, {"moccasin", 0xffe4b5},
    {"navajowhite", 0xffdead}, {"navy", 0x000080}, {"oldlace", 0xfdf5e6}, {"olive", 0x808000}, {"olivedrab", 0x6b8e23},
    {"orange", 0xffa500}, {"orangered", 0xff4500}, {"orchid", 0xda70d6}, {"palegoldenrod", 0xeee8aa}, {"palegreen", 0x98fb98},
    {"paleturquoise", 0xafeeee}, {"palevioletred", 0xdb7093}, {"papayawhip", 0xffefd5}, {"peachpuff", 0xffdab9}, {"peru", 0xcd853f},
    {"pink", 0xffc0cb}, {"plum", 0xdda0dd}, {"powderblue", 0xb0e0e6}, {"purple", 0x800080}, {"rebeccapurple", 0x663399},
    {"red", 0xff0000}, {"rosybrown", 0xbc8f8f}, {"royalblue", 0x4169e1}, {"saddlebrown", 0x8b4513}, {"salmon", 0xfa8072},
    {"sandybrown", 0xf4a460}, {"seagreen", 0x2e8b57}, {"seashell", 0xfff5ee}, {"sienna", 0xa0522d}, {"silver", 0xc0c0c0},
    {"skyblue", 0x87ceeb}, {"slateblue", 0x6a5acd}, {"slategray", 0x708090}, {"slategrey", 0x708090}, {"snow", 0xfffafa},
    {"springgreen", 0x00ff7f}, {"steelblue", 0x4682b4}, {"tan", 0xd2b48c}, {"teal", 0x008080}, {"thistle", 0xd8bfd8},
    {"tomato", 0xff6347}, {"turquoise", 0x40e0d0}, {"violet", 0xee82ee}, {"wheat", 0xf5deb3}, {"white", 0xffffff},
    {"whitesmoke", 0xf5f5f5}, {"yellow", 0xffff00}, {"yellowgreen", 0x9acd32},
};

static int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* a CSS colour into rgba 0..1; returns 1 if it is one */
static int parse_color(const char *p, const char *e, float c[4]) {
    while (p < e && is_ws(*p)) p++;
    while (e > p && is_ws(e[-1])) e--;
    size_t n = (size_t)(e - p);
    if (!n) return 0;
    c[3] = 1;
    if (*p == '#') {
        int d[8], k = 0;
        for (const char *q = p + 1; q < e && k < 8; q++) {
            int h = hexv(*q);
            if (h < 0) return 0;
            d[k++] = h;
        }
        if (k == 3 || k == 4) {
            for (int i = 0; i < 3; i++) c[i] = (float)(d[i] * 17) / 255.0f;
            if (k == 4) c[3] = (float)(d[3] * 17) / 255.0f;
            return 1;
        }
        if (k == 6 || k == 8) {
            for (int i = 0; i < 3; i++) c[i] = (float)(d[2 * i] * 16 + d[2 * i + 1]) / 255.0f;
            if (k == 8) c[3] = (float)(d[6] * 16 + d[7]) / 255.0f;
            return 1;
        }
        return 0;
    }
    if (n > 4 && (!strncmp(p, "rgb(", 4) || !strncmp(p, "rgba(", 5))) {
        const char *q = p + (p[3] == 'a' ? 5 : 4);
        for (int i = 0; i < 4; i++) {
            q = skip_wsc(q, e);
            while (q < e && *q == '/') q = skip_wsc(q + 1, e);
            float v;
            const char *r = parse_float(q, e, &v);
            if (r == q) {
                if (i == 3) break;
                return 0;
            }
            int pct = r < e && *r == '%';
            if (pct) r++;
            if (i < 3) c[i] = pct ? v / 100.0f : v / 255.0f;
            else c[3] = pct ? v / 100.0f : v;
            q = r;
        }
        for (int i = 0; i < 4; i++) c[i] = c[i] < 0 ? 0 : c[i] > 1 ? 1 : c[i];
        return 1;
    }
    if (n > 4 && (!strncmp(p, "hsl(", 4) || !strncmp(p, "hsla(", 5))) {
        /* hue (deg, grad, rad or turn), saturation and lightness (percentages, or bare
         * numbers meaning the same in the space-separated syntax), alpha */
        const char *q = p + (p[3] == 'a' ? 5 : 4);
        float v[4] = {0, 0, 0, 1};
        for (int i = 0; i < 4; i++) {
            q = skip_wsc(q, e);
            while (q < e && *q == '/') q = skip_wsc(q + 1, e);
            const char *r = parse_float(q, e, &v[i]);
            if (r == q) {
                if (i == 3) break;
                return 0;
            }
            if (!i) {
                if (e - r >= 3 && !strncmp(r, "deg", 3)) r += 3;
                else if (e - r >= 4 && !strncmp(r, "grad", 4)) v[0] *= 0.9f, r += 4;
                else if (e - r >= 3 && !strncmp(r, "rad", 3)) v[0] *= 57.2957795f, r += 3;
                else if (e - r >= 4 && !strncmp(r, "turn", 4)) v[0] *= 360.0f, r += 4;
            } else if (r < e && *r == '%') {
                r++;
                if (i == 3) v[3] /= 100.0f;
            }
            q = r;
        }
        /* CSS Color 4's hsl-to-rgb, in float as Chromium works it out */
        float h = fmodf(v[0], 360.0f), s = v[1] / 100.0f, l = v[2] / 100.0f;
        if (h < 0) h += 360.0f;
        s = s < 0 ? 0 : s > 1 ? 1 : s;
        l = l < 0 ? 0 : l > 1 ? 1 : l;
        float a = s * (l < 1.0f - l ? l : 1.0f - l);
        static const float n0[3] = {0, 8, 4};
        for (int i = 0; i < 3; i++) {
            float k = fmodf(n0[i] + h / 30.0f, 12.0f), t = k - 3.0f < 9.0f - k ? k - 3.0f : 9.0f - k;
            t = t > 1 ? 1 : t < -1 ? -1 : t;
            c[i] = l - a * t;
        }
        c[3] = v[3] < 0 ? 0 : v[3] > 1 ? 1 : v[3];
        return 1;
    }
    char low[32];
    if (n >= sizeof low) return 0;
    for (size_t i = 0; i < n; i++) low[i] = (char)tolower((unsigned char)p[i]);
    low[n] = 0;
    if (!strcmp(low, "transparent")) {
        c[0] = c[1] = c[2] = c[3] = 0;
        return 1;
    }
    int lo = 0, hi = (int)(sizeof named / sizeof named[0]) - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2, r = strcmp(low, named[mid].n);
        if (!r) {
            unsigned v = named[mid].rgb;
            c[0] = (float)((v >> 16) & 255) / 255.0f;
            c[1] = (float)((v >> 8) & 255) / 255.0f;
            c[2] = (float)(v & 255) / 255.0f;
            return 1;
        }
        if (r < 0) hi = mid - 1;
        else lo = mid + 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ XML */

typedef struct {
    const char *n;
    int nl;
    const char *v;
    int vl;
} xattr;

#define MAX_ATTR 64
typedef struct {
    const char *name;
    int nl;
    int na;
    xattr a[MAX_ATTR];
    int selfclose;
    const char *start, *after;
} xtag;

enum { XT_EOF = 0, XT_START, XT_END };

static const char *find_str(const char *p, const char *e, const char *s) {
    size_t n = strlen(s);
    while (p + n <= e) {
        if (*p == *s && !memcmp(p, s, n)) return p;
        p++;
    }
    return NULL;
}

static const char *xml_next(const char *p, const char *e, xtag *t, int *kind) {
    for (;;) {
        while (p < e && *p != '<') p++;
        if (p >= e) {
            *kind = XT_EOF;
            return e;
        }
        if (e - p >= 4 && !memcmp(p, "<!--", 4)) {
            const char *q = find_str(p + 4, e, "-->");
            p = q ? q + 3 : e;
            continue;
        }
        if (e - p >= 9 && !memcmp(p, "<![CDATA[", 9)) {
            const char *q = find_str(p + 9, e, "]]>");
            p = q ? q + 3 : e;
            continue;
        }
        if (p + 1 < e && p[1] == '?') {
            const char *q = find_str(p + 2, e, "?>");
            p = q ? q + 2 : e;
            continue;
        }
        if (p + 1 < e && p[1] == '!') {
            int depth = 0;
            p += 2;
            while (p < e) {
                if (*p == '[') depth++;
                else if (*p == ']') depth--;
                else if (*p == '>' && depth <= 0) break;
                p++;
            }
            if (p < e) p++;
            continue;
        }
        if (p + 1 < e && p[1] == '/') {
            p += 2;
            t->name = p;
            while (p < e && !is_ws(*p) && *p != '>') p++;
            t->nl = (int)(p - t->name);
            while (p < e && *p != '>') p++;
            if (p < e) p++;
            *kind = XT_END;
            return p;
        }
        t->start = p;
        p++;
        t->name = p;
        while (p < e && !is_ws(*p) && *p != '>' && *p != '/') p++;
        t->nl = (int)(p - t->name);
        t->na = 0;
        t->selfclose = 0;
        for (;;) {
            while (p < e && is_ws(*p)) p++;
            if (p >= e) break;
            if (*p == '>') {
                p++;
                break;
            }
            if (*p == '/' && p + 1 < e && p[1] == '>') {
                p += 2;
                t->selfclose = 1;
                break;
            }
            const char *an = p;
            while (p < e && !is_ws(*p) && *p != '=' && *p != '>' && *p != '/') p++;
            int anl = (int)(p - an);
            if (!anl) {
                p++;
                continue;
            }
            while (p < e && is_ws(*p)) p++;
            const char *av = p;
            int avl = 0;
            if (p < e && *p == '=') {
                p++;
                while (p < e && is_ws(*p)) p++;
                if (p < e && (*p == '"' || *p == '\'')) {
                    char q = *p++;
                    av = p;
                    while (p < e && *p != q) p++;
                    avl = (int)(p - av);
                    if (p < e) p++;
                } else {
                    av = p;
                    while (p < e && !is_ws(*p) && *p != '>') p++;
                    avl = (int)(p - av);
                }
            }
            if (t->na < MAX_ATTR) {
                t->a[t->na].n = an;
                t->a[t->na].nl = anl;
                t->a[t->na].v = av;
                t->a[t->na].vl = avl;
                t->na++;
            }
        }
        t->after = p;
        *kind = XT_START;
        return p;
    }
}

static int name_is(const char *n, int nl, const char *s) { return (int)strlen(s) == nl && !memcmp(n, s, (size_t)nl); }

/* the local part of a possibly prefixed name ("svg:path" -> "path") */
static void local_name(const char **n, int *nl) {
    for (int i = 0; i < *nl; i++)
        if ((*n)[i] == ':') {
            *n += i + 1;
            *nl -= i + 1;
            return;
        }
}

static const xattr *attr(const xtag *t, const char *name) {
    for (int i = 0; i < t->na; i++)
        if (name_is(t->a[i].n, t->a[i].nl, name)) return &t->a[i];
    return NULL;
}

/* an attribute's value, entities decoded, into buf */
static int attr_str(const xattr *a, char *buf, size_t bn) {
    if (!a || !bn) return 0;
    size_t k = 0;
    for (int i = 0; i < a->vl && k + 1 < bn; i++) {
        char c = a->v[i];
        if (c == '&') {
            const char *s = a->v + i, *e = a->v + a->vl, *semi = memchr(s, ';', (size_t)(e - s));
            if (semi && semi - s < 12) {
                int len = (int)(semi - s);
                int ch = -1;
                if (len == 4 && !memcmp(s, "&amp", 4)) ch = '&';
                else if (len == 3 && !memcmp(s, "&lt", 3)) ch = '<';
                else if (len == 3 && !memcmp(s, "&gt", 3)) ch = '>';
                else if (len == 5 && !memcmp(s, "&quot", 5)) ch = '"';
                else if (len == 5 && !memcmp(s, "&apos", 5)) ch = '\'';
                else if (len > 2 && s[1] == '#') ch = (int)(s[2] == 'x' ? strtol(s + 3, NULL, 16) : strtol(s + 2, NULL, 10));
                if (ch > 0 && ch < 128) {
                    buf[k++] = (char)ch;
                    i += len;
                    continue;
                }
            }
        }
        buf[k++] = c;
    }
    buf[k] = 0;
    return 1;
}

/* past the element whose start tag ends at p (its children and its end tag) */
static const char *skip_subtree(const char *p, const char *e) {
    int depth = 1, kind;
    xtag t;
    while (depth > 0) {
        p = xml_next(p, e, &t, &kind);
        if (kind == XT_EOF) return e;
        if (kind == XT_START && !t.selfclose) depth++;
        else if (kind == XT_END) depth--;
    }
    return p;
}

/* ------------------------------------------------------------------ style */

enum { PK_NONE = 0, PK_COLOR, PK_URL, PK_CURRENT };
enum { JOIN_MITER = 0, JOIN_ROUND, JOIN_BEVEL };
enum { CAP_BUTT = 0, CAP_ROUND, CAP_SQUARE };

typedef struct {
    float ctm[6];
    int fill_k, stroke_k;
    float fill_c[4], stroke_c[4];
    char fill_url[64], stroke_url[64];
    float fill_fb[4], stroke_fb[4]; /* url() fallback colours */
    int fill_hasfb, stroke_hasfb;
    float color[4];
    float fill_op, stroke_op, op_parent, op_own;
    float sw;
    int evenodd, join, cap;
    float miter;
    int ndash;
    float dash[8], dash_off;
    int display_none, hidden;
    int clip_rule; /* evenodd (inherited) */
    char clip_url[64], mask_url[64], filter_url[64]; /* not inherited */
    /* text, inherited */
    char font_family[128];
    float font_size, fs_parent; /* user units; the parent's (for em, %, larger) */
    int font_weight, font_italic, text_anchor, dom_base, space_pre;
    float letter_sp, word_sp;
    /* text, not inherited */
    int bshift_kind, align_base, decor; /* baseline-shift: 0 none, 1 length, 2 sub, 3 super */
    float bshift;
    char mk[3][64];   /* marker-start, marker-mid, marker-end (inherited) */
    int overflow_vis; /* overflow: visible or auto (not inherited) */
} style;

static void style_root(style *st) {
    memset(st, 0, sizeof *st);
    mat_id(st->ctm);
    st->fill_k = PK_COLOR;
    st->fill_c[3] = 1; /* black */
    st->stroke_k = PK_NONE;
    st->color[3] = 1;
    st->fill_op = st->stroke_op = st->op_parent = st->op_own = 1;
    st->sw = 1;
    st->miter = 4;
    st->font_size = st->fs_parent = 16;
    st->font_weight = 400;
}

/* a child's inherited start (opacity and display do not inherit; opacity composes) */
static void style_child(const style *p, style *c) {
    *c = *p;
    c->op_parent = p->op_parent * p->op_own;
    c->op_own = 1;
    c->display_none = 0;
    c->clip_url[0] = c->mask_url[0] = c->filter_url[0] = 0;
    c->fs_parent = p->font_size;
    c->bshift_kind = c->align_base = c->decor = 0;
    c->bshift = 0;
    c->overflow_vis = 0;
}

/* "url(#id)" (or "none") into out */
static void parse_url(const char *p, const char *e, char out[64]) {
    out[0] = 0;
    while (p < e && is_ws(*p)) p++;
    if (e - p < 5 || strncmp(p, "url(", 4)) return;
    const char *q = p + 4, *r = memchr(q, ')', (size_t)(e - q));
    if (!r) return;
    while (q < r && (is_ws(*q) || *q == '\'' || *q == '"')) q++;
    if (q < r && *q == '#') q++;
    while (r > q && (is_ws(r[-1]) || r[-1] == '\'' || r[-1] == '"')) r--;
    size_t n = (size_t)(r - q);
    if (n > 63) n = 63;
    memcpy(out, q, n);
    out[n] = 0;
}

static int parse_paint(const char *p, const char *e, int *kind, float c[4], char url[64], float fb[4], int *hasfb) {
    while (p < e && is_ws(*p)) p++;
    while (e > p && is_ws(e[-1])) e--;
    if (e - p == 4 && !strncmp(p, "none", 4)) {
        *kind = PK_NONE;
        return 1;
    }
    if (e - p == 12 && !strncasecmp(p, "currentColor", 12)) {
        *kind = PK_CURRENT;
        return 1;
    }
    if (e - p > 4 && !strncmp(p, "url(", 4)) {
        const char *q = p + 4, *r = memchr(q, ')', (size_t)(e - q));
        if (!r) return 0;
        while (q < r && (is_ws(*q) || *q == '\'' || *q == '"')) q++;
        if (q < r && *q == '#') q++;
        const char *qe = r;
        while (qe > q && (is_ws(qe[-1]) || qe[-1] == '\'' || qe[-1] == '"')) qe--;
        size_t n = (size_t)(qe - q);
        if (n > 63) n = 63;
        memcpy(url, q, n);
        url[n] = 0;
        *kind = PK_URL;
        *hasfb = parse_color(r + 1, e, fb);
        return 1;
    }
    float t[4];
    if (parse_color(p, e, t)) {
        memcpy(c, t, sizeof t);
        *kind = PK_COLOR;
        return 1;
    }
    return 0;
}

static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

static float parse_opacity(const char *p, const char *e) {
    float v = 1;
    p = skip_wsc(p, e);
    const char *q = parse_float(p, e, &v);
    if (q == p) return 1;
    if (q < e && *q == '%') v /= 100.0f;
    return clamp01(v);
}

static int word_is(const char *v, const char *e, const char *w) { return (size_t)(e - v) == strlen(w) && !strncasecmp(v, w, strlen(w)); }

/* font-size: keywords, and lengths with em, ex and % from the parent's size */
static int parse_font_size(const char *v, const char *e, float parent, float *out) {
    static const struct {
        const char *k;
        float v;
    } kw[] = {{"xx-small", 9}, {"x-small", 10}, {"small", 13}, {"medium", 16}, {"large", 18}, {"x-large", 24}, {"xx-large", 32}, {"xxx-large", 48}};
    for (size_t i = 0; i < sizeof kw / sizeof kw[0]; i++)
        if (word_is(v, e, kw[i].k)) {
            *out = kw[i].v;
            return 1;
        }
    if (word_is(v, e, "larger")) {
        *out = parent * 1.2f;
        return 1;
    }
    if (word_is(v, e, "smaller")) {
        *out = parent / 1.2f;
        return 1;
    }
    float x;
    const char *q = parse_float(v, e, &x);
    if (q == v || x < 0) return 0;
    if (q < e && *q == '%') x = x * parent / 100.0f;
    else if (e - q >= 3 && !strncmp(q, "rem", 3)) x *= 16.0f;
    else if (e - q >= 2 && !strncmp(q, "em", 2)) x *= parent;
    else if (e - q >= 2 && !strncmp(q, "ex", 2)) x *= parent * 0.5f;
    else x = parse_length_s(v, e, parent, NULL);
    *out = x;
    return 1;
}

static int parse_font_weight(const char *v, const char *e, int parent, int *out) {
    if (word_is(v, e, "normal")) *out = 400;
    else if (word_is(v, e, "bold")) *out = 700;
    else if (word_is(v, e, "bolder")) *out = parent < 350 ? 400 : parent < 550 ? 700 : 900;
    else if (word_is(v, e, "lighter")) *out = parent < 550 ? 100 : parent < 750 ? 400 : 700;
    else {
        float w;
        const char *q = parse_float(v, e, &w);
        if (q == v || q != e || w < 1 || w > 1000) return 0;
        *out = (int)w;
    }
    return 1;
}

static int parse_baseline(const char *v, const char *e) {
    if (word_is(v, e, "middle")) return 1;
    if (word_is(v, e, "central")) return 2;
    if (word_is(v, e, "hanging")) return 3;
    if (word_is(v, e, "mathematical")) return 4;
    if (word_is(v, e, "text-before-edge") || word_is(v, e, "text-top") || word_is(v, e, "before-edge")) return 5;
    if (word_is(v, e, "text-after-edge") || word_is(v, e, "text-bottom") || word_is(v, e, "after-edge") || word_is(v, e, "ideographic"))
        return 6;
    return 0; /* auto, alphabetic, baseline */
}

/* a length in a text property: em and ex from the font size */
static int text_length_prop(const char *v, const char *e, float fs, float *out) {
    float x;
    const char *q = parse_float(v, e, &x);
    if (q == v) return 0;
    if (e - q >= 2 && !strncmp(q, "em", 2)) x *= fs;
    else if (e - q >= 2 && !strncmp(q, "ex", 2)) x *= fs * 0.5f;
    else if (q < e && *q == '%') x = x * fs / 100.0f;
    else x = parse_length_s(v, e, fs, NULL);
    *out = x;
    return 1;
}

static void set_family(style *st, const char *v, const char *e) {
    size_t n = (size_t)(e - v);
    if (n >= sizeof st->font_family) n = sizeof st->font_family - 1;
    memcpy(st->font_family, v, n);
    st->font_family[n] = 0;
}

/* the font shorthand: [style] [variant] [weight] size[/line-height] family */
static void parse_font_shorthand(style *st, const char *v, const char *e) {
    while (v < e) {
        while (v < e && is_ws(*v)) v++;
        const char *t = v;
        while (v < e && !is_ws(*v)) v++;
        if (t == v) break;
        if (word_is(t, v, "italic") || word_is(t, v, "oblique")) st->font_italic = 1;
        else if (word_is(t, v, "normal") || word_is(t, v, "small-caps")) {
        } else if (parse_font_weight(t, v, st->font_weight, &st->font_weight)) {
        } else {
            const char *se = t;
            while (se < v && *se != '/') se++;
            float fs;
            if (!parse_font_size(t, se, st->fs_parent, &fs)) return; /* not a font shorthand we can read */
            st->font_size = fs;
            while (v < e && is_ws(*v)) v++;
            if (v < e) set_family(st, v, e);
            return;
        }
    }
}

/* one property (from an attribute, a CSS rule or style="") */
static void apply_prop(style *st, const char *n, int nl, const char *v, int vl) {
    const char *e = v + vl;
    while (v < e && is_ws(*v)) v++;
    while (e > v && is_ws(e[-1])) e--;
    {   /* drop !important */
        const char *imp = NULL;
        for (const char *q = v; q < e; q++)
            if (*q == '!') imp = q;
        if (imp && e - imp >= 10 && !strncmp(imp, "!important", 10)) {
            e = imp;
            while (e > v && is_ws(e[-1])) e--;
        }
    }
    if (e - v == 7 && !strncmp(v, "inherit", 7)) return;
#define IS(s) name_is(n, nl, s)
    if (IS("fill")) {
        parse_paint(v, e, &st->fill_k, st->fill_c, st->fill_url, st->fill_fb, &st->fill_hasfb);
    } else if (IS("stroke")) {
        parse_paint(v, e, &st->stroke_k, st->stroke_c, st->stroke_url, st->stroke_fb, &st->stroke_hasfb);
    } else if (IS("color")) {
        float c[4];
        if (parse_color(v, e, c)) memcpy(st->color, c, sizeof c);
    } else if (IS("fill-opacity")) {
        st->fill_op = parse_opacity(v, e);
    } else if (IS("stroke-opacity")) {
        st->stroke_op = parse_opacity(v, e);
    } else if (IS("opacity")) {
        st->op_own = parse_opacity(v, e);
    } else if (IS("stroke-width")) {
        int ok;
        float w = parse_length_s(v, e, 100.0f, &ok);
        if (ok && w >= 0) st->sw = w;
    } else if (IS("fill-rule")) {
        st->evenodd = e - v == 7 && !strncmp(v, "evenodd", 7);
    } else if (IS("stroke-linejoin")) {
        st->join = (e - v >= 5 && !strncmp(v, "round", 5)) ? JOIN_ROUND : (e - v >= 5 && !strncmp(v, "bevel", 5)) ? JOIN_BEVEL : JOIN_MITER;
    } else if (IS("stroke-linecap")) {
        st->cap = (e - v >= 5 && !strncmp(v, "round", 5)) ? CAP_ROUND : (e - v >= 6 && !strncmp(v, "square", 6)) ? CAP_SQUARE : CAP_BUTT;
    } else if (IS("stroke-miterlimit")) {
        float m;
        if (parse_float(v, e, &m) != v && m >= 1) st->miter = m;
    } else if (IS("stroke-dasharray")) {
        st->ndash = 0;
        if (e - v == 4 && !strncmp(v, "none", 4)) return;
        const char *q = v;
        float sum = 0;
        while (q < e && st->ndash < 8) {
            q = skip_wsc(q, e);
            int ok;
            const char *r = q;
            while (r < e && !is_ws(*r) && *r != ',') r++;
            float d = parse_length_s(q, r, 100.0f, &ok);
            if (!ok || d < 0) {
                st->ndash = 0;
                return;
            }
            st->dash[st->ndash++] = d;
            sum += d;
            q = r;
        }
        if (sum <= 0) st->ndash = 0;
        if (st->ndash & 1 && st->ndash <= 4) { /* an odd list repeats once */
            for (int i = 0, k = st->ndash; i < k; i++) st->dash[st->ndash++] = st->dash[i];
        }
    } else if (IS("stroke-dashoffset")) {
        int ok;
        float d = parse_length_s(v, e, 100.0f, &ok);
        if (ok) st->dash_off = d;
    } else if (IS("display")) {
        st->display_none = e - v == 4 && !strncmp(v, "none", 4);
    } else if (IS("visibility")) {
        st->hidden = (e - v == 6 && !strncmp(v, "hidden", 6)) || (e - v == 8 && !strncmp(v, "collapse", 8));
    } else if (IS("clip-rule")) {
        st->clip_rule = e - v == 7 && !strncmp(v, "evenodd", 7);
    } else if (IS("clip-path")) {
        parse_url(v, e, st->clip_url);
    } else if (IS("mask")) {
        parse_url(v, e, st->mask_url);
    } else if (IS("filter")) {
        parse_url(v, e, st->filter_url);
    } else if (IS("font-family")) {
        set_family(st, v, e);
    } else if (IS("font-size")) {
        float fs;
        if (parse_font_size(v, e, st->fs_parent, &fs)) st->font_size = fs;
    } else if (IS("font-weight")) {
        parse_font_weight(v, e, st->font_weight, &st->font_weight);
    } else if (IS("font-style")) {
        st->font_italic = word_is(v, e, "italic") || (e - v >= 7 && !strncasecmp(v, "oblique", 7));
    } else if (IS("font")) {
        parse_font_shorthand(st, v, e);
    } else if (IS("text-anchor")) {
        st->text_anchor = word_is(v, e, "middle") ? 1 : word_is(v, e, "end") ? 2 : 0;
    } else if (IS("dominant-baseline")) {
        st->dom_base = parse_baseline(v, e);
    } else if (IS("alignment-baseline")) {
        st->align_base = parse_baseline(v, e);
    } else if (IS("baseline-shift")) {
        float x;
        if (word_is(v, e, "sub")) st->bshift_kind = 2;
        else if (word_is(v, e, "super")) st->bshift_kind = 3;
        else if (word_is(v, e, "baseline")) st->bshift_kind = 0;
        else if (text_length_prop(v, e, st->font_size, &x)) {
            st->bshift_kind = 1;
            st->bshift = x;
        }
    } else if (IS("letter-spacing")) {
        float x;
        if (word_is(v, e, "normal")) st->letter_sp = 0;
        else if (text_length_prop(v, e, st->font_size, &x)) st->letter_sp = x;
    } else if (IS("word-spacing")) {
        float x;
        if (word_is(v, e, "normal")) st->word_sp = 0;
        else if (text_length_prop(v, e, st->font_size, &x)) st->word_sp = x;
    } else if (IS("marker-start") || IS("marker-mid") || IS("marker-end") || IS("marker")) {
        char u[64];
        parse_url(v, e, u);
        if (!u[0] && !word_is(v, e, "none")) return; /* not a value: the inherited one stays */
        for (int k = 0; k < 3; k++)
            if (IS("marker") || (k == 0 && IS("marker-start")) || (k == 1 && IS("marker-mid")) || (k == 2 && IS("marker-end")))
                memcpy(st->mk[k], u, sizeof u);
    } else if (IS("overflow")) {
        st->overflow_vis = word_is(v, e, "visible") || word_is(v, e, "auto");
    } else if (IS("text-decoration") || IS("text-decoration-line")) {
        int d = 0;
        for (const char *q = v; q < e;) {
            while (q < e && is_ws(*q)) q++;
            const char *t = q;
            while (q < e && !is_ws(*q)) q++;
            if (word_is(t, q, "underline")) d |= 1;
            else if (word_is(t, q, "overline")) d |= 2;
            else if (word_is(t, q, "line-through")) d |= 4;
        }
        st->decor = d;
    }
#undef IS
}

/* "a: b; c: d" */
static void apply_decls(style *st, const char *p, const char *e) {
    while (p < e) {
        while (p < e && (is_ws(*p) || *p == ';')) p++;
        const char *n = p;
        while (p < e && *p != ':' && *p != ';') p++;
        if (p >= e || *p != ':') {
            while (p < e && *p != ';') p++;
            continue;
        }
        const char *ne = p;
        while (ne > n && is_ws(ne[-1])) ne--;
        p++;
        const char *v = p;
        int paren = 0;
        while (p < e && (*p != ';' || paren)) {
            if (*p == '(') paren++;
            else if (*p == ')') paren--;
            p++;
        }
        apply_prop(st, n, (int)(ne - n), v, (int)(p - v));
    }
}

static const char *presentation[] = {"fill", "stroke", "color", "fill-opacity", "stroke-opacity", "opacity", "stroke-width",
                                     "fill-rule", "stroke-linejoin", "stroke-linecap", "stroke-miterlimit", "stroke-dasharray",
                                     "stroke-dashoffset", "display", "visibility", "clip-rule", "clip-path", "mask", "filter",
                                     "font-family", "font-size", "font-weight", "font-style", "font", "text-anchor",
                                     "dominant-baseline", "alignment-baseline", "baseline-shift", "letter-spacing",
                                     "word-spacing", "text-decoration", "marker-start", "marker-mid", "marker-end",
                                     "overflow"};

/* does a simple selector (tag, .class, #id, tag.class, .a.b, *) match this element */
static int sel_match(const char *sel, const xtag *t, const char *ln, int lnl) {
    const char *p = sel;
    if (*p == '*') {
        p++;
        if (!*p) return 1;
    }
    if (*p && *p != '.' && *p != '#') {
        const char *q = p;
        while (*q && *q != '.' && *q != '#') q++;
        if ((int)(q - p) != lnl || memcmp(p, ln, (size_t)lnl)) return 0;
        p = q;
    }
    while (*p) {
        char k = *p++;
        const char *q = p;
        while (*q && *q != '.' && *q != '#') q++;
        int len = (int)(q - p);
        if (!len) return 0;
        if (k == '#') {
            const xattr *a = attr(t, "id");
            if (!a || a->vl != len || memcmp(a->v, p, (size_t)len)) return 0;
        } else {
            const xattr *a = attr(t, "class");
            if (!a) return 0;
            int found = 0;
            const char *c = a->v, *ce = a->v + a->vl;
            while (c < ce && !found) {
                while (c < ce && is_ws(*c)) c++;
                const char *w = c;
                while (c < ce && !is_ws(*c)) c++;
                if (c - w == len && !memcmp(w, p, (size_t)len)) found = 1;
            }
            if (!found) return 0;
        }
        p = q;
    }
    return 1;
}

static int parse_transform(const char *p, const char *e, float m[6]);

/* the element's own style from its parent's: presentation attributes, then CSS rules in
 * document order, then style="" */
static void element_style(pctx *X, const xtag *t, const style *parent, style *st) {
    style_child(parent, st);
    const char *ln = t->name;
    int lnl = t->nl;
    local_name(&ln, &lnl);
    for (int i = 0; i < t->na; i++)
        for (size_t k = 0; k < sizeof presentation / sizeof presentation[0]; k++)
            if (name_is(t->a[i].n, t->a[i].nl, presentation[k])) apply_prop(st, t->a[i].n, t->a[i].nl, t->a[i].v, t->a[i].vl);
    for (int r = 0; r < X->ncss; r++)
        if (sel_match(X->css[r].sel, t, ln, lnl)) apply_decls(st, X->css[r].decl, X->css[r].decl + strlen(X->css[r].decl));
    const xattr *sa = attr(t, "style");
    if (sa) apply_decls(st, sa->v, sa->v + sa->vl);
    const xattr *xs = attr(t, "xml:space"); /* as browsers read it: on text content elements only */
    if (xs && (name_is(ln, lnl, "text") || name_is(ln, lnl, "tspan") || name_is(ln, lnl, "textPath")))
        st->space_pre = xs->vl == 8 && !memcmp(xs->v, "preserve", 8);
    const xattr *ta = attr(t, "transform");
    if (ta) {
        float m[6];
        if (parse_transform(ta->v, ta->v + ta->vl, m)) b1u_mat_mul(m, st->ctm, st->ctm);
    }
}

/* ------------------------------------------------------------------ transforms */

/* gfx::SinCosDegrees: exact values at multiples of 45 degrees, the rest reduced to [0, 45] */
static void sincos_deg(double deg, double *ps, double *pc) {
    if (!(deg > -90000000.0 && deg < 90000000.0)) {
        double r = fmod(deg, 360.0) * 3.14159265358979323846 / 180.0;
        *ps = sin(r);
        *pc = cos(r);
        return;
    }
    double n45 = deg / 45.0;
    int oct = (int)n45;
    if (oct == n45) {
        static const double h = 1.4142135623730951 / 2, t[8][2] = {{0, 1}, {h, h}, {1, 0}, {h, -h}, {0, -1}, {-h, -h}, {-1, 0}, {-h, h}};
        *ps = t[oct & 7][0];
        *pc = t[oct & 7][1];
        return;
    }
    if (deg < 0) --oct;
    deg -= oct * 45.0;
    if (oct & 1) deg = 45.0 - deg;
    double r = deg * 3.14159265358979323846 / 180.0, s = sin(r), c = cos(r);
    if ((oct + 1) & 2) {
        double t = s;
        s = c;
        c = t;
    }
    if (oct & 4) s = -s;
    if ((oct + 2) & 4) c = -c;
    *ps = s;
    *pc = c;
}

/* gfx::Transform as Blink applies a transform list to it (the SVG transform attribute is a CSS
 * transform): scale and translation in float while it holds nothing else (AxisTransform2d), a
 * full matrix in double once anything else comes (Matrix44); each function applies after the
 * ones before it (M = M T) */
typedef struct {
    int full;
    float sx, sy, tx, ty;
    double m[6];
} gxform;

static void gx_full(gxform *g) {
    if (g->full) return;
    g->full = 1;
    g->m[0] = g->sx;
    g->m[1] = g->m[2] = 0;
    g->m[3] = g->sy;
    g->m[4] = g->tx;
    g->m[5] = g->ty;
}

static void gx_translate(gxform *g, float x, float y) {
    if (!g->full) {
        g->tx += g->sx * x;
        g->ty += g->sy * y;
        return;
    }
    g->m[4] = g->m[0] * x + g->m[2] * y + g->m[4];
    g->m[5] = g->m[1] * x + g->m[3] * y + g->m[5];
}

static void gx_scale(gxform *g, float x, float y) {
    if (!g->full) {
        g->sx *= x;
        g->sy *= y;
        return;
    }
    g->m[0] *= x;
    g->m[1] *= x;
    g->m[2] *= y;
    g->m[3] *= y;
}

static void gx_rotate(gxform *g, double deg) {
    double s, c;
    sincos_deg(deg, &s, &c);
    if (s == 0 && c == 1) return;
    gx_full(g);
    double *m = g->m, a = m[0], b = m[1], cc = m[2], d = m[3];
    m[0] = a * c + cc * s;
    m[1] = b * c + d * s;
    m[2] = cc * c - a * s;
    m[3] = d * c - b * s;
}

static void gx_skew(gxform *g, double dx, double dy) {
    if (!dx && !dy) return;
    gx_full(g);
    double tx = tan(dx * 3.14159265358979323846 / 180.0), ty = tan(dy * 3.14159265358979323846 / 180.0);
    double *m = g->m, a = m[0], b = m[1], c = m[2], d = m[3];
    m[0] = a + c * ty;
    m[1] = b + d * ty;
    m[2] = c + a * tx;
    m[3] = d + b * tx;
}

static void gx_matrix(gxform *g, const float *t) {
    if (t[1] == 0 && t[2] == 0) { /* gfx::Transform::Affine keeps it a scale and translation */
        gx_translate(g, t[4], t[5]);
        gx_scale(g, t[0], t[3]);
        return;
    }
    gx_full(g);
    double *x = g->m, r[6] = {x[0] * t[0] + x[2] * t[1], x[1] * t[0] + x[3] * t[1], x[0] * t[2] + x[2] * t[3],
                              x[1] * t[2] + x[3] * t[3], x[0] * t[4] + x[2] * t[5] + x[4], x[1] * t[4] + x[3] * t[5] + x[5]};
    memcpy(g->m, r, sizeof r);
}

/* the transform list as Blink composes it, rounded to float as Chromium hands it to Skia */
static int parse_transform(const char *p, const char *e, float out[6]) {
    gxform G = {0, 1, 1, 0, 0, {1, 0, 0, 1, 0, 0}};
    while (p < e) {
        p = skip_wsc(p, e);
        if (p >= e) break;
        const char *n = p;
        while (p < e && isalpha((unsigned char)*p)) p++;
        int nl = (int)(p - n);
        while (p < e && is_ws(*p)) p++;
        if (p >= e || *p != '(' || !nl) return 0;
        p++;
        float a[6] = {0};
        int k = 0;
        for (;;) {
            p = skip_wsc(p, e);
            if (p < e && *p == ')') {
                p++;
                break;
            }
            float v;
            const char *q = parse_float(p, e, &v);
            if (q == p) return 0;
            if (k < 6) a[k++] = v;
            p = q;
        }
        if (name_is(n, nl, "matrix") && k == 6) {
            gx_matrix(&G, a);
        } else if (name_is(n, nl, "translate") && k >= 1) {
            gx_translate(&G, a[0], k > 1 ? a[1] : 0);
        } else if (name_is(n, nl, "scale") && k >= 1) {
            gx_scale(&G, a[0], k > 1 ? a[1] : a[0]);
        } else if (name_is(n, nl, "rotate") && k >= 1) {
            if (k >= 3) gx_translate(&G, a[1], a[2]); /* about (cx, cy) */
            gx_rotate(&G, a[0]);
            if (k >= 3) gx_translate(&G, -a[1], -a[2]);
        } else if (name_is(n, nl, "skewX") && k >= 1) {
            gx_skew(&G, a[0], 0);
        } else if (name_is(n, nl, "skewY") && k >= 1) {
            gx_skew(&G, 0, a[0]);
        } else {
            return 0;
        }
    }
    if (G.full)
        for (int j = 0; j < 6; j++) out[j] = (float)G.m[j];
    else {
        out[0] = G.sx;
        out[1] = out[2] = 0;
        out[3] = G.sy;
        out[4] = G.tx;
        out[5] = G.ty;
    }
    return 1;
}

/* ------------------------------------------------------------------ path data */

static int loc_push(pctx *X, int op, const float *p) {
    if (grow((void **)&X->loc, &X->caploc, X->nloc + 1, sizeof(pcmd)) || grow((void **)&X->lflag, &X->caplflag, X->nloc + 1, 1)) return -1;
    X->lflag[X->nloc] = (unsigned char)X->arc_inner;
    pcmd *c = &X->loc[X->nloc++];
    memset(c, 0, sizeof *c);
    c->op = op;
    int n = op == PC_CUBIC ? 6 : op == PC_CLOSE ? 0 : 2;
    for (int i = 0; i < n; i++) c->p[i] = p[i];
    return 0;
}

static void loc_cubic(pctx *X, float x1, float y1, float x2, float y2, float x, float y) {
    float p[6] = {x1, y1, x2, y2, x, y};
    loc_push(X, PC_CUBIC, p);
}

/* a cubic that stands for Skia's conic of weight w (1: a quad) with control point (qx, qy) */
static void loc_curve(pctx *X, float x1, float y1, float x2, float y2, float x, float y, float qx, float qy, float w) {
    float p[6] = {x1, y1, x2, y2, x, y};
    if (loc_push(X, PC_CUBIC, p) < 0) return;
    pcmd *c = &X->loc[X->nloc - 1];
    c->q[0] = qx;
    c->q[1] = qy;
    c->q[2] = w;
}

/* an elliptical arc (endpoint form, SVG F.6.5) as cubics of at most 90 degrees */
static void arc_to(pctx *X, float x0, float y0, float rx, float ry, float rot, int large, int sweep, float x, float y) {
    if (x0 == x && y0 == y) return;
    rx = fabsf(rx);
    ry = fabsf(ry);
    if (rx == 0 || ry == 0) {
        float p[2] = {x, y};
        loc_push(X, PC_LINE, p);
        return;
    }
    float phi = rot * SVG_PI / 180.0f, cp = cosf(phi), sp = sinf(phi);
    float dx = (x0 - x) * 0.5f, dy = (y0 - y) * 0.5f;
    float x1p = cp * dx + sp * dy, y1p = -sp * dx + cp * dy;
    float lam = (x1p * x1p) / (rx * rx) + (y1p * y1p) / (ry * ry);
    if (lam > 1) {
        float s = sqrtf(lam);
        rx *= s;
        ry *= s;
    }
    float num = rx * rx * ry * ry - rx * rx * y1p * y1p - ry * ry * x1p * x1p;
    float den = rx * rx * y1p * y1p + ry * ry * x1p * x1p;
    float co = den > 0 ? sqrtf(fmaxf(0.0f, num / den)) : 0;
    if (large == sweep) co = -co;
    float cxp = co * rx * y1p / ry, cyp = -co * ry * x1p / rx;
    float cx = cp * cxp - sp * cyp + (x0 + x) * 0.5f, cy = sp * cxp + cp * cyp + (y0 + y) * 0.5f;
    float ux = (x1p - cxp) / rx, uy = (y1p - cyp) / ry, vx = (-x1p - cxp) / rx, vy = (-y1p - cyp) / ry;
    float th1 = atan2f(uy, ux);
    float dth = atan2f(ux * vy - uy * vx, ux * vx + uy * vy);
    if (!sweep && dth > 0) dth -= 2 * SVG_PI;
    else if (sweep && dth < 0) dth += 2 * SVG_PI;
    int nseg = (int)ceilf(fabsf(dth) / (SVG_PI * 0.5f) - 1e-4f);
    if (nseg < 1) nseg = 1;
    float d = dth / (float)nseg, k = 4.0f / 3.0f * tanf(d * 0.25f);
    float th = th1;
    for (int i = 0; i < nseg; i++) {
        float c1 = cosf(th), s1 = sinf(th), c2 = cosf(th + d), s2 = sinf(th + d);
        float e1x = c1 - k * s1, e1y = s1 + k * c1, e2x = c2 + k * s2, e2y = s2 - k * c2;
        float px[3] = {e1x * rx, e2x * rx, c2 * rx}, py[3] = {e1y * ry, e2y * ry, s2 * ry};
        float q[6];
        for (int j = 0; j < 3; j++) {
            q[2 * j] = cp * px[j] - sp * py[j] + cx;
            q[2 * j + 1] = sp * px[j] + cp * py[j] + cy;
        }
        if (i == nseg - 1) {
            q[4] = x;
            q[5] = y;
        }
        X->arc_inner = i < nseg - 1; /* one vertex for the arc, for markers */
        loc_cubic(X, q[0], q[1], q[2], q[3], q[4], q[5]);
        X->arc_inner = 0;
        th += d;
    }
}

/* path data into X->loc (absolute moves, lines, cubics, closes) */
static void parse_path(pctx *X, const char *p, const char *e) {
    float cx = 0, cy = 0, sx = 0, sy = 0, lcx = 0, lcy = 0; /* current, subpath start, last control */
    char cmd = 0, prev = 0;
    int open = 0;
    while (p < e) {
        p = skip_wsc(p, e);
        if (p >= e) break;
        if (isalpha((unsigned char)*p)) {
            cmd = *p++;
        } else if (!cmd) {
            return;
        }
        char C = (char)toupper((unsigned char)cmd);
        int rel = cmd != C;
        float a[7];
        int need = C == 'M' || C == 'L' || C == 'T' ? 2 : C == 'H' || C == 'V' ? 1 : C == 'C' ? 6 : C == 'S' || C == 'Q' ? 4 : C == 'A' ? 7 : 0;
        if (C == 'Z') {
            if (open) {
                loc_push(X, PC_CLOSE, NULL);
                open = 0;
            }
            cx = sx;
            cy = sy;
            prev = 'Z';
            cmd = 0;
            continue;
        }
        if (!need) return;
        int got = 0;
        for (int i = 0; i < need; i++) {
            p = skip_wsc(p, e);
            if (C == 'A' && (i == 3 || i == 4)) { /* flags may be packed: "a1 1 0 00 1 1" */
                if (p < e && (*p == '0' || *p == '1')) {
                    a[i] = (float)(*p - '0');
                    p++;
                    got++;
                    continue;
                }
                break;
            }
            const char *q = parse_float(p, e, &a[i]);
            if (q == p) break;
            p = q;
            got++;
        }
        if (got < need) return;
        float ox = rel ? cx : 0, oy = rel ? cy : 0;
        switch (C) {
        case 'M': {
            float q[2] = {a[0] + ox, a[1] + oy};
            loc_push(X, PC_MOVE, q);
            cx = sx = q[0];
            cy = sy = q[1];
            open = 1;
            cmd = rel ? 'l' : 'L'; /* further pairs are lines */
            break;
        }
        case 'L':
        case 'H':
        case 'V': {
            float q[2] = {cx, cy};
            if (C == 'L') {
                q[0] = a[0] + ox;
                q[1] = a[1] + oy;
            } else if (C == 'H') {
                q[0] = a[0] + ox;
            } else {
                q[1] = a[0] + oy;
            }
            if (!open) {
                float m[2] = {cx, cy};
                loc_push(X, PC_MOVE, m);
                sx = cx;
                sy = cy;
                open = 1;
            }
            loc_push(X, PC_LINE, q);
            cx = q[0];
            cy = q[1];
            break;
        }
        case 'C':
        case 'S': {
            float x1, y1, x2, y2, x, y;
            if (C == 'C') {
                x1 = a[0] + ox;
                y1 = a[1] + oy;
                x2 = a[2] + ox;
                y2 = a[3] + oy;
                x = a[4] + ox;
                y = a[5] + oy;
            } else {
                int refl = prev == 'C' || prev == 'S';
                x1 = refl ? 2 * cx - lcx : cx;
                y1 = refl ? 2 * cy - lcy : cy;
                x2 = a[0] + ox;
                y2 = a[1] + oy;
                x = a[2] + ox;
                y = a[3] + oy;
            }
            if (!open) {
                float m[2] = {cx, cy};
                loc_push(X, PC_MOVE, m);
                sx = cx;
                sy = cy;
                open = 1;
            }
            loc_cubic(X, x1, y1, x2, y2, x, y);
            lcx = x2;
            lcy = y2;
            cx = x;
            cy = y;
            break;
        }
        case 'Q':
        case 'T': {
            float qx, qy, x, y;
            if (C == 'Q') {
                qx = a[0] + ox;
                qy = a[1] + oy;
                x = a[2] + ox;
                y = a[3] + oy;
            } else {
                int refl = prev == 'Q' || prev == 'T';
                qx = refl ? 2 * cx - lcx : cx;
                qy = refl ? 2 * cy - lcy : cy;
                x = a[0] + ox;
                y = a[1] + oy;
            }
            if (!open) {
                float m[2] = {cx, cy};
                loc_push(X, PC_MOVE, m);
                sx = cx;
                sy = cy;
                open = 1;
            }
            loc_curve(X, cx + 2.0f / 3.0f * (qx - cx), cy + 2.0f / 3.0f * (qy - cy), x + 2.0f / 3.0f * (qx - x), y + 2.0f / 3.0f * (qy - y), x, y, qx, qy, 1); /* Blink keeps the quad */
            lcx = qx;
            lcy = qy;
            cx = x;
            cy = y;
            break;
        }
        case 'A': {
            float x = a[5] + ox, y = a[6] + oy;
            if (!open) {
                float m[2] = {cx, cy};
                loc_push(X, PC_MOVE, m);
                sx = cx;
                sy = cy;
                open = 1;
            }
            arc_to(X, cx, cy, a[0], a[1], a[2], a[3] != 0, a[4] != 0, x, y);
            cx = x;
            cy = y;
            break;
        }
        }
        prev = C;
    }
}

/* ------------------------------------------------------------------ shapes */

static void note_skip(b1u_svg *s, const char *n, int nl) {
    s->skipped++;
    char nm[24];
    if (nl > 23) nl = 23;
    memcpy(nm, n, (size_t)nl);
    nm[nl] = 0;
    /* list each kind once */
    const char *q = s->skipped_names;
    size_t L = strlen(nm);
    while ((q = strstr(q, nm))) {
        if ((q == s->skipped_names || q[-1] == ',') && (q[L] == 0 || q[L] == ',')) return;
        q += L;
    }
    size_t cur = strlen(s->skipped_names);
    if (cur + L + 2 < sizeof s->skipped_names) {
        if (cur) s->skipped_names[cur++] = ',';
        memcpy(s->skipped_names + cur, nm, L + 1);
    }
}

/* the tight 1-D range of a cubic's span from t = 0 to 1 */
static void cubic_range(float p0, float p1, float p2, float p3, float *lo, float *hi) {
    *lo = fminf(*lo, fminf(p0, p3));
    *hi = fmaxf(*hi, fmaxf(p0, p3));
    float a = 3 * (-p0 + 3 * p1 - 3 * p2 + p3), b = 6 * (p0 - 2 * p1 + p2), c = 3 * (p1 - p0);
    float ts[2];
    int nt = 0;
    if (fabsf(a) < 1e-12f) {
        if (fabsf(b) > 1e-12f) ts[nt++] = -c / b;
    } else {
        float d = b * b - 4 * a * c;
        if (d >= 0) {
            float q = sqrtf(d);
            ts[nt++] = (-b + q) / (2 * a);
            ts[nt++] = (-b - q) / (2 * a);
        }
    }
    for (int i = 0; i < nt; i++) {
        float t = ts[i], u = 1 - t;
        if (t <= 0 || t >= 1) continue;
        float v = u * u * u * p0 + 3 * u * u * t * p1 + 3 * u * t * t * p2 + t * t * t * p3;
        *lo = fminf(*lo, v);
        *hi = fmaxf(*hi, v);
    }
}

/* the tight box (x0, y0, x1, y1) of path commands through matrix m (NULL: as they are) */
static void cmds_bbox(const pcmd *c, int n, const float *m, float bb[4]) {
    float cx = 0, cy = 0;
    for (int i = 0; i < n; i++) {
        float p[6];
        int k = c[i].op == PC_CUBIC ? 3 : c[i].op == PC_CLOSE ? 0 : 1;
        for (int j = 0; j < k; j++) {
            if (m) mat_apply(m, c[i].p[2 * j], c[i].p[2 * j + 1], &p[2 * j], &p[2 * j + 1]);
            else {
                p[2 * j] = c[i].p[2 * j];
                p[2 * j + 1] = c[i].p[2 * j + 1];
            }
        }
        if (c[i].op == PC_MOVE || c[i].op == PC_LINE) {
            bb[0] = fminf(bb[0], p[0]);
            bb[1] = fminf(bb[1], p[1]);
            bb[2] = fmaxf(bb[2], p[0]);
            bb[3] = fmaxf(bb[3], p[1]);
            if (c[i].op == PC_LINE) { /* a line from nowhere starts at the current point */
                bb[0] = fminf(bb[0], cx);
                bb[1] = fminf(bb[1], cy);
                bb[2] = fmaxf(bb[2], cx);
                bb[3] = fmaxf(bb[3], cy);
            }
            cx = p[0];
            cy = p[1];
        } else if (c[i].op == PC_CUBIC) {
            cubic_range(cx, p[0], p[2], p[4], &bb[0], &bb[2]);
            cubic_range(cy, p[1], p[3], p[5], &bb[1], &bb[3]);
            cx = p[4];
            cy = p[5];
        }
    }
}

static int find_grad(const b1u_svg *s, const char *id) {
    for (int i = 0; i < s->ng; i++)
        if (!strcmp(s->g[i].id, id)) return i;
    return -1;
}

/* resolve a paint for a shape with local bounding box bb (x0, y0, x1, y1) */
static void make_paint(const b1u_svg *s, const style *st, int kind, const float *c, const char *url, const float *fb, int hasfb,
                       const float bb[4], paint *out) {
    memset(out, 0, sizeof *out);
    if (kind == PK_NONE) return;
    if (kind == PK_CURRENT) {
        out->kind = PAINT_COLOR;
        memcpy(out->c, st->color, sizeof out->c);
        return;
    }
    if (kind == PK_COLOR) {
        out->kind = PAINT_COLOR;
        memcpy(out->c, c, sizeof out->c);
        return;
    }
    int gi = find_grad(s, url);
    if (gi < 0 || !s->g[gi].nstop) {
        if (hasfb) {
            out->kind = PAINT_COLOR;
            memcpy(out->c, fb, sizeof out->c);
        }
        return;
    }
    const grad *g = &s->g[gi];
    if (g->nstop == 1) { /* one stop paints its colour */
        out->kind = PAINT_COLOR;
        memcpy(out->c, g->stops[0].c, sizeof out->c);
        return;
    }
    float U[6];
    mat_id(U);
    if (!g->units_user) {
        float bw = bb[2] - bb[0], bh = bb[3] - bb[1];
        if (bw <= 0 || bh <= 0) { /* no box: the last stop's colour */
            out->kind = PAINT_COLOR;
            memcpy(out->c, g->stops[g->nstop - 1].c, sizeof out->c);
            return;
        }
        U[0] = bw;
        U[3] = bh;
        U[4] = bb[0];
        U[5] = bb[1];
    }
    float T[6];
    if (g->has_tf) memcpy(T, g->tf, sizeof T);
    else mat_id(T);
    b1u_mat_mul(T, U, out->gm);
    b1u_mat_mul(out->gm, st->ctm, out->gm);
    out->kind = PAINT_GRAD;
    out->grad = gi;
    out->c[3] = 1;
}

static int pattern_paint(pctx *X, const style *st, const char *url, const float bb[4], paint *out);

static int push_item(pctx *X, int kind, int idx) {
    b1u_svg *s = X->s;
    if (grow((void **)&s->it, &s->capit, s->nit + 1, sizeof(item))) {
        X->failed = 1;
        return -1;
    }
    s->it[s->nit].kind = kind;
    s->it[s->nit].idx = idx;
    return s->nit++;
}

/* Blink's visual rect for a shape, the bounds its drawing adds to a layer: the fill's box (the
 * path's tight bounds), or with a stroke that box grown by half the width, times the miter
 * limit for a path with miter joins, or times sqrt 2 for square caps on a path or line
 * (LayoutSVGShape::ApproximateStrokeBoundingBox); rounded out to whole units of the element's
 * own space (ToEnclosingRect) and mapped to root space. Known only where that mapping keeps
 * it a rect, and not for text or a marker's content. */
static void shape_vr(const pctx *X, const style *st, shape *sh) {
    const float *c = st->ctm;
    sh->vr_ok = 0;
    if (X->bbox_over || X->in_marker || X->in_clip || c[1] != 0 || c[2] != 0) return;
    float b[4] = {1e30f, 1e30f, -1e30f, -1e30f};
    cmds_bbox(X->loc, X->nloc, NULL, b);
    if (!(b[0] <= b[2] && b[1] <= b[3])) return;
    if (st->stroke_k != PK_NONE && st->sw > 0) {
        /* a path of one segment, a move and a line, is a line to Blink (SkPath::isLine): caps, no joins */
        int geom = X->geom == 0 && X->nloc == 2 && X->loc[0].op == PC_MOVE && X->loc[1].op == PC_LINE ? 1 : X->geom;
        float d = st->sw / 2;
        if (geom == 0 && st->join == JOIN_MITER) d *= st->miter < 1.41421356f && st->cap == CAP_SQUARE ? 1.41421356f : fmaxf(st->miter, 1);
        else if (geom < 2 && st->cap == CAP_SQUARE) d *= 1.41421356f;
        b[0] -= d;
        b[1] -= d;
        b[2] += d;
        b[3] += d;
    }
    float e[4] = {floorf(b[0]), floorf(b[1]), ceilf(b[2]), ceilf(b[3])}, x0, y0, x1, y1;
    mat_apply(c, e[0], e[1], &x0, &y0);
    mat_apply(c, e[2], e[3], &x1, &y1);
    sh->vr[0] = fminf(x0, x1);
    sh->vr[1] = fminf(y0, y1);
    sh->vr[2] = fmaxf(x0, x1);
    sh->vr[3] = fmaxf(y0, y1);
    sh->vr_ok = isfinite(sh->vr[0]) && isfinite(sh->vr[1]) && isfinite(sh->vr[2]) && isfinite(sh->vr[3]);
}

/* an id into the pool: 1 + its offset there, or 0 for none. The same one again keeps its place. */
static int keep_id(pctx *X, const char *id, int L) {
    b1u_svg *s = X->s;
    if (!id || L <= 0 || L >= 256) return 0;
    int at = s->nsh ? s->sh[s->nsh - 1].layer1 : 0; /* the last shape's layer, most often */
    if (at && !strncmp(s->idpool + at - 1, id, (size_t)L) && !s->idpool[at - 1 + L]) return at;
    if (grow((void **)&s->idpool, &s->capidpool, s->nidpool + L + 1, 1)) {
        X->failed = 1;
        return 0;
    }
    memcpy(s->idpool + s->nidpool, id, (size_t)L);
    s->idpool[s->nidpool + L] = 0;
    s->nidpool += L + 1;
    return s->nidpool - L;
}

static void add_shape(pctx *X, const style *st) {
    b1u_svg *s = X->s;
    int plain_rect = X->plain_rect; /* read before a pattern's content is walked */
    X->plain_rect = 0;
    if (X->nloc == 0 || st->hidden || st->display_none) return;
    float bb[4] = {1e30f, 1e30f, -1e30f, -1e30f};
    if (X->bbox_over) memcpy(bb, X->bbox_over, sizeof bb);
    else cmds_bbox(X->loc, X->nloc, NULL, bb);
    shape sh;
    memset(&sh, 0, sizeof sh);
    if (X->in_clip) { /* clip path content: its coverage, with the clip rule */
        sh.fill.kind = PAINT_COLOR;
        sh.fill.c[0] = sh.fill.c[1] = sh.fill.c[2] = sh.fill.c[3] = 1;
        sh.fill_a = 1;
        sh.evenodd = st->clip_rule;
    } else {
        if (!(st->fill_k == PK_URL && pattern_paint(X, st, st->fill_url, bb, &sh.fill)))
            make_paint(s, st, st->fill_k, st->fill_c, st->fill_url, st->fill_fb, st->fill_hasfb, bb, &sh.fill);
        if (!(st->stroke_k == PK_URL && pattern_paint(X, st, st->stroke_url, bb, &sh.stroke)))
            make_paint(s, st, st->stroke_k, st->stroke_c, st->stroke_url, st->stroke_fb, st->stroke_hasfb, bb, &sh.stroke);
        if (X->failed) return;
        float op = st->op_parent * st->op_own;
        sh.fill_a = st->fill_op * op;
        sh.stroke_a = st->stroke_op * op;
        sh.evenodd = st->evenodd;
    }
    float sc = mat_scale(st->ctm);
    sh.sw = st->sw * sc;
    for (int k = 0; k < 4; k++) sh.swv[k] = st->ctm[k] * st->sw;
    sh.embolden = X->emb * sc;
    sh.glyph = X->glyph;
    if (sh.sw <= 0) sh.stroke.kind = PAINT_NONE;
    if (sh.fill.kind == PAINT_NONE && sh.stroke.kind == PAINT_NONE) return; /* nothing to draw: Blink records nothing */
    /* A paint at alpha 0 is still drawn by Chromium: it bounds a layer, and a group holding it
     * besides another drawing keeps its layer. The shape stays, drawing no ink. */
    int ghost = (sh.fill.kind == PAINT_NONE || sh.fill_a <= 0) && (sh.stroke.kind == PAINT_NONE || sh.stroke_a <= 0);
    shape_vr(X, st, &sh);
    sh.join = st->join;
    sh.cap = st->cap;
    sh.miter = st->miter;
    sh.plain_rect = (st->ctm[1] == 0 && st->ctm[2] == 0) || (st->ctm[0] == 0 && st->ctm[3] == 0) ? plain_rect : 0;
    sh.ndash = st->ndash;
    for (int i = 0; i < st->ndash; i++) sh.dash[i] = st->dash[i] * sc;
    sh.dash_off = st->dash_off * sc;
    if (grow((void **)&s->cmd, &s->capcmd, s->ncmd + X->nloc, sizeof(pcmd)) || grow((void **)&s->sh, &s->capsh, s->nsh + 1, sizeof(shape))) {
        X->failed = 1;
        return;
    }
    if (!X->in_clip && !X->in_marker) {
        sh.id1 = keep_id(X, X->shape_id, X->shape_idl);
        sh.layer1 = keep_id(X, X->layer, X->layerl);
        if (X->failed) return;
    }
    sh.c0 = s->ncmd;
    sh.nc = X->nloc;
    sh.bb[0] = sh.bb[1] = 1e30f;
    sh.bb[2] = sh.bb[3] = -1e30f;
    for (int i = 0; i < X->nloc; i++) {
        pcmd c = X->loc[i];
        int n = c.op == PC_CUBIC ? 3 : c.op == PC_CLOSE ? 0 : 1;
        for (int j = 0; j < n; j++) {
            mat_apply(st->ctm, c.p[2 * j], c.p[2 * j + 1], &c.p[2 * j], &c.p[2 * j + 1]);
            sh.bb[0] = fminf(sh.bb[0], c.p[2 * j]);
            sh.bb[1] = fminf(sh.bb[1], c.p[2 * j + 1]);
            sh.bb[2] = fmaxf(sh.bb[2], c.p[2 * j]);
            sh.bb[3] = fmaxf(sh.bb[3], c.p[2 * j + 1]);
        }
        if (c.op == PC_CUBIC && c.q[2] > 0) mat_apply(st->ctm, c.q[0], c.q[1], &c.q[0], &c.q[1]);
        s->cmd[s->ncmd++] = c;
    }
    if (sh.stroke.kind != PAINT_NONE || sh.embolden > 0) { /* a miter reaches at most miter x half width; square caps sqrt 2 */
        float pad = sh.stroke.kind != PAINT_NONE ? sh.sw * 0.5f * (sh.join == JOIN_MITER ? fmaxf(sh.miter, 1.42f) : 1.42f) : 0;
        pad = fmaxf(pad, sh.embolden * 0.5f * 4.0f); /* synthetic bold: miter joins, limit 4 */
        sh.bb[0] -= pad;
        sh.bb[1] -= pad;
        sh.bb[2] += pad;
        sh.bb[3] += pad;
    }
    if (ghost) { /* it draws nothing */
        sh.bb[0] = sh.bb[1] = 1e30f;
        sh.bb[2] = sh.bb[3] = -1e30f;
    }
    s->sh[s->nsh] = sh;
    memcpy(X->shape_ctm, st->ctm, sizeof X->shape_ctm);
    if (push_item(X, IT_SHAPE, s->nsh) < 0) return;
    s->nsh++;
}

/* the middle line and widths an outlined stroke carries (data-mid, data-width) to its shape */
static void add_middle(pctx *X, const xtag *t, const style *st, int shape) {
    b1u_svg *s = X->s;
    const xattr *a = attr(t, "data-mid"), *b = attr(t, "data-width");
    if (!a || !b) return;
    X->nloc = 0;
    parse_path(X, a->v, a->v + a->vl);
    middle m = {0};
    float sc = mat_scale(st->ctm), v;
    int cap = 0;
    for (const char *p = b->v, *e = b->v + b->vl, *q;; p = q) {
        p = skip_wsc(p, e);
        if ((q = parse_float(p, e, &v)) == p || v < 0) break;
        if (grow((void **)&m.w, &cap, m.nw + 1, sizeof(float))) X->failed = 1;
        else m.w[m.nw++] = v * sc;
        if (X->failed) break;
    }
    if (X->nloc > 1 && m.nw && !X->failed) m.cmd = malloc(sizeof(pcmd) * (size_t)X->nloc);
    if (!m.cmd || grow((void **)&s->mid, &s->capmid, s->nmid + 1, sizeof(middle))) {
        free(m.w), free(m.cmd);
        return;
    }
    for (int i = 0; i < X->nloc; i++) {
        pcmd c = X->loc[i];
        for (int j = 0; j < (c.op == PC_CUBIC ? 3 : c.op == PC_CLOSE ? 0 : 1); j++) mat_apply(st->ctm, c.p[2 * j], c.p[2 * j + 1], &c.p[2 * j], &c.p[2 * j + 1]);
        m.cmd[m.nc++] = c;
    }
    s->mid[s->nmid++] = m;
    s->sh[shape].mid1 = s->nmid;
}

static float attr_len(const xtag *t, const char *name, float ref, float def) {
    const xattr *a = attr(t, name);
    if (!a) return def;
    int ok;
    float v = parse_length_s(a->v, a->v + a->vl, ref, &ok);
    return ok ? v : def;
}

/* a quarter of an ellipse or a rounded rect from p0 to p3: in Chromium the conic with control
 * point c, a corner of the box, and weight sqrt(2)/2; kept with the cubic whose control points
 * lie on the conic's end tangents, a fraction k of the way to that corner */
static void quarter_cubic(pctx *X, const float *p0, const float *c, const float *p3) {
    const float k = 0.5522847498f;
    loc_curve(X, p0[0] + k * (c[0] - p0[0]), p0[1] + k * (c[1] - p0[1]), p3[0] + k * (c[0] - p3[0]), p3[1] + k * (c[1] - p3[1]), p3[0], p3[1], c[0], c[1], CONIC_W);
}

/* an ellipse on box (l, t, r, b) as Skia builds it (SkPathRawShapes::Oval): clockwise from the
 * top (start 0) or the right (start 1); the midpoints are SkRect::centerX/Y */
static void oval_path(pctx *X, float l, float t, float r, float b, int start) {
    float mx = (float)(((double)l + r) * 0.5), my = (float)(((double)t + b) * 0.5);
    const float ov[4][2] = {{mx, t}, {r, my}, {mx, b}, {l, my}}, co[4][2] = {{l, t}, {r, t}, {r, b}, {l, b}};
    loc_push(X, PC_MOVE, ov[start]);
    for (int i = 1; i <= 4; i++) quarter_cubic(X, ov[(start + i - 1) & 3], co[(start + i) & 3], ov[(start + i) & 3]);
    loc_push(X, PC_CLOSE, NULL);
}

/* <circle> and <ellipse>: Blink draws the oval on the box (cx - rx, cy - ry) sized 2 rx by 2 ry
 * (LayoutSVGEllipse, SkCanvas::drawOval), which Skia starts at its right */
static void ellipse_path(pctx *X, float cx, float cy, float rx, float ry) {
    float l = cx - rx, t = cy - ry;
    oval_path(X, l, t, l + rx * 2, t + ry * 2, 1);
}

/* a rounded rect on box (l, t, r, b) with corner radii (rx, ry) as Skia builds it
 * (SkPathRawShapes::RRect from start 0, clockwise: the top side first) */
static void rrect_path(pctx *X, float l, float t, float r, float b, float rx, float ry) {
    const float p[8][2] = {{l + rx, t}, {r - rx, t}, {r, t + ry}, {r, b - ry}, {r - rx, b}, {l + rx, b}, {l, b - ry}, {l, t + ry}};
    const float co[4][2] = {{r, t}, {r, b}, {l, b}, {l, t}};
    loc_push(X, PC_MOVE, p[0]);
    for (int i = 0; i < 4; i++) {
        loc_push(X, PC_LINE, p[2 * i + 1]);
        quarter_cubic(X, p[2 * i + 1], co[i], p[(2 * i + 2) & 7]);
    }
    loc_push(X, PC_CLOSE, NULL);
}

/* SkRRect's fitting of radii to the sides (SkScaleToSides::AdjustRadii) */
static void rrect_adjust(double scale, float *a, float *b, float lo, float hi) {
    const double limit = fmin((double)hi - (double)lo, (double)(hi - lo));
    if (scale < 1.0) {
        *a = (float)((double)*a * scale);
        *b = (float)((double)*b * scale);
    }
    if (hi - *b < lo) *b = nextafterf(hi - lo, 0.0f);
    if (lo + *a > hi) *a = nextafterf(hi - lo, 0.0f);
    if (*a + *b > limit) {
        float *mn = a, *mx = b;
        if (*mn > *mx) {
            mn = b;
            mx = a;
        }
        float nmin = *mn, nmax = (float)(limit - nmin);
        while (nmax + nmin > limit && nmax > 0.0f) nmax = nextafterf(nmax, 0.0f);
        *mx = nmax;
    }
}

static double rrect_min_scale(double r1, double r2, double limit, double cur) { return r1 + r2 > limit ? fmin(cur, limit / (r1 + r2)) : cur; }

static void rrect_flush(float *a, float *b) {
    if (*a + *b == *a) *b = 0;
    else if (*a + *b == *b) *a = 0;
}

/* SkRRect::setRectRadii with radii (rx, ry) at all four corners of box (l, t, r, b), which is
 * finite and not empty: 0 when Skia makes it a plain rect, 2 an oval, 1 a rounded rect with
 * the radii it keeps in *rx, *ry */
static int skia_rrect(float l, float t, float r, float b, float *rx, float *ry) {
    if (!(*rx > 0) || !(*ry > 0) || !isfinite(*rx) || !isfinite(*ry)) return 0; /* clamp_to_zero: square corners */
    float c[4][2];
    for (int i = 0; i < 4; i++) {
        c[i][0] = *rx;
        c[i][1] = *ry;
    }
    int circular = *rx == *ry;
    double w = (double)r - (double)l, h = (double)b - (double)t, sc = 1.0;
    sc = rrect_min_scale(c[0][0], c[1][0], w, sc);
    sc = rrect_min_scale(c[1][1], c[2][1], h, sc);
    sc = rrect_min_scale(c[2][0], c[3][0], w, sc);
    sc = rrect_min_scale(c[3][1], c[0][1], h, sc);
    rrect_flush(&c[0][0], &c[1][0]);
    rrect_flush(&c[1][1], &c[2][1]);
    rrect_flush(&c[2][0], &c[3][0]);
    rrect_flush(&c[3][1], &c[0][1]);
    rrect_adjust(sc, &c[0][0], &c[1][0], l, r);
    rrect_adjust(sc, &c[1][1], &c[2][1], t, b);
    rrect_adjust(sc, &c[3][0], &c[2][0], l, r);
    rrect_adjust(sc, &c[0][1], &c[3][1], t, b);
    int square = 1;
    for (int i = 0; i < 4; i++) {
        if (c[i][0] <= 0 || c[i][1] <= 0) c[i][0] = c[i][1] = 0;
        else square = 0;
    }
    float mx = c[0][0], my = c[0][1];
    if (!square) { /* the corners were alike: they stay alike */
        for (int i = 1; i < 4; i++) {
            mx = fminf(mx, c[i][0]);
            my = fminf(my, c[i][1]);
        }
        if (circular) mx = my = fminf(mx, my);
    }
    if (mx == 0 || my == 0) return 0;
    float hw = (float)((-(double)l + r) * 0.5), hh = (float)((-(double)t + b) * 0.5);
    if (mx >= hw && my >= hh) return 2;
    *rx = mx;
    *ry = my;
    return 1;
}

static void points_path(pctx *X, const xattr *a, int close) {
    if (!a) return;
    const char *p = a->v, *e = a->v + a->vl;
    int n = 0;
    for (;;) {
        float x, y;
        p = skip_wsc(p, e);
        const char *q = parse_float(p, e, &x);
        if (q == p) break;
        p = skip_wsc(q, e);
        q = parse_float(p, e, &y);
        if (q == p) break;
        p = q;
        float pt[2] = {x, y};
        loc_push(X, n ? PC_LINE : PC_MOVE, pt);
        n++;
    }
    if (n && close) loc_push(X, PC_CLOSE, NULL);
}

/* geometry of a basic element into X->loc; returns 1 if it is a shape element */
static int element_geometry(pctx *X, const xtag *t, const char *ln, int lnl) {
    const b1u_svg *s = X->s;
    float rw = s->vb[2], rh = s->vb[3], rd = sqrtf((rw * rw + rh * rh) * 0.5f);
    X->nloc = 0;
    X->plain_rect = 0;
    X->geom = name_is(ln, lnl, "line") ? 1 : name_is(ln, lnl, "rect") || name_is(ln, lnl, "circle") || name_is(ln, lnl, "ellipse") ? 2 : 0;
    if (name_is(ln, lnl, "path")) {
        const xattr *d = attr(t, "d");
        if (d) parse_path(X, d->v, d->v + d->vl);
        return 1;
    }
    if (name_is(ln, lnl, "rect")) {
        float x = attr_len(t, "x", rw, 0), y = attr_len(t, "y", rh, 0), w = attr_len(t, "width", rw, 0), h = attr_len(t, "height", rh, 0);
        if (w <= 0 || h <= 0) return 1;
        /* radii as Blink resolves them: one that is absent, unparsable or negative takes the
         * other's value. Any radius given makes Blink draw the rect as a path (LayoutSVGRect),
         * an SkRRect that Skia may still turn into a plain rect or an oval. */
        float rx = attr_len(t, "rx", rw, -1), ry = attr_len(t, "ry", rh, -1);
        int radii = rx > 0 || ry > 0;
        if (rx < 0) rx = fmaxf(ry, 0);
        if (ry < 0) ry = rx;
        rx = fminf(rx, w * 0.5f);
        ry = fminf(ry, h * 0.5f);
        float l = x, tp = y, r = x + w, b = y + h;
        int kind = radii ? skia_rrect(l, tp, r, b, &rx, &ry) : 0;
        if (kind == 2) {
            oval_path(X, l, tp, r, b, 0);
        } else if (kind == 1) {
            rrect_path(X, l, tp, r, b, rx, ry);
        } else {
            float p0[2] = {l, tp}, p1[2] = {r, tp}, p2[2] = {r, b}, p3[2] = {l, b};
            X->plain_rect = !radii;
            loc_push(X, PC_MOVE, p0);
            loc_push(X, PC_LINE, p1);
            loc_push(X, PC_LINE, p2);
            loc_push(X, PC_LINE, p3);
            loc_push(X, PC_CLOSE, NULL);
        }
        return 1;
    }
    if (name_is(ln, lnl, "circle")) {
        float r = attr_len(t, "r", rd, 0);
        if (r > 0) {
            ellipse_path(X, attr_len(t, "cx", rw, 0), attr_len(t, "cy", rh, 0), r, r);
        }
        return 1;
    }
    if (name_is(ln, lnl, "ellipse")) {
        float rx = attr_len(t, "rx", rw, -1), ry = attr_len(t, "ry", rh, -1);
        if (rx < 0) rx = ry;
        if (ry < 0) ry = rx;
        if (rx > 0 && ry > 0) {
            ellipse_path(X, attr_len(t, "cx", rw, 0), attr_len(t, "cy", rh, 0), rx, ry);
        }
        return 1;
    }
    if (name_is(ln, lnl, "line")) {
        float a[2] = {attr_len(t, "x1", rw, 0), attr_len(t, "y1", rh, 0)}, b[2] = {attr_len(t, "x2", rw, 0), attr_len(t, "y2", rh, 0)};
        loc_push(X, PC_MOVE, a);
        loc_push(X, PC_LINE, b);
        return 1;
    }
    if (name_is(ln, lnl, "polyline")) {
        points_path(X, attr(t, "points"), 0);
        return 1;
    }
    if (name_is(ln, lnl, "polygon")) {
        points_path(X, attr(t, "points"), 1);
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ text */

/*
 * <text> is laid out the way SVG 2 and browsers do it: its characters (those of its
 * <tspan> and <a> children included) are gathered with the element that holds each, white
 * space collapsed (xml:space="preserve" keeps it, as spaces), the x, y, dx, dy and rotate
 * lists given to the characters they address, each character mapped to the first face of
 * its element's font list that has it, advanced and kerned, ligated where the font asks,
 * spread by textLength, anchored per text chunk (a chunk starts at each absolute x or y),
 * and set on its baseline. Each run of characters of one element becomes a shape filled
 * and stroked like any other, its glyphs' outlines in the text element's user space.
 */

#define TEXT_MAX_CHARS (1 << 20)
#define TEXT_MAX_NODES 4096

enum { TL_X = 0, TL_Y, TL_DX, TL_DY, TL_ROT, TL_N };

typedef struct {
    style st;
    b1u_font_chain fc;
    b1u_face_info fi;   /* the first face's metrics: baselines, decorations, the box */
    int parent, c0, c1; /* its characters [c0, c1), descendants included */
    const char *lv[TL_N];
    int ll[TL_N]; /* the x, y, dx, dy and rotate lists, in the source */
    float tlen;
    int has_tlen, adj_glyphs;
    float bsh; /* baseline shift from the text element's baseline, up positive */
} tnode;

typedef struct {
    uint32_t cp;
    int node, face, gid, chunk;
    unsigned char keep, hasx, hasy, cont; /* cont: drawn by an earlier glyph (a ligature) */
    float x, y, dx, dy, rot, xs;
    float adv, px, py; /* advance; pen position (before baseline offsets) */
} tch;

typedef struct {
    pctx *X;
    tnode *nd;
    int nn, capn;
    tch *c;
    int nc, capc;
} tctx;

static void text_push(tctx *T, int node, uint32_t cp) {
    if (T->nc >= TEXT_MAX_CHARS || grow((void **)&T->c, &T->capc, T->nc + 1, sizeof(tch))) return;
    tch *c = &T->c[T->nc++];
    memset(c, 0, sizeof *c);
    c->cp = cp;
    c->node = node;
    c->xs = 1;
}

/* character data, entities (unless raw: CDATA) and UTF-8 decoded */
static void text_chars(tctx *T, int node, const char *p, const char *e, int raw) {
    while (p < e) {
        unsigned b = (unsigned char)*p;
        if (b == '&' && !raw) {
            size_t lim = (size_t)(e - p) < 12 ? (size_t)(e - p) : 12;
            const char *semi = memchr(p, ';', lim);
            if (semi) {
                const char *n = p + 1;
                int L = (int)(semi - n);
                unsigned long cp = 0;
                if (L > 1 && n[0] == '#') cp = n[1] == 'x' || n[1] == 'X' ? strtoul(n + 2, NULL, 16) : strtoul(n + 1, NULL, 10);
                else if (L == 3 && !memcmp(n, "amp", 3)) cp = '&';
                else if (L == 2 && !memcmp(n, "lt", 2)) cp = '<';
                else if (L == 2 && !memcmp(n, "gt", 2)) cp = '>';
                else if (L == 4 && !memcmp(n, "quot", 4)) cp = '"';
                else if (L == 4 && !memcmp(n, "apos", 4)) cp = '\'';
                else if (L == 4 && !memcmp(n, "nbsp", 4)) cp = 0xA0;
                if (cp > 0 && cp < 0x110000 && !(cp >= 0xD800 && cp < 0xE000)) {
                    text_push(T, node, (uint32_t)cp);
                    p = semi + 1;
                    continue;
                }
            }
            text_push(T, node, '&');
            p++;
            continue;
        }
        uint32_t cp;
        int n;
        if (b < 0x80) cp = b, n = 1;
        else if (b >= 0xC2 && b < 0xE0) cp = b & 0x1F, n = 2;
        else if (b >= 0xE0 && b < 0xF0) cp = b & 0x0F, n = 3;
        else if (b >= 0xF0 && b < 0xF5) cp = b & 0x07, n = 4;
        else {
            text_push(T, node, 0xFFFD);
            p++;
            continue;
        }
        int ok = e - p >= n;
        for (int k = 1; ok && k < n; k++) {
            unsigned cb = (unsigned char)p[k];
            if ((cb & 0xC0) != 0x80) ok = 0;
            cp = cp << 6 | (cb & 0x3F);
        }
        if (!ok) {
            text_push(T, node, 0xFFFD);
            p++;
            continue;
        }
        text_push(T, node, cp);
        p += n;
    }
}

static int text_node(tctx *T, const xtag *t, const style *st, int parent) {
    if (T->nn >= TEXT_MAX_NODES || grow((void **)&T->nd, &T->capn, T->nn + 1, sizeof(tnode))) return -1;
    tnode *n = &T->nd[T->nn];
    memset(n, 0, sizeof *n);
    n->st = *st;
    n->parent = parent;
    n->c0 = n->c1 = T->nc;
    static const char *const names[TL_N] = {"x", "y", "dx", "dy", "rotate"};
    for (int i = 0; i < TL_N; i++) {
        const xattr *a = attr(t, names[i]);
        if (a) {
            n->lv[i] = a->v;
            n->ll[i] = a->vl;
        }
    }
    const xattr *a = attr(t, "textLength");
    if (a) {
        int ok;
        float v = parse_length_s(a->v, a->v + a->vl, T->X->s->vb[2], &ok);
        if (ok && v >= 0) {
            n->tlen = v;
            n->has_tlen = 1;
        }
    }
    a = attr(t, "lengthAdjust");
    n->adj_glyphs = a && a->vl == 16 && !memcmp(a->v, "spacingAndGlyphs", 16);
    return T->nn++;
}

/* the content of a text element (or of one of its <tspan> or <a>), from p to its end tag */
static const char *text_tree(tctx *T, const char *p, int node, int depth) {
    pctx *X = T->X;
    const char *e = X->end;
    for (;;) {
        const char *q = p;
        while (q < e && *q != '<') q++;
        if (q > p) text_chars(T, node, p, q, 0);
        if (q >= e) return e;
        if (e - q >= 4 && !memcmp(q, "<!--", 4)) {
            const char *z = find_str(q + 4, e, "-->");
            p = z ? z + 3 : e;
            continue;
        }
        if (e - q >= 9 && !memcmp(q, "<![CDATA[", 9)) {
            const char *z = find_str(q + 9, e, "]]>");
            text_chars(T, node, q + 9, z ? z : e, 1);
            p = z ? z + 3 : e;
            continue;
        }
        if (q + 1 < e && (q[1] == '?' || q[1] == '!')) {
            const char *z = memchr(q, '>', (size_t)(e - q));
            p = z ? z + 1 : e;
            continue;
        }
        xtag t;
        int kind;
        p = xml_next(q, e, &t, &kind);
        if (kind == XT_EOF) return e;
        if (kind == XT_END) return p;
        const char *ln = t.name;
        int lnl = t.nl;
        local_name(&ln, &lnl);
        if ((name_is(ln, lnl, "tspan") || name_is(ln, lnl, "a")) && depth < MAX_DEPTH) {
            style cs;
            element_style(X, &t, &T->nd[node].st, &cs);
            memcpy(cs.ctm, T->nd[0].st.ctm, sizeof cs.ctm); /* a tspan has no transform of its own */
            if (cs.display_none) {
                p = t.selfclose ? p : skip_subtree(p, e);
                continue;
            }
            int ni = text_node(T, &t, &cs, node);
            if (ni < 0) return t.selfclose ? p : skip_subtree(p, e);
            if (!t.selfclose) p = text_tree(T, p, ni, depth + 1);
            T->nd[ni].c1 = T->nc;
            continue;
        }
        if (name_is(ln, lnl, "textPath") || name_is(ln, lnl, "tref")) note_skip(X->s, ln, lnl);
        p = t.selfclose ? p : skip_subtree(p, e);
    }
}

/* a list of lengths (or, for rotate, numbers) */
static int text_list(const char *p, int n, float ref, float fs, float *out, int max, int numbers) {
    const char *e = p + n;
    int k = 0;
    while (k < max) {
        p = skip_wsc(p, e);
        if (p >= e) break;
        float v;
        const char *q = parse_float(p, e, &v);
        if (q == p) break;
        if (!numbers) {
            if (q < e && *q == '%') v = v * ref / 100.0f, q++;
            else if (e - q >= 2 && q[0] == 'e' && q[1] == 'm') v *= fs, q += 2;
            else if (e - q >= 2 && q[0] == 'e' && q[1] == 'x') v *= fs * 0.5f, q += 2;
            else if (e - q >= 2 && isalpha((unsigned char)q[0]) && isalpha((unsigned char)q[1])) {
                v = parse_length_s(p, q + 2, ref, NULL);
                q += 2;
            }
        }
        out[k++] = v;
        p = q;
    }
    return k;
}

static int text_space(uint32_t c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

/* drawn as nothing: controls and default-ignorable characters */
static int text_invisible(uint32_t c) {
    return c < 0x20 || c == 0x7F || c == 0xAD || (c >= 0x200B && c <= 0x200F) || (c >= 0x2028 && c <= 0x202E) || (c >= 0x2060 && c <= 0x206F) ||
           c == 0xFEFF || (c >= 0xFE00 && c <= 0xFE0F);
}

/* the first face's ascent and descent at the node's size, whole units as browsers round them */
static float text_asc(const tnode *n) { return roundf(n->fi.asc * n->st.font_size / n->fi.upem); }
static float text_desc(const tnode *n) { return roundf(n->fi.desc * n->st.font_size / n->fi.upem); }

/* the node's baseline below the text position (its dominant or alignment baseline) */
static float text_base(const tnode *n) {
    switch (n->st.align_base ? n->st.align_base : n->st.dom_base) {
    case 1: return n->fi.xh * 0.5f * n->st.font_size / n->fi.upem;
    case 2: return (text_asc(n) - text_desc(n)) * 0.5f;
    case 3: return 0.8f * text_asc(n);
    case 4: return 0.5f * text_asc(n);
    case 5: return text_asc(n);
    case 6: return -text_desc(n);
    }
    return 0;
}

typedef struct {
    pctx *X;
    float m[6];
} gsink;
static void gs_move(void *c, float x, float y) {
    gsink *g = c;
    float p[2] = {g->m[0] * x + g->m[2] * y + g->m[4], g->m[1] * x + g->m[3] * y + g->m[5]};
    loc_push(g->X, PC_MOVE, p);
}
static void gs_line(void *c, float x, float y) {
    gsink *g = c;
    float p[2] = {g->m[0] * x + g->m[2] * y + g->m[4], g->m[1] * x + g->m[3] * y + g->m[5]};
    loc_push(g->X, PC_LINE, p);
}
static void gs_cubic(void *c, float a, float b, float d, float e, float x, float y) {
    gsink *g = c;
    float p[6] = {g->m[0] * a + g->m[2] * b + g->m[4], g->m[1] * a + g->m[3] * b + g->m[5], g->m[0] * d + g->m[2] * e + g->m[4],
                  g->m[1] * d + g->m[3] * e + g->m[5], g->m[0] * x + g->m[2] * y + g->m[4], g->m[1] * x + g->m[3] * y + g->m[5]};
    loc_push(g->X, PC_CUBIC, p);
}
static void gs_close(void *c) { loc_push(((gsink *)c)->X, PC_CLOSE, NULL); }

/* the shape of what is in X->loc, painted with node n's style */
static void text_shape(tctx *T, int n, const float bb[4], float emb, int glyph) {
    pctx *X = T->X;
    style st = T->nd[n].st;
    st.evenodd = st.clip_rule = 0; /* glyphs fill nonzero, whatever the fill rule */
    X->bbox_over = bb;
    X->emb = emb;
    X->glyph = glyph;
    add_shape(X, &st);
    X->bbox_over = NULL;
    X->emb = 0;
    X->glyph = 0;
    X->nloc = 0;
}

/* decoration lines of node n (bit: 1 underline, 2 overline, 4 line-through), placed as
 * Chromium places them: a tenth of the font size thick; the underline half that below the
 * baseline, the overline on the ascent, the line-through centred a third of the way up it */
static void text_decor(tctx *T, int n, int bit, const float bb[4]) {
    const tnode *N = &T->nd[n];
    if (!(N->st.decor & bit) || N->st.hidden || N->st.font_size <= 0) return;
    float th = fmaxf(1.0f, N->st.font_size / 10.0f), asc = text_asc(N);
    pctx *X = T->X;
    X->nloc = 0;
    for (int i = N->c0; i < N->c1;) {
        if (!T->c[i].keep) {
            i++;
            continue;
        }
        int ch = T->c[i].chunk, j = i;
        float x0 = 1e30f, x1 = -1e30f, y = T->c[i].py + text_base(N) - N->bsh;
        for (; j < N->c1 && (!T->c[j].keep || T->c[j].chunk == ch); j++) {
            if (!T->c[j].keep) continue;
            x0 = fminf(x0, T->c[j].px);
            x1 = fmaxf(x1, T->c[j].px + T->c[j].adv);
        }
        i = j;
        if (x1 <= x0) continue;
        float top = bit == 1 ? y + fmaxf(1.0f, ceilf(th * 0.5f)) : bit == 2 ? y - asc - th : y - asc / 3.0f - th * 0.5f;
        float r0[2] = {x0, top}, r1[2] = {x1, top}, r2[2] = {x1, top + th}, r3[2] = {x0, top + th};
        loc_push(X, PC_MOVE, r0);
        loc_push(X, PC_LINE, r1);
        loc_push(X, PC_LINE, r2);
        loc_push(X, PC_LINE, r3);
        loc_push(X, PC_CLOSE, NULL);
    }
    X->plain_rect = 2;
    text_shape(T, n, bb, 0, 0);
}

static void text_layout(tctx *T) {
    pctx *X = T->X;
    tch *C = T->c;
    int nc = T->nc;
    /* fonts, metrics and baseline shifts per element */
    for (int n = 0; n < T->nn; n++) {
        tnode *N = &T->nd[n];
        b1u_font_select(N->st.font_family, N->st.font_weight, N->st.font_italic, &N->fc);
        b1u_face_info_get(b1u_font_face(&N->fc, 0), &N->fi);
        if (N->fi.upem <= 0) N->fi.upem = 1000;
        float own = 0;
        if (N->st.bshift_kind == 1) own = N->st.bshift;
        else if (N->st.bshift_kind == 2) own = -(text_asc(N) + text_desc(N)) * 0.5f;
        else if (N->st.bshift_kind == 3) own = (text_asc(N) + text_desc(N)) * 0.5f;
        N->bsh = (N->parent >= 0 ? T->nd[N->parent].bsh : 0) + own;
    }
    /* white space: collapsed across elements, unless preserved; none at the ends */
    int prev_sp = 1;
    for (int i = 0; i < nc; i++) {
        int pre = T->nd[C[i].node].st.space_pre;
        if (text_space(C[i].cp)) {
            C[i].cp = ' ';
            C[i].keep = pre || !prev_sp;
            prev_sp = !pre;
        } else {
            C[i].keep = 1;
            prev_sp = 0;
        }
    }
    for (int i = nc - 1; i >= 0; i--) {
        if (!C[i].keep) continue;
        if (C[i].cp != ' ' || T->nd[C[i].node].st.space_pre) break;
        C[i].keep = 0;
    }
    /* the position lists, outer elements first so inner ones override */
    for (int n = 0; n < T->nn; n++) {
        tnode *N = &T->nd[n];
        int cnt = 0;
        for (int i = N->c0; i < N->c1; i++) cnt += C[i].keep;
        for (int L = 0; L < TL_N; L++) {
            if (!N->lv[L] || !cnt) continue;
            float *v = malloc(sizeof(float) * (size_t)(cnt + 1));
            if (!v) continue;
            float ref = (L == TL_X || L == TL_DX) ? X->s->vb[2] : X->s->vb[3];
            int k = text_list(N->lv[L], N->ll[L], ref, N->st.font_size, v, cnt + 1, L == TL_ROT);
            for (int i = N->c0, j = 0; i < N->c1; i++) {
                if (!C[i].keep) continue;
                float val;
                if (j < k) val = v[j];
                else if (L == TL_ROT && k > 0) val = v[k - 1]; /* the last rotation holds */
                else {
                    j++;
                    continue;
                }
                j++;
                switch (L) {
                case TL_X: C[i].x = val, C[i].hasx = 1; break;
                case TL_Y: C[i].y = val, C[i].hasy = 1; break;
                case TL_DX: C[i].dx = val; break;
                case TL_DY: C[i].dy = val; break;
                default: C[i].rot = val; break;
                }
            }
            free(v);
        }
    }
    /* faces and glyphs */
    for (int i = 0; i < nc; i++) {
        if (!C[i].keep) continue;
        tnode *N = &T->nd[C[i].node];
        int g, f = b1u_font_find(&N->fc, C[i].cp, &g, N->st.font_weight, N->st.font_italic);
        C[i].face = f < 0 ? 0 : f;
        C[i].gid = f < 0 ? 0 : g;
    }
#define SAMEFONT(a, b)                                                                                                                         \
    (T->nd[C[a].node].fc.ent[C[a].face] == T->nd[C[b].node].fc.ent[C[b].face] &&                                                               \
     T->nd[C[a].node].st.font_size == T->nd[C[b].node].st.font_size &&                                                                         \
     T->nd[C[a].node].fc.fake_bold[C[a].face] == T->nd[C[b].node].fc.fake_bold[C[b].face] &&                                                   \
     T->nd[C[a].node].fc.fake_italic[C[a].face] == T->nd[C[b].node].fc.fake_italic[C[b].face])
    /* ligatures, within runs of one font with no spacing and no position of their own */
    {
        int *g = malloc(sizeof(int) * (size_t)(nc + 1)), *sp = malloc(sizeof(int) * (size_t)(nc + 1)), *ix = malloc(sizeof(int) * (size_t)(nc + 1));
        for (int i = 0; g && sp && ix && i < nc;) {
            if (!C[i].keep || !C[i].gid) {
                i++;
                continue;
            }
            int n = 0, j = i;
            for (; j < nc; j++) {
                if (!C[j].keep) continue;
                if (n && (!C[j].gid || !SAMEFONT(i, j) || C[j].hasx || C[j].hasy || C[j].dx != 0 || C[j].dy != 0 || C[j].rot != 0)) break;
                if (T->nd[C[j].node].st.letter_sp != 0) break;
                g[n] = C[j].gid;
                sp[n] = 1;
                ix[n++] = j;
            }
            if (n > 1) {
                const b1u_face *f = b1u_font_face(&T->nd[C[i].node].fc, C[i].face);
                int m = b1u_face_ligate(f, g, sp, n);
                for (int o = 0, r = 0; o < m; o++) {
                    C[ix[r]].gid = g[o];
                    for (int q = 1; q < sp[o]; q++) {
                        C[ix[r + q]].cont = 1;
                        C[ix[r + q]].gid = 0;
                    }
                    r += sp[o];
                }
            }
            i = j > i ? j : i + 1;
        }
        free(g);
        free(sp);
        free(ix);
    }
    /* advances: the glyph's, kerned against the next, and the spacing */
    int prev = -1;
    for (int i = 0; i < nc; i++) {
        if (!C[i].keep) continue;
        const tnode *N = &T->nd[C[i].node];
        const b1u_face *f = b1u_font_face(&N->fc, C[i].face);
        b1u_face_info fi;
        b1u_face_info_get(f, &fi);
        float k = fi.upem > 0 ? N->st.font_size / fi.upem : 0;
        if (!C[i].cont) {
            C[i].adv = (C[i].gid || !text_invisible(C[i].cp) ? b1u_face_advance(f, C[i].gid) : 0) * k;
            if (text_invisible(C[i].cp) && C[i].cp != '\t') C[i].adv = 0;
            if (prev >= 0 && C[prev].gid && C[i].gid && SAMEFONT(prev, i)) C[prev].adv += b1u_face_kern(f, C[prev].gid, C[i].gid) * k;
            prev = i;
        }
        C[i].adv += N->st.letter_sp;
        if (C[i].cp == ' ' || C[i].cp == 0xA0) C[i].adv += N->st.word_sp;
    }
#undef SAMEFONT
    /* positions and chunks */
    float px = 0, py = 0;
    int chunk = -1, first = 1;
    for (int i = 0; i < nc; i++) {
        if (!C[i].keep) continue;
        if (first || C[i].hasx || C[i].hasy) chunk++;
        if (C[i].hasx) px = C[i].x;
        if (C[i].hasy) py = C[i].y;
        first = 0;
        px += C[i].dx;
        py += C[i].dy;
        C[i].px = px;
        C[i].py = py;
        C[i].chunk = chunk;
        px += C[i].adv;
    }
    /* textLength: inner elements first */
    for (int n = T->nn - 1; n >= 0; n--) {
        tnode *N = &T->nd[n];
        if (!N->has_tlen) continue;
        float a = 1e30f, b = -1e30f;
        int cnt = 0, last = -1;
        for (int i = N->c0; i < N->c1; i++) {
            if (!C[i].keep) continue;
            a = fminf(a, C[i].px);
            b = fmaxf(b, C[i].px + C[i].adv);
            cnt++;
            last = i;
        }
        if (!cnt || b <= a) continue;
        float total = N->tlen - (b - a);
        if (N->adj_glyphs) {
            float sc = N->tlen / (b - a);
            for (int i = N->c0; i < N->c1; i++) {
                if (!C[i].keep) continue;
                C[i].px = a + (C[i].px - a) * sc;
                C[i].adv *= sc;
                C[i].xs *= sc;
            }
        } else {
            float d = cnt > 1 ? total / (float)(cnt - 1) : 0;
            if (cnt < 2) total = 0;
            for (int i = N->c0, j = 0; i < N->c1; i++)
                if (C[i].keep) C[i].px += d * (float)j++;
        }
        for (int i = N->c1; i < nc; i++) { /* the rest of the chunk moves along */
            if (!C[i].keep) continue;
            if (C[i].chunk != C[last].chunk) break;
            C[i].px += total;
        }
    }
    /* anchors, per chunk */
    for (int i = 0; i < nc;) {
        if (!C[i].keep) {
            i++;
            continue;
        }
        int ch = C[i].chunk, j = i;
        float a = 1e30f, b = -1e30f;
        for (; j < nc && (!C[j].keep || C[j].chunk == ch); j++) {
            if (!C[j].keep) continue;
            a = fminf(a, C[j].px);
            b = fmaxf(b, C[j].px + C[j].adv);
        }
        int anc = T->nd[C[i].node].st.text_anchor;
        float shift = anc == 1 ? C[i].px - (a + b) * 0.5f : anc == 2 ? C[i].px - b : C[i].px - a;
        if (shift != 0)
            for (int q = i; q < j; q++) C[q].px += shift;
        i = j;
    }
    /* the object bounding box: each character's advance by its element's ascent and descent */
    float bb[4] = {1e30f, 1e30f, -1e30f, -1e30f};
    for (int i = 0; i < nc; i++) {
        if (!C[i].keep) continue;
        const tnode *N = &T->nd[C[i].node];
        float y = C[i].py + text_base(N) - N->bsh;
        bb[0] = fminf(bb[0], C[i].px);
        bb[2] = fmaxf(bb[2], C[i].px + C[i].adv);
        bb[1] = fminf(bb[1], y - text_asc(N));
        bb[3] = fmaxf(bb[3], y + text_desc(N));
    }
    if (bb[2] < bb[0]) return;
    for (int n = 0; n < T->nn; n++) text_decor(T, n, 1, bb);
    for (int n = 0; n < T->nn; n++) text_decor(T, n, 2, bb);
    /* the glyphs: a shape per run of one element (and one synthetic weight) */
    X->nloc = 0;
    int run_node = -1;
    float run_emb = 0;
    for (int i = 0; i < nc; i++) {
        if (!C[i].keep || C[i].cont) continue;
        const tnode *N = &T->nd[C[i].node];
        if (N->st.hidden || N->st.font_size <= 0 || text_space(C[i].cp) || C[i].cp == 0xA0 || text_invisible(C[i].cp)) continue;
        const b1u_face *f = b1u_font_face(&N->fc, C[i].face);
        b1u_face_info fi;
        b1u_face_info_get(f, &fi);
        if (!f || fi.upem <= 0) continue;
        float emb = 0;
        if (N->fc.fake_bold[C[i].face]) { /* Skia's synthetic bold: 1/24 of the size at 9 px, 1/32 from 36 px */
            float sz = N->st.font_size * mat_scale(N->st.ctm), t = fminf(fmaxf((sz - 9.0f) / 27.0f, 0.0f), 1.0f);
            emb = N->st.font_size * (1.0f / 24.0f + t * (1.0f / 32.0f - 1.0f / 24.0f));
        }
        if (run_node >= 0 && (C[i].node != run_node || emb != run_emb)) text_shape(T, run_node, bb, run_emb, 1);
        run_node = C[i].node;
        run_emb = emb;
        float k = N->st.font_size / fi.upem, M[6] = {1, 0, 0, 1, 0, 0}, S[6] = {k * C[i].xs, 0, 0, -k, 0, 0};
        if (N->fc.fake_italic[C[i].face]) M[2] = 0.25f; /* synthetic slant, as browsers draw it */
        b1u_mat_mul(M, S, M);
        if (C[i].rot != 0) {
            float r = C[i].rot * SVG_PI / 180.0f, R[6] = {cosf(r), sinf(r), -sinf(r), cosf(r), 0, 0};
            b1u_mat_mul(M, R, M);
        }
        M[4] += C[i].px;
        M[5] += C[i].py + text_base(N) - N->bsh;
        gsink gs = {X, {M[0], M[1], M[2], M[3], M[4], M[5]}};
        b1u_pathsink sk = {&gs, gs_move, gs_line, gs_cubic, gs_close};
        b1u_face_outline(f, C[i].gid, &sk);
    }
    if (run_node >= 0) text_shape(T, run_node, bb, run_emb, 1);
    for (int n = 0; n < T->nn; n++) text_decor(T, n, 4, bb);
}

/* a <text> element whose start tag was just read; returns the position after it */
static const char *walk_text(pctx *X, const xtag *t, const char *p, const style *st, int depth) {
    const char *end = t->selfclose ? p : skip_subtree(p, X->end);
    if (!b1u_font_count()) { /* no font on this machine: the text cannot be drawn */
        note_skip(X->s, "text", 4);
        return end;
    }
    tctx T;
    memset(&T, 0, sizeof T);
    T.X = X;
    if (text_node(&T, t, st, -1) == 0) {
        if (!t->selfclose) text_tree(&T, p, 0, depth + 1);
        T.nd[0].c1 = T.nc;
        if (T.nc) text_layout(&T);
    }
    free(T.nd);
    free(T.c);
    X->nloc = 0;
    return end;
}

/* ------------------------------------------------------------------ the tree */

static const char *href_of(const xtag *t) {
    const xattr *a = attr(t, "href");
    if (!a) a = attr(t, "xlink:href");
    if (!a || !a->vl) return NULL;
    return a->v;
}

static long find_id(const pctx *X, const char *id, int idl) {
    for (int i = 0; i < X->nids; i++)
        if ((int)strlen(X->ids[i].id) == idl && !memcmp(X->ids[i].id, id, (size_t)idl)) return X->ids[i].off;
    return -1;
}

static const char *walk_children(pctx *X, const char *p, const style *st, int depth);
static const char *walk_content(pctx *X, const xtag *t, const char *ln, int lnl, const char *p, style *stp, int depth, int is_use);

static int next_word(const char **p, const char *e, const char **w) {
    const char *q = *p;
    while (q < e && is_ws(*q)) q++;
    *w = q;
    while (q < e && !is_ws(*q)) q++;
    *p = q;
    return (int)(q - *w);
}

/* preserveAspectRatio: *al is 0 for none, else 1 + x + 3 y (0 min, 1 mid, 2 max); *sl is
 * 1 for slice. An invalid value is the default, xMidYMid meet. */
static void par_of(const xtag *t, int *al, int *sl) {
    *al = 5;
    *sl = 0;
    const xattr *a = attr(t, "preserveAspectRatio");
    if (!a) return;
    const char *p = a->v, *e = a->v + a->vl, *w;
    int n = next_word(&p, e, &w), a2, s2 = 0;
    if (n == 5 && !memcmp(w, "defer", 5)) n = next_word(&p, e, &w);
    if (n == 4 && !memcmp(w, "none", 4)) a2 = 0;
    else if (n == 8 && w[0] == 'x' && w[4] == 'Y') {
        static const char *k[3] = {"Min", "Mid", "Max"};
        int xa = -1, ya = -1;
        for (int i = 0; i < 3; i++) {
            if (!memcmp(w + 1, k[i], 3)) xa = i;
            if (!memcmp(w + 5, k[i], 3)) ya = i;
        }
        if (xa < 0 || ya < 0) return;
        a2 = 1 + xa + 3 * ya;
    } else
        return;
    n = next_word(&p, e, &w);
    if (n == 5 && !memcmp(w, "slice", 5)) s2 = 1;
    else if (n && !(n == 4 && !memcmp(w, "meet", 4))) return;
    if (next_word(&p, e, &w)) return;
    *al = a2;
    *sl = s2;
}

/* the viewBox (x, y, w, h): 1 when there is a valid one, 0 when there is none (or it is
 * malformed or negative, and ignored), -1 when a zero size disables rendering */
static int viewbox_of(const xtag *t, float v[4]) {
    const xattr *vb = attr(t, "viewBox");
    if (!vb) return 0;
    const char *p = vb->v, *e = vb->v + vb->vl;
    for (int i = 0; i < 4; i++) {
        p = skip_wsc(p, e);
        const char *q = parse_float(p, e, &v[i]);
        if (q == p) return 0;
        p = q;
    }
    if (v[2] < 0 || v[3] < 0) return 0;
    return v[2] == 0 || v[3] == 0 ? -1 : 1;
}

/* a viewBox v into the viewport (x, y, w, h) by preserveAspectRatio (al, sl) */
static void fit_box(const float v[4], int al, int sl, float x, float y, float w, float h, float M[6]) {
    /* in double, as Blink computes it (SVGPreserveAspectRatio::ComputeTransform): the scale
     * of the axis the aspect ratios pick, the slack of the other axis aligned. In float, the
     * slack of an exact fit can come out a rounding error off zero, which moves hairlines. */
    double vw = v[2], vh = v[3], sx = (double)w / vw, sy = (double)h / vh, ox = 0, oy = 0;
    if (al) {
        double lr = vw / vh, pr = (double)w / (double)h;
        int by_h = sl ? lr >= pr : lr < pr, ax = (al - 1) % 3, ay = (al - 1) / 3;
        sx = sy = by_h ? sy : sx;
        if (by_h) ox = ax == 1 ? w * 0.5 - vw * sx * 0.5 : ax == 2 ? w - vw * sx : 0;
        else oy = ay == 1 ? h * 0.5 - vh * sy * 0.5 : ay == 2 ? h - vh * sy : 0;
    }
    M[0] = (float)sx;
    M[1] = M[2] = 0;
    M[3] = (float)sy;
    M[4] = (float)(x + ox - v[0] * sx);
    M[5] = (float)(y + oy - v[1] * sy);
}

/* a viewport (nested <svg>, a <symbol> through <use>, a <marker>): x, y, width, height
 * and the element's viewBox. Returns 0 when the viewBox disables rendering. */
static int viewport_tf(const xtag *t, float x, float y, float w, float h, float M[6]) {
    mat_id(M);
    M[4] = x;
    M[5] = y;
    float v[4];
    int k = viewbox_of(t, v);
    if (k < 0) return 0;
    if (!k || w <= 0 || h <= 0) return 1;
    int al, sl;
    par_of(t, &al, &sl);
    fit_box(v, al, sl, x, y, w, h, M);
    return 1;
}


/* ------------------------------------------------------------------ groups: opacity, clip paths, masks, filters */

/* the tight box (x, y, w, h) of the shapes in items [i0, i1), definitions skipped, in the
 * space that ctm maps to root space; 0 when there is none */
static int items_bbox(const b1u_svg *s, int i0, int i1, const float ctm[6], float out[4]) {
    float inv[6];
    if (!b1u_mat_inv(ctm, inv)) return 0;
    float bb[4] = {1e30f, 1e30f, -1e30f, -1e30f};
    for (int i = i0; i < i1; i++) {
        const item *it = &s->it[i];
        if (it->kind == IT_SKIP) {
            i = it->idx - 1;
            continue;
        }
        if (it->kind != IT_SHAPE) continue;
        const shape *sh = &s->sh[it->idx];
        cmds_bbox(s->cmd + sh->c0, sh->nc, inv, bb);
    }
    if (bb[0] > bb[2]) return 0;
    out[0] = bb[0];
    out[1] = bb[1];
    out[2] = bb[2] - bb[0];
    out[3] = bb[3] - bb[1];
    return 1;
}

/* the union of what items [i0, i1) can draw (x0, y0, x1, y1, root space) */
static void items_extent(const b1u_svg *s, int i0, int i1, float bb[4]) {
    for (int i = i0; i < i1; i++) {
        const item *it = &s->it[i];
        const float *b;
        if (it->kind == IT_SKIP) {
            i = it->idx - 1;
            continue;
        }
        if (it->kind == IT_SHAPE) b = s->sh[it->idx].bb;
        else if (it->kind == IT_PUSH) {
            b = s->gr[it->idx].bb;
            i = s->gr[it->idx].end;
        } else continue;
        bb[0] = fminf(bb[0], b[0]);
        bb[1] = fminf(bb[1], b[1]);
        bb[2] = fmaxf(bb[2], b[2]);
        bb[3] = fmaxf(bb[3], b[3]);
    }
}

/* a rectangle (x, y, w, h) through m: its bounds (x0, y0, x1, y1) */
static void rect_aabb(const float r[4], const float m[6], float out[4]) {
    out[0] = out[1] = 1e30f;
    out[2] = out[3] = -1e30f;
    for (int k = 0; k < 4; k++) {
        float x, y;
        mat_apply(m, r[0] + (k & 1 ? r[2] : 0), r[1] + (k & 2 ? r[3] : 0), &x, &y);
        out[0] = fminf(out[0], x);
        out[1] = fminf(out[1], y);
        out[2] = fmaxf(out[2], x);
        out[3] = fmaxf(out[3], y);
    }
}

static void rect_meet(float a[4], const float b[4]) {
    a[0] = fmaxf(a[0], b[0]);
    a[1] = fmaxf(a[1], b[1]);
    a[2] = fminf(a[2], b[2]);
    a[3] = fminf(a[3], b[3]);
}

static int attr_is(const xtag *t, const char *name, const char *val) {
    const xattr *a = attr(t, name);
    return a && name_is(a->v, a->vl, val);
}

/* a property from an attribute or from style="" (which wins); 1 when found */
static int prop_of(const xtag *t, const char *name, const char **v, int *vl) {
    int found = 0;
    const xattr *a = attr(t, name);
    if (a) {
        *v = a->v;
        *vl = a->vl;
        found = 1;
    }
    const xattr *sa = attr(t, "style");
    if (sa) {
        const char *p = sa->v, *e = sa->v + sa->vl;
        while (p < e) {
            while (p < e && (is_ws(*p) || *p == ';')) p++;
            const char *n = p;
            while (p < e && *p != ':' && *p != ';') p++;
            if (p >= e || *p != ':') continue;
            const char *ne = p;
            while (ne > n && is_ws(ne[-1])) ne--;
            const char *q = ++p;
            while (p < e && *p != ';') p++;
            const char *qe = p;
            while (q < qe && is_ws(*q)) q++;
            while (qe > q && is_ws(qe[-1])) qe--;
            if (name_is(n, (int)(ne - n), name)) {
                *v = q;
                *vl = (int)(qe - q);
                found = 1;
            }
        }
    }
    return found;
}

/* an element with this id and local name: its start tag, and where its content starts */
static long find_elem(const pctx *X, const char *id, const char *name, xtag *t, const char **content) {
    if (!id[0]) return -1;
    long off = find_id(X, id, (int)strlen(id));
    if (off < 0) return -1;
    int kind;
    *content = xml_next(X->text + off, X->end, t, &kind);
    if (kind != XT_START) return -1;
    const char *ln = t->name;
    int lnl = t->nl;
    local_name(&ln, &lnl);
    return name_is(ln, lnl, name) ? off : -1;
}

static int ref_push(pctx *X, long off) {
    for (int i = 0; i < X->nrefs; i++)
        if (X->refs[i] == off) return 0;
    if (X->nrefs >= 32) return 0;
    X->refs[X->nrefs++] = off;
    return 1;
}

static int fx_input(const char *v, int vl, char names[][32], const int *idx, int nn, int def) {
    if (name_is(v, vl, "SourceGraphic")) return FXI_SOURCE;
    if (name_is(v, vl, "SourceAlpha")) return FXI_ALPHA;
    if (name_is(v, vl, "BackgroundImage") || name_is(v, vl, "BackgroundAlpha") || name_is(v, vl, "FillPaint") || name_is(v, vl, "StrokePaint"))
        return FXI_NONE;
    for (int i = nn - 1; i >= 0; i--)
        if (name_is(v, vl, names[i])) return idx[i];
    return def;
}

static int fx_in_attr(const xtag *t, const char *an, char names[][32], const int *idx, int nn, int def) {
    const xattr *a = attr(t, an);
    if (!a) return def;
    const char *v = a->v;
    int vl = a->vl;
    while (vl && is_ws(*v)) v++, vl--;
    while (vl && is_ws(v[vl - 1])) vl--;
    return fx_input(v, vl, names, idx, nn, def);
}

/* up to n numbers from an attribute; how many were read */
static int attr_nums(const xtag *t, const char *name, float *out, int n) {
    const xattr *a = attr(t, name);
    if (!a) return 0;
    const char *p = a->v, *e = a->v + a->vl;
    int k = 0;
    while (k < n) {
        p = skip_wsc(p, e);
        const char *q = parse_float(p, e, &out[k]);
        if (q == p) break;
        p = q;
        k++;
    }
    return k;
}

static float attr_num(const xtag *t, const char *name, float def) {
    float v;
    return attr_nums(t, name, &v, 1) ? v : def;
}

static int cif_of(const xtag *t, int def) {
    const char *v;
    int vl;
    if (!prop_of(t, "color-interpolation-filters", &v, &vl)) return def;
    if (name_is(v, vl, "sRGB")) return 0;
    if (name_is(v, vl, "linearRGB")) return 1;
    return def;
}

static void fx_func(const xtag *t, b1u_fxfunc *f) {
    const xattr *ty = attr(t, "type");
    f->type = FXF_IDENTITY;
    if (ty) {
        if (name_is(ty->v, ty->vl, "table")) f->type = FXF_TABLE;
        else if (name_is(ty->v, ty->vl, "discrete")) f->type = FXF_DISCRETE;
        else if (name_is(ty->v, ty->vl, "linear")) f->type = FXF_LINEAR;
        else if (name_is(ty->v, ty->vl, "gamma")) f->type = FXF_GAMMA;
    }
    f->nv = attr_nums(t, "tableValues", f->v, FX_MAX_TABLE);
    if ((f->type == FXF_TABLE || f->type == FXF_DISCRETE) && !f->nv) f->type = FXF_IDENTITY;
    f->slope = attr_num(t, "slope", 1);
    f->intercept = attr_num(t, "intercept", 0);
    f->amplitude = attr_num(t, "amplitude", 1);
    f->exponent = attr_num(t, "exponent", 1);
    f->offset = attr_num(t, "offset", 0);
}

static void fx_flood(const xtag *t, float c[4]) {
    const char *v;
    int vl;
    c[0] = c[1] = c[2] = 0;
    c[3] = 1;
    if (prop_of(t, "flood-color", &v, &vl)) {
        float k[4];
        if (parse_color(v, v + vl, k)) memcpy(c, k, sizeof k);
    }
    if (prop_of(t, "flood-opacity", &v, &vl)) c[3] *= parse_opacity(v, v + vl);
}

#define FX_MAX_PRIM 64

/* the filter with this id, read on first use; -1 when there is none */
static int get_filter(pctx *X, const char *id) {
    b1u_svg *s = X->s;
    for (int i = 0; i < s->nfx; i++)
        if (!strcmp(s->fx[i].id, id)) return i;
    xtag t;
    const char *p;
    if (find_elem(X, id, "filter", &t, &p) < 0) return -1;
    if (grow((void **)&s->fx, &s->capfx, s->nfx + 1, sizeof(b1u_fx))) return -1;
    b1u_fx *f = &s->fx[s->nfx];
    memset(f, 0, sizeof *f);
    snprintf(f->id, sizeof f->id, "%s", id);
    f->region_user = attr_is(&t, "filterUnits", "userSpaceOnUse");
    f->prim_obb = attr_is(&t, "primitiveUnits", "objectBoundingBox");
    float rw = f->region_user ? s->vb[2] : 1, rh = f->region_user ? s->vb[3] : 1;
    f->region[0] = attr_len(&t, "x", rw, -0.1f * rw);
    f->region[1] = attr_len(&t, "y", rh, -0.1f * rh);
    f->region[2] = attr_len(&t, "width", rw, 1.2f * rw);
    f->region[3] = attr_len(&t, "height", rh, 1.2f * rh);
    int lin = cif_of(&t, 1);
    f->p = calloc(FX_MAX_PRIM, sizeof(b1u_fxprim));
    if (!f->p) return -1;
    char names[FX_MAX_PRIM][32];
    int nidx[FX_MAX_PRIM], nn = 0;
    float pw = f->prim_obb ? 1 : s->vb[2], ph = f->prim_obb ? 1 : s->vb[3];
    while (!t.selfclose && f->nprim < FX_MAX_PRIM) {
        xtag c;
        int kind;
        p = xml_next(p, X->end, &c, &kind);
        if (kind != XT_START) break;
        const char *ln = c.name;
        int lnl = c.nl;
        local_name(&ln, &lnl);
        b1u_fxprim *q = &f->p[f->nprim];
        memset(q, 0, sizeof *q);
        int i = f->nprim, def = i ? i - 1 : FXI_SOURCE;
        q->in1 = fx_in_attr(&c, "in", names, nidx, nn, def);
        q->in2 = fx_in_attr(&c, "in2", names, nidx, nn, def);
        q->linear = cif_of(&c, lin);
        static const char *sn[4] = {"x", "y", "width", "height"};
        for (int k = 0; k < 4; k++) {
            const xattr *a = attr(&c, sn[k]);
            if (!a) continue;
            int ok;
            float v = parse_length_s(a->v, a->v + a->vl, k & 1 ? ph : pw, &ok);
            if (ok) {
                q->has_sub[k] = 1;
                q->sub[k] = v;
            }
        }
        int known = 1;
        if (name_is(ln, lnl, "feGaussianBlur")) {
            float v[2] = {0, 0};
            int k = attr_nums(&c, "stdDeviation", v, 2);
            q->type = FX_BLUR;
            q->a = fmaxf(v[0], 0);
            q->b = fmaxf(k > 1 ? v[1] : v[0], 0);
        } else if (name_is(ln, lnl, "feOffset")) {
            q->type = FX_OFFSET;
            q->a = attr_num(&c, "dx", 0);
            q->b = attr_num(&c, "dy", 0);
        } else if (name_is(ln, lnl, "feFlood")) {
            q->type = FX_FLOOD;
            fx_flood(&c, q->c);
        } else if (name_is(ln, lnl, "feDropShadow")) {
            float v[2] = {2, 2};
            int k = attr_nums(&c, "stdDeviation", v, 2);
            q->type = FX_DROPSHADOW;
            q->a = fmaxf(v[0], 0);
            q->b = fmaxf(k > 1 ? v[1] : v[0], 0);
            q->dx = attr_num(&c, "dx", 2);
            q->dy = attr_num(&c, "dy", 2);
            fx_flood(&c, q->c);
        } else if (name_is(ln, lnl, "feComposite")) {
            static const char *ops[] = {"over", "in", "out", "atop", "xor", "arithmetic", "lighter"};
            const xattr *o = attr(&c, "operator");
            q->type = FX_COMPOSITE;
            for (int k = 0; o && k < 7; k++)
                if (name_is(o->v, o->vl, ops[k])) q->op = k;
            static const char *kn[4] = {"k1", "k2", "k3", "k4"};
            for (int k = 0; k < 4; k++) q->k[k] = attr_num(&c, kn[k], 0);
        } else if (name_is(ln, lnl, "feBlend")) {
            static const char *modes[] = {"normal",     "multiply", "screen",     "darken",     "lighten", "overlay",
                                          "color-dodge", "color-burn", "hard-light", "soft-light", "difference", "exclusion",
                                          "hue",        "saturation", "color",      "luminosity"};
            const xattr *o = attr(&c, "mode");
            q->type = FX_BLEND;
            for (int k = 0; o && k < 16; k++)
                if (name_is(o->v, o->vl, modes[k])) q->op = k;
        } else if (name_is(ln, lnl, "feColorMatrix")) {
            const xattr *ty = attr(&c, "type");
            q->type = FX_CMATRIX;
            if (ty && name_is(ty->v, ty->vl, "saturate")) {
                q->op = 1;
                q->m[0] = attr_num(&c, "values", 1);
            } else if (ty && name_is(ty->v, ty->vl, "hueRotate")) {
                q->op = 2;
                q->m[0] = attr_num(&c, "values", 0);
            } else if (ty && name_is(ty->v, ty->vl, "luminanceToAlpha")) {
                q->op = 3;
            } else if (attr_nums(&c, "values", q->m, 20) != 20) {
                memset(q->m, 0, sizeof q->m); /* the identity */
                q->m[0] = q->m[6] = q->m[12] = q->m[18] = 1;
            }
        } else if (name_is(ln, lnl, "feMorphology")) {
            float v[2] = {0, 0};
            int k = attr_nums(&c, "radius", v, 2);
            q->type = FX_MORPH;
            q->a = v[0];
            q->b = k > 1 ? v[1] : v[0];
            q->op = attr_is(&c, "operator", "dilate");
        } else if (name_is(ln, lnl, "feTurbulence")) {
            float v[2] = {0, 0};
            int k = attr_nums(&c, "baseFrequency", v, 2);
            q->type = FX_TURB;
            q->a = fmaxf(v[0], 0);
            q->b = fmaxf(k > 1 ? v[1] : v[0], 0);
            q->op = attr_is(&c, "type", "fractalNoise");
            q->op2 = (int)fminf(fmaxf(attr_num(&c, "numOctaves", 1), 0), 24);
            q->k[0] = truncf(fminf(fmaxf(attr_num(&c, "seed", 0), -2e9f), 2e9f));
            q->k[1] = attr_is(&c, "stitchTiles", "stitch");
        } else if (name_is(ln, lnl, "feDisplacementMap")) {
            static const char ch[] = "RGBA";
            q->type = FX_DISP;
            q->a = attr_num(&c, "scale", 0);
            q->op = q->op2 = 3;
            const xattr *xa = attr(&c, "xChannelSelector"), *ya = attr(&c, "yChannelSelector");
            for (int k = 0; k < 4; k++) {
                if (xa && xa->vl == 1 && xa->v[0] == ch[k]) q->op = k;
                if (ya && ya->vl == 1 && ya->v[0] == ch[k]) q->op2 = k;
            }
        } else if (name_is(ln, lnl, "feTile")) {
            q->type = FX_TILE;
        } else if (name_is(ln, lnl, "feMerge") || name_is(ln, lnl, "feComponentTransfer")) {
            int merge = name_is(ln, lnl, "feMerge");
            q->type = merge ? FX_MERGE : FX_COMPONENT;
            const char *cp = c.after;
            while (!c.selfclose) {
                xtag n;
                int nk;
                cp = xml_next(cp, X->end, &n, &nk);
                if (nk != XT_START) break;
                const char *nn2 = n.name;
                int nl2 = n.nl;
                local_name(&nn2, &nl2);
                if (merge && name_is(nn2, nl2, "feMergeNode") && q->nmerge < FX_MAX_MERGE)
                    q->merge[q->nmerge++] = fx_in_attr(&n, "in", names, nidx, nn, def);
                else if (!merge && nl2 == 7 && !strncmp(nn2, "feFunc", 6)) {
                    int k = nn2[6] == 'R' ? 0 : nn2[6] == 'G' ? 1 : nn2[6] == 'B' ? 2 : nn2[6] == 'A' ? 3 : -1;
                    if (k >= 0) fx_func(&n, &q->fn[k]);
                }
                if (!n.selfclose) cp = skip_subtree(n.after, X->end);
            }
            p = c.selfclose ? p : skip_subtree(c.after, X->end);
            goto named;
        } else if (lnl > 2 && !strncmp(ln, "fe", 2)) {
            known = 0;
        } else { /* not a primitive (desc, title, animation) */
            if (!c.selfclose) p = skip_subtree(p, X->end);
            continue;
        }
        if (!known) {
            q->type = FX_PASS;
            f->unsupported++;
            note_skip(s, ln, lnl);
        }
        if (!c.selfclose) p = skip_subtree(p, X->end);
    named:;
        const xattr *res = attr(&c, "result");
        if (res && res->vl > 0 && res->vl < 32 && nn < FX_MAX_PRIM) {
            memcpy(names[nn], res->v, (size_t)res->vl);
            names[nn][res->vl] = 0;
            nidx[nn++] = i;
        }
        f->nprim++;
    }
    return s->nfx++;
}

/* what an element defined elsewhere (a clip path's or mask's content) inherits: the
 * properties of its own ancestors, found by walking the document to its start tag at off.
 * Not their transforms or opacity: those come from where it is used. */
struct istyle {
    long off;
    style st;
};

static void inherited_style(pctx *X, long off, style *out) {
    for (int i = 0; i < X->nisc; i++) /* each element is looked up once: a resource used by many is cheap */
        if (X->isc[i].off == off) {
            *out = X->isc[i].st;
            return;
        }
    style_root(out);
    style *stk = malloc(sizeof(style) * (MAX_DEPTH + 2));
    if (!stk) return;
    style_root(&stk[0]);
    int d = 0, over = 0; /* over: levels deeper than the stack, which repeat its top */
    const char *p = X->text;
    for (;;) {
        xtag t;
        int kind;
        const char *q = xml_next(p, X->end, &t, &kind);
        if (kind == XT_EOF) break;
        if (kind == XT_START) {
            if (t.start - X->text == off) {
                *out = stk[d];
                break;
            }
            if (!t.selfclose) {
                if (d < MAX_DEPTH) {
                    element_style(X, &t, &stk[d], &stk[d + 1]);
                    d++;
                } else
                    over++;
            }
        } else if (over)
            over--;
        else if (d > 0)
            d--;
        p = q;
    }
    free(stk);
    mat_id(out->ctm);
    out->op_parent = out->op_own = 1;
    out->display_none = 0;
    if (!grow((void **)&X->isc, &X->capisc, X->nisc + 1, sizeof(struct istyle))) {
        X->isc[X->nisc].off = off;
        X->isc[X->nisc++].st = *out;
    }
}

static int group_begin(pctx *X, style *st) {
    if (X->in_clip || X->failed) return -1;
    if (!(st->clip_url[0] || st->mask_url[0] || st->filter_url[0] || st->op_own < 1)) return -1;
    b1u_svg *s = X->s;
    if (grow((void **)&s->gr, &s->capgr, s->ngr + 1, sizeof(grp))) {
        X->failed = 1;
        return -1;
    }
    int gi = s->ngr;
    grp *g = &s->gr[gi];
    memset(g, 0, sizeof *g);
    g->opacity = st->op_own;
    g->fx = -1;
    g->unk0 = X->vr_unknown;
    g->sh0 = s->nsh;
    g->c0 = s->ncmd;
    g->pt0 = s->npat;
    g->start = push_item(X, IT_PUSH, gi);
    if (g->start < 0) return -1;
    s->ngr++;
    st->op_own = 1; /* the group applies it */
    return gi;
}

static void group_drop(pctx *X, int gi) {
    b1u_svg *s = X->s;
    grp *g = &s->gr[gi];
    if (s->nit > g->start + 1) X->vr_unknown++; /* drawings Blink still bounds a layer by */
    s->nit = g->start;
    s->nsh = g->sh0;
    s->ncmd = g->c0;
    s->npat = g->pt0; /* tiles whose content was inside */
    s->ngr = gi;
}

/* the bounds Blink gives a group's layer (paint_chunks_to_cc_layer.cc): the union of its
 * drawings' visual rects, each mapped to the layer's space without the clips between them, a
 * nested layer's bounds added whole. Known when B1U knows every rect: not with text, markers,
 * a nested clip path, mask or filter, or a drawing B1U dropped (alpha 0, opacity 0). */
static void group_lb(pctx *X, grp *g, int i0, int i1) {
    const b1u_svg *s = X->s;
    float b[4] = {1e30f, 1e30f, -1e30f, -1e30f};
    g->lb_ok = 0;
    if (g->unk0 != X->vr_unknown) return;
    for (int i = i0; i < i1; i++) {
        const item *it = &s->it[i];
        const float *r;
        if (it->kind == IT_SKIP) { /* definitions, or a clip path's or mask's content */
            i = it->idx - 1;
            continue;
        }
        if (it->kind == IT_POP) continue;
        if (it->kind == IT_PUSH) {
            const grp *h = &s->gr[it->idx];
            if (h->vclip) continue; /* its content counts unclipped */
            if (!h->lb_ok) return;
            r = h->lb;
            i = h->end;
        } else {
            const shape *sh = &s->sh[it->idx];
            if (!sh->vr_ok) return;
            r = sh->vr;
        }
        b[0] = fminf(b[0], r[0]);
        b[1] = fminf(b[1], r[1]);
        b[2] = fmaxf(b[2], r[2]);
        b[3] = fmaxf(b[3], r[3]);
    }
    if (!(b[0] <= b[2] && b[1] <= b[3])) return;
    memcpy(g->lb, b, sizeof b);
    g->lb_ok = 1;
}

/* after the group's content: fold it into its one shape, drop it, or close it and read its
 * clip path and mask */
static void group_end(pctx *X, int gi, const style *st, int depth) {
    b1u_svg *s = X->s;
    if (X->failed) return;
    grp *g = &s->gr[gi];
    int start = g->start;
    float bb[4] = {1e30f, 1e30f, -1e30f, -1e30f}, box[4] = {0, 0, 0, 0}, O[6];
    items_extent(s, start + 1, s->nit, bb);
    int has_box = items_bbox(s, start + 1, s->nit, st->ctm, box) && box[2] > 0 && box[3] > 0;
    O[0] = box[2];
    O[1] = O[2] = 0;
    O[3] = box[3];
    O[4] = box[0];
    O[5] = box[1];
    if (g->opacity <= 0 && (st->filter_url[0] || st->clip_url[0] || st->mask_url[0])) {
        group_drop(X, gi);
        return;
    }
    /* at opacity 0 and no more, Chromium still draws the layer (blending nothing): it bounds
     * the layer around it and keeps that layer from folding */
    int fxi = st->filter_url[0] ? get_filter(X, st->filter_url) : -1;
    g = &s->gr[gi];
    if (fxi >= 0) {
        const b1u_fx *f = &s->fx[fxi];
        if ((!f->region_user || f->prim_obb) && !has_box) { /* no box for its units: not drawn */
            group_drop(X, gi);
            return;
        }
        g->fx = fxi;
        memcpy(g->freg, f->region, sizeof g->freg);
        if (f->region_user) memcpy(g->fm, st->ctm, sizeof g->fm);
        else b1u_mat_mul(O, st->ctm, g->fm);
        if (f->prim_obb) b1u_mat_mul(O, st->ctm, g->ftf);
        else memcpy(g->ftf, st->ctm, sizeof g->ftf);
        if (g->freg[2] <= 0 || g->freg[3] <= 0) {
            group_drop(X, gi);
            return;
        }
        rect_aabb(g->freg, g->fm, bb); /* a filter draws anywhere in its region */
    }
    xtag ct, mt;
    const char *cp = NULL, *mp = NULL;
    long coff = find_elem(X, st->clip_url, "clipPath", &ct, &cp);
    long moff = find_elem(X, st->mask_url, "mask", &mt, &mp);
    if (coff < 0 && moff < 0 && g->fx < 0) {
        if (s->nit == start + 1) { /* nothing inside */
            group_drop(X, gi);
            return;
        }
        /* Chromium folds a layer holding one draw into that draw's paint, when no clip or
         * transform comes between them: the shape is the group's last item, after only the
         * content of its pattern paints (blocks of definitions, never empty; an empty block
         * is a nested viewport's clip found to cut nothing), and it was drawn in the group's
         * own transform */
        int j = start + 1;
        while (j < s->nit && s->it[j].kind == IT_SKIP && s->it[j].idx > j + 1) j = s->it[j].idx;
        int same_tf = 1;
        for (int k = 0; k < 6; k++) same_tf &= X->shape_ctm[k] == st->ctm[k];
        if (j == s->nit - 1 && s->it[j].kind == IT_SHAPE && same_tf) {
            shape *sh = &s->sh[s->it[j].idx];
            /* a paint is a drawing at any alpha, 0 too (Chromium keeps the layer of a fill at
             * alpha 0 under a stroke) */
            int fl = sh->fill.kind != PAINT_NONE, sk = sh->stroke.kind != PAINT_NONE;
            if (!(fl && sk)) { /* one paint: its alpha takes the opacity */
                sh->fill_a *= g->opacity;
                sh->stroke_a *= g->opacity;
                if (!(sh->fill_a > 0) && !(sh->stroke_a > 0)) { /* folded to alpha 0: no ink */
                    sh->bb[0] = sh->bb[1] = 1e30f;
                    sh->bb[2] = sh->bb[3] = -1e30f;
                }
                if (j == start + 1) {
                    s->it[start] = s->it[start + 1];
                    s->nit = start + 1;
                    s->ngr = gi;
                } else { /* the definitions keep their places: the group becomes a no-op */
                    s->it[start].kind = IT_SKIP;
                    s->it[start].idx = start + 1;
                }
                return;
            }
        }
        group_lb(X, g, start + 1, s->nit);
    }
    int end = push_item(X, IT_POP, gi);
    if (end < 0) return;
    s->gr[gi].end = end;
    if (coff >= 0 || moff >= 0) {
        int k = push_item(X, IT_SKIP, 0);
        if (k < 0) return;
        if (coff >= 0 && ref_push(X, coff)) {
            int units_obb = attr_is(&ct, "clipPathUnits", "objectBoundingBox");
            if (units_obb && !has_box) {
                X->nrefs--;
                group_drop(X, gi);
                return;
            }
            style root, cs;
            inherited_style(X, coff, &root);
            element_style(X, &ct, &root, &cs); /* clip-rule, and the clipPath's transform */
            if (units_obb) b1u_mat_mul(cs.ctm, O, cs.ctm);
            b1u_mat_mul(cs.ctm, st->ctm, cs.ctm);
            int c0 = s->nit;
            X->in_clip++;
            if (!ct.selfclose) walk_children(X, cp, &cs, depth + 1);
            X->in_clip--;
            X->nrefs--;
            if (X->failed) return;
            g = &s->gr[gi];
            g->clip0 = c0;
            g->clip1 = s->nit;
            if (g->clip1 == g->clip0) { /* an empty clip path clips everything away */
                group_drop(X, gi);
                return;
            }
            float cb[4] = {1e30f, 1e30f, -1e30f, -1e30f};
            items_extent(s, g->clip0, g->clip1, cb);
            rect_meet(bb, cb);
        }
        if (moff >= 0 && ref_push(X, moff)) {
            int units_user = attr_is(&mt, "maskUnits", "userSpaceOnUse");
            int content_obb = attr_is(&mt, "maskContentUnits", "objectBoundingBox");
            if ((!units_user || content_obb) && !has_box) {
                X->nrefs--;
                group_drop(X, gi);
                return;
            }
            float rw = units_user ? s->vb[2] : 1, rh = units_user ? s->vb[3] : 1, reg[4], rm[6];
            reg[0] = attr_len(&mt, "x", rw, -0.1f * rw);
            reg[1] = attr_len(&mt, "y", rh, -0.1f * rh);
            reg[2] = attr_len(&mt, "width", rw, 1.2f * rw);
            reg[3] = attr_len(&mt, "height", rh, 1.2f * rh);
            if (units_user) memcpy(rm, st->ctm, sizeof rm);
            else b1u_mat_mul(O, st->ctm, rm);
            if (reg[2] <= 0 || reg[3] <= 0) {
                X->nrefs--;
                group_drop(X, gi);
                return;
            }
            style root, ms;
            inherited_style(X, moff, &root);
            element_style(X, &mt, &root, &ms);
            mat_id(ms.ctm);
            ms.op_own = 1;
            if (content_obb) memcpy(ms.ctm, O, sizeof O);
            b1u_mat_mul(ms.ctm, st->ctm, ms.ctm);
            const char *v;
            int vl, alpha = 0, linear = 0;
            if (prop_of(&mt, "mask-type", &v, &vl)) alpha = name_is(v, vl, "alpha");
            if (prop_of(&mt, "color-interpolation", &v, &vl)) linear = name_is(v, vl, "linearRGB");
            int m0 = s->nit;
            if (!mt.selfclose) walk_children(X, mp, &ms, depth + 1);
            X->nrefs--;
            if (X->failed) return;
            g = &s->gr[gi];
            g->has_mask = 1;
            g->mask0 = m0;
            g->mask1 = s->nit;
            g->mask_alpha = alpha;
            g->mask_linear = linear;
            memcpy(g->mreg, reg, sizeof reg);
            memcpy(g->mm, rm, sizeof rm);
            if (g->mask1 == g->mask0) { /* an empty mask hides everything */
                group_drop(X, gi);
                return;
            }
            float mb[4];
            rect_aabb(reg, rm, mb);
            rect_meet(bb, mb);
        }
        s->it[k].idx = s->nit;
    }
    g = &s->gr[gi];
    if (bb[0] >= bb[2] || bb[1] >= bb[3]) {
        if (coff < 0 && moff < 0 && g->fx < 0 && !(bb[0] <= bb[2] && bb[1] <= bb[3])) { /* drawings at alpha 0 alone */
            g->bb[0] = g->bb[1] = 1e30f;
            g->bb[2] = g->bb[3] = -1e30f;
            return;
        }
        group_drop(X, gi);
        return;
    }
    memcpy(g->bb, bb, sizeof bb);
}

/* a rectangle (x, y, w, h, in the space ctm maps to root) as a coverage shape */
static void add_cover_rect(pctx *X, const float r[4], const float ctm[6]) {
    b1u_svg *s = X->s;
    if (grow((void **)&s->cmd, &s->capcmd, s->ncmd + 5, sizeof(pcmd)) || grow((void **)&s->sh, &s->capsh, s->nsh + 1, sizeof(shape))) {
        X->failed = 1;
        return;
    }
    shape sh;
    memset(&sh, 0, sizeof sh);
    sh.fill.kind = PAINT_COLOR;
    sh.fill.c[0] = sh.fill.c[1] = sh.fill.c[2] = sh.fill.c[3] = 1;
    sh.fill_a = 1;
    sh.c0 = s->ncmd;
    sh.nc = 5;
    sh.bb[0] = sh.bb[1] = 1e30f;
    sh.bb[2] = sh.bb[3] = -1e30f;
    static const int ux[4] = {0, 1, 1, 0}, uy[4] = {0, 0, 1, 1};
    for (int k = 0; k < 5; k++) {
        pcmd c;
        memset(&c, 0, sizeof c);
        c.op = k == 4 ? PC_CLOSE : k ? PC_LINE : PC_MOVE;
        if (k < 4) {
            mat_apply(ctm, r[0] + r[2] * (float)ux[k], r[1] + r[3] * (float)uy[k], &c.p[0], &c.p[1]);
            sh.bb[0] = fminf(sh.bb[0], c.p[0]);
            sh.bb[1] = fminf(sh.bb[1], c.p[1]);
            sh.bb[2] = fmaxf(sh.bb[2], c.p[0]);
            sh.bb[3] = fmaxf(sh.bb[3], c.p[1]);
        }
        s->cmd[s->ncmd++] = c;
    }
    s->sh[s->nsh] = sh;
    if (push_item(X, IT_SHAPE, s->nsh) < 0) return;
    s->nsh++;
}

/* a group whose content is clipped to a viewport (overflow: hidden): begin it before the
 * content, end it after with the rectangle (x, y, w, h, in the space ctm maps to root) */
static int vclip_begin(pctx *X) {
    if (X->in_clip || X->failed) return -1;
    b1u_svg *s = X->s;
    if (grow((void **)&s->gr, &s->capgr, s->ngr + 1, sizeof(grp))) {
        X->failed = 1;
        return -1;
    }
    int gi = s->ngr;
    grp *g = &s->gr[gi];
    memset(g, 0, sizeof *g);
    g->opacity = 1;
    g->fx = -1;
    g->vclip = 1;
    g->sh0 = s->nsh;
    g->c0 = s->ncmd;
    g->pt0 = s->npat;
    g->start = push_item(X, IT_PUSH, gi);
    if (g->start < 0) return -1;
    s->ngr++;
    return gi;
}

static void vclip_end(pctx *X, int gi, const float r[4], const float ctm[6]) {
    b1u_svg *s = X->s;
    if (X->failed) return;
    grp *g = &s->gr[gi];
    int start = g->start;
    float bb[4] = {1e30f, 1e30f, -1e30f, -1e30f}, rb[4], in[4];
    items_extent(s, start + 1, s->nit, bb);
    rect_aabb(r, ctm, rb);
    memcpy(in, bb, sizeof in);
    rect_meet(in, rb);
    if (in[0] >= in[2] || in[1] >= in[3]) { /* nothing drawn, or nothing inside */
        group_drop(X, gi);
        return;
    }
    int axis = (ctm[1] == 0 && ctm[2] == 0) || (ctm[0] == 0 && ctm[3] == 0);
    if (axis && bb[0] >= rb[0] && bb[1] >= rb[1] && bb[2] <= rb[2] && bb[3] <= rb[3]) {
        s->it[start].kind = IT_SKIP; /* nothing reaches outside: the group is a no-op */
        s->it[start].idx = start + 1;
        return;
    }
    int end = push_item(X, IT_POP, gi);
    if (end < 0) return;
    s->gr[gi].end = end;
    int k = push_item(X, IT_SKIP, 0);
    if (k < 0) return;
    int c0 = s->nit;
    add_cover_rect(X, r, ctm);
    if (X->failed) return;
    g = &s->gr[gi];
    g->clip0 = c0;
    g->clip1 = s->nit;
    s->it[k].idx = s->nit;
    memcpy(g->bb, in, sizeof in);
}

/* ------------------------------------------------------------------ markers */

/*
 * Markers sit on a path's vertices: one per path command (an arc is one command, however
 * many cubics draw it), marker-start on the first, marker-end on the last, marker-mid on
 * the rest. With orient="auto" a marker turns to the path's direction there: the incoming
 * and outgoing tangents bisected, the outgoing one alone at the start of a subpath and the
 * incoming one alone at the end of an open one. Closing a subpath bisects the closing
 * segment with its first segment, at both of its ends. This follows Blink's marker data.
 */

typedef struct {
    float x, y, ang; /* degrees */
    int type;        /* 0 start, 1 mid, 2 end */
} mvert;

/* the bisector of two directions (degrees). Exactly opposite ones turn left of the
 * incoming direction, as Chromium does: the turn is taken in [-180, 180). */
static float bisect_deg(float in, float out) {
    float d = out - in;
    while (d >= 180.0f) d -= 360.0f;
    while (d < -180.0f) d += 360.0f;
    if (d > 179.999f) d = -180.0f;
    return in + d * 0.5f;
}

static float vec_deg(float dx, float dy) { return atan2f(dy, dx) * (180.0f / SVG_PI); }

/* the tangents of a quadratic (Blink's rule for degenerate ones) */
static void quad_tangents(float x0, float y0, float x1, float y1, float x2, float y2, float t[4]) {
    t[0] = x1 - x0;
    t[1] = y1 - y0;
    t[2] = x2 - x1;
    t[3] = y2 - y1;
    if (t[0] == 0 && t[1] == 0) {
        t[0] = t[2];
        t[1] = t[3];
    } else if (t[2] == 0 && t[3] == 0) {
        t[2] = t[0];
        t[3] = t[1];
    }
}

/* the start and end tangents (t[0..1], t[2..3]) of the cubic from (x0, y0) through p; a
 * control point on its end point falls back to the quadratic through the other one */
static void cubic_tangents(float x0, float y0, const float *p, float t[4]) {
    t[0] = p[0] - x0;
    t[1] = p[1] - y0;
    t[2] = p[4] - p[2];
    t[3] = p[5] - p[3];
    if (t[0] == 0 && t[1] == 0) quad_tangents(p[0], p[1], p[2], p[3], p[4], p[5], t);
    else if (t[2] == 0 && t[3] == 0) quad_tangents(x0, y0, p[0], p[1], p[2], p[3], t);
}

/* the vertices of path c (n commands, inner[] marking an arc's inner pieces) with their
 * directions; returns the count, the array in *out (free it) */
static int marker_verts(const pcmd *c, const unsigned char *inner, int n, mvert **out) {
    *out = NULL;
    mvert *v = NULL;
    int nv = 0, cap = 0;
    float ox = 0, oy = 0, sx = 0, sy = 0; /* the current point and the subpath's start */
    float ix = 0, iy = 0;                 /* the incoming tangent at the last vertex */
    float fx = 0, fy = 0;                 /* the subpath's first outgoing tangent */
    int last = -1, move_at = 0, first_set = 0;
    for (int i = 0; i < n; i++) {
        int op = c[i].op, j = i;
        if (op == PC_CUBIC)
            while (inner[j] && j + 1 < n && c[j + 1].op == PC_CUBIC) j++;
        float px, py, tsx, tsy, tex, tey;
        if (op == PC_CUBIC) {
            float ax = ox, ay = oy; /* the last piece starts where the one before it ends */
            if (j > i) {
                ax = c[j - 1].p[4];
                ay = c[j - 1].p[5];
            }
            float t0[4], t1[4];
            cubic_tangents(ox, oy, c[i].p, t0);
            cubic_tangents(ax, ay, c[j].p, t1);
            tsx = t0[0];
            tsy = t0[1];
            tex = t1[2];
            tey = t1[3];
            px = c[j].p[4];
            py = c[j].p[5];
        } else if (op == PC_CLOSE) {
            px = sx;
            py = sy;
            tsx = tex = sx - ox;
            tsy = tey = sy - oy;
        } else {
            px = c[i].p[0];
            py = c[i].p[1];
            tsx = tex = px - ox;
            tsy = tey = py - oy;
        }
        if (nv > 0) { /* the previous vertex now has its outgoing tangent */
            float a;
            if (last == PC_CLOSE) a = bisect_deg(vec_deg(ix, iy), vec_deg(fx, fy));
            else if (op == PC_MOVE) a = vec_deg(ix, iy);
            else if (last == PC_MOVE) a = vec_deg(tsx, tsy);
            else a = bisect_deg(vec_deg(ix, iy), vec_deg(tsx, tsy));
            v[nv - 1].ang = a;
            if (last == PC_CLOSE) v[move_at].ang = a;
        }
        if (last == PC_MOVE && op != PC_MOVE && !first_set) {
            fx = tsx;
            fy = tsy;
            first_set = 1;
        }
        if (op == PC_MOVE) {
            sx = px;
            sy = py;
            move_at = nv;
            first_set = 0;
        }
        if (grow((void **)&v, &cap, nv + 1, sizeof(mvert))) {
            free(v);
            return 0;
        }
        v[nv].x = px;
        v[nv].y = py;
        v[nv].ang = 0;
        v[nv].type = nv ? 1 : 0;
        nv++;
        ix = tex;
        iy = tey;
        ox = px;
        oy = py;
        last = op;
        i = j;
    }
    if (nv > 0) {
        float a = last == PC_CLOSE ? bisect_deg(vec_deg(ix, iy), vec_deg(fx, fy)) : vec_deg(ix, iy);
        v[nv - 1].ang = a;
        if (last == PC_CLOSE) v[move_at].ang = a;
        v[nv - 1].type = 2;
    }
    *out = v;
    return nv;
}

/* a marker element, read once for all the vertices that use it */
typedef struct {
    long off;
    const char *content;
    style ms;     /* its content's starting style */
    float V[6];   /* viewBox -> marker viewport */
    float ref[2]; /* the reference point, in the viewport */
    float mw, mh;
    int user_units, orient_auto, clip; /* orient_auto: 1 auto, 2 auto-start-reverse */
    float orient;                      /* degrees, when not auto */
} mdef;

/* refX / refY: a number, a length, or (SVG 2) a keyword: left/top, center, right/bottom */
static float marker_ref(const xtag *t, const char *name, float o, float len) {
    const xattr *a = attr(t, name);
    if (!a) return 0;
    if (name_is(a->v, a->vl, "left") || name_is(a->v, a->vl, "top")) return o;
    if (name_is(a->v, a->vl, "center")) return o + len * 0.5f;
    if (name_is(a->v, a->vl, "right") || name_is(a->v, a->vl, "bottom")) return o + len;
    int ok;
    float v = parse_length_s(a->v, a->v + a->vl, len, &ok);
    return ok ? v : 0;
}

/* an angle: a number of degrees, or with deg, rad, grad or turn */
static int parse_angle(const char *p, const char *e, float *out) {
    p = skip_wsc(p, e);
    float v;
    const char *q = parse_float(p, e, &v);
    if (q == p) return 0;
    const char *u = q;
    while (q < e && !is_ws(*q)) q++;
    int ul = (int)(q - u);
    if (ul == 3 && !memcmp(u, "rad", 3)) v *= 180.0f / SVG_PI;
    else if (ul == 4 && !memcmp(u, "grad", 4)) v *= 0.9f;
    else if (ul == 4 && !memcmp(u, "turn", 4)) v *= 360.0f;
    else if (ul && !(ul == 3 && !memcmp(u, "deg", 3))) return 0;
    *out = v;
    return 1;
}

static int marker_def(pctx *X, const char *id, mdef *d) {
    xtag t;
    long off = find_elem(X, id, "marker", &t, &d->content);
    if (off < 0 || t.selfclose) return 0;
    d->off = off;
    float rw = X->s->vb[2], rh = X->s->vb[3];
    d->mw = attr_len(&t, "markerWidth", rw, 3);
    d->mh = attr_len(&t, "markerHeight", rh, 3);
    if (d->mw <= 0 || d->mh <= 0) return 0;
    if (!viewport_tf(&t, 0, 0, d->mw, d->mh, d->V)) return 0;
    float vb[4];
    int hv = viewbox_of(&t, vb) > 0;
    float rx = marker_ref(&t, "refX", hv ? vb[0] : 0, hv ? vb[2] : d->mw), ry = marker_ref(&t, "refY", hv ? vb[1] : 0, hv ? vb[3] : d->mh);
    mat_apply(d->V, rx, ry, &d->ref[0], &d->ref[1]);
    d->user_units = attr_is(&t, "markerUnits", "userSpaceOnUse");
    d->orient_auto = 0;
    d->orient = 0;
    const xattr *o = attr(&t, "orient");
    if (o) {
        if (name_is(o->v, o->vl, "auto")) d->orient_auto = 1;
        else if (name_is(o->v, o->vl, "auto-start-reverse")) d->orient_auto = 2;
        else if (!parse_angle(o->v, o->v + o->vl, &d->orient)) d->orient = 0;
    }
    style root;
    inherited_style(X, off, &root);
    element_style(X, &t, &root, &d->ms); /* the marker's own properties pass to its content */
    mat_id(d->ms.ctm);
    d->ms.op_own = 1;
    d->clip = !d->ms.overflow_vis;
    return 1;
}

/* the markers of a shape whose path (local units) is in X->loc, drawn in vertex order */
static void draw_markers(pctx *X, const style *st, int depth) {
    mvert *v;
    int nv = marker_verts(X->loc, X->lflag, X->nloc, &v);
    if (!nv) return;
    mdef d[3];
    int have[3];
    for (int k = 0; k < 3; k++) have[k] = st->mk[k][0] && marker_def(X, st->mk[k], &d[k]);
    for (int i = 0; i < nv && !X->failed; i++) {
        int k = v[i].type;
        if (!have[k] || X->markers >= 200000) continue;
        const mdef *m = &d[k];
        float sc = m->user_units ? 1 : st->sw;
        if (sc <= 0 || !ref_push(X, m->off)) continue;
        X->markers++;
        X->vr_unknown++; /* Blink adds the marker's bounds to its path's visual rect */
        float a = m->orient_auto ? v[i].ang + (m->orient_auto == 2 && k == 0 ? 180.0f : 0.0f) : m->orient, r = a * (SVG_PI / 180.0f);
        float A[6] = {sc, 0, 0, sc, -m->ref[0] * sc, -m->ref[1] * sc}, R[6] = {cosf(r), sinf(r), -sinf(r), cosf(r), v[i].x, v[i].y}, C[6];
        b1u_mat_mul(A, R, C);
        b1u_mat_mul(C, st->ctm, C); /* marker viewport -> root */
        style cs = m->ms;
        b1u_mat_mul(m->V, C, cs.ctm);
        int vc = m->clip ? vclip_begin(X) : -1;
        X->in_marker++;
        walk_children(X, m->content, &cs, depth + 1);
        X->in_marker--;
        if (vc >= 0) {
            float vr[4] = {0, 0, m->mw, m->mh};
            vclip_end(X, vc, vr, C);
        }
        X->nrefs--;
    }
    free(v);
}

/* the length of path c (n commands), for pathLength */
static float cubic_len(float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3, int depth) {
    float chord = hypotf(x3 - x0, y3 - y0), net = hypotf(x1 - x0, y1 - y0) + hypotf(x2 - x1, y2 - y1) + hypotf(x3 - x2, y3 - y2);
    if (depth >= 12 || net - chord <= 1e-4f * net) return (chord + net) * 0.5f;
    float ax = (x0 + x1) * 0.5f, ay = (y0 + y1) * 0.5f, bx = (x1 + x2) * 0.5f, by = (y1 + y2) * 0.5f, cx = (x2 + x3) * 0.5f, cy = (y2 + y3) * 0.5f;
    float dx = (ax + bx) * 0.5f, dy = (ay + by) * 0.5f, ex = (bx + cx) * 0.5f, ey = (by + cy) * 0.5f, mx = (dx + ex) * 0.5f, my = (dy + ey) * 0.5f;
    return cubic_len(x0, y0, ax, ay, dx, dy, mx, my, depth + 1) + cubic_len(mx, my, ex, ey, cx, cy, x3, y3, depth + 1);
}

static float path_len(const pcmd *c, int n) {
    float L = 0, cx = 0, cy = 0, sx = 0, sy = 0;
    for (int i = 0; i < n; i++) {
        const float *p = c[i].p;
        if (c[i].op == PC_MOVE) {
            cx = sx = p[0];
            cy = sy = p[1];
        } else if (c[i].op == PC_LINE) {
            L += hypotf(p[0] - cx, p[1] - cy);
            cx = p[0];
            cy = p[1];
        } else if (c[i].op == PC_CUBIC) {
            L += cubic_len(cx, cy, p[0], p[1], p[2], p[3], p[4], p[5], 0);
            cx = p[4];
            cy = p[5];
        } else {
            L += hypotf(sx - cx, sy - cy);
            cx = sx;
            cy = sy;
        }
    }
    return L;
}

/* ------------------------------------------------------------------ patterns */

/*
 * A pattern paints a tile, repeated without end. Its attributes come from the first
 * element of its href chain that has them, its content from the first that has child
 * elements (as Blink collects them). The content goes into the display list as a skipped
 * block, drawn in tile space; the renderer rasterizes the tile at the device scale and
 * repeats it.
 */

#define PAT_MAX_WALKS 4096 /* pattern contents walked in one document */

static int has_child_element(const pctx *X, const char *content) {
    xtag t;
    int kind;
    xml_next(content, X->end, &t, &kind);
    return kind == XT_START;
}

/* the paint for url (a pattern) on a shape with local bounding box bb (x0, y0, x1, y1):
 * 0 when url names no pattern or the pattern cannot paint (the fallback colour applies) */
static int pattern_paint(pctx *X, const style *st, const char *url, const float bb[4], paint *out) {
    b1u_svg *s = X->s;
    xtag t, ct, P;
    const char *content, *cp = NULL;
    long off = find_elem(X, url, "pattern", &t, &content), coff = -1, seen[8];
    if (off < 0) return 0;
    static const char *names[] = {"x", "y", "width", "height", "patternUnits", "patternContentUnits", "patternTransform", "viewBox", "preserveAspectRatio"};
    memset(&P, 0, sizeof P);
    int ns = 0;
    for (;;) {
        seen[ns++] = off;
        for (size_t k = 0; k < sizeof names / sizeof names[0]; k++) {
            const xattr *a = attr(&t, names[k]);
            if (a && !attr(&P, names[k])) P.a[P.na++] = *a;
        }
        if (coff < 0 && !t.selfclose && has_child_element(X, content)) {
            coff = off;
            ct = t;
            cp = content;
        }
        const xattr *h = attr(&t, "href");
        if (!h) h = attr(&t, "xlink:href");
        if (ns >= 8 || !h || h->vl < 2 || h->v[0] != '#') break;
        long o2 = find_id(X, h->v + 1, h->vl - 1);
        int kind, dup = 0;
        for (int i = 0; i < ns; i++) dup |= seen[i] == o2;
        if (o2 < 0 || dup) break;
        const char *c2 = xml_next(X->text + o2, X->end, &t, &kind);
        const char *ln = t.name;
        int lnl = t.nl;
        local_name(&ln, &lnl);
        if (kind != XT_START || !name_is(ln, lnl, "pattern")) break; /* only patterns are followed */
        off = o2;
        content = c2;
    }
    if (coff < 0) return 0; /* no content: not a paint */
    int units_obb = !attr_is(&P, "patternUnits", "userSpaceOnUse"), content_obb = attr_is(&P, "patternContentUnits", "objectBoundingBox");
    float vb[4], bw = bb[2] - bb[0], bh = bb[3] - bb[1];
    int hv = viewbox_of(&P, vb);
    if (hv < 0) return 0; /* an empty viewBox disables it */
    if ((units_obb || (content_obb && hv == 0)) && !(bw > 0 && bh > 0)) return 0;
    float rw = units_obb ? 1 : s->vb[2], rh = units_obb ? 1 : s->vb[3];
    float tx = attr_len(&P, "x", rw, 0), ty = attr_len(&P, "y", rh, 0), tw = attr_len(&P, "width", rw, 0), th = attr_len(&P, "height", rh, 0);
    if (units_obb) {
        tx = bb[0] + tx * bw;
        ty = bb[1] + ty * bh;
        tw *= bw;
        th *= bh;
    }
    if (!(tw > 0 && th > 0 && tw < 1e30f && th < 1e30f)) return 0;
    float C[6], PT[6], Tm[6] = {1, 0, 0, 1, tx, ty};
    mat_id(C);
    if (hv > 0) {
        int al, sl;
        par_of(&P, &al, &sl);
        fit_box(vb, al, sl, 0, 0, tw, th, C);
    } else if (content_obb) {
        C[0] = bw;
        C[3] = bh;
    }
    mat_id(PT);
    const xattr *pa = attr(&P, "patternTransform");
    if (pa && !parse_transform(pa->v, pa->v + pa->vl, PT)) mat_id(PT);
    memset(out, 0, sizeof *out);
    b1u_mat_mul(Tm, PT, out->gm);
    b1u_mat_mul(out->gm, st->ctm, out->gm); /* tile space -> root */
    float inv[6];
    if (!b1u_mat_inv(out->gm, inv)) return 1; /* a singular transform: nothing painted */
    int pi = -1;
    for (int i = 0; i < s->npat && pi < 0; i++) {
        const patr *r = &s->pat[i];
        if (r->off == coff && r->tw == tw && r->th == th && !memcmp(r->C, C, sizeof C)) pi = i;
    }
    if (pi < 0) {
        if (X->patterns >= PAT_MAX_WALKS || !ref_push(X, coff)) return 0; /* too many, or inside its own content: the fallback */
        X->patterns++;
        /* the shape being painted keeps its path: its content draws with scratch of its own */
        pcmd *sloc = X->loc;
        unsigned char *sfl = X->lflag;
        int snl = X->nloc, scl = X->caploc, scf = X->caplflag, sai = X->arc_inner, sdep = X->pdepth;
        const float *sbo = X->bbox_over;
        float semb = X->emb;
        int sgeom = X->geom; /* the painted shape's, for its visual rect */
        X->loc = NULL;
        X->lflag = NULL;
        X->nloc = X->caploc = X->caplflag = X->arc_inner = 0;
        X->bbox_over = NULL;
        X->emb = 0;
        int k = push_item(X, IT_SKIP, 0), i0 = s->nit;
        if (k >= 0) {
            style root, cs;
            inherited_style(X, coff, &root);
            element_style(X, &ct, &root, &cs); /* the pattern's own properties pass to its content */
            memcpy(cs.ctm, C, sizeof C);
            cs.op_own = 1;
            cs.display_none = 0;
            walk_children(X, cp, &cs, sdep + 1);
        }
        free(X->loc);
        free(X->lflag);
        X->loc = sloc;
        X->lflag = sfl;
        X->nloc = snl;
        X->caploc = scl;
        X->caplflag = scf;
        X->arc_inner = sai;
        X->pdepth = sdep;
        X->bbox_over = sbo;
        X->emb = semb;
        X->geom = sgeom;
        X->nrefs--;
        if (X->failed || k < 0) return 1;
        s->it[k].idx = s->nit;
        if (s->nit == i0) { /* nothing drawn: a transparent tile */
            s->nit = k;
            return 1;
        }
        if (grow((void **)&s->pat, &s->cappat, s->npat + 1, sizeof(patr))) {
            X->failed = 1;
            return 1;
        }
        pi = s->npat++;
        patr *r = &s->pat[pi];
        r->off = coff;
        memcpy(r->C, C, sizeof C);
        r->tw = tw;
        r->th = th;
        r->i0 = i0;
        r->i1 = s->nit;
    }
    out->kind = PAINT_PAT;
    out->grad = pi;
    out->c[3] = 1;
    return 1;
}

/* one element whose start tag was just read (t), its content starting at p; returns the
 * position after the element */
static const char *walk_element(pctx *X, const xtag *t, const char *p, const style *parent, int depth, const float *extra) {
    const char *ln = t->name;
    int lnl = t->nl;
    local_name(&ln, &lnl);
#define SKIP() (t->selfclose ? p : skip_subtree(p, X->end))
    if (depth > MAX_DEPTH || X->failed) return SKIP();
    X->pdepth = depth;
    /* never drawn in place */
    if (name_is(ln, lnl, "defs") || name_is(ln, lnl, "symbol") || name_is(ln, lnl, "linearGradient") || name_is(ln, lnl, "radialGradient") ||
        name_is(ln, lnl, "style") || name_is(ln, lnl, "title") || name_is(ln, lnl, "desc") || name_is(ln, lnl, "metadata") ||
        name_is(ln, lnl, "script") || name_is(ln, lnl, "marker") || name_is(ln, lnl, "clipPath") || name_is(ln, lnl, "mask") ||
        name_is(ln, lnl, "filter"))
        return SKIP();
    if (name_is(ln, lnl, "pattern")) return SKIP(); /* a paint, never drawn in place */
    if (name_is(ln, lnl, "image") || name_is(ln, lnl, "foreignObject")) {
        note_skip(X->s, ln, lnl);
        return SKIP();
    }
    style st;
    element_style(X, t, parent, &st);
    if (extra) b1u_mat_mul(extra, st.ctm, st.ctm);
    if (st.display_none) return SKIP();
    int is_use = name_is(ln, lnl, "use");
    int is_shape = name_is(ln, lnl, "path") || name_is(ln, lnl, "rect") || name_is(ln, lnl, "circle") || name_is(ln, lnl, "ellipse") ||
                   name_is(ln, lnl, "line") || name_is(ln, lnl, "polyline") || name_is(ln, lnl, "polygon");
    int is_text = name_is(ln, lnl, "text");
    if (X->in_clip && !is_use && !is_shape && !is_text) return SKIP(); /* a clip path holds shapes, text and <use> only */
    if (is_use) { /* x and y translate the <use> itself, after its transform (as browsers do) */
        float T[6];
        mat_id(T);
        T[4] = attr_len(t, "x", X->s->vb[2], 0);
        T[5] = attr_len(t, "y", X->s->vb[3], 0);
        b1u_mat_mul(T, st.ctm, st.ctm);
    }
    int gi = group_begin(X, &st);
    const char *ret = walk_content(X, t, ln, lnl, p, &st, depth, is_use);
    if (gi >= 0) group_end(X, gi, &st, depth);
    return ret;
#undef SKIP
}

/* the element's drawing: children, a <use> reference, or its shape */
static const char *walk_content(pctx *X, const xtag *t, const char *ln, int lnl, const char *p, style *stp, int depth, int is_use) {
#define SKIP() (t->selfclose ? p : skip_subtree(p, X->end))
    style st = *stp;
    if (name_is(ln, lnl, "g") || name_is(ln, lnl, "a") || name_is(ln, lnl, "switch") || name_is(ln, lnl, "svg")) {
        float vr[4], vm[6];
        int vc = -1;
        if (name_is(ln, lnl, "svg") && depth > 0) { /* a nested viewport, clipped unless overflow is visible */
            float rw = X->s->vb[2], rh = X->s->vb[3], M[6];
            vr[0] = attr_len(t, "x", rw, 0);
            vr[1] = attr_len(t, "y", rh, 0);
            vr[2] = attr_len(t, "width", rw, rw);
            vr[3] = attr_len(t, "height", rh, rh);
            if (vr[2] <= 0 || vr[3] <= 0 || !viewport_tf(t, vr[0], vr[1], vr[2], vr[3], M)) return SKIP();
            memcpy(vm, st.ctm, sizeof vm);
            b1u_mat_mul(M, st.ctm, st.ctm);
            if (!st.overflow_vis && !t->selfclose) vc = vclip_begin(X);
        }
        if (t->selfclose) return p;
        const xattr *ida = attr(t, "id");
        int outer = !X->layer && ida && name_is(ln, lnl, "g");
        if (outer) X->layer = ida->v, X->layerl = ida->vl;
        const char *r = walk_children(X, p, &st, depth + 1);
        if (outer) X->layer = NULL;
        if (vc >= 0) vclip_end(X, vc, vr, vm);
        return r;
    }
    if (is_use) {
        const char *h = href_of(t);
        if (h && *h == '#') {
            const xattr *ha = attr(t, "href");
            if (!ha) ha = attr(t, "xlink:href");
            long off = find_id(X, ha->v + 1, ha->vl - 1);
            if (off >= 0 && X->uses < 20000 && X->use_depth < 16) {
                X->uses++;
                X->use_depth++;
                float rw = X->s->vb[2], rh = X->s->vb[3];
                xtag rt;
                int kind;
                const char *rp = xml_next(X->text + off, X->end, &rt, &kind);
                if (kind == XT_START) {
                    const char *rn = rt.name;
                    int rnl = rt.nl;
                    local_name(&rn, &rnl);
                    if (name_is(rn, rnl, "symbol")) { /* a viewport, clipped unless overflow is visible */
                        float M[6], vm[6], vr[4] = {0, 0, attr_len(t, "width", rw, rw), attr_len(t, "height", rh, rh)};
                        style ss;
                        element_style(X, &rt, &st, &ss);
                        if (!rt.selfclose && vr[2] > 0 && vr[3] > 0 && viewport_tf(&rt, 0, 0, vr[2], vr[3], M)) {
                            memcpy(vm, ss.ctm, sizeof vm);
                            b1u_mat_mul(M, ss.ctm, ss.ctm);
                            int vc = ss.overflow_vis ? -1 : vclip_begin(X);
                            walk_children(X, rp, &ss, depth + 1);
                            if (vc >= 0) vclip_end(X, vc, vr, vm);
                        }
                    } else {
                        style us = st; /* the referenced element inherits from <use> */
                        us.op_parent *= us.op_own;
                        us.op_own = 1;
                        us.clip_url[0] = us.mask_url[0] = us.filter_url[0] = 0;
                        float I[6];
                        mat_id(I);
                        walk_element(X, &rt, rp, &us, depth + 1, I);
                    }
                }
                X->use_depth--;
            }
        }
        return SKIP();
    }
    if (name_is(ln, lnl, "text")) return walk_text(X, t, p, &st, depth);
    if (element_geometry(X, t, ln, lnl)) {
        const xattr *pl = attr(t, "pathLength");
        if (pl && st.ndash) { /* the dashes measure the path as if it were pathLength long */
            float L;
            const char *q = skip_wsc(pl->v, pl->v + pl->vl);
            if (parse_float(q, pl->v + pl->vl, &L) != q && L > 0) {
                float k = path_len(X->loc, X->nloc) / L;
                for (int i = 0; i < st.ndash; i++) st.dash[i] *= k;
                st.dash_off *= k;
            }
        }
        const xattr *ida = attr(t, "id");
        X->shape_id = ida ? ida->v : NULL;
        X->shape_idl = ida ? ida->vl : 0;
        int before = X->s->nsh;
        add_shape(X, &st);
        int me = X->s->nsh > before ? X->s->nsh - 1 : -1;
        X->shape_id = NULL;
        if (!X->in_clip && (st.mk[0][0] || st.mk[1][0] || st.mk[2][0]) &&
            (name_is(ln, lnl, "path") || name_is(ln, lnl, "line") || name_is(ln, lnl, "polyline") || name_is(ln, lnl, "polygon")))
            draw_markers(X, &st, depth);
        if (me >= 0 && !X->in_clip && !X->in_marker) add_middle(X, t, &st, me);
        return SKIP();
    }
    /* unknown elements: draw their children as a group would */
    if (t->selfclose) return p;
    return walk_children(X, p, &st, depth + 1);
#undef SKIP
}

static const char *walk_children(pctx *X, const char *p, const style *st, int depth) {
    for (;;) {
        xtag t;
        int kind;
        p = xml_next(p, X->end, &t, &kind);
        if (kind == XT_EOF || kind == XT_END) return p;
        p = walk_element(X, &t, t.after, st, depth, NULL);
        if (X->failed) return X->end;
    }
}

/* ------------------------------------------------------------------ first pass */

static void css_parse(pctx *X, const char *p, const char *e) {
    while (p < e) {
        while (p < e && is_ws(*p)) p++;
        if (p >= e) break;
        if (e - p >= 2 && p[0] == '/' && p[1] == '*') {
            const char *q = find_str(p + 2, e, "*/");
            p = q ? q + 2 : e;
            continue;
        }
        if (*p == '@') { /* an at-rule: skip it with its block */
            int depth = 0;
            while (p < e) {
                if (*p == '{') depth++;
                else if (*p == '}') {
                    if (--depth <= 0) {
                        p++;
                        break;
                    }
                } else if (*p == ';' && depth == 0) {
                    p++;
                    break;
                }
                p++;
            }
            continue;
        }
        const char *sel = p;
        while (p < e && *p != '{') p++;
        if (p >= e) break;
        const char *sele = p++;
        const char *d = p;
        while (p < e && *p != '}') p++;
        const char *de = p;
        if (p < e) p++;
        /* each selector of the group */
        const char *s = sel;
        while (s < sele) {
            while (s < sele && (is_ws(*s) || *s == ',')) s++;
            const char *q = s;
            while (q < sele && *q != ',') q++;
            const char *qe = q;
            while (qe > s && is_ws(qe[-1])) qe--;
            int simple = qe > s && qe - s < 95;
            for (const char *c = s; c < qe; c++)
                if (is_ws(*c) || *c == '>' || *c == '+' || *c == '~' || *c == ':' || *c == '[') simple = 0;
            if (simple && !grow((void **)&X->css, &X->capcss, X->ncss + 1, sizeof(cssrule))) {
                cssrule *r = &X->css[X->ncss];
                memcpy(r->sel, s, (size_t)(qe - s));
                r->sel[qe - s] = 0;
                r->decl = malloc((size_t)(de - d) + 1);
                if (r->decl) {
                    memcpy(r->decl, d, (size_t)(de - d));
                    r->decl[de - d] = 0;
                    X->ncss++;
                }
            }
            s = q;
        }
    }
}

static void grad_attr(grad *g, const xtag *t, const char *name, int idx) {
    const xattr *a = attr(t, name);
    if (!a) return;
    float v;
    const char *p = skip_wsc(a->v, a->v + a->vl), *q = parse_float(p, a->v + a->vl, &v);
    if (q == p) return;
    g->has[idx] = 1;
    g->pct[idx] = q < a->v + a->vl && *q == '%';
    g->v[idx] = v;
}

/* stop-color and stop-opacity from "a: b; c: d" */
static void stop_decls(const char *p, const char *e, float c[4], float *op) {
    while (p < e) {
        while (p < e && (is_ws(*p) || *p == ';')) p++;
        const char *n = p;
        while (p < e && *p != ':' && *p != ';') p++;
        if (p >= e || *p != ':') continue;
        const char *ne = p++;
        while (ne > n && is_ws(ne[-1])) ne--;
        const char *v = p;
        while (p < e && *p != ';') p++;
        if (name_is(n, (int)(ne - n), "stop-color")) parse_color(v, p, c);
        else if (name_is(n, (int)(ne - n), "stop-opacity")) *op = parse_opacity(v, p);
    }
}

static void first_pass(pctx *X) {
    b1u_svg *s = X->s;
    const char *p = X->text;
    int cur_grad = -1, grad_depth = 0, depth = 0;
    while (p < X->end) {
        xtag t;
        int kind;
        const char *tag_at = p;
        p = xml_next(p, X->end, &t, &kind);
        (void)tag_at;
        if (kind == XT_EOF) break;
        if (kind == XT_END) {
            depth--;
            if (cur_grad >= 0 && depth < grad_depth) cur_grad = -1;
            continue;
        }
        const char *ln = t.name;
        int lnl = t.nl;
        local_name(&ln, &lnl);
        const xattr *ida = attr(&t, "id");
        if (ida && ida->vl > 0 && ida->vl < 64 && !grow((void **)&X->ids, &X->capids, X->nids + 1, sizeof(idref))) {
            memcpy(X->ids[X->nids].id, ida->v, (size_t)ida->vl);
            X->ids[X->nids].id[ida->vl] = 0;
            X->ids[X->nids].off = (long)(t.start - X->text);
            X->nids++;
        }
        if (name_is(ln, lnl, "style") && !t.selfclose) {
            const char *a = p, *b;
            while (a < X->end && is_ws(*a)) a++;
            if (X->end - a >= 9 && !memcmp(a, "<![CDATA[", 9)) { /* CDATA markers are not CSS */
                a += 9;
                b = find_str(a, X->end, "]]>");
            } else {
                b = find_str(a, X->end, "</");
            }
            css_parse(X, a, b ? b : X->end);
            p = skip_subtree(p, X->end);
            continue;
        }
        if (name_is(ln, lnl, "linearGradient") || name_is(ln, lnl, "radialGradient")) {
            if (!grow((void **)&s->g, &s->capg, s->ng + 1, sizeof(grad))) {
                grad *g = &s->g[s->ng];
                memset(g, 0, sizeof *g);
                g->radial = name_is(ln, lnl, "radialGradient");
                if (ida) attr_str(ida, g->id, sizeof g->id);
                const char *h = href_of(&t);
                if (h && *h == '#') {
                    const xattr *ha = attr(&t, "href");
                    if (!ha) ha = attr(&t, "xlink:href");
                    int n = ha->vl - 1 < 63 ? ha->vl - 1 : 63;
                    memcpy(g->href, ha->v + 1, (size_t)n);
                    g->href[n] = 0;
                }
                const xattr *u = attr(&t, "gradientUnits");
                if (u) {
                    g->has_units = 1;
                    g->units_user = u->vl == 14 && !memcmp(u->v, "userSpaceOnUse", 14);
                }
                const xattr *sp = attr(&t, "spreadMethod");
                if (sp) {
                    g->has_spread = 1;
                    g->spread = sp->vl == 7 && !memcmp(sp->v, "reflect", 7) ? 1 : sp->vl == 6 && !memcmp(sp->v, "repeat", 6) ? 2 : 0;
                }
                const xattr *tf = attr(&t, "gradientTransform");
                if (tf && parse_transform(tf->v, tf->v + tf->vl, g->tf)) g->has_tf = 1;
                static const char *an[GA_N] = {"x1", "y1", "x2", "y2", "cx", "cy", "r", "fx", "fy"};
                for (int i = 0; i < GA_N; i++) grad_attr(g, &t, an[i], i);
                cur_grad = s->ng++;
                grad_depth = depth + 1;
            }
            if (!t.selfclose) depth++;
            else cur_grad = -1;
            continue;
        }
        if (name_is(ln, lnl, "stop") && cur_grad >= 0) {
            grad *g = &s->g[cur_grad];
            if (g->nstop < MAX_STOPS) {
                gstop *st = &g->stops[g->nstop];
                const xattr *o = attr(&t, "offset");
                float off = 0;
                if (o) {
                    const char *q = skip_wsc(o->v, o->v + o->vl), *r = parse_float(q, o->v + o->vl, &off);
                    if (r < o->v + o->vl && *r == '%') off /= 100.0f;
                }
                st->off = clamp01(off);
                if (g->nstop && st->off < g->stops[g->nstop - 1].off) st->off = g->stops[g->nstop - 1].off;
                float c[4] = {0, 0, 0, 1}, op = 1;
                const xattr *sc = attr(&t, "stop-color"), *so = attr(&t, "stop-opacity"), *sa = attr(&t, "style");
                if (sc) parse_color(sc->v, sc->v + sc->vl, c);
                if (so) op = parse_opacity(so->v, so->v + so->vl);
                for (int r = 0; r < X->ncss; r++) /* stop properties from CSS, then style="" */
                    if (sel_match(X->css[r].sel, &t, "stop", 4)) stop_decls(X->css[r].decl, X->css[r].decl + strlen(X->css[r].decl), c, &op);
                if (sa) stop_decls(sa->v, sa->v + sa->vl, c, &op);
                c[3] *= op;
                memcpy(st->c, c, sizeof c);
                g->nstop++;
            }
        }
        if (!t.selfclose) depth++;
    }
    /* href chains: stops and unset attributes come from the referenced gradient */
    for (int pass = 0; pass < 8; pass++)
        for (int i = 0; i < s->ng; i++) {
            grad *g = &s->g[i];
            if (!g->href[0]) continue;
            int j = find_grad(s, g->href);
            if (j < 0 || j == i) continue;
            const grad *r = &s->g[j];
            if (!g->nstop && r->nstop) {
                g->nstop = r->nstop;
                memcpy(g->stops, r->stops, sizeof g->stops);
            }
            if (!g->has_units && r->has_units) {
                g->has_units = 1;
                g->units_user = r->units_user;
            }
            if (!g->has_spread && r->has_spread) {
                g->has_spread = 1;
                g->spread = r->spread;
            }
            if (!g->has_tf && r->has_tf) {
                g->has_tf = 1;
                memcpy(g->tf, r->tf, sizeof g->tf);
            }
            for (int k = 0; k < GA_N; k++)
                if (!g->has[k] && r->has[k]) {
                    g->has[k] = 1;
                    g->v[k] = r->v[k];
                    g->pct[k] = r->pct[k];
                }
        }
    /* defaults and percentages */
    for (int i = 0; i < s->ng; i++) {
        grad *g = &s->g[i];
        static const float def[GA_N] = {0, 0, 1, 0, 0.5f, 0.5f, 0.5f, -1, -1};
        for (int k = 0; k < GA_N; k++) {
            if (!g->has[k]) {
                if (k == GA_FX) g->v[k] = g->v[GA_CX];
                else if (k == GA_FY) g->v[k] = g->v[GA_CY];
                else g->v[k] = def[k] * (g->units_user ? (k == GA_X1 || k == GA_X2 || k == GA_CX ? s->vb[2] : k == GA_R ? sqrtf((s->vb[2] * s->vb[2] + s->vb[3] * s->vb[3]) * 0.5f) : s->vb[3]) : 1.0f);
            } else if (g->pct[k]) {
                float ref = 1;
                if (g->units_user) ref = (k == GA_X1 || k == GA_X2 || k == GA_CX || k == GA_FX) ? s->vb[2] : k == GA_R ? sqrtf((s->vb[2] * s->vb[2] + s->vb[3] * s->vb[3]) * 0.5f) : s->vb[3];
                g->v[k] = g->v[k] / 100.0f * ref;
            }
        }
        if (!g->has[GA_FX]) g->v[GA_FX] = g->v[GA_CX];
        if (!g->has[GA_FY]) g->v[GA_FY] = g->v[GA_CY];
    }
}

/* ------------------------------------------------------------------ parse entry points */

b1u_svg *b1u_svg_parse(const char *text, size_t n, char *err, size_t errn) {
    if (err && errn) err[0] = 0;
    if (!text) {
        if (err) snprintf(err, errn, "svg: no text");
        return NULL;
    }
    b1u_svg *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    pctx X;
    memset(&X, 0, sizeof X);
    X.s = s;
    X.text = text;
    X.end = text + n;
    X.err = err;
    X.errn = errn;
    /* the root */
    const char *p = text;
    xtag t;
    int kind;
    for (;;) {
        p = xml_next(p, X.end, &t, &kind);
        if (kind != XT_START) {
            if (err) snprintf(err, errn, "svg: no <svg> element");
            free(s);
            return NULL;
        }
        const char *ln = t.name;
        int lnl = t.nl;
        local_name(&ln, &lnl);
        if (name_is(ln, lnl, "svg")) break;
        if (!t.selfclose) { /* a wrapper element: look inside it */
            continue;
        }
    }
    const char *body = p;
    float w = 0, h = 0;
    int okw = 0, okh = 0;
    const xattr *wa = attr(&t, "width"), *ha = attr(&t, "height"), *va = attr(&t, "viewBox");
    if (wa && !(wa->vl && wa->v[wa->vl - 1] == '%')) w = parse_length_s(wa->v, wa->v + wa->vl, 0, &okw);
    if (ha && !(ha->vl && ha->v[ha->vl - 1] == '%')) h = parse_length_s(ha->v, ha->v + ha->vl, 0, &okh);
    int okv = 0;
    if (va) {
        const char *q = va->v, *e = va->v + va->vl;
        okv = 1;
        for (int i = 0; i < 4 && okv; i++) {
            q = skip_wsc(q, e);
            const char *r = parse_float(q, e, &s->vb[i]);
            if (r == q) okv = 0;
            q = r;
        }
        if (s->vb[2] <= 0 || s->vb[3] <= 0) okv = 0;
    }
    if (!okv) {
        s->vb[0] = s->vb[1] = 0;
        s->vb[2] = okw && w > 0 ? w : 300;
        s->vb[3] = okh && h > 0 ? h : 150;
    }
    s->width = okw && w > 0 ? w : s->vb[2];
    s->height = okh && h > 0 ? h : s->vb[3];
    s->par_al = 5;
    s->par_sl = 0;
    if (okv) par_of(&t, &s->par_al, &s->par_sl);
    first_pass(&X);
    style root;
    style_root(&root);
    walk_element(&X, &t, body, &root, 0, NULL);
    for (int i = 0; i < X.ncss; i++) free(X.css[i].decl);
    free(X.css);
    free(X.ids);
    free(X.loc);
    free(X.lflag);
    free(X.isc);
    if (X.failed) {
        if (err) snprintf(err, errn, "svg: out of memory");
        b1u_svg_free(s);
        return NULL;
    }
    return s;
}

b1u_svg *b1u_svg_load(const char *path, char *err, size_t errn) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (err) snprintf(err, errn, "svg: cannot open %s", path);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) {
        fclose(f);
        if (err) snprintf(err, errn, "svg: cannot read %s", path);
        return NULL;
    }
    char *buf = malloc((size_t)n + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[got] = 0;
    b1u_svg *s = b1u_svg_parse(buf, got, err, errn);
    free(buf);
    return s;
}

void b1u_svg_free(b1u_svg *s) {
    if (!s) return;
    free(s->cmd);
    free(s->sh);
    free(s->g);
    free(s->it);
    free(s->gr);
    for (int i = 0; i < s->nfx; i++) free(s->fx[i].p);
    free(s->fx);
    free(s->pat);
    free(s->idpool);
    for (int i = 0; i < s->nmid; i++) free(s->mid[i].cmd), free(s->mid[i].w);
    free(s->mid);
    free(s);
}

void b1u_svg_stats(const b1u_svg *s, b1u_svg_info *info) {
    memset(info, 0, sizeof *info);
    if (!s) return;
    info->shapes = s->nsh;
    info->commands = s->ncmd;
    info->gradients = s->ng;
    info->skipped = s->skipped;
    memcpy(info->skipped_names, s->skipped_names, sizeof info->skipped_names);
    memcpy(info->viewbox, s->vb, sizeof info->viewbox);
    info->width = s->width;
    info->height = s->height;
}

/* a paint as one colour: a gradient's mean over its stops, a pattern mid grey */
static int paint_mean(const b1u_svg *s, const paint *p, float a, float out[4]) {
    out[0] = out[1] = out[2] = out[3] = 0;
    if (p->kind == PAINT_NONE) return 0;
    int kind = 1;
    if (p->kind == PAINT_COLOR) memcpy(out, p->c, 4 * sizeof(float));
    else {
        kind = 2;
        const grad *g = p->kind == PAINT_GRAD && p->grad >= 0 && p->grad < s->ng ? &s->g[p->grad] : NULL;
        if (!g || g->nstop < 1) out[0] = out[1] = out[2] = 0.5f, out[3] = 1;
        else {
            /* the colour averaged over offsets 0..1: the first stop's before it, the last's after */
            double acc[4] = {0, 0, 0, 0}, prev = 0;
            for (int k = 0; k < 4; k++) acc[k] += g->stops[0].c[k] * (double)fmaxf(g->stops[0].off, 0);
            prev = fmaxf(g->stops[0].off, 0);
            for (int i = 1; i < g->nstop; i++) {
                double o = fminf(fmaxf(g->stops[i].off, (float)prev), 1), w = o - prev;
                for (int k = 0; k < 4; k++) acc[k] += (g->stops[i - 1].c[k] + g->stops[i].c[k]) * 0.5 * w;
                prev = o;
            }
            for (int k = 0; k < 4; k++) acc[k] += g->stops[g->nstop - 1].c[k] * (1 - prev);
            for (int k = 0; k < 4; k++) out[k] = (float)acc[k];
        }
    }
    out[3] *= a;
    return kind;
}

/* a fill that is a linear gradient, padded past its ends, as data: its line in root space (moved so
 * that the bands across it lie where they are drawn, where a transform skews it) and its stops */
static int linear_fill(const b1u_svg *s, const paint *p, float a, b1u_svg_shape *o) {
    const grad *g = p->kind == PAINT_GRAD && p->grad >= 0 && p->grad < s->ng ? &s->g[p->grad] : NULL;
    if (!g || g->radial || g->spread || g->nstop < 2) return 0;
    const float *v = g->v, *m = p->gm;
    float dx = v[GA_X2] - v[GA_X1], dy = v[GA_Y2] - v[GA_Y1];
    float x1 = m[0] * v[GA_X1] + m[2] * v[GA_Y1] + m[4], y1 = m[1] * v[GA_X1] + m[3] * v[GA_Y1] + m[5];
    float ax = m[0] * dx + m[2] * dy, ay = m[1] * dx + m[3] * dy, bx = m[2] * dx - m[0] * dy, by = m[3] * dx - m[1] * dy; /* along it, and along a band */
    float b2 = bx * bx + by * by, k = b2 > 0 ? (ax * bx + ay * by) / b2 : 0;
    ax -= k * bx, ay -= k * by;
    if (!(ax * ax + ay * ay > 1e-12f)) return 0;
    o->stop = malloc(sizeof *o->stop * (size_t)g->nstop);
    if (!o->stop) return -1;
    o->grad[0] = x1, o->grad[1] = y1, o->grad[2] = x1 + ax, o->grad[3] = y1 + ay;
    for (int i = 0; i < g->nstop; i++) {
        o->stop[i][0] = g->stops[i].off;
        for (int c = 0; c < 4; c++) o->stop[i][1 + c] = g->stops[i].c[c];
        o->stop[i][4] *= a;
    }
    o->nstop = g->nstop;
    return 0;
}

b1u_svg_shape *b1u_svg_shapes(const b1u_svg *s, int *n) {
    *n = 0;
    if (!s || !s->nsh) return NULL;
    b1u_svg_shape *out = calloc((size_t)s->nsh, sizeof *out);
    if (!out) return NULL;
    float opst[64];
    int dep = 0, k = 0;
    opst[0] = 1;
    for (int i = 0; i < s->nit; i++) {
        const item *it = &s->it[i];
        if (it->kind == IT_SKIP) {
            i = it->idx - 1;
            continue;
        }
        if (it->kind == IT_PUSH) {
            float o = s->gr[it->idx].opacity;
            if (dep + 1 < 64) {
                opst[dep + 1] = opst[dep] * o;
                dep++;
            }
            continue;
        }
        if (it->kind == IT_POP) {
            if (dep > 0) dep--;
            continue;
        }
        const shape *sh = &s->sh[it->idx];
        b1u_svg_shape *o = &out[k];
        o->fill = paint_mean(s, &sh->fill, sh->fill_a * opst[dep], o->fill_rgba);
        o->stroke = paint_mean(s, &sh->stroke, sh->stroke_a * opst[dep], o->stroke_rgba);
        if (!o->fill && !o->stroke) continue;
        o->cmd = malloc(sizeof(b1u_path_cmd) * (size_t)(sh->nc ? sh->nc : 1));
        if (!o->cmd) {
            b1u_svg_shapes_free(out, k);
            return NULL;
        }
        for (int c = 0; c < sh->nc; c++) {
            const pcmd *pc = &s->cmd[sh->c0 + c];
            o->cmd[c].op = pc->op; /* PC_* and B1U_PATH_* agree */
            memcpy(o->cmd[c].p, pc->p, sizeof pc->p);
        }
        o->ncmd = sh->nc;
        o->stroke_width = sh->stroke.kind != PAINT_NONE ? sh->sw : 0;
        o->cap = sh->cap;
        o->join = sh->join;
        o->evenodd = sh->evenodd;
        if (sh->id1) snprintf(o->id, sizeof o->id, "%s", s->idpool + sh->id1 - 1);
        if (sh->layer1) snprintf(o->layer, sizeof o->layer, "%s", s->idpool + sh->layer1 - 1);
        k++;
        if (o->fill == 2 && linear_fill(s, &sh->fill, sh->fill_a * opst[dep], o)) {
            b1u_svg_shapes_free(out, k);
            return NULL;
        }
        if (!sh->mid1) continue;
        const middle *m = &s->mid[sh->mid1 - 1];
        o->mid = malloc(sizeof(b1u_path_cmd) * (size_t)m->nc), o->width = malloc(sizeof(float) * (size_t)m->nw);
        if (!o->mid || !o->width) {
            b1u_svg_shapes_free(out, k);
            return NULL;
        }
        for (int c = 0; c < m->nc; c++) o->mid[c].op = m->cmd[c].op, memcpy(o->mid[c].p, m->cmd[c].p, sizeof m->cmd[c].p);
        memcpy(o->width, m->w, sizeof(float) * (size_t)m->nw);
        o->nmid = m->nc, o->nwidth = m->nw;
    }
    *n = k;
    if (!k) {
        free(out);
        return NULL;
    }
    return out;
}

void b1u_svg_shapes_free(b1u_svg_shape *sh, int n) {
    if (!sh) return;
    for (int i = 0; i < n; i++) free(sh[i].cmd), free(sh[i].mid), free(sh[i].width), free(sh[i].stop);
    free(sh);
}

void b1u_svg_fit(const b1u_svg *s, int w, int h, int slice, float m[6]) {
    mat_id(m);
    if (!s || w <= 0 || h <= 0) return;
    int al = s->par_al, sl = s->par_sl || slice;
    if (slice && !al) al = 5; /* filling was asked for: keep the proportions */
    fit_box(s->vb, al, sl, 0, 0, (float)w, (float)h, m);
}

/* ------------------------------------------------------------------ geometry for drawing */

typedef struct {
    float *xy; /* x, y pairs */
    int n, cap;
    int *start; /* contour starts; closed flags */
    unsigned char *closed;
    int nc, capc;
} poly;

static int poly_pt(poly *P, float x, float y) {
    if (grow((void **)&P->xy, &P->cap, 2 * (P->n + 1), sizeof(float))) return -1;
    P->xy[2 * P->n] = x;
    P->xy[2 * P->n + 1] = y;
    P->n++;
    return 0;
}

static int poly_begin(poly *P) {
    int need = P->nc + 1;
    int cap = P->capc;
    if (grow((void **)&P->start, &P->capc, need, sizeof(int))) return -1;
    if (P->capc != cap || !P->closed) {
        unsigned char *c = realloc(P->closed, (size_t)P->capc);
        if (!c) return -1;
        P->closed = c;
    }
    P->start[P->nc] = P->n;
    P->closed[P->nc] = 0;
    P->nc++;
    return 0;
}

static void flatten_cubic(poly *P, float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3) {
    float ddx = fmaxf(fabsf(x0 - 2 * x1 + x2), fabsf(x1 - 2 * x2 + x3));
    float ddy = fmaxf(fabsf(y0 - 2 * y1 + y2), fabsf(y1 - 2 * y2 + y3));
    float dd = sqrtf(ddx * ddx + ddy * ddy);
    int n = (int)ceilf(sqrtf(0.75f * dd / FLAT_TOL));
    if (n < 1) n = 1;
    if (n > 256) n = 256;
    for (int i = 1; i <= n; i++) {
        float t = (float)i / (float)n, u = 1 - t;
        float a = u * u * u, b = 3 * u * u * t, c = 3 * u * t * t, d = t * t * t;
        poly_pt(P, a * x0 + b * x1 + c * x2 + d * x3, a * y0 + b * y1 + c * y2 + d * y3);
    }
}

/* a shape's commands through matrix m, flattened into contours */
static void flatten_shape(const b1u_svg *s, const shape *sh, const float m[6], poly *P) {
    P->n = P->nc = 0;
    float cx = 0, cy = 0;
    int have = 0;
    for (int i = 0; i < sh->nc; i++) {
        const pcmd *c = &s->cmd[sh->c0 + i];
        switch (c->op) {
        case PC_MOVE: {
            float x, y;
            mat_apply(m, c->p[0], c->p[1], &x, &y);
            poly_begin(P);
            poly_pt(P, x, y);
            cx = x;
            cy = y;
            have = 1;
            break;
        }
        case PC_LINE: {
            float x, y;
            mat_apply(m, c->p[0], c->p[1], &x, &y);
            if (!have) {
                poly_begin(P);
                poly_pt(P, cx, cy);
                have = 1;
            }
            poly_pt(P, x, y);
            cx = x;
            cy = y;
            break;
        }
        case PC_CUBIC: {
            float x1, y1, x2, y2, x3, y3;
            mat_apply(m, c->p[0], c->p[1], &x1, &y1);
            mat_apply(m, c->p[2], c->p[3], &x2, &y2);
            mat_apply(m, c->p[4], c->p[5], &x3, &y3);
            if (!have) {
                poly_begin(P);
                poly_pt(P, cx, cy);
                have = 1;
            }
            flatten_cubic(P, cx, cy, x1, y1, x2, y2, x3, y3);
            cx = x3;
            cy = y3;
            break;
        }
        case PC_CLOSE:
            if (P->nc) {
                P->closed[P->nc - 1] = 1;
                int st = P->start[P->nc - 1];
                cx = P->xy[2 * st];
                cy = P->xy[2 * st + 1];
            }
            have = 0;
            break;
        }
    }
}

/* ------------------------------------------------------------------ rasterizer */

typedef struct {
    float x0, y0, x1, y1, dxdy;
    int dir;
} edge;

typedef struct {
    float x;
    int d;
} cross;

typedef struct {
    edge *E;
    int ne, cap;
    float *acc, *run, *cov; /* per row, width + 2 */
    cross *xs;
    int nx, capx;
    int *act;
    int nact, capact;
    poly fillp, strokep, dashp;
    int xa, xb, ya, yb; /* the rectangle drawn: columns [xa, xb), rows [ya, yb) */
    int capw;           /* the row arrays hold capw + 2 */
    int cw, chh;        /* the canvas size */
    int tw, th;         /* Chromium's raster tiles: each a device of its own (raster_tile_size) */
    struct tcache *tc;  /* pattern tiles, shared by the bands of one render */
    aaa_path ap;        /* a path for Skia's filler (aaa.c) */
    int no_aaa;         /* B1U_SVG_AAA=0: fill with the area rasterizer alone */
    int fxd;            /* drawing a filter's input: its layer's clip is wide open (tile_span) */
    int lbon, lb[4];    /* drawing into an 8-bit layer with bounds: [lb0, lb2) x [lb1, lb3) on the canvas */
} rctx;

/* a pattern's tile rasterized at one scale: premultiplied 8-bit RGBA, as Skia keeps it */
typedef struct ptile {
    int pi, bw, bh;
    float ex, ey; /* pixels per tile unit */
    uint8_t *px;  /* NULL when it could not be drawn */
    int ready;
    struct ptile *next;
} ptile;

#define TILE_CACHE_BYTES ((size_t)256 << 20)

typedef struct tcache {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    ptile *head;
    size_t bytes;
} tcache;

/* how far beyond the canvas a filter reads (a bound on its buffers) */
#define FX_OUTSIDE 256

/* where drawing goes: the canvas (8-bit RGB, or RGBA with straight alpha), an offscreen
 * buffer of premultiplied float RGBA whose top left pixel is (x0, y0), or (p8) a layer of
 * premultiplied 8-bit RGBA over that rectangle, as Skia keeps a saveLayer */
typedef struct {
    uint8_t *u8;
    int ch, W;
    float *f;
    int x0, y0, x1, y1;
    uint8_t *p8;
} target;

static uint8_t *target_p8(const target *T, int x, int y) { return T->p8 + ((size_t)(y - T->y0) * (size_t)(T->x1 - T->x0) + (size_t)(x - T->x0)) * 4; }

static void edge_add(rctx *R, float x0, float y0, float x1, float y1) {
    if (y0 == y1) return;
    if (grow((void **)&R->E, &R->cap, R->ne + 1, sizeof(edge))) return;
    edge *e = &R->E[R->ne++];
    if (y0 < y1) {
        e->x0 = x0;
        e->y0 = y0;
        e->x1 = x1;
        e->y1 = y1;
        e->dir = 1;
    } else {
        e->x0 = x1;
        e->y0 = y1;
        e->x1 = x0;
        e->y1 = y0;
        e->dir = -1;
    }
    e->dxdy = (e->x1 - e->x0) / (e->y1 - e->y0);
}

static void edges_from_poly(rctx *R, const poly *P) {
    for (int c = 0; c < P->nc; c++) {
        int a = P->start[c], b = c + 1 < P->nc ? P->start[c + 1] : P->n;
        if (b - a < 2) continue;
        for (int i = a; i < b; i++) {
            int j = i + 1 < b ? i + 1 : a;
            edge_add(R, P->xy[2 * i], P->xy[2 * i + 1], P->xy[2 * j], P->xy[2 * j + 1]);
        }
    }
}

static int cmp_edge_y(const void *a, const void *b) {
    const edge *x = a, *y = b;
    if (x->y0 < y->y0) return -1;
    if (x->y0 > y->y0) return 1;
    if (x->x0 < y->x0) return -1;
    if (x->x0 > y->x0) return 1;
    return 0;
}

static int cmp_cross(const void *a, const void *b) {
    const cross *x = a, *y = b;
    if (x->x != y->x) return x->x < y->x ? -1 : 1;
    return x->d - y->d;
}

static void sort_cross(cross *c, int n) {
    if (n > 24) {
        qsort(c, (size_t)n, sizeof(cross), cmp_cross);
        return;
    }
    for (int i = 1; i < n; i++) {
        cross v = c[i];
        int j = i - 1;
        while (j >= 0 && cmp_cross(&c[j], &v) > 0) {
            c[j + 1] = c[j];
            j--;
        }
        c[j + 1] = v;
    }
}

typedef struct {
    const b1u_svg *s;
    const paint *pt;
    float amul;
    float inv[6]; /* canvas -> gradient space, or (a pattern) tile pixels */
    const target *T;
    const ptile *tile;
    int hair_a; /* a hairline's alpha in Skia's 8 bits, plus 1 (0 when not drawing a hairline) */
} painter;

static float spread_t(float t, int sp) {
    if (sp == 1) {
        t = fmodf(t, 2.0f);
        if (t < 0) t += 2;
        return t > 1 ? 2 - t : t;
    }
    if (sp == 2) {
        t = t - floorf(t);
        return t;
    }
    return clamp01(t);
}

static void grad_color(const grad *g, float t, float c[4]) {
    t = spread_t(t, g->spread);
    if (t <= g->stops[0].off) {
        memcpy(c, g->stops[0].c, 4 * sizeof(float));
        return;
    }
    for (int i = 1; i < g->nstop; i++) {
        if (t <= g->stops[i].off) {
            float a = g->stops[i - 1].off, b = g->stops[i].off, f = b > a ? (t - a) / (b - a) : 1;
            for (int k = 0; k < 4; k++) c[k] = g->stops[i - 1].c[k] + (g->stops[i].c[k] - g->stops[i - 1].c[k]) * f;
            return;
        }
    }
    memcpy(c, g->stops[g->nstop - 1].c, 4 * sizeof(float));
}

/* a repeated tile, sampled bilinearly between pixel centres (as Skia's bitmap shader does) */
static void tile_at(const ptile *t, float u, float v, float c[4]) {
    u -= 0.5f;
    v -= 0.5f;
    u -= floorf(u / (float)t->bw) * (float)t->bw;
    v -= floorf(v / (float)t->bh) * (float)t->bh;
    if (!(u >= 0 && u < (float)t->bw)) u = 0; /* rounding at the wrap, or no number */
    if (!(v >= 0 && v < (float)t->bh)) v = 0;
    float fu = floorf(u), fv = floorf(v), ax = u - fu, ay = v - fv;
    int x0 = (int)fu, y0 = (int)fv;
    if (x0 >= t->bw) x0 = t->bw - 1;
    if (y0 >= t->bh) y0 = t->bh - 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    int x1 = x0 + 1 < t->bw ? x0 + 1 : 0, y1 = y0 + 1 < t->bh ? y0 + 1 : 0;
    const uint8_t *a = t->px + ((size_t)y0 * (size_t)t->bw + (size_t)x0) * 4, *b = t->px + ((size_t)y0 * (size_t)t->bw + (size_t)x1) * 4;
    const uint8_t *d = t->px + ((size_t)y1 * (size_t)t->bw + (size_t)x0) * 4, *e = t->px + ((size_t)y1 * (size_t)t->bw + (size_t)x1) * 4;
    float pm[4];
    for (int k = 0; k < 4; k++) {
        float top = (float)a[k] + ((float)b[k] - (float)a[k]) * ax, bot = (float)d[k] + ((float)e[k] - (float)d[k]) * ax;
        pm[k] = (top + (bot - top) * ay) * (1.0f / 255.0f);
    }
    c[3] = pm[3];
    for (int k = 0; k < 3; k++) c[k] = pm[3] > 0 ? fminf(pm[k] / pm[3], 1.0f) : 0;
}

static void paint_at(const painter *Pn, float x, float y, float c[4]) {
    const paint *p = Pn->pt;
    if (p->kind == PAINT_COLOR) {
        memcpy(c, p->c, 4 * sizeof(float));
        return;
    }
    if (p->kind == PAINT_PAT) {
        float u, v;
        mat_apply(Pn->inv, x, y, &u, &v);
        tile_at(Pn->tile, u, v, c);
        return;
    }
    const grad *g = &Pn->s->g[p->grad];
    float u, v;
    mat_apply(Pn->inv, x, y, &u, &v);
    float t;
    if (!g->radial) {
        float dx = g->v[GA_X2] - g->v[GA_X1], dy = g->v[GA_Y2] - g->v[GA_Y1], l2 = dx * dx + dy * dy;
        t = l2 > 0 ? ((u - g->v[GA_X1]) * dx + (v - g->v[GA_Y1]) * dy) / l2 : 0;
    } else {
        float cx = g->v[GA_CX], cy = g->v[GA_CY], r = g->v[GA_R], fx = g->v[GA_FX], fy = g->v[GA_FY];
        if (r <= 0) {
            memcpy(c, g->stops[g->nstop - 1].c, 4 * sizeof(float));
            return;
        }
        float fdx = fx - cx, fdy = fy - cy, fl = sqrtf(fdx * fdx + fdy * fdy);
        if (fl > r * 0.999f) { /* the focus kept inside the circle */
            fx = cx + fdx / fl * r * 0.999f;
            fy = cy + fdy / fl * r * 0.999f;
        }
        float dx = u - fx, dy = v - fy, ex = fx - cx, ey = fy - cy;
        float A = dx * dx + dy * dy, B = 2 * (dx * ex + dy * ey), Cc = ex * ex + ey * ey - r * r;
        if (A <= 0) t = 0;
        else {
            float disc = B * B - 4 * A * Cc;
            float sroot = (-B + sqrtf(fmaxf(disc, 0.0f))) / (2 * A);
            t = sroot > 0 ? 1.0f / sroot : 0;
        }
    }
    grad_color(g, t, c);
}

/* cov[i] is the coverage of pixel x0 + i */
static void composite_row(const painter *Pn, int y, int x0, int x1, const float *cov) {
    const target *T = Pn->T;
    for (int x = x0; x < x1; x++) {
        float k = cov[x - x0];
        if (k <= 0) continue;
        if (k > 1) k = 1;
        float c[4];
        paint_at(Pn, (float)x + 0.5f, (float)y + 0.5f, c);
        float a = k * c[3] * Pn->amul;
        if (a <= 0) continue;
        if (T->f) {
            float *d = T->f + ((size_t)(y - T->y0) * (size_t)(T->x1 - T->x0) + (size_t)(x - T->x0)) * 4;
            for (int i = 0; i < 3; i++) d[i] = c[i] * a + d[i] * (1 - a);
            d[3] = a + d[3] * (1 - a);
            continue;
        }
        if (T->p8) { /* premultiplied: source over in float, stored rounded */
            uint8_t *d = target_p8(T, x, y);
            for (int i = 0; i < 4; i++) {
                float v = (float)d[i] + ((i < 3 ? c[i] : 1.0f) * 255.0f - (float)d[i]) * a;
                d[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : (int)(v + 0.5f));
            }
            continue;
        }
        uint8_t *d = T->u8 + ((size_t)y * (size_t)T->W + (size_t)x) * (size_t)T->ch;
        if (T->ch == 3) {
            for (int i = 0; i < 3; i++) {
                float v = (float)d[i] + (c[i] * 255.0f - (float)d[i]) * a;
                d[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : (int)(v + 0.5f));
            }
        } else {
            float da = (float)d[3] / 255.0f, oa = a + da * (1 - a);
            for (int i = 0; i < 3; i++) {
                float v = oa > 0 ? (c[i] * 255.0f * a + (float)d[i] * da * (1 - a)) / oa : 0;
                d[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : (int)(v + 0.5f));
            }
            float va = oa * 255.0f;
            d[3] = (uint8_t)(va > 255 ? 255 : (int)(va + 0.5f));
        }
    }
}

/* the row arrays are indexed from column R->xa */
static void add_span(rctx *R, float xa, float xb, float wgt, int bx0, int bx1) {
    if (xa < (float)bx0) xa = (float)bx0;
    if (xb > (float)bx1) xb = (float)bx1;
    if (xb <= xa) return;
    int ia = (int)floorf(xa), ib = (int)floorf(xb), o = R->xa;
    if (ia == ib) {
        R->acc[ia - o] += (xb - xa) * wgt;
        return;
    }
    R->acc[ia - o] += ((float)(ia + 1) - xa) * wgt;
    R->run[ia + 1 - o] += wgt;
    R->run[ib - o] -= wgt;
    if (ib < bx1) R->acc[ib - o] += (xb - (float)ib) * wgt;
}

/* fill the edges in R with the rule, compositing with the painter */
static void fill_edges(rctx *R, int evenodd, const painter *Pn) {
    if (!R->ne) return;
    float minx = 1e30f, maxx = -1e30f, miny = 1e30f, maxy = -1e30f;
    for (int i = 0; i < R->ne; i++) {
        const edge *e = &R->E[i];
        minx = fminf(minx, fminf(e->x0, e->x1));
        maxx = fmaxf(maxx, fmaxf(e->x0, e->x1));
        miny = fminf(miny, e->y0);
        maxy = fmaxf(maxy, e->y1);
    }
    int y0 = (int)floorf(miny), y1 = (int)ceilf(maxy);
    if (y0 < R->ya) y0 = R->ya;
    if (y1 > R->yb) y1 = R->yb;
    int bx0 = (int)floorf(minx), bx1 = (int)ceilf(maxx);
    if (bx0 < R->xa) bx0 = R->xa;
    if (bx1 > R->xb) bx1 = R->xb;
    if (y0 >= y1 || bx0 >= bx1) return;
    qsort(R->E, (size_t)R->ne, sizeof(edge), cmp_edge_y);
    int next = 0;
    R->nact = 0;
    const float wgt = 1.0f / SUBS;
    for (int y = y0; y < y1; y++) {
        /* active edges for this row */
        float ry1 = (float)(y + 1);
        while (next < R->ne && R->E[next].y0 < ry1) {
            if (R->E[next].y1 > (float)y && !grow((void **)&R->act, &R->capact, R->nact + 1, sizeof(int))) R->act[R->nact++] = next;
            next++;
        }
        int k = 0;
        for (int i = 0; i < R->nact; i++)
            if (R->E[R->act[i]].y1 > (float)y) R->act[k++] = R->act[i];
        R->nact = k;
        if (!R->nact) continue;
        memset(R->acc + (bx0 - R->xa), 0, sizeof(float) * (size_t)(bx1 - bx0 + 1));
        memset(R->run + (bx0 - R->xa), 0, sizeof(float) * (size_t)(bx1 - bx0 + 1));
        int touched = 0;
        for (int sidx = 0; sidx < SUBS; sidx++) {
            float sy = (float)y + ((float)sidx + 0.5f) / (float)SUBS;
            R->nx = 0;
            for (int i = 0; i < R->nact; i++) {
                const edge *e = &R->E[R->act[i]];
                if (sy < e->y0 || sy >= e->y1) continue;
                if (grow((void **)&R->xs, &R->capx, R->nx + 1, sizeof(cross))) return;
                R->xs[R->nx].x = e->x0 + (sy - e->y0) * e->dxdy;
                R->xs[R->nx].d = e->dir;
                R->nx++;
            }
            if (R->nx < 2) continue;
            sort_cross(R->xs, R->nx);
            int wind = 0;
            for (int i = 0; i < R->nx; i++) {
                if (i > 0) {
                    int in = evenodd ? (wind & 1) : wind != 0;
                    if (in) {
                        add_span(R, R->xs[i - 1].x, R->xs[i].x, wgt, bx0, bx1);
                        touched = 1;
                    }
                }
                wind += R->xs[i].d;
            }
        }
        if (!touched) continue;
        float r = 0;
        for (int x = bx0; x < bx1; x++) {
            r += R->run[x - R->xa];
            R->cov[x - bx0] = R->acc[x - R->xa] + r;
        }
        composite_row(Pn, y, bx0, bx1, R->cov);
    }
}

/* ------------------------------------------------------------------ strokes */

static void poly_oriented(poly *P, const float *xy, int n) {
    /* a positive (counter-clockwise in y-up terms) contour, so the union is nonzero */
    float a = 0;
    for (int i = 0; i < n; i++) {
        int j = (i + 1) % n;
        a += xy[2 * i] * xy[2 * j + 1] - xy[2 * j] * xy[2 * i + 1];
    }
    poly_begin(P);
    if (a >= 0)
        for (int i = 0; i < n; i++) poly_pt(P, xy[2 * i], xy[2 * i + 1]);
    else
        for (int i = n - 1; i >= 0; i--) poly_pt(P, xy[2 * i], xy[2 * i + 1]);
    P->closed[P->nc - 1] = 1;
}

static void stroke_disc(poly *P, float cx, float cy, float r) {
    int n = (int)ceilf(2 * SVG_PI * r / 1.0f);
    if (n < 8) n = 8;
    if (n > 128) n = 128;
    float xy[256];
    for (int i = 0; i < n; i++) {
        float a = 2 * SVG_PI * (float)i / (float)n;
        xy[2 * i] = cx + r * cosf(a);
        xy[2 * i + 1] = cy + r * sinf(a);
    }
    poly_oriented(P, xy, n);
}

/* the stroke outline of one polyline (pts, n points; closed or open) into P */
static void stroke_polyline(poly *P, const float *pts, int n, int closed, float hw, int join, int cap, float miter) {
    if (n < 2) return; /* a lone moveto draws nothing */
    /* drop repeated points */
    int m = 0;
    float *q = malloc(sizeof(float) * 2 * (size_t)(n + 1));
    if (!q) return;
    for (int i = 0; i < n; i++) {
        if (m && fabsf(pts[2 * i] - q[2 * (m - 1)]) < 1e-6f && fabsf(pts[2 * i + 1] - q[2 * (m - 1) + 1]) < 1e-6f) continue;
        q[2 * m] = pts[2 * i];
        q[2 * m + 1] = pts[2 * i + 1];
        m++;
    }
    if (closed && m > 1 && fabsf(q[0] - q[2 * (m - 1)]) < 1e-6f && fabsf(q[1] - q[2 * (m - 1) + 1]) < 1e-6f) m--;
    if (m == 1) { /* a dot: only round and square caps show it */
        if (cap == CAP_ROUND) stroke_disc(P, q[0], q[1], hw);
        else if (cap == CAP_SQUARE) {
            float xy[8] = {q[0] - hw, q[1] - hw, q[0] + hw, q[1] - hw, q[0] + hw, q[1] + hw, q[0] - hw, q[1] + hw};
            poly_oriented(P, xy, 4);
        }
        free(q);
        return;
    }
    if (m < 2) {
        free(q);
        return;
    }
    int nseg = closed ? m : m - 1;
    for (int i = 0; i < nseg; i++) {
        int j = (i + 1) % m;
        float ax = q[2 * i], ay = q[2 * i + 1], bx = q[2 * j], by = q[2 * j + 1];
        float dx = bx - ax, dy = by - ay, l = sqrtf(dx * dx + dy * dy);
        if (l <= 0) continue;
        dx /= l;
        dy /= l;
        float nx = -dy * hw, ny = dx * hw;
        if (!closed && cap == CAP_SQUARE) {
            if (i == 0) {
                ax -= dx * hw;
                ay -= dy * hw;
            }
            if (i == nseg - 1) {
                bx += dx * hw;
                by += dy * hw;
            }
        }
        float xy[8] = {ax + nx, ay + ny, bx + nx, by + ny, bx - nx, by - ny, ax - nx, ay - ny};
        poly_oriented(P, xy, 4);
    }
    /* joins */
    for (int i = closed ? 0 : 1; i < (closed ? m : m - 1); i++) {
        int a = (i - 1 + m) % m, b = (i + 1) % m;
        float px = q[2 * i], py = q[2 * i + 1];
        float d1x = px - q[2 * a], d1y = py - q[2 * a + 1], d2x = q[2 * b] - px, d2y = q[2 * b + 1] - py;
        float l1 = sqrtf(d1x * d1x + d1y * d1y), l2 = sqrtf(d2x * d2x + d2y * d2y);
        if (l1 <= 0 || l2 <= 0) continue;
        d1x /= l1;
        d1y /= l1;
        d2x /= l2;
        d2y /= l2;
        float cr = d1x * d2y - d1y * d2x;
        if (fabsf(cr) < 1e-6f && d1x * d2x + d1y * d2y > 0) continue; /* straight on */
        if (join == JOIN_ROUND) {
            stroke_disc(P, px, py, hw);
            continue;
        }
        float sgn = cr > 0 ? -1.0f : 1.0f;
        float o1x = sgn * -d1y * hw, o1y = sgn * d1x * hw, o2x = sgn * -d2y * hw, o2y = sgn * d2x * hw;
        float mx = o1x + o2x, my = o1y + o2y, ml = sqrtf(mx * mx + my * my);
        int use_miter = 0;
        float tipx = 0, tipy = 0;
        if (join == JOIN_MITER && ml > 1e-6f) {
            float cosh = (mx * o1x + my * o1y) / (ml * hw); /* cos of half the angle between the offsets */
            if (cosh > 1e-4f) {
                float len = hw / cosh;
                if (len / hw <= miter) {
                    use_miter = 1;
                    tipx = px + mx / ml * len;
                    tipy = py + my / ml * len;
                }
            }
        }
        if (use_miter) {
            float xy[8] = {px, py, px + o1x, py + o1y, tipx, tipy, px + o2x, py + o2y};
            poly_oriented(P, xy, 4);
        } else {
            float xy[6] = {px, py, px + o1x, py + o1y, px + o2x, py + o2y};
            poly_oriented(P, xy, 3);
        }
    }
    if (!closed && cap == CAP_ROUND) {
        stroke_disc(P, q[0], q[1], hw);
        stroke_disc(P, q[2 * (m - 1)], q[2 * (m - 1) + 1], hw);
    }
    free(q);
}

/* split the contours of P into dashes (lengths in px) into D; open pieces */
static void dash_poly(const poly *P, const float *dash, int nd, float off, poly *D) {
    D->n = D->nc = 0;
    float total = 0;
    for (int i = 0; i < nd; i++) total += dash[i];
    if (total <= 0) return;
    for (int c = 0; c < P->nc; c++) {
        int a = P->start[c], b = c + 1 < P->nc ? P->start[c + 1] : P->n;
        int cnt = b - a;
        if (cnt < 2) continue;
        int segs = P->closed[c] ? cnt : cnt - 1;
        float ph = fmodf(off, total);
        if (ph < 0) ph += total;
        int di = 0;
        while (ph >= dash[di]) {
            ph -= dash[di];
            di = (di + 1) % nd;
        }
        float left = dash[di] - ph;
        int on = !(di & 1);
        int first = -1; /* the dash that starts at the contour's start */
        if (on) {
            first = D->nc;
            poly_begin(D);
            poly_pt(D, P->xy[2 * a], P->xy[2 * a + 1]);
        }
        for (int i = 0; i < segs; i++) {
            int p0 = a + i, p1 = a + (i + 1) % cnt;
            float x0 = P->xy[2 * p0], y0 = P->xy[2 * p0 + 1], x1 = P->xy[2 * p1], y1 = P->xy[2 * p1 + 1];
            float dx = x1 - x0, dy = y1 - y0, L = sqrtf(dx * dx + dy * dy), pos = 0;
            while (L - pos > left) {
                pos += left;
                float t = pos / L;
                float x = x0 + dx * t, y = y0 + dy * t;
                if (on) poly_pt(D, x, y);
                on = !on;
                di = (di + 1) % nd;
                left = dash[di];
                if (on) {
                    poly_begin(D);
                    poly_pt(D, x, y);
                }
            }
            left -= L - pos;
            if (on) poly_pt(D, x1, y1);
        }
        /* a closed contour that is on at both ends: the last dash runs on into the first */
        if (P->closed[c] && on && first >= 0 && first < D->nc - 1) {
            int fa = D->start[first], fb = D->start[first + 1];
            for (int k = fa + 1; k < fb; k++) poly_pt(D, D->xy[2 * k], D->xy[2 * k + 1]);
            D->closed[first] = 2; /* drawn as part of the last */
        }
    }
}

/* ------------------------------------------------------------------ render */

/* the row arrays for drawing columns [xa, xb) */
static int rctx_cols(rctx *R, int xa, int xb) {
    int w = xb - xa;
    if (w > R->capw) {
        float *a = realloc(R->acc, sizeof(float) * ((size_t)w + 2)), *b = a ? realloc(R->run, sizeof(float) * ((size_t)w + 2)) : NULL;
        if (a) R->acc = a;
        if (b) R->run = b;
        float *c = b ? realloc(R->cov, sizeof(float) * ((size_t)w + 2)) : NULL;
        if (c) R->cov = c;
        if (!a || !b || !c) return -1;
        R->capw = w;
    }
    R->xa = xa;
    R->xb = xb;
    return 0;
}

/* synthetic bold: the fill's outline stroked with miter joins, its pieces winding the way the
 * fill does so that the nonzero union is the grown glyph */
static void embolden_edges(rctx *R, float hw) {
    const poly *P = &R->fillp;
    float a = 0;
    R->strokep.n = R->strokep.nc = 0;
    for (int c = 0; c < P->nc; c++) {
        int s0 = P->start[c], e0 = c + 1 < P->nc ? P->start[c + 1] : P->n;
        for (int i = s0; i < e0; i++) {
            int j = i + 1 < e0 ? i + 1 : s0;
            a += P->xy[2 * i] * P->xy[2 * j + 1] - P->xy[2 * j] * P->xy[2 * i + 1];
        }
        stroke_polyline(&R->strokep, P->xy + 2 * s0, e0 - s0, 1, hw, JOIN_MITER, CAP_BUTT, 4);
    }
    const poly *Q = &R->strokep;
    for (int c = 0; c < Q->nc; c++) {
        int s0 = Q->start[c], e0 = c + 1 < Q->nc ? Q->start[c + 1] : Q->n;
        if (e0 - s0 < 2) continue;
        for (int i = s0; i < e0; i++) {
            int j = i + 1 < e0 ? i + 1 : s0;
            if (a < 0) edge_add(R, Q->xy[2 * j], Q->xy[2 * j + 1], Q->xy[2 * i], Q->xy[2 * i + 1]);
            else edge_add(R, Q->xy[2 * i], Q->xy[2 * i + 1], Q->xy[2 * j], Q->xy[2 * j + 1]);
        }
    }
}

static float *render_offscreen(rctx *R, const b1u_svg *s, int i0, int i1, const int r[4], const float m[6]);

/* Skia's quick vector length (up to 12% over) */
static float fast_len(float x, float y) {
    x = fabsf(x);
    y = fabsf(y);
    return x > y ? x + 0.5f * y : y + 0.5f * x;
}

/* ---- hairlines as Chromium's Skia draws them on the CPU (SkScan_Antihair, SkScan_Hairline):
 * the path in device space cut into lines, curves by Skia's own subdivision; each line
 * walked along its major axis a pixel at a time in 26.6 and 16.16 fixed point, covering the
 * two pixels across the minor axis that straddle it in proportion to its distance from their
 * centres, the pixels at its ends scaled by how much of them it spans; each line blended on
 * its own (where lines meet, a pixel is blended twice). Open ends are moved out by the cap
 * (square 1/2, round pi/8 of a pixel); there are no joins. */

typedef struct {
    rctx *R;
    const painter *Pn;
    int ox, oy;             /* the raster tile's corner on the page */
    int wxa, wxb, wya, wyb; /* the page pixels the tile shows, met with the band */
    const int *clip;        /* the tile's device clip (left top right bottom), or none (hair_path) */
    int cl[4];
    float inset[4], outset[4]; /* the clip in and out by a pixel, for curves (hairquad, haircubic) */
} hctx;

enum { HV_DONE = 0, HV_MOVE, HV_LINE, HV_CURVE, HV_CLOSE };

static int64_t sar64(int64_t v, int s) { return v >= 0 ? v >> s : ~(~v >> s); }

static int solid_u8(const painter *Pn);
static void solid_blit(const painter *Pn, int y, int x, int n, const uint8_t *a, int kind);

/* one pixel of a hairline at (x, y) in the tile's device, carried by the blitter call `kind`
 * (see solid_blit); dropped outside rect clip rc when one is given (SkRectClipBlitter) */
static void hair_px(const hctx *H, int64_t x, int64_t y, int a, int kind, const int *rc) {
    if (a <= 0 || (rc && (x < rc[0] || x >= rc[2] || y < rc[1] || y >= rc[3]))) return;
    x += H->ox;
    y += H->oy;
    if (x < H->wxa || x >= H->wxb || y < H->wya || y >= H->wyb) return;
    if (solid_u8(H->Pn)) {
        uint8_t v = (uint8_t)a;
        solid_blit(H->Pn, (int)y, (int)x, 1, &v, kind);
        return;
    }
    float c = (float)a / 255.0f;
    composite_row(H->Pn, (int)y, (int)x, (int)x + 1, &c);
}

/* do_anti_hairline: a line between points in 26.6 fixed point. With a clip (SkScan_Antihair's
 * integer clip, a rect in the tile's device), the walk starts and stops at its edges; a line
 * that then still reaches across it is drawn through Skia's SkRectClipBlitter, which has no
 * blitAntiH2 or blitAntiV2 of its own, so each pair goes through as two runs. */
static void hair_fixed(const hctx *H, int64_t x0, int64_t y0, int64_t x1, int64_t y1, const int *clip) {
    if (llabs(x1 - x0) > 511 * 64 || llabs(y1 - y0) > 511 * 64) {
        int64_t hx = sar64(x0, 1) + sar64(x1, 1), hy = sar64(y0, 1) + sar64(y1, 1);
        hair_fixed(H, x0, y0, hx, hy, clip);
        hair_fixed(H, hx, hy, x1, y1, clip);
        return;
    }
    int horiz = llabs(x1 - x0) > llabs(y1 - y0);
    int64_t a0 = horiz ? x0 : y0, b0 = horiz ? y0 : x0, a1 = horiz ? x1 : y1, b1 = horiz ? y1 : x1;
    if (a0 > a1) {
        int64_t t = a0;
        a0 = a1;
        a1 = t;
        t = b0;
        b0 = b1;
        b1 = t;
    }
    if (a0 == a1) return; /* a point */
    int64_t istart = sar64(a0, 6), istop = sar64(a1 + 63, 6), f = b0 * 1024, slope = 0;
    if (b1 != b0) {
        slope = (b1 - b0) * 65536 / (a1 - a0);
        f += sar64(slope * (32 - (a0 & 63)) + 32, 6); /* to the centre of the first pixel */
    }
    /* a flat line is blitted in runs (Skia's HLine and VLine hair blitters: blitAntiH, blitV),
     * any other in pairs across it (Horish and Vertish: blitAntiV2, blitAntiH2) */
    int kind = b1 == b0 ? AAA_RUN : AAA_PAIR;
    int s0, s1; /* the end pixels' share, in 64ths */
    if (istop - istart == 1) {
        s0 = (int)(a1 - a0);
        s1 = 0;
    } else {
        s0 = (int)(64 - (a0 & 63));
        s1 = (int)(a1 & 63);
    }
    if (clip) {
        int64_t lo = horiz ? clip[0] : clip[1], hi = horiz ? clip[2] : clip[3], clo = horiz ? clip[1] : clip[0], chi = horiz ? clip[3] : clip[2];
        if (istart >= hi || istop <= lo) return;
        if (istart < lo) {
            f += slope * (lo - istart);
            istart = lo;
            s0 = 64;
            if (istop - istart == 1) { /* partial_pixel_coverage */
                s0 = (int)(((a1 - 1) & 63) + 1);
                s1 = 0;
            }
        }
        if (istop > hi) {
            istop = hi;
            s1 = 0;
        }
        if (istart == istop) return;
        /* the pixels across the line, out by one more: within the clip, no clip blitter */
        int64_t top, bottom, far = f + (istop - istart - 1) * slope;
        if (slope >= 0) {
            top = sar64(f - 32768, 16);
            bottom = sar64(far + 32768 + 65535, 16);
        } else {
            bottom = sar64(f + 32768 + 65535, 16);
            top = sar64(far - 32768, 16);
        }
        top -= 1;
        bottom += 1;
        if (top >= chi || bottom <= clo) return;
        if (clo <= top && chi >= bottom) clip = NULL;
        else kind = AAA_RUN;
    }
    /* only the pixels this tile shows of this band (the walk is in exact integer steps, so
     * skipping is exact) */
    int64_t lo = (int64_t)(horiz ? H->wxa - H->ox : H->wya - H->oy) - 1, hi = (int64_t)(horiz ? H->wxb - H->ox : H->wyb - H->oy) + 1;
    for (int64_t i = istart > lo ? istart : lo; i < istop && i < hi; i++) {
        int64_t fp = f + (i - istart) * slope + 32768, c = sar64(fp, 16);
        int a = (int)(sar64(fp, 8) & 0xFF), mod = i == istart ? s0 : i == istop - 1 && s1 > 0 ? s1 : 64;
        int alo = ((255 - a) * mod) >> 6, ahi = (a * mod) >> 6;
        if (horiz) {
            hair_px(H, i, c - 1, alo, kind, clip);
            hair_px(H, i, c, ahi, kind, clip);
        } else {
            hair_px(H, c - 1, i, alo, kind, clip);
            hair_px(H, c, i, ahi, kind, clip);
        }
    }
}

/* one line in the tile's device (SkScan::AntiHairLineRgn): cut to +-32767, and with the tile's
 * clip to the clip out by a pixel (SkLineClipper::IntersectLine), then to 26.6 by truncation; a
 * line whose pixels, out by one, are not all inside the clip keeps the clip they meet */
static void hair_line(const hctx *H, float x0, float y0, float x1, float y1) {
    if (!(isfinite(x0) && isfinite(y0) && isfinite(x1) && isfinite(y1))) return;
    /* nothing is drawn two pixels beyond the line's bounds */
    if (fmaxf(x0, x1) < (float)(H->wxa - H->ox) - 2 || fminf(x0, x1) > (float)(H->wxb - H->ox) + 2 || fmaxf(y0, y1) < (float)(H->wya - H->oy) - 2 ||
        fminf(y0, y1) > (float)(H->wyb - H->oy) + 2)
        return;
    static const float fixed_bounds[4] = {-32767, -32767, 32767, 32767};
    float p[4] = {x0, y0, x1, y1};
    if (!aaa_intersect_line(p, fixed_bounds, p)) return;
    const int *clip = H->clip;
    int r[4];
    if (clip) {
        float cb[4] = {(float)clip[0] - 1, (float)clip[1] - 1, (float)clip[2] + 1, (float)clip[3] + 1};
        if (!aaa_intersect_line(p, cb, p)) return;
    }
    int64_t f[4];
    for (int k = 0; k < 4; k++) f[k] = (int64_t)(p[k] * 64); /* SkScalarToFDot6 */
    if (clip) {
        int64_t l = f[0] < f[2] ? f[0] : f[2], t = f[1] < f[3] ? f[1] : f[3], rr = f[0] < f[2] ? f[2] : f[0], b = f[1] < f[3] ? f[3] : f[1];
        int64_t ir[4] = {sar64(l, 6) - 1, sar64(t, 6) - 1, sar64(rr + 63, 6) + 1, sar64(b + 63, 6) + 1};
        if (!(ir[0] < clip[2] && clip[0] < ir[2] && ir[1] < clip[3] && clip[1] < ir[3])) return; /* quickReject */
        if (ir[0] >= clip[0] && ir[1] >= clip[1] && ir[2] <= clip[2] && ir[3] <= clip[3]) clip = NULL; /* quickContains */
        else {                                                                                          /* the clip met with the line's pixels */
            for (int k = 0; k < 2; k++) r[k] = (int)(ir[k] > clip[k] ? ir[k] : clip[k]);
            for (int k = 2; k < 4; k++) r[k] = (int)(ir[k] < clip[k] ? ir[k] : clip[k]);
            clip = r;
        }
    }
    hair_fixed(H, f[0], f[1], f[2], f[3], clip);
}

/* a curve's own clip (hairquad, haircubic): none when its points are inside the tile's clip by
 * a pixel; 0 when they are all beyond it by one, and the curve is not drawn */
static int hair_seg(const hctx *H, const float *p, int n, hctx *out) {
    *out = *H;
    if (!H->clip) return 1;
    float l = p[0], t = p[1], r = p[0], b = p[1];
    for (int i = 1; i < n; i++) {
        l = fminf(l, p[2 * i]);
        r = fmaxf(r, p[2 * i]);
        t = fminf(t, p[2 * i + 1]);
        b = fmaxf(b, p[2 * i + 1]);
    }
    const float *o = H->outset, *in = H->inset;
    if (!(o[0] < r && l < o[2] && o[1] < b && t < o[3])) return 0;
    if (r <= in[2] && l >= in[0] && b <= in[3] && t >= in[1]) out->clip = NULL;
    return 1;
}

static void hair_pts(const hctx *H, const float *p, int n) {
    for (int i = 0; i + 1 < n; i++) hair_line(H, p[2 * i], p[2 * i + 1], p[2 * i + 2], p[2 * i + 3]);
}

/* a quad in 2^level lines, level from how far its control point is off the chord's middle,
 * so that the subdivisions (each four times closer) bring that under a pixel */
static void hair_quad(const hctx *Hp, const float *p) {
    float dx = fabsf(0.5f * (p[0] + p[4]) - p[2]), dy = fabsf(0.5f * (p[1] + p[5]) - p[3]);
    if (!(dx < 1e9f && dy < 1e9f)) return;
    hctx Hs, *H = &Hs;
    if (!hair_seg(Hp, p, 3, H)) return;
    uint32_t ix = (uint32_t)ceilf(dx), iy = (uint32_t)ceilf(dy), d = ix > iy ? ix + (iy >> 1) : iy + (ix >> 1);
    int bits = 0; /* 32 less the leading zeros */
    while (bits < 32 && d >> bits) bits++;
    int level = (1 + bits) >> 1;
    if (level > 5) level = 5;
    int lines = 1 << level;
    float tmp[2 * 33];
    float cx = p[0], cy = p[1], bx = (p[2] - cx) + (p[2] - cx), by = (p[3] - cy) + (p[3] - cy);
    float ax = p[4] - (p[2] + p[2]) + cx, ay = p[5] - (p[3] + p[3]) + cy, dt = 1.0f / (float)lines, t = 0;
    tmp[0] = p[0];
    tmp[1] = p[1];
    for (int i = 1; i < lines; i++) {
        t = t + dt;
        tmp[2 * i] = (ax * t + bx) * t + cx;
        tmp[2 * i + 1] = (ay * t + by) * t + cy;
    }
    tmp[2 * lines] = p[4];
    tmp[2 * lines + 1] = p[5];
    hair_pts(H, tmp, lines + 1);
}

/* a cubic Skia takes as well behaved: in 2^k equal steps of t, k from how far its control
 * points are from the thirds of its chord (an eighth of a pixel, then four times more each) */
static void hair_cubic1(const hctx *H, const float *p) {
    const float third = 1.0f / 3.0f, two3 = 2.0f / 3.0f;
    float d = fmaxf(fmaxf(fabsf(p[2] - (third * p[6] + two3 * p[0])), fabsf(p[4] - (third * p[0] + two3 * p[6]))),
                    fmaxf(fabsf(p[3] - (third * p[7] + two3 * p[1])), fabsf(p[5] - (third * p[1] + two3 * p[7]))));
    float tol = 1.0f / 8;
    int lines = 1 << 9;
    for (int i = 0; i < 9; i++) {
        if (d < tol) {
            lines = 1 << i;
            break;
        }
        tol *= 4;
    }
    if (lines == 1) {
        hair_line(H, p[0], p[1], p[6], p[7]);
        return;
    }
    float tmp[2 * 513], A[2], B[2], C[2], D[2];
    for (int k = 0; k < 2; k++) {
        float p0 = p[k], p1 = p[2 + k], p2 = p[4 + k], p3 = p[6 + k];
        A[k] = p3 + 3 * (p1 - p2) - p0;
        B[k] = 3 * (p2 - (p1 + p1) + p0);
        C[k] = 3 * (p1 - p0);
        D[k] = p0;
    }
    float dt = 1.0f / (float)lines, t = 0;
    tmp[0] = p[0];
    tmp[1] = p[1];
    for (int i = 1; i < lines; i++) {
        t = t + dt;
        for (int k = 0; k < 2; k++) tmp[2 * i + k] = ((A[k] * t + B[k]) * t + C[k]) * t + D[k];
    }
    tmp[2 * lines] = p[6];
    tmp[2 * lines + 1] = p[7];
    hair_pts(H, tmp, lines + 1);
}

/* n / d when it is in (0, 1) */
static int unit_div(float n, float d, float *r) {
    if (n < 0) {
        n = -n;
        d = -d;
    }
    if (d == 0 || n == 0 || n >= d) return 0;
    float q = n / d;
    if (!(q > 0)) return 0;
    *r = q;
    return 1;
}

/* the roots in (0, 1) of a t^2 + b t + c, ascending (SkFindUnitQuadRoots) */
static int unit_quad_roots(float a, float b, float c, float *roots) {
    if (a == 0) return unit_div(-c, b, roots);
    double dr = (double)b * b - 4 * (double)a * c;
    if (dr < 0) return 0;
    float R = (float)sqrt(dr);
    if (!isfinite(R)) return 0;
    float Q = b < 0 ? -(b - R) / 2 : -(b + R) / 2;
    int n = unit_div(Q, a, roots);
    n += unit_div(c, Q, roots + n);
    if (n == 2) {
        if (roots[0] > roots[1]) {
            float t = roots[0];
            roots[0] = roots[1];
            roots[1] = t;
        } else if (roots[0] == roots[1]) {
            n = 1;
        }
    }
    return n;
}

/* where a cubic's curvature peaks, F' . F'' = 0 (SkFindCubicMaxCurvature): the roots pinned
 * to [0, 1], ascending, without repeats */
static int cubic_max_curvature(const float *p, float *t) {
    float co[4] = {0, 0, 0, 0};
    for (int k = 0; k < 2; k++) {
        float a = p[2 + k] - p[k], b = p[4 + k] - 2 * p[2 + k] + p[k], c = p[6 + k] + 3 * (p[2 + k] - p[4 + k]) - p[k];
        co[0] += c * c;
        co[1] += 3 * b * c;
        co[2] += 2 * b * b + c * a;
        co[3] += a * b;
    }
    if (fabsf(co[0]) <= 1.0f / 4096) return unit_quad_roots(co[1], co[2], co[3], t);
    float inva = 1.0f / co[0], a = co[1] * inva, b = co[2] * inva, c = co[3] * inva;
    float Q = (a * a - b * 3) / 9, R = (2 * a * a * a - 9 * a * b + 27 * c) / 54;
    float Q3 = Q * Q * Q, R2MinusQ3 = R * R - Q3, adiv3 = a / 3;
    if (R2MinusQ3 < 0) { /* three real roots */
        float x = R / sqrtf(Q3), theta = acosf(x < -1 ? -1 : x > 1 ? 1 : x), neg2RootQ = -2 * sqrtf(Q);
        float r[3] = {neg2RootQ * cosf(theta / 3) - adiv3, neg2RootQ * cosf((theta + 2 * SVG_PI) / 3) - adiv3,
                      neg2RootQ * cosf((theta - 2 * SVG_PI) / 3) - adiv3};
        for (int i = 0; i < 3; i++) r[i] = r[i] < 0 ? 0 : r[i] > 1 ? 1 : r[i];
        for (int i = 0; i < 3; i++)
            for (int j = 0; j + 1 < 3 - i; j++)
                if (r[j] > r[j + 1]) {
                    float u = r[j];
                    r[j] = r[j + 1];
                    r[j + 1] = u;
                }
        int n = 0;
        for (int i = 0; i < 3; i++)
            if (!n || r[i] != t[n - 1]) t[n++] = r[i];
        return n;
    }
    float A = powf(fabsf(R) + sqrtf(R2MinusQ3), 0.3333333f);
    if (R > 0) A = -A;
    if (A != 0) A += Q / A;
    A -= adiv3;
    t[0] = A < 0 ? 0 : A > 1 ? 1 : A;
    return 1;
}

/* a cubic: drawn whole when well behaved (its control points within the right angles its
 * ends make with each other), else first cut where its curvature peaks */
static void hair_cubic(const hctx *Hp, const float *p) {
    hctx Hs, *H = &Hs;
    if (!hair_seg(Hp, p, 4, H)) return;
    int nice = 1;
    for (int e = 0; e < 2; e++) { /* about each end, towards the other */
        const float *pv = p + 6 * e, *o = p + 6 * (1 - e);
        for (int c = 1; c <= 2; c++)
            if ((p[2 * c] - pv[0]) * (o[0] - pv[0]) + (p[2 * c + 1] - pv[1]) * (o[1] - pv[1]) < 0) nice = 0;
    }
    if (nice) {
        hair_cubic1(H, p);
        return;
    }
    float r[3], t[3], cur[8], last = 0;
    int nr = cubic_max_curvature(p, r), n = 0;
    for (int i = 0; i < nr; i++)
        if (r[i] > 0 && r[i] < 1) t[n++] = r[i];
    memcpy(cur, p, sizeof cur);
    for (int i = 0; i < n; i++) {
        float u = (t[i] - last) / (1 - last), q[8];
        u = u < 0 ? 0 : u > 1 ? 1 : u;
        last = t[i];
        for (int k = 0; k < 2; k++) {
            float ab = (cur[2 + k] - cur[k]) * u + cur[k], bc = (cur[4 + k] - cur[2 + k]) * u + cur[2 + k];
            float cd = (cur[6 + k] - cur[4 + k]) * u + cur[4 + k], abc = (bc - ab) * u + ab, bcd = (cd - bc) * u + bc;
            float abcd = (bcd - abc) * u + abc;
            q[k] = cur[k];
            q[2 + k] = ab;
            q[4 + k] = abc;
            q[6 + k] = abcd;
            cur[k] = abcd;
            cur[2 + k] = bcd;
            cur[4 + k] = cd;
        }
        hair_cubic1(H, q);
    }
    hair_cubic1(H, cur);
}

static int hair_between(float a, float b, float c) { return (a - b) * (c - b) <= 0; }

/* a conic of weight w as quads (SkConic::chopIntoQuadsPOW2): halved level times, the halves
 * kept monotonic in y where the whole was; writes the quads' points after the first */
static float *conic_quads(const float *p, float w, float *out, int level) {
    if (!level) {
        memcpy(out, p + 2, 4 * sizeof(float));
        return out + 4;
    }
    float d0[6], d1[6], scale = 1.0f / (1.0f + w), nw = sqrtf(0.5f + w * 0.5f);
    for (int k = 0; k < 2; k++) {
        float p0 = p[k], wp1 = w * p[2 + k], p2 = p[4 + k], m = (p0 + (wp1 + wp1) + p2) * scale * 0.5f;
        d0[k] = p0;
        d0[2 + k] = (p0 + wp1) * scale;
        d0[4 + k] = d1[k] = m;
        d1[2 + k] = (wp1 + p2) * scale;
        d1[4 + k] = p2;
    }
    float sy = p[1], ey = p[5];
    if (hair_between(sy, p[3], ey)) {
        float my = d0[5];
        if (!hair_between(sy, my, ey)) d0[5] = d1[1] = fabsf(my - sy) < fabsf(my - ey) ? sy : ey;
        if (!hair_between(sy, d0[3], d0[5])) d0[3] = sy;
        if (!hair_between(d1[1], d1[3], ey)) d1[3] = ey;
    }
    out = conic_quads(d0, nw, out, level - 1);
    return conic_quads(d1, nw, out, level - 1);
}

/* a conic: as quads within a quarter pixel of it (SkAutoConicToQuads), each drawn as a quad */
static void hair_conic(const hctx *H, const float *p, float w) {
    float a = w - 1, k = a / (4 * (2 + a)), x = k * (p[0] - 2 * p[2] + p[4]), y = k * (p[1] - 2 * p[3] + p[5]);
    float err = sqrtf(x * x + y * y), q[2 * 65];
    int pow2 = 0;
    while (pow2 < 5 && !(err <= 0.25f)) {
        err *= 0.25f;
        pow2++;
    }
    q[0] = p[0];
    q[1] = p[1];
    conic_quads(p, w, q + 2, pow2);
    for (int i = 0; i < 1 << pow2; i++) hair_quad(H, q + 4 * i);
}

/* SkScan_Hairline's extend_pts: after a move, the start moved back along the tangent there;
 * before a move, a close or the path's end, the end moved on along it (control points that
 * coincide with the end move with it) */
static void hair_extend(int prev, int next, float *pts, int n, float out) {
    if (prev == HV_MOVE) {
        int ctrl = 0, controls = n - 1;
        float tx, ty;
        do {
            ctrl++;
            tx = pts[0] - pts[2 * ctrl];
            ty = pts[1] - pts[2 * ctrl + 1];
        } while (tx == 0 && ty == 0 && --controls > 0);
        if (tx == 0 && ty == 0) {
            tx = 1;
            ty = 0;
            controls = n - 1;
        } else {
            float l = sqrtf(tx * tx + ty * ty);
            tx /= l;
            ty /= l;
        }
        int k = 0;
        do {
            pts[2 * k] += tx * out;
            pts[2 * k + 1] += ty * out;
            k++;
        } while (++controls < n);
    }
    if (next == HV_MOVE || next == HV_DONE || next == HV_CLOSE) {
        int ctrl = n - 1, controls = n - 1;
        float tx, ty;
        do {
            ctrl--;
            tx = pts[2 * (n - 1)] - pts[2 * ctrl];
            ty = pts[2 * (n - 1) + 1] - pts[2 * ctrl + 1];
        } while (tx == 0 && ty == 0 && --controls > 0);
        if (tx == 0 && ty == 0) {
            tx = -1;
            ty = 0;
            controls = n - 1;
        } else {
            float l = sqrtf(tx * tx + ty * ty);
            tx /= l;
            ty /= l;
        }
        int k = n - 1;
        do {
            pts[2 * k] += tx * out;
            pts[2 * k + 1] += ty * out;
            k--;
        } while (++controls < n);
    }
}

static float hair_outset(int cap) { return cap == CAP_SQUARE ? 0.5f : cap == CAP_ROUND ? SVG_PI / 8 : 0; }

/* the verb after command i as Skia's path iterator gives it (a move is implied after a close) */
static int hair_next(const b1u_svg *s, const shape *sh, int i) {
    if (i + 1 >= sh->nc) return HV_DONE;
    int op = s->cmd[sh->c0 + i + 1].op;
    if (op == PC_MOVE) return HV_MOVE;
    if (op == PC_CLOSE) return HV_CLOSE;
    if (s->cmd[sh->c0 + i].op == PC_CLOSE) return HV_MOVE;
    return op == PC_LINE ? HV_LINE : HV_CURVE;
}

/* whether the contour whose first command after its move is j ends in a close (Skia's
 * is_next_contour_closed): a closed contour gets no caps */
static int hair_closed(const b1u_svg *s, const shape *sh, int j) {
    for (; j < sh->nc; j++) {
        int op = s->cmd[sh->c0 + j].op;
        if (op == PC_CLOSE) return 1;
        if (op == PC_MOVE) return 0;
    }
    return 0;
}

/* all n points the same (SkPath::IsLineDegenerate, IsQuadDegenerate, IsCubicDegenerate, exact) */
static int hair_degenerate(const float *p, int n) {
    for (int k = 1; k < n; k++)
        if (p[2 * k] != p[0] || p[2 * k + 1] != p[1]) return 0;
    return 1;
}

/* a shape's path as a hairline (hair_path), segment by segment in device space, with the
 * quads and conics Chromium keeps where B1U has their cubics */
static void hair_shape(const hctx *H, const b1u_svg *s, const shape *sh, const float m[6]) {
    float out = hair_outset(sh->cap), fx = 0, fy = 0, lx = 0, ly = 0, cx = 0, cy = 0, sx = 0, sy = 0;
    int prev = HV_DONE, closed = 0; /* the contour ends in a close: caps only on its degenerate pieces */
    for (int i = 0; i < sh->nc; i++) {
        const pcmd *c = &s->cmd[sh->c0 + i];
        if (c->op == PC_MOVE) {
            mat_apply(m, c->p[0], c->p[1], &cx, &cy);
            fx = lx = sx = cx;
            fy = ly = sy = cy;
            prev = HV_MOVE;
            closed = hair_closed(s, sh, i + 1);
            continue;
        }
        if (c->op == PC_CLOSE) {
            float q[4] = {lx, ly, fx, fy};
            if (out > 0 && prev == HV_MOVE) hair_extend(prev, hair_next(s, sh, i), q, 2, out);
            hair_line(H, q[0], q[1], q[2], q[3]);
            cx = sx;
            cy = sy;
            prev = HV_CLOSE;
            continue;
        }
        if (prev == HV_CLOSE || prev == HV_DONE) { /* the move Skia puts after a close */
            fx = lx = cx;
            fy = ly = cy;
            prev = HV_MOVE;
            closed = hair_closed(s, sh, i);
        }
        float pts[8];
        int n = 2;
        pts[0] = cx;
        pts[1] = cy;
        mat_apply(m, c->p[0], c->p[1], &pts[2], &pts[3]);
        if (c->op == PC_CUBIC) {
            mat_apply(m, c->p[2], c->p[3], &pts[4], &pts[5]);
            mat_apply(m, c->p[4], c->p[5], &pts[6], &pts[7]);
            n = 4;
            if (c->q[2] > 0) {
                mat_apply(m, c->q[0], c->q[1], &pts[2], &pts[3]);
                pts[4] = pts[6];
                pts[5] = pts[7];
                n = 3;
            }
        }
        cx = pts[2 * n - 2];
        cy = pts[2 * n - 1];
        if (out > 0 && (!closed || hair_degenerate(pts, n))) hair_extend(prev, hair_next(s, sh, i), pts, n, out);
        if (n == 2) hair_line(H, pts[0], pts[1], pts[2], pts[3]);
        else if (n == 3) hair_conic(H, pts, c->q[2]);
        else hair_cubic(H, pts);
        lx = pts[2 * n - 2];
        ly = pts[2 * n - 1];
        if (prev == HV_MOVE) {
            fx = pts[0];
            fy = pts[1];
        }
        prev = c->op == PC_LINE ? HV_LINE : HV_CURVE;
    }
}

/* dashes as hairlines: each dash a path of its own (a move, then its lines); D is on the page */
static void hair_dashes(const hctx *H, const poly *D, int cap) {
    float out = hair_outset(cap), ox = (float)H->ox, oy = (float)H->oy;
    for (int c = 0; c < D->nc; c++) {
        if (D->closed[c] == 2) continue;
        int a = D->start[c], n = (c + 1 < D->nc ? D->start[c + 1] : D->n) - a;
        const float *p = D->xy + 2 * a;
        for (int i = 0; i + 1 < n; i++) {
            float q[4] = {p[2 * i] - ox, p[2 * i + 1] - oy, p[2 * i + 2] - ox, p[2 * i + 3] - oy};
            if (out > 0) hair_extend(i == 0 ? HV_MOVE : HV_LINE, i + 2 == n ? HV_DONE : HV_LINE, q, 2, out);
            hair_line(H, q[0], q[1], q[2], q[3]);
        }
    }
}

static void tile_span(int v, int t, int n, int pc, int *a, int *b, int *o, int *c0, int *c1);
static void px_range(float lo, float hi, int wa, int wb, int *a, int *b);
static void tile_mat(const float m[6], int x, int y, float mt[6]);
static int layer_dev(const rctx *R, int *ox, int *oy, int *dx, int *dy, int c[4]);

/* the bounds of a hairline path's points under m (dashes: of D, on the page, less the tile's
 * corner (ox, oy)); 0 when there are none or they are not finite */
static int hair_bounds(const b1u_svg *s, const shape *sh, const float m[6], const poly *D, int ox, int oy, float b[4]) {
    b[0] = b[1] = INFINITY;
    b[2] = b[3] = -INFINITY;
    float pt[8];
    if (D) {
        for (int c = 0; c < D->nc; c++) {
            if (D->closed[c] == 2) continue;
            int a = D->start[c], e = c + 1 < D->nc ? D->start[c + 1] : D->n;
            for (int i = a; i < e; i++) {
                float x = D->xy[2 * i] - (float)ox, y = D->xy[2 * i + 1] - (float)oy;
                b[0] = fminf(b[0], x);
                b[1] = fminf(b[1], y);
                b[2] = fmaxf(b[2], x);
                b[3] = fmaxf(b[3], y);
            }
        }
    } else {
        for (int i = 0; i < sh->nc; i++) {
            const pcmd *c = &s->cmd[sh->c0 + i];
            int n = 0;
            if (c->op == PC_MOVE || c->op == PC_LINE) mat_apply(m, c->p[0], c->p[1], &pt[0], &pt[1]), n = 1;
            else if (c->op == PC_CUBIC && c->q[2] > 0) {
                mat_apply(m, c->q[0], c->q[1], &pt[0], &pt[1]);
                mat_apply(m, c->p[4], c->p[5], &pt[2], &pt[3]);
                n = 2;
            } else if (c->op == PC_CUBIC) {
                for (int k = 0; k < 3; k++) mat_apply(m, c->p[2 * k], c->p[2 * k + 1], &pt[2 * k], &pt[2 * k + 1]);
                n = 3;
            }
            for (int k = 0; k < n; k++) {
                b[0] = fminf(b[0], pt[2 * k]);
                b[1] = fminf(b[1], pt[2 * k + 1]);
                b[2] = fmaxf(b[2], pt[2 * k]);
                b[3] = fmaxf(b[3], pt[2 * k + 1]);
            }
        }
    }
    return isfinite(b[0]) && isfinite(b[1]) && isfinite(b[2]) && isfinite(b[3]);
}

/* a hairline path drawn in each raster tile it reaches, as its own device: mapped by the
 * tile's matrix, and clipped to the tile unless the path's bounds, rounded out and out by one
 * more pixel (two with a cap), are inside it (SkScan_Hairline's hair_path) */
static void hair_draw(rctx *R, const painter *Pn, const b1u_svg *s, const shape *sh, const float m[6], const poly *D) {
    float b[4];
    if (!hair_bounds(s, sh, m, D, 0, 0, b)) return;
    int capout = sh->cap == CAP_BUTT ? 1 : 2, pr[4];
    px_range(b[0] - 2, b[2] + 2, R->xa, R->xb, &pr[0], &pr[2]);
    px_range(b[1] - 2, b[3] + 2, R->ya, R->yb, &pr[1], &pr[3]);
    for (int ty = pr[1]; ty < pr[3];) {
        int ya, yb, oy, cy0, cy1;
        tile_span(ty, R->th, R->chh, !R->fxd, &ya, &yb, &oy, &cy0, &cy1);
        for (int tx = pr[0]; tx < pr[2];) {
            int xa, xb, ox, cx0, cx1;
            tile_span(tx, R->tw, R->cw, !R->fxd, &xa, &xb, &ox, &cx0, &cx1);
            int lc[4] = {cx0, cy0, cx1, cy1}, lox = ox, loy = oy, dx, dy, in = layer_dev(R, &lox, &loy, &dx, &dy, lc);
            int ly0 = lc[1], ly1 = lc[3];
            cx0 = lc[0];
            cx1 = lc[2];
            hctx H;
            memset(&H, 0, sizeof H);
            H.R = R;
            H.Pn = Pn;
            H.ox = lox;
            H.oy = loy;
            H.wxa = xa > R->xa ? xa : R->xa;
            H.wxb = xb < R->xb ? xb : R->xb;
            H.wya = ya > R->ya ? ya : R->ya;
            H.wyb = yb < R->yb ? yb : R->yb;
            float mt[6], tb[4];
            tile_mat(m, ox, oy, mt);
            mt[4] -= (float)dx;
            mt[5] -= (float)dy;
            if (in && H.wxa < H.wxb && H.wya < H.wyb && hair_bounds(s, sh, mt, D, lox, loy, tb)) {
                double ib[4] = {floor(tb[0]) - capout, floor(tb[1]) - capout, ceil(tb[2]) + capout, ceil(tb[3]) + capout};
                if (ib[0] < cx1 && cx0 < ib[2] && ib[1] < ly1 && ly0 < ib[3]) { /* not quickReject */
                    if (!(ib[0] >= cx0 && ib[1] >= ly0 && ib[2] <= cx1 && ib[3] <= ly1)) {
                        H.cl[0] = cx0;
                        H.cl[1] = ly0;
                        H.cl[2] = cx1;
                        H.cl[3] = ly1;
                        H.clip = H.cl;
                        for (int k = 0; k < 4; k++) H.outset[k] = (float)H.cl[k] + (k < 2 ? -1.0f : 1.0f);
                        H.inset[0] = (float)cx0 + 1;
                        H.inset[1] = (float)ly0 + 1;
                        H.inset[2] = (float)cx1 - 1;
                        H.inset[3] = (float)ly1 - 1;
                        if (H.inset[0] > H.inset[2] || H.inset[1] > H.inset[3]) H.inset[0] = H.inset[1] = H.inset[2] = H.inset[3] = 0;
                    }
                    if (D) hair_dashes(&H, D, sh->cap);
                    else hair_shape(&H, s, sh, mt);
                }
            }
            if (xb >= pr[2]) break;
            tx = xb;
        }
        if (yb >= pr[3]) break;
        ty = yb;
    }
}

/* the tile size in pixels for a pattern paint under m (tile space -> canvas): the tile
 * scaled by the length of each of its axes on the canvas, at most 2048 x 2048 pixels in
 * area, rounded up to whole pixels (Skia's picture shader) */
static int tile_dims(const b1u_svg *s, const paint *pt, const float m[6], int *bw, int *bh, float *ex, float *ey) {
    const patr *r = &s->pat[pt->grad];
    float G[6];
    b1u_mat_mul(pt->gm, m, G);
    double w = (double)r->tw * hypot(G[0], G[1]), h = (double)r->th * hypot(G[2], G[3]), area = w * h;
    if (!(w > 0 && h > 0 && area < 1e300)) return 0;
    if (area > 2048.0 * 2048.0) {
        double k = sqrt(2048.0 * 2048.0 / area);
        w *= k;
        h *= k;
    }
    w = ceil(w * (1 - 1e-5)); /* a size a rounding error above a whole number is that number */
    h = ceil(h * (1 - 1e-5));
    if (w > 4194304.0 || h > 4194304.0) return 0;
    *bw = (int)w;
    *bh = (int)h;
    *ex = (float)(w / (double)r->tw);
    *ey = (float)(h / (double)r->th);
    return 1;
}

/* draw a tile: its content offscreen at scale (ex, ey), kept as premultiplied bytes */
static void tile_draw(rctx *R, const b1u_svg *s, ptile *t) {
    const patr *r = &s->pat[t->pi];
    int rect[4] = {0, 0, t->bw, t->bh};
    float M[6] = {t->ex, 0, 0, t->ey, 0, 0};
    size_t n = (size_t)t->bw * (size_t)t->bh;
    int cw = R->cw, chh = R->chh, tw = R->tw, th = R->th, lbon = R->lbon; /* the tile is the canvas its filters see */
    R->cw = t->bw; /* and one device: Skia draws the tile's picture into one bitmap, outside any layer */
    R->chh = t->bh;
    R->tw = R->th = -1;
    R->lbon = 0;
    float *buf = render_offscreen(R, s, r->i0, r->i1, rect, M);
    R->cw = cw;
    R->chh = chh;
    R->tw = tw;
    R->th = th;
    R->lbon = lbon;
    t->px = buf ? malloc(n * 4) : NULL;
    if (t->px)
        for (size_t i = 0; i < n * 4; i++) {
            float v = buf[i] * 255.0f + 0.5f;
            t->px[i] = (uint8_t)(v <= 0 ? 0 : v >= 255 ? 255 : (int)v);
        }
    free(buf);
}

/* the tile a pattern paint needs under m: from the cache, drawn by whichever band asks
 * first (the others wait for it), or, when the cache is full, drawn for the caller alone
 * (*own). The tile is the same whichever band draws it. */
static const ptile *tile_get(rctx *R, const b1u_svg *s, const paint *pt, const float m[6], ptile **own) {
    int bw, bh;
    float ex, ey;
    tcache *C = R->tc;
    if (!C || !tile_dims(s, pt, m, &bw, &bh, &ex, &ey)) return NULL;
    size_t bytes = (size_t)bw * (size_t)bh * 4;
    pthread_mutex_lock(&C->mu);
    ptile *t;
    for (;;) {
        for (t = C->head; t; t = t->next)
            if (t->pi == pt->grad && t->bw == bw && t->bh == bh && t->ex == ex && t->ey == ey) break;
        if (!t || t->ready) break;
        pthread_cond_wait(&C->cv, &C->mu);
    }
    if (t) {
        pthread_mutex_unlock(&C->mu);
        return t;
    }
    int shared = C->bytes + bytes <= TILE_CACHE_BYTES;
    t = calloc(1, sizeof *t);
    if (!t) {
        pthread_mutex_unlock(&C->mu);
        return NULL;
    }
    t->pi = pt->grad;
    t->bw = bw;
    t->bh = bh;
    t->ex = ex;
    t->ey = ey;
    if (shared) {
        C->bytes += bytes;
        t->next = C->head;
        C->head = t;
    }
    pthread_mutex_unlock(&C->mu);
    tile_draw(R, s, t);
    if (!shared) {
        *own = t;
        return t;
    }
    pthread_mutex_lock(&C->mu);
    t->ready = 1;
    pthread_cond_broadcast(&C->cv);
    pthread_mutex_unlock(&C->mu);
    return t;
}

/* ------------------------------------------------------------------ Skia's filler (aaa.c) */

/* Chromium rasters a page on the CPU in tiles (cc::TileSizeCalculator, with Blink's settings
 * on Linux): 256 x 256, made 512 along one side when the page is under 256 along the other, and
 * a single tile when the page is under 512 both ways; a tile no larger than the page needs,
 * rounded up to 64 pixels, then to 4. Tiles overlap by a border pixel on each side
 * (PictureLayerTiling::kBorderTexels): tile i of size t starts at (t - 2) i and is drawn whole,
 * and the page shows of it the pixels from (t - 2) i + 1 to (t - 2)(i + 1) + 1, the first tile
 * from 0 and the last to the page's edge (TilingData::TileBounds). Each tile is a device of its
 * own, clipped to the tile: a path crossing a tile's edge is cut there (SkEdgeClipper), which
 * moves the coverage near the edge by a little, and a path is mapped into the tile by a matrix
 * whose translation has the tile's corner taken off. */
static void raster_tile_size(int W, int H, int *tw, int *th) {
    int dw = 256, dh = 256;
    if (W < dw) dh = 512;
    if (H < dh) dw = 512;
    if (W < 512 && H < 512) dw = dh = 512;
    int w = dw, h = dh;
    if (W < dw) {
        w = (W + 63) / 64 * 64;
        if (w > dw) w = dw;
    }
    if (H < dh) {
        h = (H + 63) / 64 * 64;
        if (h > dh) h = dh;
    }
    *tw = (w + 3) / 4 * 4;
    *th = (h + 3) / 4 * 4;
}

/* along an axis of n pixels in tiles of t: the run [a, b) of pixels shown from the tile holding
 * pixel v, the tile's corner o, and its device [c0, c1) from that corner. pc: the device is also
 * clipped to the page, as Blink draws an SVG image: SVGImage::DrawInternal clips the image's
 * picture to its rectangle, so a tile reaching past the page's edge (the last tile, or a single
 * tile, rounded up) has its device cut there, and a path crossing that edge is cut there too
 * (SkEdgeClipper, SkLineClipper). A filter's input is drawn with the layer's clip instead, which
 * is wide open (pc 0). Beyond the page, which only filters see, the tiles go on. t 0: no tiles,
 * one device as large as Skia's fixed point allows; t -1: one device of the n pixels (a pattern's
 * tile). */
static void tile_span(int v, int t, int n, int pc, int *a, int *b, int *o, int *c0, int *c1) {
    if (t <= 0) {
        *a = INT_MIN;
        *b = INT_MAX;
        *o = 0;
        *c0 = t ? 0 : -8191;
        *c1 = t ? n : 8191;
        return;
    }
    int in = t - 2, nt = n > 3 ? 1 + (n - 3) / in : 1; /* TilingData::ComputeNumTiles */
    int i, lo, hi;
    if (v >= 0 && v < n) {
        i = (v - 1) / in; /* TileXIndexFromSrcCoord */
        if (i < 0) i = 0;
        if (i > nt - 1) i = nt - 1;
        lo = i ? in * i + 1 : 0;
        hi = i == nt - 1 ? n : in * (i + 1) + 1;
    } else {
        int d = v - 1;
        i = d >= 0 ? d / in : -((in - 1 - d) / in);
        lo = in * i + 1;
        hi = lo + in;
        if (v < 0 && hi > 0) hi = 0;
        if (v >= n && lo < n) lo = n;
    }
    *a = lo;
    *b = hi;
    *o = in * i;
    *c0 = 0;
    *c1 = pc && v >= 0 && v < n && n - *o < t ? n - *o : t;
}

/* pixel range [floor(lo) - 1, ceil(hi) + 1) met with [wa, wb); empty unless finite */
static void px_range(float lo, float hi, int wa, int wb, int *a, int *b) {
    *a = *b = wa;
    if (!(isfinite(lo) && isfinite(hi) && lo <= hi)) return;
    float fa = floorf(lo) - 1, fb = ceilf(hi) + 1;
    *a = fa <= (float)wa ? wa : fa >= (float)wb ? wb : (int)fa;
    *b = fb >= (float)wb ? wb : fb <= (float)wa ? wa : (int)fb;
    if (*b < *a) *b = *a;
}

/* the blitter's window met with the pixels one tile shows, [xa, xb) x [ya, yb), the tile's
 * corner at (ox, oy); the window was [wxa, wxb) x [wya, wyb) */
static void tile_window(aaa_blitter *B, int wxa, int wxb, int wya, int wyb, int xa, int xb, int ya, int yb, int ox, int oy) {
    B->xa = xa > wxa ? xa : wxa;
    B->xb = xb < wxb ? xb : wxb;
    B->ya = ya > wya ? ya : wya;
    B->yb = yb < wyb ? yb : wyb;
    B->ox = ox;
    B->oy = oy;
}

/* Inside an 8-bit layer with bounds, a draw goes to the layer's own device: the bounds
 * rounded out on the canvas, met with the tile's clip c (SkCanvas::internalSaveLayer), whose
 * corner becomes the device's (*ox, *oy, and *dx, *dy its offset from the tile's corner,
 * which the draw's matrix loses: SkDevice::setDeviceCoordinateSystem) and whose whole extent
 * becomes the clip. 0 when the layer misses the tile. */
static int layer_dev(const rctx *R, int *ox, int *oy, int *dx, int *dy, int c[4]) {
    *dx = *dy = 0;
    if (!R->lbon) return 1;
    int l0 = R->lb[0] - *ox, t0 = R->lb[1] - *oy, l1 = R->lb[2] - *ox, t1 = R->lb[3] - *oy;
    if (l0 < c[0]) l0 = c[0];
    if (t0 < c[1]) t0 = c[1];
    if (l1 > c[2]) l1 = c[2];
    if (t1 > c[3]) t1 = c[3];
    if (l0 >= l1 || t0 >= t1) return 0;
    *dx = l0;
    *dy = t0;
    *ox += l0;
    *oy += t0;
    c[0] = c[1] = 0;
    c[2] = l1 - l0;
    c[3] = t1 - t0;
    return 1;
}

/* a matrix into the device of the tile whose corner is (x, y) */
static void tile_mat(const float m[6], int x, int y, float mt[6]) {
    memcpy(mt, m, 6 * sizeof(float));
    mt[4] = m[4] - (float)x;
    mt[5] = m[5] - (float)y;
}

/* A solid colour on the 8-bit canvas is blended the way Chromium's tiles blend it: Skia's
 * legacy 32-bit blitters (SkBlitter::UseLegacyBlitter holds for a plain colour in source-over
 * on an sRGB N32 tile), in their integer arithmetic. The paint's colour and alpha are rounded
 * to 8 bits half up, as Chromium rounds them: an opacity of 0.7 is 178.5 of 255 in float and
 * draws with alpha 179, where Skia's own Sk4f_toL32 (round half to even) would give 178. The
 * colour is then premultiplied (SkPreMultiplyColor). Then, by the blitter call:
 *   a run (blitAntiH, blitV, blitH, blitRect): the colour scaled by SkAlphaMulQ(c, a + 1),
 *     then d = c' + d (256 - alpha') / 256 (SkBlitRow::Color32);
 *   a pair (blitAntiH2, blitAntiV2): SkFastFourByteInterp when opaque (scale a + a/128),
 *     SkBlendARGB32 when not, and d (256 - a) / 256 for black (SkARGB32_Black_Blitter);
 *   a mask (blit_mask_d32_a8): c a / 255 + d (255 - alpha a / 255) / 255, each product
 *     rounded as Sk4px's approxMulDiv255, (x y + x) / 256.
 * Each product is truncated, as the shifts truncate. */
static unsigned skia_mul_div255_round(unsigned a, unsigned b) {
    unsigned p = a * b + 128;
    return (p + (p >> 8)) >> 8;
}

static unsigned skia_u8(float v) { /* clamp, scale in float, round half up */
    v = v < 0 ? 0 : v > 1 ? 1 : v;
    return (unsigned)lroundf(v * 255.0f);
}

static void solid_blit(const painter *Pn, int y, int x, int n, const uint8_t *a, int kind) {
    const float *c = Pn->pt->c;
    unsigned A = Pn->hair_a ? (unsigned)(Pn->hair_a - 1) : skia_u8(c[3] * Pn->amul), pm[4];
    if (!A) return; /* SkARGB32_Blitter draws nothing at alpha 0 */
    for (int i = 0; i < 3; i++) {
        pm[i] = skia_u8(c[i]);
        if (A != 255) pm[i] = skia_mul_div255_round(pm[i], A);
    }
    pm[3] = A;
    int black = A == 255 && !pm[0] && !pm[1] && !pm[2];
    const target *T = Pn->T;
    int nc = T->p8 ? 4 : 3; /* a layer's alpha is blended by the same rule as its colour */
    uint8_t *d = T->p8 ? target_p8(T, x, y) : T->u8 + ((size_t)y * (size_t)T->W + (size_t)x) * 3;
    for (int k = 0; k < n; k++, d += nc) {
        unsigned v = a[k];
        if (kind == AAA_RUN) {
            if (!v) continue;
            unsigned sc = v + 1, sa = (A * sc) >> 8, inv = 256 - sa;
            for (int i = 0; i < nc; i++) d[i] = (uint8_t)(((pm[i] * sc) >> 8) + ((d[i] * inv) >> 8));
        } else if (kind == AAA_PAIR) {
            if (black) { /* SkARGB32_Black_Blitter::blitAntiH2: alpha a + d (256 - a) / 256 */
                for (int i = 0; i < 3; i++) d[i] = (uint8_t)((d[i] * (256 - v)) >> 8);
                if (nc == 4) d[3] = (uint8_t)(v + ((d[3] * (256 - v)) >> 8));
            } else if (A == 255) {
                unsigned sc = v + (v >> 7);
                for (int i = 0; i < nc; i++) d[i] = (uint8_t)((pm[i] * sc + d[i] * (256 - sc)) >> 8);
            } else {
                unsigned sc = v + 1, prod = 0xFFFF - A * sc, dsc = (prod + (prod >> 8)) >> 8;
                for (int i = 0; i < nc; i++) d[i] = (uint8_t)((pm[i] * sc + d[i] * dsc) >> 8);
            }
        } else {
            unsigned la = (A * v + A) >> 8;
            for (int i = 0; i < nc; i++) d[i] = (uint8_t)(((pm[i] * v + pm[i]) >> 8) + ((d[i] * (255 - la) + d[i]) >> 8));
        }
    }
}

/* a solid colour onto the 8-bit RGB page: blended by solid_blit */
static int solid_u8(const painter *Pn) { return Pn->pt->kind == PAINT_COLOR && !Pn->T->f && (Pn->T->p8 || (Pn->T->u8 && Pn->T->ch == 3)); }

/* aaa.c's 8-bit coverage, blended by the painter */
static void aaa_blit(void *ctx, int y, int x, int n, const uint8_t *a, int kind) {
    const painter *Pn = ctx;
    if (solid_u8(Pn)) {
        solid_blit(Pn, y, x, n, a, kind);
        return;
    }
    float cov[256];
    while (n > 0) {
        int k = n < 256 ? n : 256, any = 0;
        for (int i = 0; i < k; i++) {
            cov[i] = (float)a[i] / 255.0f;
            any |= a[i];
        }
        if (any) composite_row(Pn, y, x, x + k, cov);
        x += k;
        a += k;
        n -= k;
    }
}

/* a blitter over the rows and columns this context draws; 0 when aaa.c cannot serve them */
static int aaa_setup(const rctx *R, const target *T, const painter *Pn, aaa_blitter *B) {
    if (R->no_aaa) return 0;
    B->ctx = (void *)Pn;
    B->blit = aaa_blit;
    B->xa = R->xa > T->x0 ? R->xa : T->x0;
    B->xb = R->xb < T->x1 ? R->xb : T->x1;
    B->ya = R->ya > T->y0 ? R->ya : T->y0;
    B->yb = R->yb < T->y1 ? R->yb : T->y1;
    B->ox = B->oy = 0;
    return 1;
}

/* SkRectPriv::FitsInFixed */
static int fits_in_fixed(const float r[4]) {
    for (int k = 0; k < 4; k++)
        if (!(fabsf(r[k]) <= 32767.0f)) return 0;
    return 1;
}

/* a plain rect's corners on the canvas, sorted (Skia maps the rect, then sorts it); the rect
 * whose move is command i */
static int plain_dev_rect_at(const b1u_svg *s, const shape *sh, int i, const float m[6], float r[4]) {
    if (i + 3 > sh->nc) return 0;
    const pcmd *c = &s->cmd[sh->c0 + i];
    float x0, y0, x1, y1;
    mat_apply(m, c[0].p[0], c[0].p[1], &x0, &y0);
    mat_apply(m, c[2].p[0], c[2].p[1], &x1, &y1);
    r[0] = fminf(x0, x1);
    r[1] = fminf(y0, y1);
    r[2] = fmaxf(x0, x1);
    r[3] = fmaxf(y0, y1);
    return 1;
}

static int plain_dev_rect(const b1u_svg *s, const shape *sh, const float m[6], float r[4]) { return plain_dev_rect_at(s, sh, 0, m, r); }

/* the shape's path on the canvas as Skia holds it: lines, cubics, and the quads and conics
 * Chromium keeps where B1U has their cubics */
static void aaa_shape_path(aaa_path *P, const b1u_svg *s, const shape *sh, const float m[6]) {
    aaa_path_reset(P);
    float x, y;
    for (int i = 0; i < sh->nc; i++) {
        const pcmd *c = &s->cmd[sh->c0 + i];
        if (c->op == PC_MOVE) {
            mat_apply(m, c->p[0], c->p[1], &x, &y);
            aaa_move(P, x, y);
        } else if (c->op == PC_CLOSE) {
            aaa_close(P);
        } else if (c->op == PC_LINE) {
            mat_apply(m, c->p[0], c->p[1], &x, &y);
            aaa_line(P, x, y);
        } else {
            float p[6];
            for (int k = 0; k < 3; k++) mat_apply(m, c->p[2 * k], c->p[2 * k + 1], &p[2 * k], &p[2 * k + 1]);
            if (c->q[2] > 0) {
                mat_apply(m, c->q[0], c->q[1], &x, &y);
                if (c->q[2] == 1) aaa_quad(P, x, y, p[4], p[5]);
                else aaa_conic(P, x, y, p[4], p[5], c->q[2]);
            } else aaa_cubic(P, p[0], p[1], p[2], p[3], p[4], p[5]);
        }
    }
}

/* polygons (each closed) as a path, moved by (-x, -y) */
static void aaa_poly_path(aaa_path *P, const poly *Q, int x, int y) {
    aaa_path_reset(P);
    float fx = (float)x, fy = (float)y;
    for (int c = 0; c < Q->nc; c++) {
        int a = Q->start[c], b = c + 1 < Q->nc ? Q->start[c + 1] : Q->n;
        if (b - a < 2) continue;
        aaa_move(P, Q->xy[2 * a] - fx, Q->xy[2 * a + 1] - fy);
        for (int i = a + 1; i < b; i++) aaa_line(P, Q->xy[2 * i] - fx, Q->xy[2 * i + 1] - fy);
        aaa_close(P);
    }
}

/* polygons filled by Skia's filler, tile by tile; 0 when drawn */
static int aaa_fill_poly(const rctx *R, aaa_path *P, const poly *Q, aaa_blitter *B) {
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    for (int i = 0; i < Q->n; i++) {
        float x = Q->xy[2 * i], y = Q->xy[2 * i + 1];
        if (!isfinite(x) || !isfinite(y)) return -1;
        x0 = fminf(x0, x);
        x1 = fmaxf(x1, x);
        y0 = fminf(y0, y);
        y1 = fmaxf(y1, y);
    }
    if (!Q->n) return 0;
    int r[4];
    px_range(x0, x1, B->xa, B->xb, &r[0], &r[2]);
    px_range(y0, y1, B->ya, B->yb, &r[1], &r[3]);
    int first = 1, xa0 = B->xa, xb0 = B->xb, ya0 = B->ya, yb0 = B->yb;
    for (int ty = r[1]; ty < r[3];) {
        int ya, yb, oy, cy0, cy1;
        tile_span(ty, R->th, R->chh, !R->fxd, &ya, &yb, &oy, &cy0, &cy1);
        for (int tx = r[0]; tx < r[2];) {
            int xa, xb, ox, cx0, cx1;
            tile_span(tx, R->tw, R->cw, !R->fxd, &xa, &xb, &ox, &cx0, &cx1);
            int clip[4] = {cx0, cy0, cx1, cy1}, lox = ox, loy = oy, dx, dy;
            if (layer_dev(R, &lox, &loy, &dx, &dy, clip)) {
                tile_window(B, xa0, xb0, ya0, yb0, xa, xb, ya, yb, lox, loy);
                aaa_poly_path(P, Q, lox, loy);
                int rc = aaa_fill_path(P, 0, clip, B);
                tile_window(B, xa0, xb0, ya0, yb0, INT_MIN, INT_MAX, INT_MIN, INT_MAX, 0, 0);
                if (rc && first) return -1;
                first = 0;
            }
            if (xb >= r[2]) break;
            tx = xb;
        }
        if (yb >= r[3]) break;
        ty = yb;
    }
    return 0;
}

/* any curve in the shape */
static int shape_curved(const b1u_svg *s, const shape *sh) {
    for (int i = 0; i < sh->nc; i++)
        if (s->cmd[sh->c0 + i].op == PC_CUBIC) return 1;
    return 0;
}

/* the fill as Chromium draws it: a <rect> drawn as a rect (Blink's fast path, taken when the
 * stroke style is simple: SkScan::AntiFillRect), anything else as a path (SkScan_AAAPath).
 * Glyphs and synthetic bold stay with the area rasterizer. 0 when drawn. */
static int aaa_fill_shape(const rctx *R, aaa_path *P, const b1u_svg *s, const shape *sh, const target *T, const float m[6], const painter *Pn) {
    aaa_blitter B;
    if (sh->glyph || sh->embolden > 0 || !aaa_setup(R, T, Pn, &B)) return -1;
    int axis = (m[1] == 0 && m[2] == 0) || (m[0] == 0 && m[3] == 0);
    int rect = sh->plain_rect == 1 && axis && sh->join == JOIN_MITER && sh->miter >= 1.5f && !sh->ndash;
    int decor = sh->plain_rect == 2 && axis && sh->nc % 5 == 0; /* decorations: each rect filled as a rect */
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    for (int k = 0; k < 4; k++) {
        float x, y;
        mat_apply(m, sh->bb[k & 1 ? 2 : 0], sh->bb[k & 2 ? 3 : 1], &x, &y);
        x0 = fminf(x0, x);
        y0 = fminf(y0, y);
        x1 = fmaxf(x1, x);
        y1 = fmaxf(y1, y);
    }
    if (!(isfinite(x0) && isfinite(y0) && isfinite(x1) && isfinite(y1))) return -1;
    int pr[4], first = 1, wxa = B.xa, wxb = B.xb, wya = B.ya, wyb = B.yb;
    px_range(x0, x1, B.xa, B.xb, &pr[0], &pr[2]);
    px_range(y0, y1, B.ya, B.yb, &pr[1], &pr[3]);
    for (int ty = pr[1]; ty < pr[3];) {
        int ya, yb, oy, cy0, cy1;
        tile_span(ty, R->th, R->chh, !R->fxd, &ya, &yb, &oy, &cy0, &cy1);
        for (int tx = pr[0]; tx < pr[2];) {
            int xa, xb, ox, cx0, cx1;
            tile_span(tx, R->tw, R->cw, !R->fxd, &xa, &xb, &ox, &cx0, &cx1);
            int clip[4] = {cx0, cy0, cx1, cy1}, done = 0, lox = ox, loy = oy, dx, dy;
            float mt[6], r[4];
            tile_mat(m, ox, oy, mt);
            if (!layer_dev(R, &lox, &loy, &dx, &dy, clip)) done = 1; /* the layer misses this tile */
            mt[4] -= (float)dx;
            mt[5] -= (float)dy;
            tile_window(&B, wxa, wxb, wya, wyb, xa, xb, ya, yb, lox, loy);
            if (done) {
            } else if (rect && plain_dev_rect(s, sh, mt, r) && fits_in_fixed(r)) {
                aaa_fill_rect(r[0], r[1], r[2], r[3], clip, &B);
                done = 1;
            } else if (decor) {
                int ok = 1;
                for (int i = 0; ok && i < sh->nc; i += 5) ok = plain_dev_rect_at(s, sh, i, mt, r) && fits_in_fixed(r);
                if (ok) {
                    for (int i = 0; i < sh->nc; i += 5) {
                        plain_dev_rect_at(s, sh, i, mt, r);
                        aaa_fill_rect(r[0], r[1], r[2], r[3], clip, &B);
                    }
                    done = 1;
                }
            }
            if (!done) {
                aaa_shape_path(P, s, sh, mt);
                if (aaa_fill_path(P, sh->evenodd, clip, &B) && first) return -1;
                first = 0;
            }
            if (xb >= pr[2]) break;
            tx = xb;
        }
        if (yb >= pr[3]) break;
        ty = yb;
    }
    return 0;
}

static void draw_shape(rctx *R, const b1u_svg *s, const shape *sh, const target *T, const float m[6], float opacity) {
    if (!(sh->bb[0] <= sh->bb[2] && sh->bb[1] <= sh->bb[3])) return; /* a drawing at alpha 0: no ink */
    float msc = mat_scale(m);
    { /* skip shapes outside the target */
        float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
        for (int k = 0; k < 4; k++) {
            float x, y;
            mat_apply(m, sh->bb[k & 1 ? 2 : 0], sh->bb[k & 2 ? 3 : 1], &x, &y);
            x0 = fminf(x0, x);
            y0 = fminf(y0, y);
            x1 = fmaxf(x1, x);
            y1 = fmaxf(y1, y);
        }
        if (x1 < (float)T->x0 || x0 > (float)T->x1 || y1 < (float)T->y0 || y0 > (float)T->y1) return;
    }
    const ptile *tiles[2] = {NULL, NULL};
    ptile *own[2] = {NULL, NULL}; /* drawn for this shape alone (the cache is full) */
    for (int pass = 0; pass < 2; pass++) {
        const paint *pt = pass ? &sh->stroke : &sh->fill;
        if (pt->kind == PAINT_PAT && (pass ? sh->stroke_a : sh->fill_a) * opacity > 0 && (pass ? sh->sw > 0 : 1))
            tiles[pass] = tile_get(R, s, pt, m, &own[pass]);
    }
    flatten_shape(s, sh, m, &R->fillp);
    for (int pass = 0; pass < 2; pass++) {
        const paint *pt = pass ? &sh->stroke : &sh->fill;
        float amul = (pass ? sh->stroke_a : sh->fill_a) * opacity;
        if (pt->kind == PAINT_NONE || amul <= 0) continue;
        painter Pn = {s, pt, amul, {1, 0, 0, 1, 0, 0}, T, tiles[pass]};
        if (pt->kind == PAINT_GRAD) {
            float G[6];
            b1u_mat_mul(pt->gm, m, G);
            if (!b1u_mat_inv(G, Pn.inv)) continue;
        }
        if (pt->kind == PAINT_PAT) {
            const ptile *tl = tiles[pass];
            float G[6], I[6], S[6] = {0, 0, 0, 0, 0, 0};
            if (!tl || !tl->px) continue;
            b1u_mat_mul(pt->gm, m, G);
            if (!b1u_mat_inv(G, I)) continue;
            S[0] = tl->ex;
            S[3] = tl->ey;
            b1u_mat_mul(I, S, Pn.inv); /* canvas -> tile space -> tile pixels */
        }
        R->ne = 0;
        if (!pass) {
            if (!aaa_fill_shape(R, &R->ap, s, sh, T, m, &Pn)) continue;
            edges_from_poly(R, &R->fillp);
            if (sh->embolden > 0) embolden_edges(R, sh->embolden * msc * 0.5f);
            fill_edges(R, sh->evenodd, &Pn);
            continue;
        }
        float hw = sh->sw * msc * 0.5f;
        if (hw <= 0) continue;
        const poly *src = &R->fillp;
        int dashed = 0;
        if (sh->ndash) {
            float dl[8];
            for (int k = 0; k < sh->ndash; k++) dl[k] = sh->dash[k] * msc;
            dash_poly(&R->fillp, dl, sh->ndash, sh->dash_off * msc, &R->dashp);
            src = &R->dashp;
            dashed = 1;
        }
        /* a stroke under a pixel wide is drawn as Skia draws it (SkDrawTreatAsHairline): a
         * hairline whose alpha is scaled by the width. A plain rect with miter joins keeps
         * its true width: Chromium frames it directly. */
        int axis = (m[1] == 0 && m[2] == 0) || (m[0] == 0 && m[3] == 0);
        int frame = sh->plain_rect == 1 && axis && sh->join == JOIN_MITER && sh->miter >= 1.5f && !sh->ndash;
        const float *u = sh->swv; /* the width along the element's axes, on the canvas */
        float l0 = fast_len(m[0] * u[0] + m[2] * u[1], m[1] * u[0] + m[3] * u[1]), l1 = fast_len(m[0] * u[2] + m[2] * u[3], m[1] * u[2] + m[3] * u[3]);
        if (frame) { /* SkScan::AntiFrameRect, the stroke size the width mapped along both axes */
            aaa_blitter B;
            float r[4], wx = u[0] + u[2], wy = u[1] + u[3];
            float sx = fabsf(m[0] * wx + m[2] * wy), sy = fabsf(m[1] * wx + m[3] * wy);
            if (aaa_setup(R, T, &Pn, &B) && plain_dev_rect(s, sh, m, r)) {
                int pr[4], ok = 1, wxa = B.xa, wxb = B.xb, wya = B.ya, wyb = B.yb;
                px_range(r[0] - sx / 2, r[2] + sx / 2, B.xa, B.xb, &pr[0], &pr[2]);
                px_range(r[1] - sy / 2, r[3] + sy / 2, B.ya, B.yb, &pr[1], &pr[3]);
                for (int step = 0; ok && step < 2; step++) /* every tile's frame must fit Skia's fixed point */
                    for (int ty = pr[1]; ok && ty < pr[3];) {
                        int ya, yb, oy, cy0, cy1;
                        tile_span(ty, R->th, R->chh, !R->fxd, &ya, &yb, &oy, &cy0, &cy1);
                        for (int tx = pr[0]; ok && tx < pr[2];) {
                            int xa, xb, ox, cx0, cx1;
                            tile_span(tx, R->tw, R->cw, !R->fxd, &xa, &xb, &ox, &cx0, &cx1);
                            float mt[6], t[4];
                            int clip[4] = {cx0, cy0, cx1, cy1}, lox = ox, loy = oy, dx, dy;
                            tile_mat(m, ox, oy, mt);
                            if (layer_dev(R, &lox, &loy, &dx, &dy, clip)) {
                                mt[4] -= (float)dx;
                                mt[5] -= (float)dy;
                                plain_dev_rect(s, sh, mt, t);
                                float bb[4] = {t[0] - sx / 2, t[1] - sy / 2, t[2] + sx / 2, t[3] + sy / 2};
                                if (!step) ok = fits_in_fixed(bb);
                                else {
                                    tile_window(&B, wxa, wxb, wya, wyb, xa, xb, ya, yb, lox, loy);
                                    aaa_frame_rect(t[0], t[1], t[2], t[3], sx, sy, clip, &B);
                                }
                            }
                            if (xb >= pr[2]) break;
                            tx = xb;
                        }
                        if (yb >= pr[3]) break;
                        ty = yb;
                    }
                if (ok) continue;
            }
        }
        if (!frame && l0 <= 1 && l1 <= 1) {
            /* SkDraw: the paint's 8-bit alpha times the width, alpha * (int)(width * 256) >> 8 */
            int k = (int)((l0 + l1) * 0.5f * 256.0f);
            if (solid_u8(&Pn)) Pn.hair_a = (int)((skia_u8(pt->c[3] * amul) * (unsigned)k) >> 8) + 1;
            else Pn.amul = (float)(((int)(amul * 255.0f + 0.5f) * k) >> 8) / 255.0f;
            hair_draw(R, &Pn, s, sh, m, dashed ? src : NULL);
            continue;
        }
        R->strokep.n = R->strokep.nc = 0;
        for (int c = 0; c < src->nc; c++) {
            if (dashed && src->closed[c] == 2) continue;
            int a = src->start[c], b = c + 1 < src->nc ? src->start[c + 1] : src->n;
            stroke_polyline(&R->strokep, src->xy + 2 * a, b - a, !dashed && src->closed[c], hw, sh->join, sh->cap, sh->miter);
        }
        if (!shape_curved(s, sh)) { /* the outline of straight segments is Skia's own; of curves it is not (yet) */
            aaa_blitter B;
            if (aaa_setup(R, T, &Pn, &B) && !aaa_fill_poly(R, &R->ap, &R->strokep, &B)) continue;
        }
        edges_from_poly(R, &R->strokep);
        fill_edges(R, 0, &Pn);
    }
    for (int k = 0; k < 2; k++)
        if (own[k]) {
            free(own[k]->px);
            free(own[k]);
        }
}

static int render_items(rctx *R, const b1u_svg *s, int i0, int i1, const target *T, const float m[6], float opacity);

/* a premultiplied buffer over rectangle r (x0, y0, x1, y1) onto a target, times opacity */
static void composite_buf(const target *T, const float *buf, const int r[4], float op) {
    int bw = r[2] - r[0];
    for (int y = r[1]; y < r[3]; y++)
        for (int x = r[0]; x < r[2]; x++) {
            const float *sp = buf + ((size_t)(y - r[1]) * (size_t)bw + (size_t)(x - r[0])) * 4;
            float a = sp[3] * op;
            if (a <= 0) continue;
            if (T->f) {
                float *d = T->f + ((size_t)(y - T->y0) * (size_t)(T->x1 - T->x0) + (size_t)(x - T->x0)) * 4;
                for (int i = 0; i < 4; i++) d[i] = sp[i] * op + d[i] * (1 - a);
                continue;
            }
            if (T->p8) {
                uint8_t *d = target_p8(T, x, y);
                for (int i = 0; i < 4; i++) {
                    float v = (float)d[i] * (1 - a) + sp[i] * op * 255.0f;
                    d[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : (int)(v + 0.5f));
                }
                continue;
            }
            uint8_t *d = T->u8 + ((size_t)y * (size_t)T->W + (size_t)x) * (size_t)T->ch;
            if (T->ch == 3) {
                for (int i = 0; i < 3; i++) {
                    float v = (float)d[i] * (1 - a) + sp[i] * op * 255.0f;
                    d[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : (int)(v + 0.5f));
                }
            } else {
                float da = (float)d[3] / 255.0f, oa = a + da * (1 - a);
                for (int i = 0; i < 3; i++) {
                    float v = oa > 0 ? (sp[i] * op * 255.0f + (float)d[i] * da * (1 - a)) / oa : 0;
                    d[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : (int)(v + 0.5f));
                }
                float va = oa * 255.0f;
                d[3] = (uint8_t)(va > 255 ? 255 : (int)(va + 0.5f));
            }
        }
}

/* an 8-bit layer drawn back onto the canvas or the layer below at alpha a8, as Skia draws a
 * saveLayer back (a sprite of N32 onto N32): source over, d = s + d (256 - sa) / 256, saturated,
 * when a8 is 255 (S32A_Opaque_BlitRow32's SSE2 form), else SkBlendARGB32 (S32A_Blend_BlitRow32):
 * d = (s (a8 + 1) + d k) / 256, k = SkAlphaMulInv256(sa, a8 + 1). Each product is truncated. */
static void composite_p8(const target *T, const uint8_t *buf, const int r[4], unsigned a8) {
    int bw = r[2] - r[0], nc = T->p8 ? 4 : 3;
    unsigned ss = a8 + 1;
    for (int y = r[1]; y < r[3]; y++) {
        const uint8_t *sp = buf + (size_t)(y - r[1]) * (size_t)bw * 4;
        uint8_t *d = T->p8 ? target_p8(T, r[0], y) : T->u8 + ((size_t)y * (size_t)T->W + (size_t)r[0]) * 3;
        for (int x = r[0]; x < r[2]; x++, sp += 4, d += nc) {
            unsigned sa = sp[3];
            if (!sa && !sp[0] && !sp[1] && !sp[2]) continue;
            if (a8 == 255) {
                for (int i = 0; i < nc; i++) {
                    unsigned v = sp[i] + ((d[i] * (256 - sa)) >> 8);
                    d[i] = (uint8_t)(v > 255 ? 255 : v);
                }
            } else {
                unsigned prod = 0xFFFF - sa * ss, ds = (prod + (prod >> 8)) >> 8;
                for (int i = 0; i < nc; i++) d[i] = (uint8_t)((sp[i] * ss + d[i] * ds) >> 8);
            }
        }
    }
}

/* render items into a new 8-bit layer over rectangle r; NULL when out of memory */
static uint8_t *render_offscreen8(rctx *R, const b1u_svg *s, int i0, int i1, const int r[4], const float m[6]) {
    size_t n = (size_t)(r[2] - r[0]) * (size_t)(r[3] - r[1]);
    uint8_t *buf = calloc(n * 4, 1);
    if (!buf) return NULL;
    int sxa = R->xa, sxb = R->xb, sya = R->ya, syb = R->yb;
    target T = {NULL, 0, 0, NULL, r[0], r[1], r[2], r[3], buf};
    int rc = rctx_cols(R, r[0], r[2]);
    R->ya = r[1];
    R->yb = r[3];
    if (!rc) rc = render_items(R, s, i0, i1, &T, m, 1);
    R->ya = sya;
    R->yb = syb;
    if (rctx_cols(R, sxa, sxb)) rc = -1;
    if (rc) {
        free(buf);
        return NULL;
    }
    return buf;
}

/* render items into a new buffer over rectangle r; NULL when out of memory */
static float *render_offscreen(rctx *R, const b1u_svg *s, int i0, int i1, const int r[4], const float m[6]) {
    size_t n = (size_t)(r[2] - r[0]) * (size_t)(r[3] - r[1]);
    float *buf = calloc(n * 4, sizeof(float));
    if (!buf) return NULL;
    int sxa = R->xa, sxb = R->xb, sya = R->ya, syb = R->yb;
    target T = {NULL, 0, 0, buf, r[0], r[1], r[2], r[3]};
    int rc = rctx_cols(R, r[0], r[2]);
    R->ya = r[1];
    R->yb = r[3];
    if (!rc) rc = render_items(R, s, i0, i1, &T, m, 1);
    R->ya = sya;
    R->yb = syb;
    if (rctx_cols(R, sxa, sxb)) rc = -1;
    if (rc) {
        free(buf);
        return NULL;
    }
    return buf;
}

/* one group: its content offscreen, then its filter, clip path, mask and opacity */
static int render_group(rctx *R, const b1u_svg *s, const grp *g, const target *T, const float m[6], float opacity) {
    if (!(g->opacity > 0) || !(g->bb[0] <= g->bb[2] && g->bb[1] <= g->bb[3])) return 0; /* no ink */
    float ob[4];
    float r4[4] = {g->bb[0], g->bb[1], g->bb[2] - g->bb[0], g->bb[3] - g->bb[1]};
    rect_aabb(r4, m, ob);
    int out[4] = {(int)floorf(ob[0]), (int)floorf(ob[1]), (int)ceilf(ob[2]), (int)ceilf(ob[3])};
    if (out[0] < T->x0) out[0] = T->x0;
    if (out[1] < T->y0) out[1] = T->y0;
    if (out[2] > T->x1) out[2] = T->x1;
    if (out[3] > T->y1) out[3] = T->y1;
    if (out[0] >= out[2] || out[1] >= out[3]) return 0;
    int cr[4];
    memcpy(cr, out, sizeof cr);
    const b1u_fx *f = g->fx >= 0 ? &s->fx[g->fx] : NULL;
    if (!f && g->clip1 <= g->clip0 && !g->has_mask && (T->p8 || (T->u8 && T->ch == 3 && !T->f))) {
        /* group opacity alone, onto 8-bit pixels: an 8-bit layer, as Chromium keeps it
         * (saveLayerAlpha), its alpha rounded to 8 bits half up */
        unsigned a8 = skia_u8(g->opacity * opacity);
        if (!a8) return 0;
        int lbon = R->lbon, lb0[4];
        memcpy(lb0, R->lb, sizeof lb0);
        if (g->lb_ok && m[1] == 0 && m[2] == 0) {
            /* the bounds Blink gives the layer, mapped to the canvas and rounded out
             * (skif's paramToLayer(...).roundOut()), met with any layer it is inside */
            float x0 = m[0] * g->lb[0] + m[4], x1 = m[0] * g->lb[2] + m[4], y0 = m[3] * g->lb[1] + m[5], y1 = m[3] * g->lb[3] + m[5];
            float q[4] = {fminf(x0, x1), fminf(y0, y1), fmaxf(x0, x1), fmaxf(y0, y1)};
            int L[4];
            for (int k = 0; k < 4; k++) {
                float v = k < 2 ? floorf(q[k]) : ceilf(q[k]);
                L[k] = v < -(float)(1 << 28) ? -(1 << 28) : v > (float)(1 << 28) ? (1 << 28) : (int)v;
            }
            if (lbon) {
                if (L[0] < lb0[0]) L[0] = lb0[0];
                if (L[1] < lb0[1]) L[1] = lb0[1];
                if (L[2] > lb0[2]) L[2] = lb0[2];
                if (L[3] > lb0[3]) L[3] = lb0[3];
            }
            for (int k = 0; k < 2; k++) {
                if (out[k] < L[k]) out[k] = L[k];
                if (out[k + 2] > L[k + 2]) out[k + 2] = L[k + 2];
            }
            if (out[0] >= out[2] || out[1] >= out[3]) return 0;
            R->lbon = 1;
            memcpy(R->lb, L, sizeof L);
        }
        uint8_t *lb = render_offscreen8(R, s, g->start + 1, g->end, out, m);
        R->lbon = lbon;
        memcpy(R->lb, lb0, sizeof lb0);
        if (!lb) return -1;
        composite_p8(T, lb, out, a8);
        free(lb);
        return 0;
    }
    b1u_fxrun run;
    if (f) {
        float M[6], fr[4];
        b1u_mat_mul(g->fm, m, M);
        rect_aabb(g->freg, M, fr);
        memset(&run, 0, sizeof run);
        /* the region in pixels, at most FX_OUTSIDE beyond the canvas */
        float lim[4] = {-FX_OUTSIDE, -FX_OUTSIDE, (float)(R->cw + FX_OUTSIDE), (float)(R->chh + FX_OUTSIDE)};
        rect_meet(fr, lim);
        if (fr[0] >= fr[2] || fr[1] >= fr[3]) return 0;
        run.region[0] = (int)floorf(fr[0]);
        run.region[1] = (int)floorf(fr[1]);
        run.region[2] = (int)ceilf(fr[2]);
        run.region[3] = (int)ceilf(fr[3]);
        b1u_mat_mul(g->ftf, m, run.tf);
        int mx, my;
        b1u_fx_margin(f, run.tf, &mx, &my);
        cr[0] = out[0] - mx;
        cr[1] = out[1] - my;
        cr[2] = out[2] + mx;
        cr[3] = out[3] + my;
        for (int k = 0; k < 2; k++) {
            if (cr[k] < run.region[k]) cr[k] = run.region[k];
            if (cr[k + 2] > run.region[k + 2]) cr[k + 2] = run.region[k + 2];
            if (out[k] < run.region[k]) out[k] = run.region[k];
            if (out[k + 2] > run.region[k + 2]) out[k + 2] = run.region[k + 2];
        }
        if (cr[0] >= cr[2] || cr[1] >= cr[3] || out[0] >= out[2] || out[1] >= out[3]) return 0;
    }
    int lbon = R->lbon;
    R->lbon &= !f; /* a filter reads beyond the layer's bounds: B1U keeps none around one */
    R->fxd += f != NULL;
    float *buf = render_offscreen(R, s, g->start + 1, g->end, cr, m);
    R->fxd -= f != NULL;
    R->lbon = lbon;
    if (!buf) return -1;
    if (f) {
        size_t n = (size_t)(cr[2] - cr[0]) * (size_t)(cr[3] - cr[1]);
        float *res = malloc(sizeof(float) * 4 * n);
        run.x0 = cr[0];
        run.y0 = cr[1];
        run.w = cr[2] - cr[0];
        run.h = cr[3] - cr[1];
        if (!res || b1u_fx_apply(f, &run, buf, res)) {
            free(res);
            free(buf);
            return -1;
        }
        free(buf);
        buf = res;
    }
    /* the result over the output rectangle only */
    int ow = out[2] - out[0], oh = out[3] - out[1], cw = cr[2] - cr[0];
    float *ob2 = buf;
    if (memcmp(out, cr, sizeof out)) {
        ob2 = malloc(sizeof(float) * 4 * (size_t)ow * (size_t)oh);
        if (!ob2) {
            free(buf);
            return -1;
        }
        for (int y = 0; y < oh; y++)
            memcpy(ob2 + (size_t)y * (size_t)ow * 4, buf + ((size_t)(y + out[1] - cr[1]) * (size_t)cw + (size_t)(out[0] - cr[0])) * 4,
                   sizeof(float) * 4 * (size_t)ow);
        free(buf);
    }
    size_t on = (size_t)ow * (size_t)oh;
    if (g->clip1 > g->clip0) {
        float *cb = render_offscreen(R, s, g->clip0, g->clip1, out, m);
        if (!cb) {
            free(ob2);
            return -1;
        }
        for (size_t i = 0; i < on; i++)
            for (int k = 0; k < 4; k++) ob2[4 * i + k] *= cb[4 * i + 3];
        free(cb);
    }
    if (g->has_mask) {
        float *mb = render_offscreen(R, s, g->mask0, g->mask1, out, m);
        if (!mb) {
            free(ob2);
            return -1;
        }
        float M[6], q[4];
        b1u_mat_mul(g->mm, m, M);
        rect_aabb(g->mreg, M, q);
        for (int y = 0; y < oh; y++) {
            float cy = fminf((float)(out[1] + y + 1), q[3]) - fmaxf((float)(out[1] + y), q[1]);
            for (int x = 0; x < ow; x++) {
                float cx = fminf((float)(out[0] + x + 1), q[2]) - fmaxf((float)(out[0] + x), q[0]);
                float *mp = mb + ((size_t)y * (size_t)ow + (size_t)x) * 4, v;
                if (g->mask_alpha) v = mp[3];
                else if (g->mask_linear) {
                    float a = mp[3], l = 0;
                    static const float w3[3] = {0.2126f, 0.7152f, 0.0722f};
                    for (int k = 0; a > 0 && k < 3; k++) {
                        float c = mp[k] / a;
                        l += w3[k] * (c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f));
                    }
                    v = l * a;
                } else v = 0.2126f * mp[0] + 0.7152f * mp[1] + 0.0722f * mp[2];
                v *= clamp01(cx) * clamp01(cy);
                float *d = ob2 + ((size_t)y * (size_t)ow + (size_t)x) * 4;
                for (int k = 0; k < 4; k++) d[k] *= v;
            }
        }
        free(mb);
    }
    composite_buf(T, ob2, out, g->opacity * opacity);
    free(ob2);
    return 0;
}

/* items [i0, i1) onto a target; opacity multiplies each one at this level */
static int render_items(rctx *R, const b1u_svg *s, int i0, int i1, const target *T, const float m[6], float opacity) {
    for (int i = i0; i < i1; i++) {
        const item *it = &s->it[i];
        if (it->kind == IT_SKIP) {
            i = it->idx - 1;
            continue;
        }
        if (it->kind == IT_SHAPE) draw_shape(R, s, &s->sh[it->idx], T, m, opacity);
        else if (it->kind == IT_PUSH) {
            const grp *g = &s->gr[it->idx];
            if (render_group(R, s, g, T, m, opacity)) return -1;
            i = g->end;
        }
    }
    return 0;
}

/* every item, in order, over rows [ya, yb) */
static int render_band(const b1u_svg *s, uint8_t *px, int W, int H, int ch, const float m[6], float opacity, int ya, int yb, tcache *tc) {
    rctx R;
    memset(&R, 0, sizeof R);
    R.cw = W;
    R.chh = H;
    R.tc = tc;
    R.ya = ya;
    R.yb = yb;
    {
        const char *e = getenv("B1U_SVG_AAA");
        R.no_aaa = e && e[0] == '0';
        e = getenv("B1U_SVG_TILES");
        if (e && e[0] == '0') { /* no tiles: one device */
            R.tw = R.th = 0;
        } else {
            raster_tile_size(W, H, &R.tw, &R.th);
        }
    }
    int rc = rctx_cols(&R, 0, W);
    target T = {px, ch, W, NULL, 0, ya, W, yb};
    if (!rc) rc = render_items(&R, s, 0, s->nit, &T, m, clamp01(opacity));
    free(R.E);
    free(R.acc);
    free(R.run);
    free(R.cov);
    free(R.xs);
    free(R.act);
    free(R.fillp.xy);
    free(R.fillp.start);
    free(R.fillp.closed);
    free(R.strokep.xy);
    free(R.strokep.start);
    free(R.strokep.closed);
    free(R.dashp.xy);
    free(R.dashp.start);
    free(R.dashp.closed);
    aaa_path_free(&R.ap);
    return rc;
}

typedef struct {
    const b1u_svg *s;
    uint8_t *px;
    int W, H, ch, ya, yb, rc;
    const float *m;
    float opacity;
    tcache *tc;
} band_job;

static void *band_main(void *arg) {
    band_job *j = arg;
    j->rc = render_band(j->s, j->px, j->W, j->H, j->ch, j->m, j->opacity, j->ya, j->yb, j->tc);
    return NULL;
}

static void tcache_free(tcache *C) {
    for (ptile *t = C->head, *n; t; t = n) {
        n = t->next;
        free(t->px);
        free(t);
    }
    pthread_mutex_destroy(&C->mu);
    pthread_cond_destroy(&C->cv);
}

/* bands of rows on threads; each pixel is computed the same way whatever the split, so
 * the bytes do not depend on the thread count */
static int render_any(const b1u_svg *s, uint8_t *px, int W, int H, int ch, const float m[6], float opacity) {
    if (!s || !px || W <= 0 || H <= 0 || !m) return -1;
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    const char *env = getenv("B1U_SVG_THREADS");
    int nt = env ? atoi(env) : (int)(cores > 0 ? cores : 1);
    if (nt > 16) nt = 16;
    if (nt > H / 32) nt = H / 32;
    if ((size_t)W * (size_t)H < 65536 || s->nsh < 2) nt = 1;
    { /* a filter reads rows beyond its band: keep bands at least twice that tall */
        int reach = 0;
        for (int i = 0; i < s->ngr; i++) {
            if (s->gr[i].fx < 0) continue;
            float tf[6];
            int mx, my;
            b1u_mat_mul(s->gr[i].ftf, m, tf);
            b1u_fx_margin(&s->fx[s->gr[i].fx], tf, &mx, &my);
            if (my > reach) reach = my;
        }
        if (reach > 16 && nt > H / (2 * reach)) nt = H / (2 * reach);
        if (nt < 1) nt = 1;
    }
    tcache TC, *tc = NULL;
    if (s->npat) {
        memset(&TC, 0, sizeof TC);
        pthread_mutex_init(&TC.mu, NULL);
        pthread_cond_init(&TC.cv, NULL);
        tc = &TC;
    }
    int rc = 0;
    if (nt <= 1) rc = render_band(s, px, W, H, ch, m, opacity, 0, H, tc);
    else {
        band_job J[16];
        pthread_t th[16];
        int started[16] = {0};
        for (int i = 0; i < nt; i++) {
            J[i] = (band_job){s, px, W, H, ch, H * i / nt, H * (i + 1) / nt, 0, m, opacity, tc};
            started[i] = i > 0 && !pthread_create(&th[i], NULL, band_main, &J[i]);
        }
        band_main(&J[0]);
        for (int i = 1; i < nt; i++) {
            if (started[i]) pthread_join(th[i], NULL);
            else band_main(&J[i]);
            rc |= J[i].rc;
        }
        rc |= J[0].rc;
    }
    if (tc) tcache_free(tc);
    return rc;
}

int b1u_svg_render(const b1u_svg *s, uint8_t *rgb, int w, int h, const float m[6], float opacity) {
    return render_any(s, rgb, w, h, 3, m, opacity);
}

int b1u_svg_render_rgba(const b1u_svg *s, uint8_t *rgba, int w, int h, const float m[6], float opacity) {
    return render_any(s, rgba, w, h, 4, m, opacity);
}
